#include "ui/widgets.hh"

#include "ui/theme.hh"

#include <QApplication>
#include <QButtonGroup>
#include <QEnterEvent>
#include <QFontMetrics>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <algorithm>
#include <cmath>

namespace tl::ui
{
    namespace
    {
        QColor lerp(const QColor &a, const QColor &b, qreal t)
        {
            const qreal k = std::clamp(t, 0.0, 1.0);
            return QColor(int(a.red() + (b.red() - a.red()) * k),
                          int(a.green() + (b.green() - a.green()) * k),
                          int(a.blue() + (b.blue() - a.blue()) * k),
                          int(a.alpha() + (b.alpha() - a.alpha()) * k));
        }

        // / 分隔线：两侧各内缩 16px，跟行的内边距对齐
        QWidget *separatorHost()
        {
            auto *host = new QWidget;
            auto *h = new QHBoxLayout(host);
            h->setContentsMargins(16, 0, 16, 0);
            h->setSpacing(0);
            auto *line = new QFrame;
            line->setObjectName(QStringLiteral("sep"));
            line->setFixedHeight(1);
            h->addWidget(line);
            return host;
        }
    }  // namespace

    /** ── 图标 ──────────────────────────────────────────────────────────────── */
    void paintIcon(QPainter &p, Icon icon, const QRectF &box, const QColor &color, qreal stroke)
    {
        if (icon == Icon::None)
            return;

        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        const qreal s = std::min(box.width(), box.height()) / 24.0;
        p.translate(box.center());
        p.scale(s, s);
        p.translate(-12.0, -12.0);

        QPen pen(color, stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);

        switch (icon)
        {
        case Icon::Overview:
            for (const QRectF &r : {QRectF(3.4, 3.4, 7.4, 7.4), QRectF(13.2, 3.4, 7.4, 7.4),
                                    QRectF(3.4, 13.2, 7.4, 7.4), QRectF(13.2, 13.2, 7.4, 7.4)})
                p.drawRoundedRect(r, 2.2, 2.2);
            break;

        case Icon::Display:
            p.drawRoundedRect(QRectF(3.0, 4.2, 18.0, 12.4), 2.6, 2.6);
            p.drawLine(QPointF(12.0, 16.8), QPointF(12.0, 20.0));
            p.drawLine(QPointF(8.8, 20.2), QPointF(15.2, 20.2));
            break;

        case Icon::Input: {
            QPainterPath cur;
            cur.moveTo(6.6, 3.0);
            cur.lineTo(6.6, 18.5);
            cur.lineTo(10.3, 14.7);
            cur.lineTo(13.1, 20.4);
            cur.lineTo(15.9, 19.0);
            cur.lineTo(13.1, 13.5);
            cur.lineTo(18.3, 13.2);
            cur.closeSubpath();
            p.setPen(QPen(color, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.setBrush(color);
            p.drawPath(cur);
            break;
        }

        case Icon::Key:
            p.drawEllipse(QPointF(8.0, 12.0), 4.0, 4.0);
            p.drawLine(QPointF(11.0, 15.0), QPointF(19.4, 6.6));
            p.drawLine(QPointF(16.9, 9.1), QPointF(18.6, 10.8));
            p.drawLine(QPointF(14.8, 11.2), QPointF(16.5, 12.9));
            break;

        case Icon::Pulse: {
            QPainterPath path;
            path.moveTo(3.2, 12.6);
            path.lineTo(7.2, 12.6);
            path.lineTo(9.6, 6.8);
            path.lineTo(13.2, 17.8);
            path.lineTo(15.6, 12.6);
            path.lineTo(20.8, 12.6);
            p.drawPath(path);
            break;
        }

        case Icon::Refresh: {
            QRectF r(4.4, 4.4, 15.2, 15.2);
            QPainterPath arc;
            arc.arcMoveTo(r, 55);
            arc.arcTo(r, 55, 285);
            p.drawPath(arc);
            p.drawLine(QPointF(14.0, 5.0), QPointF(16.0, 5.4));
            p.drawLine(QPointF(16.0, 5.4), QPointF(16.4, 7.4));
            break;
        }

        case Icon::Copy:
            p.drawRoundedRect(QRectF(8.2, 3.4, 12.4, 12.4), 2.6, 2.6);
            p.drawRoundedRect(QRectF(3.4, 8.2, 12.4, 12.4), 2.6, 2.6);
            break;

        case Icon::Play: {
            QPainterPath tri;
            tri.moveTo(7.6, 4.8);
            tri.lineTo(19.0, 12.0);
            tri.lineTo(7.6, 19.2);
            tri.closeSubpath();
            p.setPen(Qt::NoPen);
            p.setBrush(color);
            p.drawPath(tri);
            break;
        }

        case Icon::Stop:
            p.setPen(Qt::NoPen);
            p.setBrush(color);
            p.drawRoundedRect(QRectF(7.2, 7.2, 9.6, 9.6), 2.4, 2.4);
            break;

        case Icon::ChevronRight:
            p.drawPolyline(QPolygonF({QPointF(9.5, 6.0), QPointF(15.5, 12.0), QPointF(9.5, 18.0)}));
            break;

        case Icon::Check:
            p.drawPolyline(QPolygonF({QPointF(5.0, 12.4), QPointF(9.8, 17.2), QPointF(19.0, 7.4)}));
            break;

        case Icon::None: break;
        }
        p.restore();
    }

    QPixmap iconPixmap(Icon icon, int size, const QColor &color, qreal stroke)
    {
        const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
        QPixmap pm(int(size * dpr), int(size * dpr));
        pm.setDevicePixelRatio(dpr);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.scale(dpr, dpr);
        paintIcon(p, icon, QRectF(0, 0, size, size), color, stroke);
        return pm;
    }

    /** ── NavButton ─────────────────────────────────────────────────────────── */
    NavButton::NavButton(Icon icon, const QString &label, QWidget *parent)
        : QAbstractButton(parent),
          icon_(icon),
          label_(label)
    {
        setObjectName(QStringLiteral("navItem"));
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

        auto *anim = new QVariantAnimation(this);
        anim->setDuration(180);
        anim->setEasingCurve(QEasingCurve::OutCubic);
        connect(anim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            sel_ = v.toReal();
            update();
        });
        connect(this, &QAbstractButton::toggled, this, [this, anim](bool on) {
            anim->stop();
            anim->setStartValue(sel_);
            anim->setEndValue(on ? 1.0 : 0.0);
            anim->start();
        });
    }

    QSize NavButton::sizeHint() const
    {
        return {72, 56};
    }

    void NavButton::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(4, 2, -4, -2);

        if (sel_ > 0.01)
        {
            // iPadOS / macOS 侧栏选态：纯净浅蓝圆角底，无生硬竖杠
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0x00, 0x7A, 0xFF, int(30 * sel_)));
            p.drawRoundedRect(r, 10, 10);
        }
        else if (hover_)
        {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(60, 60, 67, 13));
            p.drawRoundedRect(r, 10, 10);
        }

        const QColor iconColor = lerp(theme::color::textSecond, theme::color::accent, sel_);
        const QColor textColor = lerp(theme::color::textSecond, theme::color::accent, sel_);

        const qreal blockH = 20 + 4 + 14;
        const qreal top = r.top() + (r.height() - blockH) / 2.0;
        paintIcon(p, icon_, QRectF(r.center().x() - 10, top, 20, 20), iconColor, 1.7);

        QFont f = font();
        f.setPixelSize(11);
        f.setWeight(sel_ > 0.5 ? QFont::DemiBold : QFont::Medium);
        p.setFont(f);
        p.setPen(textColor);
        p.drawText(QRectF(r.left(), top + 24, r.width(), 14), Qt::AlignHCenter | Qt::AlignVCenter,
                   label_);
    }

    void NavButton::enterEvent(QEnterEvent *)
    {
        hover_ = true;
        update();
    }
    void NavButton::leaveEvent(QEvent *)
    {
        hover_ = false;
        update();
    }

    /** ── Card ──────────────────────────────────────────────────────────────── */
    Card::Card(const QString &title, QWidget *parent) : QFrame(parent)
    {
        setObjectName(QStringLiteral("card"));
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(20, 18, 20, 18);
        v->setSpacing(12);

        if (!title.isEmpty())
        {
            title_ = new QLabel(title, this);
            title_->setObjectName(QStringLiteral("h2"));
            v->addWidget(title_);
        }

        body_ = new QVBoxLayout;
        body_->setContentsMargins(0, 0, 0, 0);
        body_->setSpacing(10);
        v->addLayout(body_);
    }

    /** ── HeroCard ──────────────────────────────────────────────────────────── */
    HeroCard::HeroCard(QWidget *parent) : QFrame(parent)
    {
        setObjectName(QStringLiteral("heroCard"));
        setAttribute(Qt::WA_StyledBackground, false);

        body_ = new QVBoxLayout(this);
        body_->setContentsMargins(24, 22, 24, 22);
        body_->setSpacing(6);

        auto *shadow = new QGraphicsDropShadowEffect(this);
        shadow->setBlurRadius(26);
        shadow->setOffset(0, 6);
        shadow->setColor(QColor(22, 40, 66, 14));
        setGraphicsEffect(shadow);
    }

    void HeroCard::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        // Apple HIG 纯净白底卡片 + 极克制的细边，不再铺青蓝双色渐变
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(QColor(60, 60, 67, 26), 1));
        p.setBrush(theme::color::surface);
        p.drawRoundedRect(r, theme::radius::card, theme::radius::card);
    }

    /** ── Group ─────────────────────────────────────────────────────────────── */
    Group::Group(const QString &title, const QString &desc, QWidget *parent) : QWidget(parent)
    {
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(8);

        {
            auto *head = new QWidget(this);
            auto *hh = new QHBoxLayout(head);
            hh->setContentsMargins(4, 0, 4, 0);
            hh->setSpacing(8);

            auto *hv = new QVBoxLayout;
            hv->setContentsMargins(0, 0, 0, 0);
            hv->setSpacing(2);

            title_ = new QLabel(title, head);
            title_->setObjectName(QStringLiteral("groupTitle"));
            hv->addWidget(title_);

            desc_ = new QLabel(desc, head);
            desc_->setObjectName(QStringLiteral("groupDesc"));
            desc_->setWordWrap(true);
            desc_->setVisible(!desc.isEmpty());
            hv->addWidget(desc_);

            hh->addLayout(hv, 1);
            v->addWidget(head);

            headLayoutHost_ = head;
            headRow_ = hh;
        }

        auto *frame = new QFrame(this);
        frame->setObjectName(QStringLiteral("groupBox"));
        box_ = new QVBoxLayout(frame);
        box_->setContentsMargins(0, 4, 0, 4);
        box_->setSpacing(0);
        v->addWidget(frame);
    }

    void Group::addRow(QWidget *w)
    {
        if (!w)
            return;
        if (rowCount_ > 0)
            box_->addWidget(separatorHost());
        box_->addWidget(w);
        ++rowCount_;
    }

    void Group::addWidget(QWidget *w)
    {
        if (w)
            box_->addWidget(w);
    }

    void Group::setHeaderSuffix(QWidget *w)
    {
        if (headRow_ && w)
            headRow_->addWidget(w, 0, Qt::AlignBottom);
    }

    void Group::setTitle(const QString &title)
    {
        if (title_)
            title_->setText(title);
    }

    void Group::setDesc(const QString &desc)
    {
        if (desc_)
        {
            desc_->setText(desc);
            desc_->setVisible(!desc.isEmpty());
        }
    }

    /** ── ActionRow ─────────────────────────────────────────────────────────── */
    ActionRow::ActionRow(const QString &title, const QString &subtitle, QWidget *trailing,
                         Icon icon, QWidget *parent)
        : QFrame(parent),
          icon_(icon)
    {
        setObjectName(QStringLiteral("actionRow"));
        setMinimumHeight(56);

        auto *h = new QHBoxLayout(this);
        h->setContentsMargins(16, 11, 16, 11);
        h->setSpacing(12);

        if (icon_ != Icon::None)
        {
            auto *ic = new QLabel(this);
            ic->setFixedSize(18, 18);
            ic->setPixmap(iconPixmap(icon_, 18, theme::color::textThird, 1.5));
            h->addWidget(ic, 0, Qt::AlignVCenter);
        }

        auto *text = new QVBoxLayout;
        text->setContentsMargins(0, 0, 0, 0);
        text->setSpacing(2);

        title_ = new QLabel(title, this);
        title_->setObjectName(QStringLiteral("h3"));
        text->addWidget(title_);

        sub_ = new QLabel(subtitle, this);
        sub_->setObjectName(QStringLiteral("muted"));
        sub_->setWordWrap(true);
        sub_->setVisible(!subtitle.isEmpty());
        text->addWidget(sub_);

        h->addLayout(text, 1);
        if (trailing)
            h->addWidget(trailing, 0, Qt::AlignVCenter);
    }

    void ActionRow::setTitle(const QString &text)
    {
        title_->setText(text);
    }

    void ActionRow::setSubtitle(const QString &text)
    {
        sub_->setText(text);
        sub_->setVisible(!text.isEmpty());
    }

    void ActionRow::paintEvent(QPaintEvent *)
    {
        if (!hover_)
            return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0xF6, 0xF8, 0xFB));
        p.drawRoundedRect(QRectF(rect()).adjusted(6, 3, -6, -3), 10, 10);
    }

    void ActionRow::enterEvent(QEnterEvent *)
    {
        hover_ = true;
        update();
    }
    void ActionRow::leaveEvent(QEvent *)
    {
        hover_ = false;
        update();
    }

    /** ── Chip ──────────────────────────────────────────────────────────────── */
    Chip::Chip(const QString &text, Tone tone, QWidget *parent)
        : QFrame(parent),
          tone_(tone),
          text_(text)
    {
        setAttribute(Qt::WA_StyledBackground, false);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }

    void Chip::setText(const QString &text)
    {
        text_ = text;
        updateGeometry();
        update();
    }

    void Chip::setTone(Tone tone)
    {
        tone_ = tone;
        update();
    }

    QSize Chip::sizeHint() const
    {
        QFont f = font();
        f.setPixelSize(11);
        const QFontMetrics fm(f);
        return {fm.horizontalAdvance(text_) + 30, 24};
    }

    void Chip::paintEvent(QPaintEvent *)
    {
        QColor bg, dot, fg;
        switch (tone_)
        {
        case Tone::Accent:
            bg = theme::color::accentSoft;
            dot = theme::color::accent;
            fg = theme::color::accent;
            break;
        case Tone::Ok:
            bg = QColor(0xE8, 0xF8, 0xED);
            dot = theme::color::ok;
            fg = QColor(0x1E, 0x8E, 0x3E);
            break;
        case Tone::Warn:
            bg = QColor(0xFF, 0xF4, 0xE5);
            dot = theme::color::warn;
            fg = QColor(0xB2, 0x50, 0x00);
            break;
        case Tone::Danger:
            bg = theme::color::dangerSoft;
            dot = theme::color::danger;
            fg = theme::color::danger;
            break;
        case Tone::Neutral:
        default:
            bg = QColor(0xEE, 0xEE, 0xF2);
            dot = theme::color::textThird;
            fg = theme::color::textSecond;
            break;
        }

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(bg);
        p.drawRoundedRect(QRectF(rect()), height() / 2.0, height() / 2.0);

        p.setBrush(dot);
        p.drawEllipse(QPointF(11, height() / 2.0), 3, 3);

        QFont f = font();
        f.setPixelSize(11);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(fg);
        p.drawText(QRectF(19, 0, width() - 24, height()), Qt::AlignVCenter | Qt::AlignLeft, text_);
    }

    /** ── IconButton ────────────────────────────────────────────────────────── */
    IconButton::IconButton(Icon icon, const QString &tip, QWidget *parent) : QToolButton(parent)
    {
        setObjectName(QStringLiteral("iconBtn"));
        setFixedSize(30, 30);
        setIconSize(QSize(17, 17));
        setIcon(QIcon(iconPixmap(icon, 17, theme::color::textSecond, 1.6)));
        setToolTip(tip);
        setCursor(Qt::PointingHandCursor);
    }

    /** ── SegmentedControl ──────────────────────────────────────────────────── */
    SegmentedControl::SegmentedControl(const QStringList &items, QWidget *parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("segHost"));
        // QWidget 子类必须开这个属性，QSS 里的 background 才会真的绘制。
        // 关掉的时候在浅灰页上看着还行（白胶囊+灰底），放到白卡片里就整块消失。
        setAttribute(Qt::WA_StyledBackground, true);
        // 胶囊按内容宽度收缩，别拉满整行 —— 拉满时每个选项之间空出几百像素，
        // 既不好读也不好点
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);

        auto *h = new QHBoxLayout(this);
        h->setContentsMargins(4, 4, 4, 4);
        h->setSpacing(2);

        auto *group = new QButtonGroup(this);
        group->setExclusive(true);

        for (int i = 0; i < items.size(); ++i)
        {
            auto *b = new QPushButton(items[i], this);
            b->setObjectName(QStringLiteral("seg"));
            b->setCheckable(true);
            b->setCursor(Qt::PointingHandCursor);
            b->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
            b->setMinimumWidth(76);
            group->addButton(b, i);
            h->addWidget(b);
            buttons_.append(b);
            connect(b, &QPushButton::clicked, this, [this, i] {
                if (current_ == i)
                    return;
                current_ = i;
                emit currentChanged(i);
            });
        }
        if (!buttons_.isEmpty())
            buttons_.first()->setChecked(true);
    }

    void SegmentedControl::setCurrentIndex(int index)
    {
        if (index < 0 || index >= buttons_.size())
            return;
        current_ = index;
        buttons_[index]->setChecked(true);
    }

    void SegmentedControl::setItemEnabled(int index, bool on)
    {
        if (index >= 0 && index < buttons_.size())
            buttons_[index]->setEnabled(on);
    }

    /** ── Switch ────────────────────────────────────────────────────────────── */
    Switch::Switch(QWidget *parent) : QAbstractButton(parent)
    {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setFixedSize(46, 28);

        auto *anim = new QVariantAnimation(this);
        anim->setDuration(150);
        anim->setEasingCurve(QEasingCurve::OutCubic);
        connect(anim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            pos_ = v.toReal();
            update();
        });
        connect(this, &QAbstractButton::toggled, this, [this, anim](bool on) {
            anim->stop();
            anim->setStartValue(pos_);
            anim->setEndValue(on ? 1.0 : 0.0);
            anim->start();
        });
    }

    QSize Switch::sizeHint() const
    {
        return {46, 28};
    }

    void Switch::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);

        const QRectF track(0.5, 2.0, width() - 1.0, height() - 4.0);
        const QColor trackColor = lerp(QColor(0xE5, 0xE5, 0xEA), theme::color::ok, pos_);

        p.setPen(Qt::NoPen);
        p.setBrush(trackColor);
        p.drawRoundedRect(track, track.height() / 2.0, track.height() / 2.0);

        const qreal d = track.height() - 4.0;
        const qreal x0 = track.left() + 2.0;
        const qreal x1 = track.right() - d - 2.0;
        const qreal x = x0 + (x1 - x0) * pos_;

        p.setBrush(QColor(0, 0, 0, 26));
        p.drawEllipse(QRectF(x, track.top() + 2.8, d, d));
        p.setBrush(Qt::white);
        p.drawEllipse(QRectF(x, track.top() + 2.0, d, d));
    }

    /** ── StatTile ──────────────────────────────────────────────────────────── */
    StatTile::StatTile(const QString &caption, const QString &unit, QWidget *parent)
        : QFrame(parent)
    {
        setObjectName(QStringLiteral("cardFlat"));
        setMinimumHeight(80);
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(16, 14, 16, 14);
        v->setSpacing(6);

        caption_ = new QLabel(caption, this);
        caption_->setObjectName(QStringLiteral("caption"));

        value_ = new QLabel(QStringLiteral("—"), this);
        value_->setObjectName(QStringLiteral("value"));
        unit_ = new QLabel(unit, this);
        unit_->setObjectName(QStringLiteral("unit"));
        unit_->setVisible(!unit.isEmpty());

        auto *num = new QHBoxLayout;
        num->setContentsMargins(0, 0, 0, 0);
        num->setSpacing(4);
        num->addWidget(value_, 0, Qt::AlignBaseline);
        num->addWidget(unit_, 0, Qt::AlignBaseline);
        num->addStretch(1);

        v->addWidget(caption_);
        v->addLayout(num);
    }

    void StatTile::setValue(const QString &value)
    {
        // 数字用大字号，文字（已开启 / 关闭）降一档，否则一行里字重失衡
        const bool numeric =
            value.isEmpty() || value == QStringLiteral("—") || value.front().isDigit();

        const QString name = numeric ? QStringLiteral("value") : QStringLiteral("h2");
        if (value_->objectName() != name)
        {
            value_->setObjectName(name);
            value_->style()->unpolish(value_);
            value_->style()->polish(value_);
        }
        value_->setText(value);
    }

    void StatTile::setCaption(const QString &text)
    {
        caption_->setText(text);
    }

    /** ── row（兼容旧调用）──────────────────────────────────────────────────── */
    QWidget *row(const QString &title, const QString &subtitle, QWidget *control)
    {
        return new ActionRow(title, subtitle, control);
    }
}  // namespace tl::ui
