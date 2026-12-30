#pragma once

#include <cstdint>
#include <string_view>
#include <utility>

namespace tethrlink::geom
{

    /**
 * 客户端报来的尺寸超出这个范围就不是真实显示器。这些数字是 HELLO 握手
 * 时从网络上收到的，属于**不可信输入**：畸形、截断或恶意的一个报告
 * 都不能变成一个真实的虚拟显示器。16384 是 H.264 能表示的最大边长，
 * 没有面板接近它；小于 64 则没有串流的意义。
 */
    inline constexpr int kMinPlausibleDimension = 64;
    inline constexpr int kMaxPlausibleDimension = 16384;

    struct Size
    {
        int width = 0;
        int height = 0;

        [[nodiscard]] constexpr auto operator==(const Size &) const noexcept -> bool = default;
    };

    enum class Orientation : std::uint8_t
    {
        Landscape,
        Portrait,
    };

    [[nodiscard]] constexpr auto orientation_from(std::string_view s) noexcept -> Orientation
    {
        /**
     * 只有明确说 portrait 才是竖屏。其他任何值（含空串、拼错）都按横屏，
     * 因为横屏是客户端的实际行为 —— 见 normalize_orientation 的说明。
     */
        return (s == "portrait") ? Orientation::Portrait : Orientation::Landscape;
    }

    /**
 * 上报的尺寸有没有可能是真实显示器。零、负数、离谱值一律拒绝。
 * 用来决定「客户端的报告能不能用」，不能用就退回主机主显示器。
 */
    [[nodiscard]] constexpr auto is_plausible_size(int width, int height) noexcept -> bool
    {
        return width >= kMinPlausibleDimension && width <= kMaxPlausibleDimension
            && height >= kMinPlausibleDimension && height <= kMaxPlausibleDimension;
    }

    /**
 * 向上对齐到编码器能接受的值。H.264 4:2:0 色度要求偶数边长；
 * 编码器偏好 16 的倍数并内部补边，用 SPS cropping 声明真实尺寸。
 */
    [[nodiscard]] constexpr auto align_for_encoder(int width, int height,
                                                   int alignment = 2) noexcept -> Size
    {
        const auto up = [alignment](int value) noexcept {
            const int remainder = value % alignment;
            // remainder == 0 时 value 本身就是答案，别多加上一个 alignment。
            return (remainder == 0) ? value : value + (alignment - remainder);
        };
        return Size{.width = up(width), .height = up(height)};
    }

    /**
 * 除非显式配置竖屏，否则强制横屏。
 * Android 客户端一开始串流就无条件 `lockToLandscape()`，所以它的串流
 * surface **永远**是横屏。但它是在加锁**之前**上报
 * `currentWindowMetrics.bounds` 的，而 manifest 声明的是
 * `screenOrientation="fullUser"`。用户竖着拿平板连接时，上报的就是竖屏
 * 尺寸（如 1848x2960）；分屏或自由窗口下上报的是窗口边界而非显示器边界，
 * 效果相同。
 * 直接信这个报告会建一个竖屏虚拟显示器，把竖屏视频编码进横屏 surface。
 * H.264 客户端路径直接渲染到 MediaCodec Surface，**没有**任何宽高比校正
 * （不像 JPEG 走 Canvas 会保比例），结果就是被严重拉伸的桌面。
 * 已发布的客户端改不了，所以归一化必须在这里做。
 */
    [[nodiscard]] auto normalize_orientation(int width, int height,
                                             Orientation orientation) noexcept -> Size;

    /**
 * 决定采集尺寸。优先级：显式配置 > 设备与显示器都已知（边缘对齐）> 只有设备 > 只有显示器。
 *
 * 照抄设备分辨率有三个问题：解码超限、GNOME 只允许在垂直重叠段穿越边缘、
 * 原生像素密度下桌面元素物理尺寸过小。所以高度取 min(显示器高, 设备高)，
 * 宽高比取设备 —— 高度保证边缘可穿越，比例保证面板上不拉伸。
 *
 * 比例必须用横屏归一化之后的设备尺寸；不可信的设备报告退回显示器。
 */
    [[nodiscard]] auto resolve_capture_size(int device_w, int device_h, int config_w, int config_h,
                                            int monitor_w, int monitor_h, int max_w, int max_h,
                                            Orientation orientation) noexcept -> Size;

    /**
 * 固定短边、长边按比例推。
 *
 * 用户能选的是「多高」而不是「多少像素」：短边是跨设备可比的量，长边必须
 * 跟着当前设备走。给 1080，7:5 的平板得 1512，16:10 的得 1728，
 * 换设备不需要改任何配置。竖屏时这个值落在宽度上。
 *
 * 短边取 min(target_height, 设备短边)：超过面板像素的高度只是白白多编码。
 * 设备尺寸不可信时改用显示器比例 —— 至少不会推出一个和内容无关的形状。
 */
    [[nodiscard]] auto resolve_to_height(int target_height, int device_w, int device_h,
                                         int monitor_w, int monitor_h,
                                         Orientation orientation) noexcept -> Size;

}  // namespace tethrlink::geom
