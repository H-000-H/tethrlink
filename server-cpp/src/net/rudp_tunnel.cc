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

    }  // namespace

    RudpTunnel::RudpTunnel(int udp_fd, const Endpoint &peer, const crypto::SessionKeys &keys,
                           int tcp_fd, bool enable_fec, std::function<void()> on_keyframe,
                           std::function<void(int, int, int)> on_link_stats, bool fast_mac) noexcept
        : udp_fd_(udp_fd),
          peer_(peer),
          keys_(keys),
          codec_(keys, fast_mac),
          tcp_fd_(tcp_fd),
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
    void RudpTunnel::trigger_fallback() noexcept
    {
        bool expected = false;
        if (!fallback_started_.compare_exchange_strong(expected, true))
            return;
        std::lock_guard<std::mutex> lock(tcp_write_mu_);
        if (tcp_fd_ >= 0)
        {
            const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, 3, 0x00};
            (void)write_tcp_all(ctl, sizeof(ctl));
            fallback_.store(true, std::memory_order_relaxed);
        }
    }

    auto RudpTunnel::write_tcp_all(const std::uint8_t *data, std::size_t len) -> bool
    {
        // 阻塞写 + 部分写循环。TCP 写满时最多等 5s，stop() 通过 wake_fd_ 立刻打断。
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
                if (elapsed >= 5000)
                    return false;
                struct pollfd pfds[2]{};
                pfds[0].fd = tcp_fd_;
                pfds[0].events = POLLOUT;
                pfds[1].fd = wake_fd_;
                pfds[1].events = POLLIN;
                const int pr =
                    ::poll(pfds, wake_fd_ >= 0 ? 2 : 1, static_cast<int>(5000 - elapsed));
                if (pr < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if (pr == 0 || (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0))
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
                const auto sa = to_sockaddr(peer_);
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
        const auto sa = to_sockaddr(peer_);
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
        const auto sa = to_sockaddr(peer_);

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
            if (total >= 12 || (high_rtt && total >= 4) || (total >= 2 && fec_hot_frames_ > 0))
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
        const auto sa = to_sockaddr(peer_);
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
        const auto peer_sa = to_sockaddr(peer_);
        const std::uint32_t peer_ip_be = peer_sa.sin_addr.s_addr;
        const std::uint16_t peer_port_be = peer_sa.sin_port;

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
                                           reinterpret_cast<const struct sockaddr *>(&peer_sa),
                                           sizeof(peer_sa));
                        }
                        pings_.fetch_add(1, std::memory_order_relaxed);
                        peer_alive_.store(true, std::memory_order_relaxed);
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
                            last_rtt_p95_ms_.store(rtt_p95, std::memory_order_relaxed);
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
            if (hb_cv_.wait_for(lock, std::chrono::seconds(2),
                                [this] { return stop_.load(std::memory_order_acquire); }))
            {
                break;
            }
            if (fallback_.load(std::memory_order_acquire))
                break;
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
                    // UDP 已失联：有 TCP 回退通道就切过去、同一会话继续。
                    if (tcp_fd_ >= 0)
                    {
                        lock.unlock();
                        trigger_fallback();
                        if (fallback_.load(std::memory_order_acquire))
                        {
                            // 回退后改为阻塞监控 TCP 半关闭，桌面静止时也能毫秒级感知断开。
                            while (!stop_.load(std::memory_order_acquire))
                            {
                                struct pollfd pfds[2]{};
                                pfds[0].fd = tcp_fd_;
                                pfds[0].events = POLLIN | POLLRDHUP;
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
                                if ((pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP))
                                    != 0)
                                {
                                    char probe[16];
                                    const ssize_t rn = ::recv(tcp_fd_, probe, sizeof(probe),
                                                              MSG_DONTWAIT | MSG_PEEK);
                                    if (rn <= 0)
                                    {
                                        stop_.store(true, std::memory_order_release);
                                        wake_waiters();
                                        break;
                                    }
                                }
                            }
                            return;
                        }
                        lock.lock();
                    }
                    stop_.store(true, std::memory_order_release);
                    wake_waiters();
                    break;
                }
            }
        }
    }

}  // namespace tethrlink::net
