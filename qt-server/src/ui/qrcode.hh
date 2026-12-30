#pragma once

#include <QImage>
#include <QString>
#include <QWidget>

namespace tl::ui
{
    // / 二维码：libqrencode 生成，模块按整数像素对齐（不插值，扫描时才清晰）。
    // / 载荷与安卓客户端一致：tethrlink://pair?psk=<密钥>
    class QrCode : public QWidget
    {
        Q_OBJECT
    public:
        explicit QrCode(int side = 148, QWidget *parent = nullptr);

        void setText(const QString &payload);
        bool valid() const { return !image_.isNull(); }
        QSize sizeHint() const override { return {side_, side_}; }

    protected:
        void paintEvent(QPaintEvent *) override;

    private:
        void rebuild();

        QString text_;
        QImage image_;
        int side_ = 148;
    };
}  // namespace tl::ui
