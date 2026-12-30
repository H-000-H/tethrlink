#include "net/speedtest_server.hh"
#include "core/unique_fd.hh"

#include "core/thread_group.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace tethrlink::net
{

    auto serve_once(const SpeedtestIo &io) -> ServeResult
    {
        ServeResult out;
        // 单调时钟算截止时间，不受系统时间调整影响。
        const double deadline = io.now() + kTestDurationS;

        /** 全零的 64KiB 缓冲，只分配一次：每次连接重复分配会引入抖动。 */
        static const std::vector<std::uint8_t> chunk(kSpeedtestChunkBytes, 0);
        const auto view = std::span<const std::uint8_t>(chunk);

        if (io.send)
        {
            while (io.now() < deadline)
            {
                const auto sent = io.send(view);
                if (sent == 0)
                    break;  // 对端关闭 / 写失败：结束本次测速，不算错误
                ++out.chunks;
                out.bytes += sent;
            }
        }
        out.completed = io.now() >= deadline;

        if (io.finish)
            io.finish();
        return out;
    }

    // ── 监听器 ──────────────────────────────────────────────────────────────────

    namespace
    {

        class Listener
        {
        public:
            explicit Listener(std::uint16_t port) : port_(port) {}
            ~Listener() { stop(); }

            auto start() -> Result<bool>
            {
                UniqueFd fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
                if (!fd.valid())
                    return pse::err(io_error("socket() 失败"));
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
                    return pse::err(io_error("测速端口 " + std::to_string(port_)
                                             + " 绑定失败: " + std::strerror(err)));
                }
                // backlog 取 4：测速连接都是
                // 短连接、客户端一次只会开一个；放大没有意义。
                if (::listen(fd.get(), 4) < 0)
                {
                    const int err = errno;
                    return pse::err(io_error(std::strerror(err)));
                }
                listen_fd_.store(fd.release());
                thread_ = std::thread{[this] { accept_loop(); }};
                return pse::ok(true);
            }

            auto stop() noexcept -> void
            {
                stop_.store(true);
                const int fd = listen_fd_.exchange(-1);
                if (fd >= 0)
                {
                    ::shutdown(fd, SHUT_RDWR);
                    ::close(fd);
                }
                if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
                    thread_.join();
                // 已建立的测速连接有 2 秒的发送窗口，等它们自然结束。
                connections_.join_all();
            }

        private:
            auto accept_loop() -> void
            {
                while (!stop_.load())
                {
                    const int conn = ::accept4(listen_fd_.load(), nullptr, nullptr, SOCK_CLOEXEC);
                    if (conn < 0)
                        break;
                    // 不 detach：serve_connection 最长要跑满整个测速窗口（2s），
                    // detach 之后服务端退出时它的 fd 会被提前关掉，线程继续往
                    // 已失效的描述符写。交给 ThreadGroup，stop() 会等它跑完。
                    connections_.reap();
                    connections_.spawn([conn] { serve_connection(conn); });
                }
            }

            static auto serve_connection(int conn) -> void
            {
                // TCP_NODELAY：Nagle 会把 64KiB 块拆得更碎，测出来的吞吐偏低。
                const int one = 1;
                (void)::setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

                const auto deadline = std::chrono::steady_clock::now()
                                    + std::chrono::duration<double>(kTestDurationS);
                static const std::vector<std::uint8_t> chunk(kSpeedtestChunkBytes, 0);

                while (std::chrono::steady_clock::now() < deadline)
                {
                    const auto n = ::send(conn, chunk.data(), chunk.size(), MSG_NOSIGNAL);
                    if (n <= 0)
                        break;
                }

                // SHUT_WR 让客户端的 recv 返回 0，它才知道"发完了"可以算 Mbps。
                // 不关读端：只 shutdown(SHUT_WR) 就够让客户端知道发完了。
                (void)::shutdown(conn, SHUT_WR);
                ::close(conn);
            }

            std::uint16_t port_;
            std::atomic<int> listen_fd_{-1};
            std::atomic<bool> stop_{false};
            std::thread thread_;
            core::ThreadGroup connections_;
        };

    }  // namespace

    class SpeedtestServer::Impl
    {
    public:
        explicit Impl(std::uint16_t port) : listener_(port) {}
        auto start() -> Result<bool> { return listener_.start(); }
        auto stop() noexcept -> void { listener_.stop(); }

    private:
        Listener listener_;
    };

    SpeedtestServer::SpeedtestServer(std::uint16_t port) : impl_(std::make_unique<Impl>(port)) {}

    SpeedtestServer::~SpeedtestServer() = default;

    auto SpeedtestServer::start() -> Result<bool>
    {
        return impl_->start();
    }

    auto SpeedtestServer::stop() noexcept -> void
    {
        impl_->stop();
    }

}  // namespace tethrlink::net
