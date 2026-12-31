package com.tethrlink.input

import kotlin.math.abs
import kotlin.math.pow

/**
 * The pointer intent a gesture produces, in the order the caller should send
 * it. Coordinates are normalised `[0,1]` video-space values (see
 * [VideoGeometry]) — this class does no pixel geometry.
 */
sealed class PointerAction {
    data class Move(val x: Float, val y: Float) : PointerAction()
    data class Button(val button: Int, val pressed: Boolean) : PointerAction()
    data class Scroll(val dx: Float, val dy: Float) : PointerAction()
    data class Wheel(val dx: Float, val dy: Float) : PointerAction()
}

/**
 * Turns raw touch events into pointer intent for an absolute-pointer model
 * (§1, §6 of the touch input design): a finger down positions the pointer,
 * moving past slop drags (left button held), a still hold right-clicks, a tap
 * clicks, and a second finger switches to two-finger scrolling with momentum.
 *
 * Pure Kotlin, no Android imports, so it runs on the plain JVM. `longPressMs`
 * and `touchSlopPx` are supplied by the caller instead of being read from
 * `ViewConfiguration` here, precisely so this stays testable without a
 * device or Robolectric; the caller (a later task) is the one that owns an
 * Android `Context` and can read the platform values.
 *
 * ### Reconciling `touchSlopPx` with normalised coordinates
 *
 * [onDown] and [onMove] receive coordinates already normalised to `[0,1]` in
 * video space. `touchSlopPx` is named for its platform source —
 * `ViewConfiguration.getScaledTouchSlop()` — which *is* a pixel count on that
 * API. Comparing a raw pixel count against a normalised delta directly would
 * make the threshold meaningless: the same pixel slop is a huge fraction of
 * a phone's video rectangle and a tiny fraction of a 4K panel's.
 *
 * This class does not have the view's pixel dimensions available to it (and,
 * being pure Kotlin with no Android imports, has no way to obtain them), so
 * it cannot perform that conversion itself. The resolution is therefore the
 * second option the task calls out: **the caller converts before
 * construction** — e.g. `pixelSlop / viewWidthPx` — and passes an
 * already-normalised threshold in. This class stores the value unchanged
 * and compares it directly against normalised deltas; the "Px" in the
 * parameter name documents where the raw value originates, not the units it
 * is used in here.
 *
 * ### Two-finger scrolling (RustDesk-inspired)
 *
 *  - **No phantom click on first finger**: the left button goes down only
 *    once the single finger actually moves past slop. Previously a press went
 *    out on DOWN and was released when the second finger landed — every
 *    two-finger scroll started with a click/drag at the first finger's spot.
 *  - **Centroid, not pointer 0**: the caller feeds the mean of all pointers
 *    (see `centroidNormalised` in MainActivityV2). Tracking pointer 0 ignored
 *    the second finger's motion and jumped when pointer 0 was the one lifted.
 *  - **Axis lock + noise floor** (like RustDesk's trackpad filter): the
 *    dominant axis wins when clearly stronger; tiny jitter is dropped, so a
 *    mostly-vertical swipe does not jitter horizontally and vice versa.
 *  - **Momentum (fling)** after lift: decayed velocity keeps sending scroll
 *    deltas for a moment, so a quick flick glides instead of stopping dead.
 *    A pause before lifting the fingers means "stop here" — no fling.
 */
class GestureInterpreter(
    private val longPressMs: Long,
    private val touchSlopPx: Float,
    private val flingDecayPerFrame: Float = 0.94f,
    private val flingFrameMs: Float = 16f,
    private val flingMinSpeed: Float = 0.0004f,
    private val scrollNoiseFloor: Float = 0.0004f,
    private val axisLockRatio: Float = 1.6f,
    private val maxFlingSpeed: Float = 0.008f,
    /**
     * 触控板模式（界面「触摸模式=触控板」）：单指**相对**移动，不再指哪点哪。
     */
    touchpad: Boolean = false,
    /** 相对模式下基础灵敏度（归一化手指位移 → 指针位移）。 */
    private val touchpadSensitivity: Float = 2.0f,
    /** 是否在触控板模式下启用 Windows/macOS 风格指针加速度曲线。 */
    private val touchpadAccel: Boolean = true,
) {

    /** 运行中可切换（设置页改触摸模式时立即生效，不用重连）。 */
    @Volatile
    var touchpad: Boolean = touchpad
        private set

    /**
     * 切换触摸模式（运行中生效）。真实触控板不会因为手指落下去就把光标
     * 吸到手指位置 —— 指针停在原地，只有移动手指它才动。所以这里只切
     * 开关，不动 ptrX/ptrY。
     */
    fun setTouchpad(on: Boolean) {
        touchpad = on
    }

    /**
     * 物理鼠标移动或悬停时同步相对指针锚点，切回触控板模式时不会跳回旧位置。
     */
    fun syncPointer(nx: Float, ny: Float) {
        ptrX = nx.coerceIn(0f, 1f)
        ptrY = ny.coerceIn(0f, 1f)
    }

    /** 相对模式下当前指针位置（归一化），初始放屏幕中央。 */
    private var ptrX = 0.5f
    private var ptrY = 0.5f

    private var lastMoveAtMs = 0L
    private var lastTapUpTimeMs = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f
    private var tapDragArmed = false
    private var scrollStartX = 0f
    private var scrollStartY = 0f
    private var scrollAxisLock = 0
    private var scrollAxisAccX = 0f
    private var scrollAxisAccY = 0f
    private var scrollMoved = false

    /** True while the left button is almost actually pressed on the remote. */
    private var leftPressed = false

    /** True from down on a single finger until it taps/drags/long-presses. */
    private var tapPending = false

    /** True from `onDown` until either slop is exceeded or the deadline fires. */
    private var longPressPending = false

    /** True once the long press converted the gesture into a right click. */
    private var longPressFired = false

    /** True once a second pointer has turned this gesture into a scroll. Sticky
     *  for the rest of the gesture, so it can't flicker back into a drag if
     *  the pointer count momentarily drops. */
    private var isScrolling = false

    /**
     * Set when a finger lifts during a scroll: stop emitting scroll deltas so
     * the remaining single finger cannot cause a centroid jump, but keep the
     * measured velocity so the final ACTION_UP can launch a fling.
     */
    private var scrollFrozen = false

    // Anchor for the slop check: fixed at the down position for the whole
    // gesture, never updated by intermediate moves.
    private var anchorX = 0f
    private var anchorY = 0f

    // Last reported centroid position, used as the baseline for the next
    // scroll delta.
    private var lastX = 0f
    private var lastY = 0f
    private var lastPointerCount = 0

    private var downTimeMs = 0L

    // ── Fling (momentum) state ────────────────────────────────────────────────
    private var flingActive = false
    private var flingVx = 0f
    private var flingVy = 0f
    private var flingLastMs = 0L

    // Smoothed scroll velocity while the fingers are down (normalised/ms).
    private var velX = 0f
    private var velY = 0f
    private var lastScrollAtMs = 0L

    /** True while momentum scroll deltas are still being produced. */
    val isFlinging: Boolean get() = flingActive

    fun onDown(x: Float, y: Float, nowMs: Long): List<PointerAction> {
        // A new touch stops any momentum from the previous flick.
        stopFling()
        anchorX = x
        anchorY = y
        lastX = x
        lastY = y
        lastPointerCount = 1
        downTimeMs = nowMs
        lastMoveAtMs = nowMs
        tapPending = true
        longPressPending = true
        longPressFired = false
        leftPressed = false
        isScrolling = false
        scrollFrozen = false
        scrollMoved = false
        tapDragArmed = touchpad &&
            (nowMs - lastTapUpTimeMs in 1L..280L) &&
            hypot2(x - lastTapX, y - lastTapY) <= (touchSlopPx * 4f) * (touchSlopPx * 4f)
        if (tapDragArmed) {
            lastTapUpTimeMs = 0L
        }
        velX = 0f
        velY = 0f
        lastScrollAtMs = nowMs

        // Position the pointer only; the left button is deferred to slop/UP so
        // two-finger scrolling never starts with a stray click.
        if (touchpad) {
            // 相对模式：落点不决定指针位置，沿用上次的 ptrX/ptrY（初始居中）。
            return listOf(PointerAction.Move(ptrX, ptrY))
        }
        return listOf(PointerAction.Move(x, y))
    }

    fun onMove(x: Float, y: Float, nowMs: Long, pointerCount: Int): List<PointerAction> {
        if (isScrolling) {
            if (scrollFrozen) {
                if (pointerCount >= 2) {
                    // A finger came back down after one lifted: re-anchor the
                    // centroid and resume scrolling without a jump.
                    scrollFrozen = false
                    lastPointerCount = pointerCount
                    lastX = x
                    lastY = y
                    lastScrollAtMs = nowMs
                }
                return emptyList()
            }
            if (pointerCount < 2) {
                // One finger left the screen: stop scrolling but do not launch
                // momentum yet — ACTION_UP (the last finger) does that, so a
                // quick two-finger flick still flings while a held lone finger
                // cannot drag the centroid around.
                scrollFrozen = true
                return emptyList()
            }
            if (pointerCount != lastPointerCount) {
                // Pointer set changed mid-scroll: re-anchor so the new
                // centroid does not produce a jump, and drop the stale velocity.
                lastPointerCount = pointerCount
                lastX = x
                lastY = y
                lastScrollAtMs = nowMs
                velX = 0f
                velY = 0f
                return emptyList()
            }
            val rawDx = x - lastX
            val rawDy = y - lastY
            lastX = x
            lastY = y
            if (hypot2(x - scrollStartX, y - scrollStartY) > (touchSlopPx * 2f) * (touchSlopPx * 2f)) {
                scrollMoved = true
            }
            val (dx, dy) = filterScroll(rawDx, rawDy)
            if (dx == 0f && dy == 0f) return emptyList()
            scrollMoved = true
            trackVelocity(dx, dy, nowMs)
            return listOf(PointerAction.Scroll(dx, dy))
        }

        if (pointerCount >= 2) {
            // Entering scroll: release a drag already in progress, never
            // synthesize a click. Baseline is re-anchored to the centroid so
            // the first delta is zero.
            val actions = mutableListOf<PointerAction>()
            if (leftPressed) {
                actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
                leftPressed = false
            }
            tapPending = false
            longPressPending = false
            tapDragArmed = false
            isScrolling = true
            scrollFrozen = false
            scrollMoved = false
            scrollStartX = x
            scrollStartY = y
            scrollAxisLock = 0
            scrollAxisAccX = 0f
            scrollAxisAccY = 0f
            lastPointerCount = pointerCount
            lastX = x
            lastY = y
            lastScrollAtMs = nowMs
            velX = 0f
            velY = 0f
            return actions
        }

        // Single-pointer motion: absolute pointer tracks the finger directly.
        val actions = mutableListOf<PointerAction>()
        if (touchpad) {
            val rawDx = x - lastX
            val rawDy = y - lastY
            val dtMs = (nowMs - lastMoveAtMs).coerceIn(1L, 50L).toFloat()
            lastMoveAtMs = nowMs
            val gain = if (touchpadAccel) touchpadAccelGain(rawDx, rawDy, dtMs) else touchpadSensitivity
            ptrX = (ptrX + rawDx * gain).coerceIn(0f, 1f)
            ptrY = (ptrY + rawDy * gain).coerceIn(0f, 1f)
            lastX = x
            lastY = y
            val sdx = x - anchorX
            val sdy = y - anchorY
            // 轻点/长按的位移判据用**相对手势起点的绝对位移**（和直接模式
            // 同一套 slop），否则灵敏度低时微调几乎永远过不了 slop。
            if (sdx * sdx + sdy * sdy > touchSlopPx * touchSlopPx) {
                longPressPending = false
                tapPending = false
                if (tapDragArmed && !leftPressed && !longPressFired) {
                    // 触控板 Tap-and-Drag：轻点一次后紧接着按下滑动 → 按住左键拖拽。
                    tapDragArmed = false
                    leftPressed = true
                    actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, true))
                }
            }
            actions.add(PointerAction.Move(ptrX, ptrY))
            return actions
        }
        val dx = x - anchorX
        val dy = y - anchorY
        if (dx * dx + dy * dy > touchSlopPx * touchSlopPx) {
            longPressPending = false
            if (tapPending && !leftPressed && !longPressFired) {
                tapPending = false
                leftPressed = true
                actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, true))
            }
        }
        lastX = x
        lastY = y
        actions.add(PointerAction.Move(x, y))
        return actions
    }

    fun onUp(nowMs: Long): List<PointerAction> {
        val actions = mutableListOf<PointerAction>()
        if (isScrolling) {
            val twoFingerTap = !scrollMoved && (nowMs - downTimeMs <= 260L)
            finishScroll(nowMs)
            if (twoFingerTap) {
                actions.add(PointerAction.Button(InputCodec.BUTTON_RIGHT, true))
                actions.add(PointerAction.Button(InputCodec.BUTTON_RIGHT, false))
            }
        } else if (leftPressed) {
            actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
        } else if (tapPending && !longPressFired) {
            // A tap that never moved past slop: clean click at the pointer
            // (already positioned by the down/move Move frames).
            actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, true))
            actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
            if (touchpad) {
                lastTapUpTimeMs = nowMs
                lastTapX = anchorX
                lastTapY = anchorY
            }
        }
        resetState(keepFling = true)
        return actions
    }

    fun onCancel(): List<PointerAction> {
        val actions = mutableListOf<PointerAction>()
        if (leftPressed) {
            actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
        }
        stopFling()
        resetState(keepFling = false)
        return actions
    }

    fun checkLongPress(nowMs: Long): List<PointerAction> {
        if (!longPressPending || longPressFired || isScrolling) return emptyList()
        if (nowMs - downTimeMs < longPressMs) return emptyList()

        // Consume the deadline first: whatever happens below, a second call
        // must not fire again.
        longPressPending = false
        longPressFired = true
        tapPending = false

        val actions = mutableListOf<PointerAction>()
        if (leftPressed) {
            actions.add(PointerAction.Button(InputCodec.BUTTON_LEFT, false))
            leftPressed = false
        }
        actions.add(PointerAction.Button(InputCodec.BUTTON_RIGHT, true))
        actions.add(PointerAction.Button(InputCodec.BUTTON_RIGHT, false))
        return actions
    }

    /**
     * Advances the momentum animation. Driven by the caller from a ~16 ms
     * timer while [isFlinging] is true (see `flingRunnable` in
     * MainActivityV2); returns the scroll delta for this tick, or empty once
     * the fling has decayed to rest.
     */
    fun flingTick(nowMs: Long): List<PointerAction> {
        if (!flingActive) return emptyList()
        val dt = (nowMs - flingLastMs).coerceIn(1L, 40L).toFloat()
        flingLastMs = nowMs
        val rawDx = flingVx * dt
        val rawDy = flingVy * dt
        val decay = flingDecayPerFrame.toDouble().pow((dt / flingFrameMs).toDouble()).toFloat()
        flingVx *= decay
        flingVy *= decay
        val (dx, dy) = filterScroll(rawDx, rawDy)
        if (abs(flingVx) < flingMinSpeed && abs(flingVy) < flingMinSpeed) {
            flingActive = false
        }
        if (dx == 0f && dy == 0f) return emptyList()
        return listOf(PointerAction.Scroll(dx, dy))
    }

    /** Cancels any momentum in progress (new touch, suspend, session end). */
    fun stopFling() {
        flingActive = false
        flingVx = 0f
        flingVy = 0f
    }

    private fun trackVelocity(dx: Float, dy: Float, nowMs: Long) {
        val dt = (nowMs - lastScrollAtMs).coerceIn(1L, 50L).toFloat()
        lastScrollAtMs = nowMs
        val instX = (dx / dt).coerceIn(-maxFlingSpeed, maxFlingSpeed)
        val instY = (dy / dt).coerceIn(-maxFlingSpeed, maxFlingSpeed)
        velX = velX * 0.55f + instX * 0.45f
        velY = velY * 0.55f + instY * 0.45f
    }

    private fun finishScroll(nowMs: Long) {
        isScrolling = false
        scrollFrozen = false
        // A pause before lifting the fingers means the user stopped moving:
        // no momentum, otherwise the view would creep after they stopped.
        if (nowMs - lastScrollAtMs <= 80L &&
            (abs(velX) >= flingMinSpeed || abs(velY) >= flingMinSpeed)
        ) {
            flingVx = velX
            flingVy = velY
            flingLastMs = nowMs
            flingActive = true
        }
    }

    /**
     * RustDesk-style scroll filtering: drop sub-pixel jitter, and when one
     * axis clearly dominates (>= 60% larger) lock to it so a vertical drag
     * does not leak a stray horizontal scroll (and vice versa).
     */
    private fun filterScroll(dx: Float, dy: Float): Pair<Float, Float> {
        val adx = abs(dx)
        val ady = abs(dy)
        if (adx < scrollNoiseFloor && ady < scrollNoiseFloor) return 0f to 0f
        // 一次滚动手势只判定一次主轴：竖直滑动中手指难免有轻微横向漂移，
        // 若逐事件判断，某个小事件可能被误判成横向，累积起来就是"上下滑变左右移"。
        scrollAxisAccX += dx
        scrollAxisAccY += dy
        if (scrollAxisLock == 0) {
            val ax = abs(scrollAxisAccX)
            val ay = abs(scrollAxisAccY)
            if (maxOf(ax, ay) >= 0.005f) {
                if (ay >= ax * axisLockRatio) scrollAxisLock = 1
                else if (ax >= ay * axisLockRatio) scrollAxisLock = 2
            }
        }
        return when (scrollAxisLock) {
            1 -> 0f to dy
            2 -> dx to 0f
            else -> when {
                ady >= adx * axisLockRatio -> 0f to dy
                adx >= ady * axisLockRatio -> dx to 0f
                else -> dx to dy
            }
        }
    }

    private fun touchpadAccelGain(dx: Float, dy: Float, dtMs: Float): Float {
        val dist = kotlin.math.sqrt(dx * dx + dy * dy)
        val speed = dist / dtMs // normalised screen units per ms
        // Low-speed micro-aiming (~0.65x), normal swipe (~1.0x), fast flick (~1.65x).
        val factor = when {
            speed <= 0.0003f -> 0.65f
            speed <= 0.0015f -> {
                val t = (speed - 0.0003f) / (0.0015f - 0.0003f)
                0.65f + t * (1.10f - 0.65f)
            }
            else -> {
                val t = ((speed - 0.0015f) / 0.0035f).coerceIn(0f, 1f)
                1.10f + t * (1.65f - 1.10f)
            }
        }
        return touchpadSensitivity * factor
    }

    private fun hypot2(dx: Float, dy: Float): Float = dx * dx + dy * dy

    private fun resetState(keepFling: Boolean) {
        leftPressed = false
        tapPending = false
        longPressPending = false
        longPressFired = false
        isScrolling = false
        scrollFrozen = false
        scrollMoved = false
        tapDragArmed = false
        velX = 0f
        velY = 0f
        scrollAxisLock = 0
        scrollAxisAccX = 0f
        scrollAxisAccY = 0f
        if (!keepFling) stopFling()
    }
}
