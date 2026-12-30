#pragma once

#ifdef _WIN32

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tethrlink::win32
{

    /**
     * Windows 原生低延迟系统音频环回推送服务端（TCP `video_port + 3`，默认 8768）。
     *
     * 对齐 Linux `audio_mute.cc` + `audio_server.cc` 架构：
     *   · 声音路由（对接平板「🔊 手机 / 🔊 两边」按钮）：
     *       - 默认使用 Windows 10 2004+/Win11 原生 `VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK`
     *         （采集点在主静音之前）+ 静音本机物理扬声器，零驱动、不碰任何第三方虚拟声卡，
     *         断开或切回「两边」时自动恢复扬声器原静音状态；
     *       - 仅当安装了专属 `TethrLink` 虚拟声卡或显式设置了 `TETHRLINK_VIRTUAL_AUDIO` 时
     *         才经 `IPolicyConfig::SetDefaultEndpoint` 切换默认设备；
     *   · 声画同步低延迟管线：
     *       - 20ms WASAPI 共享缓冲 + 1ms 系统时钟粒度 + 最多 40ms 实时前沿 FIFO 截断；
     *       - 3 槽无锁 ping-pong 异步发送线程（TCP 拥塞时丢旧块保实时，绝不堆积半秒延迟）。
     */
    class Win32AudioServer
    {
    public:
        using LogFn = std::function<void(const std::string &)>;

        Win32AudioServer();
        ~Win32AudioServer();

        Win32AudioServer(const Win32AudioServer &) = delete;
        auto operator=(const Win32AudioServer &) -> Win32AudioServer & = delete;

        void start(std::uint16_t port, std::string psk, LogFn log_fn);
        void update_psk(std::string psk);
        void stop() noexcept;

        /**
         * 设置声音路由模式（线程安全，实时热切换采集端，不断开音频连接）：
         *   · phone_only = true ：仅平板有声（切虚拟声卡或静音本机扬声器 + Process Loopback）
         *   · phone_only = false：电脑和平板两边都有声（恢复物理扬声器）
         */
        void set_phone_only(bool phone_only);

        /** 会话结束或服务停止时恢复本机原有默认播放设备与静音状态（幂等）。 */
        void restore_route() noexcept;

        /** 主动断开当前已连接的音频客户端（视频断开或新客户端顶替时防僵尸连接阻塞）。 */
        void disconnect_client() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
