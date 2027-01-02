package com.tethrlink.input

import android.view.MotionEvent
import android.widget.Button
import com.tethrlink.MainActivityV2
import com.tethrlink.R
import com.tethrlink.TouchWireEvent
import com.tethrlink.dispatchPointerActions
import com.tethrlink.dispatchRelativeMotion
import com.tethrlink.dispatchTouchBatch
import com.tethrlink.settings.requestedTouchMode
import com.tethrlink.syncPointerVisibility

/**
 * 投屏画面的本地双指缩放/平移、物理鼠标悬停/按键与原生多点触控路由控制器。
 */
internal fun MainActivityV2.spanOf(event: MotionEvent): Float {
    val n = event.pointerCount
    if (n < 2) return 0f
    var cx = 0f
    var cy = 0f
    for (i in 0 until n) { cx += event.getX(i); cy += event.getY(i) }
    cx /= n; cy /= n
    var sum = 0f
    for (i in 0 until n) {
        val dx = event.getX(i) - cx
        val dy = event.getY(i) - cy
        sum += kotlin.math.sqrt(dx * dx + dy * dy)
    }
    return sum / n
}

internal fun MainActivityV2.centroidX(event: MotionEvent): Float {
    if (event.pointerCount == 0) return 0f
    var v = 0f
    for (i in 0 until event.pointerCount) v += event.getX(i)
    return v / event.pointerCount
}

internal fun MainActivityV2.centroidY(event: MotionEvent): Float {
    if (event.pointerCount == 0) return 0f
    var v = 0f
    for (i in 0 until event.pointerCount) v += event.getY(i)
    return v / event.pointerCount
}

internal fun MainActivityV2.applyPan(dx: Float, dy: Float) {
    surfaceView.translationX += dx
    surfaceView.translationY += dy
    clampPan()
}

/** 判定「本地画面已放大」的统一阈值：低于它的一律视为 100%，避免 1.02~1.05 卡住单指触控。 */
private const val ZOOM_ACTIVE_THRESHOLD = 1.05f

/** 捏合/手势结束时把接近 100% 的残余缩放吸附回 1.0（否则单指会被本地平移拦截而双指仍能远端滚动）。 */
internal fun MainActivityV2.settleZoomIfNearOne() {
    if (viewZoom > 1f && viewZoom < ZOOM_ACTIVE_THRESHOLD) {
        setZoom(1f)
    }
}

internal fun MainActivityV2.setZoom(target: Float) {
    val next = target.coerceIn(1f, 4f)
    if (next == viewZoom) return
    val w = surfaceView.width.toFloat()
    val h = surfaceView.height.toFloat()
    if (w > 0f && h > 0f) {
        surfaceView.translationX *= next / viewZoom
        surfaceView.translationY *= next / viewZoom
    }
    findViewById<Button>(R.id.resetViewBtn)?.text = "视图 ${(next * 100).toInt()}%"
    viewZoom = next
    surfaceView.scaleX = next
    surfaceView.scaleY = next
    if (next <= 1.001f) {
        surfaceView.translationX = 0f
        surfaceView.translationY = 0f
    }
    clampPan()
}

internal fun MainActivityV2.setZoomAround(target: Float, anchorX: Float, anchorY: Float) {
    val next = target.coerceIn(1f, 4f)
    if (kotlin.math.abs(next - viewZoom) < 1e-4f) return
    val w = surfaceView.width.toFloat()
    val h = surfaceView.height.toFloat()
    if (w <= 0f || h <= 0f) return
    val dx = anchorX - w / 2f
    val dy = anchorY - h / 2f
    val ratio = next / viewZoom
    surfaceView.translationX -= dx * (ratio - 1f)
    surfaceView.translationY -= dy * (ratio - 1f)
    viewZoom = next
    surfaceView.scaleX = next
    surfaceView.scaleY = next
    if (next <= 1.001f) {
        surfaceView.translationX = 0f
        surfaceView.translationY = 0f
    }
    clampPan()
    findViewById<Button>(R.id.resetViewBtn)?.text = "视图 ${(next * 100).toInt()}%"
}

/**
 * 本地画布捏合缩放单步（RustDesk updateScale + pan 语义）：
 * [oldRatioToNew] = 新间距/旧间距；锚点 (anchorX, anchorY) 为 surfaceView 本地坐标（未缩放坐标系），
 * 缩放前后该锚点在屏幕上的位置保持不变；同时叠加双指中心在父容器中的平移 (panDxParent, panDyParent)。
 */
internal fun MainActivityV2.applyLocalPinchStep(
    scaleRatio: Float, anchorX: Float, anchorY: Float, panDxParent: Float, panDyParent: Float,
) {
    val oldZoom = viewZoom
    val newZoom = (oldZoom * scaleRatio).coerceIn(1f, 4f)
    val actualRatio = if (oldZoom > 0f) newZoom / oldZoom else 1f
    val w = surfaceView.width.toFloat()
    val h = surfaceView.height.toFloat()
    // 父坐标 = s*(p - center) + center + t；令 s'*(p - center) + center + t' = s*(p - center) + center + t + pan
    val txNew = surfaceView.translationX + (oldZoom - newZoom) * (anchorX - w / 2f) + panDxParent
    val tyNew = surfaceView.translationY + (oldZoom - newZoom) * (anchorY - h / 2f) + panDyParent
    viewZoom = newZoom
    surfaceView.scaleX = newZoom
    surfaceView.scaleY = newZoom
    surfaceView.translationX = txNew
    surfaceView.translationY = tyNew
    if (newZoom <= 1.001f) {
        surfaceView.translationX = 0f
        surfaceView.translationY = 0f
    }
    clampPan()
    findViewById<Button>(R.id.resetViewBtn)?.text = "视图 ${(newZoom * 100).toInt()}%"
}

internal fun MainActivityV2.clampPan() {
    val w = surfaceView.width
    val h = surfaceView.height
    if (w <= 0 || h <= 0) return
    val maxX = (viewZoom - 1f) * w / 2f
    val maxY = (viewZoom - 1f) * h / 2f
    surfaceView.translationX = surfaceView.translationX.coerceIn(-maxX, maxX)
    surfaceView.translationY = surfaceView.translationY.coerceIn(-maxY, maxY)
}

/** 指针锁定（跨屏鼠标）下的事件处理：用相对位移驱动服务端光标，可越过平板边界进入 PC 主界面。 */
internal fun MainActivityV2.handleCapturedPointer(event: MotionEvent): Boolean {
    mouseSource = com.tethrlink.MouseSource.ANDROID_MOUSE
    if (inputSuspended) {
        resumeInputIfInFront()
        if (inputSuspended) return false
    }
    val viewW = surfaceView.width.toFloat()
    val viewH = surfaceView.height.toFloat()
    val streamW = streamWidthPx.takeIf { it > 0 } ?: viewW.toInt()
    val streamH = streamHeightPx.takeIf { it > 0 } ?: viewH.toInt()
    val maskAll = MotionEvent.BUTTON_PRIMARY or MotionEvent.BUTTON_SECONDARY or MotionEvent.BUTTON_TERTIARY
    when (event.actionMasked) {
        MotionEvent.ACTION_HOVER_ENTER, MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_MOVE -> {
            var dx = event.getAxisValue(MotionEvent.AXIS_X)
            var dy = event.getAxisValue(MotionEvent.AXIS_Y)
            if (dx == 0f && dy == 0f) {
                dx = event.rawX - lastCapRawX
                dy = event.rawY - lastCapRawY
            }
            lastCapRawX = event.rawX
            lastCapRawY = event.rawY
            if (viewW > 0f && viewH > 0f) {
                dispatchRelativeMotion(dx * (streamW.toFloat() / viewW), dy * (streamH.toFloat() / viewH))
            }
            syncMouseButtons(event.buttonState and maskAll)
            return true
        }
        MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
            val isPress = event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS
            // 按下时把 event.button 也并入，抬起时显式清掉 event.button：
            // 部分 ROM 的 ACTION_BUTTON_RELEASE 里 buttonState 仍带着刚松开的键，
            // 旧写法会以为左键一直按着，之后触控滑动就变成左键拖选文字 / 点击错位。
            val actionBtn = event.actionButton
            val masked = if (isPress) {
                ((event.buttonState or actionBtn) and maskAll)
            } else {
                ((event.buttonState and maskAll) and actionBtn.inv())
            }
            syncMouseButtons(if (masked == 0 && isPress) MotionEvent.BUTTON_PRIMARY else masked)
            return true
        }
        MotionEvent.ACTION_SCROLL -> {
            val dy = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
            val dx = event.getAxisValue(MotionEvent.AXIS_HSCROLL)
            if (dx != 0f || dy != 0f) dispatchPointerActions(listOf(PointerAction.Wheel(dx, dy)))
            return true
        }
        MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL, MotionEvent.ACTION_HOVER_EXIT -> {
            syncMouseButtons(0)
            return true
        }
        else -> return false
    }
}

internal fun MainActivityV2.toggleMouseLock() {
    if (mouseLockEnabled || surfaceView.hasPointerCapture()) {
        disableMouseLock()
        android.widget.Toast.makeText(this, "已退出跨屏鼠标（绝对定位）", android.widget.Toast.LENGTH_SHORT).show()
        return
    }
    if (!canSendRemoteInput()) {
        android.widget.Toast.makeText(this, "当前为仅观看模式，已禁止鼠标控制", android.widget.Toast.LENGTH_SHORT).show()
        return
    }
    if (requestedTouchMode() == "touch") {
        android.widget.Toast.makeText(this, "仅触控模式下已禁用鼠标", android.widget.Toast.LENGTH_SHORT).show()
        return
    }
    if (android.os.Build.VERSION.SDK_INT < 26) {
        android.widget.Toast.makeText(this, "当前系统不支持鼠标指针锁定", android.widget.Toast.LENGTH_SHORT).show()
        return
    }
    mouseLockEnabled = true
    surfaceView.isFocusable = true
    surfaceView.requestFocus()
    runCatching { surfaceView.requestPointerCapture() }
    syncMouseLockButton()
    android.widget.Toast.makeText(this, "跨屏鼠标已开启：可移出扩展屏到主界面，按 Esc 或「鼠」退出", android.widget.Toast.LENGTH_SHORT).show()
}

internal fun MainActivityV2.disableMouseLock() {
    mouseLockEnabled = false
    runCatching { surfaceView.releasePointerCapture() }
    if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
        mouseSyntheticPrimary = false
        syncMouseButtons(0)
    }
    syncMouseLockButton()
}

internal fun MainActivityV2.syncMouseLockButton() {
    mouseLockBtn?.text = if (mouseLockEnabled) "锁" else "鼠"
}

internal fun MainActivityV2.handleGenericMotion(event: MotionEvent): Boolean {
    if (!canSendRemoteInput()) return false
    mouseSource = com.tethrlink.MouseSource.ANDROID_MOUSE
    // 默认开启的跨屏鼠标：在真实鼠标事件里请求指针锁定（系统要求有焦点/用户输入上下文）。
    if (mouseLockEnabled && android.os.Build.VERSION.SDK_INT >= 26 && !surfaceView.hasPointerCapture()) {
        runCatching { surfaceView.requestPointerCapture() }
    }
    // 指针捕获（跨屏鼠标）期间事件走 OnCapturedPointerListener，不重复发绝对坐标。
    if (surfaceView.hasPointerCapture()) return true
    if (inputSuspended) {
        resumeInputIfInFront()
        if (inputSuspended) return false
    }
    val viewW = surfaceView.width
    val viewH = surfaceView.height
    if (viewW <= 0 || viewH <= 0) return false
    if (requestedTouchMode() == "touch") return false
    if (!lastPointerWasMouse) {
        lastPointerWasMouse = true
        runCatching { syncPointerVisibility() }
    }

    when (event.actionMasked) {
        MotionEvent.ACTION_HOVER_ENTER,
        MotionEvent.ACTION_HOVER_MOVE -> {
            val p = VideoGeometry.normalise(
                event.x, event.y, viewW, viewH,
                streamWidthPx, streamHeightPx, streamLetterboxed,
            ) ?: return false
            lastMoveX = p.x
            lastMoveY = p.y
            gestureInterpreter?.syncPointer(p.x, p.y)
            val maskAll = MotionEvent.BUTTON_PRIMARY or
                MotionEvent.BUTTON_SECONDARY or
                MotionEvent.BUTTON_TERTIARY
            val masked = event.buttonState and maskAll
            if (masked == 0) mouseSyntheticPrimary = false
            if (mouseButtonsHeld != masked) {
                syncMouseButtons(masked, prefixMove = PointerAction.Move(p.x, p.y))
            } else {
                dispatchPointerActions(listOf(PointerAction.Move(p.x, p.y)))
            }
            return true
        }
        MotionEvent.ACTION_HOVER_EXIT -> {
            if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
                mouseSyntheticPrimary = false
                syncMouseButtons(0)
            }
            return true
        }
        MotionEvent.ACTION_SCROLL -> {
            val dy = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
            val dx = event.getAxisValue(MotionEvent.AXIS_HSCROLL)
            if (dx == 0f && dy == 0f) return false
            dispatchPointerActions(listOf(PointerAction.Wheel(dx, dy)))
            return true
        }
        MotionEvent.ACTION_BUTTON_PRESS,
        MotionEvent.ACTION_BUTTON_RELEASE -> {
            val fromMouse = event.isFromSource(android.view.InputDevice.SOURCE_MOUSE) ||
                (event.pointerCount > 0 && event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE)
            if (!fromMouse) return false
            val p = VideoGeometry.normalise(
                event.x, event.y, viewW, viewH,
                streamWidthPx, streamHeightPx, streamLetterboxed,
            )
            if (p != null) {
                lastMoveX = p.x
                lastMoveY = p.y
                gestureInterpreter?.syncPointer(p.x, p.y)
            }
            val pressMask = MotionEvent.BUTTON_PRIMARY or MotionEvent.BUTTON_SECONDARY or
                MotionEvent.BUTTON_TERTIARY
            val isPress = event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS
            val actionBtn = event.actionButton
            val masked = if (isPress) {
                ((event.buttonState or actionBtn) and pressMask)
            } else {
                ((event.buttonState and pressMask) and actionBtn.inv())
            }
            syncMouseButtons(
                if (masked == 0 && isPress) MotionEvent.BUTTON_PRIMARY else masked,
                prefixMove = p?.let { PointerAction.Move(it.x, it.y) },
            )
            return true
        }
    }
    return false
}

internal fun MainActivityV2.handleSurfaceTouch(event: MotionEvent): Boolean {
    wakeFpsPill()
    if (event.actionMasked == MotionEvent.ACTION_DOWN) {
        android.util.Log.i("TethrLink", "触摸按下 at (${event.x}, ${event.y}) " +
            "interp=${gestureInterpreter != null} supported=$inputSupported " +
            "surface=${surfaceView.width}x${surfaceView.height} vis=${surfaceView.visibility}")
    }
    if (gestureInterpreter == null || !canSendRemoteInput()) return false
    if (inputSuspended) {
        resumeInputIfInFront()
        if (inputSuspended) return false
    }
    val viewW = surfaceView.width
    val viewH = surfaceView.height
    if (viewW <= 0 || viewH <= 0) return false

    val mode = requestedTouchMode()
    if (lastPointerWasMouse) {
        lastPointerWasMouse = false
        runCatching { syncPointerVisibility() }
    }

    val actionTool = if (event.actionIndex in 0 until event.pointerCount) {
        event.getToolType(event.actionIndex)
    } else {
        MotionEvent.TOOL_TYPE_UNKNOWN
    }
    if (actionTool == MotionEvent.TOOL_TYPE_MOUSE ||
        (event.pointerCount == 1 && event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE)
    ) {
        if (mode == "touch") return false
        mouseSource = com.tethrlink.MouseSource.ANDROID_MOUSE
        return handleMouseTouch(event, viewW, viewH)
    }
    if (mouseLockEnabled || surfaceView.hasPointerCapture()) disableMouseLock()

    if (event.actionMasked == MotionEvent.ACTION_DOWN) {
        stopTwoFingerFling()
        pinchActive = false
        pinchConsumedGesture = false
        zoomPrevSpan = 0f
        zoomBaseSpan = 0f
        zoomBaseCx = 0f
        zoomBaseCy = 0f
        twoFingerScrollLocked = false
        twoFingerScrollActive = false
        twoFingerScrollCooldown = false
        multiFingerConsumed = false
        mouseSyntheticPrimary = false
        if (mouseButtonsHeld != 0) syncMouseButtons(0)
    }

    var touchPointerCount = 0
    for (i in 0 until event.pointerCount) {
        if (event.getToolType(i) != MotionEvent.TOOL_TYPE_MOUSE) touchPointerCount++
    }

    // 本地画面双指捏合缩放 + 丝滑双指并行滚动（对齐单指滑屏的跟手度与惯性体验）：
    //   1. 未放大时两指中心同向移动 > 6dp 且间距变化远小于中心位移：立即切入平滑双指滚动
    //      （Linux 走 libei ei_device_scroll_delta 亚像素连续滚、Windows 走高精度 WHEEL_DELTA），
    //      先取消刚落下的原始多点触控防止 Chrome/GTK 误判缩放抖动，抬指自动接续 60fps 惯性；
    //   2. 未放大时两指向外张开（ratio >= 1.18 且间距增幅 > 28dp 且间距变化主导中心位移）：
    //      切入本地画布缩放；
    //   3. 已放大状态（viewZoom > 1.05）下双指随时继续缩放与平移。
    val useNativeTouchPath = mode != "mouse" && (mode == "touch" || hostNativeTouch)

    if (touchPointerCount >= 2) {
        multiFingerConsumed = true
        // 上一轮双指滚/捏合结束后若手指未全部抬起又重新落第二指，开启全新手势状态机。
        if (event.actionMasked == MotionEvent.ACTION_POINTER_DOWN &&
            !pinchActive && !twoFingerScrollActive
        ) {
            twoFingerScrollCooldown = false
            pinchConsumedGesture = false
            zoomBaseSpan = 0f
            zoomBaseCx = 0f
            zoomBaseCy = 0f
            twoFingerScrollLocked = false
        }
        val spanNow = spanOf(event)
        val cx = centroidX(event)
        val cy = centroidY(event)
        if (!pinchActive) {
            if (zoomBaseSpan <= 1f) {
                zoomBaseSpan = spanNow
                zoomBaseCx = cx
                zoomBaseCy = cy
                twoFingerScrollLocked = false
                twoFingerScrollActive = false
            }
            if (spanNow > 1f && zoomBaseSpan > 1f) {
                val density = resources.displayMetrics.density
                val spanDelta = kotlin.math.abs(spanNow - zoomBaseSpan)
                val centroidTravel = kotlin.math.hypot(cx - zoomBaseCx, cy - zoomBaseCy)
                val ratio = spanNow / zoomBaseSpan

                if (viewZoom > ZOOM_ACTIVE_THRESHOLD) {
                    pinchActive = true
                    pinchConsumedGesture = true
                    zoomPrevSpan = spanNow
                    zoomPanPrevCx = cx
                    zoomPanPrevCy = cy
                    cancelTouchPointerGesture()
                    cancelActiveNativeTouches()
                    zoomDragPrimed = false
                } else {
                    if (!twoFingerScrollLocked &&
                        centroidTravel > 6f * density &&
                        spanDelta < centroidTravel * 0.78f
                    ) {
                        twoFingerScrollLocked = true
                        if (mode != "mouse" && (mode == "touch" || hostNativeTouch)) {
                            val pBase = VideoGeometry.normalise(
                                zoomBaseCx, zoomBaseCy, viewW, viewH,
                                streamWidthPx, streamHeightPx, streamLetterboxed,
                            )
                            val pCur = VideoGeometry.normalise(
                                cx, cy, viewW, viewH,
                                streamWidthPx, streamHeightPx, streamLetterboxed,
                            )
                            if (pCur != null) {
                                cancelActiveNativeTouches()
                                twoFingerScrollActive = true
                                twoFingerVelX = 0f
                                twoFingerVelY = 0f
                                twoFingerScrollLocker.reset()
                                twoFingerLastMoveMs = android.os.SystemClock.uptimeMillis()
                                val startX = pBase?.x ?: pCur.x
                                val startY = pBase?.y ?: pCur.y
                                twoFingerLastCxNorm = pCur.x
                                twoFingerLastCyNorm = pCur.y
                                val twoGain = 1.2f * twoFingerSensState.value
                                val initDx = (pCur.x - startX) * twoGain
                                val initDy = (pCur.y - startY) * twoGain
                                val vw = streamWidthPx.takeIf { it > 1 }?.toFloat() ?: 1920f
                                val vh = streamHeightPx.takeIf { it > 1 }?.toFloat() ?: 1080f
                                val (fdx, fdy) = twoFingerScrollLocker.filter(initDx, initDy, vw, vh)
                                val acts = ArrayList<PointerAction>(2)
                                acts.add(PointerAction.Move(startX, startY))
                                if (kotlin.math.abs(fdx) > 1e-4f || kotlin.math.abs(fdy) > 1e-4f) {
                                    acts.add(PointerAction.Scroll(fdx, fdy))
                                }
                                dispatchPointerActions(acts)
                            }
                        }
                    }
                    val spreadingOut = spanNow > zoomBaseSpan
                    val minSpanPx = 28f * density
                    val pinchDominates = spanDelta >= centroidTravel * 0.85f
                    if (!twoFingerScrollLocked &&
                        spreadingOut &&
                        spanDelta > minSpanPx &&
                        ratio >= PINCH_ENTER_RATIO &&
                        pinchDominates
                    ) {
                        pinchActive = true
                        pinchConsumedGesture = true
                        zoomPrevSpan = spanNow
                        zoomPanPrevCx = cx
                        zoomPanPrevCy = cy
                        cancelTouchPointerGesture()
                        cancelActiveNativeTouches()
                        zoomDragPrimed = false
                    }
                }
            }
        }
        if (twoFingerScrollActive) {
            when (event.actionMasked) {
                MotionEvent.ACTION_MOVE -> {
                    val pCur = VideoGeometry.normalise(
                        cx, cy, viewW, viewH,
                        streamWidthPx, streamHeightPx, streamLetterboxed,
                    )
                    if (pCur != null) {
                        val twoGain = 1.2f * twoFingerSensState.value
                        val rawDx = (pCur.x - twoFingerLastCxNorm) * twoGain
                        val rawDy = (pCur.y - twoFingerLastCyNorm) * twoGain
                        twoFingerLastCxNorm = pCur.x
                        twoFingerLastCyNorm = pCur.y
                        val vw = streamWidthPx.takeIf { it > 1 }?.toFloat() ?: 1920f
                        val vh = streamHeightPx.takeIf { it > 1 }?.toFloat() ?: 1080f
                        val (sdx, sdy) = twoFingerScrollLocker.filter(rawDx, rawDy, vw, vh)
                        val nowMs = android.os.SystemClock.uptimeMillis()
                        val dt = (nowMs - twoFingerLastMoveMs).coerceIn(4L, 80L).toFloat()
                        twoFingerLastMoveMs = nowMs
                        val instVx = sdx / dt
                        val instVy = sdy / dt
                        twoFingerVelX = twoFingerVelX * 0.45f + instVx * 0.55f
                        twoFingerVelY = twoFingerVelY * 0.45f + instVy * 0.55f
                        if (kotlin.math.abs(sdx) > 1e-4f || kotlin.math.abs(sdy) > 1e-4f) {
                            dispatchPointerActions(listOf(PointerAction.Scroll(sdx, sdy)))
                        }
                    }
                    return true
                }
                MotionEvent.ACTION_POINTER_UP -> {
                    twoFingerScrollActive = false
                    twoFingerScrollCooldown = true
                    twoFingerScrollLocked = false
                    zoomBaseSpan = 0f
                    zoomBaseCx = 0f
                    zoomBaseCy = 0f
                    startTwoFingerFlingIfFast()
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    twoFingerScrollActive = false
                    twoFingerScrollLocked = false
                    twoFingerScrollCooldown = false
                    if (event.actionMasked == MotionEvent.ACTION_UP) {
                        startTwoFingerFlingIfFast()
                    }
                    return true
                }
            }
        }
        if (pinchActive) {
            when (event.actionMasked) {
                MotionEvent.ACTION_POINTER_UP -> {
                    // 还剩一根手指：转本地单指平移画布，不触发任何点击或远端滚动
                    pinchActive = false
                    zoomPrevSpan = 0f
                    zoomBaseSpan = 0f
                    zoomBaseCx = 0f
                    zoomBaseCy = 0f
                    twoFingerScrollLocked = false
                    zoomDragPrimed = false
                    settleZoomIfNearOne()
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    pinchActive = false
                    pinchConsumedGesture = false
                    zoomPrevSpan = 0f
                    zoomBaseSpan = 0f
                    zoomBaseCx = 0f
                    zoomBaseCy = 0f
                    twoFingerScrollLocked = false
                    settleZoomIfNearOne()
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (zoomPrevSpan > 1f && spanNow > 1f) {
                        val ratio = spanNow / zoomPrevSpan
                        val panDx = (cx - zoomPanPrevCx) * viewZoom
                        val panDy = (cy - zoomPanPrevCy) * viewZoom
                        applyLocalPinchStep(ratio, cx, cy, panDx, panDy)
                    }
                    zoomPrevSpan = spanNow
                    zoomPanPrevCx = cx
                    zoomPanPrevCy = cy
                    return true
                }
            }
        }
        if (useNativeTouchPath && !twoFingerScrollActive && !pinchActive) {
            // 尚未判定为滚动或缩放的边界窗口内：不把第二指落下/双指微移透传给桌面。
            // 否则 Chrome 会短暂收到原生双触点并弹出文字选中/“复制”浮窗，打断后续滚动。
            // 第一根手指的 ACTION_DOWN 可能已经发过原生 TOUCH_DOWN / 鼠标左键：
            // 进入双指未决窗口立即取消它们，防止后续 UP 被本地消费导致远端留下卡住的触点/按键。
            cancelActiveNativeTouches()
            if (event.actionMasked == MotionEvent.ACTION_CANCEL) {
                pinchConsumedGesture = false
                zoomPrevSpan = 0f
                zoomBaseSpan = 0f
                twoFingerScrollLocked = false
            }
            return true
        }
        zoomPrevSpan = spanNow
        zoomPanPrevCx = cx
        zoomPanPrevCy = cy
    } else {
        if (event.actionMasked == MotionEvent.ACTION_UP || event.actionMasked == MotionEvent.ACTION_CANCEL) {
            val wasMultiFinger = multiFingerConsumed
            multiFingerConsumed = false
            pinchActive = false
            pinchConsumedGesture = false
            zoomPrevSpan = 0f
            zoomBaseSpan = 0f
            zoomBaseCx = 0f
            zoomBaseCy = 0f
            twoFingerScrollLocked = false
            twoFingerScrollActive = false
            twoFingerScrollCooldown = false
            settleZoomIfNearOne()
            if (wasMultiFinger) {
                cancelActiveNativeTouches()
                return true
            }
        } else if (multiFingerConsumed) {
            // 多指手势还没全部抬起时的剩余手指移动：继续本地消费，不发给远端；
            // 同时兜底清掉任何未收干净的原生触点/按键状态（幂等）。
            cancelActiveNativeTouches()
            return true
        } else if (zoomBaseSpan > 1f) {
            zoomBaseSpan = 0f
            zoomBaseCx = 0f
            zoomBaseCy = 0f
            twoFingerScrollLocked = false
            twoFingerScrollActive = false
        }
    }
    if (pinchConsumedGesture || twoFingerScrollCooldown) return true

    // 本地已放大时（viewZoom > 1.05）：单指拖动 = 1:1 平移本地画面；原地轻点 = 精确点击放大后的远端位置
    if (viewZoom > ZOOM_ACTIVE_THRESHOLD && event.pointerCount == 1) {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                cancelTouchPointerGesture()
                zoomDragX = event.x
                zoomDragY = event.y
                zoomDragged = false
                zoomDragPrimed = true
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                if (!zoomDragPrimed) {
                    zoomDragX = event.x; zoomDragY = event.y; zoomDragPrimed = true; return true
                }
                val dxPx = event.x - zoomDragX
                val dyPx = event.y - zoomDragY
                zoomDragX = event.x; zoomDragY = event.y
                if (kotlin.math.abs(dxPx) * viewZoom > 8f || kotlin.math.abs(dyPx) * viewZoom > 8f) zoomDragged = true
                applyPan(dxPx * viewZoom, dyPx * viewZoom)
                return true
            }
            MotionEvent.ACTION_UP -> {
                // 只有本分支真正接过 ACTION_DOWN 才算点击；捏合收尾后剩余手指抬起不得补发幽灵点击。
                val wasPrimed = zoomDragPrimed
                zoomDragPrimed = false
                if (wasPrimed && !zoomDragged) {
                    val p0 = VideoGeometry.normalise(
                        event.x, event.y, viewW, viewH,
                        streamWidthPx, streamHeightPx, streamLetterboxed)
                    if (p0 != null) {
                        // 与单指路径一致：Linux 主机的仅触控/混合模式统一走触控板模型
                        // （指针精确定位 + 左键）；Windows 原生触控走原生物理轻点。
                        if (!hostIsLinux &&
                            (mode == "touch" || (hostNativeTouch && mode != "mouse"))) {
                            dispatchTouchBatch(listOf(
                                TouchWireEvent(InputCodec.TOUCH_DOWN, 0, p0.x, p0.y),
                                TouchWireEvent(InputCodec.TOUCH_UP, 0, p0.x, p0.y)))
                        } else {
                            val nowMs = android.os.SystemClock.uptimeMillis()
                            touchPointerRecognizer.updateViewport(viewW.toFloat(), viewH.toFloat())
                            touchPointerRecognizer.updateVideoSize(streamWidthPx.toFloat(), streamHeightPx.toFloat())
                            dispatchRecognizerCommands(touchPointerRecognizer.onPointerDown(0, p0.x, p0.y, nowMs))
                            dispatchRecognizerCommands(touchPointerRecognizer.onPointerUp(0, p0.x, p0.y, nowMs))
                            rescheduleRecognizerTimer()
                        }
                    }
                }
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                zoomDragPrimed = false
                cancelTouchPointerGesture()
                return true
            }
        }
    }

    if (mode == "mouse") return true
    // Linux 主机（GTK/Electron/Chromium 文本编辑）的原生单指触控会被桌面当作文本划词，
    // 稍微移动就选出一大片文字且无法精确落点：仅触控和混合模式都统一走已修复的
    // 触控板/鼠标模型（轻点 = 指针精确落点并左键、移动 = 平滑滚动、长按 = 右键，
    // 不会因停顿/微调误触发左键拖选）。仅触控模式只是禁用物理鼠标事件，触控本身不再用
    // 老的原生单指通路。Windows 原生 InjectTouchInput 完善，仍保留原生触控。
    if (hostIsLinux) return handlePointerModelTouch(event, viewW, viewH)
    if (mode == "touch" || hostNativeTouch) return handleNativeTouch(event, viewW, viewH)
    return handlePointerModelTouch(event, viewW, viewH)
}

internal fun MainActivityV2.handleMouseTouch(event: MotionEvent, viewW: Int, viewH: Int): Boolean {
    if (!lastPointerWasMouse) {
        lastPointerWasMouse = true
        runCatching { syncPointerVisibility() }
    }
    val p = VideoGeometry.normalise(
        event.x, event.y, viewW, viewH,
        streamWidthPx, streamHeightPx, streamLetterboxed,
    )
    if (p != null) {
        lastMoveX = p.x
        lastMoveY = p.y
        gestureInterpreter?.syncPointer(p.x, p.y)
    }
    when (event.actionMasked) {
        MotionEvent.ACTION_CANCEL -> {
            mouseSyntheticPrimary = false
            syncMouseButtons(0)
            return true
        }
        MotionEvent.ACTION_UP,
        MotionEvent.ACTION_POINTER_UP -> {
            mouseSyntheticPrimary = false
            syncMouseButtons(0, prefixMove = p?.let { PointerAction.Move(it.x, it.y) })
            return true
        }
        MotionEvent.ACTION_DOWN,
        MotionEvent.ACTION_MOVE -> {
            val state = when {
                event.buttonState != 0 -> {
                    mouseSyntheticPrimary = false
                    event.buttonState
                }
                event.actionMasked == MotionEvent.ACTION_DOWN -> {
                    mouseSyntheticPrimary = true
                    MotionEvent.BUTTON_PRIMARY
                }
                mouseSyntheticPrimary -> MotionEvent.BUTTON_PRIMARY
                else -> 0
            }
            syncMouseButtons(state, prefixMove = p?.let { PointerAction.Move(it.x, it.y) })
            return true
        }
        else -> return false
    }
}

internal fun MainActivityV2.syncMouseButtons(newState: Int, prefixMove: PointerAction.Move? = null) {
    val maskAll = MotionEvent.BUTTON_PRIMARY or MotionEvent.BUTTON_SECONDARY or MotionEvent.BUTTON_TERTIARY
    val masked = newState and maskAll
    val actions = ArrayList<PointerAction>(4)
    if (prefixMove != null) actions.add(prefixMove)
    val pairs = arrayOf(
        MotionEvent.BUTTON_PRIMARY to InputCodec.BUTTON_LEFT,
        MotionEvent.BUTTON_SECONDARY to InputCodec.BUTTON_RIGHT,
        MotionEvent.BUTTON_TERTIARY to InputCodec.BUTTON_MIDDLE,
    )
    for ((flag, btn) in pairs) {
        val wasDown = (mouseButtonsHeld and flag) != 0
        val nowDown = (masked and flag) != 0
        if (wasDown != nowDown) {
            actions.add(PointerAction.Button(btn, nowDown))
        }
    }
    mouseButtonsHeld = masked
    if (actions.isNotEmpty()) {
        dispatchPointerActions(actions)
    }
}

internal fun MainActivityV2.allocTouchSlot(pointerId: Int): Int {
    pointerSlotMap[pointerId]?.let { return it }
    // 协议 stateExtra 触控位图仅 10 位（bit0..9）：不能分配 >=10 的槽位，
    // 否则服务端收到本包后会立刻按位图对账把该触点当孤儿释放。
    var slot = 0
    while (pointerSlotMap.containsValue(slot) && slot < 10) slot++
    if (slot >= 10) return -1
    pointerSlotMap[pointerId] = slot
    return slot
}

internal fun MainActivityV2.applyLongPressActions(actions: List<LongPressDetector.Action>) {
    for (a in actions) {
        when (a) {
            LongPressDetector.Action.CancelPendingTimer -> {
                inputHandler.removeCallbacks(nativeLongPressRunnable)
            }
            LongPressDetector.Action.ReleaseRightButton -> {
                inputHandler.removeCallbacks(nativeLongPressRunnable)
                dispatchPointerActions(
                    listOf(PointerAction.Button(InputCodec.BUTTON_RIGHT, false)),
                )
            }
            LongPressDetector.Action.FireRightClick -> {
                // 由 nativeLongPressRunnable 处理（需要触觉反馈与取消触点顺序）
            }
        }
    }
}

internal fun MainActivityV2.handleNativeTouch(event: MotionEvent, viewW: Int, viewH: Int): Boolean {
    fun normAt(idx: Int) = VideoGeometry.normalise(
        event.getX(idx), event.getY(idx), viewW, viewH,
        streamWidthPx, streamHeightPx, streamLetterboxed,
    )

    when (event.actionMasked) {
        MotionEvent.ACTION_DOWN -> {
            if (pointerSlotMap.isNotEmpty() || touchActiveMask != 0) {
                cancelActiveNativeTouches()
            }
            val p = normAt(0) ?: return false
            val nowMs = android.os.SystemClock.uptimeMillis()
            tapDragEscalator.updateDensity(resources.displayMetrics.density)
            val tapDragDown = tapDragEscalator.onPrimaryDown(
                event.getX(0), event.getY(0), p.x, p.y, nowMs,
            )
            val slot = allocTouchSlot(event.getPointerId(0))
            if (slot < 0) return true
            val bit = 1 shl slot
            touchCoordX[slot] = p.x
            touchCoordY[slot] = p.y
            touchDownNormX[slot] = p.x
            touchDownNormY[slot] = p.y
            touchDownPxX[slot] = event.getX(0)
            touchDownPxY[slot] = event.getY(0)
            touchActiveMask = touchActiveMask or bit
            touchMovedMask = touchMovedMask and bit.inv()
            dispatchTouchBatch(listOf(TouchWireEvent(InputCodec.TOUCH_DOWN, slot, p.x, p.y)))
            // 处于 Tap-and-Drag 候选态时不启动长按右键，允许轻点后稍作停顿再拖动窗口。
            if (tapDragDown == TapDragEscalator.DownResult.CANDIDATE) {
                applyLongPressActions(longPressDetector.reset())
            } else {
                // 启动长按右键判定（普通轻点/拖动不受影响，落指即已发原生 TOUCH_DOWN）
                longPressDetector.slopPx =
                    LongPressDetector.DEFAULT_SLOP_DP * resources.displayMetrics.density
                longPressNormPos = p
                applyLongPressActions(longPressDetector.onDown(nowMs))
                inputHandler.postDelayed(nativeLongPressRunnable, longPressDetector.timeoutMs)
            }
            return true
        }
        MotionEvent.ACTION_POINTER_DOWN -> {
            if (tapDragEscalator.onSecondFinger()) {
                dispatchPointerActions(listOf(PointerAction.Button(InputCodec.BUTTON_LEFT, false)))
            }
            applyLongPressActions(longPressDetector.onSecondFinger())
            val idx = event.actionIndex
            val p = normAt(idx) ?: return true
            val slot = allocTouchSlot(event.getPointerId(idx))
            if (slot < 0) return true
            val bit = 1 shl slot
            touchCoordX[slot] = p.x
            touchCoordY[slot] = p.y
            touchDownNormX[slot] = p.x
            touchDownNormY[slot] = p.y
            touchDownPxX[slot] = event.getX(idx)
            touchDownPxY[slot] = event.getY(idx)
            touchActiveMask = touchActiveMask or bit
            touchMovedMask = touchMovedMask and bit.inv()
            dispatchTouchBatch(listOf(TouchWireEvent(InputCodec.TOUCH_DOWN, slot, p.x, p.y)))
            return true
        }
        MotionEvent.ACTION_MOVE -> {
            // 轻点再按住拖（Tap-and-Drag）：单指在候选态滑出阈值 → 取消原生触点并无缝升级为
            // 真实鼠标左键拖拽（兼容 XWayland / 最大化 Chrome / Electron / Dock 图标拖动）。
            if (event.pointerCount == 1) {
                val p0 = normAt(0)
                if (p0 != null) {
                    when (val td = tapDragEscalator.onPrimaryMove(event.getX(0), event.getY(0), p0.x, p0.y)) {
                        is TapDragEscalator.MoveResult.StartMouseDrag -> {
                            cancelActiveNativeTouches(resetLongPress = true, resetTapDrag = false)
                            surfaceView.performHapticFeedback(
                                android.view.HapticFeedbackConstants.CLOCK_TICK,
                            )
                            // 分两次入队：确保 Move(anchor) + Button(LEFT, down) 落在原位后再移动，
                            // 避免同一批里后一个 Move 覆盖锚点坐标。
                            dispatchPointerActions(
                                listOf(
                                    PointerAction.Move(td.anchorX, td.anchorY),
                                    PointerAction.Button(InputCodec.BUTTON_LEFT, true),
                                ),
                            )
                            dispatchPointerActions(listOf(PointerAction.Move(td.curX, td.curY)))
                            return true
                        }
                        is TapDragEscalator.MoveResult.ContinueMouseDrag -> {
                            dispatchPointerActions(listOf(PointerAction.Move(td.curX, td.curY)))
                            return true
                        }
                        TapDragEscalator.MoveResult.Passthrough -> {}
                    }
                }
            }
            // 长按跟踪：位移超过 slop 自动取消长按计时，原生拖动照常继续
            if (longPressDetector.isPending) {
                longPressNormPos = normAt(0) ?: longPressNormPos
                val slot0 = pointerSlotMap[event.getPointerId(0)]
                if (slot0 != null && (touchActiveMask and (1 shl slot0)) != 0) {
                    val dx = event.getX(0) - touchDownPxX[slot0]
                    val dy = event.getY(0) - touchDownPxY[slot0]
                    applyLongPressActions(
                        longPressDetector.onMove(kotlin.math.sqrt(dx * dx + dy * dy)),
                    )
                }
            }
            if (pointerSlotMap.isEmpty()) return false
            val tapJitterPx = (1.5f * resources.displayMetrics.density).coerceAtLeast(2f)
            val tapJitterSq = tapJitterPx * tapJitterPx
            val batch = ArrayList<TouchWireEvent>(event.pointerCount)
            for (i in 0 until event.pointerCount) {
                val slot = pointerSlotMap[event.getPointerId(i)] ?: continue
                val bit = 1 shl slot
                if ((touchMovedMask and bit) == 0) {
                    val ddx = event.getX(i) - touchDownPxX[slot]
                    val ddy = event.getY(i) - touchDownPxY[slot]
                    if (ddx * ddx + ddy * ddy < tapJitterSq) continue
                    touchMovedMask = touchMovedMask or bit
                }
                val p = normAt(i) ?: continue
                val singleSens = singleFingerSensState.value
                val effX: Float
                val effY: Float
                if (event.pointerCount == 1 && kotlin.math.abs(singleSens - 1.0f) > 0.01f) {
                    effX = (touchDownNormX[slot] + (p.x - touchDownNormX[slot]) * singleSens)
                        .coerceIn(0.002f, 0.998f)
                    effY = (touchDownNormY[slot] + (p.y - touchDownNormY[slot]) * singleSens)
                        .coerceIn(0.002f, 0.998f)
                } else {
                    effX = p.x
                    effY = p.y
                }
                if ((touchActiveMask and bit) != 0 &&
                    kotlin.math.abs(effX - touchCoordX[slot]) < 1e-4f &&
                    kotlin.math.abs(effY - touchCoordY[slot]) < 1e-4f
                ) {
                    continue
                }
                touchCoordX[slot] = effX
                touchCoordY[slot] = effY
                touchActiveMask = touchActiveMask or bit
                batch.add(TouchWireEvent(InputCodec.TOUCH_MOVE, slot, effX, effY))
            }
            if (batch.isNotEmpty()) dispatchTouchBatch(batch)
            return true
        }
        MotionEvent.ACTION_POINTER_UP -> {
            if (tapDragEscalator.onSecondFinger()) {
                dispatchPointerActions(listOf(PointerAction.Button(InputCodec.BUTTON_LEFT, false)))
                return true
            }
            val lp = longPressDetector.onSecondFinger()
            applyLongPressActions(lp)
            if (lp.any { it is LongPressDetector.Action.ReleaseRightButton }) {
                return true
            }
            val idx = event.actionIndex
            val pid = event.getPointerId(idx)
            val slot = pointerSlotMap.remove(pid) ?: return true
            val bit = 1 shl slot
            val hadLast = (touchActiveMask and bit) != 0
            val lastX = touchCoordX[slot]
            val lastY = touchCoordY[slot]
            val wasMoving = (touchMovedMask and bit) != 0
            touchActiveMask = touchActiveMask and bit.inv()
            touchMovedMask = touchMovedMask and bit.inv()
            val p = if (wasMoving) normAt(idx) else null
            val ux = p?.x ?: if (hadLast) lastX else return true
            val uy = p?.y ?: lastY
            dispatchTouchBatch(listOf(TouchWireEvent(InputCodec.TOUCH_UP, slot, ux, uy)))
            return true
        }
        MotionEvent.ACTION_UP -> {
            val tdUp = tapDragEscalator.onPrimaryUp(android.os.SystemClock.uptimeMillis())
            if (tdUp == TapDragEscalator.UpResult.END_MOUSE_DRAG) {
                val p = normAt(event.actionIndex)
                val acts = ArrayList<PointerAction>(2)
                if (p != null) acts.add(PointerAction.Move(p.x, p.y))
                acts.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
                dispatchPointerActions(acts)
                pointerSlotMap.clear()
                touchActiveMask = 0
                touchMovedMask = 0
                return true
            }
            val lp = longPressDetector.onUp()
            applyLongPressActions(lp)
            if (lp.any { it is LongPressDetector.Action.ReleaseRightButton }) {
                // 长按右键收尾：原生触点此前已被取消，这里只松右键，不再发 TOUCH_UP
                pointerSlotMap.clear()
                touchActiveMask = 0
                touchMovedMask = 0
                return true
            }
            if (pointerSlotMap.isEmpty()) return false
            val batch = ArrayList<TouchWireEvent>(pointerSlotMap.size)
            val idx = event.actionIndex
            val pid = event.getPointerId(idx)
            val primarySlot = pointerSlotMap.remove(pid)
            if (primarySlot != null) {
                val bit = 1 shl primarySlot
                val hadLast = (touchActiveMask and bit) != 0
                val lastX = touchCoordX[primarySlot]
                val lastY = touchCoordY[primarySlot]
                val wasMoving = (touchMovedMask and bit) != 0
                touchActiveMask = touchActiveMask and bit.inv()
                touchMovedMask = touchMovedMask and bit.inv()
                val p = if (wasMoving) normAt(idx) else null
                if (p != null) {
                    val singleSens = singleFingerSensState.value
                    val ux = if (kotlin.math.abs(singleSens - 1.0f) > 0.01f) {
                        (touchDownNormX[primarySlot] + (p.x - touchDownNormX[primarySlot]) * singleSens)
                            .coerceIn(0.002f, 0.998f)
                    } else p.x
                    val uy = if (kotlin.math.abs(singleSens - 1.0f) > 0.01f) {
                        (touchDownNormY[primarySlot] + (p.y - touchDownNormY[primarySlot]) * singleSens)
                            .coerceIn(0.002f, 0.998f)
                    } else p.y
                    batch.add(TouchWireEvent(InputCodec.TOUCH_UP, primarySlot, ux, uy))
                } else if (hadLast) {
                    batch.add(TouchWireEvent(InputCodec.TOUCH_UP, primarySlot, lastX, lastY))
                }
            }
            for ((_, slot) in pointerSlotMap) {
                val bit = 1 shl slot
                val ux = if ((touchActiveMask and bit) != 0) touchCoordX[slot] else 0.5f
                val uy = if ((touchActiveMask and bit) != 0) touchCoordY[slot] else 0.5f
                batch.add(TouchWireEvent(InputCodec.TOUCH_UP, slot, ux, uy))
            }
            pointerSlotMap.clear()
            touchActiveMask = 0
            touchMovedMask = 0
            if (batch.isNotEmpty()) dispatchTouchBatch(batch)
            return true
        }
        MotionEvent.ACTION_CANCEL -> {
            cancelActiveNativeTouches()
            return true
        }
        else -> return false
    }
}

// ── Moonlight 鼠标模型识别器（默认 both 模式）分发与定时器适配 ────────────────────

internal fun MainActivityV2.dispatchRecognizerCommands(cmds: List<TouchPointerRecognizer.Cmd>) {
    if (cmds.isEmpty()) return
    var rightClickPressed = false
    var actions = ArrayList<PointerAction>(cmds.size)
    for (c in cmds) {
        when (c) {
            is TouchPointerRecognizer.Cmd.Move -> actions.add(PointerAction.Move(c.x, c.y))
            is TouchPointerRecognizer.Cmd.Button -> {
                if (c.button == TouchPointerRecognizer.BTN_RIGHT && c.pressed) rightClickPressed = true
                actions.add(PointerAction.Button(c.button, c.pressed))
            }
            is TouchPointerRecognizer.Cmd.Scroll -> actions.add(PointerAction.Scroll(c.dx, c.dy))
        }
    }
    if (rightClickPressed) {
        val haptic = if (android.os.Build.VERSION.SDK_INT >= 23) {
            android.view.HapticFeedbackConstants.CONTEXT_CLICK
        } else {
            android.view.HapticFeedbackConstants.LONG_PRESS
        }
        surfaceView.performHapticFeedback(haptic)
    }
    dispatchPointerActions(actions)
}

internal fun MainActivityV2.rescheduleRecognizerTimer() {
    inputHandler.removeCallbacks(touchRecognizerTimer)
    val next = touchPointerRecognizer.nextDeadlineMs() ?: return
    val delayMs = (next - android.os.SystemClock.uptimeMillis()).coerceAtLeast(1L)
    inputHandler.postDelayed(touchRecognizerTimer, delayMs)
}

internal fun MainActivityV2.handleRecognizerTimer() {
    dispatchRecognizerCommands(touchPointerRecognizer.onTimer(android.os.SystemClock.uptimeMillis()))
    rescheduleRecognizerTimer()
}

internal fun MainActivityV2.cancelTouchPointerGesture() {
    inputHandler.removeCallbacks(touchRecognizerTimer)
    dispatchRecognizerCommands(touchPointerRecognizer.onCancel())
    touchGestureActive = false
}

/**
 * 新会话建连/重连时复位本地视图与手势状态：
 * 上一场残留的 viewZoom > 1.05 会把单指输入一直拦截成本地平移（单指点击/上滑全部失效），
 * 残留的原生触点、拖拽按键与惯性也必须清掉，否则只能重启进程才能恢复。
 */
internal fun MainActivityV2.resetInputStateForNewSession() {
    hwModifierUsageMask = 0
    hwModifierBits = 0
    cancelActiveNativeTouches()
    cancelTouchPointerGesture()
    stopTwoFingerFling()
    setZoom(1f)
    zoomDragPrimed = false
    zoomDragged = false
    zoomPrevSpan = 0f
    zoomBaseSpan = 0f
    zoomBaseCx = 0f
    zoomBaseCy = 0f
    zoomPanPrevCx = 0f
    zoomPanPrevCy = 0f
    pinchActive = false
    pinchConsumedGesture = false
    twoFingerScrollLocked = false
    twoFingerScrollActive = false
    twoFingerScrollCooldown = false
    multiFingerConsumed = false
    if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
        mouseSyntheticPrimary = false
        syncMouseButtons(0)
    }
}

internal fun MainActivityV2.handlePointerModelTouch(event: MotionEvent, viewW: Int, viewH: Int): Boolean {
    fun normIndex(i: Int): Pair<Float, Float>? {
        val p = VideoGeometry.normalise(
            event.getX(i), event.getY(i), viewW, viewH,
            streamWidthPx, streamHeightPx, streamLetterboxed) ?: return null
        return p.x to p.y
    }
    val nowMs = android.os.SystemClock.uptimeMillis()
    touchPointerRecognizer.updateViewport(viewW.toFloat(), viewH.toFloat())
    touchPointerRecognizer.updateVideoSize(streamWidthPx.toFloat(), streamHeightPx.toFloat())
    touchPointerRecognizer.singleFingerScrollScale = singleFingerSensState.value
    touchPointerRecognizer.twoFingerScrollScale = twoFingerSensState.value

    when (event.actionMasked) {
        MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
            val idx = event.actionIndex
            val p = normIndex(idx) ?: return true
            if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                cancelTouchPointerGesture()
                touchGestureActive = true
            }
            val pid = event.getPointerId(idx)
            dispatchRecognizerCommands(touchPointerRecognizer.onPointerDown(pid, p.first, p.second, nowMs))
            rescheduleRecognizerTimer()
            return true
        }
        MotionEvent.ACTION_MOVE -> {
            val positions = HashMap<Int, Pair<Float, Float>>(event.pointerCount)
            for (i in 0 until event.pointerCount) {
                val p = normIndex(i) ?: continue
                positions[event.getPointerId(i)] = p
            }
            dispatchRecognizerCommands(touchPointerRecognizer.onMove(positions, nowMs))
            rescheduleRecognizerTimer()
            return true
        }
        MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP -> {
            val idx = event.actionIndex
            val pid = event.getPointerId(idx)
            val p = normIndex(idx)
            if (p != null) {
                dispatchRecognizerCommands(touchPointerRecognizer.onPointerUp(pid, p.first, p.second, nowMs))
            } else {
                cancelTouchPointerGesture()
            }
            if (event.actionMasked == MotionEvent.ACTION_UP) touchGestureActive = false
            rescheduleRecognizerTimer()
            return true
        }
        MotionEvent.ACTION_CANCEL -> {
            cancelTouchPointerGesture()
            return true
        }
        else -> return false
    }
}

internal fun MainActivityV2.stopTwoFingerFling() {
    if (twoFingerFlingActive) {
        twoFingerFlingActive = false
        twoFingerFlingVx = 0f
        twoFingerFlingVy = 0f
        inputHandler.removeCallbacks(twoFingerFlingRunnable)
    }
}

internal fun MainActivityV2.startTwoFingerFlingIfFast() {
    val idleMs = android.os.SystemClock.uptimeMillis() - twoFingerLastMoveMs
    if (idleMs > 90L) return
    val vw = streamWidthPx.takeIf { it > 1 }?.toFloat() ?: 1920f
    val vh = streamHeightPx.takeIf { it > 1 }?.toFloat() ?: 1080f
    val flingAxis = if (twoFingerScrollLocker.axis != 0) {
        twoFingerScrollLocker.axis
    } else {
        if (kotlin.math.abs(twoFingerVelY) * vh >= kotlin.math.abs(twoFingerVelX) * vw) 1 else 2
    }
    val fvx = if (flingAxis == 1) 0f else twoFingerVelX
    val fvy = if (flingAxis == 2) 0f else twoFingerVelY
    val speed = kotlin.math.hypot(fvx, fvy)
    if (speed < 0.00035f) return
    val maxSpeed = 0.009f
    val scale = if (speed > maxSpeed) maxSpeed / speed else 1f
    twoFingerFlingVx = fvx * scale
    twoFingerFlingVy = fvy * scale
    twoFingerFlingActive = true
    inputHandler.removeCallbacks(twoFingerFlingRunnable)
    inputHandler.postDelayed(twoFingerFlingRunnable, 16L)
}

internal fun MainActivityV2.cancelActiveNativeTouches(
    resetLongPress: Boolean = true,
    resetTapDrag: Boolean = true,
) {
    // 外部取消（双指捏合、缩放、断连等）同步终止长按计时与 Tap-and-Drag 鼠标左键拖拽；
    // 从 nativeLongPressRunnable 内部调用时传入 resetLongPress=false，避免在按右键前
    // 提前把刚进入 FIRED 的状态当成“松开右键”误发一条裸 Button(RIGHT, false)。
    cancelTouchPointerGesture()
    if (resetLongPress) applyLongPressActions(longPressDetector.reset())
    if (resetTapDrag && tapDragEscalator.reset()) {
        dispatchPointerActions(listOf(PointerAction.Button(InputCodec.BUTTON_LEFT, false)))
    }
    val hadActive = pointerSlotMap.isNotEmpty() || touchActiveMask != 0
    pointerSlotMap.clear()
    touchActiveMask = 0
    touchMovedMask = 0
    synchronized(inputOutLock) {
        inputHandler.removeCallbacks(touchFlushRunnable)
        var m = pendingTouchMask
        pendingTouchMask = 0
        while (m != 0) {
            val s = Integer.numberOfTrailingZeros(m)
            m = m and (m - 1)
            pendingTouchSlots[s] = null
        }
        touchThrottleDropped = false
    }
    if (hadActive) {
        dispatchTouchBatch(listOf(TouchWireEvent(InputCodec.TOUCH_CANCEL, 255, 0f, 0f)))
    }
}
