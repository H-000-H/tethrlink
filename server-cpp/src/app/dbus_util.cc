#include "app/dbus_util.hh"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace tethrlink::dbus_util
{

    namespace
    {

        /**
 * `std::string_view` → 临时 `std::string` 的转换点。
 * GDBus 的字符串参数要求 NUL 结尾，而 `string_view` 不保证。这些常量
 * 本身是字面量（一定 NUL 结尾），但函数签名接受任意 view，所以老实转。
 * 代价是每个调用一两次小分配，而 D-Bus 往返本身就是微秒级以上 ——
 * 不为此引入一个"要求调用方传 const char*"的丑陋签名。
 */
        [[nodiscard]] auto z(std::string_view v) -> std::string
        {
            return std::string(v);
        }

        /**
 * 失败时把 GError 转成我们自己的 Error。**保留 mutter 原文**：
 * `NoScreenCastActive` / `Must be started from remote desktop session`
 * 这些消息本身就是排查入口。
 */
        [[nodiscard]] auto from_gerror(GError *err, std::string_view what) -> Error
        {
            std::string msg(what);
            msg += "：";
            msg += (err != nullptr ? err->message : "未知 D-Bus 错误");
            if (err != nullptr)
                g_error_free(err);
            return io_error(msg);
        }

    }  // namespace

    // ── Bus ────────────────────────────────────────────────────────────────────

    Bus::~Bus()
    {
        if (conn_ != nullptr)
        {
            // 断开连接会让 mutter 回收挂在这条连接上的所有会话 —— 这是
            // "进程被 SIGKILL 之后幻影虚拟屏还能自己消失"的那个机制。
            // 所以**不能**为了省事就不连总线，也**不能**没拆会话就退出。
            g_object_unref(conn_);
            conn_ = nullptr;
        }
    }

    Bus::Bus(Bus &&other) noexcept : conn_(std::exchange(other.conn_, nullptr)) {}

    auto Bus::operator=(Bus &&other) noexcept -> Bus &
    {
        if (this != &other)
        {
            if (conn_ != nullptr)
                g_object_unref(conn_);
            conn_ = std::exchange(other.conn_, nullptr);
        }
        return *this;
    }

    auto Bus::connect() -> Result<Bus>
    {
        GError *err = nullptr;
        GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (conn == nullptr)
        {
            std::string msg = "连接会话 D-Bus 失败：";
            msg += (err != nullptr ? err->message : "未知错误");
            if (err != nullptr)
                g_error_free(err);
            // 补一句处置建议。没有图形会话时这句话就是全部答案，比让用户
            // 去猜 "Could not connect: No such file or directory" 有用得多。
            msg += "（需要图形会话，且 org.gnome.Mutter.ScreenCast 可访问）";
            return pse::err(io_error(msg));
        }
        Bus out;
        out.conn_ = conn;
        return pse::ok(std::move(out));
    }

    // ── 调用 ──────────────────────────────────────────────────────────────────

    auto call(const Bus &bus, std::string_view destination, std::string_view object_path,
              std::string_view interface, std::string_view method, GVariant *params,
              const char *reply_type, int timeout_ms) -> Result<GVariant *>
    {
        if (!bus.valid())
            return pse::err(internal("D-Bus 连接无效（未 connect 或已 move）"));

        GError *err = nullptr;
        GVariant *reply = g_dbus_connection_call_sync(
            bus.raw(), z(destination).c_str(), z(object_path).c_str(), z(interface).c_str(),
            z(method).c_str(), params, reply_type != nullptr ? G_VARIANT_TYPE(reply_type) : nullptr,
            G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &err);

        if (reply == nullptr)
        {
            std::string what(method);
            what += " 失败";
            return pse::err(from_gerror(err, what));
        }
        return pse::ok(reply);
    }

    auto call_void(const Bus &bus, std::string_view destination, std::string_view object_path,
                   std::string_view interface, std::string_view method, GVariant *params,
                   int timeout_ms) -> Result<void>
    {
        auto reply =
            call(bus, destination, object_path, interface, method, params, nullptr, timeout_ms);
        if (!reply.is_ok())
            return pse::err(reply.error());
        g_variant_unref(*reply);
        return pse::ok();
    }

    auto send_void(const Bus &bus, std::string_view destination, std::string_view object_path,
                   std::string_view interface, std::string_view method, GVariant *params)
        -> Result<void>
    {
        if (!bus.valid())
            return pse::err(internal("D-Bus 连接无效（未 connect 或已 move）"));

        GDBusMessage *msg =
            g_dbus_message_new_method_call(z(destination).c_str(), z(object_path).c_str(),
                                           z(interface).c_str(), z(method).c_str());
        if (msg == nullptr)
            return pse::err(internal("构造 D-Bus 消息失败"));
        /**
     * NO_REPLY_EXPECTED 是整个异步的**关键**：不带这个标志，即便我们用
     * send_message（不等回复），对端也会回一个 reply，平白多一趟流量。
     */
        g_dbus_message_set_flags(msg, G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED);
        if (params != nullptr)
            g_dbus_message_set_body(msg, params);  // 接管 params 的所有权

        GError *err = nullptr;
        const gboolean ok = g_dbus_connection_send_message(
            bus.raw(), msg, G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr, &err);
        g_object_unref(msg);

        if (!ok)
        {
            std::string message = err != nullptr ? err->message : "发送失败";
            if (err != nullptr)
                g_error_free(err);
            return pse::err(internal(message));
        }
        return pse::ok();
    }

    auto get_string_property(const Bus &bus, std::string_view destination,
                             std::string_view object_path, std::string_view interface,
                             std::string_view property) -> Result<std::string>
    {
        GVariant *params = g_variant_new("(ss)", z(interface).c_str(), z(property).c_str());
        auto reply = call(bus, destination, object_path, kPropertiesIface, "Get", params, "(v)");
        if (!reply.is_ok())
            return pse::err(reply.error());
        std::string out = take_string_from_variant(*reply);
        g_variant_unref(*reply);
        if (out.empty())
            return pse::err(malformed("属性 " + z(property) + " 不是字符串或为空"));
        return pse::ok(std::move(out));
    }

    // ── 内省 ──────────────────────────────────────────────────────────────────

    auto parse_child_nodes(std::string_view xml) -> std::vector<std::string>
    {
        std::vector<std::string> out;
        // 深度 0 = 还没进根节点，1 = 根节点内部，2 = 直接子节点。
        // 只收 depth == 2 的名字：depth == 1 是 `<node>` 根自己（没有 name），
        // 而孙节点在 depth == 3，收了就会拼出假路径（见头文件的长说明）。
        int depth = 0;
        std::size_t i = 0;

        while (i < xml.size())
        {
            const auto lt = xml.find('<', i);
            if (lt == std::string_view::npos)
                break;
            i = lt;
            const std::string_view rest = xml.substr(i);

            if (rest.starts_with("</node"))
            {
                if (depth > 0)
                    --depth;
                i += std::string_view("</node").size();
                continue;
            }

            if (!rest.starts_with("<node"))
            {
                // 其它标签（interface / signal / method ...）：跳到它的 '>' 之后。
                const auto gt = rest.find('>');
                if (gt == std::string_view::npos)
                    break;
                i += gt + 1;
                continue;
            }

            // 这是一个 `<node ...>` 开口。
            const auto gt = rest.find('>');
            if (gt == std::string_view::npos)
                break;
            const std::string_view tag = rest.substr(0, gt);
            const bool self_closing = !tag.empty() && tag.back() == '/';

            ++depth;
            if (depth == 2)
            {
                // 取 name="..." 的值。
                const auto npos = tag.find("name=\"");
                if (npos != std::string_view::npos)
                {
                    const std::string_view after = tag.substr(npos + 6);
                    const auto q = after.find('"');
                    if (q != std::string_view::npos && q > 0)
                        out.emplace_back(after.substr(0, q));
                }
            }
            if (self_closing && depth > 0)
                --depth;
            i += gt + 1;
        }
        return out;
    }

    auto leaf_paths(const Bus &bus, std::string_view service, std::string_view base, int max_depth)
        -> std::vector<std::string>
    {
        std::vector<std::string> leaves;
        // 显式栈而不是递归：深度上限很小，但少一层调用栈总是好的，而且
        // 顺序稳定（栈 → 后进先出），测试里好断言。
        std::vector<std::pair<std::string, int>> stack;
        stack.emplace_back(z(base), 0);

        while (!stack.empty())
        {
            auto [path, depth] = stack.back();
            stack.pop_back();

            // 内省失败 ⇒ 当作叶子。会话对象本身往往没有 Introspectable
            // 接口，如果把它当"扫不到"跳过，清扫就永远清不掉真正的会话。
            std::vector<std::string> children;
            {
                auto reply =
                    call(bus, service, path, kIntrospectableIface, "Introspect", nullptr, "(s)");
                if (reply.is_ok())
                {
                    const char *xml = nullptr;
                    g_variant_get(*reply, "(&s)", &xml);
                    if (xml != nullptr)
                        children = parse_child_nodes(xml);
                    g_variant_unref(*reply);
                }
            }

            const bool at_base = (path == base);
            if (children.empty())
            {
                if (!at_base)
                    leaves.push_back(std::move(path));
                continue;
            }
            if (depth >= max_depth)
            {
                for (auto &c : children)
                    leaves.push_back(path + "/" + c);
                continue;
            }
            for (auto &c : children)
                stack.emplace_back(path + "/" + c, depth + 1);
        }
        return leaves;
    }

    // ── 解包 ──────────────────────────────────────────────────────────────────

    auto take_object_path(GVariant *reply) -> std::string
    {
        if (reply == nullptr)
            return {};
        const char *path = nullptr;
        g_variant_get(reply, "(&o)", &path);
        return path != nullptr ? std::string(path) : std::string();
    }

    auto take_string_from_variant(GVariant *reply) -> std::string
    {
        if (reply == nullptr)
            return {};
        GVariant *inner = nullptr;
        g_variant_get(reply, "(v)", &inner);
        if (inner == nullptr)
            return {};
        std::string out;
        if (g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING))
        {
            const char *s = nullptr;
            g_variant_get(inner, "&s", &s);
            if (s != nullptr)
                out = s;
        }
        g_variant_unref(inner);
        return out;
    }

}  // namespace tethrlink::dbus_util
