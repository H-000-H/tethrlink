#include "proto/input_dispatch.hh"

#include <algorithm>
#include <chrono>
#include <utility>

namespace tethrlink::proto
{
    namespace
    {

        [[nodiscard]] auto steady_seconds() -> double
        {
            using namespace std::chrono;
            return duration<double>(steady_clock::now().time_since_epoch()).count();
        }

    }  // namespace

    RateLimiter::RateLimiter(double rate_hz, int burst, Clock now)
        : rate_(rate_hz),
          capacity_(static_cast<double>(burst)),
          tokens_(static_cast<double>(burst)),
          last_(now ? now() : steady_seconds()),
          now_(std::move(now))
    {
    }

    auto RateLimiter::allow() -> bool
    {
        const double t = now_ ? now_() : steady_seconds();
        // 钳到 0：monotonic 时钟正常情况下不会回退，但注入的假时钟
        // （或者某些虚拟化环境）可能给出更小的值。不钳的话 tokens 会被
        // 减成负数，之后要很久才能恢复 —— 表现为"输入卡住几秒"。
        const double elapsed = std::max(0.0, t - last_);
        last_ = t;
        tokens_ = std::min(capacity_, tokens_ + elapsed * rate_);
        if (tokens_ >= 1.0)
        {
            tokens_ -= 1.0;
            return true;
        }
        return false;
    }

    auto accumulate_input_buffer(std::span<const std::uint8_t> buffer,
                                 std::span<const std::uint8_t> chunk) -> AccumulateResult
    {
        AccumulateResult out;

        // 先拼成一个新串再解析，代价是每次多一次拷贝。输入消息都很小
        // （最多 257 字节），不值得为省这次拷贝引入双缓冲拼接的复杂度 ——
        // 那种写法一旦算错边界，坏的是输入流本身。
        std::vector<std::uint8_t> combined;
        combined.reserve(buffer.size() + chunk.size());
        combined.insert(combined.end(), buffer.begin(), buffer.end());
        combined.insert(combined.end(), chunk.begin(), chunk.end());

        const auto split =
            input::split(std::span<const std::uint8_t>(combined.data(), combined.size()));
        out.messages = split.messages;
        out.consumed_bytes = split.consumed;

        const std::size_t remainder = combined.size() - split.consumed;
        if (remainder > kInputBufferCapBytes)
        {
            // 超限 → 余量整个丢掉，让下一帧从下一次 read 重新同步。
            // 保留 buffer 才是危险的：那个"声称很大却发不完"的头会一直
            // 待在这里，每次 read 都在后面追加，内存无上限。
            out.buffer.clear();
            out.overflowed = true;
            return out;
        }
        out.buffer.assign(combined.begin() + static_cast<std::ptrdiff_t>(split.consumed),
                          combined.end());
        return out;
    }

}  // namespace tethrlink::proto
