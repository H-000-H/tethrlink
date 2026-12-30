package com.tethrlink.ui

import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.view.View
import android.widget.Toast
import com.tethrlink.MainActivityV2
import com.tethrlink.connect.showConnectionState
import com.tethrlink.input.InputCodec
import com.tethrlink.hasLocalTailscaleIp
import com.tethrlink.isPrivateLanAddress
import com.tethrlink.isVpnTransportActive
import com.tethrlink.linkLabelFor
import com.tethrlink.session.startStreaming
import com.tethrlink.settings.savedMode
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import java.net.InetSocketAddress
import java.net.Socket

/**
 * 电源指令。二次确认在这里做 —— 覆层才有交互能力，服务端收到就执行。
 *
 * 误触代价很大：投屏立刻中断，而且如果没配自动登录，还得走到电脑前
 * 输密码。所以必须走弹窗，默认按钮是"取消"。
 */
internal fun MainActivityV2.confirmPower(action: Int, title: String, note: String) {
    android.app.AlertDialog.Builder(this)
        .setTitle(title)
        .setMessage(note)
        .setPositiveButton("确定") { _, _ -> sendPower(action) }
        .setNegativeButton("取消", null)
        .show()
}

internal fun MainActivityV2.sendPower(action: Int) {
    if (!inputSupported) return
    val out = inputOutputStream ?: return
    ioScope.launch {
        try {
            synchronized(inputWriteLock) {
                out.write(sealInput(InputCodec.power(action)))
                out.flush()
            }
            appendLog(if (action == 1) "已发送：重启电脑" else "已发送：关机")
        } catch (_: Exception) {
            appendLog("电源指令发送失败")
        }
    }
}





/**
 * 虚拟组网 / VPN 模式（EasyTier / Tailscale / ZeroTier / WireGuard 等）失败弹窗：
 * 取代静默超时，直接说明本机 VPN / 对端可达性诊断并提供跳转组网应用或重试按钮。
 */
internal fun MainActivityV2.showTailscaleFailureDialog(reason: String, raw: String, ip: String, port: Int) {
    val vpnActive = isVpnTransportActive(this)
    val hasOverlayIp = hasLocalTailscaleIp()
    val diag = when {
        !vpnActive && !hasOverlayIp ->
            "平板上未检测到虚拟组网 / VPN 连接（隧道未开启或已掉线）。\n" +
            "请先打开你的组网软件（EasyTier / Tailscale / ZeroTier / WireGuard）并确认已连接。"
        raw.contains("refused", true) ->
            "虚拟组网隧道已通，但目标端口 $ip:$port 拒绝连接。\n" +
            "请确认电脑端 TethrLink 服务端已启动，且电脑端已加入同一虚拟网络。"
        raw.contains("timed out", true) || raw.contains("timeout", true) ||
            raw.contains("unreachable", true) || raw.contains("EHOSTUNREACH", true) ->
            "无法通过虚拟组网连接到 $ip:$port。\n" +
            "常见原因：电脑端组网客户端（EasyTier / Tailscale / ZeroTier / WireGuard）未启动或不在同一虚拟网，或中继节点不可达。"
        else ->
            "虚拟组网连接异常：$ip:$port"
    }
    val fullMsg = "$diag\n\n详细原因：$reason"
    lastConnectErrorState.value = diag.lineSequence().firstOrNull()?.trim()
    lastConnectFailedState.value = true

    if (isFinishing || isDestroyed) return
    tailscaleErrorDialog?.dismiss()
    val knownApps = listOf(
        "com.kkrainbow.easytier" to "打开 EasyTier",
        "com.tailscale.ipn" to "打开 Tailscale",
        "com.zerotier.one" to "打开 ZeroTier",
        "com.wireguard.android" to "打开 WireGuard",
    )
    val detected = knownApps.firstNotNullOfOrNull { (pkg, label) ->
        packageManager.getLaunchIntentForPackage(pkg)?.let { it to label }
    }
    val builder = androidx.appcompat.app.AlertDialog.Builder(this)
        .setTitle("虚拟组网连接失败")
        .setMessage(fullMsg)
        .setPositiveButton(detected?.second ?: "VPN 设置") { _, _ ->
            if (detected != null) {
                runCatching { startActivity(detected.first) }
            } else {
                runCatching { startActivity(Intent(Settings.ACTION_VPN_SETTINGS)) }
            }
        }
        .setNeutralButton("重试") { _, _ ->
            userEndedSession = false
            startStreaming(ip, port)
        }
        .setNegativeButton("关闭", null)
    tailscaleErrorDialog = builder.create().also { it.show() }
}

/** 连接失败弹窗：原始错误 + 人话解读 + 一键重试。 */
internal fun MainActivityV2.showConnectFailureDialog(reason: String, raw: String, ip: String, port: Int) {
    val isOverlayTarget = com.tethrlink.ui.isTailscaleAddress(ip) ||
        com.tethrlink.isLocalVpnOverlayPeer(ip)
    val hint = when {
        isOverlayTarget &&
            (raw.contains("timed out", true) || raw.contains("timeout", true) ||
             raw.contains("EHOSTUNREACH", true) || raw.contains("unreachable", true) ||
             raw.contains("refused", true) || raw.contains("No route to host", true)) ->
            "连不上 " + ip + "（虚拟组网 / VPN 地址）。\n" +
            "最可能的原因是电脑端或平板端的组网软件（EasyTier / Tailscale / ZeroTier / WireGuard）未启动或隧道已断开。" +
            (if (!isVpnTransportActive(this)) "当前系统里也没检测到 VPN 连接。\n" else "\n") +
            "· 确认平板和电脑两端组网软件均已启动并显示对方在线\n" +
            "· 确认电脑端 TethrLink 服务端已运行\n" +
            "确认方法：平板 ping " + ip + "，不通就是虚拟网隧道问题，与本程序无关。"
        isPrivateLanAddress(ip) &&
            (raw.contains("timed out", true) || raw.contains("timeout", true) ||
             raw.contains("refused", true) || raw.contains("unreachable", true) ||
             raw.contains("EHOSTUNREACH", true) ||
             raw.contains("No route to host", true)) ->
            "连不上 " + ip + "。\n" +
            "如果平板和电脑连的是同一个 Wi-Fi 却连不上，常见原因是路由器或校园网" +
            "开了「AP 客户端隔离 / 客户端隔离」—— 同一 Wi-Fi 下的设备互相不可见。\n" +
            "· 家里路由器：进后台关掉 AP 隔离\n" +
            "· 校园网 / 酒店 / 公共 Wi-Fi：通常关不掉，建议改用 VPN 组网模式（EasyTier / Tailscale / ZeroTier 等）\n" +
            "· 也可以让电脑开热点，或给电脑接网线\n" +
            "确认方法：在平板上 ping " + ip + "，不通基本就是这个原因。"
        raw.contains("refused", true) ->
            "电脑端服务没有启动，或端口不对。\n在电脑上打开 TethrLink 并确认 Start Server。"
        raw.contains("timed out", true) || raw.contains("timeout", true) ->
            "网络不通。检查：\n· 平板和电脑是否在同一网络（或 VPN 虚拟组网已连接）\n· 电脑防火墙是否放行 51137"
        raw.contains("unreachable", true) ->
            "平板当前没有可用网络。"
        // EOF / reset：电脑端主动关了连接。最常见的原因是服务端重启、
        // 会话被拆、或网络路径切换（Wi-Fi ↔ Tailscale）。这条以前匹配
        // 不上，因为传进来的是异常的 message，而 EOFException 的
        // message 恰好是 null —— 于是弹窗只剩一句 "EOFException: no detail"。
        raw.contains("EOF", true) || raw.contains("ECONNRESET", true) ||
            raw.contains("Broken pipe", true) ->
            "电脑端断开了连接（服务重启、会话被关闭，或网络路径切换）。\n直接重试通常就能恢复。"
        raw.contains("desync", true) ->
            "视频流与电脑端不同步了（通常是网络抖动导致丢包错位）。\n重连即可恢复。"
        raw.contains("解码器", true) ->
            "平板解码器初始化失败，可能是硬件解码器被别的应用占满。\n关掉其它播放类应用后重试。"
        else -> ""
    }
    val msg = if (hint.isNotEmpty()) "$hint\n\n（$reason）" else reason
    // 记下失败状态，让概览页的状态卡能显示「上次没连上」+ 原因。
    // 这里存的是**送进 Toast 的同一句话**，保证界面上两处措辞一致。
    // 走 inputHandler（主线程）—— Compose 的 State 必须在主线程写。
    inputHandler.post {
        lastConnectErrorState.value = msg.lineSequence().firstOrNull()?.trim()
        lastConnectFailedState.value = true
    }
    // 不再弹**模态**对话框：连接失败时它会盖住整个界面，
    // 用户连按钮都点不到，等于被锁死。改成 Toast + 日志，
    // 界面照常可操作（连接按钮就在那里，想重连随时点）。
    // 同时做 3 秒节流：失败重试循环里不会刷屏。
    val now = System.currentTimeMillis()
    // **常驻提示条 + Toast**：
    // Toast 只存在 3 秒，而连接失败的细节原本只进诊断页（要用户自己翻）。
    // 实测"重连后画面卡住 / 要等下一次连接几秒才看到异常"就是这样来的：
    // 失败信息一闪而过，用户不知道刚才发生了什么、也不知道该点哪。
    // 现在在投屏页顶部挂一条常驻横幅（带「重试」「关闭」），直到用户
    // 处理或主动关掉；诊断页的日志仍照旧保留。
    showFailBanner(msg, ip, port)
    if (now - lastFailureToastMs < 3_000) {
        appendLog("连接失败：$msg")
        return
    }
    lastFailureToastMs = now
    appendLog("连接失败：$msg")
    android.widget.Toast.makeText(this, msg, android.widget.Toast.LENGTH_LONG).show()
}

/** 顶部常驻失败提示条（投屏页）。msg 是给人看的一句解释。 */
internal fun MainActivityV2.showFailBanner(msg: String, ip: String, port: Int) {
    lastFailedAddr = ip
    lastFailedPort = port
    runOnUiThread {
        failBannerText.text = msg
        // 编码器提醒横幅会隐藏重试按钮，这里恢复回来
        findViewById<View>(com.tethrlink.R.id.failBannerRetry)?.visibility = View.VISIBLE
        failBanner.visibility = View.VISIBLE
    }
}

/** 服务端提醒横幅（编码器缺失/软件编码）：复用顶部提示条但不带「重试」。 */
internal fun MainActivityV2.showServerNoticeBanner(msg: String) {
    runOnUiThread {
        failBannerText.text = msg
        findViewById<View>(com.tethrlink.R.id.failBannerRetry)?.visibility = View.GONE
        failBanner.visibility = View.VISIBLE
    }
}

internal fun MainActivityV2.hideFailBanner() {
    runOnUiThread {
        failBanner.visibility = View.GONE
        tailscaleErrorDialog?.dismiss()
        tailscaleErrorDialog = null
    }
}



