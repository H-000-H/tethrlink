// ## 为什么直接读 /dev/input
// Wayland 没有给普通程序的全局按键接口（XGrabKey 那套不存在），只能
// 直接读 /dev/input/event*。权限走 udev 的 uaccess，只授予当前 seat 上
// 活动会话的用户，锁屏或切用户后自动失效。
// ## 不会和平板发来的 Esc 混淆
// 平板那边的按键是 mutter 的 RemoteDesktop 在合成层注入的，不经过内核
// 输入设备，因此不会出现在 /dev/input 里 —— 只有手真的按在本机键盘上
// 才会触发。这正是想要的行为。
// 另外只在私密模式激活时响应，所以平时按 Esc（编辑器、终端）不受影响。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace tethrlink::core
{

    /**
 * struct input_event（64 位 Linux）：
 * struct timeval tv(16) + type(u16) + code(u16) + value(i32) = 24 字节
 * static_assert 把"为什么是 24"钉死：换平台或结构体变宽时会直接编译失败，
 * 而不是让每个事件错位 4 字节、热键静默失效。
 */
    inline constexpr std::size_t kInputEventSize = 24;
    static_assert(kInputEventSize == 16 + 2 + 2 + 4);

    inline constexpr std::uint16_t kEvKey = 0x01;
    inline constexpr std::uint16_t kKeyEscape = 1;
    inline constexpr std::int32_t kKeyPressed = 1;

    /** 一次 read 最多取 64 个事件（24 × 64 = 1536 字节的缓冲）。 */
    inline constexpr std::size_t kMaxEventsPerRead = 64;

    struct InputEvent
    {
        std::uint16_t type = 0;
        std::uint16_t code = 0;
        std::int32_t value = 0;
    };

    /**
 * 解析一个完整的 input_event。数据不足返回 nullopt。
 * 用 memcpy 而不是 reinterpret_cast<const InputEvent*>：后者要求
 * 指针对齐且涉及严格别名，而从 read() 的字节缓冲里取结构体在 C++ 里
 * 必须走 memcpy 才是定义良好的。
 */
    [[nodiscard]] auto parse_input_event(std::span<const std::uint8_t> bytes)
        -> std::optional<InputEvent>;

    /**
 * 一段 read 出来的数据里有没有"Esc 按下"。
 * 逐条扫描，只有 "type == EV_KEY 且 code == KEY_ESC 且 value == 1" 才算
 * 按下。value 的取值是 0=松开 / 1=按下 / 2=自动重复：只认 1，否则长按 Esc
 * 会每 33ms 触发一次。
 * 尾部不足一条事件的字节直接丢弃，**不跨 read 拼接**。一次 read 的边界
 * 不代表事件边界，但缓存半个事件会让状态机复杂化；Esc 是 24 字节、
 * 键盘事件本来就稀疏，丢一次尾部最多晚一个 read 周期。
 */
    [[nodiscard]] auto has_escape_press(std::span<const std::uint8_t> data) -> bool;

    /** 监听循环用的可注入外壳。测试不需要真的打开 /dev/input。 */
    struct HotkeyIo
    {
        /** 枚举 /dev/input/event* 路径（已排序）。 */
        std::function<std::vector<std::string>()> enumerate;
        /** 打开设备，返回 fd；失败返回 -1。 */
        std::function<int(const std::string &)> open;
        std::function<void(int)> close;
        /** 等待可读并读取，返回读到的字节（空表示超时/出错）。 */
        std::function<std::vector<std::uint8_t>()> read;
        std::function<bool()> stopping;
        /** 触发回调。返回 false 表示要求停止（回调抛异常时的退路）。 */
        std::function<bool()> on_escape;
    };

    class LocalHotkey
    {
    public:
        explicit LocalHotkey(HotkeyIo io);
        ~LocalHotkey();

        LocalHotkey(const LocalHotkey &) = delete;
        auto operator=(const LocalHotkey &) -> LocalHotkey & = delete;

        /** 启动监听线程。返回 false 表示一个设备都读不到（权限没配好）。 */
        [[nodiscard]] auto start() -> bool;
        auto stop() noexcept -> void;

    private:
        class Impl;
        // Impl 是不完整类型，所以析构函数**必须**定义在 .cc 里
        // （见 ~LocalHotkey() 的声明）—— 否则 unique_ptr 在实例化默认析构时
        // 需要 Impl 的 complete type，编译会失败。
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::core
