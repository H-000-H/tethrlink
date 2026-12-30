package com.tethrlink

import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.view.View
import android.view.ViewGroup
import android.widget.TextView
import com.tethrlink.session.applyLinkStats
import com.tethrlink.ui.TethColor

/**
 * 投屏叠层看板（streamOverlay / End 面板）的动态配色。
 *
 * 浅色皮肤：以极浅蓝打底，粉色不再做成实心色块，而是按"液态玻璃"思路：
 * 半透明玫粉自上而下淡出，叠加在浅蓝底上（白→浅粉透明渐变 + 极淡粉边 + 顶/底柔和明暗），
 * 视觉上与底色融为一体，只留一点红润倾向。
 * 深色皮肤：正常深色玻璃（深蓝灰半透明），End 不再用刺眼大红，改为低饱和暗玫瑰玻璃。
 */
private data class GlassTone(
    val top: Int, val bottom: Int,
    val stroke: Int,
    val pressedTop: Int, val pressedBottom: Int, val pressedStroke: Int,
    val text: Int,
)

private data class BoardPalette(
    val panelTop: Int, val panelBottom: Int, val panelStroke: Int,
    val card: GlassTone,
    val btn: GlassTone,
    val danger: GlassTone,
    val end: GlassTone,
    val pillTop: Int, val pillBottom: Int, val pillStroke: Int, val connText: Int, val capText: Int,
    val textPrimary: Int, val textSecondary: Int, val textHint: Int,
    val goodText: Int, val accentText: Int,
    val fpsPillTop: Int, val fpsPillBottom: Int, val fpsPillStroke: Int,
    val imeFabTop: Int, val imeFabBottom: Int, val imeFabStroke: Int,
    val failRetryBg: Int, val failRetryText: Int,
)

// 浅色：极浅蓝底上叠加半透明粉玻璃，粉色只作为 10%~25% 的透明叠加，不出现实心粉块
private val LIGHT_PALETTE = BoardPalette(
    panelTop = 0xF5FFFFFF.toInt(),
    panelBottom = 0xEBF3F9FF.toInt(),      // 极浅蓝底
    panelStroke = 0x66C9D7EA.toInt(),
    card = GlassTone(
        top = 0x8CFFFFFF.toInt(), bottom = 0x4DFFE3EE.toInt(),      // 白 → 极淡粉 透明渐变（液态玻璃）
        stroke = 0x4DE8A5C0.toInt(),
        pressedTop = 0x8CFFF5F9.toInt(), pressedBottom = 0x66FFD3E4.toInt(), pressedStroke = 0x80DE8FB0.toInt(),
        text = 0xFF243349.toInt(),
    ),
    btn = GlassTone(
        top = 0xB3FFFFFF.toInt(), bottom = 0x59FFE6F0.toInt(),
        stroke = 0x66E3A2BE.toInt(),
        pressedTop = 0xCCFFF7FA.toInt(), pressedBottom = 0x80FFD6E6.toInt(), pressedStroke = 0x99D98AAE.toInt(),
        text = 0xFF243349.toInt(),
    ),
    danger = GlassTone(
        top = 0x99FFF2F5.toInt(), bottom = 0x59FFD0DA.toInt(),
        stroke = 0x66E892A4.toInt(),
        pressedTop = 0xB3FFE1E8.toInt(), pressedBottom = 0x80FFBCCA.toInt(), pressedStroke = 0x99D9788E.toInt(),
        text = 0xFFB23B52.toInt(),
    ),
    end = GlassTone(
        top = 0xE6EE7A9B.toInt(), bottom = 0xD9DE5E86.toInt(),      // 浅色下仍清晰的玫粉玻璃
        stroke = 0x99D45C84.toInt(),
        pressedTop = 0xE6E06A8E.toInt(), pressedBottom = 0xD9CF4D79.toInt(), pressedStroke = 0xCCBF4A72.toInt(),
        text = 0xFFFFFFFF.toInt(),
    ),
    pillTop = 0x99FFFFFF.toInt(), pillBottom = 0x4DFFDFEC.toInt(), pillStroke = 0x59E29FBA.toInt(),
    connText = 0xFF3B6FA8.toInt(),
    capText = 0xFF9A6A1E.toInt(),
    textPrimary = 0xFF1E2A3B.toInt(),
    textSecondary = 0xFF5C6B80.toInt(),
    textHint = 0xFF8C99AC.toInt(),
    goodText = 0xFF1A8757.toInt(),
    accentText = 0xFFC2517B.toInt(),
    fpsPillTop = 0xF2FFFFFF.toInt(), fpsPillBottom = 0xE6F2F8FF.toInt(), fpsPillStroke = 0x59C9D7EA.toInt(),
    imeFabTop = 0xB3FFFFFF.toInt(), imeFabBottom = 0x59FFE6F0.toInt(), imeFabStroke = 0x66E3A2BE.toInt(),
    failRetryBg = 0x80FFE4EE.toInt(), failRetryText = 0xFFA63E66.toInt(),
)

// 深色：正常深色玻璃，End 用低饱和暗玫瑰，不用大红
private val DARK_PALETTE = BoardPalette(
    panelTop = 0xF5111722.toInt(),
    panelBottom = 0xEB0B0F16.toInt(),
    panelStroke = 0x99304057.toInt(),
    card = GlassTone(
        top = 0xCC1B2537.toInt(), bottom = 0xCC111826.toInt(),
        stroke = 0x9933445E.toInt(),
        pressedTop = 0xCC243550.toInt(), pressedBottom = 0xCC162031.toInt(), pressedStroke = 0xCC5A7AA3.toInt(),
        text = 0xFFF2F6FF.toInt(),
    ),
    btn = GlassTone(
        top = 0xFF1E2A3E.toInt(), bottom = 0xFF141C2C.toInt(),
        stroke = 0xB34A6282.toInt(),
        pressedTop = 0xFF2B3B55.toInt(), pressedBottom = 0xFF1D2839.toInt(), pressedStroke = 0xFF7EA2CC.toInt(),
        text = 0xFFF2F6FF.toInt(),
    ),
    danger = GlassTone(
        top = 0xB32E2029.toInt(), bottom = 0xB31F161D.toInt(),
        stroke = 0x99B0657A.toInt(),
        pressedTop = 0xCC3D2833.toInt(), pressedBottom = 0xCC2A1C24.toInt(), pressedStroke = 0xCCD07E96.toInt(),
        text = 0xFFE8A3B5.toInt(),
    ),
    end = GlassTone(
        top = 0xB35A2B3D.toInt(), bottom = 0xB3421F2D.toInt(),   // 低饱和暗玫瑰玻璃，非大红
        stroke = 0x99C06A86.toInt(),
        pressedTop = 0xCC6E3549.toInt(), pressedBottom = 0xCC522639.toInt(), pressedStroke = 0xCCE08BA6.toInt(),
        text = 0xFFF2D7DF.toInt(),
    ),
    pillTop = 0xCC1B2537.toInt(), pillBottom = 0xCC111826.toInt(), pillStroke = 0x994B7399.toInt(),
    connText = 0xFF8FD3FF.toInt(),
    capText = 0xFFFBBF24.toInt(),
    textPrimary = 0xFFF2F6FF.toInt(),
    textSecondary = 0xFFA6B3C7.toInt(),
    textHint = 0xFF6C7A8E.toInt(),
    goodText = 0xFF4ADE80.toInt(),
    accentText = 0xFF38D2B9.toInt(),
    fpsPillTop = 0xC4151C29.toInt(), fpsPillBottom = 0xC40B0F16.toInt(), fpsPillStroke = 0x33FFFFFF.toInt(),
    imeFabTop = 0xCC1E2A3E.toInt(), imeFabBottom = 0xCC111826.toInt(), imeFabStroke = 0x664C8DFF.toInt(),
    failRetryBg = 0xFF12332F.toInt(), failRetryText = 0xFF38D2B9.toInt(),
)

private var boardDensity: Float = 2f

private fun glass(
    top: Int, bottom: Int, stroke: Int, strokeDp: Float, radiusDp: Float, oval: Boolean = false,
): GradientDrawable = GradientDrawable().apply {
    shape = if (oval) GradientDrawable.OVAL else GradientDrawable.RECTANGLE
    orientation = GradientDrawable.Orientation.TOP_BOTTOM
    colors = intArrayOf(top, bottom)
    if (strokeDp > 0f) setStroke((strokeDp * boardDensity).toInt().coerceAtLeast(1), stroke)
    cornerRadius = radiusDp * boardDensity
}

private fun glassState(tone: GlassTone, strokeDp: Float, radiusDp: Float, oval: Boolean = false): StateListDrawable =
    StateListDrawable().apply {
        addState(
            intArrayOf(android.R.attr.state_pressed),
            glass(tone.pressedTop, tone.pressedBottom, tone.pressedStroke, strokeDp, radiusDp, oval),
        )
        addState(intArrayOf(), glass(tone.top, tone.bottom, tone.stroke, strokeDp, radiusDp, oval))
    }

/** 按当前浅/深皮肤给整个投屏叠层看板重新着色。幂等，可在切皮肤或回到前台时反复调用。 */
internal fun MainActivityV2.applyBoardTheme() {
    val overlay = findViewById<ViewGroup>(R.id.streamOverlay) ?: return
    boardDensity = resources.displayMetrics.density
    val p = if (TethColor.isDark) DARK_PALETTE else LIGHT_PALETTE

    findViewById<View>(R.id.boardPanel)?.setBackground(
        glass(p.panelTop, p.panelBottom, p.panelStroke, 1.2f, 20f)
    )

    fun walk(v: View) {
        when (v.tag) {
            "chip" -> v.setBackground(glass(p.card.top, p.card.bottom, p.card.stroke, 1f, 12f))
            "chip_label" -> (v as? TextView)?.setTextColor(p.textHint)
            "chip_value" -> (v as? TextView)?.setTextColor(p.textPrimary)
            "title" -> (v as? TextView)?.setTextColor(p.textPrimary)
            "good" -> (v as? TextView)?.setTextColor(p.goodText)
            "sub" -> (v as? TextView)?.setTextColor(p.textSecondary)
            "hint" -> (v as? TextView)?.setTextColor(p.textHint)
            "btn" -> {
                v.setBackground(glassState(p.btn, 1.2f, 12f))
                (v as? TextView)?.setTextColor(p.btn.text)
            }
            "btn_danger" -> {
                v.setBackground(glassState(p.danger, 1.2f, 12f))
                (v as? TextView)?.setTextColor(p.danger.text)
            }
            "btn_end" -> {
                v.setBackground(glassState(p.end, 1.2f, 12f))
                (v as? TextView)?.setTextColor(p.end.text)
            }
            "pill_conn" -> {
                v.setBackground(glass(p.pillTop, p.pillBottom, p.pillStroke, 1f, 20f))
                (v as? TextView)?.setTextColor(p.connText)
            }
            "pill_warn" -> {
                v.setBackground(glass(p.pillTop, p.pillBottom, p.pillStroke, 1f, 20f))
                (v as? TextView)?.setTextColor(p.capText)
            }
        }
        if (v is ViewGroup) {
            for (i in 0 until v.childCount) walk(v.getChildAt(i))
        }
    }
    walk(overlay)

    findViewById<View>(R.id.fpsPill)?.setBackground(
        glass(p.fpsPillTop, p.fpsPillBottom, p.fpsPillStroke, 1f, 16f)
    )
    findViewById<TextView>(R.id.overlayFps)?.setTextColor(p.textSecondary)
    findViewById<TextView>(R.id.overlayFpsLarge)?.setTextColor(p.goodText)
    findViewById<TextView>(R.id.detailToggle)?.setTextColor(p.accentText)
    findViewById<TextView>(R.id.detailHint)?.setTextColor(p.textHint)
    findViewById<android.widget.Button>(R.id.imeBtn)?.let {
        it.setBackground(glassState(GlassTone(p.imeFabTop, p.imeFabBottom, p.imeFabStroke, p.btn.pressedTop, p.btn.pressedBottom, p.btn.pressedStroke, p.btn.text), 1f, 28f, oval = true))
        it.setTextColor(p.btn.text)
    }
    findViewById<View>(R.id.failBanner)?.setBackground(glass(p.panelTop, p.panelBottom, p.panelStroke, 1.2f, 16f))
    findViewById<TextView>(R.id.failBannerText)?.setTextColor(p.textPrimary)
    findViewById<TextView>(R.id.failBannerRetry)?.let {
        it.setBackground(glass(p.failRetryBg, p.failRetryBg, p.pillStroke, 1f, 10f))
        it.setTextColor(p.failRetryText)
    }
    findViewById<TextView>(R.id.failBannerClose)?.let {
        it.setBackground(glass(0x00000000.toInt(), 0x00000000.toInt(), p.pillStroke, 1f, 10f))
        it.setTextColor(p.textSecondary)
    }

    // 状态色（延迟/丢帧/卡顿/源编码等按阈值着色）与详情面板，切皮肤后立即按新配色重算
    val stats = lastLinkStats
    if (stats != null) {
        runCatching { applyLinkStats(stats) }
    }
}
