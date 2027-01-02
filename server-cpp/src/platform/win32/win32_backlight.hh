#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tethrlink::win32
{

    /** 远端注入输入（SendInput）的 dwExtraInfo 标记，隐私模式低层钩子据此放行。 */
    inline constexpr ULONG_PTR kInjectedInputMarker = static_cast<ULONG_PTR>(0x544C4C4B);

    /** 触控注入（InjectTouchInput）无法携带 dwExtraInfo，用时间戳让低层鼠标钩子放行其派生事件。 */
    void note_remote_touch_injection() noexcept;

    /**
 * Windows 隐私屏（参考 RustDesk 的 Windows privacy_mode）：
 *
 *   1. 每个物理显示器各创建一个置顶全屏纯黑窗口（不是单个跨虚拟屏窗口），
 *      并调用 SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) 声明“本地可见、
 *      不参与屏幕采集”。物理屏幕被完全遮挡，而 DXGI Desktop Duplication /
 *      BitBlt 等采集 API 会忽略这些窗口，远端画面保持真实桌面；
 *      每个窗口还设置 DWMWA_EXCLUDED_FROM_PEEK，防止任务栏 Peek 预览绕过。
 *   2. 开启期间安装 WH_KEYBOARD_LL / WH_MOUSE_LL 全局低层钩子，吞掉本机物理
 *      键盘鼠标输入，防止旁边的人盲操作电脑；TethrLink 远端注入的 SendInput
 *      带有 kInjectedInputMarker，会被放行；本机 Ctrl+P 可退出隐私模式
 *      （与 RustDesk 一致）。
 *   3. 显示器增删/分辨率变化时按当前 EnumDisplayMonitors 结果重建遮挡窗口并
 *      校验每块显示器都被覆盖。
 *   4. 不支持 WDA_EXCLUDEFROMCAPTURE 的旧系统回退 gamma ramp 拉黑（仍配合输入钩子）。
 *
 * 叠层窗口预创建并保持隐藏复用，显示前同步绘制纯黑；关闭 / 析构 / 会话结束
 * 无条件隐藏窗口、卸载钩子并恢复 gamma，避免把用户锁在黑屏外。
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

        /** 本机按 Ctrl+P 请求退出隐私模式时回调（在钩子线程调用，回调方应自行切线程）。 */
        void set_local_exit_handler(std::function<void()> cb);

        /** 无条件销毁隐私叠层、卸载输入钩子并恢复所有已拉黑的显示器。 */
        void restore() noexcept;

        /**
         * “只关显示器保持在线”：把 WMI 可控的内屏背光降到 0 并保存原亮度。
         * 不调用 SC_MONITORPOWER（Modern Standby 机型上关屏即进入 S0 待机，
         * 网络会断），也不创建遮罩/输入钩子；系统保持活动，远端采集照常。
         */
        [[nodiscard]] static auto dim_screen_only() -> bool;

        /** 恢复 dim_screen_only 保存的原亮度；没有保存状态时返回 true。 */
        [[nodiscard]] static auto restore_dimmed_screen() -> bool;

    private:
        struct SavedScreen
        {
            std::wstring device;
            std::array<std::uint16_t, 3 * 256> ramp{};
        };

        struct OverlayWindow
        {
            HMONITOR monitor = nullptr;
            HWND hwnd = nullptr;
        };

        struct SavedDisplayBrightness
        {
            std::wstring instance;
            std::uint32_t value = 0;
        };

        [[nodiscard]] auto enable_locked() -> bool;
        void disable_locked() noexcept;

        [[nodiscard]] static auto overlay_supported() -> bool;
        [[nodiscard]] auto ensure_overlay_thread_locked() -> bool;
        [[nodiscard]] auto show_overlay_locked() -> bool;
        void hide_overlay_locked() noexcept;
        void stop_overlay_thread_locked() noexcept;
        void overlay_thread_main();
        void refresh_monitor_windows(bool show);
        [[nodiscard]] auto all_monitors_covered() const -> bool;

        [[nodiscard]] auto start_hooks_locked() -> bool;
        void stop_hooks_locked() noexcept;
        void hook_thread_main();
        void on_local_exit_requested();

        [[nodiscard]] auto enable_gamma_locked() -> bool;
        void restore_gamma_locked() noexcept;

        void disable_touch_feedback_locked() noexcept;
        void restore_touch_feedback_locked() noexcept;
        void disable_keyboard_backlight_locked() noexcept;
        void restore_keyboard_backlight_locked() noexcept;
        void dim_display_brightness_locked() noexcept;
        void restore_display_brightness_locked() noexcept;
        void save_persisted_state_locked() const noexcept;
        void clear_persisted_state_locked() const noexcept;
        void recover_persisted_state_locked() noexcept;

        static LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
        static LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam);
        static LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam);

        mutable std::mutex mu_;
        bool active_ = false;
        bool using_overlay_ = false;

        // UI 线程：每个显示器一个 WDA_EXCLUDEFROMCAPTURE 黑色窗口
        std::thread overlay_thread_;
        HANDLE overlay_ready_ = nullptr;
        std::atomic<HWND> controller_hwnd_{nullptr};
        std::atomic<bool> overlay_ok_{false};
        std::atomic<bool> overlay_visible_{false};
        std::vector<OverlayWindow> overlay_windows_;

        // 输入钩子线程（WH_KEYBOARD_LL / WH_MOUSE_LL）
        std::thread hook_thread_;
        HANDLE hook_ready_ = nullptr;
        std::atomic<DWORD> hook_thread_id_{0};
        std::atomic<bool> hooks_ok_{false};
        std::atomic<HHOOK> hook_keyboard_{nullptr};
        std::atomic<HHOOK> hook_mouse_{nullptr};
        std::function<void()> local_exit_handler_;

        // 回退：gamma ramp 拉黑
        std::vector<SavedScreen> saved_;

        // 隐私期间临时关闭 Windows 触控反馈圆点，退出时按原值恢复
        bool touch_feedback_saved_ = false;
        bool contact_vis_present_ = false;
        bool gesture_vis_present_ = false;
        std::uint32_t saved_contact_vis_ = 0;
        std::uint32_t saved_gesture_vis_ = 0;
        std::wstring touch_feedback_subkey_;
        bool touch_feedback_uses_hk_users_ = false;

        // 隐私期间关闭键盘背光（ASUS ATKACPI），退出时按原亮度恢复
        bool kbd_backlight_saved_ = false;
        std::uint32_t saved_kbd_brightness_ = 0;

        // 隐私期间把内屏背光也压到 0（WMI，外接屏不支持时由遮罩负责）
        bool display_brightness_saved_ = false;
        std::vector<SavedDisplayBrightness> saved_display_brightness_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
