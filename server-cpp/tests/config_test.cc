// config 解析的语义测试。
//
// 这里测的不是"能不能读出来"，而是几条**回退不变式**：
//
//   - 缺失 / 损坏的 settings 产出的配置必须与全新安装完全一致，
//     不能是某个"看起来也合理"的第三值；
//   - 非法帧率必须回退默认，而不是夹到最近的合法挡位 ——
//     夹值会让界面显示与实际生效变成两个数；
//   - 手改坏一个字段不能影响其它字段；
//   - 编码枚举与 settings 字符串的互转必须严格互逆。
//
// 最后一条尤其重要：不互逆的症状是"存 h265、读回 h264"，两边都合法，
// 从日志里完全看不出错在哪。
#include <cstdio>
#include <print>
#include <string>

#include "core/config.hh"
#include "core/settings.hh"

namespace
{

    using tethrlink::config::ServerConfig;
    using tethrlink::proto::CodecPref;
    using tethrlink::settings::RawSettings;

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

    // 用临时文件造 RawSettings，因为 RawSettings 只有从文件读的入口。
    auto settings_from(const std::string &json) -> RawSettings
    {
        const std::string path = "/tmp/tl_config_test_settings.json";
        if (std::FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fwrite(json.data(), 1, json.size(), f);
            std::fclose(f);
        }
        return RawSettings::load_from(path);
    }

    void test_defaults()
    {
        std::println("[默认值]");
        ServerConfig cfg;
        check(cfg.fps == 60, "默认帧率 60");
        check(cfg.codec == CodecPref::H264, "默认编码 H.264");
        check(cfg.port == 51137, "默认端口 51137");
        check(cfg.touch_enabled,
              "默认开启输入（原先默认关闭的理由是「能力转移必须显式开启」，"
              "但实测代价是：input_negotiated = wants_input && touch_enabled 静默为假，"
              "桥根本不建输入会话，表现为「连得上、画面正常、点了没反应」，"
              "日志里一句都没有。要关的用户请显式写 \"touch_enabled\": false）");
        check(!cfg.privacy_mode, "默认不关屏");
    }

    void test_empty_settings()
    {
        std::println("[空 settings 等于全新安装]");
        ServerConfig cfg;
        tethrlink::config::apply_settings(settings_from("{}"), cfg);
        check(cfg.fps == 60, "空文件不改帧率");
        check(cfg.codec == CodecPref::H264, "空文件不改编码");
    }

    void test_bad_fps_falls_back()
    {
        std::println("[非法帧率回退而非夹值]");
        ServerConfig cfg;
        tethrlink::config::apply_settings(settings_from(R"({"fps": 45})"), cfg);
        // 45 不在 {30,60,90,120,144} 里。夹到最近会变成 30 或 60，
        // 那会让界面显示的挡位和实际生效的对不上。
        check(cfg.fps == 60, "45 回退到默认 60，不是夹到 30/60");

        ServerConfig cfg2;
        tethrlink::config::apply_settings(settings_from(R"({"fps": 0})"), cfg2);
        check(cfg2.fps == 60, "0 回退到默认");

        ServerConfig cfg3;
        tethrlink::config::apply_settings(settings_from(R"({"fps": "90"})"), cfg3);
        check(cfg3.fps == 60, "字符串 \"90\" 不算数字，回退默认");
    }

    void test_valid_fps_applied()
    {
        std::println("[合法帧率生效]");
        for (const int fps : {30, 60, 90, 120, 144})
        {
            ServerConfig cfg;
            tethrlink::config::apply_settings(
                settings_from(R"({"fps": )" + std::to_string(fps) + "}"), cfg);
            check(cfg.fps == fps, ("帧率 " + std::to_string(fps) + " 生效").c_str());
        }
    }

    void test_one_bad_field_does_not_pollute()
    {
        std::println("[单字段损坏不影响其它字段]");
        ServerConfig cfg;
        // fps 非法，但 codec 与 touch 合法，后两者必须照常生效。
        tethrlink::config::apply_settings(
            settings_from(R"({"fps": 47, "codec": "jpeg", "touch_enabled": false})"), cfg);
        check(cfg.fps == 60, "fps 非法回退");
        check(cfg.codec == CodecPref::Jpeg, "codec 仍然生效");
        check(!cfg.touch_enabled, "touch 仍然生效");
    }

    void test_touch_strict_bool()
    {
        std::println("[touch 必须是真布尔]");
        ServerConfig cfg;
        // 字符串 "false" 的真值为真。宽松解析会把用户手改的"关掉"读成"开启"，
        // 而远程控制开不开是这个项目里最不能误判的配置。
        //
        // ★ 默认值改成 true 之后这条的**意义变了但更要紧**：以前默认 false，
        //   读不出来正好也是 false，"看起来生效了"；现在读不出来就是开启，
        //   用户以为关掉了、触摸还在往机器上送。所以字符串形态必须按字面值
        //   解析成 false。
        tethrlink::config::apply_settings(settings_from(R"({"touch_enabled": "false"})"), cfg);
        check(!cfg.touch_enabled, "字符串 \"false\" 必须真的关掉（不是回退默认）");

        // 反过来：字符串 "true" 也认。
        ServerConfig cfg2;
        cfg2.touch_enabled = false;  // 先拨到 false，确认下面这行把它翻回来
        tethrlink::config::apply_settings(settings_from(R"({"touch_enabled": "true"})"), cfg2);
        check(cfg2.touch_enabled, "字符串 \"true\" 认作开启");

        // 真正缺这一项时，走默认值（现在是 true）。
        ServerConfig cfg3;
        tethrlink::config::apply_settings(settings_from(R"({"fps": 60})"), cfg3);
        check(cfg3.touch_enabled, "缺失时走默认 true");

        // 认不出来的字符串不能猜：回退默认。
        ServerConfig cfg4;
        cfg4.touch_enabled = false;
        tethrlink::config::apply_settings(settings_from(R"({"touch_enabled": "off"})"), cfg4);
        check(cfg4.touch_enabled, "\"off\" 这种不认识的值回退默认，不猜");
    }

    void test_codec_roundtrip()
    {
        std::println("[编码枚举与字符串互逆]");
        // jpeg 与 h264 必须各自往返一致；h265 视本机探测结果，但往返本身
        // 仍然要成立（写下去什么、读回来什么，在合法前提下一致）。
        for (const auto codec : {CodecPref::H264, CodecPref::H265, CodecPref::Jpeg})
        {
            const auto word = tethrlink::config::codec_setting_value(codec);
            ServerConfig cfg;
            tethrlink::config::apply_settings(
                settings_from(R"({"codec": ")" + std::string(word) + "\"}"), cfg);
            // h265 在没有 HEVC 的机器上会被降级，所以只在 jpeg/h264 上强校验。
            if (codec != CodecPref::H265)
                check(cfg.codec == codec, (std::string("往返一致：") + std::string(word)).c_str());
            else
                check(word == "h265", "H.265 的存储值是 h265");
        }
        check(tethrlink::config::codec_setting_value(CodecPref::Auto) == "h264",
              "Auto 存成 h264（界面上没这个概念时的落点）");
    }

    void test_garbage_file()
    {
        std::println("[损坏的 settings 不崩]");
        ServerConfig cfg;
        tethrlink::config::apply_settings(settings_from("{{{ 不是 JSON"), cfg);
        check(cfg.fps == 60, "损坏文件回到默认");
        check(cfg.codec == CodecPref::H264, "损坏文件编码回到默认");
    }

}  // namespace

auto main() -> int
{
    test_defaults();
    test_empty_settings();
    test_bad_fps_falls_back();
    test_valid_fps_applied();
    test_one_bad_field_does_not_pollute();
    test_touch_strict_bool();
    test_codec_roundtrip();
    test_garbage_file();

    if (failures != 0)
    {
        std::println("\n{} 项失败", failures);
        return 1;
    }
    std::println("\n全部通过");
    return 0;
}
