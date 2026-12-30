package com.tethrlink.ui

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.lerp
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * 与桌面端同一套界面「方法」，但不用 Qt，全部用 Compose 重画：
 *
 *  - 分组标题写在卡片**外面**（TethrGroup），卡片里只放行
 *  - 一行 = 标题 + 说明 + 右侧控件（TethrRow），行之间内缩分隔线
 *  - 分段选择是胶囊（TethrSegmented），不再是一排各色描边方块
 *  - 状态用胶囊（TethrChip），不是小字
 *
 * 桌面端是浅色（ColorOS 那套）＋青绿到天蓝的主色；安卓长期在暗背景下用，
 * 所以这里保留深色底，只把结构、圆角、字号层级、主色对齐。
 * 想换浅色：改本文件的 TethrColors 即可，组件不用动。
 */
object TethrColors {
    val bgTop = Color(0xFF07070F)
    val bgBottom = Color(0xFF0B0B18)

    val surface = Color(0xFF14141F)      // 卡片
    val surfaceHi = Color(0xFF23233A)    // 选中块
    val segHost = Color(0xFF1A1A26)      // 分段容器

    val line = Color(0xFF26263A)         // 描边 / 分隔线

    val textPri = Color(0xFFF2F3F7)
    val textSec = Color(0xFF9A9FB0)
    val textTri = Color(0xFF6B7080)

    val accent = Color(0xFF00C2A0)       // 青绿
    val accent2 = Color(0xFF3B9BFF)      // 天蓝
    val ok = Color(0xFF12B86B)
    val warn = Color(0xFFF0A32E)
    val danger = Color(0xFFFF6B6E)

    val switchOff = Color(0xFF33374A)
}

/** 分组：标题/说明在卡片外，卡片只包内容 */
@Composable
fun TethrGroup(
    title: String? = null,
    desc: String? = null,
    content: @Composable ColumnScope.() -> Unit
) {
    Column(modifier = Modifier.fillMaxWidth().padding(bottom = 18.dp)) {
        if (title != null) {
            Text(
                title,
                color = TethrColors.textSec,
                fontSize = 12.sp,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(start = 4.dp, bottom = if (desc == null) 8.dp else 3.dp)
            )
        }
        if (desc != null) {
            Text(
                desc,
                color = TethrColors.textTri,
                fontSize = 11.sp,
                lineHeight = 15.sp,
                modifier = Modifier.padding(start = 4.dp, end = 4.dp, bottom = 8.dp)
            )
        }
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(16.dp))
                .background(TethrColors.surface)
                .border(1.dp, TethrColors.line, RoundedCornerShape(16.dp))
        ) {
            content()
        }
    }
}

/** 行之间内缩的分隔线 */
@Composable
fun TethrDivider() {
    Box(
        Modifier
            .fillMaxWidth()
            .padding(horizontal = 16.dp)
            .height(1.dp)
            .background(TethrColors.line)
    )
}

/** 设置行：标题 + 说明在左，控件在右；onClick 不为空时整行可点 */
@Composable
fun TethrRow(
    title: String,
    sub: String? = null,
    leading: (@Composable () -> Unit)? = null,
    trailing: (@Composable () -> Unit)? = null,
    onClick: (() -> Unit)? = null
) {
    val base = Modifier.fillMaxWidth()
    val rowModifier = if (onClick != null) base.clickable { onClick() } else base
    Row(
        modifier = rowModifier.padding(horizontal = 16.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        if (leading != null) {
            leading()
            Spacer(Modifier.width(12.dp))
        }
        Column(Modifier.weight(1f)) {
            Text(
                title,
                color = TethrColors.textPri,
                fontSize = 13.sp,
                fontWeight = FontWeight.Medium
            )
            if (sub != null) {
                Text(
                    sub,
                    color = TethrColors.textSec,
                    fontSize = 11.sp,
                    lineHeight = 15.sp,
                    modifier = Modifier.padding(top = 2.dp)
                )
            }
        }
        if (trailing != null) {
            Spacer(Modifier.width(12.dp))
            trailing()
        }
    }
}

/** 胶囊分段控件：灰底容器 + 白色（这里是浅色浮起）选中块 */
@Composable
fun <T> TethrSegmented(
    options: List<Pair<T, String>>,
    selected: T,
    onSelect: (T) -> Unit
) {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .padding(12.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(TethrColors.segHost)
            .border(1.dp, TethrColors.line, RoundedCornerShape(12.dp))
            .padding(3.dp)
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(2.dp)
        ) {
            options.forEach { (value, label) ->
                val active = value == selected
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .clip(RoundedCornerShape(9.dp))
                        .background(if (active) TethrColors.surfaceHi else Color.Transparent)
                        .clickable { onSelect(value) }
                        .padding(vertical = 8.dp),
                    contentAlignment = Alignment.Center
                ) {
                    Text(
                        label,
                        color = if (active) TethrColors.textPri else TethrColors.textSec,
                        fontSize = 12.sp,
                        fontWeight = if (active) FontWeight.SemiBold else FontWeight.Medium
                    )
                }
            }
        }
    }
}

/** 开关：轨道渐变 + 滑块过渡，跟桌面端一致 */
@Composable
fun TethrSwitch(checked: Boolean, onChange: (Boolean) -> Unit) {
    val t by animateFloatAsState(if (checked) 1f else 0f, label = "tethr-switch")
    val track = lerp(TethrColors.switchOff, TethrColors.accent, t)

    Box(
        modifier = Modifier
            .size(width = 46.dp, height = 28.dp)
            .clip(RoundedCornerShape(14.dp))
            .background(track)
            .clickable { onChange(!checked) },
        contentAlignment = Alignment.CenterStart
    ) {
        Box(
            Modifier
                .offset(x = (18f * t).dp)
                .padding(3.dp)
                .size(22.dp)
                .clip(CircleShape)
                .background(Color.White)
        )
    }
}

enum class TethrTone { Neutral, Accent, Ok, Warn, Danger }

/** 状态胶囊：圆点 + 文字 */
@Composable
fun TethrChip(text: String, tone: TethrTone = TethrTone.Neutral) {
    val (dot, fg, bg) = when (tone) {
        TethrTone.Accent -> Triple(TethrColors.accent, TethrColors.accent, TethrColors.accent.copy(0.14f))
        TethrTone.Ok -> Triple(TethrColors.ok, TethrColors.ok, TethrColors.ok.copy(0.14f))
        TethrTone.Warn -> Triple(TethrColors.warn, TethrColors.warn, TethrColors.warn.copy(0.14f))
        TethrTone.Danger -> Triple(TethrColors.danger, TethrColors.danger, TethrColors.danger.copy(0.14f))
        TethrTone.Neutral -> Triple(TethrColors.textTri, TethrColors.textSec, Color.White.copy(0.06f))
    }
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(12.dp))
            .background(bg)
            .padding(horizontal = 10.dp, vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Box(Modifier.size(6.dp).clip(CircleShape).background(dot))
        Spacer(Modifier.width(6.dp))
        Text(text, color = fg, fontSize = 11.sp, fontWeight = FontWeight.SemiBold)
    }
}

/** 大标题区（页面顶部） */
@Composable
fun TethrPageHeader(title: String, desc: String, trailing: (@Composable () -> Unit)? = null) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(start = 4.dp, end = 4.dp, bottom = 16.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Column(Modifier.weight(1f)) {
            Text(title, color = TethrColors.textPri, fontSize = 19.sp, fontWeight = FontWeight.Bold)
            Spacer(Modifier.height(2.dp))
            Text(desc, color = TethrColors.textSec, fontSize = 12.sp)
        }
        if (trailing != null) trailing()
    }
}

/** 段落标签（用于步骤列表这种非设置区） */
@Composable
fun TethrSectionLabel(text: String) {
    Text(
        text,
        color = TethrColors.textSec,
        fontSize = 12.sp,
        fontWeight = FontWeight.SemiBold,
        modifier = Modifier.padding(start = 4.dp, bottom = 10.dp)
    )
}
