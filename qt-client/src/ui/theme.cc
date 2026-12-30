#include "ui/theme.hh"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFont>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QStandardPaths>
#include <QStyleFactory>

namespace tl::theme
{
    namespace
    {
        QString chevron(bool up)
        {
            const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            QDir().mkpath(dir);
            const QString path = dir + (up ? "/chevron-up.png" : "/chevron-down.png");
            if (QFile::exists(path))
                return path;

            QPixmap pm(24, 24);
            pm.fill(Qt::transparent);
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(
                QPen(QColor(0x8E, 0x8E, 0x93), 2.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            const QPointF a(6.5, up ? 14.0 : 10.0);
            const QPointF b(12.0, up ? 8.5 : 15.5);
            const QPointF c(17.5, up ? 14.0 : 10.0);
            p.drawPolyline(QPolygonF({a, b, c}));
            p.end();
            pm.save(path, "PNG");
            return path;
        }
    }  // namespace

    QString styleSheet()
    {
        QString qss = QStringLiteral(R"(
/* ═══ 基础（Apple iOS / macOS HIG）═══════════════════════════════ */
QWidget {
    color: #1C1C1E;
    font-size: 13px;
}
QMainWindow, QWidget#root, QStackedWidget, QWidget#pageHost {
    background: #F2F2F7;
}
QWidget#pageContent { background: transparent; }

QLabel { background: transparent; }

/* ═══ 文字层级（SF Pro / 苹方 / 微软雅黑阶梯）════════════════════ */
QLabel#h1        { font-size: 24px; font-weight: 700; letter-spacing: -0.4px; color: #000000; }
QLabel#h2        { font-size: 16px; font-weight: 600; letter-spacing: -0.2px; color: #1C1C1E; }
QLabel#h3        { font-size: 14px; font-weight: 500; color: #1C1C1E; }
QLabel#muted     { color: #636366; font-size: 12px; }
QLabel#caption   { color: #8E8E93; font-size: 12px; font-weight: 500; }
QLabel#value     { font-size: 22px; font-weight: 700; letter-spacing: -0.4px; color: #000000; }
QLabel#unit      { color: #8E8E93; font-size: 12px; font-weight: 500; padding-bottom: 2px; }
QLabel#pageTitle { font-size: 22px; font-weight: 700; letter-spacing: -0.4px; color: #000000; }
QLabel#pageDesc  { color: #636366; font-size: 12px; }
QLabel#groupTitle{ color: #636366; font-size: 12px; font-weight: 600; }
QLabel#groupDesc { color: #8E8E93; font-size: 11px; }
QLabel#mono      { font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
                   font-size: 12px; letter-spacing: 0.4px; }

/* ═══ Inset Grouped 卡片与分组 ══════════════════════════════════ */
QFrame#card {
    background: #FFFFFF;
    border: 1px solid rgba(60, 60, 67, 0.10);
    border-radius: 16px;
}
QFrame#cardFlat {
    background: #FFFFFF;
    border: 1px solid rgba(60, 60, 67, 0.10);
    border-radius: 12px;
}
QFrame#groupBox {
    background: #FFFFFF;
    border: 1px solid rgba(60, 60, 67, 0.10);
    border-radius: 12px;
}
QFrame#sep {
    background: rgba(60, 60, 67, 0.12);
    border: none;
    max-height: 1px;
    min-height: 1px;
}
QWidget#pageHeader {
    background: transparent;
    border-bottom: 1px solid rgba(60, 60, 67, 0.10);
}
QFrame#hintBox {
    background: #EEF5FF;
    border: 1px solid rgba(0, 122, 255, 0.18);
    border-radius: 12px;
}

/* ═══ iOS 按钮系统（Filled / Tinted / Plain / Destructive）══════ */
QPushButton#primary {
    background: #007AFF;
    color: #FFFFFF;
    border: none;
    border-radius: 10px;
    padding: 0 20px;
    min-height: 36px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#primary:hover   { background: #0071EB; }
QPushButton#primary:pressed { background: #0062CC; }
QPushButton#primary:disabled { background: #E5E5EA; color: #8E8E93; }

QPushButton#ghost {
    background: #E8F2FF;
    color: #007AFF;
    border: none;
    border-radius: 10px;
    padding: 0 16px;
    min-height: 34px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#ghost:hover   { background: #DCEBFF; }
QPushButton#ghost:pressed { background: #CCE1FF; }

QPushButton#quiet {
    background: transparent;
    color: #007AFF;
    border: none;
    border-radius: 8px;
    padding: 0 12px;
    min-height: 32px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#quiet:hover   { background: rgba(0, 122, 255, 0.09); }
QPushButton#quiet:pressed { background: rgba(0, 122, 255, 0.16); }

QPushButton#danger {
    background: #FFEBE9;
    color: #FF3B30;
    border: none;
    border-radius: 10px;
    padding: 0 20px;
    min-height: 36px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#danger:hover   { background: #FFDCD9; }
QPushButton#danger:pressed { background: #FFCCC8; }

QPushButton#quietDanger {
    background: transparent;
    color: #FF3B30;
    border: none;
    border-radius: 8px;
    padding: 0 12px;
    min-height: 32px;
    font-size: 13px;
    font-weight: 600;
}
QPushButton#quietDanger:hover   { background: rgba(255, 59, 48, 0.09); }
QPushButton#quietDanger:pressed { background: rgba(255, 59, 48, 0.16); }

QToolButton#iconBtn {
    background: transparent;
    border: none;
    border-radius: 8px;
    padding: 0;
}
QToolButton#iconBtn:hover   { background: rgba(60, 60, 67, 0.06); }
QToolButton#iconBtn:pressed { background: rgba(60, 60, 67, 0.12); }

/* ═══ iOS UISegmentedControl ════════════════════════════════════ */
QWidget#segHost {
    background: #E9E9EE;
    border-radius: 9px;
    border: none;
}
QPushButton#seg {
    background: transparent;
    border: none;
    border-radius: 7px;
    padding: 0 14px;
    min-height: 28px;
    color: #3A3A3C;
    font-size: 12px;
    font-weight: 500;
}
QPushButton#seg:hover:!checked { color: #000000; background: rgba(255, 255, 255, 0.45); }
QPushButton#seg:checked {
    background: #FFFFFF;
    color: #000000;
    font-weight: 600;
}
QPushButton#seg:disabled { color: #AEAEB2; }

/* ═══ 输入控件 ═══════════════════════════════════════════════════ */
QLineEdit, QComboBox, QSpinBox {
    background: #F2F2F7;
    border: 1px solid rgba(60, 60, 67, 0.12);
    border-radius: 9px;
    padding: 0 11px;
    min-height: 32px;
    selection-background-color: #007AFF;
    selection-color: #FFFFFF;
}
QLineEdit:hover, QComboBox:hover, QSpinBox:hover { border-color: rgba(60, 60, 67, 0.24); }
QLineEdit:focus, QComboBox:focus, QSpinBox:focus {
    background: #FFFFFF;
    border: 1.5px solid #007AFF;
}
QLineEdit:read-only { color: #3A3A3C; }
QLineEdit#psk {
    font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
    font-size: 12px;
    letter-spacing: 0.6px;
    padding: 0 12px;
}
QComboBox { padding-right: 26px; }
QComboBox::drop-down {
    subcontrol-origin: padding;
    subcontrol-position: center right;
    width: 24px;
    border: none;
    background: transparent;
}
QComboBox::down-arrow {
    image: url("@CHEVRON_DOWN@");
    width: 12px;
    height: 12px;
}
QComboBox QAbstractItemView {
    background: #FFFFFF;
    border: 1px solid rgba(60, 60, 67, 0.14);
    border-radius: 10px;
    padding: 4px;
    selection-background-color: #E8F2FF;
    selection-color: #007AFF;
    outline: none;
}
QSpinBox { padding-right: 24px; }
QSpinBox::up-button {
    subcontrol-origin: border;
    subcontrol-position: top right;
    width: 18px;
    height: 15px;
    margin: 4px 5px 0 0;
    border: none;
    background: transparent;
}
QSpinBox::down-button {
    subcontrol-origin: border;
    subcontrol-position: bottom right;
    width: 18px;
    height: 15px;
    margin: 0 5px 4px 0;
    border: none;
    background: transparent;
}
QSpinBox::up-arrow   { image: url("@CHEVRON_UP@");   width: 10px; height: 10px; }
QSpinBox::down-arrow { image: url("@CHEVRON_DOWN@"); width: 10px; height: 10px; }

QSlider { background: transparent; }
QSlider::groove:horizontal {
    height: 4px;
    background: #E5E5EA;
    border-radius: 2px;
}
QSlider::sub-page:horizontal {
    background: #007AFF;
    border-radius: 2px;
}
QSlider::handle:horizontal {
    width: 18px; height: 18px;
    margin: -7px 0;
    border-radius: 9px;
    background: #FFFFFF;
    border: 1px solid rgba(60, 60, 67, 0.22);
}
QSlider::handle:horizontal:hover { border-color: #007AFF; }

QCheckBox { spacing: 8px; }

/* ═══ 日志（iOS Dark Console）═══════════════════════════════════ */
QPlainTextEdit#log {
    background: #1C1C1E;
    color: #E5E5EA;
    border: 1px solid #2C2C2E;
    border-radius: 12px;
    padding: 12px 14px;
    font-family: "SF Mono", "Cascadia Mono", "JetBrains Mono", "Consolas", monospace;
    font-size: 11px;
    selection-background-color: #0A84FF;
}

QScrollBar:vertical { background: transparent; width: 8px; margin: 2px; }
QScrollBar::handle:vertical {
    background: rgba(60, 60, 67, 0.24);
    border-radius: 3px;
    min-height: 28px;
}
QScrollBar::handle:vertical:hover { background: rgba(60, 60, 67, 0.40); }
QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }
QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
QScrollArea { border: none; }

/* ═══ 左侧导航栏（iPadOS / macOS Sidebar）═══════════════════════ */
QWidget#navRail {
    background: #F9F9FB;
    border-right: 1px solid rgba(60, 60, 67, 0.10);
}
QToolButton#navItem {
    background: transparent;
    border: none;
    border-radius: 10px;
    padding: 0;
    color: #636366;
    font-size: 11px;
    font-weight: 500;
}
QToolButton#navItem:hover { background: rgba(60, 60, 67, 0.05); }
QToolButton#navItem:checked {
    background: rgba(0, 122, 255, 0.12);
    color: #007AFF;
    font-weight: 600;
}

QWidget#navHost { background: transparent; }
QToolButton#navWide {
    background: transparent;
    border: none;
    border-radius: 10px;
    padding: 0 12px;
    text-align: left;
    color: #1C1C1E;
    font-size: 13px;
    font-weight: 500;
}
QToolButton#navWide:hover { background: rgba(60, 60, 67, 0.05); }
QToolButton#navWide:checked {
    background: rgba(0, 122, 255, 0.12);
    color: #007AFF;
    font-weight: 600;
}

/* ═══ 底栏 ═══════════════════════════════════════════════════════ */
QWidget#statusBar {
    background: #F9F9FB;
    border-top: 1px solid rgba(60, 60, 67, 0.10);
}
QLabel#statusText { color: #8E8E93; font-size: 11px; }

QToolTip {
    background: #1C1C1E;
    color: #FFFFFF;
    border: none;
    border-radius: 8px;
    padding: 6px 10px;
    font-size: 12px;
}
)");

        qss.replace(QStringLiteral("@CHEVRON_DOWN@"), chevron(false));
        qss.replace(QStringLiteral("@CHEVRON_UP@"), chevron(true));
        return qss;
    }

    void apply(QApplication &app)
    {
        app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));

        QPalette p;
        p.setColor(QPalette::Window, color::bg);
        p.setColor(QPalette::Base, color::surface);
        p.setColor(QPalette::Text, color::textPrimary);
        p.setColor(QPalette::WindowText, color::textPrimary);
        p.setColor(QPalette::ButtonText, color::textPrimary);
        p.setColor(QPalette::Highlight, color::accent);
        p.setColor(QPalette::HighlightedText, Qt::white);
        p.setColor(QPalette::Disabled, QPalette::Text, color::textThird);
        p.setColor(QPalette::Disabled, QPalette::WindowText, color::textThird);
        app.setPalette(p);

        // 跨平台无衬线中英混排字体栈：彻底杜绝 Windows 回落宋体（SimSun）
        QFont f;
#ifdef _WIN32
        f.setFamilies({
            QStringLiteral("Segoe UI Variable Text"),
            QStringLiteral("Microsoft YaHei UI"),
            QStringLiteral("PingFang SC"),
            QStringLiteral("Segoe UI"),
            QStringLiteral("Noto Sans CJK SC"),
        });
#else
        f.setFamilies({
            QStringLiteral("SF Pro Text"),
            QStringLiteral("PingFang SC"),
            QStringLiteral("Inter"),
            QStringLiteral("Noto Sans CJK SC"),
            QStringLiteral("Source Han Sans SC"),
            QStringLiteral("Microsoft YaHei UI"),
        });
#endif
        f.setPointSizeF(10.0);
        f.setStyleStrategy(QFont::PreferAntialias);
        app.setFont(f);

        app.setStyleSheet(styleSheet());
    }
}  // namespace tl::theme
