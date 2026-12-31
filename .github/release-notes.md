[English](#english) · [中文](#中文)

---

<a id="english"></a>

## English

**TethrLink __TAG__** is a low-latency cross-platform extended / mirrored display suite. It turns an Android tablet or a second computer into an extra screen for a Linux (GNOME Wayland) or Windows host, bridging video, audio, mouse, native multi-touch, keyboard / IME input, clipboard and system controls in both directions.

### What's new in __TAG__

- **Android input, touch & UDP reliability**
  - Fixed two-finger gestures swallowing the UP of finger 1 after its native `TOUCH_DOWN` was already sent, which left a stuck "ghost finger" or held mouse button on the remote desktop (triggering long-press text selection / copy popups); touch slot allocation is now capped at 10 slots to match the protocol's 10-bit state bitmap.
  - Fixed non-blocking UDP `send()` returning 0 bytes (full socket buffer) being treated as success (so failed realtime input now falls back to TCP), and grouped UDP input sends by MTU so partial multi-packet sends never cause duplicate click/scroll replays over TCP.
  - Dropped unauthenticated `"TLU1"` datagrams before setting `opened` / refreshing liveness timestamps, preventing forged packets from bypassing punch verification or blocking TCP fallback.
  - Fixed physical Shift/Ctrl modifier state so letters don't prematurely release a held modifier ("ABC" no longer becomes "Abc"), and fixed relative cross-screen mouse clicks on Linux EIS when no absolute move had happened yet.
  - The "PC 桌面" shortcut button now sends **Win+D (Show Desktop)** instead of single-pressing Win (Start menu).
  - Single-finger input in the default "both" touch mode on **Linux hosts** now uses the desktop touchpad model (tap = left click, slide = scroll with inertia, press-drag = left drag, long press = right click) instead of native `wl_touch`. Electron/Chromium surfaces with `touch-action: none` (such as the Trae / VS Code editor and side panes) ignore native taps and swipes — the click-feedback ring still appears, so single-finger tap and swipe silently stop responding; this also fixes single-finger scrolling only working in the rightmost pane of a three-pane Trae workbench. The server now advertises its platform in the `TLPI1` caps (`os=linux` / `os=win`): **Windows hosts keep the native `InjectTouchInput` single-finger path unchanged**, and "Touch only" mode still uses native multi-touch everywhere.
  - Fixed single-finger tap/swipe staying dead until the app was restarted: leftover local pinch zoom (`viewZoom > 1.05`) or half-finished two-finger / native touch / long-press / mouse-button state from a previous session is now reset on every new session, so single-finger gestures are no longer intercepted after reconnecting.
  - UDP realtime input now allocates its sequence number and performs `send()` atomically under one lock, so state-reconciliation packets from the selector thread can no longer overtake in-flight DOWN/UP packets and get discarded by the server's strict sequence check.
  - Server: D-Bus fallback touch slots are released both when libei EIS becomes ready and during `reconcile_input_state` in EIS mode, preventing stale touch points from outliving a fallback; added diagnostic logs for libei touch device add / resume / remove and "EIS touch not ready".
- **Server concurrency & shutdown stability (verified with ASan / UBSan / TSan stress tests on a live server with RUDP tunnels)**
  - Fixed an X11 clipboard shutdown deadlock where queued `submit()` tasks could keep their `std::promise` alive forever and hang `stop` / `quit` (`join_all` stuck on session threads).
  - Fixed X11 clipboard XCB reply memory release mismatch (`malloc` vs `operator delete`) across all 5 allocation sites.
  - Fixed detached session-thread lifetime issues: client threads are now tracked and joined by `stop()` before `udp_fd_` is closed and before `ServerCore` / `ServerBackend` destructors run, preventing use-after-free on `sessions_cv_`, `udp_fd_` and audio router state, plus closing sockets underneath an in-progress handshake `recv`.
  - Fixed the stack destruction-order use-after-scope on `Control` in `control_main.cc` and data races on `AudioRouter`, `RefreshBoost` and `DesktopBridge` initial `release_all()` input state.
  - Fixed session teardown hanging forever (leaving the session lock held, so reconnects got `BUSY` and restarting the service waited on the stuck session thread): a GStreamer encoder stuck in `gst_element_set_state(NULL)` could block the pipeline thread join indefinitely. Pipeline stop now closes the event channel first and waits at most 2s; a pipeline thread wedged inside GStreamer is detached (its `Impl` kept alive via `shared_ptr`) instead of blocking teardown, so the session lock is always released.
  - Serialized multi-thread `stderr` logging via `println_stderr` and stopped clipboard logs from writing raw text to the stdout JSON control channel.
  - The port-in-use error now names the actual holder and suggests the matching command (`pkill -f tethrlink-core` when the backend holds the port, `pkill -f tethrlink-server` for the UI), instead of always telling users to kill the UI.
- **Encoder fallback & leak fixes**
  - Software H.264 fallback (`openh264enc` / `x264enc`) now converts NV12 to I420 before the encoder (both in capability probing and live pipeline), fixing `not-linked` failures when NVENC / VA-API are unavailable.
  - Fixed a `gst_element_get_name` string leak in encoder lookup and `parson` `string_view` NUL-termination over-read in audio settings parsing.
  - Fixed software H.264 (`openh264enc`) sessions failing immediately after connecting with `not-negotiated` (reported at `pipewiresrc`): the pipeline forced `profile=high` after `h264parse`, while OpenH264 outputs `constrained-baseline`. The profile cap is now omitted for `openh264enc`.
  - The Android app now shows a persistent banner and log line when the PC lacks the requested encoder (H.265/AV1/JPEG → H.264 fallback) or has no hardware H.264 encoder (software encoding). The server sends a flag-gated in-band control notice (`subtype=4`, client advertises `TLX1 flags bit5`), so older clients are unaffected.
  - Removed the `svtav1enc` software AV1 fallback: under real-time low-delay parameters it deadlocked on the first frame (`svt_av1_enc_get_packet` never returned), leaving the client on a black screen and then wedging pipeline teardown. AV1 now requires `nvav1enc` (NVENC AV1); otherwise the session falls back to H.264 with the usual notice.
  - Fixed "Auto" codec sessions connecting to a black screen on machines with VA-API H.265: `vah265enc` was passed `mbbrc=true`, but `mbbrc` is a `GstVaFeature` enum, so property setup failed and the pipeline ran `not-linked` with no encoder. The property is removed, and VA-API H.265 / JPEG encoders are now verified by actually encoding 2 frames (with a timeout) before being selected, falling back to H.264 / `jpegenc` when a GPU encoder or driver fails to run.
  - Android UDP hole punching now reserves 700ms of the punch budget for the VPN/handshake fallback candidate while earlier public candidates are tried, so multi-homed hosts (e.g. Windows with LAN + WSL/Hyper-V + Tailscale addresses) cannot exhaust the budget before the reachable fallback address is attempted.
  - Android: the dismiss button of the top notice/failure banner (including all missing-encoder notices) moved to the left side, and a "P2P / UDP trigger conditions" help section was added under Codec & Link.
  - Entering a stream now locks the screen to landscape by default and ignores the tablet's auto-rotation while streaming. A new 横屏/竖屏 toggle in the stream dashboard switches between fixed landscape and fixed portrait; leaving the stream restores the system auto-rotation behavior.
- **Android build stack & packaging**
  - Upgraded Android build to **Gradle 9.9.4 + AGP 9.5.3 + built-in Kotlin 2.2.10 + Compose compiler plugin 2.2.10**, `compileSdk` / `targetSdk` 36, running on modern JDK (verified on JDK 27), with CI Java/SDK versions synchronized.
  - Fixed Arch `.pkg.tar.zst` dependencies to use real Arch package names (`gstreamer` and `gst-plugins-base-libs` instead of the Debian-style `gstreamer-plugins-base`), so `sudo pacman -U` works directly on Arch.
- **P2P multi-exit adaptation & Windows sync**
  - Server STUN list updated to currently reachable nodes with early exit; Windows (`win32_rudp`) now matches the STUN list, extended POKE endpoint limit (8 mappings) and early-exit logic.
  - Android parallel multi-exit hole punching: probes in parallel to find a STUN target yielding the same public NAT exit as the server, then tries LAN direct → public/cross-exit parallel (with extended POKE, up to 8 mappings) → VPN/overlay fallback in three parallel batches with independent budgets, converges the peer, and remembers the last good address per candidate.
- **Self-update (server + Android)**
  - The server checks the latest GitHub release 8 seconds after startup (`--check-update` / `--self-update` / `--no-auto-update` CLI flags, `--version` prints the current version, and the window title shows it). When a newer version exists it verifies `SHA256SUMS` before installing. Linux prefers the slim `linux-x64.tar.gz` (falling back to `.deb`), checks the unpacked binaries' `--version` against the target version before replacing with backup, re-checks the installed binaries after replacement and rolls back on mismatch. Windows writes a PowerShell helper that waits for the old process, runs the NSIS installer silently, verifies the exe `ProductVersion` and records the result for the next launch.
  - The Android client checks the latest GitHub release on startup and prompts when a newer version exists; it downloads the APK and `SHA256SUMS`, verifies SHA-256 before launching the system installer (requires permission to install unknown apps), and discards the package on checksum failure. It also has a visible "Check for updates" entry in About, and the server UI adds a "Software Update" card with manual check + automatic check/restart. Both the server UI and the Android About/Settings links, along with NOTICE, now point to `github.com/H-000-H/tethrlink` (NOTICE keeps the original upstream author `princesavsaviya/TethrLink`).
  - Added boot auto-start on both server platforms with lock-screen support:
    - Linux (Qt server): new "开机自启动（锁屏可运行）" switch on the Overview page and CLI flags `--enable-autostart`, `--disable-autostart`, `--autostart-status`; writes `~/.config/autostart/tethrlink-server.desktop` so the server starts automatically after desktop login, stays running while locked, and can inject lock-screen input.
    - Windows (native server): new CLI flags `--install-autostart`, `--uninstall-autostart`, `--autostart-status`; the installer configures auto-start automatically. With admin rights it registers the `TethrLinkServer` system service (LocalSystem, auto-start) that spawns the server in the active console session on `WinSta0\Winlogon` while locked/login screen and switches back to `WinSta0\Default` after unlock, so the lock/login screen can be captured and the password can be typed remotely; without admin rights it falls back to a per-user Run key. Service logs go to `C:\ProgramData\TethrLink\service.log`.
  - Fixed Android remote input after tablet wake/lock-screen unlock:
    - Soft keyboard state is now restored automatically when the tablet wakes (if it was open before sleep), and the ⌨ toggle checks real IME visibility instead of stale `imeActive`, so one tap always shows the keyboard for typing the PC lock-screen password.
    - External/Bluetooth keyboards continue to route through HID directly after wake, both with and without soft-keyboard focus.
  - Windows lock-screen start-up hardened with a LocalSystem-token fallback for the active console session and a cold-boot PSK fallback from `settings.json`.
  - Fixed Android dropping a device switch / manual address change while an older connection attempt is still failing (Tailscale mode could keep trying a stale 172.x LAN IP from previous tests); the new target is now queued and connected immediately after the old attempt finishes, and non-USB modes no longer start USB discovery that can pick a LAN IP. Registered devices now own their mode/address binding (mode changes select the matching registered device, startup repairs polluted legacy slots), discovered PCs are auto-registered into the device list, and the standalone speed test was replaced by a per-device "Test" button that measures that registered device and applies recommendations to it. Speed test recommendations are now P2P-aware: Tailscale/VPN addresses are handshake/control only while video runs over direct P2P UDP, so overlay TCP relay throughput no longer downgrades the recommendation (it reuses the last real P2P session RTT/bitrate or the P2P direct profile). The server updater now handles GitHub API HTTP 403/anonymous rate limits by falling back to the Releases page redirect (no API quota), and `--check-update` prints its result and logs to the terminal.
  - Linux `.deb` / `.rpm` / Arch `.pkg.tar.zst` now bundle Qt, GStreamer plugins, FFmpeg, OpenSSL, Cairo, libei and other runtime libraries under `/opt/tethrlink` with wrapper launchers (`LD_LIBRARY_PATH` / Qt & GStreamer plugin paths), working out of the box like the Windows single-file exe (only glibc, GPU drivers, PipeWire / VA-API come from the system).

### Highlights

- **Extended & mirrored display** — Linux (GNOME Wayland ScreenCast / RemoteDesktop) and Windows (single-process DXGI Desktop Duplication) hosts create a virtual extended screen or mirror the primary desktop; Android tablet is the primary client, with a Qt 6 desktop client as an alternative receiver.
- **Low-latency video** — Hardware encoding with H.264 / H.265 / AV1 / JPEG (NVENC / VA-API on Linux, Media Foundation MFT on Windows), selectable resolution / frame rate / bitrate, and adaptive bitrate control driven by link statistics.
- **Any network, P2P direct** — USB tethering, Wi-Fi LAN auto-discovery, SSH port forwarding, and any VPN / overlay network (Tailscale, EasyTier, ZeroTier, WireGuard, etc.). Multi-exit STUN probing and cross-exit / DNAT-aware bidirectional UDP hole punching establish a direct RUDP + XOR FEC tunnel, bypassing VPN relays.
- **Native input** — Mouse, native multi-touch, smooth two-finger scrolling with inertia, long-press right click, tap-and-drag, physical keyboard (HID) and IME text input, plus bidirectional clipboard sync.
- **Audio & system control** — Opus audio streaming, audio routing (tablet-only / both sides), privacy mode (host display backlight off), remote reboot / shutdown, QR-code pairing, and an in-stream link statistics board.

### Languages & tech stack

| Component | Language / Framework | Role |
|---|---|---|
| `server-cpp/` | **C++23** | Server core: capture, hardware encoding, encryption, RUDP / P2P, input injection, audio & clipboard services |
| `qt-server/` | **C++ / Qt 6** | Cross-platform server control UI (Linux & Windows) |
| `qt-client/` | **C++ / Qt 6 + FFmpeg** | Desktop receiver client |
| `android/android/` | **Kotlin + Jetpack Compose** | Primary tablet client with MediaCodec decoding and libopus JNI |
| `qt-common/` | **C++ / Qt 6** | Shared internal Qt components (logging, page helpers) |

External dependencies: GStreamer / PipeWire, libei, OpenSSL 3, libxcb + xcb-xfixes, Cairo, libopus, FFmpeg, Android SDK / NDK (see the "External Dependencies" section in README).

### Downloads

| Platform | File | Notes |
|---|---|---|
| Linux Debian / Ubuntu | `tethrlink-__VER__-linux-amd64.deb` | Server + Qt UI + desktop client |
| Linux Fedora / RHEL | `tethrlink-__VER__-linux-x86_64.rpm` | Server + Qt UI + desktop client |
| Linux Arch | `tethrlink-__VER__-linux-x86_64.pkg.tar.zst` | Server + Qt UI + desktop client |
| Linux (self-update) | `tethrlink-__VER__-linux-x64.tar.gz` | Slim binaries archive used by server self-update |
| Windows x64 | `tethrlink-__VER__-windows-x64.exe` | Single-file NSIS installer (`tethrlink-server.exe` + `tethrlink-core.exe`) |
| Android | `tethrlink-__VER__-android.apk` | Tablet client (arm64-v8a) |

### Installation

- **Debian / Ubuntu**: `sudo apt install ./tethrlink-__VER__-linux-amd64.deb`
- **Fedora / RHEL**: `sudo dnf install ./tethrlink-__VER__-linux-x86_64.rpm`
- **Arch Linux**: `sudo pacman -U ./tethrlink-__VER__-linux-x86_64.pkg.tar.zst`
- **Windows**: run the single-file `.exe` installer (silent install supported with `/S`)
- **Android**: install the APK, scan the pairing QR code or enter the PC address to connect

---

<a id="中文"></a>

## 中文

**TethrLink __TAG__**：低延迟跨平台扩展屏 / 镜像投屏套件。把 Android 平板或另一台电脑变成 Linux（GNOME Wayland）/ Windows 主机的第二块屏幕，画面、声音、鼠标、原生多点触控、键盘 / 输入法、剪贴板和系统控制双向打通。

### __TAG__ 本次改进

- **Android 触控、输入与 UDP 可靠性修复**
  - 修复双指手势未决窗口吞掉第一根手指 `UP` 的问题（第一指原生 `TOUCH_DOWN` 已发出时远端留下「按在屏幕上的幽灵触点」或卡住的鼠标键，触发长按选中/复制浮窗）；触控槽位分配限制在协议 10 位位图宽度内（0~9）。
  - 修复非阻塞 UDP `send()` 在发送缓冲满时返回 0 字节却被当成发送成功的问题（现在未发出会正确回退 TCP）；UDP 输入发送按单包 MTU 分组原子发送，避免多报文部分成功后整批重走 TCP 造成单击变双击、滚轮/位移重复。
  - 未通过 MAC 验签的 `"TLU1"` 数据包在置 `opened` 和刷新存活时间前直接丢弃，防止伪造包骗过打洞验证或让会话一直黑屏卡在 UDP 不回退 TCP。
  - 修复物理 Shift/Ctrl 按住时普通字母抬起误释放修饰键的问题（Shift 连打不再变成 "Abc"）；修复 Linux EIS 下仅用相对跨屏鼠标移动后直接点击被未落位保护拦截的问题。
  - 「PC 桌面」按钮改为发送 **Win+D（显示桌面）**，不再只是单按 Win 打开开始菜单。
  - 默认「触控+鼠标（both）」模式下 **Linux 主机**单指改为桌面触控板模型（轻点=左键、单指滑动=带惯性滚轮滚动、按住/轻点后拖动=左键拖拽、长按=右键），不再走原生 `wl_touch`。Electron/Chromium 中 `touch-action: none` 的区域（如 Trae / VS Code 编辑器与侧栏）会忽略原生轻点与滑动——服务端光圈照常显示，导致「有触屏特效但单指点击和上滑无反应」；同时修复 Trae 三栏工作区单指只能滚动最右一栏的问题。服务端握手 `TLPI1` 能力串新增平台标识（`os=linux` / `os=win`）：**Windows 主机保持原原生 `InjectTouchInput` 单指路径不变**，「仅触控」模式仍使用原生多点触控。
  - 修复单指点击/上滑失效后必须重启才恢复的问题：新会话连接时统一复位本地捏合缩放（`viewZoom`）以及上一次会话残留的双指 / 原生触控 / 长按 / 鼠标按键状态，重连后单指输入不再被残留缩放或半截手势拦截。
  - UDP 实时输入把序号分配与 `send()` 放进同一把锁内原子完成，避免 Selector 线程的对账包带着更大序号抢先到达、被服务端严格单调序号校验在途的 DOWN/UP 包整批丢弃。
  - 服务端：libei EIS 就绪时与 EIS 模式下 `reconcile_input_state` 都会释放 D-Bus 回退残留触点，防止回退期间的触点遗留；新增 libei 触控设备添加/恢复/移除与「EIS 触控未就绪」诊断日志。
- **服务端并发与启停稳定性（在真实运行态 RUDP 隧道下经 ASan / UBSan / TSan 压测验证）**
  - 修复 X11 剪贴板关闭死锁：已入队的 `submit()` 任务一直持有 `std::promise` 导致 `future.get()` 永久挂起，进而卡死 `stop` / `quit`（`join_all` 死等会话线程）。
  - 修复 X11 剪贴板 5 处 XCB reply 内存释放方式错误（XCB 用 `malloc` 分配，代码误用 `operator delete`）。
  - 修复会话线程 detach 游离导致的 UAF 与误关 fd：`stop()` 现在跟踪并 join 所有会话线程后再关闭 `udp_fd_` 和析构 `ServerCore` / `ServerBackend`，避免握手线程还在 `recv` 时 socket 被关、退出时 `sessions_cv_` 被销毁竞争等问题。
  - 修复 `control_main.cc` 栈对象析构顺序导致的 `Control` 悬空引用（use-after-scope），以及 `AudioRouter`、`RefreshBoost` 和 `DesktopBridge` 初始 `release_all()` 输入状态的数据竞争。
  - 修复会话收尾永久卡死导致会话锁被占（重连全变 `BUSY`、重启服务也一直等卡住的会话线程）：GStreamer 编码器卡在 `gst_element_set_state(NULL)` 时管线线程的 `join` 会无限阻塞。现在 `stop()` 先关闭事件队列（统计线程立即退出），最多等 2 秒；仍卡死在 GStreamer 内部的管线线程改为 detach（`Impl` 由线程持有的 `shared_ptr` 保活），不再阻塞收尾，会话锁必定释放。
  - 多线程 `stderr` 日志统一走加锁的 `println_stderr` 串行输出；剪贴板日志不再往 stdout 的 JSON 控制协议通道裸写文本。
  - 端口占用报错按实际持有者给出正确的结束命令（后端占端口时提示 `pkill -f tethrlink-core`，界面占端口时提示 `pkill -f tethrlink-server`），不再一律让人杀界面。
- **编码回退与泄漏修复**
  - 软编 H.264 兜底（`openh264enc` / `x264enc`）在探测与推流管线前补上 NV12→I420 格式转换，修复无 NVENC / VA-API 机器上 `not-linked` 导致无编码器可用的问题。
  - 修复编码器查找时 `gst_element_get_name` 字符串未 `g_free` 的小泄漏，以及音频设置解析把非 `\0` 结尾 `string_view` 直接传给 parson 的越界读隐患。
  - 修复软编 H.264（`openh264enc`）连上即报 `not-negotiated`（最终表现为 `pipewiresrc` 协商失败）的问题：管线在 `h264parse` 后硬钉了 `profile=high`，而 OpenH264 实际输出 `constrained-baseline`；现在对 `openh264enc` 不再限制 profile。
  - 安卓端新增编码器提醒：电脑端缺少所选编码器（H.265/AV1/JPEG 回退 H.264）或没有硬件 H.264 编码器（只能软件编码）时，平板顶部会弹常驻横幅并写日志。服务端通过需客户端声明能力的带内信令（`subtype=4`，安卓在 `TLX1 flags bit5` 声明）下发，老客户端不受影响。
  - 移除 `svtav1enc` 软件 AV1 兜底：在实时低延迟参数下首帧就卡死在 `svt_av1_enc_get_packet`（客户端全黑），并且随后把管线收尾也一起卡死导致会话锁不释放。AV1 现在只使用 `nvav1enc`（NVENC AV1），没有则按原提醒流程回退 H.264。
  - 修复 VA-API H.265 机器上「自动」编码连上黑屏：`vah265enc` 被传了 `mbbrc=true`，但 `mbbrc` 是 `GstVaFeature` 枚举，属性设置失败导致管线 `not-linked`、编码器元素缺失。现已去掉该属性；并且 VA-API H.265 / JPEG 编码器选中前会真实编码 2 帧（带超时）验证，GPU 编码器或驱动跑不起来时自动回退 H.264 / `jpegenc`。
  - 安卓 UDP 打洞尝试前面的公网候选时，为最后的握手/VPN 兜底候选预留 700ms 预算，避免多网卡主机（如 Windows 同时有局域网 + WSL/Hyper-V + Tailscale 地址）把预算耗光导致兜底地址根本来不及尝试。
  - 安卓端：顶部提示横幅（含所有缺少编码器的提醒）的退出按钮改到左侧；「编码与链路」下新增「P2P（UDP 直连）触发条件」说明小节。
  - 进入投屏自动锁定横屏（默认），期间不再跟随平板自动旋转；投屏看板新增横屏/竖屏切换按钮，可在固定横屏与固定竖屏之间切换，退出投屏后恢复系统自动旋转。
- **Android 构建栈与打包**
  - 安卓构建升级到 **Gradle 9.9.4 + AGP 9.5.3 + 内置 Kotlin 2.2.10 + Compose 编译器插件 2.2.10**，`compileSdk` / `targetSdk` 36，可用现代 JDK（本机 JDK 27 实测通过），CI 的 Java 与 SDK 版本同步更新。
  - 修正 Arch `.pkg.tar.zst` 依赖名为 Arch 真实包名（`gstreamer` 和 `gst-plugins-base-libs`，原为 Debian 风格 `gstreamer-plugins-base`），在 Arch 上可直接 `sudo pacman -U` 安装。

- **P2P 自适应、自升级与开箱即用安装包**
  - Android 与 Windows 服务端 P2P 打洞新增多出口自适应：并行向多组 STUN 探测、对齐服务端公网出口、扩展 POKE 端点通知（最多 8 个映射）以及 280ms 静默窗提前结束，校园网 / 多出口 NAT 下两端自动收敛到同一出口后走 UDP，仅在单向可达时回退 TCP。
  - 服务端（Qt 界面 + 核心）新增 GitHub Releases 自升级：检查最新 tag、下载 Linux 精简 tarball / Windows 安装包并校验 `SHA256SUMS`，升级前后执行 `--version` 校验（不符自动回滚），成功后自动重启；支持 `--version`、`--check-update`、`--self-update`、`--no-auto-update`。
  - Android 客户端启动时也检查 GitHub Releases，发现新版本后下载 APK、校验 SHA-256 并调起系统安装；「关于」新增「检查更新」入口，服务端概览页新增「软件更新」卡片（支持手动检查 + 启动自动检查/升级重启）；服务端界面与安卓「关于/设置」链接及 NOTICE 均已指向 `github.com/H-000-H/tethrlink`（NOTICE 同时保留最上游作者 `princesavsaviya/TethrLink`）。
  - 新增服务器开机自启动与锁屏支持：
    - Linux（Qt 服务端）：概览页新增「开机自启动（锁屏可运行）」开关，提供 `--enable-autostart` / `--disable-autostart` / `--autostart-status`；写入 `~/.config/autostart/tethrlink-server.desktop`，登录桌面后自动启动，锁屏期间保持运行并可输入锁屏密码解锁。
    - Windows（原生服务端）：新增 `--install-autostart` / `--uninstall-autostart` / `--autostart-status`，安装包会自动配置。有管理员权限时注册 `TethrLinkServer` 系统服务（LocalSystem 自动启动），在锁屏/登录界面以 SYSTEM 令牌在 `WinSta0\Winlogon` 桌面拉起独立实例，解锁后切回 `WinSta0\Default`，支持锁屏/登录界面画面与输入密码；取消 UAC 时降级为用户 Run 键登录自启动。服务日志位于 `C:\ProgramData\TethrLink\service.log`。
  - 修复 Android 平板唤醒/锁屏解锁后的远程输入：
    - 若息屏前软键盘处于开启状态，唤醒解锁后自动恢复软键盘；⌨ 按钮改为按 IME 实际可见性切换，避免息屏后状态残留导致需要点两次，可直接在平板软键盘输入电脑锁屏密码。
    - 外接/蓝牙键盘唤醒后继续走 HID 直发，软键盘聚焦与否两条路径都可输入电脑锁屏密码。
  - Windows 锁屏自启动增强：服务获取活动会话 SYSTEM 令牌失败时使用 LocalSystem 令牌切会话兜底；冷启动登录界面额外从 `settings.json` 读取 PSK。
  - 修复 Android 在旧连接尝试尚未结束时切换设备/手填地址被忽略、Tailscale（VPN 组网）模式仍去连上次测试遗留的 172.x 局域网 IP 的问题：新目标现在会排队并在旧尝试收尾后立即改连，非 USB 模式不再启动 USB 广播发现去误选局域网地址。已注册设备现在各自绑定模式与地址（切换模式会自动选中对应已注册设备，启动时自动修复被测试写脏的旧地址槽位），扫描/广播发现的电脑会自动登记进已注册设备，并取消独立的测速入口改为每台已注册设备上的「测速」按钮，对该设备测链路并应用推荐配置。测速推荐现在会识别 P2P 链路：Tailscale/组网地址只用于握手控制、视频走 P2P UDP 直连，不再用组网中继的 TCP 吞吐误判成弱网（参考最近一次真实 P2P 会话的 RTT/码率或按 P2P 直连档位评估）。服务端更新器遇到 GitHub API 403/匿名限流时自动回退到 Releases 页面跳转检查（不依赖 API 配额），`--check-update` 也会在终端输出检查结果与日志。
  - Linux `.deb` / `.rpm` / Arch `.pkg.tar.zst` 现在把 Qt、GStreamer 插件、FFmpeg、OpenSSL、Cairo、libei 等运行时依赖全部打进 `/opt/tethrlink` 并配启动包装脚本，和 Windows 单文件 exe 一样开箱即用（仅 glibc、显卡驱动、PipeWire / VA-API 来自系统），无需额外安装 qt6 / gstreamer / ffmpeg。

### 主要特性

- **扩展屏 / 镜像屏** — Linux（GNOME Wayland ScreenCast / RemoteDesktop）与 Windows（单进程 DXGI Desktop Duplication）服务端创建虚拟扩展屏或复制当前桌面；Android 平板为主力客户端，另有 Qt 6 桌面客户端。
- **低延迟视频** — 硬件编码 H.264 / H.265 / AV1 / JPEG（Linux 走 NVENC / VA-API，Windows 走 Media Foundation MFT），支持分辨率 / 帧率 / 码率选择与基于链路统计的自适应码率。
- **任意网络接入与 P2P 直连** — 支持 USB 共享、Wi-Fi 局域网自动发现、SSH 端口转发以及任意 VPN / 组网（Tailscale、EasyTier、ZeroTier、WireGuard 等）；自动多出口 STUN 探测与跨出口 / DNAT 感知双向 UDP 打洞，建立 RUDP + XOR FEC 直连隧道，绕开 VPN 中继。
- **原生输入** — 鼠标、原生多点触控、双指平滑滚动与惯性、长按右键、轻点拖拽、物理键盘（HID）与中文输入法整段上屏，以及双向剪贴板同步。
- **音频与系统控制** — Opus 音频回传、声音路由切换（仅平板出声 / 双方出声）、隐私模式（关闭主机屏幕背光）、远程重启 / 关机、扫码配对与投屏链路状态看板。

### 使用的语言与技术栈

| 模块 | 语言 / 框架 | 说明 |
|---|---|---|
| `server-cpp/` | **C++23** | 服务端核心：采集、硬件编码、加密、RUDP / P2P、输入注入、音频与剪贴板服务 |
| `qt-server/` | **C++ / Qt 6** | 跨平台服务端控制界面（Linux & Windows） |
| `qt-client/` | **C++ / Qt 6 + FFmpeg** | 桌面端接收客户端 |
| `android/android/` | **Kotlin + Jetpack Compose** | 平板主力客户端，MediaCodec 硬解 + libopus JNI |
| `qt-common/` | **C++ / Qt 6** | 项目内公共 Qt 组件（日志、页面基类等） |

外部依赖：GStreamer / PipeWire、libei、OpenSSL 3、libxcb + xcb-xfixes、Cairo、libopus、FFmpeg、Android SDK / NDK（详见仓库 README「外部依赖」）。

### 下载

| 平台 | 文件 | 说明 |
|---|---|---|
| Linux Debian / Ubuntu | `tethrlink-__VER__-linux-amd64.deb` | 服务端 + Qt 界面 + 桌面客户端 |
| Linux Fedora / RHEL | `tethrlink-__VER__-linux-x86_64.rpm` | 服务端 + Qt 界面 + 桌面客户端 |
| Linux Arch | `tethrlink-__VER__-linux-x86_64.pkg.tar.zst` | 服务端 + Qt 界面 + 桌面客户端 |
| Windows x64 | `tethrlink-__VER__-windows-x64.exe` | 单文件静默安装包（`tethrlink-server.exe` + `tethrlink-core.exe`） |
| Android | `tethrlink-__VER__-android.apk` | 平板客户端（arm64-v8a） |
| Linux 自升级包 | `tethrlink-__VER__-linux-x64.tar.gz` | 服务端自升级用精简可执行文件 |

### 安装提示

- **Debian / Ubuntu**：`sudo apt install ./tethrlink-__VER__-linux-amd64.deb`
- **Fedora / RHEL**：`sudo dnf install ./tethrlink-__VER__-linux-x86_64.rpm`
- **Arch Linux**：`sudo pacman -U ./tethrlink-__VER__-linux-x86_64.pkg.tar.zst`
- **Windows**：直接运行单文件 `.exe`（双击静默解压并启动，无需 zip 或额外下载）
- **Android**：安装 APK，扫码配对或填写电脑地址后连接
