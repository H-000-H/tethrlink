[English](#english) · [中文](#中文)

---

<a id="english"></a>

## English

**TethrLink __TAG__** is a low-latency cross-platform extended / mirrored display suite. It turns an Android tablet or a second computer into an extra screen for a Linux (GNOME Wayland) or Windows host, bridging video, audio, mouse, native multi-touch, keyboard / IME input, clipboard and system controls in both directions.

### What's new in __TAG__

- **Windows privacy mode rewritten (RustDesk-style)**
  - Replaced the old single virtual-screen overlay with one hidden/pre-created topmost pure-black window per physical monitor (`EnumDisplayMonitors`), each marked `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` + `DWMWA_EXCLUDED_FROM_PEEK`, verified for full monitor coverage and refreshed on display/DPI/work-area changes; local screens are fully blacked out while DXGI Desktop Duplication keeps capturing the real desktop.
  - Privacy mode now also blocks local physical input like RustDesk: a dedicated thread installs `WH_KEYBOARD_LL` / `WH_MOUSE_LL` low-level hooks that swallow physical keyboard and mouse events; TethrLink's remote `SendInput` events carry `kInjectedInputMarker` (`dwExtraInfo`) and pass through, and events flagged `LLKHF_INJECTED` / `LLMHF_INJECTED` plus mouse events derived from `InjectTouchInput` (timestamp grace) are also allowed so tablet touch stays smooth instead of dropping clicks; pressing Ctrl+P on the host exits privacy mode and restores local input/display.
  - Fixed local click/touch feedback still showing on the physical PC during privacy: a 70 ms topmost re-assert timer keeps every privacy window above touch feedback/peek/system flyouts without touching capture affinity, the local hardware cursor is hidden while privacy is active, and Windows `ContactVisualization` / `GestureVisualization` are temporarily set to 0 (original values restored on exit/crash cleanup).
  - Hook/overlay teardown is unconditional on privacy off, session end, service stop and destructor; monitors that appear change are re-covered automatically; systems without `WDA_EXCLUDEFROMCAPTURE` keep the gamma-ramp fallback (also with input hooks).

- **Windows installer now installs as a normal application**
  - Installs per-machine to `%ProgramFiles%\TethrLink` (64-bit registry view), writes `HKLM` Uninstall entries so TethrLink Server appears in Windows Settings / Control Panel “Apps & features” for every user, registers App Paths, and creates all-users Desktop and Start Menu shortcuts (including an Uninstall shortcut). Manual double-click now shows the install progress page instead of being forced silent; `/S` remains silent for self-update/automation.

- **Android: unified coroutine input pump & external-keyboard combos fixed**
  - All keyboard/HID and control frames (physical key down/up, IME key events, soft-keyboard combos, keyboard/mouse mode switches, privacy, audio route, link stats, keyframe requests, power) now go through the single ordered coroutine input pump instead of launching a new coroutine per event. This fixes `Dispatchers.IO` reordering of rapid modifier/key sequences (e.g. `C` arriving before `Ctrl` down or `Ctrl` up before `C` up) that made external-keyboard shortcuts like Ctrl+C / Ctrl+V / Alt+Tab mostly unresponsive, and batches seal + write + flush to reduce lock contention and syscalls.
  - Tracks pressed physical modifier keys locally (including left/right usage) as a fallback for ROMs whose `KeyEvent.metaState` omits modifiers, intercepts all physical key events before the IME/EditText can swallow them even when the soft keyboard is active, and explicitly synthesizes/releases modifier HID frames from `metaState` so combos work even if a ROM swallows standalone modifier keys or drops modifier bits on `ACTION_UP`; the Linux host also releases auto-pressed modifiers on every normal key-up, and held modifiers are released on focus loss/disconnect so Ctrl/Alt never stick on the host or slowly "revert" after using a mouse.
  - Broader client concurrency cleanup with coroutines: session `ioScope` now uses `SupervisorJob` + exception logging so one failed child can no longer cancel the whole session scope; heartbeat/identity frames also go through the ordered input pump instead of racing raw socket writes from the video reader thread; clipboard sync now uses a structured coroutine scope + FIFO `Channel` instead of a raw reader thread and single-thread executor; update check/download raw `Thread`s were replaced with a structured IO coroutine scope.
- **Server concurrency: coroutine control dispatcher off the input thread**
  - On Linux hosts, session control operations (audio route switching, privacy mode, reboot/poweroff) previously ran synchronously inside the input reader thread; a blocking `pactl`/portal/`systemctl` call could stall keyboard/mouse injection and make input feel frozen. They now go through a session-scoped serial `SessionControl` dispatcher implemented with C++20/23 Boost.Asio awaitable coroutines (`co_spawn` + `co_await` + `co_return`, single-thread strand): the input thread only spawns and returns immediately, FIFO ordering for audio/privacy/power is preserved, exceptions in one task are caught inside the coroutine and cannot kill the worker, and teardown `flush()`es pending tasks before restoring audio/privacy state. Platforms without Boost >= 1.80 automatically fall back to an interface-compatible `std::jthread` + mutex/condition-variable serial queue. Added `session_control_test` and `serial_worker_test` covering non-blocking dispatch, FIFO order, exception isolation and `flush()`.
  - Further server latency/concurrency work: RUDP NACK retransmission bursts now run on a dedicated worker thread (the UDP receive thread only parses/enqueues, so input, PING and link stats are no longer blocked by large `sendmmsg` resend bursts); Linux key injection uses a libei EIS keyboard device when available (non-blocking Unix-socket key events instead of a synchronous D-Bus `NotifyKeyboardKeycode` round-trip per key/modifier), with automatic D-Bus fallback; IME/keysym text injection queues `NotifyKeyboardKeysym` asynchronously instead of blocking twice per character; the video sender seals/authenticates frames before the pacing wait and uses absolute-clock `clock_nanosleep` pacing so CPU work is off the "send-on-due" path and frame jitter is reduced.
  - Adaptive bitrate no longer oscillates in a recover/degrade limit cycle (logs showed 8000 → 10883/12693 kbps every 10 s then a 25% drop back to 8000, each change briefly blurring the picture): recovery now needs 15 s of calm, steps by +6%, and is capped at 90% of the most recent congested bitrate; the cap is nudged up only 3% after 2 minutes without congestion. The first 8 seconds after connecting are also a sampling warm-up and cannot trigger a drop, avoiding the burst of 25% reductions right after connect.
  - Remaining periodic "blur for a moment": server stats showed an exact 10-second pattern (bitrate spike every 10 s = natural GOP 1200 frames at 120 fps). NVENC now uses an infinite natural GOP (`gop-size=-1`); loss/refresh still triggers an on-demand IDR via RequestKeyframe/force-key-unit. VBV is raised to 8 frames (~67 ms at 120 fps, still ~1/8 of the old 0.5 s buffer) and is rescaled whenever adaptive bitrate changes, so intra/IDR and complex frames are no longer QP-starved into a soft frame.
  - Soft-keyboard IME bridge now persists the composing string on the view (survives InputConnection rebind) and implements `getExtractedText` returning the in-progress pre-edit text; Chinese IMEs polling the editor while waiting for candidate selection no longer see an empty field and abruptly cancel/reset the composition.
  - P2P hole-punch reliability: when the control connection is over a VPN overlay (Tailscale etc.), the client now sends POKEs to public and overlay UDP candidates in parallel instead of spending 1 s on unreachable public mappings before trying the overlay; the first verified peer is locked so a later PONG from another candidate cannot switch the outbound path mid-confirm. The server's reverse-confirmation window is widened from 1.2 s to 1.8 s for high-latency DERP relays, avoiding "UDP one-way → TCP fallback" failures.
  - TCP-mode FPS display: the server now counts encoded frames/bitrate before the sender ring-buffer drop and keyframe-gate checks, so the board no longer reports `源/编码 59/0` (encoded FPS 0) on a congested TCP session; the detail panel also refreshes its locally measured render FPS/drop/latency every second even when no server stats packet arrives.
  - General P2P hardening: after the fast same-subnet physical-direct attempt, all remaining candidates (cross-subnet/LAN addresses, public multi-exit mappings and VPN/overlay addresses) are now punched in one parallel batch for every handshake mode, not only VPN-overlay handshakes, so whichever path responds first wins without serial timeout losses. Server STUN discovery adds explicit domestic nodes on alternate campus exits (`180.76.162.88`, `111.206.174.2/.3`) and widens the multi-exit quiet window to 400 ms.
  - Bidirectional simultaneous UDP hole punching: the Android client now performs a quick STUN probe before the handshake, passes its public IPv4:port to the server in an optional TLX1 V4 tail (old clients/servers remain compatible), and reuses the same local UDP port for the punch socket. While waiting for the first POKE, the server proactively sends signed PONG probes to all reported public endpoints every 80 ms so address/port-restricted NATs on the server side have their inbound filtering opened before the client POKE arrives. The client collects up to 4 STUN-derived endpoints from multiple domestic nodes (multi-exit networks) and sends them all; a PONG arriving via an overlay (Tailscale CGNAT) address is held for 250 ms so a real public P2P path opened by the simultaneous punch can win, and every punch PONG source is logged; if none appears the overlay path still connects normally.
  - Optional updates on both desktop server and Android: startup checks now only detect the new version and ask the user (立即更新 / 暂不更新 / 跳过此版本) instead of silently downloading/overwriting the server binary; the skipped version is remembered so automatic checks stop nagging. Android APK updates are saved in internal cache (avoiding OEM FileProvider/FUSE failures), pass ClipData + explicit URI permission to the system installer, and compare the downloaded APK signing certificate with the installed app first — if the signatures differ (e.g. debug build vs official release APK) a clear dialog explains it and offers the download page instead of failing with a generic “app not installed”.
- **Linux "Mouse + Touch" precision mode**
  - In default "Mouse + Touch" mode on Linux hosts, single-finger input now uses the precision touchpad/mouse model (tap = pointer moves to the touched point and left-clicks, finger movement = smooth scroll) instead of native touch; accidental hold/tap-then-drag left-button drag was removed because pausing or adjusting the finger while aiming upgraded to a drag and selected a block of text in GTK/Electron/Chromium. Long-press still right-clicks. Also fixed external-mouse button release handling: some ROMs keep the released button bit in `ACTION_BUTTON_RELEASE.buttonState`, which left the left button held on the host so the next touch drag became text selection / misplaced clicks; press/release now explicitly adds/removes `actionButton`. "Touch only" mode on Linux now also uses the same fixed precision touchpad/mouse model (it only disables physical-mouse events) instead of the old native single-finger path, so tap accuracy, scrolling and no accidental text selection are identical in both modes; two-finger scroll and local pinch-zoom are unchanged. Windows keeps native touch in "Touch only" / "Mouse + Touch" mode.
- **Privacy mode (host display blackout) fixes & Windows support**
  - Fixed "privacy mode can be turned on but never off": the server now pushes the privacy state back to the client (`subtype=2` control frame) whenever it changes, so the tablet button reflects the real state instead of staying stuck on "on" and re-sending `true`.
  - Qt/Linux desktop privacy switch now actually reaches the backend (`ServerBackend::set_privacy`) instead of only editing a local config copy; UI state is read from the core's real state.
  - With no active session, toggling privacy only records the intent and shows the hint "takes effect after client connects" without blacking out the host display (so you are never locked out); on service stop the display is restored and intent cleared.
  - Windows hosts now support privacy mode: a topmost full-screen black overlay window marked with `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` blacks out the physical displays while staying excluded from DXGI Desktop Duplication capture (and click-through for remote input), so the remote picture is unaffected and stays controllable; the overlay is pre-created hidden, pre-painted, and reused across toggles (no create/destroy latency, no periodic affinity/position re-apply that caused brief flashes), also excluded from taskbar Peek (`DWMWA_EXCLUDED_FROM_PEEK`); on systems without exclude-from-capture support it falls back to gamma-ramp blackout, and the overlay/gamma is restored on exit / session end. Added `InputType::Privacy` handling, status frame push, real `privacy` config/state reporting, and Qt control-channel plumbing.
- **Windows client fixes**
  - The NSIS installer now creates Desktop and Start Menu shortcuts (`TethrLink.lnk`) pointing to `tethrlink-server.exe`.
  - Remote mouse cursor is visible again: capture now reads `PointerPosition` / `GetFramePointerShape` and composites the cursor into the desktop frame (GPU shader blending, CPU fallback overlay), including mouse-only updates with cached clean desktop.
  - Fixed touch injection dying after a while: per Windows touch-injection rules, UP frames now reuse the exact last injected coordinates (a mismatched UP returns error 87 and cancels all active contacts), a keep-alive loop re-sends same-position UPDATE frames every ~80 ms so press-and-hold contacts are not cancelled by the system, `ERROR_NOT_READY` / `ERROR_TIMEOUT` are retried, recovery after desync preserves still-held contacts and re-DOWNs them, and fast down+up taps within one batch are replayed as DOWN→UP; plus stall/new-touch recovery for the custom-title-bar drag pseudo-mouse so later touches are never swallowed.
- **Keep host awake while streaming (fixes tablet unable to wake host into login screen)**
  - Linux: while a streaming session is active, the server holds systemd-logind sleep/idle inhibitors and a GNOME SessionManager suspend+idle inhibitor (auto-released on disconnect). The host no longer auto-suspends or blanks/locks itself mid-session, so tablet input keeps working and can unlock the login screen.
  - Windows: session threads use `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)` to block sleep and display-off during streaming, restoring the default state on disconnect.
- **Android input & UI fixes**
  - Single-finger and two-finger scroll axis locking rewritten with pixel thresholds (`ScrollAxisLocker`) and strict single-axis lock for flings, fixing remote vertical swipes leaking horizontal scroll.
  - Dashboard now includes Caps Lock / Shift / Ctrl / Alt / Tab / Esc and other common combo keys for keyboard-less control.
  - Fixed IME composition/deletion glitches, adaptive FPS downgrade expiry, and P2P STUN exit-target negotiation (server-driven).
- **Linux capture performance**
  - Fixed GPU colour-conversion path causing stutter/judder when moving any application window.
  - Video capture now defaults to the PipeWire zero-copy (DMA-BUF) path (`always-copy=false`) for the VA-API / CPU conversion paths; set `TETHRLINK_ZERO_COPY=0` to force copy mode. If downstream negotiation rejects DMA-BUF, it automatically falls back to copy mode instead of failing to start.
  - Fixed P2P video freezes / stutter caused by redundant frame duplication: the non-NVENC Linux pipeline no longer inserts `glvideomixer` / `compositor` with a pinned output framerate, which used to repeat the last captured frame to fill 120 fps even when the real source produced ~50–80 fps (wasting encoder/GPU time and CBR bandwidth and distorting real frame cadence).
  - On NVIDIA hybrid-graphics hosts, H.264 / H.265 / AV1 hardware encoding now uses NVENC and uploads PipeWire frames from system memory straight into CUDA (`cudaupload ! cudaconvert`) for colour conversion and encoding on the NVIDIA GPU, instead of converting RGB→NV12 with `glcolorconvert` on the integrated GPU (~55 fps at 1080p120 while contending with the desktop compositor). Motion-heavy scenes such as scrolling and window resizing now run at a steady 120 fps instead of dipping to ~50–65 fps with stalls; VA-API (`vah264enc` + GL conversion) remains the fallback when NVENC is unavailable.
  - Fixed dragging tabs / moving windows / scrolling still feeling less smooth and slightly laggy than Windows: PipeWire ScreenCast frames arrive irregularly (VRR / ~75–90 fps with 80–140 ms gaps), and the sender's pacing could only space out bursts, not fill gaps. The CUDA path is now split into a capture pipeline plus a separate fixed-cadence pacer (equivalent to Windows' `next_frame_due` acquisition loop): it pushes the newest captured frame at the exact requested frame period (`opt.fps`) and repeats the last frame via zero-copy shared `GstMemory` only when the source is late, stops duplicating after 250 ms of a static desktop so keepalive remains the same, and disables the sender's second pacing so no extra frame of latency is stacked. Output cadence is now an even 120 fps (8.33 ms) instead of the jittery source cadence.
  - Fixed severe latency and tearing when maximizing windows / large motion on Linux (aligned with Sunshine/Moonlight): (1) the pacer no longer stops repeating the last frame after 250 ms of static content — it keeps a constant frame cadence like Sunshine's capture/encode loop, eliminating 0.2–2.5 s client-side arrival gaps, periodic keepalive IDR bursts and decoder config churn; (2) NVENC VBV is now one frame of bitrate (`bitrate/fps`, like Sunshine) instead of 0.5 s, cutting keyframe bursts from ~576 KB to ~83 KB on 1080p120 and preventing Wi-Fi queue saturation; (3) adaptive bitrate now drops 25% per congestion event, also treats 2 s of sustained relative RTT jitter as congestion, and recovers much more cautiously (8% after 10 s calm) so maximizing no longer triggers repeated congestion/keyframe cycles; (4) delay-based congestion detection now triggers when RTT P95 exceeds the baseline by only 10 ms/35% (previously 85 ms/2x), keeping the stream near the Wi-Fi link's sustainable rate instead of silently climbing back to 17 Mbps and causing small stutters after fast scrolling; (5) the natural GOP on wide links is extended from 4 s to 10 s (client-triggered IDR recovery still applies) to avoid periodic keyframe micro-hitches.
- **Linux touch modes**
  - On Linux hosts the default "Mouse + Touch" mode uses the precision touchpad/mouse model so single-finger tap places the pointer at the exact touched point and clicks, finger movement scrolls smoothly, and pausing/adjusting the finger never upgrades into a left-button drag that selects text; long-press still right-clicks. External-mouse button press/release now explicitly applies `actionButton`, so a ROM leaving the released bit in `buttonState` can no longer keep the host left button held (which made later touch gestures select text or click at wrong places). On Linux, "Touch only" mode now uses the same fixed precision touchpad/mouse model as "Mouse + Touch" (it only disables physical-mouse events), so the old native single-finger path's text-selection and inaccurate-click bugs are gone in both modes; two-finger scroll and local pinch-zoom still work. Windows keeps native touch in "Touch only" / "Mouse + Touch" mode.
- **Connecting while the GNOME session is locked**
  - Root cause: while locked, GNOME Shell inhibits remote access, so Mutter/portal rejects new ScreenCast / RemoteDesktop sessions with `Session creation inhibited`. TethrLink now bundles the mature "Allow Locked Remote Desktop" GNOME Shell extension approach and idempotently installs + enables it on startup (and on such attach failures), appending an actionable hint to the error. The lock screen itself persists and unlocking still requires the system password; the first install requires signing out/in once so GNOME Shell loads the extension.
- **Windows lock-screen connection & installer upgrade fixes**
  - Fixed "cannot connect after locking Windows": the installer previously invoked `tethrlink-server.exe --install-autostart` (the Qt UI does not recognize that option) and the Windows UI autostart switch wrote a Linux `.desktop` file, so the `TethrLinkServer` SYSTEM service was never actually installed and nothing served the Winlogon secure desktop. The installer now installs/starts the service through `tethrlink-core.exe --install-autostart`, and the UI autostart switch delegates to the core service commands.
  - Added a secure-desktop capture path: when DXGI Desktop Duplication is denied or repeatedly lost on the lock/login (Winlogon) desktop, the Winlogon-desktop service child falls back to GDI BitBlt capture with cursor compositing and CPU BGRA→NV12 conversion (same approach as mature remote-desktop projects). Also fixed cold-boot PSK lookup from `settings.json`; the service now kills the user-session backend to free the port when locking and spawns its Winlogon instance, then yields back after unlock (the UI backend auto-restarts and retries binding while the port is briefly occupied).
  - Fixed the Windows upgrade "This program might not have installed correctly" (noinstall) prompt and incomplete in-place upgrades: the NSIS installer now requests administrator elevation, writes proper "Apps & features" uninstall registration and generates `Uninstall.exe`, embeds the release `VERSION` in installer VERSIONINFO / `DisplayVersion`, stops the old service and terminates `tethrlink-core.exe` / `tethrlink-server.exe` before overwriting files, re-installs/starts the service, and relaunches the UI unelevated; CI passes `/DVERSION` to `makensis`.
- **Android update check hardened (on par with the desktop server updater)**
  - Falls back to parsing the GitHub `releases/latest` redirect when the GitHub API is rate-limited/unreachable, normalizes versions like the desktop updater, derives `tethrlink-<ver>-android.apk` / `SHA256SUMS` URLs when asset metadata is unavailable, shows release notes in the update dialog, guards against concurrent checks/downloads, and automatically resumes installation after returning from the "install unknown apps" permission page.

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

- **Windows 隐私模式按 RustDesk 方案重写**
  - 不再用单个跨虚拟屏黑色窗口：改为按 `EnumDisplayMonitors` 枚举的每块物理显示器各创建一个预创建隐藏、显示时置顶的全屏纯黑窗口，每个窗口都设置 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 与 `DWMWA_EXCLUDED_FROM_PEEK`，显示后校验每块显示器都被完整覆盖；显示器增删/分辨率/DPI/工作区变化自动重建刷新。本机物理屏幕完全变黑，DXGI Desktop Duplication 仍采集真实桌面。
  - 隐私模式现在与 RustDesk 一样拦截本机物理输入：独立线程安装 `WH_KEYBOARD_LL` / `WH_MOUSE_LL` 低层钩子吞掉本机物理键盘鼠标事件；TethrLink 远端通过 `SendInput` 注入的事件带 `kInjectedInputMarker`（`dwExtraInfo`）标记被放行，同时放行带 `LLKHF_INJECTED` / `LLMHF_INJECTED` 标记的注入事件以及 `InjectTouchInput` 派生鼠标事件（短时间窗放行），修复隐私模式下平板点击卡顿、很多触控没反应的问题；本机按 Ctrl+P 可退出隐私模式并恢复输入与显示。
  - 修复隐私模式下 PC 物理屏仍能看到点击/触控特效：遮挡窗口增加 70ms 顶置维护定时器（只重设 topmost，不重设采集 affinity），持续压在 Windows 触控反馈、贴靠预览与系统浮层之上；隐私期间隐藏本机硬件光标，并临时把 `ContactVisualization` / `GestureVisualization` 置 0，关闭隐私/异常清理时恢复原值。
  - 关闭隐私、会话结束、停服务与析构时无条件隐藏窗口、卸载钩子并恢复 gamma；不支持 `WDA_EXCLUDEFROMCAPTURE` 的旧系统继续回退 gamma ramp 拉黑（同样配合输入钩子）。

- **Windows 安装器改为正常应用安装**
  - 改为按机器安装到 `%ProgramFiles%\TethrLink`（64 位注册表视图），写入 `HKLM` 卸载信息，让 TethrLink Server 在所有用户的“设置 → 应用 / 控制面板卸载程序”里可见；注册 App Paths，并为所有用户创建公共桌面、开始菜单快捷方式及卸载快捷方式。手动双击安装器会显示安装进度而不是强制静默；自动更新/脚本的 `/S` 静默安装保持兼容。

- **Android：统一协程输入泵与外接键盘组合键修复**
  - 所有键盘/HID 与控制帧（物理键按下/抬起、输入法按键事件、软键盘组合键、鼠标/触控模式切换、隐私屏、音效路由、链路统计、关键帧请求、电源指令）全部改为进入唯一的保序协程输入泵，不再每个事件 `ioScope.launch` 新协程。此前 `Dispatchers.IO` 调度不保证顺序，快速组合键会出现字母先于 Ctrl 按下、或 Ctrl 先抬起等乱序，导致外接键盘 Ctrl+C / Ctrl+V / Alt+Tab 等组合键基本没反应；现在统一按 FIFO 批量 seal + write + flush，同时减少锁竞争与系统调用。
  - 本地跟踪物理按住的修饰键（含左右键 usage），兜底部分 ROM `KeyEvent.metaState` 漏报修饰位的问题；所有物理键事件统一先拦截再转 HID，不再交给 EditText/输入法，避免被本地编辑快捷键吞掉；并按 `metaState` 显式补发/回收修饰键 HID 帧，即使 ROM 吞掉独立修饰键事件或 `ACTION_UP` 丢修饰位也能稳定组合；Linux 服务端在普通键抬起时也会回收自动按下的修饰键，失焦/断连时补抬起仍按住的修饰键，防止远端 Ctrl/Alt 卡键或用鼠标一段时间后组合键"回退"。
  - 客户端并发整体用协程收口：会话 `ioScope` 改为 `SupervisorJob` + 异常日志，单个子协程异常不再连坐取消整个会话作用域；身份心跳也统一走保序输入泵，不再在视频收帧线程直接抢锁写 TCP；剪贴板同步用结构化协程作用域 + FIFO `Channel` 替代裸读线程与单线程 Executor；更新检查/下载的裸 `Thread` 改为结构化 IO 协程作用域。
- **服务端并发：协程控制调度器移出输入线程**
  - Linux 主机会话里的控制操作（声音路由切换、隐私屏、重启/关机）原来同步执行在输入读取线程上，任意一次 `pactl`/portal/`systemctl` 阻塞都会卡住键盘鼠标注入，表现为输入瞬间卡死。现在统一投递到会话级串行 `SessionControl` 协程调度器，使用 C++20/23 Boost.Asio awaitable 真实协程（`co_spawn` + `co_await` + `co_return`，单线程 strand）：输入线程只投递立即返回，音效/隐私/电源操作保持 FIFO 顺序，单个协程异常在协程内捕获不会拖垮工作线程，会话结束先 `flush()` 等任务跑完再恢复音频/隐私状态。未安装 Boost >= 1.80 的平台自动回退到同接口的 `std::jthread` + 互斥锁/条件变量串行队列。新增 `session_control_test` 和 `serial_worker_test` 覆盖非阻塞投递、FIFO、异常隔离和 `flush()` 收尾。
  - 服务端进一步并发/延迟优化：RUDP NACK 补发改到独立工作线程，UDP 收线程只解析入队，不再被大批量 `sendmmsg` 重传阻塞输入、PING 与链路统计；Linux 按键优先走 libei EIS 键盘设备（Unix socket 异步注入，替代每键/每修饰键同步 D-Bus `NotifyKeyboardKeycode`），不可用时自动回退 D-Bus；输入法/keysym 文本注入改异步排队，不再每字符阻塞两次同步调用；视频发送先在节拍等待前完成帧加密/认证，并用绝对时钟 `clock_nanosleep` 精确控节拍，把 CPU 开销移出到点即发关键路径、降低出帧抖动。
  - 修复自适应码率极限环导致的周期性“模糊一下”：日志里可以看到每 10 秒从 8000 一路恢复到 10883/12693 kbps，随后抖动又一次性降 25% 回到 8000，反复循环，每次降码率都让画面短暂变糊。现在恢复需要连续 15 秒平稳、每次只升 6%，并封顶在最近拥塞码率的 90%；连续 2 分钟无拥塞才把上限缓慢上探 3%。建连前 8 秒只采样不降码率，避免刚连上时连续三次降档。
  - 剩余周期性“糊一下”根因：服务端统计每秒码率峰值严格每 10 秒一次（= 120fps 下自然 GOP 1200 帧），关键帧被过小的 VBV 压 QP。NVENC 改为不插周期性自然 IDR（`gop-size=-1`），丢包/刷新仍由客户端 RequestKeyframe + force-key-unit 立刻补关键帧；VBV 改为 8 帧预算（120fps 约 67ms，仍远小于旧 0.5 秒缓冲），并随自适应码率动态缩放，避免 IDR/复杂帧被压糊。
  - 软键盘 IME 桥接把预编辑串保存在 View 上（InputConnection 重建后不丢），并实现 `getExtractedText` 返回正在组字的文本；中文输入法等待候选选词时重新同步编辑框不再拿到空串而突然取消/重置组字。
  - P2P 打洞稳定性：通过 VPN 组网（Tailscale 等）握手时，客户端改为把公网映射与组网 UDP 候选一次性并行发 POKE，不再先浪费 1 秒等不可达的公网映射、高延迟中继下错过服务端等待窗；首批验签通过的对端立即锁定，后到的另一路 PONG 不会中途切走出站地址导致确认发错。服务端反向确认窗口由 1.2 秒放宽到 1.8 秒，覆盖 DERP 中继往返，避免“UDP 单向可达 → 回退 TCP”。
  - TCP 模式帧率显示：服务端把编码帧数/码率统计移到发送队列满丢弃与关键帧门控之前，TCP 拥塞时看板不再显示 `源/编码 59/0`（编码帧率 0）；看板详情在未收到服务端统计包时也每秒刷新客户端本地的应用渲染帧率、丢帧与输入延迟，TCP 模式同样能看到实时 fps。
  - P2P 通用加固：物理同网段直连失败后，其余所有候选（跨子网/局域网地址、服务端多出口公网映射、VPN/组网地址）在所有握手模式下都改为一次性并行发 POKE（不再只对 VPN 握手并行、普通握手串行等公网 1 秒）；谁先验签连通就用谁，避免高延迟或对称 NAT 下错过服务端等待窗。服务端 STUN 探测补充了走不同校园网出口的国内显式节点（`180.76.162.88`、`111.206.174.2/.3`），静默收集窗放宽到 400ms，便于发现多公网出口。
  - 双向同时 UDP 打洞：Android 客户端在握手前先做一次 STUN 探测，把自己的公网 IPv4:port 通过 TLX1 末尾可选 V4 扩展上报（6 字节一组，可上报多个出口，老客户端/老服务端按 cap_len 整块消费，保持兼容），并让真实打洞 socket 复用同一本地 UDP 端口；客户端会并发探测多个国内节点、最多收集 4 组 STUN 公网映射全部发给服务端。服务端在等待首包窗口内每 80ms 向这些公网端点主动发签名 PONG 探针，先打开严格 NAT 对客户端的入站过滤。客户端收到来自覆盖网（Tailscale CGNAT）地址的 PONG 时会延迟 250ms 确认，让同时打洞打开的公网 PONG 优先胜出，并在日志中记录每个打洞 PONG 来源；若公网仍不通，超时后照常走覆盖网直连。
  - 桌面服务端和安卓更新改为可选：启动后的检查只提示发现新版本（立即更新 / 暂不更新 / 跳过此版本），不再默认自动下载覆盖服务端二进制；跳过版本会记住，之后自动检查不再反复打扰。安卓更新包改存应用内部 cache（避开部分 OEM 的 FileProvider/FUSE 路径限制），调起安装器时补 ClipData 并显式授予 URI 权限；安装前先比对下载 APK 与当前应用的签名证书，若签名不一致（例如调试版与正式发布包）会明确提示并给出下载页入口，不再只显示含糊的“应用未安装”。
- **Linux「鼠标 + 触碰」精准输入模式**
  - Linux 默认「鼠标 + 触碰」模式的单指输入使用精准触控板/鼠标模型：轻点 = 指针精确落到触点并左键（放置光标/点小目标），单指移动 = 平滑滚动；不再把单指直接作为原生触控发到桌面，也移除了按住/轻点后拖动自动升级左键拖拽的行为（对准目标时停顿或微调会被误判成拖拽，在 GTK/Electron/Chromium 里直接划选一片文字）。长按仍为右键。另外修复外接鼠标按键抬起处理：部分 ROM 的 `ACTION_BUTTON_RELEASE.buttonState` 仍带着已松开的按键位，旧逻辑会以为左键一直按着，导致之后用鼠标一段时间后触控滑动变成左键拖选/点击错位；现在按下/抬起显式并入/移除 `actionButton`。Linux 的「仅触控」模式现在也同步使用这一已修复的精准触控板/鼠标模型（只是禁用物理鼠标事件），不再走会产生误选文字/点不准的老原生单指通路；双指滚动与本地捏合缩放保持不变，Windows 的「仅触控」/「鼠标 + 触碰」仍保留原生触控。
- **隐私模式（关闭主机物理屏幕背光）修复与 Windows 支持**
  - 修复「隐私模式只能开不能关」：服务端在隐私状态变化时会把状态通过控制帧（`subtype=2`）回推给平板，按钮不再停留在「开」而一直重复发送 `true`。
  - 修复 Qt/Linux 桌面端隐私开关无效：现在会真正通知后端（`ServerBackend::set_privacy`），不再只改控制层本地配置副本；界面状态改为读取核心真实状态。
  - 无会话时切换隐私只记录意图并提示「客户端连接后生效」，不会立刻关黑主机屏幕把人锁在外面；停服务时恢复亮度并清空隐私意图。
  - Windows 主机新增隐私模式：使用带 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 的置顶全屏黑色叠层窗口遮挡物理屏幕，该窗口不参与 DXGI Desktop Duplication 采集且点击穿透（远端画面与操控均不受影响）；叠层窗口预创建并保持隐藏复用、显示前同步预绘制纯黑底，去掉每秒重设 affinity/位置的定时器（避免远端采集周期性短暂闪黑），并设置 `DWMWA_EXCLUDED_FROM_PEEK` 防止任务栏 Peek 预览绕过；不支持 exclude-from-capture 的系统回退到 gamma ramp 拉黑，退出/会话结束会恢复。同时接入 `InputType::Privacy`、状态控制帧下发、真实 `privacy` 配置/状态上报与 Qt 控制通道。
- **Windows 客户端修复**
  - NSIS 安装包现在会创建桌面与开始菜单快捷方式（`TethrLink.lnk`），指向 `tethrlink-server.exe`。
  - 修复远端看不见鼠标：采集端读取 `PointerPosition` / `GetFramePointerShape` 并把光标合成进桌面帧（GPU Shader 混合，CPU 回退路径叠加），纯鼠标移动帧复用干净桌面重绘。
  - 修复触控一段时间后失效：按 Windows 触摸注入规范，UP 帧坐标固定复用上一帧成功注入的坐标（抬起点坐标不一致会返回 87 并取消全部活动触点），增加约 80ms 的同坐标 UPDATE 保活线程防止按住不动时被系统取消注入，重试 `ERROR_NOT_READY` / `ERROR_TIMEOUT`，状态失步复位时保留仍按住的多点触点并自动重新 DOWN，同一批输入内快速按下+抬起会补发 DOWN→UP；自绘顶栏拖拽伪鼠标增加超时与新按下兜底，避免吞掉后续触摸。
- **投屏期间阻止主机休眠/息屏（修复休眠后平板无法唤醒进登录界面）**
  - Linux：投屏会话期间同时持有 systemd-logind（sleep/idle）与 GNOME SessionManager（挂起+空闲）抑制器，断开自动释放；主机不再在投屏中途自动休眠或息屏锁屏，平板输入可持续工作并解锁登录界面。
  - Windows：会话线程使用 `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)` 阻止休眠与息屏，断开恢复默认。
- **Android 输入与界面修复**
  - 单指/双指滚动主轴锁定改用像素阈值（`ScrollAxisLocker`），惯性滑动同样严格锁定单轴，修复远端竖向滑动漏出横向滚动。
  - 看板新增 Caps Lock / Shift / Ctrl / Alt / Tab / Esc 等常用组合键按钮，无键盘时也能控制大小写与常用快捷键。
  - 修复输入法组字/删除异常、自适应降帧过期问题，P2P STUN 出口目标改为服务端下发。
- **Linux 采集性能**
  - 修复 GPU 转色路径导致的移动任意应用窗口时窗口卡顿/掉帧问题。
  - 视频采集在 VA-API / CPU 转色路径下默认走 PipeWire 零拷贝（DMA-BUF）路线（`always-copy=false`），可用 `TETHRLINK_ZERO_COPY=0` 强制关闭；若下游协商不支持 DMA-BUF 会自动回退到拷贝模式，避免默认零拷贝导致管线启动失败。
  - 修复 P2P 画面偶发卡住/顿挫：非 NVENC 的 Linux 单路采集管线移除了多余的 `glvideomixer` / `compositor` 合成节点及固定输出帧率约束——此前它会拿最后一帧按 120 fps 重复补帧（真实源帧只有约 50~80 fps），白白消耗编码/GPU 算力与 CBR 码率带宽，还把真实帧节奏拖乱。
  - NVIDIA 混合显卡主机上的 H.264 / H.265 / AV1 硬件编码改为使用 NVENC：PipeWire 帧从系统内存直接上传 CUDA（`cudaupload ! cudaconvert`），转色和编码都在 NVIDIA 独显上完成，不再走核显 `glcolorconvert` 的 RGB→NV12（1080p120 只有约 55 fps，还会和桌面合成器抢核显）。滑动页面、缩放窗口这类高动态场景从 50~65 fps 抖动提升到稳定 120 fps；没有 NVENC 时回退 VA-API（`vah264enc` + GL 转色）。
  - 修复 Linux 拖动标签/移动窗口/滚动仍不如 Windows 流畅、且有一小点滞后感的问题：PipeWire ScreenCast 出帧本身是不均匀的（VRR / 约 75~90 fps，偶发 80~140 ms 空档），此前发送端按固定周期只能摊平成簇帧，补不上空档。现在 CUDA 路线拆成「采集管线 + 独立固定节拍补帧器」（对齐 Windows 的 `next_frame_due` 采集循环）：按请求帧率 `opt.fps` 精确节拍把最新采集帧推进编码器，源端迟到时才用零拷贝共享 `GstMemory` 重复上一帧；桌面静止超过 250 ms 自动停止补帧，保留原有轻量保活；同时关闭发送端的第二层节拍等待，避免额外叠加一帧延迟。输出节奏从源端的抖动帧率变为均匀 120 fps（8.33 ms）。
  - 修复 Linux 端窗口放大/大动态画面时延迟和割裂严重的问题（参考 Sunshine/Moonlight 实现）：(1) 补帧节拍不再在画面静止 250 ms 后停发重复帧，改为像 Sunshine 采集/编码循环一样持续按固定节奏重复上一帧，消除客户端 0.2~2.5 s 的收帧空档、周期性保活 IDR 突发与解码器配置抖动；(2) NVENC 的 VBV 缓冲从 0.5 s 收紧到一帧预算（`bitrate/fps`，与 Sunshine 一致），1080p120 下关键帧突发从约 576 KB 降到约 83 KB，避免打满 Wi-Fi 队列；(3) 自适应码率拥塞时一次降 25%，持续 2 秒相对 RTT 抖动也判定为拥塞，平稳恢复改为 10 秒后仅升 8%，不再出现放大窗口时反复拥塞与关键帧恶性循环；(4) 基于延迟的拥塞判定收紧为 RTT P95 超过基线 10 ms/35%（原来要 85 ms/2 倍），码率不再悄悄爬回 17 Mbps 把 Wi-Fi 队列顶满，消除高速滑动后的不定时微卡顿；(5) 跨网段/Tailscale 链路的自然 GOP 从 4 秒延长到 10 秒（客户端丢包仍会立刻请求 IDR），减少周期性关键帧造成的微顿。
- **Linux 触摸模式**
  - Linux 主机默认「鼠标 + 触碰」模式使用精准触控板/鼠标模型：单指轻点将指针精确落到触点并左键、单指移动平滑滚动、不会因停顿/微调误触发左键拖选文字，长按仍为右键；外接鼠标按下/抬起显式处理 `actionButton`，避免抬起事件残留按键位导致之后触控误选文字/点不准；Linux 的「仅触控」模式现在也同步使用同一套已修复的精准触控板/鼠标模型（仅禁用物理鼠标事件），不再走老的原生单指通路（误选文字、点不准），双指滚动与本地捏合缩放保持不变；Windows 的「仅触控」/「鼠标 + 触碰」模式保留原生触控。
- **GNOME 锁屏后仍可连接**
  - 根因：锁屏时 GNOME Shell 会 inhibit 远程访问，Mutter/门户拒绝创建 ScreenCast / RemoteDesktop 会话并报错 `Session creation inhibited`。现内置成熟开源方案 “Allow Locked Remote Desktop” GNOME Shell 扩展并在启动时（以及此类连接失败时）幂等安装并启用，同时在失败原因里给出可操作提示。锁屏仍保留、解锁仍需系统密码；首次安装需重新登录桌面会话一次让 GNOME Shell 加载扩展。
- **Windows 锁屏后仍可连接与安装升级修复**
  - 修复 Windows 锁屏后连不上：此前安装器调用的是 `tethrlink-server.exe --install-autostart`（Qt 界面并不识别该参数），而界面里的开机自启动开关在 Windows 上写的是 Linux `.desktop` 文件，导致 `TethrLinkServer` SYSTEM 服务实际从未安装，锁屏/登录的 Winlogon 安全桌面无人提供投屏。现在安装器改用 `tethrlink-core.exe --install-autostart` 安装并启动服务，Windows 界面自启动开关也改为转发 core 的服务命令。
  - 新增安全桌面采集回退：锁屏/登录（Winlogon）桌面上 DXGI Desktop Duplication 被拒绝或持续 `ACCESS_LOST` 时，服务在 Winlogon 桌面的子进程自动回退 GDI BitBlt 采集（合成光标 + CPU BGRA→NV12 转换，参考 RustDesk 等成熟远控做法）；同时修复冷启动时从 `settings.json` 兜底读取 PSK 的缺陷；锁屏时服务会结束用户会话后端释放端口并在 Winlogon 桌面拉起实例，解锁后让出端口（界面后端自动重启，端口短暂被占用时退避重试）。
  - 修复 Windows 升级被提示“可能未正确安装（noinstall）”以及覆盖升级不完整：NSIS 安装器现在请求管理员权限、写入完整“应用和功能”卸载注册表并生成 `Uninstall.exe`、把发布版本号写入安装器 VERSIONINFO 与 `DisplayVersion`；覆盖安装前先停止旧服务并结束 `tethrlink-core.exe` / `tethrlink-server.exe` 再写文件，随后重新安装启动服务并以普通用户权限重新启动界面；CI 通过 `/DVERSION` 传入版本号。
- **安卓更新检测增强（对齐桌面服务端 Updater）**
  - GitHub API 限流/不可用时自动回退解析 `releases/latest` 页面跳转的版本号；版本号规范化与桌面端一致；资产元数据缺失时按版本号推导 `tethrlink-<ver>-android.apk` 与 `SHA256SUMS` 下载地址；更新弹窗展示更新说明；防止重复检查/重复下载；授权“安装未知应用”后返回应用自动继续安装。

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
