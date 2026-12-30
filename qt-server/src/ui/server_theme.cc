#include "ui/server_theme.hh"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFont>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QSettings>
#include <QStandardPaths>
#include <QStyleFactory>
#include <QStyleHints>
#include <QWidget>

namespace tl::sui
{
    namespace
    {
        Palette g_pal;

        QColor rgba(int r, int g, int b, int a)
        {
            return QColor(r, g, b, a);
        }

        QString chevronPath(bool dark, bool up)
        {
            const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            QDir().mkpath(dir);
            const QString file = dir
                               + QStringLiteral("/sui-chevron-%1-%2.png")
                                     .arg(dark ? QStringLiteral("dark") : QStringLiteral("light"),
                                          up ? QStringLiteral("up") : QStringLiteral("down"));
            QPixmap pm(24, 24);
            pm.fill(Qt::transparent);
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing, true);
            const QColor col = dark ? QColor(0x99, 0x99, 0xA3) : QColor(0x8E, 0x8E, 0x93);
            p.setPen(QPen(col, 2.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            const QPointF a(6.5, up ? 14.0 : 10.0);
            const QPointF b(12.0, up ? 8.5 : 15.5);
            const QPointF c(17.5, up ? 14.0 : 10.0);
            p.drawPolyline(QPolygonF({a, b, c}));
            p.end();
            pm.save(file, "PNG");
            return QString(file).replace(QLatin1Char('\\'), QLatin1Char('/'));
        }

        // 浅色皮肤：浅蓝底 + 粉红强调色（其他色同色系协调）
        Palette lightPalette()
        {
            Palette p;
            p.dark = false;
            p.windowBg = QColor(0xE8, 0xF1, 0xFC);    // 浅蓝底
            p.sidebarBg = QColor(0xD9, 0xE8, 0xFA);   // 稍深一档的浅蓝侧栏
            p.surface = QColor(0xFF, 0xFF, 0xFF);     // 纯白卡片（在浅蓝底上清爽浮起）
            p.surfaceAlt = QColor(0xED, 0xF4, 0xFE);  // 下拉胶囊 / 滑轨浅蓝填充
            p.surfaceHi = QColor(0xE2, 0xED, 0xFC);   // 悬停浅蓝

            p.textPrimary = QColor(0x1E, 0x2C, 0x40);   // 深藏青正文（比纯黑柔和）
            p.textSecond = QColor(0x4F, 0x63, 0x7D);    // 蓝灰副标题
            p.textThird = QColor(0x85, 0x98, 0xB2);     // 浅蓝灰注释
            p.divider = rgba(0x38, 0x62, 0x96, 0x24);   // 蓝色系分隔线
            p.hairline = rgba(0x38, 0x62, 0x96, 0x1A);  // 浅蓝卡片细边

            p.accent = QColor(0xE2, 0x50, 0x8A);          // 粉红强调色
            p.accentHover = QColor(0xD1, 0x3E, 0x7A);     // 深一档粉红（hover/pressed）
            p.accentSoft = rgba(0xE2, 0x50, 0x8A, 0x21);  // 浅粉选态底（侧栏选中项粉底+粉字）

            p.ok = QColor(0x2F, 0xB6, 0x7C);  // 薄荷绿开关轨（配粉红更清新）
            p.okFg = QColor(0x1E, 0x8E, 0x5A);
            p.okSoft = rgba(0x2F, 0xB6, 0x7C, 0x24);
            p.warnFg = QColor(0xB5, 0x6A, 0x00);
            p.warnSoft = rgba(0xF0, 0xA3, 0x2E, 0x2E);
            p.danger = QColor(0xE0, 0x46, 0x5E);  // 珊瑚红
            p.dangerSoft = rgba(0xE0, 0x46, 0x5E, 0x1F);

            p.switchOff = QColor(0xCF, 0xE0, 0xF5);  // 浅蓝开关关轨
            p.logBg = QColor(0x16, 0x24, 0x3A);      // 深藏青控制台，呼应文字色
            p.logFg = QColor(0xDC, 0xEB, 0xFF);
            p.logBorder = QColor(0x24, 0x3A, 0x5A);
            return p;
        }

        Palette darkPalette()
        {
            // 同构暗色版（与 Android TethrDesign.kt 深色卡片层级一致）
            Palette p;
            p.dark = true;
            p.windowBg = QColor(0x1B, 0x1B, 0x22);
            p.sidebarBg = QColor(0x14, 0x14, 0x1F);
            p.surface = QColor(0x24, 0x24, 0x33);
            p.surfaceAlt = QColor(0x2B, 0x2B, 0x3A);
            p.surfaceHi = QColor(0x32, 0x32, 0x48);

            p.textPrimary = QColor(0xF2, 0xF3, 0xF7);
            p.textSecond = QColor(0x9A, 0x9F, 0xB0);
            p.textThird = QColor(0x74, 0x79, 0x8A);
            p.divider = rgba(0xFF, 0xFF, 0xFF, 0x14);
            p.hairline = rgba(0xFF, 0xFF, 0xFF, 0x12);

            p.accent = QColor(0x3B, 0x9B, 0xFF);
            p.accentHover = QColor(0x55, 0xAA, 0xFF);
            p.accentSoft = rgba(0x3B, 0x9B, 0xFF, 0x26);

            p.ok = QColor(0x12, 0xB8, 0x6B);
            p.okFg = QColor(0x4A, 0xDE, 0x80);
            p.okSoft = rgba(0x18, 0xC9, 0x6E, 0x24);
            p.warnFg = QColor(0xF0, 0xA3, 0x2E);
            p.warnSoft = rgba(0xF0, 0xA3, 0x2E, 0x22);
            p.danger = QColor(0xFF, 0x6B, 0x6E);
            p.dangerSoft = rgba(0xFF, 0x6B, 0x6E, 0x22);

            p.switchOff = QColor(0x33, 0x37, 0x4A);
            p.logBg = QColor(0x11, 0x11, 0x18);
            p.logFg = QColor(0xD6, 0xD8, 0xE2);
            p.logBorder = QColor(0x2A, 0x2A, 0x3C);
            return p;
        }
    }  // namespace

    const Palette &pal() noexcept
    {
        static const Palette init = lightPalette();
        if (g_pal.windowBg.isValid() == false)
            return init;
        return g_pal;
    }

    bool isDark() noexcept
    {
        return pal().dark;
    }

    QColor lerpColor(const QColor &a, const QColor &b, qreal t) noexcept
    {
        const qreal k = qBound(0.0, t, 1.0);
        return QColor(static_cast<int>(a.red() + (b.red() - a.red()) * k),
                      static_cast<int>(a.green() + (b.green() - a.green()) * k),
                      static_cast<int>(a.blue() + (b.blue() - a.blue()) * k),
                      static_cast<int>(a.alpha() + (b.alpha() - a.alpha()) * k));
    }

    QString styleSheet(const Palette &p)
    {
        QString qss = QStringLiteral(R"(
QWidget {
    color: @TEXT_PRI@;
    font-size: 13px;
}
QMainWindow, QWidget#root, QWidget#contentHost, QStackedWidget {
    background: @BG@;
}
QWidget#pageContent, QWidget#pageHost {
    background: transparent;
}
QLabel {
    background: transparent;
}

/* ── 文字阶梯（对齐 Android TethUI.kt）────────────────────────── */
QLabel#pageTitle   { font-size: 26px; font-weight: 700; color: @TEXT_PRI@; letter-spacing: -0.4px; }
QLabel#pageDesc    { font-size: 12px; color: @TEXT_SEC@; }
QLabel#brandTitle  { font-size: 20px; font-weight: 700; color: @TEXT_PRI@; letter-spacing: -0.4px; }
QLabel#heroTitle   { font-size: 20px; font-weight: 700; color: @TEXT_PRI@; letter-spacing: -0.3px; }
QLabel#heroDetail  { font-size: 13px; color: @TEXT_SEC@; }
QLabel#h2         { font-size: 15px; font-weight: 600; color: @TEXT_PRI@; }
QLabel#h3         { font-size: 14px; font-weight: 400; color: @TEXT_PRI@; }
QLabel#muted      { font-size: 12px; color: @TEXT_SEC@; }
QLabel#caption    { font-size: 12px; color: @TEXT_TRI@; }
QLabel#statCaption{ font-size: 12px; font-weight: 500; color: @TEXT_SEC@; }
QLabel#value      { font-size: 22px; font-weight: 700; color: @TEXT_PRI@; letter-spacing: -0.4px; }
QLabel#unit       { font-size: 12px; font-weight: 500; color: @TEXT_TRI@; }
QLabel#groupTitle { font-size: 13px; font-weight: 500; color: @TEXT_SEC@; }
QLabel#groupFoot  { font-size: 12px; color: @TEXT_TRI@; }
QLabel#mono       { font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
                    font-size: 13px; color: @TEXT_PRI@; font-weight: 500; }

/* ── 卡片与分组（TethCard / AdwPreferencesGroup）──────────────── */
QFrame#heroBox {
    background: @SURF@;
    border: 1px solid @HAIR@;
    border-radius: 16px;
}
QFrame#groupBox, QFrame#cardFlat, QFrame#statTile {
    background: @SURF@;
    border: 1px solid @HAIR@;
    border-radius: 12px;
}
QFrame#sep {
    background: @DIV@;
    border: none;
    max-height: 1px;
    min-height: 1px;
}
QFrame#hintBox {
    background: @SURF_ALT@;
    border: none;
    border-radius: 12px;
}

/* ── 按钮（TethButton：Filled / Tinted / Plain）───────────────── */
QPushButton {
    outline: none;
}
QPushButton#primary {
    background: @ACCENT@;
    color: #FFFFFF;
    border: none;
    border-radius: 10px;
    padding: 0 18px;
    min-height: 36px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#primary:hover   { background: @ACCENT_HOV@; }
QPushButton#primary:pressed { background: @ACCENT_HOV@; }
QPushButton#primary:disabled { background: @SURF_ALT@; color: @TEXT_TRI@; }

QPushButton#ghost {
    background: @ACC_SOFT@;
    color: @ACCENT@;
    border: none;
    border-radius: 10px;
    padding: 0 14px;
    min-height: 32px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#ghost:hover { background: @SURF_HI@; }

QPushButton#quiet {
    background: transparent;
    color: @ACCENT@;
    border: none;
    border-radius: 8px;
    padding: 0 10px;
    min-height: 30px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#quiet:hover { background: @ACC_SOFT@; }

QPushButton#danger {
    background: @DANG_SOFT@;
    color: @DANGER@;
    border: none;
    border-radius: 10px;
    padding: 0 18px;
    min-height: 36px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#danger:hover { background: @DANG_SOFT@; }

QPushButton#quietDanger {
    background: @DANG_SOFT@;
    color: @DANGER@;
    border: none;
    border-radius: 8px;
    padding: 0 12px;
    min-height: 32px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#quietDanger:hover { background: @DANG_SOFT@; }

/* ── 输入控件 ─────────────────────────────────────────────────── */
QLineEdit, QSpinBox {
    background: @SURF_ALT@;
    border: 1px solid @HAIR@;
    border-radius: 8px;
    padding: 0 11px;
    min-height: 32px;
    color: @TEXT_PRI@;
    selection-background-color: @ACCENT@;
    selection-color: #FFFFFF;
}
QLineEdit:hover, QSpinBox:hover { border-color: @TEXT_TRI@; }
QLineEdit:focus, QSpinBox:focus { border: 1px solid @ACCENT@; background: @SURF@; }
QLineEdit:read-only { color: @TEXT_PRI@; }
QLineEdit#psk {
    font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
    font-size: 12px;
    letter-spacing: 0.5px;
}
QSpinBox { padding-right: 22px; }
QSpinBox::up-button {
    subcontrol-origin: border; subcontrol-position: top right;
    width: 18px; height: 15px; margin: 3px 4px 0 0; border: none; background: transparent;
}
QSpinBox::down-button {
    subcontrol-origin: border; subcontrol-position: bottom right;
    width: 18px; height: 15px; margin: 0 4px 3px 0; border: none; background: transparent;
}
QSpinBox::up-arrow   { image: url("@CHEV_UP@");   width: 9px; height: 9px; }
QSpinBox::down-arrow { image: url("@CHEV_DOWN@"); width: 9px; height: 9px; }

QSlider { background: transparent; }
QSlider::groove:horizontal { height: 4px; background: @SURF_ALT@; border-radius: 2px; }
QSlider::sub-page:horizontal { background: @ACCENT@; border-radius: 2px; }
QSlider::handle:horizontal {
    width: 18px; height: 18px; margin: -7px 0; border-radius: 9px;
    background: #FFFFFF; border: 1px solid @HAIR@;
}
QSlider::handle:horizontal:hover { border: 1px solid @ACCENT@; }

/* ── 日志控制台 ───────────────────────────────────────────────── */
QPlainTextEdit#log {
    background: @LOG_BG@;
    color: @LOG_FG@;
    border: 1px solid @LOG_BD@;
    border-radius: 10px;
    padding: 10px 12px;
    font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
    font-size: 12px;
    selection-background-color: @ACCENT@;
    selection-color: #FFFFFF;
}

/* ── 下拉弹出菜单（TethSelectRow 的 DropdownMenu）────────────── */
QMenu {
    background: @SURF@;
    border: 1px solid @HAIR@;
    border-radius: 10px;
    padding: 6px;
}
QMenu::item {
    color: @TEXT_PRI@;
    font-size: 13px;
    padding: 7px 16px 7px 12px;
    border-radius: 7px;
    min-width: 110px;
}
QMenu::item:selected {
    background: @ACC_SOFT@;
    color: @ACCENT@;
}

/* ── 侧栏与滚动区 ─────────────────────────────────────────────── */
QWidget#sidebar {
    background: @SIDE_BG@;
    border-right: 1px solid @DIV@;
}
QScrollArea { border: none; background: transparent; }
QScrollBar:vertical { background: transparent; width: 8px; margin: 2px; }
QScrollBar::handle:vertical { background: rgba(127, 127, 127, 0.30); border-radius: 3px; min-height: 28px; }
QScrollBar::handle:vertical:hover { background: rgba(127, 127, 127, 0.50); }
QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }
QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }

QToolTip {
    background: @SURF@;
    color: @TEXT_PRI@;
    border: 1px solid @HAIR@;
    border-radius: 8px;
    padding: 6px 10px;
    font-size: 12px;
}
)");
        qss.replace(QStringLiteral("@BG@"), p.windowBg.name());
        qss.replace(QStringLiteral("@SIDE_BG@"), p.sidebarBg.name());
        qss.replace(QStringLiteral("@SURF@"), p.surface.name());
        qss.replace(QStringLiteral("@SURF_ALT@"), p.surfaceAlt.name());
        qss.replace(QStringLiteral("@SURF_HI@"), p.surfaceHi.name());
        qss.replace(QStringLiteral("@TEXT_PRI@"), p.textPrimary.name());
        qss.replace(QStringLiteral("@TEXT_SEC@"), p.textSecond.name());
        qss.replace(QStringLiteral("@TEXT_TRI@"), p.textThird.name());
        auto qssCol = [](const QColor &c) {
            return QStringLiteral("rgba(%1,%2,%3,%4)")
                .arg(c.red())
                .arg(c.green())
                .arg(c.blue())
                .arg(c.alpha());
        };
        qss.replace(QStringLiteral("@DIV@"), qssCol(p.divider));
        qss.replace(QStringLiteral("@HAIR@"), qssCol(p.hairline));
        qss.replace(QStringLiteral("@ACCENT_HOV@"), p.accentHover.name());
        qss.replace(QStringLiteral("@ACC_SOFT@"), qssCol(p.accentSoft));
        qss.replace(QStringLiteral("@ACCENT@"), p.accent.name());
        qss.replace(QStringLiteral("@DANG_SOFT@"), qssCol(p.dangerSoft));
        qss.replace(QStringLiteral("@DANGER@"), p.danger.name());
        qss.replace(QStringLiteral("@LOG_BG@"), p.logBg.name());
        qss.replace(QStringLiteral("@LOG_FG@"), p.logFg.name());
        qss.replace(QStringLiteral("@LOG_BD@"), p.logBorder.name());
        qss.replace(QStringLiteral("@CHEV_UP@"), chevronPath(p.dark, true));
        qss.replace(QStringLiteral("@CHEV_DOWN@"), chevronPath(p.dark, false));
        return qss;
    }

    void apply(QApplication &app, bool dark)
    {
        g_pal = dark ? darkPalette() : lightPalette();
        app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));

        QPalette p;
        p.setColor(QPalette::Window, g_pal.windowBg);
        p.setColor(QPalette::Base, g_pal.surface);
        p.setColor(QPalette::AlternateBase, g_pal.surfaceAlt);
        p.setColor(QPalette::Text, g_pal.textPrimary);
        p.setColor(QPalette::WindowText, g_pal.textPrimary);
        p.setColor(QPalette::Button, g_pal.surfaceAlt);
        p.setColor(QPalette::ButtonText, g_pal.textPrimary);
        p.setColor(QPalette::Highlight, g_pal.accent);
        p.setColor(QPalette::HighlightedText, Qt::white);
        p.setColor(QPalette::Disabled, QPalette::Text, g_pal.textThird);
        p.setColor(QPalette::Disabled, QPalette::WindowText, g_pal.textThird);
        app.setPalette(p);

        QFont f;
#ifdef _WIN32
        f.setFamilies({QStringLiteral("Segoe UI Variable Text"), QStringLiteral("Segoe UI"),
                       QStringLiteral("Microsoft YaHei UI"), QStringLiteral("PingFang SC")});
#else
        f.setFamilies({QStringLiteral("Inter"), QStringLiteral("SF Pro Text"),
                       QStringLiteral("Noto Sans CJK SC"), QStringLiteral("PingFang SC"),
                       QStringLiteral("Source Han Sans SC"), QStringLiteral("Microsoft YaHei UI")});
#endif
        f.setPointSizeF(10.0);
        f.setStyleStrategy(QFont::PreferAntialias);
        app.setFont(f);

        app.setStyleSheet(styleSheet(g_pal));

        for (QWidget *w : app.allWidgets())
            w->update();
    }

    QString savedMode()
    {
        const QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
        return s.value(QStringLiteral("ui/themeMode"), QStringLiteral("light")).toString();
    }

    void saveMode(const QString &mode)
    {
        QSettings s(QStringLiteral("tethrlink"), QStringLiteral("qt-server"));
        s.setValue(QStringLiteral("ui/themeMode"), mode);
    }

    void applySaved(QApplication &app)
    {
        const QByteArray forced = qgetenv("TETHRLINK_QT_SCHEME").toLower();
        if (forced == "dark")
        {
            apply(app, true);
            return;
        }
        if (forced == "light")
        {
            apply(app, false);
            return;
        }
        const QString mode = savedMode();
        if (mode == QStringLiteral("dark"))
        {
            apply(app, true);
            return;
        }
        if (mode == QStringLiteral("system"))
        {
            apply(app, app.styleHints()->colorScheme() == Qt::ColorScheme::Dark);
            return;
        }
        apply(app, false);
    }
}  // namespace tl::sui
