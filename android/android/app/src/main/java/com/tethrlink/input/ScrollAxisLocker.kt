package com.tethrlink.input

import kotlin.math.abs

/**
 * 一次滚动手势的主轴锁定器（纯 Kotlin，便于 JVM 单测）。
 *
 * 远端应用（如 Trae CN / VS Code）对横向滚轮非常敏感：只要起手阶段漏出一点横向 dx，
 * 页面就会横着滚动而不是上下滚动。旧实现的问题：
 * 1. 锁定前把 dx、dy 原样透传，起手那几帧横向分量会直接生效；
 * 2. 首个越过阈值的采样幅度很小，且 1.25 倍比例不满足时要么永不锁定（双轴持续泄漏），
 *    要么被起手轻微横移直接锁成横向，之后整段纵向滑动都变成横向滚动。
 *
 * 现在的规则：
 * - 判定前不输出任何滚动增量；
 * - 主方向位移达到 [lockPx] 且明显占优（默认 1.25 倍）才锁定；
 * - 两轴始终势均力敌时继续累积，达到 [forceLockPx] 后按较大轴强制锁定，
 *   保证一次手势只输出单一轴向，绝不双轴同时滚。
 */
internal class ScrollAxisLocker(
    private val lockPx: Float = 14f,
    private val forceLockPx: Float = 42f,
    private val dominanceRatio: Float = 1.25f,
) {
    /** 0 未定 / 1 纵向 / 2 横向。 */
    var axis: Int = 0
        private set

    private var accX = 0f
    private var accY = 0f

    fun reset() {
        axis = 0
        accX = 0f
        accY = 0f
    }

    /**
     * @param dx/dy 归一化滚动增量（与远端画面百分比对应）
     * @param videoW/videoH 远端画面像素尺寸，用于把增量换算成横向/纵向同一把尺子的像素位移
     * @return 锁定后只保留主轴分量；未锁定前返回 (0, 0)
     */
    fun filter(dx: Float, dy: Float, videoW: Float, videoH: Float): Pair<Float, Float> {
        accX += dx * videoW
        accY += dy * videoH
        val ax = abs(accX)
        val ay = abs(accY)
        val maxAxis = if (ax >= ay) ax else ay
        if (axis == 0 && maxAxis >= lockPx) {
            axis = when {
                ay >= ax * dominanceRatio -> 1
                ax >= ay * dominanceRatio -> 2
                maxAxis >= forceLockPx -> if (ay >= ax) 1 else 2
                else -> 0
            }
        }
        return when (axis) {
            1 -> 0f to dy
            2 -> dx to 0f
            else -> 0f to 0f
        }
    }
}
