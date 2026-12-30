#include "ui/qrcode.hh"

#include "ui/qrcodegen.hh"
#include "ui/server_theme.hh"

#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <span>

#ifdef HAVE_QRENCODE
#include <qrencode.h>
#endif

namespace tl::ui
{
    QrCode::QrCode(int side, QWidget *parent) : QWidget(parent), side_(side)
    {
        setFixedSize(side_, side_);
        setAttribute(Qt::WA_OpaquePaintEvent, false);
    }

    void QrCode::setText(const QString &payload)
    {
        if (payload == text_)
            return;
        text_ = payload;
        rebuild();
        update();
    }

    void QrCode::rebuild()
    {
        image_ = QImage();
        if (text_.isEmpty())
            return;

        // 载荷是纯 ASCII/UTF-8（tethrlink://pair?psk=...），8bit 模式最稳；
        // 纠错级别 M（约 15%）容得下反光和斜扫。
        const QByteArray utf8 = text_.toUtf8();
#ifdef HAVE_QRENCODE
        QRcode *code = QRcode_encodeString8bit(utf8.constData(), 0, QR_ECLEVEL_M);
        if (!code)
            return;

        const int n = code->width;
        const int quiet = 2;
        const int total = n + quiet * 2;
        const int scale = std::max(1, (side_ - 20) / total);
        const int px = total * scale;

        image_ = QImage(px, px, QImage::Format_ARGB32_Premultiplied);
        image_.fill(Qt::white);

        QPainter p(&image_);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x15, 0x17, 0x1B));  // 纯黑在浅底上反差过强，用近黑
        for (int y = 0; y < n; ++y)
        {
            for (int x = 0; x < n; ++x)
                if (code->data[y * n + x] & 1)
                    p.drawRect((x + quiet) * scale, (y + quiet) * scale, scale, scale);
        }
        p.end();
        QRcode_free(code);
#else
        const auto qr = SimpleQrCode::encodeBytes(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(utf8.constData()),
            static_cast<std::size_t>(utf8.size())));
        if (qr.empty())
            return;

        const int n = qr.size();
        const int quiet = 2;
        const int total = n + quiet * 2;
        const int scale = std::max(1, (side_ - 20) / total);
        const int px = total * scale;

        image_ = QImage(px, px, QImage::Format_ARGB32_Premultiplied);
        image_.fill(Qt::white);

        QPainter p(&image_);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x15, 0x17, 0x1B));
        for (int y = 0; y < n; ++y)
        {
            for (int x = 0; x < n; ++x)
                if (qr.module(x, y))
                    p.drawRect((x + quiet) * scale, (y + quiet) * scale, scale, scale);
        }
        p.end();
#endif
    }

    void QrCode::paintEvent(QPaintEvent *)
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(sui::pal().hairline, 1));
        p.setBrush(Qt::white);
        p.drawRoundedRect(r, 12, 12);

        if (image_.isNull())
        {
            p.setPen(sui::pal().textThird);
            QFont f = font();
            f.setPixelSize(11);
            p.setFont(f);
            p.drawText(rect(), Qt::AlignCenter, QStringLiteral("二维码不可用"));
            return;
        }

        // 整数倍像素绘制：优先 1:1 贴图，避免非整数缩放导致二维码模块宽窄不均
        const QSize avail = size() - QSize(16, 16);
        const QSize target = (image_.width() <= avail.width() && image_.height() <= avail.height())
                                 ? image_.size()
                                 : image_.size().scaled(avail, Qt::KeepAspectRatio);
        const QRect dst(QPoint((width() - target.width()) / 2, (height() - target.height()) / 2),
                        target);
        p.setRenderHint(QPainter::SmoothPixmapTransform, false);
        p.drawImage(dst, image_);
    }
}  // namespace tl::ui
