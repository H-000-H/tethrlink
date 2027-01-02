#include "net/p2p.hh"

#include "net/byte_order.hh"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <utility>

namespace tethrlink::net
{
    namespace
    {

        /** 大端读 16 位。 */
        [[nodiscard]] constexpr auto read_u16(std::span<const std::uint8_t> d,
                                              std::size_t off) noexcept -> std::uint16_t
        {
            return static_cast<std::uint16_t>((static_cast<std::uint16_t>(d[off]) << 8)
                                              | static_cast<std::uint16_t>(d[off + 1]));
        }

        /** 4 字节对齐后的长度（位运算替代双取模，RFC 5389 §15）。 */
        [[nodiscard]] constexpr auto padded(std::size_t len) noexcept -> std::size_t
        {
            return (len + 3U) & ~std::size_t{3U};
        }

        /**
 * 随机 12 字节事务 ID。用 /dev/urandom 之外的 mt19937 也够 —— 事务 ID
 * 不参与任何密码学用途，只用于把应答和请求配对。但随机源必须是每进程
 * 一次种好的，否则连着起两个服务端会拿到同一串 ID。
 */
        [[nodiscard]] auto random_tid() -> std::array<std::uint8_t, 12>
        {
            static thread_local std::mt19937 rng{std::random_device{}()};
            std::array<std::uint8_t, 12> tid{};
            std::uniform_int_distribution<int> dist{0, 255};
            for (auto &b : tid)
                b = static_cast<std::uint8_t>(dist(rng));
            return tid;
        }

        /** 建一个 UDP socket 并设超时。失败返回 -1。 */
        [[nodiscard]] auto make_udp_socket(double timeout_s) -> int
        {
            const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return -1;
            struct timeval tv{};
            tv.tv_sec = static_cast<time_t>(timeout_s);
            tv.tv_usec = static_cast<suseconds_t>((timeout_s - static_cast<double>(tv.tv_sec))
                                                  * 1'000'000.0);
            if (tv.tv_usec < 0)
                tv.tv_usec = 0;
            // 设不上不算致命：后面 recvfrom 会退化成阻塞，但我们自己按 deadline 轮询。
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            return fd;
        }

        /** 真实 DNS 解析：IPv4 字面量 O(1) 直解零系统调用，域名才走 getaddrinfo。 */
        [[nodiscard]] auto real_resolve_host(std::string_view host) -> std::optional<Ipv4>
        {
            if (const auto lit = Ipv4::parse(host); lit.has_value())
                return lit;
            struct addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            const std::string name(host);
            struct addrinfo *res = nullptr;
            if (::getaddrinfo(name.c_str(), nullptr, &hints, &res) != 0 || res == nullptr)
                return std::nullopt;
            std::optional<Ipv4> out;
            for (auto *p = res; p != nullptr; p = p->ai_next)
            {
                if (p->ai_family != AF_INET || p->ai_addr == nullptr)
                    continue;
                const auto *sin = reinterpret_cast<const struct sockaddr_in *>(p->ai_addr);
                out = Ipv4{ntohl(sin->sin_addr.s_addr)};
                break;
            }
            ::freeaddrinfo(res);
            return out;
        }

        /** 进程内缓存 STUN 目标解析结果（10 分钟 TTL），避免每次会话建连同步卡在 16 次 DNS。 */
        [[nodiscard]] auto cached_stun_targets() -> std::vector<std::pair<Ipv4, std::uint16_t>>
        {
            static std::mutex mu;
            static std::vector<std::pair<Ipv4, std::uint16_t>> cached;
            static std::chrono::steady_clock::time_point refreshed_at{};
            const auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!cached.empty() && (now - refreshed_at) < std::chrono::minutes(10))
                    return cached;
            }
            std::vector<std::pair<Ipv4, std::uint16_t>> fresh;
            fresh.reserve(kStunServers.size());
            for (const auto &[host, port] : kStunServers)
                if (const auto ip = real_resolve_host(host); ip.has_value())
                    fresh.emplace_back(*ip, port);
            if (!fresh.empty())
            {
                std::lock_guard<std::mutex> lk(mu);
                cached = fresh;
                refreshed_at = now;
            }
            return fresh;
        }

        /** 真实 STUN 探测：发 Binding Request，收应答。 */
        [[nodiscard]] auto real_stun_probe(int fd, std::string_view host, std::uint16_t port,
                                           double timeout_s) -> std::optional<Mapping>
        {
            const auto ip = real_resolve_host(host);
            if (!ip)
                return std::nullopt;

            // 20 字节头：type(2) len(2) magic(4) tid(12)
            std::array<std::uint8_t, 20> req{};
            put_be16(req.data(), kBindingRequest);
            put_be16(req.data() + 2, 0);  // 没有属性
            std::memcpy(req.data() + 4, kStunMagic.data(), kStunMagic.size());
            const auto tid = random_tid();
            std::memcpy(req.data() + 8, tid.data(), tid.size());

            struct sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(port);
            dst.sin_addr.s_addr = htonl(ip->value);

            if (::sendto(fd, req.data(), req.size(), 0,
                         reinterpret_cast<const struct sockaddr *>(&dst), sizeof(dst))
                < 0)
            {
                return std::nullopt;
            }

            // 按 deadline 轮询。不能用「设了 SO_RCVTIMEO 就只收一次」的做法：
            // socket 上可能还有别的包（比如上一次超时后才到的应答），
            // 必须一直收到 deadline 为止。
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_s);
            std::array<std::uint8_t, 2048> buf{};
            while (std::chrono::steady_clock::now() < deadline)
            {
                const auto n = ::recv(fd, buf.data(), buf.size(), 0);
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;  // EAGAIN / EWOULDBLOCK / 任何错误 → 换下一个服务器
                }
                if (n <= 0)
                    break;
                auto result = parse_stun(
                    std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
                if (result)
                    return result;
            }
            return std::nullopt;
        }

    }  // namespace

    auto Mapping::to_string() const -> std::string
    {
        return address.to_string() + ":" + std::to_string(port);
    }

    auto parse_stun(std::span<const std::uint8_t> data) noexcept -> std::optional<Mapping>
    {
        /**
     * 最短是 20 字节头。属性区可以没有，但那种应答说明服务器没告诉我们
     * 任何东西，下面的循环会走空、返回 mapped（=nullopt）。
     */
        if (data.size() < 20)
            return std::nullopt;
        const std::uint16_t msg_type = read_u16(data, 0);
        const std::uint16_t msg_len = read_u16(data, 2);

        /**
     * 只要 success response：类字段（bit 8..13）= 0b000001。
     * msg_type & 0x3F80 == 0x0100  →  Binding Success Response
     */
        if ((msg_type & 0x3F80) != 0x0100)
            return std::nullopt;
        /** 魔术字不对说明这不是 STUN（或者是对着 HTTP 端口发出来的垃圾）。 */
        if (std::memcmp(data.data() + 4, kStunMagic.data(), kStunMagic.size()) != 0)
            return std::nullopt;
        /** msg_len 只算属性区。声明比实际长 → 截断的报文，不可信。 */
        if (static_cast<std::size_t>(20) + msg_len > data.size())
            return std::nullopt;

        // 事务 ID。XOR-MAPPED-ADDRESS 的 IPv4 解码**不用**它（见头文件长注释），
        // 这里只用来把应答和请求配对 —— 目前不配对（收到就信），因为我们是
        // 从自己的 socket 同步收到的。
        const auto tid = data.subspan(8, 12);
        (void)tid;

        std::optional<Mapping> mapped;
        std::size_t off = 20;
        const std::size_t end = 20 + msg_len;

        while (off + 4 <= end)
        {
            const std::uint16_t attr_type = read_u16(data, off);
            const std::uint16_t attr_len = read_u16(data, off + 2);

            // 顺序很重要：先判越界，再取 value。
            // 必须先判越界再取 subspan：越界的 subspan 是 UB，而"先切片再判"
            // 的写法在别的语言里可能侥幸不崩，在这里会直接读到别人的内存。
            // 越界就 break，整条 STUN 应答作废。
            if (off + 4 + attr_len > end)
                break;
            const auto value = data.subspan(off + 4, attr_len);

            const bool is_xor = (attr_type == kAttrXorMapped);
            const bool is_mapped = (attr_type == kAttrMapped);
            // value[0] 是保留字节（必须 0），value[1] 是 family（1 = IPv4）。
            // 非 IPv4 的我们解不了，跳过 —— 别去猜 IPv6 的 18 字节格式。
            if ((is_xor || is_mapped) && value.size() >= 8 && value[1] == 0x01)
            {
                std::uint16_t port = read_u16(value, 2);
                std::array<std::uint8_t, 4> ip{value[4], value[5], value[6], value[7]};

                if (is_xor)
                {
                    // 端口与魔术字低 16 位异或；IPv4 四字节整体与魔术字异或。
                    port ^= 0x2112;
                    for (std::size_t i = 0; i < 4; ++i)
                        ip[i] ^= kStunMagic[i];
                    // 自检：合法的公网单播地址不可能落在组播 / 保留段。
                    // 真出现了说明解码仍不对，宁可不给坐标（客户端会退回 TCP）
                    // 也不要下发一个假地址让对面白等一整轮打洞预算。
                    if (!(ip[0] >= 1 && ip[0] <= 223) || ip[0] == 127)
                        return std::nullopt;
                }

                const Ipv4 addr{(static_cast<std::uint32_t>(ip[0]) << 24)
                                | (static_cast<std::uint32_t>(ip[1]) << 16)
                                | (static_cast<std::uint32_t>(ip[2]) << 8)
                                | static_cast<std::uint32_t>(ip[3])};
                if (is_xor)
                    return Mapping{addr, port};  // XOR 更可信，直接返回
                mapped = Mapping{addr, port};
            }

            // 属性按 4 字节对齐。
            off += 4 + padded(attr_len);
        }
        return mapped;
    }

    auto resolve_mapping(int fd, double timeout_s, const StunProber &prober)
        -> std::optional<Mapping>
    {
        // prober 为空时用真实实现。
        const StunProber &probe = prober ? prober : StunProber{real_stun_probe};

        bool own = false;
        int sock = fd;
        if (sock < 0)
        {
            sock = make_udp_socket(timeout_s);
            if (sock < 0)
                return std::nullopt;
            // 显式绑一个随机端口。不绑的话第一次 sendto 会隐式绑定，也能工作，
            // 但那样"映射"是在 sendto 那一刻才建立的，而我们要的是稳定的映射。
            struct sockaddr_in any{};
            any.sin_family = AF_INET;
            any.sin_port = 0;
            any.sin_addr.s_addr = htonl(INADDR_ANY);
            (void)::bind(sock, reinterpret_cast<const struct sockaddr *>(&any), sizeof(any));
            own = true;
        }
        else
        {
            // 调用方的 socket 可能要复用，改超时会留下副作用 —— 但探测本身
            // 就发生在调用方的 socket 上（NAT 映射按本地端口记），只能这么办；
            // 调用方负责在探测结束后按需恢复。
            struct timeval tv{};
            tv.tv_sec = static_cast<time_t>(timeout_s);
            tv.tv_usec = static_cast<suseconds_t>((timeout_s - static_cast<double>(tv.tv_sec))
                                                  * 1'000'000.0);
            (void)::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }

        std::optional<Mapping> result;
        for (const auto &[host, port] : kStunServers)
        {
            auto got = probe(sock, host, port, timeout_s);
            if (got)
            {
                result = got;
                break;
            }
        }

        if (own)
            ::close(sock);
        return result;
    }

    auto resolve_mappings_multi(int fd, double total_timeout_s, std::string *first_target)
        -> std::vector<Mapping>
    {
        std::vector<Mapping> out;
        if (fd < 0 || total_timeout_s <= 0.0)
            return out;

        // 在同一 UDP socket 上并发向缓存好的多出口 STUN 目标发请求，用 poll() 事件驱动批量收齐。
        const auto targets = cached_stun_targets();
        int sent_count = 0;
        for (const auto &[ip, port] : targets)
        {
            std::array<std::uint8_t, 20> req{};
            put_be16(req.data(), kBindingRequest);
            put_be16(req.data() + 2, 0);
            std::memcpy(req.data() + 4, kStunMagic.data(), kStunMagic.size());
            const auto tid = random_tid();
            std::memcpy(req.data() + 8, tid.data(), tid.size());

            struct sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(port);
            dst.sin_addr.s_addr = htonl(ip.value);
            if (::sendto(fd, req.data(), req.size(), MSG_NOSIGNAL,
                         reinterpret_cast<const struct sockaddr *>(&dst), sizeof(dst))
                == static_cast<ssize_t>(req.size()))
            {
                ++sent_count;
                if (first_target && first_target->empty())
                    *first_target = ip.to_string() + ":" + std::to_string(port);
            }
        }
        if (sent_count == 0)
            return out;

        const auto hard_deadline =
            std::chrono::steady_clock::now() + std::chrono::duration<double>(total_timeout_s);
        std::array<std::uint8_t, 2048> buf{};
        int received = 0;
        // 智能静默提前退出：拿到 >=2 个独立公网出口后静默 150ms 即收工，
        // 单出口场景静默 280ms 即收工，比固定等 400ms 再压掉 120~250ms 握手延迟。
        auto quiet_deadline = hard_deadline;
        while (received < sent_count)
        {
            const auto now = std::chrono::steady_clock::now();
            const auto deadline =
                received > 0 ? std::min(hard_deadline, quiet_deadline) : hard_deadline;
            if (now >= deadline)
                break;
            const auto rem_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            if (rem_ms <= 0)
                break;

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, static_cast<int>(rem_ms));
            if (pr <= 0)
            {
                if (pr < 0 && errno == EINTR)
                    continue;
                break;
            }
            if ((pfd.revents & POLLIN) == 0)
                continue;

            // 单次 poll 唤醒把内核队列中同时回来的多路 STUN 应答一次性读干。
            while (received < sent_count)
            {
                const auto n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                const auto parsed = parse_stun(
                    std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
                if (!parsed)
                    continue;
                ++received;
                if (std::find(out.begin(), out.end(), *parsed) == out.end())
                    out.push_back(*parsed);
                const auto qwin = out.size() >= 2 ? std::chrono::milliseconds(150) :
                                                    std::chrono::milliseconds(280);
                quiet_deadline = std::chrono::steady_clock::now() + qwin;
            }
        }
        return out;
    }

    auto local_addresses() -> std::vector<Ipv4>
    {
        // 收集全部 scope global IPv4（保留 docker/br/100.x 等所有网卡地址供客户端逐个自适应尝试），
        // 顺序按优先级排：0 = 物理/无线/有线/USB 网卡，1 = 其他非 CGNAT 网卡，2 = Tailscale/CGNAT 100.x。
        struct Item
        {
            int prio;
            Ipv4 addr;
        };
        std::vector<Item> items;
        struct ifaddrs *ifs = nullptr;
        if (::getifaddrs(&ifs) != 0 || ifs == nullptr)
            return {};
        for (auto *p = ifs; p != nullptr; p = p->ifa_next)
        {
            if (p->ifa_addr == nullptr || p->ifa_addr->sa_family != AF_INET)
                continue;
            if ((p->ifa_flags & IFF_UP) == 0)
                continue;
            const auto *sin = reinterpret_cast<const struct sockaddr_in *>(p->ifa_addr);
            const Ipv4 addr{ntohl(sin->sin_addr.s_addr)};
            if (addr.is_loopback() || addr.is_link_local() || addr.is_unspecified())
                continue;
            bool exists = std::any_of(items.begin(), items.end(),
                                      [&](const Item &it) { return it.addr.value == addr.value; });
            if (exists)
                continue;
            std::string name = p->ifa_name != nullptr ? p->ifa_name : "";
            const auto o0 = static_cast<unsigned>((addr.value >> 24) & 0xFFu);
            const auto o1 = static_cast<unsigned>((addr.value >> 16) & 0xFFu);
            const bool cgnat = (o0 == 100 && o1 >= 64 && o1 <= 127);
            const bool phys = name.rfind("eth", 0) == 0 || name.rfind("en", 0) == 0
                           || name.rfind("wl", 0) == 0 || name.rfind("usb", 0) == 0
                           || name.rfind("rndis", 0) == 0;
            const int prio = cgnat ? 2 : (phys ? 0 : 1);
            items.push_back(Item{prio, addr});
        }
        ::freeifaddrs(ifs);
        std::stable_sort(items.begin(), items.end(),
                         [](const Item &a, const Item &b) { return a.prio < b.prio; });
        std::vector<Ipv4> out;
        out.reserve(items.size());
        for (const auto &it : items)
            out.push_back(it.addr);
        return out;
    }

    auto PeerCoordinate::encode(bool native_touch) const -> std::string
    {
        const std::string ip = external ? external->address.to_string() : "-";
        const std::uint16_t port = external ? external->port : 0;
        // 本地地址用逗号连。**顺序就是 local_addrs 的顺序**，不排序 ——
        // 客户端按集合用，不依赖顺序；排序反而会让两端的日志难以对照。
        std::string addrs;
        for (std::size_t i = 0; i < local_addrs.size(); ++i)
        {
            if (i != 0)
                addrs.push_back(',');
            addrs += local_addrs[i].to_string();
        }
        // 标准 7/8 段 C++ TLPI1 格式：TLPI1|ip|port|offset(0)|stable|localPort|addrs[|nt=1]
        // 与 win32_server.cc、Android PeerCoordinate.kt 和 qt-client PeerInfo::decode 对齐。
        std::string out;
        out.reserve(72 + addrs.size());
        out += "TLPI1|";
        out += ip;
        out.push_back('|');
        out += std::to_string(port);
        out += "|0|";
        out.push_back(stable ? '1' : '0');
        out.push_back('|');
        out += std::to_string(local_port);
        out.push_back('|');
        out += addrs;
        std::string caps;
        if (native_touch)
            caps += "nt=1";
        if (local_port > 0)
        {
            if (!caps.empty())
                caps.push_back(',');
            caps += "uinput=1,fmac=1";
        }
        if (!extra_externals.empty())
        {
            if (!caps.empty())
                caps.push_back(',');
            caps += "ext=";
            for (std::size_t i = 0; i < extra_externals.size() && i < 8; ++i)
            {
                if (i != 0)
                    caps.push_back(';');
                caps += extra_externals[i].to_string();
            }
        }
        if (!stun_target.empty())
        {
            if (!caps.empty())
                caps.push_back(',');
            caps += "stun=" + stun_target;
        }
        // 主机平台标识：客户端据此选择单指输入通路（Linux 走触控板模型，Windows 保留原生触控）。
        if (!caps.empty())
            caps.push_back(',');
        caps += "os=linux";
        if (!caps.empty())
        {
            out.push_back('|');
            out += caps;
        }
        return out;
    }

    auto PeerCoordinate::decode(std::string_view raw) noexcept -> std::optional<PeerCoordinate>
    {
        /**
     * 解析口径：
     * - 空串 → 空列表 → 字段数不足 → nullopt
     * - 前后空白剥掉
     */
        while (!raw.empty()
               && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r'
                   || raw.front() == '\n' || raw.front() == '\v' || raw.front() == '\f'))
        {
            raw.remove_prefix(1);
        }
        while (!raw.empty()
               && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r'
                   || raw.back() == '\n' || raw.back() == '\v' || raw.back() == '\f'))
        {
            raw.remove_suffix(1);
        }

        // 切分时保留尾部空段（`"a|"` → `["a", ""]`）：本地地址列表为空时
        // 最后一段就是空串，丢掉会让字段数对不上。
        std::array<std::string_view, 16> parts{};
        std::size_t count = 0;
        std::size_t start = 0;
        while (true)
        {
            if (count >= parts.size())
            {
                // 段数超过上限：反正后面只用到前 6 段，多的直接不看。
                break;
            }
            const auto sep = raw.find('|', start);
            if (sep == std::string_view::npos)
            {
                parts[count++] = raw.substr(start);
                break;
            }
            parts[count++] = raw.substr(start, sep - start);
            start = sep + 1;
        }
        if (count < 6 || parts[0] != "TLPI1")
            return std::nullopt;

        // 纯数字解析。拒绝空串、前导正负号、空白、十六进制。
        const auto parse_u32 = [](std::string_view s) -> std::optional<std::uint32_t> {
            if (s.empty())
                return std::nullopt;
            std::uint64_t acc = 0;
            for (const char c : s)
            {
                if (c < '0' || c > '9')
                    return std::nullopt;
                acc = acc * 10 + static_cast<std::uint64_t>(c - '0');
                if (acc > 0xFFFFFFFFULL)
                    return std::nullopt;
            }
            return static_cast<std::uint32_t>(acc);
        };

        const bool has_offset = (count >= 7);
        const std::size_t idx_stable = has_offset ? 4U : 3U;
        const std::size_t idx_local_port = has_offset ? 5U : 4U;
        const std::size_t idx_addrs = has_offset ? 6U : 5U;

        const auto port_raw = parse_u32(parts[2]);
        const auto local_port_raw = parse_u32(parts[idx_local_port]);
        if (!port_raw || !local_port_raw)
            return std::nullopt;
        /**
     * 端口必须落在 u16 范围内。放过 70000 这种值的话，它会一路存到
     * sendto 才炸，那时候已经看不到是哪来的坐标了。提前拒掉。
     */
        if (*port_raw > 0xFFFF || *local_port_raw > 0xFFFF)
            return std::nullopt;

        PeerCoordinate coord;
        if (parts[1] != "-")
        {
            const auto ip = Ipv4::parse(parts[1]);
            if (!ip)
                return std::nullopt;
            coord.external = Mapping{*ip, static_cast<std::uint16_t>(*port_raw)};
        }
        coord.local_port = static_cast<std::uint16_t>(*local_port_raw);
        coord.stable = (parts[idx_stable] == "1");

        // 本地地址列表：逗号分隔，空段丢掉。
        std::size_t addr_start = 0;
        const auto list = parts[idx_addrs];
        while (addr_start <= list.size())
        {
            const auto sep = list.find(',', addr_start);
            const auto piece = (sep == std::string_view::npos) ?
                                   list.substr(addr_start) :
                                   list.substr(addr_start, sep - addr_start);
            if (!piece.empty())
            {
                const auto ip = Ipv4::parse(piece);
                if (!ip)
                    return std::nullopt;
                coord.local_addrs.push_back(*ip);
            }
            if (sep == std::string_view::npos)
                break;
            addr_start = sep + 1;
        }
        return coord;
    }

    auto PeerCoordinate::describe() const -> std::string
    {
        if (!external)
            return "无公网映射（纯局域网/USB 直连）";
        std::string out = external->to_string();
        for (const auto &extra : extra_externals)
        {
            out += " / ";
            out += extra.to_string();
        }
        if (!stable && extra_externals.empty())
            out += "（映射可能不稳定）";
        return out;
    }

    auto probe_udp_socket(std::uint16_t port, double duration_s, const StunProber &prober)
        -> ProbeResult
    {
        ProbeResult result;

        const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return result;
        const int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        // 与客户端保持对称：把接收缓冲拉满。
        // 这个 socket 打洞成功后就是视频回包的入口（客户端发 NACK / PING /
        // 上行输入都在这里）。默认 `net.core.rmem_default` 只有 200 KB 上下，
        // 高帧率下客户端一次补发的 NACK 可能成簇到达，缓冲一满内核直接丢 ——
        // `/proc/net/snmp` 的 `RcvbufErrors` 会一直涨。拉满到 rmem_max
        // （本机 8 MB）成本只是内存，收益是省掉一整类"RTT 正常但画面掉帧"。
        const int rcvbuf = 8 * 1024 * 1024;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (::bind(fd, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) < 0)
        {
            // 绑定失败不是致命错误：P2P 不可用，TCP 路径不受影响。
            ::close(fd);
            return result;
        }

        PeerCoordinate coord;
        coord.local_port = port;
        coord.local_addrs = local_addresses();

        // 并行探测多出口 STUN（约 0.8s），覆盖单出口 Cone 与校园网多运营商出口。
        // duration_s <= 0 表示快速重绑本地端口（会话收尾时跳过同步 STUN，避免阻塞会话锁）。
        if (duration_s > 0.0)
        {
            if (prober)
            {
                const auto first = resolve_mapping(fd, duration_s / 2, prober);
                std::optional<Mapping> second;
                if (first)
                    second = resolve_mapping(fd, duration_s / 2, prober);
                if (first)
                {
                    coord.external = first;
                    coord.stable = second && (*second == *first);
                }
            }
            else
            {
                std::string stun_target;
                const auto mappings =
                    resolve_mappings_multi(fd, std::min(duration_s, 1.0), &stun_target);
                if (!mappings.empty())
                {
                    coord.stun_target = stun_target;
                    coord.external = mappings.front();
                    coord.stable = true;
                    for (std::size_t i = 1; i < mappings.size(); ++i)
                        coord.extra_externals.push_back(mappings[i]);
                }
            }
        }

        result.fd = fd;
        result.coordinate = std::move(coord);
        return result;
    }

}  // namespace tethrlink::net
