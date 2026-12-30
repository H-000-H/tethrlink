package com.tethrlink.net

import android.os.SystemClock
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress

/**
 * 服务端带宽上报的接收端（UDP 8766）。
 *
 * 走独立 UDP 通道而不是塞进视频流：视频 socket 里每个字节都是「长度前缀 +
 * H.264 帧」，往里插任何统计包都会让客户端把统计当帧解码（帧长度失步正是
 * 之前 1.3 GB OOM 崩退的成因）。UDP 丢几个包毫无影响，语义正好匹配。
 *
 * 生命周期以 socket 自身为准，**不要**用外部「是否在推流」的布尔量做循环
 * 条件：那个标志位由界面流程置位，而本监听通常更早启动，实测会出现协程
 * 直接不进入循环、UDP 从未绑定的情况。
 */
/**
 * 看板需要的全部实时指标。
 *
 * 为什么是一个数据类而不是继续往回调里加参数：字段已经到八项，而且会继续
 * 加（对端/采集/输入各一组）。每加一项就改一次回调签名，调用方要跟着改一
 * 遍，还容易漏。默认值刻意设成"未知"（-1）而不是 0 —— **0 ms 的阻塞**和
 * **还没测到**在界面上是两件事，混在一起会让看板在最该显示问题的时候显示
 * 一片正常。
 */
data class LinkStats(
    /** 实测吞吐（Mbps）。 */
    val mbps: Double = -1.0,
    /** 服务端当前码率目标（kbps）。0 = 未知。 */
    val kbps: Int = 0,
    /** 服务端编码帧率。 */
    val fps: Int = -1,
    /** 服务端帧率上限（GUI 里选的）。 */
    val maxFps: Int = 0,
    /** mutter 这一秒真实交出的帧数。与 fps 相差大 = 瓶颈在采集不在网络。 */
    val srcFps: Int = -1,
    /** 这一秒内单次最长的发送阻塞（ms）。 */
    val peakBlockMs: Double = -1.0,
    /** 拥塞次数（EAGAIN）。>0 = 码率已顶到链路容量。 */
    val congCount: Int = -1,
    /** 关键帧门丢弃帧数。>0 且增长 = 两端参考帧错开，画面会花。 */
    val droppedFrames: Int = -1,
    /** 1 = 本地链路（USB/LAN，上限高），0 = 公网/VPN（封顶低）。 */
    val wideLink: Int = -1,
    /** 收到这一包的本地时刻，用于判断"数据是不是停了"。 */
    val receivedAtMs: Long = 0L
)

class StatsChannel(
    private val scope: CoroutineScope,
    private val onStats: suspend (LinkStats) -> Unit,
    /**
     * 服务端的帧率上限（GUI 里选的 FRAME RATE）。0 表示还没收到。
     * 客户端请求高于它时会被压到它，界面要据此提示用户。
     */
    private val onServerFpsCap: suspend (cap: Int) -> Unit = {},
) {
    companion object {
        const val PORT = 8766
        private const val TAG = "TethrLink"
        private const val RECV_TIMEOUT_MS = 1500
        private const val MAX_PACKET = 512

        /**
         * "实测 / 目标档位"，例如 `3.6/6M`。
         *
         * 放伴生对象里而不是实例方法：界面那边只需要这个格式化，没必要为它
         * 持有整个 StatsChannel 实例（而且那实例的生命周期绑定在一次连接上）。
         *
         * 紧凑写法 "10.4/10M" 而不是 "10.4 Mbps / 10M" —— 覆层里这块是
         * 四等分之一的宽度，"Mbps" 和后缀会把数字挤成省略号。
         */
        fun formatBitrate(mbps: Double, kbps: Int): String {
            val measured = if (mbps >= 0) String.format(java.util.Locale.US, "%.1f", mbps) else "--"
            if (kbps <= 0) return "$measured M"
            val target = if (kbps >= 1000) "${kbps / 1000}M" else "${kbps}k"
            return "$measured/$target"
        }
    }

    @Volatile
    private var socket: DatagramSocket? = null
    private var job: Job? = null

    fun start() {
        stop()
        job = scope.launch {
            val sock = try {
                DatagramSocket(null).also {
                    it.reuseAddress = true
                    it.bind(InetSocketAddress(PORT))
                    it.soTimeout = RECV_TIMEOUT_MS
                }
            } catch (e: Exception) {
                // 绑不上（端口被占 / 缺 INTERNET 权限）不能静默：界面上那格
                // 会永远是 "--"，用户只会以为这个功能没做。
                Log.w(TAG, "UDP $PORT 绑定失败，带宽显示不可用: " +
                        "${e.javaClass.simpleName}: ${e.message}")
                return@launch
            }
            socket = sock
            Log.i(TAG, "UDP $PORT 已绑定，等待带宽上报")

            val buf = ByteArray(MAX_PACKET)
            val packet = DatagramPacket(buf, buf.size)
            val startedAt = SystemClock.elapsedRealtime()
            try {
                while (isActive) {
                    if (socket !== sock) break
                    try {
                        sock.receive(packet)
                    } catch (_: java.net.SocketTimeoutException) {
                        // 服务端可能还在建管线；等过久就提示一次未收到。
                        continue
                    } catch (_: Exception) {
                        break
                    }
                    val json = try {
                        JSONObject(String(packet.data, 0, packet.length, Charsets.UTF_8))
                    } catch (_: Exception) {
                        continue
                    }
                    if (json.optString("app") != "TLSTAT") continue
                    val maxFps = json.optInt("maxfps", 0)
                    // optInt 的默认值给 -1 而不是 0：老版本服务端不下发这几个
                    // 字段，界面上应该显示"--"（不知道），而不是"0 次拥塞"
                    // 这种看起来很健康的假数据。
                    val stats = LinkStats(
                        mbps = json.optDouble("mbps", -1.0),
                        kbps = json.optInt("kbps", 0),
                        fps = json.optInt("fps", -1),
                        maxFps = maxFps,
                        srcFps = json.optInt("src", -1),
                        peakBlockMs = json.optDouble("peakms", -1.0),
                        congCount = json.optInt("cong", -1),
                        droppedFrames = json.optInt("drop", -1),
                        wideLink = json.optInt("wide", -1),
                        receivedAtMs = SystemClock.elapsedRealtime()
                    )
                    withContext(Dispatchers.Main) {
                        onStats(stats)
                        if (maxFps > 0) onServerFpsCap(maxFps)
                    }
                }
            } finally {
                try { sock.close() } catch (_: Exception) {}
                if (socket === sock) socket = null
                Log.i(TAG, "带宽监听退出（运行 ${(SystemClock.elapsedRealtime() - startedAt) / 1000}s）")
            }
        }
    }

    fun stop() {
        try { socket?.close() } catch (_: Exception) {}
        socket = null
        job?.cancel()
        job = null
    }

}
