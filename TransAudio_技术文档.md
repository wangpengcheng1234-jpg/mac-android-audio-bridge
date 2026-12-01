# TransAudio 技术文档

> 版本 2.19 · macOS 14+ · Apple Silicon (arm64)
> 本文基于当前源码撰写，覆盖核心功能、界面实现与技术路线。

---

## 目录

1. [产品概览](#一产品概览)
2. [核心功能](#二核心功能)
3. [界面外观与实现](#三界面外观与实现)
4. [技术路线](#四技术路线)
5. [线程与并发模型](#五线程与并发模型)
6. [构建与打包](#六构建与打包)
7. [已知限制与设计取舍](#七已知限制与设计取舍)
8. [源码文件清单](#八源码文件清单)

---

## 一、产品概览

TransAudio 是一个 macOS 桌面 App，把 Android 手机/平板的**系统级音频**通过 ADB 实时送到 Mac 的默认输出设备播放。

与常见的「蓝牙接收器」方案不同，它走的是 **scrcpy 音频通道**：在设备端用 Android 的 `REMOTE_SUBMIX` 抓取系统混音输出，编码后经 ADB 传回 Mac，解码为原始 PCM 后交给 CoreAudio 播放。

**关键特征**

- 不需要手机装 App，只需要开启 USB 调试
- 支持 USB 与 Wi-Fi 两种通道，且支持「USB 一键开通无线」
- 音频是系统级采集：微信语音、游戏、视频声音都能送过来
- 不传输视频画面，只有音频

---

## 二、核心功能

### 2.1 设备发现与连接

| 能力 | 说明 |
|---|---|
| USB 设备枚举 | 解析 `adb devices` 输出，序列号不含 `:` 即视为 USB |
| 无线设备发现 | 局域网扫描 + 已连接的 `ip:5555` 设备 |
| USB 一键开无线 | USB 连着时读取手机 Wi-Fi IP，点击后执行 `adb tcpip 5555` 并轮询等待就绪 |
| 手动 IP | 提供手动输入卡片，应对扫描不到的设备 |
| 自动刷新 | 每 4 秒重扫设备列表，插拔 USB / 切热点无需手动点 |

设备模型（[DeviceStrip.swift](scripts/DeviceStrip.swift)）：

```swift
enum DeviceKind {
    case usb                // adb devices 里的 USB 设备（序列号不含 ":"）
    case wifiConnected      // 已连接的无线设备（含 ":"）
    case wifiDiscovered     // 局域网扫描到、尚未 adb connect
    case wifiViaUSB         // USB 连着时读到手机 Wi-Fi IP，可一键开通无线
    case manual             // 「手动输入 IP」卡片

    var badgeColor: NSColor {
        switch self {
        case .usb:            return C_MAGENTA
        case .wifiConnected:  return C_CYAN
        case .wifiDiscovered: return C_BLUE
        case .wifiViaUSB:     return C_GREEN
        case .manual:         return C_YELLOW
        }
    }
}
```

### 2.2 音频桥接

- 四种编码：`opus`（Wi-Fi 默认）/ `aac` / `flac` / `raw`（USB 默认）
- 码率档位：96K / 128K（默认）/ 192K / 256K / 320K
- 选中 USB 设备时自动把编码切到 `raw`（省掉编码器定帧延迟，1536 Kbps 对 USB 无压力）；选中 Wi-Fi 设备时若编码仍是 `raw` 则切回 `opus`。手动选过 `aac` / `flac` 的场景不会被覆盖
- 两种引擎：**Native**（`scrcpy-coreaudio`，音频专用分支）与 **Legacy**（官方 scrcpy）
- 桥接期间把 Mac 默认输出设为手机音频的播放目标，会话结束自动恢复手机本地音量

### 2.3 缓冲与延迟控制

设置项 `Buffer` 提供 7 档：

| 档位 | 行为 |
|---|---|
| Auto | 启动前实测网络抖动，自动选最低可用缓冲；持续监控并动态下探/抬高。USB 从 30 ms 起、稳定窗口 12 秒，约 24 秒收敛到 24 ms；Wi-Fi 从 ping 估算值起、稳定窗口 60 秒 |
| 25 / 50 / 100 / 200 / 350 / 500 ms | 固定缓冲，不自动调整。25 ms 是有线专用极限档，只比一个 opus 包间隔多 5 ms 余量 |
| 视频 | 固定 350ms，禁用自动下探，优先稳定 |

### 2.4 状态监控

- **运行时长**、**累计接收字节数**
- **Mac 输出音量**（实时读取系统音量，带音量条）
- **手机媒体音量**（推送通道实时同步）
- **网络延迟**：ICMP ping 实测往返（不是应用层估算）
- **AWDL 状态**：Apple Wireless Direct Link 会周期性抢占 Wi-Fi，是无线卡顿的常见原因
- **输出设备跟随**：监听默认输出设备变化，引擎被系统停掉后自动重绑重启

### 2.5 健壮性

| 机制 | 作用 |
|---|---|
| 心跳探测 | 优先用 PCM 字节增长判断活性，每 5 秒一次；仅当无数据时才用 adb 兜底 |
| 断线自动重连 | 会话异常结束后自动重试 |
| 暂停等待态 | 手机脱离局域网时进入 `PAUSED`，主按钮变 `↻ 重试`，不弹模态窗 |
| 崩溃日志 | 信号安全的崩溃捕获，保留最近 30 条，可用 atos 符号化 |
| 充电不休眠 | 桥接中且接通电源时持有 `IOPMAssertion`，阻止系统空闲休眠 |

---

## 三、界面外观与实现

### 3.1 设计语言

界面采用 **SpyBlue** 风格：深色底 + 等宽字体 + 细描边面板，视觉上是「终端仪表盘」而非标准 macOS 表单。

全部 UI 用 **AppKit 代码构建**，没有 XIB / Storyboard / SwiftUI。

```swift
// 配色（Main.swift）
let C_BG      = NSColor(calibratedRed: 0.039, green: 0.043, blue: 0.059, alpha: 1)
let C_CYAN    = NSColor(calibratedRed: 0.00,  green: 0.84,  blue: 1.00, alpha: 1)
let C_BORDER  = NSColor(calibratedWhite: 0.42, alpha: 1)
let C_DIM     = NSColor(calibratedWhite: 0.58, alpha: 1)
let C_WHITE   = NSColor(calibratedWhite: 0.95, alpha: 1)
let C_MAGENTA = NSColor(calibratedRed: 1.00, green: 0.35, blue: 0.85, alpha: 1)
let C_GREEN   = NSColor(calibratedRed: 0.25, green: 0.95, blue: 0.42, alpha: 1)
let C_YELLOW  = NSColor(calibratedRed: 1.00, green: 0.84, blue: 0.25, alpha: 1)
let C_RED     = NSColor(calibratedRed: 1.00, green: 0.33, blue: 0.33, alpha: 1)
let C_BLUE    = NSColor(calibratedRed: 0.42, green: 0.62, blue: 1.00, alpha: 1)

func mono(_ size: CGFloat, _ weight: NSFont.Weight = .regular) -> NSFont {
    NSFont.monospacedSystemFont(ofSize: size, weight: weight)
}
```

窗口强制深色外观，避免跟随系统浅色模式破坏配色：

```swift
window.appearance = NSAppearance(named: .darkAqua)
window.backgroundColor = C_BG
```

### 3.2 布局结构

窗口固定 **660 × 618**，不允许调整大小（`styleMask` 只有 `.titled / .closable / .miniaturizable`）。

```
┌──────────────────────────────────────────────────────┐
│  SpyBlue · MAC AUDIO BRIDGE                  (52pt)  │  ← header，青色描边
├──────────────────────────────┬───────────────────────┤
│  System Info                 │  Performance & Levels │  ← 双面板，各 50%，高 240pt
│  Target Device:  ...         │  Mac Volume:          │
│  Bridge Status:  ...         │   [██████░░] 62%  📱70│
│  Transport:      ...         │  Output Device:       │
│  Codec:          ...         │   MacBook Pro 扬声器   │
│  Uptime:         ...         │  Network Latency:     │
│  Data Received:  ...         │   12 ms   AWDL: off   │
├──────────────────────────────┴───────────────────────┤
│  Buffer:[Auto▾] Bitrate:[128K▾] Codec:[opus▾] ...    │  ← 设置行，24pt
│  ☐ 充电中桥接时阻止 Mac 休眠                          │  ← 18pt
│  ┌──────┐ ┌──────┐ ┌──────┐ ┌──────┐                 │  ← 设备卡片条，横向滚动
│  │ USB  │ │WI-FI │ │WI-FI │ │ 手动 │                 │
│  └──────┘ └──────┘ └──────┘ └──────┘                 │
│  [        ▶ START BRIDGE        ]                    │  ← 主按钮，38pt
│  关闭窗口即安全断开（自动恢复手机声音）…        (40pt) │  ← footer，黄色描边
└──────────────────────────────────────────────────────┘
```

垂直约束链（Auto Layout，非 frame 计算）：

```swift
header.topAnchor       == root.topAnchor + 16
panelsRow.topAnchor    == header.bottomAnchor + 14
panelsRow.heightAnchor == 240
settingsRow.topAnchor  == panelsRow.bottomAnchor + 12
noSleepBtn.topAnchor   == settingsRow.bottomAnchor + 8
deviceStrip.topAnchor  == noSleepBtn.bottomAnchor + 8
actionButton.topAnchor == deviceStrip.bottomAnchor
footer.topAnchor       == actionButton.bottomAnchor + 12
footer.bottomAnchor    == root.bottomAnchor - 16
```

**注意**：`panelsRow.heightAnchor == 240` 是固定值，因此「窗口异常变长」类问题只会来自**内部控件把父容器撑大**。为此所有 value 标签都加了双重防护：

```swift
// keyRow 内：限制为单行，长文本截断而非换行撑高
value.maximumNumberOfLines = 1

// buildWindow 内：降低水平压缩阻力，允许被压缩成 …
for v in [deviceValue, statusValue, transportValue, codecValue, uptimeValue, dataValue] {
    v.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
}
```

### 3.3 描边面板 PanelView

仿照 Python `rich.Panel` 的标题压线效果：标题文字下方用背景色填充一小块，形成「文字打断边框」的视觉。

```swift
class PanelView: NSView {
    var title: String = ""
    var borderColor: NSColor = C_BORDER
    /// 标题右侧有文字时必须关闭延伸线，否则会穿过文字
    var showsTitleRule: Bool = true

    override func draw(_ dirtyRect: NSRect) {
        let r = bounds.insetBy(dx: 0.5, dy: 0.5)   // 0.5 偏移让 1px 线对齐像素
        let path = NSBezierPath(roundedRect: r, xRadius: 4, yRadius: 4)
        borderColor.setStroke()
        path.lineWidth = 1
        path.stroke()

        if !title.isEmpty {
            let attrs: [NSAttributedString.Key: Any] = [
                .font: mono(11, .medium),
                .foregroundColor: borderColor
            ]
            let size = title.size(withAttributes: attrs)
            let titleRect = NSRect(x: 12, y: bounds.height - size.height - 8,
                                   width: size.width, height: size.height)
            C_BG.setFill()
            titleRect.insetBy(dx: -4, dy: 0).fill()     // 用底色「挖掉」边框
            title.draw(at: titleRect.origin, withAttributes: attrs)

            if showsTitleRule {
                let line = NSBezierPath()
                line.move(to: NSPoint(x: 12 + size.width + 8, y: bounds.height - 14))
                line.line(to: NSPoint(x: bounds.width - 12, y: bounds.height - 14))
                borderColor.withAlphaComponent(0.45).setStroke()
                line.lineWidth = 1
                line.stroke()
            }
        }
    }
}
```

### 3.4 键值行 keyRow

左列固定 132pt 宽，保证冒号对齐；右列是外部传入的 `NSTextField`，由数据刷新逻辑直接改 `stringValue`。

```swift
func keyRow(_ key: String, _ value: NSTextField) -> NSStackView {
    let k = textLabel(key, color: C_DIM, size: 12)
    k.widthAnchor.constraint(equalToConstant: 132).isActive = true
    value.maximumNumberOfLines = 1
    let row = NSStackView(views: [k, value])
    ...
}
```

键名里的空格是有意为之（`"Target Device: "`、`"Transport:     "`），用等宽字体的空格做对齐，而不是额外的布局容器。

### 3.5 设备卡片

每张卡片固定 **148 × 58**，圆角 8，选中时绿色描边 + 淡绿底，并带过渡动画。

```swift
final class DeviceCard: NSButton {
    let device: FoundDevice
    private let badgeLabel = NSTextField(labelWithString: "")   // USB / WI-FI 徽标
    private let titleLabel = NSTextField(labelWithString: "")   // IP 或序列号
    private let stateLabel = NSTextField(labelWithString: "")   // 状态副标题

    var isSelectedDevice = false {
        didSet { animateSelection() }
    }

    init(device: FoundDevice) {
        ...
        layer?.cornerRadius = 8
        layer?.borderWidth = 1.5
        widthAnchor.constraint(equalToConstant: 148).isActive = true
        heightAnchor.constraint(equalToConstant: 58).isActive = true
    }
}
```

三个回调把选择与连接动作交回主控制器：

```swift
deviceStrip.onSelect        = { [weak self] dev in self?.handleDeviceSelect(dev) }
deviceStrip.onManualConnect = { [weak self] ip  in self?.handleManualIP(ip) }
deviceStrip.onRescan        = { [weak self] in self?.refreshDeviceList() }
```

### 3.6 主按钮与状态机

主按钮文案随会话状态变化，初始为禁用态：

| 状态 | 文案 | 可点 |
|---|---|---|
| 未选设备 | 请先在上方选择设备 | 否 |
| 空闲 | ▶ START BRIDGE | 是 |
| 连接中 | CONNECTING… | 否 |
| 桥接中 | ■ STOP | 是 |
| 重连中 | RECONNECTING… | 否 |
| 暂停等待 | ↻ 重试 | 是 |

```swift
actionButton.bezelStyle = .rounded
actionButton.font = mono(13, .bold)
actionButton.bezelColor = NSColor(calibratedRed: 0.10, green: 0.55, blue: 0.32, alpha: 1)
actionButton.contentTintColor = .white
actionButton.heightAnchor.constraint(equalToConstant: 38).isActive = true
```

---

## 四、技术路线

### 4.1 总体数据流

```
┌─ Android 设备 ────────────────────────────────┐
│  AudioRecord (REMOTE_SUBMIX)  系统级混音采集   │
│         ↓                                     │
│  Opus / AAC / FLAC 编码器                     │
│         ↓                                     │
│  scrcpy-server (已打补丁：新增音量推送)        │
│         ├── 音频流 ──────────────┐            │
│         └── VolumeWatcher ───┐   │            │
└──────────────────────────────┼───┼────────────┘
                               │   │
                    ADB forward│   │ADB forward
                               │   │
┌─ macOS ──────────────────────┼───┼─────────────┐
│  scrcpy / scrcpy-coreaudio   │   │             │
│   （解码为 PCM）              │   │             │
│         ↓ AF_UNIX socket     │   │             │
│  CoreAudioPlayer             │   │             │
│   ├─ readConnection 线程 ◄───┘   │             │
│   │    └─ pcm_ring_write_interleaved           │
│   │                                            │
│   └─ AVAudioSourceNode 渲染回调                │
│        └─ pcm_ring_render ──► AVAudioEngine    │
│                                └─► 默认输出设备 │
│                                              │
│  Main.swift ◄────────────────────────────────┘
│   （音量推送独立 socket，不经过音频通道）        │
└───────────────────────────────────────────────┘
```

**关键设计决策**：音量同步走**独立 socket**，不复用音频通道。这样推送过程完全不触碰音频数据路径，不会因控制流量影响音频时序。

### 4.2 ADB 托管：解决本地网络权限

这是 macOS 上最隐蔽的坑。`adb` 默认以 fork-server 守护进程运行，而 macOS 会把这种后台守护进程判定为「无本地网络权限」，导致 `adb connect` 一律返回 **`No route to host`**。

解决方案：由 App 自己托管 adb server 子进程，权限随 App 生效。

```swift
// 先关掉可能存在的守护进程，否则 5037 被占用，nodaemon 起不来
kill.arguments = ["kill-server"]
...
server.arguments = ["-L", "tcp:5037", "nodaemon", "server"]
```

配套两处优化：

- **3 秒节流**：server 正常运行时提前 return；只有 server 不在时才走 kill/restart + 2 秒等待。否则每次 adb 调用都重复整套流程，把所有并发请求串行阻塞。
- **信号量等待**：`runADB` 早期用 `while p.isRunning { usleep(20_000) }` 忙等，50Hz 空转。改为 `DispatchSemaphore` 阻塞等待。

```swift
let done = DispatchSemaphore(value: 0)
p.terminationHandler = { _ in done.signal() }
do { try p.run() } catch { return "" }
if done.wait(timeout: .now() + timeout) == .timedOut {
    p.terminate()
    _ = done.wait(timeout: .now() + 0.3)
}
```

### 4.3 多设备命令必须带 `-s`

手机与平板同时连接时，不带 `-s` 的 adb 命令会直接失败：

```
adb: more than one device/emulator
```

曾导致 `cleanupPhoneServer()` 静默失效 → 旧 server 清不掉 → 一直占用 `REMOTE_SUBMIX` 音频路由 → 新会话 PCM socket 立刻 EOF → 自动重连 → 又清理失败的**死循环**。

所有设备相关命令现在都显式带 `-s <serial>`。

### 4.4 PCM 传输协议

`scrcpy-coreaudio` 通过 AF_UNIX socket 输出 PCM，头部 16 字节：

| 偏移 | 内容 |
|---|---|
| 0–3 | Magic `"ITRA"` |
| 4–7 | 协议版本 |
| 8–11 | 采样率（48000） |
| 12–15 | 声道数（2） |

之后是连续的 **Float32LE 交错立体声** 数据，每帧 8 字节（左 4 + 右 4）。

**协议里没有采集时间戳** —— 这是无法实现音画同步的根本原因。

### 4.5 C 环形缓冲

音频渲染回调是实时的，不能在 Swift 里做内存分配或加锁，所以环形缓冲用 C11 实现，通过 Bridging Header 暴露给 Swift。

**基本参数**

- 容量：48000 帧 = 1 秒
- 目标缓冲：20–500 ms 可调（上限被 `capacity / 2` 钳制）
- 位置用 **Q32 定点数** 表示，整数部分是帧索引，小数部分用于亚帧插值

**四个状态**

```
Priming → Playing ⇄ Rebuffering → Playing
                  ↘ Stopped
```

**关键算法点**

1. **变速播放**：`pcm_ring_set_consumption_rate_ppm` 支持 ±1% 读取速率微调，用于吸收 Android 采集时钟与 Mac 输出时钟之间的长期漂移。配合线性插值避免变速带来的爆音。

2. **欠载淡出**：缓冲区读空时不能硬切到 0，否则波形阶跃会产生咔哒。对最后 ≤5ms 做线性淡出：

```c
// 从满幅线性衰减到 0：i=0 保持原幅度，最后一帧归零。
// 早期写成 i/fade（0→1）方向相反，会在段首制造一次归零阶跃。
float g = 1.0f - (float) i / (float) fade;
size_t idx = produced - fade + i;
left[idx]  *= g;
right[idx] *= g;
```

3. **欠载快速恢复**：首次 Priming 等完整 target 保证起播稳定，但欠载恢复如果也等满 target，350ms 档位下每次网络抖动都会变成 350ms 静音（表现为「每隔几秒断一下」）。

```c
if (state == PCMRingStateRebuffering) {
    size_t recover = target / 3;      // 恢复门槛降到 1/3
    if (recover < 2400) recover = 2400;   // 下限 50ms
    if (recover > target) recover = target;
    target = recover;
}
```

4. **溢出丢旧保新**：ring 满时若直接丢弃新数据，ring 里留的全是旧数据，播放内容越来越滞后。改为丢弃最旧的一半、保留最新数据。

### 4.6 CoreAudio 播放链

```
AVAudioEngine
  └─ AVAudioSourceNode (render block)
       └─ pcm_ring_render(ring, left, right, frameCount)
  └─ mainMixerNode
  └─ outputNode → 系统默认输出设备
```

源节点格式为 **48kHz / Float32 / 非交错立体声**，与 ring 输出一致，无重采样、无格式转换。

**设备输出缓冲按档位设置** —— 这是一个重要的稳定性取舍：

| 缓冲档位 | 设备缓冲 | 回调周期 |
|---|---|---|
| < 150 ms | 128 帧 | 2.67 ms |
| 150–299 ms | 512 帧 | 10.7 ms |
| ≥ 300 ms（含视频） | 1024 帧 | 21.3 ms |

原因：128 帧意味着渲染回调必须每 2.67ms 准时发生，系统任何调度抖动（时间同步、Wi-Fi 中断、Spotlight 索引）都会错过回调产生咔哒。对 200ms 以上的缓冲档位，压到 128 帧只省几毫秒延迟，却把稳定性风险放大数倍。

会话开始时调小设备缓冲，结束时恢复原值。

### 4.7 自适应缓冲（Auto 档）

每秒采样一次 ring 水位：

- 记录最大水位与次大水位（用次大值而非最大值，避免单个孤立尖峰把起始缓冲顶高）
- 稳定窗口内无欠载 → 二分下探一档。USB 为 12 秒，Wi-Fi 为 60 秒：有线链路抖动远小于无线，长窗口只会白白拖慢收敛
- 出现欠载 → 抬高缓冲，并把当前值记为新的下界

目标是「在可接受延迟内容忍网络抖动」，而不是盲目追最低延迟。

### 4.8 音量跟随：从轮询到推送

**演进过程**

| 方案 | 问题 |
|---|---|
| 每 0.4 秒 `adb shell cmd media_session volume` | 每次在设备端 fork `app_process`，100–200ms；opus 编码线程被抢占 → 音频包到达出现空档 → ring 欠载。曾把心跳拖到超时、误判断联 |
| 每 3 秒轮询 | 开销降低但仍周期性抖动 |
| **server 进程内推送（当前）** | 桌面端零 adb 调用 |

**当前实现**

设备端在打补丁的 `scrcpy-server` 里新增 `VolumeWatcher`，每 200ms 读一次 `AudioManager.getStreamVolume`（进程内 binder 调用，约 0.1ms），变化时写入 abstract namespace socket `transaudio_vol`。

桌面端通过 `adb forward` 接收文本行协议：

```
V <index> <max>
```

- 上线即推送初始值，音量显示 1 秒内就绪
- 推送成功即停掉轮询定时器
- 推送断开 400ms 后重连；5 秒未就绪则回退到 adb 轮询兜底

增益映射采用「35% 保底 + 平方曲线」，避免低音量档位被压成近乎静音：

```swift
// 手机 10/150 档若直接用 (10/150)² ≈ 0.004，等于静音
gain = index == 0 ? 0 : 0.35 + 0.65 * ratio * ratio
```

ring 的 `userGain` 初始值为 **0**（启动瞬间不先响一下），由首次音量推送/轮询立即设置；连续 3 次读取失败则回落满增益，避免 adb 异常导致永久无声。

### 4.9 心跳与断线恢复

- 每 5 秒检查一次，**优先用 PCM 字节计数增长**判断活性（不产生任何 adb 流量）
- 仅当无数据时才用 adb 兜底探测，且 PCM 活跃时兜底频率降到 30 秒一次
- 连续失败达到阈值才判定断连，避免单次抖动误杀会话
- 手机脱离局域网时进入**暂停等待态**而非报错：状态显示 `PAUSED · 手机不在局域网`，transport 行显示短提示，完整排查步骤放进 tooltip

### 4.10 不休眠

桥接中 + 接通电源 + 用户开启选项时，持有 `IOPMAssertionTypeNoIdleSleep` 断言。

这里有一个 CoreFoundation 内存管理细节值得记录：

```swift
// IOPS 的 Copy 函数返回 +1 的 CF 对象。
// 若用 takeRetainedValue + 桥接到 Swift Array/Dictionary，
// 桥接会 retain 元素，CF 对象释放时也会 release 元素 → 过度释放崩溃。
guard let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue() else { return false }
guard let list = IOPSCopyPowerSourcesList(info)?.takeUnretainedValue() as? [Any] else { return false }
```

### 4.11 崩溃日志

`CrashLogger.swift` 在信号处理器里做 **async-signal-safe** 的日志写入（不用 Swift 运行时、不分配内存），保留最近 30 条，支持 atos 符号化。

轮转时先删除 0 字节文件再计数 —— 否则启动时预建的空文件会挤占 30 条配额，把真正的崩溃日志挤掉。

---

## 五、线程与并发模型

| 执行体 | 队列/线程 | 职责 |
|---|---|---|
| 主线程 | main | UI、状态机、定时器回调 |
| UI 定时器 | 1s | 刷新运行时长、字节数、Mac 音量、ring 水位 |
| 设备刷新 | 4s | 重扫 adb 设备列表 |
| RTT 采样 | 5s | `/sbin/ping -c 2`，后台队列 |
| 心跳 | 5s | PCM 字节活性优先，adb 兜底 |
| 输出设备检查 | 8s | 默认输出设备变化检测 |
| 收包线程 | 专用线程 | `poll` + `recv`，写 C 环形缓冲 |
| 控制队列 | `controlQueue` | 每秒快照、设备存活检查、自适应缓冲 |
| 渲染回调 | CoreAudio 实时线程 | **只做原子读写，不分配、不加锁、不调用 Swift 运行时** |

收包路径已优化为零搬移：早期用 `pending.append` + `pending.removeFirst`，每次 recv 都搬移整块内存；现改为定长 `carry`（≤7 字节）保存跨包残帧，主体数据直接从接收缓冲区写入环形缓冲。

---

## 六、构建与打包

```bash
./scripts/build.sh          # 输出 dist/TransAudio.app
```

**流程**

1. `clang -std=c11 -O3 -target arm64-apple-macos13.0` 编译 C 环形缓冲
2. `swiftc -O -target arm64-apple-macos14.0` 编译 5 个 Swift 源文件 + 链接 `.o`
3. 拷贝 `icon.icns` 与 `Info.plist`
4. 打包本地 `scrcpy/` 目录到 `Contents/Resources/scrcpy`
5. **由内到外 ad-hoc 签名**：先签 `adb` / `scrcpy` / `scrcpy-coreaudio`，再签整个 bundle

**注意事项**

- `scrcpy/` 在 `.gitignore` 中，仓库不含二进制；其中 `scrcpy-server` 是**打过音量推送补丁**的版本，与官方版不通用
- ad-hoc 签名每次重建 CDHash 都会变化，导致 TCC 授权失效（本地网络权限会被重新询问）
- 最低系统 macOS 14.0，仅支持 arm64

**Info.plist 关键项**

```xml
<key>CFBundleExecutable</key><string>TransAudio</string>
<key>CFBundleIdentifier</key><string>local.macaudio.phone</string>
<key>CFBundleShortVersionString</key><string>2.19</string>
<key>LSMinimumSystemVersion</key><string>14.0</string>
<key>NSLocalNetworkUsageDescription</key>
<string>用于通过 Wi-Fi 连接手机并接收音频</string>
```

---

## 七、已知限制与设计取舍

### 7.1 无法做音画同步

Android `REMOTE_SUBMIX` 只推裸 PCM，不含视频流、不含采集时间戳。Mac 端拿不到画面时刻，**没有任何锚点可以对齐**，因此做不到蓝牙耳机级的音画同步。

「视频」档位的含义是**用固定大缓冲换稳定**，不是同步。

### 7.2 单设备模型

`activeDevice` / `process` / `coreAudioPlayer` / `sessionID` 都是单值，一次只能桥接一台设备。

多设备同时播放需要改造成会话数组 + 单引擎多 SourceNode（共享硬件输出时钟）；若要做到人耳无感的多设备同步（≤5ms），还需要统一基准延迟 + 逐路 ppm 漂移补偿。

### 7.3 延迟量级

USB 链路实测总延迟约 **75–120 ms**（Auto 收敛后），构成如下：

```
采集 20–50ms → 编码 0–20ms → 传输 2–10ms → ring 缓冲 24ms → 输出 2.7ms
```

- 编码项：USB 默认 `raw` 时为 0，手动选 `opus` 时约 20 ms
- ring 项：Auto 在 USB 上约 24 秒收敛到 24 ms；固定档最低 25 ms。20 ms 已是一个 opus 包间隔，再低必然周期性欠载
- 采集 20–50 ms 是手机端 `AudioRecord` 的固有块大小，不重编 `scrcpy-server` 无法压缩

### 7.4 ad-hoc 签名的副作用

每次重建后 CDHash 变化，TCC 授权失效，本地网络权限会被重新询问。这不是 bug，是未使用开发者证书签名的固有代价。

### 7.5 需要 USB 调试

依赖 ADB 意味着必须开启开发者选项与 USB 调试，且部分厂商（如小米）还要求登录账号才能开启。这是方案本身的门槛。

---

## 八、源码文件清单

| 文件 | 行数量级 | 职责 |
|---|---|---|
| `scripts/Main.swift` | ~2700 | UI、设备发现、会话状态机、ADB、心跳、音量、重连、暂停态、不休眠 |
| `scripts/CoreAudioPlayer.swift` | ~780 | AVAudioEngine 播放、socket 收包、自适应缓冲、设备跟随 |
| `scripts/PCMRingBuffer.c/.h` | ~360 | 实时安全的 C 环形缓冲、变速、淡入淡出 |
| `scripts/DeviceStrip.swift` | — | 设备模型与可点击卡片条 |
| `scripts/CrashLogger.swift` | — | 信号安全崩溃日志 |
| `scripts/OnboardingWindow.swift` | — | 首次使用引导 |
| `scripts/BridgingHeader.h` | — | C/Swift 桥接 |
| `scripts/build.sh` | — | 构建、打包、签名 |
| `packaging/Info.plist` | — | Bundle 元数据 |
| `assets/icon.icns` | — | 应用图标（macOS 26 满幅规范） |

---

*文档版本对应 TransAudio 2.19 (build 30)。代码中的行号会随版本变化，请以函数名为定位依据。*
