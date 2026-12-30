#pragma once

#include <QAbstractButton>
#include <QColor>
#include <QFrame>
#include <QString>
#include <QToolButton>
#include <QVector>

class QHBoxLayout;
class QLabel;
class QVBoxLayout;
class QPainter;
class QPaintEvent;
class QVariantAnimation;

namespace tl::ui
{
    // ── 图标：全部用 QPainterPath 画，不依赖任何图标资源 ────────────────────
    enum class Icon
    {
        None,
        Overview,  // 概览：四宫格
        Display,   // 画面：显示器
        Input,     // 输入：指针
        Key,       // 配对：密钥
        Pulse,     // 诊断：波形
        Refresh,
        Copy,
        Play,
        Stop,
        ChevronRight,
        Check,
    };

    /** / 把图标描到任意 QRectF 里（用于自绘控件内部） */
    void paintIcon(QPainter &p, Icon icon, const QRectF &box, const QColor &color,
                   qreal stroke = 1.7);
    /** / 生成 QIcon 用的位图（已按 devicePixelRatio 放大，避免模糊） */
    QPixmap iconPixmap(Icon icon, int size, const QColor &color, qreal stroke = 1.7);

    // ── 左侧主导航项：图标 + 小字，选中白色胶囊，切换有过渡 ─────────────────
    class NavButton : public QAbstractButton
    {
        Q_OBJECT
    public:
        explicit NavButton(Icon icon, const QString &label, QWidget *parent = nullptr);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;
        void enterEvent(QEnterEvent *) override;
        void leaveEvent(QEvent *) override;

    private:
        Icon icon_;
        QString label_;
        qreal sel_ = 0.0;  // 0 = 未选中，1 = 选中
        bool hover_ = false;
    };

    // ── 卡片 ────────────────────────────────────────────────────────────────
    // / 圆角卡片：白底 + 一档描边 + 一层很淡的投影（只有 hero 用投影）
    class Card : public QFrame
    {
        Q_OBJECT
    public:
        explicit Card(const QString &title = {}, QWidget *parent = nullptr);
        QVBoxLayout *body() const { return body_; }
        QLabel *titleLabel() const { return title_; }

    private:
        QVBoxLayout *body_ = nullptr;
        QLabel *title_ = nullptr;
    };

    // / 概览页的主卡：白底 + 两团很低透明度的主色晕，避免大块纯白显得空
    class HeroCard : public QFrame
    {
        Q_OBJECT
    public:
        explicit HeroCard(QWidget *parent = nullptr);
        QVBoxLayout *body() const { return body_; }

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        QVBoxLayout *body_ = nullptr;
    };

    // ── 设置分组：标题在卡片外，行之间一条内缩分隔线（AdwPreferencesGroup）──
    class Group : public QWidget
    {
        Q_OBJECT
    public:
        explicit Group(const QString &title = {}, const QString &desc = {},
                       QWidget *parent = nullptr);

        QVBoxLayout *box() const { return box_; }
        // / 追加一行，自动在行之间插分隔线
        void addRow(QWidget *row);
        // / 追加一块自定义内容（无分隔线、无内边距）
        void addWidget(QWidget *w);

        void setTitle(const QString &title);
        void setDesc(const QString &desc);
        // / 分组标题右侧的整组操作（例如"复制 / 清空"）
        void setHeaderSuffix(QWidget *w);

    private:
        QVBoxLayout *box_ = nullptr;
        QLabel *title_ = nullptr;
        QLabel *desc_ = nullptr;
        QWidget *headLayoutHost_ = nullptr;
        class QHBoxLayout *headRow_ = nullptr;
        int rowCount_ = 0;
    };

    // / 设置行：标题 + 副标题在左，控件在右
    class ActionRow : public QFrame
    {
        Q_OBJECT
    public:
        explicit ActionRow(const QString &title, const QString &subtitle = {},
                           QWidget *trailing = nullptr, Icon icon = Icon::None,
                           QWidget *parent = nullptr);

        void setTitle(const QString &text);
        void setSubtitle(const QString &text);

    protected:
        void paintEvent(QPaintEvent *) override;
        void enterEvent(QEnterEvent *) override;
        void leaveEvent(QEvent *) override;

    private:
        QLabel *title_ = nullptr;
        QLabel *sub_ = nullptr;
        Icon icon_ = Icon::None;
        bool hover_ = false;
    };

    // / 状态胶囊：小圆点 + 文字，底色是同色 8% tint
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

        explicit Chip(const QString &text = {}, Tone tone = Tone::Neutral,
                      QWidget *parent = nullptr);
        void setText(const QString &text);
        void setTone(Tone tone);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        Tone tone_;
        QString text_;
    };

    // / 图标按钮（30×30，hover 才出底色）
    class IconButton : public QToolButton
    {
        Q_OBJECT
    public:
        explicit IconButton(Icon icon, const QString &tip, QWidget *parent = nullptr);
    };

    // ── 分段控件（ColorOS 胶囊 tab）──────────────────────────────────────
    class SegmentedControl : public QWidget
    {
        Q_OBJECT
    public:
        explicit SegmentedControl(const QStringList &items, QWidget *parent = nullptr);

        void setCurrentIndex(int index);
        int currentIndex() const { return current_; }
        void setItemEnabled(int index, bool on);

    signals:
        void currentChanged(int index);

    private:
        QVector<QAbstractButton *> buttons_;
        int current_ = 0;
    };

    // ── 开关（Qt 没有原生 Switch，自绘一个带过渡的）───────────────────────
    class Switch : public QAbstractButton
    {
        Q_OBJECT
    public:
        explicit Switch(QWidget *parent = nullptr);
        QSize sizeHint() const override;

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        qreal pos_ = 0.0;  // 0 = 关，1 = 开
    };

    // ── 统计小卡 ───────────────────────────────────────────────────────────
    // / 说明在上、数字在下：读的时候先知道这是什么，再读值
    class StatTile : public QFrame
    {
        Q_OBJECT
    public:
        explicit StatTile(const QString &caption, const QString &unit = {},
                          QWidget *parent = nullptr);
        void setValue(const QString &value);
        void setCaption(const QString &text);

    private:
        QLabel *value_ = nullptr;
        QLabel *unit_ = nullptr;
        QLabel *caption_ = nullptr;
    };

    /** / 兼容旧调用：一行标题 + 说明 + 右侧控件 */
    QWidget *row(const QString &title, const QString &subtitle, QWidget *control);
}  // namespace tl::ui
