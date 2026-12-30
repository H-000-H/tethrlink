#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace tethrlink::net
{

    /**
 * `getsockopt(IPPROTO_TCP, TCP_INFO)` 的期望长度。
 * 少于这个长度直接判失败（旧内核的 tcp_info 结构更短）。
 */
    inline constexpr std::size_t kTcpInfoLen = 168;

    /** 各字段在 `struct tcp_info` 里的字节偏移（Linux 布局，稳定）。 */
    inline constexpr std::size_t kTcpInfoRttOff = 68;
    inline constexpr std::size_t kTcpInfoNotSentOff = 144;
    inline constexpr std::size_t kTcpInfoDeliveryOff = 160;

    struct LinkMetrics
    {
        // 还没发到网络上的字节数。直接等于排队延迟的量度。
        std::uint32_t notsent_bytes = 0;
        // 内核估算的对端实际收包速率（字节/秒）。
        std::uint64_t delivery_bps = 0;
        // 平滑 RTT（微秒）。
        std::uint32_t rtt_us = 0;
    };

    /**
 * 从 `TCP_INFO` 的原始字节里解析出三个字段。
 * 返回 nullopt 表示缓冲不足 kTcpInfoLen —— 调用方应当当作"读不到"，
 * 不要用零值继续算（那等价于"链路完美"）。
 * 全部是小端（`struct.unpack_from("<I"/"<Q")`）。x86 上直接用
 * memcpy 也能对，但显式按字节组装才能在其它架构上也正确 ——
 * 这是协议结构体，不是本机 ABI。
 */
    [[nodiscard]] auto parse_tcp_info(std::span<const std::uint8_t> raw)
        -> std::optional<LinkMetrics>;

    /**
 * 真读一次 socket 的 TCP_INFO。失败返回 nullopt。
 * 放在头文件里是因为它要 socket(2) 的类型；实现只有几行，不值得开一个
 * 编译单元。`fd` 必须是已连接的 TCP socket。
 */
    [[nodiscard]] auto read_link_metrics(int fd) -> std::optional<LinkMetrics>;

}  // namespace tethrlink::net
