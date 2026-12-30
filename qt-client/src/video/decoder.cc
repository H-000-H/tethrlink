#include "video/decoder.hh"

#include "core/protocol.hh"

#include <QDebug>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace tl
{
    Decoder::~Decoder()
    {
        close();
    }

    void Decoder::close()
    {
        if (sws_)
            sws_freeContext(sws_);
        sws_ = nullptr;
        if (frame_)
            av_frame_free(&frame_);
        if (pkt_)
            av_packet_free(&pkt_);
        if (ctx_)
            avcodec_free_context(&ctx_);
        codec_ = nullptr;
        swsW_ = swsH_ = 0;
    }

    bool Decoder::open(int codec)
    {
        close();
        codecId_ = codec;
        if (codec == proto::kCodecJpeg)
            return true;  // JPEG 交给 Qt

        const AVCodecID id = codec == proto::kCodecH265 ? AV_CODEC_ID_HEVC :
                             codec == proto::kCodecAv1  ? AV_CODEC_ID_AV1 :
                                                          AV_CODEC_ID_H264;
        const char *name = codec == proto::kCodecH265 ? "HEVC" :
                           codec == proto::kCodecAv1  ? "AV1" :
                                                        "H.264";
        codec_ = avcodec_find_decoder(id);
        if (!codec_)
        {
            qWarning() << "FFmpeg 没有可用的解码器：" << name;
            return false;
        }
        ctx_ = avcodec_alloc_context3(codec_);
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx_->thread_count = 0;  // 由 FFmpeg 自己挑
        if (avcodec_open2(ctx_, codec_, nullptr) < 0)
        {
            qWarning() << "avcodec_open2 失败";
            close();
            return false;
        }
        frame_ = av_frame_alloc();
        pkt_ = av_packet_alloc();
        return true;
    }

    QImage Decoder::decode(const QByteArray &au)
    {
        if (au.isEmpty())
            return {};

        if (codecId_ == proto::kCodecJpeg)
            return QImage::fromData(au, "JPG");

        if (!ctx_ || !frame_ || !pkt_)
            return {};

        // av_packet 不拷贝数据，只借用这帧的缓冲；调用方保证 QByteArray 活到解码结束
        pkt_->data = reinterpret_cast<uint8_t *>(const_cast<char *>(au.constData()));
        pkt_->size = au.size();

        if (avcodec_send_packet(ctx_, pkt_) < 0)
            return {};

        QImage out;
        if (avcodec_receive_frame(ctx_, frame_) == 0)
        {
            const int w = frame_->width;
            const int h = frame_->height;
            if (!sws_ || swsW_ != w || swsH_ != h)
            {
                if (sws_)
                    sws_freeContext(sws_);
                sws_ = sws_getContext(w, h, AVPixelFormat(frame_->format), w, h, AV_PIX_FMT_BGRA,
                                      SWS_BILINEAR, nullptr, nullptr, nullptr);
                swsW_ = w;
                swsH_ = h;
            }
            if (sws_)
            {
                out = QImage(w, h, QImage::Format_ARGB32);
                uint8_t *dst[4] = {out.bits(), nullptr, nullptr, nullptr};
                int dstStride[4] = {int(out.bytesPerLine()), 0, 0, 0};
                sws_scale(sws_, frame_->data, frame_->linesize, 0, h, dst, dstStride);
            }
        }
        av_frame_unref(frame_);
        return out;
    }
}  // namespace tl
