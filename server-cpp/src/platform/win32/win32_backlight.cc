#ifdef _WIN32

#include "platform/win32/win32_backlight.hh"

#include <algorithm>

namespace tethrlink::win32
{
    namespace
    {
        struct EnumContext
        {
            std::vector<std::wstring> devices;
        };

        BOOL CALLBACK enum_monitor_proc(HMONITOR monitor, HDC /*hdc*/, LPRECT /*rect*/,
                                        LPARAM lparam)
        {
            auto *ctx = reinterpret_cast<EnumContext *>(lparam);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) != 0 && info.szDevice[0] != L'\0')
            {
                const std::wstring dev(info.szDevice);
                if (std::find(ctx->devices.begin(), ctx->devices.end(), dev) == ctx->devices.end())
                    ctx->devices.push_back(dev);
            }
            return TRUE;
        }
    }  // namespace

    Win32Backlight::~Win32Backlight()
    {
        restore();
    }

    auto Win32Backlight::active() const -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        return active_;
    }

    auto Win32Backlight::set_enabled(bool on) -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (on == active_)
            return true;
        if (on)
            return enable_locked();
        restore_locked();
        return true;
    }

    auto Win32Backlight::enable_locked() -> bool
    {
        saved_.clear();
        active_ = false;

        EnumContext ctx;
        EnumDisplayMonitors(nullptr, nullptr, enum_monitor_proc, reinterpret_cast<LPARAM>(&ctx));

        for (const auto &device : ctx.devices)
        {
            HDC hdc = CreateDCW(L"DISPLAY", device.c_str(), nullptr, nullptr);
            if (hdc == nullptr)
                continue;
            std::array<std::uint16_t, 3 * 256> original{};
            if (GetDeviceGammaRamp(hdc, original.data()) == FALSE)
            {
                DeleteDC(hdc);
                continue;
            }
            std::array<std::uint16_t, 3 * 256> black{};
            if (SetDeviceGammaRamp(hdc, black.data()) != FALSE)
                saved_.push_back(SavedScreen{device, original});
            DeleteDC(hdc);
        }

        active_ = !saved_.empty();
        return active_;
    }

    void Win32Backlight::restore_locked() noexcept
    {
        for (auto &screen : saved_)
        {
            HDC hdc = CreateDCW(L"DISPLAY", screen.device.c_str(), nullptr, nullptr);
            if (hdc == nullptr)
                continue;
            (void)SetDeviceGammaRamp(hdc, screen.ramp.data());
            DeleteDC(hdc);
        }
        saved_.clear();
        active_ = false;
    }

    void Win32Backlight::restore() noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        restore_locked();
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
