#include "platform/linux/gnome_lock_screen.hh"

#include <gio/gio.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

namespace tethrlink::platform
{
    namespace
    {
        constexpr const char *kUuid = "allowlockedremotedesktop@kamens.us";

        // 与上游 jikamens/allow-locked-remote-desktop (GPL-2.0-or-later) 等价的最小实现：
        // 把 Mutter 的 remote access controller 的 inhibit_remote_access 置为空函数，
        // 使 GNOME Shell 锁屏时不再禁止创建 ScreenCast / RemoteDesktop 会话。
        constexpr std::string_view kMetadata = R"JSON({
 "name": "Allow Locked Remote Desktop",
 "description": "Allow remote desktop connections when the screen is locked (bundled by TethrLink)",
 "version": 5100,
 "uuid": "allowlockedremotedesktop@kamens.us",
 "shell-version": ["45", "46", "47", "48", "49", "50", "51"],
 "session-modes": ["user", "unlock-dialog"],
 "url": "https://github.com/jikamens/allow-locked-remote-desktop/"
}
)JSON";

        constexpr std::string_view kExtensionJs = R"JS(/* extension.js
 *
 * Bundled with TethrLink; based on Allow Locked Remote Desktop by
 * Jonathan Kamens (GPL-2.0-or-later).
 */
export default class Extension {
    constructor() {}

    enable() {
        if (this.orig) return;
        this.orig =
            global.backend.get_remote_access_controller().inhibit_remote_access;
        global.backend.get_remote_access_controller().inhibit_remote_access =
            () => {};
        console.log(
            "Remote desktop connections while screen is locked are now ENABLED",
        );
    }

    disable() {
        if (!this.orig) return;
        global.backend.get_remote_access_controller().inhibit_remote_access =
            this.orig;
        this.orig = null;
        console.log(
            "Remote desktop connections while screen is locked are now DISABLED",
        );
    }
}
)JS";

        [[nodiscard]] auto session_bus() -> GDBusConnection *
        {
            GError *err = nullptr;
            GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
            if (err != nullptr)
                g_error_free(err);
            return conn;
        }

        [[nodiscard]] auto shell_extensions_present(GDBusConnection *conn) -> bool
        {
            if (conn == nullptr)
                return false;
            GError *err = nullptr;
            GVariant *reply = g_dbus_connection_call_sync(
                conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "NameHasOwner", g_variant_new("(s)", "org.gnome.Shell.Extensions"),
                G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
            if (reply == nullptr)
            {
                if (err != nullptr)
                    g_error_free(err);
                return false;
            }
            gboolean owned = FALSE;
            g_variant_get(reply, "(b)", &owned);
            g_variant_unref(reply);
            return owned != FALSE;
        }

        [[nodiscard]] auto is_gnome_desktop(GDBusConnection *conn) -> bool
        {
            for (const char *name : {"XDG_CURRENT_DESKTOP", "DESKTOP_SESSION"})
            {
                const char *v = std::getenv(name);
                if (v != nullptr && std::string_view(v).find("GNOME") != std::string_view::npos)
                    return true;
            }
            return shell_extensions_present(conn);
        }

        [[nodiscard]] auto extension_dir() -> std::filesystem::path
        {
            const char *data_home = std::getenv("XDG_DATA_HOME");
            if (data_home != nullptr && *data_home != '\0')
                return std::filesystem::path(data_home) / "gnome-shell" / "extensions" / kUuid;
            const char *home = std::getenv("HOME");
            if (home == nullptr || *home == '\0')
                return {};
            return std::filesystem::path(home) / ".local" / "share" / "gnome-shell" / "extensions"
                 / kUuid;
        }

        [[nodiscard]] auto write_if_changed(const std::filesystem::path &path,
                                            std::string_view content, bool &changed) -> bool
        {
            changed = false;
            std::error_code ec;
            if (std::filesystem::exists(path, ec))
            {
                std::ifstream in(path, std::ios::binary);
                if (in)
                {
                    const std::string old((std::istreambuf_iterator<char>(in)),
                                          std::istreambuf_iterator<char>());
                    if (std::string_view(old) == content)
                        return true;
                }
            }
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            if (!out.good())
                return false;
            changed = true;
            return true;
        }

        [[nodiscard]] auto enable_extension_in_gsettings(bool &user_extensions_disabled,
                                                         bool &new_enabled) -> bool
        {
            user_extensions_disabled = false;
            new_enabled = false;
            GSettingsSchemaSource *src = g_settings_schema_source_get_default();
            if (src == nullptr)
                return false;
            GSettingsSchema *schema = g_settings_schema_source_lookup(src, "org.gnome.shell", TRUE);
            if (schema == nullptr)
                return false;
            GSettings *settings = g_settings_new_full(schema, nullptr, nullptr);
            g_settings_schema_unref(schema);

            user_extensions_disabled =
                g_settings_get_boolean(settings, "disable-user-extensions") != FALSE;

            gchar **enabled = g_settings_get_strv(settings, "enabled-extensions");
            bool found = false;
            for (gchar **p = enabled; p != nullptr && *p != nullptr; ++p)
            {
                if (std::string_view(*p) == kUuid)
                {
                    found = true;
                    break;
                }
            }
            bool ok = true;
            if (!found)
            {
                const gsize n = g_strv_length(enabled);
                std::vector<const gchar *> next;
                next.reserve(n + 2);
                for (gsize i = 0; i < n; ++i)
                    next.push_back(enabled[i]);
                next.push_back(kUuid);
                next.push_back(nullptr);
                ok = g_settings_set_strv(settings, "enabled-extensions", next.data()) != FALSE;
                if (ok)
                {
                    g_settings_sync();
                    new_enabled = true;
                }
            }
            g_strfreev(enabled);
            g_object_unref(settings);
            return ok && (found || new_enabled);
        }

        [[nodiscard]] auto shell_has_loaded(GDBusConnection *conn) -> bool
        {
            if (conn == nullptr)
                return false;
            GError *err = nullptr;
            GVariant *reply = g_dbus_connection_call_sync(
                conn, "org.gnome.Shell.Extensions", "/org/gnome/Shell/Extensions",
                "org.gnome.Shell.Extensions", "GetExtensionInfo", g_variant_new("(s)", kUuid),
                G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
            if (reply == nullptr)
            {
                if (err != nullptr)
                    g_error_free(err);
                return false;
            }
            GVariant *dict = g_variant_get_child_value(reply, 0);
            const bool loaded = g_variant_n_children(dict) > 0;
            g_variant_unref(dict);
            g_variant_unref(reply);
            return loaded;
        }

    }  // namespace

    auto ensure_gnome_locked_remote_desktop() -> GnomeLockExtensionResult
    {
        GnomeLockExtensionResult res;
        GDBusConnection *conn = session_bus();
        res.gnome_desktop = is_gnome_desktop(conn);
        if (!res.gnome_desktop)
        {
            if (conn != nullptr)
                g_object_unref(conn);
            res.detail = "非 GNOME 桌面，跳过锁屏远程访问扩展配置";
            return res;
        }

        const std::filesystem::path dir = extension_dir();
        if (dir.empty())
        {
            if (conn != nullptr)
                g_object_unref(conn);
            res.detail = "无法确定用户扩展目录（HOME / XDG_DATA_HOME 未设置）";
            return res;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec)
        {
            if (conn != nullptr)
                g_object_unref(conn);
            res.detail = "创建 GNOME 扩展目录失败：" + dir.string();
            return res;
        }

        bool changed_meta = false;
        bool changed_js = false;
        if (!write_if_changed(dir / "metadata.json", kMetadata, changed_meta)
            || !write_if_changed(dir / "extension.js", kExtensionJs, changed_js))
        {
            if (conn != nullptr)
                g_object_unref(conn);
            res.detail = "写入 GNOME 锁屏远程扩展失败：" + dir.string();
            return res;
        }
        res.installed = changed_meta || changed_js;

        res.enabled = enable_extension_in_gsettings(res.user_extensions_disabled, res.new_enabled);
        res.loaded = shell_has_loaded(conn);
        if (conn != nullptr)
            g_object_unref(conn);

        if (res.user_extensions_disabled)
        {
            res.detail = "GNOME 用户扩展已被全局禁用（disable-user-extensions），无法启用锁屏远程扩展";
        }
        else if (!res.enabled)
        {
            res.detail = "未能把 Allow Locked Remote Desktop 扩展加入 GNOME 启用列表";
        }
        else if (res.loaded)
        {
            res.detail = "GNOME 锁屏远程访问扩展已启用并生效";
        }
        else if (res.installed || res.new_enabled)
        {
            res.detail =
                "已安装并启用 GNOME 锁屏远程访问扩展（首次生效需重新登录桌面一次，"
                "之后锁屏状态下也能连接并用密码解锁）";
        }
        else
        {
            res.detail = "GNOME 锁屏远程访问扩展已配置，但 GNOME Shell 尚未加载（重新登录桌面后生效）";
        }
        return res;
    }

}  // namespace tethrlink::platform
