#include "ui/streamview.hh"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>
#include <algorithm>

namespace tl
{
    StreamView::StreamView(QWidget *parent) : QWidget(parent)
    {
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setMinimumSize(320, 200);
        // 光标始终留在画面上：以前触控板模式会设成 BlankCursor，
        // 而设置里 touchpad 默认 true，于是"鼠标一进画面就消失了"。
        setCursor(Qt::ArrowCursor);
    }

    void StreamView::setImage(const QImage &img)
    {
        image_ = img;
        update();
    }

    void StreamView::applyScalingIndex(int index)
    {
        switch (index)
        {
        case 0: setScaling(Scaling::Fit); break;
        case 1: setScaling(Scaling::Crop); break;
        case 2: setScaling(Scaling::Fill); break;
        default: setScaling(Scaling::Width); break;
        }
    }

    void StreamView::setTouchpad(bool on)
    {
        // 只切"相对位移"的算法，不动光标外观 —— 隐藏光标在桌面场景里等于把鼠标弄丢
        touchpad_ = on;
    }

    void StreamView::clear()
    {
        image_ = QImage();
        update();
    }

    void StreamView::setScaling(Scaling s)
    {
        scaling_ = s;
        update();
    }

    void StreamView::setPlaceholder(const QString &text)
    {
        placeholder_ = text;
        update();
    }

    QRect StreamView::imageRect() const
    {
        if (image_.isNull())
            return rect();

        const double vw = image_.width();
        const double vh = image_.height();
        const double ww = width();
        const double wh = height();

        double sx = ww / vw;
        double sy = wh / vh;

        switch (scaling_)
        {
        case Scaling::Fit: {
            const double s = std::min(sx, sy);
            const int w = int(vw * s), h = int(vh * s);
            return QRect((int(ww) - w) / 2, (int(wh) - h) / 2, w, h);
        }
        case Scaling::Crop:
        case Scaling::Fill: {
            // 裁切与拉伸都铺满；区别只在绘制时是否保持比例
            return rect();
        }
        case Scaling::Width: {
            const int w = int(ww), h = int(vh * sx);
            return QRect(0, std::max(0, (int(wh) - h) / 2), w, h);
        }
        }
        return rect();
    }

    void StreamView::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.fillRect(rect(), QColor(12, 12, 14));

        if (image_.isNull())
        {
            p.setPen(QColor(140, 140, 150));
            p.drawText(rect(), Qt::AlignCenter, placeholder_);
            return;
        }

        const QRect target = imageRect();
        if (scaling_ == Scaling::Crop)
        {
            // 等比放大到覆盖整个控件，然后居中裁切
            const double s =
                std::max(double(width()) / image_.width(), double(height()) / image_.height());
            const QSize scaled(int(image_.width() * s), int(image_.height() * s));
            const QRect full((width() - scaled.width()) / 2, (height() - scaled.height()) / 2,
                             scaled.width(), scaled.height());
            p.setClipRect(rect());
            p.drawImage(full, image_);
        }
        else
        {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.drawImage(target, image_);
        }
    }

    bool StreamView::mapToVideo(const QPointF &pos, float *nx, float *ny) const
    {
        if (image_.isNull())
            return false;
        const QRect r = imageRect();
        if (r.width() <= 0 || r.height() <= 0)
            return false;

        double u = (pos.x() - r.x()) / double(r.width());
        double v = (pos.y() - r.y()) / double(r.height());

        if (scaling_ == Scaling::Crop)
        {
            // 裁切模式下可见区域小于整幅画面，换算回去
            const double s =
                std::max(double(width()) / image_.width(), double(height()) / image_.height());
            const int fullW = int(image_.width() * s);
            const int fullH = int(image_.height() * s);
            const int offX = (width() - fullW) / 2;
            const int offY = (height() - fullH) / 2;
            u = (pos.x() - offX) / double(fullW);
            v = (pos.y() - offY) / double(fullH);
        }

        *nx = float(std::clamp(u, 0.0, 1.0));
        *ny = float(std::clamp(v, 0.0, 1.0));
        return true;
    }

    void StreamView::mouseMoveEvent(QMouseEvent *e)
    {
        if (touchpad_)
        {
            // 相对模式：没有按键按下时也累积位移（像触控板一样移动指针）
            const QPointF d = e->position() - lastPos_;
            lastPos_ = e->position();
            if (lastPos_.isNull() || (!dragging_ && d.manhattanLength() > 400))
                return;
            nx_ = std::clamp(nx_ + float(d.x()) * 0.0016f, 0.f, 1.f);
            ny_ = std::clamp(ny_ + float(d.y()) * 0.0016f, 0.f, 1.f);
            emit pointerMoved(nx_, ny_);
            return;
        }
        float nx, ny;
        if (mapToVideo(e->position(), &nx, &ny))
            emit pointerMoved(nx, ny);
    }

    void StreamView::mousePressEvent(QMouseEvent *e)
    {
        focusRequested();
        dragging_ = true;
        lastPos_ = e->position();

        // 先把这个点告诉远端，再发按键。
        // 只发 button 不发坐标的话，远端会"在它当前指针位置按下" ——
        // 而那个位置常常还是开局时的左上角，表现就是"一点鼠标就跳到边界"。
        float nx, ny;
        if (!touchpad_ && mapToVideo(e->position(), &nx, &ny))
        {
            nx_ = nx;
            ny_ = ny;
            emit pointerMoved(nx, ny);
        }

        if (e->button() == Qt::LeftButton)
            emit pointerPressed(0);
        else if (e->button() == Qt::RightButton)
            emit pointerPressed(1);
        else if (e->button() == Qt::MiddleButton)
            emit pointerPressed(2);
    }

    void StreamView::mouseReleaseEvent(QMouseEvent *e)
    {
        dragging_ = false;
        if (e->button() == Qt::LeftButton)
            emit pointerReleased(0);
        else if (e->button() == Qt::RightButton)
            emit pointerReleased(1);
        else if (e->button() == Qt::MiddleButton)
            emit pointerReleased(2);
    }

    void StreamView::wheelEvent(QWheelEvent *e)
    {
        const QPoint d = e->angleDelta();
        emit axisMoved(float(d.x()) / 120.f, float(d.y()) / 120.f);
    }

    namespace
    {
        // / Qt 键值 → USB HID 用法码。返回 0 表示这个键没有对应物理键位
        // / （典型是 IME 上屏的中文），调用方再退回到"发码点"的老路。
        // / /// 为什么必须走物理键位：键盘不是"输入一个字符"，是"这个键按下/松开"。
        // / 只有物理键位才能表达 Ctrl+C、Shift+方向键、Alt+Tab —— 修饰键在
        // / 字符模型里根本不存在（没有"Ctrl"这个字符）。
        int hidForQtKey(int key)
        {
            // 字母 a-z → 0x04..0x1D
            if (key >= Qt::Key_A && key <= Qt::Key_Z)
                return 0x04 + (key - Qt::Key_A);
            // 数字 1-9 → 0x1E..0x26，0 → 0x27
            if (key >= Qt::Key_1 && key <= Qt::Key_9)
                return 0x1E + (key - Qt::Key_1);
            if (key == Qt::Key_0)
                return 0x27;
            // 功能键 F1-F12 → 0x3A..0x45
            if (key >= Qt::Key_F1 && key <= Qt::Key_F12)
                return 0x3A + (key - Qt::Key_F1);

            switch (key)
            {
            case Qt::Key_Return:
            case Qt::Key_Enter: return 0x28;
            case Qt::Key_Escape: return 0x29;
            case Qt::Key_Backspace: return 0x2A;
            case Qt::Key_Tab: return 0x2B;
            case Qt::Key_Space: return 0x2C;
            case Qt::Key_Minus: return 0x2D;
            case Qt::Key_Equal: return 0x2E;
            case Qt::Key_BracketLeft: return 0x2F;
            case Qt::Key_BracketRight: return 0x30;
            case Qt::Key_Backslash: return 0x31;
            case Qt::Key_Semicolon: return 0x33;
            case Qt::Key_Apostrophe: return 0x34;
            case Qt::Key_QuoteLeft: return 0x35;
            case Qt::Key_Comma: return 0x36;
            case Qt::Key_Period: return 0x37;
            case Qt::Key_Slash: return 0x38;
            case Qt::Key_CapsLock: return 0x39;
            case Qt::Key_Insert: return 0x49;
            case Qt::Key_Home: return 0x4A;
            case Qt::Key_PageUp: return 0x4B;
            case Qt::Key_Delete: return 0x4C;
            case Qt::Key_End: return 0x4D;
            case Qt::Key_PageDown: return 0x4E;
            case Qt::Key_Right: return 0x4F;
            case Qt::Key_Left: return 0x50;
            case Qt::Key_Down: return 0x51;
            case Qt::Key_Up: return 0x52;
            // 修饰键自己也是"键位"：远程端由系统维护按下状态，
            // 于是 Ctrl+K 里那个 Ctrl 才真的按住了
            case Qt::Key_Control: return 0xE0;
            case Qt::Key_Shift: return 0xE1;
            case Qt::Key_Alt: return 0xE2;
            case Qt::Key_Meta: return 0xE3;
            default: return 0;
            }
        }
    }  // namespace

    void StreamView::mouseDoubleClickEvent(QMouseEvent *e)
    {
        if (e->button() == Qt::LeftButton)
        {
            emit toggleFullscreenRequested();
            e->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(e);
    }

    void StreamView::keyPressEvent(QKeyEvent *e)
    {
        // F11 切全屏；全屏里 Esc 先用来退出全屏（否则这个 Esc 会打到远端去）
        if (e->key() == Qt::Key_F11)
        {
            emit toggleFullscreenRequested();
            e->accept();
            return;
        }
        if (e->key() == Qt::Key_Escape && window() && window()->isFullScreen())
        {
            emit exitFullscreenRequested();
            e->accept();
            return;
        }

        const int usage = hidForQtKey(e->key());
        if (usage > 0)
        {
            // 自动重复（按住不放）也要发：远端是靠重复的按下事件出字的
            emit keyHid(uint8_t(usage), true);
            e->accept();
            return;
        }

        // 到了这里说明没有物理键位可发（中文等 IME 上屏、或不在表里的键）：
        // 退回"发码点"，服务端会走 CJK 剪贴板注入那条路。
        const QString t = e->text();
        if (!t.isEmpty() && t.at(0).isPrint())
        {
            emit keyTyped(t.at(0).unicode());
            e->accept();
            return;
        }
        QWidget::keyPressEvent(e);
    }

    void StreamView::keyReleaseEvent(QKeyEvent *e)
    {
        const int usage = hidForQtKey(e->key());
        if (usage > 0)
        {
            emit keyHid(uint8_t(usage), false);
            e->accept();
            return;
        }
        QWidget::keyReleaseEvent(e);
    }

    void StreamView::resizeEvent(QResizeEvent *e)
    {
        QWidget::resizeEvent(e);
        update();
    }
}  // namespace tl
