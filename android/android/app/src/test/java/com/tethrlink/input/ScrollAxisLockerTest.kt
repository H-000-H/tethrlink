package com.tethrlink.input

import org.junit.Assert.assertEquals
import org.junit.Test

class ScrollAxisLockerTest {

    @Test fun beforeLockNoScrollIsEmitted() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        // 4px 横向 + 6px 纵向：还没到判轴阈值，不应透传任何分量
        val (dx, dy) = locker.filter(4f / 1920f, -6f / 1080f, 1920f, 1080f)
        assertEquals(0f, dx, 0f)
        assertEquals(0f, dy, 0f)
        assertEquals(0, locker.axis)
    }

    @Test fun smallInitialHorizontalJitterDoesNotLockHorizontal() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        // 起手一点点横向抖动（4px），随后纵向位移拉开差距
        var dx = 0f
        var dy = 0f
        run {
            val r = locker.filter(4f / 1920f, -2f / 1080f, 1920f, 1080f)
            dx = r.first; dy = r.second
        }
        assertEquals(0f, dx, 0f)
        assertEquals(0f, dy, 0f)
        // 再来 12px 纵向：累计纵向 14px，横向 4px，锁定纵向且只输出纵向
        val r = locker.filter(0f, -12f / 1080f, 1920f, 1080f)
        assertEquals(1, locker.axis)
        assertEquals(0f, r.first, 0f)
        assertEquals(-12f / 1080f, r.second, 1e-6f)
        // 之后即使有一帧横向抖动，也只保留纵向
        val after = locker.filter(3f / 1920f, -5f / 1080f, 1920f, 1080f)
        assertEquals(0f, after.first, 0f)
        assertEquals(-5f / 1080f, after.second, 1e-6f)
    }

    @Test fun earlyHorizontalDominanceLockIsNotTriggeredByTinyMove() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        // 旧逻辑 0.006 归一化阈值下，10px 横向（>0.5%）就会被锁成横向
        val r = locker.filter(10f / 1920f, -2f / 1080f, 1920f, 1080f)
        assertEquals(0, locker.axis)
        assertEquals(0f, r.first, 0f)
        assertEquals(0f, r.second, 0f)
    }

    @Test fun horizontalSwipeLocksHorizontal() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        val r = locker.filter(20f / 1920f, 2f / 1080f, 1920f, 1080f)
        assertEquals(2, locker.axis)
        assertEquals(20f / 1920f, r.first, 1e-6f)
        assertEquals(0f, r.second, 0f)
    }

    @Test fun diagonalSwipeForcesSingleAxisAndNeverEmitsBoth() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        // 近似 45° 连续滑动：势均力敌时保持未定不输出，累计到强制阈值后按较大轴锁定，绝不双轴并滚
        repeat(3) {
            val r = locker.filter(10f / 1920f, -11f / 1080f, 1920f, 1080f)
            assertEquals(0, locker.axis)
            assertEquals(0f, r.first, 0f)
            assertEquals(0f, r.second, 0f)
        }
        val r4 = locker.filter(10f / 1920f, -11f / 1080f, 1920f, 1080f)
        assertEquals(1, locker.axis)
        assertEquals(0f, r4.first, 0f)
        assertEquals(-11f / 1080f, r4.second, 1e-6f)
    }

    @Test fun resetClearsAxisForNextGesture() {
        val locker = ScrollAxisLocker(lockPx = 14f, forceLockPx = 42f)
        locker.filter(0f, -20f / 1080f, 1920f, 1080f)
        assertEquals(1, locker.axis)
        locker.reset()
        assertEquals(0, locker.axis)
        val r = locker.filter(20f / 1920f, 0f, 1920f, 1080f)
        assertEquals(2, locker.axis)
        assertEquals(20f / 1920f, r.first, 1e-6f)
    }
}
