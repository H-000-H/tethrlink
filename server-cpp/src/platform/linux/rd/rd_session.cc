#include "app/remote_desktop.hh"

#include <print>
#include <utility>

#include "platform/linux/click_feedback.hh"
#include "platform/linux/rd/rd_internal.hh"
#include "core/safe_print.hh"

namespace tethrlink::rd
{

    // ── 生命周期 ──────────────────────────────────────────────────────────────

    Session::~Session()
    {
        /**
         * 析构里走完整清理。上层**应当**显式调 `dispose()`，但漏了也不能
         * 留下一个已启动的会话在总线上 —— 那会挡住下一次连接。
         */
        dispose();
    }

    Session::Session(Session &&other) noexcept
        : bus_(other.bus_),
          path_(std::move(other.path_)),
          session_id_(std::move(other.session_id_)),
          stream_path_(std::move(other.stream_path_)),
          width_(other.width_),
          height_(other.height_),
          active_(other.active_),
          has_pending_(other.has_pending_),
          pending_x_(other.pending_x_),
          pending_y_(other.pending_y_),
          held_(std::move(other.held_)),
          accum_x_(other.accum_x_),
          accum_y_(other.accum_y_),
          wheel_accum_x_(other.wheel_accum_x_),
          wheel_accum_y_(other.wheel_accum_y_),
          sent_(other.sent_),
          failed_(other.failed_),
          logged_first_failure_(other.logged_first_failure_)
    {
        // 移动发生在 EIS 初始化之前；万一有则拆掉。
        other.teardown_eis();
        other.path_.clear();
        other.active_ = false;
        other.bus_ = nullptr;
    }

    auto Session::operator=(Session &&other) noexcept -> Session &
    {
        if (this != &other)
        {
            dispose();
            bus_ = other.bus_;
            path_ = std::move(other.path_);
            session_id_ = std::move(other.session_id_);
            stream_path_ = std::move(other.stream_path_);
            width_ = other.width_;
            height_ = other.height_;
            active_ = other.active_;
            has_pending_ = other.has_pending_;
            pending_x_ = other.pending_x_;
            pending_y_ = other.pending_y_;
            other.teardown_eis();
            held_ = std::move(other.held_);
            accum_x_ = other.accum_x_;
            accum_y_ = other.accum_y_;
            wheel_accum_x_ = other.wheel_accum_x_;
            wheel_accum_y_ = other.wheel_accum_y_;
            sent_ = other.sent_;
            failed_ = other.failed_;
            logged_first_failure_ = other.logged_first_failure_;

            other.path_.clear();
            other.active_ = false;
            other.bus_ = nullptr;
        }
        return *this;
    }

    auto Session::create(const dbus_util::Bus &bus) -> Result<Session>
    {
        auto reply =
            dbus_util::call(bus, dbus_util::kRemoteDesktopBus, dbus_util::kRemoteDesktopPath,
                            dbus_util::kRemoteDesktopIface, "CreateSession", nullptr, "(o)");
        if (!reply.is_ok())
            return pse::err(reply.error());
        std::string path = dbus_util::take_object_path(*reply);
        g_variant_unref(*reply);
        if (path.empty())
            return pse::err(malformed("CreateSession 返回了空的对象路径"));

        auto id =
            dbus_util::get_string_property(bus, dbus_util::kRemoteDesktopBus, path,
                                           dbus_util::kRemoteDesktopSessionIface, "SessionId");
        if (!id.is_ok())
            return pse::err(id.error());

        Session out;
        out.bus_ = &bus;
        out.path_ = std::move(path);
        out.session_id_ = std::move(*id);
        return pse::ok(std::move(out));
    }

    void Session::bind_stream(std::string stream_path, int width, int height, int fps)
    {
        stream_path_ = std::move(stream_path);
        width_ = width;
        height_ = height;
        if (fps > 0)
            min_motion_interval_ms_ = 1000.0 / static_cast<double>(fps);
        if (!stream_path_.empty() && bus_ != nullptr && !ei_)
            (void)setup_eis();
        // 提前预热点击特效的渲染线程与 XWayland 连接，避免第一下点击才做初始化。
        if (ClickFeedback::enabled())
            (void)ClickFeedback::instance();
    }

    auto Session::invoke(std::string_view method, GVariant *params) -> bool
    {
        if (bus_ == nullptr || path_.empty())
        {
            ++failed_;
            return false;
        }
        auto rc = dbus_util::call_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                       dbus_util::kRemoteDesktopSessionIface, method, params);
        if (!rc.is_ok())
        {
            ++failed_;
            if (!logged_first_failure_)
            {
                logged_first_failure_ = true;
                tethrlink::println_stderr( "WARN  RemoteDesktop.{} 失败：{}（stream={}，{}x{}）",
                             std::string(method).c_str(), rc.error().message.c_str(),
                             stream_path_.c_str(), width_, height_);
            }
            return false;
        }
        ++sent_;
        return true;
    }

    void Session::notify_async(std::string_view method, GVariant *params)
    {
        if (bus_ == nullptr || path_.empty())
        {
            ++failed_;
            return;
        }
        if (dbus_util::send_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                 dbus_util::kRemoteDesktopSessionIface, method, params)
                .is_ok())
        {
            ++sent_;
        }
        else
        {
            ++failed_;
            if (!logged_first_async_failure_)
            {
                logged_first_async_failure_ = true;
                tethrlink::println_stderr( "WARN  RemoteDesktop.{} 异步调用失败（stream={}）",
                             std::string(method).c_str(), stream_path_.c_str());
            }
        }
    }

    auto Session::start() -> bool
    {
        const bool ok = invoke("Start", nullptr);
        if (ok)
            active_ = true;
        return ok;
    }

    void Session::stop()
    {
        teardown_eis();
        if (path_.empty() || bus_ == nullptr)
            return;
        (void)dbus_util::call_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                   dbus_util::kRemoteDesktopSessionIface, "Stop");
        active_ = false;
    }

    void Session::release_held_buttons_locked()
    {
        if (held_.empty())
            return;
        if (ei_abs_ != nullptr && ei_eis_mode_)
        {
            const auto now_us = ei_now_us();
            for (const std::uint32_t code : held_)
            {
                ei_device_button_button(ei_abs_, code, false);
                ei_device_frame(ei_abs_, now_us);
            }
        }
        held_.clear();
        has_pending_ = false;
    }

    void Session::release_held_buttons()
    {
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            release_held_buttons_locked();
            return;
        }
        for (const std::uint32_t code : held_)
        {
            (void)invoke("NotifyPointerButton",
                         g_variant_new("(ib)", static_cast<int>(code), FALSE));
        }
        held_.clear();
        has_pending_ = false;
    }

    void Session::release_dbus_touches()
    {
        dbus_pending_moves_.clear();
        if (dbus_touch_slots_.empty())
            return;
        for (const std::uint8_t active_slot : dbus_touch_slots_)
            notify_async("NotifyTouchUp", g_variant_new("(u)", static_cast<guint32>(active_slot)));
        dbus_touch_slots_.clear();
    }

    void Session::release_all()
    {
        reset_scroll();

        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            release_all_touches_locked();
            release_held_buttons_locked();
        }
        else
        {
            release_dbus_touches();
            release_held_buttons();
        }

        for (const std::uint16_t code : held_keys_)
        {
            (void)invoke("NotifyKeyboardKeycode",
                         g_variant_new("(ub)", static_cast<std::uint32_t>(code), FALSE));
        }
        held_keys_.clear();
        phys_mod_bits_ = 0;
        auto_mod_bits_ = 0;
        has_pending_ = false;
    }

    void Session::dispose()
    {
        if (ClickFeedback::enabled())
            ClickFeedback::instance().clear_touches();
        if (bus_ != nullptr && !path_.empty() && has_pending_)
            (void)flush_pending();
        if (!held_.empty() || !held_keys_.empty())
            release_all();
        teardown_eis();

        if (bus_ == nullptr || path_.empty())
        {
            active_ = false;
            return;
        }

        auto rc = dbus_util::call_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                       dbus_util::kRemoteDesktopSessionIface, "Stop");
        if (!rc.is_ok())
        {
            (void)dbus_util::call_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                       dbus_util::kRemoteDesktopSessionIface, "Start");
            (void)dbus_util::call_void(*bus_, dbus_util::kRemoteDesktopBus, path_,
                                       dbus_util::kRemoteDesktopSessionIface, "Stop");
        }

        active_ = false;
        path_.clear();
        stream_path_.clear();
    }

}  // namespace tethrlink::rd
