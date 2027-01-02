#include "net/rudp.hh"

#include "net/byte_order.hh"

#include <bit>
#include <cstring>
#include <string>

#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace tethrlink::net
{
    namespace
    {

        using Bytes = std::span<const std::uint8_t>;

        [[nodiscard]] constexpr auto rotl64(std::uint64_t x, int b) noexcept -> std::uint64_t
        {
            return (x << b) | (x >> (64 - b));
        }

        [[nodiscard]] inline auto load_le64(const std::uint8_t *p) noexcept -> std::uint64_t
        {
            std::uint64_t v = 0;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }

        inline void sipround(std::uint64_t &v0, std::uint64_t &v1, std::uint64_t &v2,
                             std::uint64_t &v3) noexcept
        {
            v0 += v1;
            v1 = rotl64(v1, 13);
            v1 ^= v0;
            v0 = rotl64(v0, 32);
            v2 += v3;
            v3 = rotl64(v3, 16);
            v3 ^= v2;
            v0 += v3;
            v3 = rotl64(v3, 21);
            v3 ^= v0;
            v2 += v1;
            v1 = rotl64(v1, 17);
            v1 ^= v2;
            v2 = rotl64(v2, 32);
        }

        [[nodiscard]] inline auto is_fast_mac_type(std::uint8_t type) noexcept -> bool
        {
            return type == kTypeData || type == kTypeFec;
        }

        inline void compute_tag8(std::uint8_t type, Bytes signed_part,
                                 const crypto::SessionKeys &keys, bool fast_mac,
                                 std::uint8_t out[kRudpMac]) noexcept
        {
            if (fast_mac && is_fast_mac_type(type))
            {
                const std::size_t auth_len =
                    std::min<std::size_t>(signed_part.size(), kRudpHeader + 8U);
                const std::uint64_t h =
                    siphash24(std::span<const std::uint8_t, 16>(keys.mac.data(), 16),
                              signed_part.subspan(0, auth_len));
                if constexpr (std::endian::native == std::endian::little)
                    std::memcpy(out, &h, 8);
                else
                    for (std::size_t i = 0; i < 8; ++i)
                        out[i] = static_cast<std::uint8_t>((h >> (i << 3U)) & 0xFFU);
                return;
            }
            const auto tag = crypto::data_tag(signed_part, keys);
            std::memcpy(out, tag.data(), kRudpMac);
        }

    }  // namespace

    auto siphash24(std::span<const std::uint8_t, 16> key,
                   std::span<const std::uint8_t> data) noexcept -> std::uint64_t
    {
        const std::uint64_t k0 = load_le64(key.data());
        const std::uint64_t k1 = load_le64(key.data() + 8);
        std::uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
        std::uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
        std::uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
        std::uint64_t v3 = 0x7465646279746573ULL ^ k1;

        const std::uint8_t *p = data.data();
        const std::size_t len = data.size();
        const std::size_t full_blocks = len >> 3U;
        const std::uint8_t *const end = p + (full_blocks << 3U);
        for (; p < end; p += 8)
        {
            const std::uint64_t m = load_le64(p);
            v3 ^= m;
            sipround(v0, v1, v2, v3);
            sipround(v0, v1, v2, v3);
            v0 ^= m;
        }

        std::uint64_t b = static_cast<std::uint64_t>(len & 0xFFU) << 56;
        const std::uint8_t *tail = end;
        switch (len & 7U)
        {
        case 7: b |= static_cast<std::uint64_t>(tail[6]) << 48; [[fallthrough]];
        case 6: b |= static_cast<std::uint64_t>(tail[5]) << 40; [[fallthrough]];
        case 5: b |= static_cast<std::uint64_t>(tail[4]) << 32; [[fallthrough]];
        case 4: b |= static_cast<std::uint64_t>(tail[3]) << 24; [[fallthrough]];
        case 3: b |= static_cast<std::uint64_t>(tail[2]) << 16; [[fallthrough]];
        case 2: b |= static_cast<std::uint64_t>(tail[1]) << 8; [[fallthrough]];
        case 1: b |= static_cast<std::uint64_t>(tail[0]); break;
        case 0: break;
        }

        v3 ^= b;
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        v0 ^= b;

        v2 ^= 0xFFULL;
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        return v0 ^ v1 ^ v2 ^ v3;
    }

    void xor_bytes_fast(std::uint8_t *__restrict dst, const std::uint8_t *__restrict src,
                        std::size_t len) noexcept
    {
        std::size_t i = 0;
#if defined(__AVX2__)
        for (; i + 32U <= len; i += 32U)
        {
            const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(dst + i));
            const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm256_xor_si256(va, vb));
        }
#elif defined(__SSE2__)
        for (; i + 32U <= len; i += 32U)
        {
            const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst + i));
            const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst + i + 16U));
            const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i + 16U));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_xor_si128(a0, b0));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 16U), _mm_xor_si128(a1, b1));
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        for (; i + 32U <= len; i += 32U)
        {
            vst1q_u8(dst + i, veorq_u8(vld1q_u8(dst + i), vld1q_u8(src + i)));
            vst1q_u8(dst + i + 16U, veorq_u8(vld1q_u8(dst + i + 16U), vld1q_u8(src + i + 16U)));
        }
#else
        for (; i + 32U <= len; i += 32U)
        {
            std::uint64_t a0 = 0, b0 = 0, a1 = 0, b1 = 0, a2 = 0, b2 = 0, a3 = 0, b3 = 0;
            std::memcpy(&a0, dst + i, 8U);
            std::memcpy(&b0, src + i, 8U);
            std::memcpy(&a1, dst + i + 8U, 8U);
            std::memcpy(&b1, src + i + 8U, 8U);
            std::memcpy(&a2, dst + i + 16U, 8U);
            std::memcpy(&b2, src + i + 16U, 8U);
            std::memcpy(&a3, dst + i + 24U, 8U);
            std::memcpy(&b3, src + i + 24U, 8U);
            a0 ^= b0;
            a1 ^= b1;
            a2 ^= b2;
            a3 ^= b3;
            std::memcpy(dst + i, &a0, 8U);
            std::memcpy(dst + i + 8U, &a1, 8U);
            std::memcpy(dst + i + 16U, &a2, 8U);
            std::memcpy(dst + i + 24U, &a3, 8U);
        }
#endif
        for (; i + 8U <= len; i += 8U)
        {
            std::uint64_t a = 0;
            std::uint64_t b = 0;
            std::memcpy(&a, dst + i, 8U);
            std::memcpy(&b, src + i, 8U);
            a ^= b;
            std::memcpy(dst + i, &a, 8U);
        }
        for (; i < len; ++i)
            dst[i] ^= src[i];
    }

    auto RudpCodec::seal_into(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                              std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                              std::uint16_t total, Bytes chunk, std::span<std::uint8_t> dst,
                              std::uint16_t extra) const noexcept -> std::size_t
    {
        /** 超过单片上限就拒 —— 静默截断会导致接收端重组出的帧是废数据。 */
        if (chunk.size() > kRudpMaxChunk || chunk.size() > 0xFFFF)
            return 0;

        const std::size_t need = kRudpHeader + chunk.size() + kRudpMac;
        if (dst.size() < need)
            return 0;

        std::uint8_t *p = dst.data();
        std::memcpy(p, kRudpMagic.data(), kRudpMagic.size());
        p[4] = type;
        p[5] = flags;
        put_be32(p + 6, seq);
        put_be32(p + 10, base);
        put_be32(p + 14, frame);
        put_be16(p + 18, index);
        put_be16(p + 20, total);
        put_be16(p + 22, static_cast<std::uint16_t>(chunk.size()));
        put_be16(p + 24, extra);

        if (!chunk.empty())
            std::memcpy(p + kRudpHeader, chunk.data(), chunk.size());

        // MAC 覆盖**整条报文去掉 MAC 本身**的部分（fmac 协商模式下 DATA/FEC 走 SipHash-2-4）。
        const auto body_len = kRudpHeader + chunk.size();
        compute_tag8(type, Bytes(p, body_len), keys_, fast_mac_, p + body_len);
        return need;
    }

    auto RudpCodec::seal(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                         std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                         std::uint16_t total, Bytes chunk, std::vector<std::uint8_t> &out,
                         std::uint16_t extra) const -> bool
    {
        if (chunk.size() > kRudpMaxChunk || chunk.size() > 0xFFFF)
            return false;

        const std::size_t begin = out.size();
        const std::size_t need = kRudpHeader + chunk.size() + kRudpMac;
        out.resize(begin + need);
        const std::size_t written =
            seal_into(type, flags, seq, base, frame, index, total, chunk,
                      std::span<std::uint8_t>(out.data() + begin, need), extra);
        if (written == 0)
        {
            out.resize(begin);
            return false;
        }
        return true;
    }

    auto RudpCodec::seal(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                         std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                         std::uint16_t total, Bytes chunk) const
        -> std::optional<std::vector<std::uint8_t>>
    {
        std::vector<std::uint8_t> out;
        if (!seal(type, flags, seq, base, frame, index, total, chunk, out))
            return std::nullopt;
        return out;
    }

    auto RudpCodec::open(Bytes data) const noexcept -> std::optional<RudpPacket>
    {
        /** 最短报文：头 + 0 载荷 + MAC。 */
        if (data.size() < kRudpHeader + kRudpMac)
            return std::nullopt;
        if (std::memcmp(data.data(), kRudpMagic.data(), kRudpMagic.size()) != 0)
            return std::nullopt;

        // 长度字段是**自证的**：必须满足 len == total - 头 - MAC。
        // 只判 len <= 剩余是不够的 —— 那样末尾多出来的字节会被当成长度
        // 之外的填充，而 MAC 又是按实际收到的全部字节算的，两边口径不一致
        // 就会出现"能验签通过但载荷错位"的包。
        const std::uint16_t body_len = get_be16(data.data() + 22);
        if (data.size() != kRudpHeader + static_cast<std::size_t>(body_len) + kRudpMac)
            return std::nullopt;

        // 先验签，再解释任何字段。顺序不能反：header 里的 seq/frame 会影响
        // 上层状态（发送环、重组缓冲），让伪造包走到那一步白费 CPU。
        const auto body_span = Bytes(data.data(), data.size() - kRudpMac);
        const auto got = Bytes(data.data() + data.size() - kRudpMac, kRudpMac);
        std::array<std::uint8_t, kRudpMac> want{};
        compute_tag8(data[4], body_span, keys_, fast_mac_, want.data());
        /**
     * 常量时间比较：普通 == 会在第一个不同字节返回，通过计时能反推出
     * 正确前缀。这里 MAC 只有 8 字节，计时攻击的窗口更小但依然存在。
     */
        if (!crypto::constant_time_equal(Bytes(want.data(), kRudpMac), got))
            return std::nullopt;

        RudpPacket pkt;
        pkt.header.type = data[4];
        pkt.header.flags = data[5];
        pkt.header.seq = get_be32(data.data() + 6);
        pkt.header.base = get_be32(data.data() + 10);
        pkt.header.frame = get_be32(data.data() + 14);
        pkt.header.index = get_be16(data.data() + 18);
        pkt.header.total = get_be16(data.data() + 20);
        pkt.header.length = body_len;
        pkt.header.extra = get_be16(data.data() + 24);
        pkt.body = data.subspan(kRudpHeader, body_len);
        return pkt;
    }

    auto parse_nack(Bytes body) noexcept -> std::optional<NackRequest>
    {
        /** 头 6 字节：want_frame(4) + count(2)。 */
        if (body.size() < 6)
            return std::nullopt;
        NackRequest req;
        req.want_frame = get_be32(body.data());
        const std::uint16_t count = get_be16(body.data() + 4);

        // 声明数与实际长度不符 → 整条丢弃。
        // 不能"取能取到的部分"：那会让一条被截断的 NACK 变成"只补前几片"，
        // 剩下几片静默不补，表现是画面局部花屏且永不恢复。
        const std::size_t need = 6 + static_cast<std::size_t>(count) * 2;
        if (body.size() < need)
            return std::nullopt;

        req.indices.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            req.indices.push_back(get_be16(body.data() + 6 + i * 2));
        return req;
    }

}  // namespace tethrlink::net
