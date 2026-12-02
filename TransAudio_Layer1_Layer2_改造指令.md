# TransAudio Layer 1 + Layer 2 改造指令

> 交给另一个 agent 执行。目标：在**不修改路由器任何配置**的前提下，优化 TransAudio App 在 RD03 路由器 LAN 侧（Wi-Fi 5G 同信道竞争 CMCC）的音频桥接体验。

---

## 背景（必须先理解）

### 网络拓扑（只读，不要改）

```
Android 手机（小米14Pro 或 Redmi K70 Pro）
    │  ADB over TCP/IP 5555
    │  opus 128K ≈ 16KB/s 持续流
    ▼
RD03 phy1-ap0 (5G, 信道 44, WMM 已开, nft 会标记已知手机IP为DSCP EF)
    │
    ▼
Mac (TransAudio 运行在此)
```

**手机 ↔ Mac 的音频流量全程在 RD03 AP 的 LAN 侧**，不经过 STA 上行到校园网。

### 当前瓶颈

RD03 AP 和 CMCC 校园网 AP 在**同一 5G 信道 44** 上，CMCC 信号极强（-26dBm），空口 CSMA/CA 竞争导致手机→AP 的 WiFi 包到达间隔抖动。表现为 TransAudio 环形缓冲水位不稳 → 偶发欠载咔哒。

**路由器侧已做 Layer 3**：已知手机 IP 在 AP 出口被 nft 标记为 DSCP EF，WMM 默认 DSCP→UP 映射会把 EF 映射到 AC_VO 最高优先级队列。

### App 现状（要改的东西）

- 当前 Auto 缓冲：`ping 手机 RTT + 40ms` 起步，60 秒稳定窗口二分下探到下限
- 当前 Codec 默认：opus（40ms 编码延迟）
- 当前 Bitrate 默认：128K

---

## Layer 1：零代码，改 App 设置

**什么都不改代码，直接改 UI 下拉菜单：**

| 项目 | 旧值 | 新值 | 原因 |
|---|---|---|---|
| Buffer | Auto | **100 ms** | CMCC 抢空口是已知抖动源，Auto 的二分搜索在 60s 窗口内反复被尖峰打断，不如直接给够 100ms 余量 |
| Codec | opus | **aac** | opus 为高丢包/乱序设计，局域网 RTT 稳定时 aac 编码延迟更低（<20ms vs opus 40ms），听感相当 |

验证方法：桥接手机时观察「Network Latency」是否稳定在 2-5ms，连续听 5 分钟无咔哒即成功。

---

## Layer 2：改 Auto 缓冲算法适配 LAN 场景

### 目标

让 Auto 档位在检测到「手机和 Mac 同 LAN 网段」时，采用更激进的收敛策略——因为 LAN 抖动是「低 RTT + 偶发尖峰」特征，不需要从 ping RTT+40ms 起步 + 60s 窗口那么保守。

### 要改的文件和位置

**文件**：`scripts/Main.swift`

**函数 1**：`measureAutoBuffer(device: String)`（约 L1553-L1593）

当前逻辑：
```swift
// Wi-Fi: ping 手机 10 次 → 取次大 RTT → +40ms 起步
// USB: 固定 30ms 起步
```

改造为：
```swift
// 如果 device IP 是 RFC1918 私网段（192.168.x.x / 10.x.x.x / 172.16-31.x.x）
// → 跳过 ping，直接返回 60ms（已知 LAN 抖动特征，给够一个 opus 包间隔+余量）
// 稳定窗口缩短到 30 秒
// 如果不是私网段（比如公网 IP 的 adb）→ 走原有 ping+保守路径
```

伪代码：
```swift
func measureAutoBuffer(device: String) -> Int {
    guard device.contains(":") else { return 30 }
    let ip = String(device.split(separator: ":")[0])
    
    // 新增：检测是否在 LAN 私网段
    if isPrivateLAN(ip) {
        let chosen = 60
        self.appendDiagnostic("Auto LAN检测: 私网段\(ip), 起始\(chosen)ms, 稳定窗口30s")
        DispatchQueue.main.async {
            self.rttHint.stringValue = "Auto · LAN 模式 · 起始 \(chosen) ms"
        }
        return chosen
    }
    
    // 原有逻辑不变...
}

// 新增 helper
func isPrivateLAN(_ ip: String) -> Bool {
    guard let octets = ip.split(separator: ".").compactMap({ Int($0) }),
          octets.count == 4 else { return false }
    switch octets[0] {
    case 10: return true
    case 172 where (16...31).contains(octets[1]): return true
    case 192 where octets[1] == 168: return true
    default: return false
    }
}
```

**函数 2**：`CoreAudioPlayer.init(targetBufferMs:autoBuffer:wired:)`（约 L97）

给 init 加一个新参数 `lanOptimized: Bool`，影响 `stableWindow`：
- `lanOptimized == true` → `stableWindow = 30` 秒
- 否则维持原有（USB 12s / Wi-Fi 60s）

**函数 3**：`Main.swift` 里创建 `CoreAudioPlayer` 的调用处（约 L2147）

把 `lanOptimized` 标志传进去——条件同样是检测 device IP 是否私网段。

### 不要动的东西

- 不要改 PCMRingBuffer.c 任何算法
- 不要改 CoreAudioPlayer 的欠载恢复逻辑
- 不要改 opus/aac 的编码路径
- 不要碰 adb server 托管逻辑（那是另一个坑）

---

## 路由器侧已做的事（不要动！）

| 项目 | 值 | 说明 |
|---|---|---|
| radio1 channel | **44**（锁定） | MAC80211 同 radio AP+STA 模式，channel 由 STA 关联的 CMCC BSSID 决定 |
| phy1-sta0 | 跟随 CMCC 信道 44 | 不要动 channel、不要动 bssid、不要重启 |
| phy1-ap0 WMM | 已开（hostapd 默认） | 不要关 |
| nft audioqos 表 | 已运行 | 标记 192.168.1.130 / 192.168.1.239 → DSCP EF |
| /etc/rc.local | 已写 | 重启后自动重建 audioqos 表 |
| STA RX bitrate | 86.7 Mbps | 外网桥接稳定 |

### 紧急回滚（如果你搞砸了 App 但路由器坏不了）

路由器没什么能搞砸的。万一要清 nft 规则：
```sh
ssh root@192.168.1.1 'nft delete table inet audioqos'
```

---

## 交付物

1. 改完代码重新编译一次 `./scripts/build.sh`，产出 `dist/TransAudio.app`
2. 在当前网络下实测 5 分钟音频桥接，记录：
   - Network Latency 波动范围
   - Auto 缓冲最终收敛到多少 ms
   - 是否出现欠载/咔哒
3. 把改动摘要追加到 TransAudio 技术文档的变更日志里

---

## 技术路线总结（供 agent 理解上下文）

```
之前 TransAudio 卡顿 → 排到路由器 → 发现 STA 在信道 36 信号差 → 锁到信道 44 外网翻倍
→ 又发现同信道 CMCC 抢空口 → LAN 侧音频仍抖 → 路由器侧 Layer 3 已加 DSCP EF 标记
→ 现在 App 侧 Layer 1 (设置) + Layer 2 (代码) 双管齐下
→ App 的 Auto 算法不知道自己在 LAN 场景，给够它正确的先验知识
```

核心思想：**对的 App 参数 + 对的路由器 DSCP 标记 = 让音频流在 AP 空口上排队更靠前、到达间隔更均匀、环形缓冲水位更稳。**
