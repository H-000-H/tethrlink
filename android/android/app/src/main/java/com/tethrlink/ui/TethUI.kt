package com.tethrlink.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * 客户端视觉规范 —— 按 Apple iOS / iPadOS Human Interface Guidelines (HIG) 重做，
 * 与桌面服务端（qt-client/src/ui/theme.hh）保持同一套色板与分组列表语言：
 *
 *   · systemGroupedBackground (#F2F2F7) + secondarySystemGroupedBackground (#FFFFFF)
 *   · 无重描边，仅保留 0.5dp 精细内缩分割线（rgba(60,60,67,0.14)）
 *   · Apple 系统色：#007AFF 蓝 / #34C759 绿 / #FF9500 橙 / #FF3B30 红
 *   · 44dp+ 触摸目标、12dp 分组卡片圆角、清晰字号与字重阶梯
 */
class TethPalette(
    val bg: Color, val sidebarBg: Color, val bgDeep: Color,
    val surface: Color, val surfaceAlt: Color,
    val textPrimary: Color, val textSecond: Color, val textThird: Color,
    val divider: Color, val hairline: Color,
    val accent: Color, val accent2: Color, val accentSoft: Color, val accentText: Color,
    val danger: Color, val dangerSoft: Color,
    val ok: Color, val okSoft: Color, val okFg: Color,
    val warn: Color, val warnSoft: Color, val warnFg: Color,
)

/**
 * 客户端色板 —— 支持浅色 / 标准深色双皮肤动态切换。
 * 所有属性读取 Compose SnapshotState，Composables 内引用 TethColor.xxx 会自动重组。
 */
object TethColor {
    private val light = TethPalette(
        bg = Color(0xFFF2F2F7), sidebarBg = Color(0xFFF9F9FB), bgDeep = Color(0xFFE5E5EA),
        surface = Color(0xFFFFFFFF), surfaceAlt = Color(0xFFF2F2F7),
        textPrimary = Color(0xFF000000), textSecond = Color(0xFF636366), textThird = Color(0xFF8E8E93),
        divider = Color(0x243C3C43), hairline = Color(0x183C3C43),
        accent = Color(0xFF007AFF), accent2 = Color(0xFF0A84FF), accentSoft = Color(0x1A007AFF), accentText = Color(0xFF007AFF),
        danger = Color(0xFFFF3B30), dangerSoft = Color(0x1AFF3B30),
        ok = Color(0xFF34C759), okSoft = Color(0x1A34C759), okFg = Color(0xFF248A3D),
        warn = Color(0xFFFF9500), warnSoft = Color(0x1AFF9500), warnFg = Color(0xFFB25000),
    )

    // 标准 iOS 深色分组色板（正常深灰底 + 标准蓝强调色）
    private val dark = TethPalette(
        bg = Color(0xFF1C1C1E), sidebarBg = Color(0xFF121214), bgDeep = Color(0xFF38383A),
        surface = Color(0xFF2C2C2E), surfaceAlt = Color(0xFF3A3A3C),
        textPrimary = Color(0xFFF2F2F7), textSecond = Color(0xFFAEAEB2), textThird = Color(0xFF7C7C80),
        divider = Color(0x38FFFFFF), hairline = Color(0x1AFFFFFF),
        accent = Color(0xFF0A84FF), accent2 = Color(0xFF409CFF), accentSoft = Color(0x290A84FF), accentText = Color(0xFF5EB0FF),
        danger = Color(0xFFFF453A), dangerSoft = Color(0x26FF453A),
        ok = Color(0xFF30D158), okSoft = Color(0x2630D158), okFg = Color(0xFF30D158),
        warn = Color(0xFFFF9F0A), warnSoft = Color(0x26FF9F0A), warnFg = Color(0xFFFF9F0A),
    )

    private val darkState = mutableStateOf(false)
    var isDark: Boolean
        get() = darkState.value
        set(v) { darkState.value = v }

    private val p: TethPalette get() = if (darkState.value) dark else light

    val bg get() = p.bg
    val sidebarBg get() = p.sidebarBg
    val bgDeep get() = p.bgDeep
    val surface get() = p.surface
    val surfaceAlt get() = p.surfaceAlt
    val textPrimary get() = p.textPrimary
    val textSecond get() = p.textSecond
    val textThird get() = p.textThird
    val divider get() = p.divider
    val hairline get() = p.hairline
    val accent get() = p.accent
    val accent2 get() = p.accent2
    val accentSoft get() = p.accentSoft
    val accentText get() = p.accentText
    val danger get() = p.danger
    val dangerSoft get() = p.dangerSoft
    val ok get() = p.ok
    val okSoft get() = p.okSoft
    val okFg get() = p.okFg
    val warn get() = p.warn
    val warnSoft get() = p.warnSoft
    val warnFg get() = p.warnFg
    val radiusCard = 16.dp
    val radiusGroup = 12.dp
    val radiusField = 10.dp
}

@Composable
fun TethAppTheme(content: @Composable () -> Unit) {
    val cs = if (TethColor.isDark) {
        androidx.compose.material3.darkColorScheme(
            primary = TethColor.accent, onPrimary = Color.White,
            background = TethColor.bg, onBackground = TethColor.textPrimary,
            surface = TethColor.surface, onSurface = TethColor.textPrimary,
            surfaceVariant = TethColor.surfaceAlt, onSurfaceVariant = TethColor.textSecond,
            outline = TethColor.textThird, primaryContainer = TethColor.accentSoft,
            onPrimaryContainer = TethColor.accentText,
        )
    } else {
        androidx.compose.material3.lightColorScheme(
            primary = TethColor.accent, onPrimary = Color.White,
            background = TethColor.bg, onBackground = TethColor.textPrimary,
            surface = TethColor.surface, onSurface = TethColor.textPrimary,
            surfaceVariant = TethColor.surfaceAlt, onSurfaceVariant = TethColor.textSecond,
            outline = TethColor.textThird,
        )
    }
    androidx.compose.material3.MaterialTheme(colorScheme = cs, content = content)
}

object TethTheme {
    private const val PREFS = "tethrlink"
    private const val KEY_DARK = "dark_theme"

    /** 皮肤切换回调（投屏叠层看板等非 Compose 视图据此重新着色）。 */
    var onThemeChanged: (() -> Unit)? = null

    fun load(ctx: android.content.Context) {
        TethColor.isDark = ctx.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE)
            .getBoolean(KEY_DARK, false)
        applySystemBars(ctx)
        onThemeChanged?.invoke()
    }

    fun toggle(ctx: android.content.Context) {
        val next = !TethColor.isDark
        TethColor.isDark = next
        ctx.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE)
            .edit().putBoolean(KEY_DARK, next).apply()
        applySystemBars(ctx)
        onThemeChanged?.invoke()
    }

    fun applySystemBars(ctx: android.content.Context) {
        val act = ctx as? android.app.Activity ?: return
        val w = act.window
        w.statusBarColor = TethColor.bg.toArgb()
        w.navigationBarColor = TethColor.bg.toArgb()
        androidx.core.view.WindowCompat.getInsetsController(w, w.decorView)
            .isAppearanceLightStatusBars = !TethColor.isDark
    }
}

/** iOS Inset Grouped 卡片：纯白圆角容器 + 极细 0.5dp 描边，无笨重阴影。 */
@Composable
fun TethCard(
    modifier: Modifier = Modifier,
    content: @Composable ColumnScope.() -> Unit,
) {
    Column(
        modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(TethColor.radiusGroup))
            .background(TethColor.surface)
            .border(0.5.dp, TethColor.hairline, RoundedCornerShape(TethColor.radiusGroup)),
        content = content,
    )
}

/**
 * iOS 分组列表容器：组标题落在卡片上方左侧，支持右侧放快捷操作按钮（如「+ 新增」「扫码登记」），
 * 组说明（footer / subtitle）紧跟在卡片下方或标题下方。
 */
@Composable
fun TethGroup(
    title: String,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
    headerAction: (@Composable () -> Unit)? = null,
    content: @Composable ColumnScope.() -> Unit,
) {
    Column(modifier.fillMaxWidth()) {
        Row(
            Modifier
                .fillMaxWidth()
                .padding(start = 16.dp, end = 8.dp, bottom = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                title,
                color = TethColor.textSecond,
                fontSize = 13.sp,
                fontWeight = FontWeight.Medium,
                letterSpacing = 0.1.sp,
                modifier = Modifier.weight(1f),
            )
            if (headerAction != null) {
                headerAction()
            }
        }
        TethCard { content() }
        if (subtitle != null) {
            Text(
                subtitle,
                color = TethColor.textThird,
                fontSize = 12.sp,
                lineHeight = 17.sp,
                modifier = Modifier.padding(start = 16.dp, end = 16.dp, top = 7.dp),
            )
        }
    }
}

/** iOS 标志性 0.5dp 内缩分割线（左缩 16dp，对齐文字起止）。 */
@Composable
fun TethDivider() {
    Box(
        Modifier
            .fillMaxWidth()
            .padding(start = 16.dp)
            .height(0.5.dp)
            .background(TethColor.divider),
    )
}

/** iOS 列表行：最小 48dp 触控高度，清晰的标题 + 副标题阶梯。 */
@Composable
fun TethRow(
    title: String,
    modifier: Modifier = Modifier,
    subtitle: String? = null,
    onClick: (() -> Unit)? = null,
    trailing: @Composable (() -> Unit)? = null,
) {
    Row(
        modifier
            .fillMaxWidth()
            .heightIn(min = 48.dp)
            .then(if (onClick != null) Modifier.clickable { onClick() } else Modifier)
            .padding(horizontal = 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text(
                title,
                color = TethColor.textPrimary,
                fontSize = 15.sp,
                fontWeight = FontWeight.Normal,
                letterSpacing = (-0.2).sp,
            )
            if (subtitle != null) {
                Spacer(Modifier.height(2.dp))
                Text(
                    subtitle,
                    color = TethColor.textSecond,
                    fontSize = 12.sp,
                    lineHeight = 16.sp,
                )
            }
        }
        if (trailing != null) {
            Spacer(Modifier.width(12.dp))
            trailing()
        }
    }
}

/** iOS 绿色开关（UISwitch 语义：开启用 systemGreen）。 */
@Composable
fun TethSwitch(checked: Boolean, onCheckedChange: (Boolean) -> Unit) {
    Switch(
        checked = checked,
        onCheckedChange = onCheckedChange,
        colors = SwitchDefaults.colors(
            checkedThumbColor = Color.White,
            checkedTrackColor = TethColor.ok,
            uncheckedThumbColor = Color.White,
            uncheckedTrackColor = TethColor.bgDeep,
            uncheckedBorderColor = Color.Transparent,
        ),
    )
}

/** iOS 下拉选择行：右侧展示当前值 + 上下双箭头（UIPopUpButton 风格），菜单锚定右端。 */
@Composable
fun <T> TethSelectRow(
    title: String,
    subtitle: String?,
    value: T,
    options: List<Pair<T, String>>,
    onSelect: (T) -> Unit,
) {
    var open by remember { mutableStateOf(false) }
    val current = options.firstOrNull { it.first == value }?.second ?: "—"
    TethRow(
        title = title,
        subtitle = subtitle,
        onClick = { open = true },
        trailing = {
            Box {
                Row(
                    Modifier
                        .clip(RoundedCornerShape(8.dp))
                        .background(TethColor.surfaceAlt)
                        .padding(horizontal = 10.dp, vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        current,
                        color = TethColor.textSecond,
                        fontSize = 14.sp,
                        fontWeight = FontWeight.Medium,
                    )
                    Spacer(Modifier.width(4.dp))
                    Text("⇅", color = TethColor.textThird, fontSize = 11.sp)
                }
                DropdownMenu(
                    expanded = open,
                    onDismissRequest = { open = false },
                    modifier = Modifier
                        .width(248.dp)
                        .background(TethColor.surface),
                ) {
                    options.forEach { (v, label) ->
                        val selected = v == value
                        DropdownMenuItem(
                            modifier = if (selected) {
                                Modifier.background(TethColor.accentSoft)
                            } else Modifier,
                            text = {
                                Row(
                                    Modifier.fillMaxWidth(),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                ) {
                                    Text(
                                        label,
                                        fontSize = 15.sp,
                                        color = if (selected) TethColor.accentText else TethColor.textPrimary,
                                        fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                                    )
                                    if (selected) {
                                        Text("✓", color = TethColor.accentText, fontSize = 14.sp, fontWeight = FontWeight.Bold)
                                    }
                                }
                            },
                            onClick = { open = false; onSelect(v) },
                        )
                    }
                }
            }
        },
    )
}

/** iOS 风格灵敏度滑块行：展示标题、当前倍率徽章（偏离默认值时可一键重置）与 0.1x 步进滑块。 */
@Composable
fun TethSliderRow(
    title: String,
    subtitle: String? = null,
    value: Float,
    defaultValue: Float = 1.0f,
    valueRange: ClosedFloatingPointRange<Float> = 0.5f..2.5f,
    steps: Int = 19,
    defaultLabel: String = "默认",
    resetLabel: String = "重置",
    onValueChange: (Float) -> Unit,
) {
    val isDefault = kotlin.math.abs(value - defaultValue) < 0.02f
    val valueText = buildString {
        append(String.format(java.util.Locale.US, "%.1fx", value))
        if (isDefault) append("（$defaultLabel）")
    }
    Column(
        Modifier
            .fillMaxWidth()
            .padding(horizontal = 16.dp, vertical = 12.dp),
    ) {
        Row(
            Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(Modifier.weight(1f)) {
                Text(
                    title,
                    color = TethColor.textPrimary,
                    fontSize = 15.sp,
                    fontWeight = FontWeight.Normal,
                    letterSpacing = (-0.2).sp,
                )
                if (subtitle != null) {
                    Spacer(Modifier.height(2.dp))
                    Text(
                        subtitle,
                        color = TethColor.textSecond,
                        fontSize = 12.sp,
                        lineHeight = 16.sp,
                    )
                }
            }
            Spacer(Modifier.width(10.dp))
            if (!isDefault) {
                TethButton(
                    text = resetLabel,
                    primary = false,
                    compact = true,
                    onClick = { onValueChange(defaultValue) },
                )
                Spacer(Modifier.width(8.dp))
            }
            Box(
                Modifier
                    .clip(RoundedCornerShape(8.dp))
                    .background(TethColor.surfaceAlt)
                    .padding(horizontal = 10.dp, vertical = 5.dp),
            ) {
                Text(
                    valueText,
                    color = if (isDefault) TethColor.textSecond else TethColor.accentText,
                    fontSize = 13.sp,
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }
        Spacer(Modifier.height(4.dp))
        Slider(
            value = value.coerceIn(valueRange.start, valueRange.endInclusive),
            onValueChange = { raw ->
                val snapped = kotlin.math.round(raw * 10f) / 10f
                onValueChange(snapped.coerceIn(valueRange.start, valueRange.endInclusive))
            },
            valueRange = valueRange,
            steps = steps,
            colors = SliderDefaults.colors(
                thumbColor = TethColor.accent,
                activeTrackColor = TethColor.accent,
                inactiveTrackColor = TethColor.bgDeep,
            ),
        )
    }
}

/** iOS 按钮：Filled 主按钮（#007AFF 实心圆角） / Tinted 次按钮（10% 浅蓝底）。 */
@Composable
fun TethButton(
    text: String,
    modifier: Modifier = Modifier,
    primary: Boolean = true,
    danger: Boolean = false,
    compact: Boolean = false,
    enabled: Boolean = true,
    onClick: () -> Unit,
) {
    val fg = when {
        !enabled -> TethColor.textThird
        danger -> TethColor.danger
        primary -> Color.White
        else -> TethColor.accentText
    }
    val shape = RoundedCornerShape(if (compact) 8.dp else 10.dp)
    val bgColor = when {
        !enabled -> TethColor.bgDeep
        danger -> TethColor.dangerSoft
        primary -> TethColor.accent
        else -> TethColor.accentSoft
    }
    Box(
        modifier
            .clip(shape)
            .background(bgColor)
            .clickable(enabled = enabled) { onClick() }
            .padding(
                horizontal = if (compact) 12.dp else 18.dp,
                vertical = if (compact) 6.dp else 10.dp,
            ),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            text,
            color = fg,
            fontSize = if (compact) 13.sp else 15.sp,
            fontWeight = FontWeight.SemiBold,
            letterSpacing = (-0.2).sp,
        )
    }
}

/** iOS 胶囊状态芯片。 */
@Composable
fun TethChip(text: String, tone: Tone = Tone.Neutral) {
    val (bg, fg) = when (tone) {
        Tone.Neutral -> TethColor.bgDeep to TethColor.textSecond
        Tone.Accent -> TethColor.accentSoft to TethColor.accent
        Tone.Ok -> TethColor.okSoft to TethColor.okFg
        Tone.Warn -> TethColor.warnSoft to TethColor.warnFg
        Tone.Danger -> TethColor.dangerSoft to TethColor.danger
    }
    Box(
        Modifier
            .clip(RoundedCornerShape(999.dp))
            .background(bg)
            .padding(horizontal = 9.dp, vertical = 3.dp),
    ) {
        Text(text, color = fg, fontSize = 11.sp, fontWeight = FontWeight.SemiBold)
    }
}

/** 可展开的说明行。 */
@Composable
fun TethExplainRow(
    title: String,
    body: String,
    modifier: Modifier = Modifier,
    chip: String? = null,
    chipTone: Tone = Tone.Neutral,
) {
    var open by remember { mutableStateOf(false) }
    Column(modifier.fillMaxWidth()) {
        Row(
            Modifier
                .fillMaxWidth()
                .heightIn(min = 44.dp)
                .clickableNoRipple { open = !open }
                .padding(horizontal = 16.dp, vertical = 11.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                title,
                color = TethColor.textPrimary,
                fontSize = 14.sp,
                modifier = Modifier.weight(1f),
            )
            if (chip != null) {
                TethChip(chip, chipTone)
                Spacer(Modifier.width(8.dp))
            }
            Text(
                if (open) "︿" else "ⓘ",
                color = if (open) TethColor.accentText else TethColor.textThird,
                fontSize = 14.sp,
            )
        }
        if (open) {
            Text(
                body,
                color = TethColor.textSecond,
                fontSize = 13.sp,
                lineHeight = 19.sp,
                modifier = Modifier.padding(start = 16.dp, end = 16.dp, bottom = 14.dp),
            )
        }
    }
}

enum class Tone { Neutral, Accent, Ok, Warn, Danger }

object TethSpace {
    val page = 20.dp
    val section = 22.dp
}

fun Modifier.clickableNoRipple(onClick: () -> Unit): Modifier =
    this.clickable(
        interactionSource = androidx.compose.foundation.interaction.MutableInteractionSource(),
        indication = null,
        onClick = onClick,
    )
