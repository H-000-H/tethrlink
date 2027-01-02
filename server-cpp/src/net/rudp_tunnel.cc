#include "net/rudp_tunnel.hh"

#include "core/rt_tune.hh"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace tethrlink::net
{

    namespace
    {

        /** 现在（毫秒，单调时钟）。心跳用。 */
        [[nodiscard]] auto now_ms() -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        /** 把 Endpoint 填成 sockaddr_in。 */
        [[nodiscard]] auto to_sockaddr(const Endpoint &ep) noexcept -> sockaddr_in
        {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(ep.port);
            sa.sin_addr.s_addr = htonl(ep.address.value);
            return sa;
        }

        [[nodiscard]] auto pack_sockaddr(const sockaddr_in &sa) noexcept -> std::uint64_t
        {
            return (static_cast<std::uint64_t>(sa.sin_addr.s_addr) << 16)
                 | static_cast<std::uint64_t>(sa.sin_port);
        }

        [[nodiscard]] auto unpack_sockaddr(std::uint64_t packed) noexcept -> sockaddr_in
        {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = static_cast<std::uint32_t>(packed >> 16);
            sa.sin_port = static_cast<std::uint16_t>(packed & 0xFFFFU);
            return sa;
        }

        [[nodiscard]] auto format_sockaddr(const sockaddr_in &sa) -> std::string
        {
            char ip[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip));
            return std::string(ip) + ":" + std::to_string(ntohs(sa.sin_port));
        }

    }  // namespace

    RudpTunnel::RudpTunnel(int udp_fd, const Endpoint &peer, const crypto::SessionKeys &keys,
                           int tcp_fd, bool enable_fec, std::function<void()> on_keyframe,
                           std::function<void(int, int, int)> on_link_stats, bool fast_mac) noexcept
        : udp_fd_(udp_fd),
          peer_(peer),
          peer_packed_(pack_sockaddr(to_sockaddr(peer))),
          keys_(keys),
          codec_(keys, fast_mac),
          tcp_fd_(tcp_fd),
          udp_entered_at_ms_(now_ms()),
          fec_enabled_(enable_fec),
          on_keyframe_(std::move(on_keyframe)),
          on_link_stats_(std::move(on_link_stats)),
          ring_(std::make_unique<RingSlot[]>(kSendRing))
    {
    }

    void RudpTunnel::update_pacing_kbps(int kbps) noexcept
    {
#ifdef SO_MAX_PACING_RATE
        if (udp_fd_ < 0)
            return;
        // 留出 4x 瞬时突发余量（下限 2MB/s），由内核 FQ 精确平滑 IDR 分片，
        // 避免用户态 sleep 阻塞发送线程，同时防止 1Gbps 线速突发冲爆 Wi-Fi 队列。
        const unsigned int rate_bps = kbps > 0 ? std::clamp(static_cast<unsigned int>(kbps) * 500U,
                                                            2'000'000U, 125'000'000U) :
                                                 0U;
        if (rate_bps > 0U)
            (void)::setsockopt(udp_fd_, SOL_SOCKET, SO_MAX_PACING_RATE, &rate_bps,
                               sizeof(rate_bps));
#else
        (void)kbps;
#endif
    }

    auto RudpTunnel::create(int udp_fd, const Endpoint &peer, const crypto::SessionKeys &keys,
                            int tcp_fd, bool enable_fec, std::function<void()> on_keyframe,
                            std::function<void(int, int, int)> on_link_stats, bool fast_mac)
        -> Result<std::unique_ptr<RudpTunnel>>
    {
        const int wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd < 0)
            return pse::err(io_error("eventfd 失败：" + std::string(std::strerror(errno))));

        // TCP 回退与带内信令通道：自己 dup 一份，生命周期归隧道。失败不致命。
        int tcp_dup = -1;
        if (tcp_fd >= 0)
        {
            tcp_dup = ::dup(tcp_fd);
            if (tcp_dup >= 0)
                (void)::fcntl(tcp_dup, F_SETFD, FD_CLOEXEC);
        }
        auto tunnel = std::unique_ptr<RudpTunnel>(
            new RudpTunnel(udp_fd, peer, keys, tcp_dup, enable_fec, std::move(on_keyframe),
                           std::move(on_link_stats), fast_mac));
        tunnel->wake_fd_ = wake_fd;

        /**
         * UDP socket 缓冲：发送侧尤其关键。
         * 一个 180KB 的 IDR 会被切成 ~160 个 1200B 分片，send_frame 循环里
         * 连续 sendmmsg 完。发送 2MB / 接收 4MB 让切片突发完整落地。
         */
        {
            const int sndbuf = 2 * 1024 * 1024;
            const int rcvbuf = 4 * 1024 * 1024;
            (void)::setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            (void)::setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            core::tune_low_latency_udp(udp_fd, 6, 0x80, 50);
            tunnel->update_pacing_kbps(12000);
        }
        return pse::ok(std::move(tunnel));
    }

    RudpTunnel::~RudpTunnel()
    {
        stop(false);
        if (wake_fd_ >= 0)
        {
            ::close(wake_fd_);
            wake_fd_ = -1;
        }
        if (udp_fd_ >= 0)
        {
            ::close(udp_fd_);
            udp_fd_ = -1;
        }
        if (tcp_fd_ >= 0)
        {
            ::close(tcp_fd_);
            tcp_fd_ = -1;
        }
    }

    void RudpTunnel::wake_waiters() noexcept
    {
        if (wake_fd_ >= 0)
        {
            const std::uint64_t one = 1;
            (void)::write(wake_fd_, &one, sizeof(one));
        }
        hb_cv_.notify_all();
    }

    /**
 * UDP 通道判定失效（心跳超时 / UDP 发送失败）后，无损把视频流切回同一条 TCP：
 *   1. 在 `tcp_write_mu_` 保护下先发 6 字节 subtype=3 控制帧（`FF FF FF FF 03 00`）；
 *   2. 置 `fallback_ = true`，后续 `push_framed()` 直接按 4 字节长度前缀写进 `tcp_fd_`。
 * 保证控制帧严格排在后续视频帧之前，客户端不重连、不重建编码管线。
 */
    void RudpTunnel::log_line(const std::string &msg)
    {
        std::function<void(const std::string &)> cb;
        {
            std::lock_guard<std::mutex> lock(log_mu_);
            cb = on_log_;
        }
        if (cb)
            cb(msg);
    }

    auto RudpTunnel::current_peer_sa() const noexcept -> sockaddr_in
    {
        return unpack_sockaddr(peer_packed_.load(std::memory_order_acquire));
    }

    void RudpTunnel::set_peer_sa(const sockaddr_in &sa) noexcept
    {
        peer_packed_.store(pack_sockaddr(sa), std::memory_order_release);
    }

    void RudpTunnel::set_on_log(std::function<void(const std::string &)> cb)
    {
        std::lock_guard<std::mutex> lock(log_mu_);
        on_log_ = std::move(cb);
    }

    void RudpTunnel::set_probe_candidates(std::vector<Endpoint> eps)
    {
        std::lock_guard<std::mutex> lock(candidates_mu_);
        probe_candidates_ = std::move(eps);
    }

    void RudpTunnel::report_client_stats(int rtt_p95_ms, int drop_delta) noexcept
    {
        if (rtt_p95_ms > 0)
            last_rtt_p95_ms_.store(rtt_p95_ms, std::memory_order_relaxed);
        if (fallback_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire))
            return;
        const auto now = now_ms();
        // 去重：同一统计周期可能同时经 UDP 与 TCP 到达，500ms 内重复上报不重复累加连丢计数。
        const auto prev_ts = last_stats_at_ms_.load(std::memory_order_relaxed);
        if (prev_ts > 0 && now - prev_ts < 500)
            return;
        last_stats_at_ms_.store(now, std::memory_order_relaxed);

        // 刚进入 UDP（或刚建立会话）前 8 秒免回退：给 Tailscale WireGuard 直连打洞与 ABR
        // 收敛留出窗口，避免建连第 3 秒就把本可直连的 P2P 误判回退成 TCP。
        const auto entered = udp_entered_at_ms_.load(std::memory_order_relaxed);
        if (entered > 0 && now - entered < 8000)
        {
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            return;
        }
        if (drop_delta >= 10)
        {
            const int streak = consec_drop_secs_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (streak >= 4 && tcp_fd_ >= 0)
                trigger_fallback("UDP 连续严重丢帧（防黑屏）");
        }
        else if (drop_delta <= 1)
        {
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            if (entered > 0 && now - entered >= kUdpStableResetMs)
                recover_cooldown_ms_.store(kRecoverMinCooldownMs, std::memory_order_relaxed);
        }
    }

    void RudpTunnel::trigger_fallback(const char *reason) noexcept
    {
        std::int64_t next_cd_s = 30;
        bool switched = false;
        {
            std::lock_guard<std::mutex> lock(tcp_write_mu_);
            if (fallback_.load(std::memory_order_acquire) || tcp_fd_ < 0
                || stop_.load(std::memory_order_acquire))
            {
                return;
            }
            const auto now = now_ms();
            const auto entered = udp_entered_at_ms_.load(std::memory_order_relaxed);
            std::int64_t cd = recover_cooldown_ms_.load(std::memory_order_relaxed);
            if (entered > 0 && now - entered < kUdpStableResetMs)
                cd = std::min(cd * 2, kRecoverMaxCooldownMs);
            else
                cd = kRecoverMinCooldownMs;
            recover_cooldown_ms_.store(cd, std::memory_order_relaxed);
            next_cd_s = cd / 1000;

            const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, 3, 0x00};
            if (!write_tcp_all(ctl, sizeof(ctl)))
                return;
            fallback_at_ms_.store(now, std::memory_order_release);
            probe_ok_streak_.store(0, std::memory_order_relaxed);
            probe_sent_count_.store(0, std::memory_order_relaxed);
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            fallback_.store(true, std::memory_order_release);
            switched = true;
        }
        if (switched)
        {
            hb_cv_.notify_all();
            if (on_keyframe_)
                on_keyframe_();
            const std::string why = reason != nullptr ? std::string(reason) : "UDP 链路中断";
            if (allow_udp_recover_.load(std::memory_order_acquire))
            {
                log_line("⚠ " + why + "，已无损切回 TCP（冷却 " + std::to_string(next_cd_s)
                         + "s 后自动探测 P2P 恢复）");
            }
            else
            {
                log_line("⚠ " + why + "，已无损切回 TCP");
            }
        }
    }

    void RudpTunnel::trigger_recover_udp(const sockaddr_in &new_peer, std::int64_t rtt_ms) noexcept
    {
        bool switched = false;
        {
            std::lock_guard<std::mutex> lock(tcp_write_mu_);
            if (!fallback_.load(std::memory_order_acquire) || tcp_fd_ < 0
                || stop_.load(std::memory_order_acquire))
            {
                return;
            }
            set_peer_sa(new_peer);
            const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, 6, 0x00};
            if (!write_tcp_all(ctl, sizeof(ctl)))
                return;
            const auto now = now_ms();
            last_recv_ms_.store(now, std::memory_order_relaxed);
            heartbeat_fail_.store(0, std::memory_order_relaxed);
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            probe_ok_streak_.store(0, std::memory_order_relaxed);
            probe_sent_count_.store(0, std::memory_order_relaxed);
            udp_entered_at_ms_.store(now, std::memory_order_release);
            peer_alive_.store(true, std::memory_order_relaxed);
            fallback_.store(false, std::memory_order_release);
            switched = true;
        }
        if (switched)
        {
            hb_cv_.notify_all();
            if (on_keyframe_)
                on_keyframe_();
            log_line("✓ UDP P2P 探测恢复健康（" + format_sockaddr(new_peer) + "，RTT "
                     + std::to_string(rtt_ms) + "ms），已自动切回 UDP 直连");
        }
    }

    void RudpTunnel::send_recovery_probes() noexcept
    {
        if (udp_fd_ < 0 || stop_.load(std::memory_order_acquire))
            return;
        const std::uint32_t seq = probe_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
        probe_sent_ms_.store(now_ms(), std::memory_order_release);
        std::array<std::uint8_t, 128> pkt{};
        const std::size_t plen = codec_.seal_into(kTypePing, 0, seq, 0, 0, 0, 0, {}, pkt);
        if (plen == 0)
            return;
        const auto cur_sa = current_peer_sa();
        (void)::sendto(udp_fd_, pkt.data(), plen, MSG_NOSIGNAL,
                       reinterpret_cast<const struct sockaddr *>(&cur_sa), sizeof(cur_sa));
        std::vector<Endpoint> cands;
        {
            std::lock_guard<std::mutex> lock(candidates_mu_);
            cands = probe_candidates_;
        }
        for (const auto &ep : cands)
        {
            if (ep.port == 0)
                continue;
            const auto sa = to_sockaddr(ep);
            if (sa.sin_addr.s_addr == cur_sa.sin_addr.s_addr && sa.sin_port == cur_sa.sin_port)
                continue;
            (void)::sendto(udp_fd_, pkt.data(), plen, MSG_NOSIGNAL,
                           reinterpret_cast<const struct sockaddr *>(&sa), sizeof(sa));
        }
    }

    auto RudpTunnel::write_tcp_all(const std::uint8_t *data, std::size_t len) -> bool
    {
        // 阻塞写 + 部分写循环。TCP 写满时最多等 20s（与直连 TCP 视频路径一致），
        // 避免平板切网/弱网短暂卡顿时直接把整条会话判死；stop() 通过 wake_fd_ 立刻打断。
        constexpr std::int64_t kTcpWriteTimeoutMs = 20000;
        const auto start_ms = now_ms();
        std::size_t off = 0;
        while (off < len)
        {
            if (stop_.load(std::memory_order_acquire))
                return false;
            const ssize_t n = ::send(tcp_fd_, data + off, len - off, MSG_NOSIGNAL);
            if (n > 0)
            {
                off += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                const auto elapsed = now_ms() - start_ms;
                if (elapsed >= kTcpWriteTimeoutMs)
                    return false;
                struct pollfd pfds[2]{};
                pfds[0].fd = tcp_fd_;
                pfds[0].events = POLLOUT;
                pfds[1].fd = wake_fd_;
                pfds[1].events = POLLIN;
                const int pr = ::poll(
                    pfds, wake_fd_ >= 0 ? 2 : 1,
                    static_cast<int>(std::min<std::int64_t>(1000, kTcpWriteTimeoutMs - elapsed)));
                if (pr < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if (pr == 0)
                    continue;
                if (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0)
                    return false;
                if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                    return false;
                continue;
            }
            return false;
        }
        return true;
    }

    auto RudpTunnel::push_control(std::uint8_t subtype, std::uint8_t value) -> bool
    {
        if (tcp_fd_ < 0 || stop_.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> lock(tcp_write_mu_);
        const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, subtype, value};
        return write_tcp_all(ctl, sizeof(ctl));
    }

    auto RudpTunnel::push_framed(std::span<const std::uint8_t> framed) -> bool
    {
        if (framed.size() < 32 || framed.size() > (32u * 1024u * 1024u + 4u))
            return false;
        if (stop_.load(std::memory_order_acquire))
            return false;

        if (fallback_.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lock(tcp_write_mu_);
            if (!write_tcp_all(framed.data(), framed.size()))
            {
                stop_.store(true, std::memory_order_release);
                wake_waiters();
                return false;
            }
            return true;
        }

        const auto sent = send_frame(framed.subspan(4));
        if (sent.is_ok())
            return true;

        if (tcp_fd_ >= 0)
        {
            trigger_fallback();
            if (fallback_.load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> lock(tcp_write_mu_);
                if (!write_tcp_all(framed.data(), framed.size()))
                {
                    stop_.store(true, std::memory_order_release);
                    wake_waiters();
                    return false;
                }
                return true;
            }
        }
        stop_.store(true, std::memory_order_release);
        wake_waiters();
        return false;
    }

    void RudpTunnel::start()
    {
        bool expected = false;
        if (!started_.compare_exchange_strong(expected, true))
            return;
        recv_thread_ = std::thread([this] { recv_loop(); });
        hb_thread_ = std::thread([this] { heartbeat_loop(); });
        nack_thread_ = std::thread([this] { nack_loop(); });
    }

    void RudpTunnel::stop(bool notify)
    {
        // 可能被多线程调（Guard 收尾 + 心跳线程），join 只能做一次。
        std::lock_guard<std::mutex> join_lock(stop_mu_);
        stop_.store(true, std::memory_order_release);
        wake_waiters();
        {
            std::lock_guard<std::mutex> lk(nack_mu_);
            nack_jobs_.clear();
        }
        nack_cv_.notify_all();
        if (notify && udp_fd_ >= 0 && !fallback_.load(std::memory_order_acquire))
        {
            // 尽力发一条 BYE（失败无所谓 —— 对端会靠心跳超时发现）。
            std::vector<std::uint8_t> pkt;
            if (codec_.seal(kTypeBye, 0, 0, 0, 0, 0, 0, {}, pkt))
            {
                const auto sa = current_peer_sa();
                (void)::sendto(udp_fd_, pkt.data(), pkt.size(), MSG_NOSIGNAL,
                               reinterpret_cast<const struct sockaddr *>(&sa), sizeof(sa));
            }
        }
        if (recv_thread_.joinable())
            recv_thread_.join();
        if (hb_thread_.joinable())
            hb_thread_.join();
        if (nack_thread_.joinable())
            nack_thread_.join();
    }

    void
    RudpTunnel::set_on_input(std::function<void(std::span<const std::uint8_t>, std::uint16_t)> cb)
    {
        std::lock_guard<std::mutex> lock(input_cb_mu_);
        on_input_ = std::move(cb);
    }

    auto RudpTunnel::stats() const -> Stats
    {
        return Stats{
            frames_sent_.load(std::memory_order_relaxed),
            bytes_sent_.load(std::memory_order_relaxed), nacks_.load(std::memory_order_relaxed),
            resends_.load(std::memory_order_relaxed), pings_.load(std::memory_order_relaxed)};
    }

    auto RudpTunnel::send_raw(std::span<const std::uint8_t> packet) -> Status
    {
        // Linux UDP 数据报套接字的 sendto 本身线程安全，无需用户态互斥锁。
        const auto sa = current_peer_sa();
        const auto n = ::sendto(udp_fd_, packet.data(), packet.size(), MSG_NOSIGNAL,
                                reinterpret_cast<const struct sockaddr *>(&sa), sizeof(sa));
        if (n < 0 || static_cast<std::size_t>(n) != packet.size())
            return pse::err(io_error("UDP 发送失败：" + std::string(std::strerror(errno))));
        return pse::ok();
    }

    auto RudpTunnel::send_frame(std::span<const std::uint8_t> payload) -> Result<void>
    {
        const std::size_t total = (payload.size() + kRudpMaxChunk - 1) / kRudpMaxChunk;
        if (total == 0 || total > 0xFFFF)
            return pse::err(malformed("帧太大或为空，无法切片：" + std::to_string(payload.size())));
        // pump_thread 是本函数、next_frame_/next_seq_ 及发送环的唯一写者；
        // NACK 线程通过 Seqlock 无锁读取，不再阻塞主发路径。
        const std::uint32_t frame = next_frame_;
        next_frame_ = (next_frame_ + 1) & 0xFFFFFFFF;
        const std::uint32_t base = next_seq_;
        const auto sa = current_peer_sa();

        std::array<struct iovec, kSendBatch> iov{};
        std::array<struct mmsghdr, kSendBatch> msgs{};

        for (std::size_t chunk_start = 0; chunk_start < total; chunk_start += kSendBatch)
        {
            const std::size_t batch = std::min(kSendBatch, total - chunk_start);
            for (std::size_t j = 0; j < batch; ++j)
            {
                const std::size_t i = chunk_start + j;
                const auto off = i * kRudpMaxChunk;
                const auto n = std::min(kRudpMaxChunk, payload.size() - off);
                const std::uint32_t seq = next_seq_;
                next_seq_ = (next_seq_ + 1) & 0xFFFFFFFF;
                const std::uint8_t flags = (i + 1 == total) ? 0x01 : 0x00;

                auto &slot = ring_[seq & kSendRingMask];
                const std::uint64_t ver = slot.stamp.load(std::memory_order_relaxed);
                slot.stamp.store(ver + 1, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);

                slot.frame = frame;
                slot.index = static_cast<std::uint16_t>(i);
                const std::size_t sealed_len = codec_.seal_into(
                    kTypeData, flags, seq, base, frame, static_cast<std::uint16_t>(i),
                    static_cast<std::uint16_t>(total), payload.subspan(off, n), slot.packet);
                if (sealed_len == 0)
                {
                    slot.packet_len = 0;
                    slot.stamp.store(ver + 2, std::memory_order_release);
                    return pse::err(internal("RUDP 组包失败"));
                }
                slot.packet_len = static_cast<std::uint16_t>(sealed_len);
                slot.stamp.store(ver + 2, std::memory_order_release);

                iov[j].iov_base = slot.packet.data();
                iov[j].iov_len = sealed_len;
                std::memset(&msgs[j], 0, sizeof(msgs[j]));
                msgs[j].msg_hdr.msg_name =
                    const_cast<struct sockaddr *>(reinterpret_cast<const struct sockaddr *>(&sa));
                msgs[j].msg_hdr.msg_namelen = sizeof(sa);
                msgs[j].msg_hdr.msg_iov = &iov[j];
                msgs[j].msg_hdr.msg_iovlen = 1;
            }

            // 一次 mmsg 发一整批；部分发送（返回 < batch）继续补发剩余的。
            std::size_t done = 0;
            while (done < batch)
            {
                const int sent = ::sendmmsg(udp_fd_, msgs.data() + done,
                                            static_cast<unsigned int>(batch - done), MSG_NOSIGNAL);
                if (sent < 0)
                {
                    if (errno == EINTR)
                        continue;
                    peer_alive_.store(false, std::memory_order_relaxed);
                    return pse::err(io_error("UDP 发送失败：" + std::string(std::strerror(errno))));
                }
                if (sent == 0)
                    break;
                for (int k = 0; k < sent; ++k)
                {
                    bytes_sent_.fetch_add(msgs[done + static_cast<std::size_t>(k)].msg_len,
                                          std::memory_order_relaxed);
                }
                done += static_cast<std::size_t>(sent);
            }
            if (done != batch)
            {
                peer_alive_.store(false, std::memory_order_relaxed);
                return pse::err(io_error("UDP 发送不完整"));
            }
        }

        // 自适应 XOR 前向纠错：对 IDR 大帧（>=12 片）每 8 片附带 1 包奇偶校验；
        // 若近期出现 NACK 丢片则短暂加护到 >=4 片的普通帧，避免等 1 个 RTT 重传。
        if (fec_enabled_)
        {
            const std::uint64_t cur_nacks = nacks_.load(std::memory_order_relaxed);
            if (cur_nacks > last_fec_nacks_)
            {
                last_fec_nacks_ = cur_nacks;
                fec_hot_frames_ = 60;
            }
            else if (fec_hot_frames_ > 0)
            {
                --fec_hot_frames_;
            }

            const int rtt_p95 = last_rtt_p95_ms_.load(std::memory_order_relaxed);
            const bool high_rtt = (rtt_p95 >= 40);
            // 中高延迟链路（RTT>=40ms）对 >=4 片帧加护，近期有 NACK 时对 >=2 片小帧
            // 也加护，单包丢失 0-RTT 本地恢复，避免等一个 RTT 重传造成队头阻塞。
            if (total >= 12 || (high_rtt && total >= 2) || (total >= 2 && fec_hot_frames_ > 0))
            {
                const std::size_t stride = total >= 12 ? kFecGroupChunks : total;
                std::array<std::uint8_t, kRudpMaxChunk> fec_buf{};
                std::array<std::array<std::uint8_t, kRudpMaxDatagram>, kSendBatch> fec_pkts{};
                std::array<struct iovec, kSendBatch> fec_iov{};
                std::array<struct mmsghdr, kSendBatch> fec_msgs{};
                std::size_t fec_batch = 0;

                const auto flush_fec_batch = [&]() {
                    std::size_t done = 0;
                    while (done < fec_batch)
                    {
                        const int sent =
                            ::sendmmsg(udp_fd_, fec_msgs.data() + done,
                                       static_cast<unsigned int>(fec_batch - done), MSG_NOSIGNAL);
                        if (sent < 0)
                        {
                            if (errno == EINTR)
                                continue;
                            break;
                        }
                        if (sent == 0)
                            break;
                        for (int k = 0; k < sent; ++k)
                        {
                            bytes_sent_.fetch_add(
                                fec_msgs[done + static_cast<std::size_t>(k)].msg_len,
                                std::memory_order_relaxed);
                        }
                        done += static_cast<std::size_t>(sent);
                    }
                    fec_batch = 0;
                };

                for (std::size_t g_start = 0; g_start < total; g_start += stride)
                {
                    const std::size_t g_count = std::min(stride, total - g_start);
                    if (g_count < 2)
                        continue;
                    // 首片直接拷贝进 fec_buf（仅末片不足 kRudpMaxChunk 时清零尾部），
                    // 省掉每组 1 次整块 memset(0) + 1 次整块 XOR 扫描。
                    const std::size_t off0 = g_start * kRudpMaxChunk;
                    const std::size_t n0 = std::min(kRudpMaxChunk, payload.size() - off0);
                    std::memcpy(fec_buf.data(), payload.data() + off0, n0);
                    if (n0 < kRudpMaxChunk)
                        std::memset(fec_buf.data() + n0, 0, kRudpMaxChunk - n0);
                    std::uint16_t xor_len = static_cast<std::uint16_t>(n0);
                    for (std::size_t k = 1; k < g_count; ++k)
                    {
                        const std::size_t off = (g_start + k) * kRudpMaxChunk;
                        const std::size_t n = std::min(kRudpMaxChunk, payload.size() - off);
                        xor_len ^= static_cast<std::uint16_t>(n);
                        xor_bytes_fast(fec_buf.data(), payload.data() + off, n);
                    }
                    const std::uint32_t fec_seq =
                        (base + static_cast<std::uint32_t>(g_start)) & 0xFFFFFFFF;
                    const std::size_t plen = codec_.seal_into(
                        kTypeFec, static_cast<std::uint8_t>(g_count), fec_seq, base, frame,
                        static_cast<std::uint16_t>(g_start), static_cast<std::uint16_t>(total),
                        std::span<const std::uint8_t>(fec_buf.data(), kRudpMaxChunk),
                        fec_pkts[fec_batch], xor_len);
                    if (plen > 0)
                    {
                        fec_iov[fec_batch].iov_base = fec_pkts[fec_batch].data();
                        fec_iov[fec_batch].iov_len = plen;
                        std::memset(&fec_msgs[fec_batch], 0, sizeof(fec_msgs[fec_batch]));
                        fec_msgs[fec_batch].msg_hdr.msg_name = const_cast<struct sockaddr *>(
                            reinterpret_cast<const struct sockaddr *>(&sa));
                        fec_msgs[fec_batch].msg_hdr.msg_namelen = sizeof(sa);
                        fec_msgs[fec_batch].msg_hdr.msg_iov = &fec_iov[fec_batch];
                        fec_msgs[fec_batch].msg_hdr.msg_iovlen = 1;
                        if (++fec_batch == kSendBatch)
                            flush_fec_batch();
                    }
                }
                if (fec_batch > 0)
                    flush_fec_batch();
            }
        }
        // 单分片小帧（静态桌面常见的重复 P 帧）没有 FEC 可保护：丢一个包就是整帧丢失，
        // 客户端只能丢弃后续 P 帧并等下一张 IDR，116ms 链路上会周期性卡住 0.5~1.4 秒。
        // 中高延迟或近期出现过 NACK 时，给这类小帧补发一份相同密文包（同一 seq/分片，
        // 客户端按 frame+index 去重），让单包随机丢失可以零 RTT 自愈。
        if (total == 1)
        {
            const int rtt_p95_dup = last_rtt_p95_ms_.load(std::memory_order_relaxed);
            if (rtt_p95_dup >= 40 || fec_hot_frames_ > 0)
            {
                const auto &slot0 = ring_[base & kSendRingMask];
                if (slot0.frame == frame && slot0.packet_len > 0)
                {
                    (void)::sendto(udp_fd_, slot0.packet.data(), slot0.packet_len, MSG_NOSIGNAL,
                                   reinterpret_cast<const struct sockaddr *>(&sa), sizeof(sa));
                }
            }
        }
        frames_sent_.fetch_add(1, std::memory_order_relaxed);
        return pse::ok();
    }

    auto RudpTunnel::handle_nack(const RudpPacket &pkt) -> Result<void>
    {
        auto req = parse_nack(pkt.body);
        if (!req.has_value())
            return pse::err(malformed("NACK 载荷不完整"));
        nacks_.fetch_add(1, std::memory_order_relaxed);
        if (req->indices.empty())
            return pse::ok();
        // 补发可能包含几十上百个分片的 sendmmsg，全部挪到独立线程：
        // recv_loop 只做解析/入队，继续第一时间处理输入、PING 与后续 ACK/NACK。
        {
            std::lock_guard<std::mutex> lk(nack_mu_);
            if (nack_jobs_.size() >= 64)
                nack_jobs_.pop_front();
            nack_jobs_.push_back(NackJob{pkt.header.base, std::move(*req)});
        }
        nack_cv_.notify_one();
        return pse::ok();
    }

    auto RudpTunnel::process_nack(std::uint32_t base, const NackRequest &req) -> Result<void>
    {
        // 无锁 Wait-Free 补发：通过 Seqlock 读取快照，不与主发路径互斥。
        const auto sa = current_peer_sa();
        std::array<struct iovec, kSendBatch> iov{};
        std::array<struct mmsghdr, kSendBatch> msgs{};

        std::size_t i = 0;
        while (i < req.indices.size())
        {
            if (stop_.load(std::memory_order_acquire))
                return pse::ok();
            std::size_t batch = 0;
            while (i < req.indices.size() && batch < kSendBatch)
            {
                const std::uint16_t idx = req.indices[i++];
                const auto seq = (base + idx) & 0xFFFFFFFF;
                const auto &slot = ring_[seq & kSendRingMask];

                const std::uint64_t v1 = slot.stamp.load(std::memory_order_acquire);
                if ((v1 & 1ULL) != 0ULL || v1 == 0ULL)
                    continue;
                const std::uint32_t s_frame = slot.frame;
                const std::uint16_t s_index = slot.index;
                const std::uint16_t s_len = slot.packet_len;
                if (s_frame != req.want_frame || s_index != idx || s_len == 0
                    || s_len > kRudpMaxDatagram)
                {
                    continue;
                }
                std::memcpy(nack_scratch_[batch].data(), slot.packet.data(), s_len);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (slot.stamp.load(std::memory_order_relaxed) != v1)
                    continue;  // 读期间被覆盖（说明已出截止窗口），跳过

                iov[batch].iov_base = nack_scratch_[batch].data();
                iov[batch].iov_len = s_len;
                std::memset(&msgs[batch], 0, sizeof(msgs[batch]));
                msgs[batch].msg_hdr.msg_name =
                    const_cast<struct sockaddr *>(reinterpret_cast<const struct sockaddr *>(&sa));
                msgs[batch].msg_hdr.msg_namelen = sizeof(sa);
                msgs[batch].msg_hdr.msg_iov = &iov[batch];
                msgs[batch].msg_hdr.msg_iovlen = 1;
                ++batch;
            }
            std::size_t done = 0;
            while (done < batch)
            {
                const int sent = ::sendmmsg(udp_fd_, msgs.data() + done,
                                            static_cast<unsigned int>(batch - done), MSG_NOSIGNAL);
                if (sent < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return pse::err(
                        io_error("NACK 补发失败：" + std::string(std::strerror(errno))));
                }
                if (sent == 0)
                    return pse::err(io_error("NACK 补发失败"));
                resends_.fetch_add(static_cast<std::size_t>(sent), std::memory_order_relaxed);
                done += static_cast<std::size_t>(sent);
            }
        }
        return pse::ok();
    }

    void RudpTunnel::nack_loop()
    {
        core::tune_realtime_thread(-8, true);
        for (;;)
        {
            NackJob job;
            {
                std::unique_lock<std::mutex> lk(nack_mu_);
                nack_cv_.wait(lk, [this] {
                    return stop_.load(std::memory_order_acquire) || !nack_jobs_.empty();
                });
                if (stop_.load(std::memory_order_acquire))
                    return;
                job = std::move(nack_jobs_.front());
                nack_jobs_.pop_front();
            }
            (void)process_nack(job.base, job.req);
        }
    }

    void RudpTunnel::recv_loop()
    {
        core::tune_realtime_thread(-12, true);
        // 收线程：poll(udp_fd_, wake_fd_) 事件驱动 + recvmmsg 批量排空（每次最多 32 包单次 syscall），
        // 预计算大端 peer 地址避免每包字节序转换，PONG 用栈上 seal_into 零堆分配。
        constexpr std::size_t kRecvBatch = 32;
        std::array<std::array<std::uint8_t, 2048>, kRecvBatch> bufs{};
        std::array<sockaddr_in, kRecvBatch> srcs{};
        std::array<struct iovec, kRecvBatch> iovs{};
        std::array<struct mmsghdr, kRecvBatch> msgs{};
        std::array<std::uint8_t, 128> pong_buf{};

        for (std::size_t i = 0; i < kRecvBatch; ++i)
        {
            iovs[i].iov_base = bufs[i].data();
            iovs[i].iov_len = bufs[i].size();
            msgs[i].msg_hdr.msg_name = &srcs[i];
            msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
            msgs[i].msg_hdr.msg_iov = &iovs[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        while (!stop_.load(std::memory_order_acquire))
        {
            struct pollfd pfds[2]{};
            pfds[0].fd = udp_fd_;
            pfds[0].events = POLLIN;
            pfds[1].fd = wake_fd_;
            pfds[1].events = POLLIN;
            const int pr = ::poll(pfds, wake_fd_ >= 0 ? 2 : 1, -1);
            if (pr < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0)
                break;
            if ((pfds[0].revents & POLLIN) == 0)
                continue;

            // 单次 recvmmsg 批量收包（最多 2 轮 × 32 包 = 64 包），大幅削减高频触控/NACK 系统调用开销。
            for (int round = 0; round < 2 && !stop_.load(std::memory_order_relaxed); ++round)
            {
                for (std::size_t i = 0; i < kRecvBatch; ++i)
                    msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
                const int got =
                    ::recvmmsg(udp_fd_, msgs.data(), static_cast<unsigned int>(kRecvBatch),
                               MSG_DONTWAIT, nullptr);
                if (got < 0)
                {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                        break;
                    return;
                }
                if (got == 0)
                    break;
                const std::int64_t batch_now_ms = now_ms();
                const auto cur_peer_sa = current_peer_sa();
                const std::uint32_t peer_ip_be = cur_peer_sa.sin_addr.s_addr;
                const std::uint16_t peer_port_be = cur_peer_sa.sin_port;
                for (int idx = 0; idx < got && !stop_.load(std::memory_order_relaxed); ++idx)
                {
                    const auto u = static_cast<std::size_t>(idx);
                    const std::size_t n = msgs[u].msg_len;
                    const auto &src = srcs[u];
                    const bool src_match =
                        (src.sin_addr.s_addr == peer_ip_be && src.sin_port == peer_port_be);
                    if (!src_match
                        && (n < kRudpMagic.size()
                            || std::memcmp(bufs[u].data(), kRudpMagic.data(), kRudpMagic.size())
                                   != 0))
                    {
                        continue;
                    }
                    const auto pkt = codec_.open(std::span<const std::uint8_t>(bufs[u].data(), n));
                    if (!pkt.has_value())
                        continue;
                    last_recv_ms_.store(batch_now_ms, std::memory_order_relaxed);
                    heartbeat_fail_.store(0, std::memory_order_relaxed);

                    switch (pkt->header.type)
                    {
                    case kTypePing: {
                        const std::size_t plen = codec_.seal_into(
                            kTypePong, 0, pkt->header.seq, 0, 0, 0, 0,
                            pkt->body.subspan(0, std::min<std::size_t>(pkt->body.size(), 64)),
                            pong_buf);
                        if (plen > 0)
                        {
                            (void)::sendto(udp_fd_, pong_buf.data(), plen, MSG_NOSIGNAL,
                                           reinterpret_cast<const struct sockaddr *>(&src),
                                           sizeof(src));
                        }
                        pings_.fetch_add(1, std::memory_order_relaxed);
                        peer_alive_.store(true, std::memory_order_relaxed);
                        break;
                    }
                    case kTypePong: {
                        if (fallback_.load(std::memory_order_acquire)
                            && allow_udp_recover_.load(std::memory_order_acquire)
                            && pkt->header.seq == probe_seq_.load(std::memory_order_acquire))
                        {
                            const auto rtt =
                                batch_now_ms - probe_sent_ms_.load(std::memory_order_acquire);
                            if (rtt >= 0 && rtt < kProbeMaxRttMs)
                            {
                                const int ok_n =
                                    probe_ok_streak_.fetch_add(1, std::memory_order_acq_rel) + 1;
                                if (ok_n >= kProbeConfirmNeeded)
                                    trigger_recover_udp(src, rtt);
                            }
                            else
                            {
                                probe_ok_streak_.store(0, std::memory_order_relaxed);
                            }
                        }
                        break;
                    }
                    case kTypeNack: (void)handle_nack(*pkt); break;
                    case kTypeKeyframe:
                        if (on_keyframe_)
                            on_keyframe_();
                        break;
                    case kTypeLinkStats:
                        if (pkt->body.size() >= 6)
                        {
                            const int rtt_p95 = (static_cast<int>(pkt->body[0]) << 8)
                                              | static_cast<int>(pkt->body[1]);
                            const int drop_d = (static_cast<int>(pkt->body[2]) << 8)
                                             | static_cast<int>(pkt->body[3]);
                            const int nack_d = (static_cast<int>(pkt->body[4]) << 8)
                                             | static_cast<int>(pkt->body[5]);
                            report_client_stats(rtt_p95, drop_d);
                            if (on_link_stats_)
                                on_link_stats_(rtt_p95, drop_d, nack_d);
                        }
                        break;
                    case kTypeInput: {
                        const std::uint32_t seq = pkt->header.seq;
                        const std::uint16_t state_extra = pkt->header.extra;
                        const bool has_state_sync = (state_extra & 0x8000U) != 0U;
                        // 严格单调序号过滤（seq > udp_input_max_seq_）：
                        // 绝不乱序回放旧序号边沿包，彻底根除「TOUCH_DOWN 补发晚于 TOUCH_UP 到达」
                        // 导致 Mutter / Chrome / XWayland 永久卡死幽灵触点的故障；
                        // 丢掉的 TOUCH_UP / BUTTON_UP 由 state_extra 权威位图对账在毫秒级自动自愈。
                        if (seq == 0 || seq <= udp_input_max_seq_)
                            break;
                        if (pkt->body.empty() && !has_state_sync)
                            break;
                        udp_input_max_seq_ = seq;
                        {
                            std::lock_guard<std::mutex> lock(input_cb_mu_);
                            if (on_input_)
                                on_input_(pkt->body, state_extra);
                        }
                        break;
                    }
                    case kTypeBye:
                        if (!fallback_.load(std::memory_order_acquire))
                        {
                            stop_.store(true, std::memory_order_release);
                            peer_alive_.store(false, std::memory_order_relaxed);
                            wake_waiters();
                        }
                        return;
                    default: break;
                    }
                }
                if (got < static_cast<int>(kRecvBatch))
                    break;
            }
        }
    }

    void RudpTunnel::heartbeat_loop()
    {
        std::unique_lock<std::mutex> lock(hb_mu_);
        while (!stop_.load(std::memory_order_acquire))
        {
            if (fallback_.load(std::memory_order_acquire))
            {
                // TCP 回退期：事件驱动 poll 监控 TCP 半关闭，同时按冷却窗口定时探测 P2P 恢复。
                lock.unlock();
                if (tcp_fd_ >= 0)
                {
                    struct pollfd pfds[2]{};
                    pfds[0].fd = tcp_fd_;
                    pfds[0].events = POLLIN | POLLRDHUP;
                    pfds[1].fd = wake_fd_;
                    pfds[1].events = POLLIN;
                    const int pr = ::poll(pfds, wake_fd_ >= 0 ? 2 : 1, 1000);
                    if (pr > 0)
                    {
                        if (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0)
                        {
                            lock.lock();
                            break;
                        }
                        if ((pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP)) != 0)
                        {
                            char probe[16];
                            const ssize_t rn =
                                ::recv(tcp_fd_, probe, sizeof(probe), MSG_DONTWAIT | MSG_PEEK);
                            if (rn <= 0)
                            {
                                stop_.store(true, std::memory_order_release);
                                wake_waiters();
                                lock.lock();
                                break;
                            }
                        }
                    }
                }
                else
                {
                    lock.lock();
                    break;
                }
                if (!stop_.load(std::memory_order_acquire)
                    && fallback_.load(std::memory_order_acquire)
                    && allow_udp_recover_.load(std::memory_order_acquire) && udp_fd_ >= 0)
                {
                    const auto now = now_ms();
                    const auto fb_at = fallback_at_ms_.load(std::memory_order_acquire);
                    const auto cd = recover_cooldown_ms_.load(std::memory_order_relaxed);
                    if (now - fb_at >= cd)
                    {
                        const int sent = probe_sent_count_.fetch_add(1, std::memory_order_relaxed);
                        if (sent < kProbeWindowMax)
                        {
                            send_recovery_probes();
                        }
                        else
                        {
                            // 本轮探测窗口未能连续通过 3 次低延迟确认：退避加倍冷却，防频繁切换。
                            const auto next_cd = std::min(cd * 2, kRecoverMaxCooldownMs);
                            recover_cooldown_ms_.store(next_cd, std::memory_order_relaxed);
                            fallback_at_ms_.store(now, std::memory_order_release);
                            probe_sent_count_.store(0, std::memory_order_relaxed);
                            probe_ok_streak_.store(0, std::memory_order_relaxed);
                            log_line("P2P 恢复探测未就绪，继续走 TCP（"
                                     + std::to_string(next_cd / 1000) + "s 后重试）");
                        }
                    }
                }
                lock.lock();
                continue;
            }

            if (hb_cv_.wait_for(lock, std::chrono::seconds(2),
                                [this] { return stop_.load(std::memory_order_acquire); }))
            {
                break;
            }
            if (fallback_.load(std::memory_order_acquire))
                continue;
            const auto last = last_recv_ms_.load(std::memory_order_relaxed);
            if (last == 0)
                continue;
            const auto age = now_ms() - last;
            const int rtt_p95 = last_rtt_p95_ms_.load(std::memory_order_relaxed);
            // 局域网保持 6s 快速检测；高延迟中继（如 300~750ms DERP）按 RTT 放宽到
            // 最多 14s，避免一次中继抖动就把健康的 UDP 通道误判失联切回 TCP。
            const std::int64_t silent_limit = std::clamp<std::int64_t>(
                std::max<std::int64_t>(6000, static_cast<std::int64_t>(rtt_p95) << 4), 6000, 14000);
            if (age > silent_limit)
            {
                const int fail = heartbeat_fail_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (fail >= 2)
                {
                    peer_alive_.store(false, std::memory_order_relaxed);
                    // UDP 已失联：有 TCP 回退通道就切过去、同一会话继续（并在冷却后自动探测恢复）。
                    if (tcp_fd_ >= 0)
                    {
                        lock.unlock();
                        trigger_fallback("UDP 心跳超时");
                        lock.lock();
                        if (fallback_.load(std::memory_order_acquire))
                            continue;
                    }
                    stop_.store(true, std::memory_order_release);
                    wake_waiters();
                    break;
                }
            }
        }
    }

}  // namespace tethrlink::net
