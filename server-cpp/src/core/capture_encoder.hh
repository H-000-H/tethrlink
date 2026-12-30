#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/encoder.hh"

namespace tethrlink::capture
{

    /**
 * 本机该元素实际接受的码率控制模式。
 * 通过**真的设一遍属性看是否成功**来判断，而不是内省 Enum：
 * 这个 Enum 的取值由渲染节点填充，同一份代码在 Intel Comet Lake 上
 * `vah264lpenc` 只给 cqp，而 `vaapih264enc` 三个全给。
 * 没有码率控制属性的元素（v4l2、openh264）返回全部三种 ——
 * 它们通过别的属性表达，静态表无从判断，交给运行时验证兜底。
 * 永不抛异常：这条路径在客户端连接的关键路径上，一个诊断异常逃出去
 * 会让整个连接流程卡死。
 */
    [[nodiscard]] auto probe_rate_controls(const std::string &element) -> std::vector<std::string>;

    /**
 * 实地跑一条管线验证这个 spec 在给定尺寸下能否工作。
 * 用 videotestsrc 喂 2 帧（一个关键帧 + 一个预测帧，是最小的能验证
 * 帧间编码的量），见到 EOS 才算通过。
 * ## 先把 registry 跑热（进程内第一次调用）
 * GStreamer 是在 `gst_parse_launch` 那一刻**才**加载插件 .so 的：元素工厂
 * 只记了模块名，真正的 `dlopen`（以及 VA 驱动初始化、DRM 设备打开）发生在
 * 第一次建这个元素的时候。这笔开销在 `tethrlink-core` 里是几百毫秒到数秒，
 * 而候选列表有 8 个元素 —— 于是排在前面的软编码器把时间花完，轮到
 * `vah264enc` 时剩下的时间已经不够，它被判"超时不可用"，整场会话掉进
 * "没有可用编码器"的兜底。
 * 所以第一次调用前用一个**与本此 spec 无关**的热身管线把这些 .so 全部
 * 预加载一次，把"插件加载"从"编码器能不能跑"里剥掉。热身失败无所谓，
 * 它只影响速度，不影响正确性。
 * 判据不会被这次预热改变：真正决定的仍然是"这条 spec 的管线能否走到 EOS"。
 */
    [[nodiscard]] auto encoder_runs(const enc::EncoderSpec &spec, int width, int height) -> bool;

    /**
 * GStreamer 安装的指纹，用作缓存的失效键。
 * 缓存里的"nvh264enc 在这里能用"是关于**驱动和插件**的断言，不是关于
 * 本程序的。升级 GStreamer、装 VA 驱动、失去渲染节点访问权，都必须让它
 * 失效 —— 所以指纹是版本号加上 registry 当前能看到哪些候选元素。
 */
    [[nodiscard]] auto gstreamer_fingerprint() -> std::string;

    /**
 * 挑选一个在本尺寸下真能工作的编码器，硬件优先。
 * 在持久化服务进程中会优先走短命子进程隔离 GStreamer/CUDA 动态库加载；
 * 找不到返回 nullopt（调用方据此回退到软件编码或报错）。
 * 失败结果不缓存，原因见文件头。
 */
    [[nodiscard]] auto select_encoder(const enc::EncoderConfig &config, int width, int height)
        -> std::optional<enc::EncoderSpec>;

    /** 直接在当前进程内执行 GStreamer 编码器探测（供短命探针子进程与单测调用）。 */
    [[nodiscard]] auto select_encoder_in_process(const enc::EncoderConfig &config, int width,
                                                 int height) -> std::optional<enc::EncoderSpec>;

    /**
 * 描述选中编码器的实际行为。
 * 刻意描述**选中的 spec** 而不是请求：请求了 CBR 但硬件只给 cqp 时，
 * 报出请求的码率就是在夸大实际发生的事，这本身就是缺陷。
 */
    [[nodiscard]] auto describe(const std::optional<enc::EncoderSpec> &spec, int bitrate_kbps,
                                const std::string &bitrate_source) -> std::string;

}  // namespace tethrlink::capture
