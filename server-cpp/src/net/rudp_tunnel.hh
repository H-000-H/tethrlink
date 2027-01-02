#pragma once

#include <netinet/in.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/expected.hh"
#include "net/rudp.hh"
#include "net/udp_channel.hh"

namespace tethrlink::net
{

    /**
 * RUDP 隧道（服务端侧）：进程内直推视频帧到 UDP，无需 socketpair / 泵线程中转。
 *
 * ## 结构（单进程直通）
 *
 *     GstStreamPipeline::Sender ──> push_framed() ──> sendmmsg(UDP) ──> 客户端
 *                                        │
 *                              (UDP 失效/回退时)
 *                                        └──> write_tcp_all(tcp_fd_)
 *
 * ## 线程模型
 *
 *   · 写路径：由调用方（视频发送线程）独占调用 push_framed()，无锁写发送环并 sendmmsg
 *   · 收线程：poll(udp_fd_, wake_fd_) 收 UDP（Ping / Nack / Bye / Keyframe / LinkStats）
 *   · 心跳线程：条件变量定周期检测对端超时，触发回退后转为监视 TCP 对端半关闭
 */
    class RudpTunnel
    {
    public:
        /**
     * 用已经打完洞的 UDP socket 建隧道。
     * `udp_fd` 所有权**移交给隧道**（失败时由调用方关闭）。
     * `peer` 是打完洞确定下来的对端地址（之后只认它）。
     * `tcp_fd` 是控制/输入那条 TCP 连接（隧道自己 dup 一份）：UDP 通道
     * 失效时回退到它上面直写视频帧，同一会话继续，不重连、不重建管线。
     */
        [[nodiscard]] static auto
        create(int udp_fd, const Endpoint &peer, const crypto::SessionKeys &keys, int tcp_fd = -1,
               bool enable_fec = false, std::function<void()> on_keyframe = {},
               std::function<void(int, int, int)> on_link_stats = {}, bool fast_mac = false)
            -> Result<std::unique_ptr<RudpTunnel>>;

        /** 动态刷新内核 UDP SO_MAX_PACING_RATE（防关键帧突发打爆弱网缓冲区）。 */
        void update_pacing_kbps(int kbps) noexcept;

        /** 从控制通道（TCP 0x0C LinkStats）同步客户端实测 RTT P95，供高延迟全帧 FEC 与心跳阈值使用。 */
        void update_rtt_p95(int rtt_p95_ms) noexcept
        {
            if (rtt_p95_ms > 0)
                last_rtt_p95_ms_.store(rtt_p95_ms, std::memory_order_relaxed);
        }

        /**
     * 注册/注销带内 UDP 实时输入回调（`kTypeInput = 9`）。
     * 参数 `state_extra` 为 RUDP 头 `extra` 字段（bit15=1 时携带客户端权威触点/鼠标键位图，
     * 服务端据此做状态对账，自动释放因丢包残留的触点或按键）。
     * 传空函数可安全注销并在返回前等待在途回调退出，防止析构竞态。
     */
        void set_on_input(std::function<void(std::span<const std::uint8_t>, std::uint16_t)> cb);

        /** 可选日志回调（向服务端界面报告 UDP 回退 TCP 与 P2P 自动恢复事件）。 */
        void set_on_log(std::function<void(const std::string &)> cb);

        /** 客户端支持 subtype=6 时允许回退 TCP 后按冷却自动探测恢复 UDP P2P。 */
        void set_allow_udp_recover(bool on) noexcept
        {
            allow_udp_recover_.store(on, std::memory_order_release);
        }

        /** 设置恢复探测的候选 P2P 端点（来自握手 STUN 坐标）。 */
        void set_probe_candidates(std::vector<Endpoint> eps);

        /** 同步客户端上报的 RTT 与丢帧，用于防黑屏自动回退 TCP 与高延迟 FEC 阈值。 */
        void report_client_stats(int rtt_p95_ms, int drop_delta) noexcept;

        ~RudpTunnel();

        RudpTunnel(const RudpTunnel &) = delete;
        auto operator=(const RudpTunnel &) -> RudpTunnel & = delete;
        RudpTunnel(RudpTunnel &&) = delete;
        auto operator=(RudpTunnel &&) -> RudpTunnel & = delete;

        /**
     * 进程内直推一帧已加密视频帧：`framed` 布局为 `[len:4][iv:12][tag:16][ct]`。
     * 仅由视频发送线程单线程调用（维持发送环无锁单写者不变式）。
     * UDP 正常时跳过 4 字节长度头直接切片 sendmmsg；UDP 失效且存在 tcp_fd_ 时
     * 自动触发 subtype=3 回退并将整段 framed 写入 TCP；不可恢复失败时返回 false。
     */
        [[nodiscard]] auto push_framed(std::span<const std::uint8_t> framed) -> bool;

        /**
     * 发送 6 字节带内控制帧（`0xFFFFFFFF | subtype | value`，例如隐私模式 subtype=2）。
     * 无论当前处于 UDP 模式还是 TCP 回退模式，均在 tcp_write_mu_ 保护下写入控制 TCP。
     */
        [[nodiscard]] auto push_control(std::uint8_t subtype, std::uint8_t value) -> bool;

        /** 起收/心跳线程。重复调用无副作用。 */
        void start();

        /** 停止隧道。notify=true 时先给对端发一条 BYE。 */
        void stop(bool notify = true);

        /** 是否已停止（对端 BYE / 外部 stop）。 */
        [[nodiscard]] auto stopped() const noexcept -> bool
        {
            return stop_.load(std::memory_order_relaxed);
        }

        /**
     * UDP 通道是否已失效并回退到 TCP（同一会话继续，不结束）。
     * 心跳超时 / UDP 发送失败时置位；回退瞬间先向客户端发一条带内控制帧
     * （subtype=3），此后视频帧直接写 `tcp_fd`。
     */
        [[nodiscard]] auto fallback_active() const noexcept -> bool
        {
            return fallback_.load(std::memory_order_relaxed);
        }

        /** 统计：发出去的帧数 / 字节数 / 补发次数 / NACK 次数。 */
        struct Stats
        {
            std::uint64_t frames = 0;
            std::uint64_t bytes = 0;
            std::uint64_t nacks = 0;
            std::uint64_t resends = 0;
            std::uint64_t pings = 0;
        };
        [[nodiscard]] auto stats() const -> Stats;

    private:
        RudpTunnel(int udp_fd, const Endpoint &peer, const crypto::SessionKeys &keys, int tcp_fd,
                   bool enable_fec, std::function<void()> on_keyframe,
                   std::function<void(int, int, int)> on_link_stats, bool fast_mac) noexcept;

        /** 把一帧已加密的 H.264 载荷切片发出去。返回失败（发不出去）时置 done。 */
        [[nodiscard]] auto send_frame(std::span<const std::uint8_t> payload) -> Result<void>;
        [[nodiscard]] auto send_raw(std::span<const std::uint8_t> packet) -> Status;

        void recv_loop();
        void heartbeat_loop();
        void nack_loop();
        void wake_waiters() noexcept;
        [[nodiscard]] auto handle_nack(const RudpPacket &pkt) -> Result<void>;
        [[nodiscard]] auto process_nack(std::uint32_t base, const NackRequest &req) -> Result<void>;

        struct NackJob
        {
            std::uint32_t base = 0;
            NackRequest req;
        };
        std::mutex nack_mu_;
        std::condition_variable nack_cv_;
        std::deque<NackJob> nack_jobs_;
        std::thread nack_thread_;

        /** UDP 失效/严重丢帧 → 切到 TCP 直写（先发 subtype=3，按冷却保护自动探测回切）。 */
        void trigger_fallback(const char *reason = nullptr) noexcept;
        /** TCP 状态下 P2P 探测连续健康 → 无损切回 UDP（先发 subtype=6 并请求 IDR）。 */
        void trigger_recover_udp(const sockaddr_in &new_peer, std::int64_t rtt_ms) noexcept;
        void send_recovery_probes() noexcept;
        void log_line(const std::string &msg);
        [[nodiscard]] auto current_peer_sa() const noexcept -> sockaddr_in;
        void set_peer_sa(const sockaddr_in &sa) noexcept;
        /** 把 [data, data+len) 完整写进 tcp_fd_（容忍部分写与 EAGAIN）。 */
        [[nodiscard]] auto write_tcp_all(const std::uint8_t *data, std::size_t len) -> bool;

        int udp_fd_ = -1;
        Endpoint peer_{};
        /** 无锁打包对端 IPv4:port（(uint64_t(s_addr) << 16) | sin_port），支持 P2P 恢复迁移。 */
        std::atomic<std::uint64_t> peer_packed_{0};
        crypto::SessionKeys keys_{};
        RudpCodec codec_;

        /** TCP 回退通道（conn_fd 的 dup，隧道自己关）。 */
        int tcp_fd_ = -1;
        std::atomic<bool> fallback_{false};
        std::mutex tcp_write_mu_;  // 串行化回退后对 tcp_fd_ 的写（控制帧 + 视频帧）
        std::mutex log_mu_;
        std::function<void(const std::string &)> on_log_;
        std::mutex candidates_mu_;
        std::vector<Endpoint> probe_candidates_;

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

        /** eventfd 唤醒描述符：stop() 时立刻打断 recv_loop / write_tcp_all / 回退监控。 */
        int wake_fd_ = -1;

        std::mutex stop_mu_;  // 串行化 stop()（join 只能一次）
        std::mutex hb_mu_;
        std::condition_variable hb_cv_;

        // 以下计数仅由 push_framed() 单写者独占修改，无需原子/互斥锁
        std::uint32_t next_seq_ = 1;
        std::uint32_t next_frame_ = 1;
        bool fec_enabled_ = false;
        std::uint64_t last_fec_nacks_ = 0;
        int fec_hot_frames_ = 0;
        std::function<void()> on_keyframe_;
        std::function<void(int, int, int)> on_link_stats_;
        std::mutex input_cb_mu_;
        std::function<void(std::span<const std::uint8_t>, std::uint16_t)> on_input_;
        std::uint32_t udp_input_max_seq_ = 0;

        static constexpr std::size_t kSendBatch = 16;
        static constexpr std::size_t kFecGroupChunks = 8;

        // 无锁 Seqlock 发送环：pump 独占写（odd=写入中 / even=已提交），
        // recv_loop 补发 NACK 时无阻塞校验版本号并拷贝进本地快照发送。
        struct alignas(64) RingSlot
        {
            std::atomic<std::uint64_t> stamp{0};
            std::uint32_t frame = 0;
            std::uint16_t index = 0;
            std::uint16_t packet_len = 0;
            std::array<std::uint8_t, kRudpMaxDatagram> packet{};
        };
        std::unique_ptr<RingSlot[]> ring_;
        // recv_thread 独占的 NACK 快照缓冲，避免补发期间槽被覆写
        std::array<std::array<std::uint8_t, kRudpMaxDatagram>, kSendBatch> nack_scratch_{};

        std::atomic<bool> stop_{false};
        std::atomic<bool> peer_alive_{true};
        std::atomic<std::int64_t> last_recv_ms_{0};
        std::atomic<int> heartbeat_fail_{0};
        std::atomic<int> last_rtt_p95_ms_{0};

        std::atomic<std::uint64_t> frames_sent_{0};
        std::atomic<std::uint64_t> bytes_sent_{0};
        std::atomic<std::uint64_t> nacks_{0};
        std::atomic<std::uint64_t> resends_{0};
        std::atomic<std::uint64_t> pings_{0};

        std::thread recv_thread_;
        std::thread hb_thread_;
        std::atomic<bool> started_{false};
    };

}  // namespace tethrlink::net
