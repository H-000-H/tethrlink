package com.tethrlink.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LongPressDetectorTest {
    private val slop = 32f

    @Test fun defaultTimeoutUsesMatureReference650Ms() {
        val d = LongPressDetector(slopPx = slop)
        assertEquals(650L, d.timeoutMs)
    }

    @Test fun firesOnceAtTimeoutAndReleasesOnUp() {
        val d = LongPressDetector(slopPx = slop)
        d.onDown(1000)
        assertTrue(d.checkTimeout(1649).isEmpty())
        assertEquals(
            listOf(LongPressDetector.Action.FireRightClick),
            d.checkTimeout(1650),
        )
        // 重复调用不会二次触发
        assertTrue(d.checkTimeout(1700).isEmpty())
        assertEquals(
            listOf(LongPressDetector.Action.ReleaseRightButton),
            d.onUp(),
        )
        assertEquals(LongPressDetector.State.IDLE, d.state)
        assertTrue(d.onUp().isEmpty())
    }

    @Test fun quickTapNeverFiresRightButton() {
        val d = LongPressDetector(slopPx = slop)
        d.onDown(1000)
        d.onMove(3f)
        assertTrue(d.checkTimeout(1200).isEmpty())
        val up = d.onUp()
        assertFalse(up.contains(LongPressDetector.Action.FireRightClick))
        assertTrue(up.none { it is LongPressDetector.Action.ReleaseRightButton })
        assertEquals(listOf(LongPressDetector.Action.CancelPendingTimer), up)
    }

    @Test fun movingBeyondSlopCancelsLongPressAndKeepsNativeDrag() {
        val d = LongPressDetector(slopPx = slop)
        d.onDown(1000)
        // 小于容差的手抖不取消
        assertTrue(d.onMove(slop * 0.8f).isEmpty())
        // 超过容差取消计时
        assertEquals(
            listOf(LongPressDetector.Action.CancelPendingTimer),
            d.onMove(slop + 1f),
        )
        assertTrue(d.checkTimeout(5000).isEmpty())
        assertTrue(d.onUp().isEmpty())
    }

    @Test fun secondFingerCancelsPendingHoldForPinch() {
        val d = LongPressDetector(slopPx = slop)
        d.onDown(1000)
        assertEquals(
            listOf(LongPressDetector.Action.CancelPendingTimer),
            d.onSecondFinger(),
        )
        assertTrue(d.checkTimeout(5000).isEmpty())
    }

    @Test fun cancelReleasesHeldRightButtonWithoutStuckState() {
        val d = LongPressDetector(slopPx = slop)
        d.onDown(1000)
        d.checkTimeout(1700)
        assertEquals(
            listOf(LongPressDetector.Action.ReleaseRightButton),
            d.onCancel(),
        )
        assertEquals(LongPressDetector.State.IDLE, d.state)
        assertTrue(d.reset().isEmpty())
    }
}
