# ESP32-S3 BLE 性能固件串口协议

本文档说明 ESP32-S3 BLE 性能固件与电脑端、串口工具之间的 JSON Lines 协议。固件仅用于测试海外锁的 BLE 连接和只读通信性能。

## 1. 范围与安全边界

固件只会执行以下 BLE 操作：

- 扫描目标锁广播。
- 建立 BLE 连接。
- 发现 SmartLock 服务、特征和 CCCD 描述符。
- 订阅 Notify/Indicate。
- 获取随机数并执行 AES-128 认证。
- 发送只读门状态查询、只读全部配置查询或心跳帧，并等待回复。
- 测试结束或停止时主动断开 BLE 连接。

固件**不会**发送开锁、落锁、重启、恢复出厂、升级或其他写业务命令。认证密钥仅保存在 ESP32 运行内存；测试任务结束后会清零，固件不会把密钥写入日志、串口返回或存储。

## 2. 串口连接与报文规则

| 项目 | 值 |
| --- | --- |
| 硬件接口 | YD-ESP32-S3 右侧 USB（UART0） |
| Windows 端口 | 以设备管理器识别的 COM 口为准，例如 `COM3` |
| 波特率 | `115200` |
| 格式 | 8N1、无流控 |
| 编码 | UTF-8 |
| 报文格式 | 一行一个 JSON 对象（JSON Lines） |

建议串口工具每条命令末尾添加 `LF`（`\n`）。为兼容未自动附加换行的串口工具，固件收到完整 JSON 对象结尾 `}` 也会立即解析。

主机发送 JSON，固件返回 JSON。每条 `run` 测试事件均包含与请求相同的 `id`，电脑端或串口工具可据此关联一次测试会话。

## 3. 快速自测

1. 选择 ESP32 对应 COM 口，按上表设置 `115200/8N1`，打开串口。
2. 上电或复位后，固件会主动输出一次 `hello`。
3. 发送 `{"command":"hello"}`，应立即再收到一条 `type=hello`。
4. 发送一个 `led` 命令，确认板载灯颜色和 `type=led` 回应一致。
5. 将示例中的 `target` 和 `authKeyHex` 替换为本次测试锁信息，再发送需要的 `run` 命令。

握手示例：

```json
{"command":"hello"}
```

典型返回：

```json
{"type":"hello","firmware":"esp32-ble-performance","version":"ESP32_BLE_1.0.3","transport":"right-usb-uart0"}
```

## 4. 主机指令概览

| `command` | 作用 | 是否需要 `id` |
| --- | --- | --- |
| `hello` | 查询固件是否已启动、串口是否可收发 | 否 |
| `led` | 手工验证板载状态灯 | 否 |
| `run` | 启动一种 BLE 性能测试 | 是 |
| `stop` | 停止当前测试、取消扫描并断开连接 | 否 |

同一时间只能运行一项测试。收到上一项的最终 `type=result` 后，才可发送下一条 `run`；否则固件返回 `error`，错误码为 `-3`，且该错误携带**新 `run` 请求的 `id`**，便于电脑端按会话快速失败。

### 4.1 指示灯验证：`led`

```json
{"command":"led","color":"green"}
```

`color` 支持 `yellow`、`green`、`red`、`blue`、`off`。成功返回：

```json
{"type":"led","color":"green","status":"ok"}
```

测试运行时灯为**蓝色**；最终完成为绿色；失败或用户停止为红色；`off` 关闭所有灯光。平台点击“断开 ESP32”时会自动发送 `off` 并等待板端确认后再关闭串口。

### 4.2 停止测试：`stop`

```json
{"command":"stop"}
```

固件会立即标记停止、取消扫描、主动断开当前连接，先返回：

```json
{"type":"ack","id":"<当前测试id>","command":"stop"}
```

随后测试任务会返回最终 `result`，其 `status` 为 `stopped`。不要仅以 `ack` 作为测试已完全结束的依据。

## 5. 通用测试指令：`run`

所有性能测试都使用 `command="run"`。下面是共同字段：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `command` | string | 是 | 固定为 `run`。 |
| `id` | string | 是 | 本次会话唯一标识。建议使用 `ble-日期-序号`。最大 63 个字符。 |
| `testType` | string | 是 | `timing`、`stability`、`cycle` 或 `stress`。 |
| `target` | string | 是 | 锁广播中的 6 位 SN（例如 `8900B4`）或完整广播名称。最大 31 个字符。 |
| `authKeyHex` | string | 是 | 32 位十六进制字符，即 16 字节 AES-128 认证密钥。必须替换占位符。 |
| `scanTimeoutMs` | number | 否 | 单次扫描超时，单位 ms；默认 `10000`。 |
| `stageTimeoutMs` | number | 否 | 连接、服务发现、订阅、认证等单阶段超时，单位 ms；默认 `10000`。 |

`authKeyHex` 例：`0123456789ABCDEFFEDCBA9876543210`。该值仅为格式示例，不是可用密钥；请勿在共享截图、日志或版本库中写入真实密钥。

### 5.1 四种测试对比

| `testType` | 页面名称 | 测试目的 | 是否每轮断开 |
| --- | --- | --- | --- |
| `timing` | 蓝牙连接时长 | 分解扫描、连接、服务发现、订阅、认证耗时 | 是 |
| `stability` | 连接稳定性 | 保持短连接，周期心跳和 RSSI 采样，可自动重连 | 仅结束或异常时 |
| `cycle` | 循环连接断开 | 多轮完整连接流程，统计成功率与平均耗时 | 是 |
| `stress` | 蓝牙压测 | 保持连接，逐级缩短只读查询间隔 | 仅结束或掉线时 |

## 6. 蓝牙连接时长：`testType="timing"`

### 用途和执行流程

适合单独测“扫描发现”“建立连接”“服务发现”“订阅通知”“随机数认证”各阶段耗时。每一个样本都依次执行：

`扫描目标锁 → 连接与参数协商 → 服务/特征/CCCD 发现 → 订阅 Notify/Indicate → 随机数认证 → 主动断开`

多样本时，固件在两轮之间等待约 500 ms。每一成功样本产生一条 `sample`；最终 `summary.metrics` 为所有成功样本的平均值。失败样本会返回 `error`，但不会阻止后续样本继续尝试。

### 专用参数

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `samples` | number | `1` | 完整流程的样本数。建议首次使用 `1`，稳定后可设置 `10`、`30` 或 `100`。 |

### 完整示例

```json
{"command":"run","id":"ble-timing-001","testType":"timing","target":"8900B4","authKeyHex":"<替换为32位十六进制认证密钥>","samples":10,"scanTimeoutMs":10000,"stageTimeoutMs":10000}
```

### 关键返回字段

成功样本示例：

```json
{"type":"sample","id":"ble-timing-001","sample":1,"scanRssi":-56,"metrics":{"scanMs":321.50,"connectMs":85.10,"serviceMs":62.40,"notifyMs":18.20,"authMs":37.00,"totalMs":524.20}}
```

`metrics` 字段均为毫秒：

| 字段 | 含义 |
| --- | --- |
| `scanMs` | 从开始扫描到发现目标广播。 |
| `connectMs` | 从发起连接到建立连接。 |
| `serviceMs` | 发现 SmartLock 服务、特征和 CCCD 的耗时。 |
| `notifyMs` | 写入 CCCD、完成 Notify/Indicate 订阅的耗时。 |
| `authMs` | 获取随机数并完成认证的耗时。 |
| `totalMs` | 整个样本从扫描开始至认证完成的连接准备总耗时。 |

最终结果示例：

```json
{"type":"result","id":"ble-timing-001","status":"completed","summary":{"requested":10,"succeeded":10,"failed":0,"metrics":{"scanMs":310.20,"connectMs":83.40,"serviceMs":61.70,"notifyMs":18.00,"authMs":36.50,"totalMs":509.80}}}
```

## 7. 连接稳定性：`testType="stability"`

### 用途和执行流程

适合验证持续连接、短连接保活和信号波动。固件先完成一次完整连接与认证，然后在指定时长内：

- 按 `queryIntervalMs` 周期发送心跳帧保活，避免锁因长时间无通信断开。
- 按 `rssiIntervalMs` 读取当前连接 RSSI，并返回 `rssi` 事件。
- 检测到断连时记录断连次数；`autoReconnect=true` 时重新执行完整连接、发现、订阅、认证流程后继续。

首次连接完成后的心跳计为一次成功。固件不为每一次周期心跳单独输出 RTT；该测试的核心结果是心跳成功/失败、断线/重连和 RSSI 统计。

### 专用参数

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `durationSeconds` | number | `3600` | 测试持续时间，单位秒。 |
| `queryIntervalMs` | number | `5000` | 心跳帧间隔，单位 ms。建议小于锁 30 s 无通信断开阈值。 |
| `rssiIntervalMs` | number | `5000` | RSSI 采样间隔，单位 ms。 |
| `autoReconnect` | boolean | `true` | 是否在掉线后自动重连并继续测试。仅显式传 `false` 才关闭。 |

### 完整示例

```json
{"command":"run","id":"ble-stability-001","testType":"stability","target":"8900B4","authKeyHex":"<替换为32位十六进制认证密钥>","durationSeconds":600,"queryIntervalMs":5000,"rssiIntervalMs":5000,"autoReconnect":true,"scanTimeoutMs":10000,"stageTimeoutMs":10000}
```

RSSI 事件示例：

```json
{"type":"rssi","id":"ble-stability-001","value":-61}
```

最终结果示例：

```json
{"type":"result","id":"ble-stability-001","status":"completed","summary":{"querySucceeded":121,"queryFailed":0,"failureRate":0.0,"disconnects":0,"reconnects":0,"rssiSamples":120,"rssiMin":-67,"rssiAverage":-60.35,"rssiMax":-54}}
```

| 字段 | 含义 |
| --- | --- |
| `querySucceeded` / `queryFailed` | 心跳成功/失败次数；成功数包含首次连接流程中的心跳。 |
| `failureRate` | 心跳失败率，百分比。 |
| `disconnects` / `reconnects` | 测试期间发现断连次数/自动重连成功次数。 |
| `rssiSamples` | 成功读取 RSSI 的样本数。 |
| `rssiMin` / `rssiAverage` / `rssiMax` | RSSI 最小、平均、最大值，单位 dBm；没有有效 RSSI 样本时这三项不会出现。 |

## 8. 循环连接断开：`testType="cycle"`

### 用途和执行流程

适合测重复扫描、连接与断开的成功率，观察多轮后是否出现资源释放或配对状态异常。每一轮都执行完整流程：

`扫描 → 连接 → 服务/特征/CCCD 发现 → 订阅 → 认证 → 只读查询 → 主动断开 → 冷却等待`

一轮失败时，固件会在该轮内最多额外尝试 `retries` 次。无论成功或失败，都会断开后再进入下一轮。每一成功轮次返回一条 `sample`，最终 `averageMetrics` 是全部成功轮次的平均耗时。

### 专用参数

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cycles` | number | `100` | 要执行的完整连接/断开轮数。 |
| `cooldownMs` | number | `1000` | 每轮断开后的等待时间，单位 ms；设为 `0` 表示不额外等待。 |
| `retries` | number | `0` | 单轮首次失败后额外重试次数。例如 `1` 表示该轮最多尝试两次。 |

### 完整示例

```json
{"command":"run","id":"ble-cycle-001","testType":"cycle","target":"8900B4","authKeyHex":"<替换为32位十六进制认证密钥>","cycles":100,"cooldownMs":1000,"retries":1,"scanTimeoutMs":10000,"stageTimeoutMs":10000}
```

最终结果示例：

```json
{"type":"result","id":"ble-cycle-001","status":"completed","summary":{"requested":100,"succeeded":99,"failed":1,"averageMetrics":{"scanMs":305.80,"connectMs":84.20,"serviceMs":62.10,"notifyMs":18.50,"authMs":36.80,"totalMs":507.40}}}
```

其中 `requested`、`succeeded`、`failed` 分别为请求轮数、最终成功轮数和最终失败轮数；`averageMetrics` 字段含义与第 6 节 `metrics` 相同，单位均为 ms。

## 9. 蓝牙压测：`testType="stress"`

### 用途和执行流程

用于在保持已认证连接的情况下，逐步提高业务命令频率，观察 RTT、失败率与掉线。固件先完成一次完整连接和认证，然后：

1. 按 `startIntervalMs` 执行连续全部配置查询。
2. 每累计 `stepEvery` 次查询，将发送间隔减半。
3. 间隔不低于 `minIntervalMs`；到达最小间隔后保持该频率直至持续时长结束。
4. 达到 `durationSeconds`、检测到掉线或收到 `stop` 后结束。

压测不会自动重连；连接丢失时最终状态为 `failed`。初始完整连接流程中的查询也计入 `querySucceeded` 和 RTT 统计。到达最小间隔时，`load-step` 事件会额外包含 `"minReached":true`。

### 专用参数

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `durationSeconds` | number | `3600` | 压测持续时间，单位秒。 |
| `startIntervalMs` | number | `2000` | 初始查询间隔，单位 ms。 |
| `minIntervalMs` | number | `250` | 最小查询间隔，单位 ms。 |
| `stepEvery` | number | `100` | 每完成多少次查询后把当前间隔减半；`0` 表示不升压。 |

### 完整示例

```json
{"command":"run","id":"ble-stress-001","testType":"stress","target":"8900B4","authKeyHex":"<替换为32位十六进制认证密钥>","durationSeconds":300,"startIntervalMs":2000,"minIntervalMs":250,"stepEvery":100,"scanTimeoutMs":10000,"stageTimeoutMs":10000}
```

加压事件示例：

```json
{"type":"load-step","id":"ble-stress-001","intervalMs":1000}
```

最终结果示例：

```json
{"type":"result","id":"ble-stress-001","status":"completed","summary":{"querySucceeded":321,"queryFailed":2,"lossPercent":0.62,"averageRttMs":24.16,"maxRttMs":81.90,"finalIntervalMs":250,"connectionLost":false}}
```

| 字段 | 含义 |
| --- | --- |
| `querySucceeded` / `queryFailed` | 只读查询成功/失败次数。 |
| `lossPercent` | 查询失败率，百分比。 |
| `averageRttMs` / `maxRttMs` | 成功查询的平均/最大 RTT，单位 ms。 |
| `finalIntervalMs` | 结束时实际查询间隔，单位 ms。 |
| `connectionLost` | `true` 表示连接在非用户停止的情况下丢失。 |

## 10. 固件返回事件

所有事件均为单行 JSON。除开机时主动输出的 `hello` 外，测试有关事件均带请求的 `id`。

| `type` | 出现时机 | 主要字段 |
| --- | --- | --- |
| `hello` | 固件启动完成，或收到 `hello` | `firmware`、`version`、`transport` |
| `led` | 手工灯光命令成功 | `color`、`status` |
| `ack` | 收到 `stop` | `command` |
| `progress` | 进入完整连接流程的一个阶段 | `stage`、`message` |
| `sample` | 计时/循环的成功样本，或稳定性/压测的首次连接完成 | `sample`、`scanRssi`、`metrics` |
| `rssi` | 稳定性测试读取到 RSSI | `value` |
| `load-step` | 压测查询间隔下调；到达最小间隔时附带 `"minReached":true` | `intervalMs` |
| `error` | 命令或测试步骤出错 | `message`、`code` |
| `result` | 测试最终结束 | `status`、`summary` |

`progress.stage` 取值和含义：

| 值 | 含义 |
| --- | --- |
| `scan` | 开始扫描目标锁；扫描超过 2 秒仍未匹配时会每 2 秒输出一次「扫描中，尚未匹配到目标锁」。 |
| `connect` | 已发现目标，正在发起连接。 |
| `service` | 发现 SmartLock 服务、特征和 CCCD。 |
| `notify` | 订阅 Notify/Indicate。 |
| `auth` | 获取随机数并执行认证。 |
| `query` | 执行只读门状态查询。 |

`result.status` 的取值：

| 值 | 含义 |
| --- | --- |
| `completed` | 测试按自身规则正常结束；循环/计时允许部分样本失败，只要至少有一轮成功即为 `completed`。 |
| `failed` | 初始连接失败、所有计时/循环样本失败，或压测检测到非用户主动掉线。 |
| `stopped` | 收到 `stop` 后主动结束。 |

## 11. 常见错误与排查

| `code` | 含义 | 建议排查 |
| --- | --- | --- |
| `-1` | 串口命令不是有效 JSON | 检查引号、逗号、花括号和编码。 |
| `-2` | 不支持的串口命令 | 仅使用 `hello`、`led`、`run`、`stop`。 |
| `-3` | 已有测试正在运行 | 等待该测试的 `result`，或发送 `stop` 后等待 `result`。 |
| `-4` | `run` 参数错误 | 检查共同必填字段、`testType` 和 32 位十六进制密钥。 |
| `-5` | 创建测试任务失败 | 重启 ESP32 后重试；如持续出现，保留串口日志排查。 |
| `-6` | 串口命令超出长度 | 一次只发送一条精简 JSON 命令。 |
| `-7` | LED 颜色不支持 | 使用 `yellow`、`green`、`red`、`blue` 或 `off`。 |

BLE 连接、扫描、服务发现、订阅、认证或只读查询失败时，也会返回底层 BLE 错误码。此时应同时保存紧邻的 `progress`、`error` 和最终 `result`，以定位失败阶段；不要把认证密钥一并保存到日志或工单中。
