package com.tethrlink.settings

import android.content.Context
import android.view.WindowManager
import com.tethrlink.MainActivityV2
import com.tethrlink.applySurfaceScaling
import com.tethrlink.releaseHardwareModifiers
import com.tethrlink.syncPointerVisibility
import com.tethrlink.input.cancelActiveNativeTouches
import com.tethrlink.input.disableMouseLock
import com.tethrlink.input.syncMouseLockButton
import com.tethrlink.input.syncMouseButtons

/**
 * 偏好读写、接入方式分组设置与面板刷新率/分辨率辅助逻辑（与 [MainActivityV2] 解耦）。
 */
internal fun MainActivityV2.prefs() = getSharedPreferences("tethrlink", Context.MODE_PRIVATE)

internal fun MainActivityV2.autoConnectEnabled(): Boolean =
    prefs().getBoolean("auto_connect", false)

internal fun MainActivityV2.installCrashLogger() {
    val prev = Thread.getDefaultUncaughtExceptionHandler()
    Thread.setDefaultUncaughtExceptionHandler { t, e ->
        try {
            java.io.File(filesDir, "tethrlink-crash.log").appendText(
                "=== ${java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US)
                    .format(java.util.Date())} thread=${t.name} " +
                "ver=${try { packageManager.getPackageInfo(packageName, 0).versionName } catch (_: Exception) { "?" }}\n" +
                android.util.Log.getStackTraceString(e) + "\n"
            )
        } catch (_: Exception) {}
        prev?.uncaughtException(t, e)
    }
}

internal fun MainActivityV2.addrFor(mode: String): String {
    val saved = prefs().getString("addr_$mode", null)
    if (!saved.isNullOrBlank()) return saved
    return when (mode) {
        "ssh" -> "127.0.0.1:15137"
        else -> ""
    }
}

internal fun MainActivityV2.saveAddrFor(mode: String, host: String, port: Int) {
    prefs().edit().putString("addr_$mode", "$host:$port").apply()
    prefs().edit().putString("manual_addr", "$host:$port").apply()
}

/**
 * 清理历史测试写脏的模式地址槽位：Wi-Fi / SSH 槽里出现 Tailscale 100.64/10
 * 地址且没有对应绑定设备时删除，避免切到该模式后设备编辑器预填/连接
 * 误用组网地址（例如 Wi-Fi 槽残留 100.x）。
 */
internal fun MainActivityV2.sanitizeModeAddrs() {
    val bound = com.tethrlink.input.DeviceRegistry.loadAll(this)
    val edit = prefs().edit()
    for (m in listOf("wifi", "ssh")) {
        val raw = prefs().getString("addr_$m", null)?.trim().orEmpty()
        if (raw.isEmpty()) continue
        val host = raw.substringBefore(':').trim()
        if (bound.any { it.mode == m && it.host.equals(host, ignoreCase = true) }) continue
        val p = host.split('.')
        val cgnat = p.size == 4 && p[0].toIntOrNull() == 100 &&
            (p[1].toIntOrNull() ?: -1) in 64..127
        if (cgnat) edit.remove("addr_$m")
    }
    edit.apply()
}

internal fun MainActivityV2.panelMaxRefresh(): Int = runCatching {
    if (android.os.Build.VERSION.SDK_INT >= 30) {
        display?.supportedModes?.maxOfOrNull { it.refreshRate }?.toInt() ?: 60
    } else {
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.supportedModes
            ?.maxOfOrNull { it.refreshRate }?.toInt() ?: 60
    }
}.getOrDefault(60).coerceIn(30, 165)

internal fun MainActivityV2.userWantsFps(): Int = minOf(fpsState.value, panelMaxRefresh())

internal fun MainActivityV2.requestedFps(): Int =
    if (effectiveFps > 0) effectiveFps else userWantsFps()

internal fun MainActivityV2.currentRefreshHz(): Int = runCatching {
    if (android.os.Build.VERSION.SDK_INT >= 30) {
        display?.refreshRate ?: 60f
    } else {
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.refreshRate
    }
}.getOrDefault(60f).toInt().coerceIn(30, 165)

internal fun MainActivityV2.applySurfaceFrameRate(fps: Int) {
    if (android.os.Build.VERSION.SDK_INT < 30) return
    runCatching {
        val surface = surfaceView.holder.surface
        if (surface == null || !surface.isValid) return
        surface.setFrameRate(
            fps.toFloat(),
            android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
            android.view.Surface.CHANGE_FRAME_RATE_ALWAYS,
        )
        android.util.Log.i("TethrLink", "Surface.setFrameRate($fps) ALWAYS")
    }
}

internal fun MainActivityV2.applyRefreshRateHint(fps: Int) {
    runCatching {
        val target = if (fps <= 0) 0f else fps.toFloat()
        val attrs = window.attributes
        val modes = display?.supportedModes
        val best = modes?.minByOrNull { kotlin.math.abs(it.refreshRate - target) }
        if (attrs.preferredRefreshRate != target ||
            (best != null && attrs.preferredDisplayModeId != best.modeId)) {
            attrs.preferredRefreshRate = target
            if (best != null) attrs.preferredDisplayModeId = best.modeId
            window.attributes = attrs
            android.util.Log.i("TethrLink",
                if (target == 0f) "还原面板刷新率偏好（交还系统）"
                else "请求面板刷新率 = ${fps}Hz")
        }
    }
}

internal fun MainActivityV2.saveFps(fps: Int) {
    fpsState.value = fps
    prefs().edit().putInt(pKey("fps"), fps).apply()
}

internal fun MainActivityV2.saveAdapt(v: Boolean) {
    adaptState.value = v
    prefs().edit().putBoolean(pKey("adapt_network"), v).apply()
}

internal fun MainActivityV2.saveAdaptFloor(kbps: Int) {
    val v = kbps.coerceIn(1000, 30000)
    adaptFloorState.value = v
    prefs().edit().putInt(pKey("adapt_floor"), v).apply()
}

internal fun MainActivityV2.requestedAdapt(): Boolean = adaptState.value
internal fun MainActivityV2.requestedAdaptFloor(): Int = adaptFloorState.value

internal fun MainActivityV2.saveSmooth(v: Boolean) {
    smoothState.value = v
    prefs().edit().putBoolean(pKey("smooth"), v).apply()
}

internal fun MainActivityV2.saveBitrate(br: Int) {
    bitrateState.value = br
    prefs().edit().putInt(pKey("bitrate"), br).apply()
}

internal fun MainActivityV2.requestedCodec(): Int = intFor("codec", 0)
internal fun MainActivityV2.requestedEncAlg(): Int = encState.value

internal fun MainActivityV2.saveEncAlg(v: Int) {
    val n = v.coerceIn(0, 1)
    encState.value = n
    prefs().edit().putInt("enc_alg", n).apply()
}

internal fun MainActivityV2.saveCodec(v: Int) {
    codecState.value = v.coerceIn(0, 4)
    prefs().edit().putInt(pKey("codec"), v.coerceIn(0, 4)).apply()
}

internal fun MainActivityV2.udpPunchBudgetMs(ip: String): Long {
    val host = ip.trim()
    if (host.isEmpty()) return UDP_PUNCH_TOTAL_BUDGET_MS
    val addr = runCatching { java.net.InetAddress.getByName(host) }.getOrNull()
    if (addr != null && com.tethrlink.net.NetScope.isSameSubnet(addr)) {
        return UDP_PUNCH_TOTAL_BUDGET_MS
    }
    return UDP_PUNCH_FALLBACK_BUDGET_MS
}

internal fun MainActivityV2.requestedTransport(): Int =
    intFor("transport", TRANSPORT_UDP_FIRST).coerceIn(0, 2)

internal fun MainActivityV2.saveTransport(v: Int) {
    val clamped = v.coerceIn(0, 2)
    transportState.value = clamped
    prefs().edit().putInt(pKey("transport"), clamped).apply()
}

internal fun MainActivityV2.saveScale(mode: String) {
    scaleState.value = mode
    prefs().edit().putString(pKey("scale"), mode).apply()
    reapplySurfaceScaling()
}

internal fun MainActivityV2.reapplySurfaceScaling() {
    val w = streamWidthPx
    val h = streamHeightPx
    if (w <= 0 || h <= 0) return
    surfaceView.post { applySurfaceScaling(w, h) }
}

internal fun MainActivityV2.mirrorExplicitlySet(): Boolean =
    prefs().contains(pKey("mirror"))

internal fun MainActivityV2.resolveMirrorDefault(): Boolean {
    if (mirrorExplicitlySet()) return boolFor("mirror", false)
    val (w, h) = if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
        val b = windowManager.currentWindowMetrics.bounds
        b.width() to b.height()
    } else {
        val dm = android.util.DisplayMetrics()
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.getRealMetrics(dm)
        dm.widthPixels to dm.heightPixels
    }
    val shortSide = minOf(w, h)
    val longSide = maxOf(w, h)
    return shortSide < 1200 || longSide < 1900
}

internal fun MainActivityV2.requestedMirror(): Boolean = mirrorState.value
internal fun MainActivityV2.requestedBitrate(): Int = bitrateState.value

internal fun MainActivityV2.saveMirror(v: Boolean) {
    mirrorState.value = v
    prefs().edit().putBoolean(pKey("mirror"), v).apply()
}

internal fun MainActivityV2.isLoopbackOrCgnat(ip: String): Boolean {
    if (ip.startsWith("127.")) return true
    val parts = ip.split(".")
    if (parts.size != 4) return true
    val a = parts[0].toIntOrNull() ?: return true
    val b = parts[1].toIntOrNull() ?: return true
    return a == 100 && b in 64..127
}

internal fun MainActivityV2.savedMode(): String = prefs().getString("mode", "usb") ?: "usb"
internal fun MainActivityV2.pKey(base: String): String = base + "_" + savedMode()

internal fun MainActivityV2.intFor(base: String, def: Int): Int =
    prefs().getInt(pKey(base), prefs().getInt(base, def))

internal fun MainActivityV2.strFor(base: String, def: String): String =
    prefs().getString(pKey(base), prefs().getString(base, def)) ?: def

internal fun MainActivityV2.boolFor(base: String, def: Boolean): Boolean =
    prefs().getBoolean(pKey(base), prefs().getBoolean(base, def))

internal fun MainActivityV2.reloadSettingsForMode() {
    fpsState.value = intFor("fps", 120)
    bitrateState.value = intFor("bitrate", 0)
    smoothState.value = boolFor("smooth", false)
    scaleState.value = strFor("scale", "fit")
    mirrorState.value = boolFor("mirror", false)
    resolutionState.value = strFor("resolution", "auto")
    adaptState.value = boolFor("adapt_network", true)
    adaptFloorState.value = intFor("adapt_floor", 4000)
    transportState.value = requestedTransport()
}

internal fun normalizeInputMode(raw: String?): String = when (raw) {
    "mouse" -> "mouse"
    "touch" -> "touch"
    else -> "both"
}

internal fun MainActivityV2.requestedTouchMode(): String = normalizeInputMode(touchModeState.value)

internal fun MainActivityV2.saveTouchMode(mode: String) {
    val v = normalizeInputMode(mode)
    touchModeState.value = v
    prefs().edit().putString("touch_mode", v).apply()
    cancelActiveNativeTouches()
    if (v == "touch" && mouseButtonsHeld != 0) syncMouseButtons(0)
    if (v == "touch" && (mouseLockEnabled || surfaceView.hasPointerCapture())) disableMouseLock()
    if (v != "touch" && streaming && android.os.Build.VERSION.SDK_INT >= 26) {
        mouseLockEnabled = true
        runCatching { surfaceView.requestPointerCapture() }
        syncMouseLockButton()
    }
    gestureInterpreter?.setTouchpad(false)
    syncOverlayInputModeLabel()
    runCatching { syncPointerVisibility() }
}

internal fun MainActivityV2.savedSingleFingerSens(): Float =
    prefs().getFloat("single_finger_sens", 1.0f).coerceIn(0.5f, 2.5f)

internal fun MainActivityV2.saveSingleFingerSens(v: Float) {
    val snapped = (kotlin.math.round(v * 10f) / 10f).coerceIn(0.5f, 2.5f)
    singleFingerSensState.value = snapped
    prefs().edit().putFloat("single_finger_sens", snapped).apply()
}

internal fun MainActivityV2.savedTwoFingerSens(): Float =
    prefs().getFloat("two_finger_sens", 1.0f).coerceIn(0.5f, 2.5f)

internal fun MainActivityV2.saveTwoFingerSens(v: Float) {
    val snapped = (kotlin.math.round(v * 10f) / 10f).coerceIn(0.5f, 2.5f)
    twoFingerSensState.value = snapped
    prefs().edit().putFloat("two_finger_sens", snapped).apply()
}

internal fun MainActivityV2.savedKeepScreenOn(): Boolean =
    prefs().getBoolean("keep_screen_on", true)

internal fun MainActivityV2.savedAutoPrivacy(): Boolean =
    prefs().getBoolean("auto_privacy", false)

internal fun MainActivityV2.saveAutoPrivacy(on: Boolean) {
    autoPrivacyState.value = on
    prefs().edit().putBoolean("auto_privacy", on).apply()
}

internal fun MainActivityV2.savedAllowControl(): Boolean =
    prefs().getBoolean("allow_control", true)

internal fun MainActivityV2.saveAllowControl(on: Boolean) {
    allowControlState.value = on
    prefs().edit().putBoolean("allow_control", on).apply()
    if (!on) {
        cancelActiveNativeTouches()
        if (mouseButtonsHeld != 0) syncMouseButtons(0)
        if (mouseLockEnabled || surfaceView.hasPointerCapture()) disableMouseLock()
        releaseHardwareModifiers()
    }
    syncOverlayControlPermLabel()
}

internal fun MainActivityV2.savedEnglish(): Boolean =
    prefs().getBoolean("ui_english", false)

internal fun MainActivityV2.saveEnglish(on: Boolean) {
    prefs().edit().putBoolean("ui_english", on).apply()
}

internal fun MainActivityV2.savedResolution(): String =
    strFor("resolution", "pc")

internal fun MainActivityV2.saveResolution(v: String) {
    resolutionState.value = v
    prefs().edit().putString(pKey("resolution"), v).apply()
}

internal fun MainActivityV2.requestedResolution(deviceW: Int, deviceH: Int): Pair<Int, Int> {
    val v = resolutionState.value
    val longSide = maxOf(deviceW, deviceH)
    val shortSide = minOf(deviceW, deviceH)
    if (v == "auto") return 0 to 0
    if (v == "pc" || v == "fit") return longSide to 0
    if (v == "native") return longSide to shortSide
    if (v.startsWith("h")) {
        val target = v.drop(1).toIntOrNull() ?: return 0 to 0
        return 0 to target
    }
    val parts = v.split("x", "X")
    return if (parts.size == 2) {
        val w = parts[0].trim().toIntOrNull() ?: 0
        val h = parts[1].trim().toIntOrNull() ?: 0
        if (w in 320..4096 && h in 200..4096) w to h else 0 to 0
    } else 0 to 0
}

internal fun MainActivityV2.saveKeepScreenOn(on: Boolean) {
    prefs().edit().putBoolean("keep_screen_on", on).apply()
}

internal fun MainActivityV2.applyKeepScreenOn() {
    if (keepScreenOnState.value) {
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    } else {
        window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }
}

internal fun MainActivityV2.saveMode(mode: String) {
    prefs().edit().putString("mode", mode).apply()
}
