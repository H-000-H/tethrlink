// link 模块的实机自检与用例输出。
//
// 分两部分：
//   1) `--real`   读这台机器真实的 sysfs 与 ioctl，打印结果供人工/Python 比对；
//   2) 默认       跑一批**纯函数**用例（解析、校验、判定），结果按行输出。
//
// 之所以把实机部分单列成开关：它依赖当前网络状态（插没插 USB、有没有分配
// 地址），不适合进自动测试 —— 但排查"为什么连不上"时恰恰最需要它。
#include <cstdio>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <vector>

#include "net/ipv4.hh"
#include "net/link.hh"

namespace
{

    using tethrlink::net::Ipv4;

    auto ipv4_cases()
    {
        std::puts("== ipv4 ==");
        const char *cases[] = {
            "10.0.0.1",   "192.168.42.129", "100.64.0.1",      "100.127.255.255", "100.128.0.1",
            "127.0.0.1",  "169.254.1.1",    "0.0.0.0",         "224.0.0.1",       "172.16.5.4",
            "172.32.0.1", "010.1.1.1",      "1.2.3",           "1.2.3.4.5",       "1.2.3.256",
            "",           "1.2.3.4 ",       "255.255.255.255", "240.0.0.1",       "192.0.0.5",
            "198.18.0.1", "192.88.99.1",    "8.8.8.8",
        };
        for (const char *c : cases)
        {
            const auto ip = Ipv4::parse(c);
            if (!ip)
            {
                std::println("ip {:16} -> reject", c);
                continue;
            }
            std::println("ip {:16} -> {} loopback={} linklocal={} unspec={} private={} cgnat={}", c,
                         ip->to_string().c_str(), ip->is_loopback() ? 1 : 0,
                         ip->is_link_local() ? 1 : 0, ip->is_unspecified() ? 1 : 0,
                         ip->is_non_routable() ? 1 : 0, ip->is_cgnat() ? 1 : 0);
        }
    }

    auto net_cases()
    {
        std::puts("== net ==");
        const char *nets[] = {
            "100.64.0.0/10",      "192.168.42.0/24", "10.0.0.0/8",
            "0.0.0.0/0",          "10.1.2.3/24",     "1.2.3.4",
            "10.0.0.0/33",        "10.0.0.0/-1",     "10.0.0.0",
            "255.255.255.255/32", "172.16.0.0/12",   "172.32.0.0/16",
            "192.168.0.0/16",     "10.0.0.0/15",     "10.0.0.0/17",
            "127.0.0.0/8",
        };
        for (const char *n : nets)
        {
            const auto loose = tethrlink::net::parse_net(n);
            const auto strict = tethrlink::net::parse_net_strict(n);
            std::println("net {:20} loose={} strict={}", n,
                         loose ? loose->to_string().c_str() : "reject",
                         strict ? strict->to_string().c_str() : "reject");
            if (loose)
                std::println("    bcast={}", loose->broadcast().to_string().c_str());
        }
    }

    auto tether_subnet_cases()
    {
        std::puts("== tether_subnet ==");
        const std::optional<std::string> cases[] = {
            std::nullopt,
            std::optional<std::string>{""},
            std::optional<std::string>{"   "},
            std::optional<std::string>{"192.168.42.0/24"},
            std::optional<std::string>{"10.0.0.0/24"},
            std::optional<std::string>{"100.64.0.0/10"},
            std::optional<std::string>{"0.0.0.0/0"},
            std::optional<std::string>{"1.2.3.0/24"},
            std::optional<std::string>{"10.0.0.0/8"},
            std::optional<std::string>{"192.168.42.5/24"},
            std::optional<std::string>{"::1/128"},
            std::optional<std::string>{"garbage"},
            std::optional<std::string>{"  192.168.42.0/24  "},
            std::optional<std::string>{"172.16.0.0/12"},
            std::optional<std::string>{"172.32.0.0/16"},
        };
        for (const auto &c : cases)
        {
            const auto r = tethrlink::link::resolve_tether_subnet(c);
            std::println("subnet {:24} -> {}", c ? ("'" + *c + "'").c_str() : "nullopt",
                         r ? r->to_string().c_str() : "none");
        }
    }

    auto allowed_peers_cases()
    {
        std::puts("== allowed_peers ==");
        const std::optional<std::string> cases[] = {
            std::nullopt,
            std::optional<std::string>{""},
            std::optional<std::string>{"192.168.1.0/24"},
            std::optional<std::string>{"100.64.0.0/10"},
            std::optional<std::string>{"100.64.0.0/10,192.168.1.0/24"},
            std::optional<std::string>{"127.0.0.0/8"},
            std::optional<std::string>{"10.0.0.0/8"},
            std::optional<std::string>{"0.0.0.0/0"},
            std::optional<std::string>{"garbage,192.168.1.0/24"},
            std::optional<std::string>{"8.8.8.8/32"},
            std::optional<std::string>{"  192.168.1.0/24  ,  ,10.5.0.0/16 "},
            std::optional<std::string>{"100.128.0.0/10"},
        };
        for (const auto &c : cases)
        {
            const auto nets = tethrlink::link::resolve_allowed_peers(c);
            std::string joined;
            for (const auto &n : nets)
            {
                if (!joined.empty())
                    joined += ",";
                joined += n.to_string();
            }
            std::println("peers {:40} -> [{}] count={}", c ? ("'" + *c + "'").c_str() : "nullopt",
                         joined.c_str(), nets.size());
        }
    }

    auto is_tether_peer_cases()
    {
        std::puts("== is_tether_peer ==");
        // 只测"地址能不能解析 + loopback 放行"这两条不依赖 sysfs 的逻辑。
        // 依赖 sysfs 的分支在 --real 里用真机验证 —— 它依赖当前有没有插线，
        // 不适合进自动测试。
        const std::optional<std::string> addrs[] = {
            std::nullopt,
            std::optional<std::string>{""},
            std::optional<std::string>{"127.0.0.1"},
            std::optional<std::string>{"127.0.0.53"},
            std::optional<std::string>{"not-an-ip"},
            std::optional<std::string>{"::1"},
        };
        for (const auto &a : addrs)
        {
            tethrlink::link::SysfsContext ctx{};
            ctx.root = "/nonexistent-sysfs";
            const bool ok = tethrlink::link::is_tether_peer(a, ctx);
            std::println("peer {:16} -> {}", a ? ("'" + *a + "'").c_str() : "nullopt", ok ? 1 : 0);
        }
    }

    auto vpn_overlay_iface_cases()
    {
        std::puts("== vpn_overlay_iface ==");
        const char *ifaces[] = {
            "tun0",    "tap0",      "utun3",    "tailscale0", "wg0",    "ztabc123",
            "et0",     "easytier0", "netbird0", "eth0",       "enp3s0", "wlan0",
            "docker0", "br-1234",   "veth99",   "lo",
        };
        for (const char *name : ifaces)
        {
            std::println("iface {:12} -> {}", name,
                         tethrlink::link::is_vpn_overlay_iface(name) ? 1 : 0);
        }
    }

    auto real_machine()
    {
        std::puts("== real ==");
        const auto usb =
            tethrlink::link::usb_interface_names(std::string(tethrlink::link::kSysfsNetRoot));
        std::string usb_joined;
        for (const auto &n : usb)
        {
            if (!usb_joined.empty())
                usb_joined += ",";
            usb_joined += n;
        }
        std::println("usb_ifaces  = [{}]", usb_joined.c_str());

        std::string src;
        for (const auto &a : tethrlink::link::usb_tether_source_addresses())
        {
            if (!src.empty())
                src += ",";
            src += a.to_string();
        }
        std::println("usb_src     = [{}]", src.c_str());

        std::string lan;
        for (const auto &a : tethrlink::link::lan_source_addresses())
        {
            if (!lan.empty())
                lan += ",";
            lan += a.to_string();
        }
        std::println("lan_src     = [{}]", lan.c_str());

        std::println("tether_desc = {}", tethrlink::link::describe_tether_subnet().c_str());

        std::string bcast;
        for (const auto &a : tethrlink::link::tether_broadcast_addresses())
        {
            if (!bcast.empty())
                bcast += ",";
            bcast += a.to_string();
        }
        std::println("tether_bcast = [{}]", bcast.c_str());
    }

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--real") == 0)
    {
        real_machine();
        return 0;
    }
    ipv4_cases();
    net_cases();
    tether_subnet_cases();
    allowed_peers_cases();
    is_tether_peer_cases();
    vpn_overlay_iface_cases();
    return 0;
}
