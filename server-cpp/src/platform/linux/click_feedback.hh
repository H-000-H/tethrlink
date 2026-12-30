#pragma once

#include <cstdint>
#include <memory>

namespace tethrlink::rd
{

    /**
 * Linux 侧的触控 / 点击视觉反馈（对齐 Windows TOUCH_FEEDBACK_DEFAULT 的效果）。
 *
 * 为什么需要它：
 * Windows 端 `InitializeTouchInjection(..., TOUCH_FEEDBACK_DEFAULT)` 由系统把触摸
 * 光圈直接画进桌面合成帧，DXGI 采集后平板自然能看到；而 GNOME/mutter 收到 libei
 * 或 D-Bus 注入的触控时**不画任何反馈**，表现成"点了没反应"的错觉。
 *
 * 实现方式：XWayland 上一组常驻 32-bit ARGB `override-redirect` 小窗口池 +
 * XFixes `ShapeInput` 空区域（鼠标穿透，永不挡输入）+ Cairo 预乘 ARGB 绘制。
 * 这些窗口被 mutter 合成进显示器输出，PipeWire 采屏会一并采到，因此平板视频流里
 * 也能直接看到特效，同时本地显示器上也有反馈。
 *
 * 视觉设计：轻量落点提示（小柔点 + 低透明度细波纹，默认直径 72px），只让人知道
 * 点在哪里，不遮挡界面。颜色实时跟随 GNOME 系统强调色（GSettings `accent-color`，
 * libadwaita 官方色表，改外观设置即刻生效；`TETHRLINK_CLICK_FX_COLOR=#RRGGBB` 可覆盖）；
 * 最短显示参考 Keyviz `MIN_CLICK_DISPLAY_MS = 200`，保证短促点击在 30~60fps
 * 视频编码里至少能采到数帧，不会一闪而过被吃掉。
 *
 * 线程模型：输入线程只做一次加锁入队 + eventfd 唤醒，绝不碰 X11 / Cairo I/O；
 * 渲染在独立线程内跑 `poll(-1)` + `timerfd`（仅动画进行时武装，静止与空闲时
 * timerfd 完全撤防，符合 STYLE.md §7 禁止轮询的要求）。
 */
    class ClickFeedback
    {
    public:
        struct Impl;

        /** 默认开启；`TETHRLINK_CLICK_FX=0`（或 false/off）关闭。进程内只读一次环境变量。 */
        [[nodiscard]] static auto enabled() noexcept -> bool;

        [[nodiscard]] static auto instance() -> ClickFeedback &;

        ~ClickFeedback();

        ClickFeedback(const ClickFeedback &) = delete;
        auto operator=(const ClickFeedback &) = delete;

        // 以下坐标均为**全局逻辑桌面坐标**（与 libei region / XWayland 逻辑布局一致）。
        // 这些方法可从输入线程安全调用，立即返回，不阻塞。
        void touch_down(std::uint8_t slot, double gx, double gy) noexcept;
        void touch_move(std::uint8_t slot, double gx, double gy) noexcept;
        void touch_up(std::uint8_t slot, double gx, double gy) noexcept;
        void touch_cancel_slot(std::uint8_t slot) noexcept;
        /** 释放全部触点光晕（设备暂停 / 会话回收时兜底，避免残留"幻影光圈"）。 */
        void clear_touches() noexcept;

        void mouse_click(std::uint16_t evdev_code, double gx, double gy) noexcept;

    private:
        ClickFeedback();

        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::rd
