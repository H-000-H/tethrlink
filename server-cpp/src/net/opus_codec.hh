#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace tethrlink::aux
{

    /**
 * 音频链路：Opus 编解码（服务端编码 / 客户端解码）。
 *
 * ## 为什么换掉 PCM
 *
 * 旧链路每 20ms 发 3840 字节裸 PCM（48kHz 立体声 s16）= **1.536 Mbps**。
 * 客厅投屏时音视频总带宽里音频占了 5~6%，而且 PCM 没有任何丢包隐藏 ——
 * 丢一块就是一段空白（爆音）。Opus 在 96~128kbps 下听感透明，同延迟
 * （20ms 帧，RESTRICTED_LOWDELAY 模式编码器前瞻为 0），丢包时还能用
 * 解码器内置的 PLC 把缺损补齐。
 *
 * ## 采样参数
 *
 * 48kHz / 立体声 / 20ms 一帧 = 960 采样/声道。与旧 PCM 帧一一对应，
 * 所以音频链路的节奏（20ms 一块）完全不变，只是载荷变小了。
 *
 * ## 编解码器对象
 *
 * libopus 的 `OpusEncoder` / `OpusDecoder` **不是线程安全的**，也不需要
 * 反复创建（创建要分配内部状态）。这里给一个薄封装：构造时创建、析构时
 * 释放，一帧一次 `encode()` / `decode()`。调用方自己保证单线程使用
 * （音频采集线程 / 客户端音频线程本来就各只有一个）。
 */

    inline constexpr int kOpusSampleRate = 48000;
    inline constexpr int kOpusChannels = 2;
    inline constexpr int kOpusFrameMs = 20;
    inline constexpr int kOpusFrameSamples = kOpusSampleRate * kOpusFrameMs / 1000;  // 960
    /** 20ms PCM 一块的字节数（48k×2ch×16bit）。 */
    inline constexpr std::size_t kOpusPcmBytes =
        static_cast<std::size_t>(kOpusFrameSamples) * kOpusChannels * 2;  // 3840
    /** 单帧压缩后上限。96kbps 下 20ms 约 240B，留足余量给 VBR 尖峰。 */
    inline constexpr std::size_t kOpusMaxPacket = 1500;

    class OpusEncoder
    {
    public:
        /**
     * 比特率：96kbps。实测 48k 立体声在 96k 已经听不出和 PCM 的差别
     * （官方建议音乐 ≥96k、语音 ≥32k）；再低（如 64k）高频会发闷。
     */
        explicit OpusEncoder(int bitrate_bps = 96000);
        ~OpusEncoder();

        OpusEncoder(const OpusEncoder &) = delete;
        auto operator=(const OpusEncoder &) -> OpusEncoder & = delete;

        [[nodiscard]] auto ok() const noexcept -> bool { return enc_ != nullptr; }

        /**
     * 编一帧。`pcm` 必须正好 kOpusPcmBytes（3840）字节的 s16le 交错 PCM。
     * 返回写进 `out` 的字节数（>0）；失败返回 -1。
     */
        auto encode(std::span<const std::uint8_t> pcm, std::span<std::uint8_t> out) -> int;

    private:
        void *enc_ = nullptr;  // OpusEncoder*（放 void* 避免头文件依赖 opus.h）
    };

    class OpusDecoder
    {
    public:
        OpusDecoder();
        ~OpusDecoder();

        OpusDecoder(const OpusDecoder &) = delete;
        auto operator=(const OpusDecoder &) -> OpusDecoder & = delete;

        [[nodiscard]] auto ok() const noexcept -> bool { return dec_ != nullptr; }

        /**
     * 解一帧，输出 s16le 交错 PCM 到 `out`（必须 >= kOpusPcmBytes）。
     * 返回写成字节数（通常 3840）；失败返回 -1。
     *
     * `lost=true` 时做丢包隐藏（PLC）：不读 packet，只用解码器内部状态
     * 合成这一帧，避免丢包处出现硬断点。
     */
        auto decode(std::span<const std::uint8_t> packet, std::span<std::uint8_t> out,
                    bool lost = false) -> int;

    private:
        void *dec_ = nullptr;  // OpusDecoder*
    };

}  // namespace tethrlink::aux
