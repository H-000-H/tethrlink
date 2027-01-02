#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "core/encoder.hh"
#include "core/expected.hh"
#include "core/frame_auth.hh"

namespace tethrlink::net
{
    class RudpTunnel;
}

namespace tethrlink::stream
{

    class GstStreamPipeline;

    /**
 * 每秒聚合的视频管线统计快照（与 `ServerState` 对齐）。
 *
 * fps      这一秒发出去的帧数
 * dropped  这一秒被关键帧门 / 发送环丢掉的帧数
 * stalls   这一秒 socket 写阻塞的次数（发送缓冲满）
 * sources  这一秒桌面合成器真正提交的源帧数
 */
    struct StreamStats
    {
        int fps = 0;
        double mbps = 0.0;
        std::uint64_t frames_total = 0;
        std::uint64_t dropped = 0;
        std::uint64_t stalls = 0;
        double stall_ms = 0.0;
        double peak_stall_ms = 0.0;
        std::uint64_t sources = 0;
    };

    /** 管线向会话统计线程投递的事件：要么是每秒统计快照，要么是一条文本诊断日志。 */
    struct StreamEvent
    {
        std::optional<StreamStats> stats;
        std::string log_line;
    };

    /** 一路进程内视频流启动所需的全部参数。 */
    struct StreamSpec
    {
        int socket_fd = -1;  // TCP 直连模式下的客户端 socket（udp_tunnel 为空时使用）
        net::RudpTunnel *udp_tunnel = nullptr;  // 非空时进程内直推 RUDP（零 socketpair IPC）
        int node_id = 0;                        // PipeWire 节点 id（mutter 的虚拟屏 / 显示器）
        int width = 0;
        int height = 0;
        int fps = 60;
        bool mirror = false;  // 镜像模式：源是现有显示器，等比缩放补黑边
        // 编码器片段，如 `vah264enc key-int-max=60 rate-control=cbr bitrate=12441`。
        std::string encoder_fragment;
        // 握手派生的会话密钥（包含加密算法 AesGcm / AesCtrHmac），进程内直接传递。
        crypto::SessionKeys keys{};
        // 目标像素格式："nv12"（默认 8-bit 4:2:0）、"p010"（10-bit 4:2:0）、"y444"（8-bit 4:4:4）。
        std::string pixel_format;
        // 需要推给客户端的编码器提醒掩码（proto::kNotice*，0 = 不发）。
        std::uint8_t notice_mask = 0;
    };

    /**
 * 一路进程内视频管线的句柄（Linux 下由 `GstStreamPipeline` 驱动，零子进程、零 IPC）。
 * 移动语义（不可拷贝），析构时优雅停管线并等待线程全部退出。
 */
    class StreamProcess
    {
    public:
        StreamProcess() = default;
        ~StreamProcess();

        StreamProcess(const StreamProcess &) = delete;
        auto operator=(const StreamProcess &) -> StreamProcess & = delete;
        StreamProcess(StreamProcess &&other) noexcept;
        auto operator=(StreamProcess &&other) noexcept -> StreamProcess &;

        /** 启动进程内视频管线。失败时返回错误描述。 */
        static auto spawn(const StreamSpec &spec) -> Result<StreamProcess>;

        [[nodiscard]] auto alive() const noexcept -> bool;

        /** 优雅停止管线并等待内部线程退出（幂等）。 */
        void terminate() noexcept;

        /** 运行中热更编码器码率（kbps）。 */
        [[nodiscard]] auto set_bitrate(int kbps) -> bool;

        /** 运行中热更 JPEG 编码器画质（0-100）。 */
        [[nodiscard]] auto set_quality(int quality) -> bool;

        /** 把隐私模式状态下发给客户端（带内信令 subtype=2）。 */
        [[nodiscard]] auto set_privacy(bool on) -> bool;

        /** 把实时输入控制权限下发给客户端（带内信令 subtype=5）。 */
        [[nodiscard]] auto set_input_allowed(bool on) -> bool;

        /** 立刻请求一个关键帧（客户端 0x0B `RequestKeyframe`）。 */
        [[nodiscard]] auto request_keyframe() -> bool;

        /** 阻塞读取下一条统计/日志事件；管线结束或事件队列关闭时返回 false。 */
        [[nodiscard]] auto next_event(StreamEvent &out) -> bool;

        /** 唤醒阻塞在 next_event() 上的调用方。 */
        void cancel_events() noexcept;

    private:
        explicit StreamProcess(std::unique_ptr<GstStreamPipeline> pipeline) noexcept;
        std::unique_ptr<GstStreamPipeline> pipeline_;
    };

    /**
 * 解析一行 `tlstream: N fps, M Mbps, K frames total ...` 统计文本（保留供兼容性与单元测试）。
 */
    [[nodiscard]] auto parse_stats_line(std::string_view line) -> std::optional<StreamStats>;

    /** 把 EncoderSpec 渲染成 GStreamer 编码器管线片段。nullopt 时返回空串。 */
    [[nodiscard]] auto encoder_fragment(const std::optional<enc::EncoderSpec> &spec) -> std::string;

}  // namespace tethrlink::stream
