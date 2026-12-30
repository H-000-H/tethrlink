#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "proto/input_protocol.hh"

namespace tethrlink::proto
{

    /**
 * 持续分发速率上限（每秒多少条输入消息）。
 * 注意这是**持续**上限，不是硬上限 —— 手势会在一瞬间产生一串
 * 互相耦合的事件（按下 + 移动 + 抬起 + 滚动），如果每条都按这个速率
 * 掐，一次正常点击的 press 会静默地永远到不了桌面。
 */
    inline constexpr double kInputDispatchRateHz = 200.0;

    /**
 * 令牌桶的突发容量：允许瞬间放行这么多条，用来吸收单个手势的
 * 耦合事件。超过之后才受 kInputDispatchRateHz 约束。
 */
    inline constexpr int kInputDispatchBurst = 20;

    /**
 * 缓冲区里"还没成帧的残余字节"的上限。
 * 判的是**拆分之后剩下的余量**，不是收到的总量 —— 正常数据无论多大，
 * 只要能成帧就会被消费掉，不占这个额度。超过它说明对端发了一个
 * length 声称很大却永远发不完的头（或者干脆是垃圾流），此时把余量
 * 整个丢掉，让下一帧从下一次 read 重新同步，而不是无限增长。
 * 257 来自 `_HEADER(2) + 255`（单条消息的最大长度），也就是"一个满长
 * 消息的总字节数"。
 * ⚠ **这个上限用帧格式本身就算不出来**（穷举验证过）：
 * 帧是 type(1) + length(1) + payload(length)，单条最长 257。
 * parse 之后余量最多是"头 2 字节 + 254 载荷" = 256（差 1 字节才成帧），
 * 而这里判的是 `remainder > 257`，**永远为假**。
 * 所以这是一条**不可达**的防御分支，留着只是防御性写法，
 * 不是为了兜住某个真实场景。
 * 真要让这个分支有意义，得把 length 改成 2 字节（单条最长 65537）——
 * 那时这里的上限也要跟着改，否则超长消息会被当成畸形丢掉。
 */
    inline constexpr std::size_t kInputBufferCapBytes = 257;

    /**
 * 令牌桶。
 * 语义（三步都不可省，顺序也不能换）：
 * elapsed = max(0, now - last)      ← 时钟回拨时钳到 0
 * tokens  = min(capacity, tokens + elapsed * rate)
 * if tokens >= 1: tokens -= 1; return true
 * else: return false
 * 时钟注入点：默认用 steady_clock，测试传假时钟就能瞬间跑完
 * "1 秒内最多放行多少条"这类断言，不需要真的等。
 */
    class RateLimiter
    {
    public:
        using Clock = std::function<double()>;

        explicit RateLimiter(double rate_hz = kInputDispatchRateHz, int burst = kInputDispatchBurst,
                             Clock now = {});

        /** 取一个令牌。true = 允许这次分发。 */
        [[nodiscard]] auto allow() -> bool;

        /** 当前剩余令牌（测试用；真实逻辑不需要）。 */
        [[nodiscard]] auto tokens() const noexcept -> double { return tokens_; }

    private:
        double rate_;
        double capacity_;
        double tokens_;
        double last_;
        Clock now_;
    };

    /** `accumulate_input_buffer` 的结果。 */
    struct AccumulateResult
    {
        // 本次拼出来的完整消息。
        std::vector<input::Message> messages;
        // 需要带到下一次 read 的余量。**溢出时为空**。
        std::vector<std::uint8_t> buffer;
        // true 表示余量超过 kInputBufferCapBytes，已被丢弃。
        bool overflowed = false;
        // 已被成帧消费掉的字节数（测试用来核对拆分位置）。
        std::size_t consumed_bytes = 0;
    };

    /** 把新读到的 `chunk` 接到 `buffer` 后面，拆出完整消息，并对余量限长。 */
    [[nodiscard]] auto accumulate_input_buffer(std::span<const std::uint8_t> buffer,
                                               std::span<const std::uint8_t> chunk)
        -> AccumulateResult;

}  // namespace tethrlink::proto
