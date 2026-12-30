#include "net/aux_channel.hh"

#ifdef _WIN32
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
// clang-format on
#else
#include <openssl/rand.h>
#endif

#include <algorithm>
#include <cstring>
#include <string>

namespace tethrlink::aux
{
    namespace
    {

        [[nodiscard]] constexpr auto get_be32(const std::uint8_t *p) noexcept -> std::uint32_t
        {
            return (static_cast<std::uint32_t>(p[0]) << 24)
                 | (static_cast<std::uint32_t>(p[1]) << 16)
                 | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
        }

        void append_replacement(std::string &out, std::size_t n)
        {
            for (std::size_t i = 0; i < n; ++i)
                out.append("\xEF\xBF\xBD");  // U+FFFD
        }

        /**
 * 多字节序列的起始字节需要几个续字节；0 表示"不需要 / 不是多字节起始"。
 * 返回 0 有两种含义，调用方必须**先**把 ASCII（< 0x80）拦下来，
 * 否则 0x68 这种普通字母也会落进"非法"分支。
 * 0x80..0xBF（孤立续字节）、0xC0/0xC1（overlong 前导）、
 * 0xF5..0xFF（超出 U+10FFFF）同样返回 0 —— 它们各自算一个 U+FFFD。
 */
        [[nodiscard]] constexpr auto continuation_count(std::uint8_t b) noexcept -> int
        {
            if (b >= 0xC2 && b <= 0xDF)
                return 1;
            if (b >= 0xE0 && b <= 0xEF)
                return 2;
            if (b >= 0xF0 && b <= 0xF4)
                return 3;
            return 0;
        }

    }  // namespace

    auto parse_hello(std::span<const std::uint8_t> data, std::string_view magic) noexcept
        -> std::optional<ParsedHello>
    {
        const std::size_t need = hello_size(magic);
        if (data.size() < need)
            return std::nullopt;
        /** 比 magic.size() 个字节，不是 4 个。见头文件长注释。 */
        if (std::memcmp(data.data(), magic.data(), magic.size()) != 0)
            return std::nullopt;
        ParsedHello out;
        std::memcpy(out.client_nonce.data(), data.data() + magic.size(), proto::kNonceLen);
        out.consumed = need;
        return out;
    }

    auto make_server_nonce() -> crypto::Nonce16
    {
        crypto::Nonce16 n{};
        /**
     * RAND_bytes 失败时把 nonce 留成全零。听起来危险，但这里 nonce 只
     * 用于密钥派生（与客户端 nonce 一起过 HMAC），全零不会让密钥可预测 ——
     * PSK 仍是唯一秘密。而且 RAND_bytes 失败时 OpenSSL 基本已经不可用，
     * 后续 HKDF 也会失败，握手会被上层的 Result 拦住。
     */
#ifdef _WIN32
        if (BCryptGenRandom(nullptr, n.data(), static_cast<ULONG>(n.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG)
            != 0)
            n.fill(0);
#else
        if (RAND_bytes(n.data(), static_cast<int>(n.size())) != 1)
            n.fill(0);
#endif
        return n;
    }

    auto probe_frame(std::span<const std::uint8_t> buf) noexcept -> FrameProbe
    {
        FrameProbe out;
        /** 连长度前缀都还没凑齐。 */
        if (buf.size() < 4)
        {
            out.state = FrameState::NeedMore;
            return out;
        }
        const std::size_t len = get_be32(buf.data());
        /**
     * 长度非法 → 会话必须断。
     * 必须**先**判非法再判"够不够"，顺序不能反：如果先判
     * `buf.size() < 4 + len`，那么一个声明 4GB 的畸形帧会一直等
     * 数据，看起来像"卡住"而不是"对端发了垃圾"。所以先判长度上限。
     */
        if (len < kMinFrameLen || len > kMaxFrameLen)
        {
            out.state = FrameState::Malformed;
            return out;
        }
        if (buf.size() < 4 + len)
        {
            out.state = FrameState::NeedMore;
            return out;
        }
        out.state = FrameState::Ready;
        out.payload_len = len;
        out.total = 4 + len;
        return out;
    }

    auto open_frame_body(std::span<const std::uint8_t> body, crypto::FrameVerifier &verifier)
        -> std::optional<OpenedFrame>
    {
        /** body = iv(12) + tag(16) + ct */
        if (body.size() < kMinFrameLen)
            return std::nullopt;
        const auto iv = body.subspan(0, proto::kIvLen);
        const auto tag = body.subspan(proto::kIvLen, proto::kTagLen);
        const auto ct = body.subspan(kMinFrameLen);
        auto plain = verifier.open_frame(iv, tag, ct);
        if (!plain)
            return std::nullopt;
        return OpenedFrame{std::move(*plain)};
    }

    auto open_text_frame(std::span<const std::uint8_t> body, crypto::FrameVerifier &verifier)
        -> std::optional<std::string>
    {
        auto opened = open_frame_body(body, verifier);
        if (!opened)
            return std::nullopt;
        return utf8_replace(opened->plain.data(), opened->plain.size());
    }

    auto utf8_replace(const std::uint8_t *p, std::size_t n) -> std::string
    {
        // 非法字节按 Unicode 的 maximal subpart 规则替换成 U+FFFD：
        // 1. ASCII（< 0x80）原样。
        // 2. 起始字节非法（0x80..0xC1、0xF5..0xFF）→ 1 个 FFFD，前进 1。
        // 3. 逐个收续字节，每收一个就查是否落入 overlong / 代理区 / 超上限。
        //    一旦非法 → 1 个 FFFD 且**只前进 1**，剩下的字节按规则 2 各自成 FFFD。
        // 4. 遇到非续字节或数据耗尽 → 已收部分合起来算 1 个 FFFD，整段吃掉。
        // 规则 3「只前进 1」与规则 4「整段吃掉」是本函数唯一易错处，
        // 所以用 enum class Bad 把三种失败分开，不共用 bool。
        std::string out;
        out.reserve(n);
        std::size_t i = 0;
        while (i < n)
        {
            const std::uint8_t b = p[i];
            // ASCII 直接原样通过，必须放在 continuation_count 之前。
            // continuation_count 对 0x00..0x7F 也返回 0（它只回答"要几个
            // 续字节"，ASCII 那个问题没意义），如果不先拦下来，
            // 普通文本会整段变成 U+FFFD。
            if (b < 0x80)
            {
                out.push_back(static_cast<char>(b));
                ++i;
                continue;
            }
            const int want = continuation_count(b);
            if (want == 0)
            {
                append_replacement(out, 1);
                ++i;
                continue;
            }

            // 这一层只看"前缀是否已非法"，不急着读码点。第一续字节的范围
            // 是编码类别特有的（0xE0 后面只能 0xA0..，0xED 后面只能 0x80..
            // ，0xF0 后面只能 0x90..，0xF4 后面只能 0x80..0x8F），
            // 这些区间约束比"读全码点再判 overlong / 代理区"更早生效，
            // 也正是同一个非法三字节会被拆成 3 个 FFFD 的原因。
            // 三种失败的前进量不一样，必须分开记：
            // PrefixBad  首续字节超出合法区间（overlong / 代理 / 超限）
            // → 前进 **1**，让后续字节各自重新按规则解析。
            // `ED A0 80` = 3 个 FFFD 全靠这条。
            // NotCont    遇到非续字节
            // → 吞掉已收的 got 个（前进 1+got）。
            // `E4 B8 E4 B8 AD` 里第一个 E4 B8 后面跟的是 E4，
            // 不是续字节：这 2 个字节合起来算 1 个 FFFD，
            // 后面 E4 B8 AD 照常解码 → 全长 6，1 个 FFFD。
            // Truncated  数据耗尽
            // → 已收的合起来算 1 个 FFFD，直接结束。
            // 上一轮我把 NotCont 和 Truncated 也当成"前进 1"处理，
            // `utf8-trunc-then-valid` 就多出来一个 FFFD。
            enum class Bad : std::uint8_t
            {
                None = 0,
                PrefixBad,
                NotCont,
                Truncated
            };
            Bad bad = Bad::None;
            int got = 0;
            while (got < want)
            {
                if (i + 1 + static_cast<std::size_t>(got) >= n)
                {
                    bad = Bad::Truncated;
                    break;
                }
                const std::uint8_t c = p[i + 1 + static_cast<std::size_t>(got)];
                if ((c & 0xC0) != 0x80)
                {
                    bad = Bad::NotCont;
                    break;
                }
                if (got == 0)
                {
                    // 首续字节的取值区间，决定这是不是 overlong / 代理 / 超限。
                    const std::uint8_t lo = (b == 0xE0) ? 0xA0 :
                                            (b == 0xED) ? 0x80 :
                                            (b == 0xF0) ? 0x90 :
                                            (b == 0xF4) ? 0x80 :
                                                          0x80;
                    const std::uint8_t hi = (b == 0xED) ? 0x9F : (b == 0xF4) ? 0x8F : 0xBF;
                    if (c < lo || c > hi)
                    {
                        bad = Bad::PrefixBad;
                        break;
                    }
                }
                ++got;
            }

            const auto advance = static_cast<std::size_t>(got) + 1;
            switch (bad)
            {
            case Bad::PrefixBad:
                append_replacement(out, 1);
                ++i;  // 只前进 1：后面的字节各自重新判定。
                continue;
            case Bad::NotCont:
                append_replacement(out, 1);
                i += advance;  // 吞掉已收的续字节。
                continue;
            case Bad::Truncated:
                append_replacement(out, 1);
                return out;  // 数据没了，后面没有东西可解。
            case Bad::None: break;
            }

            out.append(reinterpret_cast<const char *>(p + i), advance);
            i += advance;
        }
        return out;
    }

}  // namespace tethrlink::aux
