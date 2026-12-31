#include "app/remote_desktop.hh"

#include <fcntl.h>
#include <gio/gunixfdlist.h>
#include <poll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <print>

#include "platform/linux/click_feedback.hh"
#include "core/safe_print.hh"

namespace tethrlink::rd
{

    // ── libei（EIS）输入通道 ───────────────────────────────────────────────────
    // 参照 gnome-remote-desktop（src/grd-session.c）：
    // ConnectToEIS(a{sv}) -> (h)，ei_new_sender + ei_setup_backend_fd。

    void Session::ei_collect_regions(ei_device *dev,
                                     std::unordered_map<std::string, EisRegionRect> &out)
    {
        if (dev == nullptr)
            return;
        out.clear();
        std::size_t i = 0;
        while (struct ei_region *r = ei_device_get_region(dev, i++))
        {
            const char *mid = ei_region_get_mapping_id(r);
            if (mid == nullptr || *mid == '\0')
                continue;
            EisRegionRect rect;
            rect.x = static_cast<double>(ei_region_get_x(r));
            rect.y = static_cast<double>(ei_region_get_y(r));
            rect.w = static_cast<double>(ei_region_get_width(r));
            rect.h = static_cast<double>(ei_region_get_height(r));
            if (rect.w > 0.0 && rect.h > 0.0)
            {
                out[mid] = rect;
                tethrlink::println_stderr( "INFO  EI region mapping-id={} 逻辑矩形 ({}, {}) {}x{}", mid,
                             rect.x, rect.y, rect.w, rect.h);
            }
        }
    }

    void Session::refresh_cached_regions_locked() noexcept
    {
        if (const auto it = ei_regions_.find(mapping_id_); it != ei_regions_.end())
        {
            cached_abs_region_ = it->second;
            has_cached_abs_region_ = true;
        }
        else
        {
            has_cached_abs_region_ = false;
        }
        if (const auto it = ei_touch_regions_.find(mapping_id_); it != ei_touch_regions_.end())
        {
            cached_touch_region_ = it->second;
            has_cached_touch_region_ = true;
        }
        else if (has_cached_abs_region_)
        {
            cached_touch_region_ = cached_abs_region_;
            has_cached_touch_region_ = true;
        }
        else
        {
            has_cached_touch_region_ = false;
        }
    }

    auto Session::ei_now_us() noexcept -> std::uint64_t
    {
        const std::uint64_t raw =
            ei_ != nullptr ? ei_now(ei_) : static_cast<std::uint64_t>(g_get_monotonic_time());
        if (raw <= ei_last_frame_us_)
            ei_last_frame_us_ = ei_last_frame_us_ + 1;
        else
            ei_last_frame_us_ = raw;
        return ei_last_frame_us_;
    }

    void Session::arm_touch_timer_locked() noexcept
    {
        if (ei_timer_fd_ < 0)
            return;
        itimerspec its{};
        std::uint16_t mask = ei_deferred_up_mask_;
        if (mask != 0)
        {
            const unsigned first_idx = static_cast<unsigned>(std::countr_zero(mask));
            auto earliest = ei_slots_[first_idx].deferred_up_at;
            mask &= static_cast<std::uint16_t>(mask - 1U);
            while (mask != 0)
            {
                const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
                mask &= static_cast<std::uint16_t>(mask - 1U);
                if (ei_slots_[idx].deferred_up_at < earliest)
                    earliest = ei_slots_[idx].deferred_up_at;
            }
            const auto now = std::chrono::steady_clock::now();
            auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(earliest - now).count();
            if (ns < 1'000'000)
                ns = 1'000'000;
            its.it_value.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
            its.it_value.tv_nsec = static_cast<long>(ns % 1'000'000'000);
        }
        (void)::timerfd_settime(ei_timer_fd_, 0, &its, nullptr);
    }

    void Session::flush_slot_deferred_up_locked(std::uint8_t slot)
    {
        if (slot >= kMaxEiTouchSlots)
            return;
        const std::uint16_t bit = static_cast<std::uint16_t>(1U << slot);
        if ((ei_deferred_up_mask_ & bit) == 0)
            return;
        ei_deferred_up_mask_ = static_cast<std::uint16_t>(ei_deferred_up_mask_ & ~bit);
        ei_pending_move_mask_ = static_cast<std::uint16_t>(ei_pending_move_mask_ & ~bit);
        ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~bit);
        if ((ei_active_mask_ & bit) != 0)
        {
            if (ei_slots_[slot].handle != nullptr)
            {
                ei_touch_up(ei_slots_[slot].handle);
                ei_touch_unref(ei_slots_[slot].handle);
                ei_slots_[slot].handle = nullptr;
            }
            ei_active_mask_ = static_cast<std::uint16_t>(ei_active_mask_ & ~bit);
            ei_touch_dirty_ = true;
            flush_touch_frame_locked();
        }
        arm_touch_timer_locked();
    }

    void Session::flush_due_touch_ups_locked(bool force_all)
    {
        std::uint16_t mask = ei_deferred_up_mask_;
        if (mask == 0)
            return;
        const auto now = std::chrono::steady_clock::now();
        bool emitted = false;
        while (mask != 0)
        {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            const std::uint16_t bit = static_cast<std::uint16_t>(1U << idx);
            mask &= static_cast<std::uint16_t>(mask - 1U);
            if (!force_all && ei_slots_[idx].deferred_up_at > now)
                continue;
            ei_deferred_up_mask_ = static_cast<std::uint16_t>(ei_deferred_up_mask_ & ~bit);
            ei_pending_move_mask_ = static_cast<std::uint16_t>(ei_pending_move_mask_ & ~bit);
            ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~bit);
            if ((ei_active_mask_ & bit) != 0)
            {
                if (ei_slots_[idx].handle != nullptr)
                {
                    ei_touch_up(ei_slots_[idx].handle);
                    ei_touch_unref(ei_slots_[idx].handle);
                    ei_slots_[idx].handle = nullptr;
                    emitted = true;
                }
                ei_active_mask_ = static_cast<std::uint16_t>(ei_active_mask_ & ~bit);
            }
        }
        if (emitted)
        {
            ei_touch_dirty_ = true;
            flush_touch_frame_locked();
        }
        arm_touch_timer_locked();
    }

    void Session::release_all_touches_locked()
    {
        ei_pending_move_mask_ = 0;
        ei_deferred_up_mask_ = 0;
        ei_moved_mask_ = 0;
        arm_touch_timer_locked();
        const bool had_active = (ei_active_mask_ != 0);
        const auto now_us = ei_now_us();
        std::uint16_t mask = ei_active_mask_;
        while (mask != 0)
        {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            mask &= static_cast<std::uint16_t>(mask - 1U);
            if (ei_slots_[idx].handle != nullptr)
            {
                ei_touch_cancel(ei_slots_[idx].handle);
                ei_touch_unref(ei_slots_[idx].handle);
                ei_slots_[idx].handle = nullptr;
            }
        }
        if (had_active && ei_touch_ != nullptr && ei_touch_emulating_ && !ei_touch_paused_)
            ei_device_frame(ei_touch_, now_us);
        // 强制释放触点（鼠标按键抢占 / 设备暂停 / 会话回收）时同步收掉光晕，避免残留幻影。
        if (had_active && ClickFeedback::enabled())
            ClickFeedback::instance().clear_touches();
        ei_active_mask_ = 0;
        ei_touch_dirty_ = false;
        ei_touch_frame_slots_mask_ = 0;
    }

    void Session::ei_pump_once()
    {
        if (ei_ == nullptr)
            return;
        ei_dispatch(ei_);
        while (struct ei_event *ev = ei_get_event(ei_))
        {
            const auto ev_type = ei_event_get_type(ev);
            switch (ev_type)
            {
            case EI_EVENT_CONNECT: tethrlink::println_stderr( "INFO  libei 已连接 Mutter EIS"); break;
            case EI_EVENT_SEAT_ADDED:
                if (ei_seat_ == nullptr)
                {
                    ei_seat_ = ei_seat_ref(ei_event_get_seat(ev));
                    const bool has_abs =
                        ei_seat_has_capability(ei_seat_, EI_DEVICE_CAP_POINTER_ABSOLUTE);
                    const bool has_btn = ei_seat_has_capability(ei_seat_, EI_DEVICE_CAP_BUTTON);
                    const bool has_scr = ei_seat_has_capability(ei_seat_, EI_DEVICE_CAP_SCROLL);
                    const bool has_tch = ei_seat_has_capability(ei_seat_, EI_DEVICE_CAP_TOUCH);
                    const bool has_kbd = ei_seat_has_capability(ei_seat_, EI_DEVICE_CAP_KEYBOARD);
                    tethrlink::println_stderr( "INFO  libei seat 能力：abs={} btn={} scroll={} touch={} kbd={}",
                                 has_abs, has_btn, has_scr, has_tch, has_kbd);
                    // 默认开启 libei 原生多点触控（直连 Mutter EIS Unix socket，零 dbus-daemon
                    // 中转并支持原子 ei_device_frame，对齐 Windows InjectTouchInput 流畅度）；
                    // 仅显式设 TETHRLINK_EI_TOUCH=0 时回退 D-Bus。
                    const char *ei_touch_env = ::getenv("TETHRLINK_EI_TOUCH");
                    const bool want_ei_touch =
                        (ei_touch_env == nullptr || std::string_view(ei_touch_env) != "0")
                        && has_tch;
                    if (!has_kbd)
                    {
                        if (want_ei_touch)
                            ei_seat_bind_capabilities(ei_seat_, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                                      EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_TOUCH,
                                                      EI_DEVICE_CAP_SCROLL, nullptr);
                        else
                            ei_seat_bind_capabilities(ei_seat_, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                                      EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
                                                      nullptr);
                    }
                    else if (want_ei_touch)
                    {
                        ei_seat_bind_capabilities(ei_seat_, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                                  EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_TOUCH,
                                                  EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD,
                                                  nullptr);
                    }
                    else
                    {
                        ei_seat_bind_capabilities(ei_seat_, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                                  EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
                                                  EI_DEVICE_CAP_KEYBOARD, nullptr);
                    }
                }
                break;
            case EI_EVENT_DEVICE_ADDED:
                if (struct ei_device *dev = ei_event_get_device(ev); dev != nullptr)
                {
                    if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE)
                        && ei_device_has_capability(dev, EI_DEVICE_CAP_BUTTON))
                    {
                        if (ei_abs_ != nullptr)
                            ei_device_unref(ei_abs_);
                        ei_abs_ = ei_device_ref(dev);
                        ei_has_pos_ = false;
                        ei_abs_emulating_ = false;
                        ei_collect_regions(dev, ei_regions_);
                        refresh_cached_regions_locked();
                    }
                    if (ei_device_has_capability(dev, EI_DEVICE_CAP_SCROLL))
                    {
                        if (ei_scroll_ != nullptr)
                            ei_device_unref(ei_scroll_);
                        ei_scroll_ = ei_device_ref(dev);
                    }
                    if (ei_device_has_capability(dev, EI_DEVICE_CAP_TOUCH))
                    {
                        release_all_touches_locked();
                        if (ei_touch_ != nullptr)
                            ei_device_unref(ei_touch_);
                        ei_touch_ = ei_device_ref(dev);
                        ei_touch_emulating_ = false;
                        ei_touch_paused_ = false;
                        ei_collect_regions(dev, ei_touch_regions_);
                        refresh_cached_regions_locked();
                        tethrlink::println_stderr(
                            "INFO  libei touch 设备已添加（region={}，等待 RESUMED 后才注入触控）",
                            ei_touch_regions_.size());
                    }
                    if (ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD))
                    {
                        if (ei_kbd_ != nullptr)
                            ei_device_unref(ei_kbd_);
                        ei_kbd_ = ei_device_ref(dev);
                        ei_kbd_emulating_ = false;
                        tethrlink::println_stderr(
                            "INFO  libei 键盘设备已添加（键盘/组合键改走 EIS 异步注入）");
                    }
                }
                break;
            case EI_EVENT_DEVICE_PAUSED:
                if (struct ei_device *dev = ei_event_get_device(ev); dev != nullptr)
                {
                    if (dev == ei_abs_)
                        ei_abs_emulating_ = false;
                    if (dev == ei_touch_)
                    {
                        release_all_touches_locked();
                        ei_touch_paused_ = true;
                        ei_touch_emulating_ = false;
                        tethrlink::println_stderr( "WARN  libei touch 设备被合成器暂停");
                    }
                    if (dev == ei_kbd_)
                        ei_kbd_emulating_ = false;
                }
                break;
            case EI_EVENT_DEVICE_RESUMED:
                if (struct ei_device *dev = ei_event_get_device(ev); dev != nullptr)
                {
                    const bool is_abs = (dev == ei_abs_);
                    const bool is_scroll = (dev == ei_scroll_);
                    const bool is_touch = (dev == ei_touch_);
                    const bool is_kbd = (dev == ei_kbd_);
                    if (is_abs || is_scroll || is_touch || is_kbd)
                        ei_device_start_emulating(dev, ++ei_seq_);
                    if (is_kbd)
                        ei_kbd_emulating_ = true;
                    if (is_abs)
                    {
                        ei_abs_emulating_ = true;
                        ei_collect_regions(dev, ei_regions_);
                        refresh_cached_regions_locked();
                    }
                    if (is_touch)
                    {
                        ei_touch_paused_ = false;
                        ei_touch_emulating_ = true;
                        ei_collect_regions(dev, ei_touch_regions_);
                        refresh_cached_regions_locked();
                        tethrlink::println_stderr(
                            "INFO  libei touch 设备已恢复（region={}，触控可用）",
                            ei_touch_regions_.size());
                    }
                }
                break;
            case EI_EVENT_DEVICE_REMOVED:
                if (struct ei_device *dev = ei_event_get_device(ev); dev != nullptr)
                {
                    if (dev == ei_abs_)
                    {
                        ei_device_unref(ei_abs_);
                        ei_abs_ = nullptr;
                        ei_has_pos_ = false;
                        ei_abs_emulating_ = false;
                        ei_regions_.clear();
                        refresh_cached_regions_locked();
                    }
                    if (dev == ei_scroll_)
                    {
                        ei_device_unref(ei_scroll_);
                        ei_scroll_ = nullptr;
                        ei_scroll_active_ = false;
                    }
                    if (dev == ei_touch_)
                    {
                        release_all_touches_locked();
                        ei_device_unref(ei_touch_);
                        ei_touch_ = nullptr;
                        ei_touch_emulating_ = false;
                        ei_touch_paused_ = false;
                        ei_touch_regions_.clear();
                        refresh_cached_regions_locked();
                        tethrlink::println_stderr(
                            "WARN  libei touch 设备被移除（后续触控将回退 D-Bus，直到重新 RESUMED）");
                    }
                    if (dev == ei_kbd_)
                    {
                        ei_device_unref(ei_kbd_);
                        ei_kbd_ = nullptr;
                        ei_kbd_emulating_ = false;
                        tethrlink::println_stderr(
                            "WARN  libei 键盘设备被移除（键盘回退同步 D-Bus）");
                    }
                }
                break;
            case EI_EVENT_DISCONNECT:
                tethrlink::println_stderr( "WARN  libei 收到 EI_EVENT_DISCONNECT");
                ei_eis_mode_ = false;
                break;
            default: break;
            }
            ei_event_unref(ev);
        }
        ei_cv_.notify_all();
    }

    bool Session::setup_eis()
    {
        if (bus_ == nullptr || path_.empty() || stream_path_.empty())
            return false;

        {
            auto p = dbus_util::call(
                *bus_, dbus_util::kScreenCastBus, stream_path_, dbus_util::kPropertiesIface, "Get",
                g_variant_new("(ss)", dbus_util::kScreenCastStreamIface.data(), "Parameters"),
                "(v)");
            if (!p.is_ok())
            {
                tethrlink::println_stderr( "WARN  读取 stream Parameters 失败：{}", p.error().message);
            }
            else
            {
                GVariant *inner = g_variant_get_child_value(*p, 0);
                GVariant *dict = g_variant_get_variant(inner);
                char *mid = nullptr;
                if (g_variant_lookup(dict, "mapping-id", "s", &mid) && mid != nullptr)
                {
                    mapping_id_ = mid;
                    g_free(mid);
                }
                g_variant_unref(dict);
                g_variant_unref(inner);
            }
        }

        GVariantBuilder ob;
        g_variant_builder_init(&ob, G_VARIANT_TYPE("a{sv}"));
        GError *gerr = nullptr;
        GUnixFDList *fd_list = nullptr;
        GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(
            bus_->raw(), dbus_util::kRemoteDesktopBus.data(), path_.c_str(),
            dbus_util::kRemoteDesktopSessionIface.data(), "ConnectToEIS",
            g_variant_new("(a{sv})", &ob), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
            dbus_util::kDefaultTimeoutMs, nullptr, &fd_list, nullptr, &gerr);
        if (reply == nullptr)
        {
            tethrlink::println_stderr( "WARN  RemoteDesktop.ConnectToEIS 失败：{}",
                         gerr != nullptr ? gerr->message : "?");
            if (gerr != nullptr)
                g_error_free(gerr);
            return false;
        }
        std::int32_t handle = -1;
        g_variant_get(reply, "(h)", &handle);
        int fd = -1;
        if (fd_list != nullptr && handle >= 0)
            fd = g_unix_fd_list_get(fd_list, handle, &gerr);
        g_variant_unref(reply);
        if (fd_list != nullptr)
            g_object_unref(fd_list);
        if (fd < 0)
        {
            tethrlink::println_stderr( "WARN  ConnectToEIS 返回无效 fd handle={}", handle);
            return false;
        }

        int wake[2] = {-1, -1};
        if (::pipe2(wake, O_NONBLOCK | O_CLOEXEC) != 0)
        {
            ::close(fd);
            tethrlink::println_stderr( "WARN  EI 唤醒 pipe 创建失败：errno={}", errno);
            return false;
        }
        const int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);

        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            ei_ = ei_new_sender(this);
            // ★ 必须在 ei_setup_backend_fd 之前设置名称与日志回调：连接后再调会触发 libei
            //   "Bug: Client is already connected" 错误；记录 WARNING+ 防止协议异常静默丢失。
            if (ei_ != nullptr)
            {
                ei_log_set_priority(ei_, EI_LOG_PRIORITY_WARNING);
                ei_log_set_handler(ei_, [](struct ei *, enum ei_log_priority prio,
                                           const char *message, struct ei_log_context *) {
                    const char *lvl = (prio >= EI_LOG_PRIORITY_ERROR) ? "ERROR" : "WARN ";
                    tethrlink::println_stderr( "{} libei: {}", lvl, message != nullptr ? message : "");
                });
                ei_configure_name(ei_, "tethrlink");
            }
            if (ei_ == nullptr || ei_setup_backend_fd(ei_, fd) != 0)
            {
                tethrlink::println_stderr( "WARN  ei_setup_backend_fd 失败");
                if (ei_ != nullptr)
                {
                    ei_unref(ei_);
                    ei_ = nullptr;
                }
                ::close(fd);
                ::close(wake[0]);
                ::close(wake[1]);
                if (tfd >= 0)
                    ::close(tfd);
                return false;
            }
            ei_wake_r_ = wake[0];
            ei_wake_w_ = wake[1];
            ei_timer_fd_ = tfd;
            ei_stop_.store(false);
            ei_eis_mode_ = true;
            ei_has_pos_ = false;
            ei_abs_emulating_ = false;
            ei_kbd_emulating_ = false;
            ei_touch_emulating_ = false;
            ei_pump_once();
        }

        ei_thread_ = std::thread([this]() {
            while (!ei_stop_.load())
            {
                int efd = -1;
                {
                    std::lock_guard<std::mutex> lk(ei_mu_);
                    if (ei_ == nullptr)
                        break;
                    efd = ei_get_fd(ei_);
                }
                if (efd < 0)
                    break;
                struct pollfd pfds[3] = {
                    {efd, POLLIN, 0},
                    {ei_wake_r_, POLLIN, 0},
                    {ei_timer_fd_, POLLIN, 0},
                };
                const nfds_t nfds = ei_timer_fd_ >= 0 ? 3U : 2U;
                const int pr = ::poll(pfds, nfds, -1);
                if (ei_stop_.load())
                    break;
                if (pr < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (pfds[1].revents != 0)
                {
                    char buf[64];
                    while (::read(ei_wake_r_, buf, sizeof(buf)) > 0)
                    {
                    }
                }
                if (nfds == 3U && (pfds[2].revents & POLLIN) != 0)
                {
                    std::uint64_t exp = 0;
                    while (::read(ei_timer_fd_, &exp, sizeof(exp)) > 0)
                    {
                    }
                    std::lock_guard<std::mutex> lk(ei_mu_);
                    flush_due_touch_ups_locked(false);
                }
                if (pr > 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
                {
                    std::lock_guard<std::mutex> lk(ei_mu_);
                    ei_pump_once();
                }
            }
        });

        {
            std::unique_lock<std::mutex> lk(ei_mu_);
            // 镜像模式通常 <5ms 即可就绪；扩展模式需等 PipeWire 建起虚拟屏后 Mutter 才下发
            // EI region，因此这里只短等 300ms，后续由后台 ei_thread_ 动态接收 region 并无缝切换。
            ei_cv_.wait_for(lk, std::chrono::milliseconds(300), [this]() {
                const bool abs_ok = !mapping_id_.empty() && ei_abs_ != nullptr && ei_abs_emulating_
                                 && ei_regions_.count(mapping_id_) > 0;
                const bool touch_ok = ei_touch_ != nullptr && ei_touch_emulating_
                                   && (ei_touch_regions_.count(mapping_id_) > 0
                                       || ei_regions_.count(mapping_id_) > 0);
                return abs_ok && touch_ok;
            });
            const bool ready =
                ei_abs_ != nullptr && ei_abs_emulating_ && ei_regions_.count(mapping_id_) > 0;
            const bool scroll_ready = ei_scroll_ != nullptr;
            const bool touch_ready =
                ei_touch_ != nullptr && ei_touch_emulating_
                && (ei_touch_regions_.count(mapping_id_) > 0 || ei_regions_.count(mapping_id_) > 0);
            tethrlink::println_stderr(
                         "INFO  libei "
                         "通道初始化：pointer就绪={}，scroll就绪={}，touch就绪={}，mapping-id={}"
                         "，region数={}/{}",
                         ready, scroll_ready, touch_ready, mapping_id_, ei_regions_.size(),
                         ei_touch_regions_.size());
        }
        return true;
    }

    void Session::teardown_eis()
    {
        if (ei_wake_w_ >= 0)
        {
            const char b = 'x';
            (void)::write(ei_wake_w_, &b, 1);
        }
        ei_stop_.store(true);
        if (ei_thread_.joinable())
            ei_thread_.join();
        if (ei_wake_r_ >= 0)
        {
            ::close(ei_wake_r_);
            ei_wake_r_ = -1;
        }
        if (ei_wake_w_ >= 0)
        {
            ::close(ei_wake_w_);
            ei_wake_w_ = -1;
        }
        if (ei_timer_fd_ >= 0)
        {
            ::close(ei_timer_fd_);
            ei_timer_fd_ = -1;
        }
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            release_all_touches_locked();
            ei_regions_.clear();
            ei_touch_regions_.clear();
            has_cached_abs_region_ = false;
            has_cached_touch_region_ = false;
            ei_scroll_active_ = false;
            if (ei_touch_ != nullptr)
            {
                ei_device_unref(ei_touch_);
                ei_touch_ = nullptr;
            }
            if (ei_kbd_ != nullptr)
            {
                ei_device_unref(ei_kbd_);
                ei_kbd_ = nullptr;
            }
            if (ei_scroll_ != nullptr)
            {
                ei_device_unref(ei_scroll_);
                ei_scroll_ = nullptr;
            }
            if (ei_abs_ != nullptr)
            {
                ei_device_unref(ei_abs_);
                ei_abs_ = nullptr;
            }
            if (ei_seat_ != nullptr)
            {
                ei_seat_unref(ei_seat_);
                ei_seat_ = nullptr;
            }
            if (ei_ != nullptr)
            {
                ei_unref(ei_);
                ei_ = nullptr;
            }
            ei_eis_mode_ = false;
            ei_has_pos_ = false;
            ei_abs_emulating_ = false;
            ei_kbd_emulating_ = false;
            ei_touch_emulating_ = false;
            ei_touch_paused_ = false;
        }
    }

    bool Session::ei_locate_locked(float nx, float ny, double &out_x, double &out_y)
    {
        if (ei_abs_ == nullptr || !ei_eis_mode_ || !has_cached_abs_region_)
            return false;
        const auto &r = cached_abs_region_;
        const double cx = std::clamp(static_cast<double>(nx), 0.0, 1.0);
        const double cy = std::clamp(static_cast<double>(ny), 0.0, 1.0);
        // libei region 为半开区间 [x, x+w) × [y, y+h)，恰好落在 1.0 会触发 invalid x/y coordinates。
        const double max_x = r.x + std::max(0.0, r.w - 0.01);
        const double max_y = r.y + std::max(0.0, r.h - 0.01);
        out_x = std::clamp(r.x + cx * r.w, r.x, max_x);
        out_y = std::clamp(r.y + cy * r.h, r.y, max_y);
        return true;
    }

    bool Session::ei_locate_touch_locked(float nx, float ny, double &out_x, double &out_y)
    {
        if (ei_touch_ == nullptr || !ei_eis_mode_ || !has_cached_touch_region_)
            return false;
        const auto &r = cached_touch_region_;
        const double cx = std::clamp(static_cast<double>(nx), 0.0, 1.0);
        const double cy = std::clamp(static_cast<double>(ny), 0.0, 1.0);
        const double max_x = r.x + std::max(0.0, r.w - 0.01);
        const double max_y = r.y + std::max(0.0, r.h - 0.01);
        out_x = std::clamp(r.x + cx * r.w, r.x, max_x);
        out_y = std::clamp(r.y + cy * r.h, r.y, max_y);
        return true;
    }

}  // namespace tethrlink::rd
