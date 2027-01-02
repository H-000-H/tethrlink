#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>

#include "app/dbus_util.hh"
#include "app/remote_desktop.hh"
#include "app/virtual_display.hh"
#include "core/expected.hh"
#include "core/frame_auth.hh"

namespace tethrlink::bridge
{

    /** 建一块虚拟屏（可选带输入配对）所需的参数。 */
    struct SessionSpec
    {
        int width = 1920;
        int height = 1080;
        int fps = 60;
        // 请求输入配对。**可能失败而退化成纯视频** —— 那比整条会话失败好，
        // 所以失败只在日志里体现，看 `Attached::input` 才知道实际结果。
        bool want_input = false;
        // 0=hidden 1=embedded 2=metadata。非法值降级为 embedded。
        int cursor = 1;
        // 镜像现有输出而不是新建虚拟屏。
        bool mirror = false;
        // 镜像模式下要录的 connector（`eDP-1` 之类）。
        // 镜像时**必须**给，否则桥会以「镜像模式必须提供 connector」直接
        // 失败。多显示器下"随便挑一块"会录到副屏上，而流的尺寸按主屏算，
        // 输入坐标映射会整体偏移。扩展模式（mirror=false）走 RecordVirtual，
        // 不需要这个字段。
        std::string connector;
        // 建屏超时。**必须有**：失败时会永久占住会话锁。
        int setup_timeout_ms = dbus_util::kStreamSignalTimeoutMs;

        // 会话密钥，用于解密客户端经 TCP 发来的加密输入帧（`type|len|iv(12)|tag(16)|ct`）；
        // 实时触控/鼠标在 UDP 通道就绪时另走 RUDP 带内通道（`kTypeInput = 9`，HMAC 验签）。
        crypto::SessionKeys keys{};

        /** 声音路由切换（`InputType::AudioRoute` = 0x07）：0 = 双方出声，1 = 仅平板出声。 */
        std::function<void(int mode)> on_audio_route;

        /** 隐私模式开关（`InputType::Privacy` = 0x09）：`true` 关掉主机主屏背光并下发状态信令。 */
        std::function<void(bool on)> on_privacy;

        /** 电源指令（`InputType::Power` = 0x05）：1 = 重启，2 = 关机，由会话层执行 systemctl。 */
        std::function<void(int action)> on_power;

        /** 请求关键帧（`InputType::RequestKeyframe` = 0x0B）：触发进程内视频管线立即生成 IDR。 */
        std::function<void()> on_request_keyframe;

        /** RUDP 链路统计（`InputType::LinkStats` = 0x0C）：(rtt_p95_ms, drop_delta, nack_delta)。 */
        std::function<void(int rtt_p95_ms, int drop_delta, int nack_delta)> on_link_stats;

        /**
     * 文本输入（`InputType::TextInput` = 0x0A）非 ASCII 粘贴用的剪贴板写入器与防回环登记回调；
     * 为空时自动回退 Ctrl+Shift+U Unicode 十六进制序列注入。
     */
        std::function<bool(std::string_view)> paste_clipboard_write;
        std::function<void(std::string_view)> paste_clipboard_mark;
    };

    /** `attach` 成功后拿到的会话信息。 */
    struct Attached
    {
        int node_id = 0;  // PipeWire 节点号，交由进程内 GstStreamPipeline 采集
        int width = 0;    // 实际建出来的尺寸（可能与请求不同）
        int height = 0;
        int fps = 0;
        bool input = false;  // 输入配对**实际**是否成功
    };

    /**
 * attach 的结果：成功、被拒绝（已有会话）、失败。
 * 用三态而不是 `Result<Attached>`：`busy` 不是错误，它的处置完全不同
 * （要回客户端 TL BUSY 而不是记一条错误日志）。把两者塞进同一个 `Error`
 * 再靠字符串判断，是自找麻烦。
 */
    struct AttachOutcome
    {
        enum class Kind : std::uint8_t
        {
            Started,
            Busy,
            Failed
        };
        Kind kind = Kind::Failed;
        Attached info{};
        std::string reason;  // Busy 的原因 / Failed 的错误描述
    };

    /**
 * 日志回调签名：`level` 1=Info 2=Warn 3=Error。
 * **可能从任意线程进入**（输入读线程），实现必须线程安全。
 */
    using LogFn = std::function<void(int level, const std::string &msg)>;

    /**
 * 桥句柄。
 * **非拷贝**：它持有一条 D-Bus 连接、一块虚拟屏和一路输入会话。
 * 拷贝会让同一组 mutter 会话被两次拆除 —— 状态会彻底错乱。
 */
    class DesktopBridge
    {
    public:
        DesktopBridge() = default;
        ~DesktopBridge();

        DesktopBridge(const DesktopBridge &) = delete;
        auto operator=(const DesktopBridge &) -> DesktopBridge & = delete;
        DesktopBridge(DesktopBridge &&other) noexcept;
        auto operator=(DesktopBridge &&other) noexcept -> DesktopBridge &;

        /**
     * 连接会话总线并清扫上一轮遗留的会话。
     * 清扫是「上次异常退出留下的幻影屏」的唯一清理机会 —— 此刻本进程还没有
     * 任何会话，不存在误杀自己的可能。日志经 `log` 输出，可为空。
     */
        static auto connect(LogFn log = nullptr) -> Result<DesktopBridge>;

        /**
     * 建会话。`client_fd` 由桥自己 `dup`，**调用方仍然拥有原 fd**。
     * 传 -1 表示不要输入（此时也不会有输入读线程）。
     */
        auto attach(int client_fd, const SessionSpec &spec) -> AttachOutcome;

        /** 拆会话。**阻塞到拆完**（最长约 5 秒），幂等。 */
        void shutdown();

        /** 会话是否还活着。 */
        [[nodiscard]] auto is_active() const -> bool;

        /** 换一组日志回调（`connect` 之后调用有效）。 */
        void set_log(LogFn log);

        /** 句柄是否有效。 */
        [[nodiscard]] auto valid() const noexcept -> bool { return bus_ != nullptr; }

        /** 是否已创建 RemoteDesktop 输入会话（决定能否实时恢复控制）。 */
        [[nodiscard]] auto has_input_session() const noexcept -> bool
        {
            return has_input_session_.load(std::memory_order_acquire);
        }

        /** 运行期实时切换输入控制权限（关闭时立刻释放已按下的键/鼠标/触点）。 */
        void set_input_allowed(bool on);

        /** 当前是否允许注入输入与系统控制。 */
        [[nodiscard]] auto input_allowed() const noexcept -> bool
        {
            return input_allowed_.load(std::memory_order_acquire);
        }

        /** 通过当前输入会话发送 Ctrl+Alt+Del（用于远控 SAS）。 */
        void inject_sas();

        /**
     * 注入来自 RUDP 带内通道（`kTypeInput = 9`）的一批明文实时输入帧
     * （`[type:1][len:1][payload]` 拼接，已完成 HMAC 验签与严格单调序号过滤）。
     * `state_extra` 的 bit15=1 时表示携带有客户端权威触点/鼠标键位图，派发完本批帧后
     * 自动释放服务端任何残留未抬起的孤儿触点或按键。
     */
        void inject_udp_input(std::span<const std::uint8_t> raw_frames,
                              std::uint16_t state_extra = 0);

    private:
        void log(int level, const std::string &msg) const;
        void run_reader(int fd, std::atomic<bool> *stop);
        void dispatch_realtime_frame_locked(std::uint8_t raw_type, const std::uint8_t *payload,
                                            std::size_t plen, bool &touch_batch_open);

        std::unique_ptr<dbus_util::Bus> bus_;
        std::unique_ptr<sc::VirtualDisplay> display_;
        std::unique_ptr<rd::Session> input_;
        std::mutex input_dispatch_mu_;

        /**
     * 声音路由回调。从 `SessionSpec` 搬进来，因为读线程（run_reader）
     * 是成员函数，拿不到 attach 的入参 —— 而 0x07 正是在读线程里解出来的。
     */
        std::function<void(int mode)> on_audio_route_;

        /** 隐私模式回调。同理：0x09 也在读线程里解出来。 */
        std::function<void(bool on)> on_privacy_;
        /** 电源指令回调。0x05 同样在读线程里解出来。 */
        std::function<void(int action)> on_power_;
        /** 请求关键帧回调。0x0B 也在读线程里解出来。 */
        std::function<void()> on_request_keyframe_;
        std::function<void(int rtt_p95_ms, int drop_delta, int nack_delta)> on_link_stats_;
        // 输入帧解密器。由 attach() 用 spec.keys 构造；为空时（密钥缺失）
        // 输入读线程直接不启动 —— 宁可没有输入，也不要把密文当明文解析。
        std::unique_ptr<crypto::FrameVerifier> verifier_;

        // 输入读线程。`std::thread` 必须能 join —— 它是唯一读客户端 fd 的人，
        // 拆会话前要先让它退，否则它会在一个已关闭的 fd 上读。
        std::thread reader_;
        std::atomic<bool> reader_stop_{false};
        // 客户端主动断开（对端 FIN）时由读线程置位。虚拟屏此时还是 "valid"
        // 的 —— 它归 mutter 管，不会因为客户端走了自己消失 —— 所以存活判定
        // 必须同时看这个标志，否则主循环会一直等 tlstream 报错，
        // 表现为"安卓退出了服务端却还挂着会话"。
        std::atomic<bool> client_gone_{false};
        std::atomic<bool> has_input_session_{false};
        std::atomic<bool> input_allowed_{false};
        // 会话锁：`attach` 期间为 true。用 atomic 而不是 mutex，因为 BUSY
        // 的判定不该有等待语义 —— 有会话在跑就直接回 BUSY，不排队。
        std::atomic<bool> session_locked_{false};

        LogFn log_;
    };

    /**
 * 编译期就可用（纯 C++ 实现，没有外部库缺失这一说）。
 * 保留这个函数是为了让上层代码不用改：它原来用于判断要不要回退到
 * "没有虚拟屏的纯逻辑会话"——那种"能连上但全黑"的状态最难排查，
 * 所以现在总是 true，不存在静默回退。
 */
    [[nodiscard]] auto bridge_available() -> bool;

}  // namespace tethrlink::bridge
