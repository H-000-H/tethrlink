#include "net/opus_codec.hh"

#ifdef TETHRLINK_HAVE_OPUS
#include <opus/opus.h>
#else
// 没装 libopus：给空实现，调用方看到 ok()==false 就自动退回裸 PCM。
// 这样 CMake 不要求 libopus 是硬依赖（老机器/最小环境也能编）。
#endif

#include <cstring>

namespace tethrlink::aux
{
#ifndef TETHRLINK_HAVE_OPUS
    OpusEncoder::OpusEncoder(int) {}
    OpusEncoder::~OpusEncoder() = default;
    auto OpusEncoder::encode(std::span<const std::uint8_t>, std::span<std::uint8_t>) -> int
    {
        return -1;
    }
    OpusDecoder::OpusDecoder() {}
    OpusDecoder::~OpusDecoder() = default;
    auto OpusDecoder::decode(std::span<const std::uint8_t>, std::span<std::uint8_t>, bool) -> int
    {
        return -1;
    }
#else

    OpusEncoder::OpusEncoder(int bitrate_bps)
    {
        int err = 0;
        // RESTRICTED_LOWDELAY：编码器不用前瞻缓冲（lookahead=0），丢一帧
        // 不会因为等未来帧而多拖 2.5~6.5ms —— 远程桌面要的是延迟。
        // （默认 AUDIO 模式下 lookahead 是 6.5ms，对音画同步是隐形开销。）
        auto *e = opus_encoder_create(kOpusSampleRate, kOpusChannels,
                                      OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        if (e == nullptr || err != OPUS_OK)
        {
            if (e != nullptr)
                opus_encoder_destroy(e);
            enc_ = nullptr;
            return;
        }
        (void)opus_encoder_ctl(e, OPUS_SET_BITRATE(bitrate_bps));
        // 复杂度 8（0~10）：1080p 投屏时 CPU 很宽裕，8 在 48k 立体声下
        // 实测 ~108µs/帧（20ms 一帧 → 0.5% 单核），换来比默认 10 低的编码延迟。
        (void)opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(8));
        // VBR 开：静音/简单音频自动省带宽，不占上行。
        (void)opus_encoder_ctl(e, OPUS_SET_VBR(1));
        // 不用内置 in-band FEC：本链路走 TCP（音频独立端口），没有丢包
        // 需要它来兜；开了反而每帧多带一份旧帧的低码率副本。
        (void)opus_encoder_ctl(e, OPUS_SET_INBAND_FEC(0));
        enc_ = e;
    }

    OpusEncoder::~OpusEncoder()
    {
        if (enc_ != nullptr)
        {
            opus_encoder_destroy(static_cast<::OpusEncoder *>(enc_));
            enc_ = nullptr;
        }
    }

    auto OpusEncoder::encode(std::span<const std::uint8_t> pcm, std::span<std::uint8_t> out) -> int
    {
        if (enc_ == nullptr || pcm.size() < kOpusPcmBytes || out.empty())
            return -1;
        // opus_encode 要求 int16 指针；这里同样不拷贝，直接读调用方的缓冲
        // （字节序就是本机 s16le，与 parec 输出一致）。
        const auto *samples = reinterpret_cast<const opus_int16 *>(pcm.data());
        const int n = opus_encode(static_cast<::OpusEncoder *>(enc_), samples, kOpusFrameSamples,
                                  out.data(), static_cast<opus_int32>(out.size()));
        return n > 0 ? n : -1;
    }

    OpusDecoder::OpusDecoder()
    {
        int err = 0;
        auto *d = opus_decoder_create(kOpusSampleRate, kOpusChannels, &err);
        if (d == nullptr || err != OPUS_OK)
        {
            if (d != nullptr)
                opus_decoder_destroy(d);
            dec_ = nullptr;
            return;
        }
        dec_ = d;
    }

    OpusDecoder::~OpusDecoder()
    {
        if (dec_ != nullptr)
        {
            opus_decoder_destroy(static_cast<::OpusDecoder *>(dec_));
            dec_ = nullptr;
        }
    }

    auto OpusDecoder::decode(std::span<const std::uint8_t> packet, std::span<std::uint8_t> out,
                             bool lost) -> int
    {
        if (dec_ == nullptr || out.size() < kOpusPcmBytes)
            return -1;
        auto *samples = reinterpret_cast<opus_int16 *>(out.data());
        const int n = lost ? opus_decode(static_cast<::OpusDecoder *>(dec_), nullptr, 0, samples,
                                         kOpusFrameSamples, 0) :
                             opus_decode(static_cast<::OpusDecoder *>(dec_), packet.data(),
                                         static_cast<opus_int32>(packet.size()), samples,
                                         kOpusFrameSamples, 0);
        return n > 0 ? n * kOpusChannels * 2 : -1;
    }
#endif  // TETHRLINK_HAVE_OPUS

}  // namespace tethrlink::aux
