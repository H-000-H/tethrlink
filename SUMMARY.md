# TethrLink 架构与协议手册

本文是 TethrLink 项目的**权威技术文档**，涵盖跨平台架构、端口布局、完整线上协议字节定义、多出口 P2P 打洞与 RUDP 传输机制、热路径优化设计与故障排查。

C++ 代码风格与工程准则（含「禁止轮询」铁律）见 [`STYLE.md`](STYLE.md)；协议常量权威定义位于 [`server-cpp/src/core/constants.hh`](server-cpp/src/core/constants.hh)。

---

## 一、系统组成与跨平台架构

| 模块 | 技术栈 | 职责 |
|---|---|---|
| `server-cpp/` | C++23 (`tethrlink-core` / `.exe`) | **单进程服务端核心**：采集、硬件编码、加密、P2P RUDP 隧道、输入注入、剪贴板与音频服务 |
| `qt-server/` | Qt 6 (`tethrlink-server`) | 跨平台控制界面（Split View 侧栏 + 分组卡片、浅蓝粉/深色双主题、扫码配对，支持 `--no-backend` 纯 UI 预览） |
| `android/android/` | Kotlin + Jetpack Compose + JNI | **主力平板客户端**：MediaCodec 低延迟硬解、多出口 P2P 打洞、带内低延迟触控/鼠标、Opus 音频、P2P 链路状态看板 |
| `qt-client/` | Qt 6 + FFmpeg (`tethrlink-qt`) | 桌面辅助客户端（Linux / Windows） |

### `server-cpp/src/` 分层

- `platform/host_platform.*`：跨平台契约（`IVirtualDisplay`、`IInputInjector`、`HostCapabilities`）。
- `platform/linux/`：
  - `gst_stream_pipeline.*`：进程内 PipeWire → GStreamer（GL/CUDA 零拷贝）→ 硬件编码（NVENC / VA-API / SVT-AV1）→ 4 槽无锁发送环直推 `RudpTunnel`。
  - `rd/`：Mutter D-Bus ScreenCast/RemoteDesktop 会话与 `libei`（EIS）输入注入——支持原生多点触控、亚像素平滑滚动（`ei_device_scroll_delta`）、零延迟甩动惯性、16 槽位图数组与编译期 HID 查表。
  - `click_feedback.*`：XWayland ARGB 鼠标穿透按压光晕叠层（颜色实时跟随 GNOME `accent-color`；`TETHRLINK_CLICK_FX=0` 关闭）。
- `platform/win32/`：
  - 单进程零外部 DLL 实现：DXGI Desktop Duplication + D3D11 `ID3D11VideoProcessor` GPU 缩放 + Media Foundation 硬件 MFT + Windows CNG 加密 + `SendInput` / `InjectTouchInput` + Winsock2 `Win32RudpTunnel`。
- `session/`：跨平台握手编排（`handshake_handler.cc`）、ABR/FEC 统计控制（`stream_stats_runner.cc`）与客户端会话生命周期（`client_session.cc`）。
- `net/`：通用 VPN/覆盖网识别（`link.*`）、多出口并行 STUN（`p2p.*`）、双向打洞（`udp_channel.*`）、RUDP + SipHash-2-4 + XOR FEC（`rudp.*`、`rudp_tunnel.*`）、XFixes 3.0 剪贴板与 Opus 音频服务。

后端核心查找顺序（`qt-server/src/core/control.cc`）：
1. `TETHRLINK_SERVER_BIN=<path>`（最高优先级）
2. `/usr/bin/tethrlink-core`、`/usr/local/bin/tethrlink-core`（Windows 为同目录 `tethrlink-core.exe`）
3. `<repo>/server-cpp/build/tethrlink-core`

---

## 二、端口与网络布局

| 端口 | 协议 | 用途 |
|---|---|---|
| `51137`（`P`） | TCP / UDP | 握手 + 加密控制/键盘输入；UDP 打洞成功后视频与实时触控/鼠标走 `TLU1` RUDP，异常自动无损回落同一条 TCP |
| `51138`（`P+1`） | TCP | 吞吐测速（裸字节流） |
| `51139`（`P+2`） | TCP | `TLCB1` 双向剪贴板同步 |
| `51140`（`P+3`） | TCP | `TLAU1` 音频流下发（Opus 48kHz 立体声 / PCM s16le 回退） |
| `8765` | UDP | 局域网发现广播（JSON） |
| `8766` | UDP | `TLSTAT` 服务端每秒链路统计推送 |
| `8767` | UDP | `TLDISC` 单播主机指纹查询（穿透 AP 隔离与 VPN 组网） |

- **通用 VPN / 覆盖网自动适配**：自动识别任意虚拟组网网卡（`tailscale*`、`tun*`、`tap*`、`utun*`、`wg*`、`zt*`、`et*`、`easytier*`、Windows Wintun/WireGuard/EasyTier 等），支持以任意 VPN 作为控制信令入口并自动尝试升级至物理局域网或跨出口公网 P2P 直连。

---

## 三、主连接握手与能力协商

```text
Client → TLHELO(6) | device_id(16) | screen_w(u32 BE) | screen_h(u32 BE) | device_name(≤64, 0-pad) | TLX1(5+cap_len)
Server → MAGIC(6)  | w(u32 BE) | h(u32 BE) | codec(u8) | server_nonce(16) | connect(32) | [TLPI1|...\n]
```

### 1. 应答魔数（固定 6 字节，总定长头 63 字节）

| 魔数 | 含义 |
|---|---|
| `TLOG2_` / `TLOG__` | 握手成功，启用 **AES-128-GCM**（带 `2` 表示输入通道已协商） |
| `TLOK2_` / `TLOK__` | 握手成功，回退 **AES-256-CTR + HMAC-SHA256**（兼容老客户端） |
| `TLBUSY` | 已有活跃会话占用 |
| `TLREJ_` | 身份 tag / version / `connect` 主机指纹不匹配 |

### 2. `TLX1` 扩展块（v3，`cap_len = 79`）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 1 | `caps` | `bit0`=指针输入, `bit1`=客户端自绘光标, `bit2`=HEVC 10bit, `bit3`=AV1 10bit, `bit5`=AVC 4:4:4 |
| 1 | 2 | `fps` | 请求帧率（`u16 BE`，最终取 `min(请求, 服务端上限)`） |
| 3 | 1 | `flags` | `bit0`=镜像, `bit1`=自适应 ABR, `bit2`=仅 TCP, `bit3`=AES-128-GCM, `bit4`=XOR FEC + 带内控制 |
| 4 | 2 | `bitrate` | 请求码率或 ABR 底线（kbps，`u16 BE`） |
| 6 | 4 | `width`, `height` | 请求尺寸（各 `u16 BE`，单边为 0 时按比例自动推导） |
| 10 | 1 | `codec_pref` | `0=Auto, 1=H.264, 2=JPEG, 3=H.265, 4=AV1` |
| 11 | 8 | `tag` | 客户端身份标签（0 填充） |
| 19 | 32 | `connect` | 主机 `uname -a` / 机器标识的 SHA-256 指纹 |
| 51 | 12 | `version` | 客户端版本（0 填充） |
| 63 | 16 | `client_nonce` | 会话随机数 |

### 3. `TLPI1` 坐标与扩展能力行（可选，以 `\n` 结尾）

```text
TLPI1|<ext_ip>|<ext_port>|0|<stable>|<local_port>|<local_ip1,local_ip2,...>|<caps>
```

`<caps>` 为逗号分隔键值：
- `nt=1`：服务端支持原生多点触控（Linux `libei` / Windows `InjectTouchInput`）
- `uinput=1`：服务端支持 RUDP 带内实时触控/鼠标输入（`kTypeInput = 9`）
- `fmac=1`：服务端支持 `T_DATA`/`T_FEC` 的 SipHash-2-4 快速校验
- `ext=ip2:port2;ip3:port3`：多出口并行 STUN 探测到的额外公网映射（电信/移动/联通多出口校园网穿透）

---

## 四、会话密钥与帧加密

```text
master  = HMAC-SHA256(PSK, client_nonce || server_nonce)
enc_key = HKDF-SHA256(master, info="enc", 32)
mac_key = HKDF-SHA256(master, info="mac", 32)
```

线上视频帧统一头布局：`len(u32 BE) | iv(12) | tag(16) | ciphertext`：
- **AES-128-GCM**：使用 `enc_key[:16]` 单趟 AEAD；Android 侧在 RUDP 缓冲池尾部预留 16B 余量，直接将 16B `tag` 附到密文尾就地 `doFinal`，实现零整帧拷贝解密。
- **AES-256-CTR + HMAC-SHA256**：兼容旧端及音频/剪贴板通道。
- **防重放**：96 位单调递增 IV（随机 64 位起点 + 32 位递增计数），接收端严格校验单调性。
- **PSK 读取优先级**：`TETHRLINK_PSK` → `~/.config/tethrlink/psk` → `settings.json`（≥ 16 字节，禁止内置默认密钥）。

---

## 五、多出口 P2P 打洞与 `TLU1` RUDP 隧道

### 1. 多出口 STUN 与跨出口 / DNAT 感知打洞
1. 跨网段 / VPN 握手时，服务端在主 UDP socket 上并行向多运营商 STUN 服务器探测（`poll`/`WSAPoll`，≤ 0.65s），收集所有公网出口并通过 `TLPI1` 的主地址与 `ext=` 下发。
2. 客户端复用同一已绑定 `DatagramChannel` 并行探测自身公网出口（≤ 280ms），将自身公网端点附在 `"TLP2P"` 后组成扩展 `POKE`；候选顺序优先 **同网段物理局域网 → 跨出口公网 P2P → VPN 隧道兜底**。
3. 服务端收到扩展 `POKE` 后向 `recvfrom` 源地址发 `T_PONG(seq=0)`，并向各客户端公网出口发 `T_PONG(seq=1..k)`；客户端收到任意验签通过的 `T_PONG` 后立即回发带 `base=reply_tag`（及可选 `flags=0x02` 协商 `fmac`）的签名 `T_PING`。
4. 服务端锁定 `reply_tag` 对应的双向可达端点建隧道；两端均兼容校园网「DNAT 无 SNAT」非对称回包（HMAC 验签通过后放行并缓存源地址，不改写出站端点）。

### 2. `TLU1` 报文格式

```text
MAGIC "TLU1"(4) | type(1) | flags(1) | seq(4) | base(4) | frame(4)
| index(2) | total(2) | len(2) | extra(2) | payload(len) | mac(8)
```

单包上限 1200B（最大分片载荷 1166B），发送环容量 `8192`（无锁 Seqlock 供 NACK 线程并发补发）：

| `type` | 名称 | 说明 |
|---|---|---|
| `1` | `Data` | 视频帧分片（`flags bit0 = Last`；协商 `fmac=1` 后走 SipHash-2-4） |
| `2` | `Nack` | 选择重传请求：`want_frame(4) \| count(2) \| index[count](2)` |
| `3` / `4` | `Ping` / `Pong` | 1Hz 心跳保活与单调时钟 RTT 采样（确认 Ping `flags bit1 = FLAG_FAST_MAC`） |
| `5` | `Bye` | 主动断开通知 |
| `6` | `Fec` | 64 位字宽 XOR 奇偶校验冗余片（`flags=g_count`，`extra=xor_len`，单包丢失 0-RTT 恢复） |
| `7` | `Keyframe` | 带内 UDP 关键帧请求（零 TCP 队头阻塞） |
| `8` | `LinkStats` | 带内 UDP 链路健康上报（`rtt_p95 \| drop_delta \| nack_delta`） |
| `9` | `Input` | **带内实时触控/鼠标输入**：`seq` 单调序号 + 64 位滑窗去重；纯移动 `flags=0` 丢弃乱序旧包，边沿事件 `flags=1` 12ms 自动补发 1 份副本防卡触点/卡键 |

---

## 六、输入通道、带内控制帧与辅助通道

### 1. 输入消息（Client → Server）

统一帧结构：`type(u8) | length(u8) | payload[length]`。当服务端声明 `uinput=1` 且 UDP 通道打开时，实时指针/触控/滚轮帧直走 RUDP `kTypeInput = 9`（HMAC-SHA256 认证）；键盘、文本与系统控制指令继续走 AES 加密 TCP 通道：

| `type` | 消息 | 载荷与说明 |
|---|---|---|
| `0x01` | `PointerMotion` | `2 × f32 BE` 归一化 `[0,1]` |
| `0x02` | `PointerButton` | `idx(u8) \| pressed(u8)`（`0=左 1=右 2=中`） |
| `0x03` | `PointerAxis` | `2 × f32 BE` 连续平滑滚动增量 |
| `0x04` | `Keyboard` | `u32 BE` Unicode 码点 |
| `0x05` | `Power` | `1=重启 2=关机` |
| `0x06` | *(保留禁用)* | 历史单点触控槽位，禁止复用 |
| `0x07` | `AudioRoute` | `0=双方出声 1=仅平板出声` |
| `0x08` | `KeyHid` | `usage(u8) \| pressed(u8) \| modifiers(u8)` |
| `0x09` | `Privacy` | `enabled(u8)` 主屏背光隐私开关 |
| `0x0A` | `TextInput` | UTF-8 整段文本（≤ 200B/块，中文/Emoji 粘贴注入） |
| `0x0B` | `RequestKeyframe` | 请求编码器立即生成 IDR |
| `0x0C` | `LinkStats` | `rtt_p95(u16) \| drop_delta(u16) \| nack_delta(u16)` |
| `0x0D` | `Touch` | 原生多点触控：`phase(0=DOWN 1=MOVE 2=UP 3=CANCEL) \| slot \| nx \| ny` |
| `0x0E` | `PointerWheel` | 滚轮增量：`dx(f32) \| dy(f32)`（1.0 = 1 格） |
| `0x0F` | `InputBatch` | 紧凑批容器：`u16` 定点坐标多事件合并单包发送 |
| `0x10` | `Identity` | `tag(8) + version(12)` 10s 周期身份心跳 |

### 2. 视频 TCP 带内控制帧（Server → Client，6 字节明文）

`0xFFFFFFFF(4) | subtype(u8) | value(u8)`：
- `subtype = 1`：服务端主动停止会话（客户端立即返回连接页）。
- `subtype = 2`：隐私模式状态同步（`value = 0/1`）。
- `subtype = 3`：UDP 通道失效，服务端已无损将视频流切回当前 TCP 连接。

### 3. 辅助通道与发现
- **剪贴板（`TLCB1`，`51139/TCP`）** 与 **音频（`TLAU1`，`51140/TCP`）**：握手均为 `MAGIC(5) + client_nonce(16) ↔ server_nonce(16)`，之后使用同构帧加密。Linux 剪贴板采用 X11/XWayland **XFixes 3.0 + ICCCM** 常驻事件驱动（零子进程、零轮询）。
- **发现与指纹**：UDP `8765` 局域网广播 JSON；UDP `8767` 收到 `"TLDISC"` 后单播回复同构 JSON（含最新 `connect` 指纹）。

---

## 七、会话收尾顺序与排查手册

### 强制收尾顺序（Linux）
1. 注销 `RudpTunnel::set_on_input({})`（等待在途 UDP 输入回调安全退出）
2. `DesktopBridge::shutdown()`：先 `RemoteDesktop::dispose()` 释放全部按键/触点，再关闭 `ScreenCast` 虚拟屏
3. `StreamProcess::terminate()` → join 统计线程 → 停止 `RudpTunnel`（按需发停止控制帧）
4. 无条件恢复音频路由、主屏背光（隐私模式）与面板刷新率
5. 冷却 1s 后释放会话锁

### 常见问题排查
- **“Session creation inhibited”**：Linux 曾被 `kill -9` 强杀导致 Mutter 抑制计数泄漏，只能注销重新登录桌面会话；日常务必用正常退出或 `SIGTERM`。
- **校园网走 VPN 但未升 P2P**：确认两边已更新到支持多出口 STUN（`ext=`）的新版；Android 悬浮胶囊显示 `P2P 18ms` 表示已绕过 VPN 中继，显示 `VPN` 表示走隧道。
- **输入完全无响应**：核对两端是否已重新扫码配对（PSK 一致）以及加密魔数协商是否匹配。
- **仅手机有声但电脑仍出声（Linux）**：确认 PipeWire/PulseAudio 可创建 `module-null-sink` 且默认输出切换成功。
- **改了 C++ 却未生效**：先检查 `which tethrlink-core`、`/usr/bin/tethrlink-core` 与 `TETHRLINK_SERVER_BIN` 环境变量是否仍指向旧二进制。
