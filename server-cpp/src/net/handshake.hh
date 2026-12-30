#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace tethrlink::net
{

    /**
 * hello 块固定部分的总长：magic(6) + device_id(16) + w/h(8)。
 * 这是**最小**长度，不是整条 hello 的长度 —— 设备名可以有 0 到 64 字节，
 * 所以一条合法 hello 的实际长度在 [30, 94] 之间。名字叫 FixedLen 是因为
 * 前 30 字节的布局固定，不是因为它等于整条消息。
 * 读取循环的条件是「已收字节数 < 30」，这个 30 就是它。
 */
    inline constexpr std::size_t kHelloFixedLen = 6 + 16 + 8;

    /** 设备名字段最多取多少字节。客户端把名字零填充到这个长度的上界。 */
    inline constexpr std::size_t kHelloNameMax = 64;

    /** 一条 hello 可能达到的最大长度。超过它的字节一定属于后面的扩展块。 */
    inline constexpr std::size_t kHelloMaxLen = kHelloFixedLen + kHelloNameMax;

    /** device_id 的原始长度。 */
    inline constexpr std::size_t kHelloDeviceIdLen = 16;

    struct HelloBlock
    {
        // 16 字节 device_id 的小写 hex（32 个字符）。
        std::string device_id;
        std::uint32_t screen_w = 0;
        std::uint32_t screen_h = 0;
        // 已做过宽松解码、去零、截断与兜底。**不会是空串**。
        std::string device_name;
        // 本次 hello 在输入缓冲区里实际占用的字节数（含 magic 与名字）。
        // 调用方拿到它才能正确切分：`data.subspan(hello.wire_len)` 就是紧随
        // 其后的扩展块起点。以前没有这个字段，调用方只能拿 `data.size()`
        // 当边界 —— 而一次 recv 里往往同时装着 hello 和 TLX1。
        std::size_t wire_len = kHelloFixedLen;
    };

    /**
 * 解析 hello 块。
 * 返回 nullopt 表示：
 * · 数据不足 kHelloFixedLen（30 字节）—— 调用方应继续 recv；
 * · 前 6 字节不等于 magic —— 调用方应当直接关连接。
 * 两种情况的处置不同（继续读 / 直接关连接），但都不产生 HelloBlock，所以
 * 这里合并成一个返回值；调用方要区分「数据不够」和「不是本公司协议」时，
 * 先自己比一次 magic（或直接用 looks_like_hello）即可。
 * `name_len_hint`：本次调用是否已经知道名字字段真的到齐了。默认
 * `npos` 表示"取 min(可用字节, 64)"，这就是单次 recv 未读满时的保守做法 ——
 * 名字短一点总比把扩展块吃进来好。若调用方确认已读到 EOF 或已按
 * kHelloMaxLen 收满，可传 `kHelloNameMax` 之外的任意大值表示"名字到齐了"。
 */
    [[nodiscard]] auto parse_hello_block(std::span<const std::uint8_t> data,
                                         std::size_t name_len_hint = SIZE_MAX)
        -> std::optional<HelloBlock>;

    /** 单独把"是不是本公司协议"拿出来。长度不足也返回 false。 */
    [[nodiscard]] auto looks_like_hello(std::span<const std::uint8_t> data) noexcept -> bool;

    /**
 * ── 增量握手读取 ────────────────────────────────────────────────────────────
 * 为什么不用「循环 recv 到 30 字节」那种写法：
 * TCP 只保证字节流有序，不保证一次 recv 正好对应一条消息。USB 直连时
 * 94 字节通常一并到达，但经 SSH 隧道 / adb reverse / Wi-Fi 时，前几次
 * recv 可能只送来 1~2 字节。如果第一次 recv 拿到的字节数 >= 30 就直接
 * 解析，会把"名字还没收全"当成"名字就这么长"，设备名被截短；而如果
 * 解析后把剩下的字节丢掉，又会吃掉紧随其后的 TLX1 扩展块。
 * 正确的读法是：**读到 30 字节就固定前段，然后最多再读到 94 字节**，
 * 中间任何一次 recv 返回 0（对端关闭）或超时都按失败处理。剩下的字节
 * 一律交回调用方，作为扩展块的头部继续解析。
 */
    class HelloReader
    {
    public:
        /**
     * 喂入新收到的字节。返回 true 表示 hello 已经收齐（此时 `hello()`
     * 有效）；返回 false 表示还需要继续读。
     */
        auto feed(std::span<const std::uint8_t> chunk) -> bool;

        [[nodiscard]] auto done() const noexcept -> bool { return done_; }

        /** 已收到的字节数。 */
        [[nodiscard]] auto buffered() const noexcept -> std::size_t { return buf_.size(); }

        /** 收齐后的解析结果。未收齐时访问是调用方的逻辑错误。 */
        [[nodiscard]] auto hello() const noexcept -> const HelloBlock & { return parsed_; }

        /**
     * 收齐之后、hello 之后剩余的那部分字节（就是扩展块的开始）。
     * 调用方应在 `done()` 为真后取走它，之后再 feed 的新字节也归它。
     */
        [[nodiscard]] auto leftover() const noexcept -> std::span<const std::uint8_t>
        {
            if (!done_ || parsed_.wire_len >= buf_.size())
                return {};
            return std::span<const std::uint8_t>(buf_).subspan(parsed_.wire_len);
        }

        /**
     * 本次 feed 之后是否还**可能**有更多名字字节要读。
     * 客户端不一定把名字零填充到 64 字节 —— 名字非空且不足 64 时，它
     * 后面紧跟的就是 TLX1。所以读到 30 字节之后不能无条件再等 64 字节，
     * 那会白白吃满一个读超时（默认 300ms），握手凭空慢一截。
     * 判据：名字区里已收到的字节中，只要**出现过非零字节且没有以零结尾**
     * 就说明名字还没结束；一旦遇到 0 字节（零填充开始）就可以立刻收工。
     */
        [[nodiscard]] auto may_need_more_name() const noexcept -> bool;

        /**
     * 强行收尾：用当前已缓冲的字节解析，不再等名字补齐。
     * 给读超时 / 对端关闭这两条路径用。它们都是"名字可能确实就这么长，
     * 也可能是对端没发完整"—— 两种情况下能解析多少算多少，比直接
     * 丢掉这次握手好，而且与旧行为（拿到 30 字节就解析）一致。
     * 返回 true 表示解析出了 HelloBlock。
     */
        auto finish_with_partial() -> bool;

    private:
        /** 用当前缓冲解析并标记完成。buf_ 不足 kHelloFixedLen 时解析失败。 */
        auto finish() -> bool;

        std::vector<std::uint8_t> buf_;
        bool done_ = false;
        HelloBlock parsed_{};
    };

}  // namespace tethrlink::net
