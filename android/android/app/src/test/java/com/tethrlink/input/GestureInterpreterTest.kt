package com.tethrlink.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GestureInterpreterTest {

    private fun GestureInterpreter.down(x: Float, y: Float, t: Long) = onDown(x, y, t)
    private fun GestureInterpreter.move(x: Float, y: Float, t: Long, n: Int = 1) =
        onMove(x, y, t, n)

    @Test fun tapClicksOnUpNotOnDown() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        val down = g.down(0.5f, 0.5f, 1000)
        assertTrue(down.none { it is PointerAction.Button })
        val up = g.onUp(1100)
        assertEquals(
            listOf(
                PointerAction.Button(InputCodec.BUTTON_LEFT, true),
                PointerAction.Button(InputCodec.BUTTON_LEFT, false),
            ),
            up,
        )
    }

    @Test fun dragPressesPastSlopAndReleasesOnUp() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.5f, 0.5f, 1000)
        val m = g.move(0.5f, 0.52f, 1010)
        assertTrue(m.any { it == PointerAction.Button(InputCodec.BUTTON_LEFT, true) })
        assertTrue(m.any { it is PointerAction.Move })
        val up = g.onUp(1050)
        assertEquals(listOf(PointerAction.Button(InputCodec.BUTTON_LEFT, false)), up)
    }

    @Test fun twoFingerScrollDoesNotClickAndUsesCentroidDeltas() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        val entering = g.move(0.5f, 0.5f, 1005, 2)
        assertTrue(entering.none { it is PointerAction.Button })
        val s1 = g.move(0.5f, 0.52f, 1020, 2)
        assertEquals(1, s1.size)
        val scroll = s1.first() as PointerAction.Scroll
        assertEquals(0f, scroll.dx, 1e-6f)
        assertEquals(0.02f, scroll.dy, 1e-4f)
    }

    @Test fun scrollLocksDominantAxis() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.5f, 0.5f, 1005, 2)
        // Slight horizontal drift while scrolling vertically is dropped.
        val s = g.move(0.503f, 0.53f, 1020, 2)
        assertEquals(1, s.size)
        val scroll = s.first() as PointerAction.Scroll
        assertEquals(0f, scroll.dx, 0f)
        assertEquals(0.03f, scroll.dy, 1e-5f)
    }

    @Test fun liftingOneFingerFreezesScrollUntilUp() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.5f, 0.5f, 1005, 2)
        assertTrue(g.move(0.5f, 0.52f, 1020, 2).isNotEmpty())
        // ACTION_POINTER_UP reports count 1 (the lifting pointer still counted
        // by Android's pointerCount, handled by the caller reporting 1).
        assertTrue(g.move(0.49f, 0.52f, 1025, 1).isEmpty())
        assertTrue(g.move(0.48f, 0.52f, 1030, 1).isEmpty())
        assertTrue(g.onUp(1040).isEmpty())
    }

    @Test fun quickFlickStartsFlingAndDecaysToRest() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.5f, 0.5f, 1005, 2)
        g.move(0.5f, 0.54f, 1015, 2)
        g.move(0.5f, 0.58f, 1025, 2)
        g.onUp(1030)
        assertTrue(g.isFlinging)
        var t = 1030L
        var ticks = 0
        while (g.isFlinging && ticks < 200) {
            t += 16
            g.flingTick(t)
            ticks++
        }
        assertFalse(g.isFlinging)
        assertTrue(ticks in 1..60)
    }

    @Test fun slowStopDoesNotFling() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.5f, 0.5f, 1005, 2)
        g.move(0.5f, 0.52f, 1020, 2)
        g.onUp(1200) // long pause before lift
        assertFalse(g.isFlinging)
    }

    @Test fun longPressTurnsIntoRightClick() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.5f, 0.5f, 1000)
        assertTrue(g.checkLongPress(1200).isEmpty())
        val actions = g.checkLongPress(1600)
        assertEquals(
            listOf(
                PointerAction.Button(InputCodec.BUTTON_RIGHT, true),
                PointerAction.Button(InputCodec.BUTTON_RIGHT, false),
            ),
            actions,
        )
        assertTrue(g.onUp(1700).isEmpty())
    }

    @Test fun newTouchCancelsFling() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.5f, 0.5f, 1005, 2)
        g.move(0.5f, 0.56f, 1015, 2)
        g.onUp(1020)
        assertTrue(g.isFlinging)
        g.down(0.2f, 0.2f, 1030)
        assertFalse(g.isFlinging)
    }

    /**
     * 触控板模式：手指滑动的位移必须映射成指针位移（之前的灵敏度单位错了，
     * 归一化输入乘 0.0016 等于指针纹丝不动，用户看到的就是「切触控板就卡死」）。
     */
    @Test fun touchpadMovesPointerWithFinger() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true, touchpadAccel = false)
        g.down(0.2f, 0.5f, 1000)
        val moves = g.move(0.4f, 0.5f, 1010)
        val last = moves.filterIsInstance<PointerAction.Move>().last()
        // 归一化位移 0.2 × 基础增益 2.0 = 0.4 屏
        assertEquals(0.9f, last.x, 0.01f)
        assertEquals(0.5f, last.y, 0.01f)
        // 触控板滑动不应该按住左键
        assertTrue(moves.none { it is PointerAction.Button })
    }

    @Test fun touchpadAccelDampsSlowAndBoostsFast() {
        val slow = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true)
        slow.down(0.5f, 0.5f, 1000)
        val slowMove = slow.move(0.502f, 0.5f, 1020).filterIsInstance<PointerAction.Move>().last()
        val slowDelta = slowMove.x - 0.5f
        // 0.002 / 20ms -> 低速精度阻尼 (< 2.0x)
        assertTrue(slowDelta < 0.002f * 2.0f)

        val fast = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true)
        fast.down(0.2f, 0.5f, 1000)
        val fastMove = fast.move(0.3f, 0.5f, 1010).filterIsInstance<PointerAction.Move>().last()
        val fastDelta = fastMove.x - 0.5f
        // 0.1 / 10ms -> 高速助推 (> 2.0x)
        assertTrue(fastDelta > 0.1f * 2.0f)
    }

    @Test fun touchpadTapAndDragHoldsLeftButton() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true)
        g.down(0.5f, 0.5f, 1000)
        g.onUp(1040)
        g.down(0.505f, 0.505f, 1140)
        val dragMoves = g.move(0.55f, 0.505f, 1160)
        assertTrue(dragMoves.any { it == PointerAction.Button(InputCodec.BUTTON_LEFT, true) })
        assertEquals(listOf(PointerAction.Button(InputCodec.BUTTON_LEFT, false)), g.onUp(1200))
    }

    @Test fun twoFingerQuickTapRightClicks() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true)
        g.down(0.4f, 0.5f, 1000)
        g.move(0.45f, 0.5f, 1008, 2)
        val up = g.onUp(1120)
        assertEquals(
            listOf(
                PointerAction.Button(InputCodec.BUTTON_RIGHT, true),
                PointerAction.Button(InputCodec.BUTTON_RIGHT, false),
            ),
            up,
        )
    }

    @Test fun syncPointerUpdatesTouchpadOrigin() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true, touchpadAccel = false)
        g.syncPointer(0.2f, 0.3f)
        val down = g.down(0.5f, 0.5f, 1000).filterIsInstance<PointerAction.Move>().last()
        assertEquals(0.2f, down.x, 1e-5f)
        assertEquals(0.3f, down.y, 1e-5f)
    }

    @Test fun touchpadTapStillClicks() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpad = true)
        g.down(0.5f, 0.5f, 1000)
        val up = g.onUp(1050)
        assertEquals(
            listOf(
                PointerAction.Button(InputCodec.BUTTON_LEFT, true),
                PointerAction.Button(InputCodec.BUTTON_LEFT, false),
            ),
            up,
        )
    }

    @Test fun touchpadSwitchAtRuntimeTakesEffect() {
        val g = GestureInterpreter(longPressMs = 500, touchSlopPx = 0.01f, touchpadAccel = false)
        g.down(0.5f, 0.5f, 1000)
        g.onUp(1050)
        g.setTouchpad(true)
        g.down(0.2f, 0.5f, 2000)
        val last = g.move(0.4f, 0.5f, 2010).filterIsInstance<PointerAction.Move>().last()
        // 指针初始在屏幕中央(0.5)：落地不吸附，滑动 0.2 屏 × 增益 2.0 → 0.9
        assertEquals(0.9f, last.x, 0.02f)
    }
}
