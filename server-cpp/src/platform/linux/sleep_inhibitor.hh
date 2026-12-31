#pragma once

#include <gio/gio.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace tethrlink::platform
{
    /**
 * Linux 会话期间阻止主机休眠/息屏。
 *
 * 投屏过程中主机一旦因空闲进入挂起或息屏锁屏，平板侧发来的触控/鼠标
 * 无法把系统从 suspend 唤醒；即使只是息屏，注入输入也未必能点亮屏幕。
 * 因此在会话建立期间同时申请：
 *   · systemd-logind `Inhibit("sleep"/"idle", ...)`（返回的 fd 保持打开即生效）
 *   · GNOME SessionManager `Inhibit(flags=4|8)`（阻止挂起 + 标记空闲）
 * 会话结束析构时自动释放（关闭 fd + Uninhibit），不留残留抑制。
 */
    class SleepInhibitor
    {
    public:
        SleepInhibitor() = default;
        ~SleepInhibitor();

        SleepInhibitor(const SleepInhibitor &) = delete;
        auto operator=(const SleepInhibitor &) -> SleepInhibitor & = delete;

        /**
     * 申请抑制器。任意一个接口成功即返回 true；失败会通过 log 给出原因。
     */
        auto acquire(std::function<void(const std::string &)> log = {}) -> bool;

        void release() noexcept;

        [[nodiscard]] auto active() const noexcept -> bool
        {
            return !fds_.empty() || !cookies_.empty();
        }

    private:
        GDBusConnection *conn_ = nullptr;
        std::vector<int> fds_;
        std::vector<std::uint32_t> cookies_;
    };

}  // namespace tethrlink::platform
