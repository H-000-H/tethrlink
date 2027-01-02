#pragma once

#include <QByteArray>
#include <QImage>

#if defined(TETHRLINK_HAVE_FFMPEG)
struct AVCodec;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
#elif defined(_WIN32)
struct IMFTransform;
#endif

namespace tl
{
    /**
     * 桌面端视频解码器：
     *   · Linux / 带 FFmpeg 的构建：FFmpeg（H.264 / H.265 / AV1）+ Qt JPEG；
     *   · Windows 零外部依赖构建：Media Foundation（H.264 / H.265）+ Qt JPEG。
     */
    class Decoder
    {
    public:
        Decoder() = default;
        ~Decoder();

        bool open(int codec);
        void close();
        QImage decode(const QByteArray &au);

    private:
        int codecId_ = 0;

#if defined(TETHRLINK_HAVE_FFMPEG)
        const AVCodec *codec_ = nullptr;
        AVCodecContext *ctx_ = nullptr;
        AVFrame *frame_ = nullptr;
        AVPacket *pkt_ = nullptr;
        SwsContext *sws_ = nullptr;
        int swsW_ = 0;
        int swsH_ = 0;
#elif defined(_WIN32)
        bool mfStarted_ = false;
        IMFTransform *mft_ = nullptr;
        unsigned long inId_ = 0;
        unsigned long outId_ = 0;
        int outW_ = 0;
        int outH_ = 0;
        int outStride_ = 0;
        bool configureMfOutput();
#endif
    };
}  // namespace tl
