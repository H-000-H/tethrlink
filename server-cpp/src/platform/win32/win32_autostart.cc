#ifdef _WIN32

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <wtsapi32.h>
// clang-format on

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "platform/win32/win32_autostart.hh"

namespace tethrlink::win32
{
    namespace
    {
        constexpr wchar_t kServiceName[] = L"TethrLinkServer";
        constexpr wchar_t kRunKeyPath[] =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
        constexpr wchar_t kRunValueName[] = L"TethrLink";

        SERVICE_STATUS_HANDLE g_status_handle = nullptr;
        SERVICE_STATUS g_status{};
        HANDLE g_stop_event = nullptr;
        HANDLE g_suspend_wake_timer = nullptr;
        HANDLE g_child_process = nullptr;
        DWORD g_child_pid = 0;
        DWORD g_child_session = 0xFFFFFFFFu;
        bool g_child_relay = false;
        std::wstring g_child_pipe;
        bool g_child_valid = false;
        std::mutex g_child_mutex;
        std::mutex g_spawn_mutex;

        // 常驻服务必须阻止系统空闲睡眠/Modern Standby：只允许息屏/锁屏，不允许
        // Wi-Fi 被待机断开，否则平板在息屏后连不上，也无法把主机“唤醒”。
        // PowerRequest 会显示在 powercfg /requests，便于排查；ES_SYSTEM_REQUIRED
        // 作为兜底同时生效。注意不要加 ES_DISPLAY_REQUIRED，熄屏仍由系统正常控制。
        struct ServiceKeepAwake
        {
            HANDLE request = nullptr;
            bool execution_state = false;

            ServiceKeepAwake() noexcept
            {
                REASON_CONTEXT ctx{};
                ctx.Version = POWER_REQUEST_CONTEXT_VERSION;
                ctx.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
                ctx.Reason.SimpleReasonString =
                    const_cast<LPWSTR>(L"TethrLink 远程控制服务保持在线（允许息屏）");
                request = PowerCreateRequest(&ctx);
                if (request != nullptr && request != INVALID_HANDLE_VALUE)
                {
                    if (PowerSetRequest(request, PowerRequestSystemRequired) == FALSE)
                    {
                        CloseHandle(request);
                        request = nullptr;
                    }
                }
                else
                {
                    request = nullptr;
                }
                if (SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) != 0)
                    execution_state = true;
            }

            ~ServiceKeepAwake()
            {
                if (request != nullptr)
                {
                    (void)PowerClearRequest(request, PowerRequestSystemRequired);
                    CloseHandle(request);
                }
                if (execution_state)
                    (void)SetThreadExecutionState(ES_CONTINUOUS);
            }

            bool active() const noexcept
            {
                return request != nullptr || execution_state;
            }
        };

        std::wstring module_path()
        {
            wchar_t buf[MAX_PATH * 4]{};
            const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
            if (n == 0 || n >= std::size(buf))
                return {};
            return std::wstring(buf, n);
        }

        std::string to_utf8(const std::wstring &s)
        {
            if (s.empty())
                return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                              nullptr, 0, nullptr, nullptr);
            if (n <= 0)
                return {};
            std::string out(static_cast<std::size_t>(n), '\0');
            WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n,
                                nullptr, nullptr);
            return out;
        }

        void service_log(const std::string &line)
        {
            try
            {
                const std::filesystem::path dir = L"C:\\ProgramData\\TethrLink";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                std::ofstream f(dir / "service.log", std::ios::app);
                if (!f)
                    return;
                SYSTEMTIME st{};
                GetLocalTime(&st);
                char stamp[64]{};
                std::snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u %02u:%02u:%02u ",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                f << stamp << line << '\n';
            }
            catch (...)
            {
            }
        }

        bool enable_privilege(const wchar_t *name)
        {
            HANDLE tok = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
                return false;
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            const bool ok =
                LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) != FALSE;
            bool result = false;
            if (ok)
            {
                tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                result = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr)
                         != FALSE && GetLastError() == ERROR_SUCCESS;
            }
            CloseHandle(tok);
            return result;
        }

        bool process_in_session_exists(const wchar_t *exe_name, DWORD session, DWORD *out_pid = nullptr)
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return false;
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            bool found = false;
            if (Process32FirstW(snap, &pe))
            {
                do
                {
                    if (_wcsicmp(pe.szExeFile, exe_name) != 0)
                        continue;
                    DWORD sid = 0xFFFFFFFFu;
                    if (ProcessIdToSessionId(pe.th32ProcessID, &sid) && sid == session)
                    {
                        found = true;
                        if (out_pid)
                            *out_pid = pe.th32ProcessID;
                        break;
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
            return found;
        }

        // 终止指定会话内同名进程（保留作兼容兜底；新锁屏/UAC 逻辑不再杀进程导致断线）。
        [[maybe_unused]] void kill_session_processes(const wchar_t *exe_name, DWORD session,
                                                     DWORD except_pid)
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return;
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe))
            {
                do
                {
                    if (_wcsicmp(pe.szExeFile, exe_name) != 0)
                        continue;
                    if (pe.th32ProcessID == except_pid
                        || pe.th32ProcessID == GetCurrentProcessId())
                        continue;
                    DWORD sid = 0xFFFFFFFFu;
                    if (!ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != session)
                        continue;
                    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE,
                                           pe.th32ProcessID);
                    if (!h)
                        h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                    if (h)
                    {
                        (void)TerminateProcess(h, 1);
                        (void)WaitForSingleObject(h, 1500);
                        CloseHandle(h);
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }

        HANDLE token_from_self_for_session(DWORD session)
        {
            HANDLE tok = nullptr;
            HANDLE dup = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(),
                                  TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &tok))
                return nullptr;
            if (!DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                  TokenPrimary, &dup))
                dup = nullptr;
            CloseHandle(tok);
            if (dup)
            {
                DWORD sid = session;
                (void)SetTokenInformation(dup, TokenSessionId, &sid, sizeof(sid));
            }
            return dup;
        }

        [[maybe_unused]] HANDLE token_from_process(const wchar_t *exe_name, DWORD session)
        {
            DWORD pid = 0;
            if (!process_in_session_exists(exe_name, session, &pid))
                return nullptr;
            HANDLE hproc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!hproc)
                hproc = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
            if (!hproc)
                return nullptr;
            HANDLE tok = nullptr;
            HANDLE dup = nullptr;
            if (OpenProcessToken(hproc, TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &tok))
            {
                if (!DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                      TokenPrimary, &dup))
                    dup = nullptr;
                CloseHandle(tok);
            }
            CloseHandle(hproc);
            if (dup)
            {
                // 确保令牌属于当前活动会话（SYSTEM 令牌允许设置会话 ID）。
                DWORD sid = session;
                (void)SetTokenInformation(dup, TokenSessionId, &sid, sizeof(sid));
            }
            return dup;
        }

        std::string find_psk_file()
        {
            try
            {
                const std::filesystem::path users_root = L"C:\\Users";
                std::error_code ec;
                if (!std::filesystem::exists(users_root, ec))
                    return {};
                for (const auto &entry : std::filesystem::directory_iterator(users_root, ec))
                {
                    if (ec || !entry.is_directory(ec))
                        continue;
                    const std::filesystem::path candidates[] = {
                        entry.path() / L"AppData" / L"Roaming" / L"tethrlink" / L"psk",
                        entry.path() / L".config" / L"tethrlink" / L"psk",
                    };
                    for (const auto &p : candidates)
                    {
                        {
                            std::ifstream f(p, std::ios::binary);
                            if (f)
                            {
                                std::string raw((std::istreambuf_iterator<char>(f)),
                                                std::istreambuf_iterator<char>());
                                while (!raw.empty()
                                       && (raw.back() == '\n' || raw.back() == '\r'
                                           || raw.back() == ' ' || raw.back() == '\t'))
                                    raw.pop_back();
                                while (!raw.empty()
                                       && (raw.front() == ' ' || raw.front() == '\t'))
                                    raw.erase(raw.begin());
                                if (raw.size() >= 16)
                                    return raw;
                            }
                        }
                        // 冷启动停在登录界面时，也从 settings.json 的 "psk" 字段兜底
                        // （即使 psk 文件不存在也要检查）。
                        const auto settings = p.parent_path() / L"settings.json";
                        std::ifstream sf(settings, std::ios::binary);
                        if (sf)
                        {
                            std::string js((std::istreambuf_iterator<char>(sf)),
                                           std::istreambuf_iterator<char>());
                            const auto pos = js.find("\"psk\"");
                            if (pos != std::string::npos)
                            {
                                const auto q1 = js.find('"', js.find(':', pos) + 1);
                                const auto q2 = q1 == std::string::npos
                                                    ? std::string::npos
                                                    : js.find('"', q1 + 1);
                                if (q1 != std::string::npos && q2 != std::string::npos
                                    && q2 - q1 - 1 >= 16)
                                    return js.substr(q1 + 1, q2 - q1 - 1);
                            }
                        }
                    }
                }
            }
            catch (...)
            {
            }
            return {};
        }

        std::wstring widen_ascii(const std::string &s)
        {
            return std::wstring(s.begin(), s.end());
        }

        bool kill_child_locked()
        {
            if (!g_child_process)
            {
                g_child_valid = false;
                return true;
            }
            (void)TerminateProcess(g_child_process, 1);
            (void)WaitForSingleObject(g_child_process, 2500);
            CloseHandle(g_child_process);
            g_child_process = nullptr;
            g_child_pid = 0;
            g_child_session = 0xFFFFFFFFu;
            g_child_relay = false;
            g_child_pipe.clear();
            g_child_valid = false;
            return true;
        }

        bool child_alive_locked()
        {
            if (!g_child_process || !g_child_valid)
                return false;
            const DWORD w = WaitForSingleObject(g_child_process, 0);
            if (w == WAIT_TIMEOUT)
                return true;
            CloseHandle(g_child_process);
            g_child_process = nullptr;
            g_child_pid = 0;
            g_child_session = 0xFFFFFFFFu;
            g_child_relay = false;
            g_child_pipe.clear();
            g_child_valid = false;
            return false;
        }

        // 统一在活动会话 Default 桌面以服务自身 LocalSystem 令牌启动后端：
        //   · relay=true：界面进程（tethrlink-core control）中继请求的 SYSTEM worker，
        //     通过命名管道把 worker 的 stdin/stdout 接回 GUI，具备 UIPI 穿透与安全桌面访问能力；
        //   · relay=false：无界面时服务独立托管的后端（冷启动/登录界面也走同一 spawn）。
        bool spawn_session_worker(DWORD session, const std::wstring &control_pipe, bool relay)
        {
            std::lock_guard<std::mutex> spawn_lock(g_spawn_mutex);
            const std::wstring exe = module_path();
            if (exe.empty())
                return false;

            // 先停掉旧实例，释放独占监听端口，避免新实例绑定失败。
            {
                std::lock_guard<std::mutex> lk(g_child_mutex);
                kill_child_locked();
            }

            HANDLE env_user_token = nullptr;
            (void)WTSQueryUserToken(session, &env_user_token);
            void *env_block = nullptr;
            if (env_user_token)
                (void)CreateEnvironmentBlock(&env_block, env_user_token, FALSE);
            if (relay && env_block == nullptr)
            {
                service_log("spawn: relay 请求但无法获取用户环境块 session="
                            + std::to_string(session));
                if (env_user_token)
                    CloseHandle(env_user_token);
                return false;
            }

            HANDLE spawn_token = token_from_self_for_session(session);
            if (!spawn_token && env_user_token)
            {
                // 兜底：拿不到 SeTcbPrivilege 的环境退化为用户令牌（高权限窗口输入会受限）。
                if (!DuplicateTokenEx(env_user_token, MAXIMUM_ALLOWED, nullptr,
                                      SecurityImpersonation, TokenPrimary, &spawn_token))
                    spawn_token = nullptr;
            }
            if (!spawn_token)
            {
                service_log("spawn: 无法获取目标会话令牌 session=" + std::to_string(session)
                            + (relay ? " relay" : " standalone"));
                if (env_user_token)
                    CloseHandle(env_user_token);
                if (env_block)
                    DestroyEnvironmentBlock(env_block);
                return false;
            }

            std::wstring cmd = L"\"" + exe + L"\"";
            if (relay)
                cmd += L" --control-pipe=\"" + control_pipe + L"\"";
            else
                cmd += L" --service-child";
            // 没有用户环境块时（例如冷启动停在登录界面），从用户目录读取 PSK 传入。
            if (!env_block)
            {
                const std::string psk = find_psk_file();
                if (psk.size() >= 16)
                    cmd += L" --psk=\"" + widen_ascii(psk) + L"\"";
            }

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            // 始终进 Default 桌面；锁屏/UAC 安全桌面由后端采集/输入线程按当前活动桌面自适应切换。
            si.lpDesktop = const_cast<wchar_t *>(L"WinSta0\\Default");
            PROCESS_INFORMATION pi{};
            DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW;
            if (env_block)
                flags |= CREATE_UNICODE_ENVIRONMENT;
            const BOOL ok = CreateProcessAsUserW(
                spawn_token, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, env_block,
                nullptr, &si, &pi);

            if (env_user_token)
                CloseHandle(env_user_token);
            if (env_block)
                DestroyEnvironmentBlock(env_block);
            CloseHandle(spawn_token);
            if (!ok)
            {
                service_log("spawn: CreateProcessAsUser 失败 err="
                            + std::to_string(GetLastError()) + " session="
                            + std::to_string(session) + (relay ? " relay" : " standalone"));
                return false;
            }
            CloseHandle(pi.hThread);
            {
                std::lock_guard<std::mutex> lk(g_child_mutex);
                g_child_process = pi.hProcess;
                g_child_pid = pi.dwProcessId;
                g_child_session = session;
                g_child_relay = relay;
                g_child_pipe = relay ? control_pipe : std::wstring{};
                g_child_valid = true;
            }
            service_log(std::string("spawn: ok pid=") + std::to_string(pi.dwProcessId)
                        + " session=" + std::to_string(session)
                        + (relay ? " mode=relay desktop=Default" : " mode=standalone desktop=Default"));
            return true;
        }

        void respawn_if_needed(bool force = false)
        {
            const DWORD session = WTSGetActiveConsoleSessionId();
            if (session == 0xFFFFFFFFu)
                return;
            // 用户态界面（tethrlink-server.exe）已打开时由其中的 control 中继请求服务拉起
            // SYSTEM worker 接管会话；服务不额外常驻独立实例占用端口。
            const bool ui_running = process_in_session_exists(L"tethrlink-server.exe", session);
            bool alive = false;
            bool relay = false;
            DWORD child_session = 0xFFFFFFFFu;
            {
                std::lock_guard<std::mutex> lk(g_child_mutex);
                alive = child_alive_locked();
                relay = g_child_relay;
                child_session = g_child_session;
            }

            if (ui_running)
            {
                if (alive && !relay)
                {
                    // 独立实例让位给界面中继 worker（否则独占端口会导致 GUI 后端绑定失败）。
                    std::lock_guard<std::mutex> lk(g_child_mutex);
                    service_log("monitor: 用户界面已启动，释放独立后端改由界面中继 worker 接管");
                    kill_child_locked();
                }
                return;
            }

            if (force || !alive || relay || child_session != session)
            {
                // 没有界面运行时由服务托管 Default 桌面 SYSTEM 独立实例，保持开机/锁屏可用。
                (void)spawn_session_worker(session, L"", false);
            }
        }

        // 控制命名管道：仅接受 \\.\pipe\tethrlink-relay-<pid>（校验前缀），
        // 由 GUI 中继进程请求服务以 SYSTEM 在活动会话拉起 --control-pipe worker。
        void control_pipe_loop()
        {
            constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\TethrLinkServiceV1";
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)", SDDL_REVISION_1, &sd, nullptr)
                == FALSE)
                sd = nullptr;
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle = FALSE;

            while (g_stop_event == nullptr
                   || WaitForSingleObject(g_stop_event, 0) != WAIT_OBJECT_0)
            {
                HANDLE pipe = CreateNamedPipeW(
                    kPipeName, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                    PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, sd != nullptr ? &sa : nullptr);
                if (pipe == INVALID_HANDLE_VALUE)
                {
                    Sleep(300);
                    continue;
                }
                const BOOL connected = ConnectNamedPipe(pipe, nullptr);
                const DWORD connect_err = connected ? 0u : GetLastError();
                if (connected || connect_err == ERROR_PIPE_CONNECTED)
                {
                    char buf[1024]{};
                    DWORD n = 0;
                    if (ReadFile(pipe, buf, sizeof(buf) - 1, &n, nullptr) && n > 0)
                    {
                        std::string msg(buf, n);
                        if (const auto nl = msg.find_first_of("\r\n"); nl != std::string::npos)
                            msg.resize(nl);
                        std::string reply = "ERR unknown\n";
                        constexpr std::string_view kPrefix = "SPAWN_CONTROL_WORKER ";
                        if (msg.size() > kPrefix.size() && msg.starts_with(kPrefix))
                        {
                            const std::string pipe_utf8 = msg.substr(kPrefix.size());
                            const std::wstring pipe_name(pipe_utf8.begin(), pipe_utf8.end());
                            if (pipe_name.starts_with(L"\\\\.\\pipe\\tethrlink-relay-"))
                            {
                                const DWORD session = WTSGetActiveConsoleSessionId();
                                if (session != 0xFFFFFFFFu
                                    && spawn_session_worker(session, pipe_name, true))
                                    reply = "OK\n";
                                else
                                    reply = "ERR spawn failed\n";
                            }
                            else
                            {
                                reply = "ERR bad pipe\n";
                            }
                        }
                        DWORD written = 0;
                        (void)WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()),
                                        &written, nullptr);
                        (void)FlushFileBuffers(pipe);
                    }
                    (void)DisconnectNamedPipe(pipe);
                }
                CloseHandle(pipe);
            }
            if (sd != nullptr)
                LocalFree(sd);
        }

        void monitor_loop()
        {
            while (WaitForSingleObject(g_stop_event, 800) == WAIT_TIMEOUT)
                respawn_if_needed();
            std::lock_guard<std::mutex> lk(g_child_mutex);
            kill_child_locked();
        }

        DWORD WINAPI service_ctrl_handler(DWORD ctrl, DWORD event_type, LPVOID, LPVOID)
        {
            switch (ctrl)
            {
            case SERVICE_CONTROL_STOP:
            case SERVICE_CONTROL_SHUTDOWN:
                if (g_status_handle)
                {
                    g_status.dwCurrentState = SERVICE_STOP_PENDING;
                    g_status.dwWaitHint = 5000;
                    SetServiceStatus(g_status_handle, &g_status);
                }
                if (g_stop_event)
                    SetEvent(g_stop_event);
                return NO_ERROR;
            case SERVICE_CONTROL_SESSIONCHANGE:
                (void)event_type;
                if (g_stop_event)
                {
                    // 唤醒监控线程尽快检查锁屏/解锁切换。
                    HANDLE h = g_stop_event;
                    (void)h;
                }
                return NO_ERROR;
            case SERVICE_CONTROL_POWEREVENT:
                // 电源键在 Modern Standby 机型上会无视“关闭显示器”设置而直接进入
                // S0 低电量待机。进入待机前预订一个“仅唤醒 SoC、不点亮屏幕”的
                // 唤醒定时器，待机后立即把系统拉回可联网工作态；屏幕继续保持熄灭，
                // 服务端在远端连上后由会话的 ES_DISPLAY_REQUIRED 点亮显示。
                if (event_type == PBT_APMSUSPEND && g_suspend_wake_timer)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -15000000LL; // 1.5 秒后唤醒 SoC
                    const BOOL ok =
                        SetWaitableTimer(g_suspend_wake_timer, &due, 0, nullptr, nullptr, TRUE);
                    service_log(ok ? "power: 检测到进入待机，已预订 1.5s 唤醒系统（不点亮屏幕）"
                                   : "power: 预订待机唤醒定时器失败");
                }
                else if (event_type == PBT_APMRESUMEAUTOMATIC || event_type == PBT_APMRESUMESUSPEND)
                {
                    service_log("power: 系统已从待机恢复");
                }
                return NO_ERROR;
            case SERVICE_CONTROL_INTERROGATE:
                if (g_status_handle)
                    SetServiceStatus(g_status_handle, &g_status);
                return NO_ERROR;
            default:
                return ERROR_CALL_NOT_IMPLEMENTED;
            }
        }

        void WINAPI service_main(DWORD, LPWSTR *)
        {
            g_status_handle =
                RegisterServiceCtrlHandlerExW(kServiceName, service_ctrl_handler, nullptr);
            if (!g_status_handle)
                return;
            g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
            g_status.dwCurrentState = SERVICE_START_PENDING;
            g_status.dwControlsAccepted = 0;
            g_status.dwWin32ExitCode = 0;
            g_status.dwServiceSpecificExitCode = 0;
            g_status.dwCheckPoint = 0;
            g_status.dwWaitHint = 5000;
            SetServiceStatus(g_status_handle, &g_status);

            enable_privilege(SE_DEBUG_NAME);
            enable_privilege(SE_TCB_NAME);
            enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);
            g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            g_suspend_wake_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            ServiceKeepAwake keep_awake;
            service_log("service: 启动");
            service_log(keep_awake.active()
                            ? "power: 已保持系统在线（允许息屏/锁屏，息屏后仍可远程连接）"
                            : "power: 防休眠请求失败");
            std::thread(control_pipe_loop).detach();

            g_status.dwCurrentState = SERVICE_RUNNING;
            g_status.dwControlsAccepted =
                SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE
                | SERVICE_ACCEPT_POWEREVENT;
            g_status.dwWaitHint = 0;
            SetServiceStatus(g_status_handle, &g_status);

            respawn_if_needed(true);
            monitor_loop();

            service_log("service: 停止");
            g_status.dwCurrentState = SERVICE_STOPPED;
            g_status.dwControlsAccepted = 0;
            SetServiceStatus(g_status_handle, &g_status);
            if (g_stop_event)
            {
                CloseHandle(g_stop_event);
                g_stop_event = nullptr;
            }
            if (g_suspend_wake_timer)
            {
                CancelWaitableTimer(g_suspend_wake_timer);
                CloseHandle(g_suspend_wake_timer);
                g_suspend_wake_timer = nullptr;
            }
        }

        bool install_service(SC_HANDLE scm)
        {
            const std::wstring exe = module_path();
            if (exe.empty())
                return false;
            const std::wstring bin = L"\"" + exe + L"\" --service";

            const DWORD access = SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_QUERY_STATUS;
            SC_HANDLE svc = OpenServiceW(scm, kServiceName, access);
            if (!svc)
            {
                svc = CreateServiceW(scm, kServiceName, L"TethrLink Server 锁屏/开机自启动",
                                     access | DELETE, SERVICE_WIN32_OWN_PROCESS,
                                     SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr,
                                     nullptr, nullptr, nullptr, nullptr);
            }
            else
            {
                (void)ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                           SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr,
                                           nullptr, nullptr, nullptr,
                                           L"TethrLink Server 锁屏/开机自启动");
            }
            if (!svc)
            {
                service_log("install_service: 创建/打开服务失败 err="
                            + std::to_string(GetLastError()));
                return false;
            }
            SERVICE_DESCRIPTIONW desc{};
            desc.lpDescription = const_cast<wchar_t *>(
                L"TethrLink 服务端开机自启动：在登录/锁屏桌面以 SYSTEM 启动独立实例，支持锁屏输入密码；解锁后切回用户桌面。");
            (void)ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
            const BOOL started = StartServiceW(svc, 0, nullptr);
            if (!started)
            {
                const DWORD e = GetLastError();
                if (e != ERROR_SERVICE_ALREADY_RUNNING)
                    service_log("install_service: 启动服务失败 err=" + std::to_string(e));
            }
            CloseServiceHandle(svc);
            return true;
        }

        bool write_run_key()
        {
            const std::wstring exe = module_path();
            if (exe.empty())
                return false;
            HKEY key = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE,
                                nullptr, &key, nullptr)
                != ERROR_SUCCESS)
                return false;
            const std::wstring val = L"\"" + exe + L"\" --autostart";
            const LONG rc = RegSetValueExW(key, kRunValueName, 0, REG_SZ,
                                           reinterpret_cast<const BYTE *>(val.c_str()),
                                           static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(key);
            return rc == ERROR_SUCCESS;
        }

        bool delete_run_key()
        {
            HKEY key = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &key)
                != ERROR_SUCCESS)
                return true;
            const LONG rc = RegDeleteValueW(key, kRunValueName);
            RegCloseKey(key);
            return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
        }

        bool run_key_exists()
        {
            HKEY key = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &key)
                != ERROR_SUCCESS)
                return false;
            const bool exists = RegQueryValueExW(key, kRunValueName, nullptr, nullptr, nullptr,
                                                 nullptr)
                                == ERROR_SUCCESS;
            RegCloseKey(key);
            return exists;
        }

        bool service_state(DWORD *out_state, bool *out_exists = nullptr)
        {
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!scm)
                return false;
            SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS);
            if (!svc)
            {
                if (out_exists)
                    *out_exists = false;
                CloseServiceHandle(scm);
                return false;
            }
            SERVICE_STATUS st{};
            const bool ok = QueryServiceStatus(svc, &st) != FALSE;
            if (out_state && ok)
                *out_state = st.dwCurrentState;
            if (out_exists)
                *out_exists = true;
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return ok;
        }

        int run_elevated(const wchar_t *params)
        {
            const std::wstring exe = module_path();
            if (exe.empty())
                return -1;
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = exe.c_str();
            sei.lpParameters = params;
            sei.nShow = SW_HIDE;
            if (!ShellExecuteExW(&sei) || !sei.hProcess)
                return -1;
            (void)WaitForSingleObject(sei.hProcess, INFINITE);
            DWORD code = 1;
            (void)GetExitCodeProcess(sei.hProcess, &code);
            CloseHandle(sei.hProcess);
            return code == 0 ? 0 : -1;
        }

        bool stop_and_delete_service(SC_HANDLE scm)
        {
            SC_HANDLE svc = OpenServiceW(
                scm, kServiceName, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
            if (!svc)
                return true; // 服务不存在
            SERVICE_STATUS st{};
            if (ControlService(svc, SERVICE_CONTROL_STOP, &st))
            {
                for (int i = 0; i < 30; ++i)
                {
                    SERVICE_STATUS cur{};
                    if (!QueryServiceStatus(svc, &cur))
                        break;
                    if (cur.dwCurrentState == SERVICE_STOPPED)
                        break;
                    Sleep(200);
                }
            }
            const BOOL ok = DeleteService(svc);
            CloseServiceHandle(svc);
            return ok != FALSE || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE;
        }
    }  // namespace

    int service_run()
    {
        SERVICE_TABLE_ENTRYW table[] = {
            {const_cast<wchar_t *>(kServiceName), service_main},
            {nullptr, nullptr},
        };
        if (!StartServiceCtrlDispatcherW(table))
        {
            service_log("service_run: StartServiceCtrlDispatcher 失败 err="
                        + std::to_string(GetLastError()));
            return 1;
        }
        return 0;
    }

    int autostart_install()
    {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr,
                                       SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
        if (!scm)
        {
            const int rc = run_elevated(L"--autostart-install-elevated");
            if (rc == 0)
            {
                std::println("已安装开机自启动：系统服务 TethrLinkServer（开机即运行，锁屏/登录界面可输入密码）");
                return 0;
            }
            if (write_run_key())
            {
                std::println("未获得管理员权限，已降级为用户登录自启动（Run 键）；"
                             "锁屏界面输入密码需要以管理员身份运行 --install-autostart 安装系统服务");
                return 2;
            }
            std::println("安装开机自启动失败");
            return 1;
        }
        const bool ok = install_service(scm);
        CloseServiceHandle(scm);
        if (!ok)
        {
            if (write_run_key())
            {
                std::println("系统服务创建失败，已降级为用户登录自启动（Run 键）");
                return 2;
            }
            std::println("安装开机自启动失败");
            return 1;
        }
        (void)delete_run_key();
        std::println("已安装开机自启动：系统服务 TethrLinkServer（开机即运行，锁屏/登录界面可输入密码）");
        return 0;
    }

    int autostart_uninstall()
    {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (scm)
        {
            const bool ok = stop_and_delete_service(scm);
            CloseServiceHandle(scm);
            if (ok)
            {
                (void)delete_run_key();
                std::println("已卸载开机自启动");
                return 0;
            }
        }
        const int rc = run_elevated(L"--autostart-uninstall-elevated");
        if (rc == 0)
        {
            (void)delete_run_key();
            std::println("已卸载开机自启动");
            return 0;
        }
        if (delete_run_key())
        {
            std::println("已删除用户登录自启动项（系统服务卸载需要管理员权限）");
            return 0;
        }
        std::println("卸载开机自启动失败");
        return 1;
    }

    int autostart_status()
    {
        DWORD state = 0;
        bool exists = false;
        (void)service_state(&state, &exists);
        const bool run = run_key_exists();
        if (exists)
        {
            const char *s = "UNKNOWN";
            switch (state)
            {
            case SERVICE_STOPPED:
                s = "STOPPED";
                break;
            case SERVICE_START_PENDING:
                s = "START_PENDING";
                break;
            case SERVICE_STOP_PENDING:
                s = "STOP_PENDING";
                break;
            case SERVICE_RUNNING:
                s = "RUNNING";
                break;
            default:
                break;
            }
            std::println("autostart: 系统服务已安装（{}）{}", s,
                         run ? "；另有用户 Run 项" : "");
            return 0;
        }
        if (run)
        {
            std::println("autostart: 已开启（用户登录自启动 Run 键）");
            return 0;
        }
        std::println("autostart: 未开启");
        return 0;
    }

    int autostart_install_elevated(bool uninstall)
    {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr,
                                       SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
        if (!scm)
            return 1;
        bool ok = false;
        if (uninstall)
            ok = stop_and_delete_service(scm);
        else
            ok = install_service(scm);
        CloseServiceHandle(scm);
        if (ok)
        {
            if (uninstall)
                (void)delete_run_key();
            else
                (void)delete_run_key();
        }
        return ok ? 0 : 1;
    }
}  // namespace tethrlink::win32

#endif  // _WIN32
