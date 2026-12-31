package com.tethrlink

import com.tethrlink.connect.applySettingsToUi
import com.tethrlink.connect.startDiscoveryListener
import com.tethrlink.settings.addrFor
import com.tethrlink.settings.prefs
import com.tethrlink.settings.saveAddrFor
import com.tethrlink.settings.saveBitrate
import com.tethrlink.settings.saveFps
import com.tethrlink.settings.saveMirror
import com.tethrlink.settings.saveMode
import com.tethrlink.settings.saveResolution
import com.tethrlink.settings.saveScale
import com.tethrlink.settings.savedMode
import com.tethrlink.ui.isTailscaleAddress
import java.net.InetSocketAddress
import java.net.Socket
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
/**
 * 从 MainActivityV2 拆出来的。
 *
 * 这些函数原本都是 Activity 的成员，改成扩展函数是为了**零逻辑改动**地搬家：
 * 函数体一个字没动，`this` 仍然是那个 Activity，只是换了文件。
 * 它们依赖的字段在 Activity 里由 private 放宽到了 internal。
 */

    // ── Streaming ─────────────────────────────────────────────────────────────

    /**
     * 测链路 + 读平板能力 → 给出整套配置推荐。
     *
     * 为什么要做：现在参数有 8 项（接入/延迟/帧率/分辨率/屏幕/显示模式/缩放/码率），
     * 用户不可能知道"我这台机器该选什么"。这里用两次测量把答案算出来：
     *   ① TCP 建连 RTT（5 次取平均）—— 反映链路质量，不需要服务端配合
     *   ② 平板面板参数（分辨率 / 刷新率 / 密度）
     * 然后把每项推荐值列出来，一键应用。
     */
    internal fun MainActivityV2.testAndRecommend(device: com.tethrlink.input.RegisteredDevice? = null) {
        // withContext/launch 里的 `this` 是 CoroutineScope，不是 Activity。
        // 顶层扩展函数又没有 this@MainActivityV2 这种标签，只能先捕获一份。
        val ctx = this
        if (measureJob?.isActive == true) return
        if (device != null) {
            android.widget.Toast.makeText(
                this,
                if (englishState.value) "Testing ${device.name}…" else "正在测速 ${device.name}…",
                android.widget.Toast.LENGTH_SHORT,
            ).show()
        }
        val targetMode = device?.mode ?: savedMode()
        val deviceHost = device?.takeIf { it.mode != "usb" && it.host.isNotBlank() }
        val host: String
        val port: Int
        if (deviceHost != null) {
            host = deviceHost.host.trim()
            port = deviceHost.port
        } else {
            // 候选：发现的地址优先，记忆地址只作兜底 ——
            // USB 网络共享每次重连 IP 都可能变（实测从 .160 变成 .203），
            // 直接信记忆地址会连到空气里，测速永远"测不到"。
            val mode0 = savedMode()
            val rawAddr = addrFor(mode0)
            val resolved = resolveHost()
            if (resolved == null) {
                // 广播没收到、记忆地址也不通 → 重启一次监听再等
                startDiscoveryListener()
                android.widget.Toast.makeText(
                    this,
                    if (englishState.value) "Server not found — make sure the PC is running TethrLink"
                    else "没找到服务端，请确认电脑端已启动",
                    android.widget.Toast.LENGTH_LONG
                ).show()
                return
            }
            // 记忆地址兜底成功时更新一下，下次直接命中
            saveAddrFor(mode0, resolved, DEFAULT_SERVER_PORT)
            host = resolved
            port = if (rawAddr.contains(':')) rawAddr.substringAfterLast(':').toIntOrNull() ?: DEFAULT_SERVER_PORT
                   else DEFAULT_SERVER_PORT
        }

        if (measureJob?.isActive == true) return      // 已在测，别叠加
        measureJob = ioScope.launch {
            // 倒计时：测速要 3~6 秒，没有反馈用户会以为没点到。
            val en0 = englishState.value
            val ticker = launch {
                var left = 6
                while (left > 0) {
                    measureStatusState.value =
                        if (en0) "Testing… ${left}s" else "测速中… ${left}s"
                    kotlinx.coroutines.delay(1000)
                    left--
                }
            }
            val (rttMs0, jitterMs) = measureRttMs(host, port)
            val thrMbps = measureThroughputMbps(host)
            // 抖动大说明无线不稳，按"更差一档"处理，避免推荐到会掉帧的档位
            val rttMs = if (rttMs0 < 0) -1L else rttMs0 + jitterMs / 2
            val dm = resources.displayMetrics
            // 用**当前实际**刷新率，不看"支持的最高值"。
            // 教训：不少厂商会把某些场景的刷新率锁死（标称 144，实际常年 60/50），
            // 按 supportedModes 的最高值推荐会给出这块屏根本跑不到的帧率。
            // 宁可保守按实际值，也不给用户一个兑现不了的数字。
            val panelHz = try {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay.refreshRate
            } catch (_: Exception) { 60f }
            val longSide = maxOf(dm.widthPixels, dm.heightPixels)

            // ── 推荐规则：以**实测吞吐**为主，RTT/抖动只做修正 ──────────
            // 但 Tailscale / VPN 组网地址只承载握手和控制连接，实际视频走
            // P2P UDP 直连；拿组网中继的 TCP 测速当上限会把好链路误判成
            // 弱网（例如中继 1~3Mbps → 推荐 30fps/720p/2Mbps）。此时按
            // 最近一次真实 P2P 会话的 RTT/码率，或 P2P 直连档位下限评估。
            val overlayTarget = targetMode == "tail" ||
                runCatching { isTailscaleAddress(host) || isLocalVpnOverlayPeer(host) }
                    .getOrDefault(false)
            var eff = if (thrMbps > 0) thrMbps else 0.0
            var rttForFps = rttMs
            var p2pNote: String? = null
            if (overlayTarget) {
                val lastAt = prefs().getLong("p2p_last_at", 0L)
                val lastRtt = prefs().getInt("p2p_last_rtt", -1)
                val lastFps = prefs().getInt("p2p_last_fps", 0)
                val lastKbps = prefs().getInt("p2p_last_kbps", 0)
                val fresh = lastAt > 0 &&
                    System.currentTimeMillis() - lastAt <= 24L * 3600L * 1000L &&
                    lastRtt > 0
                val p2pFloor = if (fresh && lastKbps > 0) {
                    maxOf(lastKbps / 1000.0 * 1.5, 15.0)
                } else {
                    25.0
                }
                eff = maxOf(eff, p2pFloor)
                rttForFps = if (fresh) {
                    val tcp = rttMs.takeIf { it > 0 } ?: lastRtt.toLong()
                    minOf(tcp, lastRtt.toLong())
                } else if (rttMs > 0) {
                    minOf(rttMs, 45L)
                } else {
                    45L
                }
                val enN = englishState.value
                p2pNote = if (fresh) {
                    if (enN) "P2P video link (last session): RTT ${lastRtt}ms" +
                        (if (lastKbps > 0) ", ${lastKbps / 1000} Mbps" else "") +
                        (if (lastFps > 0) ", ${lastFps} fps" else "") +
                        ". Overlay TCP test is relay-limited and not used as the video cap."
                    else "P2P 视频链路（最近一次会话实测）：RTT ${lastRtt}ms" +
                        (if (lastKbps > 0) "、${lastKbps / 1000}Mbps" else "") +
                        (if (lastFps > 0) "、${lastFps}fps" else "") +
                        "；组网 TCP 测速经中继受限，不作为视频上限。"
                } else {
                    if (enN) "Overlay address is used for handshake/control only; video runs over P2P UDP. Recommending with the P2P direct profile (≥25 Mbps / low RTT)."
                    else "组网地址只用于握手/控制，视频走 P2P UDP 直连；按 P2P 直连档位（≥25Mbps / 低延迟）评估。"
                }
            }
            val bitrate = when {
                eff <= 0    -> 3000
                // 下限 500k 而不是 1000k：弱网实测 0.3Mbps 时，
                // 推 1Mbps 只会把链路压死，500k 至少还能出画面。
                else -> (eff * 1000 * 0.7).toInt().coerceIn(500, 20000)
            }
            // 帧率同时受**带宽**和**延迟**约束：
            // 带宽够但 RTT 高（典型 Tailscale / 弱信号）时，120fps 只会让
            // 每帧都更晚到、抖动更明显 —— 降到 60 反而更顺。
            val highFpsOk = rttForFps <= 0 || rttForFps <= 60
            // 可选档位只有 30/60/90/120/144 —— 推荐值必须落在这些档上，
            // 否则"推荐 50fps"这种值用户根本选不了。
            // 取「不超过实际刷新率的最大档」；都不满足时退到 30。
            val steps = intArrayOf(144, 120, 90, 60, 30)
            val panelCap = steps.firstOrNull { it <= panelHz.toInt() + 1 } ?: 30
            val fps = when {
                eff >= 20 && highFpsOk -> minOf(panelCap, 144)
                eff >= 8  -> minOf(panelCap, 60)
                eff > 0   -> 30
                else      -> 60
            }
            // 高度档而不是固定像素：宽度跟着面板比例走，换设备仍然合适。
            val res = when {
                eff >= 20 && longSide >= 2000 -> "pc"
                eff >= 6 -> "h1080"
                eff > 0  -> "h720"
                else -> "h1080"
            }
            // 接入方式是**既成事实**（你现在怎么连的），不是可推荐项 ——
            // 之前按 RTT 推成 WIFI/TAIL，用户明明插着 USB 却被告知"推荐 WIFI"，很怪。
            val mode = targetMode
            ticker.cancel()
            measureStatusState.value = null
            val en = englishState.value
            val summary = buildString {
                if (en) {
                    append(if (overlayTarget) "TCP throughput (overlay): " else "Throughput: ")
                    append(if (thrMbps > 0) String.format(java.util.Locale.US, "%.1f Mbps", thrMbps) else "not reachable (conservative)")
                    append('\n')
                    append("RTT: ").append(if (rttMs <= 0) "n/a" else "${rttMs} ms")
                    if (rttMs > 0 && jitterMs > 0) append(" (jitter ").append(jitterMs).append(" ms)")
                    append('\n')
                    if (overlayTarget) {
                        append(String.format(java.util.Locale.US, "P2P video estimate: %.1f Mbps / %d ms\n", eff, rttForFps))
                    }
                    p2pNote?.let { append(it).append('\n') }
                    append("Panel: ").append(dm.widthPixels).append("×").append(dm.heightPixels)
                    append(" · ").append(panelHz.toInt()).append(" Hz\n\n")
                    append("Recommended\n")
                    append("Link (current): ").append(mode.uppercase()).append('\n')
                    append("Frame rate: ").append(fps).append(" fps\n")
                    append("Resolution: ").append(when (res) {
                        "pc" -> "Fit (PC aspect)"
                        "h720" -> "720 tall"
                        "h1080" -> "1080 tall"
                        "h1440" -> "1440 tall"
                        else -> res
                    }).append('\n')
                    append("Bitrate: ").append(bitrate / 1000).append(" Mbps\n")
                    append("View mode: Extend\nScaling: FIT")
                    append("\n\nNote: some vendors cap the panel refresh rate, so the achieved fps may be lower than recommended.")
                } else {
                    append(if (overlayTarget) "实测吞吐（组网 TCP）：" else "实测吞吐：")
                    append(if (thrMbps > 0) String.format(java.util.Locale.US, "%.1f Mbps", thrMbps) else "测不到（走保守值）")
                    append('\n')
                    append("链路 RTT：").append(if (rttMs <= 0) "测不到" else "${rttMs} ms")
                    if (rttMs > 0 && jitterMs > 0) append("（抖动 ").append(jitterMs).append(" ms）")
                    append('\n')
                    if (overlayTarget) {
                        append(String.format(java.util.Locale.US, "P2P 视频评估：%.1f Mbps / %d ms\n", eff, rttForFps))
                    }
                    p2pNote?.let { append(it).append('\n') }
                    append("平板面板：").append(dm.widthPixels).append("×").append(dm.heightPixels)
                    append(" · ").append(panelHz.toInt()).append(" Hz\n\n")
                    append("推荐配置\n")
                    append("当前接入：").append(mode.uppercase()).append('\n')
                    append("帧率：").append(fps).append(" fps\n")
                    append("分辨率：").append(when (res) {
                        "pc" -> "适配（按主屏比例）"
                        "h720" -> "720 高"
                        "h1080" -> "1080 高"
                        "h1440" -> "1440 高"
                        else -> res
                    }).append('\n')
                    append("码率：").append(bitrate / 1000).append(" Mbps\n")
                    append("显示模式：扩展\n缩放方式：等比留边")
                    append("\n\n注：部分厂商会限制屏幕刷新率，实际帧率可能低于推荐值。")
                }
            }
            withContext(Dispatchers.Main) {
                val titleText = (if (en) "Link test & recommendation" else "测速结果与推荐") +
                    (device?.let { " · ${it.name}" } ?: "")
                android.app.AlertDialog.Builder(ctx)
                    .setTitle(titleText)
                    .setMessage(summary)
                    .setPositiveButton(if (en) "Apply" else "应用推荐") { _, _ ->
                        saveFps(fps)
                        saveResolution(res)
                        saveBitrate(bitrate)
                        saveScale("fit")
                        saveMirror(false)
                        saveMode(mode)
                        if (device != null) {
                            if (device.mode != "usb" && device.host.isNotBlank()) {
                                saveAddrFor(device.mode, device.host, device.port)
                            }
                            com.tethrlink.input.DeviceRegistry.setActiveId(ctx, device.id)
                            activeDeviceIdState.value = device.id
                        }
                        applySettingsToUi()
                        android.widget.Toast.makeText(ctx, "已应用，重新连接后生效", android.widget.Toast.LENGTH_LONG).show()
                    }
                    .setNegativeButton(if (en) "Cancel" else "取消", null)
                    .show()
            }
        }
    }


    /**
     * 测链路质量：10 次 TCP 建连，**丢弃前 2 次**后取均值，并给出抖动。
     *
     * 为什么比之前更久、更多次：
     *  - 无线链路的第一次建连常常包含 ARP / 省电唤醒 / 路由收敛，明显偏慢，
     *    直接平均会把结果拉坏 → 前两次丢掉。
     *  - 单次采样在 Wi-Fi 上波动可达几十毫秒，5 次不足以代表 → 提到 10 次。
     *  - 超时从 1.2s 提到 2s，覆盖弱信号下的重传。
     * 返回 Pair(平均 RTT, 抖动=最大-最小)；全部失败返回 (-1, 0)。
     */
    /**
     * 解析要连的主机：**广播优先，记忆地址兜底**。
     *
     * 纯广播有个现实问题：部分机型/网络下收不到 255.255.255.255 的 UDP 广播，
     * 于是"永远找不到服务端"。但记忆地址也不能盲信（USB 共享的 IP 会变），
     * 所以兜底前先探一次可达性 —— 通则用，不通就当没有。
     */
    internal fun MainActivityV2.resolveHost(): String? {
        discoveredIp?.let { return it }
        val raw = addrFor(savedMode())
        val host = raw.substringBeforeLast(':', "").ifBlank { null } ?: return null
        return if (quickReachable(host, DEFAULT_SERVER_PORT)) host else null
    }


    /** 800ms 内能不能建连 —— 用来在"发现地址 / 记忆地址"里挑一个活着的。 */
    internal fun MainActivityV2.quickReachable(host: String, port: Int): Boolean = try {
        java.net.Socket().use { it.connect(java.net.InetSocketAddress(host, port), 800) }
        true
    } catch (_: Exception) {
        false
    }


    /**
     * 实测吞吐（Mbps）：连到服务端的测速端口，读 2 秒，按收到的字节数算。
     *
     * 为什么不只看 RTT：延迟低 ≠ 带宽够。拥挤的 Wi-Fi 可能 3ms 却只有 2Mbps，
     * 用它推荐 2K@120 必然卡。这个数字才是"能推多高的码率"的真实依据。
     */
    internal fun MainActivityV2.measureThroughputMbps(host: String, port: Int = SPEEDTEST_PORT): Double {
        var total = 0L
        try {
            val sock = java.net.Socket()
            sock.connect(java.net.InetSocketAddress(host, port), 1500)
            sock.soTimeout = 1500
            // **短时突发，不设上限**。
            // 之前为了防黑屏把读取限到 40 Mbps，结果四种链路全测出 41~42 Mbps，
            // 完全分不出 USB 和 Tailscale 的差别 —— 测出来的"带宽"其实是限速值。
            // 改成全速跑 600ms：够估容量，又短到视频最多丢一两帧。
            sock.receiveBufferSize = 256 * 1024
            val buf = ByteArray(256 * 1024)
            val t0 = System.nanoTime()
            val deadline = t0 + 600_000_000L
            while (System.nanoTime() < deadline) {
                val n = sock.getInputStream().read(buf)
                if (n <= 0) break
                total += n
            }
            val seconds = (System.nanoTime() - t0) / 1e9
            sock.close()
            return if (seconds > 0.1) total * 8.0 / seconds / 1e6 else -1.0
        } catch (_: Exception) {
            return -1.0
        }
    }


    internal fun MainActivityV2.measureRttMs(host: String, port: Int): Pair<Long, Long> {
        val samples = ArrayList<Long>()
        repeat(10) {
            try {
                val t0 = System.nanoTime()
                java.net.Socket().use { s ->
                    s.connect(java.net.InetSocketAddress(host, port), 2000)
                }
                samples.add((System.nanoTime() - t0) / 1_000_000)
            } catch (_: Exception) { /* 忽略单次失败，无线本来就会丢 */ }
        }
        if (samples.size < 3) return Pair(-1, 0)
        val usable = samples.drop(2)          // 丢掉前两次（含冷启动）
        val avg = usable.average().toLong()
        val jitter = usable.maxOrNull()!! - usable.minOrNull()!!
        return Pair(avg, jitter)
    }

