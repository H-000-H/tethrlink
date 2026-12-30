#pragma once

#include <QColor>
#include <QString>

class QApplication;

namespace tl::theme
{
    // Apple iOS / iPadOS / macOS HIG 色板：
    //   · systemGroupedBackground (#F2F2F7) + 纯白 Inset Grouped 卡片 (#FFFFFF)
    //   · 极细低对比分割线 + Apple 系统功能色（蓝 #007AFF / 绿 #34C759 / 橙 #FF9500 / 红 #FF3B30）
    namespace color
    {
        inline const QColor bg{0xF2, 0xF2, 0xF7};
        inline const QColor bgDeep{0xE5, 0xE5, 0xEA};
        inline const QColor surface{0xFF, 0xFF, 0xFF};
        inline const QColor surfaceAlt{0xF2, 0xF2, 0xF7};
        inline const QColor textPrimary{0x1C, 0x1C, 0x1E};
        inline const QColor textSecond{0x63, 0x63, 0x66};
        inline const QColor textThird{0x8E, 0x8E, 0x93};
        inline const QColor divider{0xE5, 0xE5, 0xEA};
        inline const QColor hairline{0xDC, 0xDC, 0xE1};
        inline const QColor accent{0x00, 0x7A, 0xFF};      // Apple System Blue
        inline const QColor accent2{0x0A, 0x84, 0xFF};     // Vibrant Blue
        inline const QColor accentSoft{0xE8, 0xF2, 0xFF};  // 10% Blue Tint
        inline const QColor danger{0xFF, 0x3B, 0x30};      // Apple System Red
        inline const QColor dangerSoft{0xFF, 0xEB, 0xE9};
        inline const QColor ok{0x34, 0xC7, 0x59};          // Apple System Green
        inline const QColor warn{0xFF, 0x95, 0x00};        // Apple System Orange
    }  // namespace color

    namespace radius
    {
        inline constexpr int card = 16;
        inline constexpr int group = 12;
        inline constexpr int field = 10;
        inline constexpr int pill = 999;
    }  // namespace radius

    namespace space
    {
        inline constexpr int page = 28;          // 内容区左右留白
        inline constexpr int section = 22;       // 组与组之间
        inline constexpr int row = 13;           // 行内上下留白
        inline constexpr int contentMax = 960;   // 设置页内容最大宽度
    }  // namespace space

    void apply(QApplication &app);
    QString styleSheet();
}  // namespace tl::theme
