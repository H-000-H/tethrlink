/**
 * RemoteDesktop + ScreenCast 全链路的注入级验证。
 *
 * 与 bridge_probe 分工：bridge_probe 发线上字节，证明"帧发出去了"；
 * 本工具直接调 rd::Session 的注入方法，每一条 true 都是一次 mutter 接受的
 * D-Bus 往返，证明"变成桌面上的动作了"。
 *
 * rd_probe              # 指针 + 触摸 + 键盘
 * rd_probe --touch      # 只验触摸
 * rd_probe --keep=5000  # 注入后保持 5 秒再拆
 *
 * 它会真的动光标、点一下、拖一段触摸，不是无副作用工具。
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#include "app/dbus_util.hh"
#include "app/remote_desktop.hh"
#include "app/virtual_display.hh"

namespace
{

    int g_fail = 0;

    void check(bool ok, const char *what)
    {
        std::println("  {} {}", ok ? "✓" : "✗", what);
        if (!ok)
            ++g_fail;
    }

}  // namespace

int main(int argc, char **argv)
{
    bool do_touch = true;
    bool do_pointer = true;
    bool do_keyboard = true;
    bool do_mirror = false;
    int keep_ms = 0;

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view a(argv[i]);
        if (a == "--touch")
        {
            do_touch = true;
            do_pointer = false;
            do_keyboard = false;
        }
        else if (a == "--pointer")
        {
            do_pointer = true;
            do_touch = false;
            do_keyboard = false;
        }
        else if (a == "--mirror")
        {
            do_mirror = true;
        }
        else if (a.starts_with("--keep="))
        {
            keep_ms = std::atoi(argv[i] + 7);
        }
    }

    std::println("== RemoteDesktop 注入验证（纯 C++ / GDBus）==");

    auto bus = tethrlink::dbus_util::Bus::connect();
    if (!bus.is_ok())
    {
        std::println("✗ {}", bus.error().message.c_str());
        return 1;
    }
    std::println("✓ 会话总线已连接");

    // ── 1. 输入会话 ───────────────────────────────────────────────────────
    auto sess = tethrlink::rd::Session::create(*bus);
    if (!sess.is_ok())
    {
        std::println("✗ 建 RemoteDesktop 会话失败：{}", sess.error().message.c_str());
        return 1;
    }
    std::println("✓ RD 会话 {}", sess->path().c_str());
    std::println("✓ SessionId {}", sess->session_id().c_str());

    // ── 2. 配对建屏 ───────────────────────────────────────────────────────
    tethrlink::sc::DisplayRequest req;
    req.width = 1280;
    req.height = 720;
    req.fps = 60;
    req.mirror = do_mirror;
    if (do_mirror)
        req.connector = "eDP-1";
    req.remote_desktop_session_id = sess->session_id();
    req.remote_desktop_session_path = sess->path();

    auto disp = tethrlink::sc::VirtualDisplay::open(*bus, req);
    if (!disp.is_ok())
    {
        std::println("✗ 建屏失败：{}", disp.error().message.c_str());
        sess->dispose();
        return 1;
    }
    const auto &geom = disp->geometry();
    std::println("✓ 虚拟屏：节点 {}，stream {}", geom.node_id, geom.stream_path.c_str());

    // ★ 必须在注入之前 bind：`NotifyTouch*` 的 stream 参数就是它。
    sess->bind_stream(geom.stream_path, geom.width, geom.height);
    sess->mark_started();

    // ── 3. 指针 ───────────────────────────────────────────────────────────
    if (do_pointer)
    {
        std::println("\n-- 指针 --");
        // 合并路径：记位置 + 一次 flush。
        check(sess->move_to(0.25F, 0.25F), "move_to 记账");
        check(sess->flush_pending(), "flush_pending 派发");
        // 直接派发路径。
        check(sess->motion_absolute(0.50F, 0.50F), "motion_absolute(0.5,0.5)");
        check(sess->motion_absolute(0.75F, 0.30F), "motion_absolute(0.75,0.3)");
        // 按钮：按一下左键。
        check(sess->button(0, true), "button 左键按下");
        check(sess->button(0, false), "button 左键松开");
        // 滚轮：一次全高拖动的量应当派发出多格。
        sess->axis(0.0F, 0.30F);
        std::println("  · 滚轮已派发（不足一格的余量留在累加器里）");
    }

    // ── 4. 指针模拟的"点击/拖动" ─────────────────────────────────────────
    //
    // 原生触摸（NotifyTouch* / 0x06）已从协议移除，见 core/constants.hpp
    // 里 0x06 处的长注释。这里验证客户端实际走的那条路：
    // down = move_to + button(true)，拖动 = move_to，up = button(false)。
    if (do_touch)
    {
        std::println("\n-- 原生多点触控（Windows/Wayland 并存独立通道）--");
        check(sess->touch_event(0, 0, 0.30F, 0.40F), "Touch DOWN slot=0");
        check(sess->touch_event(0, 1, 0.45F, 0.40F), "Touch DOWN slot=1");
        bool all_touch = true;
        for (int k = 1; k <= 4; ++k)
        {
            const float t = 0.04F * static_cast<float>(k);
            if (!sess->touch_event(1, 0, 0.30F + t, 0.40F)
                || !sess->touch_event(1, 1, 0.45F + t, 0.40F))
            {
                all_touch = false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        check(all_touch, "Touch MOVE ×4 双指同步");
        check(sess->touch_event(2, 0, 0.46F, 0.40F), "Touch UP slot=0");
        check(sess->touch_event(2, 1, 0.61F, 0.40F), "Touch UP slot=1");
    }

    // ── 5. 键盘 ───────────────────────────────────────────────────────────
    if (do_keyboard)
    {
        std::println("\n-- 键盘 --");
        // HID usage 0x04 = 'a'。
        check(sess->key_hid(0x04, true), "key_hid 'a' 按下");
        check(sess->key_hid(0x04, false), "key_hid 'a' 松开");
        // 修饰键 0xE1 = LeftShift。这一条是"组合键能用"的最小验证。
        check(sess->key_hid(0xE1, true), "key_hid LeftShift 按下");
        check(sess->key_hid(0x04, true), "key_hid 'a' 在 Shift 下按下");
        check(sess->key_hid(0x04, false), "key_hid 'a' 松开");
        check(sess->key_hid(0xE1, false), "key_hid LeftShift 松开");
        // 码点路径只对 Latin-1 有效；CJK 会被拒（这是刻意的）。
        check(sess->key_codepoint(0x41), "key_codepoint 'A'");
        check(!sess->key_codepoint(0x4E2D), "key_codepoint 中文被拒（预期）");
    }

    if (keep_ms > 0)
    {
        std::println("\n… 保持 {} ms（此时可以看桌面上的光标位置）", keep_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(keep_ms));
    }

    // ── 6. 统计与收尾 ─────────────────────────────────────────────────────
    std::println("\n-- 统计 --");
    std::println("  成功注入 {} 次，失败 {} 次", static_cast<unsigned long long>(sess->sent()),
                 static_cast<unsigned long long>(sess->failed()));
    check(sess->failed() == 0, "无注入失败");

    // ★ 拆除顺序：先输入，后显示。配对会话的 Stop 只有 RD 侧能调。
    sess->dispose();
    disp->close();
    std::println("\n✓ 已收尾（输入会话先拆，ScreenCast 后关）");

    std::println("\n== {}（{} 项失败）==", g_fail == 0 ? "全部通过" : "有失败", g_fail);
    return g_fail == 0 ? 0 : 1;
}
