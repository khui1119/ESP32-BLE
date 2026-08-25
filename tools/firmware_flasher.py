from __future__ import annotations

import contextlib
import gc
import json
import queue
import re
import shutil
import tempfile
import threading
import time
import zipfile
from pathlib import Path
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import esptool
import serial
from serial.tools import list_ports


WINDOW_TITLE = "ESP32 固件烧录工具"
SUPPORTED_CHIP = "esp32s3"
PROGRESS_PATTERN = re.compile(r"\((\d{1,3})\s*%\)")
TEMP_CLEANUP_ATTEMPTS = 6
TEMP_CLEANUP_DELAY_SECONDS = 0.25
FLASH_ATTEMPTS = 3
FLASH_RETRY_DELAY_SECONDS = 1.0
PORT_RECOVERY_TIMEOUT_SECONDS = 12.0
RETRYABLE_FLASH_MESSAGES = (
    "no more data to read from the serial port",
    "response doesn't match request",
    "device disconnected",
    "clearcommerror failed",
    "write timeout",
    "read failed",
)


def find_ports() -> list[tuple[str, str]]:
    return [(item.device, item.description or item.hwid) for item in list_ports.comports()]


def port_identity(port: str) -> tuple[int | None, int | None, str | None]:
    item = next((value for value in list_ports.comports() if value.device == port), None)
    return (item.vid, item.pid, item.serial_number) if item else (None, None, None)


def matching_port(
    identity: tuple[int | None, int | None, str | None], preferred_port: str,
) -> str | None:
    ports = list(list_ports.comports())
    preferred = next((item for item in ports if item.device == preferred_port), None)
    if preferred and (identity == (None, None, None) or (preferred.vid, preferred.pid, preferred.serial_number) == identity):
        return preferred.device
    vid, pid, serial_number = identity
    if serial_number:
        matched = next(
            (item for item in ports if item.vid == vid and item.pid == pid and item.serial_number == serial_number),
            None,
        )
        if matched:
            return matched.device
    return None


def wait_for_matching_port(
    identity: tuple[int | None, int | None, str | None], preferred_port: str,
    *, timeout_seconds: float = PORT_RECOVERY_TIMEOUT_SECONDS,
) -> str | None:
    deadline = time.monotonic() + max(0, timeout_seconds)
    while True:
        matched = matching_port(identity, preferred_port)
        if matched:
            return matched
        if time.monotonic() >= deadline:
            return None
        time.sleep(0.25)


def is_retryable_flash_error(error: Exception) -> bool:
    message = str(error).lower()
    return isinstance(error, (serial.SerialException, TimeoutError)) or any(
        token in message for token in RETRYABLE_FLASH_MESSAGES
    )


def load_firmware_package(package_path: str) -> tuple[dict, dict[str, bytes]]:
    with zipfile.ZipFile(package_path) as archive:
        manifest = json.loads(archive.read("manifest.json").decode("utf-8-sig"))
        if manifest.get("chip") != SUPPORTED_CHIP:
            raise ValueError("此固件包不是 ESP32-S3 固件")
        files = {item["path"]: archive.read(item["path"]) for item in manifest.get("flashFiles", [])}
    if not files:
        raise ValueError("固件包没有可烧录文件")
    return manifest, files


def cleanup_flash_directory(
    root: str | Path,
    *,
    attempts: int = TEMP_CLEANUP_ATTEMPTS,
    delay_seconds: float = TEMP_CLEANUP_DELAY_SECONDS,
) -> tuple[bool, str]:
    """Best-effort cleanup which must never change a successful flash result."""
    path = Path(root)
    last_error = ""
    for attempt in range(max(1, attempts)):
        gc.collect()
        try:
            shutil.rmtree(path)
            return True, ""
        except FileNotFoundError:
            return True, ""
        except OSError as exc:
            last_error = str(exc)
            if attempt + 1 < max(1, attempts) and delay_seconds > 0:
                time.sleep(delay_seconds)
    return False, last_error


class EsptoolOutput:
    def __init__(self, events: queue.Queue[tuple[str, object]]) -> None:
        self.events, self.buffer = events, ""

    def write(self, value: str) -> int:
        self.buffer += value
        while "\n" in self.buffer:
            line, self.buffer = self.buffer.split("\n", 1)
            if line.strip():
                self.events.put(("log", line + "\n"))
                match = PROGRESS_PATTERN.search(line)
                if match:
                    self.events.put(("progress", min(99, int(match.group(1)))))
        return len(value)

    def flush(self) -> None:
        if self.buffer.strip():
            self.events.put(("log", self.buffer + "\n"))
        self.buffer = ""


def run_esptool_with_retries(
    command: list[str], port: str, identity: tuple[int | None, int | None, str | None],
    events: queue.Queue[tuple[str, object]], *, flash_main=esptool.main,
    attempts: int = FLASH_ATTEMPTS, retry_delay_seconds: float = FLASH_RETRY_DELAY_SECONDS,
) -> str:
    attempts = max(1, attempts)
    current_port = port
    port_index = command.index("--port") + 1
    for attempt in range(1, attempts + 1):
        command[port_index] = current_port
        reporter = EsptoolOutput(events)
        try:
            with contextlib.redirect_stdout(reporter), contextlib.redirect_stderr(reporter):
                flash_main(command)
            reporter.flush()
            return current_port
        except Exception as exc:
            reporter.flush()
            if attempt >= attempts or not is_retryable_flash_error(exc):
                raise
            events.put(("log", f"第 {attempt} 次烧录串口中断：{exc}\n正在等待设备恢复并自动重试…\n"))
            events.put(("progress", 0))
            if retry_delay_seconds > 0:
                time.sleep(retry_delay_seconds)
            recovered_port = wait_for_matching_port(identity, current_port)
            if not recovered_port:
                raise RuntimeError(
                    f"串口中断后 {PORT_RECOVERY_TIMEOUT_SECONDS:.0f} 秒内未重新发现所选 ESP32"
                ) from exc
            current_port = recovered_port
            events.put(("log", f"已重新识别设备串口 {current_port}，开始第 {attempt + 1}/{attempts} 次烧录。\n"))
    raise RuntimeError("esptool 未完成固件烧录")


class FirmwareFlasher(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title(WINDOW_TITLE)
        self.minsize(660, 470)
        self.port, self.package = tk.StringVar(), tk.StringVar()
        self.status, self.progress = tk.StringVar(value="请选择 ESP32 串口和固件包"), tk.IntVar(value=0)
        self.events: queue.Queue[tuple[str, object]] = queue.Queue()
        self._build_ui()
        self.refresh_ports()
        self.after(100, self._drain_events)

    def _build_ui(self) -> None:
        frame = ttk.Frame(self, padding=16)
        frame.pack(fill="both", expand=True)
        ttk.Label(frame, text="ESP32-S3 固件烧录", font=("Microsoft YaHei UI", 16, "bold")).pack(anchor="w", pady=(0, 14))
        port_row = ttk.Frame(frame); port_row.pack(fill="x", pady=4)
        ttk.Label(port_row, text="ESP32 串口", width=12).pack(side="left")
        self.port_box = ttk.Combobox(port_row, textvariable=self.port, state="readonly")
        self.port_box.pack(side="left", fill="x", expand=True)
        ttk.Button(port_row, text="刷新串口", command=self.refresh_ports).pack(side="left", padx=(8, 0))
        file_row = ttk.Frame(frame); file_row.pack(fill="x", pady=4)
        ttk.Label(file_row, text="固件包", width=12).pack(side="left")
        ttk.Entry(file_row, textvariable=self.package, state="readonly").pack(side="left", fill="x", expand=True)
        ttk.Button(file_row, text="选择固件包", command=self.choose_package).pack(side="left", padx=(8, 0))
        action_row = ttk.Frame(frame); action_row.pack(fill="x", pady=12)
        self.flash_button = ttk.Button(action_row, text="开始烧录", command=self.start_flash); self.flash_button.pack(side="right")
        self.version_button = ttk.Button(action_row, text="查询固件版本", command=self.start_version_query); self.version_button.pack(side="right", padx=(0, 8))
        ttk.Label(frame, textvariable=self.status).pack(anchor="w")
        ttk.Progressbar(frame, variable=self.progress, maximum=100, mode="determinate").pack(fill="x", pady=(6, 8))
        self.output = tk.Text(frame, height=16, state="disabled", font=("Consolas", 10)); self.output.pack(fill="both", expand=True)

    def refresh_ports(self) -> None:
        labels = [f"{device} - {description}" for device, description in find_ports()]
        previous = self.port.get()
        self.port_box["values"] = labels
        if labels:
            self.port.set(previous if previous in labels else "")
            self.status.set(f"发现 {len(labels)} 个串口，请手动选择 ESP32 串口")
        else:
            self.port.set(""); self.status.set("未发现串口，请连接 ESP32 后刷新")

    def choose_package(self) -> None:
        path = filedialog.askopenfilename(title="选择固件包", filetypes=[("固件包", "*.zip")])
        if path: self.package.set(path)

    def _selected_port(self) -> str:
        return self.port.get().strip().split()[0]

    def _set_busy(self, busy: bool) -> None:
        self.flash_button.state(["disabled"] if busy else ["!disabled"])
        self.version_button.state(["disabled"] if busy else ["!disabled"])

    def start_flash(self) -> None:
        if not self.port.get() or not self.package.get():
            messagebox.showerror(WINDOW_TITLE, "请先选择 ESP32 串口和固件包"); return
        self._set_busy(True); self.progress.set(0); self.status.set("正在连接并烧录，请等待…")
        threading.Thread(target=self._flash, daemon=True).start()

    def start_version_query(self) -> None:
        if not self.port.get():
            messagebox.showerror(WINDOW_TITLE, "请先选择 ESP32 串口"); return
        self._set_busy(True); self.status.set("正在查询固件版本…")
        threading.Thread(target=self._query_version, daemon=True).start()

    def _flash(self) -> None:
        try:
            manifest, files = load_firmware_package(self.package.get()); port = self._selected_port()
            identity = port_identity(port)
            command = ["--chip", manifest["chip"], "--port", port, "--baud", "115200", "write-flash"]
            settings = manifest.get("flashSettings", {})
            command.extend(["--flash_mode", settings.get("mode", "dio"), "--flash_freq", settings.get("frequency", "80m"), "--flash_size", settings.get("size", "16MB")])
            root = tempfile.mkdtemp(prefix="esp32-flash-")
            flash_completed = False
            try:
                for item in manifest["flashFiles"]:
                    target = Path(root, item["path"]); target.write_bytes(files[item["path"]]); command.extend([item["address"], str(target)])
                self.events.put(("log", f"固件：{manifest['version']}\n串口：{port}\n波特率：115200\n"))
                final_port = run_esptool_with_retries(command, port, identity, self.events)
                if final_port != port:
                    self.events.put(("log", f"设备重连后串口已变更：{port} → {final_port}\n"))
                flash_completed = True
            finally:
                cleaned, cleanup_error = cleanup_flash_directory(root)
                if not cleaned:
                    self.events.put(("log", f"提示：固件烧录已结束，但临时文件暂被 Windows 占用，将由系统稍后清理。{cleanup_error}\n"))
            if not flash_completed:
                raise RuntimeError("esptool 未完成固件烧录")
            self.events.put(("progress", 100)); self.events.put(("success", f"烧录成功：{manifest['version']}（100%）"))
        except Exception as exc:
            self.events.put(("error", f"烧录失败：{exc}"))

    def _query_version(self) -> None:
        try:
            with serial.Serial(self._selected_port(), 115200, timeout=0.25, write_timeout=2, dsrdtr=False, rtscts=False) as conn:
                conn.dtr = conn.rts = False; conn.reset_input_buffer(); deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    conn.write(b'{"command":"hello"}\n'); conn.flush(); wait_until = time.monotonic() + 0.8
                    while time.monotonic() < wait_until:
                        raw = conn.readline()
                        try: reply = json.loads(raw.decode("utf-8", errors="replace").strip())
                        except (json.JSONDecodeError, UnicodeDecodeError): continue
                        if isinstance(reply, dict) and reply.get("type") == "hello":
                            self.events.put(("version", f"当前固件版本：{reply.get('version') or '未知'}")); return
            raise TimeoutError("8 秒内未收到固件 hello，请确认已烧录性能固件")
        except Exception as exc:
            self.events.put(("error", f"查询版本失败：{exc}"))

    def _append(self, text: str) -> None:
        self.output.configure(state="normal"); self.output.insert("end", text); self.output.see("end"); self.output.configure(state="disabled")

    def _drain_events(self) -> None:
        while not self.events.empty():
            kind, text = self.events.get()
            if kind == "log": self._append(str(text))
            elif kind == "progress": self.progress.set(int(text)); self.status.set(f"正在连接并烧录，请等待… {int(text)}%")
            elif kind in {"success", "version"}:
                if kind == "success": self.progress.set(100)
                self.status.set(str(text)); self._set_busy(False); messagebox.showinfo(WINDOW_TITLE, str(text))
            else:
                self.status.set(str(text)); self._set_busy(False); messagebox.showerror(WINDOW_TITLE, str(text))
        self.after(100, self._drain_events)


if __name__ == "__main__": FirmwareFlasher().mainloop()
