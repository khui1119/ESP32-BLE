from __future__ import annotations

from pathlib import Path
from queue import Queue
from types import SimpleNamespace

from tools import firmware_flasher


def test_cleanup_flash_directory_retries_windows_file_lock(tmp_path: Path, monkeypatch):
    target = tmp_path / "esp32-flash-test"
    target.mkdir()
    (target / "bootloader.bin").write_bytes(b"boot")
    real_rmtree = firmware_flasher.shutil.rmtree
    calls = 0

    def locked_twice(path):
        nonlocal calls
        calls += 1
        if calls < 3:
            raise PermissionError(32, "file is in use", str(Path(path) / "bootloader.bin"))
        real_rmtree(path)

    monkeypatch.setattr(firmware_flasher.shutil, "rmtree", locked_twice)

    cleaned, error = firmware_flasher.cleanup_flash_directory(target, attempts=3, delay_seconds=0)

    assert cleaned is True
    assert error == ""
    assert calls == 3
    assert not target.exists()


def test_cleanup_flash_directory_lock_is_non_fatal(tmp_path: Path, monkeypatch):
    target = tmp_path / "esp32-flash-test"
    target.mkdir()

    def always_locked(path):
        raise PermissionError(32, "file is in use", str(Path(path) / "bootloader.bin"))

    monkeypatch.setattr(firmware_flasher.shutil, "rmtree", always_locked)

    cleaned, error = firmware_flasher.cleanup_flash_directory(target, attempts=2, delay_seconds=0)

    assert cleaned is False
    assert "bootloader.bin" in error


def test_refresh_ports_requires_explicit_user_selection(monkeypatch):
    class Variable:
        def __init__(self, value=""): self.value = value
        def get(self): return self.value
        def set(self, value): self.value = value

    flasher = object.__new__(firmware_flasher.FirmwareFlasher)
    flasher.port = Variable()
    flasher.status = Variable()
    flasher.port_box = {}
    monkeypatch.setattr(firmware_flasher, "find_ports", lambda: [("COM5", "Other"), ("COM3", "ESP32")])

    flasher.refresh_ports()

    assert flasher.port.get() == ""
    assert flasher.port_box["values"] == ["COM5 - Other", "COM3 - ESP32"]
    assert "手动选择" in flasher.status.get()


def test_matching_port_follows_same_usb_device_after_com_number_changes(monkeypatch):
    ports = [SimpleNamespace(device="COM8", vid=0x0403, pid=0x6001, serial_number="ESP32-A")]
    monkeypatch.setattr(firmware_flasher.list_ports, "comports", lambda: ports)

    assert firmware_flasher.matching_port((0x0403, 0x6001, "ESP32-A"), "COM3") == "COM8"


def test_esptool_retries_transient_serial_disconnect(monkeypatch):
    calls: list[str] = []
    events: Queue = Queue()

    def flaky(command):
        calls.append(command[command.index("--port") + 1])
        if len(calls) == 1:
            raise RuntimeError("No more data to read from the serial port")
        if len(calls) == 2:
            raise RuntimeError("Response doesn't match request")

    monkeypatch.setattr(firmware_flasher, "wait_for_matching_port", lambda *_args, **_kwargs: "COM3")

    final_port = firmware_flasher.run_esptool_with_retries(
        ["--chip", "esp32s3", "--port", "COM3", "write-flash"],
        "COM3", (0x0403, 0x6001, "ESP32-A"), events,
        flash_main=flaky, attempts=3, retry_delay_seconds=0,
    )

    assert final_port == "COM3"
    assert calls == ["COM3", "COM3", "COM3"]
    logs = "".join(str(value) for kind, value in list(events.queue) if kind == "log")
    assert "第 1 次烧录串口中断" in logs
    assert "第 2 次烧录串口中断" in logs
