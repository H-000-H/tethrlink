#include "core/server_core.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>

#include "app/stream_process.hh"
#include "app/desktop_bridge.hh"
#include "core/constants.hh"
#include "core/display_detect.hh"
#include "core/privacy.hh"
#include "core/rt_tune.hh"
#include "core/settings.hh"
#include "net/ipv4.hh"
#include "net/link.hh"
#include "platform/host_platform.hh"
#include "session/session_internal.hh"

namespace tethrlink::core
{

    namespace detail
    {

        auto resolve_audio_route() -> std::optional<int>
        {
            const auto raw = settings::RawSettings::load();
            if (!raw.get_bool("mute_host").value_or(true))
                return std::nullopt;
            if (const auto n = raw.get_number("audio_route"); n.has_value())
                return (*n != 0.0) ? kAudioRoutePhoneOnly : kAudioRouteBoth;
            if (const auto s = raw.get_string("audio_route"); s.has_value())
            {
                double v = 0.0;
                const char *begin = s->data();
                const char *end = begin + s->size();
                const auto [ptr, ec] = std::from_chars(begin, end, v);
                if (ec == std::errc{} && ptr == end)
                    return (v != 0.0) ? kAudioRoutePhoneOnly : kAudioRouteBoth;
            }
            return kAudioRoutePhoneOnly;
        }

        auto now_ms() -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        auto hex_encode(std::span<const std::uint8_t> data) -> std::string
        {
            static constexpr char kDigits[] = "0123456789abcdef";
            std::string out;
            out.reserve(data.size() * 2);
            for (const auto b : data)
            {
                out.push_back(kDigits[b >> 4]);
                out.push_back(kDigits[b & 0x0F]);
            }
            return out;
        }

        auto peer_is_wide(const std::string &ip) -> bool
        {
            const auto addr = net::Ipv4::parse(ip);
            if (!addr.has_value())
                return true;
            if (addr->is_cgnat())
                return true;
            if (link::is_vpn_overlay_peer(ip))
                return true;
            return !addr->is_rfc1918();
        }

        void send_stop_control_frame(int fd) noexcept
        {
            if (fd < 0)
                return;
            const std::array<std::uint8_t, proto::kControlFrameLen> frame{
                0xFF, 0xFF, 0xFF, 0xFF, proto::kControlSubtypeStopped, 0x00};
            std::size_t sent = 0;
            while (sent < frame.size())
            {
                const ssize_t n =
                    ::send(fd, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL);
                if (n > 0)
                {
                    sent += static_cast<std::size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR)
                    continue;
                break;
            }
        }

        void set_socket_timeouts(int fd, std::chrono::milliseconds timeout)
        {
            timeval tv{};
            tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
            tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }

    }  // namespace detail

    // ── ServerCore ─────────────────────────────────────────────────────────────

    ServerCore::ServerCore(config::ServerConfig cfg, SessionSink sink)
        : cfg_(std::move(cfg)),
          sink_(std::move(sink))
    {
    }

    ServerCore::~ServerCore()
    {
        stop();
    }

    void ServerCore::log(const std::string &line)
    {
        if (sink_.log)
            sink_.log(line);
    }

    auto ServerCore::start() -> Status
    {
        if (running_.load(std::memory_order_relaxed))
            return pse::err(internal("ServerCore 已在运行"));

        std::uint16_t port = 0;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            port = cfg_.port;
        }

        const auto bound = display::bind_server_socket(port);
        if (bound.is_err())
            return pse::err(bound.error());
        const int fd = *bound;

        listen_fd_ = fd;
        running_.store(true, std::memory_order_release);

        const auto caps = platform::host_capabilities();
        log(std::format("平台后端：{} / 显示={} / 输入={}", caps.os_name, caps.display_backend,
                        caps.input_backend));

        broadcaster_ = std::make_unique<net::Broadcaster>(port, 0, 0);
        broadcaster_->start();

        {
            const auto st_port = static_cast<std::uint16_t>(port + 1);
            speedtest_ = std::make_unique<net::SpeedtestServer>(st_port);
            const auto started = speedtest_->start();
            if (started.is_ok() && *started)
                log(std::format("测速端点已就绪（端口 {}）", st_port));
            else
            {
                log("⚠ 测速端点未启动（不影响投屏）");
                speedtest_.reset();
            }
        }

        audio_router_.sweep_orphan();
        open_udp_channel();

        {
            audio_server_ = std::make_unique<::tethrlink::aux::AudioServer>(
                proto::kAudioPort,
                [this](const std::string &target) {
                    log("音频采集目标："
                        + (target.empty() ? std::string("（默认 sink）") : target + ".monitor")
                        + (audio_router_.null_sink_active() ? "［虚拟声卡］" : ""));
                    return ::tethrlink::aux::make_pipewire_capture(target);
                },
                [this] { return audio_router_.capture_target(); },
                [this](std::string_view msg) { log(std::string(msg)); });
            const auto started = audio_server_->start();
            if (started.is_ok() && *started)
            {
                log(std::format("音频已启动，监听端口 {}", proto::kAudioPort));
            }
            else
            {
                log("⚠ 音频未启动："
                    + (started.is_ok() ? std::string("采集不可用") : started.error().message)
                    + "（不影响画面）");
                audio_server_.reset();
            }
        }

#ifdef TETHRLINK_ENABLE_CLIPBOARD
        {
            const auto clip_port = static_cast<std::uint16_t>(port + 2);
            auto io = ::tethrlink::aux::system_clipboard_io();
            if (io.write && io.note_paste_text)
            {
                paste_clipboard_write_ = [w = io.write](std::string_view text) {
                    return w(text).is_ok();
                };
                paste_clipboard_mark_ = io.note_paste_text;
            }
            clipboard_server_ =
                std::make_unique<::tethrlink::aux::ClipboardServer>(clip_port, std::move(io));
            const auto started = clipboard_server_->start();
            if (started.is_ok() && *started)
            {
                log(std::format("剪贴板已启动，监听端口 {}", clip_port));
            }
            else
            {
                log("⚠ 剪贴板未启动："
                    + (started.is_ok() ? std::string("端口不可用") : started.error().message)
                    + "（不影响画面）");
                clipboard_server_.reset();
                paste_clipboard_write_ = nullptr;
                paste_clipboard_mark_ = nullptr;
            }
        }
#else
        paste_clipboard_write_ = nullptr;
        paste_clipboard_mark_ = nullptr;
        log("剪贴板同步未编译（编译期关闭，见 CMakeLists 的 "
            "TETHRLINK_ENABLE_CLIPBOARD）");
#endif

        ::tethrlink::privacy::recover_if_stuck(privacy_ctx_);
        {
            // 启动时背光已无条件恢复，但保留配置里的隐私意图（如果用户在没连接时
            // 就把开关打开，下一次客户端连接应自动应用），并把界面状态同步成当前意图。
            bool privacy_now = false;
            {
                std::lock_guard<std::mutex> lock(cfg_mutex_);
                privacy_now = cfg_.privacy_mode;
            }
            std::lock_guard<std::mutex> slock(state_mutex_);
            state_.privacy_mode = privacy_now;
        }

        accept_thread_ = std::thread([this] { accept_loop(); });
        log(std::format("服务已启动，监听端口 {}", port));
        return pse::ok();
    }

    auto ServerCore::invalidate_audio_capture() noexcept -> void
    {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        if (audio_server_)
            audio_server_->invalidate_capture();
    }

    void ServerCore::stop()
    {
        std::lock_guard<std::mutex> stop_guard(stop_mu_);
        running_.store(false, std::memory_order_release);

        {
            std::unique_ptr<::tethrlink::aux::AudioServer> audio;
            {
                std::lock_guard<std::mutex> lock(audio_mutex_);
                audio = std::move(audio_server_);
            }
            if (audio)
                audio->stop();
        }
        if (broadcaster_)
        {
            broadcaster_->stop();
            broadcaster_.reset();
        }
        if (speedtest_)
        {
            speedtest_->stop();
            speedtest_.reset();
        }
#ifdef TETHRLINK_ENABLE_CLIPBOARD
        if (clipboard_server_)
        {
            clipboard_server_->stop();
            clipboard_server_.reset();
        }
#endif
        paste_clipboard_write_ = nullptr;
        paste_clipboard_mark_ = nullptr;

        if (listen_fd_ >= 0)
        {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (accept_thread_.joinable())
            accept_thread_.join();

        // 唤醒仍在会话循环或会话锁等待中的线程，并 shutdown 未关闭的客户端 fd，
        // 让阻塞在 recv 上的握手线程立即返回。close 统一由 close_client_fd 在持锁下做。
        session_evict_.store(true, std::memory_order_release);
        session_loop_cv_.notify_all();
        session_wait_cv_.notify_all();

        std::vector<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            for (const int fd : client_fds_)
                ::shutdown(fd, SHUT_RDWR);
            threads = std::move(client_threads_);
            client_threads_.clear();
        }
        for (auto &t : threads)
            if (t.joinable())
                t.join();
        active_sessions_ = 0;

        // 必须在所有会话线程退出之后再关 udp_fd_：握手打洞与 release_udp_channel
        // 都直接使用这个 fd，提前 close 会撞上 recv 或复用到别的 socket。
        if (udp_fd_ >= 0)
        {
            ::close(udp_fd_);
            udp_fd_ = -1;
        }

        audio_router_.restore();
        refresh_boost_.boost_off();
        {
            // 停服务必须回到"不关屏"：背光已由会话收尾恢复，这里清掉隐私意图，
            // 避免下次启动还残留上一轮的开关状态。
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg_.privacy_mode = false;
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.privacy_mode = false;
        }

        log("服务已停止");
    }

    void ServerCore::close_client_fd(int fd) noexcept
    {
        if (fd < 0)
            return;
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (auto it = client_fds_.begin(); it != client_fds_.end(); ++it)
        {
            if (*it == fd)
            {
                client_fds_.erase(it);
                break;
            }
        }
        ::close(fd);
    }

    auto ServerCore::session_active() const -> bool
    {
        return session_owner_thread_.load(std::memory_order_acquire) != 0;
    }

    auto ServerCore::last_session() const -> std::optional<SessionInfo>
    {
        std::lock_guard<std::mutex> lock(info_mutex_);
        return last_session_;
    }

    void ServerCore::update_config(const config::ServerConfig &cfg)
    {
        bool privacy_changed = false;
        bool privacy_now = false;
        bool touch_changed = false;
        bool touch_now = true;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            const std::uint16_t keep_port = cfg_.port;
            const bool keep_auto = cfg_.auto_start;
            privacy_changed = cfg_.privacy_mode != cfg.privacy_mode;
            privacy_now = cfg.privacy_mode;
            touch_changed = cfg_.touch_enabled != cfg.touch_enabled;
            touch_now = cfg.touch_enabled;
            cfg_ = cfg;
            cfg_.port = keep_port;
            cfg_.auto_start = keep_auto;
        }
        if (touch_changed && session_active())
        {
            bool has_session = false;
            bool eff = false;
            {
                std::lock_guard<std::mutex> lock(live_stream_mutex_);
                if (live_bridge_ != nullptr)
                {
                    has_session = live_bridge_->has_input_session();
                    eff = touch_now && live_client_wants_input_ && has_session;
                    live_bridge_->set_input_allowed(eff);
                    if (live_stream_ != nullptr && live_stream_->alive()
                        && live_client_wants_notice_)
                    {
                        (void)live_stream_->set_input_allowed(eff);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                state_.input_active = eff;
            }
            if (!touch_now)
            {
                log("输入控制权限已实时关闭：已禁止客户端指针、触控、键盘、隐私与电源控制");
            }
            else if (eff)
            {
                log("输入控制权限已实时恢复：允许客户端控制指针与键盘");
            }
            else if (!has_session)
            {
                log("输入控制权限已开启（本次为仅观看会话，客户端重连后生效）");
            }
        }
        if (privacy_changed)
        {
            if (session_active())
            {
                // 有客户端在看：立刻生效并下发状态信令。
                (void)apply_privacy(privacy_now);
            }
            else
            {
                // 没连接时只记录意图与界面状态，不真的关屏 —— 否则屏一黑
                // 人就看不到任何画面，连"开回隐私"都做不到。
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    state_.privacy_mode = privacy_now;
                }
                log(std::string("隐私模式已记为") + (privacy_now ? "开" : "关")
                    + "（客户端连接后生效）");
            }
        }
    }

    auto ServerCore::apply_privacy(bool on) -> bool
    {
        const bool ok = ::tethrlink::privacy::set_state(privacy_ctx_, on);
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg_.privacy_mode = on;
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.privacy_mode = on;
        }
        // 必须把状态回推给客户端，否则平板端 privacyMode 永远停留在旧值：
        // 按钮一直显示"开"，再点也只会继续发 true，表现为"只能开不能关"。
        push_privacy_to_client(on);
        log(std::string("隐私模式 → ") + (on ? "开（电脑屏幕已关）" : "关（已恢复亮度）")
            + (ok ? "" : "，但背光操作失败（可能没有可写设备）"));
        return ok;
    }

    void ServerCore::push_privacy_to_client(bool on)
    {
        std::lock_guard<std::mutex> lock(live_stream_mutex_);
        if (live_stream_ != nullptr && live_stream_->alive())
            (void)live_stream_->set_privacy(on);
    }

    auto ServerCore::config() const -> config::ServerConfig
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        return cfg_;
    }

    auto ServerCore::stream_state() const -> config::ServerState
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return state_;
    }

    void ServerCore::accept_loop()
    {
        const int fd = listen_fd_;

        while (running_.load(std::memory_order_acquire))
        {
            sockaddr_in addr{};
            socklen_t len = sizeof(addr);
            const int conn = ::accept4(fd, reinterpret_cast<sockaddr *>(&addr), &len, SOCK_CLOEXEC);
            if (conn < 0)
            {
                if (errno == EINTR || errno == ECONNABORTED)
                    continue;
                if (!running_.load(std::memory_order_acquire))
                    break;
                log(std::string("accept 失败（继续监听）：") + std::strerror(errno));
                continue;
            }

            char ip_buf[INET_ADDRSTRLEN] = {};
            ::inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf));
            const std::string peer_ip(ip_buf);

            const char *allow_env = std::getenv("TETHRLINK_ALLOW_ANY");
            const bool allow_any = allow_env != nullptr && std::strcmp(allow_env, "1") == 0;
            if (!allow_any && !link::is_tether_peer(peer_ip))
            {
                log("拒绝 " + peer_ip
                    + "：不在预期网段。桌面/局域网客户端请设 TETHRLINK_ALLOW_ANY=1");
                ::close(conn);
                continue;
            }

            {
                const int one = 1;
                (void)::setsockopt(conn, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
                // 拔 USB 线/断网时不发 TCP FIN：用内核级保活与重传上限在 3~5 秒内自动感知死链并释放会话锁，
                // 不再等待 Linux 默认 2 小时 keepalive 或 20 秒写超时。
                const int keep_idle = 3;
                const int keep_intvl = 1;
                const int keep_cnt = 3;
                (void)::setsockopt(conn, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
                (void)::setsockopt(conn, IPPROTO_TCP, TCP_KEEPINTVL, &keep_intvl,
                                   sizeof(keep_intvl));
                (void)::setsockopt(conn, IPPROTO_TCP, TCP_KEEPCNT, &keep_cnt, sizeof(keep_cnt));
#ifdef TCP_USER_TIMEOUT
                const unsigned int user_timeout_ms = 5000U;
                (void)::setsockopt(conn, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms,
                                   sizeof(user_timeout_ms));
#endif
                core::tune_low_latency_tcp(conn, 6, 0x80);
            }

            log("Incoming from " + peer_ip);
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            ++active_sessions_;
            client_fds_.push_back(conn);
            client_threads_.emplace_back([this, conn, peer_ip] {
                client_thread(conn, peer_ip);
                std::thread self_handle;
                {
                    std::lock_guard<std::mutex> lock(sessions_mutex_);
                    --active_sessions_;
                    sessions_cv_.notify_all();
                    for (auto it = client_threads_.begin(); it != client_threads_.end(); ++it)
                    {
                        if (it->get_id() == std::this_thread::get_id())
                        {
                            self_handle = std::move(*it);
                            client_threads_.erase(it);
                            break;
                        }
                    }
                }
                // 已把自己移出 client_threads_，此后不再访问任何 ServerCore 成员；
                // detach 回收句柄，stop()/析构函数只需 join 向量里仍在跑的线程。
                if (self_handle.joinable())
                    self_handle.detach();
            });
        }
    }

    auto ServerCore::acquire_session_lock(std::string_view device_id) -> bool
    {
        const auto init_locked = [this, device_id]() {
            {
                std::lock_guard<std::mutex> lk(active_device_mu_);
                active_device_id_.assign(device_id);
            }
            session_acquired_at_.store(detail::now_ms());
            session_heartbeat_at_.store(0);
            session_evict_.store(false, std::memory_order_relaxed);
            session_peer_dead_.store(false, std::memory_order_relaxed);
            session_owner_thread_.store(1);
            teardown_started_at_.store(0);
        };

        if (session_mutex_.try_lock())
        {
            init_locked();
            return true;
        }

        // 同一已认证设备（已通过 PSK + connect 校验）重连：旧会话必为拔线/切网遗留的僵尸会话，
        // 立刻通知其退出并事件驱动等待放锁（最多 3.5s），避免重连连吃 15 秒 BUSY。
        bool same_device = false;
        if (!device_id.empty())
        {
            std::lock_guard<std::mutex> lk(active_device_mu_);
            same_device = (!active_device_id_.empty() && active_device_id_ == device_id);
        }
        if (same_device)
        {
            log("同一已认证设备重连 → 驱逐旧会话并等待放锁");
            session_evict_.store(true, std::memory_order_release);
            session_loop_cv_.notify_all();
            std::unique_lock<std::mutex> wlk(session_wait_mu_);
            const bool got =
                session_wait_cv_.wait_for(wlk, std::chrono::milliseconds(3500),
                                          [this]() { return session_mutex_.try_lock(); });
            if (got)
            {
                init_locked();
                return true;
            }
        }

        if (reap_stuck_teardown() && session_mutex_.try_lock())
        {
            init_locked();
            return true;
        }
        const auto acquired = session_acquired_at_.load();
        const auto heartbeat = session_heartbeat_at_.load();
        const bool no_teardown = teardown_started_at_.load() == 0;
        const auto age =
            heartbeat != 0 ? detail::now_ms() - heartbeat : detail::now_ms() - acquired;
        if (acquired != 0 && no_teardown && age > detail::kTeardownGrace.count() * 1000)
        {
            log("会话线程心跳已停 " + std::to_string(age / 1000)
                + "s（判为卡死）→ 置驱逐标记，让它自己收尾");
            session_evict_.store(true, std::memory_order_release);
            session_loop_cv_.notify_all();
        }
        return false;
    }

    void ServerCore::release_session_lock()
    {
        {
            std::lock_guard<std::mutex> lk(active_device_mu_);
            active_device_id_.clear();
        }
        session_owner_thread_.store(0);
        session_acquired_at_.store(0);
        session_heartbeat_at_.store(0);
        teardown_started_at_.store(0);
        session_evict_.store(false, std::memory_order_relaxed);
        session_peer_dead_.store(false, std::memory_order_relaxed);
        session_mutex_.unlock();
        {
            std::lock_guard<std::mutex> wlk(session_wait_mu_);
        }
        session_wait_cv_.notify_all();
    }

    auto ServerCore::reap_stuck_teardown() -> bool
    {
        const auto started = teardown_started_at_.load();
        if (started == 0)
            return false;
        if (detail::now_ms() - started < detail::kTeardownGrace.count() * 1000)
        {
            log("上一会话正在收尾，稍后重试");
            return false;
        }
        log("上一会话收尾已卡死 " + std::to_string((detail::now_ms() - started) / 1000)
            + "s —— 会话锁仍被占用，本次拒绝。若持续发生请重启服务");
        return false;
    }

}  // namespace tethrlink::core
