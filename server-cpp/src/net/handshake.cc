#include "net/handshake.hh"

#include <algorithm>
#include <cstring>
#include <string_view>

#include "core/constants.hh"
#include "net/aux_channel.hh"  // utf8_replace：非法 UTF-8 用 U+FFFD 顶替
#include "net/byte_order.hh"

namespace tethrlink::net
{
    namespace
    {

        /** 只去**首尾**的 NUL，中间的不动 —— 这是设备名字段的零填充约定。 */
        [[nodiscard]] auto strip_nul(std::string_view s) noexcept -> std::string_view
        {
            while (!s.empty() && s.front() == '\0')
                s.remove_prefix(1);
            while (!s.empty() && s.back() == '\0')
                s.remove_suffix(1);
            return s;
        }

    }  // namespace

    auto looks_like_hello(std::span<const std::uint8_t> data) noexcept -> bool
    {
        if (data.size() < proto::kMagicHello.size())
            return false;
        return std::memcmp(data.data(), proto::kMagicHello.data(), proto::kMagicHello.size()) == 0;
    }

    auto parse_hello_block(std::span<const std::uint8_t> data, std::size_t name_len_hint)
        -> std::optional<HelloBlock>
    {
        if (data.size() < kHelloFixedLen)
            return std::nullopt;
        if (!looks_like_hello(data))
            return std::nullopt;

        HelloBlock out;

        /**
     * device_id：16 字节 → 32 个小写 hex 字符。
     * 16 字节按小写 hex 输出（客户端日志与它逐字符对照）。
     */
        static constexpr char kHexDigits[] = "0123456789abcdef";
        out.device_id.reserve(kHelloDeviceIdLen * 2);
        for (std::size_t i = 0; i < kHelloDeviceIdLen; ++i)
        {
            const std::uint8_t b = data[6 + i];
            out.device_id.push_back(kHexDigits[b >> 4]);
            out.device_id.push_back(kHexDigits[b & 0x0F]);
        }

        out.screen_w = get_be32(data.data() + 22);
        out.screen_h = get_be32(data.data() + 26);

        // ── 设备名：以**零填充为界**，而不是按长度硬切 ──────────────────────────
        // 这是本函数最容易写错的一处，也是原来"扩展块被吞进设备名"的根因。
        // 名字字段在线上没有长度前缀，只约定"UTF-8 + 零填充到 64 字节"。所以
        // 名字的**结束位置**只能从字节内容推：第一个 NUL 就是结束标记。
        // 如果直接用 `min(可用字节, 64)` 当名字长度，就会出现这种情况：
        // 客户端把名字零填充到 20 字节、后面紧跟 TLX1 —— 前 64 字节里同时装着
        // "名字 + 零填充 + 扩展块"。去零只会去掉**尾部**的 NUL，名字被解码成
        // `Pad\0\0...TLX1...`（中间那些 NUL 不会被去掉，因为它们不在首尾），
        // 于是设备名带着一串二进制垃圾进日志、进 profile。
        // 所以：先在名字区里找第一个 NUL，名字只取它**之前**的字节。
        // wire_len 的语义是"这次 hello 占用了多少字节"，**不是**"名字到哪结束"。
        // 两者差在零填充上：名字 3 字节 + 填充 17 字节时，hello 占用 20 字节，
        // 扩展块从第 20 字节（相对名字区）开始。若把 wire_len 算成名字长度，
        // leftover() 就会从零填充中间开始切 —— 那些 NUL 会被当成扩展块的
        // marker 送给上层，握手直接失败。
        // 客户端把名字填满 64 字节（不留 NUL）时，wire_len 就是 64。
        // 清理顺序：宽松解码 → 去首尾零填充 → 截断 64 → 空则兜底。
        // `name_len_hint` 只决定"可以看多少字节进去找 NUL"，不改变顺序。
        const auto avail_name = data.size() - kHelloFixedLen;
        const auto look_len = std::min({avail_name, kHelloNameMax, name_len_hint});

        const auto name_begin = data.begin() + static_cast<std::ptrdiff_t>(kHelloFixedLen);
        const auto nul = std::find(name_begin, name_begin + static_cast<std::ptrdiff_t>(look_len),
                                   std::uint8_t{0});
        // 名字本身的有效长度（不含 NUL 起头的零填充）。
        const auto name_len = static_cast<std::size_t>(nul - name_begin);

        // ── wire_len：名字字段的全长（名字 + 零填充） ─────────────────────────
        // 名字字段是定长 64 字节的零填充字段，客户端**总是**发满 64 字节，
        // 扩展块紧随其后（第 94 字节起）。所以 wire_len 就是名字区的上限，
        // 而不是"名字到哪结束"——后者会把零填充和扩展块一起切进 leftover。
        // 数据不足 64 字节时（截断/超时），按实际可看的长度算，调用方据此
        // 知道 hello 只到了哪里。
        out.wire_len = kHelloFixedLen + look_len;

        // 走到这里 name_len 已经天然 <= 64 且不含 NUL，`strip_nul` 只剩
        // "客户端把名字前后也填了 NUL" 这一种兜底作用。
        const auto raw_name = aux::utf8_replace(data.data() + kHelloFixedLen, name_len);
        auto name_view = strip_nul(raw_name);
        if (name_view.size() > kHelloNameMax)
            name_view = name_view.substr(0, kHelloNameMax);
        if (name_view.empty())
        {
            // `f"Android-{device_id[:8]}"` —— 取 hex 前 8 个字符。
            out.device_name = "Android-" + out.device_id.substr(0, 8);
        }
        else
        {
            out.device_name = std::string(name_view);
        }

        return out;
    }

    // ── HelloReader ────────────────────────────────────────────────────────────

    auto HelloReader::feed(std::span<const std::uint8_t> chunk) -> bool
    {
        // 这里**不能**把 chunk 截断到 kHelloMaxLen。
        // 一次 recv 拿到的字节往往同时装着 hello 和紧随其后的 TLX1 扩展块。
        // 如果只把前 94 字节塞进缓冲、其余丢掉，`leftover()` 就永远是空的，
        // 上层拿不到扩展块 —— 表现为"客户端身份校验一直失败、报缺少身份字段"，
        // 而且完全没有报错线索。
        // 缓冲保留全部收到的字节；`leftover()` 用 wire_len（= 94）切片，
        // 天然只把多出来的部分交回上层。
        buf_.insert(buf_.end(), chunk.begin(), chunk.end());

        if (done_)
        {
            // 已经收齐后再喂字节：只是追加，`leftover()` 会包含它们。
            return true;
        }

        if (buf_.size() < kHelloFixedLen)
            return false;
        if (!looks_like_hello(std::span<std::uint8_t>(buf_)))
        {
            // 不是本公司协议。标成 done_ 但 parsed_ 无效 —— 调用方用
            // `hello().device_id.empty()` 判失败，或者自己先比 magic。
            // 这里不引入额外的错误状态：magic 错误时 device_id 一定是空的
            // （解析根本没跑），这个判据足够且不会误判。
            done_ = true;
            return true;
        }

        // 名字区的可用字节。到齐的判据是"遇到零填充"或"收满 64 字节"，
        // 而不是"收到 94 字节" —— 大多数客户端的名字只有十几字节。
        const auto avail_name = buf_.size() - kHelloFixedLen;
        const bool name_complete =
            avail_name >= kHelloNameMax
            || std::find(buf_.begin() + static_cast<std::ptrdiff_t>(kHelloFixedLen), buf_.end(),
                         std::uint8_t{0})
                   != buf_.end();

        if (!name_complete)
        {
            // 名字还没结束，继续等。注意此时也可能永远等不到（客户端名字
            // 恰好非空且不足 64 字节、后面直接跟 TLX1）—— 那种情况由读超时
            // 兜底：`finish_with_partial()` 用当前已有字节强行解析。
            return false;
        }

        return finish();
    }

    auto HelloReader::finish_with_partial() -> bool
    {
        return finish();
    }

    auto HelloReader::finish() -> bool
    {
        auto parsed = parse_hello_block(std::span<const std::uint8_t>(buf_), kHelloNameMax);
        if (parsed.has_value())
            parsed_ = std::move(*parsed);
        done_ = true;
        return true;
    }

    auto HelloReader::may_need_more_name() const noexcept -> bool
    {
        if (done_ || buf_.size() < kHelloFixedLen)
            return false;
        const auto avail_name = buf_.size() - kHelloFixedLen;
        if (avail_name >= kHelloNameMax)
            return false;
        return std::find(buf_.begin() + static_cast<std::ptrdiff_t>(kHelloFixedLen), buf_.end(),
                         std::uint8_t{0})
            == buf_.end();
    }

}  // namespace tethrlink::net
