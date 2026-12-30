#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "core/constants.hh"
#include "core/settings.hh"
#include "net/ipv4.hh"

namespace tethrlink::core::detail
{

    inline constexpr auto kTeardownGrace = std::chrono::seconds(3);
    inline constexpr auto kHandshakeTimeout = std::chrono::seconds(5);
    inline constexpr auto kExtReadTimeout = std::chrono::milliseconds(300);
    inline constexpr auto kReconnectCooldown = std::chrono::seconds(1);
    inline constexpr int kJpegQualityFloor = 40;
    inline constexpr int kJpegFpsCap = 30;
    inline constexpr int kJpegQualityCap = 60;

    [[nodiscard]] auto now_ms() -> std::int64_t;
    [[nodiscard]] auto hex_encode(std::span<const std::uint8_t> data) -> std::string;
    [[nodiscard]] auto peer_is_wide(const std::string &ip) -> bool;
    [[nodiscard]] auto resolve_audio_route() -> std::optional<int>;
    void send_stop_control_frame(int fd) noexcept;
    void set_socket_timeouts(int fd, std::chrono::milliseconds timeout);

}  // namespace tethrlink::core::detail
