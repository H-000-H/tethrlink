#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "Result.hh"

namespace tethrlink
{

    /**
 * 错误分类。刻意做得粗：调用方真正会区别对待的只有这几种，
 * 再细分就变成「错误码考古」，每加一级都要在所有分支里判断一次。
 */
    enum class ErrorKind : std::uint8_t
    {
        Malformed,  // 对方发来的东西不合法 —— 丢弃，别当致命错误
        Missing,    // 缺前提（没配置 PSK、没 nonce 等）—— 拒绝服务
        TooShort,   // 数据不够，等更多字节（TCP 分片）
        Io,         // 系统调用失败
        Internal,   // 本进程自身的 bug
    };

    struct Error
    {
        ErrorKind kind = ErrorKind::Internal;
        std::string message;

        [[nodiscard]] auto operator==(const Error &) const -> bool = default;
    };

    /**
 * 便捷构造。`Error` 是聚合体，但 `return pse::err(Error{...})`
 * 在错误路径上要重复写几百次，用小函数收窄一次。
 */
    [[nodiscard]] inline auto malformed(std::string_view why) -> Error
    {
        return Error{ErrorKind::Malformed, std::string(why)};
    }
    [[nodiscard]] inline auto missing(std::string_view why) -> Error
    {
        return Error{ErrorKind::Missing, std::string(why)};
    }
    [[nodiscard]] inline auto too_short(std::string_view why) -> Error
    {
        return Error{ErrorKind::TooShort, std::string(why)};
    }
    [[nodiscard]] inline auto io_error(std::string_view why) -> Error
    {
        return Error{ErrorKind::Io, std::string(why)};
    }
    [[nodiscard]] inline auto internal(std::string_view why) -> Error
    {
        return Error{ErrorKind::Internal, std::string(why)};
    }

    [[nodiscard]] constexpr auto to_string(ErrorKind k) noexcept -> std::string_view
    {
        switch (k)
        {
        case ErrorKind::Malformed: return "malformed";
        case ErrorKind::Missing: return "missing";
        case ErrorKind::TooShort: return "too-short";
        case ErrorKind::Io: return "io";
        case ErrorKind::Internal: return "internal";
        }
        return "unknown";
    }

    /**
 * 统一使用 ~/projects/widget/Result 的 pse::Result（无异常、无 RTTI、零堆分配）。
 * 成功分支写 `return pse::ok(...)`，失败分支写 `return pse::err(...)`。
 */
    template<typename T> using Result = pse::Result<T, Error>;

    using Status = pse::Result<void, Error>;

    // ── 字节序工具 ──────────────────────────────────────────────────────────────
    // 线上格式一律大端（网络序）。不用 `ntohs`/`htonl`：那套是 C 遗留的，
    // `std::bit_cast` + `std::byteswap` + `std::endian` 更直白，也不依赖
    // <arpa/inet.h>。x86 上会编译成一条 mov + bswap，比手写移位还省。

    [[nodiscard]] constexpr auto read_be16(std::span<const std::uint8_t> b,
                                           std::size_t off) noexcept -> std::uint16_t
    {
        const std::array<std::uint8_t, 2> raw{b[off], b[off + 1]};
        const auto wire = std::bit_cast<std::uint16_t>(raw);
        return std::endian::native == std::endian::little ? std::byteswap(wire) : wire;
    }

    [[nodiscard]] constexpr auto read_be32(std::span<const std::uint8_t> b,
                                           std::size_t off) noexcept -> std::uint32_t
    {
        const std::array<std::uint8_t, 4> raw{b[off], b[off + 1], b[off + 2], b[off + 3]};
        const auto wire = std::bit_cast<std::uint32_t>(raw);
        return std::endian::native == std::endian::little ? std::byteswap(wire) : wire;
    }

    constexpr void write_be16(std::span<std::uint8_t> b, std::size_t off, std::uint16_t v) noexcept
    {
        const auto wire = std::endian::native == std::endian::little ? std::byteswap(v) : v;
        const auto raw = std::bit_cast<std::array<std::uint8_t, 2>>(wire);
        b[off] = raw[0];
        b[off + 1] = raw[1];
    }

    constexpr void write_be32(std::span<std::uint8_t> b, std::size_t off, std::uint32_t v) noexcept
    {
        const auto wire = std::endian::native == std::endian::little ? std::byteswap(v) : v;
        const auto raw = std::bit_cast<std::array<std::uint8_t, 4>>(wire);
        for (std::size_t i = 0; i < raw.size(); ++i)
            b[off + i] = raw[i];
    }

}  // namespace tethrlink
