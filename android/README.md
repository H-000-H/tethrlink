# Android 平板客户端

TethrLink 主力客户端：与 Linux / Windows 服务端完成 `TLHELO` + `TLX1` 握手后，自动执行**多出口并行 STUN + 跨出口 P2P 打洞**（优先物理局域网 / 公网 P2P 直连，兜底 VPN 隧道或 TCP），通过 `MediaCodec` 硬件低延迟解码上屏（H.264 / H.265 / AV1 / JPEG），并将原生多点触控、鼠标、键盘、IME 中文文本、剪贴板与音频路由回传主机。

完整协议见 [`../SUMMARY.md`](../SUMMARY.md)。

## 构建与安装

```sh
cd android/android
export ANDROID_HOME=$HOME/Android/Sdk
export JAVA_HOME=/usr/lib/jvm/java-27-openjdk   # Gradle 9.9.4，本机默认 JDK 27 即可

./gradlew testDebugUnitTest assembleDebug --no-daemon
adb install -r -d app/build/outputs/apk/debug/app-debug.apk
```

| 项 | 配置 |
|---|---|
| Gradle / AGP | 9.9.4 / 9.5.3 |
| Kotlin（AGP 内置） / Compose Compiler 插件 | 2.2.10 / 2.2.10 |
| SDK / ABI | `compileSdk` & `targetSdk` 36，`minSdk` 21，`arm64-v8a` |

## 核心特性

- **通用接入与自动 P2P 升级**：
  - **USB 共享**：自动感知 RNDIS/NCM 网口与广播地址，零配置直连。
  - **Wi-Fi 局域网**：UDP `8765` 自动发现 + UDP `8767` 单播指纹校验。
  - **VPN 组网**：支持 Tailscale、EasyTier、ZeroTier、WireGuard 等任意虚拟组网作为信令入口；打洞时自动优先升级为物理局域网或**跨出口公网 P2P 直连**（校园网 AP 隔离下绕过中继直降 ~18ms）。
- **低延迟实时输入与双模手势**：
  - 实时触控/鼠标/滚轮经 RUDP 带内通道（`T_INPUT = 9`）直连回传，带边沿 12ms 冗余防卡触点；键盘/中文文本走 AES 加密 TCP。
  - 支持「兼容双模（鼠标+触控）/ 仅触控 / 仅鼠标」、长按 650ms 右键、Tap-and-Drag 左键拖拽、双指本地画布 1x~4x 缩放。
- **P2P 链路状态看板**：
  - 悬浮胶囊实时展示应用渲染帧率 + 链路状态与 RTT（如 `60 FPS · P2P 18ms` / `直连 2ms` / `VPN 64ms` / `TCP`）。
  - 展开面板可查看链路模式（区分 P2P 跨出口直连 vs VPN 隧道）、触控直连通道统计、丢帧、NACK 与码率。
- **热路径优化**：SipHash-2-4 视频分片校验（零 JNI）、16B 尾挂 Tag 零拷贝 AES-GCM 解密、池化零分配 `Rudp.Receiver`、预计算 `CHAR_TO_HID_LUT[128]` / `KEYCODE_TO_HID_LUT[256]` 与 32 槽原始触控数组。

## 源码结构

```text
app/src/main/java/com/tethrlink/
├── MainActivityV2.kt                  # 主 Activity、SurfaceView、悬浮胶囊、硬件键盘分发
├── InputSender.kt                     # 实时输入泵（P2P RUDP 优先 + TCP 回退）、KEYCODE_TO_HID_LUT
├── StreamDecoder.kt                   # MediaCodec 异步硬解、低延迟直出与平滑步调控制
├── BoardTheme.kt                      # 浅色液态玻璃 / 深色双皮肤投屏看板配色
├── CodecCaps.kt / LinkInfo.kt         # 硬件解码能力探测、通用 VPN 网卡与链路分类
├── ImeBridgeEditText.kt               # 自定义 InputConnection，中文/Emoji 整段上屏（0x0A）
├── connect/
│   └── NetworkConnector.kt            # 发现监听、USB/Wi-Fi/VPN 状态监控与会话入口
├── session/
│   ├── StreamSessionRunner.kt         # 全链路建连、UDP 升级/TCP 无损回退、看门狗
│   ├── StreamFraming.kt               # TLPI1 坐标读取、多出口候选排序与流重同步
│   └── StatsBoard.kt                  # P2P 状态分级、胶囊/顶栏刷新与详情面板渲染
├── input/
│   ├── SurfaceTouchController.kt      # 原生多点触控（32 槽原始数组）、本地缩放与鼠标映射
│   ├── TouchPointerRecognizer.kt      # 老服务端回退鼠标模型手势识别器
│   ├── LongPressGesture.kt / TapDragEscalator.kt  # 长按右键与轻点拖拽升级器
│   ├── InputCodec.kt / FrameCrypto.kt # 协议封包、CHAR_TO_HID_LUT、零拷贝 AES-GCM/CTR 解密
│   ├── AudioPlayer.kt / OpusDecoder.kt# AudioTrack + libopus JNI 解码播放
│   └── DeviceRegistry.kt / PairingStore.kt / VideoGeometry.kt
├── net/
│   ├── Rudp.kt / UdpVideoTransport.kt # TLU1 RUDP、SipHash-2-4、XOR FEC、带内输入与扩展 POKE
│   ├── PeerCoordinate.kt              # TLPI1 与 nt/uinput/fmac/ext 能力解析
│   ├── HelloMessage.kt / ClipboardSync.kt / KernelTune.kt / StatsChannel.kt
├── settings/
│   └── SettingsPrefs.kt               # 按接入模式隔离的设置持久化与面板刷新率提示
└── ui/
    ├── ConnectionScreen_Teth.kt       # 主连接/设置页（浅/深双皮肤）
    └── SessionDialogs.kt / ConnectionState.kt / TethUI.kt / TethrDesign.kt
```

## 刷新率提示

客户端按 `min(请求帧率, 服务端上限, 面板实际 Hz)` 协商流帧率，并通过 `Surface.setFrameRate` 请求匹配面板刷新率；可用 `adb shell dumpsys display | grep mActiveSfDisplayMode` 核对当前显示档位。
