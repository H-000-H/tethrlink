#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tethrlink::win32
{
    /**
 * Windows 隐私屏（本地屏幕变黑，同时远端采集画面保持正常）。
 *
 * 参考成熟方案（exclude-from-capture 思路，RustDesk / Sunshine 等采用）：
 *   1. 首选：创建覆盖整个虚拟桌面的置顶全屏黑色叠层窗口，并调用
 *      SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) 声明“本地可见、
 *      不参与屏幕采集”。物理显示器被黑窗遮挡，而 DXGI Desktop Duplication /
 *      BitBlt 等采集 API 会忽略该窗口，远端仍能看到真实桌面。
 *      叠层窗口带 WS_EX_TRANSPARENT | WS_EX_LAYERED，且 WM_NCHITTEST 返回
 *      HTTRANSPARENT，保证远端注入的鼠标/触摸依然落到真实窗口上。
 *      该 affinity 需要 Windows 10 2004 (build 19041) 及以上；旧系统上它会退化成
 *      WDA_MONITOR（采集也会变黑），因此先检查系统版本，不满足则直接走回退。
 *   2. 回退：把每块活动显示器的 gamma ramp 写成全 0 拉黑物理屏幕
 *      （部分显卡/HDR/驱动下可能无效，仅作兜底）。
 *
 * 关闭 / 析构 / 会话结束时销毁叠层窗口并恢复 gamma ramp，
 * 避免进程异常退出后把用户的屏幕永久留在黑屏状态。
 */
    class Win32Backlight
    {
    public:
        Win32Backlight();
        ~Win32Backlight();

        Win32Backlight(const Win32Backlight &) = delete;
        auto operator=(const Win32Backlight &) -> Win32Backlight & = delete;

        /** 开启/关闭隐私屏。返回 true 表示操作成功或状态未变化。 */
        auto set_enabled(bool on) -> bool;

        [[nodiscard]] auto active() const -> bool;

        /** 无条件销毁隐私叠层并恢复所有已拉黑的显示器。 */
        void restore() noexcept;

    private:
        struct SavedScreen
        {
            std::wstring device;
            std::array<std::uint16_t, 3 * 256> ramp{};
        };

        [[nodiscard]] auto enable_locked() -> bool;
        void disable_locked() noexcept;

        [[nodiscard]] static auto overlay_supported() -> bool;
        [[nodiscard]] auto ensure_overlay_thread_locked() -> bool;
        [[nodiscard]] auto show_overlay_locked() -> bool;
        void hide_overlay_locked() noexcept;
        void stop_overlay_thread_locked() noexcept;
        void overlay_thread_main();

        [[nodiscard]] auto enable_gamma_locked() -> bool;
        void restore_gamma_locked() noexcept;

        mutable std::mutex mu_;
        bool active_ = false;
        bool using_overlay_ = false;

        // 首选：WDA_EXCLUDEFROMCAPTURE 全屏黑色叠层窗口
        std::thread overlay_thread_;
        HANDLE overlay_ready_ = nullptr;
        std::atomic<HWND> overlay_hwnd_{nullptr};
        std::atomic<bool> overlay_ok_{false};

        // 回退：gamma ramp 拉黑
        std::vector<SavedScreen> saved_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
