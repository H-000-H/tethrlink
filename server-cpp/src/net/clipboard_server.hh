#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "core/expected.hh"

namespace tethrlink::aux
{

    /**
 * 超过这个长度不同步：剪贴板同步是"顺手"的功能，不该被一段几百 MB
 * 的日志堵住。
 */
    inline constexpr std::size_t kMaxClipboardBytes = 512 * 1024;

    /**
 * 本地剪贴板的读写。做成可注入的回调，测试不必真的碰系统剪贴板
 * （碰了会把用户正在复制的内容覆盖掉，这跟 privacy 模块碰后端背光
 * 是同一类危险）。
 *
 * 失败原因一律用 `pse::Result` / `Status` 返回，不再用裸 bool 吞掉。
 */
    struct ClipboardIo
    {
        /** 读一次。没有文本内容（空 / 非文本）是成功值 nullopt；读取失败是 err。 */
        std::function<Result<std::optional<std::string>>()> read;
        /** 写入 CLIPBOARD。失败返回带原因的 Status。 */
        std::function<Status(std::string_view)> write;
        /**
     * 阻塞等待下一次本地剪贴板变化事件；返回 true 表示有变化，false 表示被要求退出，
     * err 表示事件源不可用。
     *
     * 真实实现走 X11 XFixes 的常驻订阅（见 clipboard_system.cc），
     * 零 posix_spawn、零定时唤醒。旧实现每 400ms spawn 一个 wl-paste，
     * 每次都是一次完整 Wayland 客户端连接，mutter 为它走一遍 surface 生命周期，
     * 退出时 restack 正在 unmanage 的窗口：实测断言间隔 440±10ms 与轮询周期一致，
     * 25 次 spawn 换来 23 条断言，表现为 Dock 抖 + 打字只出第一个字符。
     */
        std::function<Result<bool>()> wait_change;
        /** 唤醒所有 wait_change 并停止后端（服务退出时调用，可空）。 */
        std::function<void()> shutdown;
        /**
     * 日志。可空（测试不关心）。
     * 固定几条：初始化失败、连接、断开、写入失败。这些不是噪音：
     * 剪贴板失效是**静默**的（没有连接级错误，只是内容不出现），
     * 有它们才分得清"客户端根本没连上"和"连上了但写不进去"。
     */
        std::function<void(std::string_view)> log;

        /**
     * 输入法文本粘贴注入配套（RustDesk WAYLAND_CLIPBOARD_INPUT_FILTER 思路）：
     * 中文等非 ASCII 文本经剪贴板 + Shift+Insert 注入时，写本地剪贴板会触发
     * 本地剪贴板变化事件；若不屏蔽，这段文本会被当作"用户新复制的内容"推回
     * 平板，造成无意义的回传甚至覆盖平板剪贴板。
     *
     * · `note_paste_text(text)`：文本注入器在写剪贴板**前**调用，登记这笔文本；
     * · `is_paste_echo(text)`：`watch_local` 读到本地新内容后调用，命中登记窗口
     *   内的文本返回 true（调用方应更新 last 但**跳过**推送给客户端）。
     * 两者内部共享同一份线程安全状态，可空（空表示不做过滤）。
     */
        std::function<void(std::string_view)> note_paste_text;
        std::function<bool(std::string_view)> is_paste_echo;
    };

    /**
 * 真实实现：一条常驻 libxcb + xcb-xfixes 连接贯穿读写与事件等待。
 * · 下行：在 root 上订阅 CLIPBOARD 的 XFixesSelectionNotify，事件到达再
 *   xcb_get_property 读 owner 窗口的 UTF8_STRING；
 * · 上行：用自建的 1x1 InputOnly 窗口成为 X11 selection owner，在 driver
 *   线程应答 SelectionRequest（XWayland 会把它桥接回 Wayland 剪贴板）；
 * · 全程不 spawn 任何外部进程，也不存在定时轮询。
 */
    [[nodiscard]] auto system_clipboard_io() -> ClipboardIo;

    /**
 * 纯逻辑：给定"读到的本地内容"与"上次同步的值"，判断要不要推。
 * 抽出来是因为它只有一行，但那一行的边界（nullopt vs 相同 vs 不同）
 * 决定了会不会出现"刚复制的又被冲掉"。
 */
    enum class ClipDecision : std::uint8_t
    {
        // 没内容，或与上次相同 → 不推。
        Skip = 0,
        // 内容变了 → 推，且调用方应当把 last 更新成本次的内容。
        Send,
        // 内容变了但体积超限 → 不推，**但仍然更新 last**。
        // 「仍然更新」是刻意的：如果不更新，这段超大内容会在下一次事件里
        // 重新触发一次"变化"，每次变化都打一条「内容过大，跳过同步」，
        // 日志刷屏且掩盖真正的问题。
        TooLarge,
    };

    struct ClipCheck
    {
        ClipDecision decision = ClipDecision::Skip;
        // decision == Send 时的载荷。
        std::string payload;
    };

    [[nodiscard]] auto inspect_local_clipboard(std::optional<std::string_view> current,
                                               std::optional<std::string_view> last) -> ClipCheck;

    /**
 * 纯逻辑：上行（客户端 → 本地）收到一段明文，要不要写进本地剪贴板。
 * 与 `inspect_local_clipboard` 是**两个方向**，判定规则也不同：
 * · 下行看的是"变没变"（回环抑制），上行看的是"解码出来是什么"；
 * · 下行超限判 UTF-8 字节数，上行超限判**解密后的明文字节数** ——
 * 两边都判在 decode 之前。
 * 返回 nullopt 表示"这一帧丢弃，不写本地、也不更新 last"。
 * 只有解帧成功且不超限才返回文本。
 * 抽成纯函数的原因：这段逻辑原本埋在 `read_loop` 里，要测它就得开
 * socket + 走完整握手，结果就是"没人测"。而它恰恰是剪贴板最容易出
 * 行为差异的地方 —— "先 decode 还是先判长度"对合法文本等价、对畸形
 * 字节不等价（截断的 UTF-8 会多出几个 U+FFFD，长度也跟着变）。
 */
    [[nodiscard]] auto inspect_remote_clipboard(std::span<const std::uint8_t> plain)
        -> std::optional<std::string>;

    /**
 * 服务端的监听器。
 * 生命周期：`start()` 起 accept 线程；`stop()` 关监听并让所有会话退出。
 * 会话线程由 accept 线程起，`stop()` 之后它们会在下一次 recv 返回时退出。
 */
    class ClipboardServer
    {
    public:
        ClipboardServer(std::uint16_t port, ClipboardIo io);
        ~ClipboardServer();

        ClipboardServer(const ClipboardServer &) = delete;
        auto operator=(const ClipboardServer &) -> ClipboardServer & = delete;

        /** 绑定并开始监听。端口被占时返回 Error（含占用者描述由调用方拼）。 */
        [[nodiscard]] auto start() -> Result<bool>;
        auto stop() noexcept -> void;

        /** 当前是否有客户端连着。给状态面板用。 */
        [[nodiscard]] auto client_count() const noexcept -> int;

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::aux
