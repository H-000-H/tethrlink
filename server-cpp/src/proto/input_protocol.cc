#include "proto/input_protocol.hh"

#include <algorithm>  // std::clamp
#include <bit>
#include <cmath>
#include <cstring>

namespace tethrlink::input
{

    namespace
    {

        /**
 * 大端 f32 → 本机 float。
 * 不用 memcpy 到 float 再判断字节序：`std::endian` 在编译期就知道了，
 * 判一次比每次 memcpy + 条件反转更省，也更直白。
 */
        [[nodiscard]] auto read_be_f32(Bytes b, std::size_t off) noexcept -> float
        {
            const std::uint32_t bits = read_be32(b, off);
            return std::bit_cast<float>(bits);
        }

    }  // namespace

    auto split(Bytes buffer) noexcept -> SplitResult
    {
        SplitResult out;
        out.messages.reserve(8);  // 一个 TCP 段通常 1~3 条，给点余量避免扩容

        std::size_t off = 0;
        /** `>= kInputHeaderLen` 而不是 `> 0`：不足一个头就直接留作余量。 */
        while (buffer.size() - off >= proto::kInputHeaderLen)
        {
            const auto raw_type = buffer[off];
            const std::uint8_t length = buffer[off + 1];
            const std::size_t end = off + proto::kInputHeaderLen + length;
            if (buffer.size() < end)
                break;  // 不完整，等更多字节
            // type 未知时**照样**产出。`InputType` 是枚举，但没有登记的值
            // 在这里只是"不认识的类型"，上层用 `is_known()` 判断后跳过即可。
            out.messages.push_back(Message{
                .type = static_cast<proto::InputType>(raw_type),
                .payload = buffer.subspan(off + proto::kInputHeaderLen, length),
            });
            off = end;
        }
        out.consumed = off;
        return out;
    }

    auto decode_motion(Bytes payload) -> Result<Motion>
    {
        if (payload.size() != 8)
            return pse::err(malformed("pointer motion 应为 8 字节"));
        return pse::ok(Motion{.nx = read_be_f32(payload, 0), .ny = read_be_f32(payload, 4)});
    }

    auto decode_button(Bytes payload) -> Result<Button>
    {
        if (payload.size() != 2)
            return pse::err(malformed("pointer button 应为 2 字节"));
        const auto evdev = proto::button_to_evdev(payload[0]);
        if (evdev == 0)
            return pse::err(malformed("未知按钮索引"));
        return pse::ok(Button{.evdev = evdev, .pressed = payload[1] != 0});
    }

    auto decode_axis(Bytes payload) -> Result<Motion>
    {
        if (payload.size() != 8)
            return pse::err(malformed("pointer axis 应为 8 字节"));
        return pse::ok(Motion{.nx = read_be_f32(payload, 0), .ny = read_be_f32(payload, 4)});
    }

    auto decode_touch(Bytes payload) -> Result<TouchEvent>
    {
        if (payload.size() != 10)
            return pse::err(malformed("touch 应为 10 字节"));
        return pse::ok(TouchEvent{
            .phase = payload[0],
            .slot = payload[1],
            .nx = read_be_f32(payload, 2),
            .ny = read_be_f32(payload, 6),
        });
    }

    auto decode_keyboard(Bytes payload) -> Result<std::uint32_t>
    {
        if (payload.size() < 4)
            return pse::err(malformed("keyboard 至少 4 字节"));
        return pse::ok(read_be32(payload, 0));
    }

    auto decode_key_hid(Bytes payload) -> Result<HidKey>
    {
        if (payload.size() < 3)
            return pse::err(malformed("key_hid 至少 3 字节"));
        if (payload[0] == 0)
        {
            // usage 0 在 HID 里是 "No Event"，不是真实按键。
            return pse::err(malformed("key_hid usage 为 0"));
        }
        return pse::ok(HidKey{
            .usage = payload[0],
            .pressed = payload[1] != 0,
            .modifiers = payload[2],
        });
    }

    auto decode_power(Bytes payload) -> Result<PowerAction>
    {
        // 空帧当作 0 处理，而不是判畸形。空帧在协议上是合法的（type+len 帧，
        // len=0），所以要给出确定的语义，而不是让它落进"畸形"分支产生日志噪音。
        const std::uint8_t action = payload.empty() ? 0 : payload[0];
        switch (action)
        {
        case 1: return pse::ok(PowerAction::Reboot);
        case 2: return pse::ok(PowerAction::Shutdown);
        case 3: return pse::ok(PowerAction::Lock);
        case 4: return pse::ok(PowerAction::Sleep);
        case 5: return pse::ok(PowerAction::SendSas);
        default: return pse::err(malformed("未知电源动作"));
        }
    }

    auto decode_audio_route(Bytes payload) -> Result<bool>
    {
        // 同上：空帧取默认值 1（只有手机有声）。
        const std::uint8_t mode = payload.empty() ? 1 : payload[0];
        /**
     * 只认 0 / 1；其他值当畸形丢弃，而不是 "非 0 即真" ——
     * 那会把将来的扩展值误当成"只在手机响"。
     */
        switch (mode)
        {
        case 0: return pse::ok(false);
        case 1: return pse::ok(true);
        default: return pse::err(malformed("audio_route 取值非法"));
        }
    }

    auto to_stream_coords(double nx, double ny, int width, int height) noexcept
        -> std::optional<Pixel>
    {
        if (width <= 0 || height <= 0)
            return std::nullopt;
        /**
     * std::isfinite 覆盖 NaN / ±Inf。顺序重要：先判有限再钳，
     * 否则 std::clamp(NaN, 0.0, 1.0) 返回的是实现自选的一端。
     */
        if (!std::isfinite(nx) || !std::isfinite(ny))
            return std::nullopt;
        const double cx = std::clamp(nx, 0.0, 1.0);
        const double cy = std::clamp(ny, 0.0, 1.0);
        return Pixel{.x = cx * static_cast<double>(width), .y = cy * static_cast<double>(height)};
    }

}  // namespace tethrlink::input
