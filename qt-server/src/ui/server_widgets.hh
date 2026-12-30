#pragma once

#include <QAbstractButton>
#include <QColor>
#include <QFrame>
#include <QPixmap>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVector>

class QEnterEvent;
class QHBoxLayout;
class QLabel;
class QPaintEvent;
class QPainter;
class QVBoxLayout;

namespace tl::ui
{
    enum class Icon
    {
        None,
        Overview,
        Display,
        Input,
        Key,
        Pulse,
        Refresh,
        Copy,
        Play,
        Stop,
        ChevronRight,
        Check,
    };

    void paintIcon(QPainter &p, Icon icon, const QRectF &box, const QColor &color,
                   qreal stroke = 1.7);
    QPixmap iconPixmap(Icon icon, int size, const QColor &color, qreal stroke = 1.7);

    /**
     * 侧栏导航项 —— 对齐 Android ConnectionScreen_Teth 的 NavItem：
     * 纯文字、10px 圆角浅蓝选态、无厚重指示条。
     */
    class NavButton : public QAbstractButton
    {
        Q_OBJECT
    public:
        NavButton(Icon icon, const QString &label, QWidget *parent = nullptr);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;
        void enterEvent(QEnterEvent *) override;
        void leaveEvent(QEvent *) override;

    private:
        QString label_;
        qreal sel_ = 0.0;
        bool hover_ = false;
    };

    /** 分组（TethGroup + AdwPreferencesGroup）：标题在卡上方，说明在卡下方 */
    class Group : public QWidget
    {
        Q_OBJECT
    public:
        Group(const QString &title = {}, const QString &desc = {}, QWidget *parent = nullptr);

        QVBoxLayout *box() const { return box_; }
        void addRow(QWidget *row);
        void addWidget(QWidget *w);

        void setTitle(const QString &title);
        void setDesc(const QString &desc);
        void setHeaderSuffix(QWidget *w);

    private:
        QVBoxLayout *box_ = nullptr;
        QLabel *title_ = nullptr;
        QLabel *desc_ = nullptr;
        class QHBoxLayout *headRow_ = nullptr;
        QWidget *headHost_ = nullptr;
        int rowCount_ = 0;
    };

    /** 行（TethRow / AdwSwitchRow）：标题 14px 常规字重 + 12px 副标题，右侧控件 */
    class ActionRow : public QFrame
    {
        Q_OBJECT
    public:
        ActionRow(const QString &title, const QString &subtitle = {},
                  QWidget *trailing = nullptr, Icon icon = Icon::None,
                  QWidget *parent = nullptr);

        void setTitle(const QString &text);
        void setSubtitle(const QString &text);
        int sepInset() const { return icon_ != Icon::None ? 48 : 16; }

    private:
        QLabel *title_ = nullptr;
        QLabel *sub_ = nullptr;
        Icon icon_ = Icon::None;
    };

    /** 状态胶囊（TethChip）：圆角 999 浅底彩色文字 */
    class Chip : public QFrame
    {
        Q_OBJECT
    public:
        enum class Tone
        {
            Neutral,
            Accent,
            Ok,
            Warn,
            Danger
        };

        Chip(const QString &text = {}, Tone tone = Tone::Neutral, QWidget *parent = nullptr);
        void setText(const QString &text);
        void setTone(Tone tone);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        Tone tone_;
        QString text_;
    };

    /** 开关（TethSwitch）：46×28 胶囊滑轨，开启为绿色，白钮过渡 */
    class Switch : public QAbstractButton
    {
        Q_OBJECT
    public:
        explicit Switch(QWidget *parent = nullptr);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        qreal pos_ = 0.0;
    };

    /**
     * 下拉选择胶囊（TethSelectRow 的右侧胶囊 / AdwComboRow）：
     * surfaceAlt 浅底圆角 8px，左侧当前值文字 + 右侧上下双箭头，点击弹出圆角菜单。
     * 接口对齐 QComboBox 子集，可直接配 QSignalBlocker 使用。
     */
    class SelectBox : public QAbstractButton
    {
        Q_OBJECT
    public:
        explicit SelectBox(QWidget *parent = nullptr);
        void addItems(const QStringList &items);
        void addItem(const QString &item);
        void setCurrentIndex(int index);
        int currentIndex() const { return current_; }
        QString currentText() const;
        QSize sizeHint() const override;

    signals:
        void currentIndexChanged(int index);

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        void openMenu();

        QStringList items_;
        int current_ = 0;
    };

    /** 统计小卡（QSS 驱动 surface/hairline，自动适配浅暗色） */
    class StatTile : public QFrame
    {
        Q_OBJECT
    public:
        StatTile(const QString &caption, const QString &unit = {}, QWidget *parent = nullptr);
        void setValue(const QString &value);
        void setCaption(const QString &text);

    private:
        QLabel *value_ = nullptr;
        QLabel *unit_ = nullptr;
        QLabel *caption_ = nullptr;
    };
}  // namespace tl::ui
