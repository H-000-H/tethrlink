#include "client/decoder.hh"

#include "client/protocol.hh"

#include <QDebug>
#include <algorithm>
#include <cstring>

#if defined(TETHRLINK_HAVE_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#endif

namespace tl
{
#if defined(_WIN32) && !defined(TETHRLINK_HAVE_FFMPEG)
    namespace
    {
        QImage nv12ToImage(const unsigned char *nv12, int w, int h, int stride)
        {
            if (!nv12 || w <= 0 || h <= 0)
                return {};
            const int pitch = stride > 0 ? stride : w;
            const unsigned char *yPlane = nv12;
            const unsigned char *uvPlane = nv12 + static_cast<std::size_t>(pitch) * h;

            QImage img(w, h, QImage::Format_ARGB32);
            for (int y = 0; y < h; ++y)
            {
                const unsigned char *yRow = yPlane + static_cast<std::size_t>(y) * pitch;
                const unsigned char *uvRow = uvPlane + static_cast<std::size_t>(y >> 1) * pitch;
                auto *dst = reinterpret_cast<unsigned char *>(img.scanLine(y));
                for (int x = 0; x < w; ++x)
                {
                    const int c = std::max(0, int(yRow[x]) - 16);
                    const int d = int(uvRow[(x & ~1)]) - 128;
                    const int e = int(uvRow[(x & ~1) + 1]) - 128;
                    // BT.709 定点转 BGRA（小端 ARGB32 内存序：B, G, R, A）
                    const int r = std::clamp((298 * c + 459 * e + 128) >> 8, 0, 255);
                    const int g = std::clamp((298 * c - 55 * d - 136 * e + 128) >> 8, 0, 255);
                    const int b = std::clamp((298 * c + 541 * d + 128) >> 8, 0, 255);
                    dst[x * 4 + 0] = static_cast<unsigned char>(b);
                    dst[x * 4 + 1] = static_cast<unsigned char>(g);
                    dst[x * 4 + 2] = static_cast<unsigned char>(r);
                    dst[x * 4 + 3] = 255;
                }
            }
            return img;
        }
    }  // namespace
#endif

    Decoder::~Decoder()
    {
        close();
    }

    void Decoder::close()
    {
#if defined(TETHRLINK_HAVE_FFMPEG)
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
#elif defined(_WIN32)
        if (mft_)
        {
            (void)mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft_->Release();
            mft_ = nullptr;
        }
        if (mfStarted_)
        {
            (void)MFShutdown();
            mfStarted_ = false;
        }
        outW_ = outH_ = outStride_ = 0;
#endif
    }

#if defined(_WIN32) && !defined(TETHRLINK_HAVE_FFMPEG)
    bool Decoder::configureMfOutput()
    {
        if (!mft_)
            return false;
        for (DWORD idx = 0;; ++idx)
        {
            IMFMediaType *mt = nullptr;
            const HRESULT hr = mft_->GetOutputAvailableType(outId_, idx, &mt);
            if (FAILED(hr) || !mt)
                break;
            GUID sub{};
            if (SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12)
            {
                const HRESULT shr = mft_->SetOutputType(outId_, mt, 0);
                UINT32 w = 0;
                UINT32 h = 0;
                (void)MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
                UINT32 stride = 0;
                (void)mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
                mt->Release();
                if (SUCCEEDED(shr))
                {
                    outW_ = int(w);
                    outH_ = int(h);
                    outStride_ = int(stride ? stride : w);
                    return true;
                }
                return false;
            }
            mt->Release();
        }
        return false;
    }
#endif

    bool Decoder::open(int codec)
    {
        close();
        codecId_ = codec;
        if (codec == proto::kCodecJpeg)
            return true;

#if defined(TETHRLINK_HAVE_FFMPEG)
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
        ctx_->thread_count = 0;
        if (avcodec_open2(ctx_, codec_, nullptr) < 0)
        {
            qWarning() << "avcodec_open2 失败";
            close();
            return false;
        }
        frame_ = av_frame_alloc();
        pkt_ = av_packet_alloc();
        return true;
#elif defined(_WIN32)
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET)))
            return false;
        mfStarted_ = true;

        const GUID subtype = codec == proto::kCodecH265 ? MFVideoFormat_HEVC : MFVideoFormat_H264;
        MFT_REGISTER_TYPE_INFO inType{MFMediaType_Video, subtype};
        IMFActivate **acts = nullptr;
        UINT32 count = 0;
        const HRESULT ehr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                                      MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &inType,
                                      nullptr, &acts, &count);
        if (FAILED(ehr) || count == 0)
        {
            if (acts)
                CoTaskMemFree(acts);
            close();
            return false;
        }
        IMFTransform *cand = nullptr;
        for (UINT32 i = 0; i < count; ++i)
            if (SUCCEEDED(acts[i]->ActivateObject(__uuidof(IMFTransform),
                                                  reinterpret_cast<void **>(&cand)))
                && cand)
                break;
        for (UINT32 i = 0; i < count; ++i)
            acts[i]->Release();
        CoTaskMemFree(acts);
        if (!cand)
        {
            close();
            return false;
        }

        IMFAttributes *attrs = nullptr;
        if (SUCCEEDED(cand->GetAttributes(&attrs)) && attrs)
        {
            (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            attrs->Release();
        }

        DWORD inId = 0;
        DWORD outId = 0;
        if (FAILED(cand->GetStreamIDs(1, &inId, 1, &outId)))
        {
            inId = 0;
            outId = 0;
        }

        IMFMediaType *inMt = nullptr;
        if (FAILED(MFCreateMediaType(&inMt)) || !inMt)
        {
            cand->Release();
            close();
            return false;
        }
        (void)inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)inMt->SetGUID(MF_MT_SUBTYPE, subtype);
        const HRESULT shr = cand->SetInputType(inId, inMt, 0);
        inMt->Release();
        if (FAILED(shr))
        {
            cand->Release();
            close();
            return false;
        }

        mft_ = cand;
        inId_ = inId;
        outId_ = outId;
        (void)configureMfOutput();
        (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
#else
        return false;
#endif
    }

    QImage Decoder::decode(const QByteArray &au)
    {
        if (au.isEmpty())
            return {};

        if (codecId_ == proto::kCodecJpeg)
            return QImage::fromData(au, "JPG");

#if defined(TETHRLINK_HAVE_FFMPEG)
        if (!ctx_ || !frame_ || !pkt_)
            return {};

        pkt_->data = reinterpret_cast<uint8_t *>(const_cast<char *>(au.constData()));
        pkt_->size = int(au.size());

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
#elif defined(_WIN32)
        if (!mft_)
            return {};

        IMFSample *inSample = nullptr;
        IMFMediaBuffer *inBuf = nullptr;
        if (FAILED(MFCreateSample(&inSample)) || !inSample)
            return {};
        if (FAILED(MFCreateMemoryBuffer(DWORD(au.size()), &inBuf)) || !inBuf)
        {
            inSample->Release();
            return {};
        }
        BYTE *dst = nullptr;
        if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr)) && dst)
        {
            std::memcpy(dst, au.constData(), static_cast<std::size_t>(au.size()));
            (void)inBuf->Unlock();
            (void)inBuf->SetCurrentLength(DWORD(au.size()));
        }
        (void)inSample->AddBuffer(inBuf);
        inBuf->Release();
        const HRESULT phr = mft_->ProcessInput(inId_, inSample, 0);
        inSample->Release();
        if (FAILED(phr) && phr != MF_E_NOTACCEPTING)
            return {};

        QImage result;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            MFT_OUTPUT_STREAM_INFO info{};
            (void)mft_->GetOutputStreamInfo(outId_, &info);
            const bool provides =
                (info.dwFlags
                 & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))
                != 0;
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = outId_;
            IMFSample *allocSample = nullptr;
            if (!provides)
            {
                if (FAILED(MFCreateSample(&allocSample)) || !allocSample)
                    break;
                IMFMediaBuffer *ob = nullptr;
                const DWORD need = std::max<DWORD>(
                    info.cbSize, DWORD(std::max(1, outW_) * std::max(1, outH_) * 2));
                if (FAILED(MFCreateMemoryBuffer(need, &ob)) || !ob)
                {
                    allocSample->Release();
                    break;
                }
                (void)allocSample->AddBuffer(ob);
                ob->Release();
                odb.pSample = allocSample;
            }
            DWORD status = 0;
            const HRESULT ohr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents)
                odb.pEvents->Release();
            if (ohr == MF_E_TRANSFORM_STREAM_CHANGE)
            {
                if (odb.pSample)
                    odb.pSample->Release();
                else if (allocSample)
                    allocSample->Release();
                if (!configureMfOutput())
                    break;
                continue;
            }
            if (SUCCEEDED(ohr) && odb.pSample)
            {
                IMFMediaBuffer *outBuf = nullptr;
                if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&outBuf)) && outBuf)
                {
                    BYTE *p = nullptr;
                    DWORD cur = 0;
                    if (SUCCEEDED(outBuf->Lock(&p, nullptr, &cur)) && p && outW_ > 0 && outH_ > 0)
                    {
                        result = nv12ToImage(p, outW_, outH_, outStride_);
                        (void)outBuf->Unlock();
                    }
                    outBuf->Release();
                }
            }
            if (odb.pSample)
                odb.pSample->Release();
            else if (allocSample)
                allocSample->Release();
            break;
        }
        return result;
#else
        return {};
#endif
    }
}  // namespace tl
