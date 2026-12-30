package com.tethrlink.input

import kotlin.math.hypot

/**
 * 原生触控通路上的「轻点再按住拖（Tap-and-Drag）→ 鼠标左键拖拽」状态机（纯 Kotlin，便于 JVM 单测）。
 *
 * ## 为什么需要它（Linux Wayland / XWayland 实机验证结论）
 * - 原生 `ei_touch` 单指在网页惯性滚屏、未最大化 GTK4/Qt6/Chrome Wayland 窗口上体验最好，
 *   但 **XWayland 应用**（Steam / ToDesk / Electron X11 / Wine / Qt XCB 等的 `_NET_WM_MOVERESIZE`）
 *   以及 **最大化 Chrome Wayland 标题栏** 会拒绝 `wl_touch` 窗口拖动，只认 `wl_pointer` 左键按住拖动；
 * - 参照 iPadOS / macOS 触控板 / Moonlight 混合交互：
 *   - 单指轻点、单指滚动、普通双击（第二次不拖直接抬起）**零额外延迟**，原样走原生 `ei_touch`；
 *   - **轻点一下（≤280ms）后 340ms 内在原位附近（≤42dp）再次按下并拖动超过 9dp**，
 *     立刻取消原生触点并无缝升级为真实鼠标左键拖拽（`Move(anchor) + LeftDown -> Move... -> LeftUp`），
 *     同时在候选与拖拽期间抑制长按右键计时器，100% 通吃所有 Linux 窗口换位、Dock 图标排序与拖放。
 */
class TapDragEscalator(
    val maxTapDurationMs: Long = DEFAULT_MAX_TAP_DURATION_MS,
    val doubleTapWindowMs: Long = DEFAULT_DOUBLE_TAP_WINDOW_MS,
    var tapMoveSlopPx: Float = 24f,
    var doubleTapRadiusPx: Float = 84f,
    var dragStartSlopPx: Float = 18f,
) {
    enum class State { IDLE, TRACKING_FIRST_TAP, CANDIDATE, DRAGGING }

    enum class DownResult { NORMAL, CANDIDATE }

    sealed interface MoveResult {
        data object Passthrough : MoveResult
        data class StartMouseDrag(
            val anchorX: Float,
            val anchorY: Float,
            val curX: Float,
            val curY: Float,
        ) : MoveResult
        data class ContinueMouseDrag(val curX: Float, val curY: Float) : MoveResult
    }

    enum class UpResult { PASSTHROUGH, END_MOUSE_DRAG }

    var state: State = State.IDLE
        private set

    val isDragging: Boolean get() = state == State.DRAGGING
    val isCandidateOrDragging: Boolean get() = state == State.CANDIDATE || state == State.DRAGGING

    private var firstDownMs = 0L
    private var firstDownPx = 0f
    private var firstDownPy = 0f
    private var firstMoved = false

    private var lastTapUpMs = 0L
    private var lastTapPx = 0f
    private var lastTapPy = 0f

    private var anchorPx = 0f
    private var anchorPy = 0f
    private var anchorNormX = 0f
    private var anchorNormY = 0f

    fun updateDensity(density: Float) {
        val d = density.coerceAtLeast(1f)
        tapMoveSlopPx = DEFAULT_TAP_SLOP_DP * d
        doubleTapRadiusPx = DEFAULT_DOUBLE_TAP_RADIUS_DP * d
        dragStartSlopPx = DEFAULT_DRAG_START_SLOP_DP * d
    }

    fun onPrimaryDown(px: Float, py: Float, nx: Float, ny: Float, nowMs: Long): DownResult {
        val inDoubleTapWindow = lastTapUpMs > 0L &&
            (nowMs - lastTapUpMs) in 0L..doubleTapWindowMs &&
            hypot(px - lastTapPx, py - lastTapPy) <= doubleTapRadiusPx
        if (inDoubleTapWindow) {
            lastTapUpMs = 0L
            anchorPx = px
            anchorPy = py
            anchorNormX = nx
            anchorNormY = ny
            state = State.CANDIDATE
            return DownResult.CANDIDATE
        }
        lastTapUpMs = 0L
        firstDownMs = nowMs
        firstDownPx = px
        firstDownPy = py
        firstMoved = false
        state = State.TRACKING_FIRST_TAP
        return DownResult.NORMAL
    }

    fun onPrimaryMove(px: Float, py: Float, nx: Float, ny: Float): MoveResult {
        return when (state) {
            State.IDLE -> MoveResult.Passthrough
            State.TRACKING_FIRST_TAP -> {
                if (hypot(px - firstDownPx, py - firstDownPy) > tapMoveSlopPx) {
                    firstMoved = true
                    state = State.IDLE
                }
                MoveResult.Passthrough
            }
            State.CANDIDATE -> {
                if (hypot(px - anchorPx, py - anchorPy) >= dragStartSlopPx) {
                    state = State.DRAGGING
                    MoveResult.StartMouseDrag(anchorNormX, anchorNormY, nx, ny)
                } else {
                    MoveResult.Passthrough
                }
            }
            State.DRAGGING -> MoveResult.ContinueMouseDrag(nx, ny)
        }
    }

    fun onPrimaryUp(nowMs: Long): UpResult {
        return when (state) {
            State.TRACKING_FIRST_TAP -> {
                val dur = nowMs - firstDownMs
                if (!firstMoved && dur in 0L..maxTapDurationMs) {
                    lastTapUpMs = nowMs
                    lastTapPx = firstDownPx
                    lastTapPy = firstDownPy
                } else {
                    lastTapUpMs = 0L
                }
                state = State.IDLE
                UpResult.PASSTHROUGH
            }
            State.CANDIDATE -> {
                // 第二次按下未拖动即抬起 = 普通双击，保持原生触控双击语义
                lastTapUpMs = 0L
                state = State.IDLE
                UpResult.PASSTHROUGH
            }
            State.DRAGGING -> {
                lastTapUpMs = 0L
                state = State.IDLE
                UpResult.END_MOUSE_DRAG
            }
            State.IDLE -> UpResult.PASSTHROUGH
        }
    }

    /** 多指落下：中断首点追踪或候选；若正处于鼠标左键拖拽则返回 true 通知调用方松开左键。 */
    fun onSecondFinger(): Boolean = abortAndNeedRelease()

    /** 系统取消 / 缩放接管 / 断连：清理状态；若正处于鼠标左键拖拽则返回 true。 */
    fun reset(): Boolean = abortAndNeedRelease()

    private fun abortAndNeedRelease(): Boolean {
        val wasDragging = (state == State.DRAGGING)
        state = State.IDLE
        lastTapUpMs = 0L
        firstMoved = false
        return wasDragging
    }

    companion object {
        const val DEFAULT_MAX_TAP_DURATION_MS: Long = 280L
        const val DEFAULT_DOUBLE_TAP_WINDOW_MS: Long = 340L
        const val DEFAULT_TAP_SLOP_DP: Float = 12f
        const val DEFAULT_DOUBLE_TAP_RADIUS_DP: Float = 42f
        const val DEFAULT_DRAG_START_SLOP_DP: Float = 9f
    }
}
