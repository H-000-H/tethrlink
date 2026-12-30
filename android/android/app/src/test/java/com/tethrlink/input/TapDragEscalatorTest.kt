package com.tethrlink.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class TapDragEscalatorTest {

    private fun make(): TapDragEscalator = TapDragEscalator().apply { updateDensity(2f) }

    @Test
    fun tapThenDragEscalatesToMouseDragAndReleasesCleanly() {
        val esc = make()
        // 第一次轻点（100ms，无移动）
        assertEquals(TapDragEscalator.DownResult.NORMAL, esc.onPrimaryDown(100f, 100f, 0.2f, 0.2f, 1000L))
        assertEquals(TapDragEscalator.UpResult.PASSTHROUGH, esc.onPrimaryUp(1100L))

        // 150ms 后在附近第二次按下 → 进入 CANDIDATE
        assertEquals(TapDragEscalator.DownResult.CANDIDATE, esc.onPrimaryDown(106f, 104f, 0.21f, 0.21f, 1250L))
        assertTrue(esc.isCandidateOrDragging)
        assertFalse(esc.isDragging)

        // 小幅抖动（< 18px）不升级
        assertEquals(TapDragEscalator.MoveResult.Passthrough, esc.onPrimaryMove(110f, 108f, 0.22f, 0.22f))
        assertFalse(esc.isDragging)

        // 拖动超过 18px → 升级为鼠标左键拖拽，锚点保持在第二次落指点
        val start = esc.onPrimaryMove(140f, 110f, 0.30f, 0.25f)
        assertTrue(start is TapDragEscalator.MoveResult.StartMouseDrag)
        start as TapDragEscalator.MoveResult.StartMouseDrag
        assertEquals(0.21f, start.anchorX, 1e-5f)
        assertEquals(0.21f, start.anchorY, 1e-5f)
        assertEquals(0.30f, start.curX, 1e-5f)
        assertEquals(0.25f, start.curY, 1e-5f)
        assertTrue(esc.isDragging)

        // 持续移动走鼠标坐标
        val cont = esc.onPrimaryMove(260f, 180f, 0.55f, 0.45f)
        assertEquals(TapDragEscalator.MoveResult.ContinueMouseDrag(0.55f, 0.45f), cont)

        // 松手结束鼠标拖拽
        assertEquals(TapDragEscalator.UpResult.END_MOUSE_DRAG, esc.onPrimaryUp(1700L))
        assertFalse(esc.isDragging)
        assertFalse(esc.isCandidateOrDragging)
    }

    @Test
    fun plainDoubleTapStaysNativeTouch() {
        val esc = make()
        assertEquals(TapDragEscalator.DownResult.NORMAL, esc.onPrimaryDown(200f, 200f, 0.5f, 0.5f, 1000L))
        assertEquals(TapDragEscalator.UpResult.PASSTHROUGH, esc.onPrimaryUp(1080L))

        assertEquals(TapDragEscalator.DownResult.CANDIDATE, esc.onPrimaryDown(204f, 202f, 0.5f, 0.5f, 1200L))
        assertEquals(TapDragEscalator.UpResult.PASSTHROUGH, esc.onPrimaryUp(1290L))
        assertFalse(esc.isDragging)
    }

    @Test
    fun expiredWindowOrFarSecondTapDoesNotEscalate() {
        val esc = make()
        esc.onPrimaryDown(100f, 100f, 0.2f, 0.2f, 1000L)
        esc.onPrimaryUp(1080L)

        // 超出 340ms 窗口
        assertEquals(TapDragEscalator.DownResult.NORMAL, esc.onPrimaryDown(102f, 102f, 0.2f, 0.2f, 1500L))
        esc.onPrimaryUp(1560L)

        // 距离过远（> 84px）
        assertEquals(TapDragEscalator.DownResult.NORMAL, esc.onPrimaryDown(300f, 100f, 0.6f, 0.2f, 1650L))
    }

    @Test
    fun singleFingerScrollNeverArmsTapDrag() {
        val esc = make()
        esc.onPrimaryDown(100f, 100f, 0.2f, 0.2f, 1000L)
        esc.onPrimaryMove(100f, 200f, 0.2f, 0.4f)
        esc.onPrimaryUp(1150L)

        assertEquals(TapDragEscalator.DownResult.NORMAL, esc.onPrimaryDown(100f, 100f, 0.2f, 0.2f, 1250L))
    }

    @Test
    fun secondFingerOrResetReleasesActiveMouseDrag() {
        val esc = make()
        esc.onPrimaryDown(100f, 100f, 0.2f, 0.2f, 1000L)
        esc.onPrimaryUp(1080L)
        esc.onPrimaryDown(102f, 102f, 0.2f, 0.2f, 1180L)
        assertTrue(esc.onPrimaryMove(140f, 102f, 0.3f, 0.2f) is TapDragEscalator.MoveResult.StartMouseDrag)

        assertTrue(esc.onSecondFinger())
        assertFalse(esc.isDragging)
        assertFalse(esc.reset())
    }
}
