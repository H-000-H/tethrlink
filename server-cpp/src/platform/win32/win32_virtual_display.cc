#ifdef _WIN32

#include "platform/win32/win32_virtual_display.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// clang-format on

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace tethrlink::win32
{
    namespace
    {
        constexpr const wchar_t *kMttPipeName = L"\\\\.\\pipe\\MTTVirtualDisplayPipe";

        [[nodiscard]] auto wide_to_utf8(const std::wstring &ws) -> std::string
        {
            if (ws.empty())
                return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                              nullptr, 0, nullptr, nullptr);
            if (n <= 0)
                return {};
            std::string out(static_cast<std::size_t>(n), '\0');
            (void)WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      out.data(), n, nullptr, nullptr);
            return out;
        }

        [[nodiscard]] auto to_lower_wide(std::wstring s) -> std::wstring
        {
            for (wchar_t &ch : s)
                ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        }

        /** 识别开源 Virtual-Display-Driver（MttVDD / VirtualDrivers），明确排除 ToDesk 等第三方驱动。 */
        [[nodiscard]] auto is_mtt_vdd_name(const std::wstring &name,
                                           const std::wstring &dev_path) -> bool
        {
            const std::wstring low_n = to_lower_wide(name);
            const std::wstring low_p = to_lower_wide(dev_path);
            if (low_n.find(L"todesk") != std::wstring::npos
                || low_p.find(L"todesk") != std::wstring::npos)
            {
                return false;
            }
            return low_n.find(L"vdd by mtt") != std::wstring::npos
                || low_n.find(L"mttvdd") != std::wstring::npos
                || low_n.find(L"virtual display driver") != std::wstring::npos
                || low_n.find(L"iddsampledriver") != std::wstring::npos
                || low_p.find(L"mttvdd") != std::wstring::npos
                || low_p.find(L"virtualdisplaydriver") != std::wstring::npos
                || low_p.find(L"luid_vdd") != std::wstring::npos;
        }

        struct CcdSnapshot
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> modes;
            bool valid = false;
        };

        [[nodiscard]] auto query_ccd(UINT32 flags) -> CcdSnapshot
        {
            CcdSnapshot snap;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                UINT32 path_cnt = 0;
                UINT32 mode_cnt = 0;
                if (GetDisplayConfigBufferSizes(flags, &path_cnt, &mode_cnt) != ERROR_SUCCESS)
                    return {};
                snap.paths.resize(path_cnt);
                snap.modes.resize(mode_cnt);
                const LONG rc = QueryDisplayConfig(flags, &path_cnt, snap.paths.data(), &mode_cnt,
                                                   snap.modes.data(), nullptr);
                if (rc == ERROR_SUCCESS)
                {
                    snap.paths.resize(path_cnt);
                    snap.modes.resize(mode_cnt);
                    snap.valid = true;
                    return snap;
                }
                if (rc != ERROR_INSUFFICIENT_BUFFER)
                    return {};
            }
            return {};
        }

        struct TargetDesc
        {
            std::wstring friendly;
            std::wstring device_path;
            std::wstring gdi_source_name;
        };

        [[nodiscard]] auto query_target_desc(const DISPLAYCONFIG_PATH_INFO &path) -> TargetDesc
        {
            TargetDesc out;
            DISPLAYCONFIG_TARGET_DEVICE_NAME tname{};
            tname.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
            tname.header.size = sizeof(tname);
            tname.header.adapterId = path.targetInfo.adapterId;
            tname.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&tname.header) == ERROR_SUCCESS)
            {
                if (tname.monitorFriendlyDeviceName[0] != L'\0')
                    out.friendly = tname.monitorFriendlyDeviceName;
                if (tname.monitorDevicePath[0] != L'\0')
                    out.device_path = tname.monitorDevicePath;
            }

            DISPLAYCONFIG_SOURCE_DEVICE_NAME sname{};
            sname.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sname.header.size = sizeof(sname);
            sname.header.adapterId = path.sourceInfo.adapterId;
            sname.header.id = path.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sname.header) == ERROR_SUCCESS
                && sname.viewGdiDeviceName[0] != L'\0')
            {
                out.gdi_source_name = sname.viewGdiDeviceName;
            }
            return out;
        }

        [[nodiscard]] auto mtt_config_dir() -> std::filesystem::path
        {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\MikeTheTech\\VirtualDisplayDriver",
                              0, KEY_READ, &hk)
                == ERROR_SUCCESS)
            {
                wchar_t buf[MAX_PATH]{};
                DWORD sz = sizeof(buf);
                if (RegQueryValueExW(hk, L"confpath", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(buf), &sz)
                        == ERROR_SUCCESS
                    && buf[0] != L'\0')
                {
                    RegCloseKey(hk);
                    return std::filesystem::path(buf);
                }
                RegCloseKey(hk);
            }
            return std::filesystem::path(L"C:\\VirtualDisplayDriver");
        }

        /** 通过 MttVDD UTF-16LE 命名管道发送命令（严格匹配 Driver.cpp HandleClient 协议）。 */
        [[nodiscard]] auto send_mtt_pipe_cmd(const std::wstring &cmd) -> bool
        {
            if (!WaitNamedPipeW(kMttPipeName, 800))
                return false;
            HANDLE h = CreateFileW(kMttPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            DWORD written = 0;
            const DWORD bytes = static_cast<DWORD>(cmd.size() * sizeof(wchar_t));
            const BOOL ok = WriteFile(h, cmd.data(), bytes, &written, nullptr);
            FlushFileBuffers(h);
            CloseHandle(h);
            return ok != FALSE && written == bytes;
        }

        /** 确保 `vdd_settings.xml` 里包含目标分辨率；若有新增则触发 `RELOAD_DRIVER`。 */
        auto ensure_vdd_resolution(int w, int h, int fps) -> bool
        {
            const auto xml_path = mtt_config_dir() / L"vdd_settings.xml";
            std::error_code ec;
            if (!std::filesystem::exists(xml_path, ec))
                return false;

            std::ifstream in(xml_path, std::ios::binary);
            if (!in)
                return false;
            std::string xml((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
            in.close();

            const std::string needle_w = std::format("<width>{}</width>", w);
            const std::string needle_h = std::format("<height>{}</height>", h);
            std::size_t search_pos = 0;
            while ((search_pos = xml.find(needle_w, search_pos)) != std::string::npos)
            {
                const std::size_t end_res = xml.find("</resolution>", search_pos);
                const std::size_t pos_h = xml.find(needle_h, search_pos);
                if (pos_h != std::string::npos
                    && (end_res == std::string::npos ? (pos_h - search_pos < 80)
                                                     : (pos_h < end_res)))
                {
                    return false;  // 已存在该分辨率，无需重载驱动
                }
                search_pos += needle_w.size();
            }

            const std::size_t close_tag = xml.find("</resolutions>");
            if (close_tag == std::string::npos)
                return false;

            const std::string entry = std::format(
                "        <resolution>\n"
                "            <width>{}</width>\n"
                "            <height>{}</height>\n"
                "            <refresh_rate>{}</refresh_rate>\n"
                "        </resolution>\n    ",
                w, h, std::clamp(fps, 30, 144));
            xml.insert(close_tag, entry);

            std::ofstream out(xml_path, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(xml.data(), static_cast<std::streamsize>(xml.size()));
            out.flush();
            if (!out.good())
                return false;
            out.close();

            return send_mtt_pipe_cmd(L"RELOAD_DRIVER");
        }

        /** 将指定显示器切到目标分辨率并放到主屏右侧（x = primary_right, y = primary_top）。 */
        void apply_extended_mode(const std::wstring &gdi_name, int req_w, int req_h, int req_fps)
        {
            if (gdi_name.empty())
                return;

            // 用 EnumDisplaySettingsW 获取主屏真实物理像素右边界（不受 DPI 缩放影响）
            int primary_right = GetSystemMetrics(SM_CXSCREEN);
            int primary_top = 0;
            DISPLAY_DEVICEW pdd{};
            pdd.cb = sizeof(pdd);
            for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &pdd, 0) != FALSE; ++i)
            {
                if ((pdd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0)
                {
                    DEVMODEW pdm{};
                    pdm.dmSize = sizeof(pdm);
                    if (EnumDisplaySettingsW(pdd.DeviceName, ENUM_CURRENT_SETTINGS, &pdm) != FALSE
                        && pdm.dmPelsWidth > 0)
                    {
                        primary_right = pdm.dmPosition.x + static_cast<int>(pdm.dmPelsWidth);
                        primary_top = pdm.dmPosition.y;
                        break;
                    }
                }
            }

            DEVMODEW best{};
            best.dmSize = sizeof(best);
            bool found_best = false;
            int best_score = INT_MAX;

            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            for (DWORD i = 0; EnumDisplaySettingsW(gdi_name.c_str(), i, &mode) != FALSE; ++i)
            {
                if (mode.dmBitsPerPel < 32)
                    continue;
                const int dw = std::abs(static_cast<int>(mode.dmPelsWidth) - req_w);
                const int dh = std::abs(static_cast<int>(mode.dmPelsHeight) - req_h);
                const int df = std::abs(static_cast<int>(mode.dmDisplayFrequency) - req_fps);
                const int score = (dw + dh) * 100 + df;
                if (score < best_score)
                {
                    best_score = score;
                    best = mode;
                    found_best = true;
                }
            }

            if (!found_best)
                return;

            // 若当前已处于目标分辨率、刷新率与位置，跳过冗余切换避免桌面闪烁
            DEVMODEW cur{};
            cur.dmSize = sizeof(cur);
            if (EnumDisplaySettingsW(gdi_name.c_str(), ENUM_CURRENT_SETTINGS, &cur) != FALSE
                && cur.dmPelsWidth == best.dmPelsWidth && cur.dmPelsHeight == best.dmPelsHeight
                && cur.dmDisplayFrequency == best.dmDisplayFrequency
                && cur.dmPosition.x == primary_right && cur.dmPosition.y == primary_top)
            {
                return;
            }

            best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
            best.dmPosition.x = primary_right;
            best.dmPosition.y = primary_top;
            (void)ChangeDisplaySettingsExW(gdi_name.c_str(), &best, nullptr,
                                           CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            (void)ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        }

        struct VddProbe
        {
            std::wstring gdi_name;
            std::wstring friendly;
            bool active = false;
        };

        [[nodiscard]] auto find_vdd_gdi_name() -> VddProbe
        {
            // 优先查当前已激活的 CCD 路径（防止 QDC_ALL_PATHS 里前面的未激活源名称
            // 如 \\.\DISPLAY19 遮蔽真正激活的 \\.\DISPLAY32）
            const auto active_snap = query_ccd(QDC_ONLY_ACTIVE_PATHS);
            if (active_snap.valid)
            {
                for (const auto &p : active_snap.paths)
                {
                    const auto desc = query_target_desc(p);
                    if (is_mtt_vdd_name(desc.friendly, desc.device_path)
                        && !desc.gdi_source_name.empty())
                    {
                        return {desc.gdi_source_name,
                                desc.friendly.empty() ? L"Virtual Display Driver" : desc.friendly,
                                true};
                    }
                }
            }

            // 未激活时再从全部可用 CCD 路径中寻找 MttVDD
            const auto all_snap = query_ccd(QDC_ALL_PATHS);
            if (all_snap.valid)
            {
                for (const auto &p : all_snap.paths)
                {
                    if (p.targetInfo.targetAvailable == FALSE)
                        continue;
                    const auto desc = query_target_desc(p);
                    if (is_mtt_vdd_name(desc.friendly, desc.device_path)
                        && !desc.gdi_source_name.empty())
                    {
                        return {desc.gdi_source_name,
                                desc.friendly.empty() ? L"Virtual Display Driver" : desc.friendly,
                                (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0};
                    }
                }
            }

            // 方法 2：通过 GDI EnumDisplayDevicesW 兜底查找
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0) != FALSE; ++i)
            {
                const std::wstring dev_str(dd.DeviceString);
                const std::wstring dev_id(dd.DeviceID);
                if (is_mtt_vdd_name(dev_str, dev_id))
                {
                    const bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
                    return {std::wstring(dd.DeviceName), dev_str, attached};
                }
            }
            return {};
        }

    }  // namespace

    struct Win32VirtualDisplay::Impl
    {
        CcdSnapshot saved_topology;
        bool modified_topology = false;
    };

    Win32VirtualDisplay::Win32VirtualDisplay() : impl_(std::make_unique<Impl>()) {}

    Win32VirtualDisplay::~Win32VirtualDisplay()
    {
        deactivate();
    }

    auto Win32VirtualDisplay::is_vdd_installed() -> bool
    {
        if (WaitNamedPipeW(kMttPipeName, 50) != FALSE)
            return true;
        return !find_vdd_gdi_name().gdi_name.empty();
    }

    auto Win32VirtualDisplay::activate(int req_w, int req_h, int req_fps, const LogFn &log_fn)
        -> std::optional<ActiveMonitor>
    {
        deactivate();
        auto log = [&](const std::string &m) {
            if (log_fn)
                log_fn(m);
        };

        const int target_w = std::clamp(req_w > 0 ? (req_w & ~1) : 1920, 640, 3840);
        const int target_h = std::clamp(req_h > 0 ? (req_h & ~1) : 1080, 480, 2400);
        const int target_fps = std::clamp(req_fps > 0 ? req_fps : 60, 30, 144);

        // 1. 检测开源 Virtual-Display-Driver (MttVDD)
        auto probe = find_vdd_gdi_name();
        if (!probe.gdi_name.empty())
        {
            // 保存连接前的原始活动拓扑，断开时精确还原
            impl_->saved_topology = query_ccd(QDC_ONLY_ACTIVE_PATHS);

            // 若目标分辨率尚未写入 vdd_settings.xml，自动追加并热重载驱动
            if (ensure_vdd_resolution(target_w, target_h, target_fps))
            {
                log(std::format("  扩展屏驱动 : 已向 vdd_settings.xml 注入 {}×{}@{}Hz 并重载驱动",
                                target_w, target_h, target_fps));
                Sleep(1000);
                auto refreshed = find_vdd_gdi_name();
                if (!refreshed.gdi_name.empty())
                    probe = std::move(refreshed);
            }

            // 检查该虚拟屏当前是否已处于扩展激活状态；若未激活则经 SetDisplayConfig 扩展
            int idx = probe.active ? DxgiCapture::find_monitor_index_by_name(
                                         wide_to_utf8(probe.gdi_name)) :
                                     -1;
            if (idx < 0)
            {
                // 优先通过 CCD 精确激活 MttVDD 路径（不破坏多屏用户原有显示器）
                auto all = query_ccd(QDC_ALL_PATHS);
                bool activated = false;
                LONG last_rc = ERROR_SUCCESS;
                if (all.valid)
                {
                    std::vector<DISPLAYCONFIG_PATH_INFO> active_paths;
                    auto source_used = [&](const DISPLAYCONFIG_PATH_INFO &cand) -> bool {
                        for (const auto &ap : active_paths)
                        {
                            if (ap.sourceInfo.adapterId.LowPart == cand.sourceInfo.adapterId.LowPart
                                && ap.sourceInfo.adapterId.HighPart
                                       == cand.sourceInfo.adapterId.HighPart
                                && ap.sourceInfo.id == cand.sourceInfo.id)
                            {
                                return true;
                            }
                        }
                        return false;
                    };
                    for (auto p : all.paths)
                    {
                        if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0)
                        {
                            // 传 numModeInfoArrayElements=0 时必须清掉所有路径上的 modeInfoIdx，
                            // 否则 SetDisplayConfig 直接返回 ERROR_INVALID_PARAMETER (87)！
                            p.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                            p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                            active_paths.push_back(p);
                        }
                    }
                    for (auto p : all.paths)
                    {
                        if (p.targetInfo.targetAvailable == FALSE)
                            continue;
                        if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0)
                            continue;
                        if (source_used(p))
                            continue;
                        const auto desc = query_target_desc(p);
                        if (is_mtt_vdd_name(desc.friendly, desc.device_path))
                        {
                            p.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                            p.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                            p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                            active_paths.push_back(p);
                            last_rc = SetDisplayConfig(
                                static_cast<UINT32>(active_paths.size()), active_paths.data(), 0,
                                nullptr,
                                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES
                                    | SDC_SAVE_TO_DATABASE);
                            activated = (last_rc == ERROR_SUCCESS);
                            break;
                        }
                    }
                }
                if (!activated)
                {
                    if (last_rc != ERROR_SUCCESS)
                        log(std::format("  扩展屏驱动 : CCD 激活返回 rc={}，尝试 EXTEND 兜底",
                                        last_rc));
                    (void)SetDisplayConfig(0, nullptr, 0, nullptr,
                                           SDC_APPLY | SDC_TOPOLOGY_EXTEND | SDC_ALLOW_CHANGES);
                }
                impl_->modified_topology = true;

                // 等待 DWM/DXGI 暴露新扩展输出（最多 2.5 秒），激活后 GDI 名称会重编号（如 DISPLAY32）
                for (int wait = 0; wait < 25; ++wait)
                {
                    Sleep(100);
                    auto refreshed = find_vdd_gdi_name();
                    if (!refreshed.gdi_name.empty())
                        probe = std::move(refreshed);
                    if (probe.active)
                    {
                        idx = DxgiCapture::find_monitor_index_by_name(wide_to_utf8(probe.gdi_name));
                        if (idx >= 0)
                            break;
                    }
                }
            }

            if (idx >= 0)
            {
                apply_extended_mode(probe.gdi_name, target_w, target_h, target_fps);
                Sleep(180);
                auto refreshed = find_vdd_gdi_name();
                if (!refreshed.gdi_name.empty() && refreshed.active)
                    probe = std::move(refreshed);
                const std::string final_name = wide_to_utf8(probe.gdi_name);
                idx = DxgiCapture::find_monitor_index_by_name(final_name);
                if (idx >= 0)
                {
                    ActiveMonitor am;
                    am.device_name = final_name;
                    am.friendly_name = wide_to_utf8(probe.friendly);
                    am.dxgi_index = idx;
                    am.geometry = DxgiCapture::detect_primary_monitor(idx);
                    am.is_virtual_vdd = true;
                    return am;
                }
            }
        }

        // 2. 未安装 MttVDD 时：若本机已有第 2 块活动扩展屏，直接采集非主显示器
        const auto monitors = DxgiCapture::list_monitors();
        for (std::size_t i = 0; i < monitors.size(); ++i)
        {
            const auto &m = monitors[i];
            if (m.left != 0 || m.top != 0)
            {
                ActiveMonitor am;
                am.device_name = m.name;
                am.friendly_name = "现有扩展副屏";
                am.dxgi_index = static_cast<int>(i);
                am.geometry = m;
                am.is_virtual_vdd = false;
                return am;
            }
        }

        return std::nullopt;
    }

    void Win32VirtualDisplay::deactivate() noexcept
    {
        if (!impl_ || !impl_->modified_topology)
            return;
        impl_->modified_topology = false;

        if (impl_->saved_topology.valid && !impl_->saved_topology.paths.empty())
        {
            const LONG rc = SetDisplayConfig(
                static_cast<UINT32>(impl_->saved_topology.paths.size()),
                impl_->saved_topology.paths.data(),
                static_cast<UINT32>(impl_->saved_topology.modes.size()),
                impl_->saved_topology.modes.empty() ? nullptr : impl_->saved_topology.modes.data(),
                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES
                    | SDC_SAVE_TO_DATABASE);
            if (rc != ERROR_SUCCESS)
            {
                (void)SetDisplayConfig(0, nullptr, 0, nullptr,
                                       SDC_APPLY | SDC_TOPOLOGY_INTERNAL | SDC_ALLOW_CHANGES);
            }
        }
        else
        {
            (void)SetDisplayConfig(0, nullptr, 0, nullptr,
                                   SDC_APPLY | SDC_TOPOLOGY_INTERNAL | SDC_ALLOW_CHANGES);
        }
        impl_->saved_topology = {};
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
