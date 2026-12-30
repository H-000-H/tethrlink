#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "net/ipv4.hh"

namespace tethrlink::net
{

    inline constexpr std::uint16_t kBroadcastPort = 8765;
    inline constexpr double kBroadcastInterval = 2.0;
    inline constexpr double kSocketTimeoutS = 1.0;

    /** 受限广播。见文件头：bind 才是作用域控制的来源。 */
    inline constexpr std::string_view kTetherBroadcastAddress = "255.255.255.255";
    /** 回环广播，让本机的诊断工具仍能发现服务端。 */
    inline constexpr std::string_view kLoopbackBroadcastAddress = "127.255.255.255";

    inline constexpr std::string_view kDiscoveryVersion = "0.9.5";

    /**
 * 广播包的字段集合。顺序即序列化顺序。
 * resolution 存的是**尺寸**而不是拼好的字符串，拼装由 encode 负责：
 * 把拼接留给调用方，就迟早有人传个 "1920X1080"（大写 X）或 "1920*1080"，
 * 客户端按 `split("x")` 一拆就开裂，表现是"设备列表里分辨率一栏空着"。
 */
    struct Announcement
    {
        std::string name;  // 主机名
        std::uint16_t port = 0;
        int width = 0;
        int height = 0;
        std::string system;  // "Linux 6.12.1 (x86_64)"
    };

    /**
 * 序列化成 JSON 字节。键序固定、无空白 —— 刻意用紧凑格式而不是
 * `", "` / `": "` 那种带空格的分隔符：
 * · 包里字段全是定值或短字符串，省下的字节无所谓；
 * · 但**紧凑格式没有歧义**，比对时不用处理空格差异。
 * 字符串按 RFC 8259 转义（主机名理论上不会有引号，但 system 里可能
 * 出现任意字符 —— 从 `/proc/sys/kernel/osrelease` 读来的东西不能假设）。
 */
    [[nodiscard]] auto encode_announcement(const Announcement &a) -> std::string;

    /**
 * 从环境构造 system 字段："Linux <release> (<machine>)"。
 * release 读 `/proc/sys/kernel/osrelease`（`platform.release()` 的来源），
 * machine 读 `uname()`。两者都失败时给出 "Linux (unknown)"，
 * **绝不返回空串** —— 空的 system 字段在客户端界面上是一整行空白，
 * 比一个明确的 unknown 更难看出问题。
 */
    [[nodiscard]] auto describe_system() -> std::string;

    /** 本机主机名。失败时返回 "localhost"。 */
    [[nodiscard]] auto local_hostname() -> std::string;

    // ── 广播源地址选择 ──────────────────────────────────────────────────────────

    /**
 * 已解析好的广播源地址列表。纯逻辑，测试可直接构造。
 * 输入是三条来源的原样列表，输出是**去重并剔除 CGNAT** 之后的顺序：
 * usb → lan → extra，各自内部保持原序。
 * 剔除 CGNAT（100.64.0.0/10）的理由与 p2p 的 local_addresses 相反：
 * 那里**必须保留**（Tailscale 是最可靠直连路径，要上报给客户端去连），
 * 这里**必须剔除**（广播给"同一个局域网里的客户端"通常不可达，而广播
 * 出去会让客户端把 100.x 记成"上次设备"，覆盖用户手输的地址）。
 * 两个地方口径不同是刻意的。
 */
    [[nodiscard]] auto select_broadcast_sources(const std::vector<Ipv4> &usb,
                                                const std::vector<Ipv4> &lan,
                                                const std::vector<Ipv4> &extra)
        -> std::vector<Ipv4>;

    /**
 * 由环境变量 + ctx 推导出这一轮该发哪些源地址。
 * `lookup_iface` 用于 `TETHRLINK_ANNOUNCE_IFACES` 的接口名解析。
 */
    struct SourceEnv
    {
        // TETHRLINK_ANNOUNCE_LAN 的值；nullopt 表示未设置（= 开启）。
        std::optional<std::string> announce_lan;
        // TETHRLINK_ANNOUNCE_IFACES 的值；nullopt 表示未设置。
        std::optional<std::string> announce_ifaces;
    };

    /** 读当前环境。每次调用都重新读 —— 服务端启动后再 export 能立刻生效。 */
    [[nodiscard]] auto read_source_env() -> SourceEnv;

    /** 解析 `TETHRLINK_ANNOUNCE_LAN`。默认开；"0"/"false"/"no"/"off" 关。 */
    [[nodiscard]] auto lan_announce_enabled(std::optional<std::string> raw) -> bool;

    /**
 * 解析 `TETHRLINK_ANNOUNCE_IFACES`：逗号分隔的接口名 → 地址。
 * 非法/不存在的名字跳过，不影响其余接口。顺序保持输入顺序。
 */
    [[nodiscard]] auto
    parse_announce_ifaces(std::string_view raw,
                          const std::function<std::optional<Ipv4>(const std::string &)> &lookup)
        -> std::vector<Ipv4>;

    // ── 广播器 ────────────────────────────────────────────────────────────────

    /**
 * 指纹查询端口与魔数。
 * 受限广播 255.255.255.255 **出不了点对点隧道**（Tailscale 的 tun0、开了
 * AP 隔离的无线网），而握手又必须先拿到 connect 指纹才能发 —— 于是走这类
 * 链路的客户端会卡在"问不到指纹"。单播能穿过去，所以额外开一个请求/应答口：
 * 客户端发 `TLDISC`，这里单播回一整条发现报文。
 * 为什么是 8767：8765 是本机 qt-client 的发现监听口，两个 socket 抢同一
 * 端口会让应答随机落到其中一边；8766 是服务端往客户端推带宽统计的口。
 */
    inline constexpr std::uint16_t kProbePort = 8767;
    inline constexpr std::string_view kProbeMagic = "TLDISC";

    /** 局域网播报器：周期性广播自身 + 应答 TLDISC 指纹查询。 */
    class Broadcaster
    {
    public:
        Broadcaster(std::uint16_t port, int width, int height);
        ~Broadcaster();

        Broadcaster(const Broadcaster &) = delete;
        auto operator=(const Broadcaster &) -> Broadcaster & = delete;
        Broadcaster(Broadcaster &&) = delete;
        auto operator=(Broadcaster &&) -> Broadcaster & = delete;

        /** 幂等。已经在跑时再调一次无副作用。 */
        void start();
        /** 幂等；会 join 两个线程，返回后保证不再有 socket 活动。 */
        void stop();

        [[nodiscard]] auto running() const noexcept -> bool
        {
            return running_.load(std::memory_order_acquire);
        }

    private:
        void broadcast_loop();
        void probe_loop();
        [[nodiscard]] auto make_packet() const -> std::string;

        std::uint16_t port_;
        int width_;
        int height_;
        std::atomic<bool> running_{false};
        std::thread broadcast_thread_;
        std::thread probe_thread_;
    };

}  // namespace tethrlink::net
