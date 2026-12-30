# 变更记录

按时间倒序记录影响架构、协议、延迟与核心体验的里程碑变更。

## 2026-12-30

### Linux 滑动丝滑化 & 全仓预计算 O(1) 查表（`91b71ac`）
- **Linux 亚像素平滑滚动**：`Session::axis` 与小数 `wheel` 由离散 `ei_device_scroll_discrete(±120)` 改为 libei 原生连续滚动 `ei_device_scroll_delta()`（手势结束发 `ei_device_scroll_stop()`），对齐 Windows 高精度滚轮手感。
- **解锁 Wayland 甩动惯性**：`kMinTouchDwell = 55ms` 仅作用于原地未位移的极速轻点（防 Chrome 吞点）；发生位移的滑动/甩动抬指 0ms 立即上报，完整保留惯性滑行速度。
- **空间换时间（LUT / 扁平数组）**：
  - Linux `kHidToEvdevLut[256]`、Windows `kHidToScanLut[256]` 编译期 `consteval` 查表 + Windows `held_buttons_mask_` 位图。
  - Linux 250Hz 触控路径用 16 槽紧凑数组 `ei_slots_[16]` + `std::countr_zero` 位图 + 预缓存 EIS region 替换 4 个 `unordered_map` 与二次加锁。
  - Android 预计算 `CHAR_TO_HID_LUT[128]`、`KEYCODE_TO_HID_LUT[256]`，32 槽原始 `FloatArray` + 位图替换 4 个高频装箱触控 Map，`Rtt.inflight` 改为 64 槽无装箱环形表。

### 热路径算法压榨：SipHash-2-4 + 零拷贝 GCM + 64 位 XOR FEC（`7f5d0e7`）
- **SipHash-2-4 快速视频分片校验（`fmac=1`）**：经 `TLPI1` 与打洞确认 `T_PING` 自动协商，对已由 AES-GCM 整帧认证的 `T_DATA`/`T_FEC` 分片以 ~15ns SipHash-2-4 替代全包 `HMAC-SHA256`（Android 零 JNI；控制/输入包维持完整 HMAC-SHA256），三端均通过标准参考向量 `0xa129ca6149be45e5` 单测。
- **Android 零拷贝尾挂 Tag GCM 解密 & 零分配 RUDP 收包池**：缓冲池尾部预留 16B，每帧仅拷 16B tag 就地 `doFinal`；复用 `Packet`/`Frame` 对象并缓存校园网非对称 DNAT 回包源地址（消除二次验签）。
- **64 位字宽 XOR FEC & 去除大帧人为休眠**：C++ 抽为 `xor_bytes_fast()`、修复 Android FEC 内层跨片跳行循环；移除 `send_frame` 的 250µs `sleep_for`/`yield` 忙等，Linux `recv_loop` 单次 `poll` 批量排空最多 64 包，`frame_auth.cc` 按密钥缓存线程局部 AES/HMAC 上下文。

### 带内 P2P 低延迟实时输入 & Android P2P 状态 UI（`39f1e2e`）
- **RUDP 带内实时输入（`kTypeInput = 9`，`uinput=1`）**：Linux / Windows / Android 三端打通，触控/鼠标/滚轮直接走直连 P2P UDP（单调序号 + 64 位滑窗去重 + 边沿事件 12ms 自动补发副本防卡键），彻底绕开 VPN TCP 中继 64~300ms 卡顿；低延迟解码改用 `releaseOutputBuffer(index, true)`。
- **Android 链路状态可视化**：悬浮胶囊实时显示 `60 FPS · P2P 18ms` / `直连` / `VPN` / `TCP`，顶栏与详情面板明确展示「P2P 跨出口直连（绕过 VPN）」及触控通道模式与包计数。

### 通用 VPN 组网支持 & 多出口并行 STUN 跨出口 P2P 穿透（`2841619`、`c8212ff`）
- **通用覆盖网适配**：Linux / Windows / Qt / Android 全面放开对 Tailscale、EasyTier、ZeroTier、WireGuard 等任意虚拟组网接口与子网的识别和 UI 引导。
- **校园网 AP 隔离跨出口直连**：服务端与 Android 同 socket 并行探测多运营商 STUN 出口（`ext=` + 扩展 `POKE` + `reply_tag` 精准锁定 + DNAT-无-SNAT 非对称收包），在 AP 隔离校园网下自动绕过 DERP 中继直通 ~18ms P2P。

### 单进程化、Windows 服务端 & 触控/界面大修
- **Windows 单进程镜像服务端**：DXGI + D3D11 + Media Foundation 硬件 MFT + CNG 加密 + `InjectTouchInput` 原生 10 点触控 + Winsock2 RUDP，配套 MinGW 交叉编译与 GitHub Actions MSVC+Qt6 自动便携打包。
- **Linux 进程内视频管线合并**：原 `tlstream` 子进程并入 `tethrlink-core`（`gst_stream_pipeline.*`），移除 `socketpair` IPC 与泵线程。
- **Linux 原生多点触控与点击特效**：`TLPI1` 声明 `nt=1`、默认启用 `libei` EIS 触控、事件驱动 `timerfd` 修复 Chrome 轻点丢失、新增跟随系统强调色的 XWayland 轻量化点击光晕。
- **UI 统一升级**：`qt-server` 重写为 Split View 分组卡片 + 浅蓝粉/深色双皮肤；Android 新增浅/深主题、液态玻璃投屏看板、双指本地画布缩放与长按右键。


