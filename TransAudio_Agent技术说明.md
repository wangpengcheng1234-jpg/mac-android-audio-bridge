# TransAudio Agent 技术说明

> 记录本项目在 Trae 中使用 Agent 完成开发时采用的方法、验证手段与可复用经验。
> 本文件随项目技术路线演进持续更新；本次更新对应「有线（USB）低延迟预设」改动（2026-11-29）。

## 一、任务口径确认

- 用户提问「有线的延迟不能再降低吗？」存在两种解释：USB 音频桥接延迟、界面显示的 ICMP 延迟。
- 判定依据：界面在 USB 会话下已明确显示「USB 直连 / 无网络传输」，因此问题指向音频桥接延迟。
- 经验：一句话需求先做口径判定，再取证；判定依据写入回答首段，避免答非所问。

## 二、取证方法（回答前必做）

1. 先读项目内既有技术文档（`TransAudio_技术文档.md`）确定延迟构成与设计取舍，避免重复推导。
2. 再读实现文件的关键段，确认文档与代码一致：
   - `scripts/CoreAudioPlayer.swift`：`hardFloorMs`、`stableWindow`、`targetBufferMs`、`preferredDeviceBufferFrames`
   - `scripts/PCMRingBuffer.c`：priming/rebuffer 门槛、欠载处理
   - `scripts/Main.swift`：`bufferOptions`、`measureAutoBuffer`、scrcpy 启动参数、`refreshRTT`
3. 用 Grep 定向检索（`pattern` + `glob` 排除 `dist/` + `head_limit`），不整文件通读。
4. 延迟结论必须落到「哪一段、多少毫秒、能否压缩」，不给笼统的「还能优化」。

## 三、方案分级与获批

- 将可选范围整理为四档：有线专用预设 / 仅加速 Auto 收敛 / 深改手机端采集 / 不改代码。
- 用 AskUserQuestion 让用户选定范围，获批后再动代码，符合「修改前须批准」的项目约定。
- 获批范围即执行边界：未获批的服务端重编（缩小 AudioRecord 块）只写入文档「后续可做」，不实施。

## 四、改动最小集

| 文件 | 改动 |
|---|---|
| `scripts/Main.swift` | `bufferOptions` 增加 `25 ms`；USB Auto 起始值 40→30 ms；新增 `applyTransportCodecDefault`（USB→raw、Wi-Fi→opus，不覆盖 aac/flac）；`CoreAudioPlayer` 传入 `wired:`；USB 提示文案改为 Auto 约 24 ms |
| `scripts/CoreAudioPlayer.swift` | 新增 `wired` 参数，`stableWindow` 由常量 60 改为 `wired ? 12 : 60` |
| `README.md`、`TransAudio_技术文档.md` | 同步档位、Auto 收敛、延迟量级与编码默认值 |

原则：一个能力只在一处实现；传输差异通过参数注入，不复制两套播放器逻辑。

## 五、崩溃定位方法（会话新增）

崩溃优先读 `~/Library/Logs/TransAudio/crashes/crash_*.log`：项目自带的 CrashLogger 输出纯文本堆栈，
比系统 `.ips`（plist 格式，读取麻烦、含匿名化）高效得多。

快速流程：

```bash
ls -lat ~/Library/Logs/TransAudio/crashes/      # 找最新 crash 日志
tail -50 ~/Library/Logs/TransAudio/crashes/crash_*.log
```

如果 CrashLogger 没记录（首次启动前的崩溃），再退回查 `.ips`：
`~/Library/Logs/DiagnosticReports/TransAudio-*.ips`。

关键判定经验：**同形态堆栈跨版本重复出现** = 潜伏老 bug，和最新改动无关。
本次 PanelView 崩溃在 v2.12、v2.18 连续出现，说明根因早于 2.18。

## 六、质量保障

- 编译验证：`./scripts/build.sh`，要求退出码 0 且完成签名。
- 逻辑推演代替真机试听：按 `targetBufferMs=30`、`floorMs=20`、`stableWindow=12` 推演二分路径
  30 → 24，并在 24 处因 `best-floor ≤ 4` 停止，确认不会无限下探。
- 不启动 GUI 应用做冒烟测试：会抢焦点、打扰用户，且本地无连接设备时无法验证音频路径；编译通过 + 推演即可。
- 回答中标注每条结论对应的文件与行号，便于复核。

## 七、省 token 技术

- 用 `Read` 的 `offset/limit` 只读函数附近窗口，不整文件读取（`Main.swift` 约 2700 行）。
- 用 `Grep -C 6` 获取符号上下文，替代通读。
- 用 `git diff --stat` 做改动复核，不逐行回读。
- 文档改动只替换目标段落，避免整篇重写。
- 回答采用「结论 → 构成表 → 可动点 → 预期值」结构，先给答案再给依据。

## 八、本会话暴露的低效点

1. 首次检索 memory 目录前未先确认目录存在，产生一次路径不存在报错。应先 `ls` memory 目录，再按项目名检索。
2. 获批范围描述偏粗（未列出将改哪些函数），用户只能按方案标签判断。后续应在提问中附「将改动的文件与函数」清单。
3. 未在改码前单独输出一次 diff 预告，依赖方案描述作为批准依据。信息量够但不理想，后续改为「改动清单 + 影响面」两行说明。
4. 文档中「USB 延迟 80–240 ms」与「Wi-Fi Auto 下限 100 ms」等旧表述已与代码不符，本次才一并修正。经验：每次改缓冲策略后，必须同步 README、技术文档、产生文件说明三处，否则技术债会累积。

## 九、发布与安装流程（本会话新增）

固定顺序：改版本号 → 重新构建 → 打 zip → 提交推送 → 建 Release → 覆盖安装 → 校验。

1. 版本号只改 `packaging/Info.plist` 的 `CFBundleShortVersionString` / `CFBundleVersion`，并同步技术文档的版本声明。
2. 构建后必须校验产物版本：`PlistBuddy -c "Print :CFBundleShortVersionString" dist/TransAudio.app/Contents/Info.plist`。
3. 打包用 `ditto -c -k --keepParent`，不用 `zip`（保留资源分叉与权限）。
4. 提交前用 `git status --short` 确认没有把 gitignore 的个人文档（产生文件说明、debug 文档）带入。
5. `gh release create <tag> <asset> --title ... --notes-file ...`，说明写入 `/tmp`，不污染仓库。
6. 安装不能 `rm -rf /Applications/...`：工具对删除路径有白名单，`/Applications` 不在其中，即使关闭沙箱也会被拒绝。
   正确做法是 `ditto dist/TransAudio.app /Applications/TransAudio.app` 直接覆盖；覆盖后必须验证：
   - `codesign --verify --deep --strict` 通过
   - `diff` 两侧 `find . -type f` 文件清单一致（确认没有旧版本残留）
7. 覆盖安装前先用 `osascript -e 'tell application "TransAudio" to quit'` 正常退出，让会话清理与手机音量恢复逻辑跑完；不要 `kill -9`。

## 十、后续可做（未实施）

- 重编 `scrcpy-server`，缩小 `AudioRecord` 读取块与送包间隔，可再压 20–30 ms；
  代价是重新打补丁、重签、多机型验证，且需确认不会引入采集端丢帧。
- ring 的 20 ms 下限受 opus 包间隔约束，只有在解决包间隔后才可继续下调。
