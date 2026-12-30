#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace tethrlink::net
{

    /**
 * 一个 IPv4 地址。int 形式与网络序无关（就是主机序的数值），
 * 这样掩码运算和比较都直观。
 */
    struct Ipv4
    {
        std::uint32_t value = 0;

        [[nodiscard]] constexpr auto operator==(const Ipv4 &) const noexcept -> bool = default;

        /**
     * "a.b.c.d" → 地址。任何不合法输入返回 nullopt。
     * 严格：四段、每段 0..255、不允许前导零（"010.1.1.1" 是非法输入，
     * **不是**八进制 —— 前导零在这里没有任何特殊含义）。
     * 这个严格度必须守住：解析得比对方宽松，等于凭空放行了一条本该被拒
     * 的路径。
     */
        [[nodiscard]] static auto parse(std::string_view text) noexcept -> std::optional<Ipv4>;

        /** 给日志用。 */
        [[nodiscard]] auto to_string() const -> std::string;

        [[nodiscard]] constexpr auto is_loopback() const noexcept -> bool
        {
            // 127.0.0.0/8
            return (value >> 24) == 127;
        }
        [[nodiscard]] constexpr auto is_link_local() const noexcept -> bool
        {
            // 169.254.0.0/16
            return (value >> 16) == 0xA9FE;
        }
        [[nodiscard]] constexpr auto is_unspecified() const noexcept -> bool { return value == 0; }
        [[nodiscard]] constexpr auto is_multicast() const noexcept -> bool
        {
            // 224.0.0.0/4
            return (value >> 28) == 0xE;
        }

        /**
     * "不该出现在公网路由表里"的网段集合。
     * 注意它**不是** RFC1918：除了 RFC1918 三段，还包含 loopback、
     * link-local、0.0.0.0/8、240.0.0.0/4、198.18.0.0/15、192.0.0.0/24、
     * 192.88.99.0/24 等，**但不含** 100.64.0.0/10（CGNAT）。
     * CGNAT 被刻意排除、由 is_cgnat() 单独判：`resolve_tether_subnet`
     * 用 `!is_non_routable() || prefix_len < 16` 做拒绝条件，
     * 而 USB 共享网段恰恰常在 CGNAT 里 —— 把它算进来会把合法的 tether
     * 网段一起拒掉。
     */
        [[nodiscard]] constexpr auto is_non_routable() const noexcept -> bool
        {
            // RFC1918
            if (is_rfc1918())
                return true;
            // loopback 127.0.0.0/8
            if (is_loopback())
                return true;
            // link-local 169.254.0.0/16
            if (is_link_local())
                return true;
            // 0.0.0.0/8（含 unspecified）
            if ((value >> 24) == 0)
                return true;
            // 240.0.0.0/4（含 255.255.255.255 的 limited broadcast）
            if ((value >> 28) == 0xF)
                return true;
            // 198.18.0.0/15 基准测试段
            if ((value >> 17) == (0xC6120000U >> 17))
                return true;
            // 192.0.0.0/24 IETF 协议分配
            if ((value >> 8) == 0xC00000U)
                return true;
            // 192.88.99.0/24 6to4 中继（旧保留段）
            if (value == 0xC0586300U)
                return true;
            return false;
        }

        /**
     * 100.64.0.0/10 —— Tailscale / ZeroTier 的自建网段都落在这里。
     * 单列出来，因为上面 is_non_routable() 不含它，而 allow_peers 要放行它。
     */
        [[nodiscard]] constexpr auto is_cgnat() const noexcept -> bool
        {
            return (value >> 22) == (0x64400000U >> 22);
        }

        /** RFC1918 三段，不做别的。给"我要的是真正的内网"的调用方用。 */
        [[nodiscard]] constexpr auto is_rfc1918() const noexcept -> bool
        {
            return (value >> 24) == 10 ||     // 10.0.0.0/8
                   (value >> 20) == 0xAC1 ||  // 172.16.0.0/12
                   (value >> 16) == 0xC0A8;   // 192.168.0.0/16
        }
    };

    /**
 * 一个 IPv4 网段：地址 + 前缀长度。构造时总是**规范化**（主机位清零），
 * 与 `ip_network(..., strict=False)` 一致；strict=True 的检查放在
 * 单独的 `try_parse_strict` 里，因为那是"输入校验"而不是"网段表示"。
 */
    struct Ipv4Net
    {
        Ipv4 network{};
        std::uint8_t prefix = 0;

        [[nodiscard]] constexpr auto operator==(const Ipv4Net &) const noexcept -> bool = default;

        [[nodiscard]] constexpr auto netmask() const noexcept -> std::uint32_t
        {
            // prefix == 0 时掩码是 0，不能写 (0xFFFFFFFF << 32) —— 那是 UB。
            return prefix == 0 ? 0U : (0xFFFFFFFFU << (32 - prefix));
        }

        [[nodiscard]] constexpr auto contains(Ipv4 ip) const noexcept -> bool
        {
            return (ip.value & netmask()) == network.value;
        }

        /** 本网段的广播地址（全主机位为 1）。 */
        [[nodiscard]] constexpr auto broadcast() const noexcept -> Ipv4
        {
            return Ipv4{network.value | ~netmask()};
        }

        /** 是否比 `other` 更宽（前缀更短）。用于"C段不许比 /16 更宽"这类判断。 */
        [[nodiscard]] constexpr auto prefix_len() const noexcept -> int
        {
            return static_cast<int>(prefix);
        }

        [[nodiscard]] auto to_string() const -> std::string;
    };

    /**
 * "a.b.c.d/len" → 网段，主机位**允许**非零（等价 strict=False）。
 * 前缀长度越界、地址非法、缺 `/` 都返回 nullopt。
 */
    [[nodiscard]] auto parse_net(std::string_view text) noexcept -> std::optional<Ipv4Net>;

    /**
 * 同上，但主机位非零时**拒绝**（等价 strict=True）。
 * 用于校验用户手写的配置：`192.168.42.5/24` 是一个地址，不是网段声明。
 */
    [[nodiscard]] auto parse_net_strict(std::string_view text) noexcept -> std::optional<Ipv4Net>;

    /**
 * 从"地址 + 点分掩码"构造网段，对应 ioctl 拿到的 SIOCGIFADDR/NETMASK 结果。
 * 掩码必须是**连续**的（全 1 后跟全 0），否则返回 nullopt —— 内核里理论上
 * 不会出现非连续掩码，但既然是从系统读来的，就不能假设它一定规整。
 */
    [[nodiscard]] auto from_addr_and_mask(Ipv4 addr, Ipv4 mask) noexcept -> std::optional<Ipv4Net>;

    /** 掩码的"/len"形式。非连续掩码返回 -1。 */
    [[nodiscard]] constexpr auto mask_to_prefix(std::uint32_t mask) noexcept -> int
    {
        // 连续掩码的特征：取反后加一，结果必须是 2 的幂（或 0）。
        const std::uint32_t inv = ~mask;
        if ((inv & (inv + 1)) != 0)
            return -1;
        int bits = 0;
        for (std::uint32_t m = mask; (m & 0x80000000U) != 0; m <<= 1)
            ++bits;
        return bits;
    }

}  // namespace tethrlink::net
