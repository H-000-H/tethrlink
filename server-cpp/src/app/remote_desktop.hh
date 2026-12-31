#pragma once

#include <libei.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/dbus_util.hh"
#include "core/expected.hh"

namespace tethrlink::rd
{

    /** Wayland/libinput 的轴编号，mutter 沿用。 */
    inline constexpr std::uint32_t kAxisVertical = 0;
    inline constexpr std::uint32_t kAxisHorizontal = 1;

    /**
 * 一次全屏拖动对应多少个**平滑轴单位**。
 *
 * 单位不是"格"。`NotifyPointerAxis` 最后落到 Wayland 的 `wl_pointer.axis`，
 * 那里的 value 以"一格 ≈ 10 单位"计（libinput 的约定）。所以"一屏滚 15 格"
 * 对应 **150** 个单位，不是 15。
 *
 * 踩过的坑：一开始直接沿用了离散版的 15，结果每帧发出去的是 0.075 个轴单位
 * —— 视觉上完全等于没动，用户看到的是"彻底不能滑了"。离散接口要的是格数，
 * 平滑接口要的是 10 倍于格数的轴单位，这两个数不能混用。
 */
    inline constexpr float kScrollUnitsPerScreen = 150.0F;

    /** 离散滚轮回退系数：一屏拖动折合 15 格；连续平滑滚动优先走 `ei_device_scroll_delta()`。 */
    inline constexpr float kScrollNotchesPerScreen = 15.0F;

    /** 滚动方向（-1 = 自然触屏跟手滚动方向，与 Windows 端对齐）。 */
    inline constexpr float kScrollDirection = -1.0F;

    /** 一个 RemoteDesktop 会话。 */
    class Session
    {
    public:
        Session() = default;
        ~Session();

        Session(const Session &) = delete;
        auto operator=(const Session &) = delete;
        Session(Session &&other) noexcept;
        auto operator=(Session &&other) noexcept -> Session &;

        // 建一个 RemoteDesktop 会话，返回它的对象路径。
        static auto create(const dbus_util::Bus &bus) -> Result<Session>;

        // 会话对象路径（`/org/gnome/Mutter/RemoteDesktop/Session/u187`）。
        [[nodiscard]] auto path() const noexcept -> const std::string & { return path_; }

        // 配对用的 SessionId（一个 UUID 字符串）。
        [[nodiscard]] auto session_id() const noexcept -> const std::string &
        {
            return session_id_;
        }

        [[nodiscard]] auto valid() const noexcept -> bool { return !path_.empty(); }

        // 绑定坐标空间：`stream_path` 是注入的作用域，`width`/`height` 是
        /** 归一化坐标换算成像素时用的尺寸。 */
        void bind_stream(std::string stream_path, int width, int height, int fps = 0);

        // 启动会话。配对场景下这也是唯一能启动 ScreenCast 的入口。
        [[nodiscard]] auto start() -> bool;

        // 标记会话已启动 —— 由 `VirtualDisplay::open()` 那边启动之后调用。
        void mark_started() noexcept { active_ = true; }

        // 停止会话。幂等。
        void stop();

        // ── 指针 ──────────────────────────────────────────────────────────────

        // 记录一次目标位置（归一化 [0,1]）。**不立即发 D-Bus**。
        [[nodiscard]] auto move_to(float nx, float ny) -> bool;

        // 把压住的最后一个位置真正发出去。返回是否真的发了。
        [[nodiscard]] auto flush_pending() -> bool;

        // 绝对位置派发（不合并）。给需要逐点精确的场景用。
        [[nodiscard]] auto motion_absolute(float nx, float ny) -> bool;

        // 相对指针移动（逻辑像素增量），供鼠标指针锁定模式跨出当前流边界。
        [[nodiscard]] auto move_relative(double dx, double dy) -> bool;

        // 按钮按下/松开。`idx` 是线上小索引（0=左 1=右 2=中）。
        [[nodiscard]] auto button(std::uint8_t idx, bool pressed) -> bool;

        // 滚动（归一化增量，相对量，对应双指触摸屏滑动）。
        void axis(float dx, float dy);

        // 实体鼠标离散滚轮（1 单位 = 1 格，直接按格数派发，不乘 15x 屏幕倍率）。
        void wheel(float dx, float dy);

        // 原生多点触控（Windows/Wayland 独立触控设备，不移动鼠标指针）。
        // phase: 0=DOWN, 1=MOVE, 2=UP, 3=CANCEL (slot=255 表示全部取消)
        // commit=false 时仅写入触点变化，由 flush_touch_frame() 一次性提交硬件帧
        // （对齐 Windows InjectTouchInput 多触点原子帧，消除双指手势撕裂）。
        [[nodiscard]] auto touch_event(std::uint8_t phase, std::uint8_t slot, float nx, float ny,
                                       bool commit = true) -> bool;
        void flush_touch_frame();

        /**
         * 按客户端权威位图对账：自动释放因 UDP 丢包残留的未抬起触点或鼠标按键，
         * 防止 Mutter / Chrome / XWayland 因单个幽灵触点锁死整窗口输入。
         */
        void reconcile_input_state(std::uint16_t client_touch_mask, std::uint8_t client_mouse_mask);

        // 手势结束：丢弃不足一格的余量，别让它漏进下一次无关的滚动。
        void reset_scroll() noexcept;

        // ── 键盘 ──────────────────────────────────────────────────────────────

        // 按 HID usage 注入一次按下/松开，modifiers 是 HID 修饰位掩码
        // （bit0 Ctrl / bit1 Shift / bit2 Alt / bit3 Meta）。**组合键靠这条路径。**
        [[nodiscard]] auto key_hid(std::uint8_t usage, bool pressed, std::uint8_t modifiers = 0)
            -> bool;

        // 按 Unicode 码点注入一个字符。
        [[nodiscard]] auto key_codepoint(std::uint32_t cp) -> bool;

        /**
     * 注入整段 UTF-8 文本（IME commitText）。用于平板软键盘上屏中文/emoji。
     *
     * 为什么非 ASCII 不直接发 keysym：mutter 的 `NotifyKeyboardKeysym` 只在当前
     * XKB keymap 里反查 keysym（`meta-virtual-input-device-native.c` 的
     * `pick_keycode_for_keyval_in_current_group_in_impl`），找不到直接
     * `g_warning("No keycode found...")` 丢弃，汉字永远不会在 keymap 里。
     *
     * 成熟开源方案对照实现：
     * · RustDesk（Wayland 路径）：纯 ASCII 走按键；含非 ASCII 整串写剪贴板、等 50ms
     *   让合成器同步、发 Shift+Insert 粘贴（GUI 和终端通用，整串粘贴保序），
     *   不恢复原剪贴板（Wayland 按需异步拉取，立即恢复会粘出旧内容）。
     * · Sunshine / libvirtualhid：剪贴板不可用时的兜底 —— 逐非 ASCII 码点发送
     *   `Ctrl+Shift+U` + 小写 hex + `Enter`（依赖 IBus/GTK Unicode 输入序列）。
     */
        [[nodiscard]] auto input_text(std::string_view utf8) -> bool;

        /** 设置文本粘贴所需的剪贴板写入器与防回环登记回调（均可空）。 */
        void set_clipboard_paste_hooks(std::function<bool(std::string_view)> writer,
                                       std::function<void(std::string_view)> marker);

        // ── 收尾 ──────────────────────────────────────────────────────────────

        // 释放所有本模块认为按着的按钮与触点。
        void release_all();

        // 拆掉会话。幂等。
        void dispose();

        [[nodiscard]] auto is_active() const noexcept -> bool { return active_; }

        // ── 统计（只用于日志节流）────────────────────────────────────────────

        [[nodiscard]] auto sent() const noexcept -> std::uint64_t { return sent_; }
        [[nodiscard]] auto failed() const noexcept -> std::uint64_t { return failed_; }

    private:
        [[nodiscard]] auto invoke(std::string_view method, GVariant *params) -> bool;

        /**
     * 异步发一条通知（不等回复）。**只给指针运动用。**
     * 同步 invoke 会把读线程钉在 D-Bus 往返上，光标更新率被锁死到
     * 1/RTT（实测 28~30 fps），而画布是 90 fps —— 观感就是"画面顺、
     * 指针一顿一顿"。Python 版对应 remote_input._send_motion 的异步分支。
     * 边沿事件（button/axis/keys）**必须**继续走同步 invoke：它们有严格的
     * 先后语义，而且量小，不值得为省一点延迟放弃错误反馈。
     */
        void notify_async(std::string_view method, GVariant *params);

        /**
     * 归一化 [0,1] → **stream 逻辑坐标（像素）**。
     * 这个函数以前叫 `normalize()`、返回归一化值，是个实打实的 bug：
     * mutter 的 `NotifyPointerMotionAbsolute` 收的是 stream 的
     * **逻辑坐标空间**（像素），见 portal 接口文档
     * `org.freedesktop.portal.RemoteDesktop.xml`：
     * "the new pointer position in the streams logical coordinate space
     * (see the logical_size stream property)"
     * 传归一化值 (0.5, 0.5) 过去，光标就永远落在左上角 0.5px 处 ——
     * 表现是"连上了、画面正常、但鼠标完全不动"，和输入没协商成功的
     * 症状一模一样，极易误诊。Python 后端传的是像素，这是对的。
     * 越界夹紧、NaN/Inf 拒绝；`width_`/`height_` 未绑定时退化为 0。
     */
        [[nodiscard]] auto to_stream_pixels(float nx, float ny) const noexcept
            -> std::pair<double, double>;

        const dbus_util::Bus *bus_ = nullptr;
        std::string path_;
        std::string session_id_;
        std::string stream_path_;
        int width_ = 0;
        int height_ = 0;
        bool active_ = false;

        // 指针合并：一个"待发"位，不是队列。过期坐标比没有坐标更糟。
        bool has_pending_ = false;
        double pending_x_ = 0.0;
        double pending_y_ = 0.0;

        // 本模块认为桌面上**正按着**的 evdev 按钮码。兜底释放靠它。
        std::unordered_set<std::uint32_t> held_;

        // 同样需要兜底的键盘：键是按下去的，断线时没人替它发 release。
        std::unordered_set<std::uint16_t> held_keys_;
        // 区分物理按住的修饰键（独立 HID usage 0xE0~0xE7）与 key_hid modifiers 参数临时按下的修饰键，
        // 防止普通字母抬起时把仍按着的物理 Shift/Ctrl 一并释放。
        std::uint8_t phys_mod_bits_ = 0;
        std::uint8_t auto_mod_bits_ = 0;

        // 分区滚动累积器。不足一格的部分必须留着。
        float accum_x_ = 0.0F;
        float accum_y_ = 0.0F;
        float wheel_accum_x_ = 0.0F;
        float wheel_accum_y_ = 0.0F;

        std::uint64_t sent_ = 0;
        std::uint64_t failed_ = 0;

        // 指针运动的发送节流（等价于 Python 的 `_frame_interval_s`）。
        // 改成异步发送之后就没有天然背压了：客户端一次拖动能在一秒内灌进
        // 上百个 motion，全部塞进 D-Bus 队列后 mutter 处理不过来，光标会
        // 落后手指好几帧、看起来"卡在某个地方"，然后突然跳到终点。
        // 上限取 1/fps：比一帧更密的位置更新对画面没有任何意义 —— 编码器
        // 本来就不会画那么多帧。超频发送只会把队列撑爆。
        std::chrono::steady_clock::time_point last_motion_at_{};
        bool has_sent_motion_ = false;
        double min_motion_interval_ms_ = 11.0;  // 90fps；bind_stream 会覆盖
        // 第一次注入失败时把 stream 路径打进日志 —— `No screen cast active`
        // 那条消息的真因几乎总是这个路径不对，所以第一次失败就要有对照。
        bool logged_first_failure_ = false;

        /**
     * 异步调用的首次失败标记（与上面那个分开）。
     *
     * `notify_async` 走的是单向消息，拿不到对端回复 —— 方法名/签名写错时
     * 表现和"发出去了但值没意义"完全一样：安静地什么都不发生。留一行日志
     * 才能把这两种情况分开。
     */
        bool logged_first_async_failure_ = false;

        /**
     * 平滑轴探测状态：`axis_probe_done_` 为真后 `axis_smooth_ok_` 才有意义。
     * 探针只做一次，用 (0,0) 验证方法与签名 —— 单向发送无法暴露这类错误。
     */
        bool axis_probe_done_ = false;
        bool axis_smooth_ok_ = false;

        // 文本粘贴注入（input_text）回调：由 DesktopBridge 在 attach 时注入。
        std::function<bool(std::string_view)> paste_writer_;
        std::function<void(std::string_view)> paste_marker_;

        // ── libei（EIS）绝对指针通道 ────────────────────────────────────────
        // 对齐 gnome-remote-desktop（官方 GNOME RDP/VNC 服务端）的实现：
        // 通过 RD 会话的 ConnectToEIS 拿 EIS socket，在带 POINTER_ABSOLUTE +
        // BUTTON 能力的 EI 设备上按 stream 的 mapping-id 匹配 ei_region，
        // 把坐标换算到该 region 的全局逻辑坐标后，**在同一个 ei_device 上**
        // 发绝对移动和按键。不再用私有 D-Bus NotifyPointerMotionAbsolute
        // （单向异步拿不到错误，stream/source 不匹配时静默丢移动，而随后的
        // NotifyPointerButton 会在主屏旧光标位置点击，砸中主屏应用）。
        struct EisRegionRect
        {
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
        };

        bool setup_eis();
        void teardown_eis();
        [[nodiscard]] auto ei_now_us() noexcept -> std::uint64_t;
        void ei_pump_once();  // 须在 ei_mu_ 锁内调用
        static void ei_collect_regions(ei_device *dev,
                                       std::unordered_map<std::string, EisRegionRect> &out);
        void refresh_cached_regions_locked() noexcept;
        [[nodiscard]] bool ei_locate_locked(float nx, float ny, double &out_x, double &out_y);
        [[nodiscard]] bool ei_locate_touch_locked(float nx, float ny, double &out_x, double &out_y);

        // 输入注入原函数（同时直接回传全局逻辑坐标供 ClickFeedback，避免二次加锁与二次哈希查表）。
        [[nodiscard]] auto touch_event_impl(std::uint8_t phase, std::uint8_t slot, float nx,
                                            float ny, bool commit, double &out_gx, double &out_gy)
            -> bool;
        [[nodiscard]] auto button_impl(std::uint8_t idx, bool pressed) -> bool;
        // 把归一化 [0,1] 坐标换算成全局逻辑桌面坐标（供 Linux 点击/触控特效叠层使用）。
        // 内部自加 ei_mu_ 锁，调用方不得持有 ei_mu_。
        void resolve_logical_pos(float nx, float ny, bool for_touch, double &out_gx,
                                 double &out_gy);
        float last_nx_ = 0.5F;
        float last_ny_ = 0.5F;
        void release_all_touches_locked();
        void flush_touch_frame_locked();
        void arm_touch_timer_locked() noexcept;
        void flush_due_touch_ups_locked(bool force_all);
        void flush_slot_deferred_up_locked(std::uint8_t slot);
        void flush_dbus_touch_moves();
        void release_held_buttons_locked();
        void release_held_buttons();
        void release_dbus_touches();

        struct PendingTouchMove
        {
            double x = 0.0;
            double y = 0.0;
        };

        // 空间换时间：以固定 16 槽紧凑数组 + 16 位位图替代 4 个 std::unordered_map<uint8_t, ...>，
        // 250Hz 触控热路径完全零堆分配、零哈希、O(1) 数组索引 + 硬件 tzcnt 遍历。
        static constexpr std::size_t kMaxEiTouchSlots = 16;
        struct EiTouchSlot
        {
            struct ei_touch *handle = nullptr;
            double down_x = 0.0;
            double down_y = 0.0;
            double pending_x = 0.0;
            double pending_y = 0.0;
            std::chrono::steady_clock::time_point down_at{};
            std::chrono::steady_clock::time_point deferred_up_at{};
        };

        std::string mapping_id_;
        std::mutex ei_mu_;
        std::condition_variable ei_cv_;
        ei *ei_ = nullptr;
        ei_seat *ei_seat_ = nullptr;
        ei_device *ei_abs_ = nullptr;
        ei_device *ei_scroll_ = nullptr;
        ei_device *ei_touch_ = nullptr;
        // libei 键盘设备：可用时键盘/组合键走 EIS 异步写（替代每次按键同步 D-Bus invoke）。
        ei_device *ei_kbd_ = nullptr;
        std::unordered_map<std::string, EisRegionRect> ei_regions_;
        std::unordered_map<std::string, EisRegionRect> ei_touch_regions_;
        // 预解析缓存的活跃区域：仅在 region/mapping 变更时更新一次，250Hz 指针/触控热路径零哈希查找。
        EisRegionRect cached_abs_region_{};
        EisRegionRect cached_touch_region_{};
        bool has_cached_abs_region_ = false;
        bool has_cached_touch_region_ = false;
        std::array<EiTouchSlot, kMaxEiTouchSlots> ei_slots_{};
        std::uint16_t ei_active_mask_ = 0;
        std::uint16_t ei_pending_move_mask_ = 0;
        std::uint16_t ei_deferred_up_mask_ = 0;
        std::uint16_t ei_moved_mask_ =
            0;  // 该触点是否产生过位移：滑屏/甩动抬指零延迟，保留惯性滚动！
        bool ei_touch_dirty_ = false;
        bool ei_touch_paused_ = false;
        bool ei_touch_emulating_ = false;
        bool ei_abs_emulating_ = false;
        bool ei_kbd_emulating_ = false;
        bool ei_scroll_active_ = false;
        std::uint16_t ei_touch_frame_slots_mask_ = 0;
        std::uint64_t ei_last_frame_us_ = 0;
        std::unordered_set<std::uint8_t> dbus_touch_slots_;
        std::unordered_map<std::uint8_t, PendingTouchMove> dbus_pending_moves_;
        // EI 泵线程会在 EI_EVENT_DISCONNECT 时把它写 false，而输入线程无锁地
        // 读它决定走不走 EI —— 按原子变量处理，避免数据竞争（C++ 里普通 bool
        // 的跨线程读写是未定义行为）。
        std::atomic<bool> ei_eis_mode_{false};  // setup_eis 尝试启用后为 true：指针只走 EI
        // ei_has_pos_ 只在持有 ei_mu_ 时读写（输入线程与 release_all 都在锁内）。
        bool ei_has_pos_ = false;  // 本次会话已成功落位过一次，才允许按键（安全阀）
        std::uint32_t ei_seq_ = 0;
        std::thread ei_thread_;
        std::atomic<bool> ei_stop_{false};
        int ei_wake_r_ = -1;
        int ei_wake_w_ = -1;
        int ei_timer_fd_ = -1;
    };

}  // namespace tethrlink::rd
