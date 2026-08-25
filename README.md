# ESP32-S3 蓝牙性能固件

目标硬件：YD-ESP32-S3 N16R8，使用右侧 USB 对应的 UART0。固件只执行扫描、连接、服务发现、订阅通知、随机数认证、只读门状态查询、只读全部配置查询以及心跳帧，不包含开锁、落锁、重启、重置或升级命令。

板载状态灯使用 GPIO48 的单颗 WS2812：测试执行中为蓝色，阈值判定成功为绿色，失败或停止为红色；`led` 命令支持 `yellow`/`green`/`red`/`blue`/`off`。

## 构建和烧录

## 免安装烧录包

固件发布包按版本命名，例如 `ESP32_BLE_1.0.3.zip`。烧录工具独立保留在 `release/ESP32_Flasher/`，无需随每次固件升级重新打包。目标电脑无需安装 Python、ESP-IDF 或测试平台：插入 ESP32，选择 COM 口、选择 `.zip`，即可烧录。

烧录工具不会默认选择串口，必须由使用者手动确认目标设备。烧录时若串口短暂断流，会按 USB 硬件标识重新识别端口并自动重试，最多共 3 次。工具会在独立临时目录解压固件；Windows 短暂占用临时 BIN 文件时会自动重试清理，清理失败只保留提示，不会把已经完成的烧录误报为失败。

发布构建者执行：

```powershell
.\tools\build_release.ps1
```

该命令只生成烧录工具和固件包，不会连接或烧录任何设备。

在 ESP-IDF 终端执行：

`flash.ps1` 会自动寻找并加载本机 ESP-IDF，不需要先手工打开 ESP-IDF 终端。其他电脑安装 ESP-IDF 后同样可用；若未自动找到，传入 `-IdfPath` 即可。
若检测到构建缓存来自另一套 Python/ESP-IDF，它会自动执行 `fullclean` 后重新构建。

首次构建或改过 ESP-IDF 配置时执行：

```powershell
idf.py set-target esp32s3
idf.py build
```

日常烧录（已构建）只需一条命令：

```powershell
idf.py -p COM3 flash
```

也可以一条命令完成构建并烧录：

```powershell
idf.py -p COM3 build flash
```

项目根目录还提供了固定默认 `COM3` 的快捷命令：

```powershell
.\flash.ps1
```

串口不同可指定：`.\flash.ps1 -Port COM5`。

如 ESP-IDF 安装在非默认目录，指定其目录：`.\flash.ps1 -IdfPath 'D:\Espressif\esp-idf'`。

烧录后在工具的“蓝牙性能”页面选择 COM3，波特率使用 115200，先点击“连接 ESP32”，再开始具体测试。

电脑和固件使用 JSON Lines 串口协议。认证秘钥只保存在运行内存，测试结束后清零，不写入日志和报告。

## 测试类型

- `timing`：扫描、连接、服务发现、订阅通知、认证分阶段计时；不发送额外业务查询。
- `stability`：保持连接并周期心跳、采样 RSSI，支持自动重连。
- `cycle`：执行多轮扫描、连接、服务发现、订阅通知、认证、查询和主动断开。
- `stress`：只读全部配置查询阶梯加压。
