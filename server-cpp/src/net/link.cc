#include "net/link.hh"

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace tethrlink::link
{

    namespace
    {

        namespace fs = std::filesystem;

        /**
 * 传统 Linux ioctl，取接口的主 IPv4 地址 / 掩码。
 * 只用标准库 + 系统调用，不引第三方、不 shell 出去。
 */
        constexpr unsigned long kSiocGifAddr = 0x8915;
        constexpr unsigned long kSiocGifNetmask = 0x891B;

        /**
 * 一个 USB 设备的 sysfs 路径一定会经过一段名为 "usb"+总线号的目录
 * （如 "usb1"），由内核 USB 子系统插入 —— 绝不会是别的组件的子串。
 * 匹配整段（而不是裸的子串 "usb"）可以避开厂商/设备名里恰好含 "usb"
 * 造成的误判。
 */
        [[nodiscard]] auto is_usb_path_segment(std::string_view part) noexcept -> bool
        {
            /** 必须整个等于 "usb" + 至少一位数字。 */
            if (part.size() < 4 || part[0] != 'u' || part[1] != 's' || part[2] != 'b')
                return false;
            return std::all_of(part.begin() + 3, part.end(),
                               [](char c) { return c >= '0' && c <= '9'; });
        }

        /** 解析后的 `.../device` 路径是否经过 USB 总线段。 */
        [[nodiscard]] auto is_usb_device_path(const fs::path &path) noexcept -> bool
        {
            for (const auto &part : path)
                if (is_usb_path_segment(part.string()))
                    return true;
            return false;
        }

        /**
 * 虚拟/容器网卡前缀：这些接口不是"这台机器接在哪张物理网上"，
 * 往它们上面广播既没人听，还会把主机名和端口撒进 docker 网桥里。
 */
        constexpr std::string_view kVirtualIfacePrefixes[] = {
            "lo",     "docker", "podman", "veth", "br-", "virbr",    "vmnet",     "tun",
            "tap",    "utun",   "wg",     "zt",   "et",  "easytier", "tailscale", "netbird",
            "nebula", "ham",    "vpn",    "ppp",  "cni", "flannel",  "kube",
        };

        /**
 * 虚拟组网 / VPN 隧道接口前缀（Tailscale / EasyTier / ZeroTier / WireGuard /
 * OpenVPN / NetBird / Nebula / Hamachi 等），用于自动放行其虚拟子网并识别广域隧道。
 */
        constexpr std::string_view kVpnOverlayPrefixes[] = {
            "tun",     "tap", "utun",   "tailscale", "wg",  "zt",       "et",      "easytier",
            "netbird", "wt",  "nebula", "ham",       "vpn", "nordlynx", "mullvad", "ppp",
        };

        [[nodiscard]] auto has_virtual_prefix(std::string_view name) noexcept -> bool
        {
            for (const auto prefix : kVirtualIfacePrefixes)
                if (name.starts_with(prefix))
                    return true;
            return false;
        }

        [[nodiscard]] auto is_container_or_bridge_iface(std::string_view name) noexcept -> bool
        {
            constexpr std::string_view kExcluded[] = {
                "lo", "docker", "podman", "veth", "br-", "virbr", "vmnet", "cni", "flannel", "kube",
            };
            for (const auto prefix : kExcluded)
                if (name.starts_with(prefix))
                    return true;
            return false;
        }

        /** 读 sysfs 下排好序的接口名。读不到返回空（不是错误：容器里可能没有）。 */
        [[nodiscard]] auto sorted_iface_names(const std::string &root) -> std::vector<std::string>
        {
            std::vector<std::string> names;
            std::error_code ec;
            fs::directory_iterator it(root, ec);
            if (ec)
                return names;
            for (const auto &entry : it)
                names.push_back(entry.path().filename().string());
            std::sort(names.begin(), names.end());
            return names;
        }

        /**
 * 调 ioctl 取 ifreq 里的 IPv4 四字节（位于 sockaddr_in 的 sin_addr 处）。
 * 每调一次开一个 socket：这种查询是低频的（accept 时、发现广播时），
 * 复用 socket 省下的那点开销不值得引入并发状态。
 */
        [[nodiscard]] auto query_ifreq(const std::string &ifname, unsigned long request)
            -> std::optional<net::Ipv4>
        {
            if (ifname.empty() || ifname.size() >= IFNAMSIZ)
                return std::nullopt;

            const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return std::nullopt;

            ifreq req{};
            /**
     * 用 memcpy 而不是 strcpy：ifname 已经检查过长度，但显式拷贝更容易看出
     * "这里没有终止符问题"。
     */
            std::copy_n(ifname.c_str(), ifname.size() + 1, req.ifr_name);

            const int rc = ::ioctl(fd, request, &req);
            ::close(fd);
            if (rc < 0)
            {
                // 没有 IPv4 地址（ENODEV / EADDRNOTAVAIL），或者接口在枚举和查询
                // 之间消失了（检查途中拔线）。
                return std::nullopt;
            }

            // sin_addr 是网络序，直接当 32 位整数读出来就是"地址的数值"。
            // 不用 inet_ntoa：那返回静态缓冲区，多线程下会互相踩。
            // ifr_addr 的声明类型是 `struct sockaddr`，但 ioctl 实际写进去的是
            // `struct sockaddr_in`。两者 union 在同一个 ifreq 里，所以这里必须
            // 按 sockaddr_in 解读 —— 直接访问 `req.ifr_addr.sin_addr` 编译器会拒。
            sockaddr_in sin{};
            static_assert(sizeof(sin) <= sizeof(req.ifr_addr), "sockaddr_in 不该比 ifr_addr 大");
            std::memcpy(&sin, &req.ifr_addr, sizeof(sin));

            // ntohl 把网络序转成主机序；在主机序里 10.0.0.1 就是 0x0A000001，
            // 与 Ipv4::parse 的构造方式一致。
            return net::Ipv4{ntohl(sin.sin_addr.s_addr)};
        }

        /** 从 SIOCGIFADDR/SIOCGIFNETMASK 拼出网段。 */
        [[nodiscard]] auto iface_network_via_ioctl(const std::string &ifname)
            -> std::optional<net::Ipv4Net>
        {
            auto addr = query_ifreq(ifname, kSiocGifAddr);
            if (!addr)
                return std::nullopt;
            auto mask = query_ifreq(ifname, kSiocGifNetmask);
            if (!mask)
                return std::nullopt;
            return net::from_addr_and_mask(*addr, *mask);
        }

        /**
 * 配置文件补充（追加，不覆盖环境变量）：
 * ~/.config/tethrlink/allow_peers，每行一个网段，# 开头为注释。
 * 用途：无线副屏（平板在另一个网段）时不必重启服务端、也不必改启动脚本。
 */
        [[nodiscard]] auto allow_peers_extra() -> std::string
        {
            const char *home = std::getenv("HOME");
            if (home == nullptr || *home == '\0')
                return {};
            std::ifstream in(fs::path(home) / ".config" / "tethrlink" / "allow_peers");
            if (!in)
                return {};
            std::string joined;
            std::string line;
            while (std::getline(in, line))
            {
                // 去掉首尾空白
                const auto b = line.find_first_not_of(" \t\r");
                if (b == std::string::npos)
                    continue;
                const auto e = line.find_last_not_of(" \t\r");
                const std::string item = line.substr(b, e - b + 1);
                if (item.empty() || item[0] == '#')
                    continue;
                if (!joined.empty())
                    joined.push_back(',');
                joined += item;
            }
            return joined;
        }

        [[nodiscard]] auto env_or_empty(const char *name) -> std::optional<std::string>
        {
            const char *v = std::getenv(name);
            if (v == nullptr)
                return std::nullopt;
            return std::string(v);
        }

        [[nodiscard]] auto trim(std::string_view s) -> std::string
        {
            const auto b = s.find_first_not_of(" \t\r\n");
            if (b == std::string_view::npos)
                return {};
            const auto e = s.find_last_not_of(" \t\r\n");
            return std::string(s.substr(b, e - b + 1));
        }

        /** 把字符串按逗号切成条目，跳过空项。 */
        [[nodiscard]] auto split_comma(std::string_view raw) -> std::vector<std::string>
        {
            std::vector<std::string> out;
            std::size_t start = 0;
            while (start <= raw.size())
            {
                const auto comma = raw.find(',', start);
                const auto piece =
                    raw.substr(start, comma == std::string_view::npos ? std::string_view::npos :
                                                                        comma - start);
                auto item = trim(piece);
                if (!item.empty())
                    out.push_back(std::move(item));
                if (comma == std::string_view::npos)
                    break;
                start = comma + 1;
            }
            return out;
        }

        [[nodiscard]] auto effective_lookup(const SysfsContext &ctx) -> AddressLookup
        {
            if (ctx.lookup)
                return ctx.lookup;
            return [](const std::string &name) { return interface_ipv4_address(name); };
        }

    }  // namespace

    // ── 覆盖参数校验 ────────────────────────────────────────────────────────────

    auto resolve_tether_subnet(std::optional<std::string> raw) -> std::optional<net::Ipv4Net>
    {
        if (!raw)
            return std::nullopt;
        const auto candidate = trim(*raw);
        if (candidate.empty())
            return std::nullopt;

        // strict=true：带主机位的 "192.168.42.5/24" 也不算网段声明。
        // 这里没有日志设施，调用方（override_network 的宿主）自己打 ——
        // 但为了保持"每个分支都出声"的语义，返回值之外还给一个原因。
        // 具体原因由调用方通过 verbose 版本拿，见 tether_subnet_reject_reason。
        auto net = net::parse_net_strict(candidate);
        if (!net)
            return std::nullopt;

        // 地址是纯 IPv4（Ipv4Net 只可能是 v4），所以"版本=4"这条天然满足，
        // 不需要额外的版本判断。

        if (!net->network.is_non_routable() || net->prefix_len() < 16)
            return std::nullopt;
        return net;
    }

    auto override_network() -> std::optional<net::Ipv4Net>
    {
        return resolve_tether_subnet(env_or_empty("TETHRLINK_TETHER_SUBNET"));
    }

    auto resolve_allowed_peers(std::optional<std::string> raw) -> std::vector<net::Ipv4Net>
    {
        std::string text;
        if (raw)
        {
            text = *raw;
        }
        else
        {
            if (auto env = env_or_empty("TETHRLINK_ALLOW_PEERS"))
                text = *env;
            const auto extra = allow_peers_extra();
            if (!extra.empty())
            {
                if (!text.empty())
                    text.push_back(',');
                text += extra;
            }
        }

        if (trim(text).empty())
            return {};

        // 100.64.0.0/10 是 CGNAT 段（Tailscale / ZeroTier 自建网段都落在这里）：
        // 它不是 RFC1918 私网（is_non_routable 也不认它），但同样是"非公网可路由"
        // 的地址，且天然宽于 /16，按下面的通用规则会被误拒。
        // 显式放行这一个 /10，其余仍要求不宽于 /16。
        const auto cgnat = net::parse_net("100.64.0.0/10");

        std::vector<net::Ipv4Net> networks;
        for (const auto &item : split_comma(text))
        {
            auto net = net::parse_net(item);
            if (!net)
                continue;  // 非法项逐个跳过，不影响其余项
            const bool is_cgnat_subnet = cgnat && cgnat->prefix_len() <= net->prefix_len()
                                      && cgnat->contains(net->network)
                                      && net->broadcast().value <= cgnat->broadcast().value;
            if (!net->network.is_non_routable() && !is_cgnat_subnet)
                continue;
            // 不比 /16 更宽；CGNAT 段本身是 /10，所以豁免。
            if (net->prefix_len() < 16 && !is_cgnat_subnet)
                continue;
            networks.push_back(*net);
        }
        return networks;
    }

    // ── sysfs 枚举 ──────────────────────────────────────────────────────────────

    auto usb_interface_names(const std::string &sysfs_root) -> std::vector<std::string>
    {
        std::vector<std::string> names;
        for (const auto &name : sorted_iface_names(sysfs_root))
        {
            std::error_code ec;
            // resolve 失败 = 没有 "device" 链接（lo、docker 网桥），跳过。
            const auto resolved = fs::canonical(fs::path(sysfs_root) / name / "device", ec);
            if (ec)
                continue;
            if (is_usb_device_path(resolved))
                names.push_back(name);
        }
        return names;
    }

    auto interface_ipv4_address(const std::string &ifname) -> std::optional<net::Ipv4>
    {
        return query_ifreq(ifname, kSiocGifAddr);
    }

    auto interface_ipv4_network(const std::string &ifname) -> std::optional<net::Ipv4Net>
    {
        return iface_network_via_ioctl(ifname);
    }

    auto usb_tether_networks(const SysfsContext &ctx) -> std::vector<net::Ipv4Net>
    {
        std::vector<net::Ipv4Net> networks;
        /** 网段查询优先用 network_lookup（测试注入），否则走真实 ioctl。 */
        for (const auto &name : usb_interface_names(ctx.root))
        {
            auto net = ctx.network_lookup ? ctx.network_lookup(name) : interface_ipv4_network(name);
            if (net)
                networks.push_back(*net);
        }
        return networks;
    }

    auto is_vpn_overlay_iface(std::string_view name) noexcept -> bool
    {
        if (name.empty() || is_container_or_bridge_iface(name))
            return false;
        // 避免把真实物理以太网（eth0 / enp* / enx*）误判为 EasyTier 的 "et*" 接口：
        // "et" 仅匹配 et0..et9 / et-* / et_* / easytier*，排除 "eth*"。
        if (name.starts_with("eth"))
            return false;
        for (const auto prefix : kVpnOverlayPrefixes)
            if (name.starts_with(prefix))
                return true;
        return false;
    }

    auto vpn_overlay_networks(const SysfsContext &ctx) -> std::vector<net::Ipv4Net>
    {
        std::vector<net::Ipv4Net> networks;
        const auto cgnat = net::parse_net("100.64.0.0/10");

        for (const auto &name : sorted_iface_names(ctx.root))
        {
            if (is_container_or_bridge_iface(name))
                continue;
            // 仅看软件虚拟接口（没有物理 device 符号链接），避免误伤物理 PCI/USB 网卡。
            std::error_code ec;
            const bool has_hw_device = fs::exists(fs::path(ctx.root) / name / "device", ec);
            if (has_hw_device)
                continue;
            if (!is_vpn_overlay_iface(name))
                continue;

            auto net = ctx.network_lookup ? ctx.network_lookup(name) : interface_ipv4_network(name);
            if (!net)
                continue;

            const auto addr = net->network;
            if (addr.is_loopback() || addr.is_link_local() || addr.is_unspecified())
                continue;

            // 点对点 VPN（如 Tailscale /32、WireGuard /32）只配本机单 IP 掩码：
            // CGNAT 段放宽至 100.64.0.0/10，RFC1918 私网放宽至所属 /24。
            if (net->prefix_len() == 32)
            {
                if (addr.is_cgnat() && cgnat)
                {
                    networks.push_back(*cgnat);
                    continue;
                }
                if (addr.is_rfc1918())
                {
                    networks.push_back(net::Ipv4Net{
                        net::Ipv4{addr.value & 0xFFFFFF00u},
                        static_cast<std::uint8_t>(24),
                    });
                    continue;
                }
            }

            const bool is_cgnat_subnet = cgnat && cgnat->prefix_len() <= net->prefix_len()
                                      && cgnat->contains(net->network)
                                      && net->broadcast().value <= cgnat->broadcast().value;
            if (!net->network.is_non_routable() && !is_cgnat_subnet)
                continue;
            if (net->prefix_len() < 16 && !is_cgnat_subnet)
                continue;
            networks.push_back(*net);
        }
        return networks;
    }

    auto is_vpn_overlay_peer(std::optional<std::string> addr, const SysfsContext &ctx) -> bool
    {
        if (!addr || addr->empty())
            return false;
        const auto ip = net::Ipv4::parse(trim(*addr));
        if (!ip || ip->is_loopback())
            return false;
        for (const auto &net : vpn_overlay_networks(ctx))
            if (net.contains(*ip))
                return true;
        return false;
    }

    auto usb_tether_source_addresses(const SysfsContext &ctx) -> std::vector<net::Ipv4>
    {
        std::vector<net::Ipv4> addresses;
        const auto lookup = effective_lookup(ctx);
        for (const auto &name : usb_interface_names(ctx.root))
            if (auto addr = lookup(name))
                addresses.push_back(*addr);
        return addresses;
    }

    auto lan_source_addresses(const SysfsContext &ctx) -> std::vector<net::Ipv4>
    {
        std::vector<net::Ipv4> addresses;
        const auto lookup = effective_lookup(ctx);
        const auto cgnat = net::parse_net("100.64.0.0/10");

        for (const auto &name : sorted_iface_names(ctx.root))
        {
            if (has_virtual_prefix(name))
                continue;
            // 没有 `device` 链接 = 软件接口（lo、docker0、tailscale0…）。
            // Wi-Fi 与 PCI 网口都有，而且都挂在 PCI 路径下，所以这里既排除
            // 虚拟接口，也排除掉再次混进来的 USB 共享网卡。
            std::error_code ec;
            const auto resolved = fs::canonical(fs::path(ctx.root) / name / "device", ec);
            if (ec)
                continue;
            if (is_usb_device_path(resolved))
                continue;  // USB 共享网卡由另一条路负责
            const auto addr = lookup(name);
            if (!addr)
                continue;
            if (addr->is_loopback() || addr->is_link_local() || addr->is_unspecified())
                continue;
            if (cgnat && cgnat->contains(*addr))
                continue;
            addresses.push_back(*addr);
        }
        return addresses;
    }

    auto is_tether_peer(std::optional<std::string> addr, const SysfsContext &ctx) -> bool
    {
        if (!addr || addr->empty())
            return false;
        const auto ip = net::Ipv4::parse(trim(*addr));
        if (!ip)
            return false;
        if (ip->is_loopback())
            return true;

        /** 显式放行名单（SSH / 跨网段接入用）。默认空 = 不放行任何非 USB 网段。 */
        for (const auto &net : resolve_allowed_peers())
            if (net.contains(*ip))
                return true;

        if (auto override = override_network())
            return override->contains(*ip);

        for (const auto &net : usb_tether_networks(ctx))
            if (net.contains(*ip))
                return true;

        /** 自动放行本机已激活的虚拟组网 / VPN 接口子网（EasyTier / Tailscale / ZeroTier / WireGuard 等）。 */
        for (const auto &net : vpn_overlay_networks(ctx))
            if (net.contains(*ip))
                return true;
        return false;
    }

    auto tether_broadcast_addresses(const SysfsContext &ctx) -> std::vector<net::Ipv4>
    {
        if (auto override = override_network())
            return {override->broadcast()};
        std::vector<net::Ipv4> out;
        for (const auto &net : usb_tether_networks(ctx))
            out.push_back(net.broadcast());
        return out;
    }

    auto describe_tether_subnet(const SysfsContext &ctx) -> std::string
    {
        if (auto override = override_network())
            return override->to_string() + " (TETHRLINK_TETHER_SUBNET override)";
        const auto names = usb_interface_names(ctx.root);
        if (names.empty())
            return "no USB-tethered interface detected";
        std::string out;
        for (const auto &iface : names)
        {
            if (!out.empty())
                out += ", ";
            out += iface;
            if (auto net = interface_ipv4_network(iface))
            {
                out += ':';
                out += net->to_string();
            }
            else
            {
                out += ":(no IPv4 yet)";
            }
        }
        return out;
    }

}  // namespace tethrlink::link
