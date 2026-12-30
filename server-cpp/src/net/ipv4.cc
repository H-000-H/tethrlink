#include "net/ipv4.hh"

#include <charconv>

namespace tethrlink::net
{

    namespace
    {

        /**
 * 解析一段十进制八位组。严格：1~3 位数字、无前导零（除非就是 "0"）、0..255。
 * 前导零为什么必须拒：`inet_pton` 也拒（它不做八进制解释），而 GLIBC 的
 * `inet_aton` 会把它当八进制 —— 两者行为不同。如果这里允许 "010"，
 * 同一个配置串在 C++ 侧解析成 10、在别处解析成 8，过滤结果就会不一致。
 */
        [[nodiscard]] auto parse_octet(std::string_view s, std::size_t &pos,
                                       std::uint8_t &out) noexcept -> bool
        {
            const std::size_t start = pos;
            unsigned value = 0;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
            {
                value = value * 10 + static_cast<unsigned>(s[pos] - '0');
                ++pos;
                if (pos - start > 3)
                    return false;
            }
            const std::size_t len = pos - start;
            if (len == 0 || value > 255)
                return false;
            /** "0" 合法，"00" / "01" 不合法。 */
            if (len > 1 && s[start] == '0')
                return false;
            out = static_cast<std::uint8_t>(value);
            return true;
        }

    }  // namespace

    auto Ipv4::parse(std::string_view text) noexcept -> std::optional<Ipv4>
    {
        if (text.empty())
            return std::nullopt;
        std::uint8_t octets[4]{};
        std::size_t pos = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (i > 0)
            {
                if (pos >= text.size() || text[pos] != '.')
                    return std::nullopt;
                ++pos;
            }
            if (!parse_octet(text, pos, octets[i]))
                return std::nullopt;
        }
        if (pos != text.size())
            return std::nullopt;  // 尾巴上还有东西，比如 "1.2.3.4 "
        return Ipv4{(static_cast<std::uint32_t>(octets[0]) << 24)
                    | (static_cast<std::uint32_t>(octets[1]) << 16)
                    | (static_cast<std::uint32_t>(octets[2]) << 8)
                    | static_cast<std::uint32_t>(octets[3])};
    }

    auto Ipv4::to_string() const -> std::string
    {
        std::string out;
        out.reserve(15);
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            if (shift != 24)
                out.push_back('.');
            const auto part = (value >> shift) & 0xFFU;
            // 手写十进制：to_string 会分配，这里已经在 string 里了，
            // 用 to_chars 直接写进缓冲区省一次临时对象。
            char buf[3];
            const auto res = std::to_chars(buf, buf + sizeof(buf), part);
            out.append(buf, res.ptr);
        }
        return out;
    }

    auto Ipv4Net::to_string() const -> std::string
    {
        std::string out = network.to_string();
        out.push_back('/');
        char buf[3];
        const auto res = std::to_chars(buf, buf + sizeof(buf), prefix);
        out.append(buf, res.ptr);
        return out;
    }

    auto parse_net(std::string_view text) noexcept -> std::optional<Ipv4Net>
    {
        const auto slash = text.find('/');
        if (slash == std::string_view::npos)
        {
            // 没有 `/` 就按 /32（单地址）处理 —— 少写一个 /32 是很常见的笔误，
            // 直接拒绝反而更难用。
            auto addr = Ipv4::parse(text);
            if (!addr)
                return std::nullopt;
            return Ipv4Net{.network = *addr, .prefix = 32};
        }

        auto addr = Ipv4::parse(text.substr(0, slash));
        if (!addr)
            return std::nullopt;

        const auto prefix_text = text.substr(slash + 1);
        if (prefix_text.empty() || prefix_text.size() > 2)
            return std::nullopt;
        int prefix = 0;
        for (const char c : prefix_text)
        {
            if (c < '0' || c > '9')
                return std::nullopt;
            prefix = prefix * 10 + (c - '0');
        }
        if (prefix < 0 || prefix > 32)
            return std::nullopt;

        const auto p = static_cast<std::uint8_t>(prefix);
        Ipv4Net net{.network = *addr, .prefix = p};
        net.network.value &= net.netmask();  // 规范化：主机位清零
        return net;
    }

    auto parse_net_strict(std::string_view text) noexcept -> std::optional<Ipv4Net>
    {
        const auto slash = text.find('/');
        if (slash == std::string_view::npos)
            return parse_net(text);
        auto addr = Ipv4::parse(text.substr(0, slash));
        if (!addr)
            return std::nullopt;
        auto net = parse_net(text);
        if (!net)
            return std::nullopt;
        /** 主机位非零 = 这是"一个地址"而不是"一个网段声明"。 */
        if (addr->value != net->network.value)
            return std::nullopt;
        return net;
    }

    auto from_addr_and_mask(Ipv4 addr, Ipv4 mask) noexcept -> std::optional<Ipv4Net>
    {
        const int prefix = mask_to_prefix(mask.value);
        if (prefix < 0)
            return std::nullopt;
        Ipv4Net net{.network = addr, .prefix = static_cast<std::uint8_t>(prefix)};
        net.network.value &= net.netmask();
        return net;
    }

}  // namespace tethrlink::net
