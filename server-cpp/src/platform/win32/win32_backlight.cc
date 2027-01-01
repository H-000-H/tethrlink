#include "platform/win32/win32_backlight.hh"

#include <algorithm>
#include <atomic>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#ifndef LLKHF_ALTDOWN
#define LLKHF_ALTDOWN 0x00000020
#endif

namespace tethrlink::win32
{
    namespace
    {
        constexpr UINT kMsgShowOverlay = WM_APP + 0x2A;
        constexpr UINT kMsgHideOverlay = WM_APP + 0x2B;
        constexpr UINT kMsgStopOverlay = WM_APP + 0x2C;
        constexpr UINT kMsgRefreshMonitors = WM_APP + 0x2D;
        constexpr UINT kOverlayTimerId = 1;
        constexpr UINT kOverlayTimerMs = 70;
        constexpr UINT kHookMsgStop = WM_USER + 1;
        constexpr UINT kHookMsgLocalExit = WM_USER + 2;
        constexpr wchar_t kOverlayClassName[] = L"TethrLinkPrivacyOverlay";
        constexpr wchar_t kControllerClassName[] = L"TethrLinkPrivacyController";
        constexpr DWORD kDwmwaExcludedFromPeek = 12;

        std::atomic<Win32Backlight *> g_owner{nullptr};
        std::atomic<bool> g_hook_ctrl_down{false};
        std::atomic<ULONGLONG> g_last_touch_inject_tick{0};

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

        auto monitor_rect(HMONITOR monitor, RECT &rect) -> bool
        {
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) == FALSE)
                return false;
            rect = info.rcMonitor;
            return rect.right > rect.left && rect.bottom > rect.top;
        }

        struct MonitorList
        {
            std::vector<HMONITOR> items;
        };

        BOOL CALLBACK collect_monitors_proc(HMONITOR monitor, HDC, LPRECT, LPARAM lparam)
        {
            auto *list = reinterpret_cast<MonitorList *>(lparam);
            if (monitor != nullptr && list != nullptr)
                list->items.push_back(monitor);
            return TRUE;
        }

        auto collect_monitors() -> std::vector<HMONITOR>
        {
            MonitorList list;
            EnumDisplayMonitors(nullptr, nullptr, collect_monitors_proc,
                                reinterpret_cast<LPARAM>(&list));
            if (!list.items.empty())
                return list.items;
            // 极端情况（会话切换/显示驱动瞬间未枚举到）：退回整块虚拟桌面。
            POINT pt{0, 0};
            if (const HMONITOR primary = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
                primary != nullptr)
            {
                list.items.push_back(primary);
            }
            return list.items;
        }
    }  // namespace

    void note_remote_touch_injection() noexcept
    {
        g_last_touch_inject_tick.store(GetTickCount64(), std::memory_order_relaxed);
    }

    LRESULT CALLBACK Win32Backlight::overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam,
                                                       LPARAM lparam)
    {
        auto *self = g_owner.load(std::memory_order_acquire);
        switch (msg)
        {
        case WM_NCHITTEST:
            // 让远端注入的鼠标/触摸穿过隐私窗体落到真实桌面窗口上。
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
                FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
        case WM_SETTINGCHANGE:
            if (self != nullptr)
            {
                const HWND ctl = self->controller_hwnd_.load(std::memory_order_acquire);
                if (ctl != nullptr)
                    PostMessageW(ctl, kMsgRefreshMonitors, 0, 0);
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wparam & 0xFFF0u) == SC_CLOSE)
                return 0;
            break;
        case WM_CLOSE:
            return 0;
        case kMsgShowOverlay:
            if (self == nullptr)
                return 0;
            self->refresh_monitor_windows(true);
            if (!self->all_monitors_covered())
            {
                self->refresh_monitor_windows(false);
                return 0;
            }
            // 物理屏隐私期间隐藏本机鼠标指针，并持续压在最顶层之上
            // （防止 Windows 触控反馈/贴靠提示/通知浮层盖在黑色遮挡上）。
            while (ShowCursor(FALSE) >= 0)
            {
            }
            SetTimer(hwnd, kOverlayTimerId, kOverlayTimerMs, nullptr);
            return 1;
        case kMsgHideOverlay:
            if (self != nullptr)
            {
                KillTimer(hwnd, kOverlayTimerId);
                self->refresh_monitor_windows(false);
                while (ShowCursor(TRUE) < 0)
                {
                }
            }
            return 1;
        case WM_TIMER:
            if (wparam == kOverlayTimerId && self != nullptr
                && self->overlay_visible_.load(std::memory_order_relaxed))
            {
                for (const auto &w : self->overlay_windows_)
                {
                    if (w.hwnd == nullptr || IsWindow(w.hwnd) == FALSE)
                        continue;
                    if (IsWindowVisible(w.hwnd) == FALSE)
                        ShowWindow(w.hwnd, SW_SHOWNOACTIVATE);
                    SetWindowPos(w.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                }
            }
            return 0;
        case kMsgRefreshMonitors:
            if (self != nullptr)
                self->refresh_monitor_windows(
                    self->overlay_visible_.load(std::memory_order_relaxed));
            return 0;
        case kMsgStopOverlay:
            KillTimer(hwnd, kOverlayTimerId);
            if (self != nullptr)
            {
                for (const auto &w : self->overlay_windows_)
                {
                    if (w.hwnd != nullptr && IsWindow(w.hwnd) != FALSE)
                        DestroyWindow(w.hwnd);
                }
                self->overlay_windows_.clear();
                self->overlay_visible_.store(false, std::memory_order_relaxed);
                while (ShowCursor(TRUE) < 0)
                {
                }
            }
            if (hwnd != nullptr && IsWindow(hwnd) != FALSE)
                DestroyWindow(hwnd);
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            if (self != nullptr && hwnd == self->controller_hwnd_.load(std::memory_order_acquire))
                PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    LRESULT CALLBACK Win32Backlight::keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam)
    {
        if (code < 0)
            return CallNextHookEx(nullptr, code, wparam, lparam);
        const auto *ks = reinterpret_cast<const KBDLLHOOKSTRUCT *>(lparam);
        if (ks == nullptr)
            return CallNextHookEx(nullptr, code, wparam, lparam);

        // 远端注入的键盘事件带标记（或系统标记为 injected）直接放行。
        if (ks->dwExtraInfo == kInjectedInputMarker || (ks->flags & LLKHF_INJECTED) != 0)
            return CallNextHookEx(nullptr, code, wparam, lparam);

        const bool key_down = (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN);
        const bool key_up = (wparam == WM_KEYUP || wparam == WM_SYSKEYUP);
        if (ks->vkCode == VK_LCONTROL || ks->vkCode == VK_RCONTROL)
        {
            if (key_down)
                g_hook_ctrl_down.store(true, std::memory_order_relaxed);
            else if (key_up)
                g_hook_ctrl_down.store(false, std::memory_order_relaxed);
            return 1;
        }
        if (key_down && ks->vkCode == 'P' && g_hook_ctrl_down.load(std::memory_order_relaxed))
        {
            if (auto *self = g_owner.load(std::memory_order_acquire); self != nullptr)
            {
                const DWORD tid = self->hook_thread_id_.load(std::memory_order_acquire);
                if (tid != 0)
                    PostThreadMessageW(tid, kHookMsgLocalExit, 0, 0);
            }
            return 1;
        }
        // 物理键盘全部吞掉，阻止本机旁人在黑屏状态下盲操作电脑。
        return 1;
    }

    LRESULT CALLBACK Win32Backlight::mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam)
    {
        if (code < 0)
            return CallNextHookEx(nullptr, code, wparam, lparam);
        const auto *ms = reinterpret_cast<const MSLLHOOKSTRUCT *>(lparam);
        if (ms == nullptr)
            return CallNextHookEx(nullptr, code, wparam, lparam);
        if (ms->dwExtraInfo == kInjectedInputMarker || (ms->flags & LLMHF_INJECTED) != 0)
            return CallNextHookEx(nullptr, code, wparam, lparam);
        // InjectTouchInput 没有 dwExtraInfo，触控派生出的鼠标事件在注入后短时间内放行，
        // 否则隐私模式下平板触控会时灵时不灵。
        const ULONGLONG last_touch = g_last_touch_inject_tick.load(std::memory_order_relaxed);
        if (last_touch != 0 && GetTickCount64() - last_touch <= 250)
            return CallNextHookEx(nullptr, code, wparam, lparam);
        // 物理鼠标全部吞掉；远端注入放行。
        return 1;
    }

    Win32Backlight::Win32Backlight()
    {
        g_owner.store(this, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mu_);
        (void)ensure_overlay_thread_locked();
    }

    Win32Backlight::~Win32Backlight()
    {
        restore();
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_hooks_locked();
            stop_overlay_thread_locked();
            if (overlay_ready_ != nullptr)
            {
                CloseHandle(overlay_ready_);
                overlay_ready_ = nullptr;
            }
            if (hook_ready_ != nullptr)
            {
                CloseHandle(hook_ready_);
                hook_ready_ = nullptr;
            }
        }
        g_owner.store(nullptr, std::memory_order_release);
    }

    auto Win32Backlight::active() const -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        return active_;
    }

    void Win32Backlight::set_local_exit_handler(std::function<void()> cb)
    {
        std::lock_guard<std::mutex> lock(mu_);
        local_exit_handler_ = std::move(cb);
    }

    void Win32Backlight::on_local_exit_requested()
    {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cb = local_exit_handler_;
        }
        if (cb)
            cb();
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

    auto Win32Backlight::restore() noexcept -> void
    {
        std::lock_guard<std::mutex> lock(mu_);
        disable_locked();
    }

    auto Win32Backlight::overlay_supported() -> bool
    {
        static const bool supported = [] {
            ULONG build = 0;
            if (!query_windows_build(build))
                return false;
            // Windows 10 2004 (19041) 起才真正支持 WDA_EXCLUDEFROMCAPTURE。
            return build >= 19041;
        }();
        return supported;
    }

    auto Win32Backlight::enable_locked() -> bool
    {
        saved_.clear();
        using_overlay_ = false;
        active_ = false;
        disable_touch_feedback_locked();

        if (overlay_supported() && show_overlay_locked())
        {
            if (!start_hooks_locked())
            {
                hide_overlay_locked();
                restore_touch_feedback_locked();
                return false;
            }
            using_overlay_ = true;
            active_ = true;
            return true;
        }

        // 回退：gamma ramp 拉黑（仍然配合输入钩子）。
        if (start_hooks_locked())
        {
            if (enable_gamma_locked())
            {
                active_ = true;
                return true;
            }
            stop_hooks_locked();
        }
        restore_touch_feedback_locked();
        return false;
    }

    void Win32Backlight::disable_locked() noexcept
    {
        hide_overlay_locked();
        using_overlay_ = false;
        stop_hooks_locked();
        restore_gamma_locked();
        restore_touch_feedback_locked();
        active_ = false;
    }

    void Win32Backlight::disable_touch_feedback_locked() noexcept
    {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0,
                          KEY_QUERY_VALUE | KEY_SET_VALUE, &key)
            != ERROR_SUCCESS)
            return;
        if (!touch_feedback_saved_)
        {
            auto read_value = [&](const wchar_t *name, std::uint32_t &out) -> bool {
                DWORD type = 0;
                DWORD size = sizeof(out);
                return RegQueryValueExW(key, name, nullptr, &type,
                                        reinterpret_cast<LPBYTE>(&out), &size)
                           == ERROR_SUCCESS
                    && type == REG_DWORD;
            };
            contact_vis_present_ = read_value(L"ContactVisualization", saved_contact_vis_);
            gesture_vis_present_ = read_value(L"GestureVisualization", saved_gesture_vis_);
            touch_feedback_saved_ = true;
        }
        const std::uint32_t zero = 0;
        (void)RegSetValueExW(key, L"ContactVisualization", 0, REG_DWORD,
                             reinterpret_cast<const BYTE *>(&zero), sizeof(zero));
        (void)RegSetValueExW(key, L"GestureVisualization", 0, REG_DWORD,
                             reinterpret_cast<const BYTE *>(&zero), sizeof(zero));
        RegCloseKey(key);
        SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                           reinterpret_cast<LPARAM>(L"ContactVisualization"));
    }

    void Win32Backlight::restore_touch_feedback_locked() noexcept
    {
        if (!touch_feedback_saved_)
            return;
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Cursors", 0,
                          KEY_SET_VALUE, &key)
            == ERROR_SUCCESS)
        {
            auto restore_value = [&](const wchar_t *name, bool present, std::uint32_t value) {
                if (present)
                {
                    (void)RegSetValueExW(key, name, 0, REG_DWORD,
                                         reinterpret_cast<const BYTE *>(&value),
                                         sizeof(value));
                }
                else
                {
                    (void)RegDeleteValueW(key, name);
                }
            };
            restore_value(L"ContactVisualization", contact_vis_present_, saved_contact_vis_);
            restore_value(L"GestureVisualization", gesture_vis_present_, saved_gesture_vis_);
            RegCloseKey(key);
        }
        touch_feedback_saved_ = false;
        SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                           reinterpret_cast<LPARAM>(L"ContactVisualization"));
    }

    auto Win32Backlight::ensure_overlay_thread_locked() -> bool
    {
        if (!overlay_supported())
            return false;
        const HWND existing = controller_hwnd_.load(std::memory_order_acquire);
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
        controller_hwnd_.store(nullptr, std::memory_order_release);
        overlay_windows_.clear();
        overlay_visible_ = false;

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
            || controller_hwnd_.load(std::memory_order_acquire) == nullptr)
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
            const HWND ctl = controller_hwnd_.load(std::memory_order_acquire);
            if (ctl == nullptr)
                return false;
            DWORD_PTR result = 0;
            const LRESULT sent = SendMessageTimeoutW(ctl, kMsgShowOverlay, 0, 0,
                                                     SMTO_ABORTIFHUNG, 1500, &result);
            if (sent != 0 && result != 0)
            {
                overlay_visible_.store(true, std::memory_order_relaxed);
                return true;
            }
            stop_overlay_thread_locked();
        }
        return false;
    }

    void Win32Backlight::hide_overlay_locked() noexcept
    {
        overlay_visible_.store(false, std::memory_order_relaxed);
        const HWND ctl = controller_hwnd_.load(std::memory_order_acquire);
        if (ctl == nullptr)
            return;
        DWORD_PTR result = 0;
        (void)SendMessageTimeoutW(ctl, kMsgHideOverlay, 0, 0, SMTO_ABORTIFHUNG, 1000, &result);
    }

    void Win32Backlight::stop_overlay_thread_locked() noexcept
    {
        const HWND ctl = controller_hwnd_.load(std::memory_order_acquire);
        overlay_visible_.store(false, std::memory_order_relaxed);
        if (overlay_thread_.joinable())
        {
            if (ctl != nullptr)
                (void)SendMessageTimeoutW(ctl, kMsgStopOverlay, 0, 0, SMTO_ABORTIFHUNG, 1000,
                                          nullptr);
            if (overlay_thread_.get_id() != std::this_thread::get_id())
                overlay_thread_.join();
            else
                overlay_thread_.detach();
        }
        controller_hwnd_.store(nullptr, std::memory_order_release);
        overlay_ok_.store(false, std::memory_order_release);
        overlay_windows_.clear();
    }

    void Win32Backlight::refresh_monitor_windows(bool show)
    {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        const auto monitors = collect_monitors();

        // 移除已不存在的显示器对应的隐藏窗。
        for (auto it = overlay_windows_.begin(); it != overlay_windows_.end();)
        {
            const bool still_exists =
                std::find(monitors.begin(), monitors.end(), it->monitor) != monitors.end();
            if (!still_exists)
            {
                if (it->hwnd != nullptr && IsWindow(it->hwnd) != FALSE)
                    DestroyWindow(it->hwnd);
                it = overlay_windows_.erase(it);
            }
            else
            {
                ++it;
            }
        }

        for (const HMONITOR mon : monitors)
        {
            RECT rc{};
            if (!monitor_rect(mon, rc))
                continue;
            auto it = std::find_if(overlay_windows_.begin(), overlay_windows_.end(),
                                   [mon](const OverlayWindow &w) { return w.monitor == mon; });
            HWND hwnd = nullptr;
            if (it == overlay_windows_.end())
            {
                const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE
                                     | WS_EX_TRANSPARENT | WS_EX_LAYERED;
                hwnd = CreateWindowExW(ex_style, kOverlayClassName, L"TethrLink Privacy", WS_POPUP,
                                       rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                                       nullptr, nullptr, instance, nullptr);
                if (hwnd == nullptr)
                    continue;
                (void)SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
                if (SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) == FALSE)
                {
                    DestroyWindow(hwnd);
                    continue;
                }
                set_excluded_from_peek(hwnd);
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
                overlay_windows_.push_back(OverlayWindow{mon, hwnd});
            }
            else
            {
                hwnd = it->hwnd;
                if (hwnd == nullptr || IsWindow(hwnd) == FALSE)
                {
                    it->hwnd = nullptr;
                    continue;
                }
            }

            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, w, h,
                         SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            // 显示器变化/系统重建 DWM 后 affinity 可能失效，重新声明。
            (void)SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
            set_excluded_from_peek(hwnd);
            if (show)
            {
                RedrawWindow(hwnd, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, w, h,
                             SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
            }
            else
            {
                ShowWindow(hwnd, SW_HIDE);
            }
        }
        overlay_visible_.store(show, std::memory_order_relaxed);
    }

    auto Win32Backlight::all_monitors_covered() const -> bool
    {
        const auto monitors = collect_monitors();
        if (monitors.empty())
            return false;
        for (const HMONITOR mon : monitors)
        {
            RECT rc{};
            if (!monitor_rect(mon, rc))
                continue;
            bool covered = false;
            for (const auto &w : overlay_windows_)
            {
                if (w.monitor != mon || w.hwnd == nullptr || IsWindowVisible(w.hwnd) == FALSE)
                    continue;
                RECT wr{};
                if (GetWindowRect(w.hwnd, &wr) == FALSE)
                    continue;
                if (wr.left <= rc.left && wr.top <= rc.top && wr.right >= rc.right
                    && wr.bottom >= rc.bottom)
                {
                    covered = true;
                    break;
                }
            }
            if (!covered)
                return false;
        }
        return true;
    }

    void Win32Backlight::overlay_thread_main()
    {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Win32Backlight::overlay_wnd_proc;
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
        WNDCLASSEXW cwc = wc;
        cwc.lpszClassName = kControllerClassName;
        cwc.hbrBackground = nullptr;
        if (RegisterClassExW(&cwc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            overlay_ok_.store(false, std::memory_order_release);
            if (overlay_ready_ != nullptr)
                SetEvent(overlay_ready_);
            return;
        }

        const HWND ctl = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kControllerClassName,
                                         L"TethrLinkPrivacyCtl", WS_POPUP, 0, 0, 1, 1, nullptr,
                                         nullptr, instance, nullptr);
        if (ctl == nullptr)
        {
            overlay_ok_.store(false, std::memory_order_release);
            if (overlay_ready_ != nullptr)
                SetEvent(overlay_ready_);
            return;
        }
        controller_hwnd_.store(ctl, std::memory_order_release);
        refresh_monitor_windows(false);

        const bool ok = !overlay_windows_.empty();
        overlay_ok_.store(ok, std::memory_order_release);
        if (overlay_ready_ != nullptr)
            SetEvent(overlay_ready_);
        if (!ok)
        {
            DestroyWindow(ctl);
            controller_hwnd_.store(nullptr, std::memory_order_release);
            return;
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        for (const auto &w : overlay_windows_)
        {
            if (w.hwnd != nullptr && IsWindow(w.hwnd) != FALSE)
                DestroyWindow(w.hwnd);
        }
        overlay_windows_.clear();
        controller_hwnd_.store(nullptr, std::memory_order_release);
        overlay_ok_.store(false, std::memory_order_release);
    }

    auto Win32Backlight::start_hooks_locked() -> bool
    {
        if (hooks_ok_.load(std::memory_order_acquire))
            return true;
        if (hook_thread_.joinable())
            stop_hooks_locked();
        if (hook_ready_ == nullptr)
        {
            hook_ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (hook_ready_ == nullptr)
                return false;
        }
        ResetEvent(hook_ready_);
        g_hook_ctrl_down.store(false, std::memory_order_relaxed);
        hooks_ok_.store(false, std::memory_order_release);
        try
        {
            hook_thread_ = std::thread([this] { hook_thread_main(); });
        }
        catch (...)
        {
            return false;
        }
        (void)WaitForSingleObject(hook_ready_, 2500);
        if (!hooks_ok_.load(std::memory_order_acquire))
        {
            stop_hooks_locked();
            return false;
        }
        return true;
    }

    void Win32Backlight::stop_hooks_locked() noexcept
    {
        const DWORD tid = hook_thread_id_.load(std::memory_order_acquire);
        if (tid != 0)
            (void)PostThreadMessageW(tid, kHookMsgStop, 0, 0);
        if (hook_thread_.joinable())
        {
            if (hook_thread_.get_id() != std::this_thread::get_id())
                hook_thread_.join();
            else
                hook_thread_.detach();
        }
        hooks_ok_.store(false, std::memory_order_release);
        hook_thread_id_.store(0, std::memory_order_release);
        g_hook_ctrl_down.store(false, std::memory_order_relaxed);
    }

    void Win32Backlight::hook_thread_main()
    {
        const HMODULE module = GetModuleHandleW(nullptr);
        HHOOK kb = SetWindowsHookExW(WH_KEYBOARD_LL, &Win32Backlight::keyboard_hook_proc, module, 0);
        HHOOK ms = nullptr;
        if (kb != nullptr)
            ms = SetWindowsHookExW(WH_MOUSE_LL, &Win32Backlight::mouse_hook_proc, module, 0);
        if (kb == nullptr || ms == nullptr)
        {
            if (kb != nullptr)
                UnhookWindowsHookEx(kb);
            if (ms != nullptr)
                UnhookWindowsHookEx(ms);
            hooks_ok_.store(false, std::memory_order_release);
            if (hook_ready_ != nullptr)
                SetEvent(hook_ready_);
            return;
        }
        hook_keyboard_.store(kb, std::memory_order_release);
        hook_mouse_.store(ms, std::memory_order_release);
        hook_thread_id_.store(GetCurrentThreadId(), std::memory_order_release);
        hooks_ok_.store(true, std::memory_order_release);
        if (hook_ready_ != nullptr)
            SetEvent(hook_ready_);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            if (msg.message == kHookMsgStop)
                break;
            if (msg.message == kHookMsgLocalExit)
            {
                on_local_exit_requested();
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (const HHOOK h = hook_keyboard_.exchange(nullptr, std::memory_order_acq_rel);
            h != nullptr)
            UnhookWindowsHookEx(h);
        if (const HHOOK h = hook_mouse_.exchange(nullptr, std::memory_order_acq_rel); h != nullptr)
            UnhookWindowsHookEx(h);
        hook_thread_id_.store(0, std::memory_order_release);
        hooks_ok_.store(false, std::memory_order_release);
        g_hook_ctrl_down.store(false, std::memory_order_relaxed);
    }

    auto Win32Backlight::enable_gamma_locked() -> bool
    {
        saved_.clear();
        MonitorList list;
        EnumDisplayMonitors(nullptr, nullptr, collect_monitors_proc, reinterpret_cast<LPARAM>(&list));
        for (const HMONITOR mon : list.items)
        {
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(mon, &info) == FALSE || info.szDevice[0] == L'\0')
                continue;
            const std::wstring device(info.szDevice);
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
        for (const auto &saved : saved_)
        {
            HDC hdc = CreateDCW(L"DISPLAY", saved.device.c_str(), nullptr, nullptr);
            if (hdc == nullptr)
                continue;
            (void)SetDeviceGammaRamp(hdc, const_cast<std::uint16_t *>(saved.ramp.data()));
            DeleteDC(hdc);
        }
        saved_.clear();
    }

}  // namespace tethrlink::win32
