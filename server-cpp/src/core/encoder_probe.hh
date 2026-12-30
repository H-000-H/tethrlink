#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace tethrlink::probe
{

    /**
 * 查一个 GStreamer 元素是否可用。
 * 用 `gst-inspect-1.0` 子进程而不是链 libgstreamer：
 * 主服务进程不该为了查一个元素名就把 GStreamer 的初始化和线程池带进来，
 * 那会和 tlstream 子进程抢资源，而且 GStreamer 的全局状态一旦初始化就
 * 无法干净卸载。子进程查完即走，代价只有几十毫秒。
 */
    [[nodiscard]] auto element_available(const std::string &element) -> bool;

    /**
 * 挑一个可用的 HEVC 编码器元素名，没有就返回空。
 * 顺序固定为 nvh265enc → vah265enc：NVIDIA 硬编比 VA-API 稳，
 * 且 vah265enc 对 render 节点有额外要求。
 */
    [[nodiscard]] auto hevc_encoder_element() -> std::optional<std::string>;

    /** 本机有没有能用的 HEVC 硬编码器。 */
    [[nodiscard]] auto hevc_encoder_available() -> bool;

    /**
 * 挑一个可用的 JPEG 编码器元素名，没有就返回空。
 * 顺序：vajpegenc（VA-API 硬编，NV12 直吃）→ jpegenc（软件兜底）。
 */
    [[nodiscard]] auto jpeg_encoder_element() -> std::optional<std::string>;

    /** 本机有没有能用的 JPEG 编码器。 */
    [[nodiscard]] auto jpeg_encoder_available() -> bool;

    /**
 * 挑一个可用的 AV1 编码器元素名，没有就返回空。
 * 顺序：nvav1enc（NVENC 硬编，RTX 40 系起）→ svtav1enc（SVT-AV1 软件编）。
 * AV1 比 HEVC 同画质再省 ~25~35% 码率，代价是解码端要有 AV1 硬解
 * （平板 c2.mtk.av1.decoder.lowlatency 有）。
 */
    [[nodiscard]] auto av1_encoder_element() -> std::optional<std::string>;

    /** 本机有没有能用的 AV1 编码器。 */
    [[nodiscard]] auto av1_encoder_available() -> bool;

    /** 可选高色彩采样：标准 8-bit 4:2:0、10-bit 4:2:0（P010）、8-bit 4:4:4（Y444）。 */
    enum class PixelFormat : std::uint8_t
    {
        Nv12 = 0,
        P010 = 1,
        Y444 = 2,
    };

    /** 探测指定编码器是否能真实跑通高色深/4:4:4 GPU 管线（进程期缓存）。 */
    [[nodiscard]] auto pixel_format_supported(PixelFormat fmt, const std::string &encoder_element)
        -> bool;

}  // namespace tethrlink::probe
