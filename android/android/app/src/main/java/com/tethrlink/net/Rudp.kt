package com.tethrlink.net

import java.security.MessageDigest
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

/**
 * 可靠 UDP 传输（`TLU1` RUDP），与 Linux / Windows 服务端（`server-cpp/src/net/rudp.*`）
 * 及桌面端（`qt-client/src/core/rudp.*`）逐字节一致。
 *
 * 特性：
 *   · 分片重组 + 选择重传（NACK）+ 自适应 XOR FEC 零往返恢复；
 *   · 协商 `fmac=1` 后对已由 AES-GCM 整帧加密的视频/FEC 分片走 SipHash-2-4（零 JNI），
 *     控制与实时输入包（`T_INPUT = 9`）维持完整 HMAC-SHA256；
 *   · 载荷不重复加密（上游帧已完成 AES-128-GCM 或 AES-256-CTR+HMAC 封装）。
 */
object Rudp {

    const val MAGIC = "TLU1"

    /** 单个数据报上限（含头部与 MAC）。 */
    const val MAX_DATAGRAM = 1200
    const val HEADER_LEN = 26
    const val MAC_LEN = 8
    const val MAX_CHUNK = MAX_DATAGRAM - HEADER_LEN - MAC_LEN

    /** 一帧默认最多等多久（毫秒）；首包测出 RTT 前给 700ms 余量避免中继首帧 IDR 超时黑屏，测出 RTT 后动态收敛。 */
    const val FRAME_DEADLINE_MS = 700L

    /** 动态整帧超时上限（毫秒），覆盖 400ms+ 跨国 DERP 中继下的 1~2 次 NACK 往返，防止 0 帧死循环。 */
    const val MAX_FRAME_DEADLINE_MS = 1600L

    /** 单帧最大字节数（重组缓冲大小）。2 MiB 足够 1080p 高码率 IDR。 */
    const val MAX_FRAME_BYTES = 2 * 1024 * 1024

    /** 帧出现后多久才允许对缺失片发 NACK（避开"片还在路上"的假缺片）。 */
    const val NACK_GRACE_MS = 10L

    /** 同一帧两次 NACK 之间的最小间隔。 */
    const val NACK_RETRY_MS = 20L

    /** 发送端重传缓冲深度（片）。8192 可覆盖 400ms+ 高码率突发，避免 NACK 还没补就被覆盖。 */
    const val SEND_RING = 8192

    const val T_DATA = 1
    const val T_NACK = 2
    const val T_PING = 3
    const val T_PONG = 4
    const val T_BYE = 5
    const val T_FEC = 6
    const val T_KEYFRAME = 7
    const val T_LINKSTATS = 8
    const val T_INPUT = 9

    /**
     * 报文类型在数据报里的偏移。
     *
     * 布局：`magic(4) | type(1) | flags(1) | …`。调用方偶尔需要在不解密
     * 整包的情况下看一眼类型（比如只给 PONG 计数），所以把这个偏移暴露出来。
     */
    const val TYPE_OFFSET = 4

    /** 标志位：本片是本帧最后一片。 */
    const val FLAG_LAST = 0x01

    /** 标志位（打洞确认 T_PING）：协商启用 SipHash-2-4 快速视频/FEC 分片校验（fmac=1）。 */
    const val FLAG_FAST_MAC = 0x02

    private fun loadLe64(b: ByteArray, off: Int): Long =
        (b[off].toLong() and 0xFFL) or
            ((b[off + 1].toLong() and 0xFFL) shl 8) or
            ((b[off + 2].toLong() and 0xFFL) shl 16) or
            ((b[off + 3].toLong() and 0xFFL) shl 24) or
            ((b[off + 4].toLong() and 0xFFL) shl 32) or
            ((b[off + 5].toLong() and 0xFFL) shl 40) or
            ((b[off + 6].toLong() and 0xFFL) shl 48) or
            ((b[off + 7].toLong() and 0xFFL) shl 56)

    private fun storeLe64(b: ByteArray, off: Int, v: Long) {
        b[off] = (v and 0xFFL).toByte()
        b[off + 1] = ((v ushr 8) and 0xFFL).toByte()
        b[off + 2] = ((v ushr 16) and 0xFFL).toByte()
        b[off + 3] = ((v ushr 24) and 0xFFL).toByte()
        b[off + 4] = ((v ushr 32) and 0xFFL).toByte()
        b[off + 5] = ((v ushr 40) and 0xFFL).toByte()
        b[off + 6] = ((v ushr 48) and 0xFFL).toByte()
        b[off + 7] = ((v ushr 56) and 0xFFL).toByte()
    }

    /** 64 位字宽异或：`buf[dstOff..+len) ^= buf[srcOff..+len)`，比逐字节循环减少 87% 循环与边界检查。 */
    internal fun xorBytesInPlace(buf: ByteArray, dstOff: Int, srcOff: Int, len: Int) {
        var i = 0
        val vecEnd = len and 7.inv()
        while (i < vecEnd) {
            val d = dstOff + i
            val s = srcOff + i
            storeLe64(buf, d, loadLe64(buf, d) xor loadLe64(buf, s))
            i += 8
        }
        while (i < len) {
            val d = dstOff + i
            buf[d] = (buf[d].toInt() xor buf[srcOff + i].toInt()).toByte()
            i++
        }
    }

    /**
     * 标准 SipHash-2-4（Aumasson-Bernstein），与 C++ `tethrlink::net::siphash24` 逐字节一致。
     * 纯 Kotlin 寄存器运算，零 JNI / 零对象分配（~15ns/包）。
     */
    fun siphash24(key: ByteArray, data: ByteArray, off: Int = 0, len: Int = data.size - off): Long {
        val k0 = loadLe64(key, 0)
        val k1 = loadLe64(key, 8)
        return siphash24Keyed(k0, k1, data, off, len)
    }

    internal fun siphash24Keyed(k0: Long, k1: Long, data: ByteArray, off: Int, len: Int): Long {
        var v0 = 0x736f6d6570736575L xor k0
        var v1 = 0x646f72616e646f6dL xor k1
        var v2 = 0x6c7967656e657261L xor k0
        var v3 = 0x7465646279746573L xor k1

        val fullBlocks = len ushr 3
        var p = off
        for (i in 0 until fullBlocks) {
            val m = loadLe64(data, p)
            p += 8
            v3 = v3 xor m
            // Round 1
            v0 += v1; v1 = java.lang.Long.rotateLeft(v1, 13); v1 = v1 xor v0; v0 = java.lang.Long.rotateLeft(v0, 32)
            v2 += v3; v3 = java.lang.Long.rotateLeft(v3, 16); v3 = v3 xor v2
            v0 += v3; v3 = java.lang.Long.rotateLeft(v3, 21); v3 = v3 xor v0
            v2 += v1; v1 = java.lang.Long.rotateLeft(v1, 17); v1 = v1 xor v2; v2 = java.lang.Long.rotateLeft(v2, 32)
            // Round 2
            v0 += v1; v1 = java.lang.Long.rotateLeft(v1, 13); v1 = v1 xor v0; v0 = java.lang.Long.rotateLeft(v0, 32)
            v2 += v3; v3 = java.lang.Long.rotateLeft(v3, 16); v3 = v3 xor v2
            v0 += v3; v3 = java.lang.Long.rotateLeft(v3, 21); v3 = v3 xor v0
            v2 += v1; v1 = java.lang.Long.rotateLeft(v1, 17); v1 = v1 xor v2; v2 = java.lang.Long.rotateLeft(v2, 32)
            v0 = v0 xor m
        }

        var b = (len.toLong() and 0xFFL) shl 56
        val rem = len and 7
        if (rem >= 7) b = b or ((data[p + 6].toLong() and 0xFFL) shl 48)
        if (rem >= 6) b = b or ((data[p + 5].toLong() and 0xFFL) shl 40)
        if (rem >= 5) b = b or ((data[p + 4].toLong() and 0xFFL) shl 32)
        if (rem >= 4) b = b or ((data[p + 3].toLong() and 0xFFL) shl 24)
        if (rem >= 3) b = b or ((data[p + 2].toLong() and 0xFFL) shl 16)
        if (rem >= 2) b = b or ((data[p + 1].toLong() and 0xFFL) shl 8)
        if (rem >= 1) b = b or (data[p].toLong() and 0xFFL)

        v3 = v3 xor b
        for (r in 0 until 2) {
            v0 += v1; v1 = java.lang.Long.rotateLeft(v1, 13); v1 = v1 xor v0; v0 = java.lang.Long.rotateLeft(v0, 32)
            v2 += v3; v3 = java.lang.Long.rotateLeft(v3, 16); v3 = v3 xor v2
            v0 += v3; v3 = java.lang.Long.rotateLeft(v3, 21); v3 = v3 xor v0
            v2 += v1; v1 = java.lang.Long.rotateLeft(v1, 17); v1 = v1 xor v2; v2 = java.lang.Long.rotateLeft(v2, 32)
        }
        v0 = v0 xor b

        v2 = v2 xor 0xFFL
        for (r in 0 until 4) {
            v0 += v1; v1 = java.lang.Long.rotateLeft(v1, 13); v1 = v1 xor v0; v0 = java.lang.Long.rotateLeft(v0, 32)
            v2 += v3; v3 = java.lang.Long.rotateLeft(v3, 16); v3 = v3 xor v2
            v0 += v3; v3 = java.lang.Long.rotateLeft(v3, 21); v3 = v3 xor v0
            v2 += v1; v1 = java.lang.Long.rotateLeft(v1, 17); v1 = v1 xor v2; v2 = java.lang.Long.rotateLeft(v2, 32)
        }
        return v0 xor v1 xor v2 xor v3
    }

    /** 最多容忍多少帧乱序。 */
    private const val MAX_REORDER_FRAMES = 64

    /** 同时重组的帧上限。 */
    private const val MAX_ASSEMBLING = 512

    private val MAGIC_BYTES = MAGIC.toByteArray(Charsets.US_ASCII)

    // ── 字节序工具 ────────────────────────────────────────────────────────
    // 全协议大端。手写而不是用 ByteBuffer：这里是热路径（一帧几十次调用），
    // 也避免到处 wrap/allocate。

    internal fun put32(out: ByteArray, off: Int, v: Int) {
        out[off] = ((v ushr 24) and 0xFF).toByte()
        out[off + 1] = ((v ushr 16) and 0xFF).toByte()
        out[off + 2] = ((v ushr 8) and 0xFF).toByte()
        out[off + 3] = (v and 0xFF).toByte()
    }

    internal fun put16(out: ByteArray, off: Int, v: Int) {
        out[off] = ((v ushr 8) and 0xFF).toByte()
        out[off + 1] = (v and 0xFF).toByte()
    }

    internal fun get32(buf: ByteArray, off: Int): Int =
        ((buf[off].toInt() and 0xFF) shl 24) or
            ((buf[off + 1].toInt() and 0xFF) shl 16) or
            ((buf[off + 2].toInt() and 0xFF) shl 8) or
            (buf[off + 3].toInt() and 0xFF)

    internal fun get16(buf: ByteArray, off: Int): Int =
        ((buf[off].toInt() and 0xFF) shl 8) or (buf[off + 1].toInt() and 0xFF)

    fun hmacSha256(key: ByteArray, data: ByteArray): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        return mac.doFinal(data)
    }

    /**
     * 每包都 `getInstance` + `init` 的代价（实测 ~10.8µs/包）比 HMAC 本身
     * 贵一个数量级；[Codec] 因此持有一个复用实例（实测 1.5µs/包）。
     *
     * `Mac` 不是线程安全的，所以**一个 Codec 实例只能在一个线程里用**：
     * 协议层本来就是这样用的（Receiver 只在收包线程、Sender 只在发送线程），
     * 不要为了省对象把它跨线程共享。
     */
    internal fun newMac(key: ByteArray): Mac =
        Mac.getInstance("HmacSHA256").also { it.init(SecretKeySpec(key, "HmacSHA256")) }

    /** 拆包结果。字段与 C++/Python 端的 open() 输出一一对应；支持在 Receiver 复用零分配。 */
    class Packet(
        var type: Int = 0,
        var flags: Int = 0,
        var seq: Int = 0,
        var base: Int = 0,
        var frame: Int = 0,
        var index: Int = 0,
        var total: Int = 0,
        /** 载荷视图：与 datagram 共享底层数组，不要长期持有。 */
        var payload: ByteArray = ByteArray(0),
        var payloadOff: Int = 0,
        var payloadLen: Int = 0,
        /** 扩展字段（偏移 24..25 BE；T_FEC 用作组内分片长度异或值）。 */
        var extra: Int = 0,
    )

    class Codec(private val macKey: ByteArray, val fastMac: Boolean = false) {

        private val mac: Mac = newMac(macKey)
        private val digest = ByteArray(32)
        private val sipK0: Long = if (macKey.size >= 16) loadLe64(macKey, 0) else 0L
        private val sipK1: Long = if (macKey.size >= 16) loadLe64(macKey, 8) else 0L

        private fun useFastMac(type: Int): Boolean =
            fastMac && macKey.size >= 16 && (type == T_DATA || type == T_FEC)

        private fun writeTag(type: Int, buf: ByteArray, signedLen: Int) {
            if (useFastMac(type)) {
                val authLen = minOf(signedLen, HEADER_LEN + 8)
                val h = siphash24Keyed(sipK0, sipK1, buf, 0, authLen)
                for (i in 0 until MAC_LEN) {
                    buf[signedLen + i] = ((h ushr (i * 8)) and 0xFFL).toByte()
                }
                return
            }
            signInto(buf, 0, signedLen)
            System.arraycopy(digest, 0, buf, signedLen, MAC_LEN)
        }

        private fun verifyTag(type: Int, datagram: ByteArray, signedLen: Int): Boolean {
            if (useFastMac(type)) {
                val authLen = minOf(signedLen, HEADER_LEN + 8)
                val h = siphash24Keyed(sipK0, sipK1, datagram, 0, authLen)
                val got = loadLe64(datagram, signedLen)
                return h == got
            }
            signInto(datagram, 0, signedLen)
            var diff = 0
            for (i in 0 until MAC_LEN) {
                diff = diff or ((digest[i].toInt() and 0xFF) xor (datagram[signedLen + i].toInt() and 0xFF))
            }
            return diff == 0
        }

        fun seal(
            type: Int,
            flags: Int,
            seq: Int,
            base: Int,
            frame: Int,
            index: Int,
            total: Int,
            chunk: ByteArray,
            chunkOff: Int = 0,
            chunkLen: Int = chunk.size,
            extra: Int = 0,
        ): ByteArray {
            val out = ByteArray(HEADER_LEN + chunkLen + MAC_LEN)
            System.arraycopy(MAGIC_BYTES, 0, out, 0, 4)
            out[4] = (type and 0xFF).toByte()
            out[5] = (flags and 0xFF).toByte()
            put32(out, 6, seq)
            put32(out, 10, base)
            put32(out, 14, frame)
            put16(out, 18, index)
            put16(out, 20, total)
            put16(out, 22, chunkLen)
            put16(out, 24, extra)
            System.arraycopy(chunk, chunkOff, out, HEADER_LEN, chunkLen)
            writeTag(type, out, HEADER_LEN + chunkLen)
            return out
        }

        /** 单次分配直接构造并签名 NACK 数据报，位图 O(missing) 遍历缺片，省去扫描全部已收片。 */
        fun sealNackBits(
            seq: Int,
            base: Int,
            wantFrame: Int,
            missingCount: Int,
            gotBits: LongArray,
            total: Int,
        ): ByteArray {
            val bodyLen = 6 + (missingCount shl 1)
            val out = ByteArray(HEADER_LEN + bodyLen + MAC_LEN)
            System.arraycopy(MAGIC_BYTES, 0, out, 0, 4)
            out[4] = (T_NACK and 0xFF).toByte()
            out[5] = 0
            put32(out, 6, seq)
            put32(out, 10, base)
            put32(out, 14, wantFrame)
            put16(out, 18, 0)
            put16(out, 20, 0)
            put16(out, 22, bodyLen)
            put32(out, HEADER_LEN, wantFrame)
            put16(out, HEADER_LEN + 4, missingCount)
            var off = HEADER_LEN + 6
            val words = (total + 63) ushr 6
            for (w in 0 until words) {
                val validBits = minOf(64, total - (w shl 6))
                val validMask = if (validBits == 64) -1L else ((1L shl validBits) - 1L)
                var missing = gotBits[w].inv() and validMask
                val baseIdx = w shl 6
                while (missing != 0L) {
                    val bit = java.lang.Long.numberOfTrailingZeros(missing)
                    missing = missing and (missing - 1L)
                    put16(out, off, baseIdx + bit)
                    off += 2
                }
            }
            val signedLen = HEADER_LEN + bodyLen
            signInto(out, 0, signedLen)
            System.arraycopy(digest, 0, out, signedLen, MAC_LEN)
            return out
        }

        /** 零分配验签拆包：结果直接写入调用方复用的 [dst]，成功返回 true。 */
        fun openInto(datagram: ByteArray, len: Int, dst: Packet): Boolean {
            if (len < HEADER_LEN + MAC_LEN) return false
            if (datagram[0] != MAGIC_BYTES[0] || datagram[1] != MAGIC_BYTES[1] ||
                datagram[2] != MAGIC_BYTES[2] || datagram[3] != MAGIC_BYTES[3]
            ) return false
            val payloadLen = get16(datagram, 22)
            if (len != HEADER_LEN + payloadLen + MAC_LEN) return false

            val type = datagram[4].toInt() and 0xFF
            val signedLen = len - MAC_LEN
            if (!verifyTag(type, datagram, signedLen)) return false

            dst.type = type
            dst.flags = datagram[5].toInt() and 0xFF
            dst.seq = get32(datagram, 6)
            dst.base = get32(datagram, 10)
            dst.frame = get32(datagram, 14)
            dst.index = get16(datagram, 18)
            dst.total = get16(datagram, 20)
            dst.payload = datagram
            dst.payloadOff = HEADER_LEN
            dst.payloadLen = payloadLen
            dst.extra = get16(datagram, 24)
            return true
        }

        /**
         * 验签并拆包。失败返回 null（调用方静默丢弃这一包即可）。
         */
        fun open(datagram: ByteArray, len: Int): Packet? {
            val p = Packet()
            return if (openInto(datagram, len, p)) p else null
        }

        /** HMAC-SHA256(buf[off, off+len)) → [digest]（不分配，不 copyOf）。 */
        private fun signInto(buf: ByteArray, off: Int, len: Int) {
            mac.reset()
            mac.update(buf, off, len)
            // doFinal(dst) 把结果直接写进 digest，省掉每次 new 一个 32B 数组
            mac.doFinal(digest, 0)
        }
    }

    /**
     * 交付出去的一整帧。
     *
     * bytes 是**复用缓冲**（同一帧缓冲池），调用方必须在本次 feed 回调内
     * 消费完（解密/解码），不能长期持有 —— 下一帧会覆盖同一块内存。
     * 这与旧版"每次 joinChunks 新分配一个 ByteArray"相反：
     * 旧路径每帧 1 次整帧分配 + 1 次整帧拷贝 + 每片 1 次数组分配。
     */
    class Assembled(
        val frame: Int,
        val bytes: ByteArray,
        /** 有效长度（bytes 可能比它大）。 */
        val len: Int = bytes.size,
    )

    /**
     * 接收端：重组、按帧序交付、产生 NACK。
     *
     * **不是线程安全的**：调用方（UdpVideoTransport 的收包线程）自己保证
     * 串行，另外 [pendingNacks] 由收包线程在同一个循环里调用。
     */
    class Receiver(macKey: ByteArray, fastMac: Boolean = false) {

        private val codec = Codec(macKey, fastMac)
        private val pktScratch = Packet()

        private class Frame {
            var frame: Int = 0
            var base: Int = 0
            var total: Int = 0
            /** 64 位位图追踪已收片（1 个 Long 覆盖 64 片，省 8 倍内存，支持硬件 tzcnt 跳跃扫描）。 */
            var gotBits = LongArray(4)
            var chunkLens = IntArray(64)
            var fecGroups: ArrayList<FecGroup>? = null
            var missingCount = 0
            var firstMissing = 0
            var maxIndex = -1
            var sawLast = false
            var firstAt = 0L
            var lastAt = 0L
            var lastNackAt = 0L
            var lastChunkLen = 0
            var buf: ByteArray? = null

            fun isGot(idx: Int): Boolean =
                (gotBits[idx ushr 6] and (1L shl (idx and 63))) != 0L

            fun markGot(idx: Int) {
                val w = idx ushr 6
                gotBits[w] = gotBits[w] or (1L shl (idx and 63))
            }

            fun advanceFirstMissing() {
                var fm = firstMissing
                while (fm < total) {
                    val w = fm ushr 6
                    val bit = fm and 63
                    val word = gotBits[w] ushr bit
                    val tz = java.lang.Long.numberOfTrailingZeros(word.inv())
                    val step = minOf(tz, 64 - bit)
                    fm += step
                    if (bit + step < 64) break
                }
                firstMissing = if (fm > total) total else fm
            }

            fun reset(frameNo: Int, baseSeq: Int, totalChunks: Int, now: Long) {
                frame = frameNo
                base = baseSeq
                total = totalChunks
                val needWords = (totalChunks + 63) ushr 6
                if (gotBits.size < needWords) {
                    gotBits = LongArray(maxOf(needWords, gotBits.size shl 1))
                } else {
                    java.util.Arrays.fill(gotBits, 0, needWords, 0L)
                }
                if (chunkLens.size < totalChunks) {
                    chunkLens = IntArray(maxOf(totalChunks, chunkLens.size shl 1))
                }
                fecGroups?.clear()
                missingCount = totalChunks
                firstMissing = 0
                maxIndex = -1
                sawLast = false
                firstAt = now
                lastAt = now
                lastNackAt = 0L
                lastChunkLen = 0
                buf = null
            }
        }

        private class FecGroup(
            val start: Int,
            val count: Int,
            val xorLen: Int,
            val parity: ByteArray,
        )

        private var nextCtlSeq = 1
        private var primed = false
        private var expectFrame = 0
        private val frames = ArrayList<Frame>(8)
        private val framePool = ArrayList<Frame>(8)
        private var lastDataAt = 0L
        private var srttMs = -1L
        private var rttVarMs = -1L
        private var frameDeadlineMs = FRAME_DEADLINE_MS
        private var nackRetryMs = NACK_RETRY_MS

        /**
         * 帧重组缓冲池（best-fit + 预留 16B 尾部余量供 FrameCrypto 零拷贝 GCM 解密）：
         * 优先在池中挑选最小足够大的缓冲，避免大帧（IDR）直接丢弃小缓冲导致反复分配。
         */
        private val bufPool = ArrayList<ByteArray>(6)

        private fun acquireFrame(frameNo: Int, baseSeq: Int, totalChunks: Int, now: Long): Frame {
            val f = if (framePool.isNotEmpty()) framePool.removeAt(framePool.size - 1) else Frame()
            f.reset(frameNo, baseSeq, totalChunks, now)
            return f
        }

        private fun recycleFrameObj(f: Frame) {
            f.buf = null
            f.fecGroups?.clear()
            if (framePool.size < 8) framePool.add(f)
        }

        private fun acquireBuf(size: Int): ByteArray {
            // 预留 16 字节尾部余量，使 FrameCrypto.openInto() 能直接就地附尾 tag 零拷贝解密。
            val need = size + 16
            var bestIdx = -1
            var bestSize = Int.MAX_VALUE
            for (i in bufPool.indices) {
                val cap = bufPool[i].size
                if (cap >= need && cap < bestSize) {
                    bestSize = cap
                    bestIdx = i
                }
            }
            if (bestIdx >= 0) return bufPool.removeAt(bestIdx)
            return ByteArray(maxOf(need, 64 * 1024 + 16))
        }

        private fun releaseBuf(b: ByteArray?) {
            if (b == null) return
            if (bufPool.size < 6) {
                bufPool.add(b)
            } else {
                // 池满时淘汰最小缓冲，保留较大缓冲覆盖后续 IDR。
                var minIdx = 0
                for (i in 1 until bufPool.size) {
                    if (bufPool[i].size < bufPool[minIdx].size) minIdx = i
                }
                if (b.size > bufPool[minIdx].size) bufPool[minIdx] = b
            }
        }

        /**
         * 消费方用完一帧后归还重组缓冲（池复用，避免每帧 new 2MB）。
         * 必须在回调（解密/解码调用）返回之后调 —— 那之前 bytes 仍在使用。
         */
        fun recycle(a: Assembled) {
            releaseBuf(a.bytes)
        }

        var droppedFrames = 0L
            private set
        var deliveredFrames = 0L
            private set
        var dupOrLate = 0L
            private set
        var fecRecovered = 0L
            private set

        /** 距上一次收到 Data 包多久（毫秒）；从未收到返回 -1。 */
        fun silentMs(now: Long = System.currentTimeMillis()): Long =
            if (lastDataAt == 0L) -1 else now - lastDataAt

        fun reset() {
            primed = false
            expectFrame = 0
            frames.clear()
            bufPool.clear()
            lastDataAt = 0
            srttMs = -1L
            rttVarMs = -1L
            frameDeadlineMs = FRAME_DEADLINE_MS
            nackRetryMs = NACK_RETRY_MS
            droppedFrames = 0
            deliveredFrames = 0
            dupOrLate = 0
            fecRecovered = 0
        }

        /** 根据心跳 RTT 与抖动（RTTVAR）动态调整整帧放弃阈值与 NACK 重试间隔（位移替代除法）。 */
        fun updateRtt(rttMs: Long) {
            if (rttMs < 0) return
            if (srttMs < 0) {
                srttMs = rttMs
                rttVarMs = rttMs ushr 1
            } else {
                val diff = kotlin.math.abs(rttMs - srttMs)
                rttVarMs = (rttVarMs * 3L + diff) ushr 2
                srttMs = (srttMs * 3L + rttMs) ushr 2
            }
            // 局域网（srtt≈2ms）维持 260ms 极速超时；高延迟中继（如 400ms DERP）自动放宽到
            // ~2*RTT+4*RTTVAR+160ms，避免 NACK 补片还没飞回来整帧就作废引发 0 帧 IDR 风暴。
            frameDeadlineMs = ((srttMs shl 1) + (rttVarMs shl 2) + 160L).coerceIn(260L, MAX_FRAME_DEADLINE_MS)
            // NACK 重试间隔随 RTT 自适应：局域网 20ms，400ms 中继约 220ms，避免单次丢包连发 20 份重复 NACK。
            nackRetryMs = ((srttMs ushr 1) + 20L).coerceIn(NACK_RETRY_MS, 250L)
        }

        /**
         * 当前期望帧是否已满足“提前 NACK”条件（末片已到 / 后面已乱序到达 ≥3 片 /
         * 下一帧已开始到达），且尚未发过首轮 NACK。调用方可据此立即触发发送，
         * 不必干等固定轮询周期。
         */
        fun hasImmediateNack(): Boolean {
            if (frames.isEmpty()) return false
            for (f in frames) {
                if (f.frame == expectFrame && f.missingCount > 0 && f.lastNackAt == 0L) {
                    return f.sawLast || frames.size > 1 || (f.maxIndex - f.firstMissing) >= 3
                }
            }
            return false
        }

        /**
         * 喂一个数据报，返回因此凑齐的整帧（按序）。
         *
         * `needKeyframe` 是输出参数：整帧被放弃时为 true，调用方应让解码器
         * 等下一个 IDR。**不在入口清零它** —— 一次调用里可能先放弃超时帧、
         * 再交付新帧，两个分支都会走到；如果这里清零，放弃那条路径的信号就被
         * 后面覆盖掉了。
         */
        fun feed(datagram: ByteArray, len: Int, needKeyframe: BooleanArray?): List<Assembled> {
            val out = ArrayList<Assembled>(1)
            feedInto(datagram, len, System.currentTimeMillis(), needKeyframe, out)
            return out
        }

        /**
         * 零分配热路径：直接复用 [pktScratch] 拆包、复用外部 [now] 时间戳并将凑齐的帧
         * 追加到调用方 [out]，消除每数据报 `Packet` / `ArrayList` / `currentTimeMillis` 开销。
         */
        fun feedInto(
            datagram: ByteArray,
            len: Int,
            now: Long,
            needKeyframe: BooleanArray?,
            out: MutableList<Assembled>,
        ) {
            if (!codec.openInto(datagram, len, pktScratch)) return
            feedVerifiedPacket(pktScratch, now, needKeyframe, out)
        }

        /**
         * 免二次验签快路径：供外层已完成 `openInto` MAC 校验的收包线程直接喂入，
         * 将 60~120fps 视频流的每包验签开销直接砍半！
         */
        fun feedVerifiedPacket(
            pkt: Packet,
            now: Long,
            needKeyframe: BooleanArray?,
            out: MutableList<Assembled>,
        ) {
            val isFec = pkt.type == T_FEC
            if ((pkt.type != T_DATA && !isFec) || pkt.total == 0 || pkt.index >= pkt.total) {
                return
            }

            lastDataAt = now

            if (!primed) {
                primed = true
                expectFrame = pkt.frame
            }
            if (pkt.frame - expectFrame < 0) {
                dupOrLate++
                return
            }
            if (pkt.frame - expectFrame > MAX_REORDER_FRAMES) {
                val gap = (pkt.frame - expectFrame).toLong().coerceAtLeast(1L)
                for (f in frames) {
                    releaseBuf(f.buf)
                    recycleFrameObj(f)
                }
                frames.clear()
                expectFrame = pkt.frame
                droppedFrames += gap
                needKeyframe?.set(0, true)
            }

            var target = findFrame(pkt.frame)
            if (target == null) {
                target = acquireFrame(pkt.frame, pkt.base, pkt.total, now).also {
                    insertFrameSorted(it)
                }
            } else if (target.total != pkt.total || (!isFec && target.isGot(pkt.index))) {
                return
            }

            if (target.base != pkt.base) {
                releaseBuf(target.buf)
                frames.remove(target)
                recycleFrameObj(target)
                if (target.frame == expectFrame) {
                    expectFrame++
                    droppedFrames++
                    needKeyframe?.set(0, true)
                }
                return
            }

            if (isFec) {
                val gCount = pkt.flags.coerceAtMost(pkt.total - pkt.index)
                if (gCount >= 2 && pkt.payloadLen > 0) {
                    val parity = ByteArray(pkt.payloadLen)
                    System.arraycopy(pkt.payload, pkt.payloadOff, parity, 0, pkt.payloadLen)
                    val groups = target.fecGroups ?: ArrayList<FecGroup>(2).also { target.fecGroups = it }
                    if (groups.none { it.start == pkt.index }) {
                        groups.add(FecGroup(pkt.index, gCount, pkt.extra, parity))
                    }
                    target.lastAt = now
                    tryRecoverFec(target, now)
                }
            } else {
                val dstOff = pkt.index * MAX_CHUNK
                val need = pkt.total * MAX_CHUNK
                var tbuf = target.buf
                if (tbuf == null || tbuf.size < need + 16) {
                    tbuf = acquireBuf(need)
                    target.buf = tbuf
                }
                if (dstOff + pkt.payloadLen > tbuf.size) return
                System.arraycopy(pkt.payload, pkt.payloadOff, tbuf, dstOff, pkt.payloadLen)
                target.chunkLens[pkt.index] = pkt.payloadLen
                if (pkt.index == pkt.total - 1) target.lastChunkLen = pkt.payloadLen
                if ((pkt.flags and FLAG_LAST) != 0 || pkt.index == pkt.total - 1) target.sawLast = true
                if (pkt.index > target.maxIndex) target.maxIndex = pkt.index
                target.markGot(pkt.index)
                target.missingCount -= 1
                if (pkt.index == target.firstMissing) target.advanceFirstMissing()
                target.lastAt = now
                if (target.fecGroups?.isNotEmpty() == true) {
                    tryRecoverFec(target, now)
                }
            }

            drainReady(out)
            prune(now, needKeyframe, out)
        }

        private fun tryRecoverFec(target: Frame, now: Long) {
            val groups = target.fecGroups ?: return
            var i = groups.size - 1
            while (i >= 0) {
                val g = groups[i]
                val end = minOf(target.total, g.start + g.count)
                val span = end - g.start
                var missCount = 0
                var missIdx = -1
                // 快路径：组内全部片落在同一 64 位字（8 片标准 FEC 组 100% 命中），
                // 3 条位运算指令直接求出缺片数与唯一缺片索引。
                val w0 = g.start ushr 6
                val b0 = g.start and 63
                if (span in 1..64 && b0 + span <= 64) {
                    val mask = if (span == 64) -1L else ((1L shl span) - 1L)
                    val missMask = (target.gotBits[w0] ushr b0).inv() and mask
                    if (missMask == 0L) {
                        missCount = 0
                    } else if ((missMask and (missMask - 1L)) == 0L) {
                        missCount = 1
                        missIdx = g.start + java.lang.Long.numberOfTrailingZeros(missMask)
                    } else {
                        missCount = 2
                    }
                } else {
                    for (k in g.start until end) {
                        if (!target.isGot(k)) {
                            missCount++
                            missIdx = k
                            if (missCount > 1) break
                        }
                    }
                }
                if (missCount == 0) {
                    groups.removeAt(i)
                } else if (missCount == 1) {
                    var missLen = g.xorLen
                    for (k in g.start until end) {
                        if (k != missIdx) missLen = missLen xor target.chunkLens[k]
                    }
                    if (missLen in 1..MAX_CHUNK) {
                        val need = target.total * MAX_CHUNK
                        var tbuf = target.buf
                        if (tbuf == null || tbuf.size < need) {
                            tbuf = acquireBuf(need)
                            target.buf = tbuf
                        }
                        val dstBase = missIdx * MAX_CHUNK
                        val limit = minOf(missLen, g.parity.size)
                        // 缓存顺序扫描 + 64 位字宽异或（8 字节/轮，省掉 87% 循环与越界检查）。
                        System.arraycopy(g.parity, 0, tbuf, dstBase, limit)
                        for (k in g.start until end) {
                            if (k == missIdx) continue
                            val srcBase = k * MAX_CHUNK
                            val chunkLim = minOf(limit, target.chunkLens[k])
                            xorBytesInPlace(tbuf, dstBase, srcBase, chunkLim)
                        }
                        target.chunkLens[missIdx] = limit
                        if (missIdx == target.total - 1) {
                            target.lastChunkLen = limit
                            target.sawLast = true
                        }
                        if (missIdx > target.maxIndex) target.maxIndex = missIdx
                        target.markGot(missIdx)
                        target.missingCount -= 1
                        if (missIdx == target.firstMissing) target.advanceFirstMissing()
                        target.lastAt = now
                        fecRecovered++
                    }
                    groups.removeAt(i)
                }
                i--
            }
        }

        private fun drainReady(out: MutableList<Assembled>) {
            // frames 按帧号升序维护，只需 O(1) 检查队头。
            while (frames.isNotEmpty()) {
                val head = frames[0]
                if (head.frame != expectFrame || head.missingCount != 0) break
                frames.removeAt(0)
                val buf = head.buf
                val frameNo = head.frame
                val frameLen = if (buf != null) frameLength(head) else 0
                recycleFrameObj(head)
                if (buf == null) { expectFrame = frameNo + 1; continue }
                out.add(Assembled(frameNo, buf, frameLen))
                deliveredFrames++
                expectFrame = frameNo + 1
            }
        }

        /**
         * 该发的 NACK（没有缺片时返回空列表）。
         *
         * 只对最老的未完成帧报缺。报多了等于放大上行流量，而且后面的帧
         * 大多是自己丢的，先补老帧才有意义 —— 老帧挡着 expectFrame，
         * 不补它整条流水都停在那儿。
         */
        fun pendingNacks(
            now: Long = System.currentTimeMillis(),
            needKeyframe: BooleanArray? = null,
            unblockedOut: MutableList<Assembled>? = null,
        ): List<ByteArray> {
            if (frames.isEmpty()) return emptyList()
            prune(now, needKeyframe, unblockedOut)

            if (frames.isEmpty()) return emptyList()
            // 流水线多帧并行 NACK：不仅追 expectFrame，若紧随其后的下一帧也已确认缺片，
            // 同轮一并发出 NACK，避免修完第一帧后第二帧还得空等一整个 RTT。
            val out = ArrayList<ByteArray>(2)
            val limit = minOf(2, frames.size)
            for (idx in 0 until limit) {
                val target = frames[idx]
                if (idx == 0 && target.frame != expectFrame) break
                if (target.missingCount == 0) continue
                val earlyTrigger =
                    target.sawLast || frames.size > idx + 1 || (target.maxIndex - target.firstMissing) >= 3
                if (!earlyTrigger && now - target.firstAt < NACK_GRACE_MS) continue
                if (now - target.lastNackAt < nackRetryMs) continue
                target.lastNackAt = now
                out.add(
                    codec.sealNackBits(
                        nextCtlSeq++,
                        target.base,
                        target.frame,
                        target.missingCount,
                        target.gotBits,
                        target.total,
                    )
                )
            }
            return out
        }

        // ── 内部 ─────────────────────────────────────────────────────────
        /** 按升序插进 frames；99% 情况下新帧大于队尾，直接尾插 O(1)。 */
        private fun insertFrameSorted(f: Frame) {
            var pos = frames.size
            while (pos > 0 && frames[pos - 1].frame - f.frame > 0) pos--
            frames.add(pos, f)
        }

        /** 逆序扫描（大概率命中队尾当前正在收片的帧，O(1)）。 */
        private fun findFrame(frame: Int): Frame? {
            for (i in frames.indices.reversed()) {
                val f = frames[i]
                if (f.frame == frame) return f
                if (f.frame - frame < 0) break
            }
            return null
        }

        /** 整帧长度 = (total-1)*MAX_CHUNK + 末片长度。 */
        private fun frameLength(f: Frame): Int {
            return if (f.lastChunkLen > 0) {
                (f.total - 1) * MAX_CHUNK + f.lastChunkLen
            } else {
                f.total * MAX_CHUNK
            }
        }

        private fun prune(
            now: Long,
            needKeyframe: BooleanArray?,
            out: MutableList<Assembled>? = null,
        ) {
            // frames 已按帧号升序排列，先移除队头过期小帧与队尾越界帧。
            while (frames.isNotEmpty() && frames[0].frame - expectFrame < 0) {
                val dead = frames.removeAt(0)
                releaseBuf(dead.buf)
                recycleFrameObj(dead)
            }
            while (frames.isNotEmpty() && frames[frames.size - 1].frame - expectFrame > MAX_REORDER_FRAMES) {
                val dead = frames.removeAt(frames.size - 1)
                releaseBuf(dead.buf)
                recycleFrameObj(dead)
            }

            // 按帧序从队头推进 expectFrame，避免倒序删掉后面的完整帧导致死锁。
            // 无线/跨设备共享常见 150~250ms 抖动尖峰，3×SRTT+120ms 容忍乱序/迟到小帧，
            // 避免误判整帧丢失并引发连续关键帧风暴。
            val gapDeadlineMs = (srttMs.coerceAtLeast(15L) * 3L + 120L).coerceIn(140L, frameDeadlineMs)
            while (frames.isNotEmpty()) {
                if (out != null) drainReady(out)
                if (frames.isEmpty()) break

                val earliest = frames[0]
                val delta = earliest.frame - expectFrame
                if (delta < 0) {
                    val dead = frames.removeAt(0)
                    releaseBuf(dead.buf)
                    recycleFrameObj(dead)
                    continue
                }
                if (delta == 0) {
                    if (earliest.missingCount == 0) {
                        // out 为 null 时留给下一次 feed 的 drainReady 交付。
                        break
                    }
                    if (now - earliest.firstAt > frameDeadlineMs) {
                        val dead = frames.removeAt(0)
                        releaseBuf(dead.buf)
                        recycleFrameObj(dead)
                        expectFrame++
                        droppedFrames++
                        needKeyframe?.set(0, true)
                        continue
                    }
                    break
                }
                // delta > 0：expectFrame 一片都没收到（例如 1 片小 P 帧整帧丢失）。
                if (now - earliest.firstAt > gapDeadlineMs) {
                    droppedFrames += delta.toLong()
                    expectFrame = earliest.frame
                    needKeyframe?.set(0, true)
                    continue
                }
                break
            }

            while (frames.size > MAX_ASSEMBLING) {
                val victim = frames.removeAt(0)
                releaseBuf(victim.buf)
                val vFrame = victim.frame
                recycleFrameObj(victim)
                if (vFrame - expectFrame >= 0) {
                    droppedFrames += (vFrame - expectFrame + 1).toLong()
                    expectFrame = vFrame + 1
                    needKeyframe?.set(0, true)
                }
            }
        }
    }

    /**
     * 发送端：切片、维持重传缓冲、响应 NACK。
     *
     * Android 现在只用 [Receiver]（视频是下行）；发送端留给将来"手机上行
     * 分享屏幕"之类的场景，与另外两端共用一份实现，免得协议漂移。
     */
    class Sender(macKey: ByteArray) {

        private val codec = Codec(macKey)
        private var nextSeq = 1      // 0 留给控制包
        private var nextFrame = 1

        private class Slot {
            var bytes: ByteArray? = null
            var frame = 0
            var index = 0
        }

        private val ring = arrayOfNulls<Slot>(SEND_RING)

        /**
         * 把一帧切成数据报。整帧太大（> 65535 片）时返回空列表，调用方
         * 应当请求关键帧而不是硬发。
         */
        fun fragment(payload: ByteArray, frame: Int): List<ByteArray> {
            val total = (payload.size + MAX_CHUNK - 1) / MAX_CHUNK
            if (total <= 0 || total > 65535) return emptyList()

            val base = nextSeq
            val out = ArrayList<ByteArray>(total)
            for (i in 0 until total) {
                val off = i * MAX_CHUNK
                val n = minOf(MAX_CHUNK, payload.size - off)
                val flags = if (i == total - 1) FLAG_LAST else 0
                val seq = nextSeq++
                val dg = codec.seal(T_DATA, flags, seq, base, frame, i, total, payload, off, n)
                @Suppress("SENSELESS_COMPARISON")
                val slot = ring[seq and (SEND_RING - 1)] ?: Slot().also { ring[seq and (SEND_RING - 1)] = it }
                slot.bytes = dg
                slot.frame = frame
                slot.index = i
                out.add(dg)
            }
            nextFrame = frame + 1
            return out
        }

        /** 分片并按组生成 XOR FEC 校验包（仅作协议一致测试/上行扩展用）。 */
        fun fragmentWithFec(payload: ByteArray, frame: Int, groupChunks: Int = 8): List<ByteArray> {
            val data = fragment(payload, frame)
            val total = data.size
            if (total < 2) return data
            val out = ArrayList<ByteArray>(data.size + (total + groupChunks - 1) / groupChunks)
            out.addAll(data)
            val stride = groupChunks.coerceAtLeast(2)
            val base = nextSeq - total
            var gStart = 0
            while (gStart < total) {
                val gCount = minOf(stride, total - gStart)
                if (gCount >= 2) {
                    val parity = ByteArray(MAX_CHUNK)
                    var xorLen = 0
                    for (k in 0 until gCount) {
                        val off = (gStart + k) * MAX_CHUNK
                        val n = minOf(MAX_CHUNK, payload.size - off)
                        xorLen = xorLen xor n
                        for (b in 0 until n) {
                            parity[b] = (parity[b].toInt() xor (payload[off + b].toInt() and 0xFF)).toByte()
                        }
                    }
                    out.add(
                        codec.seal(
                            T_FEC,
                            gCount,
                            base + gStart,
                            base,
                            frame,
                            gStart,
                            total,
                            parity,
                            0,
                            MAX_CHUNK,
                            xorLen,
                        )
                    )
                }
                gStart += stride
            }
            return out
        }

        /** 收到 NACK：按 (frame, index) 从重传缓冲取出对应的片重发。 */
        fun onNack(datagram: ByteArray, len: Int): List<ByteArray> {
            val pkt = codec.open(datagram, len) ?: return emptyList()
            if (pkt.type != T_NACK) return emptyList()
            val body = pkt.payload.copyOfRange(pkt.payloadOff, pkt.payloadOff + pkt.payloadLen)
            if (body.size < 6) return emptyList()

            val wantFrame = get32(body, 0)
            val count = get16(body, 4)
            if (body.size < 6 + 2 * count) return emptyList()

            val out = ArrayList<ByteArray>(count)
            for (i in 0 until count) {
                val idx = get16(body, 6 + 2 * i)
                // 该帧的首片 seq 已知（base），index 顺推即可定位缓冲槽（位掩码替代取模且防负数溢出）
                val s = pkt.base + idx
                val slot = ring[s and (SEND_RING - 1)] ?: continue
                if (slot.frame != wantFrame || slot.index != idx) continue
                // 已出缓冲（槽被新片覆盖），只能等接收端超时
                slot.bytes?.let { out.add(it) }
            }
            return out
        }

        /** 单播控制包（Ping / Pong / Bye）。 */
        fun control(type: Int, body: ByteArray = ByteArray(0)): ByteArray =
            codec.seal(type, 0, 0, 0, 0, 0, 0, body)

        fun nextFrameSeq(): Int = nextFrame
    }

    /** 定长比较，给需要自己比对 MAC 的调用方用（时序安全）。 */
    fun constantTimeEquals(a: ByteArray, b: ByteArray, len: Int): Boolean =
        MessageDigest.isEqual(a.copyOf(len), b.copyOf(len))
}
