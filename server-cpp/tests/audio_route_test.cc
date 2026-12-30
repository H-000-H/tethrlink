// 声音路由器的命令序列测试。
//
// 这里不碰真实音频：`AudioMuteIo` 是可注入的，所以用一个**假执行器**
// 记住每次调用的 argv，再断言"该下发的命令确实下发了"。
//
// 为什么值得测：这条链是"客户端开关看起来无效"的高发区 ——
//   1. 建虚拟声卡必须 `load-module module-null-sink`；
//   2. 建完必须 `set-default-sink`（否则电脑照样从音箱出声）；
//   3. 建完必须解静音 / 拉音量（否则平板也听不到，症状比"电脑响"更难查）；
//   4. 切回"两边出声"必须 `unload-module` 并把默认输出切回去
//      （否则用户退出后整机没声音）。
//
// 这四步任意一步漏掉，从日志上都只表现成"某处没声音"，很难靠肉眼发现。
#include <cstdio>
#include <optional>
#include <print>
#include <string>
#include <vector>

#include "core/audio_mute.hh"

namespace
{

    using tethrlink::core::AudioMuteIo;
    using tethrlink::core::AudioRouter;
    using tethrlink::core::kAudioRouteBoth;
    using tethrlink::core::kAudioRoutePhoneOnly;
    using tethrlink::core::kNullSinkName;

    int failures = 0;

    void check(bool cond, const char *what)
    {
        if (!cond)
        {
            std::println("  ✘ {}", what);
            ++failures;
        }
        else
        {
            std::println("  ✔ {}", what);
        }
    }

    // 假执行器。sinks 决定 `pactl list short sinks` 的输出，
    // calls 记录所有下发过的 argv（便于断言顺序与参数）。
    struct FakeIo
    {
        std::vector<std::vector<std::string>> calls;
        std::string sinks = "59\talsa_output.pci-0000_00_1f.3.analog-stereo\tPipeWire\n";
        std::string modules = "31\tmodule-null-sink\tsink_name=tethrlink_remote\n";
        std::string default_sink = "alsa_output.pci-0000_00_1f.3.analog-stereo";
        std::string volume = "Volume: front-left: 65536 / 100% / 0.00 dB";

        auto find(std::string_view needle) const -> bool
        {
            for (const auto &argv : calls)
            {
                for (const auto &arg : argv)
                    if (arg.find(needle) != std::string::npos)
                        return true;
            }
            return false;
        }

        auto count(std::string_view first, std::string_view second) const -> int
        {
            int n = 0;
            for (const auto &argv : calls)
                if (argv.size() >= 2 && argv[0] == first && argv[1] == second)
                    ++n;
            return n;
        }

        auto io() -> AudioMuteIo
        {
            AudioMuteIo out;
            out.has_tool = [](std::string_view) { return true; };
            out.run = [this](const std::vector<std::string> &argv) -> std::optional<std::string> {
                calls.push_back(argv);
                if (argv.size() >= 3 && argv[0] == "pactl" && argv[1] == "list"
                    && argv[2] == "short")
                {
                    if (argv.size() >= 4 && argv[3] == "sinks")
                        return sinks;
                    if (argv.size() >= 4 && argv[3] == "modules")
                        return modules;
                }
                if (argv.size() >= 2 && argv[0] == "pactl")
                {
                    if (argv[1] == "get-default-sink")
                        return default_sink;
                    if (argv[1] == "load-module")
                        return std::string("77");
                    if (argv[1] == "get-sink-volume")
                        return volume;
                }
                return std::string{};
            };
            return out;
        }
    };

    void test_phone_only_creates_and_switches()
    {
        std::puts("== 只有手机有声：建虚拟声卡 + 切默认输出 ==");
        FakeIo fake;
        AudioRouter router{fake.io()};
        check(router.apply(kAudioRoutePhoneOnly), "apply 成功");

        check(fake.count("pactl", "load-module") == 1, "下发 load-module");
        check(fake.count("pactl", "set-default-sink") == 1, "下发 set-default-sink");
        check(fake.find("sink_name=tethrlink_remote"), "sink 名与采集端一致");
        check(fake.count("pactl", "set-sink-mute") == 1, "解除静音（否则采到全 0）");
        check(router.null_sink_active(), "内部状态：虚拟声卡已生效");
        check(router.capture_target() == std::string{kNullSinkName}, "采集目标指向虚拟声卡");
        check(router.mode() == kAudioRoutePhoneOnly, "模式记录正确");
    }

    void test_reuse_existing_sink()
    {
        std::puts("== 已存在同名声卡：复用，不重复 load ==");
        FakeIo fake;
        fake.sinks += "1583\ttethrlink_remote\tPipeWire\n";
        AudioRouter router{fake.io()};
        check(router.apply(kAudioRoutePhoneOnly), "apply 成功");
        check(fake.count("pactl", "load-module") == 0,
              "不再 load（重复会建出两张同名 sink → 永远静音）");
        check(fake.count("pactl", "set-default-sink") == 1, "仍然切默认输出");
    }

    void test_both_restores_default()
    {
        std::puts("== 两边出声：卸载模块并把默认输出切回去 ==");
        FakeIo fake;
        AudioRouter router{fake.io()};
        check(router.apply(kAudioRoutePhoneOnly), "先切到只有手机");
        // 模拟此时声卡列表里有虚拟声卡（真实环境里也一样）
        fake.sinks += "1583\ttethrlink_remote\tPipeWire\n";
        check(router.apply(kAudioRouteBoth), "再切回两边");
        check(fake.count("pactl", "unload-module") == 1, "下发 unload-module");

        bool switched_back = false;
        for (const auto &argv : fake.calls)
        {
            if (argv.size() >= 3 && argv[0] == "pactl" && argv[1] == "set-default-sink"
                && argv[2] == "alsa_output.pci-0000_00_1f.3.analog-stereo")
            {
                switched_back = true;
            }
        }
        check(switched_back, "默认输出切回真实声卡");
        check(!router.null_sink_active(), "内部状态：虚拟声卡已拆除");
        check(router.capture_target().empty(), "采集目标回到默认 sink");
    }

    void test_restore_is_idempotent()
    {
        std::puts("== restore 幂等（Guard 与显式收尾都会调） ==");
        FakeIo fake;
        AudioRouter router{fake.io()};
        (void)router.apply(kAudioRoutePhoneOnly);
        router.restore();
        const auto before = fake.calls.size();
        router.restore();
        check(fake.calls.size() == before, "第二次 restore 不再下发命令");
        check(!router.null_sink_active(), "状态已清空");
    }

    void test_load_failure_is_reported()
    {
        std::puts("== load-module 失败要说清原因 ==");
        FakeIo fake;
        AudioMuteIo io = fake.io();
        auto run = io.run;
        io.run = [run, &fake](const std::vector<std::string> &argv) {
            if (argv.size() >= 2 && argv[0] == "pactl" && argv[1] == "load-module")
                return std::optional<std::string>{};
            return run(argv);
        };
        AudioRouter router{io};
        check(!router.apply(kAudioRoutePhoneOnly), "apply 返回失败");
        check(!router.last_error().empty(), "有可读的失败原因（不是静默）");
        check(!router.null_sink_active(), "不会误以为已经生效");
    }

}  // namespace

auto main() -> int
{
    test_phone_only_creates_and_switches();
    test_reuse_existing_sink();
    test_both_restores_default();
    test_restore_is_idempotent();
    test_load_failure_is_reported();

    if (failures != 0)
    {
        std::println("\n{} 项失败", failures);
        return 1;
    }
    std::println("\n全部通过");
    return 0;
}
