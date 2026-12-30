#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>

#include "core/expected.hh"

namespace tethrlink::net
{

    /**
 * 默认端口是 P+1 = 51138。写成常量而不是从主端口算：手动启动时不需要
 * 再知道主端口是多少。
 */
    inline constexpr std::uint16_t kDefaultSpeedtestPort = 51138;

    /** 每次连接发多久。 */
    inline constexpr double kTestDurationS = 2.0;

    /**
 * 每次 send 的块大小：64 KiB。再大就要考虑单个 send 被内核截断，
 * 吞吐读数会抖。
 */
    inline constexpr std::size_t kSpeedtestChunkBytes = 1u << 16;

    /** 时钟：返回 monotonic 秒数。注入假时钟就能跳过真实等待。 */
    using ClockFn = std::function<double()>;

    /**
 * 发送一块。返回实际发出去的字节数（对应 `conn.send()` 的返回值），
 * 0 或负数表示对端关闭 —— 循环应当提前结束。
 * 注意：这里故意**不**用 `Result<size_t>`。发不动了（对端关闭、EPIPE）
 * 就返回 0 表示"收工"—— 测速端点没有"失败要上报"的语义，把 socket
 * 错误一路抛上去只会让调用方多写一层无意义的错误分支。
 */
    using SendChunkFn = std::function<std::size_t(std::span<const std::uint8_t>)>;

    /** 会话结束时的收尾（SHUT_WR + close）。测试注入空实现，避免碰真 fd。 */
    using FinishFn = std::function<void()>;

    struct SpeedtestIo
    {
        ClockFn now;
        SendChunkFn send;
        FinishFn finish;
    };

    struct ServeResult
    {
        std::size_t chunks = 0;
        std::size_t bytes = 0;
        // true 表示跑满 2 秒，false 表示发送失败提前结束。
        bool completed = false;
    };

    /**
 * 纯逻辑：一直发到 deadline。
 * 判定顺序是**先判时间再发**。反过来（do-while）会多发一块，2 秒窗口
 * 变成 2.000x 秒，块数统计会差 1 —— 而块数正是这个端点的判据。
 */
    [[nodiscard]] auto serve_once(const SpeedtestIo &io) -> ServeResult;

    /**
 * 后台监听。绑定失败返回 Error，由调用方决定只警告还是退出 ——
 * 作为子命令运行时退出更合适，作为主服务的附加服务则只该警告。
 */
    class SpeedtestServer
    {
    public:
        explicit SpeedtestServer(std::uint16_t port = kDefaultSpeedtestPort);
        ~SpeedtestServer();

        SpeedtestServer(const SpeedtestServer &) = delete;
        auto operator=(const SpeedtestServer &) -> SpeedtestServer & = delete;

        [[nodiscard]] auto start() -> Result<bool>;
        auto stop() noexcept -> void;

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::net
