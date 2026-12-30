#include "core/display_detect.hh"
#include "core/unique_fd.hh"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <gio/gio.h>

namespace tethrlink::display
{
    namespace
    {

        constexpr const char *kService = "org.gnome.Mutter.DisplayConfig";
        constexpr const char *kPath = "/org/gnome/Mutter/DisplayConfig";
        constexpr const char *kIface = "org.gnome.Mutter.DisplayConfig";

        struct VariantUnref
        {
            void operator()(GVariant *v) const noexcept
            {
                if (v != nullptr)
                    g_variant_unref(v);
            }
        };
        using VariantPtr = std::unique_ptr<GVariant, VariantUnref>;

        /** 调 GetCurrentState。失败返回空。 */
        auto current_state() -> VariantPtr
        {
            GError *err = nullptr;
            GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
            if (conn == nullptr)
            {
                if (err != nullptr)
                    g_error_free(err);
                return {};
            }

            GVariant *reply = g_dbus_connection_call_sync(
                conn, kService, kPath, kIface, "GetCurrentState", nullptr, nullptr,
                G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);

            /**
     * g_bus_get_sync 返回的是单例连接，不在这里 unref —— 它是进程级的，
     * unref 掉之后下次拿到的是同一个对象但引用计数已错。
     */
            if (reply == nullptr)
            {
                if (err != nullptr)
                    g_error_free(err);
            }
            return VariantPtr{reply};
        }

        /** 从 monitor 的属性表里取 is-current。 */
        auto mode_is_current(GVariant *mode_props) -> bool
        {
            if (mode_props == nullptr)
                return false;
            GVariant *value =
                g_variant_lookup_value(mode_props, "is-current", G_VARIANT_TYPE_BOOLEAN);
            if (value == nullptr)
                return false;
            VariantPtr guard{value};
            return g_variant_get_boolean(value) != FALSE;
        }

    }  // namespace

    auto detect_primary_resolution() -> std::optional<std::pair<int, int>>
    {
        VariantPtr state = current_state();
        if (!state)
            return std::nullopt;

        guint32 serial = 0;
        GVariant *monitors = nullptr;
        GVariant *logical = nullptr;
        GVariant *props = nullptr;
        g_variant_get(state.get(), "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                      &serial, &monitors, &logical, &props);
        VariantPtr mon_guard{monitors};
        VariantPtr log_guard{logical};
        VariantPtr props_guard{props};

        // 先找出主逻辑显示器对应的 connector。
        const gsize n_log = g_variant_n_children(logical);
        for (gsize i = 0; i < n_log; ++i)
        {
            GVariant *lm = g_variant_get_child_value(logical, i);
            VariantPtr lm_guard{lm};

            std::int32_t x = 0;
            std::int32_t y = 0;
            double scale = 1.0;
            guint32 transform = 0;
            gboolean primary = FALSE;
            GVariant *lm_mons = nullptr;
            GVariant *lm_props = nullptr;
            g_variant_get(lm, "(iidub@a(ssss)@a{sv})", &x, &y, &scale, &transform, &primary,
                          &lm_mons, &lm_props);
            VariantPtr lm_mons_guard{lm_mons};
            VariantPtr lm_props_guard{lm_props};

            if (primary == FALSE || g_variant_n_children(lm_mons) == 0)
                continue;

            // 逻辑显示器可能包含多台物理屏（镜像）。取第一台的 connector。
            GVariant *first = g_variant_get_child_value(lm_mons, 0);
            VariantPtr first_guard{first};
            const char *connector = nullptr;
            g_variant_get(first, "(&s&s&s&s)", &connector, nullptr, nullptr, nullptr);
            if (connector == nullptr)
                continue;

            // 再去物理显示器列表里找同名 connector，读它当前生效的模式。
            const std::string want{connector};
            const gsize n_mon = g_variant_n_children(monitors);
            for (gsize j = 0; j < n_mon; ++j)
            {
                GVariant *mon = g_variant_get_child_value(monitors, j);
                VariantPtr mon_g{mon};

                GVariant *meta = nullptr;
                GVariant *modes = nullptr;
                GVariant *mon_props = nullptr;
                g_variant_get(mon, "(@(ssss)@a(siiddada{sv})@a{sv})", &meta, &modes, &mon_props);
                VariantPtr meta_g{meta};
                VariantPtr modes_g{modes};
                VariantPtr mon_props_g{mon_props};

                const char *mon_connector = nullptr;
                g_variant_get(meta, "(&s&s&s&s)", &mon_connector, nullptr, nullptr, nullptr);
                if (mon_connector == nullptr || want != mon_connector)
                    continue;

                const gsize n_modes = g_variant_n_children(modes);
                for (gsize k = 0; k < n_modes; ++k)
                {
                    GVariant *mode = g_variant_get_child_value(modes, k);
                    VariantPtr mode_g{mode};

                    const char *id = nullptr;
                    std::int32_t w = 0;
                    std::int32_t h = 0;
                    double hz = 0.0;
                    double pref_scale = 0.0;
                    GVariant *scales = nullptr;
                    GVariant *mode_props = nullptr;
                    g_variant_get(mode, "(&siidd@ad@a{sv})", &id, &w, &h, &hz, &pref_scale, &scales,
                                  &mode_props);
                    VariantPtr scales_g{scales};
                    VariantPtr mode_props_g{mode_props};

                    if (mode_is_current(mode_props))
                        return std::make_pair(static_cast<int>(w), static_cast<int>(h));
                }
            }
        }
        return std::nullopt;
    }

    auto detect_primary_connector() -> std::optional<std::string>
    {
        VariantPtr state = current_state();
        if (!state)
            return std::nullopt;

        guint32 serial = 0;
        GVariant *monitors = nullptr;
        GVariant *logical = nullptr;
        GVariant *props = nullptr;
        g_variant_get(state.get(), "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                      &serial, &monitors, &logical, &props);
        VariantPtr mon_guard{monitors};
        VariantPtr log_guard{logical};
        VariantPtr props_guard{props};

        const gsize n_log = g_variant_n_children(logical);
        for (gsize i = 0; i < n_log; ++i)
        {
            GVariant *lm = g_variant_get_child_value(logical, i);
            VariantPtr lm_guard{lm};

            std::int32_t x = 0;
            std::int32_t y = 0;
            double scale = 1.0;
            guint32 transform = 0;
            gboolean primary = FALSE;
            GVariant *lm_mons = nullptr;
            GVariant *lm_props = nullptr;
            g_variant_get(lm, "(iidub@a(ssss)@a{sv})", &x, &y, &scale, &transform, &primary,
                          &lm_mons, &lm_props);
            VariantPtr lm_mons_guard{lm_mons};
            VariantPtr lm_props_guard{lm_props};

            if (primary == FALSE || g_variant_n_children(lm_mons) == 0)
                continue;
            GVariant *first = g_variant_get_child_value(lm_mons, 0);
            VariantPtr first_guard{first};
            const char *connector = nullptr;
            g_variant_get(first, "(&s&s&s&s)", &connector, nullptr, nullptr, nullptr);
            if (connector != nullptr)
                return std::string{connector};
        }
        return std::nullopt;
    }

    auto session_type() -> std::string
    {
        const char *wl = std::getenv("WAYLAND_DISPLAY");
        if (wl != nullptr && wl[0] != '\0')
            return "wayland";
        const char *xdg = std::getenv("XDG_SESSION_TYPE");
        if (xdg != nullptr)
        {
            std::string t{xdg};
            for (auto &ch : t)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (t == "wayland")
                return "wayland";
        }
        return "x11";
    }

    auto describe_port_holder(std::uint16_t port) -> std::string
    {
        // 用 ss 而不是解析 /proc/net/tcp：后者只给 inode，还要自己反查到 pid，
        // 而 ss 已经把这一步做完了。
        const std::string cmd = "ss -tlnp 'sport = :" + std::to_string(port) + "' 2>/dev/null";
        std::FILE *pipe = ::popen(cmd.c_str(), "r");
        if (pipe == nullptr)
            return {};

        std::string line;
        char buf[512];
        std::string matched;
        while (std::fgets(buf, sizeof(buf), pipe) != nullptr)
        {
            std::string cur{buf};
            if (cur.find(":" + std::to_string(port)) != std::string::npos)
            {
                matched = cur;
                break;
            }
        }
        ::pclose(pipe);

        if (matched.empty())
            return {};
        // 输出形如：users:(("python3",pid=526164,fd=4))
        const auto users = matched.find("users:((\"");
        if (users == std::string::npos)
            return {};
        const auto name_start = users + 9;
        const auto name_end = matched.find('"', name_start);
        if (name_end == std::string::npos)
            return {};
        const std::string name = matched.substr(name_start, name_end - name_start);

        const auto pid_key = matched.find("pid=", name_end);
        if (pid_key == std::string::npos)
            return name;
        const auto pid_start = pid_key + 4;
        auto pid_end = pid_start;
        while (pid_end < matched.size()
               && std::isdigit(static_cast<unsigned char>(matched[pid_end])))
        {
            ++pid_end;
        }
        const std::string pid = matched.substr(pid_start, pid_end - pid_start);

        // 读 /proc/<pid>/cmdline 补上完整命令行，日志里更容易认人。
        std::string result = name + " pid=" + pid;
        const std::string cmdline_path = "/proc/" + pid + "/cmdline";
        if (std::FILE *f = std::fopen(cmdline_path.c_str(), "rb"))
        {
            std::string raw;
            char cbuf[1024];
            const std::size_t n = std::fread(cbuf, 1, sizeof(cbuf), f);
            std::fclose(f);
            raw.assign(cbuf, n);
            // cmdline 用 \0 分隔参数。
            for (auto &c : raw)
                if (c == '\0')
                    c = ' ';
            while (!raw.empty() && raw.back() == ' ')
                raw.pop_back();
            // 太长就截断，日志里够认人即可。
            if (raw.size() > 160)
                raw = raw.substr(0, 157) + "…";
            if (!raw.empty())
                result += " `" + raw + "`";
        }
        return result;
    }

    auto PortInUse::message() const -> std::string
    {
        std::string out = "端口 " + std::to_string(port_) + " 已被占用";
        if (!holder_.empty())
            out += "（" + holder_ + "）";
        // 真正占端口的往往不是界面（tethrlink-server），而是它拉起的后端
        // `tethrlink-core control`：只提示杀界面会让人 pkill 完仍然起不来。
        out += "，请先结束上一个 TethrLink 实例";
        if (holder_.find("tethrlink-core") != std::string::npos)
            out += "（pkill -f tethrlink-core）";
        else
            out += "（pkill -f tethrlink-server）";
        return out;
    }

    auto bind_server_socket(std::uint16_t preferred_port) -> Result<int>
    {
        UniqueFd fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
        if (!fd.valid())
        {
            // Result 而不是异常：这是"端口/环境不可用"，属于可预期的失败，
            // 调用方（ServerCore::start）需要把原因写进 UI 错误并退出，
            // 不是异常控制流。保留 PortInUse 只是为构造统一的 message。
            return pse::err(io_error(PortInUse(preferred_port, "无法创建 socket").message()));
        }

        // SO_REUSEADDR 让重启能接管 TIME_WAIT 状态的端口。这对"刚崩过要重启"
        // 是必须的；它不会让两个活的监听者共享同一端口。
        int one = 1;
        ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(preferred_port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);  // 0.0.0.0：USB / Wi-Fi 都要能连

        if (::bind(fd.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            const std::string holder = describe_port_holder(preferred_port);
            return pse::err(io_error(PortInUse(preferred_port, holder).message()));
        }
        if (::listen(fd.get(), 5) != 0)
            return pse::err(io_error(PortInUse(preferred_port, "listen 失败").message()));
        // 所有权交给调用方（ServerCore 的 listen_fd_）。
        return pse::ok(fd.release());
    }

    auto resolve_resolution(int requested_w, int requested_h) -> std::pair<int, int>
    {
        if (requested_w > 0 && requested_h > 0)
            return {requested_w, requested_h};
        if (auto detected = detect_primary_resolution(); detected.has_value())
            return *detected;
        return {kFallbackWidth, kFallbackHeight};
    }

}  // namespace tethrlink::display
