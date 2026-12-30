// 采集尺寸推导的语义测试。
//
// 核心不变式：用户定的参数必须与具体面板无关。同一份配置换设备后仍然
// 成立，才叫"按比例算"。所以这里的用例都是「同一组输入 + 两种设备形状」，
// 一旦有人把宽度硬编码回去，第二个用例会立刻变红。
#include <cstdio>
#include <print>

#include "core/geometry.hh"

namespace
{

    using tethrlink::geom::Orientation;
    using tethrlink::geom::Size;

    int failures = 0;

    void check(bool cond, const char *what)
    {
        if (!cond)
        {
            std::println("  ✘ {}", what);
            ++failures;
        }
        else
        {
            std::println("  ✔ {}", what);
        }
    }

    /** 主屏 1920×1080 是固定背景，只有设备在换。 */
    constexpr int kMonitorW = 1920;
    constexpr int kMonitorH = 1080;

    void test_height_drives_width()
    {
        std::println("[高度定宽]");
        // 7:5 平板，1080 高 → 1512 宽。
        const auto wide = tethrlink::geom::resolve_to_height(1080, 2000, 2800, kMonitorW, kMonitorH,
                                                             Orientation::Landscape);
        check(wide.height == 1080, "高度就是请求的高度");
        check(wide.width == 1512, "7:5 面板得到 1512 宽");

        // 同样的 1080 高，换成 16:10 的屏 —— 用户没改任何配置，宽度自己变。
        const auto taller = tethrlink::geom::resolve_to_height(1080, 2560, 1600, kMonitorW,
                                                               kMonitorH, Orientation::Landscape);
        check(taller.height == 1080, "换设备后高度不变");
        check(taller.width == 1728, "16:10 面板得到 1728 宽");
        check(taller.width != wide.width, "宽度随面板比例变化，不是写死的");
    }

    void test_never_exceed_panel()
    {
        std::println("[不超过面板]");
        // 请求 1440 高，但设备只有 1200 高：多出来的像素编了也没处显示。
        const auto capped = tethrlink::geom::resolve_to_height(1440, 1920, 1200, kMonitorW,
                                                               kMonitorH, Orientation::Landscape);
        check(capped.height == 1200, "高度被截到设备高");
        check(capped.width == 1920, "宽度跟着截后的高度重算");
    }

    void test_untrusted_device_falls_back()
    {
        std::println("[设备不可信]");
        // 设备报 0×0（老客户端什么都不报）：退回主屏比例，而不是推出正方形。
        const auto zero = tethrlink::geom::resolve_to_height(720, 0, 0, kMonitorW, kMonitorH,
                                                             Orientation::Landscape);
        check(zero.height == 720, "高度仍按请求");
        check(zero.width == 1280, "宽度按主屏 16:9 推");

        // 离谱的尺寸同样当成不可信。
        const auto huge = tethrlink::geom::resolve_to_height(720, 99999, 99999, kMonitorW,
                                                             kMonitorH, Orientation::Landscape);
        check(huge.width == 1280, "离谱尺寸也退回主屏比例");
    }

    void test_portrait_uses_normalized_aspect()
    {
        std::println("[竖屏]");
        // 竖着拿时上报的是竖屏尺寸；横屏串流要按归一化后的形状取比例。
        const auto landscape = tethrlink::geom::resolve_to_height(
            1080, 2800, 2000, kMonitorW, kMonitorH, Orientation::Landscape);
        const auto portrait_report = tethrlink::geom::resolve_to_height(
            1080, 2000, 2800, kMonitorW, kMonitorH, Orientation::Landscape);
        check(landscape.width == portrait_report.width
                  && landscape.height == portrait_report.height,
              "上报方向不影响横屏推导结果");

        // 显式竖屏：高度是短边，比例仍然是面板比例。
        const auto portrait = tethrlink::geom::resolve_to_height(1080, 2000, 2800, kMonitorW,
                                                                 kMonitorH, Orientation::Portrait);
        check(portrait.width == 1080, "竖屏时宽度等于请求高度");
        check(portrait.height == 1512, "竖屏时高度按面板比例推出");
    }

    void test_even_alignment()
    {
        std::println("[偶数对齐]");
        // 3:2 面板 + 721 高：比例算出来是 1081.5，编码器要偶数。
        const auto odd = tethrlink::geom::resolve_to_height(721, 3000, 2000, kMonitorW, kMonitorH,
                                                            Orientation::Landscape);
        check(odd.width % 2 == 0 && odd.height % 2 == 0, "宽高都是偶数");
    }

}  // namespace

auto main() -> int
{
    test_height_drives_width();
    test_never_exceed_panel();
    test_untrusted_device_falls_back();
    test_portrait_uses_normalized_aspect();
    test_even_alignment();
    std::printf(failures == 0 ? "\n全部通过\n" : "\n失败 %d 项\n", failures);
    return failures == 0 ? 0 : 1;
}
