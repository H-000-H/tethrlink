#pragma once

#include <cstdint>

namespace tethrlink::net
{

    inline auto put_be32(std::uint8_t *p, std::uint32_t v) noexcept -> void
    {
        p[0] = static_cast<std::uint8_t>(v >> 24);
        p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        p[3] = static_cast<std::uint8_t>(v & 0xFF);
    }

    inline auto put_be16(std::uint8_t *p, std::uint16_t v) noexcept -> void
    {
        p[0] = static_cast<std::uint8_t>(v >> 8);
        p[1] = static_cast<std::uint8_t>(v & 0xFF);
    }

    [[nodiscard]] inline constexpr auto get_be32(const std::uint8_t *p) noexcept -> std::uint32_t
    {
        return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
             | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
    }

    [[nodiscard]] inline constexpr auto get_be16(const std::uint8_t *p) noexcept -> std::uint16_t
    {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8)
                                          | static_cast<std::uint16_t>(p[1]));
    }

}  // namespace tethrlink::net
