# TethrLink

低延迟跨平台无线/有线扩展屏与镜像投屏套件：**Linux（GNOME Wayland）与 Windows 单进程服务端 + Android 平板主力客户端 + Qt 桌面客户端**。

核心特性：
- **单进程零拷贝推流**：
  - **Linux**：进程内 PipeWire + GStreamer（NVENC / VA-API / SVT-AV1，H.264 / H.265 / AV1 / JPEG）+ 4 槽无锁发送环直推 RUDP/TCP。
  - **Windows**：单进程 DXGI Desktop Duplication + D3D11 GPU 缩放 + Media Foundation 硬件 MFT（NVENC / QSV / AMF）+ CNG 原生加密 + Winsock2 RUDP 直推（支持 GitHub Actions 自动打包便携版）。
- **校园网 / 复杂网络穿透直连**：支持任意虚拟组网 / VPN（Tailscale、EasyTier、ZeroTier、WireGuard 等）作为信令入口，并自动进行**多运营商并行 STUN + 跨出口 / DNAT 感知双向 UDP 打洞**，在 AP 隔离网络下绕过 VPN 中继直接建立 P2P 低延迟直连。
- **低延迟原生双模输入**：支持鼠标 + 原生多点触控共存（Linux `libei` EIS 亚像素平滑滚动 + 零延迟甩动惯性；Windows `SendInput` + `InjectTouchInput`），实时触控/鼠标经 **RUDP 带内通道（`kTypeInput = 9`）** 直连低延迟回传，绕开 VPN TCP 队头阻塞。
- **热路径极致优化**：AES-128-GCM 零拷贝解密、协商式 **SipHash-2-4** 视频分片快速校验（`fmac=1`）、64 位字宽 XOR FEC 前向纠错、编译期/预计算 O(1) 扁平查表与零分配收包池。

## 目录结构

```text
tethrlink/
├── server-cpp/               # 服务端核心 (C++23, tethrlink-core / tethrlink-core.exe)
│   ├── src/platform/linux/   #   Wayland 进程内 GStreamer 管线、libei EIS 输入、点击反馈叠层
│   ├── src/platform/win32/   #   DXGI + MF 硬件编码、InjectTouchInput、CNG 加密、Winsock2 RUDP
│   ├── src/session/          #   跨平台握手、ABR/FEC 统计循环与会话编排
│   ├── src/proto/            #   二进制输入协议与 TLX1 能力扩展块
│   ├── src/net/              #   多出口 STUN、TLU1 RUDP、SipHash-2-4、发现/剪贴板/音频服务
│   └── src/core/             #   配置、加密鉴权、几何推导、硬件编码探测与线程调优
├── qt-server/                # 服务端图形控制端 (Qt 6, tethrlink-server，支持 Linux & Windows)
├── android/android/          # Android 平板客户端 (Kotlin + Jetpack Compose + libopus JNI)
├── qt-client/                # Qt 桌面客户端 (Linux / Windows)
├── qt-common/                # Qt 公共组件（日志、页面基类等）
└── .github/workflows/        # Linux & Windows 自动编译与便携包构建工作流
```

## 快速构建

### 1. Linux 服务端（`tethrlink-core` + `tethrlink-server`）

```sh
# 服务端核心（C++23，默认 Clang）
cmake -S server-cpp -B server-cpp/build -DCMAKE_BUILD_TYPE=Release
cmake --build server-cpp/build -j
ctest --test-dir server-cpp/build --output-on-failure

# 可选：安装到系统路径（供 tethrlink-server 默认查找）
sudo install -m 755 server-cpp/build/tethrlink-core /usr/bin/tethrlink-core

# Qt 6 控制界面（公共组件位于 qt-common/）
cmake -S qt-server -B qt-server/build -DCMAKE_BUILD_TYPE=Release
cmake --build qt-server/build -j
```

Linux 依赖：CMake ≥ 3.25、Clang/GCC（C++23）、GStreamer 1.0 及插件、PipeWire、OpenSSL 3、`libei-1.0`、`libxcb` / `xcb-xfixes`、`libopus`（可选，无则回落 PCM）、Qt 6（仅 `qt-server`）。

### 2. Windows 服务端（`tethrlink-core.exe` + 便携包）

```sh
# 在 Linux 上使用 MinGW-w64 交叉编译零依赖 tethrlink-core.exe
cmake -S server-cpp -B server-cpp/build-win \
    -DCMAKE_TOOLCHAIN_FILE="$PWD/server-cpp/cmake/mingw-w64-x86_64.cmake" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build server-cpp/build-win -j
```

推送到 `main` 分支也会自动触发 [`.github/workflows/build-windows.yml`](.github/workflows/build-windows.yml)，使用 MSVC + Qt 6 编译打包完整的 `tethrlink-windows-x64.zip` 便携包。

### 3. Android 平板客户端

```sh
cd android/android
JAVA_HOME=/usr/lib/jvm/java-17-openjdk ./gradlew testDebugUnitTest assembleDebug --no-daemon
adb install -r -d app/build/outputs/apk/debug/app-debug.apk
```

Android 依赖：JDK 17、Gradle 8.7、AGP 8.6.1、Android SDK 35。

## 运行与端口

```sh
# 启动图形控制界面（按 TETHRLINK_SERVER_BIN → /usr/bin → /usr/local/bin → 开发树 查找核心）
tethrlink-server

# 单独命令行运行核心
tethrlink-core control        # stdin/stdout 行式 JSON 控制协议
tethrlink-core probe          # 探测硬件编码器与显示设备
```

| 端口 | 协议 | 用途 |
|---|---|---|
| `51137` | TCP / UDP | 握手、加密控制与输入；打洞成功后视频与实时触控/鼠标直走 `TLU1` RUDP |
| `51138` | TCP | 吞吐测速 |
| `51139` | TCP | `TLCB1` 双向剪贴板同步（XFixes 3.0 事件驱动） |
| `51140` | TCP | `TLAU1` 音频下发（Opus 48kHz / PCM 回退） |
| `8765` | UDP | 局域网发现广播 |
| `8766` | UDP | `TLSTAT` 服务端每秒链路统计推送 |
| `8767` | UDP | `TLDISC` 单播主机指纹查询 |

> **退出提示（Linux）**：请使用正常停止按钮或 `SIGTERM` 退出，避免 `kill -9`，防止 Mutter ScreenCast/RemoteDesktop 会话未走 `Stop()` 导致抑制计数泄漏。

## 外部依赖

| 库 / 组件 | 使用位置 | 用途 |
|---|---|---|
| Qt 6（Core / Widgets / Network / Multimedia） | `qt-server/`、`qt-client/` | 桌面控制界面与桌面客户端 GUI |
| OpenSSL 3（`libcrypto`） | `server-cpp/`、`qt-client/` | AES-128-GCM / AES-CTR+HMAC 帧加密、HKDF 会话密钥派生 |
| GStreamer 1.0 + PipeWire | `server-cpp/`（Linux） | 采集、缩放与硬件编码管线 |
| libei（`libei-1.0`） | `server-cpp/`（Linux） | Wayland EIS 原生指针 / 触控 / 滚动注入 |
| libxcb + xcb-xfixes | `server-cpp/`（Linux） | X11/XWayland 剪贴板事件驱动同步 |
| Cairo | `server-cpp/`（Linux） | 点击反馈叠层渲染 |
| libopus | 服务端音频、Android 客户端 | 音频 Opus 编解码（Android 端使用项目内置的 `arm64-v8a` 静态库） |
| FFmpeg（`libavcodec` / `libavformat` / `libavutil` / `libswscale`） | `qt-client/` | 桌面客户端视频解码 |
| libqrencode（可选） | `qt-server/` | 二维码生成（未安装时使用项目内编码器） |
| Android SDK / NDK、Kotlin、Jetpack Compose / AndroidX | `android/android/` | Android 平板客户端界面与硬件解码（MediaCodec） |

## 文档索引

| 文档 | 说明 |
|---|---|
| [`SUMMARY.md`](SUMMARY.md) | **权威架构与协议手册**：模块设计、全协议字节定义、P2P/RUDP、性能优化与排查 |
| [`STYLE.md`](STYLE.md) | **C++23 编码规范**：排版、RAII、`pse::Result`、预计算查表与「禁止轮询」铁律 |
| [`CHANGELOG.md`](CHANGELOG.md) | **版本变更记录**：按里程碑整理的核心演进 |
| [`android/README.md`](android/README.md) | Android 客户端构建、接入模式、P2P 状态看板与源码结构 |
| [`qt-client/README.md`](qt-client/README.md) | Qt 桌面客户端（Linux / Windows）构建与功能说明 |

## 许可

本项目遵循 **GNU General Public License v3.0**（SPDX：`GPL-3.0-only`，见 [`LICENSE`](LICENSE) 与 [`NOTICE`](NOTICE)）。
