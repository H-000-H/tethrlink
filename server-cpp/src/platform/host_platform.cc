#include "platform/host_platform.hh"

namespace tethrlink::platform
{

#ifdef _WIN32
    // Windows 平台扩展点预留（后续接入 IddCx 虚拟屏、DXGI 采集、SendInput /
    // InitializeTouchInjection、WASAPI Loopback 音频与 Win32 OpenClipboard）。
    auto host_capabilities() noexcept -> HostCapabilities
    {
        return HostCapabilities{
            .os = HostOs::Windows,
            .os_name = "windows",
            .display_backend = "win32-iddcx-dxgi",
            .input_backend = "win32-sendinput-touch",
            .supports_virtual_display = true,
            .supports_absolute_pointer = true,
            .supports_native_touch = true,
            .supports_audio_loopback = true,
            .supports_clipboard_sync = true,
            .supports_privacy_backlight = false,
        };
    }
#else
    auto host_capabilities() noexcept -> HostCapabilities
    {
        return HostCapabilities{
            .os = HostOs::LinuxWayland,
            .os_name = "linux",
            .display_backend = "gnome-mutter-screencast",
            .input_backend = "libei+mutter-dbus",
            .supports_virtual_display = true,
            .supports_absolute_pointer = true,
            .supports_native_touch = true,
            .supports_audio_loopback = true,
            .supports_clipboard_sync = true,
            .supports_privacy_backlight = true,
        };
    }
#endif

}  // namespace tethrlink::platform
