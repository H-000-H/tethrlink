#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::enc
{

    /**
 * 码率的上下限。低于 8 Mbps 的 1080p60 在桌面内容上文字会糊，
 * 高于 60 Mbps 则超出 USB 链路的实际余量。
 */
    inline constexpr int kMinBitrateKbps = 8000;
    inline constexpr int kMaxBitrateKbps = 60000;

    /**
 * 运行中采用的码率控制模式。字符串而不是枚举，因为它会直接出现在
 * 编码器的属性值里，用字符串省掉两次转换。
 */
    namespace rc
    {
        inline constexpr std::string_view kCbr = "cbr";
        inline constexpr std::string_view kVbr = "vbr";
        inline constexpr std::string_view kCqp = "cqp";
    }  // namespace rc

    /** "我们想要什么"，不涉及任何具体编码器的 API。 */
    struct EncoderConfig
    {
        int bitrate_kbps = 25000;
        int gop_length = 60;
        std::string rate_control = std::string(rc::kCbr);
        // 低延迟模式：关 B 帧、用实时预设。这条链路的延迟敏感度高，
        // 一个 B 帧的额外重排延迟在 60fps 下就是 16ms 起步。
        bool low_latency = true;
        // 输出帧率：NVENC 的 VBV 缓冲按 bitrate/fps（一帧预算）配置，需要它来算。
        int fps = 60;
    };

    /** 一个已经解析完成、可以直接放进管线的编码器选择。 */
    struct EncoderSpec
    {
        std::string element;
        bool is_hardware = false;
        std::string rate_control;
        // 属性按插入顺序输出。std::map 会按字母序重排，属性顺序对 GStreamer
        // 无影响，但按插入序输出能让日志里的管线片段贴近源码，便于核对。
        std::vector<std::pair<std::string, std::string>> props;

        /** 渲染成管线片段，如 `nvh264enc gop-size=60 rc-mode=cbr-ld-hq`。 */
        [[nodiscard]] auto to_pipeline_fragment() const -> std::string;
    };

    /**
 * 按原始像素率推导一个合理的码率目标。
 * 0.1 bit/pixel 是桌面内容在 H.264 下的经验值：文字边缘需要足够码率，
 * 静态区域又几乎不花。
 */
    [[nodiscard]] auto default_bitrate_kbps(int width, int height, int fps,
                                            double bits_per_pixel = 0.1) -> int;

    /**
 * 候选编码器，硬件优先、软件兜底。
 * 出现在这个表里只代表"值得试"，**不代表能用**。调用方必须实际跑一帧
 * 验证后才能采信（见 capture_encoder.hpp）。
 */
    [[nodiscard]] auto candidates() -> const std::vector<std::string> &;

    /** 是否属于硬件编码器。用于日志里标 hardware/software。 */
    [[nodiscard]] auto is_hardware(const std::string &element) -> bool;

    /**
 * 该编码器承载码率控制的属性名。没有对应项的元素（v4l2、openh264）
 * 返回空 —— 它们通过别的属性表达码率控制。
 */
    [[nodiscard]] auto rc_property(const std::string &element) -> std::string_view;

    /**
 * 该编码器拥有的码率控制模式（规范化名）。
 * 用于"元素本身能接受哪些模式"的静态判断；**真正可用模式**必须在运行时
 * 实地设置才知道，见 capture_encoder.hpp 的 probe_rate_controls。
 */
    [[nodiscard]] auto rc_modes(const std::string &element) -> const std::vector<std::string> &;

    /**
 * 把规范化的模式名翻译成这个编码器真正接受的取值。
 * 找不到映射时原样返回：大多数元素的取值与规范名相同，
 * 只有 nvh264enc 这类有特殊拼写的才需要映射。
 */
    [[nodiscard]] auto rc_nick(const std::string &element, std::string_view mode) -> std::string;

    /** 该编码器承载量化参数的属性名（可能多个，VA 系按帧类型分开）。 */
    [[nodiscard]] auto cqp_properties(const std::string &element)
        -> const std::vector<std::string> &;

    /**
 * 按 `config` 解析出该编码器的具体选择。
 * `available_rate_controls` 是**本机实测**该元素能接受哪些模式，不是查表
 * 得来的：`vah264lpenc` 在 Intel Comet Lake 上只接受 cqp，而这个 Enum
 * 的取值是渲染节点填的，同一份代码在不同机器上答案不同。
 * 返回 nullopt 的两种情况：
 * · 元素没有对应适配器（不认识）；
 * · 想要的控制模式不可用，且连 cqp 这个兜底也没有。
 */
    [[nodiscard]] auto build_spec(const std::string &element, const EncoderConfig &config,
                                  const std::vector<std::string> &available_rate_controls)
        -> std::optional<EncoderSpec>;

}  // namespace tethrlink::enc
