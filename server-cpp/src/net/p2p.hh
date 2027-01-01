#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "net/ipv4.hh"

namespace tethrlink::net
{

    /**
 * 公共 STUN 服务器（多运营商出口并行探测：电信/移动/联通/教育网/海外）。
 * 只用于发现本机 UDP 映射，不承载业务流量；优先放能双向入站的公网出口 STUN，
 * 以便多出口校园网环境下自动发现所有可用外网端点并建立跨出口 P2P 直连。
 */
    // 节点分散到不同运营商/海外地址，覆盖校园网按目标分路由的多个出口。
    // 同时保留 IP 字面量与域名：域名跟随 DNS 更新，字面量避免 DNS 异常时漏探测。
    inline constexpr std::array<std::pair<std::string_view, std::uint16_t>, 16> kStunServers{{
        {"106.12.251.193", 3478},        // B 站国内节点（约 50ms）
        {"stun.chat.bilibili.com", 3478},// B 站域名（IP 变化可跟随 DNS）
        {"180.76.162.88", 3478},         // 百度/小米系节点，常走不同校园网出口
        {"111.206.174.2", 3478},         // 小米 STUN 节点（另一出口，域名解析会抖动）
        {"111.206.174.3", 3478},
        {"77.72.169.211", 3478},         // stun.easyvoip.com
        {"stun.linphone.org", 3478},
        {"stun.voipzoom.com", 3478},
        {"46.225.95.169", 443},          // stun.nextcloud.com
        {"stun.cloudflare.com", 3478},
        {"stun.hot-chilli.net", 3478},
        {"stun.antisip.com", 3478},
        {"stun.sipnet.net", 3478},
        {"stun.miwifi.com", 3478},       // 国内联通/通用（偶有丢包）
        {"108.131.146.111", 3478},       // 旧节点保留兜底，校园网路由恢复时自动生效
        {"108.129.196.222", 3478},
    }};

    /**
 * RFC 5389 魔术字。既是 STUN 报文头的一部分，也是 XOR-MAPPED-ADDRESS
 * 的异或源（见 parse_stun 的长注释）。
 */
    inline constexpr std::array<std::uint8_t, 4> kStunMagic{0x21, 0x12, 0xA4, 0x42};

    inline constexpr std::uint16_t kAttrMapped = 0x0001;
    inline constexpr std::uint16_t kAttrXorMapped = 0x0020;
    inline constexpr std::uint16_t kBindingRequest = 0x0001;

    /** 一个公网映射。 */
    struct Mapping
    {
        Ipv4 address{};
        std::uint16_t port = 0;

        [[nodiscard]] constexpr auto operator==(const Mapping &) const noexcept -> bool = default;

        [[nodiscard]] auto to_string() const -> std::string;
    };

    /**
 * 从 STUN Binding Response 里取出映射地址，**优先 XOR-MAPPED-ADDRESS**。
 * 任何格式问题都返回 nullopt —— 调用方会换下一个 STUN 服务器。
 * XOR-MAPPED-ADDRESS 的异或源是**魔术字**，不是事务 ID。
 * RFC 5389 §15.2：C = X XOR M，其中
 * X = 地址
 * M = 前 16 位用魔术字高 16 位、后 16 位用事务 ID 前 4 字节
 * 也就是说**只有 IPv6 才用到事务 ID**；IPv4 这 4 个字节整体与魔术字
 * 0x2112A442 异或就行。端口同理，与魔术字低 16 位（0x2112）异或。
 * 这里曾经写成 `ip[i] ^= tid[i]`，把 IPv6 的规则套到了 IPv4 上。
 * 后果极其迷惑：解析出的"公网地址"每次都不同（每次换了随机事务 ID），
 * 端口却恒定，看起来像"NAT 映射不稳定"。服务端于是每次启动都往客户端
 * 下发一个**根本不存在的公网地址**，客户端拿它打洞必然一个包都收不到，
 * 而"本地 UDP 51137"那一栏又清清楚楚写着正确的端口 —— 日志毫无破绽。
 */
    [[nodiscard]] auto parse_stun(std::span<const std::uint8_t> data) noexcept
        -> std::optional<Mapping>;

    // ── 系统相关 ────────────────────────────────────────────────────────────────

    /** 一次 DNS 解析。返回空表示解析失败。测试注入假实现。 */
    using HostResolver = std::function<std::optional<Ipv4>(std::string_view host)>;

    /**
 * 往 socket 发一个 STUN Binding Request 并等应答。
 * 返回空表示这个服务器没给有效应答（超时、报错、解析失败）。
 * owner_fd = -1 表示不可用（测试环境）。
 */
    using StunProber = std::function<std::optional<Mapping>(int fd, std::string_view host,
                                                            std::uint16_t port, double timeout_s)>;

    /**
 * 探测**这个 socket** 映射到的公网地址。
 * 必须传真正用来收发的那个 socket：NAT 的映射是按本地端口记的，用别的
 * socket 测出来的端口拿到客户端那边打不通。
 * `fd` 为 -1 时临时开一个 socket 测（只用于"本机大致在什么公网环境下"
 * 这类诊断，不能拿来当打洞坐标）。临时 socket 由本函数负责关闭。
 */
    [[nodiscard]] auto resolve_mapping(int fd = -1, double timeout_s = 1.2,
                                       const StunProber &prober = {}) -> std::optional<Mapping>;

    /**
 * 在同一 UDP socket 上**并行**向全部 `kStunServers` 发送 STUN Binding Request，
 * 用 poll() 收集所有不同公网出口的映射（去重），总耗时 ≤ total_timeout_s（典型 0.6~0.9s）。
 */
    [[nodiscard]] auto resolve_mappings_multi(int fd, double total_timeout_s = 0.9,
                                              std::string *first_target = nullptr)
        -> std::vector<Mapping>;

    /**
 * 本机可直连的 IPv4 地址（同网段直连时优先用这些，不绕公网）。
 * **不要过滤 `100.x`（Tailscale / CGNAT）**。早期实现里"100. 开头就跳过"，
 * 本意是"100.64/10 是运营商级 NAT，地址没意义"。但 Tailscale 用的恰好是
 * 100.64/10 里的一段，而它对我们
 * 而言是**最可靠的一条直连路径**：两端都在 tailnet 里时，100.x 比任何
 * 公网映射都更稳（不受网关端口分配影响、不走 NAT 打洞）。
 * 实测后果很明确：跳过 100.x 之后，上报的 local 只剩 docker 的
 * 172.31/172.17，客户端判不出同网段，只能去试 STUN 拿到的公网映射，
 * 而 tailscale 流量根本不经过那个映射 —— UDP 通道建不起来，
 * 画面静默退回 TCP。
 * 实现直接走 getifaddrs，不 shell 出去 —— `ip -4 -o addr show scope global`
 * 的语义等价于"有 IFF_UP 且不是 loopback"，而 link-local 本来就不该上报。
 */
    [[nodiscard]] auto local_addresses() -> std::vector<Ipv4>;

    // ── 坐标 ────────────────────────────────────────────────────────────────────

    /**
 * 服务端的打洞坐标。客户端拿到它之后直接往 external 发包。
 * 格式刻意做成一行纯文本：握手扩展块长度受限，JSON 太浪费，而且这一行
 * 在日志里直接可读，排障时很有用。
 * TLPI1|<ip>|<port>|<stable>|<localPort>|<local1,local2>
 * 没有公网映射时 ip 写 `-`、port 写 0（客户端据此判定只能走局域网/USB）。
 */
    struct PeerCoordinate
    {
        std::optional<Mapping> external;
        /** 多出口网络下通过其它运营商 STUN 发现的额外公网映射（通过 caps `ext=ip:port;...` 下发）。 */
        std::vector<Mapping> extra_externals;
        /** 钉定本 socket NAT 出口的首个 STUN 目标 ip:port；客户端据此发同一目标对齐出口，不需要猜 STUN。 */
        std::string stun_target;
        std::uint16_t local_port = 0;
        std::vector<Ipv4> local_addrs;
        bool stable = false;

        /**
     * 序列化为 C++ 标准 `TLPI1` 坐标行：
     * `TLPI1|<ip>|<port>|0|<stable>|<localPort>|<addrs>[|nt=1]`
     * 没有公网映射时 ip 写 `-`、port 写 0；`native_touch=true` 时在第 8 段附带 `nt=1`，
     * 对齐 Windows 服务端与 Android/Qt 客户端解析器（让默认“鼠标+触控”模式直接走原生多点触控）。
     */
        [[nodiscard]] auto encode(bool native_touch = false) const -> std::string;

        /**
     * 严格校验。任何一段不合规都返回 nullopt —— 这是从网络/握手来的输入。
     * 数字段只接受纯数字：`+5`、` 5` 这类"虽然能转成整数、但不是协议
     * 本意"的写法一律拒绝。更严的方向是对的 —— 一个解析失败的坐标只会
     * 让客户端退回 TCP，而解析出一个错的端口会让它白等一整轮打洞预算。
     */
        [[nodiscard]] static auto decode(std::string_view raw) noexcept
            -> std::optional<PeerCoordinate>;

        /** 人类可读。用于日志。 */
        [[nodiscard]] auto describe() const -> std::string;
    };

    /**
 * 把主通道端口的 UDP 侧打开并做一次坐标探测。
 * 返回的 fd 由调用方持有 —— 打洞后它就是视频通道，关掉它等于把洞关上，
 * 所以**不能**在这里 close。绑定失败返回 {-1, nullopt}。
 * TCP 与 UDP 可以绑同一个端口号，互不影响，所以 51137 上同时有 TCP 监听
 * 和 UDP 监听是合法的，客户端按需要选其中之一。
 */
    struct ProbeResult
    {
        int fd = -1;
        std::optional<PeerCoordinate> coordinate;
    };

    [[nodiscard]] auto probe_udp_socket(std::uint16_t port, double duration_s = 4.0,
                                        const StunProber &prober = {}) -> ProbeResult;

}  // namespace tethrlink::net
