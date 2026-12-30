#include "net/clipboard_server.hh"
#include "core/unique_fd.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/frame_auth.hh"
#include "core/thread_group.hh"
#include "net/aux_channel.hh"

namespace tethrlink::aux
{
    namespace
    {

        /** 握手时 socket 的超时。对端半死不活时不能让服务端线程挂在 recv 上。 */
        constexpr int kHandshakeTimeoutS = 10;

        /**
 * recv 缓冲。64KB 够一次读走一帧的绝大部分载荷（帧上限 16MB 是累计值，
 * 单次 recv 不需要那么大）。
 */
        constexpr std::size_t kRecvChunk = 65536;

        /**
 * 在 socket 上循环读满 `want` 字节。
 * TCP 不保证一次 recv 拿到全部：只收到 1~3 字节时直接比较魔数会误判成
 * "不是本公司协议"并关闭，表现为"手机连上了但服务端毫无反应"。
 */
        [[nodiscard]] auto read_exact(int fd, std::uint8_t *out, std::size_t want) -> bool
        {
            std::size_t got = 0;
            while (got < want)
            {
                const auto n = ::recv(fd, out + got, want - got, 0);
                if (n <= 0)
                    return false;  // 对端关闭或出错
                got += static_cast<std::size_t>(n);
            }
            return true;
        }

        [[nodiscard]] auto write_all(int fd, std::span<const std::uint8_t> data) -> bool
        {
            std::size_t sent = 0;
            while (sent < data.size())
            {
                const auto n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
                if (n <= 0)
                    return false;
                sent += static_cast<std::size_t>(n);
            }
            return true;
        }

    }  // namespace

    auto inspect_local_clipboard(std::optional<std::string_view> current,
                                 std::optional<std::string_view> last) -> ClipCheck
    {
        ClipCheck out;
        /** 没读到内容（空剪贴板 / 非文本）→ 什么都不做。 */
        if (!current)
            return out;
        /** 与上次相同 → 不推。这就是回环抑制。 */
        if (last && *current == *last)
            return out;
        /**
     * 超限也**仍然要更新 last**，否则同一段内容每次变化都会重打一条告警。
     * 见 ClipDecision::TooLarge 的注释。
     */
        if (current->size() > kMaxClipboardBytes)
        {
            out.decision = ClipDecision::TooLarge;
            return out;
        }
        out.decision = ClipDecision::Send;
        out.payload = std::string(*current);
        return out;
    }

    auto inspect_remote_clipboard(std::span<const std::uint8_t> plain) -> std::optional<std::string>
    {
        /**
     * 顺序：先判长度，再解码 —— 判的是**原始字节数**，不是解码后的
     * 字符数。UTF-8 里一个字符最多 4 字节，反过来的话超长文本会先被
     * 解码（多花内存）才被丢，且三字节的汉字的判据会差三倍。
     * 反过来先解码再判长度会出错：一份 1MB 的非法 UTF-8 解码后会膨胀成
     * 3MB 的 U+FFFD 序列，于是本不超限的内容被判成超限而丢弃。
     */
        if (plain.size() > kMaxClipboardBytes)
            return std::nullopt;
        return utf8_replace(plain.data(), plain.size());
    }

    // ── 会话 ────────────────────────────────────────────────────────────────────

    namespace
    {

        class Session
        {
        public:
            Session(int fd, std::string peer_ip, const ClipboardIo &io,
                    std::atomic<int> &client_counter, const std::atomic<bool> &stop)
                : fd_(fd),
                  peer_ip_(std::move(peer_ip)),
                  io_(io),
                  client_counter_(client_counter),
                  server_stop_(stop)
            {
            }

            ~Session()
            {
                // 先让读线程退出，再关 fd —— 关 fd 会让阻塞在 recv 的线程
                // 收到 EBADF，那是"意外"路径，不如主动置位 + shutdown。
                closed_.store(true);
                const auto fd = fd_.exchange(-1);
                if (fd >= 0)
                {
                    ::shutdown(fd, SHUT_RDWR);
                    if (reader_.joinable())
                        reader_.join();
                    ::close(fd);
                }
                else if (reader_.joinable())
                {
                    reader_.join();
                }
            }

            Session(const Session &) = delete;
            auto operator=(const Session &) -> Session & = delete;

            /** 跑完整个会话（阻塞）。 */
            auto run() -> void
            {
                if (!handshake())
                    return;
                ++client_counter_;
                // 连接/断开两行日志不是噪音：剪贴板失效是静默的，有它们才分得清
                log("剪贴板客户端已连接: " + peer_ip_);

                // 会话开始把当前内容当作"已同步"，否则一连上就把旧内容推过去。
                {
                    std::lock_guard lock(clip_mu_);
                    last_clip_ = io_.read ? io_.read().value_or(std::nullopt) : std::nullopt;
                }

                reader_ = std::thread{[this] { read_loop(); }};
                watch_local();  // 主线程等本地剪贴板变化，直到关闭

                closed_.store(true);
                const auto fd = fd_.load();
                if (fd >= 0)
                    ::shutdown(fd, SHUT_RDWR);
                if (reader_.joinable())
                    reader_.join();
                --client_counter_;
                // 「客户端根本没连上」和「连上了但写不进去」。
                log("剪贴板客户端断开");
            }

        private:
            /** 统一走 io_.log；测试注入的 io 没有 log 时静默。 */
            auto log(std::string_view msg) const -> void
            {
                if (io_.log)
                    io_.log(msg);
            }

            [[nodiscard]] auto handshake() -> bool
            {
                struct timeval tv{};
                tv.tv_sec = kHandshakeTimeoutS;
                (void)::setsockopt(fd_.load(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

                // magic + client_nonce 一次读满。
                // 读 `hello_size(kClipboardMagic)` = 5 + 16 = 21 字节，
                // 不是 4 + 16。见 aux_channel.hpp 的长注释。
                constexpr std::size_t kHello = hello_size(kClipboardMagic);
                std::array<std::uint8_t, kHello> buf{};
                if (!read_exact(fd_.load(), buf.data(), buf.size()))
                    return false;
                const auto hello = parse_hello(
                    std::span<const std::uint8_t>(buf.data(), buf.size()), kClipboardMagic);
                if (!hello)
                    return false;

                const auto server_nonce = make_server_nonce();
                if (!write_all(fd_.load(), std::span<const std::uint8_t>(server_nonce.data(),
                                                                         server_nonce.size())))
                {
                    return false;
                }
                const auto keys = crypto::derive_session_keys(
                    hello->client_nonce, server_nonce,
                    crypto::load_psk().value_or(std::vector<std::uint8_t>{}));
                if (!keys)
                    return false;
                secrets_ = *keys;
                tx_.emplace(*keys);
                rx_.emplace(*keys);

                // 握完手之后取消超时：读循环要能长阻塞。
                struct timeval none{};
                (void)::setsockopt(fd_.load(), SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
                return true;
            }

            /** ── 下行：本地 → 客户端 ──────────────────────────────────────────── */
            /**
 * 主循环：**等到本地剪贴板真的变了**，再读一次、判断、推送。
 *
 * 顺序是"先等再读"，不是"先读再等" —— 事件驱动之后没有变化就不该有
 * 任何动作。以前这里是 sleep(400ms) 再重读，而每次重读都要 spawn 一个
 * `wl-paste`：一次新的 Wayland 客户端连接，mutter 为它走一遍 surface
 * 生命周期，退出时 restack 一个正在 unmanage 的窗口。代价不在 CPU，
 * 在合成器状态机：`restacked` 每 400ms 发一次，dock 抖、输入法的预编辑
 * 串被丢弃。详见 `ClipboardIo::wait_change` 的注释。
 */
            auto watch_local() -> void
            {
                while (!closed_.load() && !server_stop_.load())
                {
                    if (!io_.wait_change)
                        return;
                    auto event = io_.wait_change();
                    if (!event || !*event)
                        return;

                    ClipCheck check;
                    // 读取也放在锁里：它只是 driver 线程的一次 xcb 往返，
                    // 但这样能保证"读到的一定是最后一次确定的本地内容"，
                    // 不会读到写入途中的中间态。
                    {
                        std::lock_guard lock(clip_mu_);
                        Result<std::optional<std::string>> read_result = pse::ok(std::nullopt);
                        if (io_.read)
                            read_result = io_.read();
                        auto text = read_result.is_ok() ? *read_result : std::nullopt;
                        // 为文本输入粘贴而写入剪贴板的内容不回传给客户端（防自循环），
                        // 但仍更新 last_clip_，避免下一轮把这笔文本当成新变化补发出去。
                        if (text && io_.is_paste_echo && io_.is_paste_echo(*text))
                        {
                            last_clip_ = std::move(text);
                            check.decision = ClipDecision::Skip;
                        }
                        else
                        {
                            // inspect 需要 optional<string_view>，这里转换一次。
                            const std::optional<std::string_view> cur =
                                text ? std::optional<std::string_view>(*text) : std::nullopt;
                            const std::optional<std::string_view> prev =
                                last_clip_ ? std::optional<std::string_view>(*last_clip_) :
                                             std::nullopt;
                            check = inspect_local_clipboard(cur, prev);
                            if (check.decision != ClipDecision::Skip && text)
                            {
                                // Send 和 TooLarge 都要更新 last。
                                last_clip_ = std::move(text);
                            }
                        }
                    }
                    if (check.decision == ClipDecision::Send)
                        send_text(check.payload);
                    // TooLarge 什么都不发（也不打日志 —— 日志由调用方的
                    // on_log 回调决定，这里没有日志通道，避免每次变化都刷屏）。
                }
            }

            auto send_text(const std::string &text) -> void
            {
                if (!tx_)
                    return;
                const auto payload = std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
                auto frame = tx_->pack(payload);
                if (!frame)
                {
                    closed_.store(true);
                    return;
                }
                std::lock_guard lock(send_mu_);
                if (!write_all(fd_.load(), *frame))
                    closed_.store(true);
            }

            /** ── 上行：客户端 → 本地 ──────────────────────────────────────────── */
            auto read_loop() -> void
            {
                std::vector<std::uint8_t> buf;
                buf.reserve(kRecvChunk * 2);

                // 给读循环一个有限的接收超时。
                // 握手结束时把 SO_RCVTIMEO 清成了 0（无限阻塞），这对"一直等着
                // 客户端发东西"是对的，但会让 stop() 永远 join 不回来 —— 服务端
                // 退出时卡在 join 上，退出路径就"不干净"。
                // 500ms 只是让循环周期性醒来检查停止标志，不影响功能：
                // 超时返回 EAGAIN 时什么都不做、继续下一轮。
                struct timeval tick{};
                tick.tv_usec = 500 * 1000;
                (void)::setsockopt(fd_.load(), SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick));

                while (!closed_.load() && !server_stop_.load())
                {
                    std::array<std::uint8_t, kRecvChunk> chunk{};
                    const auto n = ::recv(fd_.load(), chunk.data(), chunk.size(), 0);
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        continue;  // 只是超时醒来，回去看停止标志
                    if (n <= 0)
                        break;
                    buf.insert(buf.end(), chunk.begin(), chunk.begin() + n);

                    while (true)
                    {
                        const auto probe =
                            probe_frame(std::span<const std::uint8_t>(buf.data(), buf.size()));
                        if (probe.state == FrameState::NeedMore)
                            break;
                        if (probe.state == FrameState::Malformed)
                        {
                            closed_.store(true);
                            return;
                        }
                        // body 是去掉 4 字节长度前缀之后的部分。
                        const auto body =
                            std::span<const std::uint8_t>(buf.data() + 4, probe.payload_len);
                        if (rx_)
                        {
                            auto opened = open_frame_body(body, *rx_);
                            if (opened)
                            {
                                // 上行限长 + 宽松解码都收在 inspect_remote_clipboard
                                // 里，这样这段判定能被单元测试直接覆盖。
                                if (auto text = inspect_remote_clipboard(opened->plain))
                                {
                                    // 先记下再写，且在同一把锁里 —— 轮询那边才不会
                                    // 把它当成"本地新内容"推回去。
                                    std::lock_guard lock(clip_mu_);
                                    last_clip_ = *text;
                                    if (io_.write)
                                    {
                                        if (auto st = io_.write(*text); !st)
                                        {
                                            // 剪贴板写入失败是静默的（没有连接级错误，
                                            // 只是内容不出现），带上原因才分得清
                                            // "X11 不可用" 和 "内容超限"。
                                            log("写入剪贴板失败：" + st.error().message);
                                        }
                                    }
                                }
                            }
                            // 解帧失败、或超限：只丢这一帧，不破会话。
                        }
                        buf.erase(buf.begin(),
                                  buf.begin() + static_cast<std::ptrdiff_t>(probe.total));
                    }
                }
                closed_.store(true);
            }

            std::atomic<int> fd_;
            std::string peer_ip_;
            const ClipboardIo &io_;
            std::atomic<int> &client_counter_;
            const std::atomic<bool> &server_stop_;

            std::optional<crypto::SessionKeys> secrets_;
            std::optional<crypto::FrameCryptor> tx_;
            std::optional<crypto::FrameVerifier> rx_;

            std::mutex send_mu_;
            std::thread reader_;
            std::atomic<bool> closed_{false};

            // 保护 last_clip_ 的"读+比较+置位"与"置位+写入"两段。
            std::mutex clip_mu_;
            std::optional<std::string> last_clip_;
        };

    }  // namespace

    // ── ClipboardServer ─────────────────────────────────────────────────────────

    class ClipboardServer::Impl
    {
    public:
        Impl(std::uint16_t port, ClipboardIo io) : port_(port), io_(std::move(io)) {}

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
                return pse::err(io_error("剪贴板端口 " + std::to_string(port_)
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
            // 先唤醒所有阻塞在 wait_change 的会话线程，否则 join 会卡住。
            if (io_.shutdown)
                io_.shutdown();
            const auto fd = listen_fd_.exchange(-1);
            if (fd >= 0)
            {
                ::shutdown(fd, SHUT_RDWR);
                ::close(fd);
            }
            if (accept_thread_.joinable() && accept_thread_.get_id() != std::this_thread::get_id())
                accept_thread_.join();
            // 会话线程靠 stop_ / closed_ 与接收超时自行退出，这里等它们收尾。
            // 不做这一步，Impl 析构后线程仍在访问成员。
            sessions_.join_all();
        }

        [[nodiscard]] auto client_count() const noexcept -> int { return clients_.load(); }

    private:
        auto accept_loop() -> void
        {
            while (!stop_.load())
            {
                struct sockaddr_in peer{};
                socklen_t len = sizeof(peer);
                const int conn =
                    ::accept4(listen_fd_.load(), reinterpret_cast<struct sockaddr *>(&peer), &len,
                              SOCK_CLOEXEC);
                if (conn < 0)
                    break;  // 监听 fd 被关掉了
                // 剪贴板是一问一答的小包，Nagle 会白等 ACK。
                {
                    const int one = 1;
                    (void)::setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                }
                // 每个会话一个线程，句柄交给 sessions_ 持有。
                // 这里**不能 detach**：会话线程捕获了 this（要读 io_ / clients_ /
                // stop_），detach 之后对象一旦销毁，线程就踩到已释放的成员 ——
                // 退出路径上表现为随机的 use-after-free。交给 ThreadGroup 之后，
                // stop() 会先 join 再让 Impl 析构，生命周期是确定的。
                char ipbuf[INET_ADDRSTRLEN] = {};
                (void)::inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf));
                const std::string peer_ip{ipbuf};

                sessions_.reap();  // 顺手回收已结束的会话，避免句柄累积
                sessions_.spawn([this, conn, peer_ip] {
                    Session s{conn, peer_ip, io_, clients_, stop_};
                    s.run();
                });
            }
        }

        std::uint16_t port_;
        ClipboardIo io_;
        std::atomic<int> listen_fd_{-1};
        std::atomic<bool> stop_{false};
        std::atomic<int> clients_{0};
        std::thread accept_thread_;
        // 会话线程的所有权。放在 accept_thread_ 之后声明，保证析构时
        // 先于 it 销毁（C++ 逆序析构 → 会话线程先 join）。
        core::ThreadGroup sessions_;
    };

    ClipboardServer::ClipboardServer(std::uint16_t port, ClipboardIo io)
        : impl_(std::make_unique<Impl>(port, std::move(io)))
    {
    }

    ClipboardServer::~ClipboardServer() = default;

    auto ClipboardServer::start() -> Result<bool>
    {
        return impl_->start();
    }

    auto ClipboardServer::stop() noexcept -> void
    {
        impl_->stop();
    }

    auto ClipboardServer::client_count() const noexcept -> int
    {
        return impl_->client_count();
    }

}  // namespace tethrlink::aux
