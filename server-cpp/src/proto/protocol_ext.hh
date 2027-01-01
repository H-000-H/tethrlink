#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/constants.hh"
#include "core/expected.hh"

namespace tethrlink::ext
{

    using Bytes = std::span<const std::uint8_t>;

    /**
 * 扩展块头：`TLX1` + cap_len，共 5 字节。两个字段分开放，
 * 是因为调用方通常是「先读 5 字节头，再按 cap_len 读负载」。
 */
    struct Header
    {
        std::uint8_t cap_len = 0;
    };

    /** 校验头：长度必须恰好 5、marker 必须对上。不合法返回 expected 错误。 */
    [[nodiscard]] auto parse_header(Bytes header5) -> Result<Header>;

    /**
 * 一次尝试的完整结果。所有 `parse_*` 都走这条路径，区别只在
 * 「块至少要有多长」这个阈值和具体读哪几个字节。
 * 一次调用就拿到全部能力，避免服务端为每个字段各解析一遍 ——
 * 原版就是 6 个函数各读一遍头，重复且容易漏判 cap_len。
 */
    struct Capabilities
    {
        std::uint8_t raw = 0;

        [[nodiscard]] constexpr auto wants_pointer_input() const noexcept -> bool
        {
            return (raw & proto::kCapPointerInput) != 0;
        }
        [[nodiscard]] constexpr auto draws_own_cursor() const noexcept -> bool
        {
            return (raw & proto::kCapSelfDrawnCursor) != 0;
        }
        [[nodiscard]] constexpr auto supports_hevc_10bit() const noexcept -> bool
        {
            return (raw & proto::kCapHevc10Bit) != 0;
        }
        [[nodiscard]] constexpr auto supports_av1_10bit() const noexcept -> bool
        {
            return (raw & proto::kCapAv1_10Bit) != 0;
        }
        [[nodiscard]] constexpr auto supports_avc_444() const noexcept -> bool
        {
            return (raw & proto::kCapAvc444) != 0;
        }
    };

    /**
 * 任何畸形输入都降级为「没有扩展块」，返回 nullopt 而不报错 ——
 * 老客户端不发这块是**正常情况**，不是错误。
 */
    [[nodiscard]] auto parse_capabilities(Bytes header5, Bytes payload) noexcept
        -> std::optional<Capabilities>;

    /**
 * 客户端请求的帧率（Hz）。没有/非法返回 0。
 * 返回值仅作「请求值」，最终帧率还要被服务端配置上限截断。
 */
    [[nodiscard]] auto parse_requested_fps(Bytes header5, Bytes payload) noexcept -> int;

    /** 客户端请求的码率（kbps）。没有返回 0。范围 [200, 60000]。 */
    [[nodiscard]] auto parse_requested_bitrate(Bytes header5, Bytes payload) noexcept -> int;

    /**
 * 客户端请求的分辨率。没有返回 {0,0}。
 *
 * 三种约定：
 * - `{w>0, h>0}`：绝对像素。
 * - `{w>0, h==0}`：宽度定了，高度按主屏宽高比推（客户端不必知道电脑形状）。
 * - `{w==0, h>0}`：只定高度，宽度按设备比例推 —— 换设备不用改配置。
 */
    struct RequestedSize
    {
        std::uint16_t width = 0;
        std::uint16_t height = 0;  // 两维都为 0 才是「未指定」
    };
    [[nodiscard]] auto parse_requested_size(Bytes header5, Bytes payload) noexcept -> RequestedSize;

    /**
 * flags 字节（cap_len >= 4 时存在）。bit0 = 镜像模式（抓主屏而非新建虚拟副屏）。
 * 没有该字节返回 0，即扩展模式 —— 与老客户端行为一致。
 */
    [[nodiscard]] auto parse_requested_flags(Bytes header5, Bytes payload) noexcept -> std::uint8_t;

    /** 客户端想要的编码。没声明/非法返回 CodecPref::Auto。 */
    [[nodiscard]] auto parse_codec_preference(Bytes header5, Bytes payload) noexcept
        -> proto::CodecPref;

    /** 客户端身份。块不完整返回 nullopt。 */
    struct Identity
    {
        std::string tag;
        std::string version;
    };
    [[nodiscard]] auto parse_client_identity(Bytes header5, Bytes payload) noexcept
        -> std::optional<Identity>;

    /**
 * 身份是否被本分支接受。这个分支**不兼容**原作者那套只有 caps 的握手，
 * 所以是硬拒绝而不是降级。
 */
    [[nodiscard]] auto identity_matches(std::string_view tag, std::string_view version) noexcept
        -> bool;

    /**
 * 客户端的 16 字节会话随机数。缺失返回 nullopt —— 则拒绝连接，不做降级
 * （没有 nonce 就没法做到「每条连接密钥不同」）。
 */
    using Nonce = std::array<std::uint8_t, proto::kExtNonceLen>;
    [[nodiscard]] auto parse_client_nonce(Bytes header5, Bytes payload) noexcept
        -> std::optional<Nonce>;

    /**
 * 客户端回传的 32 字节机器指纹（从发现广播里读到的 `uname -a` 哈希）。
 * 缺失返回 nullopt。
 * 这里**只解析不判对错** —— 对错交给调用方拿本机现算的值比，这样日志里
 * 能打出"对方说自己是哪台机器"，握手被拒时不用靠猜。
 */
    using ConnectHash = std::array<std::uint8_t, proto::kExtConnectLen>;
    [[nodiscard]] auto parse_client_connect(Bytes header5, Bytes payload) noexcept
        -> std::optional<ConnectHash>;

    /** 客户端握手前 STUN 得到的自身公网 IPv4:port（TLX1 末尾可选 6 字节一组，可多出口）。 */
    struct PublicEndpoint
    {
        std::array<std::uint8_t, 4> ip{};
        std::uint16_t port = 0;
    };
    [[nodiscard]] auto parse_client_public_endpoints(Bytes header5, Bytes payload) noexcept
        -> std::vector<PublicEndpoint>;

    /**
 * 对方的 connect 是否等于本机现算的那份。
 * 用常量时间比较：这里比的虽然是公开信息（`uname -a` 的哈希，广播里就带着），
 * 但没有理由为它引入一条"按字节提前返回"的分支 —— 同一段代码以后可能被
 * 复用到真正需要常量时间的地方，那时很难想起来改。
 */
    [[nodiscard]] auto connect_matches(const ConnectHash &peer) noexcept -> bool;

    /**
 * 去掉零填充后转成字符串。非 UTF-8 字节按替换字符处理，不报错 ——
 * 身份串只用于比对和日志，不值得为它中断握手。
 */
    [[nodiscard]] auto fixed_str(Bytes raw) noexcept -> std::string;

}  // namespace tethrlink::ext
