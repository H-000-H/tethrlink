#include "net/audio_server.hh"
#include "core/unique_fd.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/frame_auth.hh"
#include "core/rt_tune.hh"
#include "core/thread_group.hh"
#include "net/aux_channel.hh"
#include "net/opus_codec.hh"

namespace tethrlink::aux
{
    namespace
    {

        constexpr int kHandshakeTimeoutS = 10;

        [[nodiscard]] auto read_exact(int fd, std::uint8_t *out, std::size_t want) -> bool
        {
            std::size_t got = 0;
            while (got < want)
            {
                const auto n = ::recv(fd, out + got, want - got, 0);
                if (n <= 0)
                    return false;
                got += static_cast<std::size_t>(n);
            }
            return true;
        }

        [[nodiscard]] auto write_all(int fd, std::span<const std::uint8_t> data) -> bool
        {
            std::size_t sent = 0;
            while (sent < data.size())
            {
                // MSG_NOSIGNAL：对端已关时产生 EPIPE 而不是 SIGPIPE。
                // 没有这个标志的话，客户端一断开整个进程就被信号干掉 ——
                // 这是"手机退出后服务端也挂了"的经典成因。
                const auto n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
                if (n <= 0)
                    return false;
                sent += static_cast<std::size_t>(n);
            }
            return true;
        }

        /**
 * 音频专用发送器：**3 槽 ping-pong**（free / ready / sending）。
 *
 * 采集线程（同时也是加密线程）只做：
 *   acquire() 取一个 free 槽 → read_into() 明文直接进槽 → seal_in_place()
 *   原地封帧 → commit()。写线程只做 send()。两边只通过槽状态交接，
 *   发送阻塞不会再拖住采集（旧写法 write_all 在采集线程里，TCP 一满
 *   parec 管道就积压，抖动传回客户端变成"声音一顿一顿"）。
 *
 * 槽数 3：1 个正在发、1 个刚封好待发、1 个给采集线程写，正好各就各位。
 * 全都占满时**丢当前这块**（20ms 音频丢一块听不出来；延迟堆积才听得出来）。
 *
 * 槽布局与线上帧一致：`[len:4][iv:12][tag:16][ct:3840]`。
 */
        class AudioSender
        {
        public:
            static constexpr std::size_t kSlots = 3;
            explicit AudioSender(int fd) : fd_(fd)
            {
                for (auto &s_ : slots_)
                    s_.bytes.resize(4 + 12 + 16 + kChunkBytes);
            }
            ~AudioSender() { stop(); }

            void start()
            {
                if (thread_.joinable())
                    return;
                stop_.store(false);
                thread_ = std::thread([this] { loop(); });
            }

            void stop()
            {
                stop_.store(true, std::memory_order_release);
                ready_seq_.fetch_add(1, std::memory_order_release);
                ready_seq_.notify_all();
                if (thread_.joinable())
                    thread_.join();
            }

            /** 无锁 SPSC 取空闲槽（仅由采集编码线程调用）；全忙返回空 span。 */
            auto acquire() -> std::span<std::uint8_t>
            {
                Slot &s_ = slots_[next_write_];
                if (s_.state.load(std::memory_order_acquire) != SlotState::free)
                {
                    drops_.fetch_add(1, std::memory_order_relaxed);
                    return {};
                }
                s_.state.store(SlotState::writing, std::memory_order_relaxed);
                return std::span<std::uint8_t>(s_.bytes);
            }

            /** 已封好的槽交给写线程（严格单生产者 FIFO）。 */
            void commit(std::span<std::uint8_t> bytes, std::size_t len)
            {
                Slot &s_ = slots_[next_write_];
                if (s_.bytes.data() != bytes.data())
                    return;
                s_.len = len;
                s_.state.store(SlotState::ready, std::memory_order_release);
                next_write_ = (next_write_ + 1) % kSlots;
                ready_seq_.fetch_add(1, std::memory_order_release);
                ready_seq_.notify_one();
            }

            /** 取出来的槽没用上（编码失败 / DTX 跳过）：还回 free。 */
            void release(std::span<std::uint8_t> bytes)
            {
                Slot &s_ = slots_[next_write_];
                if (s_.bytes.data() == bytes.data())
                    s_.state.store(SlotState::free, std::memory_order_release);
            }

            [[nodiscard]] auto drops() const -> std::uint64_t
            {
                return drops_.load(std::memory_order_relaxed);
            }

        private:
            enum class SlotState : std::uint8_t
            {
                free,
                writing,
                ready
            };

            void loop()
            {
                core::tune_realtime_thread(-15, true);
                for (;;)
                {
                    Slot &s_ = slots_[next_read_];
                    while (s_.state.load(std::memory_order_acquire) != SlotState::ready)
                    {
                        if (stop_.load(std::memory_order_acquire))
                            return;
                        const std::uint64_t seen = ready_seq_.load(std::memory_order_acquire);
                        if (s_.state.load(std::memory_order_acquire) == SlotState::ready
                            || stop_.load(std::memory_order_acquire))
                        {
                            break;
                        }
                        ready_seq_.wait(seen, std::memory_order_relaxed);
                    }
                    // 不持锁发送：采集线程可无等待写入下一个槽
                    const bool ok = write_all(
                        fd_, std::span<const std::uint8_t>(s_.bytes.data(), s_.len));
                    s_.state.store(SlotState::free, std::memory_order_release);
                    next_read_ = (next_read_ + 1) % kSlots;
                    if (!ok)
                    {
                        stop_.store(true, std::memory_order_release);
                        return;
                    }
                }
            }

            struct alignas(64) Slot
            {
                std::vector<std::uint8_t> bytes;
                std::size_t len = 0;
                std::atomic<SlotState> state{SlotState::free};
            };
            int fd_;
            std::array<Slot, kSlots> slots_{};
            std::size_t next_write_ = 0;
            std::size_t next_read_ = 0;
            alignas(64) std::atomic<std::uint64_t> ready_seq_{0};
            std::thread thread_;
            std::atomic<bool> stop_{false};
            std::atomic<std::uint64_t> drops_{0};
        };

        class Session
        {
        public:
            Session(int fd, std::string peer_ip, CaptureFactory &factory, TargetResolver &resolver,
                    LogFn &log, std::atomic<int> &counter, const std::atomic<bool> &server_stop,
                    std::shared_ptr<std::atomic<std::uint64_t>> capture_epoch)
                : fd_(fd),
                  peer_ip_(std::move(peer_ip)),
                  factory_(factory),
                  resolver_(resolver),
                  log_(log),
                  counter_(counter),
                  server_stop_(server_stop),
                  capture_epoch_(std::move(capture_epoch))
            {
            }

            ~Session()
            {
                if (cap_)
                    cap_->stop();
                const auto fd = fd_.exchange(-1);
                if (fd >= 0)
                {
                    ::shutdown(fd, SHUT_RDWR);
                    ::close(fd);
                }
            }

            Session(const Session &) = delete;
            auto operator=(const Session &) -> Session & = delete;

            auto run() -> void
            {
                core::tune_realtime_thread(-15, true);
                if (!handshake())
                    return;
                ++counter_;
                log("音频客户端已连接: " + peer_ip_);

                // 若已切到虚拟声卡，就采它的 monitor；否则采默认 sink 的 monitor。
                const std::string target = resolver_ ? resolver_() : std::string();
                cap_ = factory_ ? factory_(target) : nullptr;
                if (!cap_ || !cap_->start())
                {
                    // 采集起不来就断开 —— 留着一条不收不发数据的连接，
                    // 客户端会一直显示"已连接但没声音"，比直接断开更难判断。
                    log("音频采集启动失败（parec / pw-record 不可用）");
                    --counter_;
                    return;
                }

                auto epoch = capture_epoch_ ? capture_epoch_->load() : 0;

                /**
                 * 零拷贝发送环：一整帧 = [len:4][iv:12][tag:16][pcm:3840]。
                 * PCM 直接由 read_into() 读进 frame 的载荷区（偏移 32），
                 * seal_in_place() 原地加密 + 回填长度/IV/tag，然后原样 send。
                 * 每 20ms 一块，旧链路是 4 次拷贝 + 2 次堆分配；现在只有
                 * 内核→用户那一次 read（不可避免），外加原地加密。
                 */
                using tethrlink::proto::kIvLen;
                using tethrlink::proto::kTagLen;
                constexpr std::size_t kFrameOverhead = 4 + kIvLen + kTagLen;
                AudioSender sender(fd_.load());
                sender.start();
                std::vector<std::uint8_t> discard_buf(kChunkBytes);
                // Opus 路径的 PCM 暂存（一帧 3840B）：opus_encode 的输入不能和
                // 输出同一块，所以采集先落这里，再编码进发送槽。
                std::vector<std::uint8_t> pcm_scratch_(kChunkBytes);
                int silent_run = 0;

                while (!server_stop_.load())
                {
                    // 声音路由切换过 → 当前采集进程绑的还是旧 sink，必须换。
                    // 不换的后果：切到「两边出声」时虚拟声卡被拆掉，parec 采的
                    // 是一块已经消失的 monitor —— 电脑响了，平板彻底静音。
                    if (capture_epoch_ && capture_epoch_->load() != epoch)
                    {
                        epoch = capture_epoch_->load();
                        silent_run = 0;
                        if (cap_)
                            cap_->stop();
                        const std::string new_target = resolver_ ? resolver_() : std::string();
                        cap_ = factory_ ? factory_(new_target) : nullptr;
                        if (!cap_ || !cap_->start())
                        {
                            log("音频采集重启失败（路由切换后）");
                            break;
                        }
                        log("音频采集已重启：目标 "
                            + (new_target.empty() ? std::string("（默认 sink）") :
                                                    new_target + ".monitor"));
                    }

                    if (!tx_)
                        break;
                    // 取一个发送槽；明文直接读进槽的载荷区（零中间拷贝）
                    auto slot = sender.acquire();
                    if (slot.empty())
                    {
                        // 槽全忙：这一块丢掉（仍要把 PCM 从管道读走，不然 parec 阻塞）
                        if (!cap_->read_into(
                                std::span<std::uint8_t>(discard_buf.data(), kChunkBytes)))
                        {
                            break;
                        }
                        continue;
                    }

                    // 载荷长度：Opus 时是压缩后的字节数（每帧不同），PCM 时固定 3840。
                    std::size_t payload_len = kChunkBytes;

                    if (use_opus_)
                    {
                        // 采集进复用 PCM 缓冲 → 编码进槽的载荷区（偏移 kFrameOverhead）。
                        // 之所以不能读进槽里再原地编码：opus_encode 的输入/输出
                        // 不能是同一块（编码器写成流式，会覆盖还没读的输入）。
                        if (!cap_->read_into(
                                std::span<std::uint8_t>(pcm_scratch_.data(), pcm_scratch_.size())))
                        {
                            const auto err = cap_->stderr_text();
                            if (!err.empty())
                                log("采集进程报错: " + err.substr(0, 200));
                            break;
                        }
                        bool all_silent = true;
                        for (std::size_t i = 0; i + 1 < pcm_scratch_.size(); i += 2)
                        {
                            std::int16_t s = 0;
                            std::memcpy(&s, pcm_scratch_.data() + i, sizeof(s));
                            if (s > 2 || s < -2)
                            {
                                all_silent = false;
                                break;
                            }
                        }
                        bool dtx_keepalive = false;
                        if (all_silent)
                        {
                            if (++silent_run > 10)
                            {
                                // >200ms 持续静音 → DTX：每 200ms 发 1 字节 0x00 保活，
                                // 其余 9/10 帧跳过，省去空白流量与 Opus 编码。
                                if ((silent_run - 10) % 10 != 1)
                                {
                                    sender.release(slot);
                                    continue;
                                }
                                slot[kFrameOverhead] = 0x00;
                                payload_len = 1;
                                dtx_keepalive = true;
                            }
                        }
                        else
                        {
                            silent_run = 0;
                        }
                        if (!dtx_keepalive)
                        {
                            auto *opus_dst = slot.data() + kFrameOverhead;
                            const int n = enc_.encode(
                                std::span<const std::uint8_t>(pcm_scratch_.data(),
                                                              pcm_scratch_.size()),
                                std::span<std::uint8_t>(opus_dst, slot.size() - kFrameOverhead));
                            if (n <= 0)
                            {
                                // 编码失败：把这块丢掉，继续下一块（链路别断）
                                sender.release(slot);
                                continue;
                            }
                            payload_len = static_cast<std::size_t>(n);
                        }
                    }
                    else
                    {
                        auto *pcm_dst = slot.data() + kFrameOverhead;
                        if (!cap_->read_into(std::span<std::uint8_t>(pcm_dst, kChunkBytes)))
                        {
                            const auto err = cap_->stderr_text();
                            if (!err.empty())
                                log("采集进程报错: " + err.substr(0, 200));
                            break;
                        }
                    }

                    // 原地封帧：写 len/iv、就地加密、回填 tag
                    if (!tx_->seal_in_place(slot, payload_len))
                        break;
                    sender.commit(slot, kFrameOverhead + payload_len);
                }
                sender.stop();
                --counter_;
                log("音频客户端断开");
            }

            /** 供上层在会话结束后取采集器的报错。 */
            [[nodiscard]] auto capture_error() const -> std::string
            {
                return cap_ ? cap_->stderr_text() : std::string();
            }

        private:
            auto log(std::string_view msg) const -> void
            {
                if (log_)
                    log_(msg);
            }
            [[nodiscard]] auto handshake() -> bool
            {
                struct timeval tv{};
                tv.tv_sec = kHandshakeTimeoutS;
                (void)::setsockopt(fd_.load(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

                // 读 5 + 16 = 21 字节（TLAU1 / TLAU2 都是 5 字节魔数）。
                // 截成 4 会让 nonce 偏移错一格，表现为"客户端一连上就被踢"。
                constexpr std::size_t kHello = hello_size(kAudioMagic);
                std::array<std::uint8_t, kHello> buf{};
                if (!read_exact(fd_.load(), buf.data(), buf.size()))
                    return false;
                // 两个魔数长度相同，读的是同一段 21 字节，再按前 5 字节分辨：
                //   TLAU1 = 裸 PCM（老客户端 / 老服务端兼容）
                //   TLAU2 = Opus（客户端有 libopus 解码器时声明）
                const bool hello_opus =
                    std::memcmp(buf.data(), kAudioMagicOpus.data(), kAudioMagicOpus.size()) == 0;
                const auto hello =
                    parse_hello(std::span<const std::uint8_t>(buf.data(), buf.size()),
                                hello_opus ? kAudioMagicOpus : kAudioMagic);
                if (!hello)
                    return false;
                use_opus_ = hello_opus;
#ifdef TETHRLINK_HAVE_OPUS
                if (use_opus_ && !enc_.ok())
                    use_opus_ = false;  // 服务端没编进 libopus → 退回 PCM
#else
                use_opus_ = false;
#endif

                const auto server_nonce = make_server_nonce();
                if (!write_all(fd_.load(), std::span<const std::uint8_t>(server_nonce.data(),
                                                                         server_nonce.size())))
                {
                    return false;
                }
                const auto psk = crypto::load_psk();
                if (!psk)
                    return false;
                const auto keys =
                    crypto::derive_session_keys(hello->client_nonce, server_nonce, *psk);
                if (!keys)
                    return false;
                tx_.emplace(*keys);

                struct timeval none{};
                (void)::setsockopt(fd_.load(), SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
                return true;
            }

            std::atomic<int> fd_;
            std::string peer_ip_;
            CaptureFactory &factory_;
            TargetResolver &resolver_;
            LogFn &log_;
            std::atomic<int> &counter_;
            const std::atomic<bool> &server_stop_;

            std::optional<crypto::FrameCryptor> tx_;
            std::unique_ptr<AudioCapture> cap_;
            /** 本连接是否用 Opus（客户端发 TLAU2 且服务端编进了 libopus）。 */
            bool use_opus_ = false;
            /** Opus 编码器；use_opus_ 为 true 时有效（RESTRICTED_LOWDELAY）。 */
            OpusEncoder enc_{};
            // 采集目标版本号（与 Impl 共享）。路由一变就 bump，
            // 本会话下一轮读到版本不同就重启采集进程。
            std::shared_ptr<std::atomic<std::uint64_t>> capture_epoch_;
        };

    }  // namespace

    class AudioServer::Impl
    {
    public:
        Impl(std::uint16_t port, CaptureFactory factory, TargetResolver resolver, LogFn log)
            : port_(port),
              factory_(std::move(factory)),
              resolver_(std::move(resolver)),
              log_(std::move(log))
        {
        }

        ~Impl() { stop(); }

        auto start() -> Result<bool>
        {
            UniqueFd fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
            if (!fd.valid())
                return pse::err(malformed("socket() 失败"));
            const int one = 1;
            (void)::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port_);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            if (::bind(fd.get(), reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr))
                < 0)
            {
                const int err = errno;
                return pse::err(io_error("音频端口 " + std::to_string(port_)
                                         + " 绑定失败: " + std::strerror(err)));
            }
            if (::listen(fd.get(), 2) < 0)
            {
                const int err = errno;
                return pse::err(io_error(std::strerror(err)));
            }
            listen_fd_.store(fd.release());
            accept_thread_ = std::thread{[this] { accept_loop(); }};
            return pse::ok(true);
        }

        auto stop() noexcept -> void
        {
            stop_.store(true);
            const auto fd = listen_fd_.exchange(-1);
            if (fd >= 0)
            {
                ::shutdown(fd, SHUT_RDWR);
                ::close(fd);
            }
            if (accept_thread_.joinable() && accept_thread_.get_id() != std::this_thread::get_id())
                accept_thread_.join();
            // 会话线程每轮都检查 stop_（发送循环是"读一块、发一帧"），
            // 置位后会在一个块周期内返回。这里等它们收尾再让 Impl 析构。
            sessions_.join_all();
        }

        [[nodiscard]] auto client_count() const noexcept -> int { return clients_.load(); }

        auto invalidate_capture() noexcept -> void { capture_epoch_->fetch_add(1); }

    private:
        auto accept_loop() -> void
        {
            while (!stop_.load())
            {
                struct sockaddr_in peer{};
                socklen_t len = sizeof(peer);
                // accept4 + SOCK_CLOEXEC：否则 parec/tlstream 等子进程会继承音频
                // 连接 fd，服务端关 fd 后连接仍被孩子握着不放。
                const int conn =
                    ::accept4(listen_fd_.load(), reinterpret_cast<struct sockaddr *>(&peer), &len,
                              SOCK_CLOEXEC);
                if (conn < 0)
                    break;
                // 音频包是小块高频写入，开 Nagle 会把延迟堆到 ACK 级；DSCP EF + SO_PRIORITY + TCP_QUICKACK。
                core::tune_low_latency_tcp(conn, 6, 0xB8);
                char ipbuf[INET_ADDRSTRLEN] = {};
                (void)::inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf));
                // 不 detach：会话线程捕获 this，必须保证 join 后才销毁对象。
                const std::string peer_ip{ipbuf};
                sessions_.reap();
                sessions_.spawn([this, conn, peer_ip] {
                    Session s{conn, peer_ip,  factory_, resolver_,
                              log_, clients_, stop_,    capture_epoch_};
                    s.run();
                });
            }
        }

        std::uint16_t port_;
        CaptureFactory factory_;
        TargetResolver resolver_;
        LogFn log_;
        std::atomic<int> listen_fd_{-1};
        std::atomic<bool> stop_{false};
        std::atomic<int> clients_{0};
        std::thread accept_thread_;
        core::ThreadGroup sessions_;

        // 采集目标版本号：路由一变就 +1，各会话自己比对并重启采集。
        // 用 shared_ptr 是因为会话线程的生命周期可能长于 Impl::stop()，
        // 直接引用成员会在退出时变成悬垂引用。
        std::shared_ptr<std::atomic<std::uint64_t>> capture_epoch_ =
            std::make_shared<std::atomic<std::uint64_t>>(0);
    };

    AudioServer::AudioServer(std::uint16_t port, CaptureFactory factory, TargetResolver resolver,
                             LogFn log)
        : impl_(
              std::make_unique<Impl>(port, std::move(factory), std::move(resolver), std::move(log)))
    {
    }

    AudioServer::~AudioServer() = default;

    auto AudioServer::start() -> Result<bool>
    {
        return impl_->start();
    }

    auto AudioServer::stop() noexcept -> void
    {
        impl_->stop();
    }

    auto AudioServer::client_count() const noexcept -> int
    {
        return impl_->client_count();
    }

    auto AudioServer::invalidate_capture() noexcept -> void
    {
        // 只 bump 版本号：会话读到变化后自己停掉旧采集、按新目标重启。
        // 不去打断阻塞中的 read()，也不断 TCP —— 断开重连会让平板
        // 静音几百毫秒，用户能听出来。
        impl_->invalidate_capture();
    }

}  // namespace tethrlink::aux
