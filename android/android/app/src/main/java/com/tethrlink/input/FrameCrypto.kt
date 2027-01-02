package com.tethrlink.input

import java.security.MessageDigest
import java.security.SecureRandom
import javax.crypto.Cipher
import javax.crypto.Mac
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.IvParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * 帧加解密与验签（AES-128-GCM / AES-256-CTR + HMAC-SHA256），
 * 与服务端 `server-cpp/src/core/frame_auth.cc` / `win32_crypto.cc` 逐字节对应。
 *
 * 帧格式：
 *   len(u32 BE) | iv(12) | tag(16) | ciphertext
 *
 * 密钥不再由固定 PSK 直接派生，而是每次握手用双方随机数协商：
 *   master  = HMAC-SHA256(PSK, client_nonce ‖ server_nonce)
 *   enc_key = HKDF-SHA256(master, "enc", 32)
 *   mac_key = HKDF-SHA256(master, "mac", 32)
 * 这样抓包录下的旧帧既解不开（密钥不同），也放不进来（IV 单调校验）。
 */
class FrameCrypto(
    psk: String,
    clientNonce: ByteArray,
    serverNonce: ByteArray,
    /**
     * 本连接是否用 AES-128-GCM（AEAD，一次遍历）替代 AES-CTR+HMAC-SHA256。
     * 由主握手应答的魔数决定（TLOG/TLOG2 = GCM，TLOK/TLOK2 = 旧算法）；
     * 音频/剪贴板是独立握手，不传此参，继续走 CTR+HMAC。
     */
    val useGcm: Boolean = false,
) {

    companion object {
        const val IV_LEN = 12
        const val TAG_LEN = 16
        const val HEADER_LEN = 4 + IV_LEN + TAG_LEN
        private const val SALT = "tethrlink-hkdf-salt"

        /** 当前连接的实例。握手完成后设置；为空说明还没配对/没握手。 */
        @Volatile
        var current: FrameCrypto? = null
    }

    private val encKey: SecretKeySpec
    private val macKey: SecretKeySpec

    /**
     * 热路径复用（原先每帧 new SecureRandom / Cipher / Mac 各一个）：
     * 输入通道 60~200 帧/秒、视频 60 帧/秒，每帧三次 JNI+对象构造是纯浪费。
     * JCE 的 Cipher/Mac 都不是线程安全的，所以各自用 ThreadLocal 隔离；
     * 一条连接内只有一条线程在用（输入写线程 / 视频读线程）。
     *
     * 注意 Cipher 每次仍要重新 init —— 换 IV 必须重新 init，这是 CTR 的要求；
     * 复用省掉的是 getInstance 的工厂查找与对象分配。
     */
    private val cipherTl: ThreadLocal<Cipher> = ThreadLocal.withInitial {
        Cipher.getInstance(if (useGcm) "AES/GCM/NoPadding" else "AES/CTR/NoPadding")
    }
    private val macTl: ThreadLocal<Mac> = ThreadLocal.withInitial { Mac.getInstance("HmacSHA256") }
    /** GCM 用 AES-128：取 enc 密钥前 16 字节（与服务端 EVP_aes_128_gcm 一致）。 */
    private lateinit var gcmKey: SecretKeySpec
    /** 每会话一次性随机 4 字节盐（配合严格单调 64 位 inputIv/v5Iv，避免每输入包加锁调 SecureRandom）。 */
    private val sessionSalt = ByteArray(4).also { SecureRandom().nextBytes(it) }
    private val iv12Tl: ThreadLocal<ByteArray> = ThreadLocal.withInitial { ByteArray(IV_LEN) }
    private val iv16Tl: ThreadLocal<ByteArray> = ThreadLocal.withInitial { ByteArray(16) }
    private val aad1Tl: ThreadLocal<ByteArray> = ThreadLocal.withInitial { ByteArray(1) }
    private val gcmScratchTl: ThreadLocal<ByteArray> = ThreadLocal.withInitial { ByteArray(64 * 1024) }

    /**
     * 会话 HMAC 密钥原始字节，供 RUDP 层认证（上游帧已完成 AES-GCM/CTR 加密，RUDP 不重复加密）。
     */
    val rawMacKey: ByteArray
    private var debugLeft = 3
    private var haveIv = false
    private var lastIvHi: Long = 0
    private var lastIvLo: Long = 0

    init {
        require(clientNonce.size == 16 && serverNonce.size == 16) { "nonce 必须是 16 字节" }
        // PSK 只打哈希前缀，避免密钥明文进日志；两端一比就知道是不是同一串
        val pskHash = java.security.MessageDigest.getInstance("SHA-256")
            .digest(psk.toByteArray())
        android.util.Log.i("TethrLink", "PSK sha256=" +
            pskHash.take(8).joinToString("") { "%02x".format(it) } + " len=" + psk.length)

        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(psk.toByteArray(), "HmacSHA256"))
        val master = mac.doFinal(clientNonce + serverNonce)

        // 显式算 prk 并打印中间值：两端结果不一致时，必须能区分
        // 是 master 算错了，还是 hkdf 算错了。
        val prkMac0 = Mac.getInstance("HmacSHA256")
        prkMac0.init(SecretKeySpec(SALT.toByteArray(), "HmacSHA256"))
        val prk = prkMac0.doFinal(master)
        android.util.Log.i("TethrLink",
            "KDF master=" + master.take(4).joinToString("") { "%02x".format(it) } +
            " prk=" + prk.take(4).joinToString("") { "%02x".format(it) })

        val enc = hkdf(prk, "enc".toByteArray(), 32)
        val macK = hkdf(prk, "mac".toByteArray(), 32)
        rawMacKey = macK.copyOf()
        encKey = SecretKeySpec(enc, "AES")
        macKey = SecretKeySpec(macK, "HmacSHA256")
        gcmKey = SecretKeySpec(enc, 0, 16, "AES")
        // 两端对照用：派生结果不一致时，必须能一眼看出是哪一步不同
        android.util.Log.i("TethrLink",
            "会话密钥 enc=" + enc.take(4).joinToString("") { "%02x".format(it) } +
            " mac=" + macK.take(4).joinToString("") { "%02x".format(it) } +
            " nonce=" + clientNonce.joinToString("") { "%02x".format(it) } +
            "/" + serverNonce.joinToString("") { "%02x".format(it) })
    }

    private fun hkdf(prk: ByteArray, info: ByteArray, length: Int): ByteArray {
        val out = ByteArray(length)
        var t = ByteArray(0)
        var pos = 0
        var counter = 1
        while (pos < length) {
            val m = Mac.getInstance("HmacSHA256")
            m.init(SecretKeySpec(prk, "HmacSHA256"))
            m.update(t)
            m.update(info)
            m.update(counter.toByte())
            t = m.doFinal()
            val n = minOf(t.size, length - pos)
            System.arraycopy(t, 0, out, pos, n)
            pos += n
            counter++
        }
        return out
    }

    /** 输入消息的 IV（独立空间，不与视频帧共用） */
    private var inputIv: Long = 0

    /**
     * 加密一条输入消息：type | len | iv(12) | tag(16) | ct。
     *
     * 标签覆盖 iv ‖ type ‖ ct —— 把 type 也纳入认证，否则攻击者能把
     * "指针移动"改成"电源关机"。输入通道原先全明文，同网段可直接抓键。
     */
    fun seal(type: Int, payload: ByteArray): ByteArray {
        inputIv += 1
        val iv = iv12Tl.get()!!
        val seq = inputIv
        iv[0] = ((seq ushr 56) and 0xFFL).toByte()
        iv[1] = ((seq ushr 48) and 0xFFL).toByte()
        iv[2] = ((seq ushr 40) and 0xFFL).toByte()
        iv[3] = ((seq ushr 32) and 0xFFL).toByte()
        iv[4] = ((seq ushr 24) and 0xFFL).toByte()
        iv[5] = ((seq ushr 16) and 0xFFL).toByte()
        iv[6] = ((seq ushr 8) and 0xFFL).toByte()
        iv[7] = (seq and 0xFFL).toByte()
        System.arraycopy(sessionSalt, 0, iv, 8, 4)

        if (useGcm) {
            // AES-128-GCM：type 作为 AAD 参与认证（对应服务端 open_typed_frame 的 AAD）
            val cipher = cipherTl.get()!!
            cipher.init(Cipher.ENCRYPT_MODE, gcmKey, GCMParameterSpec(128, iv))
            val aad = aad1Tl.get()!!
            aad[0] = type.toByte()
            cipher.updateAAD(aad)
            val ctAndTag = cipher.doFinal(payload)          // 密文 ‖ tag(16)
            val ctLen = ctAndTag.size - TAG_LEN
            val bodyLen = IV_LEN + TAG_LEN + ctLen
            val out = ByteArray(2 + bodyLen)
            out[0] = type.toByte()
            out[1] = bodyLen.toByte()
            System.arraycopy(iv, 0, out, 2, IV_LEN)
            System.arraycopy(ctAndTag, ctLen, out, 2 + IV_LEN, TAG_LEN)
            System.arraycopy(ctAndTag, 0, out, 2 + IV_LEN + TAG_LEN, ctLen)
            return out
        }
        val cipher = cipherTl.get()!!
        val iv16 = iv16Tl.get()!!
        System.arraycopy(iv, 0, iv16, 0, IV_LEN)
        cipher.init(Cipher.ENCRYPT_MODE, encKey, IvParameterSpec(iv16))
        val ct = cipher.doFinal(payload)

        val mac = macTl.get()!!
        mac.init(macKey)
        mac.update(iv)
        mac.update(type.toByte())
        mac.update(ct)
        val fullTag = mac.doFinal()

        // 一次分配拼完 type|len|iv|tag|ct，省掉额外 copyOf(TAG_LEN) 与三次拼接
        val bodyLen = IV_LEN + TAG_LEN + ct.size
        val out = ByteArray(2 + bodyLen)
        out[0] = type.toByte()
        out[1] = bodyLen.toByte()
        System.arraycopy(iv, 0, out, 2, IV_LEN)
        System.arraycopy(fullTag, 0, out, 2 + IV_LEN, TAG_LEN)
        System.arraycopy(ct, 0, out, 2 + IV_LEN + TAG_LEN, ct.size)
        return out
    }

    /**
     * v5 通道（剪贴板）自己的 IV 空间。
     *
     * 与输入消息分开：两条连接各自有一个 FrameVerifier 做单调校验，
     * 共用一个计数器不会出错，但会让"剪贴板用掉了多少帧"混进输入通道的
     * 序号里，排查时数字对不上。
     */
    private var v5Iv: Long = 0

    /**
     * v5 帧体：`iv(12) | tag(16) | ct`，调用方自己在前 4 字节写长度。
     *
     * 与 [seal] 的区别是**没有 type 字节** —— 剪贴板这类通道靠握手时的
     * magic 区分，不像输入通道那样一条连接里混多种消息。
     */
    fun sealV5(payload: ByteArray): ByteArray {
        v5Iv += 1
        val iv = iv12Tl.get()!!
        val seq = v5Iv
        iv[0] = ((seq ushr 56) and 0xFFL).toByte()
        iv[1] = ((seq ushr 48) and 0xFFL).toByte()
        iv[2] = ((seq ushr 40) and 0xFFL).toByte()
        iv[3] = ((seq ushr 32) and 0xFFL).toByte()
        iv[4] = ((seq ushr 24) and 0xFFL).toByte()
        iv[5] = ((seq ushr 16) and 0xFFL).toByte()
        iv[6] = ((seq ushr 8) and 0xFFL).toByte()
        iv[7] = (seq and 0xFFL).toByte()
        System.arraycopy(sessionSalt, 0, iv, 8, 4)

        val cipher = cipherTl.get()!!
        val iv16 = iv16Tl.get()!!
        System.arraycopy(iv, 0, iv16, 0, IV_LEN)
        cipher.init(Cipher.ENCRYPT_MODE, encKey, IvParameterSpec(iv16))
        val ct = cipher.doFinal(payload)

        // 标签覆盖 iv ‖ ct，与服务端 open_frame_body 一致。
        val mac = macTl.get()!!
        mac.init(macKey)
        mac.update(iv)
        mac.update(ct)
        val fullTag = mac.doFinal()
        val out = ByteArray(IV_LEN + TAG_LEN + ct.size)
        System.arraycopy(iv, 0, out, 0, IV_LEN)
        System.arraycopy(fullTag, 0, out, IV_LEN, TAG_LEN)
        System.arraycopy(ct, 0, out, IV_LEN + TAG_LEN, ct.size)
        return out
    }

    /**
     * 验签 → 校验 IV 新鲜度 → 解密。失败返回 null。
     *
     * 失败时调用方应当**丢帧**而不是断开：无线链路偶发异常不该判整条连接死刑，
     * 连续多帧失败才说明密钥不一致。
     */
    /**
     * 原地解密到调用方缓冲（不分配）。
     *
     * 音频每 20ms 一块、视频 60~120 帧/秒，旧路径 open() 每帧都 new ByteArray；
     * 这里直接写进调用方复用的 out 里，返回明文长度；失败返回 -1。
     * 同时支持 CTR+HMAC 与 AES-128-GCM（后者复用线程局部暂存拼接 ct‖tag，
     * 避免每帧分配两块整帧数组）。
     */
    fun openInto(buf: ByteArray, len: Int, out: ByteArray): Int {
        if (len <= IV_LEN + TAG_LEN) return -1
        val ctLen = len - IV_LEN - TAG_LEN
        val ctOff = IV_LEN + TAG_LEN
        if (ctLen > out.size) return -1

        if (useGcm) {
            var ivHi = 0L
            for (i in 0 until 8) ivHi = (ivHi shl 8) or (buf[i].toLong() and 0xFF)
            var ivLo = 0L
            for (i in 8 until 12) ivLo = (ivLo shl 8) or (buf[i].toLong() and 0xFF)
            if (haveIv) {
                val newer = ivHi > lastIvHi || (ivHi == lastIvHi && ivLo > lastIvLo)
                if (!newer) return -1
            }
            return try {
                val cipher = cipherTl.get()!!
                cipher.init(Cipher.DECRYPT_MODE, gcmKey, GCMParameterSpec(128, buf, 0, IV_LEN))
                val need = ctLen + TAG_LEN
                val written = if (buf.size >= ctOff + need) {
                    // 零拷贝快路径：Rudp.Receiver 缓冲池已预留 16B 尾部余量，只需把 16 字节 tag
                    // 拷到密文尾部即组成 [ct || tag]，免去整帧 20~250KB 的 scratch 拷贝！
                    System.arraycopy(buf, IV_LEN, buf, ctOff + ctLen, TAG_LEN)
                    cipher.doFinal(buf, ctOff, need, out, 0)
                } else {
                    var scratch = gcmScratchTl.get()!!
                    if (scratch.size < need) {
                        scratch = ByteArray(maxOf(need, scratch.size * 2))
                        gcmScratchTl.set(scratch)
                    }
                    System.arraycopy(buf, ctOff, scratch, 0, ctLen)
                    System.arraycopy(buf, IV_LEN, scratch, ctLen, TAG_LEN)
                    cipher.doFinal(scratch, 0, need, out, 0)
                }
                haveIv = true
                lastIvHi = ivHi
                lastIvLo = ivLo
                written
            } catch (_: Exception) {
                -1
            }
        }

        val mac = macTl.get()
        mac.init(macKey)
        mac.update(buf, 0, IV_LEN)
        mac.update(buf, ctOff, ctLen)
        val actual = mac.doFinal()
        for (i in 0 until TAG_LEN) {
            if (actual[i] != buf[IV_LEN + i]) return -1
        }
        // 重放防护：与 open() 同一套 IV 单调校验
        var ivHi = 0L
        for (i in 0 until 8) ivHi = (ivHi shl 8) or (buf[i].toLong() and 0xFF)
        var ivLo = 0L
        for (i in 8 until 12) ivLo = (ivLo shl 8) or (buf[i].toLong() and 0xFF)
        if (haveIv) {
            val newer = ivHi > lastIvHi || (ivHi == lastIvHi && ivLo > lastIvLo)
            if (!newer) return -1
        } else {
            haveIv = true
        }
        lastIvHi = ivHi
        lastIvLo = ivLo
        return try {
            val iv16 = iv16Tl.get()
            System.arraycopy(buf, 0, iv16, 0, IV_LEN)
            val cipher = cipherTl.get()
            cipher.init(Cipher.DECRYPT_MODE, encKey, IvParameterSpec(iv16))
            cipher.doFinal(buf, ctOff, ctLen, out, 0)
        } catch (_: Exception) {
            -1
        }
    }

    fun open(buf: ByteArray, len: Int): ByteArray? {
        if (len <= IV_LEN + TAG_LEN) return null
        val ctLen = len - IV_LEN - TAG_LEN
        val ctOff = IV_LEN + TAG_LEN

        if (useGcm) {
            // GCM：先验 IV 新鲜度（防重放），再做 AEAD 解密（tag 校验在 doFinal 内）。
            // 服务端发来的视频帧没有 AAD。
            var ivHi = 0L
            for (i in 0 until 8) ivHi = (ivHi shl 8) or (buf[i].toLong() and 0xFF)
            var ivLo = 0L
            for (i in 8 until 12) ivLo = (ivLo shl 8) or (buf[i].toLong() and 0xFF)
            if (haveIv) {
                val newer = ivHi > lastIvHi || (ivHi == lastIvHi && ivLo > lastIvLo)
                if (!newer) return null
            } else {
                haveIv = true
            }
            lastIvHi = ivHi
            lastIvLo = ivLo
            return try {
                val ctPlusTag = ByteArray(ctLen + TAG_LEN)
                System.arraycopy(buf, ctOff, ctPlusTag, 0, ctLen)
                System.arraycopy(buf, IV_LEN, ctPlusTag, ctLen, TAG_LEN)
                val cipher = cipherTl.get()
                cipher.init(Cipher.DECRYPT_MODE, gcmKey, GCMParameterSpec(128, buf, 0, IV_LEN))
                cipher.doFinal(ctPlusTag)
            } catch (_: Exception) {
                null
            }
        }

        val mac = macTl.get()
        mac.init(macKey)
        mac.update(buf, 0, IV_LEN)
        mac.update(buf, ctOff, ctLen)
        val actual = mac.doFinal()

        // 只比较前 TAG_LEN 字节：用定长数组避免每次 copyOfRange 的两次分配
        var tagOk = true
        for (i in 0 until TAG_LEN) {
            if (actual[i] != buf[IV_LEN + i]) { tagOk = false; break }
        }
        if (!tagOk) {
            val received = buf.copyOfRange(IV_LEN, ctOff)
            if (debugLeft > 0) {
                debugLeft--
                android.util.Log.i("TethrLink", "tag不符 iv=" +
                    (0 until IV_LEN).joinToString("") { "%02x".format(buf[it]) } +
                    " 收到=" + received.take(4).joinToString("") { "%02x".format(it) } +
                    " 计算=" + actual.take(4).joinToString("") { "%02x".format(it) } +
                    " len=$len")
            }
            return null
        }

        // 重放防护：比较完整的 12 字节 IV。
        // 服务端的 IV 是"随机 8 字节 << 32 再递增"，前 8 字节在 2^32 帧内
        // 都不变 —— 只比高 8 字节会把从第 2 帧起的所有帧判成重放（踩过）。
        var ivHi = 0L
        for (i in 0 until 8) ivHi = (ivHi shl 8) or (buf[i].toLong() and 0xFF)
        var ivLo = 0L
        for (i in 8 until 12) ivLo = (ivLo shl 8) or (buf[i].toLong() and 0xFF)
        // ivHi 是随机 8 字节，作为 Long 可能是**负数**：
        // 用 -1 当年初值会让第一帧就被判成"不新"，随后全部丢弃。
        // 首帧单独放行，之后按 (hi, lo) 字典序严格递增。
        if (haveIv) {
            val newer = ivHi > lastIvHi || (ivHi == lastIvHi && ivLo > lastIvLo)
            if (!newer) return null
        } else {
            haveIv = true
        }
        lastIvHi = ivHi
        lastIvLo = ivLo

        return try {
            val iv16 = iv16Tl.get()
            System.arraycopy(buf, 0, iv16, 0, IV_LEN)
            val cipher = cipherTl.get()
            cipher.init(Cipher.DECRYPT_MODE, encKey, IvParameterSpec(iv16))
            cipher.doFinal(buf, ctOff, ctLen)
        } catch (_: Exception) {
            null
        }
    }
}
