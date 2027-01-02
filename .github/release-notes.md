[English](#english) · [中文](#中文)

---

<a id="english"></a>

## English

**TethrLink __TAG__** is a low-latency cross-platform extended / mirrored display suite. It turns an Android tablet or a second computer into an extra screen for a Linux (GNOME Wayland) or Windows host, bridging video, audio, mouse, native multi-touch, keyboard / IME input, clipboard and system controls in both directions.

### What's new in __TAG__

- **Fixed "1 FPS / red badge" freezes and spurious disconnects on direct-P2P overlay links**
  - On wide / overlay links, single-chunk frames (typical for a static desktop) were not protected by FEC: one lost packet killed the whole frame, the decoder dropped every following P-frame and waited for a new IDR, so even ~1% random loss kept the picture nearly frozen at ~1 FPS while hammering the server with keyframe requests. Single-chunk frames are now sent twice on links with RTT ≥ 40 ms or recent NACKs (receiver deduplicates by frame+index; worst-case overhead ≤ ~0.6 Mbps), and 2–3 chunk frames now also get FEC parity, so isolated losses heal without a retransmission round trip.
  - Keyframe backoff is now tiered by RTT: high-latency relays (≥ 220 ms) still back off up to 1.4 s, while direct overlay links (~100 ms) cap at 700 ms instead of freezing the picture for 1.4 s after every loss.

- **Server no longer tears down sessions on brief TCP-fallback stalls**
  - The TCP-fallback video write timeout used by the RUDP tunnel was only 5 s, so a short tablet network handoff or stall made the pipeline exit and the server end the session on its own. It now matches the 20 s direct-TCP timeout, and the session survives transient stalls.

- **Wide-network stability: no more initial black screen / latency spikes / reconnect loops**
  - Adaptive sessions on wide / VPN-overlay links now start at the client-configured bitrate floor (e.g. 4000 kbps) instead of the link-derived maximum (~8.7 Mbps), and only probe upward slowly once stable. Previously the very first IDR saturated 3–5 Mbps Tailscale / hotspot paths, causing packet loss, 140 ms+ P95 jitter, black first frames and TCP fallback.
  - Repeated keyframe requests on wide links now back off (350 ms → 700 ms → 1.4 s) when the client asks again within 1.2 s of the last IDR, preventing IDR storms from doubling the effective bitrate and collapsing the link.

- **Linux: screen-off / lock-screen remote access restored**
  - Fixed systemd-logind inhibition being issued on the session bus instead of the system bus (so power-key/idle suspend was never actually blocked); the control service now holds a persistent sleep-only inhibitor while running, letting the host blank/lock the screen but never suspend, so the tablet can always reconnect after the display turns off.
  - Connecting now wakes the display and resets the idle timer (neutral ±1 px relative mouse nudge via `/dev/uinput`, matching the Windows wake path) before the virtual display and capture pipeline start, so the lock screen / desktop lights up instead of staying black.
  - Explicit "Sleep" requested from the tablet briefly releases the session and persistent inhibitors so the suspend still executes; the persistent inhibitor is restored automatically afterwards.

- **Fixed 82 ms-link keyframe freeze ("PPT" stutter) and P2P overlay mislabeling**
  - Reduced server keyframe cooldown from 1000–2200 ms to 350–900 ms and client keyframe-request cooldown to 350 ms (keyframe-gate retry 400 ms), so a single lost frame no longer freezes the picture for 1–2 s on a normal cellular/overlay path; raster pacing (`adaptiveJitterSmooth`) now only activates above 140 ms RTT instead of 80 ms.
  - Adaptive bitrate now honours the configured bitrate floor on wide/VPN links (previously clamped down to 2500 kbps even when the floor was 4000 kbps).
  - Android link badge now treats Tailscale/virtual-overlay UDP with RTT ≤ 180 ms as direct P2P (`P2P 覆盖网直达`) instead of mislabeling 82 ms cellular direct paths as `DERP relay`, eliminating the badge flapping between P2P and VPN·UDP.

- **Unified desktop app: Remote-control client integrated into `TethrLink Server`**
  - Merged the standalone Qt desktop client (`qt-client`) directly into `tethrlink-server` (new **Remote Control → Remote PC** sidebar workspace) with a single cross-platform binary on both Linux (OpenSSL + FFmpeg) and Windows (zero-dependency CNG + Media Foundation H.264/HEVC).
  - Fixed fixed-width 64-byte `TLHELO` handshake framing, safe teardown on exit, UDP packet-loss keyframe recovery (`keyframeNeeded` → `requestKeyframe`), and Windows `tethrlink-core.exe --version` reporting.

- **Android: Auto-enable privacy screen on connect**
  - Added a new **"Auto privacy screen on connect"** switch in Settings → Overview → Behaviour (default off). When enabled, the client automatically requests host privacy mode as soon as the encrypted session connects, and host display restores automatically on disconnect.

- **Extreme hot-path, RUDP/FEC & parallel P2P connection optimizations**
  - **C++ RUDP / FEC (`server-cpp`)**: Power-of-2 send-ring bitmask indexing, AVX2/SSE2/NEON 32B/iter SIMD `xor_bytes_fast`, first-chunk direct `memcpy` FEC + batched `sendmmsg` FEC emission, Linux `recvmmsg` (up to 32 packets/syscall), Windows lock-free atomic `peer_packed_` endpoint + dedicated NACK resend worker thread + RTT-adaptive heartbeat.
  - **Parallel connect & event-driven P2P**: Linux fast IPv4 literal parser + 10-minute STUN DNS cache, single-pass `eventfd`+`poll` `PunchWaiter` (zero 50 ms `SO_RCVTIMEO` polling); Android removes the dead 350 ms pre-connect wait and fans out TCP connect + UDP 8767 fingerprint + STUN probe in parallel (skipping STUN on LAN/USB).
  - **Android RUDP & Crypto**: Eliminated 2×–3× duplicate MAC verification per packet (`feedVerifiedPacket`), zero-allocation `Inet4Address` matching, 64-bit `LongArray` chunk bitset with `Long.numberOfTrailingZeros` O(missing) NACK generation and O(1) FEC readiness check, 64-bit word-wide `xorBytesInPlace`, and per-session GCM salt caching.

- **Second-pass latency & smoothness optimizations**
  - **Windows async hardware encoder event pump**: Replaced per-frame `Sleep(1)`/`yield()` polling in `MfEncoder` with a COM `IMFAsyncCallback` (`BeginGetEvent` + Win32 `Event` + `WaitForSingleObject`), cutting 1–2 ms of wakeup latency per frame on Intel QSV / NVIDIA NVENC / AMD AMF.
  - **Windows high-resolution frame pacing & GPU copy skip**: Replaced `Sleep`+`yield` pacing with `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` for sub-millisecond cadence; DXGI capture skips the redundant full-screen GPU `CopyResource` when the cursor is hidden.
  - **Android handshake & decoder**: Replaced `Thread.sleep` polling in `readUdpCoordinate` with kernel-blocking `socket.soTimeout` reads, eliminated per-frame 4B header allocations on TCP fallback, added Qualcomm/MediaTek/C2 vendor low-latency `MediaFormat` hints (with automatic fallback), and enabled IDR-triggered stale non-config queue flush in low-latency mode to prevent latency snowballing.

- **Windows SYSTEM relay, wake, privacy & scroll clarity**
  - Service-hosted SYSTEM relay penetrates UIPI / UAC / Winlogon secure desktops; fixed GUI control relay startup responsiveness and raised default VBV buffer + scroll-motion VBV boost for sharp fast scrolling.
  - Added `--screen-off` zero-backlight stay-online mode, connect-time interactive display wake (`PowerRequestDisplayRequired` + `SC_MONITORPOWER -1` + neutral 0-net-offset relative `SendInput` on active input desktop) for DPMS-off desktops, and privacy-mode touch-visualization / keyboard-backlight restoration fixes.

### Highlights

- **Extended & mirrored display** — Linux (GNOME Wayland ScreenCast / RemoteDesktop) and Windows (single-process DXGI Desktop Duplication) hosts create a virtual extended screen or mirror the primary desktop; Android tablet is the primary client, with a Qt 6 desktop client as an alternative receiver.
- **Low-latency video** — Hardware encoding with H.264 / H.265 / AV1 / JPEG (NVENC / VA-API on Linux, Media Foundation MFT on Windows), selectable resolution / frame rate / bitrate, and adaptive bitrate control driven by link statistics.
- **Any network, P2P direct** — USB tethering, Wi-Fi LAN auto-discovery, SSH port forwarding, and any VPN / overlay network (Tailscale, EasyTier, ZeroTier, WireGuard, etc.). Multi-exit STUN probing and cross-exit / DNAT-aware bidirectional UDP hole punching establish a direct RUDP + XOR FEC tunnel, bypassing VPN relays.
- **Native input** — Mouse, native multi-touch, smooth two-finger scrolling with inertia, long-press right click, tap-and-drag, physical keyboard (HID) and IME text input, plus bidirectional clipboard sync.
- **Audio & system control** — Opus audio streaming, audio routing (tablet-only / both sides), privacy mode (host display blackout), remote reboot / shutdown, QR-code pairing, and an in-stream link statistics board.

### Downloads

| Platform | File | Notes |
|---|---|---|
| Linux Debian / Ubuntu | `tethrlink-__VER__-linux-amd64.deb` | Server + integrated desktop remote-control UI |
| Linux Fedora / RHEL | `tethrlink-__VER__-linux-x86_64.rpm` | Server + integrated desktop remote-control UI |
| Linux Arch | `tethrlink-__VER__-linux-x86_64.pkg.tar.zst` | Server + integrated desktop remote-control UI |
| Linux (self-update) | `tethrlink-__VER__-linux-x64.tar.gz` | Slim binaries archive used by server self-update |
| Windows x64 | `tethrlink-__VER__-windows-x64.exe` | Single-file NSIS installer (`tethrlink-server.exe` with integrated client + `tethrlink-core.exe`) |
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

- **修复直连 P2P 单包丢失导致的「1 FPS 红点」卡死与短暂卡顿自断开会话**
  - 覆盖网/广域链路上，单分片小帧（静态桌面下大量重复 P 帧都是单分片）没有 FEC 保护：丢一个包就是整帧丢失，客户端只能丢弃后续 P 帧等下一张 IDR，约 1% 的随机丢包就能让画面长期停在上一帧（徽标只显示 1 FPS 红点）并不断向服务端请求关键帧。现在 RTT ≥ 40ms 或近期出现过 NACK 时，单分片小帧会补发一份相同密文包（客户端按 frame+index 去重，最坏额外开销 ≤ 约 0.6 Mbps），2~3 分片帧也纳入 FEC 保护，孤立丢包无需等重传即可本地自愈。
  - 关键帧退避按延迟分档：真正的高延迟中继（RTT ≥ 220ms）仍退避到 1.4 秒，Tailscale 直连（约 100ms）上限降到 700ms，丢一帧不再一冻就 1.4 秒。

- **修复服务端在 TCP 回退短暂卡顿时自行断开会话**
  - RUDP 隧道 TCP 回退的视频写超时只有 5 秒，平板切网/弱网短暂卡顿就会触发管线退出并由服务端主动结束会话（用户看到「服务器自己断开」）。现改为与直连 TCP 视频路径一致的 20 秒写超时，短暂卡顿不再把整条会话判死。

- **跨网稳定性：修复刚连接黑屏、延迟飙高与反复重连**
  - 跨网/覆盖网（Tailscale、移动热点等）自适应会话改为按客户端配置的码率底线起步（如 4000 kbps），不再直接按链路推导上限（约 8.7 Mbps）起播；稳定后再由 ABR 逐步上探。此前首张 IDR 就会把 3~5 Mbps 的链路瞬间打满，引发丢包、P95 延迟 140ms+、首帧黑屏甚至回退 TCP 后断开。
  - 跨网链路关键帧请求加入退避：上一次 IDR 发出后 1.2 秒内客户端又来要关键帧，冷却按 350ms → 700ms → 1.4s 递增，避免丢包时每 350ms 重发一张 100KB+ IDR 把有效码率翻倍、把链路彻底打死。

- **Linux 修复息屏/锁屏后无法远程连接与点亮屏幕**
  - 修复 systemd-logind 抑制误用会话总线（应为系统总线）导致从未真正阻止挂起的问题；控制服务运行期间常驻申请「仅阻止 sleep」抑制，允许主机息屏/锁屏但不会挂起，息屏后平板仍能连上。
  - 客户端接入时先通过 `/dev/uinput` 发一组净位移为 0 的相对鼠标微移（+1px/-1px）重置空闲计时并点亮显示器，再创建虚拟屏与采集管线，避免息屏状态下首帧黑屏，锁屏界面可直接显示并输入密码解锁（与 Windows 唤醒路径对齐）。
  - 平板主动点「睡眠」时临时释放会话级与常驻抑制，保证挂起指令能执行，5 秒后常驻抑制自动恢复。

- **修复 82ms 链路关键帧冻结（卡成 PPT）与 P2P 覆盖网误标**
  - 服务端关键帧冷却由 1000~2200ms 降回 350~900ms，客户端关键帧请求冷却固定 350ms（等待门限重试 400ms），蜂窝/组网正常 82ms 链路上丢一帧不再冻结 1~2 秒；画面微平滑（`adaptiveJitterSmooth`）门槛由 P95 80ms 提高到 140ms，避免正常高延迟直连被额外加帧缓冲。
  - 自适应码率在广域/VPN 链路改为尊重客户端配置的码率底线（此前设置 4000 kbps 仍会被硬压到 2500 kbps）。
  - 安卓链路徽标把 RTT ≤ 180ms 的 Tailscale/虚拟组网 UDP 判定为 `P2P 覆盖网直达`，不再把 82ms 的正常直连误标成 `DERP 中继`，消除徽标在 P2P 与 VPN·UDP 之间来回跳变。

- **桌面端一体化：远控客户端直接集成进 `TethrLink 服务端`**
  - 将原独立 Qt 桌面客户端（`qt-client`）直接合入 `tethrlink-server`（侧栏新增「远程控制 → 远控电脑」工作区），Linux（OpenSSL + FFmpeg）与 Windows（零外部依赖 CNG + Media Foundation H.264/HEVC）统一单应用维护。
  - 修复桌面端 `TLHELO` 固定 64 字节名称握手帧、退出析构崩溃、UDP 丢帧关键帧请求恢复（`keyframeNeeded` → `requestKeyframe`），以及 Windows `tethrlink-core.exe --version` 输出。

- **安卓新增「连接后自动开启隐私屏」功能键**
  - 在设置页「概览」→「行为」分组新增 **「连接后自动开启隐私屏」** 开关（默认关闭）。开启后进入投屏即自动请求熄灭电脑屏幕（画面与声音继续），断开后自动恢复。

- **全链路热路径、RUDP/FEC 与并行 P2P 建连极限优化**
  - **C++ RUDP / FEC（`server-cpp`）**：发送环改为 2 的幂位掩码索引；AVX2/SSE2/NEON 32B/轮 SIMD `xor_bytes_fast`；FEC 首片直接 `memcpy` + `sendmmsg` 批量发出；Linux 收包改为 `recvmmsg`（单次系统调用最多收 32 包）；Windows 改为无锁原子 `peer_packed_` + 独立 NACK 补发线程 + RTT 自适应心跳。
  - **并行建连与事件驱动打洞**：Linux 零 `getaddrinfo` IPv4 快速解析 + 10 分钟 STUN DNS 缓存，`eventfd` + `poll` 单遍事件驱动 `PunchWaiter`（彻底去掉 50ms `SO_RCVTIMEO` 轮询）；Android 移除建连前 350ms 死等，TCP 握手 + UDP 8767 指纹查询 + STUN 探测三路协程并行扇出（同网段/USB 自动跳过 STUN）。
  - **Android RUDP 与加密**：消除每包 2~3 次重复 MAC 校验（`feedVerifiedPacket`）、零分配 `Inet4Address` 比对、64 位 `LongArray` 分片位图 + `Long.numberOfTrailingZeros` 实现 O(missing) NACK 与 O(1) FEC 判定、64 位字宽 `xorBytesInPlace`、会话级 GCM 盐值预计算。

- **第二轮延迟与流畅度深度优化**
  - **Windows 异步硬编事件泵**：`MfEncoder` 用 COM `IMFAsyncCallback`（`BeginGetEvent` + Win32 `Event` + `WaitForSingleObject`）替换每帧 `Sleep(1)` / `yield()` 轮询，消除 Intel QSV / NVENC / AMF 每帧 1~2ms 唤醒延迟。
  - **Windows 高精度帧节拍与 GPU 零冗余拷贝**：改用 `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` 实现亚毫秒级帧节拍；光标不可见时 DXGI 采集跳过整屏 GPU `CopyResource`，直接将干净帧送入 `VideoProcessorBlt`。
  - **Android 握手阻塞读与硬解优化**：`readUdpCoordinate` 用 `socket.soTimeout` 内核阻塞读替代 `Thread.sleep` 轮询；TCP 回退帧头复用 4B 缓冲零分配；补充高通/联发科/C2 厂商低延迟 `MediaFormat` 键（带自动回退）；低延迟模式遇新 IDR 关键帧自动清理队列中积压的旧非配置帧（保留 SPS/PPS），防止延迟滚雪球。

- **Windows SYSTEM 服务中继、息屏唤醒、隐私屏与滚动清晰度优化**
  - 服务化 SYSTEM 中继后端穿透 UIPI / UAC / Winlogon 安全桌面，修复 GUI 控制中继启动无响应，加大默认 VBV 缓冲并在快速滚动时动态提升瞬时 VBV 余量。
  - 新增 `--screen-off` 仅压零背光保持在线模式；客户端接入瞬间在活动输入桌面触发 `PowerRequestDisplayRequired` + `SC_MONITORPOWER -1` + 零净位移鼠标微动唤醒普通 DPMS 息屏主机；修复隐私屏触控点、遮挡与键盘背光异常恢复。

### 主要特性

- **扩展屏 / 镜像屏** — Linux（GNOME Wayland ScreenCast / RemoteDesktop）与 Windows（单进程 DXGI Desktop Duplication）服务端创建虚拟扩展屏或复制当前桌面；Android 平板为主力客户端，另有 Qt 6 桌面客户端。
- **低延迟视频** — 硬件编码 H.264 / H.265 / AV1 / JPEG（Linux 走 NVENC / VA-API，Windows 走 Media Foundation MFT），支持分辨率 / 帧率 / 码率选择与基于链路统计的自适应码率。
- **任意网络接入与 P2P 直连** — 支持 USB 共享、Wi-Fi 局域网自动发现、SSH 端口转发以及任意 VPN / 组网（Tailscale、EasyTier、ZeroTier、WireGuard 等）；自动多出口 STUN 探测与跨出口 / DNAT 感知双向 UDP 打洞，建立 RUDP + XOR FEC 直连隧道，绕开 VPN 中继。
- **原生输入** — 鼠标、原生多点触控、双指平滑滚动与惯性、长按右键、轻点拖拽、物理键盘（HID）与中文输入法整段上屏，以及双向剪贴板同步。
- **音频与系统控制** — Opus 音频回传、声音路由切换（仅平板出声 / 双方出声）、隐私模式（主机物理屏熄灭）、远程重启 / 关机、扫码配对与投屏链路状态看板。

### 下载

| 平台 | 文件 | 说明 |
|---|---|---|
| Linux Debian / Ubuntu | `tethrlink-__VER__-linux-amd64.deb` | 服务端 + 集成远控客户端 Qt 界面 |
| Linux Fedora / RHEL | `tethrlink-__VER__-linux-x86_64.rpm` | 服务端 + 集成远控客户端 Qt 界面 |
| Linux Arch | `tethrlink-__VER__-linux-x86_64.pkg.tar.zst` | 服务端 + 集成远控客户端 Qt 界面 |
| Linux 自升级包 | `tethrlink-__VER__-linux-x64.tar.gz` | 服务端自升级用精简可执行文件 |
| Windows x64 | `tethrlink-__VER__-windows-x64.exe` | 单文件安装包（集成远控 `tethrlink-server.exe` + `tethrlink-core.exe`） |
| Android | `tethrlink-__VER__-android.apk` | 平板客户端（arm64-v8a） |

### 安装提示

- **Debian / Ubuntu**：`sudo apt install ./tethrlink-__VER__-linux-amd64.deb`
- **Fedora / RHEL**：`sudo dnf install ./tethrlink-__VER__-linux-x86_64.rpm`
- **Arch Linux**：`sudo pacman -U ./tethrlink-__VER__-linux-x86_64.pkg.tar.zst`
- **Windows**：直接运行单文件 `.exe` 安装器（支持 `/S` 静默安装）
- **Android**：安装 APK，扫码配对或填写电脑地址后连接
