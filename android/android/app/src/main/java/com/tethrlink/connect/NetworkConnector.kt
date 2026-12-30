package com.tethrlink.connect

import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.view.View
import android.widget.Toast
import com.tethrlink.MainActivityV2
import com.tethrlink.R
import com.tethrlink.input.InputCodec
import com.tethrlink.input.PairingStore
import com.tethrlink.linkLabelFor
import com.tethrlink.settings.addrFor
import com.tethrlink.settings.autoConnectEnabled
import com.tethrlink.settings.boolFor
import com.tethrlink.settings.intFor
import com.tethrlink.settings.prefs
import com.tethrlink.settings.reapplySurfaceScaling
import com.tethrlink.settings.savedMode
import com.tethrlink.settings.savedResolution
import com.tethrlink.settings.strFor
import com.tethrlink.settings.userWantsFps
import com.tethrlink.session.parseHostPort
import com.tethrlink.session.startStreaming
import com.tethrlink.ui.ConnectionState
import com.tethrlink.ui.hideFailBanner
import com.tethrlink.util.UsbTether
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress

/**
 * 设备发现、SSH 隧道守护循环、USB/Wi-Fi 网络监听与界面连接态调度（与 [MainActivityV2] 解耦）。
 */
internal fun MainActivityV2.startSshConnectLoop() {
    if (stateJob?.isActive == true && sshLoopActive) return
    sshLoopActive = true
    stateJob?.cancel()
    listenJob?.cancel()
    stateJob = ioScope.launch {
        try {
            var attempt = 0
            while (isActive) {
                if (streamJob?.isActive == true) {
                    streamJob?.join()
                    continue
                }
                attempt++
                val addr = addrFor("ssh").ifBlank { "127.0.0.1:15137" }
                val idx = addr.lastIndexOf(':')
                val host = if (idx > 0) addr.substring(0, idx) else addr
                val port = if (idx > 0) addr.substring(idx + 1).toIntOrNull()
                               ?: DEFAULT_SERVER_PORT else DEFAULT_SERVER_PORT
                appendLog("SSH 隧道连接 $host:$port（第 $attempt 次）")
                startStreaming(host, port, busyRetries = 0)
                streamJob?.join()
                delay(minOf(2000L * attempt, 6000L))
            }
        } finally {
            sshLoopActive = false
        }
    }
}

internal fun MainActivityV2.autoConnectSaved() {
    if (measureStatusState.value != null) return
    val mode = savedMode()
    if (mode == "usb" || mode == "wifi") {
        if (mode == "wifi") {
            startDiscoveryListener(
                autoConnect = autoConnectEnabled() && !userEndedSession,
                autoConnectOnlyPaired = true,
            )
        } else {
            startDiscoveryListener()
        }
        return
    }
    if (mode == "ssh") {
        startSshConnectLoop()
        return
    }
    val addr = addrFor(mode)
    if (addr.isBlank()) {
        startDiscoveryListener()
        return
    }
    val idx = addr.lastIndexOf(':')
    val host = if (idx > 0) addr.substring(0, idx) else addr
    val port = if (idx > 0) addr.substring(idx + 1).toIntOrNull() ?: DEFAULT_SERVER_PORT
               else DEFAULT_SERVER_PORT
    if (host.isEmpty()) {
        startDiscoveryListener()
        return
    }
    inputHandler.postDelayed({
        if (!streaming) {
            appendLog("Auto-connect: $host:$port")
            startStreaming(host, port)
        }
    }, 3000)
}

internal fun MainActivityV2.watchNetworkChanges() {
    if (networkCallback != null) return
    val cm = getSystemService(ConnectivityManager::class.java) ?: return
    val cb = object : ConnectivityManager.NetworkCallback() {
        private fun rescan() {
            if (savedMode() != "wifi" || streaming) return
            android.util.Log.i("TethrLink", "网络变化，重新扫描服务端")
            startDiscoveryListener(
                autoConnect = autoConnectEnabled() && !userEndedSession,
                autoConnectOnlyPaired = true,
            )
        }

        override fun onAvailable(network: Network) = rescan()
        override fun onLost(network: Network) {
            if (savedMode() != "wifi") return
            discoveredIp = null
            if (streaming) return
            ioScope.launch { showConnectionState(ConnectionState.Scanning) }
        }
    }
    runCatching {
        cm.registerNetworkCallback(
            NetworkRequest.Builder()
                .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                .build(),
            cb,
        )
        networkCallback = cb
    }
}

internal fun MainActivityV2.startStateLoop() {
    if (savedMode() == "ssh") {
        startSshConnectLoop()
        return
    }
    if (savedMode() == "wifi") {
        ioScope.launch { showConnectionState(ConnectionState.Scanning) }
        startDiscoveryListener(
            autoConnect = autoConnectEnabled() && !userEndedSession,
            autoConnectOnlyPaired = true,
        )
        watchNetworkChanges()
        return
    }
    // VPN 组网等非 USB 模式不应再跑 USB 状态轮询，否则平板插着线时会误
    // 进入局域网广播发现，把 Tailscale 的 100.x 目标替换成 172.x 局域网 IP。
    if (savedMode() != "usb") {
        stateJob?.cancel()
        stateJob = null
        listenJob?.cancel()
        return
    }
    stateJob?.cancel()
    listenJob?.cancel()
    stateJob = ioScope.launch {
        while (true) {
            if (UsbTether.isTetherActive()) {
                showConnectionState(ConnectionState.Scanning)
                startDiscoveryListener()
                return@launch
            }

            val usbConnected = UsbTether.isUsbConnected(this@startStateLoop)
            val newConnState = if (usbConnected) ConnectionState.TetherOff else ConnectionState.NoUsb
            if (connectionState.value != newConnState) {
                showConnectionState(newConnState)
            }
            delay(1000)
        }
    }
}

internal suspend fun MainActivityV2.showConnectionState(state: ConnectionState) =
    withContext(Dispatchers.Main) {
        if (streaming && (state == ConnectionState.NoUsb || state == ConnectionState.TetherOff)) {
            return@withContext
        }
        connectionState.value = state
        if (state == ConnectionState.Scanning) {
            tetherAddressState.value = UsbTether.tetherAddress()
        }
        composeUiContainer.visibility = View.VISIBLE
        surfaceView.visibility = View.GONE
        hideFpsPill()
        streamOverlay.visibility = View.GONE
        imeBtn.visibility = View.GONE
        findViewById<View>(R.id.androidNavRow)?.visibility = View.GONE
        overlayBackCallback.isEnabled = false
    }

internal suspend fun MainActivityV2.showStreamingScreen() = withContext(Dispatchers.Main) {
    val modeLabel = when (savedMode()) {
        "tail" -> "VPN"
        "ssh" -> "SSH"
        "wifi" -> "Wi-Fi"
        else -> "USB"
    }
    val peer = lastKnownIp?.takeIf { it.isNotBlank() }
    var actualLink = peer?.let { linkLabelFor(it) }
    if (actualLink == "LAN" && UsbTether.isTetherActive()) {
        actualLink = "USB"
    }
    connChip.text = when {
        peer == null -> modeLabel
        actualLink == null -> "$modeLabel · $peer"
        actualLink != modeLabel -> "$modeLabel→$actualLink · $peer"
        else -> "$modeLabel · $peer"
    }
    inputHandler.removeCallbacks(pointerKeepalive)
    inputHandler.postDelayed(pointerKeepalive, POINTER_KEEPALIVE_MS)
    composeUiContainer.visibility = View.GONE
    surfaceView.visibility = View.VISIBLE
    hideFpsPill()
    streamOverlay.visibility = View.GONE
    imeBtn.visibility = View.VISIBLE
    findViewById<View>(R.id.androidNavRow)?.visibility = View.VISIBLE
    overlayBackCallback.isEnabled = true
}

internal fun MainActivityV2.queryConnectFor(ip: String, timeoutMs: Int = 1200): String? {
    var sock: DatagramSocket? = null
    try {
        sock = DatagramSocket().also { it.soTimeout = timeoutMs }
        val req = "TLDISC".toByteArray(Charsets.US_ASCII)
        sock.send(DatagramPacket(req, req.size, InetAddress.getByName(ip), FINGERPRINT_PORT))
        val buf = ByteArray(2048)
        val resp = DatagramPacket(buf, buf.size)
        sock.receive(resp)
        val json = JSONObject(String(resp.data, 0, resp.length, Charsets.UTF_8))
        if (json.optString("app") != "TethrLink") return null
        val hex = json.optString("connect", "")
        return if (hex.length == InputCodec.CONNECT_LEN * 2) hex else null
    } catch (_: Exception) {
        return null
    } finally {
        runCatching { sock?.close() }
    }
}

internal fun MainActivityV2.startDiscoveryListener(
    autoConnectIp: String? = null,
    autoConnectPort: Int = DEFAULT_SERVER_PORT,
    autoConnectOnlyPaired: Boolean = false,
    autoConnect: Boolean = false,
) {
    val generation = discoveryGeneration.incrementAndGet()

    listenJob?.cancel()
    discoverySocket?.close()
    discoverySocket = null

    discoveredIp = null
    discoveredPort = DEFAULT_SERVER_PORT

    logLines.clear()
    logState.value = emptyList()
    appendLog("USB tethering active...")
    appendLog("Listening on UDP port $DISCOVERY_PORT...")
    appendLog("Waiting for TethrLink broadcast...")

    listenJob = ioScope.launch {
        var pendingIp = autoConnectIp
        var pendingPort = autoConnectPort
        var lastSeenTimestamp = System.currentTimeMillis()
        var needsRestart = false

        val watchdog = launch {
            while (true) {
                delay(1500)
                if (savedMode() == "usb" && !UsbTether.isTetherActive()) {
                    discoverySocket?.close()
                    startStateLoop()
                    return@launch
                }
                val now = System.currentTimeMillis()
                if (connectionState.value is ConnectionState.ServerFound &&
                    (now - lastSeenTimestamp) > 5000
                ) {
                    discoveredIp = null
                    discoveredPort = DEFAULT_SERVER_PORT
                    showConnectionState(ConnectionState.Scanning)
                }
            }
        }

        var socket: DatagramSocket? = null
        try {
            val sock = DatagramSocket(null).also {
                it.reuseAddress = true
                it.bind(InetSocketAddress(DISCOVERY_PORT))
                it.broadcast = true
                it.soTimeout = DISCOVERY_RECEIVE_TIMEOUT_MS
            }
            socket = sock
            if (generation != discoveryGeneration.get()) return@launch
            discoverySocket = sock

            val buf = ByteArray(2048)
            val packet = DatagramPacket(buf, buf.size)

            while (isActive && !streaming) {
                packet.length = buf.size
                try {
                    sock.receive(packet)
                } catch (_: java.net.SocketTimeoutException) {
                    continue
                } catch (_: java.net.SocketException) {
                    break
                }

                val json = try {
                    JSONObject(String(packet.data, 0, packet.length, Charsets.UTF_8))
                } catch (_: Exception) {
                    continue
                }
                if (json.optString("app") != "TethrLink") continue

                lastSeenTimestamp = System.currentTimeMillis()

                val ip = packet.address.hostAddress ?: continue
                val name = json.optString("name", "TethrLink Server")
                val hostname = json.optString("hostname", name)
                val system = json.optString("system", "Linux")
                val res = json.optString("resolution", "")
                val port = json.optInt("port", DEFAULT_SERVER_PORT)
                val connectHex = json.optString("connect", "")
                if (connectHex.length == InputCodec.CONNECT_LEN * 2) {
                    prefs().edit().putString("connect_$ip", connectHex).apply()
                }

                val ipAccepted = if (savedMode() == "usb") {
                    UsbTether.isTetherIp(ip)
                } else {
                    UsbTether.isLocalSubnetIp(ip)
                }
                if (!ipAccepted) continue

                if (ip != discoveredIp || port != discoveredPort) {
                    appendLog("Server found: $hostname ($ip)")
                    // 扫描结果直接沉淀进已注册设备表（而不是独立的临时发现项）。
                    val devMode = if (savedMode() == "usb" && UsbTether.isTetherIp(ip)) {
                        "usb"
                    } else {
                        com.tethrlink.input.DeviceRegistry.inferModeFromHost(ip)
                    }
                    val saved = withContext(Dispatchers.Main) {
                        val (list, dev) = com.tethrlink.input.DeviceRegistry.upsertDiscovered(
                            this@startDiscoveryListener,
                            name,
                            ip,
                            port,
                            devMode,
                            com.tethrlink.input.PairingStore.load(this@startDiscoveryListener),
                        )
                        registeredDevicesState.value = list
                        if (activeDeviceIdState.value == null) activeDeviceIdState.value = dev.id
                        dev
                    }
                    appendLog("已登记到已注册设备：${saved.name}（${devMode} ${saved.displayAddress()}）")
                }

                val seen = "$ip:$port"
                if (discoveryAddrBlocked != null && discoveryAddrBlocked != seen) {
                    discoveryAddrBlocked = null
                    discoveryAddrFails = 0
                }

                if (pendingIp != null && ip == pendingIp) {
                    pendingIp = null
                    withContext(Dispatchers.Main) {
                        discoveredIp = ip
                        discoveredPort = port
                        discoveredName = name
                        discoveredHostname = hostname
                        discoveredSystem = system
                        discoveredRes = res
                    }
                    delay(PRE_STREAM_DELAY_MS)
                    if (measureStatusState.value == null && !userEndedSession) {
                        startStreaming(ip, port)
                    }
                    break
                }

                if (ip != discoveredIp || port != discoveredPort) {
                    discoveredIp = ip
                    discoveredPort = port
                    discoveredName = name
                    discoveredHostname = hostname
                    discoveredSystem = system
                    discoveredRes = res
                    showConnectionState(ConnectionState.ServerFound(hostname, ip, system))
                }

                if (autoConnect && !userEndedSession && !streaming && !serverPaused &&
                    measureStatusState.value == null &&
                    discoveryAddrBlocked != "$ip:$port"
                ) {
                    val paired = PairingStore.isPaired(this@startDiscoveryListener)
                    if (!autoConnectOnlyPaired || paired) {
                        appendLog(
                            if (paired) "已配对设备在场，自动连接 $ip:$port"
                            else "自动连接 $ip:$port",
                        )
                        delay(PRE_STREAM_DELAY_MS)
                        if (!streaming && measureStatusState.value == null) {
                            startStreaming(ip, port)
                        }
                        break
                    }
                }
            }
        } catch (e: Exception) {
            if (isActive) {
                appendLog("Discovery error: ${e.message}")
                needsRestart = true
            }
        } finally {
            watchdog.cancel()
            try { socket?.close() } catch (_: Exception) {}
            if (generation == discoveryGeneration.get()) {
                discoverySocket = null
                if (needsRestart && !streaming) {
                    ioScope.launch {
                        delay(DISCOVERY_RESTART_DELAY_MS)
                        if (generation == discoveryGeneration.get() && !streaming) {
                            startStateLoop()
                        }
                    }
                }
            }
        }
    }
}

internal fun MainActivityV2.applySettingsToUi() {
    fpsState.value = userWantsFps()
    bitrateState.value = intFor("bitrate", 0)
    resolutionState.value = savedResolution()
    scaleState.value = strFor("scale", "fit")
    mirrorState.value = boolFor("mirror", false)
    reapplySurfaceScaling()
}

internal fun MainActivityV2.startStreamingFromMode() {
    userEndedSession = false
    val mode = savedMode()
    val label = when (mode) {
        "wifi" -> "Wi-Fi"
        "ssh" -> "SSH"
        "tail" -> "VPN 组网"
        else -> "USB"
    }
    // 优先吃当前激活且绑定同一模式的已注册设备，避免旧全局 addr_* 槽位
    // 被之前的测试改脏（如 tail 槽位残留 172.x 局域网 IP）。
    val boundDevice = registeredDevicesState.value.firstOrNull {
        it.id == activeDeviceIdState.value && it.mode == mode &&
            it.mode != "usb" && it.host.isNotBlank()
    }
    val boundAddr = boundDevice?.let { "${it.host}:${it.port}" }
    val configuredAddr = boundAddr ?: addrFor(mode)
    val target: Pair<String, Int>? = when (mode) {
        "usb" ->
            discoveredIp?.let { it to discoveredPort }
                ?: parseHostPort(configuredAddr)
        "wifi" ->
            if (preferManualWifiAddr) {
                parseHostPort(configuredAddr)
                    ?: discoveredIp?.let { it to discoveredPort }
            } else {
                discoveredIp?.let { it to discoveredPort }
                    ?: parseHostPort(configuredAddr)
            }
        else -> parseHostPort(configuredAddr)
    }
    if (target == null) {
        if (mode == "wifi") {
            val manualSet = addrFor("wifi").isNotBlank()
            val msg = if (manualSet) {
                "还没搜到电脑，也没连上你填的地址：请确认电脑端已启动"
            } else {
                "还没搜到电脑，请确认同一个 Wi-Fi 且电脑端已启动（也可点「电脑地址」手填）"
            }
            appendLog(msg)
            Toast.makeText(this@startStreamingFromMode, msg, Toast.LENGTH_LONG).show()
            startDiscoveryListener(
                autoConnect = autoConnectEnabled() && !userEndedSession,
                autoConnectOnlyPaired = true,
            )
            return
        }
        appendLog("还没有填写 $label 地址：请到「概览」→「电脑地址」里填好再连")
        Toast.makeText(this@startStreamingFromMode, "请先在「概览」里填写电脑地址", Toast.LENGTH_LONG).show()
        return
    }
    appendLog("连接 ${target.first}:${target.second}（$label）")
    startStreaming(target.first, target.second)
}
