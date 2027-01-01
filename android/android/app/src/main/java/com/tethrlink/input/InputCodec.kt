package com.tethrlink.input

import java.nio.ByteBuffer

/**
 * Wire format for pointer input, client -> server.
 *
 * Framing is `type:u8 length:u8 payload[length]`. The explicit length lets the
 * server skip a message type it does not recognise instead of losing sync, so
 * new message types can be added later without breaking an older peer.
 *
 * Multi-byte values are big-endian, which is also ByteBuffer's default, so no
 * byte-order juggling is needed on either side.
 */
object InputCodec {

    const val MSG_MOTION: Byte = 0x01
    const val MSG_BUTTON: Byte = 0x02
    const val MSG_AXIS: Byte = 0x03
    private const val MSG_KEYBOARD: Byte = 0x04
    const val MSG_TOUCH: Byte = 0x0D
    const val MSG_WHEEL: Byte = 0x0E
    const val MSG_INPUT_BATCH: Byte = 0x0F
    /** 相对指针移动（跨屏鼠标/指针锁定）：2×f32 BE 像素增量，可越过当前扩展屏边界。 */
    const val MSG_MOTION_REL: Byte = 0x11

    const val TOUCH_DOWN: Int = 0
    const val TOUCH_MOVE: Int = 1
    const val TOUCH_UP: Int = 2
    const val TOUCH_CANCEL: Int = 3
    // 电源指令：1=重启 2=关机。与服务端 input_protocol.MSG_POWER 对应。
    private const val MSG_POWER: Byte = 0x05

    /** 隐私模式开关（0x09）。0x06 为历史禁用槽位，原生多点触控现使用 0x0D (`MSG_TOUCH`)。 */
    const val MSG_PRIVACY: Byte = 0x09

    const val BUTTON_LEFT = 0
    const val BUTTON_RIGHT = 1
    const val BUTTON_MIDDLE = 2

    /**
     * Appended after the fixed 94-byte hello to advertise pointer input.
     *
     * Safe against older servers: they read exactly 94 bytes and never read
     * further, so these extra bytes are simply discarded with the socket.
     */
    val EXT_BLOCK: ByteArray = extBlock(0)

    /**
     * 能力扩展块。cap_len=4：caps + 请求帧率(u16 BE) + flags(u8)。
     *
     * flags bit0 = 镜像模式（抓主屏，而不是新建虚拟副屏）。
     * 帧率由客户端选、服务端只做上限；给 0 表示"用服务端默认"。
     * 老服务端按 cap_len 消费整块、只取 caps，因此向后兼容。
     */
    /**
     * 客户端身份：服务端会逐个字节比对，不符直接拒绝（返回 TLREJ_）。
     * 这个分支的协议只服务自己人，不兼容原作者那套只有 caps 的握手。
     */
    const val TAG = "h-000-h"
    const val VERSION = "v1.0.0 mod"

    /** 编码偏好：0=自动 1=H.264 2=JPEG 3=H.265 4=AV1。 */
    const val CODEC_AUTO = 0
    const val CODEC_H264 = 1
    const val CODEC_JPEG = 2
    const val CODEC_H265 = 3
    /** AV1：同画质比 HEVC 省 ~25~35% 码率；平板有 c2.mtk.av1.decoder 硬解。 */
    const val CODEC_AV1 = 4

    /**
     * connect：本机 eth 服务器机器指纹（`uname -a` 的 SHA-256，32 字节）。
     *
     * 客户端从发现广播里拿到这个值，握手时回传，服务端用它与本机现算的值
     * 比对；服务端应答里也会回显一份，客户端再和自己存的那份比 —— **两边都比**，
     * 任何一边不一致就直接断开。这一位缺失或全零时服务端会拒绝握手。
     */
    const val CONNECT_LEN = 32

    fun extBlock(fps: Int, mirror: Boolean = false, bitrateKbps: Int = 0,
                 requestW: Int = 0, requestH: Int = 0,
                 selfDrawnCursor: Boolean = false,
                 codecPref: Int = CODEC_AUTO,
                 adaptNetwork: Boolean = false,
                 transport: Int = 0,
                 wantGcm: Boolean = true,
                 wantFec: Boolean = true,
                 extraCaps: Int = 0,
                 clientNonce: ByteArray = ByteArray(16),
                 connect: ByteArray = ByteArray(CONNECT_LEN),
                 publicEndpointIp: ByteArray? = null,
                 publicEndpointPort: Int = 0): ByteArray {
        val f = fps.coerceIn(0, 480)
        val br = bitrateKbps.coerceIn(0, 60000)
        // 请求分辨率：0 表示"不指定"，由服务端按设备/显示器推导。
        // 追加到原有 6 字节之后、cap_len 提到 10；老服务端按 cap_len 消费
        // 整块，所以多出来的字节不会污染后续输入流。
        val w = requestW.coerceIn(0, 4096)
        val h = requestH.coerceIn(0, 4096)
        // 可选 V4 尾部：握手前 STUN 得到的自身公网 IPv4:port（6 字节）。
        // 老服务端按 cap_len 整块消费、忽略不认识的尾部，完全向后兼容。
        val pubExtra = if (publicEndpointIp != null &&
            publicEndpointIp.size == 4 && publicEndpointPort in 1..65535) {
            byteArrayOf(
                publicEndpointIp[0], publicEndpointIp[1],
                publicEndpointIp[2], publicEndpointIp[3],
                ((publicEndpointPort shr 8) and 0xFF).toByte(),
                (publicEndpointPort and 0xFF).toByte(),
            )
        } else {
            ByteArray(0)
        }
        return byteArrayOf(
            0x54, 0x4C, 0x58, 0x31,          // "TLX1"
            (79 + pubExtra.size).toByte(),   // cap_len = 79 + 可选公网端点 6 字节
            // bit0 = 要指针输入；bit1 = 客户端自己画光标；bit2/3/5 = 10-bit/4:4:4 解码能力。
            (0x01 or (if (selfDrawnCursor) 0x02 else 0x00) or (extraCaps and 0xFC)).toByte(),
            ((f shr 8) and 0xFF).toByte(),   // fps hi
            (f and 0xFF).toByte(),           // fps lo
            // flags: bit0 = mirror；bit1 = 自适应网络；bit2 = 只要 TCP。
            // 开了 bit1 时，上面的 bitrate 字段语义变成**码率底线**
            // （服务端 adapt 时最低降到这儿就停），而不是固定码率 ——
            // 协议里只有这一个 16 位码率字段，用一个 flag 位区分两种含义，
            // 老客户端不设这位，服务端行为完全不变。
            //
            // bit2 的意义：服务端拿到 UDP socket 后会为这个连接**阻塞**等
            // 客户端的第一个 POKE（最长 8s，局域网 0.6s）。等的这段时间
            // tlstream 还没起、一帧都没有，所以不该让"根本不会用 UDP 的
            // 会话"白等。这一位就是"别等了"的信号，只在用户显式选了
            // 「仅 TCP」时置位。
            //
            // 注意别把 0/2 弄反：0（UDP 优先）要留 UDP 的机会，所以**不清**
            // 这一位反而是错的 —— 它必须是"tcpOnly ? 置位 : 不置"。
            // bit3 = 支持 AES-128-GCM（AEAD）。服务端据此在同一条连接上切 GCM，
            // 并在应答魔数里用 TLOG/TLOG2 变体告知结果；老服务端不认识这一位，
            // 会继续发 TLOK/TLOK2 → 客户端留在 CTR+HMAC，不会错配。
            // bit5 = 支持服务端编码器提醒（控制帧 subtype=4）。服务端只在这
            // 一位置位时发送，保证老 App 连新服务端不会把 subtype=4 当成结束会话。
            ((if (mirror) 0x01 else 0x00) or
             (if (adaptNetwork) 0x02 else 0x00) or
             (if (transport == 1) 0x04 else 0x00) or
             (if (wantGcm) 0x08 else 0x00) or
             (if (wantFec) 0x10 else 0x00) or
             0x20).toByte(),
            ((br shr 8) and 0xFF).toByte(),  // bitrate hi (kbps)
            (br and 0xFF).toByte(),          // bitrate lo
            ((w shr 8) and 0xFF).toByte(),   // width hi
            (w and 0xFF).toByte(),           // width lo
            ((h shr 8) and 0xFF).toByte(),   // height hi
            (h and 0xFF).toByte(),           // height lo
        ) + byteArrayOf(codecPref.coerceIn(0, 4).toByte()) +   // [10] 编码偏好
            fixedField(TAG, 8) +                                // [11..18] tag
            connect.copyOf(CONNECT_LEN) +                        // [19..50] connect
            fixedField(VERSION, 12) +                           // [51..62] version
            clientNonce +                                        // [63..78] 会话随机数
            pubExtra                                             // [79..84] 可选公网端点
    }

    /** 定长字段：短了补零，长了截断（服务端按固定偏移读）。 */
    private fun fixedField(value: String, len: Int): ByteArray {
        val out = ByteArray(len)
        val raw = value.toByteArray(Charsets.UTF_8)
        System.arraycopy(raw, 0, out, 0, minOf(raw.size, len))
        return out
    }

    /** 消息类型：身份心跳（服务端每 10 秒复核一次，不符即断）。 */
    const val MSG_IDENTITY = 0x10

    /** 心跳间隔：与服务端 frame_auth.HEARTBEAT_INTERVAL_S 保持一致。 */
    const val HEARTBEAT_INTERVAL_MS = 10_000L

    /** 身份心跳帧：tag(8) + version(12)，定长零填充。 */
    /** 声音路由：0=电脑+手机都有声，1=只有手机有声（默认） */
    fun audioRoute(mode: Int): ByteArray =
        byteArrayOf(0x07, 1, mode.toByte())

    /**
     * 隐私模式：0x09，payload 一个字节（1 = 开，0 = 关）。
     *
     * 语义是"关掉电脑那块屏的背光"，采集和声音继续 —— 平板当第二块屏时
     * 不想让旁边的人看到主屏在放什么。
     *
     * 与 [audioRoute] 同构：明文 payload，加密由调用方的 sealInput 负责。
     * 服务端的反向同步（界面改 → 平板）不走这条，走视频 socket 的带内信令
     * （`0xFFFFFFFF | subtype=2 | value`）。
     */
    fun privacy(enabled: Boolean): ByteArray =
        byteArrayOf(MSG_PRIVACY.toByte(), 1, if (enabled) 1 else 0)

    /**
     * 请求关键帧：`type=0x0B, length=1, payload=0`。
     *
     * 故意带一个 1 字节 payload 而不是 length=0：`sealInput()` 对 <3 字节的帧
     * 走明文直发短路（那个分支是给历史遗留的短帧兜底的），2 字节帧会被
     * 明文送出去、服务端按密文解直接丢弃。带 1 字节 payload 正好凑够 3 字节，
     * 和 `audioRoute()` 同一写法；服务端该分支不看 payload 内容。
     */
    fun requestKeyframe(): ByteArray = byteArrayOf(MSG_REQUEST_KEYFRAME.toByte(), 1, 0)

    /** 客户端 RUDP 链路拥塞反馈（0x0C，6B 大端载荷：rtt_p95_ms / drop_delta / nack_delta）。 */
    const val MSG_LINK_STATS = 0x0C

    fun linkStats(rttP95Ms: Int, dropDelta: Int, nackDelta: Int): ByteArray {
        val rtt = rttP95Ms.coerceIn(0, 65535)
        val drop = dropDelta.coerceIn(0, 65535)
        val nack = nackDelta.coerceIn(0, 65535)
        return byteArrayOf(
            MSG_LINK_STATS.toByte(),
            6,
            ((rtt shr 8) and 0xFF).toByte(),
            (rtt and 0xFF).toByte(),
            ((drop shr 8) and 0xFF).toByte(),
            (drop and 0xFF).toByte(),
            ((nack shr 8) and 0xFF).toByte(),
            (nack and 0xFF).toByte(),
        )
    }

    fun identity(): ByteArray =
        byteArrayOf(MSG_IDENTITY.toByte(), 20) + fixedField(TAG, 8) + fixedField(VERSION, 12)

    fun motion(x: Float, y: Float): ByteArray = frame(MSG_MOTION) { it.putFloat(x).putFloat(y) }

    fun motionRel(dx: Float, dy: Float): ByteArray = frame(MSG_MOTION_REL) { it.putFloat(dx).putFloat(dy) }

    fun axis(dx: Float, dy: Float): ByteArray = frame(MSG_AXIS) { it.putFloat(dx).putFloat(dy) }

    fun wheel(dx: Float, dy: Float): ByteArray = frame(MSG_WHEEL) { it.putFloat(dx).putFloat(dy) }

    fun touch(phase: Int, slot: Int, x: Float, y: Float): ByteArray = frame(MSG_TOUCH, 10) {
        it.put(phase.toByte()).put(slot.toByte()).putFloat(x).putFloat(y)
    }

    /** 紧凑定点指针坐标子项（0x01, len=4, u16 x, u16 y ∈ [0..65535]）。 */
    fun subMotionCompact(x: Float, y: Float): ByteArray {
        val qx = (x.coerceIn(0f, 1f) * 65535f + 0.5f).toInt().coerceIn(0, 65535)
        val qy = (y.coerceIn(0f, 1f) * 65535f + 0.5f).toInt().coerceIn(0, 65535)
        return byteArrayOf(
            MSG_MOTION, 4,
            ((qx ushr 8) and 0xFF).toByte(), (qx and 0xFF).toByte(),
            ((qy ushr 8) and 0xFF).toByte(), (qy and 0xFF).toByte(),
        )
    }

    /** 紧凑定点滚轮子项（0x0E, len=4, Q8.8 BE dx/dy）；超范围回退 8B float。 */
    fun subWheelCompact(dx: Float, dy: Float): ByteArray {
        if (dx !in -127f..127f || dy !in -127f..127f) return wheel(dx, dy)
        val ix = kotlin.math.round(dx * 256f).toInt().coerceIn(-32768, 32767)
        val iy = kotlin.math.round(dy * 256f).toInt().coerceIn(-32768, 32767)
        return byteArrayOf(
            MSG_WHEEL, 4,
            ((ix shr 8) and 0xFF).toByte(), (ix and 0xFF).toByte(),
            ((iy shr 8) and 0xFF).toByte(), (iy and 0xFF).toByte(),
        )
    }

    /** 紧凑定点多点触控子项（0x0D, len=6, phase, slot, u16 x, u16 y）。 */
    fun subTouchCompact(phase: Int, slot: Int, x: Float, y: Float): ByteArray {
        val qx = (x.coerceIn(0f, 1f) * 65535f + 0.5f).toInt().coerceIn(0, 65535)
        val qy = (y.coerceIn(0f, 1f) * 65535f + 0.5f).toInt().coerceIn(0, 65535)
        return byteArrayOf(
            MSG_TOUCH, 6,
            phase.toByte(), slot.toByte(),
            ((qx ushr 8) and 0xFF).toByte(), (qx and 0xFF).toByte(),
            ((qy ushr 8) and 0xFF).toByte(), (qy and 0xFF).toByte(),
        )
    }

    /**
     * 把多个已封好 `[type, len, payload...]` 的子事件打成一帧或若干帧
     * `MSG_INPUT_BATCH (0x0F)`（单批 ≤ 220B），一次 AES-GCM 封装多条输入事件。
     */
    fun inputBatchFrames(items: List<ByteArray>): List<ByteArray> {
        if (items.isEmpty()) return emptyList()
        if (items.size == 1 && items[0].size > 10) return items
        val out = ArrayList<ByteArray>(1)
        var i = 0
        while (i < items.size) {
            var payloadLen = 0
            val start = i
            while (i < items.size) {
                val sz = items[i].size
                if (payloadLen > 0 && payloadLen + sz > 220) break
                if (sz > 250) break
                payloadLen += sz
                i++
            }
            if (i == start) {
                out.add(items[i++])
                continue
            }
            val frame = ByteArray(2 + payloadLen)
            frame[0] = MSG_INPUT_BATCH
            frame[1] = payloadLen.toByte()
            var off = 2
            for (k in start until i) {
                val it = items[k]
                System.arraycopy(it, 0, frame, off, it.size)
                off += it.size
            }
            out.add(frame)
        }
        return out
    }

    /**
     * 键盘按键：payload 为 u32 BE 的 Unicode 码点。
     * 特殊键用 PUA 区约定（与服务端 _SPECIAL_KEYSYM 对应）：
     * 0xE000=Enter 0xE001=Backspace 0xE002=Tab 0xE003=Esc 0xE004=Del
     * 0xE010..0xE013=←↑→↓ 0xE014=Home 0xE015=End
     */
    fun keyboard(codepoint: Int): ByteArray = frame(MSG_KEYBOARD) { it.putInt(codepoint) }

    /**
     * 键盘按下/松开（HID 用法码），给物理键盘和修饰键用。
     *
     * 裸码点的 keyboard() 分不清「按住 shift 再按 a」和「a」——
     * 平板外接键盘的 shift 完全用不上。服务端 MSG_KEY_HID(0x08)
     * 直接走 uinput 的权能按键，evdev 码 = usage + 0x700。
     * usage: 0x04..0x1D = a..z，0x1E..0x27 = 1..0，修见 HID 修饰位掩码。
     */
    const val MSG_KEY_HID = 0x08

    /** 整段 UTF-8 文本（软键盘 IME commitText），服务端非 ASCII 走剪贴板粘贴注入。 */
    const val MSG_TEXT_INPUT = 0x0A

    /**
     * 请求关键帧（0x0B）。0 字节 payload —— 只表达"给我一个 IDR"。
     *
     * 用在丢帧（RUDP 整帧超时）或解码端等 IDR 时：不发的话只能盲等到
     * 下一个自然关键帧（GOP 一秒），最坏花屏 1 秒；发了服务端立刻
     * force-key-unit，等待压到一帧时间。
     */
    const val MSG_REQUEST_KEYFRAME = 0x0B

    /**
     * 把整段文本编码成 0x0A 帧序列（每帧 `[type:1][len:1][payload]`，未加密）。
     *
     * 线上封装 sealInput 后帧头 len 是 1 字节且含 28 字节 IV+Tag，因此明文载荷
     * 最多 255-28=227 字节。这里按 **Unicode 码点边界**切成 ≤200 字节的小块，
     * 绝不会把汉字的 3 字节序列或 emoji 的代理对从中间劈开。
     */
    fun textInputFrames(text: String): List<ByteArray> {
        if (text.isEmpty()) return emptyList()
        val out = ArrayList<ByteArray>()
        val current = java.io.ByteArrayOutputStream()
        var i = 0
        while (i < text.length) {
            val cp = text.codePointAt(i)
            val bytes = String(Character.toChars(cp)).toByteArray(Charsets.UTF_8)
            if (current.size() + bytes.size > 200 && current.size() > 0) {
                val chunk = current.toByteArray()
                out.add(byteArrayOf(MSG_TEXT_INPUT.toByte(), chunk.size.toByte()) + chunk)
                current.reset()
            }
            current.write(bytes)
            i += Character.charCount(cp)
        }
        if (current.size() > 0) {
            val chunk = current.toByteArray()
            out.add(byteArrayOf(MSG_TEXT_INPUT.toByte(), chunk.size.toByte()) + chunk)
        }
        return out
    }

    fun keyHid(usage: Int, pressed: Boolean, modifiers: Int = 0): ByteArray =
        frame(MSG_KEY_HID.toByte()) { buf ->
            buf.put(usage.toByte())
            buf.put((if (pressed) 1 else 0).toByte())
            buf.put(modifiers.toByte())
        }

    /**
     * 字符 → (HID 用法码, 是否需要 Shift)。
     *
     * 服务端把用法码交给 uinput 的真实键盘设备，所以这里必须给"键盘上
     * 那一颗键"，而不是字符本身：'A' 和 'a' 是同一颗键，区别只在 Shift。
     * 返回 null 表示这个字符在 US 键盘上打不出来（比如中文），交给上层去
     * 决定是丢弃还是走剪贴板。
     */
    /**
     * 预计算 ASCII 128 项查表（空间换时间）：低 8 位 = HID usage，bit 8 = needShift；0 表示无映射。
     */
    private val CHAR_TO_HID_LUT: IntArray = IntArray(128).apply {
        for (c in 'a'..'z') this[c.code] = 0x04 + (c - 'a')
        for (c in 'A'..'Z') this[c.code] = (0x04 + (c - 'A')) or 0x100
        for (c in '1'..'9') this[c.code] = 0x1E + (c - '1')
        this['0'.code] = 0x27
        this['\n'.code] = 0x28; this['\r'.code] = 0x28
        this[' '.code] = 0x2C
        this['-'.code] = 0x2D; this['='.code] = 0x2E
        this['['.code] = 0x2F; this[']'.code] = 0x30
        this['\\'.code] = 0x31; this[';'.code] = 0x33
        this['\''.code] = 0x34; this['`'.code] = 0x35
        this[','.code] = 0x36; this['.'.code] = 0x37; this['/'.code] = 0x38
        this['!'.code] = 0x1E or 0x100; this['@'.code] = 0x1F or 0x100
        this['#'.code] = 0x20 or 0x100; this['$'.code] = 0x21 or 0x100
        this['%'.code] = 0x22 or 0x100; this['^'.code] = 0x23 or 0x100
        this['&'.code] = 0x24 or 0x100; this['*'.code] = 0x25 or 0x100
        this['('.code] = 0x26 or 0x100; this[')'.code] = 0x27 or 0x100
        this['_'.code] = 0x2D or 0x100; this['+'.code] = 0x2E or 0x100
        this['{'.code] = 0x2F or 0x100; this['}'.code] = 0x30 or 0x100
        this['|'.code] = 0x31 or 0x100; this[':'.code] = 0x33 or 0x100
        this['"'.code] = 0x34 or 0x100; this['~'.code] = 0x35 or 0x100
        this['<'.code] = 0x36 or 0x100; this['>'.code] = 0x37 or 0x100
        this['?'.code] = 0x38 or 0x100
    }

    /** O(1) 零装箱查表：低 8 位 = HID usage，bit 8 = needShift；0 表示非 US 键位。 */
    fun charToHidPacked(ch: Char): Int {
        val code = ch.code
        return if (code in 0..127) CHAR_TO_HID_LUT[code] else 0
    }

    fun charToHid(ch: Char): Pair<Int, Boolean>? {
        val packed = charToHidPacked(ch)
        if (packed == 0) return null
        return (packed and 0xFF) to ((packed and 0x100) != 0)
    }

    object Mods {
        const val CTRL = 0x01
        const val SHIFT = 0x02
        const val ALT = 0x04
        const val META = 0x08
    }

    /** 电源指令：action 1=重启、2=关机。服务端执行 systemctl。 */
    fun power(action: Int): ByteArray = frame(MSG_POWER) { it.put(action.toByte()) }

    object Keys {
        const val ENTER = 0xE000
        const val BACKSPACE = 0xE001
        const val TAB = 0xE002
        const val ESC = 0xE003
        const val DEL = 0xE004
        const val LEFT = 0xE010
        const val UP = 0xE011
        const val RIGHT = 0xE012
        const val DOWN = 0xE013
        const val HOME = 0xE014
        const val END = 0xE015
    }

    fun button(button: Int, pressed: Boolean): ByteArray =
        byteArrayOf(MSG_BUTTON, 2, button.toByte(), if (pressed) 1 else 0)

    // ★ 不要在这里加 0x06 触摸编码。原因见上方 MSG_POWER 之后的注释。
    //   触摸统一由 MainActivityV2.handleSurfaceTouch 经 gestureInterpreter
    //   转成 motion + button。

    private inline fun frame(type: Byte, size: Int = 8, fill: (ByteBuffer) -> Unit): ByteArray {
        val payload = ByteBuffer.allocate(size)
        fill(payload)
        val out = ByteArray(2 + size)
        out[0] = type
        out[1] = size.toByte()
        System.arraycopy(payload.array(), 0, out, 2, size)
        return out
    }
}
