#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>

#include "Result.hh"

namespace tethrlink::metrics
{

    /**
 * 计数器的规范顺序。`snapshot()` 按这个顺序输出，日志与界面的列顺序
 * 因此不会因为遍历哈希表而抖动。
 */
    enum class Counter : std::uint8_t
    {
        FramesEncoded = 0,
        FramesSent,
        FramesDropped,
        DuplicatesSuppressed,
        QueueOverflows,
        KeyframeRequests,
        InputEventsReceived,
        InputEventsDropped,
        // mutter 真正提交给 PipeWire 的帧数 —— 注意这**不是** frames_encoded。
        // 管线里的 compositor 会拿最后一张旧帧按自己的时钟重复输出，于是
        // frames_encoded 永远是满帧率，而画面的实际更新率只有这里反映得出来。
        // 扩展虚拟屏严格 damage-driven，静默时这个值会掉到个位数（实测 5fps
        // 左右），而 frames_encoded 依旧是 90 —— 排查扩展卡顿时这是唯一
        // 能看穿"假流畅"的指标。
        FramesCaptured,
    };

    inline constexpr std::size_t kCounterCount =
        static_cast<std::size_t>(Counter::FramesCaptured) + 1;

    /**
 * 线上/日志里用的名字。改名等于改日志格式 —— 解析方（诊断脚本、
 * 客户端看板）会跟着坏。
 */
    inline constexpr std::array<std::string_view, kCounterCount> kCounterNames{
        "frames_encoded",        "frames_sent",          "frames_dropped",
        "duplicates_suppressed", "queue_overflows",      "keyframe_requests",
        "input_events_received", "input_events_dropped", "frames_captured",
    };

    /**
 * 名字 -> 枚举。名字集合很小（9 个），线性扫描比建哈希表更快，
 * 也不需要静态初始化期分配内存 —— 计数器可能在全局对象构造期就被用到。
 */
    [[nodiscard]] auto counter_from_name(std::string_view name) noexcept
        -> pse::Result<Counter, std::string_view>;

    [[nodiscard]] constexpr auto counter_name(Counter c) noexcept -> std::string_view
    {
        const auto i = static_cast<std::size_t>(c);
        return i < kCounterCount ? kCounterNames[i] : std::string_view{"<invalid>"};
    }

    class StreamMetrics
    {
    public:
        using Snapshot = std::array<std::int64_t, kCounterCount>;

        StreamMetrics() = default;

        StreamMetrics(const StreamMetrics &) = delete;
        StreamMetrics &operator=(const StreamMetrics &) = delete;
        StreamMetrics(StreamMetrics &&) = delete;
        StreamMetrics &operator=(StreamMetrics &&) = delete;

        /**
     * 加计数。枚举版本没有失败路径 —— 枚举值越界只可能来自把整数强转，
     * 那种情况直接忽略而不是让整条流在帧回调里炸掉。
     * 计数是有符号的：`drain()` 之类的路径会传负数做减法，
     * 无符号类型在那种地方会静默回绕成一个天文数字。
     */
        auto incr(Counter c, std::int64_t n = 1) -> void;

        /**
     * 按名字加，名字不认识返回 false。对 `EncodedFrameQueue` 的回调签名友好
     * （那个回调拿到的是 `const char*`，因为它不该依赖本头文件）。
     */
        [[nodiscard]] auto incr(std::string_view name, std::int64_t n = 1) -> bool;

        [[nodiscard]] auto snapshot() const -> Snapshot;
        void reset() noexcept;
        [[nodiscard]] auto get(Counter c) const noexcept -> std::int64_t;

    private:
        mutable std::mutex mutex_;
        Snapshot values_{};
    };

    /**
 * 把快照格式化成一行可读文本：
 * {'duplicates_suppressed': 2, 'frames_encoded': 1, ...}
 * 键按字典序，空快照输出 `{}`。
 * @note 格式细节（单引号、`': '` 与 `, ` 分隔、字典序）属于**输出契约**：
 * 诊断脚本按字符串解析它。改格式等于改接口。
 */
    [[nodiscard]] auto dump(const StreamMetrics::Snapshot &s) -> std::string;

}  // namespace tethrlink::metrics
