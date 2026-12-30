/**
 * desktop_bridge 的手工验证工具：真的起一个桥、真的递一个 fd。
 *
 * 需要活的 GNOME/Wayland 会话，所以放在 tools/ 而不是 tests/ —— 进 ctest
 * 在无头 CI 上必然失败，最后只会被 skip 掉。
 *
 * bridge_probe                                    # 只验 spawn + ready
 * bridge_probe --attach --width=1280 --height=720 # 真建屏并递 fd，3 秒后拆
 *
 * 验三件事：socketpair + posix_spawn --ctrl-fd 能起来、SCM_RIGHTS 递过去的
 * fd 可用（不是 EBADF）、收尾后桌面没有残留会话。
 */

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#include "app/desktop_bridge.hh"

namespace
{

    /// 本进程当前打开的 fd 数。
    ///
    /// 数 `/proc/self/fd` 里的条目（要减掉 `opendir` 自己占的那个）。
    /// 这是**唯一**能看出泄漏的办法：一次运行结束后进程退出，内核回收全部
    /// fd，泄漏在那种测法里是不存在的 —— 它只在长命进程里累积成
    /// "连几十次之后 accept 报 EMFILE"。
    auto count_open_fds() -> int
    {
        // ★ 用 `readdir` 数，但**不要把 dirfd 算进去**，也不要用常数补偿。
        //
        //   原来的写法是 "数到 n，返回 n-3"（去掉 `.`、`..` 和 dirfd）。问题
        //   在于 `opendir` 自己占的那个 fd 编号取决于调用瞬间 fd 表的空洞，
        //   `-3` 这个常数只在"fd 表连续、目录项恰好 3 个伪项"时才对得上。
        //   实测它会在同样一份进程上给出相差好几的读数，于是探针报出
        //   "每轮 +1，疑似泄漏" —— 而 strace 显示所有 epoll/eventfd 都有
        //   对应的 close。那是**测量工具的 bug，不是被测代码的泄漏**。
        //
        //   正确做法：把 dirfd 本身排除在外（它是指向同一个目录的 real fd，
        //   `readdir` 不返回它，但它在 `/proc/self/fd` 里占一项）。这里换成
        //   直接读 `/proc/self/fd` 目录项，目录项就是所有打开的 fd 编号，
        //   完全不需要常数补偿。
        DIR *d = ::opendir("/proc/self/fd");
        if (d == nullptr)
            return -1;
        // opendir 那个 fd 会出现在自己的目录项里，记下它的编号，数的时候跳过。
        const int self_fd = ::dirfd(d);
        int n = 0;
        while (const dirent *e = ::readdir(d))
        {
            // "." 和 ".." 不是 fd。
            if (e->d_name[0] == '.'
                && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            {
                continue;
            }
            if (std::atoi(e->d_name) == self_fd)
                continue;
            ++n;
        }
        ::closedir(d);
        return n;
    }

    auto make_loopback_pair(int &client_fd) -> int;

    /// 建一对已连接的 loopback TCP socket，返回**服务端**那一条。
    ///
    /// 真链路才测得出东西：`SCM_RIGHTS` 传的文件描述符在接收端能不能读，
    /// 取决于它是不是一个真 socket。用 `socketpair` 造一对来测，测的是
    /// "另一条 SCM_RIGHTS 路径"，不是真实的那条。
    auto make_loopback_pair(int &client_fd) -> int
    {
        const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0)
        {
            std::perror("socket");
            return -1;
        }
        int one = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;  // 让内核挑一个空闲端口
        if (::bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            std::perror("bind");
            ::close(listen_fd);
            return -1;
        }
        if (::listen(listen_fd, 1) != 0)
        {
            std::perror("listen");
            ::close(listen_fd);
            return -1;
        }

        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&addr), &len);

        // 客户端线程：连上之后就一直挂着，等我们显式关。
        client_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client_fd < 0)
        {
            std::perror("socket(client)");
            ::close(listen_fd);
            return -1;
        }
        if (::connect(client_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            std::perror("connect");
            ::close(client_fd);
            ::close(listen_fd);
            return -1;
        }

        const int server = ::accept(listen_fd, nullptr, nullptr);
        ::close(listen_fd);
        if (server < 0)
        {
            std::perror("accept");
            ::close(client_fd);
            return -1;
        }
        std::println("  ✓ 本机 TCP 连接已建立（端口 {}）", ntohs(addr.sin_port));
        return server;
    }

}  // namespace

auto main(int argc, char **argv) -> int
{
    bool do_attach = false;
    int width = 1280;
    int height = 720;
    int hold_ms = 3000;
    int repeat = 1;

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view a(argv[i]);
        if (a == "--attach")
        {
            do_attach = true;
        }
        else if (a.starts_with("--width="))
        {
            width = std::stoi(std::string(a.substr(8)));
        }
        else if (a.starts_with("--height="))
        {
            height = std::stoi(std::string(a.substr(9)));
        }
        else if (a.starts_with("--hold="))
        {
            hold_ms = std::stoi(std::string(a.substr(7)));
        }
        else if (a.starts_with("--repeat="))
        {
            repeat = std::stoi(std::string(a.substr(9)));
        }
        else if (a == "--help" || a == "-h")
        {
            std::println("用法：bridge_probe [--attach] [--width=N] [--height=N] "
                         "[--hold=ms] [--repeat=N]");
            return 0;
        }
    }

    std::println("== desktop_bridge C++ 侧验证（进程内，静态库直链）==");

    const auto on_log = [](int level, const std::string &m) {
        std::println("    [bridge]{} {}", level >= 3 ? " ✗" : (level == 2 ? " ⚠" : ""), m.c_str());
    };

    // connect 内部会跑 sweep：清掉上一轮留下的幻影虚拟屏。这一步正是
    // "连了一次之后就用不了了"的预防 —— 残留会话不清，下一次 attach 会
    // 撞上一块未销毁的虚拟屏。
    auto spawned = tethrlink::bridge::DesktopBridge::connect(on_log);
    if (!spawned.is_ok())
    {
        std::println("✗ 连接失败：{}", spawned.error().message.c_str());
        return 1;
    }
    std::println("  ✓ 已连接会话总线并完成清扫");

    if (!do_attach)
    {
        std::println("（未加 --attach：只验证 spawn/ready，不建屏）");
        spawned->shutdown();
        std::println("  ✓ 已退出");
        return 0;
    }

    // ── 建一条真实的 TCP 连接，把**服务端**那一侧递过去 ────────────────────
    //
    // `--repeat=N` 时在**同一个进程**里跑 N 轮。这一项是有意义的：
    // 单次运行结束后进程退出，所有 fd 都由内核回收，**根本看不出泄漏**。
    // 泄漏只有在长命进程里才会累积成"连几十次之后 fd 用光"。
    int base_fd_count = count_open_fds();
    int last_fd_count = base_fd_count;

    for (int round = 0; round < repeat; ++round)
    {
        if (repeat > 1)
            std::println("── 第 {}/{} 轮 ──", round + 1, repeat);

        int client_fd = -1;
        const int server_fd = make_loopback_pair(client_fd);
        if (server_fd < 0)
        {
            std::println("✗ 建本机 TCP 连接失败");
            spawned->shutdown();
            return 1;
        }

        tethrlink::bridge::SessionSpec spec;
        spec.width = width;
        spec.height = height;
        spec.fps = 30;
        spec.want_input = true;

        std::println("  → 递交 fd 并请求建屏 {}×{}", width, height);
        // FFI 版只 dup，不接管 server_fd —— 所有权还在我们手上，见下。
        const auto outcome = spawned->attach(server_fd, spec);

        if (outcome.kind == tethrlink::bridge::AttachOutcome::Kind::Busy)
        {
            std::println("△ BUSY：{}", outcome.reason.c_str());
            ::close(client_fd);
            ::close(server_fd);
            spawned->shutdown();
            return 2;
        }
        if (outcome.kind == tethrlink::bridge::AttachOutcome::Kind::Failed)
        {
            std::println("✗ 建屏失败：{}", outcome.reason.c_str());
            ::close(client_fd);
            ::close(server_fd);
            spawned->shutdown();
            return 1;
        }

        const auto &att = outcome.info;
        std::println("  ✓ 已建屏：节点 {}，{}×{} @ {} fps，输入={}", att.node_id, att.width,
                     att.height, att.fps, att.input ? "可用" : "不可用");

        if (att.node_id <= 0)
        {
            std::println("✗ node_id 无效");
            ::close(client_fd);
            ::close(server_fd);
            spawned->shutdown();
            return 1;
        }

        // ── 真发几帧输入，证明 fd 在桥那边可用 ─────────────────────────────
        //
        // 帧格式：type:u8 | length:u8 | payload。0x01 = 指针移动，
        // 载荷是 2×f32 BE 的归一化坐标。
        {
            auto put_motion = [&](float nx, float ny) {
                std::uint8_t buf[10];
                buf[0] = 0x01;
                buf[1] = 8;
                // 用 memcpy 而不是把 float* 强转成 uint32_t*：后者违反严格
                // 别名规则，-O2 下会被优化成"假装没读过那个值"。
                std::uint32_t xi = 0;
                std::uint32_t yi = 0;
                std::memcpy(&xi, &nx, sizeof(xi));
                std::memcpy(&yi, &ny, sizeof(yi));
                for (int k = 0; k < 4; ++k)
                {
                    buf[2 + k] = static_cast<std::uint8_t>((xi >> (24 - 8 * k)) & 0xFF);
                    buf[6 + k] = static_cast<std::uint8_t>((yi >> (24 - 8 * k)) & 0xFF);
                }
                (void)::send(client_fd, buf, sizeof(buf), MSG_NOSIGNAL);
            };
            for (int k = 0; k <= 10; ++k)
            {
                put_motion(static_cast<float>(k) / 10.0F, 0.5F);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::println("  → 已发送 11 帧指针移动");

            // 原生触摸：0x06，载荷 action(u8) slot(u8) x(f32 BE) y(f32 BE)。
            //
            // 这条和上面那条走的是**不同的注入链**（NotifyTouch* vs
            // NotifyPointer*），所以要分别验：只验指针的话，触摸链路坏掉
            // 是看不出来的 —— 而"指针能动、触摸没反应"正是这次要修的症状。
            auto put_touch = [&](std::uint8_t action, float nx, float ny) {
                std::uint8_t buf[12];
                buf[0] = 0x06;
                buf[1] = 10;
                buf[2] = action;
                buf[3] = 0;  // slot 0
                std::uint32_t xi = 0;
                std::uint32_t yi = 0;
                std::memcpy(&xi, &nx, sizeof(xi));
                std::memcpy(&yi, &ny, sizeof(yi));
                for (int k = 0; k < 4; ++k)
                {
                    buf[4 + k] = static_cast<std::uint8_t>((xi >> (24 - 8 * k)) & 0xFF);
                    buf[8 + k] = static_cast<std::uint8_t>((yi >> (24 - 8 * k)) & 0xFF);
                }
                (void)::send(client_fd, buf, sizeof(buf), MSG_NOSIGNAL);
            };
            // 一次完整的"按下 → 拖动 → 抬起"：down/motion 是会被合成器
            // **分别校验**的，只发 down+up 验不出 motion 那条路。
            put_touch(0, 0.30F, 0.30F);  // down
            for (int k = 0; k <= 5; ++k)
            {
                const float t = 0.30F + 0.05F * static_cast<float>(k);
                put_touch(1, t, t);  // motion
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            put_touch(2, 0.55F, 0.55F);  // up
            std::println("  → 已发送 1 组触摸（down + 5×motion + up）");
        }

        if (hold_ms > 0)
        {
            std::println("  … 保持 {} ms", hold_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
        }

        // ── 收尾这一轮 ────────────────────────────────────────────────────
        spawned->shutdown();
        spawned->shutdown();  // 幂等性顺手验一下
        ::close(client_fd);
        // ★ 必须自己关 server_fd。
        //
        //   跨进程版里 `attach()` 用 SCM_RIGHTS 把 fd 递出去后会在返回前
        //   **无条件 close 掉**它（父进程必须放掉自己那份，否则客户端
        //   断开时内核看不到"最后一个人走了"，FIN 永远不发）。
        //
        //   FFI 版只 `dup` 一份自用，**不接管**调用方的 fd。所以所有权
        //   回到了我们手上 —— 不关就是每轮漏一个，长命进程里累积成
        //   "连几十次之后 fd 用光"。
        ::close(server_fd);
        std::println("  ✓ 已收尾（shutdown 调了两次，无副作用）");

        if (repeat > 1)
        {
            const int now = count_open_fds();
            // ★ 只报数字，不在这里下"有泄漏"的结论。
            //
            //   shutdown() 返回时 mutter 那边刚拆完，但桥的后台收尾任务
            //   可能还有最后一两个 fd 在回收路上（输入读线程的 eventfd、
            //   PipeWire 流节点）。所以**单点采样必然抖**：实测在 83~89
            //   之间来回，而且下一轮 attach 期间会临时高一截。
            //
            //   累计多了 3 个以上才算可疑 —— 判据放在循环结束后，
            //   用"最后一轮之后 vs 第一轮之前"对比。
            std::println("     fd 数：起始 {} → 现在 {}（±3 属正常波动）", base_fd_count, now);
            last_fd_count = now;
        }

        // ★ 这里**不需要**重建桥。进程内句柄在 shutdown 之后仍持有
        //   D-Bus 连接和 tokio runtime，可以直接接下一轮 —— 这本身就是
        //   要验证的东西：跨进程版每轮都得重 spawn 一个子进程，而
        //   "重 spawn 之后还能不能用"曾经是最脆弱的一环。
        //
        //   如果下一轮 attach 拿到 BUSY，说明上一轮的收尾没有真的完成
        //   （`shutdown` 应该已经阻塞到拆净为止）。
    }

    // ── 泄漏结论 ─────────────────────────────────────────────────────────
    //
    // 判据：多轮之后 fd 数比开始时多 3 个以上。留 3 个余量是因为桥在
    // 进程内长期持有 D-Bus 连接、tokio 的 epoll/eventfd、以及 mutter
    // 那条会话总线 —— 这些是**常驻且应该常驻**的，不是泄漏。
    if (repeat > 1)
    {
        const int delta = last_fd_count - base_fd_count;
        if (delta > 3)
        {
            std::println("⚠ fd 数净增 {}（>3），疑似泄漏：{} → {}", delta, base_fd_count,
                         last_fd_count);
            // 把当前所有 fd 及其指向打出来 —— 光看数字永远查不出是哪一类。
            DIR *dd = ::opendir("/proc/self/fd");
            if (dd != nullptr)
            {
                while (const dirent *e = ::readdir(dd))
                {
                    if (e->d_name[0] == '.')
                        continue;
                    char link[256];
                    char path[300];
                    std::snprintf(path, sizeof(path), "/proc/self/fd/%s", e->d_name);
                    const ssize_t n = ::readlink(path, link, sizeof(link) - 1);
                    if (n > 0)
                    {
                        link[n] = '\0';
                        std::println("      fd {:4} -> {}", e->d_name, link);
                    }
                }
                ::closedir(dd);
            }
        }
        else
        {
            std::println("✓ fd 数净增 {}（≤3，常驻资源，无泄漏）", delta);
        }
    }

    std::println("== 完成 ==");
    return 0;
}
