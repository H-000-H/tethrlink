#include "ui/server_widgets.hh"

#include "ui/server_theme.hh"

#include <QAction>
#include <QEnterEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QStyle>
#include <QVariantAnimation>
#include <QVBoxLayout>
#include <algorithm>

namespace tl::ui
{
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

        p.setPen(QPen(color, stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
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

    // ── NavButton（Android NavItem：纯文字、浅蓝圆角选态）──────────────────────
    NavButton::NavButton(Icon, const QString &label, QWidget *parent)
        : QAbstractButton(parent),
          label_(label)
    {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFixedHeight(38);

        auto *anim = new QVariantAnimation(this);
        anim->setDuration(150);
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
        return {180, 38};
    }

    void NavButton::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const sui::Palette &pal = sui::pal();

        const QRectF r = QRectF(rect()).adjusted(0, 1, 0, -1);
        if (sel_ > 0.01)
        {
            QColor bg = pal.accentSoft;
            bg.setAlphaF(bg.alphaF() * sel_);
            p.setPen(Qt::NoPen);
            p.setBrush(bg);
            p.drawRoundedRect(r, 10, 10);
        }
        else if (hover_)
        {
            p.setPen(Qt::NoPen);
            p.setBrush(pal.surfaceAlt);
            p.drawRoundedRect(r, 10, 10);
        }

        const QColor fg = sui::lerpColor(pal.textPrimary, pal.accent, sel_);
        QFont f = font();
        f.setPixelSize(15);
        f.setWeight(sel_ > 0.5 ? QFont::DemiBold : QFont::Normal);
        p.setFont(f);
        p.setPen(fg);
        p.drawText(r.adjusted(14, 0, -10, 0), Qt::AlignVCenter | Qt::AlignLeft, label_);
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

    // ── Group（TethGroup：标题在卡片上方、说明在卡片下方、细内缩分隔线）────────
    namespace
    {
        QWidget *makeSeparator(int leftInset)
        {
            auto *host = new QWidget;
            auto *h = new QHBoxLayout(host);
            h->setContentsMargins(leftInset, 0, 0, 0);
            h->setSpacing(0);
            auto *line = new QFrame;
            line->setObjectName(QStringLiteral("sep"));
            line->setFixedHeight(1);
            h->addWidget(line);
            return host;
        }
    }  // namespace

    Group::Group(const QString &title, const QString &desc, QWidget *parent) : QWidget(parent)
    {
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(0);

        headHost_ = new QWidget(this);
        headRow_ = new QHBoxLayout(headHost_);
        headRow_->setContentsMargins(16, 0, 6, 8);
        headRow_->setSpacing(8);

        title_ = new QLabel(title, headHost_);
        title_->setObjectName(QStringLiteral("groupTitle"));
        headRow_->addWidget(title_, 1);
        headHost_->setVisible(!title.isEmpty());
        v->addWidget(headHost_);

        auto *frame = new QFrame(this);
        frame->setObjectName(QStringLiteral("groupBox"));
        box_ = new QVBoxLayout(frame);
        box_->setContentsMargins(0, 0, 0, 0);
        box_->setSpacing(0);
        v->addWidget(frame);

        desc_ = new QLabel(desc, this);
        desc_->setObjectName(QStringLiteral("groupFoot"));
        desc_->setWordWrap(true);
        desc_->setContentsMargins(16, 8, 16, 0);
        desc_->setVisible(!desc.isEmpty());
        v->addWidget(desc_);
    }

    void Group::addRow(QWidget *w)
    {
        if (!w)
            return;
        if (rowCount_ > 0)
        {
            int inset = 16;
            if (auto *ar = qobject_cast<ActionRow *>(w))
                inset = ar->sepInset();
            box_->addWidget(makeSeparator(inset));
        }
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
        {
            headRow_->addWidget(w, 0, Qt::AlignVCenter);
            headHost_->setVisible(true);
        }
    }

    void Group::setTitle(const QString &title)
    {
        if (title_)
            title_->setText(title);
        if (headHost_)
            headHost_->setVisible(!title.isEmpty());
    }

    void Group::setDesc(const QString &desc)
    {
        if (desc_)
        {
            desc_->setText(desc);
            desc_->setVisible(!desc.isEmpty());
        }
    }

    // ── ActionRow（TethRow：干净无图标优先、透明底不遮圆角卡片）─────────────────
    ActionRow::ActionRow(const QString &title, const QString &subtitle, QWidget *trailing,
                         Icon icon, QWidget *parent)
        : QFrame(parent),
          icon_(icon)
    {
        setAttribute(Qt::WA_StyledBackground, false);
        setMinimumHeight(50);

        auto *h = new QHBoxLayout(this);
        h->setContentsMargins(16, 11, 16, 11);
        h->setSpacing(12);

        if (icon_ != Icon::None)
        {
            auto *ic = new QLabel(this);
            ic->setFixedSize(18, 18);
            ic->setPixmap(iconPixmap(icon_, 18, sui::pal().textThird, 1.5));
            h->addWidget(ic, 0, Qt::AlignVCenter);
        }

        auto *text = new QVBoxLayout;
        text->setContentsMargins(0, 0, 0, 0);
        text->setSpacing(3);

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

    // ── Chip（TethChip）────────────────────────────────────────────────────────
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
        return {fm.horizontalAdvance(text_) + 20, 23};
    }

    void Chip::paintEvent(QPaintEvent *)
    {
        const sui::Palette &pal = sui::pal();
        QColor bg, fg;
        switch (tone_)
        {
        case Tone::Accent:
            bg = pal.accentSoft;
            fg = pal.accent;
            break;
        case Tone::Ok:
            bg = pal.okSoft;
            fg = pal.okFg;
            break;
        case Tone::Warn:
            bg = pal.warnSoft;
            fg = pal.warnFg;
            break;
        case Tone::Danger:
            bg = pal.dangerSoft;
            fg = pal.danger;
            break;
        case Tone::Neutral:
        default:
            bg = pal.surfaceAlt;
            fg = pal.textSecond;
            break;
        }

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(bg);
        p.drawRoundedRect(QRectF(rect()), height() / 2.0, height() / 2.0);

        QFont f = font();
        f.setPixelSize(11);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(fg);
        p.drawText(QRectF(rect()), Qt::AlignCenter, text_);
    }

    // ── Switch（TethSwitch：绿轨白钮）──────────────────────────────────────────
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
        const sui::Palette &pal = sui::pal();

        const QRectF track(0.5, 2.0, width() - 1.0, height() - 4.0);
        p.setPen(Qt::NoPen);
        p.setBrush(sui::lerpColor(pal.switchOff, pal.ok, pos_));
        p.drawRoundedRect(track, track.height() / 2.0, track.height() / 2.0);

        const qreal d = track.height() - 4.0;
        const qreal x0 = track.left() + 2.0;
        const qreal x1 = track.right() - d - 2.0;
        const qreal x = x0 + (x1 - x0) * pos_;

        p.setBrush(QColor(0, 0, 0, 28));
        p.drawEllipse(QRectF(x, track.top() + 2.8, d, d));
        p.setBrush(Qt::white);
        p.drawEllipse(QRectF(x, track.top() + 2.0, d, d));
    }

    // ── SelectBox（TethSelectRow 下拉胶囊）─────────────────────────────────────
    SelectBox::SelectBox(QWidget *parent) : QAbstractButton(parent)
    {
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover, true);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        setFixedHeight(32);
        connect(this, &QAbstractButton::clicked, this, &SelectBox::openMenu);
    }

    void SelectBox::addItems(const QStringList &items)
    {
        items_ += items;
        updateGeometry();
        update();
    }

    void SelectBox::addItem(const QString &item)
    {
        items_.append(item);
        updateGeometry();
        update();
    }

    void SelectBox::setCurrentIndex(int index)
    {
        if (index < 0 || index >= items_.size())
            return;
        if (current_ == index)
            return;
        current_ = index;
        update();
        emit currentIndexChanged(current_);
    }

    QString SelectBox::currentText() const
    {
        if (current_ >= 0 && current_ < items_.size())
            return items_.at(current_);
        return {};
    }

    QSize SelectBox::sizeHint() const
    {
        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(QFont::Medium);
        const QFontMetrics fm(f);
        int w = 70;
        for (const QString &s : items_)
            w = std::max(w, fm.horizontalAdvance(s));
        // 预留左右 padding 12+12、双箭头 14、间距 10
        return {std::clamp(w + 48, 104, 230), 32};
    }

    void SelectBox::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const sui::Palette &pal = sui::pal();

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(Qt::NoPen);
        p.setBrush(underMouse() ? pal.surfaceHi : pal.surfaceAlt);
        p.drawRoundedRect(r, 8, 8);

        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(QFont::Medium);
        p.setFont(f);
        p.setPen(pal.textPrimary);
        p.drawText(QRectF(12, 0, width() - 44, height()), Qt::AlignVCenter | Qt::AlignLeft,
                   currentText());

        // 上下双箭头（UIPopUpButton / TethSelectRow 的 ⇅ 图形）
        p.setPen(QPen(pal.textThird, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        const double cx = width() - 20.0;
        const double cy = height() / 2.0;
        p.drawPolyline(QPolygonF({QPointF(cx - 3.5, cy - 2.5), QPointF(cx, cy - 5.5),
                                  QPointF(cx + 3.5, cy - 2.5)}));
        p.drawPolyline(QPolygonF({QPointF(cx - 3.5, cy + 2.5), QPointF(cx, cy + 5.5),
                                  QPointF(cx + 3.5, cy + 2.5)}));
    }

    void SelectBox::openMenu()
    {
        if (items_.isEmpty())
            return;
        QMenu menu(this);
        menu.setWindowFlag(Qt::FramelessWindowHint, true);
        menu.setWindowFlag(Qt::NoDropShadowWindowHint, true);
        menu.setAttribute(Qt::WA_TranslucentBackground, true);
        for (int i = 0; i < items_.size(); ++i)
        {
            const QString text = (i == current_)
                                     ? (items_.at(i) + QStringLiteral("  ✓"))
                                     : items_.at(i);
            QAction *act = menu.addAction(text);
            connect(act, &QAction::triggered, this, [this, i] { setCurrentIndex(i); });
        }
        const QSize ms = menu.sizeHint();
        const QPoint bottomRight = mapToGlobal(QPoint(width() - ms.width(), height() + 6));
        menu.exec(bottomRight);
    }

    // ── StatTile ───────────────────────────────────────────────────────────────
    StatTile::StatTile(const QString &caption, const QString &unit, QWidget *parent)
        : QFrame(parent)
    {
        setObjectName(QStringLiteral("statTile"));
        setAttribute(Qt::WA_StyledBackground, true);
        setMinimumHeight(80);
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(16, 13, 16, 13);
        v->setSpacing(7);

        caption_ = new QLabel(caption, this);
        caption_->setObjectName(QStringLiteral("statCaption"));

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
}  // namespace tl::ui
