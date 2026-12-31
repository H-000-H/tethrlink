package com.tethrlink.input

import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.pow

/**
 * 触控 → 桌面鼠标/触屏手势识别器（纯 Kotlin，无 Android 依赖，便于 JVM 单测）。
 *
 * 手势映射对齐 Windows 触屏操作体验，同时保证点击在 XWayland / Wayland 应用里都可靠：
 * - **轻点**：合成鼠标左键点击，带 **100ms 最短按键驻留**（Moonlight `RelativeTouchContext`：
 *   "allow for apps that use polling to detect mouse button presses"，防止轮询型按钮漏检瞬间点击）。
 * - **长按**（静止 650ms，Moonlight `DRAG_TIME_THRESHOLD`）：鼠标右键点击（100ms 后自动抬起）。
 * - **单指滑动**（越过起滚阈值）：**跟手滚动**（内容随手指方向移动，向上滑 = 页面向下滚），
 *   **不再按住左键拖拽框选文字/窗口**；松手若速度足够快则进入**惯性滚动（fling）**，
 *   衰减曲线沿用项目 `GestureInterpreter`（0.94 / 16ms）。按住期间不动再松手不触发惯性。
 * - **双指平移**：两指整体移动时跟手滚动（支持惯性）。双指捏合缩放由界面层做本地画面放大（RustDesk 风格）。
 * - **双指轻点**（250ms 内未滚动未缩放）：鼠标右键点击（与 Windows 触屏一致）。
 * - 双指抬起其中一根后，剩余手指**不立刻接续滚屏**（防捏合/双指手势收尾时画面跳动），
 *   且不会产生单指轻点（Moonlight `isTap` 仅未参与多指的手势才可点击的规则）。
 *
 * 定时采用事件驱动（不轮询）：调用方在每次事件或 [onTimer] 后按 [nextDeadlineMs]
 * 调度一次性延迟任务（Android 端 `inputHandler.postDelayed`），空闲时无定时器。
 */
class TouchPointerRecognizer(tuning: Tuning = Tuning.forDensity(2.0f)) {

    data class Tuning(
        val tapTimeMs: Long = 250L,
        val holdDragDelayMs: Long = 260L,
        val doubleTapDragWindowMs: Long = 320L,
        val longPressMs: Long = 650L,
        val buttonHoldMs: Long = 100L,
        val moveAxisThresholdPx: Float,
        val cumulativeThresholdPx: Float,
        val scrollStartThresholdPx: Float,
        val tapDragRadiusPx: Float = 72f,
        /** 手指归一化位移 → 上行 Scroll 归一化增量的增益。 */
        val scrollGain: Float = 1.2f,
        val flingDecayPerFrame: Float = 0.94f,
        val flingFrameMs: Long = 16L,
        val flingMinSpeed: Float = 0.0004f,
        val maxFlingSpeed: Float = 0.008f,
    ) {
        companion object {
            /** 以高密度平板 dp 参数折算（density 缩放由调用方负责）。 */
            fun forDensity(density: Float) = Tuning(
                tapTimeMs = 250L,
                holdDragDelayMs = 260L,
                doubleTapDragWindowMs = 320L,
                longPressMs = 650L,
                buttonHoldMs = 100L,
                moveAxisThresholdPx = 12f * density,
                cumulativeThresholdPx = 18f * density,
                scrollStartThresholdPx = 7f * density,
                tapDragRadiusPx = 36f * density,
            )
        }
    }

    sealed interface Cmd {
        /** 绝对定位光标（坐标为归一化视频坐标 [0,1]）。 */
        data class Move(val x: Float, val y: Float) : Cmd
        data class Button(val button: Int, val pressed: Boolean) : Cmd
        /** 跟手滚轴增量（归一化屏宽/屏高比例，交由 PointerAction.Scroll / axis 上行，内容跟随手指方向）。 */
        data class Scroll(val dx: Float, val dy: Float) : Cmd
    }

    private enum class TwoFingerMode { NONE, PAN }

    private class Slot(
        var role: Int = 0,
        var pointerId: Int = -1,
        var active: Boolean = false,
        var anchorX: Float = 0f,
        var anchorY: Float = 0f,
        var emitX: Float = 0f,
        var emitY: Float = 0f,
        var lastX: Float = 0f,
        var lastY: Float = 0f,
        var downTimeMs: Long = 0L,
        var maxPointerCount: Int = 1,
        var confirmedMove: Boolean = false,
        var confirmedScroll: Boolean = false,
        var confirmedDrag: Boolean = false,
        var tapDragCandidate: Boolean = false,
        var suppressAfterMulti: Boolean = false,
        var longPressFired: Boolean = false,
    )

    private val slots = arrayOf(Slot(), Slot())
    private val order = mutableListOf<Int>()  // 当前按下手指 pointerId，按落指先后排序
    var tuning: Tuning = tuning
    var singleFingerScrollScale: Float = 1.0f
    var twoFingerScrollScale: Float = 1.0f

    private var viewW: Float = 1000f
    private var viewH: Float = 600f
    private var videoW: Float = 0f
    private var videoH: Float = 0f
    private var pointerCount: Int = 0

    private var leftDown = false
    private var rightDown = false
    private var leftUpDeadline: Long? = null
    private var rightUpDeadline: Long? = null
    private var longPressDeadline: Long? = null

    // 轻点后紧接着按住拖动（Tap-and-Drag）：记录上次单指轻点抬起时间与位置
    private var lastSingleTapUpMs: Long = 0L
    private var lastSingleTapX: Float = 0f
    private var lastSingleTapY: Float = 0f

    // 双指手势状态
    private var twoFingerMode = TwoFingerMode.NONE
    private var twoFingerAnchorCx = 0f
    private var twoFingerAnchorCy = 0f
    private var emitCx = 0f
    private var emitCy = 0f
    private var lastTwoFingerDownTime = 0L

    // 滚动速度与惯性（fling）
    private var velX = 0f
    private var velY = 0f
    private var lastScrollMoveMs = 0L
    private var flingNextMs: Long? = null
    private var flingVx = 0f
    private var flingVy = 0f
    private var lastFlingTickMs: Long = 0L

    // 一次滚动手势的主轴锁定：起手阶段不漏横向分量，判定后整段手势只输出单一轴向，
    // 避免两指/单指上下滑时手指的轻微左右漂移让远端应用横向滚动。
    private val scrollAxisLocker = ScrollAxisLocker()

    private fun resetScrollAxisLock() {
        scrollAxisLocker.reset()
    }

    private fun filterScrollAxis(dx: Float, dy: Float): Pair<Float, Float> {
        return scrollAxisLocker.filter(dx, dy, metricW(), metricH())
    }

    private fun metricW(): Float = if (videoW > 1f) videoW else viewW
    private fun metricH(): Float = if (videoH > 1f) videoH else viewH

    /** 惯性滚动同样只沿主轴输出，防止松手后的残余横向速度让页面横移。 */
    private fun applyAxis(dx: Float, dy: Float): Pair<Float, Float> {
        var axis = scrollAxisLocker.axis
        if (axis == 0) {
            val ax = abs(dx) * metricW()
            val ay = abs(dy) * metricH()
            axis = if (ay >= ax) 1 else 2
        }
        return if (axis == 1) 0f to dy else dx to 0f
    }

    fun updateViewport(wPx: Float, hPx: Float) {
        if (wPx > 1f && hPx > 1f) {
            viewW = wPx
            viewH = hPx
        }
    }

    /** 远端画面像素尺寸（与归一化坐标对应），用于让横纵轴锁定阈值使用同一把尺子。 */
    fun updateVideoSize(wPx: Float, hPx: Float) {
        if (wPx > 1f && hPx > 1f) {
            videoW = wPx
            videoH = hPx
        }
    }

    private val activeSlots: List<Slot>
        get() = order.mapNotNull { pid -> slots.firstOrNull { it.active && it.pointerId == pid } }

    // ── 按键安全原语 ──────────────────────────────────────────────────────────────
    private fun press(out: MutableList<Cmd>, button: Int) {
        if (button == BTN_LEFT) {
            if (leftUpDeadline != null) {
                // 上一次轻点的延迟抬起还没到：先立即抬起旧按下，再发新按下，保证双击是两次独立点击
                out.add(Cmd.Button(BTN_LEFT, false))
                leftDown = false
                leftUpDeadline = null
            }
            if (!leftDown) {
                out.add(Cmd.Button(BTN_LEFT, true))
                leftDown = true
            }
        } else {
            if (rightUpDeadline != null) {
                out.add(Cmd.Button(BTN_RIGHT, false))
                rightDown = false
                rightUpDeadline = null
            }
            if (!rightDown) {
                out.add(Cmd.Button(BTN_RIGHT, true))
                rightDown = true
            }
        }
    }

    private fun release(out: MutableList<Cmd>, button: Int) {
        if (button == BTN_LEFT) {
            if (leftDown) {
                out.add(Cmd.Button(BTN_LEFT, false))
                leftDown = false
            }
            leftUpDeadline = null
        } else {
            if (rightDown) {
                out.add(Cmd.Button(BTN_RIGHT, false))
                rightDown = false
            }
            rightUpDeadline = null
        }
    }

    // ── 事件入口 ────────────────────────────────────────────────────────────────

    fun onPointerDown(pointerId: Int, x: Float, y: Float, nowMs: Long): List<Cmd> {
        val out = mutableListOf<Cmd>()
        if (pointerId in order) return out
        // 新手势立即打断正在进行的惯性滚动（触屏标准行为：惯性中触摸即停住）
        stopFling()

        if (order.size >= 2) {
            // 三指及以上：取消当前手势（同 Moonlight Game.java 三指处理）
            out.addAll(cancelAll())
            return out
        }

        order.add(pointerId)
        pointerCount = order.size

        val role = order.lastIndex
        val s = slots[role]
        resetSlot(s)
        s.role = role
        s.pointerId = pointerId
        s.active = true
        s.anchorX = x
        s.emitX = x
        s.lastX = x
        s.anchorY = y
        s.emitY = y
        s.lastY = y
        s.downTimeMs = nowMs

        if (pointerCount == 1) {
            longPressDeadline = nowMs + tuning.longPressMs
            if (lastSingleTapUpMs > 0L && nowMs - lastSingleTapUpMs <= tuning.doubleTapDragWindowMs) {
                val distPx = hypot((x - lastSingleTapX) * viewW, (y - lastSingleTapY) * viewH)
                if (distPx <= tuning.tapDragRadiusPx) {
                    s.tapDragCandidate = true
                }
            }
        } else {
            // 第二根手指加入：取消单指长按与未完成拖拽，进入双指手势（可能平移、缩放或双指轻点）
            longPressDeadline = null
            if (leftDown) release(out, BTN_LEFT)
            for (other in activeSlots) {
                other.maxPointerCount = 2
                other.confirmedMove = true
                other.confirmedDrag = false
            }
            val (cx, cy) = twoFingerCentroid()
            twoFingerAnchorCx = cx
            twoFingerAnchorCy = cy
            emitCx = cx
            emitCy = cy
            val span = twoFingerSpanPx()
            twoFingerMode = TwoFingerMode.NONE
            lastTwoFingerDownTime = nowMs
            velX = 0f
            velY = 0f
        }
        return out
    }

    fun onMove(positions: Map<Int, Pair<Float, Float>>, nowMs: Long): List<Cmd> {
        if (order.isEmpty()) return emptyList()
        val out = mutableListOf<Cmd>()

        for (s in activeSlots) {
            val pos = positions[s.pointerId] ?: continue
            s.lastX = pos.first
            s.lastY = pos.second
        }

        if (pointerCount >= 2) {
            longPressDeadline = null
            val (cx, cy) = twoFingerCentroid()
            val span = twoFingerSpanPx()

            if (twoFingerMode == TwoFingerMode.NONE) {
                val centerTravelPx = hypot((cx - twoFingerAnchorCx) * viewW, (cy - twoFingerAnchorCy) * viewH)
                if (centerTravelPx >= tuning.scrollStartThresholdPx) {
                    twoFingerMode = TwoFingerMode.PAN
                    emitCx = twoFingerAnchorCx
                    emitCy = twoFingerAnchorCy
                    velX = 0f
                    velY = 0f
                    resetScrollAxisLock()
                    lastScrollMoveMs = nowMs - 16L
                    // 滚动前先把指针落到当前双指中心，确保滚轮作用在手指下的目标窗口（如 Chrome），
                    // 而不是上次指针停留的旧窗口。
                    out.add(Cmd.Move(twoFingerAnchorCx, twoFingerAnchorCy))
                }
            }

            when (twoFingerMode) {
                TwoFingerMode.PAN -> {
                    val gain = tuning.scrollGain * twoFingerScrollScale
                    val rawDx = (cx - emitCx) * gain
                    val rawDy = (cy - emitCy) * gain
                    emitCx = cx
                    emitCy = cy
                    val (sdx, sdy) = filterScrollAxis(rawDx, rawDy)
                    trackVelocity(sdx, sdy, nowMs)
                    if (sdx != 0f || sdy != 0f) out.add(Cmd.Scroll(sdx, sdy))
                }
                TwoFingerMode.NONE -> Unit
            }
            return out
        }

        // 单指手势
        val s = activeSlots.firstOrNull() ?: return out
        if (s.suppressAfterMulti) {
            s.emitX = s.lastX
            s.emitY = s.lastY
            return out
        }

        val pos = positions[s.pointerId] ?: return out
        s.lastX = pos.first
        s.lastY = pos.second

        if (!s.longPressFired) {
            val axDx = abs((pos.first - s.anchorX) * viewW)
            val axDy = abs((pos.second - s.anchorY) * viewH)
            val movedOut = axDx > tuning.moveAxisThresholdPx ||
                axDy > tuning.moveAxisThresholdPx ||
                hypot(axDx, axDy) >= tuning.scrollStartThresholdPx
            if (!s.confirmedScroll && !s.confirmedDrag && movedOut) {
                val heldMs = nowMs - s.downTimeMs
                // 两种拖拽入口（都不影响「落指即滑 = 滚屏」与「静止长按 650ms = 右键」）：
                //   1. 轻点后 320ms 内再次按下并拖动（Tap-and-Drag，零停顿）；
                //   2. 按住原地停顿 >= 260ms 后开始拖动（Hold-then-Drag，直觉拖窗口/滑块）。
                if (s.tapDragCandidate || heldMs >= tuning.holdDragDelayMs) {
                    s.confirmedDrag = true
                    s.confirmedMove = true
                    longPressDeadline = null
                    lastSingleTapUpMs = 0L
                    out.add(Cmd.Move(s.anchorX, s.anchorY))
                    press(out, BTN_LEFT)
                } else {
                    s.confirmedScroll = true
                    s.confirmedMove = true
                    longPressDeadline = null
                    s.emitX = s.anchorX
                    s.emitY = s.anchorY
                    velX = 0f
                    velY = 0f
                    resetScrollAxisLock()
                    lastScrollMoveMs = nowMs - 16L
                    // 滚动前先把指针落到起滑点，避免滚轮误投给之前悬停的别的窗口。
                    out.add(Cmd.Move(s.anchorX, s.anchorY))
                }
            }

            if (s.confirmedDrag) {
                out.add(Cmd.Move(pos.first, pos.second))
            } else if (s.confirmedScroll) {
                val gain = tuning.scrollGain * singleFingerScrollScale
                val rawDx = (pos.first - s.emitX) * gain
                val rawDy = (pos.second - s.emitY) * gain
                s.emitX = pos.first
                s.emitY = pos.second
                val (sdx, sdy) = filterScrollAxis(rawDx, rawDy)
                trackVelocity(sdx, sdy, nowMs)
                if (sdx != 0f || sdy != 0f) out.add(Cmd.Scroll(sdx, sdy))
            }
        }
        return out
    }

    fun onPointerUp(pointerId: Int, x: Float, y: Float, nowMs: Long): List<Cmd> {
        val out = mutableListOf<Cmd>()
        val s = slots.firstOrNull { it.active && it.pointerId == pointerId } ?: return out
        order.remove(pointerId)
        pointerCount = order.size
        s.active = false

        if (pointerCount == 0) {
            longPressDeadline = null
            if (s.confirmedDrag) {
                out.add(Cmd.Move(x, y))
                release(out, BTN_LEFT)
                resetSlot(s)
                return out
            }
            if (leftDown) release(out, BTN_LEFT)

            if (s.maxPointerCount >= 2) {
                // 双指手势收尾：未滚动未缩放且短按时 = 右键点击；平移滚动后快抬手可带惯性
                if (twoFingerMode == TwoFingerMode.NONE &&
                    nowMs - lastTwoFingerDownTime <= tuning.tapTimeMs
                ) {
                    out.add(Cmd.Move(twoFingerAnchorCx, twoFingerAnchorCy))
                    press(out, BTN_RIGHT)
                    rightUpDeadline = nowMs + tuning.buttonHoldMs
                } else if (twoFingerMode == TwoFingerMode.PAN) {
                    startFlingIfFast(nowMs)
                }
                twoFingerMode = TwoFingerMode.NONE
            } else {
                if (s.confirmedScroll) {
                    startFlingIfFast(nowMs)
                } else if (!s.longPressFired && !s.confirmedMove &&
                    nowMs - s.downTimeMs <= tuning.tapTimeMs && withinTapBounds(s, x, y)
                ) {
                    out.add(Cmd.Move(s.anchorX, s.anchorY))
                    press(out, BTN_LEFT)
                    leftUpDeadline = nowMs + tuning.buttonHoldMs
                    lastSingleTapUpMs = nowMs
                    lastSingleTapX = s.anchorX
                    lastSingleTapY = s.anchorY
                }
            }
            resetSlot(s)
        } else {
            // 还剩一根手指：取消长按，剩余手指标记已参与多指并抑制后续滚屏，防跳变与误点
            longPressDeadline = null
            for (other in activeSlots) {
                other.maxPointerCount = maxOf(other.maxPointerCount, 2)
                other.confirmedMove = true
                other.suppressAfterMulti = true
                other.emitX = other.lastX
                other.emitY = other.lastY
            }
        }
        return out
    }

    fun onCancel(): List<Cmd> = cancelAll()

    private fun cancelAll(): List<Cmd> {
        val out = mutableListOf<Cmd>()
        longPressDeadline = null
        stopFling()
        release(out, BTN_LEFT)
        release(out, BTN_RIGHT)
        for (s in slots) resetSlot(s)
        order.clear()
        pointerCount = 0
        twoFingerMode = TwoFingerMode.NONE
        return out
    }

    private fun resetSlot(s: Slot) {
        s.active = false
        s.pointerId = -1
        s.confirmedMove = false
        s.confirmedScroll = false
        s.confirmedDrag = false
        s.tapDragCandidate = false
        s.suppressAfterMulti = false
        s.longPressFired = false
        s.maxPointerCount = 1
    }

    // ── 一次性定时器驱动（无轮询）─────────────────────────────────────────────────

    fun nextDeadlineMs(): Long? {
        val candidates = listOfNotNull(longPressDeadline, leftUpDeadline, rightUpDeadline, flingNextMs)
        return candidates.minOrNull()
    }

    fun onTimer(nowMs: Long): List<Cmd> {
        val out = mutableListOf<Cmd>()

        val lpDeadline = longPressDeadline
        if (lpDeadline != null && nowMs >= lpDeadline) {
            longPressDeadline = null
            val primary = slots.firstOrNull { it.active && it.role == 0 }
            if (primary != null && pointerCount == 1 && !primary.confirmedMove &&
                !primary.confirmedScroll && !primary.confirmedDrag && !primary.longPressFired
            ) {
                primary.longPressFired = true
                out.add(Cmd.Move(primary.anchorX, primary.anchorY))
                press(out, BTN_RIGHT)
                rightUpDeadline = nowMs + tuning.buttonHoldMs
            }
        }

        val luDeadline = leftUpDeadline
        if (luDeadline != null && nowMs >= luDeadline) {
            release(out, BTN_LEFT)
        }
        val ruDeadline = rightUpDeadline
        if (ruDeadline != null && nowMs >= ruDeadline) {
            release(out, BTN_RIGHT)
        }

        val fNext = flingNextMs
        if (fNext != null && nowMs >= fNext) {
            val dt = (nowMs - lastFlingTickMs).coerceIn(1L, 40L).toFloat()
            lastFlingTickMs = nowMs
            val rawDx = flingVx * dt
            val rawDy = flingVy * dt
            val decay = tuning.flingDecayPerFrame.toDouble().pow((dt / tuning.flingFrameMs).toDouble()).toFloat()
            flingVx *= decay
            flingVy *= decay
            if (hypot(flingVx, flingVy) < tuning.flingMinSpeed) {
                stopFling()
            } else {
                flingNextMs = nowMs + tuning.flingFrameMs
            }
            if (abs(rawDx) > 1e-7f || abs(rawDy) > 1e-7f) {
                val (fdx, fdy) = applyAxis(rawDx, rawDy)
                if (abs(fdx) > 1e-7f || abs(fdy) > 1e-7f) out.add(Cmd.Scroll(fdx, fdy))
            }
        }
        return out
    }

    // ── 内部工具 ────────────────────────────────────────────────────────────────

    private fun trackVelocity(sdx: Float, sdy: Float, nowMs: Long) {
        val rawDt = nowMs - lastScrollMoveMs
        lastScrollMoveMs = nowMs
        // 手指中途停顿再移动不积累旧速度；停顿超 100ms 视为重新开始
        if (rawDt > 100L) {
            velX = 0f
            velY = 0f
            return
        }
        val dt = rawDt.coerceIn(1L, 50L).toFloat()
        val instX = (sdx / dt).coerceIn(-tuning.maxFlingSpeed, tuning.maxFlingSpeed)
        val instY = (sdy / dt).coerceIn(-tuning.maxFlingSpeed, tuning.maxFlingSpeed)
        velX = velX * 0.55f + instX * 0.45f
        velY = velY * 0.55f + instY * 0.45f
    }

    private fun startFlingIfFast(nowMs: Long) {
        if (nowMs - lastScrollMoveMs > 100L) return
        val speed = hypot(velX, velY)
        if (speed < tuning.flingMinSpeed) return
        flingVx = velX * 0.85f
        flingVy = velY * 0.85f
        lastFlingTickMs = nowMs
        flingNextMs = nowMs + tuning.flingFrameMs
        velX = 0f
        velY = 0f
    }

    private fun stopFling() {
        flingNextMs = null
        flingVx = 0f
        flingVy = 0f
        velX = 0f
        velY = 0f
    }

    private fun withinTapBounds(s: Slot, x: Float, y: Float): Boolean {
        val dxPx = abs((x - s.anchorX) * viewW)
        val dyPx = abs((y - s.anchorY) * viewH)
        return dxPx <= tuning.moveAxisThresholdPx && dyPx <= tuning.moveAxisThresholdPx
    }

    private fun twoFingerCentroid(): Pair<Float, Float> {
        val act = activeSlots
        if (act.isEmpty()) return 0f to 0f
        var sx = 0f
        var sy = 0f
        for (s in act) {
            sx += s.lastX
            sy += s.lastY
        }
        return (sx / act.size) to (sy / act.size)
    }

    private fun twoFingerSpanPx(): Float {
        val act = activeSlots
        if (act.size < 2) return 0f
        return hypot((act[1].lastX - act[0].lastX) * viewW, (act[1].lastY - act[0].lastY) * viewH)
    }

    companion object {
        const val BTN_LEFT = 0   // 与 InputCodec.BUTTON_LEFT 一致
        const val BTN_RIGHT = 1  // 与 InputCodec.BUTTON_RIGHT 一致
    }
}
