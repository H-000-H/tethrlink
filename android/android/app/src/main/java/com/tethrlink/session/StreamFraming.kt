package com.tethrlink.session

import com.tethrlink.MainActivityV2
import com.tethrlink.net.PeerCoordinate
import com.tethrlink.net.UdpVideoTransport
import com.tethrlink.settings.udpPunchBudgetMs
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import java.io.DataInputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress

internal fun MainActivityV2.parseHostPort(raw: String?): Pair<String, Int>? {
    val s = raw?.trim().orEmpty()
    if (s.isEmpty()) return null
    val idx = s.lastIndexOf(':')
    if (idx <= 0) return s to DEFAULT_SERVER_PORT
    val host = s.substring(0, idx).trim()
    val port = s.substring(idx + 1).trim().toIntOrNull() ?: DEFAULT_SERVER_PORT
    return if (host.isEmpty()) null else host to port
}

/**
 * 从已建立的 TCP 流里读服务端追加的 UDP 坐标行。
 *
 * 服务端的应答是 `magic(6) + w(4) + h(4) + codec(1) + nonce(16)` 共 31
 * 字节，**之后**才可能有 UDP 坐标（`TLPI1|...\n`）。这一行没有长度前缀，
 * 而紧跟其后就是首帧，所以**一个字节都不能多吃** —— 吃掉了主循环的
 * readInt() 就读到错位的长度，直接判流失步。
 *
 * 因此这里绝不"试探性地读一个字节再看"：先用 available() 确认整行
 * 已经在缓冲里，才整段读走。服务端是紧跟着应答写这一行的，正常情况下
 * 调用到这里时它已经到了；没到就说明服务端没追加（老版本 / 仅 TCP），
 * 直接返回 null 让画面走 TCP。
 *
 * 三种收场，都不能丢字节：
 * 1. 等到完整一行 → 按行解析，多读的帧数据存进 pendingStreamHead；
 * 2. 等满 200ms 还是没数据 → 服务端没写坐标，返回 null；
 * 3. 有数据但没换行（行被分段）→ 整块退回 pendingStreamHead，返回 null。
 */
internal fun MainActivityV2.readUdpCoordinate(input: DataInputStream): com.tethrlink.net.PeerCoordinate? {
    return try {
        // 没数据就短暂等一下。**不能直接返回**：服务端的应答和坐标行
        // 是同一次 sendall 发出的，但 TCP 到达时刻由网络决定 —— 读完
        // 那 31 字节时坐标行往往还在路上。直接看 available() 会稳定地
        // 漏掉它（实测就是"服务端明明开了 UDP，客户端却从不尝试"）。
        //
        // 200ms 是上限而不是固定等待：正常情况下第一次 sleep 后就到了，
        // 只有服务端真没写（老版本 / 仅 TCP）时才会等满这 200ms。
        var waited = 0
        while (input.available() <= 0) {
            if (waited >= UDP_COORD_WAIT_MS) return null
            Thread.sleep(10)
            waited += 10
        }
        val avail = input.available()
        if (avail <= 0) return null
        val head = ByteArray(minOf(avail, 256))
        input.readFully(head)
        // 整块读走之后再按行切。如果这一块里没有换行，说明后面紧接的就是
        // 帧数据了 —— 那就只回退到"最后一个换行"，剩下的字节要还回去。
        var nl = -1
        for (i in head.indices) {
            if (head[i] == '\n'.code.toByte()) { nl = i; break }
        }
        if (nl < 0) {
            // ── 分两种「没换行」，绝不能混为一谈 ───────────────────────
            //
            // ★ 这里以前是一刀切：没换行就把整块退回 pendingStreamHead，
            //   让主循环当帧数据去读。后果是**整条流当场失步**：
            //   主循环把 "TLPI" 这 4 个字节读成帧长度 = 0x544C5049
            //   = 1414287433，报
            //     Stream desync: bogus frame length 1414287433
            //   然后断开重连 —— 也就是用户看到的「TCP 模式怎么都连不上、
            //   反复重连」。日志里那一串 Incoming / BUSY 全是它的余波。
            //
            //   ⚠ 判别关键：**开头是不是 "TLPI1"**。
            //     · 是 → 这确实是坐标行，只是被 TCP 分段了。必须**继续等**，
            //           绝不能退回：退回等于把 "TLPI" 喂给 readInt()。
            //     · 否 → 服务端根本没写坐标行（老版本 / 纯 TCP），这一块
            //           就是帧数据，原样退回去，让画面照常走 TCP。
            val startsWithMarker = head.size >= 5 &&
                head[0] == 'T'.code.toByte() && head[1] == 'L'.code.toByte() &&
                head[2] == 'P'.code.toByte() && head[3] == 'I'.code.toByte() &&
                head[4] == '1'.code.toByte()
            if (startsWithMarker) {
                // 坐标行已开头但没收到换行：接着往下读，直到换行或超时。
                val sb = StringBuilder(String(head, Charsets.US_ASCII))
                val deadline = System.currentTimeMillis() + UDP_COORD_WAIT_MS
                while (System.currentTimeMillis() < deadline) {
                    if (input.available() <= 0) { Thread.sleep(5); continue }
                    val b = input.read()
                    if (b < 0) break
                    sb.append(b.toChar())
                    if (b == '\n'.code) {
                        val line = sb.toString().trim()
                        return com.tethrlink.net.PeerCoordinate.parse(line).also {
                            android.util.Log.i("TethrLink",
                                "UDP 坐标行（分段续读）: $line → ${it?.describe() ?: "不认"}")
                        }
                    }
                }
                // 等到超时还没换行 —— 服务端写坏了，当没有坐标，走 TCP。
                // 这一块**不能**退回（开头是 TLPI，退回去必然失步）。
                android.util.Log.w("TethrLink",
                    "UDP 坐标行超时未收到换行（已 ${sb.length} 字节），本次走 TCP")
                return null
            }
            // 不是坐标行 → 这就是帧数据。原样退回，主循环照常读。
            pendingStreamHead = head
            return null
        }
        if (nl + 1 < head.size) {
            // 这一块里还跟着帧数据。JPEG/首次 IDR 有可能和应答挤在同一个
            // TCP 段里，所以这不是异常路径，必须把多读的字节交回主循环。
            pendingStreamHead = head.copyOfRange(nl + 1, head.size)
        }
        val line = String(head, 0, nl, Charsets.US_ASCII).trim()
        com.tethrlink.net.PeerCoordinate.parse(line).also {
            android.util.Log.i("TethrLink", "UDP 坐标行: $line → ${it?.describe() ?: "不认"}")
        }
    } catch (_: java.net.SocketTimeoutException) {
        null
    } catch (e: Exception) {
        android.util.Log.w("TethrLink", "读 UDP 坐标失败：${e.message}")
        null
    }
}

/**
 * 读坐标行时不小心多读的字节（本该是第一个帧的前缀部分）。
 *
 * TCP 没有 pushback，而 JPEG 模式首帧很小、很可能和应答挤在同一个段里，
 * 所以必须显式把多读的那段还回去 —— 主循环每次取帧前先从这里取。
 */
@Volatile internal var pendingStreamHead: ByteArray? = null

/**
 * 从残留字节里取 [want] 个到 `dst`，返回实际取到的数量。
 *
 * **只在残留长度 ≥ want 时才搬** —— 部分搬运会让主循环拿到一个不完整的
 * 长度前缀，后面全靠猜，比直接不管更糟。残留不足时留到下一次调用。
 */
internal fun MainActivityV2.drainPendingHead(dst: ByteArray, want: Int): Int {
    val head = pendingStreamHead ?: return 0
    if (head.size < want) return 0
    System.arraycopy(head, 0, dst, 0, want)
    pendingStreamHead = if (want < head.size) head.copyOfRange(want, head.size) else null
    return want
}

/**
 * 从残留字节开头取最多 [want] 个，返回实际取到的数量。
 * 与 [drainPendingHead] 的区别：允许部分搬运（供流式读取逐段消费）。
 */
internal fun MainActivityV2.takePendingHead(dst: ByteArray, off: Int, want: Int): Int {
    val head = pendingStreamHead ?: return 0
    val n = minOf(want, head.size)
    System.arraycopy(head, 0, dst, off, n)
    pendingStreamHead = if (n < head.size) head.copyOfRange(n, head.size) else null
    return n
}

/**
 * 统一读取：**先消费 pendingStreamHead，再从 socket 读**。
 *
 * 这是修「连上几帧就断、之后一直 BUSY」的根因。握手阶段 readUdpCoordinate
 * 无法知道 TCP 段边界，会把坐标行之后的多余字节（隐私信令 `FF FF FF FF
 * 02 00`、首帧长度前缀、甚至部分载荷）整块塞进 pendingStreamHead。以前只有
 * 帧长度字段从这里取，subtype / value / 载荷全直接走 `input.read()`：
 *   · 帧头从 pending 里读到 0xFFFFFFFF（其实是那条隐私信令）；
 *   · subtype 却从 socket 读到了**下一帧长度的第一个字节 0x00**；
 *   · 客户端当成「服务端已结束会话（subtype=0）」主动断开，tlstream 还占着
 *     会话锁 → 后续重连全吃 BUSY。
 * 所以**每一处**字节读取都必须走这里。
 */
internal fun MainActivityV2.readFullyStream(
    input: DataInputStream,
    dst: ByteArray,
    off: Int,
    len: Int,
    allowInitialTimeout: Boolean = false,
    isActive: () -> Boolean = { true },
    onTimeoutWait: ((Long) -> Unit)? = null,
) {
    var done = 0
    if (pendingStreamHead != null) {
        done += takePendingHead(dst, off, len)
    }
    var lastProgressMs = System.currentTimeMillis()
    while (done < len) {
        if (!isActive()) {
            throw java.util.concurrent.CancellationException("Stream reader cancelled")
        }
        val n = try {
            input.read(dst, off + done, len - done)
        } catch (e: java.net.SocketTimeoutException) {
            // 尚未读到任何字节且调用方要求在帧边界把超时抛回（用于外层静默记档）
            if (done == 0 && allowInitialTimeout) throw e
            val silentMs = System.currentTimeMillis() - lastProgressMs
            onTimeoutWait?.invoke(silentMs)
            // 已读入部分字节（半个长度头或大帧中途）绝不能半途丢弃造成流失步：
            // 在总静默未超 SILENT_FATAL_MS 前持续续读，匹配 AudioPlayer 语义，
            // 彻底消除高延迟中继大帧传输 >3s 误报 SocketTimeoutException: Read timed out。
            if (silentMs > SILENT_FATAL_MS) {
                throw java.net.SocketTimeoutException(
                    "画面中断 ${silentMs / 1000}s 无任何数据（疑似链路半开）")
            }
            continue
        }
        if (n < 0) throw java.io.EOFException("服务端已关闭连接")
        if (n > 0) {
            done += n
            lastProgressMs = System.currentTimeMillis()
        }
    }
}

internal fun MainActivityV2.readIntStream(
    input: DataInputStream,
    isActive: () -> Boolean = { true },
): Int {
    val b = ByteArray(4)
    readFullyStream(
        input, b, 0, 4,
        allowInitialTimeout = true,
        isActive = isActive,
    )
    return ((b[0].toInt() and 0xFF) shl 24) or
        ((b[1].toInt() and 0xFF) shl 16) or
        ((b[2].toInt() and 0xFF) shl 8) or
        (b[3].toInt() and 0xFF)
}

internal fun MainActivityV2.readByteStream(
    input: DataInputStream,
    isActive: () -> Boolean = { true },
): Int {
    val b = ByteArray(1)
    readFullyStream(input, b, 0, 1, allowInitialTimeout = false, isActive = isActive)
    return b[0].toInt() and 0xFF
}

/**
 * 流内重新对齐：顺着字节滑动，找出下一个**看起来像帧头**的位置。
 *
 * 只有 TCP 路径会用到。服务端的帧格式是 `[4B 大端长度][载荷]`，合法长度
 * 落在 `[1, MAX_FRAME_BYTES]`。一旦读到的长度越界（历史事故里出现过
 * 1414287433 这种值），说明两边的字节边界已经对不上了 —— 通常是上一帧
 * 没读完就重连、或者别的写者往同一个 socket 里混了字节。
 *
 * 两种做法：
 *   · 抛异常 → 整条会话断掉、弹「连接失败」、自动重连重来一遍。代价太大，
 *     而且用户看到的是"莫名其妙自己退了"。
 *   · 在这里滑动对齐 → TCP 连接本身是好的，滑到下一个合法帧头就能接着跑。
 *     这里选后者。
 *
 * 滑动的实现是一个**增量**字节缓冲：每次从一个"候选窗口"往后找，找到就
 * 把窗口之前的字节整段丢掉（它已经是垃圾），并把窗口内容留在 [readBuf]
 * 的开头返回 true，调用方下一轮直接 si 从流里读。
 *
 * @param input     TCP 输入流（只读，不关闭）
 * @param readBuf   复用的大缓冲；返回 true 时其前 4 字节是下一帧的长度前缀
 * @return true  = 已对齐，readBuf 前 4 字节可用，调用方 `continue` 重新读帧
 *         false = 滑到 EOF / 连续越界次数超限，这条流没救了
 */
internal fun MainActivityV2.resyncStream(
    input: java.io.InputStream,
    readBuf: ByteArray,
): Boolean {
    // 候选窗口始终占 readBuf 的前 4 字节。先把它填满，再判断。
    // 残留缓冲里可能还有字节（例如控制帧后面的帧头），先消费它。
    var filled = 0
    if (pendingStreamHead != null) {
        filled = takePendingHead(readBuf, 0, 4)
    }
    while (filled < 4) {
        val n = try {
            input.read(readBuf, filled, 4 - filled)
        } catch (_: java.net.SocketTimeoutException) {
            return false   // 连帧头都等不到，交给上层判静默
        }
        if (n <= 0) return false          // EOF：对端真的没了
        filled += n
    }

    var attempts = 0
    while (true) {
        val len = ((readBuf[0].toInt() and 0xFF) shl 24) or
                  ((readBuf[1].toInt() and 0xFF) shl 16) or
                  ((readBuf[2].toInt() and 0xFF) shl 8) or
                  (readBuf[3].toInt() and 0xFF)

        // 控制帧（停止/结束信令）也是合法边界：它出现在流里不是错位，
        // 而是服务端在告诉我们"别等了"。原样交给主循环处理最省事。
        if (len == PAUSE_FRAME_MAGIC) return true
        if (len in 1..MAX_FRAME_BYTES) return true

        // 这个窗口不是帧头，往后滑 1 字节：丢掉最旧的那个字节，
        // 补一个新的进来。整段搬移 3 字节，比申请新数组便宜得多。
        if (attempts++ >= MAX_FRAME_BYTES) return false   // 兜底，理论上到不了
        readBuf[0] = readBuf[1]
        readBuf[1] = readBuf[2]
        readBuf[2] = readBuf[3]
        val got = if (pendingStreamHead != null) takePendingHead(readBuf, 3, 1) else 0
        if (got < 1) {
            val n = try {
                input.read(readBuf, 3, 1)
            } catch (_: java.net.SocketTimeoutException) {
                // 读超时不算错位失败，但也不能在这儿死等 —— 让上层按静默处理。
                return false
            }
            if (n <= 0) return false
        }
    }
}

/**
 * 记录一次「画面停顿」。
 *
 * 以前静默 3 秒就抛异常断连，把上游任何停顿（mutter 重建虚拟屏、
 * 编码器等关键帧、桌面静止时按需出帧）都误报成「连接失败」。现在改成
 * 只记一笔、继续等 —— 但用户仍然需要知道"卡了一下"，所以这里在停顿
 * 跨越 1s / 3s / 10s 这几个档位时各打一行日志（同一档位不重复刷）。
 *
 * 停顿恢复后由调用方把 [stallNotedTier] 归零（见 `onDecodedFrame`）。
 */
internal fun MainActivityV2.noteStall(silentMs: Long) {
    val tier = when {
        silentMs >= 10_000L -> 3
        silentMs >= 3_000L  -> 2
        else                -> 1
    }
    if (tier <= stallNotedTier) return
    stallNotedTier = tier
    logUdp("画面停顿 ${silentMs / 1000}s（继续等待，不断连）")
}

/**
 * 建立 UDP 视频通道。返回 null 表示这条路没通（调用方决定回退还是报错）。
 *
 * 候选端点按"该先试哪个"排：
 *   1. 服务端上报的**内网地址**里与本机同网段的那些（直连，延迟最低）
 *   2. 服务端公网映射（跨网段时才用得上）
 *   3. 兜底：握手连上的那个地址 + 同端口（服务端 UDP 与 TCP 同端口，
 *      这是协议约定 —— 见 server_core 的 probe_udp_socket）
 *
 * 注意**不能**因为"没有公网坐标"就整体放弃：USB 共享 / 同一 Wi-Fi /
 * Tailscale 这些场景服务端压根不需要公网映射。
 */
internal suspend fun MainActivityV2.tryAttachUdp(
    ip: String,
    port: Int,
    coord: com.tethrlink.net.PeerCoordinate?,
    keys: ByteArray,
    onUdpFrame: (ByteArray, Int) -> Unit,
): com.tethrlink.net.UdpVideoTransport? = withContext(Dispatchers.IO) {
    android.util.Log.i("TethrLinkUdp", "tryAttachUdp 进入：ip=$ip port=$port coord=${coord?.describe() ?: "null"}")

    // ★ 服务端没有 UDP 坐标就直接放弃，一个包都别发。
    //
    //   坐标（PeerCoordinate）是服务端开了 UDP 监听才会下发的。没有它
    //   意味着对端**根本没在那个端口上收 UDP**，打洞 100% 是空耗。
    //
    //   这个空耗不是无害的：打洞期间本线程在 Dispatchers.IO 上同步等
    //   recv（1200ms 跨网段 / 2200ms 同网段），而**同一时刻服务端已经
    //   在 TCP 上全速推流**。客户端不读 TCP → 接收窗口被填满
    //   （ss 里 rwnd_limited 到 86.9%、send-q 积压 650KB）→ 服务端写不
    //   出去 → 超过 SILENT_FRAME_LIMIT_MS(3000) 收不到完整帧 → 客户端
    //   判定静默断线 → 重连 → 再打洞 → 再断，表现就是"连上三秒就退"。
    //
    //   所以这里的提前返回是正确性修复，不只是省时间。
    if (coord == null) {
        logUdp("服务端未返回 UDP 坐标（未启用 UDP 通道）→ 直接走 TCP")
        android.util.Log.i("TethrLinkUdp", "coord=null，服务端未启用 UDP 通道")
        return@withContext null
    }

    val candidates = ArrayList<com.tethrlink.net.UdpEndpoint>(4)

    fun add(host: String?, portNo: Int) {
        if (host.isNullOrBlank() || portNo !in 1..65535) return
        val addr = runCatching { java.net.InetAddress.getByName(host) }.getOrNull() ?: return
        val ep = com.tethrlink.net.UdpEndpoint(addr, portNo)
        if (candidates.none { it.port == ep.port && it.address == ep.address }) {
            candidates.add(ep)
        }
    }

    if (coord != null) {
        // 不再把跨子网的服务端网卡地址直接丢弃：很多可互通网段（USB/有线跨 VLAN/直连热点）
        // 都不同子网但能直接互发 UDP，统一交给下面的排序循环逐个自适应尝试。
        for (a in coord.localAddrs) {
            val addr = runCatching { java.net.InetAddress.getByName(a) }.getOrNull() ?: continue
            if (addr.isLinkLocalAddress) continue
            if (addr.isLoopbackAddress && ip != "127.0.0.1") continue
            add(a, if (coord.localPort > 0) coord.localPort else port)
        }
        for ((extIp, extPort) in coord.allExternals()) {
            add(extIp, extPort)
        }
        logUdp("服务端 UDP 坐标：${coord.describe()}；候选=${candidates.size} 个")
    } else {
        logUdp("服务端未返回 UDP 坐标")
    }
    // 兜底始终保留：坐标解析失败 / 全是外网地址时，直连地址往往是对的。
    add(ip, port)

    val handshakeIsOverlay = com.tethrlink.ui.isTailscaleAddress(ip) ||
        com.tethrlink.isLocalVpnOverlayPeer(ip)
    val externalSet = coord?.allExternals()?.map { "${it.first}:${it.second}" }?.toSet() ?: emptySet()

    // **候选排序**：
    //  - 本地直连（USB/Wi-Fi）：握手同网段地址排 0（零 STUN 延迟）。
    //  - 虚拟组网（Tailscale / EasyTier / ZeroTier 等）：
    //      0 = 非 VPN 同网段物理局域网（2ms 家庭 Wi-Fi，上限 250ms）
    //      1 = 服务端公网/跨出口 P2P（校园网跨出口 15ms 直连，绕过 VPN 中继，单次上限 450ms）
    //      2 = VPN 握手地址（如 10.126.126.1 / 100.89.x.x，稳定兜底）
    // 记忆该服务端上一次真正打通的 UDP 候选（IP:端口），优先放入对应批次并行探测。
    val udpPrefs = getSharedPreferences("tethrlink_udp_adaptive", android.content.Context.MODE_PRIVATE)
    val lastGoodKey = udpPrefs.getString("last_good_" + ip, null)

    // 按网络层次分批并行打洞：物理同网段直连 → 非 VPN 路径（含所有公网/跨出口映射，
    // 一次 STUN 探测后并行 POKE，谁先通走谁）→ VPN/虚拟组网兜底。
    // 校园网出口变化时服务端会下发新的一组 STUN 映射，并行探测无需改代码即可自适应。
    fun isOverlayEndpoint(ep: com.tethrlink.net.UdpEndpoint): Boolean {
        val host = ep.address.hostAddress ?: ""
        val b = ep.address.address
        val cgnat = b.size == 4 && (b[0].toInt() and 0xFF) == 100 && (b[1].toInt() and 0xFF) in 64..127
        return cgnat || com.tethrlink.isLocalVpnOverlayPeer(host)
    }
    val physicalDirect = ArrayList<com.tethrlink.net.UdpEndpoint>()
    val wideBatch = ArrayList<com.tethrlink.net.UdpEndpoint>()
    val overlayBatch = ArrayList<com.tethrlink.net.UdpEndpoint>()
    for (ep in candidates) {
        val host = ep.address.hostAddress ?: ""
        val overlay = isOverlayEndpoint(ep)
        val sameSubnet = com.tethrlink.net.NetScope.isSameSubnet(ep.address)
        val key = "$host:${ep.port}"
        val ep2 = ep
        when {
            overlay -> overlayBatch.add(ep2)
            sameSubnet && !(host == ip && ep.port == port && handshakeIsOverlay) -> physicalDirect.add(ep2)
            else -> wideBatch.add(ep2)
        }
        if (key == lastGoodKey) {
            logUdp("上次打通的 UDP 端点：$key")
        }
    }
    fun ordered(list: MutableList<com.tethrlink.net.UdpEndpoint>) {
        list.sortBy { ep ->
            val key = "${ep.address.hostAddress}:${ep.port}"
            when {
                key == lastGoodKey -> 0
                key in externalSet -> 1   // 服务端 STUN 公网映射优先于其他私网网卡
                else -> 2
            }
        }
    }
    ordered(physicalDirect)
    ordered(wideBatch)
    ordered(overlayBatch)
    logUdp("候选分批：直连=${physicalDirect.joinToString(" / ")}；公网/跨出口=${wideBatch.joinToString(" / ")}；组网兜底=${overlayBatch.joinToString(" / ")}")
    if (externalSet.isNotEmpty()) logUdp("服务端公网出口候选：$externalSet")

    if (candidates.isEmpty()) {
        logUdp("没有可用的 UDP 端点，改用 TCP")
        return@withContext null
    }

    var attached: com.tethrlink.net.UdpVideoTransport? = null
    // 整个打洞过程的**总**时限：多出口并行打洞后不再按候选串行累加，
    // 2.6~3.2s 覆盖一次 STUN 探测 + 各层次并行 POKE + VPN 兜底。
    val baseBudget = udpPunchBudgetMs(ip)
    val budget = if (handshakeIsOverlay) maxOf(baseBudget, 3200L) else minOf(3200L, maxOf(baseBudget, 2600L))
    val punchDeadline = System.currentTimeMillis() + budget
    logUdp("打洞总预算 ${budget}ms")

    // 复用同一个 UdpVideoTransport（同一个已绑定本地端口）：STUN 只测一次，
    // 后续所有公网/跨出口候选共享同一个 NAT 端口映射，极大加快打洞速度。
    val transport = com.tethrlink.net.UdpVideoTransport(
        macKey = keys,
        onFrame = onUdpFrame,
        onNeedKeyframe = {
            udpKeyframeWaits.incrementAndGet()
            activeDecoder?.onFrameDropped()
            requestKeyframeIfNeeded()
        },
        onLog = { line -> logUdp(line) },
        onLost = {
            logUdp("UDP 通道已断开，等待重连")
            udpLost = true
            udpLostAtMs = System.currentTimeMillis()
        },
        onServerStopped = {
            logUdp("UDP 收到服务端停止（BYE）")
        },
        enableFastMac = coord.fastMac,
        serverStunTarget = coord.serverStunTarget,
    )

    suspend fun tryBatch(
        label: String,
        batch: List<com.tethrlink.net.UdpEndpoint>,
        capMs: Long,
        allowExtendedPoke: Boolean,
    ): Boolean {
        if (batch.isEmpty()) return false
        val left = punchDeadline - System.currentTimeMillis()
        if (left <= 180) return false
        logUdp("并行尝试 $label（${batch.size} 个）：${batch.joinToString(" / ")}")
        val timeout = minOf(capMs, left).toInt()
        if (!transport.punchMany(batch, timeout, allowExtendedPoke)) {
            logUdp("$label 未通")
            return false
        }
        val win = transport.peerEndpoint
        val key = if (win != null) "${win.address.hostAddress}:${win.port}" else ""
        if (key.isNotEmpty()) udpPrefs.edit().putString("last_good_" + ip, key).apply()
        transport.start()
        attached = transport
        return true
    }

    // 1) 物理同网段直连（无需 STUN，最快）：
    if (!tryBatch("物理直连", physicalDirect, 320L, allowExtendedPoke = false)) {
        if (handshakeIsOverlay) {
            // 通过 Tailscale/虚拟组网握手时，公网映射常因对称 NAT/多出口不可达；
            // 若先串行等公网 1 秒再试组网地址，高延迟中继下 POKE 会晚于服务端 2.6 秒
            // 窗口，导致“未收到 POKE”直接回落 TCP。这里把公网和组网候选一次性
            // 并行发 POKE：公网能直连时仍优先由更快的公网 PONG 胜出，否则组网 UDP
            // 也能在窗口内及时完成确认。
            val merged = LinkedHashSet<com.tethrlink.net.UdpEndpoint>()
            merged.addAll(wideBatch)
            merged.addAll(overlayBatch)
            tryBatch("公网+组网并行", merged.toList(), 2400L, allowExtendedPoke = true)
        } else {
            // 2) 非 VPN 全量并行（服务端多出口公网映射 + 其他网卡），一次 STUN 探测后同时打洞：
            if (!tryBatch("公网/跨出口 P2P", wideBatch, 1000L, allowExtendedPoke = true)) {
                // 3) VPN/虚拟组网握手地址兜底（无需公网映射）：
                tryBatch("组网兜底", overlayBatch, 900L, allowExtendedPoke = false)
            }
        }
    }
    if (attached == null) {
        logUdp("UDP 打洞全部未通，改用 TCP")
        transport.stop()
    }
    attached
}

/**
 * 从**任意线程**记一行日志：既进 logcat，也投递到界面的日志面板。
 *
 * `appendLog` 直接写 `logState`（Compose 的 MutableState），只能在主线程
 * 调。UDP 打洞全在 `Dispatchers.IO`、收包回调在 DatagramSocket 自己的
 * 线程上，之前这些地方直接调用 appendLog —— 跨线程写 MutableState 会让
 * Compose 在快照冲突里**死等**，表现极其迷惑：打洞看起来"启动了但一行
 * 日志都没有"，界面卡住，而 logcat 里也看不到任何线索（因为这行代码
 * 自己就没跑完）。
 */
internal fun MainActivityV2.logUdp(line: String) {
    android.util.Log.i("TethrLinkUdp", line)
    inputHandler.post {
        // 会话可能已经换了一代，别把上一代的日志写进新会话的面板。
        if (!isFinishing && !isDestroyed) appendLog(line)
    }
}

