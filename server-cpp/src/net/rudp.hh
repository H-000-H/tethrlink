#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "core/frame_auth.hh"

namespace tethrlink::net
{

    inline constexpr std::array<std::uint8_t, 4> kRudpMagic{'T', 'L', 'U', '1'};
    inline constexpr std::size_t kRudpHeader = 26;
    inline constexpr std::size_t kRudpMac = 8;
    inline constexpr std::size_t kRudpMaxDatagram = 1200;
    inline constexpr std::size_t kRudpMaxChunk = kRudpMaxDatagram - kRudpHeader - kRudpMac;

    inline constexpr std::uint8_t kTypeData = 1;
    inline constexpr std::uint8_t kTypeNack = 2;
    inline constexpr std::uint8_t kTypePing = 3;
    inline constexpr std::uint8_t kTypePong = 4;
    inline constexpr std::uint8_t kTypeBye = 5;
    inline constexpr std::uint8_t kTypeFec = 6;        // XOR FEC 冗余片（extra = xor_len）
    inline constexpr std::uint8_t kTypeKeyframe = 7;   // 带内 UDP 关键帧请求（零 TCP 队头阻塞）
    inline constexpr std::uint8_t kTypeLinkStats = 8;  // 带内 UDP 链路健康上报
    inline constexpr std::uint8_t kTypeInput =
        9;  // 带内 UDP 实时触控/鼠标输入（绕过 VPN TCP 中继）

    /** 打洞确认 T_PING 标志位：双方协商启用 SipHash-2-4 快速视频片校验（fmac=1）。 */
    inline constexpr std::uint8_t kFlagFastMac = 0x02;

    /**
     * 标准 SipHash-2-4（Aumasson-Bernstein）：key 为 16 字节（取 session mac_key 前 16B），
     * 返回 64 位认证值（小端写出为 8 字节 MAC）。用于已由整帧 AES-128-GCM 认证的视频/FEC 分片，
     * 省去对整帧密文重复做 SHA-256（~15ns vs ~1.5µs，两端零 JNI/OpenSSL 上下文开销）。
     */
    [[nodiscard]] auto siphash24(std::span<const std::uint8_t, 16> key,
                                 std::span<const std::uint8_t> data) noexcept -> std::uint64_t;

    /** 64 位字宽异或：`dst[0..len) ^= src[0..len)`，便于编译器自动矢量化为 AVX2/NEON。 */
    void xor_bytes_fast(std::uint8_t *dst, const std::uint8_t *src, std::size_t len) noexcept;

    /**
 * 一帧的补发窗口。超过这个时长的帧即使收到 NACK 也不再补 ——
 * 客户端那边已经因为超时把整帧丢了。
 */
    inline constexpr double kFrameDeadlineS = 0.4;

    /**
 * 发送环容量。必须是 2 的幂（取模用 & kSendRingMask 而非 % 除法），且要能覆盖
 * deadline 内含大帧突发（1080p AV1/H.265 场景切换可达 ~300 片）的所有片。
 */
    inline constexpr std::size_t kSendRing = 8192;
    inline constexpr std::size_t kSendRingMask = kSendRing - 1;
    static_assert((kSendRing & kSendRingMask) == 0, "kSendRing 必须是 2 的幂");

    /** 半片头：一条报文的全部字段（不含载荷）。 */
    struct RudpHeader
    {
        std::uint8_t type = 0;
        std::uint8_t flags = 0;
        std::uint32_t seq = 0;
        std::uint32_t base = 0;
        std::uint32_t frame = 0;
        std::uint16_t index = 0;
        std::uint16_t total = 0;
        std::uint16_t length = 0;
        std::uint16_t extra = 0;  // p[24..25]：FEC 校验组 xor_len，其余包类型置 0
    };

    /** 一条验签通过的报文。 */
    struct RudpPacket
    {
        RudpHeader header;
        // 载荷视图 —— 指向调用方传进来的缓冲区，**不拥有**。
        // 使用期不能超过那次 open 的输入缓冲区存活期。
        std::span<const std::uint8_t> body;
    };

    /** 报文编解码器。只持有 mac 密钥（enc 用不上，见文件头）。 */
    class RudpCodec
    {
    public:
        explicit RudpCodec(const crypto::SessionKeys &keys, bool fast_mac = false) noexcept
            : keys_(keys),
              fast_mac_(fast_mac)
        {
        }

        void set_fast_mac(bool on) noexcept { fast_mac_ = on; }
        [[nodiscard]] auto fast_mac() const noexcept -> bool { return fast_mac_; }

        /**
     * 组一条报文并追加到 `out`。
     * chunk 超过 kRudpMaxChunk 时返回 false —— 调用方必须自己切片，
     * 这里不替你切，因为切片的 seq 分配是发送环的事。
     */
        [[nodiscard]] auto seal(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                                std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                                std::uint16_t total, std::span<const std::uint8_t> chunk,
                                std::vector<std::uint8_t> &out, std::uint16_t extra = 0) const
            -> bool;

        /** 无分配版本：直接写入固定容量缓冲 `dst`，返回写入字节数（失败返回 0）。 */
        [[nodiscard]] auto seal_into(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                                     std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                                     std::uint16_t total, std::span<const std::uint8_t> chunk,
                                     std::span<std::uint8_t> dst,
                                     std::uint16_t extra = 0) const noexcept -> std::size_t;

        /** 便捷重载：返回新分配的报文。 */
        [[nodiscard]] auto seal(std::uint8_t type, std::uint8_t flags, std::uint32_t seq,
                                std::uint32_t base, std::uint32_t frame, std::uint16_t index,
                                std::uint16_t total, std::span<const std::uint8_t> chunk) const
            -> std::optional<std::vector<std::uint8_t>>;

        /**
     * 解析 + 验签。任何一步失败返回 nullopt，不区分原因 ——
     * 攻击者不该从"哪一步失败"里学到东西。
     */
        [[nodiscard]] auto open(std::span<const std::uint8_t> data) const noexcept
            -> std::optional<RudpPacket>;

    private:
        crypto::SessionKeys keys_;
        bool fast_mac_ = false;
    };

    /**
 * NACK 载荷：want_frame(4) | count(2) | index[count](2 each)
 * 注意 body 里的 `want_frame` 与头部里的 `frame` **不一定相同** ——
 * 头部 frame 是"这条 NACK 报文所属的帧号"，客户端置 0；body 的
 * want_frame 才是"我要补哪一帧"。历史原因，但两端都这么发，跟着走。
 */
    struct NackRequest
    {
        std::uint32_t want_frame = 0;
        std::vector<std::uint16_t> indices;
    };

    /**
 * 解析 NACK 载荷。长度不足时返回 nullopt。
 * `count` 只是声明值，必须按实际剩余长度裁掉。
 * 规则：载荷短于 `6 + 2*count` 就整条丢弃，不"尽力而为"地读前几项 ——
 * 声明数与实际长度不符只可能是畸形包或被截断，猜着往下读会让后续
 * 字节错位。
 */
    [[nodiscard]] auto parse_nack(std::span<const std::uint8_t> body) noexcept
        -> std::optional<NackRequest>;

}  // namespace tethrlink::net
