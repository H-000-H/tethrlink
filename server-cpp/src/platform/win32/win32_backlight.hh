#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace tethrlink::win32
{
    /**
 * Windows 物理显示器"背光关闭"（隐私模式）。
 *
 * Windows 没有统一的背光 sysfs 接口，这里通过把每块活动显示器的 gamma ramp
 * 写成全 0 来拉黑物理屏幕：DXGI Desktop Duplication 采集的是 gamma 之前的
 * 帧缓冲，所以平板端画面照常，只是主机本地的屏幕变黑。
 * 关闭时先保存原始 ramp，恢复时逐块写回；析构 / 会话结束兜底恢复，
 * 避免进程异常退出后把用户的屏幕永久留在黑屏状态。
 */
    class Win32Backlight
    {
    public:
        Win32Backlight() = default;
        ~Win32Backlight();

        Win32Backlight(const Win32Backlight &) = delete;
        auto operator=(const Win32Backlight &) -> Win32Backlight & = delete;

        /** 开启（拉黑）/关闭（恢复）背光。返回 true 表示操作成功或状态未变化。 */
        auto set_enabled(bool on) -> bool;

        [[nodiscard]] auto active() const -> bool;

        /** 无条件恢复所有已拉黑的显示器。 */
        void restore() noexcept;

    private:
        struct SavedScreen
        {
            std::wstring device;
            std::array<std::uint16_t, 3 * 256> ramp{};
        };

        [[nodiscard]] auto enable_locked() -> bool;
        void restore_locked() noexcept;

        mutable std::mutex mu_;
        std::vector<SavedScreen> saved_;
        bool active_ = false;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
