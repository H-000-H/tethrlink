#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/constants.hh"
#include "core/expected.hh"

namespace tethrlink::crypto
{

    using Bytes = std::span<const std::uint8_t>;
    using Psk = std::span<const std::uint8_t>;
    using Nonce16 = std::array<std::uint8_t, proto::kNonceLen>;

    /** 一条连接的密钥。客户端与服务端用同一对 nonce 各自推导，结果必须一致。 */
    struct SessionKeys
    {
        std::array<std::uint8_t, proto::kKeyLen> enc{};
        std::array<std::uint8_t, proto::kKeyLen> mac{};
        /**
     * 本连接用哪种帧加密算法。握手阶段由客户端能力位决定（协商结果），
     * 派生的 enc/mac 密钥两种算法共用：CTR+HMAC 用 enc(32B) 和 mac(32B)，
     * AES-128-GCM 取 enc 的前 16 字节当 AES 密钥（GCM 的 tag 自带认证，
     * mac 不再用）。缺省 CtrHmac —— 老客户端不发能力位，保持原行为。
     */
        proto::FrameAlg alg = proto::FrameAlg::CtrHmac;
    };

    /** 推导会话密钥。nonce 必须各 16 字节。 */
    [[nodiscard]] auto derive_session_keys(const Nonce16 &client_nonce, const Nonce16 &server_nonce,
                                           Psk psk) -> Result<SessionKeys>;

    /**
 * 从配置里找 PSK：环境变量 `TETHRLINK_PSK` → `~/.config/tethrlink/psk` →
 * `settings.json` 的 `psk` 字段。
 * 三者都要，因为各自的失效场景不同：
 * - 环境变量：临场调试，不改文件就能换；
 * - 独立文件：settings 模块重写 settings.json 时会丢掉未知字段，
 * psk 就这样被覆盖过 —— 表现为每次握手都失败、客户端反复断连；
 * - settings.json：配对时生成的密钥存这里（0600）。
 */
    [[nodiscard]] auto load_psk() -> Result<std::vector<std::uint8_t>>;

    /**
     * 原子写入 PSK 并双写备份（Linux: ~/.config/tethrlink/psk + ~/.local/share/tethrlink/psk.bak；
     * Windows: %APPDATA%\tethrlink\psk + %ProgramData%\TethrLink\psk），确保重装/升级/服务切换绝不丢失。
     */
    [[nodiscard]] auto save_psk(std::string_view psk) -> bool;

    /** 计算帧标签：HMAC-SHA256(mac_key, iv ‖ ciphertext) 的前 16 字节。 */
    [[nodiscard]] auto frame_tag(Bytes iv, Bytes ciphertext, const SessionKeys &keys)
        -> std::array<std::uint8_t, proto::kTagLen>;

    /** 对任意数据算标签（输入帧把 type 也纳入认证范围时用）。 */
    [[nodiscard]] auto data_tag(Bytes data, const SessionKeys &keys)
        -> std::array<std::uint8_t, proto::kTagLen>;

    /**
 * 发送端。IV 单调递增，接收端据此拒绝重放。
 * 初始 IV 取 8 字节随机数左移 32 位，因此同一条连接内 IV 空间充裕，
 * 而且不同连接的起始点互相独立 —— 抓包录下的帧搬到新会话必然 IV 校验失败。
 */
    class FrameCryptor
    {
    public:
        explicit FrameCryptor(const SessionKeys &keys) noexcept;

        /** 打包成一整帧（含 4 字节长度前缀）。 */
        [[nodiscard]] auto pack(Bytes payload) -> Result<std::vector<std::uint8_t>>;

        /**
     * **零拷贝封帧**：把已经放在 frame 里的明文就地加密成完整帧。
     *
     * frame 布局与 pack() 的输出逐字节相同：
     *   [len:4][iv:12][tag:16][ciphertext:payload_len]
     * 调用方只需把明文**直接读进** frame 的 ciphertext 区（偏移 4+12+16），
     * 然后调这个函数。它只写长度前缀 / IV / 回填 tag，并在原地加密 ——
     * 不分配、不拷贝任何载荷字节。
     *
     * 为什么需要：音频每 20ms 一块（3840B），旧链路是
     *   pipe → read() 8KB 栈缓冲 → carry_ 堆缓冲 → out vector（拷贝）
     *   → pack() 新建整帧（再拷贝）→ 加密
     * 20ms 一次 × 4 次拷贝 + 2 次堆分配。零拷贝版本把明文直接从 pipe 读进
     * 最终帧缓冲，这里只做一次原地加密。
     *
     * 返回 false 表示 frame 太小 / 加密失败（与 pack 的错误语义一致）。
     */
        [[nodiscard]] auto seal_in_place(std::span<std::uint8_t> frame,
                                         std::size_t payload_len) noexcept -> bool;

    private:
        [[nodiscard]] auto next_iv() -> std::array<std::uint8_t, proto::kIvLen>;

        SessionKeys keys_{};
        std::uint64_t iv_hi_ = 0;  // 高 64 位
        std::uint32_t iv_lo_ = 0;  // 低 32 位；96 位计数器
    };

    /** 接收端：验签 → 校验 IV 新鲜度 → 解密。 */
    class FrameVerifier
    {
    public:
        explicit FrameVerifier(const SessionKeys &keys) noexcept;

        /**
     * 完整的帧（iv + tag + ciphertext）。任何一步失败都返回 nullopt，
     * 调用方只记一次失败计数即可 —— 不区分是哪一步，避免把区别暴露给攻击者。
     */
        [[nodiscard]] auto open_frame(Bytes iv, Bytes tag, Bytes ciphertext)
            -> std::optional<std::vector<std::uint8_t>>;

        /** 标签已由调用方校验过，这里只做 IV 新鲜度检查并解密。 */
        [[nodiscard]] auto open_after_auth(Bytes iv, Bytes ciphertext)
            -> std::optional<std::vector<std::uint8_t>>;

        /**
     * **输入帧专用**：标签覆盖 type 字节。
     * 客户端的 `FrameCrypto.seal()` 是这样算 MAC 的：
     * mac.update(iv); mac.update(type); mac.update(ct); tag = mac[:16]
     * 而 `open_frame()` 的标签范围是 `iv ‖ ciphertext`，**不含 type** ——
     * 拿它解输入帧会 100% 验签失败。
     * 这个区别在协议里是刻意的：输入帧的 type 决定了 payload 怎么解释，
     * 若不纳入认证，攻击者可以把一帧 motion 改标成 button，用同样的密文
     * 触发完全不同的动作。
     */
        [[nodiscard]] auto open_typed_frame(std::uint8_t type, Bytes iv, Bytes tag,
                                            Bytes ciphertext)
            -> std::optional<std::vector<std::uint8_t>>;

    private:
        [[nodiscard]] auto check_and_advance_iv(Bytes iv) -> bool;

        SessionKeys keys_{};
        // IV 拆成 hi/lo 分段保存：96 位整数在 32 位平台上没有原生类型，
        // 而 __int128 不是标准。比较时先比 hi、相等再比 lo。
        bool seen_any_ = false;  // 还没见过任何 IV 时不做"必须递增"的要求
        std::uint64_t last_hi_ = 0;
        std::uint32_t last_lo_ = 0;
    };

    /**
 * ── 身份心跳 ────────────────────────────────────────────────────────────────
 * 负载 20 字节 = tag(8) + version(12)，定长零填充。
 */
    [[nodiscard]] auto identity_payload(std::string_view tag, std::string_view version)
        -> std::array<std::uint8_t, 20>;

    struct ParsedIdentity
    {
        std::string tag;
        std::string version;
    };
    [[nodiscard]] auto parse_identity_payload(Bytes payload) -> std::optional<ParsedIdentity>;

    /**
 * 常量时间比较。用于比对 MAC —— 普通 `==` 会在第一个不同字节返回，
 * 通过计时能反推出正确前缀。
 */
    [[nodiscard]] auto constant_time_equal(Bytes a, Bytes b) noexcept -> bool;

}  // namespace tethrlink::crypto
