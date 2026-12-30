[English](#english) · [中文](#中文)

---

<a id="english"></a>

## English

**TethrLink __TAG__** is the first release of a low-latency cross-platform extended / mirrored display suite. It turns an Android tablet or a second computer into an extra screen for a Linux (GNOME Wayland) or Windows host, bridging video, audio, mouse, native multi-touch, keyboard / IME input, clipboard and system controls in both directions.

### Highlights

- **Extended & mirrored display** — Linux (GNOME Wayland ScreenCast / RemoteDesktop) and Windows (single-process DXGI Desktop Duplication) hosts create a virtual extended screen or mirror the primary desktop; Android tablet is the primary client, with a Qt 6 desktop client as an alternative receiver.
- **Low-latency video** — Hardware encoding with H.264 / H.265 / AV1 / JPEG (NVENC / VA-API / SVT-AV1 on Linux, Media Foundation MFT on Windows), selectable resolution / frame rate / bitrate, and adaptive bitrate control driven by link statistics.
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
| Windows x64 | `tethrlink-__VER__-windows-x64.zip` | Portable bundle (`tethrlink-server.exe` + `tethrlink-core.exe`) |
| Android | `tethrlink-__VER__-android.apk` | Tablet client (arm64-v8a) |

### Installation

- **Debian / Ubuntu**: `sudo apt install ./tethrlink-__VER__-linux-amd64.deb`
- **Fedora / RHEL**: `sudo dnf install ./tethrlink-__VER__-linux-x86_64.rpm`
- **Arch Linux**: `sudo pacman -U ./tethrlink-__VER__-linux-x86_64.pkg.tar.zst`
- **Windows**: unzip and run `tethrlink-server.exe` (keep `tethrlink-core.exe` in the same folder)
- **Android**: install the APK, scan the pairing QR code or enter the PC address to connect

---

<a id="中文"></a>

## 中文

**TethrLink __TAG__** 首个正式版本：低延迟跨平台扩展屏 / 镜像投屏套件。把 Android 平板或另一台电脑变成 Linux（GNOME Wayland）/ Windows 主机的第二块屏幕，画面、声音、鼠标、原生多点触控、键盘 / 输入法、剪贴板和系统控制双向打通。

### 主要特性

- **扩展屏 / 镜像屏** — Linux（GNOME Wayland ScreenCast / RemoteDesktop）与 Windows（单进程 DXGI Desktop Duplication）服务端创建虚拟扩展屏或复制当前桌面；Android 平板为主力客户端，另有 Qt 6 桌面客户端。
- **低延迟视频** — 硬件编码 H.264 / H.265 / AV1 / JPEG（Linux 走 NVENC / VA-API / SVT-AV1，Windows 走 Media Foundation MFT），支持分辨率 / 帧率 / 码率选择与基于链路统计的自适应码率。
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
| Windows x64 | `tethrlink-__VER__-windows-x64.zip` | 便携包（`tethrlink-server.exe` + `tethrlink-core.exe`） |
| Android | `tethrlink-__VER__-android.apk` | 平板客户端（arm64-v8a） |

### 安装提示

- **Debian / Ubuntu**：`sudo apt install ./tethrlink-__VER__-linux-amd64.deb`
- **Fedora / RHEL**：`sudo dnf install ./tethrlink-__VER__-linux-x86_64.rpm`
- **Arch Linux**：`sudo pacman -U ./tethrlink-__VER__-linux-x86_64.pkg.tar.zst`
- **Windows**：解压后运行 `tethrlink-server.exe`（同目录保留 `tethrlink-core.exe`）
- **Android**：安装 APK，扫码配对或填写电脑地址后连接
