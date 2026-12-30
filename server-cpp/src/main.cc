#include <gio/gio.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "Result.hh"
#include "app/control_main.hh"
#include "app/probe_main.hh"
#include "app/services.hh"
#include "core/capture_encoder.hh"
#include "core/safe_print.hh"

namespace
{

    constexpr std::string_view kService = "org.gnome.Mutter.DisplayConfig";
    constexpr std::string_view kPath = "/org/gnome/Mutter/DisplayConfig";
    constexpr std::string_view kIface = "org.gnome.Mutter.DisplayConfig";

    /**
 * GVariant 是引用计数对象。C API 里每次 g_variant_get_* 都可能返回
 * 一个新的引用，漏 unref 就是内存泄漏。用一个极简的 RAII 包住，
 * 让所有权在作用域结束时自动归还 —— 但不引入 shared_ptr 的原子开销。
 */
    struct VariantUnref
    {
        void operator()(GVariant *v) const noexcept
        {
            if (v != nullptr)
                g_variant_unref(v);
        }
    };
    using VariantPtr = std::unique_ptr<GVariant, VariantUnref>;

    /**
 * 错误用 pse::Result 表达，而不是 exceptions —— 与项目既有约定一致：
 * 「错误是值，不是控制流」。失败时带上人能读懂的原因。
 */
    using Result = pse::Result<VariantPtr, std::string>;

    /** 取 D-Bus 连接。失败时返回具体原因（连不上 / 没有会话总线）。 */
    [[nodiscard]] auto session_bus() -> pse::Result<GDBusConnection *, std::string>
    {
        GError *err = nullptr;
        GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (conn == nullptr)
        {
            std::string why = "连不上会话总线";
            if (err != nullptr)
            {
                why += "：";
                why += err->message;
                g_error_free(err);
            }
            return pse::err(why);
        }
        // 注意：g_bus_get_sync 返回的连接是单例，do NOT unref 后仍复用；
        // 生产代码在进程生命周期内一直持有，这里也一样。
        return pse::ok(conn);
    }

    /** 调用 GetCurrentState，返回 (serial, monitors, logical, props)。 */
    [[nodiscard]] auto get_current_state(GDBusConnection *conn) -> Result
    {
        GError *err = nullptr;
        VariantPtr reply{g_dbus_connection_call_sync(conn, kService.data(), kPath.data(),
                                                     kIface.data(), "GetCurrentState",
                                                     nullptr,  // 无参数
                                                     nullptr,  // 返回类型交由 GDBus 推断
                                                     G_DBUS_CALL_FLAGS_NONE,
                                                     -1,  // 默认超时
                                                     nullptr, &err)};

        if (reply == nullptr)
        {
            std::string why = "调用 GetCurrentState 失败";
            if (err != nullptr)
            {
                why += "：";
                why += err->message;
                g_error_free(err);
            }
            return pse::err(why);
        }
        return pse::ok(std::move(reply));
    }

    /**
 * 打印一台物理显示器。缺字段就跳过那一行，不中断整轮遍历 ——
 * 排障工具的价值是"尽量多报"，不是遇到第一个异常就停。
 */
    void print_monitor(GVariant *mon)
    {
        // 结构：( (ssss) a(siiddada{sv}) a{sv} )
        GVariant *meta = nullptr;
        GVariant *modes = nullptr;
        GVariant *props = nullptr;
        g_variant_get(mon, "(@(ssss)@a(siiddada{sv})@a{sv})", &meta, &modes, &props);

        VariantPtr m_guard{meta};
        VariantPtr modes_guard{modes};
        VariantPtr props_guard{props};

        const char *connector = nullptr;
        const char *vendor = nullptr;
        const char *product = nullptr;
        const char *serial = nullptr;
        g_variant_get(meta, "(&s&s&s&s)", &connector, &vendor, &product, &serial);

        const gsize n = g_variant_n_children(modes);
        std::println("\n  {}  {} {}（{} 个模式）",
                     connector != nullptr ? connector : "<无连接器名>",
                     vendor != nullptr ? vendor : "", product != nullptr ? product : "",
                     static_cast<std::uint64_t>(n));

        for (gsize i = 0; i < n; ++i)
        {
            GVariant *raw = g_variant_get_child_value(modes, i);
            VariantPtr guard{raw};

            const char *id = nullptr;
            std::int32_t w = 0;
            std::int32_t h = 0;
            double hz = 0.0;
            double pref_scale = 0.0;
            GVariant *scales = nullptr;
            GVariant *mprops = nullptr;
            g_variant_get(raw, "(&siidd@ad@a{sv})", &id, &w, &h, &hz, &pref_scale, &scales,
                          &mprops);

            VariantPtr scales_guard{scales};
            VariantPtr mprops_guard{mprops};

            // 只列 90Hz 以上的，验证我们关心的挡位都在
            if (hz >= 90.0)
            {
                std::println("      {:<26} {:>4}x{:<4} {:>8.3} Hz", id != nullptr ? id : "?", w, h,
                             hz);
            }
        }
    }

    /** 打印一个逻辑显示器（当前生效的布局）。 */
    void print_logical(GVariant *logical)
    {
        // 结构：(iiduba(ssss)a{sv})
        std::int32_t x = 0;
        std::int32_t y = 0;
        double scale = 1.0;
        std::uint32_t transform = 0;
        gboolean primary = FALSE;
        GVariant *mons = nullptr;
        GVariant *props = nullptr;
        g_variant_get(logical, "(iidub@a(ssss)@a{sv})", &x, &y, &scale, &transform, &primary, &mons,
                      &props);

        VariantPtr mons_guard{mons};
        VariantPtr props_guard{props};

        std::vector<std::string> names;
        const gsize n = g_variant_n_children(mons);
        for (gsize i = 0; i < n; ++i)
        {
            GVariant *raw = g_variant_get_child_value(mons, i);
            VariantPtr guard{raw};
            const char *connector = nullptr;
            g_variant_get(raw, "(&s&s&s&s)", &connector, nullptr, nullptr, nullptr);
            if (connector != nullptr)
                names.emplace_back(connector);
        }

        std::print("  @({},{}) scale={} primary={} -> [", x, y, scale,
                   primary != FALSE ? "true" : "false");
        for (std::size_t i = 0; i < names.size(); ++i)
            std::print("{}{}", i == 0 ? "" : ", ", names[i]);
        std::println("]");
    }

    /**
 * 阶段 0 验证本体。抽成函数是因为 main 现在是子命令路由。
 * 退出码分层，方便脚本判断卡在哪一步：
 * 2 = 连不上会话总线
 * 3 = D-Bus 调用失败
 */
    auto run_dbus_probe() -> int
    {
        const auto conn_result = session_bus();
        if (!conn_result.is_ok())
        {
            std::println("✘ {}", conn_result.error());
            std::println("  可能没有可用的 D-Bus 会话（无 X 转发、DISPLAY 未设）");
            return 2;
        }
        GDBusConnection *conn = *conn_result;
        std::println("已连接会话总线");

        const auto state_result = get_current_state(conn);
        if (!state_result.is_ok())
        {
            std::println("✘ {}", state_result.error());
            std::println("  可能 mutter 版本不支持该接口，或不在 GNOME 会话里");
            return 3;
        }
        GVariant *state = state_result->get();

        const char *type = g_variant_get_type_string(state);
        std::println("返回类型：{}", type);

        // 顶层结构 (u a(..) a(..) a{sv})
        std::uint32_t serial = 0;
        GVariant *monitors = nullptr;
        GVariant *logical = nullptr;
        GVariant *props = nullptr;
        g_variant_get(state, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})@a{sv})",
                      &serial, &monitors, &logical, &props);

        VariantPtr monitors_guard{monitors};
        VariantPtr logical_guard{logical};
        VariantPtr props_guard{props};

        std::println("serial={}", serial);

        const gsize n_mon = g_variant_n_children(monitors);
        const gsize n_log = g_variant_n_children(logical);
        std::println("\n物理显示器 {} 个：", static_cast<std::uint64_t>(n_mon));
        for (gsize i = 0; i < n_mon; ++i)
        {
            GVariant *raw = g_variant_get_child_value(monitors, i);
            VariantPtr guard{raw};
            print_monitor(raw);
        }

        std::println("\n逻辑显示器 {} 个：", static_cast<std::uint64_t>(n_log));
        for (gsize i = 0; i < n_log; ++i)
        {
            GVariant *raw = g_variant_get_child_value(logical, i);
            VariantPtr guard{raw};
            print_logical(raw);
        }

        std::println("\n✔ C++ 可以直连 mutter —— 迁移路线成立");
        return 0;
    }

    /**
 * 解析 `--port N`。没给就返回默认值。
 * 手写而不是上 getopt：只有一个可选参数，getopt 的全局状态
 * （optind/opterr）反而是个负担。
 */
    auto parse_port(int argc, char **argv, std::uint16_t fallback) -> std::uint16_t
    {
        for (int i = 2; i + 1 < argc; ++i)
        {
            if (std::strcmp(argv[i], "--port") == 0)
            {
                char *end = nullptr;
                const long v = std::strtol(argv[i + 1], &end, 10);
                if (end != argv[i + 1] && v > 0 && v <= 65535)
                    return static_cast<std::uint16_t>(v);
                tethrlink::println_stderr( "端口不合法：{}（需要 1..65535）", argv[i + 1]);
                return 0;  // 0 当作"解析失败"，由调用方报错退出
            }
        }
        return fallback;
    }

    auto print_usage(std::string_view prog) -> void
    {
        /**
     * 用**命名参数** `{0}` 而不是把 prog 重复七遍。
     * printf 版本里每个 `%.*s` 都要配一对 `static_cast<int>(prog.size()),
     * prog.data()`，六行帮助文本写了十四行实参，而且中间还夹了一句
     * "probe 的占位：这一行不接参数，但 %.*s 需要一对实参" —— 那是
     * 数错占位符的表现。命名参数直接消灭这一整类错误。
     */
        std::println("用法：\n"
                     "  {0}                     阶段 0 验证：读 mutter 显示器配置\n"
                     "  {0} control             控制通道：stdin/stdout 收发 JSON（GUI 用）\n"
                     "  {0} probe               环境探测：显示 / 码率 / 编码器实跑验证\n"
                     "  {0} clipboard [--port N]  剪贴板通道（默认 {1}）\n"
                     "  {0} audio     [--port N]  音频通道（默认 {2}）\n"
                     "  {0} speedtest [--port N]  测速端点（默认 {3}）",
                     prog, tethrlink::app::kDefaultClipboardPort, tethrlink::app::kDefaultAudioPort,
                     tethrlink::app::kDefaultSpeedtestPort);
    }

}  // namespace

auto main(int argc, char **argv) -> int
{
    namespace app = tethrlink::app;

#ifndef TETHRLINK_VERSION
#define TETHRLINK_VERSION "0.0.0"
#endif
    if (argc >= 2
        && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-v") == 0))
    {
        std::println("TethrLink Core {}", TETHRLINK_VERSION);
        return 0;
    }

    if (argc <= 1)
        return run_dbus_probe();

    const std::string_view cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help")
    {
        print_usage(argv[0]);
        return 0;
    }

    if (cmd == "control")
        return app::run_control_service();
    if (cmd == "_select-encoder")
    {
        if (argc < 8)
            return 64;
        const int width = std::atoi(argv[2]);
        const int height = std::atoi(argv[3]);
        tethrlink::enc::EncoderConfig cfg;
        cfg.bitrate_kbps = std::atoi(argv[4]);
        cfg.gop_length = std::atoi(argv[5]);
        cfg.low_latency = std::atoi(argv[6]) != 0;
        cfg.rate_control = argv[7];
        const auto spec = tethrlink::capture::select_encoder_in_process(cfg, width, height);
        if (!spec.has_value())
            return 2;
        std::println("ELEMENT\t{}", spec->element);
        std::println("HW\t{}", spec->is_hardware ? 1 : 0);
        std::println("RC\t{}", spec->rate_control);
        for (const auto &[k, v] : spec->props)
            std::println("PROP\t{}\t{}", k, v);
        return 0;
    }
    if (cmd == "probe")
        return app::run_probe();
    if (cmd == "clipboard")
    {
        const auto port = parse_port(argc, argv, app::kDefaultClipboardPort);
        if (port == 0)
            return 64;  // EX_USAGE
        return app::run_clipboard_service(port);
    }
    if (cmd == "audio")
    {
        const auto port = parse_port(argc, argv, app::kDefaultAudioPort);
        if (port == 0)
            return 64;
        return app::run_audio_service(port);
    }
    if (cmd == "speedtest")
    {
        const auto port = parse_port(argc, argv, app::kDefaultSpeedtestPort);
        if (port == 0)
            return 64;
        return app::run_speedtest_service(port);
    }

    tethrlink::println_stderr( "未知子命令：{}\n", cmd);
    print_usage(argv[0]);
    return 64;
}
