#include "net/discovery.hh"

#include "core/host_fingerprint.hh"
#include "net/link.hh"

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "core/json_store.hh"

namespace tethrlink::net
{
    namespace
    {

        /** 读整个小文件。失败返回空串。 */
        [[nodiscard]] auto slurp_small(std::string_view path) -> std::string
        {
            std::ifstream in{std::string(path)};
            if (!in)
                return {};
            std::string line;
            std::getline(in, line);
            return line;
        }

        /** 去掉首尾空白（空白集合与 JSON 的 ws 一致）。 */
        [[nodiscard]] auto trim(std::string_view s) -> std::string_view
        {
            constexpr std::string_view kWs = " \t\r\n\v\f";
            const auto b = s.find_first_not_of(kWs);
            if (b == std::string_view::npos)
                return {};
            const auto e = s.find_last_not_of(kWs);
            return s.substr(b, e - b + 1);
        }

        /** 小写。只处理 ASCII —— 环境变量的值不会有非 ASCII。 */
        [[nodiscard]] auto ascii_lower(std::string_view s) -> std::string
        {
            std::string out(s);
            for (auto &c : out)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
            return out;
        }

    }  // namespace

    auto encode_announcement(const Announcement &a) -> std::string
    {
        std::string out;
        out.reserve(220);

        // 键序固定。逐个手写而不是走对象序列化器：parson 的哈希表迭代顺序
        // 不保证与插入序一致，而这里的顺序是三个客户端实现共同约定的。
        out += "{\"app\":";
        json::append_quoted(out, "TethrLink");
        out += ",\"name\":";
        json::append_quoted(out, a.name);
        out += ",\"hostname\":";
        json::append_quoted(out, a.name);
        out += ",\"system\":";
        json::append_quoted(out, a.system);
        out += ",\"port\":";
        out += std::to_string(a.port);
        out += ",\"resolution\":";
        /**
     * 形如 `1920x1080`：小写 x、两侧不加空格 ——
     * 客户端的 `resolution.split("x")` 依赖这个。
     */
        json::append_quoted(out, std::to_string(a.width) + "x" + std::to_string(a.height));
        out += ",\"version\":";
        json::append_quoted(out, kDiscoveryVersion);
        // 机器指纹：客户端拿它做 connect 校验（握手回传 + 校验应答回显）。
        // 用十六进制放在 JSON 里，二进制字段不进文本协议。
        out += ",\"connect\":";
        json::append_quoted(out, core::uname_hash_hex());
        out += '}';
        return out;
    }

    auto describe_system() -> std::string
    {
        // 形如 `Linux 6.12.1 (x86_64)`：
        // release → /proc/sys/kernel/osrelease
        // machine → uname().machine
        std::string release = slurp_small("/proc/sys/kernel/osrelease");

        struct utsname un{};
        std::string machine;
        if (::uname(&un) == 0)
        {
            if (release.empty())
                release = un.release;
            machine = un.machine;
        }
        if (release.empty())
            release = "unknown";
        if (machine.empty())
            machine = "unknown";
        return "Linux " + release + " (" + machine + ")";
    }

    auto local_hostname() -> std::string
    {
        // gethostname 的缓冲长度没有保证；POSIX 只要求 HOST_NAME_MAX。
        // 留足余量，截断时不带尾零。
        char buf[256] = {};
        if (::gethostname(buf, sizeof(buf) - 1) != 0)
            return "localhost";
        buf[sizeof(buf) - 1] = '\0';
        std::string name(buf);
        if (name.empty())
            return "localhost";
        return name;
    }

    auto select_broadcast_sources(const std::vector<Ipv4> &usb, const std::vector<Ipv4> &lan,
                                  const std::vector<Ipv4> &extra) -> std::vector<Ipv4>
    {
        std::vector<Ipv4> out;
        out.reserve(usb.size() + lan.size() + extra.size());

        // 顺序：usb → lan → extra。
        // 剔除 CGNAT。与 p2p::local_addresses **刻意相反**：
        // 那里保留 100.x（Tailscale 是最可靠直连路径，要上报给客户端），
        // 这里剔除（广播给同一局域网的客户端通常不可达，而且会让客户端
        // 把 100.x 记成"上次设备"，覆盖用户手输的地址）。
        // 两处口径不同，都是踩过坑之后的结论，别"统一"它们。
        // 去重：同一地址可能既来自 LAN 枚举又来自 ANNOUNCE_IFACES，
        // 重复发只是白占带宽，还会让抓包看着像"发了两遍"。
        const auto add = [&out](const std::vector<Ipv4> &src) {
            for (const auto &a : src)
            {
                if (a.is_cgnat())
                    continue;
                if (std::find(out.begin(), out.end(), a) == out.end())
                    out.push_back(a);
            }
        };
        add(usb);
        add(lan);
        add(extra);
        return out;
    }

    auto read_source_env() -> SourceEnv
    {
        SourceEnv env;
        if (const char *v = std::getenv("TETHRLINK_ANNOUNCE_LAN"); v != nullptr)
            env.announce_lan = std::string(v);
        if (const char *v = std::getenv("TETHRLINK_ANNOUNCE_IFACES"); v != nullptr)
            env.announce_ifaces = std::string(v);
        return env;
    }

    auto lan_announce_enabled(std::optional<std::string> raw) -> bool
    {
        /** 未设置 → 开。 */
        if (!raw)
            return true;
        const auto v = ascii_lower(trim(*raw));
        // 只有明确写成 0/false/no/off 才关；空串与未设置都算"开" ——
        // 默认要能用，"没配"不该等于"关掉"。
        return !(v == "0" || v == "false" || v == "no" || v == "off");
    }

    auto
    parse_announce_ifaces(std::string_view raw,
                          const std::function<std::optional<Ipv4>(const std::string &)> &lookup)
        -> std::vector<Ipv4>
    {
        std::vector<Ipv4> out;
        if (trim(raw).empty())
            return out;
        std::size_t start = 0;
        while (start <= raw.size())
        {
            const auto sep = raw.find(',', start);
            const auto piece = (sep == std::string_view::npos) ? raw.substr(start) :
                                                                 raw.substr(start, sep - start);
            const auto name = trim(piece);
            if (!name.empty())
            {
                // 取地址失败（接口不存在 / 没有 IPv4）都跳过 ——
                // 名字写错不该影响其余接口的广播。
                if (lookup)
                {
                    if (auto addr = lookup(std::string(name)); addr)
                        out.push_back(*addr);
                }
            }
            if (sep == std::string_view::npos)
                break;
            start = sep + 1;
        }
        return out;
    }

    // ── Broadcaster ───────────────────────────────────────────────────────────

    namespace
    {

        /**
 * 接口名 → 该接口上的 IPv4 地址。找不到返回 nullopt。
 * 用 ioctl(SIOCGIFADDR) 而不是 getifaddrs()：这里只需要一个名字对应的单个
 * 地址，getifaddrs 要为全表分配/释放链表，在每轮广播里都跑一遍不值当。
 */
        auto iface_ipv4(const std::string &name) -> std::optional<Ipv4>
        {
            const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return std::nullopt;
            ifreq req{};
            /**
     * IFNAMSIZ 含结尾 NUL；strncpy 到 IFNAMSIZ-1 再补零，避免超长名字
     * 把 req 写坏。
     */
            std::strncpy(req.ifr_name, name.c_str(), IFNAMSIZ - 1);
            req.ifr_name[IFNAMSIZ - 1] = '\0';
            std::optional<Ipv4> out;
            if (::ioctl(fd, SIOCGIFADDR, &req) == 0)
            {
                const auto *sin = reinterpret_cast<const sockaddr_in *>(&req.ifr_addr);
                if (sin->sin_family == AF_INET)
                {
                    // Ipv4::value 是主机序，网络序要 ntohl。
                    out = Ipv4{ntohl(sin->sin_addr.s_addr)};
                }
            }
            ::close(fd);
            return out;
        }

        /**
 * 往一个源地址上发一次广播。
 * 每个源地址**单独开 socket 并 bind**：bind 才是把包限制在这个接口上的
 * 东西（目的地址是全网受限广播 255.255.255.255）。bind 失败是常态 ——
 * 上一轮解析到的地址可能已经随网卡消失，记一行日志继续下一个。
 */
        void send_announcement_from(const Ipv4 &src, const std::string &packet)
        {
            const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return;
            const int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            (void)::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(src.value);
            local.sin_port = 0;  // 让内核挑
            if (::bind(fd, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) != 0)
            {
                ::close(fd);
                return;
            }

            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            // 受限广播。定向子网广播（如 10.125.32.255）在 Android 上实测更容易丢。
            dst.sin_addr.s_addr = INADDR_BROADCAST;
            dst.sin_port = htons(kBroadcastPort);
            (void)::sendto(fd, packet.data(), packet.size(), 0,
                           reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
            ::close(fd);
        }

        /** 本机回环广播：让同机诊断工具（qt-client）仍能发现服务端。 */
        void send_loopback_announcement(const std::string &packet)
        {
            const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return;
            const int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_addr.s_addr = inet_addr(std::string(kLoopbackBroadcastAddress).c_str());
            dst.sin_port = htons(kBroadcastPort);
            (void)::sendto(fd, packet.data(), packet.size(), 0,
                           reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
            ::close(fd);
        }

    }  // namespace

    Broadcaster::Broadcaster(std::uint16_t port, int width, int height)
        : port_(port),
          width_(width),
          height_(height)
    {
    }

    Broadcaster::~Broadcaster()
    {
        stop();
    }

    auto Broadcaster::make_packet() const -> std::string
    {
        Announcement a;
        a.name = local_hostname();
        a.port = port_;
        a.width = width_;
        a.height = height_;
        a.system = describe_system();
        return encode_announcement(a);
    }

    void Broadcaster::start()
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;  // 已在跑
        broadcast_thread_ = std::thread([this] { broadcast_loop(); });
        probe_thread_ = std::thread([this] { probe_loop(); });
    }

    void Broadcaster::stop()
    {
        if (!running_.exchange(false, std::memory_order_acq_rel))
            return;
        if (broadcast_thread_.joinable())
            broadcast_thread_.join();
        if (probe_thread_.joinable())
            probe_thread_.join();
    }

    void Broadcaster::broadcast_loop()
    {
        while (running_.load(std::memory_order_acquire))
        {
            // 每轮重新枚举：USB 网卡拔插、Wi-Fi 切换都很频繁，缓存上一轮的
            // 地址会在这一轮 bind 失败。
            const auto env = read_source_env();
            auto usb = link::usb_tether_source_addresses();
            std::vector<Ipv4> lan;
            if (lan_announce_enabled(env.announce_lan))
                lan = link::lan_source_addresses();
            std::vector<Ipv4> extra;
            if (env.announce_ifaces.has_value())
                extra = parse_announce_ifaces(*env.announce_ifaces, iface_ipv4);

            const auto sources = select_broadcast_sources(usb, lan, extra);
            const auto packet = make_packet();
            for (const auto &src : sources)
                send_announcement_from(src, packet);
            send_loopback_announcement(packet);

            // 切成一秒一片地睡，stop() 才能及时返回（否则最坏要等 2 秒）。
            for (int i = 0; i < 20 && running_.load(std::memory_order_acquire); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    void Broadcaster::probe_loop()
    {
        const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return;
        const int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(kProbePort);
        if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0)
        {
            // 端口被占用不该让整个播报器失效 —— 广播还能工作，只是穿不过
            // 点对点隧道。关掉这个 socket，安静退出这个线程。
            ::close(fd);
            return;
        }

        while (running_.load(std::memory_order_acquire))
        {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int rc = ::poll(&pfd, 1, 300);  // 300ms 一次，好让 stop 及时
            if (rc <= 0)
                continue;
            std::uint8_t buf[512];
            sockaddr_in peer{};
            socklen_t peer_len = sizeof(peer);
            const auto n =
                ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&peer), &peer_len);
            if (n <= 0)
                continue;
            // 只应答以 TLDISC 开头的包。这个端口对任何来源都会回一条不含
            // 敏感信息的报文，但也不该变成"谁来问什么都答"。
            const auto magic_len = static_cast<ssize_t>(kProbeMagic.size());
            if (n < magic_len
                || std::memcmp(buf, kProbeMagic.data(), static_cast<std::size_t>(magic_len)) != 0)
            {
                continue;
            }
            const auto packet = make_packet();
            (void)::sendto(fd, packet.data(), packet.size(), 0,
                           reinterpret_cast<const sockaddr *>(&peer), peer_len);
        }
        ::close(fd);
    }

}  // namespace tethrlink::net
