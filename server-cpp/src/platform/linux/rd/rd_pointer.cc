#include "app/remote_desktop.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <print>

#include "core/constants.hh"
#include "platform/linux/click_feedback.hh"
#include "core/safe_print.hh"

namespace tethrlink::rd
{

    // ── 坐标 ──────────────────────────────────────────────────────────────────

    auto Session::to_stream_pixels(float nx, float ny) const noexcept -> std::pair<double, double>
    {
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return {0.0, 0.0};
        const double cx = std::clamp(static_cast<double>(nx), 0.0, 1.0);
        const double cy = std::clamp(static_cast<double>(ny), 0.0, 1.0);
        return {cx * static_cast<double>(width_), cy * static_cast<double>(height_)};
    }

    // ── 指针 ──────────────────────────────────────────────────────────────────

    auto Session::move_to(float nx, float ny) -> bool
    {
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return false;
        last_nx_ = nx;
        last_ny_ = ny;
        const auto [x, y] = to_stream_pixels(nx, ny);
        pending_x_ = x;
        pending_y_ = y;
        has_pending_ = true;
        return true;
    }

    auto Session::flush_pending() -> bool
    {
        if (!has_pending_)
            return false;
        has_pending_ = false;
        last_motion_at_ = std::chrono::steady_clock::now();
        has_sent_motion_ = true;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            double x = 0.0;
            double y = 0.0;
            if (!ei_locate_locked(static_cast<float>(pending_x_ / (width_ > 0 ? width_ : 1)),
                                  static_cast<float>(pending_y_ / (height_ > 0 ? height_ : 1)), x,
                                  y))
            {
                ++failed_;
                static bool logged_no_region = false;
                if (!logged_no_region)
                {
                    logged_no_region = true;
                    tethrlink::println_stderr(
                        "WARN  EI 找不到 stream 对应 region（mapping-id={}），已拒绝本次移动",
                        mapping_id_);
                }
                return false;
            }
            ei_device_pointer_motion_absolute(ei_abs_, x, y);
            ei_device_frame(ei_abs_, ei_now_us());
            ei_has_pos_ = true;
            ++sent_;
            return true;
        }
        notify_async("NotifyPointerMotionAbsolute",
                     g_variant_new("(sdd)", stream_path_.c_str(), pending_x_, pending_y_));
        return true;
    }

    auto Session::motion_absolute(float nx, float ny) -> bool
    {
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return false;
        last_nx_ = nx;
        last_ny_ = ny;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            double x = 0.0;
            double y = 0.0;
            if (!ei_locate_locked(nx, ny, x, y))
                return false;
            ei_device_pointer_motion_absolute(ei_abs_, x, y);
            ei_device_frame(ei_abs_, ei_now_us());
            ei_has_pos_ = true;
            ++sent_;
            return true;
        }
        const auto [x, y] = to_stream_pixels(nx, ny);
        notify_async("NotifyPointerMotionAbsolute",
                     g_variant_new("(sdd)", stream_path_.c_str(), x, y));
        return true;
    }

    auto Session::move_relative(double dx, double dy) -> bool
    {
        if (!std::isfinite(dx) || !std::isfinite(dy))
            return false;
        if (dx == 0.0 && dy == 0.0)
            return true;
        // 丢弃尚未发出的绝对位置，避免残留的绝对 Move 把相对移动后的光标拽回去。
        has_pending_ = false;
        double sx = dx;
        double sy = dy;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            if (has_cached_abs_region_ && width_ > 0 && height_ > 0)
            {
                sx = dx * (cached_abs_region_.w / static_cast<double>(width_));
                sy = dy * (cached_abs_region_.h / static_cast<double>(height_));
            }
            // 相对位移本身已驱动 Mutter 指针移动，标记已落位，避免后续点击被 !ei_has_pos_ 拦截。
            ei_has_pos_ = true;
        }
        notify_async("NotifyPointerMotionRelative", g_variant_new("(dd)", sx, sy));
        return true;
    }

    void Session::resolve_logical_pos(float nx, float ny, bool for_touch, double &out_gx,
                                      double &out_gy)
    {
        out_gx = 0.0;
        out_gy = 0.0;
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return;
        const double cx = std::clamp(static_cast<double>(nx), 0.0, 1.0);
        const double cy = std::clamp(static_cast<double>(ny), 0.0, 1.0);

        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            const EisRegionRect *r = nullptr;
            if (for_touch)
            {
                if (has_cached_touch_region_)
                    r = &cached_touch_region_;
                else if (has_cached_abs_region_)
                    r = &cached_abs_region_;
            }
            else
            {
                if (has_cached_abs_region_)
                    r = &cached_abs_region_;
                else if (has_cached_touch_region_)
                    r = &cached_touch_region_;
            }
            if (r != nullptr)
            {
                out_gx = r->x + cx * r->w;
                out_gy = r->y + cy * r->h;
                return;
            }
        }

        // D-Bus 回退（无 EIS region 时）：主屏/镜像流原点即 (0,0) 的全局逻辑坐标。
        const auto [sx, sy] = to_stream_pixels(nx, ny);
        out_gx = sx;
        out_gy = sy;
    }

    auto Session::button(std::uint8_t idx, bool pressed) -> bool
    {
        const bool ok = button_impl(idx, pressed);
        if (ok && pressed && ClickFeedback::enabled())
        {
            double gx = 0.0;
            double gy = 0.0;
            resolve_logical_pos(last_nx_, last_ny_, false, gx, gy);
            ClickFeedback::instance().mouse_click(proto::button_to_evdev(idx), gx, gy);
        }
        return ok;
    }

    auto Session::button_impl(std::uint8_t idx, bool pressed) -> bool
    {
        const std::uint16_t code = proto::button_to_evdev(idx);
        if (code == 0)
            return false;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            if (ei_abs_ == nullptr)
            {
                ++failed_;
                return false;
            }
            if (!ei_has_pos_)
            {
                ++failed_;
                static bool logged_drop_click = false;
                if (!logged_drop_click)
                {
                    logged_drop_click = true;
                    tethrlink::println_stderr( "WARN  扩展屏尚未成功落位，已拦截裸按键（防止误点主屏）");
                }
                return false;
            }
            // 按下鼠标键前先清理可能残留未抬起的触点（避免合成器抢占或卡触控槽位）
            if (pressed)
            {
                if (ei_active_mask_ != 0)
                    release_all_touches_locked();
                release_dbus_touches();
                held_.insert(code);
            }
            else
            {
                held_.erase(code);
            }
            ei_device_button_button(ei_abs_, code, pressed);
            ei_device_frame(ei_abs_, ei_now_us());
            ++sent_;
            return true;
        }
        if (pressed)
        {
            release_dbus_touches();
            held_.insert(code);
        }
        else
        {
            held_.erase(code);
        }
        return invoke("NotifyPointerButton",
                      g_variant_new("(ib)", static_cast<int>(code), pressed ? TRUE : FALSE));
    }

    void Session::axis(float dx, float dy)
    {
        static const bool smooth_enabled = ::getenv("TETHRLINK_SMOOTH_SCROLL") != nullptr;

        if (smooth_enabled)
        {
            if (!axis_probe_done_)
            {
                axis_probe_done_ = true;
                axis_smooth_ok_ = invoke("NotifyPointerAxis",
                                         g_variant_new("(sdd)", stream_path_.c_str(), 0.0, 0.0));
                tethrlink::println_stderr( "{} NotifyPointerAxis {}（滚动方式：{}）",
                             axis_smooth_ok_ ? "INFO " : "WARN ",
                             axis_smooth_ok_ ? "可用" : "不可用",
                             axis_smooth_ok_ ? "平滑" : "离散，回退");
            }
            if (axis_smooth_ok_)
            {
                const double sx = static_cast<double>(dx)
                                * static_cast<double>(kScrollUnitsPerScreen)
                                * static_cast<double>(kScrollDirection);
                const double sy = static_cast<double>(dy)
                                * static_cast<double>(kScrollUnitsPerScreen)
                                * static_cast<double>(kScrollDirection);
                if (sx == 0.0 && sy == 0.0)
                    return;
                notify_async("NotifyPointerAxis",
                             g_variant_new("(sdd)", stream_path_.c_str(), sx, sy));
                return;
            }
        }

        if (ei_eis_mode_)
        {
            static const bool force_discrete = ::getenv("TETHRLINK_DISCRETE_SCROLL") != nullptr;
            std::lock_guard<std::mutex> lk(ei_mu_);
            if (ei_scroll_ != nullptr)
            {
                if (!force_discrete)
                {
                    // Wayland/libei 像素级连续平滑滚动（对齐 Windows 高精度 WHEEL_DELTA 与单指滑屏手感）：
                    // 每帧滑动直接注入亚像素 delta（1 格 ≈ 15 轴单位，一屏 ≈ 260 单位），
                    // 告别旧版按 120 整数倍截断的“憋 72px 跳三行”阶梯顿挫。
                    constexpr double kSmoothPxPerScreen = 260.0;
                    const double sx = static_cast<double>(dx) * kSmoothPxPerScreen
                                    * static_cast<double>(kScrollDirection);
                    const double sy = static_cast<double>(dy) * kSmoothPxPerScreen
                                    * static_cast<double>(kScrollDirection);
                    if (std::abs(sx) < 1e-4 && std::abs(sy) < 1e-4)
                        return;
                    ei_device_scroll_delta(ei_scroll_, sx, sy);
                    ei_device_frame(ei_scroll_, ei_now_us());
                    ei_scroll_active_ = true;
                    ++sent_;
                    return;
                }
                accum_x_ += dx * kScrollNotchesPerScreen * 120.0F * kScrollDirection;
                accum_y_ += dy * kScrollNotchesPerScreen * 120.0F * kScrollDirection;
                const auto sx = static_cast<std::int32_t>(std::trunc(accum_x_ / 120.0F) * 120.0F);
                const auto sy = static_cast<std::int32_t>(std::trunc(accum_y_ / 120.0F) * 120.0F);
                if (sx == 0 && sy == 0)
                    return;
                accum_x_ -= static_cast<float>(sx);
                accum_y_ -= static_cast<float>(sy);
                ei_device_scroll_discrete(ei_scroll_, sx, sy);
                ei_device_frame(ei_scroll_, ei_now_us());
                ++sent_;
                return;
            }
        }

        accum_x_ += dx * kScrollNotchesPerScreen;
        accum_y_ += dy * kScrollNotchesPerScreen;

        const float steps_x = std::trunc(accum_x_);
        const float steps_y = std::trunc(accum_y_);
        if (steps_x == 0.0F && steps_y == 0.0F)
            return;
        accum_x_ -= steps_x;
        accum_y_ -= steps_y;

        if (steps_y != 0.0F)
        {
            const auto n = static_cast<int>(steps_y * kScrollDirection);
            notify_async("NotifyPointerAxisDiscrete", g_variant_new("(ui)", kAxisVertical, n));
        }
        if (steps_x != 0.0F)
        {
            const auto n = static_cast<int>(steps_x * kScrollDirection);
            notify_async("NotifyPointerAxisDiscrete", g_variant_new("(ui)", kAxisHorizontal, n));
        }
    }

    void Session::wheel(float dx, float dy)
    {
        if (!std::isfinite(dx) || !std::isfinite(dy))
            return;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            if (ei_scroll_ != nullptr)
            {
                // 小数高精度滚轮（触控板 / 顺滑滚轮）走像素连续 delta；
                // 整数格物理鼠标滚轮保持标准 discrete 120 步进。
                const bool fractional = (std::abs(dx - std::trunc(dx)) > 1e-3F)
                                     || (std::abs(dy - std::trunc(dy)) > 1e-3F);
                if (fractional)
                {
                    const double sx = static_cast<double>(dx) * 15.0;
                    const double sy =
                        static_cast<double>(dy) * 15.0 * static_cast<double>(kScrollDirection);
                    if (std::abs(sx) < 1e-4 && std::abs(sy) < 1e-4)
                        return;
                    ei_device_scroll_delta(ei_scroll_, sx, sy);
                    ei_device_frame(ei_scroll_, ei_now_us());
                    ei_scroll_active_ = true;
                    ++sent_;
                    return;
                }
                wheel_accum_x_ += dx * 120.0F;
                wheel_accum_y_ += dy * 120.0F * kScrollDirection;
                const auto sx =
                    static_cast<std::int32_t>(std::trunc(wheel_accum_x_ / 120.0F) * 120.0F);
                const auto sy =
                    static_cast<std::int32_t>(std::trunc(wheel_accum_y_ / 120.0F) * 120.0F);
                if (sx == 0 && sy == 0)
                    return;
                wheel_accum_x_ -= static_cast<float>(sx);
                wheel_accum_y_ -= static_cast<float>(sy);
                ei_device_scroll_discrete(ei_scroll_, sx, sy);
                ei_device_frame(ei_scroll_, ei_now_us());
                ++sent_;
                return;
            }
        }
        wheel_accum_x_ += dx;
        wheel_accum_y_ += dy;
        const float steps_x = std::trunc(wheel_accum_x_);
        const float steps_y = std::trunc(wheel_accum_y_);
        if (steps_x == 0.0F && steps_y == 0.0F)
            return;
        wheel_accum_x_ -= steps_x;
        wheel_accum_y_ -= steps_y;
        if (steps_y != 0.0F)
        {
            const auto n = static_cast<int>(steps_y * kScrollDirection);
            notify_async("NotifyPointerAxisDiscrete", g_variant_new("(ui)", kAxisVertical, n));
        }
        if (steps_x != 0.0F)
        {
            const auto n = static_cast<int>(steps_x);
            notify_async("NotifyPointerAxisDiscrete", g_variant_new("(ui)", kAxisHorizontal, n));
        }
    }

    void Session::reset_scroll() noexcept
    {
        accum_x_ = 0.0F;
        accum_y_ = 0.0F;
        wheel_accum_x_ = 0.0F;
        wheel_accum_y_ = 0.0F;
        if (ei_eis_mode_)
        {
            std::lock_guard<std::mutex> lk(ei_mu_);
            if (ei_scroll_active_ && ei_scroll_ != nullptr)
            {
                ei_device_scroll_stop(ei_scroll_, true, true);
                ei_device_frame(ei_scroll_, ei_now_us());
                ei_scroll_active_ = false;
            }
        }
    }

}  // namespace tethrlink::rd
