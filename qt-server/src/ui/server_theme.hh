#pragma once

#include <QColor>
#include <QString>

class QApplication;

namespace tl::sui
{
    /**
     * qt-server 专用视觉令牌。
     * 结构与色板对齐：
     * - 本项目 Android 客户端 ConnectionScreen_Teth（TethUI.kt / TethrDesign.kt）
     * - user-liquid-glass 的 Blur my Shell 设置 app（Libadwaita AdwPreferencesWindow）
     * 与 qt-client 的 iOS 主题完全解耦，改这里不会影响桌面客户端。
     */
    struct Palette
    {
        bool dark = false;
        QColor windowBg;
        QColor sidebarBg;
        QColor surface;     // 卡片 / 输入框激活面
        QColor surfaceAlt;  // 下拉胶囊 / 分段容器 / 弱填充
        QColor surfaceHi;   // 分段选中浮起 / 悬停

        QColor textPrimary;
        QColor textSecond;
        QColor textThird;
        QColor divider;   // 左缩内部分隔线
        QColor hairline;  // 卡片外细描边

        QColor accent;  // 主强调色（suggested-action / 选中文字）
        QColor accentHover;
        QColor accentSoft;  // 浅 tint 选中底

        QColor ok;
        QColor okFg;  // Chip 文字色（暗色下需更亮保证可读）
        QColor okSoft;
        QColor warnFg;
        QColor warnSoft;
        QColor danger;
        QColor dangerSoft;

        QColor switchOff;
        QColor logBg;
        QColor logFg;
        QColor logBorder;
    };

    [[nodiscard]] const Palette &pal() noexcept;
    [[nodiscard]] bool isDark() noexcept;

    void apply(QApplication &app, bool dark);
    /**
     * 按持久化皮肤模式应用：默认浅色（浅蓝底+粉红强调），`"dark"` 为深色，`"system"` 跟随系统；
     * 环境变量 `TETHRLINK_QT_SCHEME=light|dark` 优先（便于测试截图）。
     */
    void applySaved(QApplication &app);
    /** 返回当前持久化模式（light / dark / system）。 */
    [[nodiscard]] QString savedMode();
    void saveMode(const QString &mode);
    [[nodiscard]] QString styleSheet(const Palette &p);
    [[nodiscard]] QColor lerpColor(const QColor &a, const QColor &b, qreal t) noexcept;
}  // namespace tl::sui
