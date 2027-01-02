#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace tethrlink::proto
{

    /**
 * ── 握手魔数 ────────────────────────────────────────────────────────────────
 * **三个都是 6 字节**。长度本身就是协议的一部分：客户端按这些字节数读，
 * 少一个字节就会被判非法直接关连接。
 * 这里曾经错过，而且错得很难发现（因为当时还没有任何代码用到它们）：
 * 常量被写成了 8 字节的 "TLHELLO1" / "TLBUSY00"，而协议里是
 * MAGIC_HELLO = "TLHELO"    ← 注意**只有一个 L**
 * MAGIC_BUSY  = "TLBUSY"
 * 拼写和长度**同时**错。服务端按 `hello[:6]` 比较，8 字节常量永远不相等，
 * 表现会是"每个客户端都被判非法、直接关连接"，而日志只有一行 Incoming。
 * 现在长度由下面的 static_assert 钉死。
 */
    inline constexpr std::array<std::uint8_t, 6> kMagicHello{'T', 'L', 'H', 'E', 'L', 'O'};
    /** BUSY 表示「稍后再试」（有会话在跑）；REJ 表示「你这个客户端我不服务」。 */
    inline constexpr std::array<std::uint8_t, 6> kMagicBusy{'T', 'L', 'B', 'U', 'S', 'Y'};
    inline constexpr std::array<std::uint8_t, 6> kMagicReject0{'T', 'L', 'R', 'E', 'J', '_'};

    /**
 * 握手应答的魔数。两个都**恰好 6 字节** —— 客户端按固定偏移读后面的
 * (w,h,codec)，magic 长度变了整个应答就错位。
 * kMagicOk   纯视频会话
 * kMagicOk2  输入已协商（客户端据此启动输入发送）
 * 下划线是填充，不是笔误：6 字节要塞进两个可读的缩写只能这样。
 */
    inline constexpr std::array<std::uint8_t, 6> kMagicOk{'T', 'L', 'O', 'K', '_', '_'};
    inline constexpr std::array<std::uint8_t, 6> kMagicOk2{'T', 'L', 'O', 'K', '2', '_'};

    /**
 * 应答魔数还兼任「帧加密算法」告知：
 *   TLOG__ / TLOG2_  —— OK / OK2，且本连接帧用 AES-128-GCM
 * 用魔数而不是追加字节：老客户端按 6 字节比较魔数，遇到不认识的变体
 * 会抛「Unexpected server response」—— 不会误把 GCM 帧当 CTR 去解。
 * 而新客户端看到旧魔数（TLOK__ / TLOK2_）就知道服务端是旧版、继续用
 * CTR+HMAC，天然向后兼容。
 */
    inline constexpr std::array<std::uint8_t, 6> kMagicOkGcm{'T', 'L', 'O', 'G', '_', '_'};
    inline constexpr std::array<std::uint8_t, 6> kMagicOk2Gcm{'T', 'L', 'O', 'G', '2', '_'};

    /** 六个字节都一样长，用静态断言把"别再加个 0 补成 8"钉死。 */
    static_assert(kMagicHello.size() == 6);
    static_assert(kMagicBusy.size() == 6);
    static_assert(kMagicReject0.size() == 6);
    static_assert(kMagicOk.size() == 6);
    static_assert(kMagicOk2.size() == 6);
    static_assert(kMagicOkGcm.size() == 6);
    static_assert(kMagicOk2Gcm.size() == 6);

    /**
 * ── 视频 socket 带内控制帧 ──────────────────────────────────────────────────
 * 帧头是 4 字节 `0xFFFFFFFF`（任何合法帧长度都到不了它：单帧上限 8 MiB），
 * 后面跟 subtype(1) + value(1)，共 6 字节，明文、不加密。
 *
 * 旧 Python 服务端在主动停止时发 `FF FF FF FF 01 00`（subtype=1 =
 * server stopped），客户端据此区分「服务端主动停的」和「链路断了」并退回
 * 连接页。删掉 Python 版之后 C++ 服务端漏了这一步，客户端收不到停止帧、又
 * 看不到 EOF（UDP 模式下 TCP 没人读），界面就永远停在最后一帧。
 *
 * 加新 subtype 必须三端（服务端发送点 / Android / 桌面客户端）同时认识。
 */
    inline constexpr std::uint8_t kControlSubtypeStopped = 1;  // 服务端主动停止
    inline constexpr std::uint8_t kControlSubtypePrivacy = 2;  // 隐私模式（value 0/1）
    /** UDP 通道故障，服务端把视频流切回 TCP（客户端清掉 UDP 残帧后接着读 TCP 帧）。 */
    inline constexpr std::uint8_t kControlSubtypeFallback = 3;
    /**
 * 服务端编码器提醒（value 是按位或的 kNotice* 掩码）。只在客户端在
 * TLX1 flags 里声明 kFlagServerNotice 时才发 —— 老客户端会把未知
 * subtype 当成"服务端已结束会话"直接断开，所以必须用能力位把关。
 */
    inline constexpr std::uint8_t kControlSubtypeNotice = 4;
    /** 服务端实时输入控制权限变更（value 0=禁止控制仅观看 / 1=允许控制，需 kFlagServerNotice）。 */
    inline constexpr std::uint8_t kControlSubtypeInput = 5;
    /** UDP P2P 探测恢复健康，服务端通知客户端从 TCP 无损切回 UDP 直连（需 kFlagServerNotice）。 */
    inline constexpr std::uint8_t kControlSubtypeSwitchUdp = 6;
    inline constexpr std::size_t kControlFrameLen = 6;

    /** 服务端提醒掩码（kControlSubtypeNotice 的 value）。 */
    inline constexpr std::uint8_t kNoticeHevcMissing = 0x01;
    inline constexpr std::uint8_t kNoticeAv1Missing = 0x02;
    inline constexpr std::uint8_t kNoticeJpegMissing = 0x04;
    inline constexpr std::uint8_t kNoticeSoftwareEncoder = 0x08;

    /**
 * ── 能力扩展块（TLX1）──────────────────────────────────────────────────────
 * offset  size  field       meaning
 * 0       4     marker      "TLX1"
 * 4       1     cap_len     后续能力字节数
 * 5       cap_len  capability
 * 自描述的意义：老服务端按 cap_len 消费整块，只读它认识的前 N 字节，
 * 因此后续追加字段（fps / 分辨率 / 身份 / nonce）全部向后兼容，
 * 也不会在流上留下脏字节被误当成第一条输入消息。
 */
    inline constexpr std::array<std::uint8_t, 4> kExtMarker{'T', 'L', 'X', '1'};
    inline constexpr std::size_t kExtHeaderLen = kExtMarker.size() + 1;  // 5

    inline constexpr std::uint8_t kCapPointerInput = 0x01;
    inline constexpr std::uint8_t kCapSelfDrawnCursor = 0x02;
    /** 高位能力协商位（向后兼容：旧服务端忽略，旧客户端发 0 走 8-bit NV12）。 */
    inline constexpr std::uint8_t kCapHevc10Bit = 0x04;
    inline constexpr std::uint8_t kCapAv1_10Bit = 0x08;
    inline constexpr std::uint8_t kCapAvc444 = 0x20;

    /**
 * 帧加密算法协商。客户端在 TLX1 的 flags 字节里用 bit3 声明「支持 AES-GCM」；
 * 服务端在握手应答 connect 之后额外发 1 字节算法标识，两边都支持时选 GCM，
 * 否则保持旧的 AES-256-CTR + HMAC-SHA256（老客户端不受影响）。
 *
 * 为什么必须协商而不是直接换：帧的加密原语变了，任何一端没升级都会
 * 「连上但每帧验签失败 → 花屏」。有了协商位，旧客户端自动留在旧算法。
 */
    enum class FrameAlg : std::uint8_t
    {
        CtrHmac = 0,  // AES-256-CTR + HMAC-SHA256（旧，默认）
        AesGcm = 1,   // AES-128-GCM（AEAD，一次遍历）
    };
    inline constexpr std::uint8_t kFlagAesGcm = 0x08;  // TLX1 flags bit3
    inline constexpr std::uint8_t kFlagFec = 0x10;     // TLX1 flags bit4: 自适应 XOR FEC + 带内关键帧/批输入
    inline constexpr std::uint8_t kFlagServerNotice = 0x20;  // TLX1 flags bit5: 接受 kControlSubtypeNotice 提醒

    /** 各字段偏移（同一块 payload 内的位置） */
    inline constexpr std::size_t kExtCapsOff = 0;
    inline constexpr std::size_t kExtFpsOff = 1;  // 2 字节 BE
    inline constexpr std::size_t kExtFlagsOff = 3;
    inline constexpr std::size_t kExtBitrateOff = 4;  // 2 字节 BE，kbps
    inline constexpr std::size_t kExtWidthOff = 6;    // 2 字节 BE
    inline constexpr std::size_t kExtHeightOff = 8;   // 2 字节 BE
    inline constexpr std::size_t kExtCodecOff = 10;
    inline constexpr std::size_t kExtTagOff = 11;  // 8 字节零填充
    /**
 * 机器指纹：客户端从发现广播里读到的 `uname -a` SHA-256，原样回传 32 字节。
 * 夹在 tag 与 version 之间，构成"我在跟谁说话"的三元组。
 */
    inline constexpr std::size_t kExtConnectOff = 19;
    inline constexpr std::size_t kExtVersionOff = 51;  // 12 字节零填充
    inline constexpr std::size_t kExtNonceOff = 63;    // 16 字节

    inline constexpr std::size_t kExtTagLen = 8;
    inline constexpr std::size_t kExtVersionLen = 12;
    inline constexpr std::size_t kExtConnectLen = 32;
    inline constexpr std::size_t kExtNonceLen = 16;

    // 各版本块总长 —— 用作「至少要有这么长」的判据。
    inline constexpr std::size_t kExtLenV1 = 10;  // caps+fps+flags+bitrate+size
    inline constexpr std::size_t kExtLenV2 = kExtVersionOff + kExtVersionLen;  // 63
    inline constexpr std::size_t kExtLenV3 = kExtNonceOff + kExtNonceLen;      // 79
    // 可选扩展（V4）：客户端握手前 STUN 得到的自身公网 IPv4:port，供服务端在打洞
    // 等待窗内主动向该端点发 UDP 探针，打开地址/端口限制型 NAT 的入站过滤。
    inline constexpr std::size_t kExtPublicEndpointOff = kExtLenV3;  // 79
    inline constexpr std::size_t kExtPublicEndpointLen = 6;          // 4B IPv4 + 2B port BE
    inline constexpr std::size_t kExtLenV4 = kExtPublicEndpointOff + kExtPublicEndpointLen;  // 85

    /** ── 客户端身份（不符一律拒绝，不做降级）───────────────────────────────────── */
    inline constexpr std::string_view kClientTag = "h-000-h";
    inline constexpr std::string_view kClientVersion = "v1.0.0 mod";

    /** ── 编码偏好 ──────────────────────────────────────────────────────────────── */
    enum class CodecPref : std::uint8_t
    {
        Auto = 0,
        H264 = 1,
        Jpeg = 2,
        H265 = 3,
        /**
         * AV1（0x04）。比 HEVC 再省 ~25~35% 码率（同画质实测），且平板有
         * 硬件解码器（c2.mtk.av1.decoder.lowlatency）。服务端用 nvav1enc /
         * svtav1enc 编，tlstream 走 av1parse（OBU 流）。老客户端不认识这个
         * 值 → parse_codec_pref 落到 Auto → 服务端按本机能力选，不会出错。
         */
        Av1 = 4,
    };

    [[nodiscard]] constexpr auto parse_codec_pref(std::uint8_t v) noexcept -> CodecPref
    {
        switch (v)
        {
        case 1: return CodecPref::H264;
        case 2: return CodecPref::Jpeg;
        case 3: return CodecPref::H265;
        case 4: return CodecPref::Av1;
        default: return CodecPref::Auto;  // 非法值一律降级为"自动"
        }
    }

    /**
 * ── 输入消息类型 ────────────────────────────────────────────────────────────
 * 帧格式 `type:u8 length:u8 payload[length]`，显式长度让不认识的类型
 * 可以被**跳过**而不是致命，因此以后加消息类型不会让老版本失步。
 */
    enum class InputType : std::uint8_t
    {
        PointerMotion = 0x01,  // payload: 2×f32 BE 归一化坐标 [0,1]
        PointerButton = 0x02,  // payload: idx(u8) pressed(u8)
        PointerAxis = 0x03,    // payload: 2×f32 BE 滚动量
        Keyboard = 0x04,       // payload: u32 BE Unicode 码点
        Power = 0x05,          // payload: 1=重启 2=关机
        // 0x06 是历史遗留的空位，**不要复用**。
        // 曾经在这里定义过 `Touch = 0x06`（单点触摸），只有本仓库的 C++ 后端
        // 认识它：`desktop_bridge.cc` 派发到 `Session::touch()` → mutter 的
        // `NotifyTouch*`。但同一份协议在另外三端是缺失的 ——
        // · Python 后端 `server/core/input_dispatch.py` 没有 0x06 分支，
        // 未知类型在 dispatch 末尾被**静默丢弃**（不报错、不打日志）
        // · Qt 客户端 `qt-client/src/core/protocol.hh` 的 InputType 里
        // 0x05 之后直接是 0x07
        // 结果是同一个 Android 包，切到 Python 后端就"点哪儿都没反应"，
        // 而且客户端日志一切正常（enqueue→sent type=6 一条不少）。这种
        // **单边扩展**一旦失配就是静默失败，比报错难查得多。
        // 现在触摸统一走 `PointerMotion + PointerButton` 的指针模拟，四端
        // 完全一致。要恢复原生触摸手势（GTK/Qt 的双指缩放等），必须**四端
        // 同时**补上，不能只改后端。
        AudioRoute = 0x07,  // payload: 0=两端都有声 1=只有手机
        KeyHid = 0x08,      // payload: usage(u8) pressed(u8) modifiers(u8)
        /**
     * 隐私模式开关（客户端 → 服务端）。payload: enabled(u8)。
     *
     * 语义是"把电脑这块屏关掉（背光关），声音和采集继续"—— 平板当第二块屏
     * 时用户不想让旁边的人看到主屏在放什么。
     *
     * 方向是单向的：这个 type 只出现在**上行**。服务端要把状态推给客户端
     * 走的是视频 socket 的带内信令（`0xFFFFFFFF | subtype=2 | value`），
     * 因为 tlstream 是那条连接唯一的帧写者。
     *
     * ⚠ 加这个 type 必须三端同时认识（server-cpp / android / qt-client）：
     * 老客户端不认它会被 `default:` 按长度跳过（无害），但**服务端**不认识的
     * 话就是静默丢弃 —— 这正是 0x06 那次"切到 Python 后端就点哪儿都没反应"的
     * 教训。当前四端已同步。
     */
        Privacy = 0x09,
        /**
     * 整段 UTF-8 文本（软键盘 IME commitText）。payload: UTF-8 字节串（变长，
     * 受 1 字节帧长限制明文 ≤ 227 字节，客户端按码点边界切块 ≤ 200 字节）。
     * 0x04 只能单码点且服务端 keysym 路径在 GNOME 上只覆盖当前 keymap，
     * 中文上屏整串走 0x0A，服务端按 RustDesk 成熟方案用剪贴板 + Shift+Insert 注入。
     * 不认识的旧服务端按帧长跳过，不失步。
     */
        TextInput = 0x0A,
        /**
     * 请求关键帧（客户端 → 服务端）。payload: 0 字节（可用长度 0）。
     *
     * 场景：UDP 丢片导致整帧被放弃（RUDP 判超时）、或解码端等待 IDR 时，
     * 客户端会"盲等"到下一个自然关键帧 —— GOP 是 1 秒，最坏花屏 1 秒。
     * 发这条消息让服务端立刻 force-key-unit，把等待从几百毫秒压到一帧。
     *
     * 老服务端不认识会按帧长跳过（0 字节长度，不失步），无害；
     * 老客户端不会发，也不影响。
     */
        RequestKeyframe = 0x0B,
        /** RUDP 链路健康反馈（客户端 → 服务端）：rtt_p95_ms(u16 BE)|drop_delta(u16 BE)|nack_delta(u16 BE)。 */
        LinkStats = 0x0C,
        /** 原生多点触控（Windows/Wayland 并存双输入模式）：phase(u8)|slot(u8)|nx(f32 BE)|ny(f32 BE)。 */
        Touch = 0x0D,
        /** 实体鼠标离散滚轮（1 单位=1 格，不经触控屏 15x 倍率）：dx(f32 BE)|dy(f32 BE)。 */
        PointerWheel = 0x0E,
        /** 紧凑批量输入容器：连续子消息 [sub_type(u8)|sub_payload...]，u16 定点坐标，一次加密整批提交。 */
        InputBatch = 0x0F,
        Identity = 0x10,  // payload: tag(8) + version(12)，定长零填充
        /** 相对指针移动（鼠标指针锁定模式）：dx(f32 BE)|dy(f32 BE)，单位为逻辑像素，可跨越屏幕边界。 */
        PointerMotionRelative = 0x11,
    };

    inline constexpr std::size_t kInputHeaderLen = 2;  // type + length

    /**
 * 音频转发端口。与 Python 版（server/core/audio_server.py 的默认值）以及
 * 客户端的硬编码保持一致 —— 改这里必须同步改客户端，否则它会一直报
 * "音频失败: ECONNREFUSED 51140"。
 */
    inline constexpr std::uint16_t kAudioPort = 51140;

    /** 修饰键位掩码 */
    inline constexpr std::uint8_t kModCtrl = 0x01;
    inline constexpr std::uint8_t kModShift = 0x02;
    inline constexpr std::uint8_t kModAlt = 0x04;
    inline constexpr std::uint8_t kModGui = 0x08;

    /**
 * 线上用的小索引而不是 evdev 常量：Linux 实现细节不该泄漏进
 * 一个 Android 客户端也要讲的协议里。
 */
    [[nodiscard]] constexpr auto button_to_evdev(std::uint8_t idx) noexcept -> std::uint16_t
    {
        switch (idx)
        {
        case 0: return 0x110;  // BTN_LEFT
        case 1: return 0x111;  // BTN_RIGHT
        case 2: return 0x112;  // BTN_MIDDLE
        default: return 0;     // 不认识的按钮 —— 调用方丢弃
        }
    }

    /** 特殊键的 PUA 区约定（Keyboard 消息用） */
    inline constexpr std::uint32_t kKeyPuaEnter = 0xE000;
    inline constexpr std::uint32_t kKeyPuaBackspace = 0xE001;
    inline constexpr std::uint32_t kKeyPuaTab = 0xE002;
    inline constexpr std::uint32_t kKeyPuaEscape = 0xE003;

    /** ── 帧加密（v5）───────────────────────────────────────────────────────────── */
    inline constexpr std::size_t kIvLen = 12;
    inline constexpr std::size_t kTagLen = 16;
    inline constexpr std::size_t kKeyLen = 32;
    inline constexpr std::size_t kNonceLen = 16;
    /**
 * 不提供内置默认密钥：写死在二进制里的密钥 strings 就能提取。
 * 未配置时拒绝启动加密，而不是悄悄用一个众所周知的默认值。
 */
    inline constexpr std::size_t kMinPskLen = 16;

    /** 身份心跳 */
    inline constexpr int kHeartbeatIntervalS = 10;
    inline constexpr int kMaxAuthFailures = 10;
    inline constexpr int kMaxFrameAuthFailures = 10;

    /**
 * ── 辅助通道 ────────────────────────────────────────────────────────────────
 * magic 长度是协议的一部分：客户端按这个字节数读并比对，
 * 截短或改长都会让客户端判非法并关闭连接。
 */
    inline constexpr std::array<std::uint8_t, 5> kMagicClipboard{'T', 'L', 'C', 'B', '1'};
    inline constexpr std::array<std::uint8_t, 5> kMagicAudio{'T', 'L', 'A', 'U', '1'};

    /** 端口在基址上的偏移。加通道前先看这张表，别随手挑。 */
    inline constexpr std::uint16_t kPortBase = 51137;
    inline constexpr std::uint16_t kPortSpeedtest = kPortBase + 1;
    inline constexpr std::uint16_t kPortClipboard = kPortBase + 2;
    inline constexpr std::uint16_t kPortAudio = kPortBase + 3;

}  // namespace tethrlink::proto
