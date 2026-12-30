#pragma once

#include <QByteArray>
#include <QImage>

struct AVCodec;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

namespace tl
{
    // / 解码器：H.264/H.265 走 FFmpeg；JPEG 走 Qt 自带解码。
    // / 服务端发来的是「一个访问单元」，h264parse 已带 config-interval=-1，
    // / 所以每个 IDR 自带 SPS/PPS，不需要额外 extradata。
    class Decoder
    {
    public:
        Decoder() = default;
        ~Decoder();
        Decoder(const Decoder &) = delete;
        Decoder &operator=(const Decoder &) = delete;

        bool open(int codec);  // proto::kCodecH264 / kCodecH265 / kCodecAv1 / kCodecJpeg
        QImage decode(const QByteArray &au);
        void close();

    private:
        const AVCodec *codec_ = nullptr;
        AVCodecContext *ctx_ = nullptr;
        AVFrame *frame_ = nullptr;
        AVPacket *pkt_ = nullptr;
        SwsContext *sws_ = nullptr;
        int swsW_ = 0, swsH_ = 0;
        int codecId_ = 0;
    };
}  // namespace tl
