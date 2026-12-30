#include "app/services.hh"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "net/audio_capture.hh"
#include "net/audio_server.hh"
#ifdef TETHRLINK_ENABLE_CLIPBOARD
#include "net/clipboard_server.hh"
#endif
#include "net/speedtest_server.hh"
#include "core/safe_print.hh"

extern char **environ;

namespace tethrlink::app
{
    namespace
    {

        // 收到 SIGINT/SIGTERM 时置位。必须是 volatile sig_atomic_t：
        // 信号处理器里只能碰这种类型（不能分配、不能加锁）。
        volatile std::sig_atomic_t g_stop = 0;

        extern "C" void on_signal(int)
        {
            g_stop = 1;
        }

        /**
 * 装 SIGINT/SIGTERM/SIGHUP。SIGHUP 也要接：服务端常被 setsid 拉起，
 * 父进程退出会发 HUP，不接就变成"莫名其妙自己没了"。
 */
        auto install_signal_handlers() -> void
        {
            struct sigaction sa{};
            sa.sa_handler = on_signal;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;  // 不用 SA_RESTART：要让 accept/read 被打断才能退出
            (void)sigaction(SIGINT, &sa, nullptr);
            (void)sigaction(SIGTERM, &sa, nullptr);
            (void)sigaction(SIGHUP, &sa, nullptr);
            // 往已关闭的连接写数据时不要因为 SIGPIPE 直接死掉。
            // （各处 send 都带了 MSG_NOSIGNAL，这里是双保险。）
            (void)signal(SIGPIPE, SIG_IGN);
        }

        /**
 * 等到被信号打断。用 sigsuspend 而不是 sleep 循环：sleep 会累积延迟，
 * 而 sigsuspend 在信号到达的瞬间就返回。
 */
        auto wait_for_stop() -> void
        {
            sigset_t empty;
            sigemptyset(&empty);
            while (g_stop == 0)
                (void)sigsuspend(&empty);
        }

        /**
 * 跑一条命令并捕获 stdout（只用于 `pactl list short sinks` 这类查询）。
 * 这里用 posix_spawn 而不是 fork：本进程已经有监听线程和会话线程，
 * fork 之后在子进程里做任何分配都可能死锁在 malloc 的锁上。
 */
        [[nodiscard]] auto capture_stdout(const std::vector<std::string> &argv)
            -> std::optional<std::string>
        {
            if (argv.empty())
                return std::nullopt;
            int fds[2] = {-1, -1};
            if (::pipe2(fds, O_CLOEXEC) != 0)
                return std::nullopt;

            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
            /** stderr 丢掉：pactl 在没有音频服务时会把一堆警告打到 stderr。 */
            posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addclose(&actions, fds[0]);
            posix_spawn_file_actions_addclose(&actions, fds[1]);

            std::vector<char *> cargv;
            cargv.reserve(argv.size() + 1);
            for (const auto &a : argv)
                cargv.push_back(const_cast<char *>(a.c_str()));
            cargv.push_back(nullptr);

            pid_t pid = -1;
            const int rc = posix_spawnp(&pid, cargv[0], &actions, nullptr, cargv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
            ::close(fds[1]);
            if (rc != 0)
            {
                ::close(fds[0]);
                return std::nullopt;
            }

            std::string out;
            char buf[4096];
            while (true)
            {
                const auto n = ::read(fds[0], buf, sizeof(buf));
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (n == 0)
                    break;
                out.append(buf, static_cast<std::size_t>(n));
            }
            ::close(fds[0]);

            int status = 0;
            while (::waitpid(pid, &status, 0) < 0)
                if (errno != EINTR)
                    return std::nullopt;
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                return std::nullopt;
            return out;
        }

        /**
 * 查有没有 `tethrlink_remote` 这块虚拟声卡；有就返回它，否则返回空。
 * 主会话里这个 id 由 create_null_sink 记在进程内；子命令是**独立进程**，
 * 拿不到那份状态，所以必须现场查 —— 效果等价：有虚拟声卡就采它，
 * 没有就采默认 sink。
 */
        [[nodiscard]] auto resolve_audio_target() -> std::string
        {
            const auto listing = capture_stdout({"pactl", "list", "short", "sinks"});
            if (!listing)
                return {};
            /** 只认 `tethrlink_remote` 这个 sink 名（core/audio_mute.hpp 的 kNullSinkName）。 */
            std::string_view text(*listing);
            std::size_t pos = 0;
            while (pos < text.size())
            {
                auto end = text.find('\n', pos);
                if (end == std::string_view::npos)
                    end = text.size();
                if (text.substr(pos, end - pos).find("tethrlink_remote") != std::string_view::npos)
                    return "tethrlink_remote";
                pos = end + 1;
            }
            return {};
        }

        auto log_line(std::string_view tag, std::string_view msg) -> void
        {
            /**
     * std::print 直接吃 string_view，不必再走 `%.*s` 那条路。
     * 每行刷新是**必须**的：这些子命令的 stdout 通常被父进程接管道，
     * 全缓冲下日志会和退出一起到达，出问题时看不到"卡在哪一步"。
     */
            std::println("[{}] {}", tag, msg);
            std::fflush(stdout);
        }

    }  // namespace

    auto run_clipboard_service(std::uint16_t port) -> int
    {
#ifdef TETHRLINK_ENABLE_CLIPBOARD
        install_signal_handlers();

        aux::ClipboardServer server{port, aux::system_clipboard_io()};
        const auto started = server.start();
        if (!started)
        {
            // 绑不上就报错退出，由调用方决定是否忽略。错误文本里已经带了
            // 占用者的 pid 与命令行，直接打出来即可。
            tethrlink::println_stderr( "剪贴板端口 {} 监听失败: {}", port, started.error().message);
            return 1;
        }
        log_line("clipboard", "剪贴板通道已监听 " + std::to_string(port));
        wait_for_stop();
        server.stop();
        log_line("clipboard", "剪贴板通道已停止");
        return 0;
#else
        // 编译期关掉了。仍然给一个明确的答复，而不是让调用方以为"起了但没反应"。
        tethrlink::println_stderr( "剪贴板未编译（TETHRLINK_ENABLE_CLIPBOARD=OFF）：端口 {} 未监听",
                     port);
        return 2;
#endif
    }

    auto run_audio_service(std::uint16_t port) -> int
    {
        install_signal_handlers();

        // 采集器工厂：每个会话起一个独立 parec。
        const aux::CaptureFactory factory = [](const std::string &target) {
            return aux::make_pipewire_capture(target);
        };
        // sink 解析器：每个新会话都重新查一次（用户可能中途切了路由）。
        const aux::TargetResolver resolver = [] { return resolve_audio_target(); };
        // 日志：统一前缀，与 clipboard 子命令保持同一种可 grep 的格式。
        const aux::LogFn log = [](std::string_view msg) { log_line("audio", msg); };

        aux::AudioServer server{port, factory, resolver, log};
        const auto started = server.start();
        if (!started)
        {
            tethrlink::println_stderr( "音频端口 {} 监听失败: {}", port, started.error().message);
            return 1;
        }
        log_line("audio", "音频通道已监听 " + std::to_string(port));
        wait_for_stop();
        server.stop();
        log_line("audio", "音频通道已停止");
        return 0;
    }

    auto run_speedtest_service(std::uint16_t port) -> int
    {
        install_signal_handlers();

        net::SpeedtestServer server{port};
        const auto started = server.start();
        if (!started)
        {
            tethrlink::println_stderr( "测速端口 {} 监听失败（不影响投屏）: {}", port,
                         started.error().message);
            // 测速端点不可用不影响投屏。作为独立进程时用退出码 1 让启动器
            // 知道它没起来，但调用方可以忽略。
            return 1;
        }
        log_line("speedtest", "测速端点已就绪：tcp/" + std::to_string(port) + "（每次连发 2 秒）");
        wait_for_stop();
        server.stop();
        log_line("speedtest", "测速端点已停止");
        return 0;
    }

}  // namespace tethrlink::app
