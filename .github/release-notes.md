[English](#english) · [中文](#中文)

---

<a id="english"></a>

## English

**TethrLink __TAG__** is a low-latency cross-platform extended / mirrored display suite. It turns an Android tablet or a second computer into an extra screen for a Linux (GNOME Wayland) or Windows host, bridging video, audio, mouse, native multi-touch, keyboard / IME input, clipboard and system controls in both directions.

### What's new in __TAG__

- **Privacy mode (host display blackout) fixes & Windows support**
  - Fixed "privacy mode can be turned on but never off": the server now pushes the privacy state back to the client (`subtype=2` control frame) whenever it changes, so the tablet button reflects the real state instead of staying stuck on "on" and re-sending `true`.
  - Qt/Linux desktop privacy switch now actually reaches the backend (`ServerBackend::set_privacy`) instead of only editing a local config copy; UI state is read from the core's real state.
  - With no active session, toggling privacy only records the intent and shows the hint "takes effect after client connects" without blacking out the host display (so you are never locked out); on service stop the display is restored and intent cleared.
  - Windows hosts now support privacy mode: a topmost full-screen black overlay window marked with `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` blacks out the physical displays while staying excluded from DXGI Desktop Duplication capture (and click-through for remote input), so the remote picture is unaffected and stays controllable; on systems without exclude-from-capture support it falls back to gamma-ramp blackout, and the overlay/gamma is restored on exit / session end. Added `InputType::Privacy` handling, status frame push, real `privacy` config/state reporting, and Qt control-channel plumbing.
- **Windows client fixes**
  - The NSIS installer now creates Desktop and Start Menu shortcuts (`TethrLink.lnk`) pointing to `tethrlink-server.exe`.
  - Remote mouse cursor is visible again: capture now reads `PointerPosition` / `GetFramePointerShape` and composites the cursor into the desktop frame (GPU shader blending, CPU fallback overlay), including mouse-only updates with cached clean desktop.
  - Fixed touch injection dying after a while: touch frames are now diffs between desired contact state and kernel state, with `ERROR_TIMEOUT` retry, forced release / re-init on state desync, and stall/new-touch recovery for the custom-title-bar drag pseudo-mouse so later touches are never swallowed.
- **Keep host awake while streaming (fixes tablet unable to wake host into login screen)**
  - Linux: while a streaming session is active, the server holds systemd-logind sleep/idle inhibitors and a GNOME SessionManager suspend+idle inhibitor (auto-released on disconnect). The host no longer auto-suspends or blanks/locks itself mid-session, so tablet input keeps working and can unlock the login screen.
  - Windows: session threads use `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)` to block sleep and display-off during streaming, restoring the default state on disconnect.
- **Android input & UI fixes**
  - Single-finger and two-finger scroll axis locking rewritten with pixel thresholds (`ScrollAxisLocker`) and strict single-axis lock for flings, fixing remote vertical swipes leaking horizontal scroll.
  - Dashboard now includes Caps Lock / Shift / Ctrl / Alt / Tab / Esc and other common combo keys for keyboard-less control.
  - Fixed IME composition/deletion glitches, adaptive FPS downgrade expiry, and P2P STUN exit-target negotiation (server-driven).
- **Linux capture performance**
  - Fixed GPU colour-conversion path causing stutter/judder when moving any application window.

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

- **隐私模式（关闭主机物理屏幕背光）修复与 Windows 支持**
  - 修复「隐私模式只能开不能关」：服务端在隐私状态变化时会把状态通过控制帧（`subtype=2`）回推给平板，按钮不再停留在「开」而一直重复发送 `true`。
  - 修复 Qt/Linux 桌面端隐私开关无效：现在会真正通知后端（`ServerBackend::set_privacy`），不再只改控制层本地配置副本；界面状态改为读取核心真实状态。
  - 无会话时切换隐私只记录意图并提示「客户端连接后生效」，不会立刻关黑主机屏幕把人锁在外面；停服务时恢复亮度并清空隐私意图。
  - Windows 主机新增隐私模式：使用带 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 的置顶全屏黑色叠层窗口遮挡物理屏幕，该窗口不参与 DXGI Desktop Duplication 采集且点击穿透（远端画面与操控均不受影响）；不支持 exclude-from-capture 的系统回退到 gamma ramp 拉黑，退出/会话结束会恢复。同时接入 `InputType::Privacy`、状态控制帧下发、真实 `privacy` 配置/状态上报与 Qt 控制通道。
- **Windows 客户端修复**
  - NSIS 安装包现在会创建桌面与开始菜单快捷方式（`TethrLink.lnk`），指向 `tethrlink-server.exe`。
  - 修复远端看不见鼠标：采集端读取 `PointerPosition` / `GetFramePointerShape` 并把光标合成进桌面帧（GPU Shader 混合，CPU 回退路径叠加），纯鼠标移动帧复用干净桌面重绘。
  - 修复触控一段时间后失效：触摸注入改为期望状态与内核状态对账，`ERROR_TIMEOUT` 重试、状态失步时强制释放并重新初始化；自绘顶栏拖拽伪鼠标增加超时与新按下兜底，避免吞掉后续触摸。
- **投屏期间阻止主机休眠/息屏（修复休眠后平板无法唤醒进登录界面）**
  - Linux：投屏会话期间同时持有 systemd-logind（sleep/idle）与 GNOME SessionManager（挂起+空闲）抑制器，断开自动释放；主机不再在投屏中途自动休眠或息屏锁屏，平板输入可持续工作并解锁登录界面。
  - Windows：会话线程使用 `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)` 阻止休眠与息屏，断开恢复默认。
- **Android 输入与界面修复**
  - 单指/双指滚动主轴锁定改用像素阈值（`ScrollAxisLocker`），惯性滑动同样严格锁定单轴，修复远端竖向滑动漏出横向滚动。
  - 看板新增 Caps Lock / Shift / Ctrl / Alt / Tab / Esc 等常用组合键按钮，无键盘时也能控制大小写与常用快捷键。
  - 修复输入法组字/删除异常、自适应降帧过期问题，P2P STUN 出口目标改为服务端下发。
- **Linux 采集性能**
  - 修复 GPU 转色路径导致的移动任意应用窗口时窗口卡顿/掉帧问题。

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
