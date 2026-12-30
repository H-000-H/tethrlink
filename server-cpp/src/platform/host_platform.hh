#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace tethrlink::platform
{

    enum class HostOs
    {
        LinuxWayland,
        LinuxX11,
        Windows,
        MacOS,
    };

    /**
     * 当前宿主平台能力描述：供会话层在握手协商（输入/隐私/音频路由/色彩位深）
     * 及诊断日志中使用，屏蔽底层操作系统差异。
     */
    struct HostCapabilities
    {
        HostOs os = HostOs::LinuxWayland;
        std::string_view os_name = "linux";
        std::string_view display_backend = "gnome-mutter-screencast";
        std::string_view input_backend = "libei+mutter-dbus";
        bool supports_virtual_display = true;
        bool supports_absolute_pointer = true;
        bool supports_native_touch = true;
        bool supports_audio_loopback = true;
        bool supports_clipboard_sync = true;
        bool supports_privacy_backlight = true;
    };

    /**
     * 虚拟屏幕抽象契约（Linux 对应 GNOME ScreenCast / PipeWire；
     * Windows 对应 Virtual Display Driver (IddCx) / DXGI Desktop Duplication）。
     */
    class IVirtualDisplay
    {
    public:
        virtual ~IVirtualDisplay() = default;
        [[nodiscard]] virtual auto width() const noexcept -> int = 0;
        [[nodiscard]] virtual auto height() const noexcept -> int = 0;
        [[nodiscard]] virtual auto fps() const noexcept -> int = 0;
        virtual void close() = 0;
    };

    /**
     * 桌面输入注入抽象契约（Linux 对应 RemoteDesktop + libei；
     * Windows 对应 SendInput + InjectTouchInput）。
     */
    class IInputInjector
    {
    public:
        virtual ~IInputInjector() = default;
        virtual auto move_to(float nx, float ny) -> bool = 0;
        virtual auto flush_pending() -> bool = 0;
        virtual auto button(std::uint8_t idx, bool pressed) -> bool = 0;
        virtual void axis(float dx, float dy) = 0;
        virtual void wheel(float dx, float dy) = 0;
        virtual auto touch_event(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                                 bool commit = true) -> bool = 0;
        virtual void flush_touch_frame() = 0;
        virtual auto key_hid(std::uint8_t usage, bool pressed, std::uint8_t modifiers) -> bool = 0;
        virtual auto input_text(std::string_view utf8) -> bool = 0;
        virtual void release_all() = 0;
    };

    [[nodiscard]] auto host_capabilities() noexcept -> HostCapabilities;

}  // namespace tethrlink::platform
