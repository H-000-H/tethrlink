#pragma once

#include <array>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::preflight
{

    /**
 * 硬件优先，软件兜底。元素存在并不证明能编码 —— 真正能用的判定要看
 * 运行期的编码器协商，这里只回答"有没有装上"。
 */
    inline constexpr std::array<std::string_view, 8> kH264EncoderCandidates{
        "nvh264enc",     // NVIDIA NVENC
        "vah264enc",     // 现代 VA (Intel/AMD)
        "vah264lpenc",   // 现代 VA，低功耗分支
        "vaapih264enc",  // 旧版 VAAPI
        "qsvh264enc",    // Intel QSV
        "v4l2h264enc",   // ARM / 嵌入式
        "x264enc",       // 软件
        "openh264enc",   // 软件
    };

    /**
 * finder 返回 true 表示该元素可用。用 std::function 而不是模板，因为
 * 调用点在启动流程里，频率是"每次启动一次"，虚调用开销无关紧要。
 */
    using ElementFinder = std::function<bool(std::string_view)>;

    // 返回可用元素名，保持优先级顺序。
    [[nodiscard]] auto
    probe_encoders(const ElementFinder &finder,
                   std::span<const std::string_view> candidates = kH264EncoderCandidates)
        -> std::vector<std::string>;

    /**
 * 启动日志里那几行。`available` 为空时给出安装提示而不是静默留空 ——
 * "没有编码器"是最常见的启动失败原因，日志里必须一句话说清怎么修。
 */
    [[nodiscard]] auto format_preflight(std::string_view gst_version, std::string_view plugin_path,
                                        const std::vector<std::string> &available) -> std::string;

}  // namespace tethrlink::preflight
