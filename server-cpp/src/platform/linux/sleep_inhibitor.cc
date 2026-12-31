#include "platform/linux/sleep_inhibitor.hh"

#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <string>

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
    }  // namespace

    SleepInhibitor::~SleepInhibitor()
    {
        release();
    }

    auto SleepInhibitor::acquire(std::function<void(const std::string &)> log) -> bool
    {
        release();

        GError *err = nullptr;
        conn_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (conn_ == nullptr)
        {
            if (log)
                log(take_gerror(err, "未能连接会话总线，无法阻止主机休眠/息屏"));
            return false;
        }

        std::string first_error;
        for (const char *what : {"sleep", "idle"})
        {
            std::string detail;
            const int fd = inhibit_logind(conn_, what, detail);
            if (fd >= 0)
                fds_.push_back(fd);
            else if (first_error.empty())
                first_error = detail;
        }

        std::uint32_t cookie = 0;
        std::string gnome_detail;
        if (inhibit_gnome(conn_, cookie, gnome_detail))
            cookies_.push_back(cookie);
        else if (first_error.empty())
            first_error = gnome_detail;

        if (fds_.empty() && cookies_.empty())
        {
            if (log)
                log("未能阻止主机休眠/息屏（投屏期间主机可能自动休眠）："
                    + (first_error.empty() ? std::string("无可用接口") : first_error));
            return false;
        }
        if (log)
            log("已阻止主机休眠/息屏（投屏期间保持唤醒）");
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

        if (conn_ != nullptr && !cookies_.empty())
        {
            for (const std::uint32_t cookie : cookies_)
            {
                GError *err = nullptr;
                GVariant *reply = g_dbus_connection_call_sync(
                    conn_, kGnomeBus, kGnomePath, kGnomeIface, "Uninhibit",
                    g_variant_new("(u)", cookie), nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
                    &err);
                if (reply != nullptr)
                    g_variant_unref(reply);
                if (err != nullptr)
                    g_error_free(err);
            }
        }
        cookies_.clear();

        if (conn_ != nullptr)
        {
            g_object_unref(conn_);
            conn_ = nullptr;
        }
    }

}  // namespace tethrlink::platform
