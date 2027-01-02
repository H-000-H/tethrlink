#include <csignal>

#include <cstdio>
#include <iostream>
#include <string>
#include <unistd.h>

#include "app/control.hh"
#include "app/control_main.hh"
#include "app/server_backend.hh"
#include "core/config.hh"
#include "core/settings.hh"

#ifndef _WIN32
#include "platform/linux/gnome_lock_screen.hh"
#include "platform/linux/sleep_inhibitor.hh"
#endif

namespace tethrlink::app
{
    namespace
    {

        // SIGTERM / SIGINT：**必须走正常收摊**，不能立刻死。
        // 这是 mutter 抑制计数泄漏的根因。直接 `kill` 进程时：
        // · RemoteDesktop / ScreenCast 会话没有 Stop，mutter 那边的 inhibit
        // 计数不会减（对象随连接销毁，但计数在某些版本里是独立的）；
        // · 虚拟屏、虚拟声卡、面板 120Hz 全都留在系统里。
        // 后果比"少了几个清理"严重得多：一旦 inhibit 泄漏，**之后任何投屏都建
        // 不了会话** —— 连项目自带的 rd_probe 都会收到
        // "Session creation inhibited"，只能注销重登才能恢复。实测踩过一次。
        // 这里只做一件异步信号安全的事：关掉 stdin 让 getline 返回 EOF，
        // Control::run 的循环自然退出 → 析构 → ServerCore::stop() 正常拆会话。
        // 不在这里碰任何锁、内存分配或日志。
        volatile std::sig_atomic_t g_term_signal = 0;

        void on_term_signal(int)
        {
            g_term_signal = 1;
            (void)::close(STDIN_FILENO);
        }

    }  // namespace

    auto run_control_service() -> int
    {
        /**
     * SIGPIPE：界面先死时往 stdout 写会触发，默认动作是杀进程。
     * 那种情况下我们要走正常的收摊路径（点屏、释放设备），
     * 所以忽略信号，让写操作返回错误由代码处理。
     */
        std::signal(SIGPIPE, SIG_IGN);
        /** Ctrl-C / kill 默认会立刻结束进程，让会话留在 mutter 里 —— 见上面注释。 */
        std::signal(SIGTERM, on_term_signal);
        std::signal(SIGINT, on_term_signal);

        config::ServerConfig cfg;
        const auto raw = settings::RawSettings::load();
        bool codec_downgraded = false;
        config::apply_settings(raw, cfg, &codec_downgraded);

        // 从阶段 5 起挂的是**真正的会话层**，不再是 IdleBackend。
        // 曾经的 IdleBackend 只回答 start/stop 而不推流，界面会显示
        // "运行中"但永远连不上 —— 那种"假成功"比启动失败更难查。
        ServerBackend backend{cfg};
        control::Control ctl{backend, cfg};
        ctl.set_sink([](const std::string &line) {
            std::cout << line << '\n';
            std::cout.flush();
        });
        // 会话层的日志走同一个出口。必须在 Control 构造之后、
        // 任何 start 之前设好，否则启动瞬间的几条会丢。
        backend.set_log_sink([&ctl](const std::string &line) { ctl.push_log(line); });

        // 启动时的两条提示都排在 ready 之后发（Control 负责延迟）。
        // 界面要先靠 ready 初始化控件，在它之前的任何事件都会被丢掉。
        std::string notice;
        if (codec_downgraded)
        {
            notice = "设置里选了 H.265，但本机没有可用的 HEVC 编码器"
                     "（nvh265enc / vah265enc 均不可用）→ 本次回退 H.264";
        }
        if (config::fps_was_rejected(raw))
        {
            if (!notice.empty())
                notice += "；";
            notice += "设置里的帧率不在可选挡位内，已回退到默认值";
        }
#ifndef _WIN32
        // GNOME Wayland 锁屏时 Mutter 会禁止创建 ScreenCast/RemoteDesktop 会话
        // （Session creation inhibited）。启动即幂等安装并启用锁屏远程访问扩展，
        // 避免用户锁屏后才发现连不上。
        const auto lock_ext = platform::ensure_gnome_locked_remote_desktop();
        if (lock_ext.gnome_desktop && (lock_ext.installed || lock_ext.new_enabled || !lock_ext.loaded
                                       || lock_ext.user_extensions_disabled))
        {
            if (!notice.empty())
                notice += "；";
            notice += lock_ext.detail;
        }
#endif
        ctl.set_deferred_notice(std::move(notice));

#ifndef _WIN32
        // 常驻控制服务运行期间只阻止主机挂起（允许息屏/锁屏）：
        // 否则空闲 30 分钟后主机会自动 suspend，网络断开后平板再也连不上。
        // 息屏本身允许发生，客户端接入时由 wake_display() 点亮屏幕。
        platform::service_keep_awake_acquire([&ctl](const std::string &line) { ctl.push_log(line); });
#endif
        const int rc = ctl.run();
#ifndef _WIN32
        platform::service_keep_awake_release();
#endif
        // ctl 在 backend 之后声明，栈退出会先析构 ctl；先摘掉回调，避免 ~backend() 收尾打日志用到死引用。
        backend.set_log_sink({});
        return rc;
    }

}  // namespace tethrlink::app
