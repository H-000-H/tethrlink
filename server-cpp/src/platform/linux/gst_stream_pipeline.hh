#pragma once

#include <memory>
#include <string>

#include "app/stream_process.hh"
#include "core/expected.hh"

namespace tethrlink::stream
{

    /**
 * Linux 进程内 GStreamer 采集/编码/加密/直推管线（原独立 `tlstream` 子进程的进程内实现）。
 *
 * 相比旧的 `posix_spawn(tlstream) + socketpair + RudpTunnel::pump_loop` 架构：
 *   · 零子进程创建与 IPC 往返；
 *   · UDP 模式从 4 槽无锁发送环直接调用 `RudpTunnel::push_framed()`，消除
 *     socketpair 内核双拷贝、2 MiB 接收缓存与独立泵线程；
 *   · 码率/画质热更、关键帧请求、隐私模式带内信令全部走进程内直接调用；
 *   · 统计事件直接通过条件变量队列上送会话统计线程，零管道/正则解析；
 *   · 所有加密上下文（EVP_CIPHER_CTX / EVP_MAC_CTX）、IV 计数、源帧计数与
 *     GMainContext 严格按会话实例隔离，支持单进程内多次顺序会话。
 */
    class GstStreamPipeline
    {
    public:
        [[nodiscard]] static auto start(const StreamSpec &spec)
            -> Result<std::unique_ptr<GstStreamPipeline>>;

        ~GstStreamPipeline();

        GstStreamPipeline(const GstStreamPipeline &) = delete;
        auto operator=(const GstStreamPipeline &) -> GstStreamPipeline & = delete;
        GstStreamPipeline(GstStreamPipeline &&) = delete;
        auto operator=(GstStreamPipeline &&) -> GstStreamPipeline & = delete;

        /** 优雅停止管线、发送线程与对端看门狗，并等待全部线程退出。幂等。 */
        void stop() noexcept;

        /** 管线是否仍在运行（未退出且未检测到对端断线）。 */
        [[nodiscard]] auto alive() const noexcept -> bool;

        /** 运行中热更编码器码率（kbps）。 */
        [[nodiscard]] auto set_bitrate(int kbps) -> bool;

        /** 运行中热更 JPEG 编码器画质（0-100）。 */
        [[nodiscard]] auto set_quality(int quality) -> bool;

        /** 运行中调整补帧节拍帧率（不重启管线；降低等节拍频率可立即削减实际码率与包率）。 */
        [[nodiscard]] auto set_pace_fps(int fps) -> bool;

        /** 立刻请求编码器生成一个 IDR 关键帧（JPEG 忽略并返回 true）。 */
        [[nodiscard]] auto request_keyframe() -> bool;

        /** 在帧边界下发隐私模式带内信令（subtype=2）。 */
        [[nodiscard]] auto set_privacy(bool on) -> bool;

        /** 阻塞读取下一条统计/日志事件；管线结束或取消事件监听时返回 false。 */
        [[nodiscard]] auto next_event(StreamEvent &out) -> bool;

        /** 唤醒阻塞在 next_event() 上的统计线程（不强杀管线）。 */
        void cancel_events() noexcept;

    private:
        struct Impl;
        explicit GstStreamPipeline(std::shared_ptr<Impl> impl) noexcept;
        // 共享所有权：管线线程卡死在 GStreamer 内部被 detach 时，由线程自身持有
        // 最后一个引用，避免 Impl 被提前析构造成悬空访问。
        std::shared_ptr<Impl> impl_;
    };

}  // namespace tethrlink::stream
