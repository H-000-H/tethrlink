#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/constants.hh"
#include "core/frame_auth.hh"

namespace tethrlink::aux
{

    /** / 剪贴板通道的魔数。 */
    inline constexpr std::string_view kClipboardMagic = "TLCB1";
    /** / 音频通道的魔数（裸 PCM 载荷，老客户端 / 老服务端用）。 */
    inline constexpr std::string_view kAudioMagic = "TLAU1";
    /**
 * 音频通道的 Opus 魔数。
 *
 * 客户端知道自己的解码器可用（JNI libopus 加载成功）时发 `TLAU2`
 * 而不是 `TLAU1`，表示"我能解 Opus，载荷改成 Opus"。
 *
 * 为什么用魔数而不是握手后再发一个能力字节：
 *   · 握手是 "魔数 + 16 字节 nonce"，固定 21 字节。加一个能力字节会让
 *     老服务端（只读 21 字节）把多出来的字节当成第一帧的长度前缀 → 解析
 *     错位，等于把老服务端弄坏；
 *   · 用魔数做能力协商，老服务端收到 `TLAU2` 直接判不认识并关连接，
 *     客户端收到 EOF 就退回 `TLAU1`（裸 PCM）——零协议改动、天然向后兼容。
 */
    inline constexpr std::string_view kAudioMagicOpus = "TLAU2";

    /** / v5 帧固定前缀长度：`len(4) + iv(12) + tag(16)`。 */
    inline constexpr std::size_t kFrameHeader = 4 + proto::kIvLen + proto::kTagLen;

    /** 一帧载荷的体积下限（不含 4 字节长度前缀）。 */
    inline constexpr std::size_t kMinFrameLen = proto::kIvLen + proto::kTagLen;

    /** 一帧载荷的体积上限。 */
    inline constexpr std::size_t kMaxFrameLen = 16 * 1024 * 1024;

    static_assert(kMinFrameLen == 28, "载荷下限必须为 iv + tag = 28 字节");
    static_assert(kMaxFrameLen == 16 * 1024 * 1024, "载荷上限必须为 16 MiB");

    /** / 握手完成后协商出的会话材料。 */
    struct Handshake
    {
        crypto::SessionKeys keys{};      ///< 双向加密所需的密钥。
        crypto::Nonce16 server_nonce{};  ///< 服务端发出的 nonce（测试需要复现）。
    };

    /** 握手请求的解析结果。 */
    struct ParsedHello
    {
        crypto::Nonce16 client_nonce{};  ///< 客户端 nonce。
        std::size_t consumed = 0;        ///< 实际消费的字节数。
    };

    /** 解析握手请求的前半段（魔数 + client_nonce），不触碰 socket。 */
    [[nodiscard]] auto parse_hello(std::span<const std::uint8_t> data,
                                   std::string_view magic) noexcept -> std::optional<ParsedHello>;

    /** 握手请求的期望长度（魔数 + 16 字节 nonce）。 */
    [[nodiscard]] constexpr auto hello_size(std::string_view magic) noexcept -> std::size_t
    {
        return magic.size() + proto::kNonceLen;
    }

    /** 生成服务端 nonce。 */
    [[nodiscard]] auto make_server_nonce() -> crypto::Nonce16;

    // ── 帧读取 ──────────────────────────────────────────────────────────────────

    /** / 从字节流头部判断下一帧的状态。 */
    enum class FrameState : std::uint8_t
    {
        NeedMore = 0,  ///< 数据尚不足一帧，继续接收。
        Ready,         ///< 已凑齐一帧，调用方可取走 `total` 字节。
        Malformed,     ///< 长度非法，会话必须断开。
    };

    /** / `probe_frame()` 的判定结果。 */
    struct FrameProbe
    {
        FrameState state = FrameState::NeedMore;  ///< 判定结果。
        std::size_t total = 0;                    ///< `Ready` 时有效：整帧长度（含 4 字节前缀）。
        std::size_t payload_len = 0;              ///< `Ready` 时有效：载荷长度（不含前缀）。
    };

    /** 判断缓冲区头部是否已构成完整的一帧。 */
    [[nodiscard]] auto probe_frame(std::span<const std::uint8_t> buf) noexcept -> FrameProbe;

    /** / 一帧解密后的明文。 */
    struct OpenedFrame
    {
        std::vector<std::uint8_t> plain;  ///< 解密结果。
    };

    /** 从帧体（不含 4 字节长度前缀）解出明文。 */
    [[nodiscard]] auto open_frame_body(std::span<const std::uint8_t> body,
                                       crypto::FrameVerifier &verifier)
        -> std::optional<OpenedFrame>;

    /** 文本通道用：解出明文后按 UTF-8 宽松解码。 */
    [[nodiscard]] auto open_text_frame(std::span<const std::uint8_t> body,
                                       crypto::FrameVerifier &verifier)
        -> std::optional<std::string>;

    /** UTF-8 宽松解码：非法序列替换为 U+FFFD，不丢数据。 */
    [[nodiscard]] auto utf8_replace(const std::uint8_t *p, std::size_t n) -> std::string;

}  // namespace tethrlink::aux
