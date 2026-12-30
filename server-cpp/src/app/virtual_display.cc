#include "app/virtual_display.hh"

#include <cstdio>
#include <cstdlib>
#include <print>
#include <utility>
#include <vector>
#include "core/safe_print.hh"

namespace tethrlink::sc
{

    namespace
    {

        auto z(const std::string &s) -> const char *
        {
            return s.c_str();
        }

        /**
 * 默认**开启** modes。
 *
 * 不带 modes 时 mutter 走"可缩放"协商分支，虚拟屏是严格 damage-driven 的：
 * 源帧常常只有个位数到几十，tlstream 靠重复帧凑到目标帧率，节奏一不均匀
 * 就是"偶尔卡一下"。带 modes 时虚拟屏在 init 阶段就按给定尺寸/刷新率建好，
 * 协商改不了它，出帧明显更稳。要对照实验时设 TETHRLINK_MODES=0。
 */
        [[nodiscard]] auto want_modes_env() -> bool
        {
            const char *v = std::getenv("TETHRLINK_MODES");
            return v == nullptr || std::string_view(v) != "0";
        }

        /**
 * 一次等待 PipeWireStreamAdded 的现场。
 * 用独立结构体而不是闭包捕获局部变量，是因为信号回调是 C 函数指针，
 * 只能拿 `gpointer` —— 结构体的地址就是那个 `gpointer`。
 */
        struct NodeWait
        {
            std::uint32_t node_id = 0;
            bool got = false;
        };

        void on_pipewire_stream_added(GDBusConnection * /*conn*/, const char * /*sender_name*/,
                                      const char * /*object_path*/, const char * /*interface_name*/,
                                      const char * /*signal_name*/, GVariant *parameters,
                                      gpointer user_data)
        {
            auto *wait = static_cast<NodeWait *>(user_data);
            if (wait == nullptr || wait->got)
                return;
            // 信号签名是 `(u)`，参数是 PipeWire 节点号。
            std::uint32_t node = 0;
            if (parameters != nullptr && g_variant_is_of_type(parameters, G_VARIANT_TYPE("(u)")))
                g_variant_get(parameters, "(u)", &node);
            wait->node_id = node;
            wait->got = true;
        }

        /**
 * 轮询等待信号到达。GDBus 的同步 API 不提供"等信号"，而引入一个
 * 独立的 GMainLoop 会和本进程其它地方的主循环争夺事件分发 —— 所以
 * 用短睡眠轮询。代价是最多 kPollMs 的额外延迟，在这个场景里无所谓。
 */
        constexpr int kPollMs = 5;

        auto wait_for_node(const dbus_util::Bus &bus, NodeWait &wait, int timeout_ms) -> bool
        {
            const int loops = timeout_ms / kPollMs;
            for (int i = 0; i < loops; ++i)
            {
                if (wait.got)
                    return true;
                // 必须 pump 一下连接，否则信号永远不会被分发到回调上。
                while (g_main_context_iteration(nullptr, FALSE))
                {
                    // 处理所有待处理的默认上下文事件。
                }
                g_usleep(static_cast<gulong>(kPollMs) * 1000UL);
            }
            (void)bus;
            return wait.got;
        }

        /**
 * 建 ScreenCast 会话。配对属性 + 可选的 disable-notifications。
 * `disable-notifications` 让 mutter ≥44 隐藏录屏指示器（否则顶栏一直挂
 * 一个红点）。被拒就退回纯配对属性重试 —— 老版本不认这个键会直接报错，
 * 而"没有指示器"是锦上添花，不是前提。
 */
        auto create_session(const dbus_util::Bus &bus, const DisplayRequest &req,
                            bool with_no_notify) -> Result<std::string>
        {
            GVariantBuilder opts;
            g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
            if (req.paired())
            {
                g_variant_builder_add(&opts, "{sv}", "remote-desktop-session-id",
                                      g_variant_new_string(z(req.remote_desktop_session_id)));
            }
            if (with_no_notify)
            {
                g_variant_builder_add(&opts, "{sv}", "disable-notifications",
                                      g_variant_new_boolean(TRUE));
            }

            auto reply = dbus_util::call(bus, dbus_util::kScreenCastBus, dbus_util::kScreenCastPath,
                                         dbus_util::kScreenCastIface, "CreateSession",
                                         g_variant_new("(a{sv})", &opts), "(o)");
            if (!reply.is_ok())
                return pse::err(reply.error());
            std::string path = dbus_util::take_object_path(*reply);
            g_variant_unref(*reply);
            if (path.empty())
                return pse::err(malformed("ScreenCast.CreateSession 返回空路径"));
            return pse::ok(std::move(path));
        }

        /** 启动配对会话 —— 唯一能启动配对后 ScreenCast 的入口。 */
        auto start_remote_session(const dbus_util::Bus &bus, const std::string &path)
            -> Result<void>
        {
            return dbus_util::call_void(bus, dbus_util::kRemoteDesktopBus, path,
                                        dbus_util::kRemoteDesktopSessionIface, "Start");
        }

        /** 构造 `RecordVirtual` / `RecordMonitor` 的属性表。 */
        auto record_props(const DisplayRequest &req) -> GVariantBuilder
        {
            GVariantBuilder props;
            g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));

            /**
     * 光标模式必须始终传：不传等于让 mutter 用它自己的默认值，而那个
     * 默认在不同版本间变过。
     */
            g_variant_builder_add(
                &props, "{sv}", "cursor-mode",
                g_variant_new_uint32(static_cast<std::uint32_t>(req.cursor_mode)));

            /**
     * 扩展模式默认带上 modes，把虚拟屏的尺寸与刷新率钉死。
     * 镜像模式不加：录的是真实显示器，给它加 modes 会和显示器当前模式冲突。
     */
            if (!req.mirror && req.width > 0 && req.height > 0 && want_modes_env())
            {
                GVariantBuilder mode;
                g_variant_builder_init(&mode, G_VARIANT_TYPE("a{sv}"));
                /**
         * size 必须是 (uu)：mutter 的 XML 把 size 定义成无符号对，
         * 传 (ii) 会在 GVariant 类型检查这一步被拒，整条 RecordVirtual
         * 失败（或退回协商路径），modes 等于没传。
         */
                g_variant_builder_add(&mode, "{sv}", "size",
                                      g_variant_new("(uu)", static_cast<std::uint32_t>(req.width),
                                                    static_cast<std::uint32_t>(req.height)));
                g_variant_builder_add(&mode, "{sv}", "refresh-rate",
                                      g_variant_new_double(static_cast<double>(req.fps)));
                g_variant_builder_add(&mode, "{sv}", "is-preferred", g_variant_new_boolean(TRUE));

                GVariantBuilder modes;
                g_variant_builder_init(&modes, G_VARIANT_TYPE("aa{sv}"));
                g_variant_builder_add_value(&modes, g_variant_builder_end(&mode));
                g_variant_builder_add_value(
                    &props, g_variant_new("{sv}", "modes", g_variant_builder_end(&modes)));
            }
            return props;
        }

        /**
 * 拆掉一个 ScreenCast 会话，任何路径都不允许失败 —— 拆不掉的虚拟屏会留在桌面上，
 * 之后每一轮输入注入都错位，残留屏还会占住节点导致下次连上黑屏。
 * 三步 best-effort：直接 Stop → Start 再 Stop（mutter 拒绝停止未启动的会话）→ 记日志。
 *
 * paired 时不能无条件 return：RD 侧若已 dispose（建屏中途失败或 dup 失败），
 * 只有我们会来收。所以先试 Stop —— 被拒绝说明 RD 还活着，成功说明必须由我们收掉。
 */
        void teardown(const dbus_util::Bus &bus, const std::string &session_path, bool paired)
        {
            auto rc = dbus_util::call_void(bus, dbus_util::kScreenCastBus, session_path,
                                           dbus_util::kScreenCastSessionIface, "Stop");
            if (rc.is_ok())
            {
                // 成功：无论是否配对，会话都已经关掉了。
                return;
            }
            if (paired)
            {
                // 被拒 = RD 侧仍然持有这个会话，它会负责 Stop。这不是错误，
                // 不要打 WARN（否则日志里会一直出现"拆除失败"误导排查）。
                return;
            }
            // 兜底：Start-then-Stop。
            (void)dbus_util::call_void(bus, dbus_util::kScreenCastBus, session_path,
                                       dbus_util::kScreenCastSessionIface, "Start");
            auto rc2 = dbus_util::call_void(bus, dbus_util::kScreenCastBus, session_path,
                                            dbus_util::kScreenCastSessionIface, "Stop");
            if (!rc2.is_ok())
            {
                tethrlink::println_stderr(
                             "WARN  会话 {} 拆除失败（{}）—— 虚拟屏可能残留，下次启动会清扫",
                             session_path.c_str(), rc2.error().message.c_str());
            }
        }

    }  // namespace

    // ── VirtualDisplay ────────────────────────────────────────────────────────

    VirtualDisplay::~VirtualDisplay()
    {
        // 析构里**不做**阻塞 D-Bus 调用：析构可能发生在任意线程/退出路径上，
        // 一个卡在 D-Bus 上的 Stop 会让进程退不出去。真正的兜底是
        // `sweep_orphans`（下次启动时跑）以及 D-Bus 连接断开时 mutter 的回收。
        // 所以这里只清标记，让会话"看起来已经关了"。可靠路径永远是显式
        // `close()` —— 上层（desktop_bridge）保证在关闭路径上先调它。
        geom_.session_path.clear();
        bus_ = nullptr;
    }

    VirtualDisplay::VirtualDisplay(VirtualDisplay &&other) noexcept
        : bus_(other.bus_),
          geom_(std::move(other.geom_))
    {
        other.geom_.session_path.clear();
        other.bus_ = nullptr;
    }

    auto VirtualDisplay::operator=(VirtualDisplay &&other) noexcept -> VirtualDisplay &
    {
        if (this != &other)
        {
            close();
            bus_ = other.bus_;
            geom_ = std::move(other.geom_);
            other.geom_.session_path.clear();
            other.bus_ = nullptr;
        }
        return *this;
    }

    auto VirtualDisplay::open(const dbus_util::Bus &bus, const DisplayRequest &req)
        -> Result<VirtualDisplay>
    {
        /** 镜像模式必须提供 connector，否则直接失败 —— 比录错屏好得多。 */
        if (req.mirror && req.connector.empty())
            return pse::err(malformed("镜像模式必须提供 connector"));
        /** 配对了就必须有 RD 会话路径：只有它能 Start。 */
        if (req.paired() && req.remote_desktop_session_path.empty())
            return pse::err(malformed("配对会话缺少 RemoteDesktop 会话路径，无法启动"));

        // ── 1. 建 ScreenCast 会话 ────────────────────────────────────────────
        auto session = create_session(bus, req, /*with_no_notify=*/true);
        if (!session.is_ok())
        {
            // 退回不带 disable-notifications 再试一次：老版本 mutter 不认这个键。
            session = create_session(bus, req, /*with_no_notify=*/false);
            if (!session.is_ok())
                return pse::err(session.error());
        }
        const std::string session_path = *session;

        // 从这里开始，任何失败都必须把会话拆掉再返回 —— 不能把半个会话留在
        // 总线上等下次启动的清扫（那只在下次启动才跑）。
        auto fail_cleanup = [&](Error err) -> Result<VirtualDisplay> {
            teardown(bus, session_path, req.paired());
            // 配对场景还要把 RD 侧也拆掉，否则它会挡住后续连接。
            if (req.paired())
            {
                (void)dbus_util::call_void(bus, dbus_util::kRemoteDesktopBus,
                                           req.remote_desktop_session_path,
                                           dbus_util::kRemoteDesktopSessionIface, "Stop");
            }
            return pse::err(std::move(err));
        };

        // ── 2. 建 stream ─────────────────────────────────────────────────────
        // 订阅 `PipeWireStreamAdded` **必须在方法调用之前**完成。
        // 信号可能在 RecordVirtual 返回之前就发出（mutter 先建节点再构造
        // 返回值）。用 `g_dbus_connection_signal_subscribe` 在整条连接上
        // 订阅（路径传 NULL = 所有路径），并且**先订阅再 RecordVirtual**，
        // 这样不存在漏掉信号的时间窗。之后靠 `wait_for_node` 轮询。
        NodeWait wait;
        const guint sub_id = g_dbus_connection_signal_subscribe(
            bus.raw(), nullptr,  // sender：不过滤（路径/接口已经足够精确）
            "org.gnome.Mutter.ScreenCast.Stream", "PipeWireStreamAdded",
            nullptr,  // object_path：NULL = 所有路径，这是绕开竞态的关键
            nullptr,  // arg0：不按第一个参数过滤
            G_DBUS_SIGNAL_FLAGS_NONE, on_pipewire_stream_added, &wait, nullptr);

        GVariantBuilder props = record_props(req);
        GVariant *reply = nullptr;
        if (req.mirror)
        {
            // RecordMonitor 的第一个参数是 connector 字符串。
            auto r = dbus_util::call(bus, dbus_util::kScreenCastBus, session_path,
                                     dbus_util::kScreenCastSessionIface, "RecordMonitor",
                                     g_variant_new("(sa{sv})", z(req.connector), &props), "(o)");
            if (!r.is_ok())
            {
                g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
                return fail_cleanup(r.error());
            }
            reply = *r;
        }
        else
        {
            auto r = dbus_util::call(bus, dbus_util::kScreenCastBus, session_path,
                                     dbus_util::kScreenCastSessionIface, "RecordVirtual",
                                     g_variant_new("(a{sv})", &props), "(o)");
            if (!r.is_ok())
            {
                g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
                auto err = r.error();
                // 带 modes 被拒（老版本不认 / 尺寸不支持）就退回协商路径再来一次。
                if (want_modes_env())
                {
                    GVariantBuilder bare;
                    g_variant_builder_init(&bare, G_VARIANT_TYPE("a{sv}"));
                    g_variant_builder_add(
                        &bare, "{sv}", "cursor-mode",
                        g_variant_new_uint32(static_cast<std::uint32_t>(req.cursor_mode)));
                    tethrlink::println_stderr( "WARN  带 modes 调 RecordVirtual 被拒（{}），退回协商路径",
                                 err.message.c_str());
                    auto r2 = dbus_util::call(bus, dbus_util::kScreenCastBus, session_path,
                                              dbus_util::kScreenCastSessionIface, "RecordVirtual",
                                              g_variant_new("(a{sv})", &bare), "(o)");
                    if (!r2.is_ok())
                    {
                        g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
                        return fail_cleanup(r2.error());
                    }
                    reply = *r2;
                }
                else
                {
                    return fail_cleanup(err);
                }
            }
            else
            {
                reply = *r;
            }
        }
        const std::string stream_path = dbus_util::take_object_path(reply);
        g_variant_unref(reply);

        /**
     * stream 路径丢了就等于输入注入永远不可用（`No screen cast active`），
     * 所以这里当硬失败处理。
     */
        if (stream_path.empty())
        {
            g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
            return fail_cleanup(malformed("RecordVirtual 返回了空的 stream 路径"));
        }

        /**
     * ── 3. 启动 ───────────────────────────────────────────────────────────
     * 启动之后才发 `PipeWireStreamAdded`，所以订阅必须先完成（上面已做）。
     * 配对场景下只有 RD 会话的 Start 生效。
     */
        if (req.paired())
        {
            auto rc = start_remote_session(bus, req.remote_desktop_session_path);
            if (!rc.is_ok())
            {
                g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
                return fail_cleanup(rc.error());
            }
        }
        else
        {
            auto rc = dbus_util::call_void(bus, dbus_util::kScreenCastBus, session_path,
                                           dbus_util::kScreenCastSessionIface, "Start");
            if (!rc.is_ok())
            {
                g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);
                return fail_cleanup(rc.error());
            }
        }

        // ── 4. 等节点号 ───────────────────────────────────────────────────────
        const bool got = wait_for_node(bus, wait, req.setup_timeout_ms);
        g_dbus_connection_signal_unsubscribe(bus.raw(), sub_id);

        if (!got || wait.node_id == 0)
        {
            // node_id 为 0 和"没等到"同样致命：静默用 0 会连到错误的 PipeWire
            // 节点上，客户端看到的是**别人的屏幕**，比黑屏严重得多。
            return fail_cleanup(io_error("等待 PipeWireStreamAdded 超时（"
                                         + std::to_string(req.setup_timeout_ms) + " ms）"));
        }

        VirtualDisplay out;
        out.bus_ = &bus;
        out.geom_.node_id = static_cast<int>(wait.node_id);
        // 尺寸用请求值：不带 modes 时 mutter 会协商出自己的默认尺寸，
        // 而实际像素尺寸由 tlstream 的管线决定。这里只给日志一个数字。
        out.geom_.width = req.width;
        out.geom_.height = req.height;
        out.geom_.fps = req.fps;
        out.geom_.stream_path = stream_path;
        out.geom_.session_path = session_path;
        out.geom_.paired = req.paired();
        return pse::ok(std::move(out));
    }

    void VirtualDisplay::close()
    {
        if (geom_.session_path.empty() || bus_ == nullptr)
            return;
        const std::string session_path = std::move(geom_.session_path);
        const bool paired = geom_.paired;
        geom_.session_path.clear();
        teardown(*bus_, session_path, paired);
    }

    // ── 清扫 ──────────────────────────────────────────────────────────────────

    auto sweep_orphans(const dbus_util::Bus &bus) -> SweepReport
    {
        SweepReport report;

        // ── ScreenCast 侧 ─────────────────────────────────────────────────────
        const auto sc_paths =
            dbus_util::leaf_paths(bus, dbus_util::kScreenCastBus, dbus_util::kScreenCastPath, 3);
        for (const auto &path : sc_paths)
        {
            // 只剩容器节点说明扫到了根，不算清扫成功。
            if (path.find("/Session/") == std::string::npos
                && path.find("/Stream/") == std::string::npos)
            {
                continue;
            }
            // 只停 Session：对 Stream 调 Stop 没有意义（它不是会话）。
            if (path.find("/Session/") == std::string::npos)
                continue;
            auto rc = dbus_util::call_void(bus, dbus_util::kScreenCastBus, path,
                                           dbus_util::kScreenCastSessionIface, "Stop");
            if (rc.is_ok())
            {
                ++report.screencast_sessions;
                continue;
            }
            // 未启动过的会话拒绝 Stop —— Start 后再 Stop。
            (void)dbus_util::call_void(bus, dbus_util::kScreenCastBus, path,
                                       dbus_util::kScreenCastSessionIface, "Start");
            auto rc2 = dbus_util::call_void(bus, dbus_util::kScreenCastBus, path,
                                            dbus_util::kScreenCastSessionIface, "Stop");
            if (rc2.is_ok())
                ++report.screencast_sessions;
            else
                ++report.failed;
        }

        // ── RemoteDesktop 侧 ──────────────────────────────────────────────────
        const auto rd_paths = dbus_util::leaf_paths(bus, dbus_util::kRemoteDesktopBus,
                                                    dbus_util::kRemoteDesktopPath, 3);
        for (const auto &path : rd_paths)
        {
            if (path.find("/Session/") == std::string::npos)
                continue;
            auto rc = dbus_util::call_void(bus, dbus_util::kRemoteDesktopBus, path,
                                           dbus_util::kRemoteDesktopSessionIface, "Stop");
            if (rc.is_ok())
            {
                ++report.remote_desktop_sessions;
                continue;
            }
            // 「Session not started」**不是失败**，是空壳。
            // mutter 的 RemoteDesktop Session 一创建就出现在对象树里，但没
            // Start() 过的会话对 Stop() 一律报 "Session not started"。而
            // RemoteDesktop 接口**没有**销毁方法 —— 这些空壳只能等持有它们的
            // D-Bus 连接断开时由 mutter 自己回收。它们也不占任何资源。
            if (rc.error().message.find("not started") != std::string::npos)
            {
                ++report.stale_untouched;
                continue;
            }
            // 真正在跑的会话 Stop 失败才是问题：它占着 PipeWire 和虚拟屏，
            // 新会话会被它挡成 BUSY。
            (void)dbus_util::call_void(bus, dbus_util::kRemoteDesktopBus, path,
                                       dbus_util::kRemoteDesktopSessionIface, "Start");
            auto rc2 = dbus_util::call_void(bus, dbus_util::kRemoteDesktopBus, path,
                                            dbus_util::kRemoteDesktopSessionIface, "Stop");
            if (rc2.is_ok())
                ++report.remote_desktop_sessions;
            else
                ++report.failed;
        }

        return report;
    }

}  // namespace tethrlink::sc
