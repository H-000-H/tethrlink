#include "core/privacy.hh"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>

#include <fcntl.h>

#include "core/fs_util.hh"

namespace tethrlink::privacy
{

    namespace
    {

        auto find_device(const SysfsContext &ctx) -> std::optional<std::string>
        {
            /**
     * 上次挑的那个还在就直接用。必须验证存在 —— 设备可能被拔了
     * （外接显示器背光）或者被 udev 改名。
     * 缓存在 SysfsContext 里而不是进程级静态变量：假上下文各有各的缓存，
     * 测试之间不会互相看到对方的设备路径。反过来说，真实上下文由调用方
     * 持有（服务生命周期内一个），进程级的"只枚举一次"效果不变。
     */
            if (ctx.cached_device && !ctx.cached_device->empty() && ctx.exists(*ctx.cached_device))
                return *ctx.cached_device;
            auto candidates = ctx.list_brightness(kBacklightRoot);
            /**
     * 按路径排序：多个设备时取字典序第一个，行为可预测。
     * 不按"亮度非零"筛 —— 用户可能本来就调到了 0，那时筛非零会漏掉唯一设备。
     */
            std::ranges::sort(candidates);
            for (const auto &path : candidates)
            {
                if (ctx.is_writable(path))
                {
                    if (ctx.cached_device)
                        *ctx.cached_device = path;
                    return path;
                }
            }
            return std::nullopt;
        }

        std::string kbd_saved_path(const SysfsContext &ctx)
        {
            return fs::join(ctx.state_dir, "kbd_backlight.saved");
        }

        auto is_kbd_active_impl(const SysfsContext &ctx) -> bool
        {
            return ctx.exists(kbd_saved_path(ctx));
        }

        // 枚举 /sys/class/leds/*::kbd_backlight/brightness 中可写的第一个。
        auto find_kbd_device(const SysfsContext &ctx) -> std::optional<std::string>
        {
            if (!ctx.list_brightness)
                return std::nullopt;
            auto candidates = ctx.list_brightness("/sys/class/leds");
            std::ranges::sort(candidates);
            for (const auto &path : candidates)
            {
                const auto parent = std::filesystem::path(path).parent_path().filename().string();
                if (!parent.ends_with("::kbd_backlight"))
                    continue;
                if (ctx.exists(path) && ctx.is_writable(path))
                    return path;
            }
            return std::nullopt;
        }

        // 关闭键盘背光：成功备份并写 0 返回 true；没有键盘背光设备视为无需处理。
        auto enable_kbd(const SysfsContext &ctx) -> bool
        {
            const std::string backup = kbd_saved_path(ctx);
            if (ctx.exists(backup))
                return true;
            const auto path = find_kbd_device(ctx);
            if (!path)
                return true;
            const auto original = ctx.read_int(*path);
            if (!original)
                return false;
            if (!ctx.make_dirs(ctx.state_dir))
                return false;
            const std::string text = *path + "\n" + std::to_string(*original) + "\n";
            if (!ctx.write_text(backup, text))
                return false;
            if (!ctx.write_int(*path, 0))
            {
                static_cast<void>(ctx.remove_file(backup));
                return false;
            }
            return true;
        }

        auto disable_kbd(const SysfsContext &ctx) -> bool
        {
            const std::string backup = kbd_saved_path(ctx);
            if (!ctx.exists(backup))
                return true;
            std::optional<std::string> saved_device;
            std::optional<int> restore_value;
            if (auto text = ctx.read_text(backup))
            {
                const auto newline = text->find('\n');
                if (newline != std::string::npos && newline > 0)
                {
                    saved_device = text->substr(0, newline);
                    const std::string rest = text->substr(newline + 1);
                    const auto end = rest.find('\n');
                    const std::string number =
                        (end == std::string::npos) ? rest : rest.substr(0, end);
                    if (!number.empty())
                    {
                        errno = 0;
                        char *parse_end = nullptr;
                        const long parsed = std::strtol(number.c_str(), &parse_end, 10);
                        if (errno == 0 && parse_end != nullptr && *parse_end == '\0'
                            && parsed >= 0 && parsed <= 0x7FFFFFFF)
                            restore_value = static_cast<int>(parsed);
                    }
                }
            }
            if (!saved_device || !restore_value)
            {
                // 备份损坏时不要把错误的亮度写进别的 LED，直接丢弃标记。
                static_cast<void>(ctx.remove_file(backup));
                return true;
            }
            if (!ctx.exists(*saved_device))
            {
                static_cast<void>(ctx.remove_file(backup));
                return true;
            }
            if (!ctx.write_int(*saved_device, *restore_value))
                return false;  // 保留备份，下次启动/关闭再试
            static_cast<void>(ctx.remove_file(backup));
            return true;
        }

    }  // namespace

    auto saved_path(const SysfsContext &ctx) -> std::string
    {
        return fs::join(ctx.state_dir, kSavedFilename);
    }

    auto is_active(const SysfsContext &ctx) -> bool
    {
        return ctx.exists(saved_path(ctx));
    }

    auto enable(const SysfsContext &ctx) -> bool
    {
        if (is_active(ctx))
        {
            static_cast<void>(enable_kbd(ctx));  // 已关屏但上次键盘背光未记录，补上
            return true;  // 已经关过了，幂等
        }
        auto restore_kbd_on_fail = [&ctx]() -> bool {
            static_cast<void>(disable_kbd(ctx));
            return false;
        };
        static_cast<void>(enable_kbd(ctx));
        const auto path = find_device(ctx);
        if (!path)
            return restore_kbd_on_fail();  // 调用方必须当作失败，不能当作"已关屏"
        const auto original = ctx.read_int(*path);
        if (!original)
        {
            // 读不到当前亮度就放弃：关掉之后再也恢复不回来。
            return restore_kbd_on_fail();
        }
        /**
     * 备份必须**先**存下去。顺序反了的话，存备份失败时屏已经黑了，
     * 而进程下次启动读不到备份就会退化成"拉满到最大值"——
     * 用户的亮度偏好被永久顶掉。
     */
        if (!ctx.make_dirs(ctx.state_dir))
            return restore_kbd_on_fail();
        const std::string backup = *path + "\n" + std::to_string(*original) + "\n";
        if (!ctx.write_text(saved_path(ctx), backup))
            return restore_kbd_on_fail();
        if (!ctx.write_int(*path, 0))
        {
            // 关屏失败，把备份撤掉 —— 留着一份"看起来已关屏"的标记会让
            // 下次启动误以为需要恢复，把亮度改成这个当时的值。
            static_cast<void>(ctx.remove_file(saved_path(ctx)));
            return restore_kbd_on_fail();
        }
        return true;
    }

    namespace
    {
        auto disable_screen(const SysfsContext &ctx) -> bool
        {
            const std::string backup = saved_path(ctx);
            std::optional<std::string> saved_device;
            std::optional<int> restore_value;

            if (auto text = ctx.read_text(backup))
            {
                // 格式："<设备路径>\n<原亮度>\n"。逐行手工切而不是用
                // std::getline + stringstream —— 只有两行，且必须容忍末尾缺换行。
                const auto newline = text->find('\n');
                if (newline != std::string::npos)
                {
                    if (newline > 0)
                        saved_device = text->substr(0, newline);
                    const std::string rest = text->substr(newline + 1);
                    const auto end = rest.find('\n');
                    const std::string number =
                        (end == std::string::npos) ? rest : rest.substr(0, end);
                    if (!number.empty())
                    {
                        // strtol 的错误处理：全串必须被消费完，否则当作没有备份。
                        errno = 0;
                        char *parse_end = nullptr;
                        const long parsed = std::strtol(number.c_str(), &parse_end, 10);
                        if (errno == 0 && parse_end != nullptr && *parse_end == '\0' && parsed > 0
                            && parsed <= 0x7FFFFFFF)
                        {
                            restore_value = static_cast<int>(parsed);
                        }
                    }
                }
            }

            // 优先用备份里记的设备：用户可能换了主屏，但我们要恢复的是**当初那个**。
            // 备份里的设备不在了才退回当前枚举到的。
            std::optional<std::string> target;
            if (saved_device && ctx.exists(*saved_device))
                target = saved_device;
            else
                target = find_device(ctx);
            if (!target)
                return false;

            if (!restore_value || *restore_value <= 0)
            {
                // 备份丢了：直接拉满，保证用户能看见屏幕。
                // 这条兜底只该在"崩溃后补恢复"时走到；正常关闭走 set_state，
                // 那边会先判 is_active，不会误伤用户自己调的亮度。
                const std::string max_path = fs::join(
                    std::filesystem::path(*target).parent_path().string(), "max_brightness");
                restore_value = ctx.read_int(max_path).value_or(100);
            }

            if (!ctx.write_int(*target, *restore_value))
            {
                // 恢复失败时**保留**备份：下次启动还有机会再试一次。
                // 删掉备份等于放弃，屏幕会一直黑着。
                return false;
            }
            static_cast<void>(ctx.remove_file(backup));
            return true;
        }
    }  // namespace

    auto disable(const SysfsContext &ctx) -> bool
    {
        const bool screen_ok = disable_screen(ctx);
        // 即使屏幕恢复失败，也要先把键盘背光恢复出来，避免黑屏 + 键盘灯灭。
        const bool kbd_ok = disable_kbd(ctx);
        return screen_ok && kbd_ok;
    }

    void recover_if_stuck(const SysfsContext &ctx)
    {
        if (is_active(ctx))
        {
            // 上次异常退出（kill -9 / 崩溃 / 断电），补一次恢复。
            static_cast<void>(disable(ctx));
        }
        else if (is_kbd_active_impl(ctx))
        {
            static_cast<void>(disable_kbd(ctx));
        }
    }

    auto set_state(const SysfsContext &ctx, bool on) -> bool
    {
        if (on)
            return enable(ctx);
        /**
     * 本来就没开的时候**不要**走 disable：disable 找不到备份时会
     * 拉满到 max_brightness，那条兜底是给崩溃之后用的。正常点一下
     * 关闭就把用户自己调的亮度顶掉（实测从 58 变成 100），属于误伤。
     */
        if (!is_active(ctx) && !is_kbd_active_impl(ctx))
            return true;
        return disable(ctx);
    }

    // ── 真实实现 ────────────────────────────────────────────────────────────────

    auto system_context(std::string state_dir) -> SysfsContext
    {
        SysfsContext ctx;

        ctx.list_brightness = [](std::string_view root) {
            std::vector<std::string> out;
            std::error_code ec;
            // directory_iterator 用 error_code 版本：/sys 在某些容器里
            // 不存在，抛异常版本会让这里变成一个没人接的 throw。
            std::filesystem::directory_iterator it(std::string(root), ec);
            if (ec)
                return out;
            for (const auto &entry : it)
            {
                if (entry.is_directory(ec))
                {
                    const auto candidate = entry.path() / "brightness";
                    if (std::filesystem::exists(candidate, ec))
                        out.push_back(candidate.string());
                }
            }
            return out;
        };

        ctx.read_int = [](const std::string &path) -> std::optional<int> {
            auto text = fs::read_file(path);
            if (!text)
                return std::nullopt;
            // sysfs 的值通常带换行，strtol 会跳过前导空白但不吃尾随换行，
            // 所以只判"至少解析出一个数"。
            errno = 0;
            char *end = nullptr;
            const long value = std::strtol(text->c_str(), &end, 10);
            if (errno != 0 || end == text->c_str() || value < 0 || value > 0x7FFFFFFF)
                return std::nullopt;
            return static_cast<int>(value);
        };

        ctx.write_int = [](const std::string &path, int value) -> bool {
            // sysfs 的写不能走临时文件 + rename（那不是普通文件），
            // 必须直接 open + write。所以这里不用 fs::write_file_atomic。
            const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
            if (fd < 0)
                return false;
            const std::string text = std::to_string(value);
            const ssize_t written = ::write(fd, text.data(), text.size());
            ::close(fd);
            return written == static_cast<ssize_t>(text.size());
        };

        ctx.is_writable = [](const std::string &path) { return ::access(path.c_str(), W_OK) == 0; };

        ctx.exists = [](const std::string &path) { return std::filesystem::exists(path); };

        ctx.read_text = [](const std::string &path) { return fs::read_file(path); };
        ctx.write_text = [](const std::string &path, std::string_view text) {
            // 备份文件是普通文件，可以且应该原子写。
            return fs::write_file_atomic(path, text);
        };
        ctx.remove_file = [](const std::string &path) { return fs::remove_file(path); };
        ctx.make_dirs = [](const std::string &path) {
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
            return !ec;
        };

        ctx.state_dir =
            state_dir.empty() ? fs::join(fs::state_home(), "tethrlink") : std::move(state_dir);
        return ctx;
    }

}  // namespace tethrlink::privacy
