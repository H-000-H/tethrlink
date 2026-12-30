#include "core/geometry.hh"

#include <algorithm>
#include <cmath>

namespace tethrlink::geom
{

    namespace
    {

        /**
 * 取整用 round-half-to-even（银行家舍入），C 的 `lround` 是「.5 远离零」。
 * 两者只在 x.5 上不同。这里的比例是有理数，实际极难凑出精确的 .5，但
 * 尺寸推导要的是**逐值一致**而不是"基本一致" —— 一旦哪天凑出来，就会
 * 变成两种模式差 1 像素、然后在 120Hz 下被看出边缘抖动。
 * 实现：先取 floor，再看小数部分是否严格大于 0.5，或恰好 0.5 且整数部分
 * 为奇。用 `std::nearbyint` 不行 —— 它依赖当前舍入模式（fegetround），
 * 而那不是本函数该管的状态。
 */
        [[nodiscard]] auto round_half_even(double v) noexcept -> int
        {
            const double base = std::floor(v);
            const double frac = v - base;
            double result = base;
            if (frac > 0.5)
            {
                result = base + 1.0;
            }
            else if (frac == 0.5)
            {
                // 取偶：base 是偶数就留 base，否则进位。
                const auto base_int = static_cast<long long>(base);
                result = (base_int % 2 == 0) ? base : base + 1.0;
            }
            return static_cast<int>(result);
        }

    }  // namespace

    auto normalize_orientation(int width, int height, Orientation orientation) noexcept -> Size
    {
        if (orientation == Orientation::Portrait)
            return Size{.width = width, .height = height};
        /**
     * 横屏模式下高的那个维度一定是"报错了" —— 见头文件里对 fullUser +
     * lockToLandscape 竞态的解释。交换回来即可。
     */
        if (height > width)
            return Size{.width = height, .height = width};
        return Size{.width = width, .height = height};
    }

    auto resolve_capture_size(int device_w, int device_h, int config_w, int config_h, int monitor_w,
                              int monitor_h, int max_w, int max_h, Orientation orientation) noexcept
        -> Size
    {
        Size chosen{};

        if (config_w > 0 && config_h > 0)
        {
            chosen = Size{.width = config_w, .height = config_h};
        }
        else if (is_plausible_size(device_w, device_h))
        {
            // 先用横屏归一化，再拿比例去推导 —— 顺序决定结果是否正确。
            const Size dev = normalize_orientation(device_w, device_h, orientation);
            if (is_plausible_size(monitor_w, monitor_h))
            {
                const int target_height = std::min(monitor_h, dev.height);
                // 用 double 算再按上面的取整规则落成整数 —— 虚拟屏尺寸必须
                // 逐值可复现，差 1 像素会让客户端那边看起来像缩放抖动。
                const double aspect =
                    static_cast<double>(dev.width) / static_cast<double>(dev.height);
                const int target_width =
                    round_half_even(static_cast<double>(target_height) * aspect);
                chosen = Size{.width = target_width, .height = target_height};
            }
            else
            {
                chosen = dev;
            }
        }
        else
        {
            // 全 0 是「这个客户端什么都没报」的常见情况，不值得告警；
            // 其他值则是我们在拒绝一个真实的报告，上层会打 warn。
            chosen = Size{.width = monitor_w, .height = monitor_h};
        }

        chosen = normalize_orientation(chosen.width, chosen.height, orientation);

        /**
     * 尊重解码器的上限，同时保持比例：竖屏模式可能超过 MediaCodec 的限制，
     * 而同样像素数在横屏下就不会。放在归一化之后，这样限制是对着
     * **实际会被编码的形状**检查的。
     */
        if (max_w > 0 && max_h > 0 && (chosen.width > max_w || chosen.height > max_h))
        {
            const double scale = std::min(static_cast<double>(max_w) / chosen.width,
                                          static_cast<double>(max_h) / chosen.height);
            // 向**下**取整：int() 截断在正数上就是向下，保证不超过上限。
            chosen.width = static_cast<int>(static_cast<double>(chosen.width) * scale);
            chosen.height = static_cast<int>(static_cast<double>(chosen.height) * scale);
        }

        return align_for_encoder(chosen.width, chosen.height, 2);
    }

    auto resolve_to_height(int target_height, int device_w, int device_h, int monitor_w,
                           int monitor_h, Orientation orientation) noexcept -> Size
    {
        /**
     * 比例只跟面板形状有关，与用户拿的方向无关 —— 所以固定按横屏归一化，
     * 把 dev 变成「长边 × 短边」。输出的朝向在最后一步才决定。
     */
        const Size dev = normalize_orientation(device_w, device_h, Orientation::Landscape);
        const bool dev_ok = is_plausible_size(dev.width, dev.height);

        /**
     * 拿不到可信的设备形状时用显示器比例：宽度至少和高度是配套的，
     * 不会推出一条正方形或极窄的流。
     */
        const Size basis =
            dev_ok ? dev : normalize_orientation(monitor_w, monitor_h, Orientation::Landscape);
        if (!is_plausible_size(basis.width, basis.height))
            return align_for_encoder(target_height, target_height, 2);

        // basis 已归一化成横屏，所以 height 是短边、width 是长边。
        const int short_side =
            (dev_ok && target_height > basis.height) ? basis.height : target_height;
        const double aspect = static_cast<double>(basis.width) / static_cast<double>(basis.height);
        const int long_side = round_half_even(static_cast<double>(short_side) * aspect);

        // 用户选的是短边：竖屏时它落在宽度上，否则落在高度上。
        return (orientation == Orientation::Portrait) ?
                   align_for_encoder(short_side, long_side, 2) :
                   align_for_encoder(long_side, short_side, 2);
    }

}  // namespace tethrlink::geom
