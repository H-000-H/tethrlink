package com.tethrlink.session

import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.net.Uri
import android.os.Build
import android.os.SystemClock
import android.util.Base64
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewConfiguration
import android.widget.Toast
import com.tethrlink.CodecCaps
import com.tethrlink.MainActivityV2
import com.tethrlink.StreamDecoder
import com.tethrlink.connect.showConnectionState
import com.tethrlink.connect.queryConnectFor
import com.tethrlink.connect.showStreamingScreen
import com.tethrlink.connect.startDiscoveryListener
import com.tethrlink.connect.startSshConnectLoop
import com.tethrlink.connect.startStateLoop
import com.tethrlink.connectFromHex
import com.tethrlink.enqueueDiscreteInputFrames
import com.tethrlink.input.AudioPlayer
import com.tethrlink.input.FrameCrypto
import com.tethrlink.input.GestureInterpreter
import com.tethrlink.input.InputCodec
import com.tethrlink.input.OpusDecoder
import com.tethrlink.input.PairingStore
import com.tethrlink.input.applyLongPressActions
import com.tethrlink.input.cancelActiveNativeTouches
import com.tethrlink.input.cancelTouchPointerGesture
import com.tethrlink.input.resetInputStateForNewSession
import com.tethrlink.linkLabelFor
import com.tethrlink.lockToLandscape
import com.tethrlink.sendPrivacy
import com.tethrlink.unlockOrientation
import com.tethrlink.net.ClipboardSync
import com.tethrlink.net.HelloMessage
import com.tethrlink.net.KernelTune
import com.tethrlink.net.UdpVideoTransport
import com.tethrlink.settings.applyKeepScreenOn
import com.tethrlink.settings.applyRefreshRateHint
import com.tethrlink.settings.addrFor
import com.tethrlink.settings.applySurfaceFrameRate
import com.tethrlink.settings.currentRefreshHz
import com.tethrlink.settings.panelMaxRefresh
import com.tethrlink.settings.prefs
import com.tethrlink.settings.userWantsFps
import com.tethrlink.settings.boolFor
import com.tethrlink.settings.reapplySurfaceScaling
import com.tethrlink.settings.requestedAdapt
import com.tethrlink.settings.requestedAdaptFloor
import com.tethrlink.settings.requestedBitrate
import com.tethrlink.settings.requestedCodec
import com.tethrlink.settings.requestedEncAlg
import com.tethrlink.input.syncMouseLockButton
import com.tethrlink.settings.requestedFps
import com.tethrlink.settings.requestedMirror
import com.tethrlink.settings.requestedResolution
import com.tethrlink.settings.requestedTouchMode
import com.tethrlink.settings.requestedTransport
import com.tethrlink.settings.saveCodec
import com.tethrlink.settings.savedMode
import com.tethrlink.settings.udpPunchBudgetMs
import com.tethrlink.ui.ConnectionState
import com.tethrlink.ui.hideFailBanner
import com.tethrlink.ui.showConnectFailureDialog
import com.tethrlink.ui.showFailBanner
import com.tethrlink.ui.showTailscaleFailureDialog
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.DataInputStream
import java.net.InetSocketAddress
import java.net.Socket

internal fun MainActivityV2.startStreaming(ip: String, port: Int, busyRetries: Int = 5) {
    val act = this
    // 走到这里说明确实是"要连"，包括用户手点连接。清掉上次服务端暂停
    // 留下的抑制标志，否则连上了还会被它挡着自动重连。
    serverPaused = false
    // **同一时刻只允许一个连接尝试在跑。**
    //
    // 这条守卫是必须的，不是保险。实测在一个连不上的地址上（校园网
    // AP 隔离，TCP EHOSTUNREACH）会出现**四个线程同时 connecting**：
    // 广播每 2s 来一条 → 每条都调一次 startStreaming → 而一次失败要
    // 5s 才超时。于是 5s 内能叠 2~3 个，加上 watchdog 的重连，雪球越滚
    // 越大，日志里满屏都是 connecting / stream failed，界面永远在闪。
    //
    // 用 compareAndSet 而不是 read-then-write：这几个调用点分散在
    // 发现协程、watchdog、UI 回调里，普通 bool 判断在两两之间都有
    // 竞态窗口。
    if (!connecting.compareAndSet(false, true)) {
        // 已有连接在跑（常见于旧地址 5 秒超时期间用户切换到另一台设备）：
        // 不能把新目标直接丢掉，否则旧地址失败后仍停在错误的连接上。
        // 记下最新请求，旧尝试收尾后立即改连新目标。
        pendingConnect = ip to port
        android.util.Log.i("TethrLink",
            "已有连接在进行中，排队等待改连 $ip:$port")
        return
    }
    // 新一轮连接开始，上一轮的失败提示条先收掉（成功会再收一次，幂等）
    hideFailBanner()
    // 没配对就别连：密钥为空时握手必然失败，表现为"连上立刻断"，
    // 对用户毫无信息量。直接引导去扫码。
    if (sessionPsk().isEmpty()) {
        // 这里**不能**自动拉起扫码：扫码界面打不开（无相机/权限被拒）时
        // 会变成"连接 → 弹扫码 → 立即返回 → 再连接"的死循环。
        // 只提示，由用户自己在设置页点「扫描电脑上的配对二维码」。
        connecting.set(false)
        appendLog("尚未配对：请到设置页点「扫描电脑上的配对二维码」")
        android.widget.Toast.makeText(
            act, "请先扫码配对", android.widget.Toast.LENGTH_LONG
        ).show()
        return
    }
    // 用户点了连接 → 放弃正在跑的测速，直接进入投屏。
    measureJob?.cancel()
    measureJob = null
    measureStatusState.value = null
    // 新会话开始：递增代次，让上一代的 watchdog / 重连逻辑全部失效。
    // 必须在这里（而不是建完 socket 之后）：否则上一代 watchdog 在
    // 我们建立连接的这几百毫秒里仍会判断"已断开"并抢先重连。
    streamGeneration.incrementAndGet()
    /**
 * **新会话必须把「最近收到帧的时刻」归零**。
 * watchdog 的判据是 `lastFrameAtMs > 0 && idle > 8000` —— 它拿当前时刻
 * 减这个值算"多久没画面"。上一会话（尤其走 UDP 时）留下的旧值可能是
 * 几秒甚至几分钟前，新会话刚连上、首帧还在路上，watchdog 一看
 * `idle` 已经 > 8000 就判死 → 3 秒后 cancel 会话、关 socket。
 *
 * 实测就是「UDP 打洞成功、隧道也建了，但 1.7 秒后客户端自己断」：
 * 服务端日志 `桥侧会话已结束`，客户端 `frames=0` + `JobCancellationException`。
 * 以前只在 UDP onLost 里归零（见下面那个回调），覆盖不到"正常换会话"。
 */
    lastFrameAtMs = 0L
    // 新会话：上一轮 UDP 断线的残留标志必须清掉，否则 watchdog 一进来
    // 就判 dead，刚连上就被自己踹下去。
    udpLost = false
    // 已有连接在跑就先彻底断掉，避免两个 job 抢同一个状态位
    if (streaming && streamJob?.isActive == true) {
        try { activeSocket?.close() } catch (_: Exception) {}
        streamJob?.cancel()
    }
    listenJob?.cancel()
    // ★ 连上之前就停掉"USB 状态机"，否则串流期间它还在每秒判定一次。
    //
    // `startStateLoop()` 里那个循环只做一件事：看平板有没有插线、有没有
    // 开 USB 共享，然后决定显示 Scanning / TetherOff / NoUsb。而
    // `showConnectionState()` 会 `surfaceView.visibility = GONE` ——
    // 也就是说**拔线的那一刻画面会被换成连接页**。
    //
    // 原来的位置只取消了 listenJob，于是"插着 USB 投屏 → 拔线"
    // 表现为"串流被强行退出"，用户完全看不出这是 UI 状态机的副作用。
    // 会话本来就走网络，物理线拔不拔跟画面该不该停没有关系：真断了
    // 由看门狗按帧超时处理。
    stateJob?.cancel()
    stateJob = null
    // 先把面板切到目标刷新率。注意：ROM 可能拒绝（实测 144Hz 请求被拒，
    // 面板仍停在 120Hz），所以真正请求的帧率要等切换动作落地后按**实际**
    // 刷新率再定，否则会推 144fps 进 120Hz 面板 —— 多出来的帧被不规则
    // 丢弃，比 120fps 更卡。
    effectiveFps = 0
    applyRefreshRateHint(userWantsFps())
    // Set synchronously, before the job exists, so a discovery listener
    // can never observe "not streaming" in the window between launching
    // this coroutine and it actually starting.
    streaming = true
    // 看门狗：连接期间定时检查画面是否还在流动。
    // Tailscale 会定时重新协商密钥、手机切网络、息屏都会让 TCP 静默失效
    // —— 这种"假连接"不会抛异常，只能靠超时发现。
    watchdogJob?.cancel()
    watchdogJob = ioScope.launch {
        // 重连退避计数。原来的写法把 `var tries` 放在循环外、每次触发
        // 重连就 break，于是 tries 恒为 1，"连续失败 3 次才放弃" 那段
        // 判断永远走不到 —— 实际上第一次断就会立刻重连，也不再重试。
        var tries = 0
        // 只在“这一代会话仍然是最新的一代”时才做判断：重连会递增
        // streamGeneration，旧 watchdog 发现代次变了就自己退场，否则
        // 两代会互相抢着关 socket、抢着重连。
        val myGeneration = streamGeneration.get()
        while (isActive && streamGeneration.get() == myGeneration) {
            delay(3000)
            if (streamGeneration.get() != myGeneration) break

            // 断链有两种表现，都要兜住：
            //   a) 读循环抛异常 → 走 finally，streaming 被置 false；
            //   b) TCP 静默失效（Tailscale 重新协商密钥、手机切网络、
            //      息屏）→ 读线程卡在 readInt() 上，streaming 仍是 true。
            // 原来的条件是 `isActive && streaming`，断链后 streaming
            // 已经是 false，watchdog 立刻退出 —— 于是“断了就永远停在
            // 连接页，必须手动点开始镜像”。这正是用户反馈的现象。
            val nowMs = System.currentTimeMillis()
            val idle = nowMs - lastFrameAtMs
            // UDP 通道在场时给更长的静默宽限（20s）：UDP 静默后服务端要等
            // 约 6~8s 心跳超时才会发 subtype=3 控制帧把视频切回 TCP，若
            // 还按 8s 判死，回退还没发生会话就被 watchdog 掐掉重连了。
            // 切回 TCP 后 udpTransport 为 null，恢复 8s 标准阈值。
            val udpAttached = udpTransport != null
            val stallLimit = if (udpAttached) SILENT_FATAL_MS else 8000L
            val dead = !streaming ||
                (lastFrameAtMs > 0 && idle > stallLimit) ||
                (!udpAttached && udpLost)
            if (!dead) continue

            val reason = if (!streaming) "连接已断开"
                else if (!udpAttached && udpLost) "UDP 通道已断开"
                else "画面 ${idle / 1000}s 无更新"

            // 自动重连开关（默认**关**）。
            //
            // 为什么要有这个开关：watchdog 就算检测到断链，也不一定
            // 应该自己重连。实测最难受的两种情况：
            //   1. 服务端在跑但端口换了（撞端口会静默退到 51139），
            //      客户端每 3 秒重连一次、永远失败，日志刷屏还抢焦点；
            //   2. 用户主动息屏 / 切走，回来时发现自己被"重连"了，
            //      甚至覆盖了他手动选的服务器。
            // 所以默认交给用户手动点，需要无人值守的场景再自行打开。
            if (!prefs().getBoolean("auto_reconnect", false)) {
                appendLog("$reason（自动重连已关闭，请手动重连）")
                // **不能只写日志**：诊断页要用户自己点进去翻，投屏页看起来
                // 只是"画面冻住了"。在顶部挂常驻提示条（带重试），让用户
                // 一眼看到断了 + 一键重连。用 Main 线程（UI）。
                withContext(Dispatchers.Main) {
                    showFailBanner(
                        "$reason（自动重连已关闭，点「重试」手动重连）",
                        lastKnownIp ?: "", lastKnownPort,
                    )
                }
                // 判定断链后必须**主动关 socket 并 cancel 读循环**。
                // 原来这里只置 streaming=false 就 break：读循环仍卡在
                // readIntStream 里，要等 SILENT_FATAL_MS(20s) 才抛错；
                // 服务端 tlstream 也因此要等 20s 写超时才退出 —— 这段
                // 时间会话锁不放，平板每次重连都吃 BUSY（01:21 实测
                // 连续 211 次，拖了 40 秒）。
                runCatching { activeSocket?.close() }
                activeSocket = null
                streamJob?.cancel()
                streamJob = null
                streaming = false
                break
            }

            appendLog("$reason，自动重连…")
            val h  = lastKnownIp
            val pt = lastKnownPort
            if (h != null && discoveryAddrBlocked != "$h:$pt") {
                autoReconnecting = true
                withContext(Dispatchers.Main) {
                    showFailBanner("连接波动，正在后台重连…", h, pt)
                }
            } else {
                autoReconnecting = false
            }

            // 先把这一代彻底收干净：关 socket 让读循环抛错退出，
            // 再 cancel job 兜底（和断开按钮同一条清理路径）。
            runCatching { activeSocket?.close() }
            activeSocket = null
            streamJob?.cancel()
            streamJob = null
            streaming = false

            if (h == null) {
                autoReconnecting = false
                appendLog("没有可重连的服务器地址，请手动连接")
                withContext(Dispatchers.Main) {
                    showFailBanner("没有可重连的服务器地址，请手动连接", "", 0)
                }
                streaming = false
                connecting.set(false)
                break
            }
            // **拉黑的地址不再自动重连。**
            //
            // 这里是"发现→连上→断开→重新发现"这个死循环的真正动力源：
            // 每次失败都无条件回到 `lastKnownIp` 再撞一次。而校园网/
            // 公司网的 AP 客户端隔离会让 UDP 广播穿过去、TCP 却
            // EHOSTUNREACH —— 于是这个地址永远连不上，循环永不停。
            //
            // 到阈值后停在这个状态等用户处理（手填地址 / 换网络 /
            // 走 Tailscale），而不是继续机械重试。`streaming` 必须显式
            // 清掉，否则界面还停在投屏页、发现流程也起不来。
            if (discoveryAddrBlocked == "$h:$pt") {
                autoReconnecting = false
                appendLog("$h:$pt 暂时连不上，已停止自动重连（可手填地址或换网络）")
                withContext(Dispatchers.Main) {
                    showFailBanner("$h:$pt 暂时连不上，已停止自动重连（可手填地址或换网络）", h, pt)
                }
                streaming = false
                connecting.set(false)
                // 光清标志不够：watchdog 是跳出投屏界面的最后一环时，
                // 用户还盯着冻结的最后一帧。显式把界面交还连接页。
                withContext(Dispatchers.Main) {
                    unlockOrientation()
                    applyRefreshRateHint(0)
                    surfaceView.visibility   = View.GONE
                    hideFpsPill()
                    streamOverlay.visibility = View.GONE
                    composeUiContainer.visibility = View.VISIBLE
                }
                break
            }
            // 逐次退避：1s → 2s → 4s，最多 8s。网络刚断时立刻重连
            // 往往也是失败的，硬撞只会刷屏。
            val backoff = (1000L shl minOf(tries, 3)).coerceAtMost(8000L)
            tries++
            delay(backoff)
            if (streamGeneration.get() != myGeneration) break
            // 重连前放开闸门。正常情况下旧会话的 finally 已经放过了，
            // 但 watchdog 与 streamJob 的 finally 谁先跑并不保证 ——
            // 幂等地再清一次，避免"断线后永远重连不上"。
            connecting.set(false)
            withContext(Dispatchers.Main) { startStreaming(h, pt) }
            // 新会话已经接手，这一代 watchdog 的使命结束。
            break
        }
    }

    streamJob = ioScope.launch {
        // 移除旧版阻塞建连的 350ms 空等：effectiveFps 按面板最高档位夹紧，不依赖切换后的瞬时刷新率。
        panelActualHz = currentRefreshHz()
        effectiveFps = minOf(userWantsFps(), panelMaxRefresh())
        if (effectiveFps < userWantsFps()) {
            android.util.Log.i("TethrLink",
                "面板实际 ${panelActualHz}Hz，低于请求 ${userWantsFps()} → 本次按 ${effectiveFps}fps 推流")
        }
        // True when this attempt has handed the session over to another
        // startStreaming call (the busy-retry below). The teardown must
        // then leave `streaming` alone and not restart discovery, or it
        // would tear down the very attempt it just spawned.
        var handedOff = false
        // Hoisted so the teardown can reach them on the failure paths
        // too. The render loop in particular used to be cancelled only
        // after a clean exit from the read loop, so any stream error
        // left it spinning on the main thread for the life of the app —
        // and because it tested `streamJob?.isActive`, which points at
        // whichever job is *current*, each reconnect revived every
        // orphan rather than letting it stop.
        var renderJob: Job? = null
        var jpegChannel: kotlinx.coroutines.channels.Channel<android.graphics.Bitmap>? = null
        // 解码器同样提到外层：异常退出（EOF / 读超时 / 协议失步）时
        // 原来会跳过循环之后那句 decoder.release()，MediaCodec 实例
        // 就这样泄漏。泄漏几个之后下一次连接 configure 直接失败，
        // 日志只有一行空消息的 "Setup failed:"，画面停在上一帧 ——
        // 表现就是"断线后重连不上、界面卡在最后一帧"。
        var decoder: StreamDecoder? = null
        // 提到 try 外面：原来 `val socket` 在 try 里，finally 访问不到，
        // 于是**任何异常 / 取消路径都不会关这个 socket**（正常退出路径的
        // socket.close() 只在 try 尾部那一段）。结果：会话异常结束时旧
        // 视频连接还挂在服务端 tlstream 手里，服务端要等 20s 写超时才能
        // 放会话锁 —— 期间平板所有重连全吃 BUSY（01:21 实测连续 211 次，
        // 拖了 40 秒）。finally 里保证关掉是唯一的兜底。
        var socket: Socket? = null
        try {
            socket = Socket()
            // Nagle 必须关：输入事件是几十字节的小包，Java socket 默认
            // 开 Nagle 会攒到 40ms 甚至等 ACK 才发，触摸/鼠标手感直接
            // 变成"发涩"。服务端早已设了 TCP_NODELAY，客户端这边一直
            // 漏着。
            val s = socket
            s.tcpNoDelay = true
            // 断开时尽快回收，避免半开连接占着线程。
            s.keepAlive = true
            // DSCP CS4 (0x80) 优先队列（输入控制 + TCP 视频回退）。
            runCatching { s.trafficClass = 0x80 }

            // 三路极限并行扇出：TCP 三次握手 + UDP 8767 指纹查询 + 握手前 STUN（同网段/USB 免 STUN），
            // 把原先 350ms + TCP + FP + STUN 串行瀑布压成 max(TCP, FP, STUN)，建连速度提升 3~6 倍！
            val targetAddrObj = runCatching { java.net.InetAddress.getByName(ip) }.getOrNull()
            val needPreStun = requestedTransport() != TRANSPORT_TCP_ONLY &&
                (targetAddrObj == null || !com.tethrlink.net.NetScope.isSameSubnet(targetAddrObj)) &&
                ip != "127.0.0.1"

            val (learned, preProbe) = coroutineScope {
                val fpDeferred = async(Dispatchers.IO) { queryConnectFor(ip, timeoutMs = 800) }
                val stunDeferred = if (needPreStun) {
                    async(Dispatchers.IO) {
                        com.tethrlink.net.UdpVideoTransport.probeOwnPublicEndpoint()
                    }
                } else null

                android.util.Log.i("TethrLink", "connecting to $ip:$port …")
                val connectTarget = if (targetAddrObj != null) {
                    InetSocketAddress(targetAddrObj, port)
                } else {
                    InetSocketAddress(ip, port)
                }
                s.connect(connectTarget, CONNECT_TIMEOUT_MS)
                android.util.Log.i("TethrLink", "TCP connected to $ip:$port")

                val fpRes = fpDeferred.await()
                val stunRes = stunDeferred?.await()
                fpRes to stunRes
            }
            activeSocket = s
            val input = DataInputStream(s.getInputStream())

            val deviceName = android.os.Build.MODEL.toByteArray()
            val (screenW, screenH) =
                if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
                    windowManager.currentWindowMetrics.bounds.let { it.width() to it.height() }
                } else {
                    @Suppress("DEPRECATION")
                    val dm = android.util.DisplayMetrics()
                        .also { windowManager.defaultDisplay.getRealMetrics(it) }
                    dm.widthPixels to dm.heightPixels
                }
            val screenDims = java.nio.ByteBuffer.allocate(8)
                .putInt(screenW).putInt(screenH).array()

            val outStream = s.getOutputStream()
            val (reqW, reqH) = requestedResolution(screenW, screenH)
            val clientNonce = ByteArray(16).also { java.security.SecureRandom().nextBytes(it) }

            val expectConnectHex: String = if (learned != null &&
                learned.length == InputCodec.CONNECT_LEN * 2) {
                if (learned != (prefs().getString("connect_$ip", "") ?: "")) {
                    prefs().edit().putString("connect_$ip", learned).apply()
                    appendLog("已从 $ip 更新机器指纹（旧缓存已刷新）")
                }
                learned
            } else {
                prefs().getString("connect_$ip", "") ?: ""
            }
            if (expectConnectHex.length != InputCodec.CONNECT_LEN * 2) {
                throw Exception(
                    "取不到 $ip 的机器指纹（UDP $FINGERPRINT_PORT 无应答）：" +
                    "确认服务端已升级，且防火墙没有拦这个端口",
                )
            }
            val expectConnect = connectFromHex(expectConnectHex)
            val codecSupport = CodecCaps.probeHardware()
            val advertisedExtraCaps = CodecCaps.toCapsBits(codecSupport)
            lastAdvertisedExtraCaps = advertisedExtraCaps
            android.util.Log.i(
                "TethrLink",
                "硬件解码能力探针: ${codecSupport.describe()} (caps=0x${advertisedExtraCaps.toString(16)})",
            )
            var prejoinedUdpPort = 0
            var publicEndpoints: List<Pair<ByteArray, Int>> = emptyList()
            if (preProbe != null) {
                prejoinedUdpPort = preProbe.localPort
                publicEndpoints = preProbe.endpoints
                val desc = preProbe.endpoints.joinToString(" / ") { (ip4, p) ->
                    ip4.joinToString(".") { (it.toInt() and 0xFF).toString() } + ":$p"
                }
                android.util.Log.i(
                    "TethrLinkUdp",
                    "握手前 STUN 公网端点：$desc localUdp=$prejoinedUdpPort",
                )
            }
            outStream.write(HelloMessage.build(MAGIC_HELLO, DEVICE_ID, screenDims, deviceName, InputCodec.extBlock(
                fps          = requestedFps(),
                mirror       = requestedMirror(),
                // 自适应开时，这个字段带的是**底线**而不是固定码率：
                // 服务端据此把降档阶梯的下限裁掉（协议见 extBlock 的注释）
                bitrateKbps  = if (requestedAdapt()) requestedAdaptFloor()
                               else requestedBitrate(),
                adaptNetwork = requestedAdapt(),
                requestW     = reqW,
                requestH     = reqH,
                codecPref    = requestedCodec(),
                transport    = requestedTransport(),
                wantGcm      = requestedEncAlg() == 0,
                wantFec      = true,
                // 始终由服务端把光标烧进视频流（cursor-mode=1）：这样 PC 真实鼠标进入扩展屏
                // 时画面里同样能看到光标；Android 本地指针全程隐藏避免双箭头。
                selfDrawnCursor = false,
                extraCaps    = advertisedExtraCaps,
                clientNonce  = clientNonce,
                connect      = expectConnect,
                publicEndpoints = publicEndpoints,
            )))
            outStream.flush()

            val responseHeader = ByteArray(6)
            input.readFully(responseHeader)
            // 连上了：上一轮失败提示条该收了
            if (responseHeader.contentEquals(MAGIC_OK) ||
                responseHeader.contentEquals(MAGIC_OK2) ||
                responseHeader.contentEquals(MAGIC_OK_GCM) ||
                responseHeader.contentEquals(MAGIC_OK2_GCM)) {
                hideFailBanner()
            }
            var useGcmSession = false
            when {
                responseHeader.contentEquals(MAGIC_BUSY) -> {
                    s.close()
                    if (busyRetries > 0) {
                        appendLog("Server busy, retrying… ($busyRetries attempts left)")
                        delay(2000)
                        handedOff = true
                        // **交接前必须先放开闸门**：`handedOff` 会让
                        // finally 跳过清理（`streaming` 留给新会话），
                        // 同理 connecting 也不会在那里被放开。若不在这
                        // 里显式清掉，下一次 startStreaming 会被闸门直接
                        // 挡回去 —— 服务端忙完之后客户端再也连不上，
                        // 表现是"重试几次之后彻底没反应"。
                        connecting.set(false)
                        startStreaming(ip, port, busyRetries - 1)
                    } else {
                        // 重试用尽还 BUSY：走到 catch 里的失败处理会弹
                        // Toast，但 3 秒就没了。这里直接把原因挂到常驻
                        // 横幅上（服务端会话锁没放干净时最常见）。
                        withContext(Dispatchers.Main) {
                            showFailBanner(
                                "服务端一直返回忙（BUSY）：上一场会话还没收尾完。\n稍等几秒点「重试」。",
                                ip, port,
                            )
                        }
                        throw Exception("Server busy after all retries")
                    }
                    return@launch
                }
                // Input negotiated: the server saw our extension block and has
                // touch enabled. Anything else (including a plain MAGIC_OK)
                // means the server never reads input, so none must be sent.
                responseHeader.contentEquals(MAGIC_OK2_GCM) -> {
                    useGcmSession = true
                    android.util.Log.i("TethrLink", "握手: OK2-GCM → 指针输入已协商，帧加密 AES-128-GCM")
                    inputSupported    = true
                    hostInputAllowed  = true
                    udpTrackTouchMask = 0
                    udpTrackMouseMask = 0
                    inputOutputStream = outStream
                    heartbeatJob?.cancel()
                    heartbeatJob = ioScope.launch {
                        while (isActive) {
                            delay(InputCodec.HEARTBEAT_INTERVAL_MS)
                            if (!enqueueDiscreteInputFrames(listOf(InputCodec.identity()))) {
                                return@launch
                            }
                        }
                    }
                }
                responseHeader.contentEquals(MAGIC_OK2) -> {
                    android.util.Log.i("TethrLink", "握手: OK2 → 指针输入已协商")
                    inputSupported    = true
                    hostInputAllowed  = true
                    udpTrackTouchMask = 0
                    udpTrackMouseMask = 0
                    inputOutputStream = outStream
                    // 身份心跳：每 10 秒重发 tag/version。
                    // 服务端不复用"容忍几次"的思路 —— TCP 不会出现位错误，
                    // 身份不符只可能是换密钥或注入，一次就该断。
                    heartbeatJob?.cancel()
                    heartbeatJob = ioScope.launch {
                        while (isActive) {
                            delay(InputCodec.HEARTBEAT_INTERVAL_MS)
                            if (!enqueueDiscreteInputFrames(listOf(InputCodec.identity()))) {
                                return@launch   // 连接已断，交给主循环收尾
                            }
                        }
                    }
                }
                responseHeader.contentEquals(MAGIC_OK_GCM) -> {
                    useGcmSession = true
                    android.util.Log.i("TethrLink", "握手: OK-GCM → 帧加密 AES-128-GCM（仅观看模式，禁止输入）")
                    inputSupported    = false
                    hostInputAllowed  = false
                    inputOutputStream = outStream
                    heartbeatJob?.cancel()
                    heartbeatJob = ioScope.launch {
                        while (isActive) {
                            delay(InputCodec.HEARTBEAT_INTERVAL_MS)
                            if (!enqueueDiscreteInputFrames(listOf(InputCodec.identity()))) {
                                return@launch
                            }
                        }
                    }
                }
                responseHeader.contentEquals(MAGIC_OK) -> {
                    // 服务端没开输入（touch_enabled=false）或客户端没声明能力：
                    // 保留控制通道以便接收服务端实时恢复输入（subtype=5）及关键帧/链路统计。
                    android.util.Log.w("TethrLink", "握手: OK（仅观看模式，禁止输入）")
                    inputSupported    = false
                    hostInputAllowed  = false
                    inputOutputStream = outStream
                    heartbeatJob?.cancel()
                    heartbeatJob = ioScope.launch {
                        while (isActive) {
                            delay(InputCodec.HEARTBEAT_INTERVAL_MS)
                            if (!enqueueDiscreteInputFrames(listOf(InputCodec.identity()))) {
                                return@launch
                            }
                        }
                    }
                }
                else -> throw Exception("Unexpected server response")
            }

            // A real handshake just completed, so this address is proven
            // reachable — remember it for the "Connect to last known
            // server" action on a future stuck scan, independent of the
            // reconnect-only autoConnectIp path below.
            lastKnownIp   = ip
            // 不再自动改 Wi-Fi 槽。之前这里会把"发现到的地址"写进去，
            // 而 USB 共享的 10.241.x 也会被广播，于是 WiFi 那一栏被顶掉，
            // 用户每次都要重新输入 —— 这正是他抱怨的问题。
            // 各模式的地址只在**用户手动连接**时更新（见 onConnectManual）。
            lastKnownPort = port
            sshFailStreak = 0          // 连上了，清空 SSH 失败计数
            // 连上了，就说明这次用的地址是好的 —— 把"改用手机填的地址"
            // 那个临时标记复位，下次仍从自动发现开始试。
            preferManualWifiAddr = false
            withContext(Dispatchers.Main) {
                hasRememberedServerState.value = true
                // 连上了 → 清掉上一次的失败标记。不清的话，下次回到
                // 连接页还会挂着"上次没连上"那条旧错误，误导性极强。
                lastConnectFailedState.value = false
                lastConnectErrorState.value = null
            }

            withContext(Dispatchers.Main) {
                resetInputStateForNewSession()
                lockToLandscape()
                showStreamingScreen()
                surfaceView.visibility   = View.VISIBLE
                streamOverlay.visibility = View.GONE
                hideFpsPill()
            }

            val streamW   = input.readInt()
            val streamH   = input.readInt()
            val codecId   = input.read()

            // 握手成功之后才连剪贴板：它复用同一份 PSK，但走独立端口
            // （主端口 +2）。连不上不影响画面，只是剪贴板不同步。
            com.tethrlink.input.PairingStore.load(act)?.let { k ->
                com.tethrlink.net.ClipboardSync(act, ip, port + 2, k) { msg ->
                    appendLog(msg)
                }.also {
                    it.start()
                    clipboardSync = it
                    // 调试入口攒下的文本，等通道连上再发 —— 握手是异步的，
                    // 这里直接塞进队列，发送线程会按顺序写出去。
                    pendingClipTest?.let { t ->
                        it.sendTest(t)
                        pendingClipTest = null
                    }
                }
            }

            // 应答尾部是服务端随机数（16 字节）；与本地随机数一起派生会话密钥
            val serverNonce = ByteArray(16)
            input.readFully(serverNonce)
            // 应答尾部 32 字节 connect 回显：和自己手里那份比。
            // 不一致说明应答者不是广播里那台机器（中间人 / 连错机器），
            // 直接失败 —— 与 tag/version 同级别的身份校验。
            val serverConnect = ByteArray(InputCodec.CONNECT_LEN)
            input.readFully(serverConnect)
            if (!serverConnect.contentEquals(expectConnect)) {
                throw Exception(
                    "connect 校验失败：应答方不是广播里的那台机器" +
                    "（本地 ${expectConnectHex.take(16)}… / 远端 " +
                    "${serverConnect.joinToString("") { "%02x".format(it) }.take(16)}…）",
                )
            }
            activeGcmSession = useGcmSession
            frameCrypto = FrameCrypto(sessionPsk(), clientNonce, serverNonce, useGcmSession)
            FrameCrypto.current = frameCrypto
            if (useGcmSession) {
                android.util.Log.i("TethrLink", "帧加密：AES-128-GCM（AEAD）")
            }

            // ── UDP 坐标（可选，紧跟在那 31 字节之后、以 '\n' 结尾）──────
            // 服务端只在它开了 UDP socket、且客户端没声明"仅 TCP"时才追
            // 加这一行。老服务端不追，这里读超时会直接走 TCP —— 所以这
            // 一步**任何失败都不能抛**。
            // Tailscale / 公网和局域网走同一套逻辑，只是打洞预算不同 ——
            // 这里只报一句将要给多少时间，方便对着日志判断该不该等。
            val punchBudget = udpPunchBudgetMs(ip)
            if (punchBudget < UDP_PUNCH_TOTAL_BUDGET_MS) {
                appendLog("跨网段地址：UDP 打洞预算 ${punchBudget}ms，" +
                          "超时则改用 TCP（直连或支持 UDP 转发的虚拟组网均可打通）")
            }
            // ★★★ 不管什么传输模式，这一行**都必须读掉**。★★★
            //
            // 服务端只要启用了 UDP 坐标就会在握手应答后追加 `TLPI1|...\n`，
            // 无论客户端是否选择「仅 TCP」都必须读掉该行，避免残留字节造成流长度头失步。
            val rawUdpCoord = readUdpCoordinate(input, s)
            hostNativeTouch = rawUdpCoord?.nativeTouch == true
            hostIsLinux = rawUdpCoord?.hostOs == "linux"
            hostUdpInput = rawUdpCoord?.udpInput == true
            if (hostNativeTouch) {
                android.util.Log.i("TethrLink", "输入通道：服务端支持原生多点触控")
            }
            if (hostUdpInput) {
                android.util.Log.i("TethrLink", "输入通道：服务端支持 RUDP 带内低延迟实时输入（uinput=1）")
            }
            val udpCoord = rawUdpCoord
                ?.takeIf { requestedTransport() != TRANSPORT_TCP_ONLY }

            // 音频默认关闭：服务端那边也默认不开（TETHRLINK_AUDIO=1）。
            // 两边都不开时，这里就不会每隔几秒弹一次"音频中断"。
            android.util.Log.i("TethrLink", "音频分支: pref=" +
                prefs().getBoolean("audio_enabled", true))
            if (prefs().getBoolean("audio_enabled", true)) {
                runCatching {
                    audioPlayer?.stop()
                    audioPlayer = com.tethrlink.input.AudioPlayer(
                        ip, port + 3, sessionPsk(), ::appendLog
                    ).also { it.start() }
                }.onFailure { appendLog("音频启动失败：${it.javaClass.simpleName}") }
            } else {
                audioPlayer?.stop()
                audioPlayer = null
            }
            // 1=H.264 2=JPEG 3=H.265 4=AV1。别再用 "非 1 即 JPEG" 的写法 ——
            // 加 H.265 之后它被显示成 JPEG，看着像编码器降级了，白排查一轮。
            val codecName = when (codecId) {
                1 -> "H.264"
                3 -> "H.265"
                4 -> "AV1"
                else -> "JPEG"
            }

            withContext(Dispatchers.Main) {
                overlayServerName.text = discoveredName
                overlayResolution.text = "${streamW}×${streamH}"
                overlayCodec.text      = codecName
                // 首帧前 surface 可能还没 valid，立即 + 延时各声明一次
                applySurfaceFrameRate(requestedFps())
                surfaceView.postDelayed({
                    applySurfaceFrameRate(requestedFps())
                }, 1500)
                // 之后每 3 秒重申，防止被系统自适应打回 50Hz
                surfaceView.removeCallbacks(refreshTicker)
                surfaceView.postDelayed(refreshTicker, 3000L)
                surfaceView.removeCallbacks(boardTicker)
                surfaceView.postDelayed(boardTicker, 1000L)
                overlayFps.text        = "-- FPS"
                overlayFpsLarge.text   = "-- FPS"
                overlayMode.text       = transportLabel()
                overlayBitrate.text    = "--"
                // 看板其余各格跟着清成"未知"。不清的话，上一次会话的
                // 数字会挂在新会话的界面上 —— 尤其"丢帧 12/s"这种，
                // 会让人以为新连接一上来就在丢。
                overlayLatency.text    = "--"
                overlayDrop.text       = "--"
                overlayStall.text      = "--"
                appRenderedFps         = -1
                clientDropPerSec       = 0
                clientDropTotal        = 0L
                lastLinkStatsDropTotal = 0L
                lastLinkStatsNackTotal = 0L
                overlaySrcFps.text     = "--"
                measuredLatencyMs      = -1
                measuredLatencyAtMs    = 0L
                mergedStats            = null
                droppedPerSec          = -1
                lastDroppedSeen        = -1
                lastInputSentAtMs      = 0L
                lastRenderedTotal      = 0L
                lastDecoderDroppedTotal = 0L
                renderedSamples.clear()
                appRenderedFps         = -1
                clientDropPerSec       = 0
                clientDropTotal        = 0L
                lastLinkStatsDropTotal = 0L
                lastLinkStatsNackTotal = 0L
                lastLinkStats          = null
                detailHint.text        = ""
                detailPanel.removeAllViews()
                fpsCapChip.visibility  = View.GONE
                fpsPill.visibility     = View.VISIBLE
                // 新会话第一次显示：alpha 可能还停在上一次淡化的 0.34，
                // 不唤醒的话刚连上就"半透明"，看着像 bug。
                wakeFpsPill()
            }

            // 服务端每秒的带宽上报（End 覆盖层 Bandwidth 芯片）
            statsChannel.start()

            socket.soTimeout = STREAM_TIMEOUT_MS

            val surfaceReady = CompletableDeferred<android.view.Surface>()
            withContext(Dispatchers.Main) {
                if (surfaceView.holder.surface.isValid) {
                    surfaceReady.complete(surfaceView.holder.surface)
                } else {
                    surfaceView.holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(h: SurfaceHolder) {
                            surfaceView.holder.removeCallback(this)
                            surfaceReady.complete(h.surface)
                        }
                        override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, h2: Int) {}
                        override fun surfaceDestroyed(h: SurfaceHolder) {
                            if (!surfaceReady.isCompleted)
                                surfaceReady.completeExceptionally(Exception("Surface destroyed"))
                        }
                    })
                }
            }

            val surface = withContext(Dispatchers.IO) {
                kotlinx.coroutines.withTimeout(SURFACE_TIMEOUT_MS) { surfaceReady.await() }
            }

            // Only wire up touch once the server has actually negotiated
            // support — otherwise gestureInterpreter stays null and the
            // touch listener is simply a no-op (the surface has no
            // tap-to-reveal click listener to fall back to any more; the
            // overlay is reached via back press instead, see
            // overlayBackCallback).
            withContext(Dispatchers.Main) {
                streamWidthPx     = streamW
                streamHeightPx    = streamH
                // **只有 JPEG 才留边**（Canvas 用 minOf 缩放，四周是黑柱）。
                // H.264 / H.265 都走 MediaCodec 渲染进 SurfaceView，画面是
                // **拉伸铺满**的，没有黑边。
                //
                // 这里原来写的是 `codecId != 1`（"非 H.264 即 JPEG"），加 H.265
                // 之后它把 H.265 也归进了留边路径 —— 输入换算遂减去一圈不存在的
                // 黑边，表现为整体偏移。Wi-Fi 模式服务端给的正是 H.265，
                // USB 是 H.264，于是"USB 正常、Wi-Fi 偏移"。
                streamLetterboxed = (codecId == 2) // 2 = JPEG
                android.util.Log.i("TethrLink", "codec=$codecId ($codecName) " +
                    "stream=${streamW}x$streamH letterboxed=$streamLetterboxed")
                // 画面怎么摆，**对每种编码器都要算一遍**。
                //
                // 曾经这里写的是 `if (codecId == 1) reapplySurfaceScaling()`，
                // 理由是"H.264 才走 SurfaceView 铺满"。后果是 H.265 会话压根
                // 不做缩放：SurfaceView 还停在 XML 里的 match_parent，于是铺满
                // （拉伸变形、无黑边）；而 H.264 会话会按 fit 缩成视频比例、
                // 居中留黑边。同一个 App、同一套设置，**换个编码器画面版式就
                // 变了** —— 表现就是"有时满屏、有时黑边，看图莫名其妙"。
                //
                // 现在三种编码器统一走这里，版式只由 `scale` 设置决定：
                //   fit（默认）/ fill / crop 三个模式的语义在
                //   WindowTuning.applySurfaceScaling 里。
                // JPEG 也照算 —— 它的黑边由 Canvas 自己画在 Surface 内部，
                // Surface 尺寸跟着视频比例走才对得上。
                //
                // 用 post 版：此刻 SurfaceView 往往还没完成布局（parent 尺寸为 0），
                // 直接调用会在 applySurfaceScaling 里被 `pw <= 0` 挡掉，
                // 之后再也没有人重算 —— 表现就是"三种模式都是铺满"。
                //
                // ⚠ 注意别混淆两件事：
                //   · "三种模式看起来一样" —— 这才是上面这个 bug，修好了；
                //   · "扩展模式没有黑边"     —— **不是 bug**。虚拟屏按设备比例建，
                //     与面板同比例，fit 铺满即为正确；要验证留边请用镜像模式，
                //     那时源是主屏比例，才会上下留边。
                reapplySurfaceScaling()
                selfDrawnCursorStream = false
            lastPointerWasMouse = true
            // 跨屏鼠标（指针锁定 + 相对移动）默认开启：首个鼠标事件到达即锁定，可越过平板边界；Back/Esc 可退出。
            if (android.os.Build.VERSION.SDK_INT >= 26 && requestedTouchMode() != "touch") {
                mouseLockEnabled = true
                syncMouseLockButton()
            }
            gestureInterpreter = run {
                    val slopPx  = ViewConfiguration.get(act).scaledTouchSlop.toFloat()
                    val widthPx = surfaceView.width.takeIf { it > 0 } ?: 1
                    GestureInterpreter(
                        longPressMs = ViewConfiguration.getLongPressTimeout().toLong(),
                        touchSlopPx = slopPx / widthPx,
                        touchpad = false,
                    )
                }
            syncOverlayControlPermLabel()
            if (!inputSupported) {
                android.widget.Toast.makeText(
                    act, "目标主机已禁止输入控制（仅观看模式）", android.widget.Toast.LENGTH_SHORT,
                ).show()
            } else if (!allowControlState.value) {
                android.widget.Toast.makeText(
                    act, "本机已设为仅观看模式（不发送输入）", android.widget.Toast.LENGTH_SHORT,
                ).show()
            }
            }

            jpegChannel = if (codecId == StreamDecoder.CODEC_JPEG) {
                kotlinx.coroutines.channels.Channel<android.graphics.Bitmap>(
                    kotlinx.coroutines.channels.Channel.CONFLATED
                )
            } else null
            // 解码器用它生成均匀的呈现时间戳。用"请求的帧率"做代理：
            // 服务端只做上限截断（min(config.fps, 请求值)），若实际流比这
            // 更慢，PTS 会自然落到"追不上真实时间"的分支，退化成按到达
            // 时间呈现 —— 不会比原来更差。
            val fpsTarget = requestedFps().coerceIn(24, 144)
            decoder = StreamDecoder(
                surface  = surface,
                codec    = codecId,
                width    = streamW,
                height   = streamH,
                onBitmap = { bmp -> jpegChannel?.trySend(bmp) },
                frameRateHz = fpsTarget,
                smoothMode = smoothState.value,
                onCodecError = { reason ->
                    if (CodecCaps.markFailedIfHighColor(codecId, advertisedExtraCaps)) {
                        appendLog("硬解不支持扩展色彩($codecName: $reason) → 自动回退 8-bit NV12 重连")
                        highColorFallbackRetry = true
                        autoReconnecting = true
                        runCatching { activeSocket?.close() }
                        runCatching { udpTransport?.stop() }
                    }
                },
                onStillWaitingKeyframe = { requestKeyframeIfNeeded() },
            )
            // 给 Activity 层留个引用：Surface 重建时（退后台再回来）
            // 要靠它把新 Surface 接回去。
            activeDecoder = decoder
            // 硬件解码器可能创建失败（实例耗尽 / 分辨率不支持）。以前
            // 这里只是打一行日志继续跑：帧照读、界面照显示 FPS，但画面
            // 一帧都不会更新 —— 用户看到的就是"卡在最后一帧，点也没用"。
            // 现在直接按连接失败处理，走弹窗 + 回连接界面的正常路径。
            if (!decoder.isReady) {
                if (CodecCaps.markFailedIfHighColor(codecId, advertisedExtraCaps)) {
                    appendLog("硬解初始化不支持扩展色彩($codecName) → 自动回退 8-bit NV12 重连")
                    highColorFallbackRetry = true
                    autoReconnecting = true
                }
                throw IllegalStateException(
                    "解码器初始化失败（${streamW}×${streamH} $codecName）")
            }

            // 仅在 JPEG 模式启动事件驱动渲染协程，彻底去掉 1kHz delay(1) 主线程轮询。
            val ch = jpegChannel
            renderJob = if (ch != null) {
                ioScope.launch(Dispatchers.Main) {
                    for (bmp in ch) drawFrame(bmp)
                }
            } else null

            // 告诉系统这块 Surface 的期望帧率：面板支持 120/144Hz，
            // 若让系统自由调度，"60fps 内容 + 120Hz 面板"很容易被排成
            // 1 个 vsync / 2 个 vsync 不均匀交替（经典 3:2 judder 的
            // 邻居），肉眼就是一顿一顿。FIXED_SOURCE 让显示按源的帧率
            // 锁定节拍。
            runCatching {
                if (android.os.Build.VERSION.SDK_INT >= 30) {
                    surfaceView.holder.surface.setFrameRate(
                        fpsTarget.toFloat(),
                        android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)
                }
            }

            var readBuf       = ByteArray(READ_BUF_SIZE)
            var lastFrameTime = System.currentTimeMillis()
            // 验签失败的帧数：只记指标，不影响连接
            var hmacDrops = 0L
            // 流失步重试计数。读帧长度越界一次 +1，成功读到一帧就归零；
            // 连续超过 RESYNC_MAX_ATTEMPTS 才认定这条流真的没救了。
            var desyncCount = 0
            // 上一次把 UDP 计数写进日志的时刻。不每帧写：120fps 下日志会把
            // logcat 冲掉，真出事时想看的行反而找不到了。
    var lastUdpLogAt = 0L
    // 上次记录时的整帧放弃数，用来算"这一段里新放弃了多少"。
    var lastKeyframeWaits = 0L
            var hmacConsecutive = 0
            var lastArrivalUs = 0L
            val gaps = IntArray(5)   // <18 / 18-22 / 22-28 / 28-40 / >40 ms
            var gapMaxMs = 0
            var gapWindowStart = System.currentTimeMillis()

            /**
             * 一帧明文的统一出口：到达间隔统计 → 解码。
             *
             * TCP 和 UDP 两条路共用它，否则两条路的 FPS / 间隔统计
             * 会各写一套，看板上的数字就不是同一个口径了。
             */
            fun onDecodedFrameOwned(fb: StreamDecoder.FrameBuf) {
                lastFrameTime = System.currentTimeMillis()
                lastFrameAtMs = lastFrameTime
                // 画面恢复了：把停顿档位归零，下次停顿才能重新提示一遍。
                stallNotedTier = 0
                val nowUs = System.nanoTime() / 1000
                if (lastArrivalUs != 0L) {
                    val gapMs = ((nowUs - lastArrivalUs) / 1000).toInt()
                    if (gapMs > gapMaxMs) gapMaxMs = gapMs
                    when {
                        gapMs < 18 -> gaps[0]++
                        gapMs < 22 -> gaps[1]++
                        gapMs < 28 -> gaps[2]++
                        gapMs < 40 -> gaps[3]++
                        else       -> gaps[4]++
                    }
                }
                lastArrivalUs = nowUs
                val winMs = System.currentTimeMillis() - gapWindowStart
                if (winMs >= 1000) {
                    android.util.Log.i("TethrLink",
                        "arrival gaps/1s: <18=${gaps[0]} 18-22=${gaps[1]} " +
                        "22-28=${gaps[2]} 28-40=${gaps[3]} >40=${gaps[4]} " +
                        "max=${gapMaxMs}ms")
                    gaps.fill(0)
                    gapMaxMs = 0
                    gapWindowStart = System.currentTimeMillis()
                }
                val dec = decoder
                if (dec != null) dec.decodeFrameOwned(fb)
                // 用同步版：这个函数从 UDP 收包线程也会被调用，那里不是
                // 协程，调不了 suspend 的 updateFps()。
                updateFpsBlocking()
            }

            // ── UDP 视频通道（可选）──────────────────────────────────
            // 握手已经完成、streamW/H/codec 都拿到了，现在才谈传输。
            // 用户选「仅 TCP」时连坐标都不读，直接用上面的 TCP 路径。
            val wantUdp = requestedTransport() != TRANSPORT_TCP_ONLY
            if (wantUdp) {
                // 直接从 FrameCrypto 拿会话 mac 密钥：重复派生一份要多跑
                // 一遍 HKDF，而且派生逻辑一改两处就会不一致，症状是
                // "UDP 通道永远收不到帧"。
                val macKey = frameCrypto?.rawMacKey
                    ?: throw IllegalStateException("会话密钥未就绪")
                val attached = try {
                    tryAttachUdp(
                        ip = ip,
                        port = port,
                        coord = udpCoord,
                        keys = macKey,
                        preferredLocalPort = prejoinedUdpPort,
                        onUdpFrame = { payload, payloadLen ->
                            // 零拷贝解密：直接解密进 StreamDecoder 的池化 FrameBuf，
                            // 消除 GCM 每帧 ctPlusTag + plain 两次整帧分配。
                            val fc = frameCrypto
                            val dec = decoder
                            val plainNeed = payloadLen - FrameCrypto.IV_LEN - FrameCrypto.TAG_LEN
                            val fb = if (fc != null && dec != null && plainNeed > 0) {
                                dec.acquireFrameBuf(plainNeed)
                            } else null
                            val plainLen = if (fb != null && fc != null) {
                                fc.openInto(payload, payloadLen, fb.data)
                            } else -1
                            if (fb != null && plainLen >= 0) {
                                fb.len = plainLen
                                onDecodedFrameOwned(fb)
                            } else {
                                if (fb != null) dec?.releaseFrameBuf(fb)
                                val n = udpDecryptFails.incrementAndGet()
                                if (n == 1L || n % 100L == 0L) {
                                    android.util.Log.w("TethrLinkUdp",
                                        "UDP 帧解密失败（累计 $n，首帧 size=${payload.size}）")
                                }
                            }
                        },
                    )
                } catch (e: Exception) {
                    appendLog("UDP 建立失败：${e.javaClass.simpleName} ${e.message ?: ""}")
                    null
                }
                if (attached != null) {
                    udpTransport = attached
                    android.util.Log.i(
                        "TethrLinkUdp",
                        "通道建立 → ${attached.peerEndpoint?.let {
                            "${it.address.hostAddress}:${it.port}" } ?: "?"}"
                    )
                    withContext(Dispatchers.Main) {
                        val link = describeActiveLink()
                        refreshLinkBadgeUi()
                        overlayFps.text = pillStatusText(-1)
                        appendLog("画面传输：${link.detailMode}（触控：${link.inputMode}）")
                    }
                } else if (requestedTransport() == TRANSPORT_UDP_ONLY) {
                    // 选了「仅 UDP」就必须掐掉，绝不能静默退回 TCP ——
                    // 否则用户以为自己在测 UDP，实际看的是 TCP。
                    // 把"有没有收到坐标"一并说出来：这两者的处理方式完全
                    // 不同（没坐标 = 服务端没开 UDP；有坐标 = 打洞没通）。
                    val why = if (udpCoord == null)
                        "服务端未返回 UDP 坐标（服务端未启用 UDP 通道）"
                    else
                        "已尝试 ${udpCoord.describe()}，但 UDP 通道未通（防火墙或网络限制）"
                    throw IllegalStateException("要求仅 UDP，但$why")
                } else {
                    appendLog("UDP 通道未建立，改用 TCP 传输")
                }
            }

            // 设置项「连接后自动开启隐私屏」：握手与加密通道均已就绪，立即向服务端发隐私开请求。
            if (autoPrivacyState.value && canSendRemoteInput()) {
                sendPrivacy(true)
                appendLog("已按设置自动请求开启隐私屏…")
            }

            // UDP 生效时 TCP 流里不再有帧（服务端把帧全写进 UDP 了），
            // 继续 readInt() 只会把无关字节当帧长度读 —— 直接空转等
            // 会话结束，帧由 UDP 收包线程直接喂给 onDecodedFrame。
            //
            // 这里仍然盯着 TCP：服务端退出时 TCP 会 EOF，那是**最快**的
            // 「服务端没了」信号（UDP 要静默 12s 才判）。所以不用
            // readInt()（那会把残留字节当长度），只探 available。
            // UDP ⇄ TCP 双向无损切换外层循环：
            //   · UDP 活跃时走轻量控制循环（收 subtype=2/3/4/5 与服务端停止）；
            //   · 收到 subtype=3 时把 UDP 置入待机（保留 socket 响应 P2P 探测）并无缝切入 TCP 帧循环；
            //   · TCP 帧循环收到 subtype=6（P2P 恢复健康）时立刻唤醒 UDP 并切回 UDP 控制循环。
            while (isActive) {
            if (udpTransport != null && !udpTransport!!.standby) {
                // UDP 收帧时 TCP 仍然有意义：服务端停止时会在这条流上写
                // 控制帧（`FF FF FF FF 01 00`），或者直接关连接（EOF）。
                //
                // ★ 必须用**带读超时的真读**（`read(buf)`），不能用
                // `input.available() > 0` 再看 —— 服务端关闭后 available()
                // 恒为 0，EOF 永远看不到，循环只会每 200ms 空转一次，
                // 会话永远停在最后一帧。socket 在进入主循环前设了
                // STREAM_TIMEOUT_MS(3s) 的 SO_TIMEOUT，所以 read 会在
                // 3 秒后抛 SocketTimeoutException —— 那只是"这段时间没
                // 控制帧"，继续等即可（真正的"服务端没了"由 EOF 或
                // UDP 静默判定兜底）。
                //
                // 每次只读 1 字节：控制帧共 6 字节，按字节攒够 5/6 再判，
                // 绝不会把后面的字节当新帧头（TCP 是字节流，一次 read
                // 可能只到 2~3 字节）。
                var ctl = ByteArray(0)
                while (isActive) {
                    // 残留缓冲里的字节（握手时多读的控制帧）也要算作可用，
                    // 否则 UDP 路径会把首条隐私/停止信令漏掉。
                    val pending = pendingStreamHead
                    if (pending != null && pending.isNotEmpty()) {
                        ctl += pending
                        pendingStreamHead = null
                    } else {
                        try {
                            val one = input.read()
                            // 服务端优雅停止会先发 subtype=1 控制帧再关连接
                            // （上面 ctl 解析会抛 MainActivityV2.ServerPausedException），
                            // 这里读到 -1 说明没发控制帧就断了 —— 那是崩溃 /
                            // 掉线，按链路故障处理（弹失败、可重连）。
                            if (one < 0) throw java.io.EOFException("服务端已关闭连接")
                            ctl += (one and 0xFF).toByte()
                        } catch (_: java.net.SocketTimeoutException) {
                            // 3 秒内没有 TCP 字节：不是断线，继续等。
                            // （服务端关连接时 read() 会立刻返回 -1，
                            // 上面那句 EOFException 会先抛出去。）
                        } catch (e: java.net.SocketException) {
                            // 本端主动关闭 socket（finally 的
                            // socket?.close()）：安静退出，别报错。
                            if (!isActive) break
                            throw java.io.EOFException("TCP 连接已关闭：${e.message ?: ""}")
                        }
                    }
                    if (ctl.size >= 5) {
                        val magic = ((ctl[0].toInt() and 0xFF) shl 24) or
                            ((ctl[1].toInt() and 0xFF) shl 16) or
                            ((ctl[2].toInt() and 0xFF) shl 8) or
                            (ctl[3].toInt() and 0xFF)
                        if (magic == PAUSE_FRAME_MAGIC) {
                            val subtype = ctl[4].toInt() and 0xFF
                            // 隐私模式状态：不是"会话结束"，更新开关后
                            // 把这两个字节吃掉继续，绝不能走抛异常那条路。
                            // 按字节读时先到 5 字节（subtype 到了、value 还没
                            // 到）是常态，必须继续等第 6 字节 —— 否则会掉到
                            // 下面那句抛异常里，PC 一动隐私开关平板就"被断开"。
                            if (subtype == CONTROL_SUBTYPE_PRIVACY) {
                                if (ctl.size < 6) continue
                                val value = ctl[5].toInt() and 0xFF
                                ctl = ctl.copyOfRange(6, ctl.size)
                                runOnUiThread { applyRemotePrivacy(value != 0) }
                                continue
                            }
                            // 服务端编码器提醒（subtype=4，value=位掩码）：不是
                            // 会话结束，弹横幅提醒后继续读流。
                            if (subtype == CONTROL_SUBTYPE_NOTICE) {
                                if (ctl.size < 6) continue
                                val value = ctl[5].toInt() and 0xFF
                                ctl = ctl.copyOfRange(6, ctl.size)
                                runOnUiThread { applyServerNotice(value) }
                                continue
                            }
                            if (subtype == CONTROL_SUBTYPE_INPUT) {
                                if (ctl.size < 6) continue
                                val value = ctl[5].toInt() and 0xFF
                                ctl = ctl.copyOfRange(6, ctl.size)
                                runOnUiThread { applyRemoteInputAllowed(value != 0) }
                                continue
                            }
                            // 服务端 UDP 失效 → 视频已切回这条 TCP：把本地 UDP 通道置入待机
                            // （不发 BYE、不关 socket，保留给冷却后的 P2P 自动恢复探测），
                            // 把控制帧之后已到的 TCP 字节交还给主循环，接着按 4 字节长度读帧。
                            if (subtype == CONTROL_SUBTYPE_FALLBACK) {
                                if (ctl.size < 6) continue
                                val rest = ctl.copyOfRange(6, ctl.size)
                                if (rest.isNotEmpty()) pendingStreamHead = rest
                                ctl = ByteArray(0)
                                udpTransport?.enterTcpFallbackStandby()
                                decoder?.onFrameDropped()
                                udpLost = false
                                udpLostAtMs = 0L
                                // 两个时间戳都要刷新：watchdog 看的是
                                // lastFrameAtMs（不是 lastFrameTime）。UDP
                                // 已经静默 6s+，不刷新的话 watchdog 下一轮
                                // 就以"画面 8s 无更新"把刚回退的会话掐掉
                                // （实测：回退成功 1s 后 Socket closed）。
                                val nowFallback = System.currentTimeMillis()
                                lastFrameTime = nowFallback
                                lastFrameAtMs = nowFallback
                                // 重置流状态：TCP 上接下来是一条完整的新帧流，
                                // 直接读长度头，不需要先 resync。
                                desyncCount = 0
                                hmacConsecutive = 0
                                android.util.Log.i("TethrLinkUdp",
                                    "服务端回退到 TCP（UDP 进入待机等待 P2P 冷却恢复）")
                                withContext(Dispatchers.Main) {
                                    appendLog("UDP 通道退化，已无损切到 TCP（冷却后自动探测 P2P 恢复）")
                                    refreshLinkBadgeUi()
                                    overlayFps.text = pillStatusText(appRenderedFps)
                                }
                                break
                            }
                            throw MainActivityV2.ServerPausedException(
                                if (subtype == PAUSE_SUBTYPE_STOPPED) "服务端已停止投屏"
                                else "服务端已结束会话（subtype=$subtype）")
                        }
                        // 不是已知信令：UDP 模式下这条流本该是空的，
                        // 留着只会越攒越多，截到 4 字节继续等下一帧头。
                        ctl = ctl.copyOfRange(ctl.size - 4, ctl.size)
                    }
                    // 服务端主动收尾时还会发一条 RUDP BYE（UDP 通道上）：
                    // 收包线程记录 stoppedByPeer 并置 running=false，
                    // 这里看到就立刻按"服务端已停止"处理，不用等 6 秒。
                    val t = udpTransport
                    // 控制循环只在 UDP 活跃模式下跑；UDP 已待机或为 null 就退出进入 TCP 帧循环。
                    if (t == null || t.standby) break
                    if (t.stoppedByPeer) {
                        throw MainActivityV2.ServerPausedException("服务端已停止投屏")
                    }
                    // 每 10 秒把 UDP 侧的关键计数写进 logcat。放在这里而不是
                    // 收包线程里：这里是低频的，不会和 120fps 抢 logcat。
                    // 真机排障时 `adb logcat -s TethrLinkUdp` 就能看到这条线。
                    val nowMs = System.currentTimeMillis()
                    if (nowMs - lastUdpLogAt >= 10_000) {
                        lastUdpLogAt = nowMs
                        if (t == null) break
                        val snap = t.snapshot()
                        val waits = udpKeyframeWaits.get()
                        android.util.Log.i(
                            "TethrLinkUdp",
                            "frames=${snap.delivered} drop=${snap.dropped} " +
                            "nack=${snap.nacks} ping=${snap.pings} " +
                            "pong=${snap.heartbeatPongs}/${snap.pongs} " +
                            "pkts=${snap.datagrams} rej=${snap.rejected} " +
                            "silence=${snap.silenceMs}ms " +
                            // decrypt 是"解密失败帧数"。它非零而 frames 正常，
                            // 就是"UDP 收到但进不了解码器"，屏幕会是黑的。
                            "decrypt=${udpDecryptFails.get()} " +
                            "跟丢关键帧+${waits - lastKeyframeWaits}（累计 $waits）"
                        )
                        lastKeyframeWaits = waits
                    }
                }
            }

            val tcpHdrScratch = ByteArray(4)
            while (isActive) {
                val frameSize = try {
                    // 读坐标行时可能多读进来的那几字节（和应答挤在同一个
                    // TCP 段的帧前缀）。**所有字节读取都走 unified reader**：
                    // 只从 pending 取长度头、载荷却走 socket 会让整条流错位。
                    readIntStream(input, isActive = { isActive }, scratch = tcpHdrScratch)
                } catch (e: java.net.SocketTimeoutException) {
                    // ★★ 这里**不能抛异常**。
                    //
                    // 原来写的是 `if (silentMs > SILENT_FRAME_LIMIT_MS)
                    // throw Exception("No frames for Ns")` —— 3 秒没帧就
                    // 把整条会话毙掉、退回连接界面。后果是把**上游**的
                    // 任何一种停顿都报成了「连接失败」：
                    //   · 服务端重新协商虚拟屏（mutter 重建 monitor 那几秒）；
                    //   · 编码器还没吐第一个关键帧；
                    //   · 桌面静止时编码器按需出帧，本来就只有零点几 fps。
                    // 用户看到的是「连上、黑一下、然后自己退出去」，
                    // 而服务端日志里一切正常、一个字节都没少写 ——
                    // 完全找不到该往哪查。
                    //
                    // 现在的语义：**超时 = 这一轮没读到帧头，不是连接坏了**。
                    // 继续等就是。真正的「对端没了」由 TCP 自己报
                    // （EOFException / SocketException），那条路在下面
                    // readInt() 里抛出，一条都不会漏。
                    //
                    // 唯一的例外是静默久到离谱（SILENT_FATAL_MS）：
                    // 那种时长不可能是「编码器慢」，更大的可能是对端半开
                    // 连接（拔网线、平板切网），TCP 又还没感知到。这时候
                    // 主动断开让自动重连接手，否则界面会永远停在黑屏。
                    val silentMs = System.currentTimeMillis() - lastFrameTime
                    if (silentMs > SILENT_FATAL_MS) {
                        // 静默过久：抛异常走正常退出路径（finally 会关
                        // socket），服务端立刻收到 FIN 并放会话锁，
                        // 而不是拖到它自己的 20s 写超时。
                        throw java.net.SocketTimeoutException(
                            "画面中断 ${silentMs / 1000}s 无任何数据（疑似链路半开）")
                    }
                    if (silentMs > SILENT_FRAME_LIMIT_MS) {
                        noteStall(silentMs)
                    }
                    continue
                }
                // 长度前缀校验（曾经在这里崩过：OOM 于 1.3 GB 分配）。
                // 流一旦错位 —— 服务端旧版多写了几个字节、UDP/保活与其他
                // 写者混进同一个 socket、或上一帧没读完就重连 —— readInt()
                // 读到的就不再是长度而是帧内容，可能是个上 GB 的"长度"。
                // 直接 ByteArray(frameSize) 会当场 OOM 把 App 打崩，
                // 而且没有任何提示（表现就是"用着用着直接退出"）。
                // 合法 H.264 帧不可能超过 MAX_FRAME_BYTES，越界就说明
                // 流已失步：抛异常走正常断开流程（用户可以重连），
                // 而不是让进程去申请一个天文数字的内存。
                // 控制帧：长度前缀是 0xFFFFFFFF。它在这里是**唯一**会被
                // 当成"非法长度"的合法情况，所以先于下面的越界检查判断 ——
                // 否则用户点停止时，客户端会把它报成流失步。
                if (frameSize == PAUSE_FRAME_MAGIC) {
                    val subtype = try {
                        readByteStream(input, scratch = tcpHdrScratch)
                    } catch (_: Exception) {
                        -1
                    }
                    // 隐私模式状态（subtype=2）：后面还有一个值的字节。
                    // 它**不是**会话结束 —— 读掉这个字节、更新开关、
                    // 继续读下一帧。绝不能落到下面那句抛异常里，否则
                    // PC 上一动隐私开关，平板就"服务端已结束会话"。
                    if (subtype == CONTROL_SUBTYPE_PRIVACY) {
                        val value = try {
                            readByteStream(input, scratch = tcpHdrScratch)
                        } catch (_: Exception) {
                            -1
                        }
                        if (value >= 0) {
                            runOnUiThread { applyRemotePrivacy(value != 0) }
                        }
                        continue
                    }
                    // 服务端编码器提醒（subtype=4）：读掉掩码字节、弹横幅，继续读帧。
                    if (subtype == CONTROL_SUBTYPE_NOTICE) {
                        val value = try {
                            readByteStream(input, scratch = tcpHdrScratch)
                        } catch (_: Exception) {
                            -1
                        }
                        if (value >= 0) {
                            runOnUiThread { applyServerNotice(value) }
                        }
                        continue
                    }
                    if (subtype == CONTROL_SUBTYPE_INPUT) {
                        val value = try {
                            readByteStream(input, scratch = tcpHdrScratch)
                        } catch (_: Exception) {
                            -1
                        }
                        if (value >= 0) {
                            runOnUiThread { applyRemoteInputAllowed(value != 0) }
                        }
                        continue
                    }
                    // 服务端 P2P 探测恢复健康（subtype=6）：读掉 1 字节值、唤醒待机 UDP 并切回 UDP 控制循环。
                    if (subtype == CONTROL_SUBTYPE_SWITCH_UDP) {
                        runCatching { readByteStream(input, scratch = tcpHdrScratch) }
                        val t = udpTransport
                        if (t != null) {
                            t.resumeFromStandby()
                            decoder?.onFrameDropped()
                            val nowSw = System.currentTimeMillis()
                            lastFrameTime = nowSw
                            lastFrameAtMs = nowSw
                            desyncCount = 0
                            hmacConsecutive = 0
                            android.util.Log.i("TethrLinkUdp", "服务端 P2P 探测恢复，已无损切回 UDP 直连")
                            withContext(Dispatchers.Main) {
                                appendLog("UDP P2P 已自动恢复，无损切回直连通道")
                                android.widget.Toast.makeText(
                                    act, "P2P UDP 已自动恢复，已切回直连", android.widget.Toast.LENGTH_SHORT,
                                ).show()
                                refreshLinkBadgeUi()
                                overlayFps.text = pillStatusText(appRenderedFps)
                            }
                            break
                        }
                        continue
                    }
                    throw MainActivityV2.ServerPausedException(
                        if (subtype == PAUSE_SUBTYPE_STOPPED) "服务端已停止投屏"
                        else "服务端已结束会话（subtype=$subtype）")
                }
                if (frameSize <= 0 || frameSize > MAX_FRAME_BYTES) {
                    // ★★ 同样**不能直接抛**。
                    //
                    // 流错位不是「连接坏了」，是「两边对字节边界理解不一致」。
                    // 以前这里 throw IllegalStateException → 整条会话断掉、
                    // 弹「连接失败」、自动重连再来一遍（日志里那串
                    // bogus frame length 1414287433 就是这么刷出来的）。
                    // 但只要 TCP 还在，错位是**可以在流内自己修回来**的：
                    // 服务端的帧头是 4 字节大端长度，合法值落在
                    // [1, MAX_FRAME_BYTES]；顺着字节滑动，第一个重新回到
                    // 合法区间的 4 字节窗口就是下一帧的开头。
                    //
                    // 修不回来（连续 RESYNC_MAX_ATTEMPTS 次）才认输，
                    // 那时才是真的没救了。
                    desyncCount++
                    if (desyncCount > RESYNC_MAX_ATTEMPTS) {
                        throw IllegalStateException(
                            "Stream desync: bogus frame length $frameSize " +
                            "(expected 1..$MAX_FRAME_BYTES bytes)，" +
                            "连续 $desyncCount 次重同步失败")
                    }
                    val fixed = resyncStream(input, readBuf)
                    if (!fixed) {
                        throw IllegalStateException(
                            "Stream desync: bogus frame length $frameSize " +
                            "(expected 1..$MAX_FRAME_BYTES bytes)，" +
                            "第 $desyncCount 次重同步时流已结束")
                    }
                    if (desyncCount == 1) {
                        logUdp("流错位（读到长度 $frameSize），已在流内重新对齐")
                    }
                    continue
                }
                desyncCount = 0

                if (readBuf.size < frameSize) readBuf = ByteArray(frameSize)
                readFullyStream(
                    input, readBuf, 0, frameSize,
                    allowInitialTimeout = false,
                    isActive = { isActive },
                    onTimeoutWait = { silentMs ->
                        if (silentMs > SILENT_FRAME_LIMIT_MS) noteStall(silentMs)
                    },
                )

                // 帧已是密文 + tag（v5 格式），直接解密进 StreamDecoder 的池化缓冲。
                val fc = frameCrypto
                val dec = decoder
                val plainNeed = frameSize - FrameCrypto.IV_LEN - FrameCrypto.TAG_LEN
                val fb = if (fc != null && dec != null && plainNeed > 0) {
                    dec.acquireFrameBuf(plainNeed)
                } else null
                val plainLen = if (fb != null && fc != null) {
                    fc.openInto(readBuf, frameSize, fb.data)
                } else -1
                if (fb == null || plainLen < 0) {
                    if (fb != null) dec?.releaseFrameBuf(fb)
                    hmacDrops++
                    hmacConsecutive++
                    android.util.Log.w("TethrLink",
                        "帧验签失败（连续 $hmacConsecutive，累计 $hmacDrops）")
                    // 一出错就**立刻补发一次身份心跳**，不等 10 秒定时器 ——
                    // 这就是"平时只校验一次，出错才触发连续校验"：
                    // 正常情况下 10s 一次；一旦帧验签失败，这里会以帧率级
                    // 的速度连发身份，服务端那边很快就会积累到阈值。
                    // 身份帧统一进保序协程输入泵，避免在视频收帧线程上直接抢锁写 TCP 造成抖动。
                    enqueueDiscreteInputFrames(listOf(InputCodec.identity()))

                    // 连续 10 帧都不对：TCP 本身不会损坏数据，这只能是密钥
                    // 不一致或有人在注入，继续跑只会显示垃圾画面。
                    if (hmacConsecutive >= 10) {
                        throw IllegalStateException(
                            "帧验签连续失败 $hmacConsecutive 次，疑似密钥不一致或数据被篡改")
                    }
                    continue
                }
                fb.len = plainLen
                hmacConsecutive = 0
                // 到达间隔统计 + 解码都走统一出口，与 UDP 路径同一口径。
                onDecodedFrameOwned(fb)
            }
            // 若是收到 subtype=6 从 TCP 跳出（udpTransport 已恢复非 standby），外层继续进 UDP 控制循环；
            // 否则为正常退出。
            if (udpTransport == null || udpTransport!!.standby) break
            }

            // 正常结束路径的收尾（异常路径由 finally 兜住，逻辑一致）
            jpegChannel?.close()
            renderJob?.cancel()
            udpTransport?.let { t ->
                val s = t.snapshot()
                android.util.Log.i("TethrLinkUdp",
                    "收尾 frames=${s.delivered} drop=${s.dropped} nack=${s.nacks} " +
                    "pong=${s.heartbeatPongs}/${s.pongs}（心跳/全部）ping=${s.pings}")
                // RTT 单独打一行，格式固定，方便直接 grep 出来做对比：
                //   adb logcat -s TethrLinkRtt | grep "^RTT UDP"
                val r = s.rtt
                if (r.n > 0) {
                    android.util.Log.i("TethrLinkRtt",
                        "RTT UDP avg=${r.avg} p50=${r.p50} p95=${r.p95} " +
                        "max=${r.max} n=${r.n}")
                } else {
                    android.util.Log.i("TethrLinkRtt", "RTT UDP 无样本（会话太短）")
                }
                t.sendBye()
                t.stop()
            }
            udpTransport = null
            decoder?.release()
            socket.close()
            if (activeSocket === socket) activeSocket = null

        } catch (e: Exception) {
            android.util.Log.i("TethrLink", "stream failed: ${e.javaClass.simpleName}: ${e.message}")
            // **Wi-Fi 的"发现到了却连不上"** —— 这是校园网/公司网里最常见
            // 的一种：广播是 UDP，能穿过去，但 AP 的客户端隔离把同一个
            // BSSID 内部的 unicast（也就是 TCP 握手）全丢了。表现就是
            // "界面显示已找到服务器，点了却超时"，而服务端日志里一条
            // 连接尝试都没有。
            //
            // 两根拐杖，按优先级：
            //   ① 用户手填过 addr_wifi → 直接改用手填地址（preferManualWifiAddr）；
            //   ② 没填过 → 累计失败次数，到阈值后把该地址拉黑，退回扫描。
            //
            // **不做 ②的话就是一个死循环**：discoveredIp 一旦设上就没人
            // 清，每次重连都撞同一个连不上的地址 —— 表现正是"发现成功、
            // 连上、断开、重新发现"，永不停歇。
            if (savedMode() == "wifi" &&
                (e is java.net.SocketTimeoutException ||
                 e is java.net.ConnectException ||
                 e is java.net.NoRouteToHostException)
            ) {
                val attempted = "$ip:$port"
                // 不再拿 attempted 去和 `discoveredIp` 比字符串。
                // 之前那段条件是 `attempted == "$discoveredIp:$discoveredPort"`，
                // 而 discoveredIp 随时可能被发现流程/网络回调清空，watchdog
                // 重连时用的又是 lastKnownIp —— 只要两者差一点，计数就恒为 0，
                // 阈值永远达不到，**拉黑形同虚设**（实测：失败 10 次仍在重试）。
                // 现在只认"这次连的是哪个地址"，不看它从哪来。
                val fails = ++discoveryAddrFails
                val hasManual = addrFor("wifi").isNotBlank()
                if (hasManual && !preferManualWifiAddr) {
                    preferManualWifiAddr = true
                    withContext(Dispatchers.Main) {
                        appendLog("发现到的地址连不上（可能被 AP 隔离拦住），改用你填的地址")
                    }
                } else if (!hasManual && fails >= DISCOVERY_ADDR_FAIL_LIMIT) {
                    discoveryAddrBlocked = attempted
                    discoveryAddrFails = 0
                    android.util.Log.i("TethrLink",
                        "地址 $attempted 连续失败 $DISCOVERY_ADDR_FAIL_LIMIT 次，已拉黑")
                    withContext(Dispatchers.Main) {
                        appendLog(
                            "$attempted 连续 $DISCOVERY_ADDR_FAIL_LIMIT 次连不上" +
                            "（网络可能禁止设备互访），已暂停自动重连")
                        // 只说"连不上"用户不知道下一步做什么。这里给两条
                        // **这个网络下真的能走通**的路子：
                        //   · 手填地址（走能通的链路，例如 SSH 反向隧道）；
                        //   · 换成 USB 或 Tailscale（绕开 AP 隔离）。
                        android.widget.Toast.makeText(
                            act,
                            "这个网络禁止设备互访（校园网/公司网常见）。\n" +
                            "请改用 USB 数据线，或点「电脑地址」手填一条能通的地址",
                            android.widget.Toast.LENGTH_LONG,
                        ).show()
                    }
                }
            }
            // 原来这里把所有异常静默吞掉，用户手动连接失败时界面毫无
            // 反馈（"点了没反应"）。恢复期的读超时仍然保持静默，但其它
            // 失败必须让用户看见原因。
            if (e is MainActivityV2.ServerPausedException) {
                // 服务端主动停的：不是故障，只留一行日志，安静退回连接
                // 界面。走下面的分支会弹"连接失败"对话框，把用户自己
                // 点停止这件事报成错误。
                serverPaused = true
                autoReconnecting = false
                highColorFallbackRetry = false
                withContext(Dispatchers.Main) {
                    hideFailBanner()
                    appendLog(e.message ?: "服务端已停止投屏")
                }
            } else if (isActive && savedMode() == "tail" &&
                e !is kotlinx.coroutines.CancellationException
            ) {
                // Tailscale 模式下 connect 超时也会抛 SocketTimeoutException，
                // 不能被下面的通用超时静默分支吞掉：显式弹窗告知原因并给入口。
                val kind = e.javaClass.simpleName
                val reason = "$kind: ${e.message?.takeIf { it.isNotBlank() } ?: "无详细信息"}"
                withContext(Dispatchers.Main) {
                    appendLog("虚拟组网连接失败 — $reason")
                    showTailscaleFailureDialog(reason, "$kind ${e.message ?: ""}", ip, port)
                }
            } else if (isActive &&
                e !is java.net.SocketTimeoutException &&
                e !is java.io.InterruptedIOException &&
                e !is kotlinx.coroutines.CancellationException
            ) {
                // 把异常**类型**也带上：EOFException 之类常见异常的
                // message 是 null，只拼 message 会得到 "no detail"，
                // 弹窗里的关键字匹配（EOF / desync / 解码器）也全部失效。
                val kind = e.javaClass.simpleName
                val reason = "$kind: ${e.message?.takeIf { it.isNotBlank() } ?: "无详细信息"}"
                withContext(Dispatchers.Main) { appendLog("Connection failed — $reason") }
                // SSH 模式是自动重连的：每 2~6 秒一次，每次都弹窗等于刷屏。
                // 只在连续失败 5 次（约半分钟）后才提示 —— 那基本可以确定
                // 是隧道没开，而不是"隧道正在建立"。
                val isSsh = savedMode() == "ssh"
                if (isSsh) sshFailStreak++
                if (!isSsh || sshFailStreak >= 5) {
                    withContext(Dispatchers.Main) {
                        showConnectFailureDialog(reason, "$kind ${e.message ?: ""}", ip, port)
                        if (isSsh) sshFailStreak = 0
                    }
                }
            }
        } finally {
            // 先关视频 socket：异常 / 取消路径原来完全没关（只有正常退出
            // 那条路才 close），服务端 tlstream 要等 20s 写超时才退出，
            // 期间会话锁不放、新连接全吃 BUSY。
            runCatching { socket?.close() }
            if (activeSocket === socket) activeSocket = null
            // 剪贴板通道：独立 TCP，会话结束就断开，避免残留连接被
            // 下一次会话当成"已占用"。
            clipboardSync?.stop()
            clipboardSync = null
            // 停带宽上报监听（8766 端口要还给下一次会话）
            statsChannel.stop()
            // UDP 视频通道：先 BYE 再关。不先通知的话服务端要等 6s 心跳
            // 超时才释放会话，那 6s 里再点连接会被判 TL BUSY。
            udpTransport?.let { t ->
                t.sendBye()
                t.stop()
            }
            udpTransport = null
            pendingStreamHead = null
            surfaceView.removeCallbacks(boardTicker)
            // 看板刷新也跟着停：它自己带 streaming 判断，但把回调一起
            // 摘掉更干净 —— 会话结束后面板上不该再有任何东西在动。
            surfaceView.removeCallbacks(boardTicker)
            // Tear down touch state with the connection: no button must be
            // left "held" from this session, and no stale interpreter or
            // output stream must survive into the next one.
            inputSupported     = false
            selfDrawnCursorStream = false
            inputOutputStream  = null
            gestureInterpreter = null
            touchGestureActive = false
            inputHandler.removeCallbacks(longPressPoll)
            inputHandler.removeCallbacks(nativeLongPressRunnable)
            applyLongPressActions(longPressDetector.reset())
            tapDragEscalator.reset()
            cancelTouchPointerGesture()
            inputHandler.removeCallbacks(flingRunnable)
            jpegChannel?.close()
            renderJob?.cancel()
            // 解码器必须在这里释放。异常路径（EOF / 读超时 / 协议失步）
            // 会跳过 try 里最后那段收尾，MediaCodec 实例因此泄漏；泄漏
            // 几次之后下一次 configure 就失败，画面停在上一帧 —— 用户
            // 看到的就是"断线后连不上、界面卡在最后一帧"。
            try { decoder?.release() } catch (_: Exception) {}
            decoder = null
            activeDecoder = null

            // 会话结束（无论成功断开还是连接失败），放开"连接中"闸门，
            // 让下一次尝试能进来。放在这里而不是 success 路径上：
            // 连接失败正是最需要重试的场景，漏放就会永久锁死。
            connecting.set(false)

            // 旧尝试期间排队的新目标（切换设备 / 手填新地址）：立刻改连，
            // 不再回到旧地址的发现/自动重连路径。
            val queued = pendingConnect
            if (queued != null) {
                pendingConnect = null
                streaming = false
                autoReconnecting = false
                withContext(Dispatchers.Main) {
                    hideFailBanner()
                    unlockOrientation()
                    applyRefreshRateHint(0)
                    surfaceView.visibility = View.GONE
                    hideFpsPill()
                    streamOverlay.visibility = View.GONE
                    composeUiContainer.visibility = View.VISIBLE
                    startStreaming(queued.first, queued.second)
                }
                return@launch
            }

            // A retry already owns the session — leave `streaming` set
            // and don't restart discovery underneath it.
            if (!handedOff) {
                // Cleared *before* discovery is restarted. The listener's
                // loop guard reads this, and it used to read
                // `streamJob?.isActive` instead — still true right here,
                // inside this job's own finally — so the fresh listener
                // could exit before its first receive() and discovery
                // would die silently with nothing to bring it back.
                streaming = false

                // 无论如何都要离开推流界面：把 SurfaceView 藏起来（否则
                // 它保留着最后一帧，看起来像"还连着但点不动"），并立即
                // 显示连接界面。以前只有 USB 共享的情形才走 Scanning，
                // Wi-Fi / Tailscale 断线时停在 startStateLoop() 里，界面
                // 迟迟不回退，用户就只能盯着冻结的画面。
                val keepSurfaceForReconnect =
                    (autoReconnecting || highColorFallbackRetry) && !serverPaused && !userEndedSession
                withContext(Dispatchers.Main) {
                    inputHandler.removeCallbacks(pointerKeepalive)
                    lastMoveX = -1f
                    lastMoveY = -1f
                    if (!keepSurfaceForReconnect) {
                        unlockOrientation()
                        // 交还刷新率偏好：不退的话平板上网/看别的会一直
                        // 被钉在高刷，白耗电。
                        applyRefreshRateHint(0)
                        surfaceView.visibility   = View.GONE
                        hideFpsPill()
                        streamOverlay.visibility = View.GONE
                        composeUiContainer.visibility = View.VISIBLE
                    } else {
                        // 无缝重连期间保留最后一帧画面，只隐藏覆盖层和帧率胶囊
                        streamOverlay.visibility = View.GONE
                        hideFpsPill()
                    }
                }

                if (highColorFallbackRetry && !serverPaused && !userEndedSession) {
                    highColorFallbackRetry = false
                    watchdogJob?.cancel()
                    watchdogJob = null
                    withContext(Dispatchers.Main) {
                        showFailBanner("解码器不兼容高色深，正在回退标准色彩重连…", ip, port)
                        startStreaming(ip, port)
                    }
                } else if (serverPaused) {
                    autoReconnecting = false
                    // 服务端主动停的：只把界面切回"扫描中"，**不**自动
                    // 重连。自动重连会立刻失败并弹对话框，而用户此刻看到
                    // 的应该是"回到连接页"，不是一条错误。
                    showConnectionState(ConnectionState.Scanning)
                    startStateLoop()
                } else if (keepSurfaceForReconnect) {
                    // 自动重连等待中：保留最后一帧画面，交由 watchdog 或 SSH 守护循环发起重连。
                    if (savedMode() == "ssh" && stateJob?.isActive != true) startSshConnectLoop()
                } else if (savedMode() == "ssh") {
                    // 什么都别做：SSH 的守护循环（startSshConnectLoop）
                    // 还在 join 这次会话，join 返回后它会自己退避重试。
                    // 这里若再调一次 startSshConnectLoop()，就会 cancel 掉
                    // 那个正睡在 delay() 里的循环、另起一个立刻连接的 ——
                    // 失败再进 finally 再起一个，形成 400ms 一次的死循环
                    // （服务端一直回 TLBUSY，客户端永远连不上）。
                    // 只有当守护循环真的不在了（被别处取消）才补一个。
                    if (stateJob?.isActive != true) startSshConnectLoop()
                } else if (savedMode() == "usb" && com.tethrlink.util.UsbTether.isTetherActive()) {
                    showConnectionState(ConnectionState.Scanning)
                    // 同一条理由：已经确认连不上的地址不要当成 pendingIp
                    // 又塞回去，否则发现流程一进来就直奔那个死地址。
                    if (discoveryAddrBlocked == "$ip:$port") {
                        startDiscoveryListener()
                    } else {
                        startDiscoveryListener(autoConnectIp = ip, autoConnectPort = port)
                    }
                } else {
                    // 先把状态切到"可重连"的一屏再启动状态轮询；轮询随后
                    // 会按 USB 情况细化成 NoUsb / TetherOff。
                    showConnectionState(ConnectionState.Scanning)
                    startStateLoop()
                }
            }
        }
    }
}

// ── Rendering ─────────────────────────────────────────────────────────────

internal fun MainActivityV2.drawFrame(bitmap: android.graphics.Bitmap) {
    val holder: SurfaceHolder = surfaceView.holder
    val canvas: Canvas = holder.lockCanvas() ?: return
    try {
        canvas.drawColor(android.graphics.Color.BLACK)
        val bmpW = bitmap.width.toFloat()
        val bmpH = bitmap.height.toFloat()
        val canW = canvas.width.toFloat()
        val canH = canvas.height.toFloat()
        val scale = minOf(canW / bmpW, canH / bmpH)
        val drawW = bmpW * scale
        val drawH = bmpH * scale
        val left  = (canW - drawW) / 2f
        val top   = (canH - drawH) / 2f
        val dst   = android.graphics.RectF(left, top, left + drawW, top + drawH)
        canvas.drawBitmap(bitmap, null, dst, null)
        // 诊断：实际解码出的位图尺寸 vs 握手报的尺寸 vs 画布尺寸。
        // 三者不一致就说明输入换算的基准是错的（会表现为整体偏移）。
        android.util.Log.i("TethrLinkDraw", buildString {
            append("canvas=").append(canW.toInt()).append('x').append(canH.toInt())
            append(" bitmap=").append(bmpW.toInt()).append('x').append(bmpH.toInt())
            append(" handshake=").append(streamWidthPx).append('x').append(streamHeightPx)
            append(" dst=").append(left.toInt()).append(',').append(top.toInt())
                .append(' ').append(drawW.toInt()).append('x').append(drawH.toInt())
        })
    } finally {
        holder.unlockCanvasAndPost(canvas)
    }
}

