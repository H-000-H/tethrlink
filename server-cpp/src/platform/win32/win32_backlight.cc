#ifdef _WIN32

#include "platform/win32/win32_backlight.hh"

#include <algorithm>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace tethrlink::win32
{
    namespace
    {
        constexpr UINT kMsgShowOverlay = WM_APP + 0x2A;
        constexpr UINT kMsgHideOverlay = WM_APP + 0x2B;
        constexpr UINT kMsgStopOverlay = WM_APP + 0x2C;
        constexpr wchar_t kOverlayClassName[] = L"TethrLinkPrivacyOverlay";
        constexpr DWORD kDwmwaExcludedFromPeek = 12;

        /** 读取真实 Windows 版本号（GetVersionEx 受清单影响会撒谎，改走 ntdll 的 RtlGetVersion）。 */
        auto query_windows_build(ULONG &build) -> bool
        {
            struct OsVersionInfo
            {
                ULONG size;
                ULONG major;
                ULONG minor;
                ULONG build;
                ULONG platform;
                WCHAR csd[128];
            };
            using RtlGetVersionFn = LONG(WINAPI *)(OsVersionInfo *);
            const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            if (ntdll == nullptr)
                return false;
            const auto fn = reinterpret_cast<RtlGetVersionFn>(
                reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion")));
            if (fn == nullptr)
                return false;
            OsVersionInfo info{};
            info.size = sizeof(info);
            if (fn(&info) != 0)
                return false;
            build = info.build;
            return info.major >= 10;
        }

        /**
 * 防止任务栏 “显示桌面 / Peek” 预览绕过隐私叠层暴露真实桌面内容
 * （对应 RustDesk 等成熟实现的 DWMWA_EXCLUDED_FROM_PEEK）。
 */
        void set_excluded_from_peek(HWND hwnd) noexcept
        {
            using DwmSetWindowAttributeFn = HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
            static const DwmSetWindowAttributeFn fn = []() -> DwmSetWindowAttributeFn {
                const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
                if (dwm == nullptr)
                    return nullptr;
                return reinterpret_cast<DwmSetWindowAttributeFn>(
                    reinterpret_cast<void *>(GetProcAddress(dwm, "DwmSetWindowAttribute")));
            }();
            if (fn != nullptr)
            {
                const BOOL exclude = TRUE;
                (void)fn(hwnd, kDwmwaExcludedFromPeek, &exclude, sizeof(exclude));
            }
        }

        /** 让叠层窗口重新覆盖整个虚拟桌面并保持最顶层（不改变显示/隐藏状态）。 */
        void position_privacy_overlay(HWND hwnd) noexcept
        {
            const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
            const int w = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
            const int h = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
            SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }

        LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
        {
            switch (msg)
            {
            case WM_NCHITTEST:
                // 点击穿透：远端注入的鼠标 / 触摸仍落到真实桌面窗口上。
                return HTTRANSPARENT;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
            {
                PAINTSTRUCT ps{};
                const HDC hdc = BeginPaint(hwnd, &ps);
                if (hdc != nullptr)
                    FillRect(hdc, &ps.rcPaint,
                             static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                EndPaint(hwnd, &ps);
                return 0;
            }
            case kMsgShowOverlay:
                // 先摆好位置、声明不参与采集并同步绘制黑底，再显示窗口：
                // 保证窗口出现的第一帧就是纯黑且已被排除出采集，避免“先闪一下桌面/透明”。
                position_privacy_overlay(hwnd);
                (void)SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                return 1;
            case kMsgHideOverlay:
                ShowWindow(hwnd, SW_HIDE);
                return 1;
            case WM_DISPLAYCHANGE:
                // 显示配置变化时刷新尺寸并重新声明不参与采集（不在闲置时周期重设，
                // 周期性 SetWindowDisplayAffinity / SetWindowPos 会造成远端采集短暂闪黑）。
                position_privacy_overlay(hwnd);
                (void)SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
                set_excluded_from_peek(hwnd);
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
                return 0;
            case WM_SYSCOMMAND:
                if ((wparam & 0xFFF0u) == SC_CLOSE)
                    return 0;
                break;
            case WM_CLOSE:
                // 不允许被外部（任务栏 / Alt+F4）关闭，只接受自定义退出消息。
                return 0;
            case kMsgStopOverlay:
                DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
            default:
                break;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }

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

    Win32Backlight::Win32Backlight()
    {
        std::lock_guard<std::mutex> lock(mu_);
        // 预创建隐藏叠层窗口：首次开启隐私屏时直接显示已绘制的纯黑窗口，
        // 避免现场创建线程/窗口造成桌面短暂可见或闪屏。
        (void)ensure_overlay_thread_locked();
    }

    Win32Backlight::~Win32Backlight()
    {
        restore();
        if (overlay_ready_ != nullptr)
        {
            CloseHandle(overlay_ready_);
            overlay_ready_ = nullptr;
        }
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
        disable_locked();
        return true;
    }

    auto Win32Backlight::overlay_supported() -> bool
    {
        static const bool supported = [] {
            ULONG build = 0;
            if (!query_windows_build(build))
                return false;
            // Windows 10 2004 (19041) 起才真正支持 WDA_EXCLUDEFROMCAPTURE；
            // 更早版本会退化成 WDA_MONITOR，远端采集也会变黑，必须避免。
            return build >= 19041;
        }();
        return supported;
    }

    auto Win32Backlight::enable_locked() -> bool
    {
        saved_.clear();
        using_overlay_ = false;
        active_ = false;

        // 首选：复用预创建的隐藏全屏置顶黑色叠层 + WDA_EXCLUDEFROMCAPTURE
        // （本地变黑、远端画面不受影响，显隐切换即时无闪烁）。
        if (show_overlay_locked())
        {
            using_overlay_ = true;
            active_ = true;
            return true;
        }
        // 回退：gamma ramp 拉黑（显卡/驱动支持时也有效）。
        active_ = enable_gamma_locked();
        return active_;
    }

    void Win32Backlight::disable_locked() noexcept
    {
        hide_overlay_locked();
        using_overlay_ = false;
        restore_gamma_locked();
        active_ = false;
    }

    auto Win32Backlight::ensure_overlay_thread_locked() -> bool
    {
        if (!overlay_supported())
            return false;
        const HWND existing = overlay_hwnd_.load(std::memory_order_acquire);
        if (overlay_thread_.joinable() && overlay_ok_.load(std::memory_order_acquire)
            && existing != nullptr && IsWindow(existing) != FALSE)
        {
            return true;
        }
        if (overlay_thread_.joinable())
            stop_overlay_thread_locked();

        if (overlay_ready_ == nullptr)
        {
            overlay_ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (overlay_ready_ == nullptr)
                return false;
        }
        ResetEvent(overlay_ready_);
        overlay_ok_.store(false, std::memory_order_release);
        overlay_hwnd_.store(nullptr, std::memory_order_release);

        try
        {
            overlay_thread_ = std::thread([this] { overlay_thread_main(); });
        }
        catch (...)
        {
            return false;
        }

        (void)WaitForSingleObject(overlay_ready_, 3000);
        if (!overlay_ok_.load(std::memory_order_acquire)
            || overlay_hwnd_.load(std::memory_order_acquire) == nullptr)
        {
            stop_overlay_thread_locked();
            return false;
        }
        return true;
    }

    auto Win32Backlight::show_overlay_locked() -> bool
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            if (!ensure_overlay_thread_locked())
                return false;
            const HWND hwnd = overlay_hwnd_.load(std::memory_order_acquire);
            if (hwnd == nullptr)
                return false;
            DWORD_PTR result = 0;
            const LRESULT sent = SendMessageTimeoutW(hwnd, kMsgShowOverlay, 0, 0,
                                                     SMTO_ABORTIFHUNG, 1000, &result);
            if (sent != 0 && result != 0)
                return true;
            // 窗口句柄失活（桌面切换等）：重建一次再尝试显示。
            stop_overlay_thread_locked();
        }
        return false;
    }

    void Win32Backlight::hide_overlay_locked() noexcept
    {
        // 只隐藏不销毁：保留窗口与线程，下一次开启隐私屏无需重新创建，显隐零延迟。
        const HWND hwnd = overlay_hwnd_.load(std::memory_order_acquire);
        if (hwnd == nullptr)
            return;
        DWORD_PTR result = 0;
        (void)SendMessageTimeoutW(hwnd, kMsgHideOverlay, 0, 0, SMTO_ABORTIFHUNG, 1000, &result);
    }

    void Win32Backlight::stop_overlay_thread_locked() noexcept
    {
        const HWND hwnd = overlay_hwnd_.load(std::memory_order_acquire);
        if (overlay_thread_.joinable())
        {
            if (hwnd != nullptr)
                (void)SendMessageTimeoutW(hwnd, kMsgStopOverlay, 0, 0, SMTO_ABORTIFHUNG, 1000,
                                          nullptr);
            if (overlay_thread_.get_id() != std::this_thread::get_id())
                overlay_thread_.join();
            else
                overlay_thread_.detach();
        }
        overlay_hwnd_.store(nullptr, std::memory_order_release);
        overlay_ok_.store(false, std::memory_order_release);
    }

    void Win32Backlight::overlay_thread_main()
    {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &overlay_wnd_proc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kOverlayClassName;
        if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            overlay_ok_.store(false, std::memory_order_release);
            if (overlay_ready_ != nullptr)
                SetEvent(overlay_ready_);
            return;
        }

        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int h = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

        // 分层 + 透明样式：不抢焦点、不进 Alt+Tab、不拦截鼠标/触摸命中测试。
        // 创建后保持隐藏，只在开启隐私屏时显示，保证切换瞬时且第一帧即纯黑。
        const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE
                             | WS_EX_TRANSPARENT | WS_EX_LAYERED;
        HWND hwnd = CreateWindowExW(ex_style, kOverlayClassName, L"TethrLink Privacy",
                                    WS_POPUP, x, y, w, h, nullptr, nullptr, instance, nullptr);
        if (hwnd != nullptr)
        {
            (void)SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
            // 关键一步：声明该窗口“本地可见、但不出现在任何屏幕采集中”。
            // 失败时绝不能让黑窗显示出来，否则远端采集也会变成黑屏，直接销毁走回退。
            if (SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) != FALSE)
            {
                set_excluded_from_peek(hwnd);
                // 预绘制黑底，避免首次显示出现白/透明帧。
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
            }
            else
            {
                DestroyWindow(hwnd);
                hwnd = nullptr;
            }
        }

        const bool ok = hwnd != nullptr;
        overlay_hwnd_.store(ok ? hwnd : nullptr, std::memory_order_release);
        overlay_ok_.store(ok, std::memory_order_release);
        if (overlay_ready_ != nullptr)
            SetEvent(overlay_ready_);

        if (!ok)
            return;

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    auto Win32Backlight::enable_gamma_locked() -> bool
    {
        saved_.clear();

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

        return !saved_.empty();
    }

    void Win32Backlight::restore_gamma_locked() noexcept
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
    }

    void Win32Backlight::restore() noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        hide_overlay_locked();
        stop_overlay_thread_locked();
        using_overlay_ = false;
        restore_gamma_locked();
        active_ = false;
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
