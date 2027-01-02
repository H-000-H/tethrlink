package com.tethrlink.session

import android.os.SystemClock
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import com.tethrlink.MainActivityV2
import com.tethrlink.canSendRealtimeInputOverUdp
import com.tethrlink.isLocalVpnOverlayPeer
import com.tethrlink.isPrivateLanAddress
import com.tethrlink.net.LinkStats
import com.tethrlink.net.NetScope
import com.tethrlink.net.StatsChannel
import com.tethrlink.settings.requestedTouchMode
import com.tethrlink.settings.userWantsFps
import com.tethrlink.ui.isTailscaleAddress

/**
 * 投屏叠加看板与链路统计视图逻辑（与 [MainActivityV2] 解耦）。
 */
internal fun MainActivityV2.currentLatencyMs(): Int {
    if (measuredLatencyMs < 0) return -1
    if (measuredLatencyAtMs <= 0L) return measuredLatencyMs
    val age = SystemClock.elapsedRealtime() - measuredLatencyAtMs
    return if (age <= 3000L) measuredLatencyMs else -1
}

internal fun MainActivityV2.mergeStats(raw: LinkStats): LinkStats {
    val old = mergedStats ?: LinkStats()
    fun keepD(new: Double, prev: Double) = if (new >= 0) new else prev
    fun keepI(new: Int, prev: Int) = if (new >= 0) new else prev
    return LinkStats(
        mbps          = keepD(raw.mbps, old.mbps),
        kbps          = if (raw.kbps > 0) raw.kbps else old.kbps,
        fps           = keepI(raw.fps, old.fps),
        maxFps        = if (raw.maxFps > 0) raw.maxFps else old.maxFps,
        srcFps        = keepI(raw.srcFps, old.srcFps),
        peakBlockMs   = keepD(raw.peakBlockMs, old.peakBlockMs),
        congCount     = keepI(raw.congCount, old.congCount),
        droppedFrames = keepI(raw.droppedFrames, old.droppedFrames),
        wideLink      = keepI(raw.wideLink, old.wideLink),
        receivedAtMs  = raw.receivedAtMs,
    )
}

internal fun MainActivityV2.applyLinkStats(raw: LinkStats) {
    val s = mergeStats(raw)
    mergedStats = s
    lastLinkStats = s
    overlayBitrate.text = StatsChannel.formatBitrate(s.mbps, s.kbps)

    if (s.droppedFrames >= 0) {
        droppedPerSec = s.droppedFrames
        lastDroppedSeen = s.droppedFrames
    }

    val lat = currentLatencyMs()
    overlayLatency.text = if (lat >= 0) "$lat ms" else "--"
    overlayLatency.setTextColor(
        when {
            lat < 0 -> COLOR_DIM
            lat <= 40 -> COLOR_GOOD
            lat <= 90 -> COLOR_WARN
            else -> COLOR_BAD
        }
    )

    refreshDropChip()

    val peak = s.peakBlockMs
    overlayStall.text = if (peak >= 0) "${peak.toInt()} ms" else "--"
    overlayStall.setTextColor(
        when {
            peak < 0 -> COLOR_DIM
            peak < 20 -> COLOR_GOOD
            peak < 80 -> COLOR_WARN
            else -> COLOR_BAD
        }
    )

    val src = s.srcFps
    val enc = s.fps
    overlaySrcFps.text = if (src >= 0 && enc >= 0) "$src/$enc" else "--"
    overlaySrcFps.setTextColor(
        when {
            src < 0 || enc < 0 -> COLOR_DIM
            src > 0 && enc > 0 && enc < src * 0.8 -> COLOR_WARN
            else -> COLOR_GOOD
        }
    )

    detailHint.text = buildBoardHint(s)
    if (detailExpanded) renderDetailPanel(s)
}

internal fun MainActivityV2.buildBoardHint(s: LinkStats): String = when {
    s.droppedFrames > 0 && droppedPerSec > 3 -> "参考帧错开 · 建议重连"
    s.peakBlockMs >= 80 -> "链路顶满 · 会自动降档"
    s.congCount > 0 -> "发送拥塞 ${s.congCount} 次"
    s.srcFps > 0 && s.fps > 0 && s.fps < s.srcFps * 0.6 -> "编码跟不上"
    else -> ""
}

internal fun MainActivityV2.renderDetailPanel(s: LinkStats) {
    detailPanel.removeAllViews()
    fun row(label: String, value: String, color: Int = COLOR_NORMAL) {
        val r = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(3), 0, dp(3))
        }
        r.addView(TextView(this).apply {
            text = label
            setTextColor(COLOR_DIM)
            textSize = 11f
            layoutParams = LinearLayout.LayoutParams(0, -2, 1f)
        })
        r.addView(TextView(this).apply {
            text = value
            setTextColor(color)
            textSize = 11f
            typeface = android.graphics.Typeface.MONOSPACE
        })
        detailPanel.addView(r)
    }

    row("实测吞吐", if (s.mbps >= 0) String.format(_sL, "%.2f Mbps", s.mbps) else "--")
    row("码率目标", if (s.kbps > 0) "${s.kbps} kbps（${s.kbps / 1000}M 档）" else "AUTO/未知")
    row("链路上限", when (s.wideLink) {
        0 -> "本地 · 高码率"
        1 -> "广域/VPN · 稳态码率"
        else -> "--"
    }, if (s.wideLink == 1) COLOR_WARN else COLOR_NORMAL)
    row("编码帧率", if (s.fps >= 0) "${s.fps} fps" else "--")
    row("应用渲染帧率", if (appRenderedFps >= 0) "$appRenderedFps fps" else "--",
        if (appRenderedFps >= 0 && s.fps >= 0 && appRenderedFps < s.fps * 0.85) COLOR_WARN else COLOR_NORMAL)
    row("本机解码丢帧", if (activeDecoder != null) "$clientDropPerSec/s（累计 ${clientDropTotal}）" else "--",
        if (clientDropPerSec > 0) COLOR_WARN else COLOR_GOOD)
    row("服务端上限", if (s.maxFps > 0) "${s.maxFps} fps" else "--")
    row("桌面源帧", if (s.srcFps >= 0) "${s.srcFps} fps" else "--")
    row("单次最长阻塞", if (s.peakBlockMs >= 0)
        String.format(_sL, "%.1f ms", s.peakBlockMs) else "--",
        if (s.peakBlockMs >= 80) COLOR_BAD else COLOR_NORMAL)
    row("拥塞次数", if (s.congCount >= 0) "${s.congCount} 次/秒" else "--",
        if (s.congCount > 0) COLOR_WARN else COLOR_NORMAL)
    row("丢弃帧", if (s.droppedFrames >= 0) "${s.droppedFrames}（本轮）" else "--",
        if (s.droppedFrames > 0) COLOR_WARN else COLOR_NORMAL)
    val latNow = currentLatencyMs()
    row("输入→画面", if (latNow >= 0) "$latNow ms" else "--")
    val ageMs = if (s.receivedAtMs > 0) SystemClock.elapsedRealtime() - s.receivedAtMs else -1L
    row("统计包龄", if (ageMs >= 0) String.format(_sL, "%.1f s 前", ageMs / 1000.0) else "--",
        if (ageMs > 3000) COLOR_BAD else COLOR_NORMAL)

    renderTransportRows { label, value, color -> row(label, value, color) }
}

internal data class ActiveLinkStatus(
    val badge: String,
    val chipText: String,
    val detailMode: String,
    val inputMode: String,
    val color: Int,
    val rttMs: Int,
    val isP2pDirect: Boolean,
)

internal fun MainActivityV2.describeActiveLink(): ActiveLinkStatus {
    val udp = udpTransport?.takeIf { it.isOpen }
    val tcpHost = lastKnownIp?.takeIf { it.isNotBlank() }
    val tcpIsVpn = tcpHost != null && (isTailscaleAddress(tcpHost) || isLocalVpnOverlayPeer(tcpHost))
    val udpEndpoint = udp?.peerEndpoint
    val udpHost = udpEndpoint?.address?.hostAddress
    val udpIsVpn = udpHost != null && (isTailscaleAddress(udpHost) || isLocalVpnOverlayPeer(udpHost))
    val udpIsLocal = udpHost != null && (
        udpHost == "127.0.0.1" ||
        isPrivateLanAddress(udpHost) ||
        NetScope.isSameSubnet(udpEndpoint.address)
    )

    val rttMs = if (udp != null) {
        val snap = udp.snapshot()
        when {
            snap.rtt.n > 0 -> snap.rtt.p50
            snap.lastRttMs >= 0 -> snap.lastRttMs.toInt()
            else -> -1
        }
    } else -1

    val udpInputActive = canSendRealtimeInputOverUdp()
    val udpInputPkts = udp?.udpInputSentCount?.get() ?: 0L
    // Tailscale/虚拟组网 IP 本身既可能是 DERP 中继，也可能是 P2P 直达：
    // 蜂窝/热点下直连 RTT 常见 60~150ms（82ms 属于正常直连），DERP 中继通常 200ms+。
    // 之前用 45ms 当阈值，会把正常直连误标成 DERP，并随 RTT 波动在 P2P / VPN·UDP 之间来回跳变。
    val overlayDirect = udpIsVpn && rttMs in 1..180

    val inputMode = when {
        udpInputActive && (!udpIsVpn || overlayDirect) ->
            if (udpInputPkts > 0) "P2P 直连 UDP（低延迟 · $udpInputPkts 包）" else "P2P 直连 UDP（低延迟）"
        udpInputActive ->
            if (udpInputPkts > 0) "VPN UDP 带内（$udpInputPkts 包）" else "VPN UDP 带内"
        tcpIsVpn -> "VPN TCP 通道"
        else -> "TCP 通道"
    }

    if (udp == null) {
        val chip = when {
            tcpHost == null -> "纯 TCP"
            tcpIsVpn -> "纯 VPN 隧道 TCP（未走 P2P）· $tcpHost"
            else -> "TCP 直连（未走 P2P）· $tcpHost"
        }
        return ActiveLinkStatus(
            badge = if (tcpIsVpn) "VPN·TCP" else "TCP",
            chipText = chip,
            detailMode = if (tcpIsVpn) "纯 VPN 隧道 TCP（未启用 P2P 视频直连）" else "TCP 直连（未走 UDP/P2P）",
            inputMode = inputMode,
            color = if (tcpIsVpn) COLOR_WARN else COLOR_NORMAL,
            rttMs = -1,
            isP2pDirect = false,
        )
    }

    if (!udpIsVpn && tcpIsVpn) {
        return ActiveLinkStatus(
            badge = "P2P",
            chipText = "P2P 视频直连（VPN 仅信令）· ${udpHost ?: "--"}",
            detailMode = "VPN 信令 + 公网 UDP P2P 视频直连（视频已绕过 VPN）",
            inputMode = inputMode,
            color = COLOR_GOOD,
            rttMs = rttMs,
            isP2pDirect = true,
        )
    }
    if (!udpIsVpn && udpIsLocal) {
        return ActiveLinkStatus(
            badge = "直连",
            chipText = "直连 UDP · ${udpHost ?: "--"}",
            detailMode = "局域网 / USB 直连 UDP",
            inputMode = inputMode,
            color = COLOR_GOOD,
            rttMs = rttMs,
            isP2pDirect = true,
        )
    }
    if (!udpIsVpn) {
        return ActiveLinkStatus(
            badge = "P2P",
            chipText = "P2P 直连 · ${udpHost ?: "--"}",
            detailMode = "P2P 公网直连 UDP",
            inputMode = inputMode,
            color = COLOR_GOOD,
            rttMs = rttMs,
            isP2pDirect = true,
        )
    }
    if (overlayDirect) {
        return ActiveLinkStatus(
            badge = "P2P",
            chipText = "P2P 覆盖网直达 · ${udpHost ?: "--"}",
            detailMode = "P2P 覆盖网 UDP 直达（虚拟组网内直连，未走 DERP 中继）",
            inputMode = inputMode,
            color = COLOR_GOOD,
            rttMs = rttMs,
            isP2pDirect = true,
        )
    }
    return ActiveLinkStatus(
        badge = "VPN·UDP",
        chipText = "VPN 隧道 UDP（疑似 DERP 中继）· ${udpHost ?: "--"}",
        detailMode = "VPN 隧道内 UDP（延迟偏高，可能经 DERP 中继转发）",
        inputMode = inputMode,
        color = COLOR_WARN,
        rttMs = rttMs,
        isP2pDirect = false,
    )
}

internal fun MainActivityV2.pillStatusText(fps: Int): String {
    val link = describeActiveLink()
    val fpsPart = if (fps >= 0) "$fps FPS" else "-- FPS"
    return if (link.rttMs >= 0) {
        "$fpsPart · ${link.badge} ${link.rttMs}ms"
    } else {
        "$fpsPart · ${link.badge}"
    }
}

internal fun MainActivityV2.refreshLinkBadgeUi() {
    val link = describeActiveLink()
    runCatching {
        overlayMode.text = link.badge
        overlayMode.setTextColor(link.color)
    }
    runCatching {
        connChip.text = link.chipText
        connChip.setTextColor(link.color)
    }
}

internal fun MainActivityV2.renderTransportRows(
    row: (String, String, Int) -> Unit,
) {
    val link = describeActiveLink()
    row("链路模式", link.detailMode, link.color)
    row("触控/鼠标", link.inputMode,
        if (canSendRealtimeInputOverUdp() && link.isP2pDirect) COLOR_GOOD else COLOR_NORMAL)
    row("帧加密",
        if (activeGcmSession) "AES-128-GCM（零拷贝 AEAD）" else "AES-256-CTR + HMAC-SHA256",
        if (activeGcmSession) COLOR_GOOD else COLOR_NORMAL)
    val touchEngineLabel = buildString {
        append(if (hostNativeTouch) "原生多点触控 + 丝滑双指滚" else "触控指针模拟")
        append(" · ")
        append(
            when (requestedTouchMode()) {
                "touch" -> "仅触控"
                "mouse" -> "仅鼠标"
                else -> "触+鼠"
            }
        )
    }
    row("触控引擎", touchEngineLabel, if (hostNativeTouch) COLOR_GOOD else COLOR_NORMAL)
    row("输入保障",
        if (canSendRealtimeInputOverUdp()) "严格单调序 + 权威位图状态对账" else "加密 TCP 有序通道",
        if (canSendRealtimeInputOverUdp()) COLOR_GOOD else COLOR_NORMAL)
    val singlePct = kotlin.math.round(singleFingerSensState.value * 100f).toInt()
    val twoPct = kotlin.math.round(twoFingerSensState.value * 100f).toInt()
    row("滑动灵敏度", "单指 ${singlePct}% · 双指 ${twoPct}%", COLOR_NORMAL)
    val udp = udpTransport
    if (udp == null) {
        row("画面通道", "TCP", COLOR_NORMAL)
        return
    }
    row("RUDP 校验",
        if (udp.fastMacEnabled) "SipHash-2-4 快速校验 + 64位 XOR FEC" else "HMAC-SHA256 + 64位 XOR FEC",
        if (udp.fastMacEnabled) COLOR_GOOD else COLOR_NORMAL)
    val snap = udp.snapshot()
    val peer = udp.peerEndpoint
    row("画面通道", "UDP" + (peer?.let { " → ${it.address.hostAddress}:${it.port}" } ?: ""),
        link.color)
    row("UDP 帧", "${snap.delivered} 帧已交付", COLOR_NORMAL)
    row("补片请求", if (snap.nacks > 0) "${snap.nacks} 次" else "0（链路干净）",
        if (snap.nacks > 0) COLOR_WARN else COLOR_GOOD)
    row("整帧放弃", if (snap.dropped > 0) "${snap.dropped} 帧" else "0",
        if (snap.dropped > 0) COLOR_BAD else COLOR_GOOD)
    row("保活", "↑${snap.pings} ↓${snap.heartbeatPongs}",
        if (!snap.heartbeatOk) COLOR_BAD else COLOR_NORMAL)
    val r = snap.rtt
    row("心跳时延",
        if (r.n == 0) "--" else "avg ${r.avg} · p95 ${r.p95} ms（n=${r.n}）",
        when {
            r.n == 0 -> COLOR_DIM
            r.p95 < 40 -> COLOR_GOOD
            r.p95 < 100 -> COLOR_WARN
            else -> COLOR_BAD
        })
    row("UDP 包", "${snap.datagrams} 收到" +
        if (snap.rejected > 0) " / ${snap.rejected} 被拒" else "",
        if (snap.rejected > 0) COLOR_WARN else COLOR_NORMAL)
    val silence = snap.silenceMs
    row("UDP 静默", if (silence >= 0) "${silence} ms" else "--",
        when {
            silence < 0 -> COLOR_DIM
            silence < 500 -> COLOR_GOOD
            silence < 2500 -> COLOR_WARN
            else -> COLOR_BAD
        })
}

internal fun MainActivityV2.transportLabel(): String = describeActiveLink().badge

internal fun MainActivityV2.dp(v: Int): Int =
    (v * resources.displayMetrics.density).toInt()

internal fun MainActivityV2.updateFpsCap(serverCap: Int) {
    val asked = userWantsFps()
    when {
        serverCap > 0 && asked > serverCap -> {
            fpsCapChip.text = "上限 $serverCap FPS"
            fpsCapChip.visibility = View.VISIBLE
        }
        panelActualHz > 0 && asked > panelActualHz -> {
            fpsCapChip.text = "面板 ${panelActualHz}Hz"
            fpsCapChip.visibility = View.VISIBLE
        }
        else -> fpsCapChip.visibility = View.GONE
    }
}

internal fun MainActivityV2.refreshDropChip() {
    val srv = droppedPerSec
    val total = (if (srv > 0) srv else 0) + clientDropPerSec
    if (srv < 0) {
        overlayDrop.text = if (activeDecoder != null) "$clientDropPerSec/s" else "--"
        overlayDrop.setTextColor(if (clientDropPerSec <= 0) COLOR_GOOD else COLOR_WARN)
        return
    }
    overlayDrop.text = "$total/s"
    overlayDrop.setTextColor(
        when {
            total <= 0 -> COLOR_GOOD
            total <= 3 -> COLOR_WARN
            else -> COLOR_BAD
        }
    )
}
