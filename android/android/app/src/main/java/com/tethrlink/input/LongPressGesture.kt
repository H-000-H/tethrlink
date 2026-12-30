package com.tethrlink.input

/**
 * 原生触控模式下的「长按 = 鼠标右键」状态机（纯 Kotlin，便于 JVM 单测）。
 *
 * 参数参照成熟项目调优：
 *  - **触发时长 650ms**：参照 Moonlight Android `AbsoluteTouchContext.LONG_PRESS_TIME_THRESHOLD = 650`。
 *    AOSP `ViewConfiguration.getLongPressTimeout()` 默认只有 400ms，那是给手机 App 内
 *    拖拽排序/长按菜单用的；映射到桌面右键菜单时 400ms 很容易在慢一点的点按或起笔
 *    瞬间误弹右键菜单，Moonlight 专门为触控→桌面右键调到 650ms。
 *  - **取消位移容差（slop）**：调用方按屏幕密度传入（默认约 16dp）。
 *    参照 Moonlight `LONG_PRESS_DISTANCE_THRESHOLD = 30px`（在其 1080p 串流上约 1.5% 屏宽）
 *    折算高密度平板逻辑像素约合 14~18dp；同时是 AOSP touch slop（8dp）的 2 倍，
 *    能容忍指腹微抖不误取消，又在真正拖动/滚动时立刻把控制权交还原生触控。
 *  - **右键按住模型**：到点发 `BUTTON_RIGHT` 按下、松手发 `BUTTON_RIGHT` 抬起
 *    （与 Moonlight 一致），兼顾上下文菜单在抬起时弹出与按住右键拖动。
 *
 * 设计原则：普通点按与拖动保持原生触控零延迟（落指即发 TOUCH_DOWN），
 * 只有判定为长按右键时才由外层取消原生触点、改发鼠标右键，不会在松手时补发左键点击。
 */
class LongPressDetector(
    val timeoutMs: Long = DEFAULT_TIMEOUT_MS,
    var slopPx: Float = 16f,
) {
    enum class State { IDLE, PENDING, FIRED }

    sealed interface Action {
        /** 取消等待中的长按计时器（原生触控手势照常继续）。 */
        data object CancelPendingTimer : Action

        /** 长按成立：取消原生触点、震动反馈并在原位按下右键。 */
        data object FireRightClick : Action

        /** 之前已触发右键按下，现在需要松开右键。 */
        data object ReleaseRightButton : Action
    }

    var state: State = State.IDLE
        private set

    private var downTimeMs = 0L

    val isPending: Boolean get() = state == State.PENDING
    val isFired: Boolean get() = state == State.FIRED

    fun onDown(nowMs: Long): List<Action> {
        state = State.PENDING
        downTimeMs = nowMs
        return listOf(Action.CancelPendingTimer)
    }

    /** @param distanceFromAnchorPx 当前手指位置距落指起点的物理像素距离 */
    fun onMove(distanceFromAnchorPx: Float): List<Action> {
        if (state != State.PENDING) return emptyList()
        if (distanceFromAnchorPx > slopPx) {
            state = State.IDLE
            return listOf(Action.CancelPendingTimer)
        }
        return emptyList()
    }

    /** 由 Handler 一次性延迟任务调用（非轮询），到点且仍按住则只触发一次。 */
    fun checkTimeout(nowMs: Long): List<Action> {
        if (state != State.PENDING) return emptyList()
        if (nowMs - downTimeMs < timeoutMs) return emptyList()
        state = State.FIRED
        return listOf(Action.FireRightClick)
    }

    /** 第二根手指落下：取消待触发的长按；若已按住右键则安全松开右键。 */
    fun onSecondFinger(): List<Action> = finish()

    fun onUp(): List<Action> = finish()

    fun onCancel(): List<Action> = finish()

    /** 外部兜底取消（如进入本地双指缩放、会话结束）：清计时并释放右键。 */
    fun reset(): List<Action> {
        val out = if (state == State.FIRED) {
            listOf(Action.ReleaseRightButton)
        } else if (state == State.PENDING) {
            listOf(Action.CancelPendingTimer)
        } else {
            emptyList()
        }
        state = State.IDLE
        return out
    }

    /** 外部取消原生触点后调用：把状态标记为已按住右键，以便松手时抬起右键。 */
    fun markFiredAfterNativeCancel() {
        state = State.FIRED
    }

    private fun finish(): List<Action> {
        return when (state) {
            State.PENDING -> {
                state = State.IDLE
                listOf(Action.CancelPendingTimer)
            }
            State.FIRED -> {
                state = State.IDLE
                listOf(Action.ReleaseRightButton)
            }
            State.IDLE -> emptyList()
        }
    }

    companion object {
        const val DEFAULT_TIMEOUT_MS: Long = 650L
        const val DEFAULT_SLOP_DP: Float = 16f
    }
}
