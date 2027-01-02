#ifdef _WIN32

#include "platform/win32/win32_control.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
// clang-format on

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <format>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "core/frame_auth.hh"
#include "core/json_store.hh"
#include "parson.h"
#include "platform/win32/win32_server.hh"

namespace tethrlink::win32
{
    namespace
    {
        [[nodiscard]] auto random_base64_psk() -> std::string
        {
            static constexpr char kB64[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::uint8_t raw[32]{};
            (void)BCryptGenRandom(nullptr, raw, static_cast<ULONG>(sizeof(raw)),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            std::string out;
            out.reserve(44);
            std::size_t i = 0;
            for (; i + 2 < sizeof(raw); i += 3)
            {
                const unsigned n = (static_cast<unsigned>(raw[i]) << 16)
                                 | (static_cast<unsigned>(raw[i + 1]) << 8)
                                 | static_cast<unsigned>(raw[i + 2]);
                out += kB64[(n >> 18) & 0x3F];
                out += kB64[(n >> 12) & 0x3F];
                out += kB64[(n >> 6) & 0x3F];
                out += kB64[n & 0x3F];
            }
            const unsigned n =
                (static_cast<unsigned>(raw[30]) << 16) | (static_cast<unsigned>(raw[31]) << 8);
            out += kB64[(n >> 18) & 0x3F];
            out += kB64[(n >> 12) & 0x3F];
            out += kB64[(n >> 6) & 0x3F];
            out += '=';
            return out;
        }

        [[nodiscard]] auto win_config_dir() -> std::filesystem::path
        {
            if (const char *appdata = std::getenv("APPDATA");
                appdata != nullptr && *appdata != '\0')
                return std::filesystem::path(appdata) / "tethrlink";
            if (const char *prof = std::getenv("USERPROFILE"); prof != nullptr && *prof != '\0')
                return std::filesystem::path(prof) / ".config" / "tethrlink";
            return std::filesystem::path("tethrlink-config");
        }

        [[nodiscard]] auto read_saved_psk() -> std::string
        {
            auto loaded = crypto::load_psk();
            if (!loaded.is_ok())
                return {};
            return std::string(reinterpret_cast<const char *>(loaded->data()), loaded->size());
        }

        [[nodiscard]] auto write_saved_psk(const std::string &psk) -> bool
        {
            try
            {
                const auto dir = win_config_dir();
                std::filesystem::create_directories(dir);
                std::ofstream f(dir / "psk", std::ios::binary | std::ios::trunc);
                if (!f)
                    return false;
                f << psk << "\n";
                f.flush();
                return f.good();
            }
            catch (...)
            {
                return false;
            }
        }

        void load_saved_settings(MirrorServerConfig &cfg)
        {
            try
            {
                std::ifstream f(win_config_dir() / "settings.json", std::ios::binary);
                if (!f)
                    return;
                std::string text((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());
                json::Value v = json::parse(text);
                const json_object_t *obj =
                    v.get() != nullptr ? json_value_get_object(v.get()) : nullptr;
                if (obj == nullptr)
                    return;
                if (const auto c = json::get_number(obj, "codec"); c.has_value())
                    cfg.codec = proto::parse_codec_pref(static_cast<std::uint8_t>(*c));
                if (const auto fps = json::get_number(obj, "fps");
                    fps.has_value() && *fps >= 15 && *fps <= 120)
                {
                    cfg.fps = static_cast<int>(*fps);
                }
                if (const auto q = json::get_number(obj, "quality");
                    q.has_value() && *q >= 40 && *q <= 100)
                {
                    cfg.quality = static_cast<int>(*q);
                }
                if (const auto br = json::get_number(obj, "bitrate"); br.has_value() && *br >= 0)
                    cfg.bitrate_kbps = static_cast<int>(*br);
                if (const auto w = json::get_number(obj, "width"); w.has_value() && *w >= 0)
                    cfg.width = static_cast<int>(*w);
                if (const auto h = json::get_number(obj, "height"); h.has_value() && *h >= 0)
                    cfg.height = static_cast<int>(*h);
                if (const auto p = json::get_number(obj, "port");
                    p.has_value() && *p >= 1024 && *p <= 65535)
                {
                    cfg.port = static_cast<std::uint16_t>(*p);
                }
                if (const auto t = json::get_bool(obj, "touch_enabled"); t.has_value())
                    cfg.touch_enabled = *t;
                if (const auto af = json::get_bool(obj, "adapt_fps"); af.has_value())
                    cfg.adapt_fps = *af;
            }
            catch (...)
            {
            }
        }

        void save_settings(const MirrorServerConfig &c)
        {
            try
            {
                const auto dir = win_config_dir();
                std::filesystem::create_directories(dir);
                std::ofstream f(dir / "settings.json", std::ios::binary | std::ios::trunc);
                if (!f)
                    return;
                f << "{\n"
                  << "  \"codec\": " << static_cast<int>(c.codec) << ",\n"
                  << "  \"fps\": " << c.fps << ",\n"
                  << "  \"quality\": " << c.quality << ",\n"
                  << "  \"bitrate\": " << c.bitrate_kbps << ",\n"
                  << "  \"width\": " << c.width << ",\n"
                  << "  \"height\": " << c.height << ",\n"
                  << "  \"port\": " << c.port << ",\n"
                  << "  \"touch_enabled\": " << (c.touch_enabled ? "true" : "false") << ",\n"
                  << "  \"adapt_fps\": " << (c.adapt_fps ? "true" : "false") << "\n"
                  << "}\n";
            }
            catch (...)
            {
            }
        }

        [[nodiscard]] auto config_json(const MirrorServerConfig &c) -> std::string
        {
            std::string out = "{";
            out += "\"codec\":" + std::to_string(static_cast<int>(c.codec));
            out += ",\"fps\":" + std::to_string(c.fps);
            out += ",\"quality\":" + std::to_string(c.quality);
            out += ",\"bitrate\":" + std::to_string(c.bitrate_kbps);
            out += ",\"width\":" + std::to_string(c.width);
            out += ",\"height\":" + std::to_string(c.height);
            out += ",\"port\":" + std::to_string(c.port);
            out += ",\"touch\":";
            out += c.touch_enabled ? "true" : "false";
            out += ",\"privacy\":";
            out += c.privacy_mode ? "true" : "false";
            out += ",\"adapt_fps\":";
            out += c.adapt_fps ? "true" : "false";
            out += "}";
            return out;
        }

        [[nodiscard]] auto state_json(const LiveState &st, std::uint16_t fallback_port)
            -> std::string
        {
            std::string out = R"({"ev":"state","running":)";
            out += st.running ? "true" : "false";
            out += R"(,"connected":)";
            out += st.connected ? "true" : "false";
            out += R"(,"client":)";
            json::append_quoted(out, st.client_name);
            out += R"(,"fps":)" + std::to_string(st.fps);
            out += R"(,"res":)";
            json::append_quoted(out, st.resolution);
            out += R"(,"codec":)";
            json::append_quoted(out, st.codec_name);
            out += R"(,"input":)";
            out += st.input_active ? "true" : "false";
            out += R"(,"port":)" + std::to_string(st.port != 0 ? st.port : fallback_port);
            out += R"(,"dropped":)" + std::to_string(st.dropped);
            out += R"(,"overflows":)" + std::to_string(st.overflows);
            out += R"(,"privacy":)";
            out += st.privacy ? "true" : "false";
            out += "}";
            return out;
        }


        auto write_all_handle(HANDLE h, const std::string &s) -> bool
        {
            std::size_t off = 0;
            while (off < s.size())
            {
                DWORD written = 0;
                const DWORD chunk = static_cast<DWORD>(
                    std::min<std::size_t>(s.size() - off, 64 * 1024));
                if (!WriteFile(h, s.data() + off, chunk, &written, nullptr) || written == 0)
                    return false;
                off += written;
            }
            return true;
        }

        auto read_line_handle(HANDLE h, std::string &pending, std::string &line) -> bool
        {
            for (;;)
            {
                const std::size_t nl = pending.find('\n');
                if (nl != std::string::npos)
                {
                    line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    return true;
                }
                char buf[4096];
                DWORD n = 0;
                if (!ReadFile(h, buf, sizeof(buf), &n, nullptr) || n == 0)
                {
                    if (!pending.empty())
                    {
                        line = std::move(pending);
                        pending.clear();
                        if (!line.empty() && line.back() == '\r')
                            line.pop_back();
                        return true;
                    }
                    return false;
                }
                pending.append(buf, n);
                if (pending.size() > 1024 * 1024)
                    pending.clear();
            }
        }

    }  // namespace

    auto run_control_mode_io(HANDLE in_h, HANDLE out_h) -> int
    {
        std::mutex out_mu;
        auto emit = [&](const std::string &line) {
            std::lock_guard<std::mutex> lock(out_mu);
            std::string out = line;
            out.push_back('\n');
            (void)write_all_handle(out_h, out);
        };

        auto emit_log = [&](const std::string &msg) {
            std::string out = R"({"ev":"log","msg":)";
            json::append_quoted(out, msg);
            out += "}";
            emit(out);
        };

        std::mutex cfg_mu;
        MirrorServerConfig cfg{};
        load_saved_settings(cfg);
        cfg.psk = read_saved_psk();
        if (cfg.psk.empty())
        {
            const std::string fresh = random_base64_psk();
            if (write_saved_psk(fresh))
            {
                cfg.psk = fresh;
                emit_log("未找到 %APPDATA%\\tethrlink\\psk，已生成 Windows 独立密钥（忽略 ~/.config/tethrlink/psk 跨平台同步文件）");
            }
        }

        MirrorServer server(cfg);
        server.set_log_fn(emit_log);

        // 发送 ready，同步初始配置与 PSK 给 qt-server 界面
        {
            std::string ready = R"({"ev":"ready","port":)" + std::to_string(cfg.port);
            ready += R"(,"psk":)";
            json::append_quoted(ready, cfg.psk);
            ready += R"(,"touch":)";
            ready += cfg.touch_enabled ? "true" : "false";
            ready += R"(,"config":)" + config_json(cfg) + "}";
            emit(ready);
        }

        std::atomic<bool> quit{false};
        std::mutex tick_mu;
        std::condition_variable tick_cv;
        std::thread ticker([&] {
            std::string last;
            while (!quit.load(std::memory_order_acquire))
            {
                std::uint16_t port = 8765;
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    port = cfg.port;
                }
                std::string snap = state_json(server.state(), port);
                if (snap != last)
                {
                    emit(snap);
                    last = std::move(snap);
                }
                std::unique_lock<std::mutex> lk(tick_mu);
                tick_cv.wait_for(lk, std::chrono::milliseconds(400),
                                 [&] { return quit.load(std::memory_order_acquire); });
            }
        });

        std::string in_pending;
        std::string line;
        while (!quit.load(std::memory_order_acquire) && read_line_handle(in_h, in_pending, line))
        {
            if (line.empty())
                continue;
            json::Value v = json::parse(line);
            const json_object_t *root =
                v.get() != nullptr ? json_value_get_object(v.get()) : nullptr;
            const auto cmd = root != nullptr ? json::get_string(root, "cmd") : std::nullopt;
            if (!cmd.has_value())
            {
                emit(R"({"ev":"reply","ok":false,"error":"缺少 cmd 字段"})");
                continue;
            }

            if (*cmd == "start")
            {
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    if (cfg.psk.empty())
                        cfg.psk = read_saved_psk();
                    // 隐私状态以服务端真实状态为准（平板可能改过、断开/停止会复位）。
                    cfg.privacy_mode = server.state().privacy;
                    server.update_config(cfg);
                }
                const std::string err = server.start_async();
                if (!err.empty())
                {
                    std::string out = R"({"ev":"reply","ok":false,"error":)";
                    json::append_quoted(out, err);
                    out += "}";
                    emit(out);
                }
                else
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    emit(R"({"ev":"reply","ok":true,"config":)" + config_json(cfg) + "}");
                }
            }
            else if (*cmd == "stop")
            {
                server.stop_sync();
                emit(R"({"ev":"reply","ok":true})");
            }
            else if (*cmd == "set")
            {
                const json_object_t *obj = json::get_object(root, "config");
                if (obj != nullptr)
                {
                    bool port_changed_while_running = false;
                    std::uint16_t next_port = 0;

                    std::string cfg_reply;
                    {
                        std::lock_guard<std::mutex> lk(cfg_mu);
                        if (const auto fps = json::get_number(obj, "fps"); fps.has_value())
                            cfg.fps = std::clamp(static_cast<int>(*fps), 15, 120);
                        if (const auto q = json::get_number(obj, "quality"); q.has_value())
                            cfg.quality = std::clamp(static_cast<int>(*q), 40, 100);
                        if (const auto br = json::get_number(obj, "bitrate"); br.has_value())
                            cfg.bitrate_kbps = std::max(0, static_cast<int>(*br));
                        if (const auto codec = json::get_number(obj, "codec"); codec.has_value())
                            cfg.codec = proto::parse_codec_pref(static_cast<std::uint8_t>(*codec));
                        if (const auto w = json::get_number(obj, "width"); w.has_value())
                        {
                            cfg.width = std::max(0, static_cast<int>(*w));
                            if (!json::has(obj, "height"))
                                cfg.height = 0;
                        }
                        if (const auto h = json::get_number(obj, "height"); h.has_value())
                        {
                            cfg.height = std::max(0, static_cast<int>(*h));
                            if (!json::has(obj, "width"))
                                cfg.width = 0;
                        }
                        if (const auto p = json::get_number(obj, "port");
                            p.has_value() && *p >= 1024 && *p <= 65535)
                        {
                            const auto np = static_cast<std::uint16_t>(*p);
                            if (np != cfg.port)
                            {
                                cfg.port = np;
                                if (server.state().running)
                                {
                                    port_changed_while_running = true;
                                    next_port = np;
                                }
                            }
                        }
                        auto touch = json::get_bool(obj, "touch");
                        if (!touch.has_value())
                            touch = json::get_bool(obj, "touch_enabled");
                        if (touch.has_value())
                            cfg.touch_enabled = *touch;
                        if (const auto af = json::get_bool(obj, "adapt_fps"); af.has_value())
                            cfg.adapt_fps = *af;
                        auto privacy = json::get_bool(obj, "privacy");
                        if (!privacy.has_value())
                            privacy = json::get_bool(obj, "privacy_mode");
                        // 没有显式下发隐私开关时，也把本地副本同步成服务端真实状态，
                        // 避免下一次 set/genpsk 用陈旧的 true 把已关闭的隐私又打开。
                        cfg.privacy_mode =
                            privacy.has_value() ? *privacy : server.state().privacy;

                        server.update_config(cfg);
                        save_settings(cfg);
                        cfg_reply = config_json(cfg);
                    }
                    if (port_changed_while_running)
                    {
                        emit_log("监听端口已记为 " + std::to_string(next_port)
                                 + "，点击「停止服务」再「启动服务」后生效");
                    }
                    emit(R"({"ev":"reply","ok":true,"config":)" + cfg_reply + "}");
                }
                else
                {
                    emit(R"({"ev":"reply","ok":true})");
                }
            }
            else if (*cmd == "genpsk")
            {
                const std::string psk = random_base64_psk();
                if (!write_saved_psk(psk))
                {
                    emit(R"({"ev":"reply","ok":false,"error":"无法写入 PSK 文件"})");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(cfg_mu);
                    cfg.psk = psk;
                    cfg.privacy_mode = server.state().privacy;
                    server.update_config(cfg);
                }
                std::string out = R"({"ev":"reply","ok":true,"psk":)";
                json::append_quoted(out, psk);
                out += "}";
                emit(out);
            }
            else if (*cmd == "quit")
            {
                server.stop_sync();
                emit(R"({"ev":"reply","ok":true})");
                quit.store(true, std::memory_order_release);
            }
            else
            {
                std::string out = R"({"ev":"reply","ok":false,"error":)";
                json::append_quoted(out, "未知命令 " + *cmd);
                out += "}";
                emit(out);
            }
        }

        quit.store(true, std::memory_order_release);
        tick_cv.notify_all();
        if (ticker.joinable())
            ticker.join();
        server.stop_sync();
        return 0;
    }



    auto run_control_relay_mode() -> int
    {
        const DWORD pid = GetCurrentProcessId();
        // 双向各一条单向命名管道：GUI→worker（-in，服务端写/worker 读）、
        // worker→GUI（-out，服务端读/worker 写）。避免单 duplex 管道上同步阻塞读写相互锁死。
        const std::wstring base = L"\\\\.\\pipe\\tethrlink-relay-" + std::to_wstring(pid);
        const std::wstring in_name = base + L"-in";
        const std::wstring out_name = base + L"-out";

        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)", SDDL_REVISION_1, &sd, nullptr)
            == FALSE)
            sd = nullptr;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        HANDLE pipe_in = CreateNamedPipeW(
            in_name.c_str(), PIPE_ACCESS_OUTBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 64 * 1024, 64 * 1024, 0,
            sd != nullptr ? &sa : nullptr);
        HANDLE pipe_out = CreateNamedPipeW(
            out_name.c_str(), PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 64 * 1024, 64 * 1024, 0,
            sd != nullptr ? &sa : nullptr);
        if (sd != nullptr)
            LocalFree(sd);
        if (pipe_in == INVALID_HANDLE_VALUE || pipe_out == INVALID_HANDLE_VALUE)
        {
            if (pipe_in != INVALID_HANDLE_VALUE)
                CloseHandle(pipe_in);
            if (pipe_out != INVALID_HANDLE_VALUE)
                CloseHandle(pipe_out);
            return run_control_mode();
        }

        bool service_ok = false;
        HANDLE svc = CreateFileW(L"\\\\.\\pipe\\TethrLinkServiceV1", GENERIC_READ | GENERIC_WRITE,
                                 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (svc != INVALID_HANDLE_VALUE)
        {
            const std::string req =
                "SPAWN_CONTROL_WORKER " + std::string(in_name.begin(), in_name.end()) + "\n";
            DWORD written = 0;
            DWORD got = 0;
            char reply[128]{};
            if (WriteFile(svc, req.data(), static_cast<DWORD>(req.size()), &written, nullptr)
                && written == req.size()
                && ReadFile(svc, reply, static_cast<DWORD>(sizeof(reply) - 1), &got, nullptr))
                service_ok = std::string_view(reply, got).starts_with("OK");
            CloseHandle(svc);
        }
        if (!service_ok)
        {
            // 服务未安装/未运行：退回本进程直接跑（普通权限，仅旧行为兼容）。
            CloseHandle(pipe_in);
            CloseHandle(pipe_out);
            return run_control_mode();
        }

        // 服务端已同步拉起 worker，worker 会依次连接 -in（读）与 -out（写）两条管道。
        const BOOL c_in = ConnectNamedPipe(pipe_in, nullptr);
        const DWORD err_in = c_in ? 0u : GetLastError();
        const BOOL c_out = (c_in || err_in == ERROR_PIPE_CONNECTED)
                         ? ConnectNamedPipe(pipe_out, nullptr)
                         : FALSE;
        const DWORD err_out = c_out ? 0u : GetLastError();
        const bool ok = (c_in || err_in == ERROR_PIPE_CONNECTED)
                     && (c_out || err_out == ERROR_PIPE_CONNECTED);

        if (!ok)
        {
            CloseHandle(pipe_in);
            CloseHandle(pipe_out);
            return run_control_mode();
        }

        HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
        HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hin == nullptr || hin == INVALID_HANDLE_VALUE || hout == nullptr
            || hout == INVALID_HANDLE_VALUE)
        {
            CloseHandle(pipe_in);
            CloseHandle(pipe_out);
            return run_control_mode();
        }

        // GUI stdin → -in 管道（worker 主线程读）
        std::thread([pipe_in, hin] {
            char buf[4096];
            for (;;)
            {
                DWORD n = 0;
                if (!ReadFile(hin, buf, sizeof(buf), &n, nullptr) || n == 0)
                    break;
                DWORD off = 0;
                while (off < n)
                {
                    DWORD written = 0;
                    if (!WriteFile(pipe_in, buf + off, n - off, &written, nullptr) || written == 0)
                    {
                        CloseHandle(pipe_in);
                        return;
                    }
                    off += written;
                }
            }
            // GUI 关闭/退出：关闭 -in 让 worker 读到 EOF 后自行收尾退出。
            CloseHandle(pipe_in);
        }).detach();

        // -out 管道（worker 输出）→ GUI stdout
        char buf[8192];
        for (;;)
        {
            DWORD n = 0;
            if (!ReadFile(pipe_out, buf, sizeof(buf), &n, nullptr) || n == 0)
                break;
            DWORD off = 0;
            while (off < n)
            {
                DWORD written = 0;
                if (!WriteFile(hout, buf + off, n - off, &written, nullptr) || written == 0)
                {
                    off = n;
                    break;
                }
                off += written;
            }
            if (off < n)
                break;
        }
        CloseHandle(pipe_out);
        return 0;
    }

    auto run_control_pipe_worker(const std::wstring &pipe_name) -> int
    {
        std::wstring in_name = pipe_name;
        const std::wstring suffix = L"-in";
        std::wstring out_name;
        if (in_name.size() > suffix.size()
            && in_name.compare(in_name.size() - suffix.size(), suffix.size(), suffix) == 0)
            out_name = in_name.substr(0, in_name.size() - suffix.size()) + L"-out";
        else
            out_name = in_name + L"-out";

        HANDLE h_in = INVALID_HANDLE_VALUE;
        HANDLE h_out = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < 60; ++attempt)
        {
            if (h_in == INVALID_HANDLE_VALUE)
                h_in = CreateFileW(in_name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0,
                                   nullptr);
            if (h_in != INVALID_HANDLE_VALUE && h_out == INVALID_HANDLE_VALUE)
                h_out = CreateFileW(out_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                                    nullptr);
            if (h_in != INVALID_HANDLE_VALUE && h_out != INVALID_HANDLE_VALUE)
                break;
            Sleep(50);
        }
        if (h_in == INVALID_HANDLE_VALUE || h_out == INVALID_HANDLE_VALUE)
        {
            if (h_in != INVALID_HANDLE_VALUE)
                CloseHandle(h_in);
            if (h_out != INVALID_HANDLE_VALUE)
                CloseHandle(h_out);
            return 1;
        }
        DWORD mode = PIPE_READMODE_BYTE;
        (void)SetNamedPipeHandleState(h_in, &mode, nullptr, nullptr);
        const int rc = run_control_mode_io(h_in, h_out);
        CloseHandle(h_in);
        CloseHandle(h_out);
        return rc;
    }

    auto run_control_mode() -> int
    {
        return run_control_mode_io(GetStdHandle(STD_INPUT_HANDLE),
                                   GetStdHandle(STD_OUTPUT_HANDLE));
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
