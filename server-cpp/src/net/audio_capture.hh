#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::aux
{

    inline constexpr int kSampleRate = 48000;
    inline constexpr int kChannels = 2;
    inline constexpr int kBytesPerSample = 2;

    /**
 * 20ms 一块：延迟与包开销的平衡点。太大会增加延迟，太小会让 TCP
 * 写出很多小包。
 */
    inline constexpr int kChunkMs = 20;

    inline constexpr std::size_t kChunkBytes =
        static_cast<std::size_t>(kSampleRate) * static_cast<std::size_t>(kChannels)
        * static_cast<std::size_t>(kBytesPerSample) * static_cast<std::size_t>(kChunkMs) / 1000;

    static_assert(kChunkBytes == 3840, "48000*2*2*20/1000 = 3840");

    /**
 * 没指定 sink 时采哪个：PipeWire/PulseAudio 的"默认输出设备"。
 * 拼上 `.monitor` 后缀就得到默认 sink 的监听源。
 */
    inline constexpr std::string_view kDefaultSinkTarget = "@DEFAULT_AUDIO_SINK@";

    /**
 * 采集器接口。做成抽象类而不是回调，因为它的生命周期比回调长
 * （start → 多次 read_chunk → stop），且需要 stop 做清理。
 */
    class AudioCapture
    {
    public:
        virtual ~AudioCapture() = default;

        /**
     * 起采集。返回 false 表示采集工具不可用（parec / pw-record 没装，
     * 或 PipeWire socket 找不到）。
     */
        virtual auto start() -> bool = 0;

        /**
     * 读一块 PCM（正好 kChunkBytes）。
     * 返回 nullopt 表示采集真的结束了（对端停止 / 进程退出）。
     * **不能补零，也不能返回不足一块的数据**：
     * · 补零：在音频流中间插入静音会造成周期性的"咔哒"声
     * （用户听到的"电流声"多半就是它）；
     * · 返回不足一块：会被上层当成"采集结束"直接断开会话 ——
     * 这是最容易踩的坑，症状是音频播一秒就断。
     */
        virtual auto read_chunk() -> std::optional<std::vector<std::uint8_t>> = 0;

        /**
     * **零拷贝版本**：把正好 kChunkBytes 的 PCM 直接读进 dst。
     *
     * 返回 false 表示采集真的结束了（与 read_chunk 的 nullopt 同义）。
     * 默认实现退回 read_chunk + memcpy，保证旧实现/测试替身仍可用；
     * PipeWireCapture 覆盖它，把 parec 的输出直接读进调用方的缓冲 ——
     * 中间不经过 carry_、不分配 vector。
     */
        virtual auto read_into(std::span<std::uint8_t> dst) -> bool
        {
            if (dst.size() != kChunkBytes)
                return false;
            auto chunk = read_chunk();
            if (!chunk.has_value())
                return false;
            std::memcpy(dst.data(), chunk->data(), kChunkBytes);
            return true;
        }

        /** 采集进程的报错文本（连不上 PipeWire 之类只会写在这里）。 */
        virtual auto stderr_text() const -> std::string = 0;

        virtual auto stop() noexcept -> void = 0;
    };

    /**
 * 真实的 parec / pw-record 采集器。
 * `target` 是 sink 名（不含 `.monitor` 后缀）。**空串表示默认 sink**，
 * 会被替换成 kDefaultSinkTarget（`@DEFAULT_AUDIO_SINK@`）。
 * 别指望"空串会拼成 .monitor，反正后端会回退"：parec 确实会静默回退，
 * 但 pw-record 会退回**默认输入（麦克风）**，采到的是房间声音。
 * 显式写默认 sink 名才能让两种后端行为一致。
 */
    [[nodiscard]] auto make_pipewire_capture(std::string target = {})
        -> std::unique_ptr<AudioCapture>;

    /** 采集工具是否可用。 */
    [[nodiscard]] auto audio_capture_available() -> bool;

    /** 测试用的假采集器：从一个字节缓冲里按块吐，吐完返回 nullopt。 */
    class BufferCapture : public AudioCapture
    {
    public:
        explicit BufferCapture(std::vector<std::uint8_t> data) : data_(std::move(data)) {}

        auto start() -> bool override
        {
            started_ = true;
            return true;
        }

        auto read_chunk() -> std::optional<std::vector<std::uint8_t>> override;

        auto stderr_text() const -> std::string override { return {}; }

        auto stop() noexcept -> void override { started_ = false; }

        /** 还剩多少字节没吐出来。 */
        [[nodiscard]] auto remaining() const noexcept -> std::size_t { return data_.size() - pos_; }

    private:
        std::vector<std::uint8_t> data_;
        std::size_t pos_ = 0;
        bool started_ = false;
    };

    /**
 * 把任意长度的字节流按 kChunkBytes 切成整块。
 * 抽成独立函数是因为"攒够一整块才返回"这条规则是音频链路唯一的正确性
 * 约束，而它很容易被写错（按字节数返回、按时间返回都会踩）。
 * 语义：
 * · 缓冲区里够一块 → 取走一块，返回 true；
 * · 不够 → 什么都不动，返回 false（**不补零**）。
 */
    [[nodiscard]] auto take_chunk(std::vector<std::uint8_t> &carry, std::vector<std::uint8_t> &out)
        -> bool;

}  // namespace tethrlink::aux
