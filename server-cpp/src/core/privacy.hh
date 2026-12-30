#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::privacy
{

    inline constexpr std::string_view kBacklightRoot = "/sys/class/backlight";
    inline constexpr std::string_view kSavedFilename = "backlight.saved";

    /** sysfs 访问的全部接触面。默认实现直接读 /sys；测试注入假实现。 */
    struct SysfsContext
    {
        // 枚举 `<root>/*/brightness`，返回**绝对路径**。
        std::function<std::vector<std::string>(std::string_view root)> list_brightness;

        /** 读一个整数文件。失败返回 nullopt。 */
        std::function<std::optional<int>(const std::string &path)> read_int;

        /** 写一个整数文件。失败返回 false。 */
        std::function<bool(const std::string &path, int value)> write_int;

        /** 路径是否可写（W_OK）。用来挑设备。 */
        std::function<bool(const std::string &path)> is_writable;

        /** 路径是否存在。 */
        std::function<bool(const std::string &path)> exists;

        /**
     * 备份文件的读写。与 read_int/write_int 分开：备份不是整数文件，
     * 内容是 "设备路径\n原亮度\n" 两行。
     */
        std::function<std::optional<std::string>(const std::string &path)> read_text;
        std::function<bool(const std::string &path, std::string_view text)> write_text;
        std::function<bool(const std::string &path)> remove_file;
        /** 创建目录（mkdir -p）。备份存不下就不许关屏，所以这一步也是可注入的。 */
        std::function<bool(const std::string &path)> make_dirs;

        // state 目录（默认 $XDG_STATE_HOME/tethrlink）。恢复文件放在它下面。
        std::string state_dir;

        // 上次挑中的设备路径。非空时 `find_device` 会先验证它还在，在就直接用，
        // 省掉一次目录枚举。
        // 用 shared_ptr 而不是裸指针：SysfsContext 会被复制（set_state 之类
        // 按值传），裸指针指向调用方的局部变量就是一个悬垂陷阱。
        std::shared_ptr<std::string> cached_device = std::make_shared<std::string>();
    };

    /** 用真实 /sys 构造。`state_dir` 为空时按 XDG 规则推导。 */
    [[nodiscard]] auto system_context(std::string state_dir = {}) -> SysfsContext;

    /** 备份文件路径。 */
    [[nodiscard]] auto saved_path(const SysfsContext &ctx) -> std::string;

    /**
 * 当前是否处于"屏幕已被关掉"的状态。判据是**落盘文件存在**，
 * 不是进程内变量 —— 进程重启后仍要能知道自己上次关过屏。
 */
    [[nodiscard]] auto is_active(const SysfsContext &ctx) -> bool;

    /**
 * 关掉背光。返回 true 表示确实关上了。
 * 注意"返回 false"的三种原因，它们对调用方的意义不同：
 * - 没有可写的背光设备（台式机、udev 没给权限）
 * - 读不到当前亮度（不猜，猜错就再也恢复不回来）
 * - 备份存不下（存不下就绝不关屏）
 */
    [[nodiscard]] auto enable(const SysfsContext &ctx) -> bool;

    /** 恢复背光。没有备份时也尽量把亮度拉回一个可见值。 */
    [[nodiscard]] auto disable(const SysfsContext &ctx) -> bool;

    /** 启动时调用：上次没来得及恢复（崩溃 / 被 kill）就补一次。 */
    void recover_if_stuck(const SysfsContext &ctx);

    /**
 * 对外入口。
 * 关的时候直接 enable；**开的时候先判 is_active** —— 本来就没开的情况下
 * 走 disable 会把用户自己调的亮度顶掉（disable 找不到备份时会"拉满到
 * max_brightness"，那条兜底是给崩溃之后用的，正常点一下关闭不该触发它）。
 */
    [[nodiscard]] auto set_state(const SysfsContext &ctx, bool on) -> bool;

}  // namespace tethrlink::privacy
