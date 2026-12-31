#include "app/remote_desktop.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <print>
#include <thread>
#include <utility>
#include <vector>

#include "core/constants.hh"
#include "platform/linux/click_feedback.hh"
#include "platform/linux/rd/rd_internal.hh"
#include "core/safe_print.hh"

namespace tethrlink::rd
{

    // ── 原生多点触控（对齐 Windows InjectTouchInput 的按槽位合并 + 原子帧提交）──

    void Session::flush_touch_frame_locked()
    {
        if (ei_touch_ == nullptr || !ei_touch_emulating_ || ei_touch_paused_)
        {
            ei_pending_move_mask_ = 0;
            ei_touch_dirty_ = false;
            ei_touch_frame_slots_mask_ = 0;
            return;
        }
        std::uint16_t mask = static_cast<std::uint16_t>(ei_pending_move_mask_ & ei_active_mask_);
        ei_pending_move_mask_ = 0;
        while (mask != 0)
        {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            mask &= static_cast<std::uint16_t>(mask - 1U);
            if (ei_slots_[idx].handle != nullptr)
            {
                ei_touch_motion(ei_slots_[idx].handle, ei_slots_[idx].pending_x,
                                ei_slots_[idx].pending_y);
                ei_touch_dirty_ = true;
            }
        }
        if (ei_touch_dirty_)
        {
            ei_device_frame(ei_touch_, ei_now_us());
            ei_touch_dirty_ = false;
            ei_touch_frame_slots_mask_ = 0;
        }
    }

    void Session::flush_dbus_touch_moves()
    {
        if (dbus_pending_moves_.empty() || stream_path_.empty())
            return;
        for (const auto &[slot, mv] : dbus_pending_moves_)
        {
            if (dbus_touch_slots_.contains(slot))
            {
                notify_async("NotifyTouchMotion",
                             g_variant_new("(sudd)", stream_path_.c_str(),
                                           static_cast<guint32>(slot), mv.x, mv.y));
            }
        }
        dbus_pending_moves_.clear();
    }

    void Session::flush_touch_frame()
    {
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            const bool ei_touch_ready = ei_touch_ != nullptr && ei_touch_emulating_
                                     && !ei_touch_paused_ && has_cached_touch_region_;
            if (ei_touch_ready)
            {
                flush_touch_frame_locked();
                return;
            }
        }
        flush_dbus_touch_moves();
    }

    /**
 * 触控视觉反馈包装层：直接复用 `touch_event_impl` 算出的全局坐标，消除 250Hz 下的二次加锁与二次查表。
 */
    auto Session::touch_event(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                              bool commit) -> bool
    {
        double gx = 0.0;
        double gy = 0.0;
        const bool ok = touch_event_impl(phase, slot, nx, ny, commit, gx, gy);
        if (!ok || !ClickFeedback::enabled())
            return ok;

        if (phase == 3)
        {
            if (slot == 255)
                ClickFeedback::instance().clear_touches();
            else
                ClickFeedback::instance().touch_cancel_slot(slot);
            return ok;
        }

        if (phase == 0)
            ClickFeedback::instance().touch_down(slot, gx, gy);
        else if (phase == 1)
            ClickFeedback::instance().touch_move(slot, gx, gy);
        else if (phase == 2)
            ClickFeedback::instance().touch_up(slot, gx, gy);
        return ok;
    }

    auto Session::touch_event_impl(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                                   bool commit, double &out_gx, double &out_gy) -> bool
    {
        if (phase != 3 && (!std::isfinite(nx) || !std::isfinite(ny)))
            return false;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            const bool ei_touch_ready = ei_touch_ != nullptr && ei_touch_emulating_
                                     && !ei_touch_paused_ && has_cached_touch_region_;
            if (!ei_touch_ready)
            {
                static int not_ready_diag = 0;
                if (++not_ready_diag <= 5 || not_ready_diag % 100 == 0)
                {
                    tethrlink::println_stderr(
                        "WARN  EIS 触控未就绪，回退 D-Bus 注入：touch={} emulating={} paused={} "
                        "region={}（第 {} 次）",
                        ei_touch_ != nullptr, ei_touch_emulating_, ei_touch_paused_,
                        has_cached_touch_region_, not_ready_diag);
                }
            }
            if (ei_touch_ready)
            {
                // 曾经落在 D-Bus 回退路径上的残留触点必须在 EIS 就绪后抬起：
                // 否则它们会一直按在合成器里，表现为单指点击/滑动全部失效，只能重连恢复。
                if (!dbus_touch_slots_.empty() || !dbus_pending_moves_.empty())
                {
                    dbus_pending_moves_.clear();
                    if (!stream_path_.empty())
                    {
                        for (const std::uint8_t stale_slot : dbus_touch_slots_)
                        {
                            notify_async(
                                "NotifyTouchUp",
                                g_variant_new("(u)", static_cast<guint32>(stale_slot)));
                        }
                    }
                    dbus_touch_slots_.clear();
                }
                if (phase == 3)
                {
                    if (ei_pending_move_mask_ != 0)
                        flush_touch_frame_locked();
                    if (slot == 255)
                    {
                        release_all_touches_locked();
                    }
                    else if (slot < kMaxEiTouchSlots)
                    {
                        const std::uint16_t slot_bit = static_cast<std::uint16_t>(1U << slot);
                        if ((ei_deferred_up_mask_ & slot_bit) != 0)
                        {
                            ei_deferred_up_mask_ =
                                static_cast<std::uint16_t>(ei_deferred_up_mask_ & ~slot_bit);
                            arm_touch_timer_locked();
                        }
                        ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~slot_bit);
                        if ((ei_active_mask_ & slot_bit) != 0)
                        {
                            if (ei_touch_dirty_ && (ei_touch_frame_slots_mask_ & slot_bit) != 0)
                                flush_touch_frame_locked();
                            if (ei_slots_[slot].handle != nullptr)
                            {
                                ei_touch_cancel(ei_slots_[slot].handle);
                                ei_touch_unref(ei_slots_[slot].handle);
                                ei_slots_[slot].handle = nullptr;
                            }
                            ei_active_mask_ =
                                static_cast<std::uint16_t>(ei_active_mask_ & ~slot_bit);
                            ei_touch_dirty_ = true;
                            ei_touch_frame_slots_mask_ |= slot_bit;
                        }
                    }
                    if (commit)
                        flush_touch_frame_locked();
                    ++sent_;
                    return true;
                }

                if (slot >= kMaxEiTouchSlots)
                    return false;
                const std::uint16_t slot_bit = static_cast<std::uint16_t>(1U << slot);

                if (phase == 2)
                {
                    (void)ei_locate_touch_locked(nx, ny, out_gx, out_gy);
                    if ((ei_pending_move_mask_ & slot_bit) != 0
                        || (ei_touch_dirty_ && (ei_touch_frame_slots_mask_ & slot_bit) != 0))
                    {
                        flush_touch_frame_locked();
                    }
                    if ((ei_active_mask_ & slot_bit) != 0)
                    {
                        // 仅对“原地未移动的极速轻点”保留 55ms 驻留防 Chrome 丢点；
                        // 只要发生过位移（滑屏/甩动/拖动），立即零延迟抬指，完整保留 Wayland 惯性滚动速度！
                        constexpr auto kMinTapDwell = std::chrono::milliseconds(55);
                        const bool is_stationary_tap = (ei_moved_mask_ & slot_bit) == 0;
                        if (is_stationary_tap && ei_timer_fd_ >= 0)
                        {
                            const auto deadline = ei_slots_[slot].down_at + kMinTapDwell;
                            if (std::chrono::steady_clock::now() < deadline)
                            {
                                ei_slots_[slot].deferred_up_at = deadline;
                                ei_deferred_up_mask_ |= slot_bit;
                                arm_touch_timer_locked();
                                ++sent_;
                                return true;
                            }
                        }
                        if ((ei_deferred_up_mask_ & slot_bit) != 0)
                        {
                            ei_deferred_up_mask_ =
                                static_cast<std::uint16_t>(ei_deferred_up_mask_ & ~slot_bit);
                            arm_touch_timer_locked();
                        }
                        ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~slot_bit);
                        if (ei_slots_[slot].handle != nullptr)
                        {
                            ei_touch_up(ei_slots_[slot].handle);
                            ei_touch_unref(ei_slots_[slot].handle);
                            ei_slots_[slot].handle = nullptr;
                        }
                        ei_active_mask_ = static_cast<std::uint16_t>(ei_active_mask_ & ~slot_bit);
                        ei_touch_dirty_ = true;
                        ei_touch_frame_slots_mask_ |= slot_bit;
                    }
                    if (commit)
                        flush_touch_frame_locked();
                    ++sent_;
                    return true;
                }

                double x = 0.0;
                double y = 0.0;
                if (!ei_locate_touch_locked(nx, ny, x, y))
                {
                    ++failed_;
                    static int fail_diag = 0;
                    if (++fail_diag <= 5 || fail_diag % 100 == 0)
                    {
                        tethrlink::println_stderr(
                                     "WARN  ei_locate_touch 失败（mapping-id={}，regions={}）",
                                     mapping_id_, ei_touch_regions_.size());
                    }
                    return false;
                }
                out_gx = x;
                out_gy = y;

                if (phase == 0)
                {
                    if (!held_.empty())
                    {
                        release_held_buttons_locked();
                        static int auto_rel_diag = 0;
                        if (++auto_rel_diag <= 5 || auto_rel_diag % 50 == 0)
                            tethrlink::println_stderr( "INFO  触控开始前已释放残留鼠标按键（第 {} 次）",
                                         auto_rel_diag);
                    }
                    if ((ei_deferred_up_mask_ & slot_bit) != 0)
                        flush_slot_deferred_up_locked(slot);
                    if ((ei_pending_move_mask_ & slot_bit) != 0
                        || (ei_touch_dirty_ && (ei_touch_frame_slots_mask_ & slot_bit) != 0))
                    {
                        flush_touch_frame_locked();
                    }
                    if ((ei_active_mask_ & slot_bit) != 0)
                    {
                        if (ei_slots_[slot].handle != nullptr)
                        {
                            // 用 ei_touch_up 而非 ei_touch_cancel 收尾同槽残留，避免 Wayland
                            // 把同窗口上其它正在进行的触点一并取消。
                            ei_touch_up(ei_slots_[slot].handle);
                            ei_touch_unref(ei_slots_[slot].handle);
                            ei_slots_[slot].handle = nullptr;
                        }
                        ei_active_mask_ = static_cast<std::uint16_t>(ei_active_mask_ & ~slot_bit);
                        ei_pending_move_mask_ =
                            static_cast<std::uint16_t>(ei_pending_move_mask_ & ~slot_bit);
                        ei_touch_dirty_ = true;
                        flush_touch_frame_locked();
                    }
                    struct ei_touch *t = ei_device_touch_new(ei_touch_);
                    if (t == nullptr)
                    {
                        ++failed_;
                        return false;
                    }
                    ei_touch_down(t, x, y);
                    ei_slots_[slot].handle = t;
                    ei_slots_[slot].down_x = x;
                    ei_slots_[slot].down_y = y;
                    ei_slots_[slot].down_at = std::chrono::steady_clock::now();
                    ei_active_mask_ |= slot_bit;
                    ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~slot_bit);
                    ei_touch_dirty_ = true;
                    ei_touch_frame_slots_mask_ |= slot_bit;
                    if (commit)
                        flush_touch_frame_locked();
                    ++sent_;
                    return true;
                }

                if (phase == 1)
                {
                    if ((ei_deferred_up_mask_ & slot_bit) != 0)
                        flush_slot_deferred_up_locked(slot);
                    if ((ei_active_mask_ & slot_bit) == 0)
                    {
                        struct ei_touch *t = ei_device_touch_new(ei_touch_);
                        if (t == nullptr)
                        {
                            ++failed_;
                            return false;
                        }
                        ei_touch_down(t, x, y);
                        ei_slots_[slot].handle = t;
                        ei_slots_[slot].down_x = x;
                        ei_slots_[slot].down_y = y;
                        ei_slots_[slot].down_at = std::chrono::steady_clock::now();
                        ei_active_mask_ |= slot_bit;
                        ei_moved_mask_ |= slot_bit;
                        ei_touch_dirty_ = true;
                        ei_touch_frame_slots_mask_ |= slot_bit;
                    }
                    else
                    {
                        ei_slots_[slot].pending_x = x;
                        ei_slots_[slot].pending_y = y;
                        ei_pending_move_mask_ |= slot_bit;
                        // 仅实际移动超过 10 逻辑像素才视为滑屏/甩动（零延迟抬指保惯性）；
                        // 轻点时的 2~8px 指腹微抖保留 55ms 驻留，防 Chrome/Electron/XWayland 漏点。
                        const double ddx = x - ei_slots_[slot].down_x;
                        const double ddy = y - ei_slots_[slot].down_y;
                        if (ddx * ddx + ddy * ddy >= 100.0)
                            ei_moved_mask_ |= slot_bit;
                    }
                    if (commit)
                        flush_touch_frame_locked();
                    ++sent_;
                    return true;
                }
                return false;
            }
        }

        const auto [dx, dy] = to_stream_pixels(nx, ny);
        out_gx = dx;
        out_gy = dy;

        // D-Bus 回退虚拟触摸设备（同样做同批 Move 合并，避免淹没 dbus-daemon）
        if (stream_path_.empty())
            return false;
        if (phase == 3)
        {
            dbus_pending_moves_.clear();
            if (slot == 255)
            {
                for (const std::uint8_t active_slot : dbus_touch_slots_)
                {
                    notify_async("NotifyTouchUp",
                                 g_variant_new("(u)", static_cast<guint32>(active_slot)));
                }
                dbus_touch_slots_.clear();
            }
            else if (dbus_touch_slots_.erase(slot) > 0)
            {
                notify_async("NotifyTouchUp", g_variant_new("(u)", static_cast<guint32>(slot)));
            }
            return true;
        }
        if (phase == 2)
        {
            if (auto it = dbus_pending_moves_.find(slot); it != dbus_pending_moves_.end())
            {
                notify_async("NotifyTouchMotion",
                             g_variant_new("(sudd)", stream_path_.c_str(),
                                           static_cast<guint32>(slot), it->second.x, it->second.y));
                dbus_pending_moves_.erase(it);
            }
            if (dbus_touch_slots_.erase(slot) > 0)
                notify_async("NotifyTouchUp", g_variant_new("(u)", static_cast<guint32>(slot)));
            return true;
        }
        const auto [x, y] = to_stream_pixels(nx, ny);
        if (phase == 0)
        {
            if (!held_.empty())
            {
                release_held_buttons();
                static int dbus_auto_rel_diag = 0;
                if (++dbus_auto_rel_diag <= 5 || dbus_auto_rel_diag % 50 == 0)
                    tethrlink::println_stderr( "INFO  D-Bus 触控前已释放残留鼠标按键（第 {} 次）",
                                 dbus_auto_rel_diag);
            }
            dbus_pending_moves_.erase(slot);
            if (dbus_touch_slots_.contains(slot))
                notify_async("NotifyTouchUp", g_variant_new("(u)", static_cast<guint32>(slot)));
            dbus_touch_slots_.insert(slot);
            notify_async("NotifyTouchDown", g_variant_new("(sudd)", stream_path_.c_str(),
                                                          static_cast<guint32>(slot), x, y));
            return true;
        }
        if (phase == 1)
        {
            if (!dbus_touch_slots_.contains(slot))
            {
                dbus_touch_slots_.insert(slot);
                notify_async("NotifyTouchDown", g_variant_new("(sudd)", stream_path_.c_str(),
                                                              static_cast<guint32>(slot), x, y));
            }
            else if (commit)
            {
                dbus_pending_moves_.erase(slot);
                notify_async("NotifyTouchMotion", g_variant_new("(sudd)", stream_path_.c_str(),
                                                                static_cast<guint32>(slot), x, y));
            }
            else
            {
                dbus_pending_moves_[slot] = PendingTouchMove{x, y};
            }
            return true;
        }
        return false;
    }

    void Session::reconcile_input_state(std::uint16_t client_touch_mask,
                                        std::uint8_t client_mouse_mask)
    {
        std::uint16_t cleared_touch_mask = 0;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            // 仅释放客户端已明确不再按住、且不在正常 55ms 轻点驻留期内的孤儿触点。
            const std::uint16_t orphaned = static_cast<std::uint16_t>(
                ei_active_mask_ & ~client_touch_mask & ~ei_deferred_up_mask_);
            if (orphaned != 0)
            {
                std::uint16_t m = orphaned;
                while (m != 0)
                {
                    const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
                    const std::uint16_t bit = static_cast<std::uint16_t>(1U << idx);
                    m &= static_cast<std::uint16_t>(m - 1U);
                    if (ei_slots_[idx].handle != nullptr)
                    {
                        ei_touch_up(ei_slots_[idx].handle);
                        ei_touch_unref(ei_slots_[idx].handle);
                        ei_slots_[idx].handle = nullptr;
                    }
                    ei_active_mask_ = static_cast<std::uint16_t>(ei_active_mask_ & ~bit);
                    ei_pending_move_mask_ =
                        static_cast<std::uint16_t>(ei_pending_move_mask_ & ~bit);
                    ei_moved_mask_ = static_cast<std::uint16_t>(ei_moved_mask_ & ~bit);
                }
                ei_touch_dirty_ = true;
                flush_touch_frame_locked();
                cleared_touch_mask = orphaned;
            }
            // 对账左/右/中鼠标键（bit0..2）：防止丢 BUTTON_UP 导致指针长期按住抢占触控。
            if (!held_.empty() && ei_abs_ != nullptr)
            {
                bool released_btn = false;
                for (std::uint8_t idx = 0; idx < 3; ++idx)
                {
                    if ((client_mouse_mask & (1U << idx)) != 0U)
                        continue;
                    const std::uint16_t code = proto::button_to_evdev(idx);
                    if (code != 0 && held_.erase(code) > 0)
                    {
                        ei_device_button_button(ei_abs_, code, false);
                        released_btn = true;
                    }
                }
                if (released_btn)
                    ei_device_frame(ei_abs_, ei_now_us());
            }
        }
        // 无论当前走 EIS 还是 D-Bus 回退，都清理 D-Bus 路径上客户端已不再按住的残留触点。
        if (!dbus_touch_slots_.empty() && !stream_path_.empty())
        {
            for (auto it = dbus_touch_slots_.begin(); it != dbus_touch_slots_.end();)
            {
                const std::uint8_t slot = *it;
                const bool kept = (slot < 10U) && ((client_touch_mask & (1U << slot)) != 0U);
                if (!kept)
                {
                    dbus_pending_moves_.erase(slot);
                    notify_async("NotifyTouchUp", g_variant_new("(u)", static_cast<guint32>(slot)));
                    if (slot < 16U)
                        cleared_touch_mask |= static_cast<std::uint16_t>(1U << slot);
                    it = dbus_touch_slots_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        if (cleared_touch_mask != 0)
        {
            if (ClickFeedback::enabled())
            {
                std::uint16_t m = cleared_touch_mask;
                while (m != 0)
                {
                    const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
                    m &= static_cast<std::uint16_t>(m - 1U);
                    ClickFeedback::instance().touch_cancel_slot(static_cast<std::uint8_t>(idx));
                }
            }
            static int reconcile_diag = 0;
            if (++reconcile_diag <= 10 || reconcile_diag % 50 == 0)
            {
                tethrlink::println_stderr(
                             "INFO  UDP 输入状态对账自动释放残留触点 mask=0x{:x}（第 {} 次）",
                             cleared_touch_mask, reconcile_diag);
            }
        }
    }

    // ── 键盘与文本输入 ────────────────────────────────────────────────────────

    auto Session::key_hid(std::uint8_t usage, bool pressed, std::uint8_t modifiers) -> bool
    {
        const std::uint16_t code = detail::hid_to_evdev(usage);
        if (code == 0)
            return false;

        static constexpr std::array<std::pair<std::uint8_t, std::uint16_t>, 4> kMods{{
            {0x01, 29},   // Ctrl
            {0x02, 42},   // Shift
            {0x04, 56},   // Alt
            {0x08, 125},  // Meta
        }};
        const auto send = [this](std::uint32_t kc, bool down) {
            // 有 EIS 键盘设备时直接走 libei Unix socket（非阻塞），避免每次按键/修饰键
            // 同步 D-Bus invoke（往返几百微秒到毫秒）占住输入锁并拖慢组合键和触控。
            if (ei_eis_mode_.load(std::memory_order_relaxed) && ei_kbd_ != nullptr)
            {
                std::lock_guard<std::mutex> lk(ei_mu_);
                if (ei_kbd_emulating_)
                {
                    ei_device_keyboard_key(ei_kbd_, kc, down);
                    ei_device_frame(ei_kbd_, ei_now_us());
                    return true;
                }
            }
            return invoke("NotifyKeyboardKeycode", g_variant_new("(ub)", kc, down ? TRUE : FALSE));
        };

        const auto bit_for_usage = [](std::uint8_t u) -> std::uint8_t {
            switch (u)
            {
                case 0xE0: case 0xE4: return 0x01;  // Left/Right Ctrl
                case 0xE1: case 0xE5: return 0x02;  // Left/Right Shift
                case 0xE2: case 0xE6: return 0x04;  // Left/Right Alt
                case 0xE3: case 0xE7: return 0x08;  // Left/Right Meta
                default: return 0;
            }
        };
        const std::uint8_t phys_bit = bit_for_usage(usage);

        bool ok = true;
        if (pressed)
        {
            for (const auto &[bit, kc] : kMods)
            {
                if (bit == phys_bit)
                {
                    if ((phys_mod_bits_ & bit) == 0)
                    {
                        phys_mod_bits_ |= static_cast<std::uint8_t>(bit);
                        held_keys_.insert(kc);
                        (void)send(kc, true);
                    }
                }
                else if ((modifiers & bit) != 0 && (auto_mod_bits_ & bit) == 0)
                {
                    auto_mod_bits_ |= static_cast<std::uint8_t>(bit);
                    if ((phys_mod_bits_ & bit) == 0)
                    {
                        held_keys_.insert(kc);
                        (void)send(kc, true);
                    }
                }
            }
            if (phys_bit == 0)
            {
                held_keys_.insert(code);
                ok = send(code, true);
            }
        }
        else
        {
            if (phys_bit != 0)
            {
                for (const auto &[bit, kc] : kMods)
                {
                    if (bit == phys_bit)
                    {
                        phys_mod_bits_ &= static_cast<std::uint8_t>(~bit);
                        auto_mod_bits_ &= static_cast<std::uint8_t>(~bit);
                        (void)send(kc, false);
                        held_keys_.erase(kc);
                        break;
                    }
                }
            }
            else
            {
                ok = send(code, false);
                held_keys_.erase(code);
                // 自动补按的修饰键只服务于当前这次按键：普通键抬起时全部回收，
                // 不再依赖 ACTION_UP 是否仍带 modifiers 位。部分外接键盘/ROM 在
                // 抬键时 metaState 会丢修饰位，旧逻辑会把 Ctrl/Alt 永久按在远端。
                for (const auto &[bit, kc] : kMods)
                {
                    if ((auto_mod_bits_ & bit) != 0)
                    {
                        auto_mod_bits_ &= static_cast<std::uint8_t>(~bit);
                        if ((phys_mod_bits_ & bit) == 0)
                        {
                            (void)send(kc, false);
                            held_keys_.erase(kc);
                        }
                    }
                }
            }
        }
        return ok;
    }

    auto Session::key_codepoint(std::uint32_t cp) -> bool
    {
        if (!detail::is_keysym_injectable(cp))
            return false;
        const std::uint32_t keysym = detail::keysym_for_codepoint(cp);
        // 文本/输入法字符：down/up 异步排队到同一 D-Bus 连接，GLib 保证顺序；
        // 不再逐字符阻塞等两次同步返回，避免连续打字/长文本粘贴卡住输入线程。
        notify_async("NotifyKeyboardKeysym", g_variant_new("(ub)", keysym, TRUE));
        notify_async("NotifyKeyboardKeysym", g_variant_new("(ub)", keysym, FALSE));
        return true;
    }

    void Session::set_clipboard_paste_hooks(std::function<bool(std::string_view)> writer,
                                            std::function<void(std::string_view)> marker)
    {
        paste_writer_ = std::move(writer);
        paste_marker_ = std::move(marker);
    }

    auto Session::input_text(std::string_view utf8) -> bool
    {
        constexpr std::size_t kMaxTextBytes = 4096;
        if (utf8.empty() || utf8.size() > kMaxTextBytes)
            return false;
        std::vector<std::uint32_t> cps;
        cps.reserve(utf8.size());
        if (!detail::decode_utf8(utf8, cps) || cps.empty())
            return false;

        const bool all_ascii_printable = std::all_of(
            cps.begin(), cps.end(), [](std::uint32_t cp) { return cp >= 0x20U && cp <= 0x7EU; });
        if (all_ascii_printable)
        {
            bool ok = true;
            for (const auto cp : cps)
                ok = key_codepoint(cp) && ok;
            return ok;
        }

        if (paste_writer_)
        {
            if (paste_marker_)
                paste_marker_(utf8);
            if (paste_writer_(utf8))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const bool down = key_hid(0x49, true, 0x02);
                (void)key_hid(0x49, false, 0);
                return down;
            }
        }

        constexpr char kHex[] = "0123456789abcdef";
        bool ok = true;
        for (const auto cp : cps)
        {
            if (cp >= 0x20U && cp <= 0x7EU)
            {
                ok = key_codepoint(cp) && ok;
            }
            else if (cp == '\n' || cp == '\r')
            {
                (void)key_hid(0x28, true, 0);
                ok = key_hid(0x28, false, 0) && ok;
            }
            else
            {
                (void)key_hid(0x18, true, 0x03);
                (void)key_hid(0x18, false, 0);
                char hexbuf[8]{};
                int n = 0;
                std::uint32_t v = cp;
                do
                {
                    hexbuf[n++] = kHex[v & 0xFU];
                    v >>= 4U;
                } while (v != 0 && n < 8);
                for (int i = n - 1; i >= 0; --i)
                    (void)key_codepoint(static_cast<std::uint32_t>(hexbuf[i]));
                (void)key_hid(0x28, true, 0);
                ok = key_hid(0x28, false, 0) && ok;
            }
        }
        return ok;
    }

}  // namespace tethrlink::rd
