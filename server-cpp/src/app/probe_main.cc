#include "app/probe_main.hh"

#include <cstddef>
#include <cstdint>
#include <print>
#include <string>
#include <vector>

#include "core/capture_encoder.hh"
#include "core/display_detect.hh"
#include "core/encoder.hh"
#include "core/encoder_probe.hh"

namespace tethrlink::app
{
    namespace
    {

        /**
 * 按终端显示列数补空格（左对齐）。
 * std::format 的宽度算码点数，一个中文字 1 码点却占 2 列，直接用 {:<14} 表头会宽 8 列。
 * 只判一档：东亚宽字符占 2 列，其余 1 列，不做完整 East-Asian Width 表。
 * 「—」U+2014 与「✓」U+2713 实测是 1 列（标准里 U+2014 属 ambiguous），故不在下表。
 */
        [[nodiscard]] constexpr auto codepoint_width(std::uint32_t cp) noexcept -> int
        {
            if (cp < 0x1100)
                return 1;
            const bool wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E)
                           || (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF)
                           || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF)
                           || (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF)
                           || (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60)
                           || (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F9FF);
            return wide ? 2 : 1;
        }

        /** UTF-8 解码一个码点，返回消耗的字节数（畸形序列按 1 字节、宽度 1 处理）。 */
        [[nodiscard]] auto decode_utf8(std::string_view s, std::size_t i,
                                       std::uint32_t &cp) noexcept -> std::size_t
        {
            const auto b0 = static_cast<unsigned char>(s[i]);
            if (b0 < 0x80)
            {
                cp = b0;
                return 1;
            }
            std::size_t len = 0;
            std::uint32_t val = 0;
            if ((b0 & 0xE0) == 0xC0)
            {
                len = 2;
                val = b0 & 0x1F;
            }
            else if ((b0 & 0xF0) == 0xE0)
            {
                len = 3;
                val = b0 & 0x0F;
            }
            else if ((b0 & 0xF8) == 0xF0)
            {
                len = 4;
                val = b0 & 0x07;
            }
            else
            {
                cp = b0;  // 非法首字节：吃一个字节，宽度按 1
                return 1;
            }
            if (i + len > s.size())
            {
                cp = b0;
                return 1;
            }
            for (std::size_t k = 1; k < len; ++k)
            {
                const auto bk = static_cast<unsigned char>(s[i + k]);
                if ((bk & 0xC0) != 0x80)
                {
                    cp = b0;  // 续字节不合法，退化成单字节
                    return 1;
                }
                val = (val << 6) | (bk & 0x3F);
            }
            cp = val;
            return len;
        }

        [[nodiscard]] auto display_width(std::string_view s) noexcept -> std::size_t
        {
            std::size_t w = 0;
            for (std::size_t i = 0; i < s.size();)
            {
                std::uint32_t cp = 0;
                i += decode_utf8(s, i, cp);
                w += static_cast<std::size_t>(codepoint_width(cp));
            }
            return w;
        }

        /**
 * 左对齐补到 `cols` 个显示列。已经超宽就原样返回（不截断 ——
 * 截断会吃掉信息，而表格歪一点至少还看得懂）。
 */
        [[nodiscard]] auto pad(std::string_view s, std::size_t cols) -> std::string
        {
            const std::size_t w = display_width(s);
            std::string out(s);
            if (w < cols)
                out.append(cols - w, ' ');
            return out;
        }

        void section(std::string_view title)
        {
            std::print("\n── {} ", title);
            /**
     * 下划线的长度跟着标题的**显示宽度**走。原来按"非续字节的个数"
     * 算，其实等价于码点数 —— 中文标题下划线只有显示宽度的一半长，
     * 看起来像没写完。
     */
            std::print("{}\n", std::string(display_width(title), '-'));
        }

        void probe_display()
        {
            section("显示环境");

            const auto type = display::session_type();
            std::println("  会话类型      : {}", type);

            const auto res = display::detect_primary_resolution();
            if (res)
            {
                std::println("  主屏分辨率    : {}×{}", res->first, res->second);
            }
            else
            {
                std::println("  主屏分辨率    : 探测失败（回退 {}×{}）", display::kFallbackWidth,
                             display::kFallbackHeight);
            }

            const auto conn = display::detect_primary_connector();
            std::println("  主屏 connector: {}", conn.value_or("未知"));

            // 三档是宽高比推导的关键：h == 0 表示"按主屏比例推"，不是"高度为 0"。
            const auto [w1, h1] = display::resolve_resolution(0, 0);
            const auto [w2, h2] = display::resolve_resolution(1280, 720);
            const auto [w3, h3] = display::resolve_resolution(2560, 0);
            std::println("  未指定        → {}×{}", w1, h1);
            std::println("  指定 1280×720 → {}×{}", w2, h2);
            std::println("  指定宽 2560   → {}×{}（高按主屏比例推导）", w3, h3);
        }

        void probe_bitrate()
        {
            section("码率推导");
            /**
     * 0.1 bit/pixel 的经验系数：只用来给 AUTO 模式一个起点，
     * 真实码率由链路自适应在会话中调整。
     * 用例按「高度 × 常见宽高比」取，与具体面板无关：
     * 1512×1080 是 7:5，2560×1440 是 16:9。
     */
            struct Case
            {
                int w;
                int h;
                int fps;
            };
            const std::vector<Case> cases{
                {1920, 1080, 60}, {1512, 1080, 120}, {2560, 1440, 120}, {1280, 720, 60}};
            for (const auto &c : cases)
            {
                const int kbps = enc::default_bitrate_kbps(c.w, c.h, c.fps);
                std::println("  {:>4}×{:<4} @{:>3} fps → {:>5} kbps", c.w, c.h, c.fps, kbps);
            }
            std::println("  （下限 {} / 上限 {} kbps）", enc::kMinBitrateKbps,
                         enc::kMaxBitrateKbps);
        }

        void probe_encoders(int width, int height)
        {
            section("编码器");

            const auto fingerprint = capture::gstreamer_fingerprint();
            std::println("  GStreamer     : {}", fingerprint);

            /**
     * 逐候选报"能不能设上码率控制"和"真的能不能跑"。
     * 这两件事经常不一致，所以分两列打 —— 合并成一列会让"属性可设但
     * 跑不起来"这种最常见的故障看不见。
     */
            std::println("\n  {}{}{}{}", pad("元素", 14), pad("硬件", 8), pad("码率控制", 18),
                         "实跑");
            for (const auto &name : enc::candidates())
            {
                const auto rc = capture::probe_rate_controls(name);
                std::string rc_text;
                for (const auto &m : rc)
                {
                    if (!rc_text.empty())
                        rc_text += ' ';
                    rc_text += m;
                }
                if (rc_text.empty())
                    rc_text = "—";
                const bool hw = enc::is_hardware(name);
                // 用 CBR 试跑：那是最常用的模式，跑不通就说明这个元素在本尺寸
                // 上不可用（不论它声明支持什么）。
                enc::EncoderConfig cfg{
                    .bitrate_kbps = enc::default_bitrate_kbps(width, height, 60),
                    .gop_length = 60,
                    .rate_control = std::string(enc::rc::kCbr),
                    .low_latency = true,
                };
                // build_spec 要"本机实际可用的控制模式"这个参数 —— 正是上面刚
                // 探出来的 rc。传空表会让它以为一个模式都不支持、直接降级到 cqp。
                const auto spec = enc::build_spec(name, cfg, rc);
                std::string runs = "未测";
                if (spec)
                    runs = capture::encoder_runs(*spec, width, height) ? "✓ 可用" : "✗ 失败";
                else
                    runs = "✗ 无可用配置";
                std::println("  {}{}{}{}", pad(name, 14), pad(hw ? "是" : "否", 8),
                             pad(rc_text, 18), runs);
            }

            /** H.265 单独问一次：它不走 candidates()，因为缺编码器时要降级而非报错。 */
            section("H.265");
            const auto hevc = probe::hevc_encoder_element();
            std::println("  HEVC 编码器   : {}", hevc.value_or("无（会降级到 H.264）"));

            section("最终选择");
            const int kbps = enc::default_bitrate_kbps(width, height, 60);
            enc::EncoderConfig cfg{
                .bitrate_kbps = kbps,
                .gop_length = 60,
                .rate_control = std::string(enc::rc::kCbr),
                .low_latency = true,
            };
            // select_encoder 内部会自己做完整的"候选 → 探测 → 实跑"流程，
            // 这里直接用它，保证 probe 的结论与会话实际选择完全一致。
            const auto chosen = capture::select_encoder(cfg, width, height);
            std::println("  {}", capture::describe(chosen, kbps, "derived"));
            if (chosen)
                std::println("  管线片段      : {}", chosen->to_pipeline_fragment());
            else
                std::println("  ⚠ 没有任何编码器能在 {}×{} 下工作", width, height);
        }

    }  // namespace

    auto run_probe() -> int
    {
        // 默认按本机主屏尺寸探测。固定用小尺寸（320×240 之类）是没意义的：
        // 所有编码器都能过，包括那些上限定在 1080p 的 —— 它们过了玩具测试、
        // 被选中，然后在真尺寸上协商失败、会话直接断掉。
        int width = display::kFallbackWidth;
        int height = display::kFallbackHeight;
        if (const auto res = display::detect_primary_resolution())
        {
            width = res->first;
            height = res->second;
        }

        std::println("tethrlink-core probe — 本机能力探测（{}×{}）", width, height);
        probe_display();
        probe_bitrate();
        probe_encoders(width, height);

        std::print("\n");
        return 0;
    }

}  // namespace tethrlink::app
