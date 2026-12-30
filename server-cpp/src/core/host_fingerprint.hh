#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace tethrlink::core
{

    /** / connect 字段长度：完整 SHA-256 摘要。 */
    inline constexpr std::size_t kConnectLen = 32;

    using ConnectHash = std::array<std::uint8_t, kConnectLen>;

    /**
 * / `uname -a` 的 SHA-256。命令执行失败时返回全零 —— 调用方据此拒绝握手，
 * / 而不是把"两边都拿不到"当成"两边一样"。
 */
    [[nodiscard]] auto uname_hash() -> ConnectHash;

    /** / 十六进制形式（发现广播的 JSON 里用）。 */
    [[nodiscard]] auto uname_hash_hex() -> std::string;

}  // namespace tethrlink::core
