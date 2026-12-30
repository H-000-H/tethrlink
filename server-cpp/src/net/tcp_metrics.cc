#include "net/tcp_metrics.hh"

#include <array>
#include <cstring>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tethrlink::net
{
    namespace
    {

        /**
 * 小端读取。显式按字节组装而不是 memcpy 到整数再依赖主机字节序 ——
 * 这是内核结构体，字段是固定的小端布局，与主机无关。
 */
        [[nodiscard]] constexpr auto get_le32(const std::uint8_t *p) noexcept -> std::uint32_t
        {
            return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8)
                 | (static_cast<std::uint32_t>(p[2]) << 16)
                 | (static_cast<std::uint32_t>(p[3]) << 24);
        }

        [[nodiscard]] constexpr auto get_le64(const std::uint8_t *p) noexcept -> std::uint64_t
        {
            std::uint64_t v = 0;
            for (int i = 7; i >= 0; --i)
                v = (v << 8) | p[i];
            return v;
        }

    }  // namespace

    auto parse_tcp_info(std::span<const std::uint8_t> raw) -> std::optional<LinkMetrics>
    {
        if (raw.size() < kTcpInfoLen)
            return std::nullopt;
        LinkMetrics out;
        out.rtt_us = get_le32(raw.data() + kTcpInfoRttOff);
        out.notsent_bytes = get_le32(raw.data() + kTcpInfoNotSentOff);
        out.delivery_bps = get_le64(raw.data() + kTcpInfoDeliveryOff);
        return out;
    }

    auto read_link_metrics(int fd) -> std::optional<LinkMetrics>
    {
        // TCP_INFO 的实际结构体可能比 168 大（内核加过字段），这里只取前
        // 168 字节：用到的字段都在这个范围里，多读没用，少读要判失败。
        std::array<std::uint8_t, kTcpInfoLen> buf{};
        socklen_t len = static_cast<socklen_t>(buf.size());
        if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, buf.data(), &len) != 0)
            return std::nullopt;
        /** getsockopt 会把 len 改成实际写入长度；旧内核可能小于 168。 */
        return parse_tcp_info(
            std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(len)));
    }

}  // namespace tethrlink::net
