#include "platform/win32/win32_backlight.hh"

#include <objbase.h>
#include <oleauto.h>
#include <sddl.h>
#include <wbemidl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <string>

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
        constexpr UINT kOverlayTimerMs = 35;
        constexpr UINT kHookMsgStop = WM_USER + 1;
        constexpr UINT kHookMsgLocalExit = WM_USER + 2;
        constexpr wchar_t kOverlayClassName[] = L"TethrLinkPrivacyOverlay";
        constexpr wchar_t kControllerClassName[] = L"TethrLinkPrivacyController";
        constexpr DWORD kDwmwaExcludedFromPeek = 12;

        std::atomic<Win32Backlight *> g_owner{nullptr};
        std::atomic<bool> g_hook_ctrl_down{false};
        std::atomic<ULONGLONG> g_last_touch_inject_tick{0};
        std::mutex g_screen_off_mu;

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

        // 当前交互桌面用户（不是 SYSTEM 自己）的 SID，用于写对应用户的触控反馈设置。
        auto active_console_user_sid() -> std::wstring
        {
            const DWORD session = WTSGetActiveConsoleSessionId();
            if (session == 0xFFFFFFFFu)
                return {};
            HANDLE token = nullptr;
            if (WTSQueryUserToken(session, &token) == FALSE || token == nullptr)
                return {};
            DWORD needed = 0;
            (void)GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
            if (needed == 0)
            {
                CloseHandle(token);
                return {};
            }
            std::vector<BYTE> buf(needed);
            std::wstring sid_text;
            if (GetTokenInformation(token, TokenUser, buf.data(), needed, &needed) != FALSE)
            {
                const auto *tu = reinterpret_cast<const TOKEN_USER *>(buf.data());
                LPWSTR sid_str = nullptr;
                if (ConvertSidToStringSidW(tu->User.Sid, &sid_str) != FALSE && sid_str != nullptr)
                {
                    sid_text.assign(sid_str);
                    LocalFree(sid_str);
                }
            }
            CloseHandle(token);
            return sid_text;
        }

        // 华硕 ATKACPI（G-Helper 同款协议）：DEVS/DSTS 读写键盘背光亮度。
        constexpr wchar_t kAtkAcpiPath[] = L"\\\\.\\ATKACPI";
        constexpr DWORD kAtkAcpiControlCode = 0x0022240C;
        constexpr std::uint32_t kAtkMethodDsts = 0x53545344;
        constexpr std::uint32_t kAtkMethodDevs = 0x53564544;
        constexpr std::uint32_t kAtkTufKbBrightness = 0x00050021;

        auto atk_call(HANDLE handle, std::uint32_t method, std::uint32_t a0,
                      std::uint32_t a1, std::uint32_t &out_value) noexcept -> bool
        {
            if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
                return false;
            std::array<BYTE, 16> input{};
            std::array<BYTE, 16> output{};
            std::memcpy(input.data(), &method, sizeof(method));
            const std::uint32_t args_size = 8;
            std::memcpy(input.data() + 4, &args_size, sizeof(args_size));
            std::memcpy(input.data() + 8, &a0, sizeof(a0));
            std::memcpy(input.data() + 12, &a1, sizeof(a1));
            DWORD returned = 0;
            const BOOL ok = DeviceIoControl(handle, kAtkAcpiControlCode, input.data(),
                                            static_cast<DWORD>(input.size()), output.data(),
                                            static_cast<DWORD>(output.size()), &returned, nullptr);
            if (ok == FALSE)
                return false;
            std::memcpy(&out_value, output.data(), sizeof(out_value));
            return true;
        }

        auto read_asus_kbd_backlight(std::uint32_t &level) noexcept -> bool
        {
            HANDLE handle = CreateFileW(kAtkAcpiPath, GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return false;
            std::uint32_t raw = 0;
            const bool ok = atk_call(handle, kAtkMethodDsts, kAtkTufKbBrightness, 0, raw);
            CloseHandle(handle);
            if (!ok)
                return false;
            const std::uint32_t high = raw >> 16;
            // 不支持/无键盘背光的机型 DSTS 返回 0 或 0xFFFFFFFF。
            if (high == 0 || high == 0xFFFFu)
                return false;
            level = raw & 0xFFu;
            return true;
        }

        auto write_asus_kbd_backlight(std::uint32_t level) noexcept -> bool
        {
            HANDLE handle = CreateFileW(kAtkAcpiPath, GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return false;
            const std::uint32_t param = 0x80u | (level & 0x7Fu);
            std::uint32_t result = 0;
            const bool ok = atk_call(handle, kAtkMethodDevs, kAtkTufKbBrightness, param, result);
            CloseHandle(handle);
            return ok && result == 1;
        }

        auto screen_off_state_path() -> std::wstring
        {
            wchar_t base[MAX_PATH]{};
            const DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
                return L"C:\\ProgramData\\TethrLink\\screen_off.saved";
            return std::wstring(base) + L"\\TethrLink\\screen_off.saved";
        }

        auto privacy_state_path() -> std::wstring
        {
            wchar_t base[MAX_PATH]{};
            const DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
                return L"C:\\ProgramData\\TethrLink\\privacy.saved";
            return std::wstring(base) + L"\\TethrLink\\privacy.saved";
        }

        auto wide_to_ascii(const std::wstring &w) -> std::string
        {
            std::string out;
            out.reserve(w.size());
            for (const wchar_t ch : w)
                out.push_back(static_cast<char>(ch & 0x7F));
            return out;
        }

        auto ascii_to_wide(const std::string &s) -> std::wstring
        {
            std::wstring out;
            out.reserve(s.size());
            for (const char ch : s)
                out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
            return out;
        }

        struct ComInit
        {
            bool initialized = false;
            ComInit() noexcept
            {
                const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                initialized = SUCCEEDED(hr);
            }
            ~ComInit()
            {
                if (initialized)
                    CoUninitialize();
            }
        };

        auto wmi_connect(IWbemLocator *&locator, IWbemServices *&services) noexcept -> bool
        {
            locator = nullptr;
            services = nullptr;
            const HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                                IID_IWbemLocator,
                                                reinterpret_cast<void **>(&locator));
            if (FAILED(hr) || locator == nullptr)
                return false;
            BSTR ns = SysAllocString(L"ROOT\\WMI");
            const HRESULT cr = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr,
                                                      nullptr, &services);
            SysFreeString(ns);
            if (FAILED(cr) || services == nullptr)
            {
                locator->Release();
                locator = nullptr;
                return false;
            }
            const HRESULT pr = CoSetProxyBlanket(
                services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
            if (FAILED(pr))
            {
                services->Release();
                locator->Release();
                services = nullptr;
                locator = nullptr;
                return false;
            }
            return true;
        }

        void wmi_disconnect(IWbemLocator *locator, IWbemServices *services) noexcept
        {
            if (services != nullptr)
                services->Release();
            if (locator != nullptr)
                locator->Release();
        }

        auto variant_to_u32(VARIANT &v) -> std::uint32_t
        {
            std::uint32_t value = 0;
            if (v.vt == VT_UI1)
                value = v.bVal;
            else if (v.vt == VT_UI2)
                value = v.uiVal;
            else if (v.vt == VT_UI4)
                value = v.ulVal;
            else if (v.vt == VT_I4)
                value = static_cast<std::uint32_t>(v.lVal);
            VariantClear(&v);
            return value;
        }

        auto variant_to_wstring(VARIANT &v) -> std::wstring
        {
            std::wstring out;
            if (v.vt == VT_BSTR && v.bstrVal != nullptr)
                out.assign(v.bstrVal, SysStringLen(v.bstrVal));
            VariantClear(&v);
            return out;
        }

        // 读取所有支持 WMI 亮度控制的内屏（通常仅笔记本内屏，外接屏查不到）。
        auto wmi_read_brightness(std::vector<std::pair<std::wstring, std::uint32_t>> &out) noexcept
            -> bool
        {
            ComInit com;
            IWbemLocator *locator = nullptr;
            IWbemServices *services = nullptr;
            if (!wmi_connect(locator, services))
                return false;
            BSTR lang = SysAllocString(L"WQL");
            BSTR query = SysAllocString(
                L"SELECT InstanceName, CurrentBrightness FROM WmiMonitorBrightness");
            IEnumWbemClassObject *enumerator = nullptr;
            const HRESULT hr = services->ExecQuery(
                lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                &enumerator);
            SysFreeString(lang);
            SysFreeString(query);
            if (FAILED(hr) || enumerator == nullptr)
            {
                wmi_disconnect(locator, services);
                return false;
            }
            IWbemClassObject *obj = nullptr;
            ULONG returned = 0;
            while (true)
            {
                obj = nullptr;
                returned = 0;
                const HRESULT nr = enumerator->Next(200, 1, &obj, &returned);
                if (FAILED(nr) || returned == 0 || obj == nullptr)
                    break;
                VARIANT name_var{};
                VARIANT value_var{};
                VariantInit(&name_var);
                VariantInit(&value_var);
                if (SUCCEEDED(obj->Get(L"InstanceName", 0, &name_var, nullptr, nullptr))
                    && SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &value_var, nullptr, nullptr)))
                {
                    std::wstring name = variant_to_wstring(name_var);
                    const std::uint32_t value = variant_to_u32(value_var);
                    if (!name.empty())
                        out.emplace_back(std::move(name), value);
                }
                VariantClear(&name_var);
                VariantClear(&value_var);
                obj->Release();
            }
            enumerator->Release();
            wmi_disconnect(locator, services);
            return !out.empty();
        }

        auto wmi_set_brightness(const std::wstring &instance, std::uint32_t value) noexcept -> bool
        {
            ComInit com;
            IWbemLocator *locator = nullptr;
            IWbemServices *services = nullptr;
            if (!wmi_connect(locator, services))
                return false;
            IWbemClassObject *cls = nullptr;
            BSTR cls_name = SysAllocString(L"WmiMonitorBrightnessMethods");
            const HRESULT gr = services->GetObject(cls_name, 0, nullptr, &cls, nullptr);
            SysFreeString(cls_name);
            if (FAILED(gr) || cls == nullptr)
            {
                wmi_disconnect(locator, services);
                return false;
            }
            IWbemClassObject *in_params = nullptr;
            BSTR method_name = SysAllocString(L"WmiSetBrightness");
            const HRESULT mr = cls->GetMethod(method_name, 0, &in_params, nullptr);
            if (FAILED(mr) || in_params == nullptr)
            {
                SysFreeString(method_name);
                cls->Release();
                wmi_disconnect(locator, services);
                return false;
            }
            VARIANT timeout{};
            VARIANT brightness{};
            VariantInit(&timeout);
            VariantInit(&brightness);
            timeout.vt = VT_I4;
            timeout.lVal = 1;
            brightness.vt = VT_I4;
            brightness.lVal = static_cast<LONG>(value);
            in_params->Put(L"Timeout", 0, &timeout, 0);
            in_params->Put(L"Brightness", 0, &brightness, 0);

            bool ok = false;
            BSTR lang = SysAllocString(L"WQL");
            BSTR query = SysAllocString(L"SELECT InstanceName, __PATH FROM WmiMonitorBrightnessMethods");
            IEnumWbemClassObject *enumerator = nullptr;
            if (SUCCEEDED(services->ExecQuery(
                    lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                    &enumerator))
                && enumerator != nullptr)
            {
                IWbemClassObject *obj = nullptr;
                ULONG returned = 0;
                while (true)
                {
                    obj = nullptr;
                    returned = 0;
                    const HRESULT nr = enumerator->Next(200, 1, &obj, &returned);
                    if (FAILED(nr) || returned == 0 || obj == nullptr)
                        break;
                    VARIANT name_var{};
                    VARIANT path_var{};
                    VariantInit(&name_var);
                    VariantInit(&path_var);
                    if (SUCCEEDED(obj->Get(L"InstanceName", 0, &name_var, nullptr, nullptr))
                        && SUCCEEDED(obj->Get(L"__PATH", 0, &path_var, nullptr, nullptr)))
                    {
                        std::wstring name = variant_to_wstring(name_var);
                        std::wstring path = variant_to_wstring(path_var);
                        if (name == instance && !path.empty())
                        {
                            BSTR bpath = SysAllocString(path.c_str());
                            const HRESULT mr = services->ExecMethod(
                                bpath, method_name, 0, nullptr, in_params, nullptr, nullptr);
                            SysFreeString(bpath);
                            ok = SUCCEEDED(mr);
                        }
                    }
                    VariantClear(&name_var);
                    VariantClear(&path_var);
                    obj->Release();
                    if (ok)
                        break;
                }
                enumerator->Release();
            }
            SysFreeString(lang);
            SysFreeString(query);
            SysFreeString(method_name);
            in_params->Release();
            cls->Release();
            wmi_disconnect(locator, services);
            return ok;
        }
    }  // namespace

    namespace
    {
        auto load_saved_screen_off()
            -> std::vector<std::pair<std::wstring, std::uint32_t>>
        {
            std::vector<std::pair<std::wstring, std::uint32_t>> saved;
            std::ifstream f(wide_to_ascii(screen_off_state_path()), std::ios::binary);
            if (!f)
                return saved;
            std::string line;
            std::string pending_name;
            while (std::getline(f, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.starts_with("name="))
                {
                    pending_name = line.substr(5);
                }
                else if (line.starts_with("value=") && !pending_name.empty())
                {
                    try
                    {
                        const auto value =
                            static_cast<std::uint32_t>(std::stoul(line.substr(6)));
                        saved.emplace_back(ascii_to_wide(pending_name), value);
                    }
                    catch (...)
                    {
                    }
                    pending_name.clear();
                }
            }
            return saved;
        }

        void clear_saved_screen_off_file(const std::wstring &path) noexcept
        {
            // 目录 ACL 给普通用户 Write 但没有 Delete，DeleteFileW 可能失败；
            // 先截断成 count=0，保证下次读取不会再拿到旧的原亮度。
            std::ofstream f(wide_to_ascii(path), std::ios::binary | std::ios::trunc);
            if (f)
                f << "version=1\ncount=0\n";
            (void)DeleteFileW(path.c_str());
        }
    }  // namespace

    auto Win32Backlight::dim_screen_only() -> bool
    {
        std::lock_guard<std::mutex> lock(g_screen_off_mu);
        std::vector<std::pair<std::wstring, std::uint32_t>> current;
        if (!wmi_read_brightness(current) || current.empty())
            return false;

        bool all_zero = true;
        for (const auto &[name, value] : current)
        {
            (void)name;
            if (value != 0)
            {
                all_zero = false;
                break;
            }
        }
        const std::wstring path = screen_off_state_path();
        // 已经把背光压到 0 且保存过原亮度：重复点击不做任何事，避免把 0 当成原亮度覆盖。
        if (all_zero && !load_saved_screen_off().empty())
            return true;

        // 用户可能用亮度键手动恢复过；此时旧保存值已过时，按当前亮度重新保存。
        clear_saved_screen_off_file(path);
        const std::wstring dir = path.substr(0, path.find_last_of(L'\\'));
        (void)CreateDirectoryW(dir.c_str(), nullptr);
        {
            std::ofstream f(wide_to_ascii(path), std::ios::binary | std::ios::trunc);
            if (!f)
                return false;
            f << "version=1\ncount=" << current.size() << "\n";
            for (const auto &[name, value] : current)
                f << "name=" << wide_to_ascii(name) << "\nvalue=" << value << "\n";
        }

        bool any = false;
        for (const auto &[name, value] : current)
        {
            (void)value;
            if (wmi_set_brightness(name, 0))
                any = true;
        }
        if (!any)
        {
            clear_saved_screen_off_file(path);
            return false;
        }
        return true;
    }

    auto Win32Backlight::restore_dimmed_screen() -> bool
    {
        std::lock_guard<std::mutex> lock(g_screen_off_mu);
        const std::wstring path = screen_off_state_path();
        const auto saved = load_saved_screen_off();
        if (saved.empty())
        {
            // 清掉可能残留的 count=0 文件；删除失败也无害。
            std::ifstream probe(wide_to_ascii(path), std::ios::binary);
            if (probe.good())
            {
                probe.close();
                (void)DeleteFileW(path.c_str());
            }
            return true;
        }
        bool any = false;
        for (const auto &[name, value] : saved)
        {
            if (wmi_set_brightness(name, value))
                any = true;
        }
        if (any)
            clear_saved_screen_off_file(path);
        return any;
    }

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
        case WM_SETCURSOR:
            SetCursor(nullptr);
            return TRUE;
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
        // 上次 worker 被强杀（服务停止/升级/崩溃）时可能留下黑屏、键盘灯灭或触控反馈
        // 设置被改，启动时先按落盘备份恢复一次，再预创建隐私叠层。
        recover_persisted_state_locked();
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
        disable_keyboard_backlight_locked();

        if (overlay_supported() && show_overlay_locked())
        {
            if (!start_hooks_locked())
            {
                hide_overlay_locked();
                restore_touch_feedback_locked();
                restore_keyboard_backlight_locked();
                return false;
            }
            using_overlay_ = true;
            active_ = true;
            dim_display_brightness_locked();
            return true;
        }

        // 回退：gamma ramp 拉黑（仍然配合输入钩子）。
        if (start_hooks_locked())
        {
            if (enable_gamma_locked())
            {
                active_ = true;
                dim_display_brightness_locked();
                return true;
            }
            stop_hooks_locked();
        }
        restore_touch_feedback_locked();
        restore_keyboard_backlight_locked();
        return false;
    }

    void Win32Backlight::disable_locked() noexcept
    {
        restore_gamma_locked();
        // 背光要在黑色遮罩仍盖着时恢复，避免屏幕先亮起露出桌面。
        restore_display_brightness_locked();
        restore_touch_feedback_locked();
        restore_keyboard_backlight_locked();
        hide_overlay_locked();
        using_overlay_ = false;
        stop_hooks_locked();
        active_ = false;
        if (!touch_feedback_saved_ && !kbd_backlight_saved_ && !display_brightness_saved_)
            clear_persisted_state_locked();
    }

    void Win32Backlight::disable_touch_feedback_locked() noexcept
    {
        // 服务以 LocalSystem 运行，HKCU 是 SYSTEM 自己的 hive；必须写当前交互桌面用户
        // 的 HKEY_USERS\<SID>\Control Panel\Cursors，否则对物理屏的触控反馈毫无效果。
        if (touch_feedback_subkey_.empty())
        {
            const std::wstring sid = active_console_user_sid();
            if (!sid.empty())
            {
                touch_feedback_subkey_ = sid + L"\\Control Panel\\Cursors";
                touch_feedback_uses_hk_users_ = true;
            }
            else
            {
                touch_feedback_subkey_ = L"Control Panel\\Cursors";
                touch_feedback_uses_hk_users_ = false;
            }
        }
        HKEY root = touch_feedback_uses_hk_users_ ? HKEY_USERS : HKEY_CURRENT_USER;
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, touch_feedback_subkey_.c_str(), 0,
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
            save_persisted_state_locked();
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
        HKEY root = touch_feedback_uses_hk_users_ ? HKEY_USERS : HKEY_CURRENT_USER;
        const std::wstring subkey =
            touch_feedback_subkey_.empty() ? L"Control Panel\\Cursors" : touch_feedback_subkey_;
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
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

    void Win32Backlight::disable_keyboard_backlight_locked() noexcept
    {
        if (kbd_backlight_saved_)
            return;
        std::uint32_t level = 0;
        if (!read_asus_kbd_backlight(level))
            return;
        saved_kbd_brightness_ = level;
        kbd_backlight_saved_ = true;
        save_persisted_state_locked();
        if (!write_asus_kbd_backlight(0))
        {
            kbd_backlight_saved_ = false;
            save_persisted_state_locked();
        }
    }

    void Win32Backlight::restore_keyboard_backlight_locked() noexcept
    {
        if (!kbd_backlight_saved_)
            return;
        if (write_asus_kbd_backlight(saved_kbd_brightness_))
            kbd_backlight_saved_ = false;
    }

    void Win32Backlight::dim_display_brightness_locked() noexcept
    {
        if (display_brightness_saved_)
            return;
        std::vector<std::pair<std::wstring, std::uint32_t>> values;
        if (!wmi_read_brightness(values))
            return;
        for (const auto &[name, value] : values)
            saved_display_brightness_.push_back(SavedDisplayBrightness{name, value});
        display_brightness_saved_ = true;
        save_persisted_state_locked();
        bool any_set = false;
        for (const auto &entry : saved_display_brightness_)
        {
            if (wmi_set_brightness(entry.instance, 0))
                any_set = true;
        }
        if (!any_set)
        {
            display_brightness_saved_ = false;
            saved_display_brightness_.clear();
        }
    }

    void Win32Backlight::restore_display_brightness_locked() noexcept
    {
        if (!display_brightness_saved_)
            return;
        bool all_ok = true;
        for (const auto &entry : saved_display_brightness_)
        {
            if (!wmi_set_brightness(entry.instance, entry.value))
                all_ok = false;
        }
        if (all_ok)
        {
            display_brightness_saved_ = false;
            saved_display_brightness_.clear();
        }
    }

    void Win32Backlight::save_persisted_state_locked() const noexcept
    {
        if (!touch_feedback_saved_ && !kbd_backlight_saved_ && !display_brightness_saved_)
            return;
        const std::wstring path = privacy_state_path();
        const std::wstring dir = path.substr(0, path.find_last_of(L'\\'));
        (void)CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring tmp = path + L".tmp";
        std::ofstream f(wide_to_ascii(tmp), std::ios::binary | std::ios::trunc);
        if (!f)
            return;
        f << "version=1\n";
        f << "kbd_saved=" << (kbd_backlight_saved_ ? 1 : 0) << "\n";
        f << "kbd_level=" << saved_kbd_brightness_ << "\n";
        f << "touch_saved=" << (touch_feedback_saved_ ? 1 : 0) << "\n";
        f << "hk_users=" << (touch_feedback_uses_hk_users_ ? 1 : 0) << "\n";
        f << "subkey=" << wide_to_ascii(touch_feedback_subkey_) << "\n";
        f << "contact_present=" << (contact_vis_present_ ? 1 : 0) << "\n";
        f << "contact_value=" << saved_contact_vis_ << "\n";
        f << "gesture_present=" << (gesture_vis_present_ ? 1 : 0) << "\n";
        f << "gesture_value=" << saved_gesture_vis_ << "\n";
        f << "screen_saved=" << (display_brightness_saved_ ? 1 : 0) << "\n";
        f << "screen_count=" << saved_display_brightness_.size() << "\n";
        for (std::size_t i = 0; i < saved_display_brightness_.size(); ++i)
        {
            f << "screen_name_" << i << "="
              << wide_to_ascii(saved_display_brightness_[i].instance) << "\n";
            f << "screen_value_" << i << "=" << saved_display_brightness_[i].value << "\n";
        }
        f.close();
        if (!f)
            return;
        (void)MoveFileExW(tmp.c_str(), path.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }

    void Win32Backlight::clear_persisted_state_locked() const noexcept
    {
        const std::wstring path = privacy_state_path();
        (void)DeleteFileW(path.c_str());
        (void)DeleteFileW((path + L".tmp").c_str());
    }

    void Win32Backlight::recover_persisted_state_locked() noexcept
    {
        const std::wstring path = privacy_state_path();
        std::ifstream f(wide_to_ascii(path), std::ios::binary);
        if (!f)
            return;
        bool kbd_saved = false;
        bool touch_saved = false;
        bool hk_users = false;
        bool contact_present = false;
        bool gesture_present = false;
        bool screen_saved = false;
        std::uint32_t kbd_level = 0;
        std::uint32_t contact_value = 0;
        std::uint32_t gesture_value = 0;
        std::vector<std::pair<std::wstring, std::uint32_t>> screen_entries;
        std::string subkey;
        std::string line;
        while (std::getline(f, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);
            auto as_u32 = [&]() -> std::uint32_t {
                try
                {
                    return static_cast<std::uint32_t>(std::stoul(val));
                }
                catch (...)
                {
                    return 0;
                }
            };
            if (key == "kbd_saved")
                kbd_saved = as_u32() != 0;
            else if (key == "kbd_level")
                kbd_level = as_u32();
            else if (key == "touch_saved")
                touch_saved = as_u32() != 0;
            else if (key == "hk_users")
                hk_users = as_u32() != 0;
            else if (key == "subkey")
                subkey = val;
            else if (key == "contact_present")
                contact_present = as_u32() != 0;
            else if (key == "contact_value")
                contact_value = as_u32();
            else if (key == "gesture_present")
                gesture_present = as_u32() != 0;
            else if (key == "gesture_value")
                gesture_value = as_u32();
            else if (key == "screen_saved")
                screen_saved = as_u32() != 0;
            else if (key.rfind("screen_name_", 0) == 0)
            {
                try
                {
                    const auto idx = static_cast<std::size_t>(std::stoul(key.substr(12)));
                    if (screen_entries.size() <= idx)
                        screen_entries.resize(idx + 1);
                    screen_entries[idx].first = ascii_to_wide(val);
                }
                catch (...)
                {
                }
            }
            else if (key.rfind("screen_value_", 0) == 0)
            {
                try
                {
                    const auto idx = static_cast<std::size_t>(std::stoul(key.substr(13)));
                    if (screen_entries.size() <= idx)
                        screen_entries.resize(idx + 1);
                    screen_entries[idx].second = as_u32();
                }
                catch (...)
                {
                }
            }
        }
        f.close();

        if (touch_saved && !subkey.empty())
        {
            touch_feedback_uses_hk_users_ = hk_users;
            touch_feedback_subkey_ = ascii_to_wide(subkey);
            contact_vis_present_ = contact_present;
            gesture_vis_present_ = gesture_present;
            saved_contact_vis_ = contact_value;
            saved_gesture_vis_ = gesture_value;
            touch_feedback_saved_ = true;
            restore_touch_feedback_locked();
        }
        if (kbd_saved)
        {
            saved_kbd_brightness_ = kbd_level;
            kbd_backlight_saved_ = true;
            restore_keyboard_backlight_locked();
        }
        if (screen_saved)
        {
            saved_display_brightness_.clear();
            for (auto &entry : screen_entries)
            {
                if (!entry.first.empty())
                    saved_display_brightness_.push_back(
                        SavedDisplayBrightness{std::move(entry.first), entry.second});
            }
            if (!saved_display_brightness_.empty())
            {
                display_brightness_saved_ = true;
                restore_display_brightness_locked();
            }
        }
        if (!touch_feedback_saved_ && !kbd_backlight_saved_ && !display_brightness_saved_)
            clear_persisted_state_locked();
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
