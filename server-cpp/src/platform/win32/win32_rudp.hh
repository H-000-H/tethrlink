#pragma once

#ifdef _WIN32

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
// clang-format on

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/frame_auth.hh"
#include "net/rudp.hh"

namespace tethrlink::win32
{

    /**
 * Windows Winsock2 进程内直推 RUDP 隧道（与 Linux `RudpTunnel` 线上协议逐字节一致）：
 *   · 写路径：视频发送线程独占调 `push_framed()`，无锁 Seqlock 写发送环 + `sendto`；
 *   · 补发 / 控制：接收线程用 `WSAEventSelect` + `WSAWaitForMultipleEvents` 零轮询阻塞收包，
 *     处理 PING/NACK/BYE/KEYFRAME/LINKSTATS 并无锁补发；
 *   · 失效回退：UDP 失联或发送报错时自动在 `tcp_write_mu_` 下发 `subtype=3` 控制帧并切回 TCP；
 *   · 带内控制：`push_control()` 始终在 `tcp_write_mu_` 下向控制 TCP 写入 6 字节控制帧。
 */
    class Win32RudpTunnel
    {
    public:
        struct Stats
        {
            std::uint64_t frames = 0;
            std::uint64_t bytes = 0;
            std::uint64_t nacks = 0;
            std::uint64_t resends = 0;
            std::uint64_t pings = 0;
        };

        /** `udp_sock` 由本隧道接管关闭；`tcp_sock` 为非拥有引用（会话保证先停隧道再关 TCP）。 */
        Win32RudpTunnel(SOCKET udp_sock, const sockaddr_in &peer, const crypto::SessionKeys &keys,
                        SOCKET tcp_sock, bool enable_fec, std::function<void()> on_keyframe,
                        std::function<void(int, int, int)> on_link_stats, bool fast_mac = false);
        ~Win32RudpTunnel();

        Win32RudpTunnel(const Win32RudpTunnel &) = delete;
        auto operator=(const Win32RudpTunnel &) -> Win32RudpTunnel & = delete;

        void start();
        void stop(bool notify = true);

        /** 注册/注销带内 UDP 实时输入回调（`kTypeInput = 9`，含 `extra` 权威状态位图）。 */
        void set_on_input(std::function<void(std::span<const std::uint8_t>, std::uint16_t)> cb);
        /** 可选日志回调：用于报告对端映射迁移、TCP 回退与 P2P 自动恢复（由服务端转发到 GUI 日志）。 */
        void set_on_log(std::function<void(const std::string &)> cb);
        /** 客户端支持 subtype=6 时允许回退 TCP 后按冷却自动探测恢复 UDP P2P。 */
        void set_allow_udp_recover(bool on) noexcept
        {
            allow_udp_recover_.store(on, std::memory_order_release);
        }
        /** 同步客户端上报的 RTT 与丢帧，用于防黑屏自动回退 TCP。 */
        void report_client_stats(int rtt_p95_ms, int drop_delta) noexcept;

        [[nodiscard]] auto push_framed(std::span<const std::uint8_t> framed) -> bool;
        [[nodiscard]] auto push_control(std::uint8_t subtype, std::uint8_t value) -> bool;

        [[nodiscard]] auto stopped() const noexcept -> bool
        {
            return stop_.load(std::memory_order_acquire);
        }
        /** 服务端检测到持续高丢包/高延迟时主动触发无损 TCP 回退（幂等）。 */
        void request_tcp_fallback() noexcept { trigger_fallback(); }
        [[nodiscard]] auto fallback_active() const noexcept -> bool
        {
            return fallback_.load(std::memory_order_acquire);
        }
        [[nodiscard]] auto stats() const noexcept -> Stats;

    private:
        [[nodiscard]] auto send_frame(std::span<const std::uint8_t> payload) -> bool;
        [[nodiscard]] auto send_raw(std::span<const std::uint8_t> packet) -> bool;
        [[nodiscard]] auto send_raw_to(std::span<const std::uint8_t> packet, const sockaddr_in &dst)
            -> bool;
        [[nodiscard]] auto current_peer() const noexcept -> sockaddr_in;
        void migrate_peer(const sockaddr_in &src);
        void log_line(const std::string &msg);
        void handle_nack(const net::RudpPacket &pkt);
        void process_nack(std::uint32_t base, const net::NackRequest &req);
        void nack_loop();
        void recv_loop();
        void heartbeat_loop();
        void trigger_fallback(const char *reason = nullptr) noexcept;
        void trigger_recover_udp(const sockaddr_in &new_peer, std::int64_t rtt_ms) noexcept;
        void send_recovery_probes() noexcept;
        [[nodiscard]] auto write_tcp_all(const std::uint8_t *data, std::size_t len) -> bool;
        void wake_all() noexcept;

        static constexpr std::size_t kFecGroupChunks = 8;

        struct NackJob
        {
            std::uint32_t base = 0;
            net::NackRequest req;
        };

        struct alignas(64) RingSlot
        {
            std::atomic<std::uint64_t> stamp{0};
            std::uint32_t frame = 0;
            std::uint16_t index = 0;
            std::uint16_t packet_len = 0;
            std::array<std::uint8_t, net::kRudpMaxDatagram> packet{};
        };

        SOCKET udp_sock_ = INVALID_SOCKET;
        std::mutex log_mu_;
        std::function<void(const std::string &)> on_log_;
        /** 无锁打包对端 IPv4:port（(uint64_t(s_addr) << 16) | sin_port），消除每包加锁。 */
        std::atomic<std::uint64_t> peer_packed_{0};
        SOCKET tcp_sock_ = INVALID_SOCKET;
        net::RudpCodec codec_;
        bool fec_enabled_ = false;
        std::function<void()> on_keyframe_;
        std::function<void(int, int, int)> on_link_stats_;
        std::mutex input_cb_mu_;
        std::function<void(std::span<const std::uint8_t>, std::uint16_t)> on_input_;
        std::uint32_t udp_input_max_seq_ = 0;

        WSAEVENT udp_event_ = WSA_INVALID_EVENT;
        WSAEVENT wake_event_ = WSA_INVALID_EVENT;

        std::mutex stop_mu_;
        std::mutex tcp_write_mu_;
        std::mutex hb_mu_;
        std::condition_variable hb_cv_;

        std::uint32_t next_seq_ = 1;
        std::uint32_t next_frame_ = 1;
        std::uint64_t last_fec_nacks_ = 0;
        int fec_hot_frames_ = 0;

        std::unique_ptr<RingSlot[]> ring_;
        std::array<std::uint8_t, net::kRudpMaxDatagram> nack_scratch_{};

        std::atomic<bool> started_{false};
        std::atomic<bool> stop_{false};
        std::atomic<bool> fallback_{false};
        std::atomic<std::int64_t> last_recv_ms_{0};
        std::atomic<int> hb_fail_{0};

        // P2P ⇄ TCP 双向切换与冷却防抖状态
        static constexpr std::int64_t kRecoverMinCooldownMs = 30'000;
        static constexpr std::int64_t kRecoverMaxCooldownMs = 180'000;
        static constexpr std::int64_t kUdpStableResetMs = 60'000;
        static constexpr int kProbeConfirmNeeded = 3;
        static constexpr int kProbeWindowMax = 6;
        static constexpr std::int64_t kProbeMaxRttMs = 220;

        std::atomic<bool> allow_udp_recover_{false};
        std::atomic<std::int64_t> udp_entered_at_ms_{0};
        std::atomic<std::int64_t> fallback_at_ms_{0};
        std::atomic<std::int64_t> recover_cooldown_ms_{kRecoverMinCooldownMs};
        std::atomic<std::uint32_t> probe_seq_{0x50000000U};
        std::atomic<std::int64_t> probe_sent_ms_{0};
        std::atomic<int> probe_ok_streak_{0};
        std::atomic<int> probe_sent_count_{0};
        std::atomic<int> consec_drop_secs_{0};
        std::atomic<std::int64_t> last_stats_at_ms_{0};

        std::atomic<std::uint64_t> frames_sent_{0};
        std::atomic<std::uint64_t> bytes_sent_{0};
        std::atomic<std::uint64_t> nacks_{0};
        std::atomic<std::uint64_t> resends_{0};
        std::atomic<std::uint64_t> pings_{0};

        std::mutex nack_mu_;
        std::condition_variable nack_cv_;
        std::deque<NackJob> nack_jobs_;
        std::thread nack_thread_;

        std::atomic<int> last_rtt_p95_ms_{0};
        std::thread recv_thread_;
        std::thread hb_thread_;
    };

    /** STUN 探测到的公网映射端点。 */
    struct StunEndpoint
    {
        std::string ip;
        std::uint16_t port = 0;
    };

    /**
 * 在已绑定的 `udp_sock` 上并行向多个运营商 STUN 探测外网映射（WSAPoll 事件驱动），
 * 返回去重后的全部公网出口（如电信/移动/联通），用于多出口校园网跨出口 P2P 直连。
 */
    [[nodiscard]] auto probe_stun_mappings(SOCKET udp_sock, int total_timeout_ms = 750,
                                           std::string *first_target = nullptr)
        -> std::vector<StunEndpoint>;

    /** 工具函数：阻塞等待客户端 UDP 打洞包（"TLP2P" + 可选客户端外网坐标），回签名 T_PONG 并等待反向 RUDP 确认。 */
    [[nodiscard]] auto wait_udp_punch(SOCKET udp_sock, const crypto::SessionKeys &keys,
                                      int timeout_ms, sockaddr_in &out_peer,
                                      const std::atomic<bool> &stop, bool *out_fast_mac = nullptr)
        -> bool;

    /** 枚举本机可用的 IPv4 地址（含局域网与 Tailscale 100.x，排除 loopback/link-local）。 */
    [[nodiscard]] auto enumerate_local_ipv4s() -> std::vector<std::string>;

}  // namespace tethrlink::win32

#endif  // _WIN32
