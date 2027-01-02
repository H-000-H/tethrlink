#pragma once

#include <gio/gio.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace tethrlink::platform
{
    /**
 * Linux 阻止主机休眠/息屏。
 *
 * 投屏过程中主机一旦因空闲进入挂起或息屏锁屏，平板侧发来的触控/鼠标
 * 无法把系统从 suspend 唤醒；即使只是息屏，注入输入也未必能点亮屏幕。
 * 因此在会话建立期间同时申请：
 *   · systemd-logind `Inhibit("sleep"/"idle", ...)`（返回的 fd 保持打开即生效）
 *   · GNOME SessionManager `Inhibit(flags=4|8)`（阻止挂起 + 标记空闲）
 * 会话结束析构时自动释放（关闭 fd + Uninhibit），不留残留抑制。
 *
 * 注意：logind 在**系统总线**（G_BUS_TYPE_SYSTEM）上，GNOME SessionManager 在
 * 会话总线上 —— 两者必须分别建连接，用会话总线去调 logind 只会得到
 * ServiceUnknown，等于没有抑制。
 */
    class SleepInhibitor
    {
    public:
        SleepInhibitor() = default;
        ~SleepInhibitor();

        SleepInhibitor(const SleepInhibitor &) = delete;
        auto operator=(const SleepInhibitor &) -> SleepInhibitor & = delete;

        /**
     * 投屏会话期间使用：阻止主机挂起 + 阻止空闲息屏（保持画面常亮）。
     * 任意一个接口成功即返回 true；失败会通过 log 给出原因。
     */
        auto acquire(std::function<void(const std::string &)> log = {}) -> bool;

        /**
     * 常驻控制服务使用：只阻止主机挂起（logind sleep block），
     * 允许主机息屏与锁屏，保证息屏后平板仍可连上。
     */
        auto acquire_sleep_only(std::function<void(const std::string &)> log = {}) -> bool;

        void release() noexcept;

        [[nodiscard]] auto active() const noexcept -> bool
        {
            return !fds_.empty() || !cookies_.empty();
        }

    private:
        auto acquire_mode(bool block_idle, const std::function<void(const std::string &)> &log)
            -> bool;

        GDBusConnection *system_conn_ = nullptr;  // logind：系统总线
        GDBusConnection *session_conn_ = nullptr; // GNOME SessionManager：会话总线
        std::vector<int> fds_;
        std::vector<std::uint32_t> cookies_;
    };

    /**
 * 常驻控制服务（tethrlink-core control）启动即申请、退出即释放的防挂起抑制。
 * 只阻止 sleep（允许息屏/锁屏），与 Windows 服务的 ES_SYSTEM_REQUIRED 对齐：
 * 否则主机空闲 30 分钟后自动 suspend，网络断开后平板再也连不上。
 */
    auto service_keep_awake_acquire(std::function<void(const std::string &)> log = {}) -> bool;
    void service_keep_awake_release() noexcept;

    /**
 * 客户端主动请求“睡眠”前调用：立即释放常驻抑制，让本次挂起能真正执行，
 * 并在 seconds 秒后自动重新申请（若系统已挂起，该计时会在恢复后到期）。
 */
    void service_keep_awake_pause(int seconds) noexcept;

}  // namespace tethrlink::platform
