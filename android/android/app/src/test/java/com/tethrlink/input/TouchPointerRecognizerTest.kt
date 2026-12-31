package com.tethrlink.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TouchPointerRecognizerTest {
    private val t = TouchPointerRecognizer.Tuning(
        tapTimeMs = 250L,
        longPressMs = 650L,
        buttonHoldMs = 100L,
        moveAxisThresholdPx = 20f,
        cumulativeThresholdPx = 30f,
        scrollStartThresholdPx = 12f,
        scrollGain = 1.0f,
    )

    private fun recognizer(): TouchPointerRecognizer {
        val r = TouchPointerRecognizer(t)
        r.updateViewport(1000f, 500f)  // x 单位 0.01 = 10px，y 单位 0.01 = 5px
        return r
    }

    @Test fun quickTapPressesLeftForAtLeast100msAtAnchor() {
        val r = recognizer()
        r.onPointerDown(1, 0.3f, 0.4f, 1000)
        val up = r.onPointerUp(1, 0.3f, 0.4f, 1050)
        assertTrue(up.contains(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, true)))
        assertEquals(1150L, r.nextDeadlineMs())
        assertTrue(r.onTimer(1149).isEmpty())
        assertEquals(listOf(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, false)), r.onTimer(1150))
        assertNull(r.nextDeadlineMs())
    }

    @Test fun longPressFiresRightClickAndAutoReleases() {
        val r = recognizer()
        r.onPointerDown(1, 0.4f, 0.5f, 1000)
        assertTrue(r.onTimer(1649).isEmpty())
        val fire = r.onTimer(1650)
        assertTrue(fire.contains(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_RIGHT, true)))
        assertEquals(1750L, r.nextDeadlineMs())
        r.onTimer(1750)
        assertTrue(r.onPointerUp(1, 0.4f, 0.5f, 2000).isEmpty())
        assertNull(r.nextDeadlineMs())
    }

    @Test fun longHoldBetween250And650msIsNotATapNorRightClick() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.5f, 1000)
        val up = r.onPointerUp(1, 0.5f, 0.5f, 1450)
        assertTrue(up.none { it is TouchPointerRecognizer.Cmd.Button })
    }

    @Test fun singleFingerSwipeUpScrollsWithoutLeftButtonAndCancelsLongPress() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.6f, 1000)
        // 手指向上滑（y 从 0.6 降到 0.56，-20px 在 500px 高度下）→ 超过起滚阈值
        val m1 = r.onMove(mapOf(1 to (0.5f to 0.56f)), 1050)
        val s1 = m1.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>()
        assertTrue(s1.isNotEmpty())
        assertTrue(s1.all { it.dy < 0f })  // 手指向上 → Scroll dy < 0（内容随手指上移）
        // 整个滑动过程绝不产生鼠标左键按下或拖拽
        assertTrue(m1.none { it is TouchPointerRecognizer.Cmd.Button })
        val m2 = r.onMove(mapOf(1 to (0.5f to 0.52f)), 1060)
        assertTrue(m2.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>().all { it.dy < 0f })
        assertNull(r.nextDeadlineMs())  // 滚动后长按定时器必须已撤销
        // 停稳后再松手：不触发右键、不触发左键、不触发惯性
        assertTrue(r.onPointerUp(1, 0.5f, 0.52f, 1200).isEmpty())
        assertNull(r.nextDeadlineMs())
        assertTrue(r.onTimer(5000).isEmpty())
    }

    @Test fun fastSingleFingerSwipeFlingDecaysAndStopsWithoutPollingLeftover() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.7f, 1000)
        r.onMove(mapOf(1 to (0.5f to 0.66f)), 1016)
        r.onMove(mapOf(1 to (0.5f to 0.60f)), 1032)
        r.onMove(mapOf(1 to (0.5f to 0.54f)), 1048)
        r.onPointerUp(1, 0.5f, 0.54f, 1054)  // 快速抬起，距上次移动 6ms
        assertNotNull(r.nextDeadlineMs())  // 惯性定时器已武装

        var now = 1054L
        var totalFlingDy = 0f
        var ticks = 0
        while (r.nextDeadlineMs() != null && ticks < 500) {
            now = r.nextDeadlineMs()!!
            val out = r.onTimer(now)
            out.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>().forEach {
                assertTrue(it.dy < 0f)  // 惯性方向保持手指上滑方向
                totalFlingDy += it.dy
            }
            ticks++
        }
        assertNull(r.nextDeadlineMs())  // 惯性衰减完毕后完全无定时器
        assertTrue(ticks in 5..400)
        assertTrue(totalFlingDy < -0.05f)
    }

    @Test fun touchDuringFlingStopsInertiaImmediately() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.7f, 1000)
        r.onMove(mapOf(1 to (0.5f to 0.63f)), 1016)
        r.onMove(mapOf(1 to (0.5f to 0.55f)), 1032)
        r.onPointerUp(1, 0.5f, 0.55f, 1034)
        assertNotNull(r.nextDeadlineMs())
        r.onPointerDown(1, 0.5f, 0.4f, 1040)  // 手指再次落下
        assertEquals(1040L + t.longPressMs, r.nextDeadlineMs())  // 只剩长按定时器，惯性已停
    }

    @Test fun doubleTapStillEmitsTwoDistinctLeftClickCycles() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.5f, 1000)
        r.onPointerUp(1, 0.5f, 0.5f, 1010)
        r.onPointerDown(1, 0.5f, 0.5f, 1050)
        val up2 = r.onPointerUp(1, 0.5f, 0.5f, 1060)
        assertTrue(up2.contains(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, true)))
        assertTrue(up2.contains(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, false)))
    }

    @Test fun twoFingerTapProducesSingleRightClick() {
        val r = recognizer()
        r.onPointerDown(10, 0.4f, 0.4f, 1000)
        r.onPointerDown(11, 0.45f, 0.4f, 1010)
        val u1 = r.onPointerUp(10, 0.4f, 0.4f, 1050)
        val u2 = r.onPointerUp(11, 0.45f, 0.4f, 1055)
        val buttons = (u1 + u2).filterIsInstance<TouchPointerRecognizer.Cmd.Button>()
        assertEquals(1, buttons.count { it.button == TouchPointerRecognizer.BTN_RIGHT && it.pressed })
        assertTrue(buttons.none { it.button == TouchPointerRecognizer.BTN_LEFT })
    }

    @Test fun twoFingerParallelPanScrollsWithoutButtonsAndLiftingOneFingerDoesNotJump() {
        val r = recognizer()
        r.onPointerDown(1, 0.4f, 0.4f, 1000)
        r.onPointerDown(2, 0.6f, 0.4f, 1005)  // 间距固定 200px
        val m1 = r.onMove(mapOf(1 to (0.4f to 0.46f), 2 to (0.6f to 0.46f)), 1025)
        val m2 = r.onMove(mapOf(1 to (0.4f to 0.52f), 2 to (0.6f to 0.52f)), 1045)
        assertTrue(m2.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>().any { it.dy > 0f })
        // 抬起一指后，剩余一指继续大幅移动也不接续滚屏、也不产生点击
        r.onPointerUp(1, 0.4f, 0.52f, 1055)
        val remainMove = r.onMove(mapOf(2 to (0.6f to 0.80f)), 1075)
        assertTrue(remainMove.isEmpty())
        assertTrue(r.onPointerUp(2, 0.6f, 0.80f, 1090).none { it is TouchPointerRecognizer.Cmd.Button })
    }

    @Test fun verticalSwipeWithSmallInitialSidewaysDriftNeverLeaksHorizontalScroll() {
        val r = recognizer()
        r.onPointerDown(1, 0.5f, 0.5f, 1000)
        // 起手先有一点点横向漂移（5px）+ 2px 纵向，尚未越过起滚阈值：不能提前输出横向滚动
        val m1 = r.onMove(mapOf(1 to (0.505f to 0.496f)), 1010)
        assertTrue(m1.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>().isEmpty())
        // 接着竖向滑动：锁纵向，只输出纵向 dy，绝不能带 dx
        val m2 = r.onMove(mapOf(1 to (0.505f to 0.46f)), 1020)
        val s2 = m2.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>()
        assertTrue(s2.isNotEmpty())
        assertTrue(s2.all { it.dx == 0f && it.dy < 0f })
        // 滑动中途手指再横向漂移一点，仍保持纵向锁定
        val m3 = r.onMove(mapOf(1 to (0.507f to 0.42f)), 1030)
        val s3 = m3.filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>()
        assertTrue(s3.isNotEmpty())
        assertTrue(s3.all { it.dx == 0f && it.dy < 0f })
        // 松手后的惯性同样不能带出横向分量
        r.onPointerUp(1, 0.507f, 0.42f, 1034)
        var now = 1034L
        var ticks = 0
        while (r.nextDeadlineMs() != null && ticks < 500) {
            now = r.nextDeadlineMs()!!
            r.onTimer(now).filterIsInstance<TouchPointerRecognizer.Cmd.Scroll>().forEach {
                assertEquals(0f, it.dx, 0f)
            }
            ticks++
        }
    }

    @Test fun holdThenMoveKeepsScrollingWithoutLeftDrag() {
        val r = recognizer()
        r.onPointerDown(1, 0.3f, 0.2f, 1000)
        // 停顿 300ms 后移动只滚动，不再升级成左键拖拽，避免慢一点的滑动划选文字
        val m1 = r.onMove(mapOf(1 to (0.4f to 0.25f)), 1300)
        assertTrue(m1.none { it == TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, true) })
        assertTrue(m1.any { it is TouchPointerRecognizer.Cmd.Scroll })
        assertNull(r.nextDeadlineMs())  // 进入滚动后取消右键长按定时
        val m2 = r.onMove(mapOf(1 to (0.5f to 0.3f)), 1320)
        assertTrue(m2.any { it is TouchPointerRecognizer.Cmd.Scroll })
        val up = r.onPointerUp(1, 0.5f, 0.3f, 1400)
        assertTrue(up.none { it == TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, false) })
    }

    @Test fun rapidSecondTapWithMoveScrollsWithoutLeftDrag() {
        val r = recognizer()
        r.onPointerDown(1, 0.3f, 0.2f, 1000)
        r.onPointerUp(1, 0.3f, 0.2f, 1040)
        // 快速再点一次并带位移仍只滚动，不应触发 Tap-and-Drag 左键划选
        r.onPointerDown(1, 0.305f, 0.205f, 1140)
        val m1 = r.onMove(mapOf(1 to (0.42f to 0.25f)), 1160)
        assertTrue(m1.none { it == TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, true) })
        assertTrue(m1.any { it is TouchPointerRecognizer.Cmd.Scroll })
        val up = r.onPointerUp(1, 0.42f, 0.25f, 1220)
        // 只可能顺带抬起第一次点击残留的左键，绝不能再出现新的左键按下拖拽
        assertTrue(up.none { it == TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, true) })
    }

    @Test fun cancelReleasesAnyPendingButtonAndStopsTimers() {
        val r = recognizer()
        r.onPointerDown(1, 0.4f, 0.4f, 1000)
        r.onPointerUp(1, 0.4f, 0.4f, 1020)  // 合成左键按住中（up 还没到）
        val c = r.onCancel()
        assertTrue(c.contains(TouchPointerRecognizer.Cmd.Button(TouchPointerRecognizer.BTN_LEFT, false)))
        assertNull(r.nextDeadlineMs())
        assertTrue(r.onTimer(9999).isEmpty())
    }
}
