package com.tethrlink.net

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Handler
import android.os.Looper
import com.tethrlink.input.FrameCrypto
import java.io.DataInputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch

/**
 * 剪贴板通道：与电脑双向同步纯文本。
 *
 * 单开一条 TCP（主端口 +2），握手与帧格式和视频同构，区别是消息体没有
 * type 字节 —— 通道由握手时的 `TLCB1` 魔数区分。
 *
 * 只在投屏期间运行。Android 10 起后台应用读不到剪贴板，
 * `OnPrimaryClipChanged` 在前台才回调；投屏时 SurfaceView 是全屏前台，
 * 所以这个前提下能正常监听。
 */
class ClipboardSync(
    private val context: Context,
    private val host: String,
    private val port: Int,
    private val psk: String,
    private val log: (String) -> Unit,
) {

    companion object {
        private const val TAG = "TethrLink"
        private const val MAGIC = "TLCB1"
        private const val NONCE_LEN = 16

        /** 服务端也按这个上限截断，超过不同步 —— 一段几百 MB 的日志不该堵住通道。 */
        private const val MAX_TEXT = 1024 * 1024
        private const val CONNECT_TIMEOUT_MS = 5000
    }

    private val running = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())

    private var scope: CoroutineScope? = null
    private var sendChannel: Channel<String>? = null
    private var socket: Socket? = null
    private var crypto: FrameCrypto? = null

    private val cm: ClipboardManager by lazy {
        context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    }

    /**
     * 刚由远端写进本地剪贴板的内容。监听器下次回调时要跳过它，
     * 否则刚收到的文本会被原样发回去，形成来回反弹。
     */
    @Volatile private var suppress: String? = null

    /** 已经发出去的最后一份，用来抑制本地重复回调（很多机型复制同一内容会连发两次）。 */
    @Volatile private var lastSent: String? = null

    /** 握手完成前攒下的调试文本，见 [sendTest]。 */
    @Volatile private var pendingTest: String? = null

    private val clipListener = ClipboardManager.OnPrimaryClipChangedListener {
        if (!running.get()) return@OnPrimaryClipChangedListener
        val text = readLocal() ?: return@OnPrimaryClipChangedListener
        if (text == suppress) {
            suppress = null
            return@OnPrimaryClipChangedListener
        }
        if (text == lastSent) return@OnPrimaryClipChangedListener
        lastSent = text
        queueSend(text)
    }

    fun start() {
        if (!running.compareAndSet(false, true)) return
        val s = CoroutineScope(
            SupervisorJob() + Dispatchers.IO + CoroutineExceptionHandler { _, e ->
                android.util.Log.w(TAG, "剪贴板协程异常：" + (e.message ?: e.javaClass.simpleName))
            }
        )
        scope = s
        val ch = Channel<String>(Channel.UNLIMITED)
        sendChannel = ch
        // 单个发送协程按 FIFO 消费 Channel，替代原来的单线程 Executor；
        // 读循环也放进同一个结构化作用域，stop() 一次 cancel 全部收尾。
        s.launch { for (text in ch) sendNow(text) }
        s.launch { connectAndRead() }
        mainHandler.post { cm.addPrimaryClipChangedListener(clipListener) }
    }

    fun stop() {
        if (!running.compareAndSet(true, false)) return
        mainHandler.post {
            runCatching { cm.removePrimaryClipChangedListener(clipListener) }
        }
        runCatching { socket?.close() }
        sendChannel?.close()
        sendChannel = null
        scope?.cancel()
        scope = null
        socket = null
        crypto = null
        lastSent = null
        suppress = null
    }

    // ── 连接与接收 ──────────────────────────────────────────────────────────

    private fun connectAndRead() {
        val s = Socket()
        try {
            s.connect(InetSocketAddress(host, port), CONNECT_TIMEOUT_MS)
            s.tcpNoDelay = true
            socket = s

            val out = s.getOutputStream()
            val din = DataInputStream(s.getInputStream())

            val clientNonce = ByteArray(NONCE_LEN).also { SecureRandom().nextBytes(it) }
            out.write(MAGIC.toByteArray(Charsets.US_ASCII))
            out.write(clientNonce)
            out.flush()

            val serverNonce = ByteArray(NONCE_LEN)
            din.readFully(serverNonce)

            val c = FrameCrypto(psk, clientNonce, serverNonce)
            crypto = c
            android.util.Log.i(TAG, "剪贴板通道已连接 $host:$port")
            log("剪贴板已同步")
            pendingTest?.let { t ->
                pendingTest = null
                queueSend(t)
            }

            while (running.get()) {
                val len = din.readInt()
                // 与服务端 kMinFrameLen / kMaxFrameLen 对齐：越界说明流错位了。
                if (len < FrameCrypto.IV_LEN + FrameCrypto.TAG_LEN || len > MAX_TEXT + 64) {
                    android.util.Log.w(TAG, "剪贴板帧长度非法：$len")
                    break
                }
                val body = ByteArray(len)
                din.readFully(body)
                val plain = c.open(body, len) ?: continue
                val text = String(plain, Charsets.UTF_8)
                if (text.isNotEmpty() && text.length <= MAX_TEXT) {
                    applyRemote(text)
                }
            }
        } catch (e: Exception) {
            if (running.get()) {
                android.util.Log.w(TAG, "剪贴板通道中断：" + (e.message ?: e.javaClass.simpleName))
            }
        } finally {
            runCatching { s.close() }
            if (socket === s) socket = null
            // 读循环退出通常意味着整条会话也在收尾，这里不主动 stop()，
            // 由会话结束统一调用，避免两边互相 cancel。
        }
    }

    /** 把远端文本写进本地剪贴板，并标记为「别发回去」。 */
    private fun applyRemote(text: String) {
        suppress = text
        lastSent = text
        android.util.Log.i(TAG, "剪贴板 <- 电脑：" + text.take(40))
        mainHandler.post {
            try {
                cm.setPrimaryClip(ClipData.newPlainText("TethrLink", text))
            } catch (e: Exception) {
                android.util.Log.w(TAG, "写入剪贴板失败：" + e.message)
            }
        }
    }

    // ── 发送 ────────────────────────────────────────────────────────────────

    private fun queueSend(text: String) {
        sendChannel?.trySend(text)
    }

    /**
     * 调试用：绕过本地剪贴板直接发一段文本。
     *
     * adb 没有"设置剪贴板"的命令，验证上行（平板 → 电脑）只能由 App 自己造数据。
     * 握手是异步的：还没连上时先攒着，等密钥就绪再发。
     */
    fun sendTest(text: String) {
        android.util.Log.i(TAG, "剪贴板 -> 电脑（调试）：" + text.take(40))
        if (crypto != null) {
            queueSend(text)
        } else {
            pendingTest = text
        }
    }

    private fun sendNow(text: String) {
        val s = socket ?: return
        val c = crypto ?: return
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.isEmpty() || bytes.size > MAX_TEXT) return
        try {
            val body = c.sealV5(bytes)
            val out = s.getOutputStream()
            out.write(ByteBuffer.allocate(4).putInt(body.size).array())
            out.write(body)
            out.flush()
        } catch (e: Exception) {
            android.util.Log.w(TAG, "剪贴板发送失败：" + (e.message ?: e.javaClass.simpleName))
        }
    }

    /** 读本地剪贴板文本。非文本内容（图片、URI）返回 null。 */
    private fun readLocal(): String? {
        return try {
            val clip = cm.primaryClip ?: return null
            if (clip.itemCount == 0) return null
            clip.getItemAt(0).coerceToText(context)?.toString()?.takeIf { it.isNotEmpty() }
        } catch (_: Exception) {
            null
        }
    }
}
