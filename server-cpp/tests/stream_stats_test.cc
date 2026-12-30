/**
 * parse_stats_line 的字节级测试。
 *
 * tlstream 那行统计是跨语言契约（Python 版 _STATS_FULL_RE 抓同一行），
 * 解析失败会静默返回 nullopt，界面上只表现为"fps 一直显示 0"。
 *
 * 覆盖：完整行全字段、老版本缺后半段、非统计行、字段含中文或竖线。
 */

#include <cstdio>
#include <cstdlib>
#include <print>
#include <string>

#include "app/stream_process.hh"

namespace
{

    int g_failures = 0;

    void check(bool ok, const char *what)
    {
        if (!ok)
        {
            std::println(stderr, "FAIL: {}", what);
            ++g_failures;
        }
    }

    // tlstream 实际打出的完整行（字段顺序见 tlstream.cc 的 tick()）。
    constexpr const char *kFull =
        "tlstream: 58 fps, 12.34 Mbps, 12345 frames total | 峰值 61 | "
        "间隔 0.10/0.25 ms | 阻塞 0.8 ms/3 次 | 最长 2.1 ms | 丢弃 7 | 源帧 55";

    void test_full_line()
    {
        const auto st = tethrlink::stream::parse_stats_line(kFull);
        check(st.has_value(), "完整行应能解析");
        if (!st)
            return;
        check(st->fps == 58, "fps");
        check(st->mbps > 12.33 && st->mbps < 12.35, "mbps");
        check(st->frames_total == 12345, "frames_total");
        check(st->stalls == 3, "stalls");
        check(st->stall_ms > 0.79 && st->stall_ms < 0.81, "stall_ms");
        check(st->peak_stall_ms > 2.09 && st->peak_stall_ms < 2.11, "peak_stall_ms");
        check(st->dropped == 7, "dropped");
        check(st->sources == 55, "sources");
    }

    // 老版本 tlstream 只打前半段。缺可选段时前面三项仍要解出来。
    void test_head_only()
    {
        const auto st =
            tethrlink::stream::parse_stats_line("tlstream: 60 fps, 1.73 Mbps, 999 frames total");
        check(st.has_value(), "只有前半段也应能解析");
        if (!st)
            return;
        check(st->fps == 60, "head fps");
        check(st->frames_total == 999, "head frames_total");
        check(st->dropped == 0, "缺失的 dropped 应为 0");
        check(st->stalls == 0, "缺失的 stalls 应为 0");
    }

    // 中间少一段：按标签定位，不该让后面的字段整体错位。
    void test_missing_middle()
    {
        const auto st = tethrlink::stream::parse_stats_line(
            "tlstream: 30 fps, 0.50 Mbps, 1 frames total | 丢弃 2 | 源帧 29");
        check(st.has_value(), "缺中间段也应解析");
        if (!st)
            return;
        check(st->dropped == 2, "跳段后 dropped 仍要对");
        check(st->sources == 29, "跳段后 sources 仍要对");
    }

    void test_non_stats_lines()
    {
        check(!tethrlink::stream::parse_stats_line("").has_value(), "空行");
        check(!tethrlink::stream::parse_stats_line("error: 编码器初始化失败").has_value(),
              "错误信息");
        check(!tethrlink::stream::parse_stats_line("tlstream: 不是数字").has_value(),
              "前缀对了但字段不是数字");
        // 只有前缀、没有字段：sscanf 返回 0，必须拒绝。
        check(!tethrlink::stream::parse_stats_line("tlstream: ").has_value(), "只有前缀");
    }

    // 超长行（>512）不该被截断后当成有效数据。
    void test_overlong()
    {
        std::string long_line = "tlstream: 60 fps, 1.00 Mbps, 1 frames total";
        long_line.append(600, 'x');
        check(!tethrlink::stream::parse_stats_line(long_line).has_value(),
              "超长行应拒绝而不是截断解析");
    }

}  // namespace

int main()
{
    test_full_line();
    test_head_only();
    test_missing_middle();
    test_non_stats_lines();
    test_overlong();

    if (g_failures != 0)
    {
        std::println(stderr, "{} 项失败", g_failures);
        return 1;
    }
    std::println("stream_stats_test: 全部通过");
    return 0;
}
