#include "proto/protocol_ext.hh"

#include <algorithm>
#include <cstring>

#include "core/host_fingerprint.hh"

namespace tethrlink::ext
{

    namespace
    {

        /**
 * 头是否合法，并且 payload 长度是否恰好等于 cap_len。
 * 「恰好相等」这一条不能松：多于 cap_len 说明字节被别的消息吃了或有人
 * 在流上塞了东西；少于 cap_len 说明还没读完。两种情况都当作"没有扩展块"，
 * 而不是尽力解析 —— 半截数据解析出来的能力位是随机的。
 */
        [[nodiscard]] auto well_formed(std::span<const std::uint8_t> header5,
                                       std::span<const std::uint8_t> payload,
                                       std::size_t min_len) noexcept -> std::optional<std::size_t>
        {
            if (header5.size() != proto::kExtHeaderLen)
                return std::nullopt;
            if (!std::equal(proto::kExtMarker.begin(), proto::kExtMarker.end(), header5.begin()))
                return std::nullopt;
            const auto cap_len = static_cast<std::size_t>(header5[proto::kExtMarker.size()]);
            if (cap_len < min_len || payload.size() != cap_len)
                return std::nullopt;
            return cap_len;
        }

    }  // namespace

    auto parse_header(Bytes header5) -> Result<Header>
    {
        if (header5.size() != proto::kExtHeaderLen)
            return pse::err(malformed("扩展块头应为 5 字节"));
        if (!std::equal(proto::kExtMarker.begin(), proto::kExtMarker.end(), header5.begin()))
            return pse::err(malformed("扩展块 marker 不是 TLX1"));
        return pse::ok(Header{.cap_len = header5[proto::kExtMarker.size()]});
    }

    auto parse_capabilities(Bytes header5, Bytes payload) noexcept -> std::optional<Capabilities>
    {
        /** min_len = 1：只有 caps 一个字节的老客户端也要能认。 */
        if (!well_formed(header5, payload, 1))
            return std::nullopt;
        return Capabilities{.raw = payload[proto::kExtCapsOff]};
    }

    auto parse_requested_fps(Bytes header5, Bytes payload) noexcept -> int
    {
        if (!well_formed(header5, payload, proto::kExtFpsOff + 2))
            return 0;
        const int fps = static_cast<int>(read_be16(payload, proto::kExtFpsOff));
        /** 上界 480：再高的值一定是字段错位，不是真的想 480fps。 */
        return (fps >= 1 && fps <= 480) ? fps : 0;
    }

    auto parse_requested_bitrate(Bytes header5, Bytes payload) noexcept -> int
    {
        if (!well_formed(header5, payload, proto::kExtBitrateOff + 2))
            return 0;
        const int br = static_cast<int>(read_be16(payload, proto::kExtBitrateOff));
        /** 200 kbps 以下是浪费时间，60000 以上超出这条链路的物理能力。 */
        return (br >= 200 && br <= 60000) ? br : 0;
    }

    auto parse_requested_size(Bytes header5, Bytes payload) noexcept -> RequestedSize
    {
        if (!well_formed(header5, payload, proto::kExtWidthOff + 4))
            return {};
        const auto w = read_be16(payload, proto::kExtWidthOff);
        const auto h = read_be16(payload, proto::kExtHeightOff);

        /**
     * w == 0 且 h > 0 是有效约定：「只定高度，宽度按设备比例推」。
     * w 在 1..319 之间仍视为错位字节，不是像素宽度。
     */
        if (w > 4096 || (w > 0 && w < 320))
            return {};
        if (h == 0)
            return (w > 0) ? RequestedSize{.width = w, .height = 0} : RequestedSize{};
        if (h < 200 || h > 4096)
            return {};
        return RequestedSize{.width = w, .height = h};
    }

    auto parse_requested_flags(Bytes header5, Bytes payload) noexcept -> std::uint8_t
    {
        if (!well_formed(header5, payload, proto::kExtFlagsOff + 1))
            return 0;
        return payload[proto::kExtFlagsOff];
    }

    auto parse_codec_preference(Bytes header5, Bytes payload) noexcept -> proto::CodecPref
    {
        if (!well_formed(header5, payload, proto::kExtCodecOff + 1))
            return proto::CodecPref::Auto;
        return proto::parse_codec_pref(payload[proto::kExtCodecOff]);
    }

    auto parse_client_identity(Bytes header5, Bytes payload) noexcept -> std::optional<Identity>
    {
        if (!well_formed(header5, payload, proto::kExtLenV2))
            return std::nullopt;
        return Identity{
            .tag = fixed_str(payload.subspan(proto::kExtTagOff, proto::kExtTagLen)),
            .version = fixed_str(payload.subspan(proto::kExtVersionOff, proto::kExtVersionLen)),
        };
    }

    auto identity_matches(std::string_view tag, std::string_view version) noexcept -> bool
    {
        return tag == proto::kClientTag && version == proto::kClientVersion;
    }

    auto parse_client_nonce(Bytes header5, Bytes payload) noexcept -> std::optional<Nonce>
    {
        if (!well_formed(header5, payload, proto::kExtLenV3))
            return std::nullopt;
        Nonce out{};
        std::copy_n(payload.begin() + static_cast<std::ptrdiff_t>(proto::kExtNonceOff),
                    proto::kExtNonceLen, out.begin());
        return out;
    }

    auto parse_client_connect(Bytes header5, Bytes payload) noexcept -> std::optional<ConnectHash>
    {
        if (!well_formed(header5, payload, proto::kExtLenV2))
            return std::nullopt;
        ConnectHash out{};
        std::copy_n(payload.begin() + static_cast<std::ptrdiff_t>(proto::kExtConnectOff),
                    proto::kExtConnectLen, out.begin());
        return out;
    }

    auto parse_client_public_endpoints(Bytes header5, Bytes payload) noexcept
        -> std::vector<PublicEndpoint>
    {
        std::vector<PublicEndpoint> out;
        if (!well_formed(header5, payload, proto::kExtLenV4))
            return out;
        const auto cap_len = static_cast<std::size_t>(header5[proto::kExtMarker.size()]);
        std::size_t off = proto::kExtPublicEndpointOff;
        while (off + proto::kExtPublicEndpointLen <= cap_len && out.size() < 4)
        {
            PublicEndpoint ep{};
            std::copy_n(payload.begin() + static_cast<std::ptrdiff_t>(off), 4, ep.ip.begin());
            ep.port = read_be16(payload, off + 4);
            off += proto::kExtPublicEndpointLen;
            // 拒绝明显非法/不可路由端点：0.0.0.0/8、回环、组播/保留、端口 0。
            const std::uint8_t b0 = ep.ip[0];
            if (ep.port == 0 || b0 == 0 || b0 == 127 || b0 >= 224)
                continue;
            const bool dup = std::any_of(out.begin(), out.end(), [&](const PublicEndpoint &e) {
                return e.ip == ep.ip && e.port == ep.port;
            });
            if (!dup)
                out.push_back(ep);
        }
        return out;
    }

    auto connect_matches(const ConnectHash &peer) noexcept -> bool
    {
        const auto local = core::uname_hash();
        /**
     * 全零表示 `uname -a` 都跑不起来。那不是"两边一致"，是"谁都不知道" ——
     * 按不匹配处理，宁可拒绝也不把未知当相同。
     */
        constexpr ConnectHash kZeros{};
        if (local == kZeros)
            return false;
        // 手写异或累积：不提前 return，耗时与相等前缀长度无关。
        std::uint8_t diff = 0;
        for (std::size_t i = 0; i < local.size(); ++i)
            diff = static_cast<std::uint8_t>(diff | (local[i] ^ peer[i]));
        return diff == 0;
    }

    auto fixed_str(Bytes raw) noexcept -> std::string
    {
        // 先按第一个 0 截断，再转成字符串。
        const auto end = std::find(raw.begin(), raw.end(), std::uint8_t{0});
        const std::size_t len = static_cast<std::size_t>(end - raw.begin());
        // 去掉首尾空白：客户端填身份串时容易多打空格。
        std::size_t begin = 0;
        while (begin < len && (raw[begin] == ' ' || raw[begin] == '\t'))
            ++begin;
        std::size_t stop = len;
        while (stop > begin && (raw[stop - 1] == ' ' || raw[stop - 1] == '\t'))
            --stop;
        /**
     * 直接按字节构造：非 UTF-8 也照样保留（C++ std::string 不要求编码合法），
     * 这样日志能把对方原样打出来，比替换成 `?` 更好排查。
     */
        return std::string(reinterpret_cast<const char *>(raw.data() + begin), stop - begin);
    }

}  // namespace tethrlink::ext
