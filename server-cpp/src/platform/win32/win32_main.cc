#ifdef _WIN32

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
// clang-format on

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

#include "platform/win32/win32_autostart.hh"
#include "platform/win32/win32_control.hh"
#include "platform/win32/win32_server.hh"

#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif

namespace
{
    tethrlink::win32::MirrorServer *g_server = nullptr;

    BOOL WINAPI on_console_ctrl(DWORD ctrl_type)
    {
        if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT
            || ctrl_type == CTRL_CLOSE_EVENT)
        {
            if (g_server != nullptr)
                g_server->request_stop();
            return TRUE;
        }
        return FALSE;
    }

    void print_usage(const char *prog)
    {
        std::println("用法: {} [选项]", prog);
        std::println("  --port=8765          TCP/UDP 服务端口（默认 8765）");
        std::println("  --monitor=0          被镜像显示器索引（默认 0 主屏）");
        std::println("  --width=W --height=H 输出编码分辨率（默认 0 跟随主屏原生分辨率）");
        std::println("  --fps=60             帧率上限（默认 60）");
        std::println("  --bitrate=KBPS       初始码率 kbps（默认按分辨率自动推导）");
        std::println("  --codec=h264|h265    首选编码器（默认 h264）");
        std::println("  --psk=SECRET         共享密钥（至少 16 字节，亦可设 TETHRLINK_PSK）");
        std::println("  --no-udp             关闭 UDP 直推，强制走 TCP");
        std::println(
            "  --install-autostart  安装开机自启动（系统服务，锁屏/登录界面可运行并输入密码）");
        std::println("  --uninstall-autostart 卸载开机自启动");
        std::println("  --autostart-status   查看开机自启动状态");
        std::println("  --screen-off         只关闭内屏背光并保持服务在线（不会让主机睡眠）");
        std::println("  --screen-on          恢复由 --screen-off 保存的屏幕亮度");
    }

}  // namespace

int main(int argc, char **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    (void)std::setvbuf(stdout, nullptr, _IONBF, 0);
    (void)std::setvbuf(stderr, nullptr, _IONBF, 0);

    if (argc >= 2)
    {
        const std::string_view a1(argv[1]);
        if (a1 == "--version" || a1 == "-v")
        {
            std::println("TethrLink Core {}", TETHRLINK_VERSION);
            return 0;
        }
        if (a1 == "--service")
            return tethrlink::win32::service_run();
        if (a1 == "--install-autostart")
            return tethrlink::win32::autostart_install();
        if (a1 == "--uninstall-autostart")
            return tethrlink::win32::autostart_uninstall();
        if (a1 == "--autostart-status")
            return tethrlink::win32::autostart_status();
        if (a1 == "--screen-off")
            return tethrlink::win32::screen_off();
        if (a1 == "--screen-on")
            return tethrlink::win32::screen_on();
        if (a1 == "--autostart-install-elevated")
            return tethrlink::win32::autostart_install_elevated(false);
        if (a1 == "--autostart-uninstall-elevated")
            return tethrlink::win32::autostart_install_elevated(true);
    }

    // 启用 Per-Monitor-V2 DPI 感知：确保 DXGI 坐标、SendInput、InjectTouchInput 全按物理像素对齐
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // 将 Windows 系统时钟粒度收紧到 1ms（Sunshine/OBS 标配）
    (void)timeBeginPeriod(1);

    if (argc >= 2 && std::string_view(argv[1]) == "control")
    {
        // GUI 侧控制后端：优先通过系统服务在活动会话 Default 桌面以 SYSTEM 身份启动 worker，
        // 本进程仅做 stdin/stdout 与命名管道的中继（解决 UIPI 高权限窗口输入与锁屏/UAC 会话保持）。
        const int rc = tethrlink::win32::run_control_relay_mode();
        (void)timeEndPeriod(1);
        return rc;
    }
    if (argc >= 2 && std::string_view(argv[1]).starts_with("--control-pipe="))
    {
        const std::string_view p = std::string_view(argv[1]).substr(15);
        const std::wstring wide(p.begin(), p.end());
        const int rc = tethrlink::win32::run_control_pipe_worker(wide);
        (void)timeEndPeriod(1);
        return rc;
    }

    tethrlink::win32::MirrorServerConfig cfg{};
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h")
        {
            print_usage(argv[0]);
            (void)timeEndPeriod(1);
            return 0;
        }
        if (arg == "--no-udp")
        {
            cfg.enable_udp = false;
        }
        else if (arg == "--autostart" || arg == "--service-child")
        {
            // 由开机自启动 / 系统服务拉起时附带，无额外语义。
        }
        else if (arg.starts_with("--port="))
        {
            cfg.port = static_cast<std::uint16_t>(std::atoi(arg.substr(7).data()));
        }
        else if (arg.starts_with("--monitor="))
        {
            cfg.monitor_index = std::atoi(arg.substr(10).data());
        }
        else if (arg.starts_with("--width="))
        {
            cfg.width = std::atoi(arg.substr(8).data());
        }
        else if (arg.starts_with("--height="))
        {
            cfg.height = std::atoi(arg.substr(9).data());
        }
        else if (arg.starts_with("--fps="))
        {
            cfg.fps = std::atoi(arg.substr(6).data());
        }
        else if (arg.starts_with("--bitrate="))
        {
            cfg.bitrate_kbps = std::atoi(arg.substr(10).data());
        }
        else if (arg.starts_with("--codec="))
        {
            const auto v = arg.substr(8);
            if (v == "h265" || v == "hevc")
                cfg.codec = tethrlink::proto::CodecPref::H265;
            else
                cfg.codec = tethrlink::proto::CodecPref::H264;
        }
        else if (arg.starts_with("--psk="))
        {
            cfg.psk = std::string(arg.substr(6));
        }
    }

    tethrlink::win32::MirrorServer server(cfg);
    g_server = &server;
    (void)SetConsoleCtrlHandler(on_console_ctrl, TRUE);

    const int rc = server.run();
    g_server = nullptr;
    (void)timeEndPeriod(1);
    return rc;
}  // namespace int main(intargc,char**argv)

#endif  // _WIN32
