#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/expected.hh"
#include "net/ipv4.hh"

namespace tethrlink::link
{

    /**
 * sysfs 网络接口根目录。做成参数（而非裸常量）是为了测试能指向假的目录树，
 * 而不是这台机器的真实接口。
 */
    inline constexpr std::string_view kSysfsNetRoot = "/sys/class/net";

    /** 查一个接口的主 IPv4 地址。测试可以注入假实现。 */
    using AddressLookup = std::function<std::optional<net::Ipv4>(const std::string &)>;

    /**
 * 查一个接口当前的 IPv4 网段。测试可以注入假实现。
 * 与 AddressLookup 分开，而不是合成一个"地址可推导网段"的函数：两种查询
 * 的签名本来就不同，硬合成会让掩码信息在"只给得出地址"的路径上丢失 ——
 * 只能猜 /24 或 /32，两种都会造出错误的网段。
 */
    using NetworkLookup = std::function<std::optional<net::Ipv4Net>(const std::string &)>;

    /**
 * 这些系统接口的入口收进一个结构体：测试时整体替换成假实现，
 * 而不是给每个函数挂一串默认参数。
 */
    struct SysfsContext
    {
        std::string root = std::string(kSysfsNetRoot);
        // 为空时用真实的 ioctl 实现。测试传自己的。
        AddressLookup lookup;
        // 为空时用真实的 ioctl 实现。只被 usb_tether_networks 用到。
        NetworkLookup network_lookup;
    };

    // ── 覆盖参数校验 ────────────────────────────────────────────────────────────

    /**
 * 校验 TETHRLINK_TETHER_SUBNET 的值，返回通过的网段或 nullopt（走自动检测）。
 * 没有可回退的默认网段，nullopt 不等于"用默认值"。
 * 只接受 IPv4 私网且不比 /16 更宽：IPv6 会静默拒掉所有真实 peer；
 * 0.0.0.0/0、公网段、整个 RFC1918 这类大扫把也拒绝 —— 这项存在的意义是
 * 放宽"哪个"小网段被信任，不是放宽"多少"。
 */
    [[nodiscard]] auto resolve_tether_subnet(std::optional<std::string> raw)
        -> std::optional<net::Ipv4Net>;

    /**
 * 生效中的覆盖网段，没有则 nullopt。
 * 每次都重新读环境变量、重新校验（不缓存），这样服务端启动后再 export
 * 或修改都能立刻生效。
 */
    [[nodiscard]] auto override_network() -> std::optional<net::Ipv4Net>;

    /**
 * 解析 `TETHRLINK_ALLOW_PEERS`：逗号分隔的网段白名单。
 * 用途：SSH 隧道 / 跨网段接入。默认策略是"只服务 USB 共享网段的设备"，
 * 因为一旦允许输入注入就等于让别人操控这台机器。但纯 USB 的限制挡住两种
 * 正当用法：
 * - SSH 反向隧道（`ssh -R 51137:127.0.0.1:51137 laptop`）：源地址是
 * 127.0.0.1，本来就被 loopback 规则放行，不需要这个开关；
 * - 局域网 / VPN / 中转机接入：源地址既不是 loopback 也不是 USB 网段，
 * 只能显式放行。
 * 安全取向：**默认关闭**，只有显式设置才生效；每个网段都必须是私网且不比
 * /16 更宽（和 TETHRLINK_TETHER_SUBNET 同一把尺子），避免手滑写成
 * 0.0.0.0/0 把整个网络敞开。非法项逐个跳过并告警，不影响其余项。
 * 不缓存：每次调用重新读环境变量和配置文件。
 */
    [[nodiscard]] auto resolve_allowed_peers(std::optional<std::string> raw = std::nullopt)
        -> std::vector<net::Ipv4Net>;

    // ── sysfs 枚举 ──────────────────────────────────────────────────────────────

    /**
 * 挂在 USB 上的网络接口名，按名字排序 —— sysfs 的目录顺序不稳定，
 * 不排序会让日志和同一条链路的前后两次打印对不上。
 * 不说明这些接口当前有没有 IPv4 地址 —— 线可能插着但共享还没开。
 * 需要"现在能服务"的调用方要再配 `interface_ipv4_network()`。
 */
    [[nodiscard]] auto usb_interface_names(const std::string &sysfs_root)
        -> std::vector<std::string>;

    /**
 * 接口的主 IPv4 地址，没有（共享未开）或接口不存在时返回 nullopt。
 * 用传统 ioctl（SIOCGIFADDR / SIOCGIFNETMASK），不引第三方库、不 shell 出去。
 * 只报主地址，而 USB 共享链路本来也只有一个。
 */
    [[nodiscard]] auto interface_ipv4_address(const std::string &ifname)
        -> std::optional<net::Ipv4>;

    /** 接口当前配置的 IPv4 网段。 */
    [[nodiscard]] auto interface_ipv4_network(const std::string &ifname)
        -> std::optional<net::Ipv4Net>;

    /**
 * 所有当前有 IPv4 地址的 USB 接口的网段。
 * 每次都重新走 sysfs、重新读地址 —— 刻意不缓存 —— 因为线会拔插、共享
 * 常常在服务端启动之后才开。还没拿到 IPv4 地址的接口直接略过，不是错误：
 * 一个都不合格时调用方只服务 loopback，那是对的。
 */
    [[nodiscard]] auto usb_tether_networks(const SysfsContext &ctx = {})
        -> std::vector<net::Ipv4Net>;

    /**
 * 接口名是否属于虚拟组网 / VPN 隧道接口（Tailscale、EasyTier、ZeroTier、
 * WireGuard、OpenVPN、NetBird、Nebula 等）。
 * 排除容器/虚拟机网桥（docker/podman/veth/br-/virbr/vmnet/cni/flannel/kube）。
 */
    [[nodiscard]] auto is_vpn_overlay_iface(std::string_view name) noexcept -> bool;

    /**
 * 所有当前已激活且配置了 IPv4 地址的虚拟组网 / VPN 接口网段。
 * 点对点 /32 接口（如 Tailscale 100.x/32、WireGuard /32）会自动放宽到其所在
 * CGNAT（100.64.0.0/10）或私网 /24，以便与同一虚拟网内的对端互通。
 */
    [[nodiscard]] auto vpn_overlay_networks(const SysfsContext &ctx = {})
        -> std::vector<net::Ipv4Net>;

    /** `addr` 是否落在本机任意已激活的虚拟组网 / VPN 接口网段内。 */
    [[nodiscard]] auto is_vpn_overlay_peer(std::optional<std::string> addr,
                                           const SysfsContext &ctx = {}) -> bool;

    /**
 * 所有当前有 IPv4 地址的 USB 接口的**可绑定源地址**。
 * 发现广播靠它：绑到一个这样的地址上再发受限广播（255.255.255.255），
 * bind 会把发包路由钉死在这个接口上（因此绝不会漏到 Wi-Fi），而受限广播
 * 送达 Android 的 UDP socket 比定向子网广播（如 10.125.32.255）可靠得多。
 * 定向广播路由是对的，但 Android 实测更容易丢，这就是"App 明明开着、
 * 发现却静默失效"的成因。
 * 每次调用重新枚举 —— 从不缓存 —— 因为共享接口是临时的：换个 USB 口、
 * 重开共享、Android 重新协商 DHCP 都会给出新的 ifname 和/或地址
 * （开发机实测三个不同接口名各自用了三个会话）。调用方必须把"地址已经
 * 消失"（比如 bind 报 EADDRNOTAVAIL）当作常规情况而不是致命错误。
 */
    [[nodiscard]] auto usb_tether_source_addresses(const SysfsContext &ctx = {})
        -> std::vector<net::Ipv4>;

    /**
 * 本机在**普通局域网**上可用的 IPv4 源地址（用于发现广播）。
 * 与 usb_tether_source_addresses() 的分工：
 * - USB 共享：靠"网卡是否挂在 USB 上"识别；
 * - 局域网（Wi-Fi / 有线）：靠"网卡挂在 PCI 上"识别 —— Wi-Fi 与板载网口
 * 在 Linux 上都挂在 PCI 总线下（实测 `wlo1 -> .../0000:00:14.3`），
 * 而 docker 网桥这类软件接口**根本没有 `device` 链接**。
 * 以前发现广播只发 USB 共享网段（出于"别把主机名泄露到 Wi-Fi"的考虑），
 * 结果 Wi-Fi 接入的客户端一条广播都收不到，表现是"Wi-Fi 模式永远在扫描"。
 * 现在默认把局域网接口也算进来 —— 端口能连上本来就意味着对端已经知道地址。
 * 排除：CGNAT 100.64.0.0/10、通配/回环/link-local 段、
 * kVirtualIfacePrefixes 里的软件接口。
 */
    [[nodiscard]] auto lan_source_addresses(const SysfsContext &ctx = {}) -> std::vector<net::Ipv4>;

    /**
 * `addr` 是否只能通过 USB 线到达（或者是本机）。
 * 放行 loopback 是为了让本地诊断工具和测试脚本继续可用；loopback 上的
 * peer 本来就已经以这个用户身份在跑了。
 * 如果 TETHRLINK_TETHER_SUBNET 设置且合法，它**完全**优先 —— 运维已经
 * 明确表示自动检测搞不定这台设备，那就信他的答案而不是去检测。否则把
 * `addr` 和这次调用时现枚举的每个 USB 接口的 IPv4 子网比对。
 * Wi-Fi、docker 网桥以及其它一切仍然拒绝，因为那些接口都不挂在 USB 上，
 * 不管它们的子网看起来多"本地"。
 */
    [[nodiscard]] auto is_tether_peer(std::optional<std::string> addr, const SysfsContext &ctx = {})
        -> bool;

    /**
 * 发现公告该发到哪：每个当前有 IPv4 地址的 USB 接口的广播地址。
 * 按接口分别发而不是发给 255.255.255.255，这样公告主机名和端口不会漏到
 * Wi-Fi 或它碰巧连着的别的网络。如果一个 USB 接口都还没有 IPv4 地址
 * （共享未开），返回空 —— 线上没处可公告，这是对的。
 * 覆盖网段生效时它是唯一目的地，与 is_tether_peer() 的优先级规则一致。
 */
    [[nodiscard]] auto tether_broadcast_addresses(const SysfsContext &ctx = {})
        -> std::vector<net::Ipv4>;

    /**
 * 人类可读的当前共享网段描述。
 * 只用于 server_core 的 accept 拒绝消息里那行信息日志 —— 它**从不**参与
 * 实际的接受/拒绝决策，那个决策完全在 is_tether_peer() 里。
 */
    [[nodiscard]] auto describe_tether_subnet(const SysfsContext &ctx = {}) -> std::string;

}  // namespace tethrlink::link
