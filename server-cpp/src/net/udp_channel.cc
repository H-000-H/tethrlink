#include "net/udp_channel.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace tethrlink::net
{

    auto is_poke(std::span<const std::uint8_t> data) noexcept -> bool
    {
        /** 只比前缀。空数据、短于 5 字节的都不是。 */
        return data.size() >= kPokeMagic.size()
            && std::memcmp(data.data(), kPokeMagic.data(), kPokeMagic.size()) == 0;
    }

    auto parse_poke_return_endpoints(std::span<const std::uint8_t> data) -> std::vector<Endpoint>
    {
        std::vector<Endpoint> out;
        if (!is_poke(data))
            return out;
        std::size_t off = kPokeMagic.size();
        while (off + 6 <= data.size() && out.size() < 8)
        {
            const std::uint32_t ip = (static_cast<std::uint32_t>(data[off]) << 24)
                                   | (static_cast<std::uint32_t>(data[off + 1]) << 16)
                                   | (static_cast<std::uint32_t>(data[off + 2]) << 8)
                                   | static_cast<std::uint32_t>(data[off + 3]);
            const std::uint16_t port =
                static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[off + 4]) << 8)
                                           | static_cast<std::uint16_t>(data[off + 5]));
            off += 6;
            const Ipv4 addr{ip};
            if (port == 0 || addr.is_loopback() || addr.is_unspecified() || addr.is_link_local())
                continue;
            const Endpoint ep{addr, port};
            if (std::find(out.begin(), out.end(), ep) == out.end())
                out.push_back(ep);
        }
        return out;
    }

    auto punch_reply(const crypto::SessionKeys &keys, std::uint32_t reply_tag)
        -> std::optional<std::vector<std::uint8_t>>
    {
        const RudpCodec codec{keys};
        /** T_PONG, flags=0, seq=reply_tag, base=0, frame=0, index=0, total=0, "hello" */
        static constexpr std::string_view kHello = "hello";
        return codec.seal(
            kTypePong, 0, reply_tag, 0, 0, 0, 0,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(kHello.data()),
                                          kHello.size()));
    }

    auto judge_punch_packet(std::span<const std::uint8_t> data, const RudpCodec &codec) noexcept
        -> PunchVerdict
    {
        if (is_poke(data))
            return PunchVerdict::Poke;
        /**
     * 顺手兜一下：任何能验签通过的 RUDP 包同样意味着对端已确定。
     * 用 try_ 语义 —— open() 是 noexcept 的（内部就是位运算和 HMAC），
     * 不分配内存也就不会抛。
     */
        if (codec.open(data).has_value())
            return PunchVerdict::AuthPacket;
        return PunchVerdict::Ignore;
    }

    // ── PunchWaiter ─────────────────────────────────────────────────────────────

    class PunchWaiter::Impl
    {
    public:
        Impl(int fd, const crypto::SessionKeys &keys, double window_s,
             std::vector<Endpoint> proactive_peers)
            : fd_(fd),
              wake_fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
              keys_(keys),
              codec_(keys),
              window_s_(window_s),
              proactive_peers_(std::move(proactive_peers))
        {
        }

        ~Impl()
        {
            stop_and_join();
            if (wake_fd_ >= 0)
            {
                ::close(wake_fd_);
                wake_fd_ = -1;
            }
        }

        Impl(const Impl &) = delete;
        auto operator=(const Impl &) -> Impl & = delete;

        [[nodiscard]] auto start() -> bool
        {
            bool expected = false;
            if (!started_.compare_exchange_strong(expected, true))
                return true;  // 已经起过了
            try
            {
                thread_ = std::thread{[this] { run(); }};
            }
            catch (...)
            {
                // EAGAIN / 资源耗尽。调用方应放弃 P2P。
                started_.store(false);
                return false;
            }
            return true;
        }

        auto stop() noexcept -> void
        {
            stop_.store(true, std::memory_order_release);
            if (wake_fd_ >= 0)
            {
                const std::uint64_t one = 1;
                (void)::write(wake_fd_, &one, sizeof(one));
            }
            done_cv_.notify_all();
        }

        auto join(double timeout_s) noexcept -> void
        {
            (void)timeout_s;
            if (!thread_.joinable() || thread_.get_id() == std::this_thread::get_id())
                return;
            {
                std::lock_guard lock(mu_);
                force_deadline_now_ = true;
            }
            stop();
            thread_.join();
        }

        [[nodiscard]] auto wait(double timeout_s) -> PunchResult
        {
            std::unique_lock lock(mu_);
            // 等 done_ 或 deadline。不能用 done_cv_.wait_for 无条件，
            // 因为 stop() 也会 notify —— 那时 done_ 仍为 false，
            // 需要循环重判。
            if (!done_cv_.wait_for(lock, std::chrono::duration<double>(timeout_s),
                                   [this] { return done_; }))
            {
                // 线程可能正停在确认阶段 —— 那时 reason_ 已经是 OneWay，
                // 带上它调用方才能区分"压根没收到包"和"只进不出"。
                return PunchResult{std::nullopt, reason_};
            }
            return PunchResult{peer_, reason_, fast_mac_};
        }

        [[nodiscard]] auto done() const noexcept -> bool
        {
            std::lock_guard lock(mu_);
            return done_;
        }

    private:
        auto run() -> void
        {
            // 事件驱动 poll(fd_, wake_fd_)：stop()/join() 经 eventfd 零延迟唤醒，
            // 主动探针按精确剩余毫秒定时触发，不再用 50ms SO_RCVTIMEO 轮询。
            static constexpr std::string_view kHello = "hello";
            const auto hello_span = std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>(kHello.data()), kHello.size());
            std::array<std::uint8_t, 64> reply0_buf{};
            const std::size_t reply0_len =
                codec_.seal_into(kTypePong, 0, 0, 0, 0, 0, 0, hello_span, reply0_buf);
            std::array<std::uint8_t, 64> reply_scratch{};

            const auto poke_deadline =
                std::chrono::steady_clock::now() + std::chrono::duration<double>(window_s_);
            const auto confirm_window =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(kConfirmS));
            std::optional<std::chrono::steady_clock::time_point> confirm_until;
            std::vector<Endpoint> poke_return_eps;
            auto next_probe = std::chrono::steady_clock::time_point{};

            std::array<std::uint8_t, 2048> buf{};

            while (!stop_.load(std::memory_order_acquire))
            {
                const auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard lock(mu_);
                    if (force_deadline_now_)
                        break;
                }
                const auto active_deadline = confirm_until ? *confirm_until : poke_deadline;
                if (now >= active_deadline)
                {
                    finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
                    return;
                }
                // 双向同时打洞：向客户端握手前上报的 STUN 公网端点主动发预签名 PONG。
                if (!proactive_peers_.empty() && reply0_len > 0 && now >= next_probe)
                {
                    for (const auto &ep : proactive_peers_)
                    {
                        struct sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port = htons(ep.port);
                        dst.sin_addr.s_addr = htonl(ep.address.value);
                        (void)::sendto(fd_, reply0_buf.data(), reply0_len, MSG_NOSIGNAL,
                                       reinterpret_cast<const struct sockaddr *>(&dst),
                                       sizeof(dst));
                    }
                    next_probe = now + std::chrono::milliseconds(80);
                }

                auto next_wake = active_deadline;
                if (!proactive_peers_.empty() && next_probe < next_wake)
                    next_wake = next_probe;
                auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   next_wake - std::chrono::steady_clock::now())
                                   .count();
                if (wait_ms < 1)
                    wait_ms = 1;

                struct pollfd pfds[2]{};
                pfds[0].fd = fd_;
                pfds[0].events = POLLIN;
                pfds[1].fd = wake_fd_;
                pfds[1].events = POLLIN;
                const int pr = ::poll(pfds, wake_fd_ >= 0 ? 2 : 1, static_cast<int>(wait_ms));
                if (pr < 0)
                {
                    if (errno == EINTR)
                        continue;
                    finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
                    return;
                }
                if (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0)
                    break;
                if (pr == 0 || (pfds[0].revents & POLLIN) == 0)
                {
                    if ((pfds[0].revents & (POLLERR | POLLNVAL | POLLHUP)) != 0)
                    {
                        finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
                        return;
                    }
                    continue;
                }

                for (;;)
                {
                    struct sockaddr_in src{};
                    socklen_t src_len = sizeof(src);
                    const auto n = ::recvfrom(fd_, buf.data(), buf.size(), MSG_DONTWAIT,
                                              reinterpret_cast<struct sockaddr *>(&src), &src_len);
                    if (n < 0)
                    {
                        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                            break;
                        finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
                        return;
                    }
                    if (n == 0 || src.sin_family != AF_INET)
                        continue;

                    const auto data =
                        std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n));
                    const Endpoint peer{Ipv4{ntohl(src.sin_addr.s_addr)}, ntohs(src.sin_port)};

                    if (is_poke(data))
                    {
                        const auto embedded = parse_poke_return_endpoints(data);
                        if (!embedded.empty())
                            poke_return_eps = embedded;

                        bool any_sent = false;
                        if (reply0_len > 0)
                        {
                            struct sockaddr_in dst{};
                            dst.sin_family = AF_INET;
                            dst.sin_port = src.sin_port;
                            dst.sin_addr = src.sin_addr;
                            if (::sendto(fd_, reply0_buf.data(), reply0_len, MSG_NOSIGNAL,
                                         reinterpret_cast<const struct sockaddr *>(&dst),
                                         sizeof(dst))
                                >= 0)
                            {
                                any_sent = true;
                            }
                        }
                        for (std::size_t i = 0; i < poke_return_eps.size(); ++i)
                        {
                            const auto &ep = poke_return_eps[i];
                            if (ep == peer)
                                continue;
                            const std::size_t rlen =
                                codec_.seal_into(kTypePong, 0, static_cast<std::uint32_t>(i + 1), 0,
                                                 0, 0, 0, hello_span, reply_scratch);
                            if (rlen > 0)
                            {
                                struct sockaddr_in dst{};
                                dst.sin_family = AF_INET;
                                dst.sin_port = htons(ep.port);
                                dst.sin_addr.s_addr = htonl(ep.address.value);
                                if (::sendto(fd_, reply_scratch.data(), rlen, MSG_NOSIGNAL,
                                             reinterpret_cast<const struct sockaddr *>(&dst),
                                             sizeof(dst))
                                    >= 0)
                                {
                                    any_sent = true;
                                }
                            }
                        }
                        if (any_sent && !confirm_until)
                        {
                            confirm_until = std::chrono::steady_clock::now() + confirm_window;
                            std::lock_guard lock(mu_);
                            reason_ = PunchFailure::OneWay;
                        }
                        continue;
                    }

                    // 单次验签（不再先 judge_punch_packet 再 codec_.open 二次 HMAC）：
                    const auto pkt = codec_.open(data);
                    if (!pkt.has_value())
                        continue;

                    Endpoint chosen = peer;
                    if (pkt->header.base >= 1 && pkt->header.base <= poke_return_eps.size())
                        chosen = poke_return_eps[pkt->header.base - 1];
                    const bool want_fast_mac = (pkt->header.flags & kFlagFastMac) != 0U;
                    {
                        std::lock_guard lock(mu_);
                        if (done_)
                            return;
                        peer_ = chosen;
                        reason_ = PunchFailure::None;
                        fast_mac_ = want_fast_mac;
                        done_ = true;
                    }
                    done_cv_.notify_all();
                    return;
                }
            }
            finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
        }

        /** 记一个失败结论并唤醒 wait()。 */
        auto finish(PunchFailure why) -> void
        {
            {
                std::lock_guard lock(mu_);
                if (done_)
                    return;
                peer_.reset();
                reason_ = why;
                done_ = true;
            }
            done_cv_.notify_all();
        }

        auto stop_and_join() noexcept -> void
        {
            stop();
            if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
                thread_.join();
        }

        int fd_;
        int wake_fd_ = -1;
        crypto::SessionKeys keys_;
        RudpCodec codec_;
        double window_s_;
        std::vector<Endpoint> proactive_peers_;

        std::atomic<bool> started_{false};
        std::atomic<bool> stop_{false};

        mutable std::mutex mu_;
        std::condition_variable done_cv_;
        bool done_ = false;
        bool force_deadline_now_ = false;
        std::optional<Endpoint> peer_;
        PunchFailure reason_ = PunchFailure::None;
        bool fast_mac_ = false;

        std::thread thread_;
    };

    PunchWaiter::PunchWaiter(int fd, const crypto::SessionKeys &keys, double window_s,
                             std::vector<Endpoint> proactive_peers) noexcept
        : impl_(std::make_unique<Impl>(fd, keys, window_s, std::move(proactive_peers)))
    {
    }

    PunchWaiter::~PunchWaiter() = default;

    auto PunchWaiter::start() -> bool
    {
        return impl_->start();
    }

    auto PunchWaiter::stop() noexcept -> void
    {
        impl_->stop();
    }

    auto PunchWaiter::join(double timeout_s) noexcept -> void
    {
        impl_->join(timeout_s);
    }

    auto PunchWaiter::wait(double timeout_s) -> PunchResult
    {
        return impl_->wait(timeout_s);
    }

    auto PunchWaiter::done() const noexcept -> bool
    {
        return impl_->done();
    }

}  // namespace tethrlink::net
