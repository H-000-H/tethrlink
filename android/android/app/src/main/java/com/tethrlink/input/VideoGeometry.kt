package com.tethrlink.input

/** A touch position expressed in video space, both axes in [0,1]. */
data class NormalisedPoint(val x: Float, val y: Float)

/**
 * Maps a touch on the panel to a position within the video.
 *
 * 坐标按 [0,1] 归一化后发给服务端，而不是像素 —— 只有这一侧知道画面在屏幕上
 * 怎么摆，两边的布局方式并不相同。
 *
 * 两条渲染路径的几何完全不同，必须分开算：
 *
 *  - **H.264**：MediaCodec 直接把画面渲染进 SurfaceView，**拉伸铺满整个 Surface**。
 *    所以映射就是"落点占视口的比例"，不存在黑边。fit / crop 模式下我们事先把
 *    Surface 调成了视频比例，比例一样，这个线性公式依然成立。
 *
 *  - **JPEG**：Canvas 用 `scale = minOf(...)` 画，四周留黑边，黑边不属于画面。
 *    这时要按实际画面矩形换算，落在黑边上必须判为无效 —— 夹紧会把点击送到
 *    用户根本没指的地方。
 *
 * 踩过的坑：曾经把两条路径统一成"按实际画面矩形"（假设 H.264 也会留边），
 * 结果 **fill 模式**反而偏了 —— 它明明拉伸铺满，却被减掉了不存在的 offset。
 * fit / crop 因为 Surface 本来就是视频比例、offset 恒为 0，两种算法等价，
 * 所以只有 fill 会暴露这个错误。
 */
object VideoGeometry {

    fun normalise(
        touchX: Float,
        touchY: Float,
        viewW: Int,
        viewH: Int,
        videoW: Int,
        videoH: Int,
        letterboxed: Boolean,
    ): NormalisedPoint? {
        if (viewW <= 0 || viewH <= 0 || videoW <= 0 || videoH <= 0) return null

        if (!letterboxed) {
            // 画面铺满视口：比例即坐标。越界夹紧，手指滑出边缘时指针钉在边界。
            return NormalisedPoint(
                clamp01(touchX / viewW),
                clamp01(touchY / viewH),
            )
        }

        // 留边路径：与 Canvas drawFrame 的 fit-inside 数学保持一致。
        val scale = minOf(viewW.toFloat() / videoW, viewH.toFloat() / videoH)
        val drawnW = videoW * scale
        val drawnH = videoH * scale
        val offsetX = (viewW - drawnW) / 2f
        val offsetY = (viewH - drawnH) / 2f

        val vx = (touchX - offsetX) / drawnW
        val vy = (touchY - offsetY) / drawnH

        // 落在黑边上不算点桌面。epsilon 吸收边界处的浮点误差。
        val eps = 1e-3f
        if (vx < -eps || vx > 1f + eps || vy < -eps || vy > 1f + eps) return null

        return NormalisedPoint(clamp01(vx), clamp01(vy))
    }

    private fun clamp01(v: Float): Float = when {
        v < 0f -> 0f
        v > 1f -> 1f
        else -> v
    }
}
