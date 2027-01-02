#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/constants.hh"
#include "core/expected.hh"

namespace tethrlink::input
{

    using Bytes = std::span<const std::uint8_t>;

    /**
 * 一条已拆分的消息。`payload` 指向**调用方那块缓冲区**，不拷贝 ——
 * 输入路径每秒几百条，没必要为每条分配一次内存。生命周期见 parse()。
 */
    struct Message
    {
        proto::InputType type{};
        Bytes payload{};
    };

    /**
 * 拆分结果：完整的消息 + 尚未凑齐的尾部。
 * TCP 送来的分片任意，所以剩余字节必须带到下一次 read，不能丢。
 * `messages` 里的 span 指向传入的 buffer，**必须在 buffer 存活期间使用**。
 */
    struct SplitResult
    {
        std::vector<Message> messages;
        std::size_t consumed = 0;  // 已被消费的字节数；余下的从 buffer[consumed] 开始
    };

    /**
 * 拆消息。不认识的 type 照样产出（带 payload），由上层决定跳过 ——
 * 显式长度保证了这一步永远不会失步。
 */
    [[nodiscard]] auto split(Bytes buffer) noexcept -> SplitResult;

    // ── 各类型的解码 ────────────────────────────────────────────────────────────
    // 全部返回 expected：失败带原因，成功带结构化数据。

    struct Motion
    {
        float nx = 0.0F;
        float ny = 0.0F;
    };

    struct TouchEvent
    {
        std::uint8_t phase = 0;  // 0=DOWN, 1=MOVE, 2=UP, 3=CANCEL
        std::uint8_t slot = 0;
        float nx = 0.0F;
        float ny = 0.0F;
    };

    struct Button
    {
        std::uint16_t evdev = 0;  // 已翻译成 evdev 码
        bool pressed = false;
    };

    struct HidKey
    {
        std::uint8_t usage = 0;
        bool pressed = false;
        std::uint8_t modifiers = 0;
    };

    /** payload 必须恰好 8 字节（两个 f32 BE）。 */
    [[nodiscard]] auto decode_motion(Bytes payload) -> Result<Motion>;

    /** payload 必须恰好 2 字节；按钮索引必须在已知表里。 */
    [[nodiscard]] auto decode_button(Bytes payload) -> Result<Button>;

    /** payload 必须恰好 8 字节。 */
    [[nodiscard]] auto decode_axis(Bytes payload) -> Result<Motion>;

    /** payload 必须恰好 10 字节（phase u8 + slot u8 + 2×f32 BE）。 */
    [[nodiscard]] auto decode_touch(Bytes payload) -> Result<TouchEvent>;

    /**
 * 键盘消息的 payload 是定长 8 字节（客户端所有消息统一 8 字节），
 * 码点在前 4 字节 —— 所以只要求 >= 4，不要求恰好相等。
 */
    [[nodiscard]] auto decode_keyboard(Bytes payload) -> Result<std::uint32_t>;

    /** MSG_KEY_HID：至少 3 字节，只读前三个。usage == 0 视为非法。 */
    [[nodiscard]] auto decode_key_hid(Bytes payload) -> Result<HidKey>;

    /** 电源与系统控制：1 字节，1=重启 2=关机 3=锁屏 4=睡眠 5=Ctrl+Alt+Del(SAS)。 */
    enum class PowerAction : std::uint8_t
    {
        Reboot = 1,
        Shutdown = 2,
        Lock = 3,
        Sleep = 4,
        SendSas = 5
    };
    [[nodiscard]] auto decode_power(Bytes payload) -> Result<PowerAction>;

    /** 声音路由：0=两端都有声 1=只有手机有声。 */
    [[nodiscard]] auto decode_audio_route(Bytes payload) -> Result<bool /*phone_only*/>;

    // ── 坐标换算 ────────────────────────────────────────────────────────────────

    struct Pixel
    {
        double x = 0.0;
        double y = 0.0;
    };

    /**
 * 归一化 [0,1] → ScreenCast 流内的像素坐标。
 * 值一律**钳位**而不是信任：输入来自远端，畸形值不能把指针送到意外位置。
 * 非有限值（NaN / Inf）直接拒绝 —— 钳位一个 NaN 会得到一个"看起来合理"
 * 的坐标，那比拒绝更危险。
 */
    [[nodiscard]] auto to_stream_coords(double nx, double ny, int width, int height) noexcept
        -> std::optional<Pixel>;

}  // namespace tethrlink::input
