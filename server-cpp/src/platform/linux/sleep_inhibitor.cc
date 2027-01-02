#include "platform/linux/sleep_inhibitor.hh"

#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace tethrlink::platform
{
    namespace
    {
        constexpr const char *kLogindBus = "org.freedesktop.login1";
        constexpr const char *kLogindPath = "/org/freedesktop/login1";
        constexpr const char *kLogindIface = "org.freedesktop.login1.Manager";

        constexpr const char *kGnomeBus = "org.gnome.SessionManager";
        constexpr const char *kGnomePath = "/org/gnome/SessionManager";
        constexpr const char *kGnomeIface = "org.gnome.SessionManager";

        auto take_gerror(GError *err, const std::string &what) -> std::string
        {
            std::string msg = what;
            if (err != nullptr)
            {
                msg += "：";
                msg += err->message;
                g_error_free(err);
            }
            return msg;
        }

        /** 调 login1 Inhibit 并取回持有的抑制器 fd，失败返回 -1。 */
        auto inhibit_logind(GDBusConnection *conn, const char *what, std::string &detail) -> int
        {
            GError *err = nullptr;
            GUnixFDList *out_fds = nullptr;
            GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(
                conn, kLogindBus, kLogindPath, kLogindIface, "Inhibit",
                g_variant_new("(ssss)", what, "TethrLink", "正在投屏，保持主机唤醒", "block"),
                G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &out_fds, nullptr,
                &err);
            if (reply == nullptr)
            {
                detail = take_gerror(err, std::string("logind Inhibit(") + what + ")");
                if (out_fds != nullptr)
                    g_object_unref(out_fds);
                return -1;
            }
            gint32 handle = -1;
            g_variant_get(reply, "(h)", &handle);
            int fd = -1;
            if (out_fds != nullptr && handle >= 0)
            {
                GError *fd_err = nullptr;
                fd = g_unix_fd_list_get(out_fds, handle, &fd_err);
                if (fd < 0)
                    detail = take_gerror(fd_err, "logind 抑制器 fd");
            }
            g_variant_unref(reply);
            if (out_fds != nullptr)
                g_object_unref(out_fds);
            return fd;
        }

        /** 调 GNOME SessionManager Inhibit，flags: 4=阻止挂起，8=阻止空闲（息屏/锁屏）。 */
        auto inhibit_gnome(GDBusConnection *conn, std::uint32_t &cookie, std::string &detail)
            -> bool
        {
            GError *err = nullptr;
            GVariant *reply = g_dbus_connection_call_sync(
                conn, kGnomeBus, kGnomePath, kGnomeIface, "Inhibit",
                g_variant_new("(susu)", "org.tethrlink.server", 0u, "正在投屏，保持主机唤醒", 12u),
                G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
            if (reply == nullptr)
            {
                detail = take_gerror(err, "GNOME SessionManager.Inhibit");
                return false;
            }
            g_variant_get(reply, "(u)", &cookie);
            g_variant_unref(reply);
            return true;
        }

        /** 常驻防挂起抑制的共享槽位：故意不析构静态对象，避免 detached 线程访问已销毁互斥量。 */
        auto service_mutex() -> std::mutex &
        {
            static std::mutex *m = new std::mutex();
            return *m;
        }

        auto service_slot() -> std::shared_ptr<SleepInhibitor> &
        {
            static std::shared_ptr<SleepInhibitor> *slot = new std::shared_ptr<SleepInhibitor>();
            return *slot;
        }
    }  // namespace

    SleepInhibitor::~SleepInhibitor()
    {
        release();
    }

    auto SleepInhibitor::acquire(std::function<void(const std::string &)> log) -> bool
    {
        return acquire_mode(true, log);
    }

    auto SleepInhibitor::acquire_sleep_only(std::function<void(const std::string &)> log) -> bool
    {
        return acquire_mode(false, log);
    }

    auto SleepInhibitor::acquire_mode(bool block_idle,
                                      const std::function<void(const std::string &)> &log) -> bool
    {
        release();

        std::string first_error;

        // logind 在系统总线上（之前误用会话总线，必然 ServiceUnknown）。
        GError *sys_err = nullptr;
        system_conn_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &sys_err);
        if (system_conn_ == nullptr)
        {
            first_error = take_gerror(sys_err, "未能连接系统总线，无法调用 logind 阻止休眠");
        }
        else
        {
            const char *whats[] = {"sleep", "idle"};
            const int count = block_idle ? 2 : 1;
            for (int i = 0; i < count; ++i)
            {
                std::string detail;
                const int fd = inhibit_logind(system_conn_, whats[i], detail);
                if (fd >= 0)
                    fds_.push_back(fd);
                else if (first_error.empty())
                    first_error = detail;
            }
        }

        if (block_idle)
        {
            GError *sess_err = nullptr;
            session_conn_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &sess_err);
            if (session_conn_ == nullptr)
            {
                if (first_error.empty())
                    first_error = take_gerror(sess_err, "未能连接会话总线，无法阻止 GNOME 空闲");
            }
            else
            {
                std::uint32_t cookie = 0;
                std::string gnome_detail;
                if (inhibit_gnome(session_conn_, cookie, gnome_detail))
                    cookies_.push_back(cookie);
                else if (first_error.empty())
                    first_error = gnome_detail;
            }
        }

        if (fds_.empty() && cookies_.empty())
        {
            if (log)
            {
                log((block_idle ? "未能阻止主机休眠/息屏（投屏期间主机可能自动休眠）："
                                : "未能阻止主机挂起（息屏后主机可能自动休眠导致无法连接）：")
                    + (first_error.empty() ? std::string("无可用接口") : first_error));
            }
            return false;
        }
        if (log)
        {
            log(block_idle ? "已阻止主机休眠/息屏（投屏期间保持唤醒）"
                           : "已阻止主机挂起（允许息屏/锁屏，息屏后仍可远程连接）");
        }
        return true;
    }

    void SleepInhibitor::release() noexcept
    {
        for (const int fd : fds_)
        {
            if (fd >= 0)
                ::close(fd);
        }
        fds_.clear();

        if (session_conn_ != nullptr && !cookies_.empty())
        {
            for (const std::uint32_t cookie : cookies_)
            {
                GError *err = nullptr;
                GVariant *reply = g_dbus_connection_call_sync(
                    session_conn_, kGnomeBus, kGnomePath, kGnomeIface, "Uninhibit",
                    g_variant_new("(u)", cookie), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
                    &err);
                if (reply != nullptr)
                    g_variant_unref(reply);
                if (err != nullptr)
                    g_error_free(err);
            }
        }
        cookies_.clear();

        if (session_conn_ != nullptr)
        {
            g_object_unref(session_conn_);
            session_conn_ = nullptr;
        }
        if (system_conn_ != nullptr)
        {
            g_object_unref(system_conn_);
            system_conn_ = nullptr;
        }
    }

    auto service_keep_awake_acquire(std::function<void(const std::string &)> log) -> bool
    {
        std::lock_guard<std::mutex> lock(service_mutex());
        auto &slot = service_slot();
        if (!slot)
            slot = std::make_shared<SleepInhibitor>();
        if (slot->active())
            return true;
        return slot->acquire_sleep_only(std::move(log));
    }

    void service_keep_awake_release() noexcept
    {
        std::shared_ptr<SleepInhibitor> old;
        {
            std::lock_guard<std::mutex> lock(service_mutex());
            old = std::move(service_slot());
        }
        if (old)
            old->release();
    }

    void service_keep_awake_pause(int seconds) noexcept
    {
        if (seconds < 0)
            seconds = 0;
        service_keep_awake_release();
        std::thread([seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            (void)service_keep_awake_acquire();
        }).detach();
    }

}  // namespace tethrlink::platform
