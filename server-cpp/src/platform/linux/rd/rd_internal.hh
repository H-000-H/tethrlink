#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::rd::detail
{

    /**
     * 编译期预计算 256 项 HID Keyboard Usage → Linux evdev keycode 查表（空间换时间，512B .rodata）：
     * 单条 O(1) 数组访问替代 110 分支 switch，零分支预测失败。
     */
    inline constexpr std::array<std::uint16_t, 256> kHidToEvdevLut = []() consteval {
        std::array<std::uint16_t, 256> t{};
        // a-z
        t[0x04] = 30;
        t[0x05] = 48;
        t[0x06] = 46;
        t[0x07] = 32;
        t[0x08] = 18;
        t[0x09] = 33;
        t[0x0A] = 34;
        t[0x0B] = 35;
        t[0x0C] = 23;
        t[0x0D] = 36;
        t[0x0E] = 37;
        t[0x0F] = 38;
        t[0x10] = 50;
        t[0x11] = 49;
        t[0x12] = 24;
        t[0x13] = 25;
        t[0x14] = 16;
        t[0x15] = 19;
        t[0x16] = 31;
        t[0x17] = 20;
        t[0x18] = 22;
        t[0x19] = 47;
        t[0x1A] = 17;
        t[0x1B] = 45;
        t[0x1C] = 21;
        t[0x1D] = 44;
        // 1-9, 0
        t[0x1E] = 2;
        t[0x1F] = 3;
        t[0x20] = 4;
        t[0x21] = 5;
        t[0x22] = 6;
        t[0x23] = 7;
        t[0x24] = 8;
        t[0x25] = 9;
        t[0x26] = 10;
        t[0x27] = 11;
        // 控制键
        t[0x28] = 28;  // Enter
        t[0x29] = 1;   // Esc
        t[0x2A] = 14;  // Backspace
        t[0x2B] = 15;  // Tab
        t[0x2C] = 57;  // Space
        t[0x39] = 58;  // CapsLock
        // 符号键
        t[0x2D] = 12;
        t[0x2E] = 13;
        t[0x2F] = 26;
        t[0x30] = 27;
        t[0x31] = 43;
        t[0x33] = 39;
        t[0x34] = 40;
        t[0x35] = 41;
        t[0x36] = 51;
        t[0x37] = 52;
        t[0x38] = 53;
        // F1-F12
        t[0x3A] = 59;
        t[0x3B] = 60;
        t[0x3C] = 61;
        t[0x3D] = 62;
        t[0x3E] = 63;
        t[0x3F] = 64;
        t[0x40] = 65;
        t[0x41] = 66;
        t[0x42] = 67;
        t[0x43] = 68;
        t[0x44] = 87;
        t[0x45] = 88;
        // 编辑 / 导航
        t[0x46] = 99;
        t[0x47] = 70;
        t[0x48] = 119;
        t[0x49] = 110;
        t[0x4A] = 102;
        t[0x4B] = 104;
        t[0x4C] = 111;
        t[0x4D] = 107;
        t[0x4E] = 109;
        t[0x4F] = 106;
        t[0x50] = 105;
        t[0x51] = 108;
        t[0x52] = 103;
        // 小键盘
        t[0x53] = 69;
        t[0x54] = 98;
        t[0x55] = 55;
        t[0x56] = 74;
        t[0x57] = 78;
        t[0x58] = 96;
        t[0x59] = 79;
        t[0x5A] = 80;
        t[0x5B] = 81;
        t[0x5C] = 75;
        t[0x5D] = 76;
        t[0x5E] = 77;
        t[0x5F] = 71;
        t[0x60] = 72;
        t[0x61] = 73;
        t[0x62] = 82;
        t[0x63] = 83;
        t[0x65] = 127;
        // 修饰键
        t[0xE0] = 29;
        t[0xE1] = 42;
        t[0xE2] = 56;
        t[0xE3] = 125;
        t[0xE4] = 97;
        t[0xE5] = 54;
        t[0xE6] = 100;
        t[0xE7] = 126;
        return t;
    }();

    [[nodiscard]] constexpr auto hid_to_evdev(std::uint8_t usage) noexcept -> std::uint16_t
    {
        return kHidToEvdevLut[usage];
    }

    /**
     * 客户端用 PUA（私用区）约定表示的"特殊键"码点 → X11 keysym。
     */
    [[nodiscard]] constexpr auto special_keysym(std::uint32_t cp) noexcept -> std::uint32_t
    {
        switch (cp)
        {
        case 0xE000: return 0xFF0D;  // Enter
        case 0xE001: return 0xFF08;  // Backspace
        case 0xE002: return 0xFF09;  // Tab
        case 0xE003: return 0xFF1B;  // Escape
        case 0xE004: return 0xFFFF;  // Delete
        case 0xE010: return 0xFF51;  // ←
        case 0xE011: return 0xFF52;  // ↑
        case 0xE012: return 0xFF53;  // →
        case 0xE013: return 0xFF54;  // ↓
        case 0xE014: return 0xFF50;  // Home
        case 0xE015: return 0xFF57;  // End
        case 0x0D: return 0xFF0D;    // CR
        case 0x08: return 0xFF08;    // BS
        case 0x09: return 0xFF09;    // Tab
        case 0x1B: return 0xFF1B;    // Esc
        case 0x7F: return 0xFFFF;    // DEL
        default: return 0;
        }
    }

    [[nodiscard]] constexpr auto is_keysym_injectable(std::uint32_t cp) noexcept -> bool
    {
        return special_keysym(cp) != 0 || (cp >= 0x20 && cp <= 0xFF);
    }

    [[nodiscard]] constexpr auto keysym_for_codepoint(std::uint32_t cp) noexcept -> std::uint32_t
    {
        if (const auto ks = special_keysym(cp); ks != 0)
            return ks;
        if (cp >= 0x20 && cp <= 0xFF)
            return cp;
        return 0x0100'0000U | cp;
    }

    inline auto decode_utf8(std::string_view s, std::vector<std::uint32_t> &out) noexcept -> bool
    {
        std::size_t i = 0;
        while (i < s.size())
        {
            const auto b0 = static_cast<std::uint8_t>(s[i]);
            std::uint32_t cp = 0;
            std::size_t n = 0;
            if (b0 < 0x80U)
            {
                cp = b0;
                n = 1;
            }
            else if ((b0 & 0xE0U) == 0xC0U)
            {
                cp = b0 & 0x1FU;
                n = 2;
            }
            else if ((b0 & 0xF0U) == 0xE0U)
            {
                cp = b0 & 0x0FU;
                n = 3;
            }
            else if ((b0 & 0xF8U) == 0xF0U)
            {
                cp = b0 & 0x07U;
                n = 4;
            }
            else
            {
                return false;
            }
            if (i + n > s.size())
                return false;
            for (std::size_t k = 1; k < n; ++k)
            {
                const auto bk = static_cast<std::uint8_t>(s[i + k]);
                if ((bk & 0xC0U) != 0x80U)
                    return false;
                cp = (cp << 6U) | (bk & 0x3FU);
            }
            if ((n == 2 && cp < 0x80U) || (n == 3 && cp < 0x800U) || (n == 4 && cp < 0x10000U)
                || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU))
            {
                return false;
            }
            out.push_back(cp);
            i += n;
        }
        return true;
    }

}  // namespace tethrlink::rd::detail
