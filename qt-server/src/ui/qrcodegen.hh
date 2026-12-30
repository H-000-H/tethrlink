#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace tl::ui
{
    /**
     * 轻量零依赖 ISO/IEC 18004 QR Code 编码器（Byte 模式，纠错级别 M，版本 1..20，
     * 最高支持 666 字节 UTF-8 载荷）。用于 Windows 及未安装 libqrencode 的环境。
     */
    class SimpleQrCode
    {
    public:
        [[nodiscard]] static auto encodeBytes(std::span<const std::uint8_t> data) -> SimpleQrCode;

        [[nodiscard]] auto empty() const noexcept -> bool { return size_ <= 0; }
        [[nodiscard]] auto size() const noexcept -> int { return size_; }
        [[nodiscard]] auto module(int x, int y) const noexcept -> bool
        {
            if (x < 0 || y < 0 || x >= size_ || y >= size_)
                return false;
            return modules_[static_cast<std::size_t>(y) * static_cast<std::size_t>(size_)
                            + static_cast<std::size_t>(x)]
                != 0;
        }

    private:
        int size_ = 0;
        std::vector<std::uint8_t> modules_;
    };

}  // namespace tl::ui
