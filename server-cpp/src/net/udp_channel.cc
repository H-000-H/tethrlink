#include "net/udp_channel.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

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
              keys_(keys),
              codec_(keys),
              window_s_(window_s),
              proactive_peers_(std::move(proactive_peers))
        {
        }

        ~Impl() { stop_and_join(); }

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
            // 先关 fd 会打断阻塞中的 recvfrom，但 fd 不归我们所有（它是
            // 调用方的，打洞后要交给隧道），所以只能靠超时轮询。
            stop_.store(true);
            done_cv_.notify_all();
        }

        auto join(double timeout_s) noexcept -> void
        {
            (void)timeout_s;
            // 自己 join 自己是死锁（析构时线程正持有 this 的情况）。
            if (!thread_.joinable() || thread_.get_id() == std::this_thread::get_id())
                return;
            // std::thread::join 没有超时版本。这里不去伪造一个有界 join
            // （那需要额外引一个线程或 std::future），而是靠 run() 自身的
            // 退出条件保证有界：每次 recvfrom 最多阻塞 kPunchPollS（50ms），
            // 且 stop_ 已置位、force_deadline_now_ 已置位，所以 run() 会在
            // 一个轮询周期内返回。join 于是最多等 50ms 左右。
            // 唯一的例外是 fd 被别的线程关了 —— 那时 recvfrom 返回 EBADF，
            // run() 立刻 return，更快。
            {
                std::lock_guard lock(mu_);
                force_deadline_now_ = true;
            }
            done_cv_.notify_all();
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
            // 用 SO_RCVTIMEO（而非阻塞 + 另开线程打断）来让 stop 及时生效。
            // 这个 fd 是调用方传进来的，改超时会留下副作用 —— 但打洞结束后
            // 隧道会在同一条 fd 上重设自己的 0.5s 超时，所以没关系。
            struct timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = static_cast<suseconds_t>(kPunchPollS * 1'000'000.0);
            (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            // 两个阶段，预算都很紧（都要让出时间给"起管线 + 出首帧"）：
            // 阶段 1：等第一个 POKE。
            // 阶段 2：回了 PONG 之后，等反向可达的证据。
            // 阶段 2 是关键：收到 POKE 只能证明客户端 → 服务端方向通。单向
            // 链路（典型是只转发 TCP 的中继）下，服务端会把视频搬到 UDP、
            // TCP 不再写，客户端一帧收不到，4 秒后报 "No frames for 4s"。
            // 两端的判断必须一致：客户端要收到我们的包才算通，我们也得收到
            // 它的回应才算通。
            const auto poke_deadline =
                std::chrono::steady_clock::now() + std::chrono::duration<double>(window_s_);
            // steady_clock 的 duration 是整数纳秒，浮点时长要显式换算才能
            // 和其它 time_point 放进同一个 optional。
            const auto confirm_window =
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(kConfirmS));
            std::optional<std::chrono::steady_clock::time_point> confirm_until;
            std::vector<Endpoint> poke_return_eps;
            const auto probe_packet =
                proactive_peers_.empty() ? std::optional<std::vector<std::uint8_t>>{}
                                         : punch_reply(keys_, 0);
            auto next_probe = std::chrono::steady_clock::time_point{};

            std::array<std::uint8_t, 2048> buf{};

            while (!stop_.load())
            {
                const auto now = std::chrono::steady_clock::now();
                {
                    std::lock_guard lock(mu_);
                    if (force_deadline_now_)
                        break;
                }
                if (confirm_until)
                {
                    if (now >= *confirm_until)
                    {
                        finish(PunchFailure::OneWay);
                        return;
                    }
                }
                else if (now >= poke_deadline)
                {
                    finish(PunchFailure::NoPoke);
                    return;
                }
                // 双向同时打洞：握手前客户端已通过 TCP 上报自身 STUN 公网端点。
                // 服务端在等待首包窗口内主动向该端点发签名 PONG，一来打开本端
                // 校园网严格 NAT 对客户端 IP 的入站过滤，二来让客户端收到合法
                // RUDP 包后立即回确认 PING，不必等它自己的 POKE 先穿过 NAT。
                if (probe_packet.has_value() && now >= next_probe)
                {
                    for (const auto &ep : proactive_peers_)
                    {
                        struct sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port = htons(ep.port);
                        dst.sin_addr.s_addr = htonl(ep.address.value);
                        (void)::sendto(fd_, probe_packet->data(), probe_packet->size(),
                                       MSG_NOSIGNAL,
                                       reinterpret_cast<const struct sockaddr *>(&dst),
                                       sizeof(dst));
                    }
                    next_probe = now + std::chrono::milliseconds(80);
                }

                struct sockaddr_in src{};
                socklen_t src_len = sizeof(src);
                const auto n = ::recvfrom(fd_, buf.data(), buf.size(), 0,
                                          reinterpret_cast<struct sockaddr *>(&src), &src_len);
                if (n < 0)
                {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                        continue;  // 超时轮询点
                    // EBADF / ENOTSOCK / 其它 → fd 已经被关了，直接退。
                    finish(confirm_until ? PunchFailure::OneWay : PunchFailure::NoPoke);
                    return;
                }
                if (n == 0)
                    continue;
                if (src.sin_family != AF_INET)
                    continue;

                const auto data =
                    std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n));
                const auto verdict = judge_punch_packet(data, codec_);

                if (verdict == PunchVerdict::Ignore)
                    continue;

                const Endpoint peer{Ipv4{ntohl(src.sin_addr.s_addr)}, ntohs(src.sin_port)};

                if (verdict == PunchVerdict::Poke)
                {
                    // 客户端的洞已经开了（它在发），回一个合法 RUDP 包让它
                    // 立刻判定"通了"；若客户端附带了自身公网出口映射（跨出口/AP 隔离
                    // DNAT-无-SNAT 场景），同步向每个外网映射发带 tag=1..k 的 PONG。
                    const auto embedded = parse_poke_return_endpoints(data);
                    if (!embedded.empty())
                        poke_return_eps = embedded;

                    bool any_sent = false;
                    if (auto reply = punch_reply(keys_, 0); reply.has_value())
                    {
                        struct sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port = src.sin_port;
                        dst.sin_addr = src.sin_addr;
                        if (::sendto(fd_, reply->data(), reply->size(), MSG_NOSIGNAL,
                                     reinterpret_cast<const struct sockaddr *>(&dst), sizeof(dst))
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
                        if (auto reply = punch_reply(keys_, static_cast<std::uint32_t>(i + 1));
                            reply.has_value())
                        {
                            struct sockaddr_in dst{};
                            dst.sin_family = AF_INET;
                            dst.sin_port = htons(ep.port);
                            dst.sin_addr.s_addr = htonl(ep.address.value);
                            if (::sendto(fd_, reply->data(), reply->size(), MSG_NOSIGNAL,
                                         reinterpret_cast<const struct sockaddr *>(&dst),
                                         sizeof(dst))
                                >= 0)
                            {
                                any_sent = true;
                            }
                        }
                    }
                    if (!any_sent)
                        continue;
                    if (!confirm_until)
                    {
                        confirm_until = now + confirm_window;
                        std::lock_guard lock(mu_);
                        reason_ = PunchFailure::OneWay;
                    }
                    continue;
                }

                // AuthPacket：客户端收到我们的 PONG 并用同一套会话密钥回了话，
                // 这是双向可达唯一的直接证据。若客户端把 PONG 的 reply_tag 写进了 base 字段
                // （1..k），锁定对应的外网映射端点（避开 DNAT-无-SNAT 撞 AP 隔离）。
                Endpoint chosen = peer;
                bool want_fast_mac = false;
                if (const auto pkt = codec_.open(data); pkt.has_value())
                {
                    if (pkt->header.base >= 1 && pkt->header.base <= poke_return_eps.size())
                        chosen = poke_return_eps[pkt->header.base - 1];
                    want_fast_mac = (pkt->header.flags & kFlagFastMac) != 0U;
                }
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
