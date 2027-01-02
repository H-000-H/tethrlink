#ifdef _WIN32

#include "platform/win32/win32_input.hh"
#include "platform/win32/win32_backlight.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>

#ifndef TOUCH_FEEDBACK_NONE
#define TOUCH_FEEDBACK_NONE 0x00000003
#endif

namespace tethrlink::win32
{
    namespace
    {
        // UAC 提升提示即使在普通 Default 桌面（PromptOnSecureDesktop=0），宿主 consent.exe
        // 也会拒绝 InjectTouchInput(ERROR_ACCESS_DENIED)。直接识别前台 consent.exe 并改走
        // SendInput 鼠标模拟，避免第一次点击被吞。
        auto foreground_is_consent() noexcept -> bool
        {
            const HWND fg = GetForegroundWindow();
            if (fg == nullptr)
                return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            if (pid == 0)
                return false;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h == nullptr)
                return false;
            wchar_t path[512]{};
            DWORD n = static_cast<DWORD>(std::size(path));
            const BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
            CloseHandle(h);
            if (!ok)
                return false;
            const wchar_t *base = std::wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            return _wcsicmp(base, L"consent.exe") == 0;
        }
        void tag_injected_input(INPUT &in) noexcept
        {
            if (in.type == INPUT_MOUSE)
                in.mi.dwExtraInfo = kInjectedInputMarker;
            else if (in.type == INPUT_KEYBOARD)
                in.ki.dwExtraInfo = kInjectedInputMarker;
        }

        auto send_tagged(INPUT &in) -> bool
        {
            tag_injected_input(in);
            return ::SendInput(1, &in, sizeof(INPUT)) == 1;
        }

        auto send_tagged(std::vector<INPUT> &inputs) -> bool
        {
            for (auto &in : inputs)
                tag_injected_input(in);
            const UINT n = static_cast<UINT>(inputs.size());
            return ::SendInput(n, inputs.data(), sizeof(INPUT)) == n;
        }

        struct ThreadDesktopBinding
        {
            HDESK desk = nullptr;
            std::uint64_t gen = 0;
        };
        thread_local ThreadDesktopBinding tls_desktop{};

        auto open_input_desktop_all() noexcept -> HDESK
        {
            // 与 directgate helper 一致：优先申请 GENERIC_ALL，确保 SetThreadDesktop 后的线程
            // 对安全桌面拥有完整输入权限。
            HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
            if (desk == nullptr)
                desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS
                                                   | DESKTOP_SWITCHDESKTOP | DESKTOP_ENUMERATE
                                                   | DESKTOP_CREATEWINDOW | DESKTOP_HOOKCONTROL);
            return desk;
        }

        struct ScanEntry
        {
            std::uint8_t scan;
            bool extended;
        };

        /** 编译期预计算 256 项 USB HID Usage → Windows PS/2 Set-1 扫描码查表（512B .rodata）。 */
        inline constexpr std::array<ScanEntry, 256> kHidToScanLut = []() consteval {
            std::array<ScanEntry, 256> t{};
            t[0x04] = {0x1E, false};
            t[0x05] = {0x30, false};
            t[0x06] = {0x2E, false};
            t[0x07] = {0x20, false};
            t[0x08] = {0x12, false};
            t[0x09] = {0x21, false};
            t[0x0A] = {0x22, false};
            t[0x0B] = {0x23, false};
            t[0x0C] = {0x17, false};
            t[0x0D] = {0x24, false};
            t[0x0E] = {0x25, false};
            t[0x0F] = {0x26, false};
            t[0x10] = {0x32, false};
            t[0x11] = {0x31, false};
            t[0x12] = {0x18, false};
            t[0x13] = {0x19, false};
            t[0x14] = {0x10, false};
            t[0x15] = {0x13, false};
            t[0x16] = {0x1F, false};
            t[0x17] = {0x14, false};
            t[0x18] = {0x16, false};
            t[0x19] = {0x2F, false};
            t[0x1A] = {0x11, false};
            t[0x1B] = {0x2D, false};
            t[0x1C] = {0x15, false};
            t[0x1D] = {0x2C, false};
            t[0x1E] = {0x02, false};
            t[0x1F] = {0x03, false};
            t[0x20] = {0x04, false};
            t[0x21] = {0x05, false};
            t[0x22] = {0x06, false};
            t[0x23] = {0x07, false};
            t[0x24] = {0x08, false};
            t[0x25] = {0x09, false};
            t[0x26] = {0x0A, false};
            t[0x27] = {0x0B, false};
            t[0x28] = {0x1C, false};
            t[0x29] = {0x01, false};
            t[0x2A] = {0x0E, false};
            t[0x2B] = {0x0F, false};
            t[0x2C] = {0x39, false};
            t[0x2D] = {0x0C, false};
            t[0x2E] = {0x0D, false};
            t[0x2F] = {0x1A, false};
            t[0x30] = {0x1B, false};
            t[0x31] = {0x2B, false};
            t[0x33] = {0x27, false};
            t[0x34] = {0x28, false};
            t[0x35] = {0x29, false};
            t[0x36] = {0x33, false};
            t[0x37] = {0x34, false};
            t[0x38] = {0x35, false};
            t[0x39] = {0x3A, false};
            t[0x3A] = {0x3B, false};
            t[0x3B] = {0x3C, false};
            t[0x3C] = {0x3D, false};
            t[0x3D] = {0x3E, false};
            t[0x3E] = {0x3F, false};
            t[0x3F] = {0x40, false};
            t[0x40] = {0x41, false};
            t[0x41] = {0x42, false};
            t[0x42] = {0x43, false};
            t[0x43] = {0x44, false};
            t[0x44] = {0x57, false};
            t[0x45] = {0x58, false};
            t[0x46] = {0x37, true};
            t[0x47] = {0x46, false};
            t[0x49] = {0x52, true};
            t[0x4A] = {0x47, true};
            t[0x4B] = {0x49, true};
            t[0x4C] = {0x53, true};
            t[0x4D] = {0x4F, true};
            t[0x4E] = {0x51, true};
            t[0x4F] = {0x4D, true};
            t[0x50] = {0x4B, true};
            t[0x51] = {0x50, true};
            t[0x52] = {0x48, true};
            t[0x53] = {0x45, false};
            t[0x54] = {0x35, true};
            t[0x55] = {0x37, false};
            t[0x56] = {0x4A, false};
            t[0x57] = {0x4E, false};
            t[0x58] = {0x1C, true};
            t[0xE0] = {0x1D, false};
            t[0xE1] = {0x2A, false};
            t[0xE2] = {0x38, false};
            t[0xE3] = {0x5B, true};
            t[0xE4] = {0x1D, true};
            t[0xE5] = {0x36, false};
            t[0xE6] = {0x38, true};
            t[0xE7] = {0x5C, true};
            return t;
        }();

        [[nodiscard]] constexpr auto hid_to_scancode(std::uint8_t usage) noexcept -> ScanEntry
        {
            return kHidToScanLut[usage];
        }

        constexpr std::array<std::pair<std::uint8_t, std::uint8_t>, 8> kModifierBits{{
            {0x01, 0xE0},
            {0x02, 0xE1},
            {0x04, 0xE2},
            {0x08, 0xE3},
            {0x10, 0xE4},
            {0x20, 0xE5},
            {0x40, 0xE6},
            {0x80, 0xE7},
        }};

        void fill_touch_contact(POINTER_TOUCH_INFO &ti, std::size_t slot, LONG x,
                                LONG y) noexcept
        {
            ti = {};
            ti.pointerInfo.pointerType = PT_TOUCH;
            ti.pointerInfo.pointerId = static_cast<UINT32>(slot);
            ti.pointerInfo.ptPixelLocation.x = x;
            ti.pointerInfo.ptPixelLocation.y = y;
            ti.touchFlags = TOUCH_FLAG_NONE;
            ti.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_ORIENTATION | TOUCH_MASK_PRESSURE;
            ti.orientation = 90;
            // Win32 POINTER_TOUCH_INFO 规范：pressure ∈ [0, 1024]，接触面积 ±6px（12×12px 指腹）；
            // 注意绝不能手动传 POINTER_FLAG_PRIMARY，InjectTouchInput 要求由内核自动分配，手动传必返 87！
            ti.pressure = 512;
            ti.rcContact.left = x - 6;
            ti.rcContact.right = x + 6;
            ti.rcContact.top = y - 6;
            ti.rcContact.bottom = y + 6;
        }

    }  // namespace

    namespace
    {
        std::once_flag g_touch_probe_once;
        bool g_touch_probe_ok = false;
        std::uint32_t g_touch_probe_err = 0;
    }  // namespace

    auto Win32InputInjector::probe_native_touch() noexcept -> bool
    {
        std::call_once(g_touch_probe_once, [] {
            if (InitializeTouchInjection(static_cast<UINT32>(kMaxTouchSlots), TOUCH_FEEDBACK_NONE)
                != FALSE)
            {
                g_touch_probe_ok = true;
                g_touch_probe_err = 0;
            }
            else
            {
                g_touch_probe_ok = false;
                g_touch_probe_err = GetLastError();
            }
        });
        return g_touch_probe_ok;
    }

    auto Win32InputInjector::native_touch_init_error() noexcept -> std::uint32_t
    {
        return g_touch_probe_err;
    }

    Win32InputInjector::Win32InputInjector(const MonitorGeometry &monitor) : monitor_(monitor)
    {
        // 进程由服务以 WinSta0\Default 启动，普通桌面下不需要 SetThreadDesktop/重置状态；
        // 仅在检测到 Winlogon/UAC 等非 Default 输入桌面变化时才切入安全桌面路径。
        current_desktop_.assign(L"Default");
        desktop_gen_ = 0;
        secure_desktop_ = false;
        last_desktop_poll_ms_ = GetTickCount64();
        touch_ready_ = probe_native_touch();
        if (touch_ready_)
        {
            touch_keepalive_stop_.store(false, std::memory_order_relaxed);
            touch_keepalive_ = std::thread([this] { touch_keepalive_loop(); });
        }
    }

    Win32InputInjector::~Win32InputInjector()
    {
        touch_keepalive_stop_.store(true, std::memory_order_relaxed);
        if (touch_keepalive_.joinable())
            touch_keepalive_.join();
        release_all();
    }

    void Win32InputInjector::update_monitor(const MonitorGeometry &monitor) noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        monitor_ = monitor;
    }

    void Win32InputInjector::reset_for_desktop_switch_locked() noexcept
    {
        // 切换桌面后旧桌面上的按键/触点状态全部作废：只清本地状态，不向旧桌面补发抬起。
        header_mouse_active_ = false;
        header_mouse_tick_ms_ = 0;
        for (auto &c : contacts_)
        {
            c.active = false;
            c.canceled = false;
        }
        kernel_active_.fill(false);
        kernel_x_.fill(0);
        kernel_y_.fill(0);
        tap_pending_.fill(false);
        touch_dirty_ = false;
        touch_consecutive_fail_ = 0;
        held_buttons_mask_ = 0;
        held_keys_.clear();
        axis_accum_x_ = 0.0F;
        axis_accum_y_ = 0.0F;
        wheel_accum_x_ = 0.0F;
        wheel_accum_y_ = 0.0F;
        secure_mouse_down_ = false;
        secure_mouse_slot_ = 0;
        mouse_fallback_until_ms_ = 0;
    }

    void Win32InputInjector::sync_desktop_locked(bool force) noexcept
    {
        const ULONGLONG now = GetTickCount64();
        if (force || desktop_gen_ == 0 || now - last_desktop_poll_ms_ >= 150)
        {
            last_desktop_poll_ms_ = now;
            HDESK probe = open_input_desktop_all();
            if (probe != nullptr)
            {
                wchar_t name_buf[128]{};
                DWORD needed = 0;
                std::wstring name;
                if (GetUserObjectInformationW(probe, UOI_NAME, name_buf, sizeof(name_buf), &needed))
                    name.assign(name_buf);
                CloseDesktop(probe);
                if (!name.empty() && name != current_desktop_)
                {
                    current_desktop_ = name;
                    secure_desktop_ = (name != L"Default");
                    ++desktop_gen_;
                    reset_for_desktop_switch_locked();
                }
            }
        }
        if (desktop_gen_ != 0 && tls_desktop.gen != desktop_gen_)
        {
            HDESK want = open_input_desktop_all();
            if (want != nullptr)
            {
                if (SetThreadDesktop(want))
                {
                    if (tls_desktop.desk != nullptr)
                        CloseDesktop(tls_desktop.desk);
                    tls_desktop.desk = want;
                    tls_desktop.gen = desktop_gen_;
                }
                else
                {
                    CloseDesktop(want);
                }
            }
        }
    }

    void Win32InputInjector::to_monitor_pixels(float nx, float ny, LONG &px,
                                               LONG &py) const noexcept
    {
        const float cx = std::clamp(nx, 0.0F, 1.0F);
        const float cy = std::clamp(ny, 0.0F, 1.0F);
        px = static_cast<LONG>(monitor_.left)
           + static_cast<LONG>(
                 std::lround(cx * static_cast<float>(std::max(1, monitor_.width - 1))));
        py = static_cast<LONG>(monitor_.top)
           + static_cast<LONG>(
                 std::lround(cy * static_cast<float>(std::max(1, monitor_.height - 1))));
    }

    void Win32InputInjector::to_virtual_desktop_abs(float nx, float ny, LONG &abs_x,
                                                    LONG &abs_y) const noexcept
    {
        LONG px = 0;
        LONG py = 0;
        to_monitor_pixels(nx, ny, px, py);

        const int vleft = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vtop = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

        abs_x = static_cast<LONG>(std::clamp<long long>(
            (static_cast<long long>(px - vleft) * 65535LL) / std::max(1, vw - 1), 0LL, 65535LL));
        abs_y = static_cast<LONG>(std::clamp<long long>(
            (static_cast<long long>(py - vtop) * 65535LL) / std::max(1, vh - 1), 0LL, 65535LL));
    }

    auto Win32InputInjector::move_to(float nx, float ny) -> bool
    {
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return false;
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        LONG ax = 0;
        LONG ay = 0;
        to_virtual_desktop_abs(nx, ny, ax, ay);

        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = ax;
        in.mi.dy = ay;
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        return send_tagged(in);
    }

    auto Win32InputInjector::button(std::uint8_t idx, bool pressed) -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        secure_mouse_down_ = false;
        if (pressed)
            release_all_touches_locked();

        INPUT in{};
        in.type = INPUT_MOUSE;
        switch (idx)
        {
        case 0: in.mi.dwFlags = pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        case 1: in.mi.dwFlags = pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 2: in.mi.dwFlags = pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        case 3:
            in.mi.dwFlags = pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON1;
            break;
        case 4:
            in.mi.dwFlags = pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON2;
            break;
        default: return false;
        }
        const std::uint8_t bit = static_cast<std::uint8_t>(1U << idx);
        if (pressed)
            held_buttons_mask_ |= bit;
        else
            held_buttons_mask_ = static_cast<std::uint8_t>(held_buttons_mask_ & ~bit);
        return send_tagged(in);
    }

    void Win32InputInjector::axis(float dx, float dy)
    {
        if (!std::isfinite(dx) || !std::isfinite(dy))
            return;
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        // 自然触屏滚动方向对齐 TouchPointerRecognizer：
        //   · 手指向上滑 (dy < 0) → 页面向下滚 → Windows MOUSEEVENTF_WHEEL 负值 (iy < 0)
        //   · 手指向右滑 (dx > 0) → 内容向右移（页面向左滚）→ Windows MOUSEEVENTF_HWHEEL 负值 (ix < 0)
        constexpr float kNotchesPerScreen = 12.0F;
        axis_accum_x_ += -dx * kNotchesPerScreen * static_cast<float>(WHEEL_DELTA);
        axis_accum_y_ += dy * kNotchesPerScreen * static_cast<float>(WHEEL_DELTA);

        const auto ix = static_cast<int>(std::trunc(axis_accum_x_));
        const auto iy = static_cast<int>(std::trunc(axis_accum_y_));
        axis_accum_x_ -= static_cast<float>(ix);
        axis_accum_y_ -= static_cast<float>(iy);

        if (iy != 0)
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(iy);
            (void)send_tagged(in);
        }
        if (ix != 0)
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            in.mi.mouseData = static_cast<DWORD>(ix);
            (void)send_tagged(in);
        }
    }

    void Win32InputInjector::wheel(float dx, float dy)
    {
        if (!std::isfinite(dx) || !std::isfinite(dy))
            return;
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        wheel_accum_x_ += dx * static_cast<float>(WHEEL_DELTA);
        wheel_accum_y_ += dy * static_cast<float>(WHEEL_DELTA);
        const auto ix = static_cast<int>(std::trunc(wheel_accum_x_));
        const auto iy = static_cast<int>(std::trunc(wheel_accum_y_));
        wheel_accum_x_ -= static_cast<float>(ix);
        wheel_accum_y_ -= static_cast<float>(iy);

        if (iy != 0)
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(iy);
            (void)send_tagged(in);
        }
        if (ix != 0)
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            in.mi.mouseData = static_cast<DWORD>(ix);
            (void)send_tagged(in);
        }
    }

    auto Win32InputInjector::inject_touch_frame_retry(const POINTER_TOUCH_INFO *frame, UINT32 count,
                                                      DWORD &last_err) noexcept -> bool
    {
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            if (InjectTouchInput(count, frame) != FALSE)
            {
                note_remote_touch_injection();
                last_touch_inject_ms_ = GetTickCount64();
                return true;
            }
            last_err = GetLastError();
            // ERROR_NOT_READY(21)：两帧间隔 <0.1ms 时系统拒绝当前帧但不会取消注入，
            // 重试同一帧即可（官方文档明确要求 retry）；ERROR_TIMEOUT(1460) 同理。
            if ((last_err == ERROR_NOT_READY || last_err == ERROR_TIMEOUT) && attempt < 3)
            {
                Sleep(1);
                continue;
            }
            break;
        }
        last_touch_inject_ms_ = GetTickCount64();
        return false;
    }

    void Win32InputInjector::handle_touch_failure_locked(DWORD err) noexcept
    {
        ++touch_consecutive_fail_;
        touch_dirty_ = true;
        if (err == ERROR_ACCESS_DENIED)
        {
            // 桌面切换瞬间或 UAC 提升提示（即使已改到 Default 桌面，consent.exe 仍会
            // 拒绝 InjectTouchInput 并返回 ERROR_ACCESS_DENIED）。绝不能永久关闭原生触控，
            // 否则 UAC 结束后触控会整体失效；这里临时改用鼠标移动+左键模拟。
            mouse_fallback_until_ms_ = GetTickCount64() + 4000;
            touch_dirty_ = false;
            secure_mouse_down_ = false;
            secure_mouse_slot_ = 0;
            for (auto &c : contacts_)
                c.active = false;
            kernel_active_.fill(false);
            tap_pending_.fill(false);
            touch_consecutive_fail_ = 0;
            return;
        }
        // 87（非法参数）时 Windows 会取消本次注入的全部活动触点，
        // 或本地与内核状态已经失步 —— 复位内核态并按客户端期望状态重建 DOWN。
        if (err == ERROR_INVALID_PARAMETER || touch_consecutive_fail_ >= 8)
        {
            reset_touch_injection_locked();
            touch_consecutive_fail_ = 0;
        }
    }

    void Win32InputInjector::commit_touch_frame_locked() noexcept
    {
        sync_desktop_locked();
        if (secure_desktop_)
        {
            touch_dirty_ = false;
            return;
        }
        if (!touch_ready_ || !touch_dirty_)
            return;

        // 按“客户端期望状态 contacts_”与“内核实际状态 kernel_active_”的差集生成注入帧：
        //   · active && !kernel_active → DOWN（新触点）
        //   · active &&  kernel_active → UPDATE（移动 / 保活）
        //   · !active && kernel_active → UP（抬起 / 取消 / 对账清理残留）
        // 只有 InjectTouchInput 真正成功后才推进本地内核状态；失败时保留脏标记下次重试，
        // 绝不提前清状态，避免内核与本地失步后一直返回错误导致触控永久失效。
        std::array<POINTER_TOUCH_INFO, kMaxTouchSlots> frame{};
        std::array<std::uint8_t, kMaxTouchSlots> slot_of{};
        std::array<std::uint8_t, kMaxTouchSlots> action_of{};  // 1=DOWN 2=UPDATE 3=UP
        UINT32 count = 0;

        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            const TouchContact &c = contacts_[i];
            const bool kernel_on = kernel_active_[i];
            if (!c.active && !kernel_on)
                continue;

            // Windows 文档硬性要求：UP 帧的 ptPixelLocation 必须与上一帧
            // UPDATE/DOWN 完全一致，否则 InjectTouchInput 返回 87 并取消全部活动触点。
            // 因此抬起一定用内核最后成功注入的坐标，而不是客户端抬起点。
            const LONG x = c.active ? c.x : kernel_x_[i];
            const LONG y = c.active ? c.y : kernel_y_[i];
            fill_touch_contact(frame[count], i, x, y);
            slot_of[count] = static_cast<std::uint8_t>(i);

            if (!c.active)
            {
                frame[count].pointerInfo.pointerFlags =
                    POINTER_FLAG_UP | (c.canceled ? POINTER_FLAG_CANCELED : 0u);
                action_of[count] = 3;
            }
            else if (kernel_on)
            {
                frame[count].pointerInfo.pointerFlags =
                    POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
                action_of[count] = 2;
            }
            else
            {
                frame[count].pointerInfo.pointerFlags =
                    POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
                action_of[count] = 1;
            }
            ++count;
        }

        if (count > 0)
        {
            DWORD err = ERROR_SUCCESS;
            if (!inject_touch_frame_retry(frame.data(), count, err))
            {
                handle_touch_failure_locked(err);
                return;
            }
            touch_consecutive_fail_ = 0;
            for (UINT32 k = 0; k < count; ++k)
            {
                const std::size_t slot = slot_of[k];
                if (action_of[k] == 3)
                {
                    kernel_active_[slot] = false;
                    contacts_[slot].canceled = false;
                }
                else
                {
                    kernel_active_[slot] = true;
                    kernel_x_[slot] = frame[k].pointerInfo.ptPixelLocation.x;
                    kernel_y_[slot] = frame[k].pointerInfo.ptPixelLocation.y;
                    if (action_of[k] == 1)
                        tap_pending_[slot] = false;
                }
            }
        }

        // 同一批输入里 DOWN + UP 都已到达（快速点击）：补齐 DOWN → UP 两帧，
        // 否则“按下又抬起”的最终态等于从未按下，整次点击会被吞掉。
        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            if (!tap_pending_[i] || contacts_[i].active || kernel_active_[i])
                continue;
            const LONG tx = contacts_[i].x;
            const LONG ty = contacts_[i].y;
            POINTER_TOUCH_INFO down{};
            fill_touch_contact(down, i, tx, ty);
            down.pointerInfo.pointerFlags =
                POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            DWORD err = ERROR_SUCCESS;
            if (!inject_touch_frame_retry(&down, 1, err))
            {
                handle_touch_failure_locked(err);
                return;
            }
            POINTER_TOUCH_INFO up = down;
            up.pointerInfo.pointerFlags = POINTER_FLAG_UP;
            if (!inject_touch_frame_retry(&up, 1, err))
            {
                // DOWN 已成功、UP 失败：记录内核按下态，下一次提交会按内核坐标补发 UP。
                kernel_active_[i] = true;
                kernel_x_[i] = tx;
                kernel_y_[i] = ty;
                tap_pending_[i] = false;
                handle_touch_failure_locked(err);
                return;
            }
            tap_pending_[i] = false;
            touch_consecutive_fail_ = 0;
        }

        touch_dirty_ = false;
    }

    void Win32InputInjector::reset_touch_injection_locked() noexcept
    {
        // 系统在非法帧（典型为 87）时会取消全部活动触点。先按“内核最后成功坐标”
        // 尽量补发 UP/CANCEL 清掉残留，再仅清空内核态 —— 保留客户端仍按住的期望触点，
        // 下一帧会自动重新 DOWN，避免一次异常把长按中的手指全部丢掉。
        std::array<POINTER_TOUCH_INFO, kMaxTouchSlots> frame{};
        UINT32 count = 0;
        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            if (!kernel_active_[i])
                continue;
            fill_touch_contact(frame[count], i, kernel_x_[i], kernel_y_[i]);
            frame[count].pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            ++count;
        }
        if (count > 0)
            if (InjectTouchInput(count, frame.data()) != FALSE)
                note_remote_touch_injection();

        if (!touch_ready_)
            touch_ready_ = InitializeTouchInjection(static_cast<UINT32>(kMaxTouchSlots),
                                                    TOUCH_FEEDBACK_NONE)
                        != FALSE;
        kernel_active_.fill(false);
        kernel_x_.fill(0);
        kernel_y_.fill(0);
        for (auto &c : contacts_)
        {
            if (!c.active)
                c.canceled = false;
        }
        bool pending = false;
        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            if (contacts_[i].active || tap_pending_[i])
                pending = true;
        }
        touch_dirty_ = pending;
    }

    void Win32InputInjector::touch_keepalive_loop() noexcept
    {
        while (!touch_keepalive_stop_.load(std::memory_order_relaxed))
        {
            Sleep(20);
            if (touch_keepalive_stop_.load(std::memory_order_relaxed))
                break;
            std::lock_guard<std::mutex> lock(mu_);
            sync_desktop_locked();
            if (secure_desktop_ || !touch_ready_ || mouse_fallback_active())
                continue;
            const ULONGLONG now = GetTickCount64();
            if (now - last_touch_inject_ms_ < 80)
                continue;
            bool any_kernel = false;
            for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
            {
                if (kernel_active_[i])
                {
                    any_kernel = true;
                    break;
                }
            }
            if (!touch_dirty_ && !any_kernel)
                continue;
            // Windows 官方要求按住手势（press-and-hold）必须持续发帧，否则会取消注入触点
            // —— 这就是“手指按住不动一会儿后触控失效”的根因。每约 80ms 补发一次同坐标
            // UPDATE 保活，同时顺带重试此前失败的脏帧。
            touch_dirty_ = true;
            commit_touch_frame_locked();
        }
    }

    auto Win32InputInjector::touch_event(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                                         bool commit) -> bool
    {
        if (phase != 3 && (!std::isfinite(nx) || !std::isfinite(ny)))
            return false;
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        {
            const ULONGLONG now = GetTickCount64();
            const bool consent_fg = !secure_desktop_ && foreground_is_consent();
            if (consent_fg)
                mouse_fallback_until_ms_ = now + 1200;
            else if (!secure_desktop_ && mouse_fallback_until_ms_ != 0
                     && mouse_fallback_until_ms_ <= now + 1200
                     && !secure_mouse_down_)
                mouse_fallback_until_ms_ = 0;  // UAC 已结束且无按住手势：立刻恢复原生触控
            // 回退状态在按住中途过期时，先补发左键抬起，避免左键卡在按下状态。
            if (!secure_desktop_ && !mouse_fallback_active() && secure_mouse_down_)
            {
                (void)send_mouse_left_locked(false);
                secure_mouse_down_ = false;
                secure_mouse_slot_ = 0;
            }
        }
        if (secure_desktop_ || !touch_ready_ || mouse_fallback_active())
        {
            // 锁屏（Winlogon）/UAC 安全桌面、UAC 普通桌面提升提示（InjectTouchInput 被拒），
            // 或服务进程下 InitializeTouchInjection 不可用：单指触控映射为绝对鼠标移动 +
            // 左键按下/抬起，保证触控可用。
            if (phase == 3)
            {
                if (secure_mouse_down_ && (slot == 255 || slot == secure_mouse_slot_))
                {
                    (void)send_mouse_left_locked(false);
                    secure_mouse_down_ = false;
                }
                return true;
            }
            if (slot >= kMaxTouchSlots)
                return false;
            if (phase == 0)
            {
                if (secure_mouse_down_)
                {
                    if (slot != secure_mouse_slot_)
                        return true;
                    return send_mouse_move_locked(nx, ny);
                }
                (void)send_mouse_move_locked(nx, ny);
                (void)send_mouse_left_locked(true);
                secure_mouse_down_ = true;
                secure_mouse_slot_ = slot;
                return true;
            }
            if (phase == 1)
            {
                if (!secure_mouse_down_ || slot != secure_mouse_slot_)
                    return true;
                return send_mouse_move_locked(nx, ny);
            }
            if (phase == 2)
            {
                if (secure_mouse_down_ && slot == secure_mouse_slot_)
                {
                    (void)send_mouse_left_locked(false);
                    secure_mouse_down_ = false;
                }
                return true;
            }
            return true;
        }
        if (!touch_ready_)
            return false;

        // ── 自绘顶栏鼠标拖拽流：跟踪发起手势的那一根手指 ────────────────────
        if (header_mouse_active_ && GetTickCount64() - header_mouse_tick_ms_ > 3000)
        {
            // 发起拖拽的手指长时间无事件（丢包/客户端重置）：释放左键并退出拖拽，
            // 避免 header_mouse_active_ 卡住后吞掉后续所有触摸导致“触屏失灵”。
            end_header_mouse_locked();
        }
        if (header_mouse_active_)
        {
            if (phase == 3)
            {
                if (slot == 255 || slot == header_mouse_slot_)
                    end_header_mouse_locked();
                return true;
            }
            if (slot != header_mouse_slot_)
            {
                if (phase != 0)
                    return true;  // 拖拽期间忽略其余手指，避免打断左键按住状态
                // 新手指按下说明原拖拽手指的抬起已丢失：结束拖拽，继续处理本次按下。
                end_header_mouse_locked();
            }
            else
            {
                if (phase == 2)
                {
                    // 抬起时直接松开左键，不再追加末尾坐标移动，避免窗口落点跳变。
                    end_header_mouse_locked();
                    return true;
                }
                header_mouse_tick_ms_ = GetTickCount64();
                return send_mouse_move_locked(nx, ny);
            }
        }

        if (phase == 3)
        {
            if (slot == 255)
            {
                release_all_touches_locked();
                return true;
            }
            if (slot < kMaxTouchSlots)
            {
                tap_pending_[slot] = false;
                if (contacts_[slot].active)
                {
                    contacts_[slot].active = false;
                    contacts_[slot].canceled = true;
                    touch_dirty_ = true;
                    if (commit)
                        commit_touch_frame_locked();
                }
            }
            return true;
        }

        if (slot >= kMaxTouchSlots)
            return false;

        TouchContact &c = contacts_[slot];
        if (phase == 2)
        {
            if (std::isfinite(nx) && std::isfinite(ny))
                to_monitor_pixels(nx, ny, c.x, c.y);
            if (c.active || tap_pending_[slot])
            {
                c.active = false;
                c.canceled = false;
                touch_dirty_ = true;
                if (commit)
                    commit_touch_frame_locked();
            }
            return true;
        }

        LONG px = 0;
        LONG py = 0;
        to_monitor_pixels(nx, ny, px, py);

        if (phase == 0)
        {
            if (is_custom_header_touch_locked(px, py))
            {
                // 先落位再按下左键，由系统原生拖动阈值区分“点击按钮”与“拖动窗口”。
                if (!send_mouse_move_locked(nx, ny))
                    return false;
                if (!send_mouse_left_locked(true))
                    return false;
                header_mouse_active_ = true;
                header_mouse_slot_ = slot;
                header_mouse_tick_ms_ = GetTickCount64();
                return true;
            }
            release_all_buttons_locked();
            if (!c.active)
                tap_pending_[slot] = true;
            c.x = px;
            c.y = py;
            c.active = true;
            c.canceled = false;
            touch_dirty_ = true;
        }
        else if (phase == 1)
        {
            // 若该槽位尚未按下（首次 move 丢包/复位后继续滑动），按需补发 DOWN。
            c.active = true;
            c.canceled = false;
            c.x = px;
            c.y = py;
            touch_dirty_ = true;
        }

        if (commit)
            commit_touch_frame_locked();
        return true;
    }

    void Win32InputInjector::flush_touch_frame()
    {
        std::lock_guard<std::mutex> lock(mu_);
        commit_touch_frame_locked();
    }

    void Win32InputInjector::send_scancode(std::uint16_t sc, bool extended, bool pressed) noexcept
    {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wScan = sc;
        in.ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0u)
                      | (pressed ? 0u : KEYEVENTF_KEYUP);
        (void)send_tagged(in);
        const std::uint16_t key_id =
            static_cast<std::uint16_t>((extended ? 0x0100u : 0u) | (sc & 0xFFu));
        if (pressed)
            held_keys_.insert(key_id);
        else
            held_keys_.erase(key_id);
    }

    auto Win32InputInjector::key_hid(std::uint8_t usage, bool pressed, std::uint8_t modifiers)
        -> bool
    {
        const ScanEntry e = hid_to_scancode(usage);
        if (e.scan == 0)
            return false;

        const bool is_mod_key = (usage >= 0xE0u && usage <= 0xE7u);

        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        if (pressed && !is_mod_key)
        {
            for (const auto &[bit, mod_usage] : kModifierBits)
            {
                if ((modifiers & bit) != 0)
                {
                    const auto me = hid_to_scancode(mod_usage);
                    if (me.scan != 0)
                    {
                        const std::uint16_t mid = static_cast<std::uint16_t>(
                            (me.extended ? 0x0100u : 0u) | (me.scan & 0xFFu));
                        if (!held_keys_.contains(mid))
                            send_scancode(me.scan, me.extended, true);
                    }
                }
            }
        }

        send_scancode(e.scan, e.extended, pressed);

        if (!pressed && !is_mod_key)
        {
            for (const auto &[bit, mod_usage] : kModifierBits)
            {
                if ((modifiers & bit) != 0)
                {
                    const auto me = hid_to_scancode(mod_usage);
                    if (me.scan != 0)
                        send_scancode(me.scan, me.extended, false);
                }
            }
        }
        return true;
    }

    auto Win32InputInjector::input_codepoint(std::uint32_t cp) -> bool
    {
        if (cp == 0 || cp > 0x10FFFFu)
            return false;
        if (cp == '\n' || cp == '\r')
        {
            std::lock_guard<std::mutex> lock(mu_);
            sync_desktop_locked();
            send_scancode(0x1C, false, true);
            send_scancode(0x1C, false, false);
            return true;
        }
        if (cp == '\b')
        {
            std::lock_guard<std::mutex> lock(mu_);
            sync_desktop_locked();
            send_scancode(0x0E, false, true);
            send_scancode(0x0E, false, false);
            return true;
        }
        if (cp == '\t')
        {
            std::lock_guard<std::mutex> lock(mu_);
            sync_desktop_locked();
            send_scancode(0x0F, false, true);
            send_scancode(0x0F, false, false);
            return true;
        }

        std::vector<INPUT> inputs;
        auto push_utf16 = [&](WORD unit) {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = unit;
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            inputs.push_back(down);
            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            inputs.push_back(up);
        };
        if (cp <= 0xFFFFu)
        {
            push_utf16(static_cast<WORD>(cp));
        }
        else
        {
            const std::uint32_t v = cp - 0x10000u;
            push_utf16(static_cast<WORD>(0xD800u + (v >> 10)));
            push_utf16(static_cast<WORD>(0xDC00u + (v & 0x3FFu)));
        }
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        return send_tagged(inputs);
    }

    auto Win32InputInjector::input_text(std::string_view utf8) -> bool
    {
        if (utf8.empty())
            return true;
        const int wlen =
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (wlen <= 0)
            return false;
        std::vector<wchar_t> wbuf(static_cast<std::size_t>(wlen));
        if (MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wbuf.data(),
                                wlen)
            != wlen)
        {
            return false;
        }

        std::vector<INPUT> inputs;
        inputs.reserve(wbuf.size() * 2);
        for (std::size_t i = 0; i < wbuf.size(); ++i)
        {
            const wchar_t ch = wbuf[i];
            if (ch == L'\r')
            {
                if (i + 1 < wbuf.size() && wbuf[i + 1] == L'\n')
                    ++i;
                INPUT down{};
                down.type = INPUT_KEYBOARD;
                down.ki.wScan = 0x1C;
                down.ki.dwFlags = KEYEVENTF_SCANCODE;
                inputs.push_back(down);
                INPUT up = down;
                up.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
                inputs.push_back(up);
                continue;
            }
            if (ch == L'\n')
            {
                INPUT down{};
                down.type = INPUT_KEYBOARD;
                down.ki.wScan = 0x1C;
                down.ki.dwFlags = KEYEVENTF_SCANCODE;
                inputs.push_back(down);
                INPUT up = down;
                up.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
                inputs.push_back(up);
                continue;
            }
            if (ch == L'\t')
            {
                INPUT down{};
                down.type = INPUT_KEYBOARD;
                down.ki.wScan = 0x0F;
                down.ki.dwFlags = KEYEVENTF_SCANCODE;
                inputs.push_back(down);
                INPUT up = down;
                up.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
                inputs.push_back(up);
                continue;
            }
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = static_cast<WORD>(ch);
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            inputs.push_back(down);

            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            inputs.push_back(up);
        }

        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        return send_tagged(inputs);
    }

    void Win32InputInjector::release_all_touches_locked() noexcept
    {
        bool any = touch_dirty_;
        for (auto &c : contacts_)
        {
            if (c.active)
            {
                c.active = false;
                c.canceled = true;
                any = true;
            }
        }
        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            tap_pending_[i] = false;
            if (kernel_active_[i])
                any = true;
        }
        if (any)
        {
            touch_dirty_ = true;
            commit_touch_frame_locked();
        }
    }

    void Win32InputInjector::reconcile_input_state(std::uint16_t client_touch_mask,
                                                   std::uint8_t client_mouse_mask) noexcept
    {
        std::lock_guard<std::mutex> lock(mu_);
        sync_desktop_locked();
        if (header_mouse_active_
            && (client_touch_mask & static_cast<std::uint16_t>(1U << header_mouse_slot_)) == 0U)
        {
            end_header_mouse_locked();
        }
        bool any_touch = touch_dirty_;
        for (std::size_t i = 0; i < kMaxTouchSlots; ++i)
        {
            const std::uint16_t bit = static_cast<std::uint16_t>(1U << i);
            if (contacts_[i].active && (client_touch_mask & bit) == 0U)
            {
                contacts_[i].active = false;
                contacts_[i].canceled = false;
                any_touch = true;
            }
            // 内核仍持有但客户端已释放（之前 UP 注入失败）：触发一次重试。
            if (kernel_active_[i] && !contacts_[i].active)
                any_touch = true;
        }
        if (any_touch)
        {
            touch_dirty_ = true;
            commit_touch_frame_locked();
        }
        // 仅对账左/右/中三键（bit0..2）；若正在执行顶栏伪鼠标拖拽则跳过左键清理。
        for (std::uint8_t idx = 0; idx < 3; ++idx)
        {
            if (idx == 0 && (header_mouse_active_ || secure_mouse_down_))
                continue;
            const std::uint8_t bit = static_cast<std::uint8_t>(1U << idx);
            if ((held_buttons_mask_ & bit) != 0U && (client_mouse_mask & bit) == 0U)
            {
                INPUT in{};
                in.type = INPUT_MOUSE;
                if (idx == 0)
                    in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
                else if (idx == 1)
                    in.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
                else
                    in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
                (void)send_tagged(in);
                held_buttons_mask_ = static_cast<std::uint8_t>(held_buttons_mask_ & ~bit);
            }
        }
        if (secure_mouse_down_
            && (client_touch_mask & static_cast<std::uint16_t>(1U << secure_mouse_slot_)) == 0U)
        {
            (void)send_mouse_left_locked(false);
            secure_mouse_down_ = false;
        }
    }

    void Win32InputInjector::release_all_buttons_locked() noexcept
    {
        std::uint8_t mask = held_buttons_mask_;
        if (mask == 0)
            return;
        for (std::uint8_t idx = 0; idx < 5; ++idx)
        {
            if ((mask & (1U << idx)) == 0)
                continue;
            INPUT in{};
            in.type = INPUT_MOUSE;
            switch (idx)
            {
            case 0: in.mi.dwFlags = MOUSEEVENTF_LEFTUP; break;
            case 1: in.mi.dwFlags = MOUSEEVENTF_RIGHTUP; break;
            case 2: in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP; break;
            case 3:
                in.mi.dwFlags = MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON1;
                break;
            case 4:
                in.mi.dwFlags = MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON2;
                break;
            default: continue;
            }
            (void)send_tagged(in);
        }
        held_buttons_mask_ = 0;
    }

    bool Win32InputInjector::send_mouse_move_locked(float nx, float ny) noexcept
    {
        LONG ax = 0;
        LONG ay = 0;
        to_virtual_desktop_abs(nx, ny, ax, ay);

        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = ax;
        in.mi.dy = ay;
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        const bool raw = secure_desktop_ || mouse_fallback_active();
        const bool ok = raw ? (::SendInput(1, &in, sizeof(INPUT)) == 1) : send_tagged(in);
        return ok;
    }

    bool Win32InputInjector::send_mouse_left_locked(bool pressed) noexcept
    {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        if (pressed)
            held_buttons_mask_ |= 1U;
        else
            held_buttons_mask_ = static_cast<std::uint8_t>(held_buttons_mask_ & ~1U);
        const bool raw = secure_desktop_ || mouse_fallback_active();
        const bool ok = raw ? (::SendInput(1, &in, sizeof(INPUT)) == 1) : send_tagged(in);
        return ok;
    }

    void Win32InputInjector::end_header_mouse_locked() noexcept
    {
        if (!header_mouse_active_)
            return;
        (void)send_mouse_left_locked(false);
        header_mouse_active_ = false;
        header_mouse_tick_ms_ = 0;
    }

    bool Win32InputInjector::is_custom_header_touch_locked(LONG px, LONG py) const noexcept
    {
        // 只接管真正的“单指按下”：已有其他触点在屏幕上（多指手势/捏合/滚动）不介入。
        for (const auto &c : contacts_)
            if (c.active)
                return false;

        const POINT pt{px, py};
        const HWND hit = WindowFromPoint(pt);
        if (!hit)
            return false;
        const HWND hwnd = GetAncestor(hit, GA_ROOT);
        if (!hwnd || !IsWindowVisible(hwnd))
            return false;

        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const LONG_PTR exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        // 标准 WS_CAPTION 窗口交给 DWM 原生触控拖动；只处理无标题栏的 WS_POPUP 自绘窗。
        if ((style & WS_POPUP) == 0 || (style & WS_CAPTION) != 0)
            return false;
        if ((exstyle & WS_EX_TRANSPARENT) != 0)
            return false;

        RECT rc{};
        if (!GetWindowRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
            return false;

        // 排除最大化/全屏窗口：避免把浏览器最大化标签栏或全屏应用顶部区域误判成拖拽。
        if (const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST); mon != nullptr)
        {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi))
            {
                const int work_w = mi.rcWork.right - mi.rcWork.left;
                if ((rc.right - rc.left) >= work_w - 8)
                    return false;
            }
        }

        // 顶栏窄带（避开顶部阴影边缘、左右圆角与下方内容区，兼容常见自绘标题栏高度）。
        const LONG dy = py - rc.top;
        if (dy < 28 || dy > 96 || px < rc.left + 12 || px > rc.right - 12)
            return false;

        // 只针对命中类别未定义为系统标题栏（HTCLIENT）的区域；带超时的非阻塞查询防卡死。
        DWORD_PTR hit_result = 0;
        const LRESULT sent =
            SendMessageTimeoutW(hwnd, WM_NCHITTEST, 0, static_cast<LPARAM>(MAKELPARAM(px, py)),
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 60, &hit_result);
        return sent != 0 && static_cast<LRESULT>(hit_result) == HTCLIENT;
    }

    void Win32InputInjector::release_all()
    {
        std::lock_guard<std::mutex> lock(mu_);
        header_mouse_active_ = false;
        release_all_touches_locked();
        release_all_buttons_locked();
        for (const auto key_id : held_keys_)
        {
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wScan = static_cast<WORD>(key_id & 0xFFu);
            in.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP
                          | ((key_id & 0x0100u) != 0 ? KEYEVENTF_EXTENDEDKEY : 0u);
            (void)send_tagged(in);
        }
        held_keys_.clear();
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
