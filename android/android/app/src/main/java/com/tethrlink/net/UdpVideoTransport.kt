package com.tethrlink.net

import java.net.InetAddress
import java.net.InetSocketAddress
import java.nio.ByteBuffer
import java.nio.channels.DatagramChannel
import java.nio.channels.SelectionKey
import java.nio.channels.Selector
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * UDP 视频通道（Android 客户端）。
 *
 * 对应桌面端 `qt-client/src/core/udptransport.cc`，行为对齐：
 *
 *   · 打洞（或同网段直连）→ 收到第一个合法 RUDP 包即算通
 *   · 收包 → RUDP 重组 → 整帧交给解码器
 *   · 缺片时每 15ms 补一次 NACK；每 2s 发一次 Ping 保活
 *   · 6s 没有任何数据 = 断线（交给外层 watchdog 判断）
 *
 * ## 为什么默认走 UDP
 *
 * 不是"跨网段的补救手段"，而是视频该有的传输方式：TCP 丢一个包，后面
 * 已到达的字节全被内核扣住（HOL 阻塞），一帧 H.264 几十个包，堵一次就是
 * 肉眼可见的卡顿 + 码率塌方。UDP 丢一帧只丢一帧，靠 NACK 补片 + 关键帧
 * 请求兜底。局域网/USB 共享同样走 UDP —— 那里丢包少，但 4K/120fps 下
 * 内核发送队列的排队延迟照样会把帧率压下去。
 *
 * ## 线程模型
 *
 * 一个收包线程（[start] 里起），负责：收包 → 喂 RUDP → 回调整帧。
 * NACK / Ping 由**同一个线程**的定时分支发出（不另起定时器）—— UDP 是
 * 无连接的，多线程写同一个 socket 只会让 seq 分配和补发交错，锁是最简单
 * 的正确做法，而单线程连锁都不用。
 *
 * 帧回调在收包线程上执行。调用方（解码器）必须自己保证线程安全 ——
 * MediaCodec 的输入队列本身是线程安全的，现在这条路径没问题。
 */
class UdpVideoTransport(
    private val macKey: ByteArray,
    private val onFrame: (ByteArray, Int) -> Unit,
    private val onNeedKeyframe: () -> Unit,
    private val onLog: (String) -> Unit,
    private val onLost: () -> Unit,
    /**
     * 服务端主动停止（收到 RUDP T_BYE，服务端收尾时会发）。
     *
     * 和 [onLost] 分开：onLost 是"链路静默/断了"，可能该重连；这里是服务端
     * 明确说"我停了"，客户端应当像收到 TCP 控制帧 subtype=1 一样直接退回
     * 连接页，而不是等 12 秒静默判定。
     */
    private val onServerStopped: () -> Unit = {},
    /** 服务端声明支持 `fmac=1` 时启用 SipHash-2-4 快速分片校验（零 JNI）。 */
    private val enableFastMac: Boolean = false,
    /** 服务端握手下发的 STUN 目标 ip:port（它用来钉定服务端出口的那个目标），客户端照发同一目标即可对齐出口。 */
    private val serverStunTarget: Pair<String, Int>? = null,
    /** 握手前 STUN 用的本地 UDP 端口：复用同一端口可让服务端主动探测的公网端点与实际 POKE 一致。 */
    private val preferredLocalPort: Int = 0,
) {

    companion object {
        private const val PING_INTERVAL_MS = 1000L
        private const val NACK_INTERVAL_MS = 15L
        private const val SILENT_LIMIT_MS = 6000L
        private const val MAX_SILENT_LIMIT_MS = 14_000L
        private const val POKE_INTERVAL_MS = 80L
        private const val SOCK_RECV_TIMEOUT_MS = 20

        /**
         * 单轮最多排空多少个包。
         *
         * 上限的意义不是"够不够用"，而是防止一种极端情况：对端灌包速度超过
         * 我们处理速度时，`while` 会一直有下一个包、永远不返回去发 NACK 和
         * Ping。512 个包 ≈ 600KB，远大于一帧，正常从不会碰顶。
         */
        private const val MAX_DRAIN_PER_ROUND = 512

        private const val MAX_DATAGRAM = Rudp.MAX_DATAGRAM

        val POKE: ByteArray = "TLP2P".toByteArray(Charsets.US_ASCII)
        val RUDP_MAGIC: ByteArray = "TLU1".toByteArray(Charsets.US_ASCII)

        data class PreHandshakeProbe(
            val endpoints: List<Pair<ByteArray, Int>>,
            val localPort: Int,
        )

        /**
         * 握手前 STUN：绑定一个本地 UDP 端口并向多个国内节点查询自身公网 IPv4:port。
         * 多出口网络会从不同 STUN 目标得到多个公网映射，统一通过 TLX1 尾部上报，
         * 服务端在打洞等待窗内主动向所有端点发 UDP 探针。失败返回 null。
         */
        fun probeOwnPublicEndpoint(timeoutMs: Int = 450): PreHandshakeProbe? {
            // 直接使用原始 4 字节 IPv4 构造 InetAddress（零 DNS 查询、零正则字符串解析）。
            val targets = arrayOf(
                InetSocketAddress(InetAddress.getByAddress(byteArrayOf(106, 12, 251.toByte(), 193.toByte())), 3478),
                InetSocketAddress(InetAddress.getByAddress(byteArrayOf(180.toByte(), 76, 162.toByte(), 88)), 3478),
                InetSocketAddress(InetAddress.getByAddress(byteArrayOf(111, 206.toByte(), 174.toByte(), 2)), 3478),
                InetSocketAddress(InetAddress.getByAddress(byteArrayOf(106, 12, 251.toByte(), 31)), 3478),
                InetSocketAddress(InetAddress.getByAddress(byteArrayOf(106, 13, 248.toByte(), 6)), 3478),
            )
            val ch = try {
                DatagramChannel.open().also { dc ->
                    dc.configureBlocking(false)
                    dc.socket().reuseAddress = true
                    dc.socket().bind(InetSocketAddress(0))
                }
            } catch (_: Exception) {
                return null
            }
            var sel: Selector? = null
            try {
                val localPort = ch.socket().localPort
                val s = Selector.open()
                sel = s
                ch.register(s, SelectionKey.OP_READ)
                val rng = java.security.SecureRandom()
                val tid = ByteArray(12)
                for (sa in targets) {
                    rng.nextBytes(tid)
                    runCatching { ch.send(ByteBuffer.wrap(stunRequest(tid)), sa) }
                }
                val buf = ByteArray(512)
                val bb = ByteBuffer.wrap(buf)
                val found = ArrayList<Pair<ByteArray, Int>>(4)
                val hardDeadline = System.currentTimeMillis() + timeoutMs
                var quietDeadline = hardDeadline
                while (true) {
                    val deadline = if (found.isEmpty()) hardDeadline else minOf(hardDeadline, quietDeadline)
                    val rem = deadline - System.currentTimeMillis()
                    if (rem <= 0) break
                    if (s.select(rem) == 0) continue
                    val keys = s.selectedKeys()
                    val it = keys.iterator()
                    while (it.hasNext()) {
                        val k = it.next()
                        it.remove()
                        if (!k.isReadable) continue
                        while (true) {
                            bb.clear()
                            val received = runCatching { ch.receive(bb) }.getOrNull() ?: break
                            val n = bb.position()
                            val mapped = parseStunResponse(buf, n) ?: continue
                            if (found.none { it.second == mapped.second && it.first.contentEquals(mapped.first) }) {
                                found.add(mapped)
                                val qwin = if (found.size >= 2) 110L else 150L
                                quietDeadline = System.currentTimeMillis() + qwin
                            }
                            if (found.size >= 4) break
                        }
                    }
                    if (found.size >= 4) break
                }
                return if (found.isEmpty()) null else PreHandshakeProbe(found, localPort)
            } catch (_: Exception) {
                return null
            } finally {
                runCatching { sel?.close() }
                runCatching { ch.close() }
            }
        }

        private fun stunRequest(tid: ByteArray): ByteArray {
            val req = ByteArray(20)
            req[0] = 0x00; req[1] = 0x01
            req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4.toByte(); req[7] = 0x42
            System.arraycopy(tid, 0, req, 8, 12)
            return req
        }

        private fun parseStunResponse(buf: ByteArray, len: Int): Pair<ByteArray, Int>? {
            if (len < 20) return null
            val msgType = ((buf[0].toInt() and 0xFF) shl 8) or (buf[1].toInt() and 0xFF)
            val msgLen = ((buf[2].toInt() and 0xFF) shl 8) or (buf[3].toInt() and 0xFF)
            if ((msgType and 0x3F80) != 0x0100) return null
            if (buf[4] != 0x21.toByte() || buf[5] != 0x12.toByte() ||
                buf[6] != 0xA4.toByte() || buf[7] != 0x42.toByte()
            ) return null
            if (20 + msgLen > len) return null
            val magic = byteArrayOf(0x21, 0x12, 0xA4.toByte(), 0x42)
            var off = 20
            val end = 20 + msgLen
            var fallback: Pair<ByteArray, Int>? = null
            while (off + 4 <= end) {
                val atype = ((buf[off].toInt() and 0xFF) shl 8) or (buf[off + 1].toInt() and 0xFF)
                val alen = ((buf[off + 2].toInt() and 0xFF) shl 8) or (buf[off + 3].toInt() and 0xFF)
                if (off + 4 + alen > end) break
                if ((atype == 0x0020 || atype == 0x0001) && alen >= 8 && buf[off + 5].toInt() == 1) {
                    var p = ((buf[off + 6].toInt() and 0xFF) shl 8) or (buf[off + 7].toInt() and 0xFF)
                    val ip4 = ByteArray(4) { i -> buf[off + 8 + i] }
                    if (atype == 0x0020) {
                        p = p xor 0x2112
                        for (i in 0 until 4) ip4[i] = (ip4[i].toInt() xor magic[i].toInt()).toByte()
                    }
                    val b0 = ip4[0].toInt() and 0xFF
                    if (b0 in 1..223 && b0 != 127 && p in 1..65535) {
                        if (atype == 0x0020) return ip4 to p
                        fallback = ip4 to p
                    }
                }
                off += 4 + ((alen + 3) and 3.inv())
            }
            return fallback
        }
    }

    @Volatile private var channel: DatagramChannel? = null
    @Volatile private var selector: Selector? = null
    @Volatile private var peer: UdpEndpoint? = null
    @Volatile private var running = false
    @Volatile private var opened = false
    @Volatile var standby: Boolean = false
        private set
    @Volatile private var needReceiverReset = false

    /** 收到了服务端 RUDP T_BYE（服务端主动收尾）。只置一次。 */
    @Volatile private var serverStopped = false

    /** 服务端是否已通过 RUDP BYE 告知停止（外部据此直接结束会话）。 */
    val stoppedByPeer: Boolean get() = serverStopped

    /**
     * 是否已进入"正式运行"阶段（[start] 之后）。
     *
     * 用来区分打洞期间那个"证明洞通了"的 PONG 和真正的 Ping 应答 ——
     * 否则看板上的 ↑ping ↓pong 永远对不上（pong 恒多一个）。
     */
    @Volatile private var punched = false

    /** 最近一次收到包的时刻（收包线程独占写）。 */
    @Volatile private var lastRecvAt = 0L

    private var worker: Thread? = null

    /** 对外统计（看板 / 日志用）。 */
    val deliveredFrames = AtomicLong(0)
    val droppedFrames = AtomicLong(0)
    val nackCount = AtomicLong(0)

    /**
     * 收到的 PONG 总数（含打洞阶段服务端回发的初始 T_PONG，见 `server-cpp/src/net/udp_channel.cc`）。
     * 心跳对账请看 [heartbeatPongs]。
     */
    val pongCount = AtomicLong(0)

    /** 打过洞之后的 PONG 数 —— 这个才是心跳应答，与 [sentPings] 对得上。 */
    val heartbeatPongs = AtomicLong(0)

    /**
     * 心跳 RTT 采样器（应用层往返时延，毫秒）。
     * 发送端将单调时钟戳塞进 T_PING，服务端 `RudpTunnel` / `Win32RudpTunnel` 原样回显，
     * 差值即为纯净链路 RTT。
     */
    object Rtt {
        // 32 样本滑动窗口（1Hz Ping ≈ 最近 32 秒）：16 样本下最近秩 P95 退化成最大值，
        // 单个延迟毛刺会霸榜数分钟；32 样本 + 线性插值分位数使 P95 反映尾部而非单个极值。
        private const val CAP = 32
        private val samples = LongArray(CAP)
        private var count = 0
        private var head = 0

        /** 固定 64 槽无装箱环形查表（替代 HashMap<Int, Long>，O(1) 零装箱）。 */
        private const val INFLIGHT_CAP = 64
        private val inflightSeq = LongArray(INFLIGHT_CAP) { -1L }
        private val inflightAt = LongArray(INFLIGHT_CAP)

        @Synchronized fun markSent(seq: Long, atMs: Long) {
            val u = seq and 0xFFFFFFFFL
            val slot = (u and (INFLIGHT_CAP - 1L)).toInt()
            inflightSeq[slot] = u
            inflightAt[slot] = atMs
        }

        @Synchronized fun markRecv(seq: Long, nowMs: Long): Long {
            val u = seq and 0xFFFFFFFFL
            val slot = (u and (INFLIGHT_CAP - 1L)).toInt()
            if (inflightSeq[slot] != u) return -1
            inflightSeq[slot] = -1L
            val sent = inflightAt[slot]
            val rtt = nowMs - sent
            if (rtt < 0 || rtt > 10_000) return -1        // 明显失真，丢弃
            samples[head] = rtt
            head = (head + 1) and (CAP - 1)
            if (count < CAP) count++
            return rtt
        }

        @Synchronized fun reset() {
            count = 0; head = 0
            java.util.Arrays.fill(inflightSeq, -1L)
        }

        @Synchronized fun stats(): Stats {
            if (count == 0) return Stats(-1, -1, -1, -1, 0)
            val a = LongArray(count) { samples[it] }
            a.sort()
            val sum = a.sum()
            return Stats(
                avg = (sum / count).toInt(),
                p50 = a[count / 2].toInt(),
                p95 = interpolatedQuantile(a, 0.95),
                max = a[count - 1].toInt(),
                n = count,
            )
        }

        /** 线性插值分位数（与 numpy 默认方法一致），避免小样本窗口 P95 == max。 */
        private fun interpolatedQuantile(sorted: LongArray, q: Double): Int {
            if (sorted.isEmpty()) return 0
            val pos = (sorted.size - 1) * q
            val lo = pos.toInt().coerceIn(0, sorted.size - 1)
            val hi = (lo + 1).coerceAtMost(sorted.size - 1)
            val frac = pos - lo
            return (sorted[lo] * (1.0 - frac) + sorted[hi] * frac).toInt()
        }

        /** 采样统计（毫秒）。[n] 为样本数，其余字段在 n==0 时全是 -1。 */
        data class Stats(val avg: Int, val p50: Int, val p95: Int, val max: Int, val n: Int)
    }

    /** 构造一个带上发送时刻的 PING 载荷（8 字节大端 double，单位 ms）。 */
    private fun pingPayload(atMs: Long): ByteArray {
        val b = ByteArray(8)
        val bits = java.lang.Double.doubleToLongBits(atMs.toDouble())
        for (i in 0 until 8) b[i] = ((bits ushr (56 - 8 * i)) and 0xFF).toByte()
        return b
    }

    val sentPings = AtomicLong(0)
    val recvDatagrams = AtomicLong(0)
    /** 因对端地址不符 / 魔数不对而被丢掉的包（排查"有人在灌包"用）。 */
    val rejectedDatagrams = AtomicLong(0)
    /** 通过 RUDP 带内低延迟通道发出的触控/鼠标包数（UI 看板诊断用）。 */
    val udpInputSentCount = AtomicLong(0)

    private val inputSeq = AtomicInteger(0)
    private val udpInputSendLock = Any()
    private val udpInputCodec by lazy { Rudp.Codec(macKey) }
    /** 客户端最新权威输入状态位图（bit15=1，bit0..9=活跃触控槽，bit10..12=鼠标左/右/中键）。 */
    @Volatile private var latestInputStateExtra: Int = 0
    /** 抬指/松键后的三次单调状态对账计划时间戳（+25ms/+85ms/+220ms，由 Selector 事件循环驱动，零 sleep）。 */
    private val stateSyncDueMs = LongArray(3)

    private data class PendingEdgeResend(val packet: ByteArray, val sendAtMs: Long)
    private val pendingEdgeResends = ConcurrentLinkedQueue<PendingEdgeResend>()

    /** 最近一次心跳 RTT（毫秒）；没测到过为 -1。 */
    @Volatile var lastRttMs: Long = -1
    /** 本轮会话所有 RTT 样本之和 / 个数，用来算全程均值。 */
    @Volatile var totalRttSum: Long = 0
    @Volatile var totalRttN: Long = 0
    /** 同 socket 并行 STUN 探测到的客户端公网出口（附在扩展 POKE 尾部供服务端跨出口回包）。 */
    @Volatile private var clientExternalsProbed = false
    @Volatile private var punchedTargets: Set<String> = emptySet()
    @Volatile private var hasPublicPunchTarget = false
    // 收到覆盖网/中继来源的 PONG 时短暂等待公网 PONG 胜出（双向同时打洞后公网可能只晚几十毫秒）。
    @Volatile private var pendingGraceFrom: InetAddress? = null
    @Volatile private var pendingGracePort: Int = 0
    @Volatile private var pendingGraceConfirm: ByteArray? = null
    @Volatile private var pendingGraceDeadlineMs: Long = 0L
    private val punchPongLogged = HashSet<String>()
    @Volatile private var cachedExtendedPoke: ByteArray = POKE
    private val probedExternals = ArrayList<Pair<ByteArray, Int>>(8)
    private val punchCodec by lazy { Rudp.Codec(macKey, enableFastMac) }
    /** 仅供收包 worker 线程内 punchCodec.openInto 复用的零分配验签结果。 */
    private val inputVerifyPkt = Rudp.Packet()
    /** 校园网 DNAT-无-SNAT 场景下首次验签通过后缓存真实回包源地址，避免每包二次验签。 */
    @Volatile private var verifiedAsymAddr: InetAddress? = null
    @Volatile private var verifiedAsymPort: Int = -1

    val isOpen: Boolean get() = opened
    val fastMacEnabled: Boolean get() = enableFastMac

    /** 正在收发的对端（未打通时为 null）。 */
    val peerEndpoint: UdpEndpoint? get() = peer

    /** 最近一次收到合法包距今多少毫秒；从没收到过返回 -1。 */
    fun silenceMs(): Long {
        val t = lastRecvAt
        return if (t <= 0) -1 else System.currentTimeMillis() - t
    }

    /**
     * 一次性快照，给看板用。
     *
     * 为什么不在看板里逐个读 AtomicLong：读的过程中 NACK 泵还在写，几个
     * 数字会来自不同瞬间，算出来的"补片/催单"比值会莫名其妙地抖动。
     * 这里的几个计数单调递增，连读几个的误差对显示毫无影响，但至少能保证
     * 是同一段代码读的、口径一致。
     */
    data class Snapshot(
        val delivered: Long,
        val dropped: Long,
        val nacks: Long,
        val pings: Long,
        /** 全部 PONG（含打洞时那一个，见 [pongCount] 的说明）。 */
        val pongs: Long,
        /** 心跳应答 —— 与 [pings] 同一口径，可以对账。 */
        val heartbeatPongs: Long,
        val datagrams: Long,
        val rejected: Long,
        val silenceMs: Long,
        /** 最近一次心跳 RTT（ms），-1 表示还没测到。 */
        val lastRttMs: Long,
        /** 本轮会话的 RTT 统计（毫秒）。 */
        val rtt: Rtt.Stats,
    ) {
        /**
         * 回程是否通：收到过任何一个 PONG 就说明"我发得出去、它也回得来"。
         *
         * 用总 PONG 而不是心跳 PONG：刚打通的那一瞬间只有打洞 PONG，
         * 那时判 false 会在日志里写一行假的"回程被挡"。
         */
        val roundTripOk: Boolean get() = pongs > 0

        /** 心跳是否对得上：发过 Ping 之后应该陆续收到应答。 */
        val heartbeatOk: Boolean get() = pings <= 0 || heartbeatPongs > 0
    }

    fun snapshot(): Snapshot = Snapshot(
        delivered = deliveredFrames.get(),
        dropped = droppedFrames.get(),
        nacks = nackCount.get(),
        pings = sentPings.get(),
        pongs = pongCount.get(),
        heartbeatPongs = heartbeatPongs.get(),
        datagrams = recvDatagrams.get(),
        rejected = rejectedDatagrams.get(),
        silenceMs = silenceMs(),
        lastRttMs = lastRttMs,
        rtt = Rtt.stats(),
    )

    /**
     * 把当前链路质量写成一行日志 / 日志面板文本。
     *
     * 单独抽出来，是因为「UDP 与 TCP 差多少」这个问题在界面上没有位置摆
     * 图表，但日志里一行 `rtt=18ms` 就足够对照了。
     */
    fun describe(): String {
        val s = snapshot()
        val r = s.rtt
        val rttTxt = if (r.n == 0) "rtt=–" else
            "rtt avg=${r.avg} p50=${r.p50} p95=${r.p95} max=${r.max} (n=${r.n})"
        return "UDP $rttTxt frames=${s.delivered} drop=${s.dropped} " +
            "nack=${s.nacks} ping=${s.pings} pong=${s.heartbeatPongs} " +
            "pkts=${s.datagrams} silence=${s.silenceMs}ms"
    }

    /**
     * 绑定本地端口并打洞。**阻塞**，最长 [timeoutMs]。
     *
     * 步骤：
     *   1. 在本地随机端口 bind（不能指定端口：NAT 的洞是按本地端口记的，
     *      指定端口反而会和别的东西撞）
     *   2. 往 [hole] 连发 POKE —— 这一步绝不能省：NAT 只对"我先发出去过的
     *      对端"放行入站。不发，服务端发回来的第一个包就会被丢掉。
     *   3. 等到服务端的第一个 RUDP 包（它会回一个 PONG）即算通
     *
     * 同网段时不做 STUN：那一步只是为了在排障时说清"我这侧有没有公网
     * 出口"，而直连场景根本不经过 NAT，等它一次超时是纯粹的白等。
     */
    fun punch(hole: UdpEndpoint, timeoutMs: Int = 3000): Boolean =
        punchMany(listOf(hole), timeoutMs)

    /**
     * 并行向多个候选端点打洞（同一本地 UDP socket、同一 NAT 映射），谁先双向连通就以谁为对端。
     * 校园网多出口/AP 隔离下服务端会下发多个公网映射，并行探测避免按单个 700ms 串行试错耗尽预算。
     */
    fun punchMany(holes: List<UdpEndpoint>, timeoutMs: Int = 3000, allowExtendedPoke: Boolean = true): Boolean {
        val targets = holes.distinctBy { "${it.address.hostAddress}:${it.port}" }
        if (targets.isEmpty()) return false
        // 初始出站对端优先选公网可路由候选（服务端 STUN 映射/跨出口），避免首批为服务端
        // 不可达的私网网卡（vmnet/tun）导致确认包与后续上行发错地址而“打洞成功但收不到画面”。
        val hole = targets.firstOrNull { ep ->
            ep.address.hostAddress?.let { isPublicRoutableIpv4(it) } == true
        } ?: targets.first()
        if (!targets.all { it.valid }) {
            onLog("对端端点无效，跳过 UDP")
            return false
        }
        val ch = channel ?: run {
            val c = try {
                DatagramChannel.open().also { dc ->
                    dc.configureBlocking(false)
                    dc.socket().reuseAddress = true
                    // 优先复用握手前 STUN 的本地端口，保证服务端拿到的公网端点
                    // （IP:port）与实际发 POKE 的 socket 映射一致；失败再退回随机端口。
                    val desired = preferredLocalPort.takeIf { it in 1..65535 } ?: 0
                    runCatching { dc.socket().bind(InetSocketAddress(desired)) }
                        .recoverCatching { dc.socket().bind(InetSocketAddress(0)) }
                        .getOrThrow()
                    dc.socket().broadcast = false
                    // ★ 必须显式放大接收缓冲（8 MB 与 net.core.rmem_max 一致）。
                    runCatching { dc.socket().receiveBufferSize = 8 * 1024 * 1024 }
                    // DSCP CS4 (0x80) 交互视频优先级（WMM AC_VI），失败静默忽略。
                    if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.N) {
                        runCatching { dc.setOption(java.net.StandardSocketOptions.IP_TOS, 0x80) }
                    }
                }
            } catch (e: Exception) {
                onLog("UDP 绑定失败：${e.javaClass.simpleName}（P2P 不可用，走 TCP）")
                return false
            }
            channel = c
            c
        }
        val sel = selector ?: run {
            val s = try {
                Selector.open().also { ch.register(it, SelectionKey.OP_READ) }
            } catch (e: Exception) {
                onLog("UDP Selector 初始化失败：${e.javaClass.simpleName}")
                return false
            }
            selector = s
            s
        }

        peer = hole
        verifiedAsymAddr = null
        verifiedAsymPort = -1
        // 重新打洞 = 重新开始：换一个候选端点时上一轮那个"证明洞通了"的
        // PONG 不该继续被当成心跳应答。
        punched = false
        opened = false
        pendingGraceFrom = null
        pendingGraceConfirm = null
        punchPongLogged.clear()
        val receiver = Rudp.Receiver(macKey, enableFastMac)
        val allDirect = targets.all { NetScope.isSameSubnet(it.address) }
        punchedTargets = targets.mapNotNull { ep ->
            ep.address.hostAddress?.let { "$it:${ep.port}" }
        }.toSet()
        hasPublicPunchTarget = targets.any { ep ->
            ep.address.hostAddress?.let { isPublicRoutableIpv4(it) } == true
        }
        if (allDirect) onLog("对端在本地网段，直接发 UDP（免打洞）")
        if (targets.size > 1)
            onLog("并行打洞 ${targets.size} 个候选：${targets.joinToString(" / ") { it.toString() }}")

        // 打公网/跨出口端点前，先快速找与服务端公网映射同出口的 STUN 目标，
        // 用真实打洞 socket 首发该目标把 NAT 出口钉在同一出口；**不等 STUN 回包**就立刻发 POKE，
        // 避免校园网多出口 / DNS 慢时把服务端 2.6s 的 POKE 等待窗耗尽。
        val useExtended = allowExtendedPoke && !allDirect
        val pokeBytes = if (useExtended) {
            val serverExtIps = targets.mapNotNull { ep ->
                ep.address.hostAddress?.takeIf { isPublicRoutableIpv4(it) }
            }.toSet()
            prepareExitPoke(ch, serverExtIps)
        } else {
            POKE
        }

        val deadline = System.currentTimeMillis() + timeoutMs
        val buf = ByteArray(MAX_DATAGRAM + 64)
        val byteBuf = ByteBuffer.wrap(buf)
        val sink = ArrayList<Rudp.Assembled>(4)
        val targetSocks = targets.map { it to it.toSocketAddress() }

        while (System.currentTimeMillis() < deadline) {
            try {
                // STUN 回包到达后 handleDatagram 会更新 cachedExtendedPoke，后续 POKE 自动携带外网映射。
                val currentPoke = if (useExtended && cachedExtendedPoke.size > POKE.size) {
                    cachedExtendedPoke
                } else {
                    pokeBytes
                }
                val pokeBuf = ByteBuffer.wrap(currentPoke)
                for ((_, sa) in targetSocks) {
                    pokeBuf.rewind()
                    ch.send(pokeBuf, sa)
                }
            } catch (e: Exception) {
                onLog("UDP 发包失败：${e.javaClass.simpleName}")
                return false
            }

            // 用 Selector 等包（最多 POKE_INTERVAL_MS，收到即醒，不再阻塞睡满 80ms）。
            val waitDeadline = minOf(deadline, System.currentTimeMillis() + POKE_INTERVAL_MS)
            while (true) {
                val rem = waitDeadline - System.currentTimeMillis()
                if (rem <= 0) break
                recvDrain(ch, sel, buf, byteBuf, receiver, sink, rem)
                val pgFrom = pendingGraceFrom
                if (pgFrom != null && System.currentTimeMillis() >= pendingGraceDeadlineMs) {
                    val pkt = pendingGraceConfirm
                    val pgPort = pendingGracePort
                    pendingGraceFrom = null
                    pendingGraceConfirm = null
                    val ep = UdpEndpoint(pgFrom, pgPort)
                    peer = ep
                    verifiedAsymAddr = pgFrom
                    verifiedAsymPort = pgPort
                    if (pkt != null) sendTo(pkt)
                    opened = true
                    deliverSink(sink, receiver)
                    onLog("UDP 已连通（对端 $ep）")
                    return true
                }
                if (opened) {
                    // 打洞期间已经凑齐的整帧一并交付，别丢在缓冲里。
                    deliverSink(sink, receiver)
                    onLog("UDP 已连通（对端 ${peer ?: hole}）")
                    return true
                }
            }
        }
        onLog("UDP 超时（${timeoutMs}ms 内未收到对端任何数据）")
        return false
    }

    /**
     * 打完洞之后启动收包线程。
     *
     * 注意 `opened` 在 [punch] 成功时已置位；这里只是把持续收包跑起来。
     */
    fun start() {
        if (running) return
        // 新会话清空上一会话残留的 RTT 样本，防止旧 P95（如 754ms）跨会话污染拥塞控制。
        Rtt.reset()
        lastRttMs = -1
        totalRttSum = 0
        totalRttN = 0
        running = true
        opened = true
        // 从这里起收到的 PONG 才是心跳应答（打洞那一个已经过去了）。
        punched = true
        val t = Thread({ loop() }, "tethrlink-udp-rx")
        t.isDaemon = true
        t.priority = Thread.MAX_PRIORITY
        worker = t
        t.start()
    }

    fun stop() {
        running = false
        opened = false
        val t = worker
        worker = null
        val sel = selector
        val ch = channel
        channel = null
        peer = null
        punchedTargets = emptySet()
        clientExternalsProbed = false
        cachedExtendedPoke = POKE
        probedExternals.clear()
        runCatching { sel?.wakeup() }
        if (t != null && t !== Thread.currentThread()) {
            // 不等它：唤醒 selector 后收包线程立刻退出，join 只会拖慢界面。
            runCatching { t.interrupt() }
        } else {
            // 未启动 worker 时（如 punch 失败后），由调用方顺便关掉 selector。
            selector = null
            runCatching { sel?.close() }
        }
        runCatching { ch?.close() }
    }

    /**
     * 服务端把视频流切回了 TCP（收到 subtype=3 控制帧）：本地 UDP 通道
     * 立刻退役，**不发 BYE**（服务端已经走到了 TCP 回退分支，收到 BYE 会把
     * 整个会话结束掉）。只清本地状态，收包线程自己退出。
     */
    fun retireForTcpFallback() {
        running = false
        opened = false
        standby = false
        val ch = channel
        channel = null
        peer = null
        runCatching { selector?.wakeup() }
        runCatching { ch?.close() }
    }

    /**
     * 服务端回退到 TCP（收到 subtype=3）：进入低功耗待机而非销毁 UDP socket。
     * 待机期间停止视频收帧/NACK/心跳，仅在 Selector 醒来收到服务端 P2P 探测 PING 时回 PONG，
     * 供服务端冷却到期后验证 P2P 恢复并无损切回 UDP（subtype=6）。
     */
    fun enterTcpFallbackStandby() {
        standby = true
        opened = false
        pendingEdgeResends.clear()
        runCatching { selector?.wakeup() }
    }

    /** 收到服务端 subtype=6（P2P 已恢复健康）：复位重组器并恢复 UDP 直连收帧与输入。 */
    fun resumeFromStandby() {
        needReceiverReset = true
        lastRecvAt = System.currentTimeMillis()
        standby = false
        opened = true
        runCatching { selector?.wakeup() }
    }

    /** 主动告知服务端断开（它会立刻释放会话），不必等心跳超时。 */
    fun sendBye() {
        val ch = channel ?: return
        val p = peer ?: return
        runCatching {
            val bye = Rudp.Codec(macKey).seal(Rudp.T_BYE, 0, 0, 0, 0, 0, 0, ByteArray(0))
            ch.send(ByteBuffer.wrap(bye), p.toSocketAddress())
        }
    }

    /** 通过当前 UDP 隧道即时请求服务端下发 IDR 关键帧（用于手动刷新画面清除伪影）。 */
    fun sendKeyframeRequest(): Boolean {
        if (!opened) return false
        val ch = channel ?: return false
        val p = peer ?: return false
        return runCatching {
            val pkt = synchronized(udpInputSendLock) {
                udpInputCodec.seal(Rudp.T_KEYFRAME, 0, inputSeq.incrementAndGet(), 0, 0, 0, 0, ByteArray(0))
            }
            ch.send(ByteBuffer.wrap(pkt), p.toSocketAddress())
            true
        }.getOrDefault(false)
    }

    /**
     * 通过当前直连 P2P UDP 通道发送一批实时输入帧（触控/鼠标/滚轮，绕过 VPN TCP 中继）。
     *
     * · 服务端按 `seq > max_seq` 严格单调接收，彻底杜绝滞后 `TOUCH_DOWN` 晚于 `TOUCH_UP` 回放；
     * · `stateExtra` 写入 RUDP 头 `extra` 字段（零额外字节），携带本批帧执行完毕后的客户端权威
     *   触点与鼠标按键位图，服务端据此毫秒级自愈任何因 Wi-Fi 突发丢包残留的触点/按键；
     * · `releasedAny == true`（包含抬指/取消/松键）时，在 Selector 事件循环里按 +25/+85/+220ms
     *   补发带新递增序号与最新 `latestInputStateExtra` 的空载状态对账包，即使 190ms 突发丢包
     *   也能保证远端绝不卡死触点。
     */
    fun sendInput(
        frames: List<ByteArray>,
        hasEdge: Boolean,
        stateExtra: Int = 0,
        releasedAny: Boolean = false,
    ): Boolean {
        if (!opened || frames.isEmpty()) return false
        val ch = channel ?: return false
        val p = peer ?: return false

        var totalBytes = 0
        for (f in frames) totalBytes += f.size
        if (totalBytes <= 0) return false

        val payload: ByteArray = if (frames.size == 1) {
            frames[0]
        } else if (totalBytes <= Rudp.MAX_CHUNK) {
            val merged = ByteArray(totalBytes)
            var off = 0
            for (f in frames) {
                System.arraycopy(f, 0, merged, off, f.size)
                off += f.size
            }
            merged
        } else {
            // 极罕见的超大批量：逐帧发送，避免超过单个 UDP 载荷上限。
            var allOk = true
            for (i in frames.indices) {
                val isLast = (i == frames.lastIndex)
                if (!sendInput(
                        listOf(frames[i]),
                        hasEdge,
                        if (isLast) stateExtra else 0,
                        isLast && releasedAny,
                    )
                ) {
                    allOk = false
                }
            }
            return allOk
        }

        val flags = if (hasEdge) 0x01 else 0x00
        val nowMs = System.currentTimeMillis()
        var ok = false
        // 分配 seq 与真正 send 必须在同一把锁内完成：服务端按 seq 严格单调接收，
        // 若发号后解锁再发，Selector 线程的对账包可能带着更大的 seq 抢先到达，
        // 把在途的 DOWN/UP 包判成旧包丢弃（且其 12ms 补发也因 seq 落后被丢弃）。
        synchronized(udpInputSendLock) {
            if ((stateExtra and 0x8000) != 0) {
                latestInputStateExtra = stateExtra
            }
            val seq = inputSeq.incrementAndGet()
            val pkt = udpInputCodec.seal(
                type = Rudp.T_INPUT, flags = flags, seq = seq,
                base = 0, frame = 0, index = 0, total = 0,
                chunk = payload, extra = stateExtra,
            )
            // channel 为非阻塞模式：内核发送缓冲满时 send() 返回 0 而不抛异常，
            // 必须检查写出的字节数等于整包长度才算发送成功（否则 InputSender 不会回退 TCP）。
            ok = runCatching {
                ch.send(ByteBuffer.wrap(pkt), p.toSocketAddress()) == pkt.size
            }.getOrDefault(false)
            if (ok && hasEdge) {
                // 队列上限防止异常积压；唤醒 selector 在事件循环内定时补发，绝不使用 sleep。
                while (pendingEdgeResends.size >= 32) pendingEdgeResends.poll()
                pendingEdgeResends.offer(PendingEdgeResend(pkt, nowMs + 12L))
            }
            if (ok && releasedAny && (stateExtra and 0x8000) != 0) {
                stateSyncDueMs[0] = nowMs + 25L
                stateSyncDueMs[1] = nowMs + 85L
                stateSyncDueMs[2] = nowMs + 220L
            }
        }
        if (!ok) return false

        udpInputSentCount.incrementAndGet()
        if (hasEdge || (releasedAny && (stateExtra and 0x8000) != 0)) {
            runCatching { selector?.wakeup() }
        }
        return true
    }

    // ── 收包线程 ─────────────────────────────────────────────────────────
    private fun loop() {
        KernelTune.tuneThread(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY)
        val ch = channel ?: return
        val sel = selector ?: return
        val buf = ByteArray(MAX_DATAGRAM + 64)
        val byteBuf = ByteBuffer.wrap(buf)
        val receiver = Rudp.Receiver(macKey, enableFastMac)
        val sink = ArrayList<Rudp.Assembled>(4)

        var lastPingAt = 0L
        var lastNackAt = 0L
        var lastUdpKfAt = 0L
        var silentRounds = 0
        val control = Rudp.Codec(macKey)
        var ctlSeq = 1L

        try {
            while (running) {
                if (standby) {
                    // TCP 回退待机：零频次心跳/NACK，阻塞在 Selector 等服务端 P2P 恢复探测包并回 PONG。
                    recvDrain(ch, sel, buf, byteBuf, receiver, sink, 500L)
                    sink.clear()
                    continue
                }
                if (needReceiverReset) {
                    needReceiverReset = false
                    receiver.reset()
                    sink.clear()
                    silentRounds = 0
                    lastPingAt = 0L
                    lastNackAt = 0L
                    lastRecvAt = System.currentTimeMillis()
                }
                val now = System.currentTimeMillis()

                // Ping 保活：服务端 6s 收不到就判对端走了。
                if (now - lastPingAt >= PING_INTERVAL_MS) {
                    lastPingAt = now
                    val atMs = System.nanoTime() / 1_000_000
                    val seq = ctlSeq++
                    if (sendTo(
                            control.seal(Rudp.T_PING, 0, seq.toInt(), 0, 0, 0, 0,
                                pingPayload(atMs))
                        )
                    ) {
                        sentPings.incrementAndGet()
                        Rtt.markSent(seq, atMs)
                    }
                }

                val before = lastRecvAt
                val nextNackIn = (NACK_INTERVAL_MS - (now - lastNackAt)).coerceAtLeast(1L)
                var nextInputDue = Long.MAX_VALUE
                pendingEdgeResends.peek()?.let {
                    nextInputDue = minOf(nextInputDue, (it.sendAtMs - now).coerceAtLeast(1L))
                }
                synchronized(udpInputSendLock) {
                    for (due in stateSyncDueMs) {
                        if (due > 0L) {
                            nextInputDue = minOf(nextInputDue, (due - now).coerceAtLeast(1L))
                        }
                    }
                }
                val selectMs = if (nextInputDue != Long.MAX_VALUE) {
                    minOf(SOCK_RECV_TIMEOUT_MS.toLong(), nextNackIn, nextInputDue)
                } else {
                    minOf(SOCK_RECV_TIMEOUT_MS.toLong(), nextNackIn)
                }
                recvDrain(ch, sel, buf, byteBuf, receiver, sink, selectMs)
                if (lastRecvAt != before && lastRecvAt > 0) silentRounds = 0

                // 整帧交付。放到收包之后马上做，别攒 —— 攒一帧就是 +16ms。
                if (running && sink.isNotEmpty()) {
                    deliverSink(sink, receiver)
                }

                // 1) 补发到期的关键边沿输入副本（仅当尚未有更新序号到达服务端时生效，零乱序风险）。
                val edgeNow = System.currentTimeMillis()
                while (true) {
                    val head = pendingEdgeResends.peek() ?: break
                    if (head.sendAtMs > edgeNow) break
                    pendingEdgeResends.poll()
                    sendTo(head.packet)
                }
                // 2) 到期的权威状态对账包（新递增序号 + 最新位图，空载荷，专门治愈丢失的 TOUCH_UP / BUTTON_UP）。
                var syncPkt: ByteArray? = null
                synchronized(udpInputSendLock) {
                    var fire = false
                    for (i in stateSyncDueMs.indices) {
                        val due = stateSyncDueMs[i]
                        if (due in 1L..edgeNow) {
                            stateSyncDueMs[i] = 0L
                            fire = true
                        }
                    }
                    if (fire && (latestInputStateExtra and 0x8000) != 0) {
                        val seq = inputSeq.incrementAndGet()
                        syncPkt = udpInputCodec.seal(
                            type = Rudp.T_INPUT,
                            flags = 0x02,
                            seq = seq,
                            base = 0,
                            frame = 0,
                            index = 0,
                            total = 0,
                            chunk = ByteArray(0),
                            extra = latestInputStateExtra,
                        )
                        // 与发送线程的输入包共用同一把锁完成发号 + 发送，保证到达顺序与 seq 一致。
                        sendTo(syncPkt!!)
                        syncPkt = null
                    }
                }

                // 立即触发 Early NACK（乱序度/帧边界触发），或按周期兜底补发；
                // 若 prune 在此期间因超时跳过损坏帧并解阻后续帧，立即同步通知并交付。
                val afterDrain = System.currentTimeMillis()
                if (afterDrain - lastNackAt >= NACK_INTERVAL_MS || receiver.hasImmediateNack()) {
                    lastNackAt = afterDrain
                    val nackNeedKey = BooleanArray(1)
                    val nacks = receiver.pendingNacks(afterDrain, nackNeedKey, sink)
                    if (nackNeedKey[0]) {
                        droppedFrames.incrementAndGet()
                        onNeedKeyframe()
                        val kfCooldown = maxOf(250L, lastRttMs.coerceAtLeast(0L))
                        if (afterDrain - lastUdpKfAt >= kfCooldown) {
                            lastUdpKfAt = afterDrain
                            sendTo(control.seal(Rudp.T_KEYFRAME, 0, ctlSeq++.toInt(), 0, 0, 0, 0, ByteArray(0)))
                        }
                    }
                    if (running && sink.isNotEmpty()) {
                        deliverSink(sink, receiver)
                    }
                    for (nack in nacks) {
                        if (sendTo(nack)) nackCount.incrementAndGet()
                    }
                }

                val idle = afterDrain - lastRecvAt
                val silentLimit = maxOf(
                    SILENT_LIMIT_MS,
                    lastRttMs.coerceIn(0L, 800L) shl 3,
                ).coerceAtMost(10_000L)
                if (lastRecvAt > 0 && idle > silentLimit) {
                    if (++silentRounds >= 2) {
                        opened = false
                        running = false
                        onLog("UDP ${idle / 1000}s 无数据，判定断线")
                        onLost()
                        return
                    }
                }
            }
        } finally {
            running = false
            selector = null
            runCatching { sel.close() }
        }
    }

    /**
     * 非阻塞排空：用 Selector 等待最多 [waitMs]，醒来后把内核队列里当前
     * 已到达的包一次性非阻塞全部 receive 干净，队列空（receive 返回 null）
     * 立刻返回 —— 0ms 尾等、零 SocketTimeoutException 异常开销。
     */
    private fun recvDrain(
        ch: DatagramChannel,
        sel: Selector,
        buf: ByteArray,
        byteBuf: ByteBuffer,
        receiver: Rudp.Receiver,
        sink: MutableList<Rudp.Assembled>,
        waitMs: Long,
    ) {
        try {
            if (sel.select(waitMs) == 0) return
            sel.selectedKeys().clear()
        } catch (_: Exception) {
            return
        }

        val drainNow = System.currentTimeMillis()
        var guard = 0
        while (guard < MAX_DRAIN_PER_ROUND) {
            byteBuf.clear()
            val src = try {
                ch.receive(byteBuf) as? InetSocketAddress
            } catch (_: Exception) {
                break
            } ?: break
            val len = byteBuf.position()
            guard++
            try {
                handleDatagram(ch, buf, len, src.address, src.port, drainNow, receiver, sink)
            } catch (_: Exception) {
                // 单个畸形包不能打断收包循环
            }
        }
    }

    /** 处理一个已收到的数据报。 */
    private fun handleDatagram(
        ch: DatagramChannel,
        buf: ByteArray,
        len: Int,
        from: InetAddress,
        fromPort: Int,
        nowMs: Long,
        receiver: Rudp.Receiver,
        sink: MutableList<Rudp.Assembled>,
    ) {
        if (len <= 0) return

        // 打洞期间同 socket 发过 STUN 对齐出口：STUN 回包源地址不是对端，必须在 peer 校验前解析，
        // 记录客户端真实外网映射并升级扩展 POKE。
        if (len >= 20 && buf[0] == 0.toByte() && buf[1] == 0x01.toByte()
            && buf[4] == 0x21.toByte() && buf[5] == 0x12.toByte()
            && buf[6] == 0xA4.toByte() && buf[7] == 0x42.toByte()
        ) {
            parseStunResponse(buf, len)?.let { mapped ->
                rememberExternalMapping(mapped)
            }
            return
        }

        // 常规路径只认 peer；在校园网 DNAT-无-SNAT 场景下，入站源地址可能是服务端内网 IP，
        // 而出站 peer 是服务端公网映射 —— 首次验签通过后缓存回包源地址，后续 O(1) 零分配放行。
        val p = peer
        val peerMatched = p != null && p.port == fromPort && sameAddress(p.address, from)
        val asymAddr = verifiedAsymAddr
        val asymMatched = !peerMatched && asymAddr != null && verifiedAsymPort == fromPort && sameAddress(asymAddr, from)

        // 对端还在捅洞，回一个让它也能确认（仅当来源已知或未连通时，避免无关来源干扰）。
        if (len >= POKE.size && startsWith(buf, POKE)) {
            if (peerMatched || asymMatched || !opened) {
                runCatching { ch.send(ByteBuffer.wrap(cachedExtendedPoke), InetSocketAddress(from, fromPort)) }
            }
            return
        }
        if (!startsWith(buf, RUDP_MAGIC)) {
            rejectedDatagrams.incrementAndGet()
            return
        }

        // 单次零分配验签：整条收包热路径只调用 1 次 openInto（原版先后 open + openInto + Receiver.openInto
        // 最多重复验签 3 次！），验签通过后再缓存非对称源并直接喂入 Receiver.feedVerifiedPacket。
        if (len < Rudp.HEADER_LEN + Rudp.MAC_LEN || !punchCodec.openInto(buf, len, inputVerifyPkt)) {
            rejectedDatagrams.incrementAndGet()
            return
        }
        if (!peerMatched && !asymMatched) {
            verifiedAsymAddr = from
            verifiedAsymPort = fromPort
        }
        recvDatagrams.incrementAndGet()

        val pkt = inputVerifyPkt

        // 公网端点收敛：已连通（opened）后锁定第一个成功对端。
        if (!peerMatched) {
            val fromHost = from.hostAddress
            val isPunchedTarget = fromHost != null && "$fromHost:$fromPort" in punchedTargets
            val acceptSwitch = !opened && fromHost != null &&
                (isPunchedTarget || isPublicRoutableIpv4(fromHost))
            if (acceptSwitch) {
                val oldHost = p?.address?.hostAddress ?: ""
                peer = UdpEndpoint(from, fromPort)
                verifiedAsymAddr = from
                verifiedAsymPort = fromPort
                if (oldHost != fromHost || (p?.port ?: -1) != fromPort) {
                    onLog("UDP 对端收敛至 $fromHost:$fromPort")
                }
            }
        }

        if (pkt.type == Rudp.T_PING) {
            // 服务端主动探测（含 TCP 回退后的 P2P 自动恢复探测）：立刻原样回 T_PONG（保留 seq）。
            val pong = punchCodec.seal(
                Rudp.T_PONG, 0, pkt.seq, 0, 0, 0, 0, ByteArray(0),
            )
            runCatching { ch.send(ByteBuffer.wrap(pong), InetSocketAddress(from, fromPort)) }
            if (standby) {
                peer = UdpEndpoint(from, fromPort)
                verifiedAsymAddr = from
                verifiedAsymPort = fromPort
            }
            lastRecvAt = nowMs
            return
        }

        if (standby) {
            // 待机期间只响应服务端探测 PING 与 BYE，不向解码器交付旧 UDP 帧。
            if (pkt.type == Rudp.T_BYE && !serverStopped) {
                serverStopped = true
                opened = false
                running = false
                onLog("收到服务端停止通知（RUDP BYE）")
                onServerStopped()
            }
            return
        }

        if (pkt.type == Rudp.T_PONG) {
            pongCount.incrementAndGet()
            if (punched) heartbeatPongs.incrementAndGet()
            if (!opened) {
                // 收到服务端打洞 PONG（已通过上方单次验签，直接复用 pkt，零二次验签/零对象分配）。
                val replyTag = pkt.seq
                val confirmFlags = if (enableFastMac) Rudp.FLAG_FAST_MAC else 0
                val confirmPing = punchCodec.seal(
                    Rudp.T_PING, confirmFlags, 1, replyTag, 0, 0, 0,
                    pingPayload(System.nanoTime() / 1_000_000),
                )
                val fromHost = from.hostAddress
                if (!punched && fromHost != null) {
                    val srcKey = "$fromHost:$fromPort"
                    if (punchPongLogged.add(srcKey))
                        onLog("收到打洞 PONG：$srcKey")
                }
                if (hasPublicPunchTarget && fromHost != null && isOverlayIpv4(fromHost)) {
                    if (pendingGraceFrom == null) {
                        pendingGraceFrom = from
                        pendingGracePort = fromPort
                        pendingGraceConfirm = confirmPing
                        pendingGraceDeadlineMs = System.currentTimeMillis() + 250L
                    }
                    return
                }
                pendingGraceFrom = null
                pendingGraceConfirm = null
                peer = UdpEndpoint(from, fromPort)
                verifiedAsymAddr = from
                verifiedAsymPort = fromPort
                sendTo(confirmPing)
            }
            if (punched) {
                val seq = pkt.seq.toLong() and 0xFFFFFFFFL
                val rtt = Rtt.markRecv(seq, System.nanoTime() / 1_000_000)
                if (rtt >= 0) {
                    // EWMA 平滑（位移替代 / 4L）
                    lastRttMs = if (lastRttMs <= 0L) rtt else (lastRttMs * 3L + rtt) ushr 2
                    totalRttSum += rtt
                    totalRttN++
                    receiver.updateRtt(rtt)
                }
            }
            opened = true
            lastRecvAt = nowMs
            return
        }

        if (pkt.type == Rudp.T_BYE) {
            if (!serverStopped) {
                serverStopped = true
                opened = false
                running = false
                onLog("收到服务端停止通知（RUDP BYE）")
                onServerStopped()
            }
            return
        }

        opened = true
        lastRecvAt = nowMs

        val needKey = BooleanArray(1)
        val prevCount = sink.size
        receiver.feedVerifiedPacket(pkt, nowMs, needKey, sink)
        if (needKey[0]) {
            droppedFrames.incrementAndGet()
            onNeedKeyframe()
        }
        val added = sink.size - prevCount
        if (added > 0) deliveredFrames.addAndGet(added.toLong())
    }

    /** 虚拟组网 CGNAT 段（100.64.0.0/10，Tailscale 等），用于延迟确认以优先公网直连。 */
    private fun isOverlayIpv4(h: String): Boolean {
        val parts = h.split('.')
        if (parts.size != 4) return false
        val a = parts[0].toIntOrNull() ?: return false
        val b = parts[1].toIntOrNull() ?: return false
        return a == 100 && b in 64..127
    }

    /** 公网可路由 IPv4（非私网/非 CGNAT/非回环），用于 UDP 出站对端安全收敛。 */
    private fun isPublicRoutableIpv4(h: String): Boolean {
        val parts = h.split('.')
        if (parts.size != 4) return false
        val a = parts[0].toIntOrNull() ?: return false
        val b = parts[1].toIntOrNull() ?: return false
        if (a !in 1..223 || a == 10 || a == 127) return false
        if (a == 172 && b in 16..31) return false
        if (a == 192 && b == 168) return false
        if (a == 169 && b == 254) return false
        if (a == 100 && b in 64..127) return false
        return true
    }

    private fun deliverSink(sink: MutableList<Rudp.Assembled>, receiver: Rudp.Receiver) {
        for (f in sink) {
            try {
                onFrame(f.bytes, f.len)
            } catch (e: Exception) {
                onLog("UDP 交付帧失败：${e.javaClass.simpleName} ${e.message ?: ""}")
            }
            receiver.recycle(f)
        }
        sink.clear()
    }

    private fun sendTo(bytes: ByteArray): Boolean {
        val ch = channel ?: return false
        val p = peer ?: return false
        return runCatching {
            ch.send(ByteBuffer.wrap(bytes), p.toSocketAddress()) == bytes.size
        }.getOrDefault(false)
    }

    private fun startsWith(buf: ByteArray, prefix: ByteArray): Boolean {
        if (buf.size < prefix.size) return false
        for (i in prefix.indices) if (buf[i] != prefix[i]) return false
        return true
    }

    /** Inet4Address.equals 直接比内部 32 位 int 字段，零 ByteArray(4) 堆分配（旧 a.address 每包分配 2 次数组）。 */
    private fun sameAddress(a: InetAddress, b: InetAddress): Boolean = a == b

    /**
     * 在当前已绑定的 UDP DatagramChannel 上并行探测客户端自身的多出口公网映射（<=280ms），
     * 并编码为 `"TLP2P" + [ipv4:4][port:2]...` 扩展 POKE，供服务端在校园网 AP 隔离 / DNAT-无-SNAT
     * 下直接向客户端公网出口回包。
     */
    /**
     * 对齐出口：服务端在握手 caps 里告知它自己钉定出口用的 STUN 目标（`stun=ip:port`），
     * 客户端用同一目标首发一次 STUN 把自己的 NAT 出口钉到同一路由出口，然后立刻发 POKE。
     * 不再在客户端硬编码/猜测 STUN 地址和端口；服务端换 STUN 时客户端自动跟随。
     * 不等待 STUN 回包：首发即完成钉定，回包在打洞循环里异步收并升级扩展 POKE。
     */
    private fun prepareExitPoke(ch: DatagramChannel, serverExtIps: Set<String>): ByteArray {
        if (clientExternalsProbed) return cachedExtendedPoke
        val target = serverStunTarget ?: return POKE
        val addr = runCatching { InetAddress.getByName(target.first) }.getOrNull() ?: return POKE
        val tid = ByteArray(12).also { java.security.SecureRandom().nextBytes(it) }
        runCatching {
            ch.send(ByteBuffer.wrap(stunRequest(tid)), InetSocketAddress(addr, target.second))
        }
        onLog("对齐服务端出口：首发服务端同款 STUN ${target.first}:${target.second} 后立即打洞")
        return POKE
    }

    /** 打洞循环收到 STUN 回包时记录真实外网映射，并升级后续 POKE 为带扩展端点的格式。 */
    private fun rememberExternalMapping(mapped: Pair<ByteArray, Int>) {
        synchronized(probedExternals) {
            if (probedExternals.none { it.second == mapped.second && it.first.contentEquals(mapped.first) }) {
                if (probedExternals.size < 8) probedExternals.add(mapped)
                val count = probedExternals.size
                val ext = ByteArray(POKE.size + count * 6)
                System.arraycopy(POKE, 0, ext, 0, POKE.size)
                for (i in 0 until count) {
                    val (ip4, p) = probedExternals[i]
                    val off = POKE.size + i * 6
                    System.arraycopy(ip4, 0, ext, off, 4)
                    ext[off + 4] = ((p ushr 8) and 0xFF).toByte()
                    ext[off + 5] = (p and 0xFF).toByte()
                }
                cachedExtendedPoke = ext
                clientExternalsProbed = true
                val desc = probedExternals.joinToString(" / ") { (ip4, p) ->
                    "${ip4[0].toInt() and 0xFF}.${ip4[1].toInt() and 0xFF}.${ip4[2].toInt() and 0xFF}.${ip4[3].toInt() and 0xFF}:$p"
                }
                onLog("客户端 UDP 公网出口：$desc")
            }
        }
    }
}
