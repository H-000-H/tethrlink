#pragma once

#ifdef _WIN32

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace tethrlink::win32
{

    /**
 * Windows 局域网自动发现广播器（UDP 8767）：
 *   · 定时广播 TethrLink JSON 发现包（含主机名、系统信息、端口、主屏分辨率、connect 指纹）；
 *   · 同步监听客户端单播探测包，收到后立即单播回发（支持 Android 刷新指纹）。
 */
    class Win32Discovery
    {
    public:
        Win32Discovery() = default;
        ~Win32Discovery();

        Win32Discovery(const Win32Discovery &) = delete;
        auto operator=(const Win32Discovery &) -> Win32Discovery & = delete;

        void start(std::uint16_t video_port, int monitor_w, int monitor_h);
        void stop() noexcept;

    private:
        void run_loop();

        std::string payload_;
        std::atomic<bool> stop_{false};
        std::mutex cv_mu_;
        std::condition_variable cv_;
        std::thread thread_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
