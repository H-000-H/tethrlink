#ifdef _WIN32

#include "platform/win32/win32_rudp.hh"

#include <iphlpapi.h>
#include <mswsock.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string_view>

namespace tethrlink::win32
{
    namespace
    {
        [[nodiscard]] auto now_ms() noexcept -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
        /** 公网 IPv4（排除 RFC1918 / CGNAT 100.64/10 / 回环 / 链路本地 / 组播）。 */
        [[nodiscard]] bool is_public_src_ipv4(const sockaddr_in &sa) noexcept
        {
            if (sa.sin_family != AF_INET)
                return false;
            const std::uint32_t ip = ntohl(sa.sin_addr.s_addr);
            const unsigned a = (ip >> 24) & 0xFFu;
            const unsigned b = (ip >> 16) & 0xFFu;
            if (a == 0 || a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31)
                || (a == 192 && b == 168) || (a == 169 && b == 254)
                || (a == 100 && b >= 64 && b <= 127) || a >= 224)
                return false;
            return true;
        }

        [[nodiscard]] auto pack_sockaddr(const sockaddr_in &sa) noexcept -> std::uint64_t
        {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(sa.sin_addr.s_addr))
                    << 16)
                 | static_cast<std::uint64_t>(static_cast<std::uint16_t>(sa.sin_port));
        }

        [[nodiscard]] auto unpack_sockaddr(std::uint64_t packed) noexcept -> sockaddr_in
        {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = static_cast<ULONG>(packed >> 16);
            sa.sin_port = static_cast<USHORT>(packed & 0xFFFFu);
            return sa;
        }

        [[nodiscard]] auto sockaddr_to_string(const sockaddr_in &sa) -> std::string
        {
            char ip[INET_ADDRSTRLEN]{};
            (void)InetNtopA(AF_INET, &sa.sin_addr, ip, sizeof(ip));
            return std::string(ip) + ":" + std::to_string(ntohs(sa.sin_port));
        }
    }  // namespace

    Win32RudpTunnel::Win32RudpTunnel(SOCKET udp_sock, const sockaddr_in &peer,
                                     const crypto::SessionKeys &keys, SOCKET tcp_sock,
                                     bool enable_fec, std::function<void()> on_keyframe,
                                     std::function<void(int, int, int)> on_link_stats,
                                     bool fast_mac)
        : udp_sock_(udp_sock),
          peer_packed_(pack_sockaddr(peer)),
          tcp_sock_(tcp_sock),
          codec_(keys, fast_mac),
          fec_enabled_(enable_fec),
          on_keyframe_(std::move(on_keyframe)),
          on_link_stats_(std::move(on_link_stats)),
          ring_(std::make_unique<RingSlot[]>(net::kSendRing))
    {
        const int sndbuf = 2 * 1024 * 1024;
        const int rcvbuf = 4 * 1024 * 1024;
        (void)setsockopt(udp_sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf),
                         sizeof(sndbuf));
        (void)setsockopt(udp_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&rcvbuf),
                         sizeof(rcvbuf));
        // 禁用 Windows UDP SIO_UDP_CONNRESET，防止偶发 ICMP 不可达打断 recv_loop 收包
        BOOL new_behavior = FALSE;
        DWORD bytes_returned = 0;
        (void)WSAIoctl(udp_sock_, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior), nullptr,
                       0, &bytes_returned, nullptr, nullptr);

        // TCP 发送超时 2s（SO_SNDTIMEO 只影响 send 不影响同 socket 输入线程的 recv）：
        // 防止回退 TCP / 拥塞时 send() 无限阻塞把发送环与内核缓冲拖成秒级延迟黑洞。
        if (tcp_sock_ != INVALID_SOCKET)
        {
            const DWORD snd_to = 2000;
            (void)setsockopt(tcp_sock_, SOL_SOCKET, SO_SNDTIMEO,
                             reinterpret_cast<const char *>(&snd_to), sizeof(snd_to));
        }
        last_recv_ms_.store(now_ms(), std::memory_order_relaxed);
        udp_event_ = WSACreateEvent();
        wake_event_ = WSACreateEvent();
        if (udp_sock_ != INVALID_SOCKET && udp_event_ != WSA_INVALID_EVENT)
            (void)WSAEventSelect(udp_sock_, udp_event_, FD_READ);
    }

    Win32RudpTunnel::~Win32RudpTunnel()
    {
        stop(false);
        if (udp_sock_ != INVALID_SOCKET)
        {
            (void)WSAEventSelect(udp_sock_, nullptr, 0);
            closesocket(udp_sock_);
            udp_sock_ = INVALID_SOCKET;
        }
        if (udp_event_ != WSA_INVALID_EVENT)
        {
            WSACloseEvent(udp_event_);
            udp_event_ = WSA_INVALID_EVENT;
        }
        if (wake_event_ != WSA_INVALID_EVENT)
        {
            WSACloseEvent(wake_event_);
            wake_event_ = WSA_INVALID_EVENT;
        }
    }

    void Win32RudpTunnel::wake_all() noexcept
    {
        if (wake_event_ != WSA_INVALID_EVENT)
            (void)WSASetEvent(wake_event_);
        hb_cv_.notify_all();
    }

    void Win32RudpTunnel::set_on_log(std::function<void(const std::string &)> cb)
    {
        std::lock_guard<std::mutex> lock(log_mu_);
        on_log_ = std::move(cb);
    }

    void Win32RudpTunnel::log_line(const std::string &msg)
    {
        std::function<void(const std::string &)> cb;
        {
            std::lock_guard<std::mutex> lock(log_mu_);
            cb = on_log_;
        }
        if (cb)
            cb(msg);
    }

    auto Win32RudpTunnel::current_peer() const noexcept -> sockaddr_in
    {
        return unpack_sockaddr(peer_packed_.load(std::memory_order_relaxed));
    }

    void Win32RudpTunnel::migrate_peer(const sockaddr_in &src)
    {
        if (!is_public_src_ipv4(src))
            return;
        const std::uint64_t next_packed = pack_sockaddr(src);
        const std::uint64_t prev_packed =
            peer_packed_.exchange(next_packed, std::memory_order_relaxed);
        if (prev_packed == next_packed)
            return;
        log_line("UDP 对端映射迁移 " + sockaddr_to_string(unpack_sockaddr(prev_packed)) + " → "
                 + sockaddr_to_string(src));
    }

    void Win32RudpTunnel::start()
    {
        bool expected = false;
        if (!started_.compare_exchange_strong(expected, true))
            return;
        recv_thread_ = std::thread([this] { recv_loop(); });
        hb_thread_ = std::thread([this] { heartbeat_loop(); });
        nack_thread_ = std::thread([this] { nack_loop(); });
    }

    void Win32RudpTunnel::stop(bool notify)
    {
        std::lock_guard<std::mutex> lock(stop_mu_);
        stop_.store(true, std::memory_order_release);
        wake_all();
        {
            std::lock_guard<std::mutex> lk(nack_mu_);
            nack_jobs_.clear();
        }
        nack_cv_.notify_all();
        if (notify && udp_sock_ != INVALID_SOCKET && !fallback_.load(std::memory_order_acquire))
        {
            std::array<std::uint8_t, 64> bye_buf{};
            const std::size_t blen = codec_.seal_into(net::kTypeBye, 0, 0, 0, 0, 0, 0, {}, bye_buf);
            if (blen > 0)
                (void)send_raw(std::span<const std::uint8_t>(bye_buf.data(), blen));
        }
        if (recv_thread_.joinable())
            recv_thread_.join();
        if (hb_thread_.joinable())
            hb_thread_.join();
        if (nack_thread_.joinable())
            nack_thread_.join();
    }

    void Win32RudpTunnel::set_on_input(
        std::function<void(std::span<const std::uint8_t>, std::uint16_t)> cb)
    {
        std::lock_guard<std::mutex> lock(input_cb_mu_);
        on_input_ = std::move(cb);
    }

    auto Win32RudpTunnel::stats() const noexcept -> Stats
    {
        return Stats{
            .frames = frames_sent_.load(std::memory_order_relaxed),
            .bytes = bytes_sent_.load(std::memory_order_relaxed),
            .nacks = nacks_.load(std::memory_order_relaxed),
            .resends = resends_.load(std::memory_order_relaxed),
            .pings = pings_.load(std::memory_order_relaxed),
        };
    }

    auto Win32RudpTunnel::send_raw(std::span<const std::uint8_t> packet) -> bool
    {
        return send_raw_to(packet, current_peer());
    }

    auto Win32RudpTunnel::send_raw_to(std::span<const std::uint8_t> packet, const sockaddr_in &dst)
        -> bool
    {
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            const int n = sendto(udp_sock_, reinterpret_cast<const char *>(packet.data()),
                                 static_cast<int>(packet.size()), 0,
                                 reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
            if (n == static_cast<int>(packet.size()))
                return true;
            if (WSAGetLastError() != WSAEWOULDBLOCK)
                return false;
            WSAPOLLFD pfd{};
            pfd.fd = udp_sock_;
            pfd.events = POLLWRNORM;
            if (WSAPoll(&pfd, 1, 5) <= 0)
                return false;
        }
        return false;
    }

    void Win32RudpTunnel::report_client_stats(int rtt_p95_ms, int drop_delta) noexcept
    {
        if (rtt_p95_ms > 0)
            last_rtt_p95_ms_.store(rtt_p95_ms, std::memory_order_relaxed);
        if (fallback_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire))
            return;
        const auto now = now_ms();
        const auto prev_ts = last_stats_at_ms_.load(std::memory_order_relaxed);
        if (prev_ts > 0 && now - prev_ts < 500)
            return;
        last_stats_at_ms_.store(now, std::memory_order_relaxed);

        const auto entered = udp_entered_at_ms_.load(std::memory_order_relaxed);
        if (entered > 0 && now - entered < 8000)
        {
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            return;
        }
        if (drop_delta >= 10)
        {
            const int streak = consec_drop_secs_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (streak >= 4 && tcp_sock_ != INVALID_SOCKET)
                trigger_fallback("UDP 连续严重丢帧（防黑屏）");
        }
        else if (drop_delta <= 1)
        {
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            if (entered > 0 && now - entered >= kUdpStableResetMs)
                recover_cooldown_ms_.store(kRecoverMinCooldownMs, std::memory_order_relaxed);
        }
    }

    void Win32RudpTunnel::trigger_fallback(const char *reason) noexcept
    {
        std::int64_t next_cd_s = 30;
        bool switched = false;
        {
            std::lock_guard<std::mutex> lock(tcp_write_mu_);
            if (fallback_.load(std::memory_order_acquire) || tcp_sock_ == INVALID_SOCKET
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
                log_line("⚠ " + why + "，已无损切回 TCP（会话保持不中断）");
            }
        }
    }

    void Win32RudpTunnel::trigger_recover_udp(const sockaddr_in &new_peer,
                                              std::int64_t rtt_ms) noexcept
    {
        bool switched = false;
        {
            std::lock_guard<std::mutex> lock(tcp_write_mu_);
            if (!fallback_.load(std::memory_order_acquire) || tcp_sock_ == INVALID_SOCKET
                || stop_.load(std::memory_order_acquire))
            {
                return;
            }
            peer_packed_.store(pack_sockaddr(new_peer), std::memory_order_release);
            const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, 6, 0x00};
            if (!write_tcp_all(ctl, sizeof(ctl)))
                return;
            const auto now = now_ms();
            last_recv_ms_.store(now, std::memory_order_relaxed);
            hb_fail_.store(0, std::memory_order_relaxed);
            consec_drop_secs_.store(0, std::memory_order_relaxed);
            probe_ok_streak_.store(0, std::memory_order_relaxed);
            probe_sent_count_.store(0, std::memory_order_relaxed);
            udp_entered_at_ms_.store(now, std::memory_order_release);
            fallback_.store(false, std::memory_order_release);
            switched = true;
        }
        if (switched)
        {
            hb_cv_.notify_all();
            if (on_keyframe_)
                on_keyframe_();
            log_line("✓ UDP P2P 探测恢复健康（RTT " + std::to_string(rtt_ms)
                     + "ms），已自动切回 UDP 直连");
        }
    }

    void Win32RudpTunnel::send_recovery_probes() noexcept
    {
        if (udp_sock_ == INVALID_SOCKET || stop_.load(std::memory_order_acquire))
            return;
        const std::uint32_t seq = probe_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
        probe_sent_ms_.store(now_ms(), std::memory_order_release);
        std::array<std::uint8_t, 128> pkt{};
        const std::size_t plen = codec_.seal_into(net::kTypePing, 0, seq, 0, 0, 0, 0, {}, pkt);
        if (plen > 0)
            (void)send_raw(std::span<const std::uint8_t>(pkt.data(), plen));
    }

    auto Win32RudpTunnel::write_tcp_all(const std::uint8_t *data, std::size_t len) -> bool
    {
        const auto start_ms = now_ms();
        std::size_t off = 0;
        while (off < len)
        {
            if (stop_.load(std::memory_order_acquire))
                return false;
            const int n = send(tcp_sock_, reinterpret_cast<const char *>(data + off),
                               static_cast<int>(len - off), 0);
            if (n > 0)
            {
                off += static_cast<std::size_t>(n);
                continue;
            }
            const int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK)
            {
                const auto elapsed = now_ms() - start_ms;
                if (elapsed >= 2000)
                    return false;
                WSAPOLLFD pfd{};
                pfd.fd = tcp_sock_;
                pfd.events = POLLWRNORM;
                const int pr =
                    WSAPoll(&pfd, 1, static_cast<INT>(std::min<std::int64_t>(200, 2000 - elapsed)));
                if (pr < 0)
                    return false;
                continue;
            }
            return false;
        }
        return true;
    }

    auto Win32RudpTunnel::push_control(std::uint8_t subtype, std::uint8_t value) -> bool
    {
        if (tcp_sock_ == INVALID_SOCKET || stop_.load(std::memory_order_acquire))
            return false;
        std::lock_guard<std::mutex> lock(tcp_write_mu_);
        const std::uint8_t ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, subtype, value};
        return write_tcp_all(ctl, sizeof(ctl));
    }

    auto Win32RudpTunnel::send_frame(std::span<const std::uint8_t> payload) -> bool
    {
        const std::size_t total = (payload.size() + net::kRudpMaxChunk - 1) / net::kRudpMaxChunk;
        if (total == 0 || total > 0xFFFF)
            return false;

        const std::uint32_t frame = next_frame_;
        next_frame_ = (next_frame_ + 1) & 0xFFFFFFFFu;
        const std::uint32_t base = next_seq_;
        const sockaddr_in dst = current_peer();

        for (std::size_t i = 0; i < total; ++i)
        {
            const std::size_t off = i * net::kRudpMaxChunk;
            const std::size_t n = std::min(net::kRudpMaxChunk, payload.size() - off);
            const std::uint32_t seq = next_seq_;
            next_seq_ = (next_seq_ + 1) & 0xFFFFFFFFu;
            const std::uint8_t flags = (i + 1 == total) ? 0x01 : 0x00;

            auto &slot = ring_[seq & net::kSendRingMask];
            const std::uint64_t ver = slot.stamp.load(std::memory_order_relaxed);
            slot.stamp.store(ver + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);

            slot.frame = frame;
            slot.index = static_cast<std::uint16_t>(i);
            const std::size_t sealed_len = codec_.seal_into(
                net::kTypeData, flags, seq, base, frame, static_cast<std::uint16_t>(i),
                static_cast<std::uint16_t>(total), payload.subspan(off, n), slot.packet);
            if (sealed_len == 0)
            {
                slot.packet_len = 0;
                slot.stamp.store(ver + 2, std::memory_order_release);
                return false;
            }
            slot.packet_len = static_cast<std::uint16_t>(sealed_len);
            slot.stamp.store(ver + 2, std::memory_order_release);

            if (!send_raw_to(std::span<const std::uint8_t>(slot.packet.data(), sealed_len), dst))
                return false;
        }

        // 自适应 XOR FEC（与 Linux RudpTunnel 策略一致：>=12 片常态加护，
        // 中高延迟 RTT>=40ms 下探到 >=4 片，近期有 NACK 时下探到 >=2 片，单包丢失 0-RTT 本地恢复）。
        if (fec_enabled_ && total >= 2)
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
            const bool high_rtt = last_rtt_p95_ms_.load(std::memory_order_relaxed) >= 40;
            const bool send_fec =
                (total >= 12) || (high_rtt && total >= 4) || (total >= 2 && fec_hot_frames_ > 0);
            if (send_fec)
            {
                const std::size_t stride = (total >= 12) ? kFecGroupChunks : total;
                std::array<std::uint8_t, net::kRudpMaxChunk> xor_buf{};
                std::array<std::uint8_t, net::kRudpMaxDatagram> fec_pkt{};
                for (std::size_t g = 0; g < total; g += stride)
                {
                    const std::size_t g_end = std::min(total, g + stride);
                    const std::size_t g_count = g_end - g;
                    if (g_count < 2)
                        continue;
                    // 首片直接拷贝进 xor_buf，省掉每组一次整块 memset(0) + 一次整块 XOR。
                    const std::size_t off0 = g * net::kRudpMaxChunk;
                    const std::size_t n0 = std::min(net::kRudpMaxChunk, payload.size() - off0);
                    std::memcpy(xor_buf.data(), payload.data() + off0, n0);
                    if (n0 < net::kRudpMaxChunk)
                        std::memset(xor_buf.data() + n0, 0, net::kRudpMaxChunk - n0);
                    std::uint16_t xor_len = static_cast<std::uint16_t>(n0);
                    for (std::size_t i = g + 1; i < g_end; ++i)
                    {
                        const std::size_t off = i * net::kRudpMaxChunk;
                        const std::size_t n = std::min(net::kRudpMaxChunk, payload.size() - off);
                        xor_len ^= static_cast<std::uint16_t>(n);
                        net::xor_bytes_fast(xor_buf.data(), payload.data() + off, n);
                    }
                    // 与 Linux rudp_tunnel.cc / Android Rudp.kt 严格对齐：
                    //   flags = g_count，index = g_start，total = 整帧总片数 total，载荷长度固定 kRudpMaxChunk。
                    const std::uint32_t fec_seq =
                        (base + static_cast<std::uint32_t>(g)) & 0xFFFFFFFFu;
                    const std::size_t flen = codec_.seal_into(
                        net::kTypeFec, static_cast<std::uint8_t>(g_count), fec_seq, base, frame,
                        static_cast<std::uint16_t>(g), static_cast<std::uint16_t>(total),
                        std::span<const std::uint8_t>(xor_buf.data(), net::kRudpMaxChunk), fec_pkt,
                        xor_len);
                    if (flen > 0)
                        (void)send_raw_to(std::span<const std::uint8_t>(fec_pkt.data(), flen), dst);
                }
            }
        }

        frames_sent_.fetch_add(1, std::memory_order_relaxed);
        bytes_sent_.fetch_add(payload.size(), std::memory_order_relaxed);
        return true;
    }

    auto Win32RudpTunnel::push_framed(std::span<const std::uint8_t> framed) -> bool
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
                wake_all();
                return false;
            }
            return true;
        }

        if (send_frame(framed.subspan(4)))
            return true;

        if (tcp_sock_ != INVALID_SOCKET)
        {
            trigger_fallback();
            if (fallback_.load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> lock(tcp_write_mu_);
                if (!write_tcp_all(framed.data(), framed.size()))
                {
                    stop_.store(true, std::memory_order_release);
                    wake_all();
                    return false;
                }
                return true;
            }
        }
        stop_.store(true, std::memory_order_release);
        wake_all();
        return false;
    }

    void Win32RudpTunnel::handle_nack(const net::RudpPacket &pkt)
    {
        auto req = net::parse_nack(pkt.body);
        if (!req.has_value())
            return;
        nacks_.fetch_add(1, std::memory_order_relaxed);
        if (req->indices.empty())
            return;
        // 补发投递到独立 nack_thread_，防止几十片 NACK 补发阻塞 recv_loop 里的实时触控与 PING。
        {
            std::lock_guard<std::mutex> lk(nack_mu_);
            if (nack_jobs_.size() >= 64)
                nack_jobs_.pop_front();
            nack_jobs_.push_back(NackJob{pkt.header.base, std::move(*req)});
        }
        nack_cv_.notify_one();
    }

    void Win32RudpTunnel::process_nack(std::uint32_t base, const net::NackRequest &req)
    {
        const sockaddr_in dst = current_peer();
        for (const std::uint16_t idx : req.indices)
        {
            if (stop_.load(std::memory_order_acquire))
                return;
            const std::uint32_t seq = (base + idx) & 0xFFFFFFFFu;
            const auto &slot = ring_[seq & net::kSendRingMask];
            const std::uint64_t v1 = slot.stamp.load(std::memory_order_acquire);
            if ((v1 & 1ULL) != 0ULL || v1 == 0ULL)
                continue;
            const std::uint32_t s_frame = slot.frame;
            const std::uint16_t s_index = slot.index;
            const std::uint16_t s_len = slot.packet_len;
            if (s_frame != req.want_frame || s_index != idx || s_len == 0
                || s_len > net::kRudpMaxDatagram)
            {
                continue;
            }
            std::memcpy(nack_scratch_.data(), slot.packet.data(), s_len);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.stamp.load(std::memory_order_relaxed) != v1)
                continue;
            if (send_raw_to(std::span<const std::uint8_t>(nack_scratch_.data(), s_len), dst))
                resends_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Win32RudpTunnel::nack_loop()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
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
            process_nack(job.base, job.req);
        }
    }

    void Win32RudpTunnel::recv_loop()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::array<std::uint8_t, 2048> buf{};
        std::array<std::uint8_t, 128> pong_buf{};
        WSAEVENT events[2] = {udp_event_, wake_event_};

        while (!stop_.load(std::memory_order_acquire))
        {
            const DWORD wr = WSAWaitForMultipleEvents(2, events, FALSE, WSA_INFINITE, FALSE);
            if (wr == WSA_WAIT_EVENT_0 + 1 || wr == WSA_WAIT_FAILED)
                break;
            if (wr == WSA_WAIT_EVENT_0)
            {
                WSANETWORKEVENTS ne{};
                (void)WSAEnumNetworkEvents(udp_sock_, udp_event_, &ne);
            }

            const std::int64_t batch_now_ms = now_ms();
            for (int drained = 0; drained < 64 && !stop_.load(std::memory_order_relaxed); ++drained)
            {
                sockaddr_in src{};
                int src_len = sizeof(src);
                const int n = recvfrom(udp_sock_, reinterpret_cast<char *>(buf.data()),
                                       static_cast<int>(buf.size()), 0,
                                       reinterpret_cast<sockaddr *>(&src), &src_len);
                if (n <= 0)
                    break;
                const std::uint64_t src_packed = pack_sockaddr(src);
                const bool src_match = (src_packed == peer_packed_.load(std::memory_order_relaxed));
                if (!src_match
                    && (static_cast<std::size_t>(n) < net::kRudpMagic.size()
                        || std::memcmp(buf.data(), net::kRudpMagic.data(), net::kRudpMagic.size())
                               != 0))
                {
                    continue;
                }
                const auto pkt = codec_.open(
                    std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
                if (!pkt.has_value())
                    continue;
                last_recv_ms_.store(batch_now_ms, std::memory_order_relaxed);
                hb_fail_.store(0, std::memory_order_relaxed);
                if (!src_match && is_public_src_ipv4(src))
                    migrate_peer(src);

                switch (pkt->header.type)
                {
                case net::kTypePing: {
                    const std::size_t plen = codec_.seal_into(
                        net::kTypePong, 0, pkt->header.seq, 0, 0, 0, 0,
                        pkt->body.subspan(0, std::min<std::size_t>(pkt->body.size(), 64)),
                        pong_buf);
                    if (plen > 0)
                        (void)send_raw_to(std::span<const std::uint8_t>(pong_buf.data(), plen),
                                          src);
                    pings_.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                case net::kTypePong: {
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
                case net::kTypeNack: handle_nack(*pkt); break;
                case net::kTypeKeyframe:
                    if (on_keyframe_)
                        on_keyframe_();
                    break;
                case net::kTypeLinkStats:
                    if (pkt->body.size() >= 6)
                    {
                        const int rtt_p95 =
                            (static_cast<int>(pkt->body[0]) << 8) | static_cast<int>(pkt->body[1]);
                        const int drop_d =
                            (static_cast<int>(pkt->body[2]) << 8) | static_cast<int>(pkt->body[3]);
                        const int nack_d =
                            (static_cast<int>(pkt->body[4]) << 8) | static_cast<int>(pkt->body[5]);
                        report_client_stats(rtt_p95, drop_d);
                        if (on_link_stats_)
                            on_link_stats_(rtt_p95, drop_d, nack_d);
                    }
                    break;
                case net::kTypeInput: {
                    const std::uint32_t seq = pkt->header.seq;
                    const std::uint16_t state_extra = pkt->header.extra;
                    const bool has_state_sync = (state_extra & 0x8000U) != 0U;
                    // 严格单调序号过滤：绝不乱序回放滞后边沿包，防卡幽灵触点/按键；
                    // 丢掉的抬起包由 state_extra 权威位图自动对账释放。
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
                case net::kTypeBye:
                    if (!fallback_.load(std::memory_order_acquire))
                    {
                        stop_.store(true, std::memory_order_release);
                        wake_all();
                    }
                    return;
                default: break;
                }
            }
        }
    }

    void Win32RudpTunnel::heartbeat_loop()
    {
        udp_entered_at_ms_.store(now_ms(), std::memory_order_release);
        std::unique_lock<std::mutex> lock(hb_mu_);
        while (!stop_.load(std::memory_order_acquire))
        {
            if (fallback_.load(std::memory_order_acquire))
            {
                if (hb_cv_.wait_for(lock, std::chrono::seconds(1),
                                    [this] { return stop_.load(std::memory_order_acquire); }))
                {
                    break;
                }
                if (!fallback_.load(std::memory_order_acquire)
                    || !allow_udp_recover_.load(std::memory_order_acquire)
                    || udp_sock_ == INVALID_SOCKET)
                {
                    continue;
                }
                const auto now = now_ms();
                const auto fb_at = fallback_at_ms_.load(std::memory_order_acquire);
                const auto cd = recover_cooldown_ms_.load(std::memory_order_relaxed);
                if (now - fb_at >= cd)
                {
                    const int sent = probe_sent_count_.fetch_add(1, std::memory_order_relaxed);
                    if (sent < kProbeWindowMax)
                    {
                        lock.unlock();
                        send_recovery_probes();
                        lock.lock();
                    }
                    else
                    {
                        const auto next_cd = std::min(cd * 2, kRecoverMaxCooldownMs);
                        recover_cooldown_ms_.store(next_cd, std::memory_order_relaxed);
                        fallback_at_ms_.store(now, std::memory_order_release);
                        probe_sent_count_.store(0, std::memory_order_relaxed);
                        probe_ok_streak_.store(0, std::memory_order_relaxed);
                        lock.unlock();
                        log_line("P2P 恢复探测未就绪，继续走 TCP（"
                                 + std::to_string(next_cd / 1000) + "s 后重试）");
                        lock.lock();
                    }
                }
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
            const int rtt_p95 = last_rtt_p95_ms_.load(std::memory_order_relaxed);
            const std::int64_t silent_limit = std::clamp<std::int64_t>(
                std::max<std::int64_t>(6000, static_cast<std::int64_t>(rtt_p95) << 4), 6000, 14000);
            if (now_ms() - last > silent_limit)
            {
                const int fail = hb_fail_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (fail >= 2)
                {
                    if (tcp_sock_ != INVALID_SOCKET)
                    {
                        lock.unlock();
                        trigger_fallback("UDP 心跳超时");
                        lock.lock();
                        if (fallback_.load(std::memory_order_acquire))
                            continue;
                    }
                    stop_.store(true, std::memory_order_release);
                    wake_all();
                    break;
                }
            }
        }
    }

    auto probe_stun_mappings(SOCKET udp_sock, int total_timeout_ms, std::string *first_target)
        -> std::vector<StunEndpoint>
    {
        // probe_stun_mappings rewritten marker
        std::vector<StunEndpoint> out;
        if (udp_sock == INVALID_SOCKET || total_timeout_ms <= 0)
            return out;

        // 关键修复 1：禁用 SIO_UDP_CONNRESET。校园网中向多个 STUN 并发探测，部分不可达目标返回
        // ICMP 端口不可达，Windows 默认会把它变成 WSAECONNRESET 让 recvfrom/WSAPoll 直接报错退出，
        // 导致约 50ms 就回了的 STUN 结果永远读不到（此前 TLPI1 公网映射恒为空的直接原因）。
        BOOL new_behavior = FALSE;
        DWORD bytes_returned = 0;
        (void)WSAIoctl(udp_sock, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior), nullptr, 0,
                       &bytes_returned, nullptr, nullptr);

        // 实测可达性筛选（剔除校园网下超时率高的 108.131.x.x / stun.miwifi.com），B 站 3478 国内约 50ms。
        // 直接用验证过开放 3478 的 STUN 节点 IP：避免 stun.chat.bilibili.com 轮询 DNS 解析到
        // 未开 STUN 的其他 CDN 节点导致 900ms 零回包。同时兼容 IPv4 字面量，getaddrinfo 无需走 DNS。
        // 节点分散到多个目标网络，覆盖校园网按目标分路由的多出口；域名跟随 DNS 更新。
        static const std::array<std::pair<const char *, std::uint16_t>, 11> kServers{{
            {"106.12.251.193", 3478},
            {"stun.chat.bilibili.com", 3478},
            {"77.72.169.211", 3478},
            {"stun.linphone.org", 3478},
            {"stun.voipzoom.com", 3478},
            {"46.225.95.169", 443},
            {"stun.cloudflare.com", 3478},
            {"stun.hot-chilli.net", 3478},
            {"stun.antisip.com", 3478},
            {"stun.sipnet.net", 3478},
            {"stun.miwifi.com", 3478},
        }};
        static constexpr std::uint8_t kMagic[4] = {0x21, 0x12, 0xA4, 0x42};

        // DNS 解析做进程内静态缓存，避免每次握手同步 getaddrinfo 卡住拖慢连接。
        static std::mutex dns_mu;
        static std::vector<sockaddr_in> cached_dsts;
        std::vector<sockaddr_in> dsts;
        {
            std::lock_guard<std::mutex> lock(dns_mu);
            dsts = cached_dsts;
        }
        if (dsts.empty())
        {
            for (const auto &[host, port] : kServers)
            {
                sockaddr_in lit{};
                lit.sin_family = AF_INET;
                lit.sin_port = htons(port);
                if (InetPtonA(AF_INET, host, &lit.sin_addr) == 1)
                {
                    dsts.push_back(lit);
                    continue;
                }
                addrinfo hints{};
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                addrinfo *res = nullptr;
                if (getaddrinfo(host, nullptr, &hints, &res) != 0 || res == nullptr)
                    continue;
                for (addrinfo *it = res; it != nullptr; it = it->ai_next)
                {
                    if (it->ai_family != AF_INET)
                        continue;
                    sockaddr_in dst{};
                    std::memcpy(&dst, it->ai_addr, sizeof(dst));
                    dst.sin_port = htons(port);
                    dsts.push_back(dst);
                    break;
                }
                freeaddrinfo(res);
            }
            if (!dsts.empty())
            {
                std::lock_guard<std::mutex> lock(dns_mu);
                cached_dsts = dsts;
            }
        }

        std::uint32_t tid_seed = static_cast<std::uint32_t>(now_ms() & 0xFFFFFFFFULL);
        int sent_count = 0;
        for (const auto &dst : dsts)
        {
            std::array<std::uint8_t, 20> req{};
            req[0] = 0x00;
            req[1] = 0x01;
            std::memcpy(req.data() + 4, kMagic, 4);
            ++tid_seed;
            for (std::size_t k = 0; k < 12; ++k)
                req[8 + k] =
                    static_cast<std::uint8_t>(((tid_seed + k) * 2654435761u + k * 31u) & 0xFFu);
            if (sendto(udp_sock, reinterpret_cast<const char *>(req.data()),
                       static_cast<int>(req.size()), 0, reinterpret_cast<const sockaddr *>(&dst),
                       sizeof(dst))
                == static_cast<int>(req.size()))
            {
                ++sent_count;
                if (first_target && first_target->empty())
                {
                    char ipbuf[INET_ADDRSTRLEN]{};
                    if (inet_ntop(AF_INET, &dst.sin_addr, ipbuf, sizeof(ipbuf)))
                        *first_target =
                            std::string(ipbuf) + ":" + std::to_string(ntohs(dst.sin_port));
                }
            }
        }
        if (dsts.empty())
            return out;

        const auto start_t = now_ms();
        const auto deadline = start_t + total_timeout_ms;
        std::array<std::uint8_t, 2048> buf{};
        std::int64_t last_reply_ms = 0;
        while (true)
        {
            const auto now = now_ms();
            // 多出口校园网下尽量收齐各出口映射（与 Linux resolve_mappings_multi 对齐），
            // 收齐所有发送目标后立即返回；已拿到 >=2 个且静默 150ms 后也可提前返回，不拖慢握手。
            const bool all_replied = static_cast<int>(out.size()) >= sent_count && !out.empty();
            const bool enough =
                all_replied
                || (out.size() >= 2 && last_reply_ms > 0 && (now - last_reply_ms) >= 150)
                || (out.size() >= 1 && (now - start_t) >= 450);
            if (enough || now >= deadline)
                break;
            const auto remain = deadline - now;

            WSAPOLLFD pfd{};
            pfd.fd = udp_sock;
            pfd.events = POLLRDNORM;
            const int pr = WSAPoll(&pfd, 1, static_cast<INT>(std::min<std::int64_t>(remain, 100)));
            // 关键修复 2：WSAPoll 偶发 <0 不退出循环，受总 deadline 约束继续收。
            if (pr <= 0)
                continue;

            sockaddr_in from{};
            int from_len = sizeof(from);
            const int n = recvfrom(udp_sock, reinterpret_cast<char *>(buf.data()),
                                   static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr *>(&from), &from_len);
            if (n < 20)
                continue;
            const std::uint16_t msg_type =
                static_cast<std::uint16_t>((static_cast<std::uint16_t>(buf[0]) << 8) | buf[1]);
            const std::uint16_t msg_len =
                static_cast<std::uint16_t>((static_cast<std::uint16_t>(buf[2]) << 8) | buf[3]);
            if ((msg_type & 0x3F80u) != 0x0100u || std::memcmp(buf.data() + 4, kMagic, 4) != 0
                || static_cast<std::size_t>(20) + msg_len > static_cast<std::size_t>(n))
            {
                continue;
            }

            std::size_t off = 20;
            const std::size_t end = 20 + msg_len;
            StunEndpoint mapped{};
            bool has_mapped = false;
            while (off + 4 <= end)
            {
                const std::uint16_t atype = static_cast<std::uint16_t>(
                    (static_cast<std::uint16_t>(buf[off]) << 8) | buf[off + 1]);
                const std::uint16_t alen = static_cast<std::uint16_t>(
                    (static_cast<std::uint16_t>(buf[off + 2]) << 8) | buf[off + 3]);
                if (off + 4 + alen > end)
                    break;
                const std::uint8_t *v = buf.data() + off + 4;
                if ((atype == 0x0020u || atype == 0x0001u) && alen >= 8 && v[1] == 0x01)
                {
                    std::uint16_t p =
                        static_cast<std::uint16_t>((static_cast<std::uint16_t>(v[2]) << 8) | v[3]);
                    std::array<std::uint8_t, 4> ip{v[4], v[5], v[6], v[7]};
                    if (atype == 0x0020u)
                    {
                        p ^= 0x2112u;
                        for (std::size_t k = 0; k < 4; ++k)
                            ip[k] ^= kMagic[k];
                    }
                    if (ip[0] >= 1 && ip[0] <= 223 && ip[0] != 10 && ip[0] != 127
                        && !(ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31)
                        && !(ip[0] == 192 && ip[1] == 168) && p > 0)
                    {
                        mapped.ip = std::to_string(ip[0]) + "." + std::to_string(ip[1]) + "."
                                  + std::to_string(ip[2]) + "." + std::to_string(ip[3]);
                        mapped.port = p;
                        has_mapped = true;
                        if (atype == 0x0020u)
                            break;
                    }
                }
                off += 4 + ((alen + 3u) & ~3u);
            }
            if (has_mapped)
            {
                const bool dup = std::any_of(out.begin(), out.end(), [&](const StunEndpoint &e) {
                    return e.ip == mapped.ip && e.port == mapped.port;
                });
                if (!dup)
                {
                    out.push_back(std::move(mapped));
                    last_reply_ms = now_ms();
                }
            }
        }
        return out;
    }

    auto wait_udp_punch(SOCKET udp_sock, const crypto::SessionKeys &keys, int timeout_ms,
                        sockaddr_in &out_peer, const std::atomic<bool> &stop, bool *out_fast_mac)
        -> bool
    {
        if (udp_sock == INVALID_SOCKET)
            return false;

        // 打洞窗口内禁用 SIO_UDP_CONNRESET，避免旧候选 NAT 映射 ICMP 拒绝打断 WSAPoll/recvfrom
        {
            BOOL nb = FALSE;
            DWORD br = 0;
            (void)WSAIoctl(udp_sock, SIO_UDP_CONNRESET, &nb, sizeof(nb), nullptr, 0, &br, nullptr,
                           nullptr);
        }

        // 与 Linux udp_channel.cc / Android UdpVideoTransport.kt 逐字节对齐：
        //   阶段 1：收客户端 "TLP2P" POKE（可携带客户端外网映射），向 src 发 seq=0 PONG、
        //           向客户端各外网映射发 seq=1..k PONG；
        //   阶段 2：等客户端发回合法签名 RUDP 包，按 base 字段（1..k）精确锁定双向可达对端。
        static constexpr std::string_view kPokeMagic = "TLP2P";
        static constexpr std::string_view kHello = "hello";

        const net::RudpCodec codec(keys);
        const auto hello_span = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(kHello.data()), kHello.size());
        std::array<std::uint8_t, 64> reply0_buf{};
        const std::size_t reply0_len =
            codec.seal_into(net::kTypePong, 0, 0, 0, 0, 0, 0, hello_span, reply0_buf);
        std::array<std::uint8_t, 128> reply_scratch{};

        const auto poke_deadline = now_ms() + timeout_ms;
        std::vector<sockaddr_in> poke_return_eps;
        std::array<std::uint8_t, 2048> buf{};

        while (!stop.load(std::memory_order_acquire))
        {
            const auto now = now_ms();
            // 保留完整 punch 窗口等待确认包（不再被首个 POKE 后的 1200ms 硬截断）
            const auto active_deadline = poke_deadline;
            const auto remain = active_deadline - now;
            if (remain <= 0)
                return false;

            WSAPOLLFD pfd{};
            pfd.fd = udp_sock;
            pfd.events = POLLRDNORM;
            const int pr = WSAPoll(&pfd, 1, static_cast<INT>(std::min<std::int64_t>(remain, 50)));
            if (pr < 0)
                return false;
            if (pr == 0)
                continue;

            sockaddr_in src{};
            int src_len = sizeof(src);
            const int n = recvfrom(udp_sock, reinterpret_cast<char *>(buf.data()),
                                   static_cast<int>(buf.size()), 0,
                                   reinterpret_cast<sockaddr *>(&src), &src_len);
            if (n <= 0 || src.sin_family != AF_INET)
                continue;

            const auto data =
                std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n));
            if (data.size() >= kPokeMagic.size()
                && std::memcmp(data.data(), kPokeMagic.data(), kPokeMagic.size()) == 0)
            {
                std::vector<sockaddr_in> parsed;
                std::size_t off = kPokeMagic.size();
                while (off + 6 <= data.size() && parsed.size() < 8)
                {
                    const std::uint8_t b0 = data[off];
                    const std::uint8_t b1 = data[off + 1];
                    const std::uint16_t p = static_cast<std::uint16_t>(
                        (static_cast<std::uint16_t>(data[off + 4]) << 8) | data[off + 5]);
                    if (p > 0 && b0 != 0 && b0 != 127 && !(b0 == 169 && b1 == 254))
                    {
                        sockaddr_in ep{};
                        ep.sin_family = AF_INET;
                        ep.sin_port = htons(p);
                        std::memcpy(&ep.sin_addr.s_addr, data.data() + off, 4);
                        parsed.push_back(ep);
                    }
                    off += 6;
                }
                if (!parsed.empty())
                    poke_return_eps = std::move(parsed);

                bool any_sent = false;
                if (reply0_len > 0)
                {
                    if (sendto(udp_sock, reinterpret_cast<const char *>(reply0_buf.data()),
                               static_cast<int>(reply0_len), 0,
                               reinterpret_cast<const sockaddr *>(&src), sizeof(src))
                        == static_cast<int>(reply0_len))
                    {
                        any_sent = true;
                    }
                }
                for (std::size_t i = 0; i < poke_return_eps.size(); ++i)
                {
                    const auto &ep = poke_return_eps[i];
                    if (ep.sin_addr.s_addr == src.sin_addr.s_addr && ep.sin_port == src.sin_port)
                        continue;
                    const std::size_t rlen =
                        codec.seal_into(net::kTypePong, 0, static_cast<std::uint32_t>(i + 1), 0, 0,
                                        0, 0, hello_span, reply_scratch);
                    if (rlen > 0)
                    {
                        if (sendto(udp_sock, reinterpret_cast<const char *>(reply_scratch.data()),
                                   static_cast<int>(rlen), 0,
                                   reinterpret_cast<const sockaddr *>(&ep), sizeof(ep))
                            == static_cast<int>(rlen))
                        {
                            any_sent = true;
                        }
                    }
                }
                (void)any_sent;
                continue;
            }

            if (const auto pkt = codec.open(data); pkt.has_value())
            {
                // 公网 src 是客户端刚向本 udp_sock 发包的真实源映射，回程 NAT pinhole 已天然打开，
                // 优先锁定 src（修复对称 NAT 下被 STUN 外部映射覆盖而锁错端口的问题）；
                // 仅当 src 是内网私网地址（DNAT-无-SNAT 撞 AP 隔离场景）才用回包外网映射兜底。
                sockaddr_in chosen = src;
                if (!is_public_src_ipv4(src) && pkt->header.base >= 1
                    && pkt->header.base <= poke_return_eps.size())
                    chosen = poke_return_eps[pkt->header.base - 1];
                if (out_fast_mac != nullptr)
                    *out_fast_mac = (pkt->header.flags & net::kFlagFastMac) != 0U;
                if (pkt->header.type == net::kTypePing)
                {
                    const std::size_t plen = codec.seal_into(
                        net::kTypePong, 0, pkt->header.seq, 0, 0, 0, 0,
                        pkt->body.subspan(0, std::min<std::size_t>(pkt->body.size(), 64)),
                        reply_scratch);
                    if (plen > 0)
                    {
                        (void)sendto(udp_sock, reinterpret_cast<const char *>(reply_scratch.data()),
                                     static_cast<int>(plen), 0,
                                     reinterpret_cast<const sockaddr *>(&chosen), sizeof(chosen));
                    }
                }
                out_peer = chosen;
                return true;
            }
        }
        return false;
    }

    auto enumerate_local_ipv4s() -> std::vector<std::string>
    {
        // 收集全部可用网卡 IPv4（不丢弃跨子网网卡，交给客户端逐个自适应尝试），
        // 排序优先级：0 = 带默认网关的物理网卡（Wi-Fi/以太网），1 = 其他非 CGNAT 网卡（直连/USB/虚拟机网卡），
        // 2 = Tailscale/CGNAT 100.64/10 覆盖网地址（放到本机列表末尾，避免 VPN 地址抢在物理网卡前）。
        struct Cand
        {
            int prio;
            std::string ip;
        };
        std::vector<Cand> items;
        ULONG sz = 16384;
        std::vector<std::uint8_t> buf(sz);
        auto *addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
        const ULONG gaa_flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST
                              | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
        ULONG rc = GetAdaptersAddresses(AF_INET, gaa_flags, nullptr, addrs, &sz);
        if (rc == ERROR_BUFFER_OVERFLOW)
        {
            buf.resize(sz);
            addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
            rc = GetAdaptersAddresses(AF_INET, gaa_flags, nullptr, addrs, &sz);
        }
        if (rc != NO_ERROR)
            return {};

        for (auto *a = addrs; a != nullptr; a = a->Next)
        {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
                continue;
            const bool physical =
                (a->IfType == IF_TYPE_IEEE80211 || a->IfType == IF_TYPE_ETHERNET_CSMACD)
                && a->FirstGatewayAddress != nullptr;
            for (auto *u = a->FirstUnicastAddress; u != nullptr; u = u->Next)
            {
                if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET)
                    continue;
                const auto *sin = reinterpret_cast<const sockaddr_in *>(u->Address.lpSockaddr);
                const std::uint32_t ip = ntohl(sin->sin_addr.s_addr);
                const std::uint8_t b0 = static_cast<std::uint8_t>((ip >> 24) & 0xFFu);
                const std::uint8_t b1 = static_cast<std::uint8_t>((ip >> 16) & 0xFFu);
                if (b0 == 127 || (b0 == 169 && b1 == 254))
                    continue;
                char str[INET_ADDRSTRLEN]{};
                if (InetNtopA(AF_INET, const_cast<in_addr *>(&sin->sin_addr), str, sizeof(str))
                    == nullptr)
                    continue;
                const std::string ips(str);
                if (std::any_of(items.begin(), items.end(),
                                [&](const Cand &c) { return c.ip == ips; }))
                    continue;
                const bool cgnat = (b0 == 100 && b1 >= 64 && b1 <= 127);
                const int prio = cgnat ? 2 : (physical ? 0 : 1);
                items.push_back(Cand{prio, ips});
            }
        }
        std::stable_sort(items.begin(), items.end(),
                         [](const Cand &x, const Cand &y) { return x.prio < y.prio; });
        std::vector<std::string> out;
        out.reserve(items.size());
        for (auto &it : items)
            out.push_back(std::move(it.ip));
        return out;
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
