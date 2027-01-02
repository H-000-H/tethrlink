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
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include "platform/host_platform.hh"
#include "platform/win32/win32_capture.hh"

namespace tethrlink::win32
{

    /**
 * Windows 原生桌面输入注入器（实现 `platform::IInputInjector`）：
 *   · 绝对鼠标 / 按键 / 高精度滚轮：`SendInput(INPUT_MOUSE)` + `MOUSEEVENTF_VIRTUALDESK`
 *   · 原生多点触控（最多 10 点）：`InitializeTouchInjection` + `InjectTouchInput`
 *     （支持 Windows 10/11 系统级双指捏合缩放、滚动与笔触手势，与鼠标互不锁死）
 *   · 硬件扫描码键盘：USB HID Usage → AT/PS2 Scan Code (`KEYEVENTF_SCANCODE`)
 *   · 中文 / Emoji 文本直输：`MultiByteToWideChar` + `KEYEVENTF_UNICODE`（不污染剪贴板）
 */
    class Win32InputInjector final : public platform::IInputInjector
    {
    public:
        explicit Win32InputInjector(const MonitorGeometry &monitor);
        ~Win32InputInjector() override;

        Win32InputInjector(const Win32InputInjector &) = delete;
        auto operator=(const Win32InputInjector &) -> Win32InputInjector & = delete;

        void update_monitor(const MonitorGeometry &monitor) noexcept;

        auto move_to(float nx, float ny) -> bool override;
        auto flush_pending() -> bool override { return true; }
        auto button(std::uint8_t idx, bool pressed) -> bool override;
        void axis(float dx, float dy) override;
        void wheel(float dx, float dy) override;
        auto touch_event(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                         bool commit = true) -> bool override;
        void flush_touch_frame() override;
        /** 按客户端权威状态位图对账，自动释放任何因 UDP 丢包残留的触点或鼠标按键。 */
        void reconcile_input_state(std::uint16_t client_touch_mask,
                                   std::uint8_t client_mouse_mask) noexcept;
        auto key_hid(std::uint8_t usage, bool pressed, std::uint8_t modifiers) -> bool override;
        auto input_codepoint(std::uint32_t cp) -> bool;
        auto input_text(std::string_view utf8) -> bool override;
        void release_all() override;

        [[nodiscard]] auto touch_ready() const noexcept -> bool { return touch_ready_; }
        /** 进程内只探测/初始化一次原生触控注入；握手前调用可精确上报 nt=1。 */
        static auto probe_native_touch() noexcept -> bool;
        static auto native_touch_init_error() noexcept -> std::uint32_t;

    private:
        struct TouchContact
        {
            bool active = false;    // 客户端期望该触点处于按下状态
            bool canceled = false;  // 抬起时以 CANCEL 通知系统（取消手势/对账清理）
            LONG x = 0;
            LONG y = 0;
        };

        void to_monitor_pixels(float nx, float ny, LONG &px, LONG &py) const noexcept;
        void to_virtual_desktop_abs(float nx, float ny, LONG &abs_x, LONG &abs_y) const noexcept;
        auto inject_touch_frame_retry(const POINTER_TOUCH_INFO *frame, UINT32 count,
                                      DWORD &last_err) noexcept -> bool;
        void commit_touch_frame_locked() noexcept;
        void handle_touch_failure_locked(DWORD err) noexcept;
        void reset_touch_injection_locked() noexcept;
        void touch_keepalive_loop() noexcept;
        void release_all_touches_locked() noexcept;
        void release_all_buttons_locked() noexcept;
        void send_scancode(std::uint16_t sc, bool extended, bool pressed) noexcept;

        // 锁屏/UAC 安全桌面支持：每个注入线程实时附着到当前输入桌面（Default / Winlogon），
        // 安全桌面上 InjectTouchInput 无效，自动把单指触控映射为鼠标移动+左键按下/抬起。
        void sync_desktop_locked(bool force = false) noexcept;
        void reset_for_desktop_switch_locked() noexcept;
        [[nodiscard]] bool mouse_fallback_active() const noexcept
        {
            return mouse_fallback_until_ms_ != 0 && GetTickCount64() < mouse_fallback_until_ms_;
        }

        std::wstring current_desktop_;
        std::uint64_t desktop_gen_ = 0;
        bool secure_desktop_ = false;
        ULONGLONG last_desktop_poll_ms_ = 0;
        // InjectTouchInput 被系统拒绝（UAC 提升提示/权限隔离：ERROR_ACCESS_DENIED）后，
        // 在一段时间内改用鼠标移动+左键模拟单指触控；到期后自动恢复原生触控。
        ULONGLONG mouse_fallback_until_ms_ = 0;
        bool secure_mouse_down_ = false;
        std::uint8_t secure_mouse_slot_ = 0;

        // 自绘无边框窗口（如 Electron/Chromium 的 WS_POPUP 便携窗）顶栏 WM_NCHITTEST
        // 返回 HTCLIENT 而非 HTCAPTION，DWM 不会把单指触摸转成窗口移动。
        // 这类顶栏窄带内的单指触点自动改走鼠标左键按住+移动（Tap-and-Drag 同源），
        // 原地轻点松开仍等价于一次正常鼠标点击，不影响顶栏按钮。
        bool header_mouse_active_ = false;
        std::uint8_t header_mouse_slot_ = 0;
        ULONGLONG header_mouse_tick_ms_ = 0;

        [[nodiscard]] bool is_custom_header_touch_locked(LONG px, LONG py) const noexcept;
        bool send_mouse_move_locked(float nx, float ny) noexcept;
        bool send_mouse_left_locked(bool pressed) noexcept;
        void end_header_mouse_locked() noexcept;

        std::mutex mu_;
        MonitorGeometry monitor_{};
        bool touch_ready_ = false;
        bool touch_dirty_ = false;

        static constexpr std::size_t kMaxTouchSlots = 10;
        std::array<TouchContact, kMaxTouchSlots> contacts_{};
        // 内核中实际处于按下状态的触点（只有 InjectTouchInput 成功才更新），
        // 用于与 contacts_ 期望状态对账，避免注入失败后状态失步导致触控永久失效。
        std::array<bool, kMaxTouchSlots> kernel_active_{};
        // 内核侧最后一次成功注入的坐标：Windows 要求 UP 帧的 ptPixelLocation
        // 必须与上一帧 UPDATE/DOWN 完全一致，否则 InjectTouchInput 返回
        // ERROR_INVALID_PARAMETER 并取消全部活动触点（表现为多点触控突然全灭）。
        std::array<LONG, kMaxTouchSlots> kernel_x_{};
        std::array<LONG, kMaxTouchSlots> kernel_y_{};
        // 同一批输入里 DOWN + UP 都到达（快速点击 / 抬起丢包合并）时补发一次完整点击。
        std::array<bool, kMaxTouchSlots> tap_pending_{};
        int touch_consecutive_fail_ = 0;
        ULONGLONG last_touch_inject_ms_ = 0;
        std::thread touch_keepalive_;
        std::atomic<bool> touch_keepalive_stop_{false};
        std::uint8_t held_buttons_mask_ = 0;  // 5 键位图替代 std::set<uint8_t>（零红黑树节点分配）
        std::set<std::uint16_t> held_keys_;   // 高字节 bit0 = extended，低字节 = scancode

        float axis_accum_x_ = 0.0F;
        float axis_accum_y_ = 0.0F;
        float wheel_accum_x_ = 0.0F;
        float wheel_accum_y_ = 0.0F;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
