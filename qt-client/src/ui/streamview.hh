#pragma once

#include <QImage>
#include <QWidget>

namespace tl
{
    // / 视频显示区：负责缩放绘制与指针/滚轮事件到归一化坐标的映射。
    // / 归一化在客户端完成 —— 只有这里知道自己的渲染几何（留边还是裁切）。
    class StreamView : public QWidget
    {
        Q_OBJECT
    public:
        enum class Scaling
        {
            Fit,    // 等比留边
            Crop,   // 等比裁切铺满
            Fill,   // 拉伸铺满
            Width,  // 按宽度适配
        };

        explicit StreamView(QWidget *parent = nullptr);

        void setImage(const QImage &img);
        void setScaling(Scaling s);
        // / 用设置里的序号（0 留边 / 1 裁切 / 2 铺满 / 3 按宽）直接设置
        void applyScalingIndex(int index);
        void setPlaceholder(const QString &text);
        QString placeholder() const { return placeholder_; }
        // / 触控板模式：把鼠标位移当作相对增量累加，再发绝对坐标
        void setTouchpad(bool on);
        void clear();

        Scaling scaling() const { return scaling_; }

    signals:
        void pointerMoved(float nx, float ny);
        void pointerPressed(int index);
        void pointerReleased(int index);
        void axisMoved(float dx, float dy);
        void keyTyped(uint32_t codepoint);
        // / 物理键位按下/松开（HID 用法码）：修饰键与组合键走这条
        void keyHid(uint8_t usage, bool pressed);
        void focusRequested();
        void toggleFullscreenRequested();
        void exitFullscreenRequested();

    protected:
        void paintEvent(QPaintEvent *) override;
        void mouseMoveEvent(QMouseEvent *) override;
        void mousePressEvent(QMouseEvent *) override;
        void mouseReleaseEvent(QMouseEvent *) override;
        void wheelEvent(QWheelEvent *) override;
        void keyPressEvent(QKeyEvent *) override;
        void keyReleaseEvent(QKeyEvent *) override;
        void mouseDoubleClickEvent(QMouseEvent *) override;
        void resizeEvent(QResizeEvent *) override;

    private:
        QRect imageRect() const;
        bool mapToVideo(const QPointF &pos, float *nx, float *ny) const;

        QImage image_;
        QString placeholder_ = QStringLiteral("未连接");
        Scaling scaling_ = Scaling::Fit;
        bool touchpad_ = false;
        float nx_ = 0.5f, ny_ = 0.5f;
        QPointF lastPos_;
        bool dragging_ = false;
    };
}  // namespace tl
