#pragma once

#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/constants.hh"
#include "platform/win32/win32_backlight.hh"

namespace tethrlink::win32
{
    class Win32AudioServer;
    class Win32ClipboardServer;

    struct MirrorServerConfig
    {
        std::uint16_t port = 8765;
        int monitor_index = 0;
        int width = 0;   // 0 = 跟随被镜像显示器原生分辨率
        int height = 0;  // 0 = 跟随被镜像显示器原生分辨率
        int fps = 60;
        int quality = 90;
        int bitrate_kbps = 0;  // 0 = 按分辨率/帧率自动推导
        proto::CodecPref codec = proto::CodecPref::Auto;
        bool enable_udp = true;
        bool touch_enabled = true;
        bool adapt_fps = false;
        bool privacy_mode = false;  // 隐私模式意图：有连接时才真正关闭物理屏背光
        std::string psk;            // 非空时优先于环境变量/配置文件
    };

    struct LiveState
    {
        bool running = false;
        bool connected = false;
        std::string client_name;
        int fps = 0;
        std::string resolution;
        std::string codec_name;
        bool input_active = false;
        std::uint16_t port = 0;
        int dropped = 0;
        int overflows = 0;
        bool privacy = false;
    };

    /**
 * Windows 单进程低延迟镜像服务端：
 *   · 支持独立 CLI 运行（`run()`）或被 `qt-server` 经 `tethrlink-core.exe control` 托管；
 *   · 局域网 UDP 8767 发现广播 + TCP/UDP 8765 接入 + DXGI/MF 硬件零拷贝推流 + 原生多点触控。
 */
    class MirrorServer
    {
    public:
        using LogFn = std::function<void(const std::string &)>;

        explicit MirrorServer(MirrorServerConfig cfg);
        ~MirrorServer();

        MirrorServer(const MirrorServer &) = delete;
        auto operator=(const MirrorServer &) -> MirrorServer & = delete;

        void set_log_fn(LogFn fn);
        void update_config(const MirrorServerConfig &cfg);
        [[nodiscard]] auto state() const -> LiveState;

        /** 阻塞运行直到 `request_stop()` 被调用。返回进程退出码。 */
        auto run() -> int;

        /** 后台线程启动（供 control 模式使用）。成功返回空串，失败返回错误描述。 */
        [[nodiscard]] auto start_async() -> std::string;

        /** 停止并等待后台线程退出（幂等）。 */
        void stop_sync() noexcept;

        /** 请求优雅停机（可在控制台 Ctrl+C 回调线程调用）。 */
        void request_stop() noexcept;

    private:
        void emit_log(const std::string &msg) const;
        void handle_client(std::uintptr_t client_sock, std::string peer_ip);

        /** 应用隐私模式（背光 + 配置/状态 + 可选状态信令）。 */
        void apply_privacy(bool on, bool notify_client);
        /** 会话结束：无条件恢复背光并清掉隐私意图，防止把人锁在黑屏外。 */
        void end_privacy_session();

        // 隐私模式内部状态。control_notifier_ 指向当前会话的 WinFrameSender，
        // 由 handle_client 在 sender 存活期间注册、销毁前清空。
        Win32Backlight backlight_;
        std::mutex privacy_mu_;
        std::function<void(std::uint8_t, std::uint8_t)> control_notifier_;

        mutable std::mutex cfg_mu_;
        MirrorServerConfig cfg_;

        mutable std::mutex log_mu_;
        LogFn log_fn_;

        mutable std::mutex state_mu_;
        LiveState state_{};

        std::mutex audio_srv_mu_;
        Win32AudioServer *active_audio_srv_ = nullptr;
        Win32ClipboardServer *active_clipboard_srv_ = nullptr;
        std::atomic<bool> stop_{false};
        std::atomic<bool> session_busy_{false};
        // 允许客户端控制指针/键盘/触控的实时开关：握手决定能力协商，
        // 这个原子值决定当前会话是否真的注入（界面切换后立即生效）。
        std::atomic<bool> input_enabled_{true};
        // 当前会话握手时是否协商了输入能力（关掉再打开时用于判断能否立即恢复）。
        std::atomic<bool> session_input_negotiated_{false};
        std::uintptr_t listen_sock_ = static_cast<std::uintptr_t>(~0ULL);
        std::thread bg_thread_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
