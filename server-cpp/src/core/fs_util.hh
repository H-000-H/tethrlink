#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace tethrlink::fs
{

    /**
 * 读整个文件。失败（不存在、没权限、是目录）返回 nullopt。
 * 不用异常：调用方一律是"读不到就用默认值"，把失败做成异常会让每个
 * 调用点都包一层 try/catch，而正常运行时这个失败是**每次全新安装都会发生**
 * 的常态路径，不是异常。
 */
    [[nodiscard]] auto read_file(std::string_view path) -> std::optional<std::string>;

    /**
 * 原子写：先写 `<dir>/<stem>.<pid>.tmp`，再 rename 到目标。
 * 为什么要这么绕：配置写到一半被 kill，直接写会留下半份文件，下次启动
 * 读到半份 JSON 就整份作废（用户的选择全部丢失）。rename 在同一文件系统内
 * 是原子的，所以要么是旧内容，要么是新内容，不存在半份。
 * 临时名带 PID：两个进程同时保存不会互相踩掉对方的临时文件。
 * 父目录不存在时自动创建（mkdir -p）。
 * 返回 false 表示没写成功，调用方应当降级成"这次不记了"。
 */
    [[nodiscard]] auto write_file_atomic(std::string_view path, std::string_view data) -> bool;

    // ── XDG 目录 ────────────────────────────────────────────────────────────────
    // XDG 规范里 `XDG_*_HOME` 为空字符串等同于未设置，这点必须显式处理：
    // 直接拿空串去拼路径会得到相对路径 `.config/tethrlink`，落在**当前工作目录**，
    // 而服务可能从任意目录启动，表现就是"设置时有时无"。

    [[nodiscard]] auto home_dir() -> std::string;

    /** $XDG_CONFIG_HOME，未设置或为空时用 ~/.config。 */
    [[nodiscard]] auto config_home() -> std::string;

    /** $XDG_CACHE_HOME，未设置或为空时用 ~/.cache。 */
    [[nodiscard]] auto cache_home() -> std::string;

    /** $XDG_STATE_HOME，未设置或为空时用 ~/.local/state。 */
    [[nodiscard]] auto state_home() -> std::string;

    /**
 * $SNAP_USER_COMMON。Snap 沙箱里宿主机的真实 cache 目录不可写，
 * profiles 必须先看这个，否则每次启动都要重探编码器。
 */
    [[nodiscard]] auto snap_user_common() -> std::optional<std::string>;

    /** 用 '/' 拼接两段路径，处理首尾斜杠。 */
    [[nodiscard]] auto join(std::string_view a, std::string_view b) -> std::string;

    /** 文件是否存在且是普通文件。 */
    [[nodiscard]] auto is_file(std::string_view path) -> bool;

    /** 删除文件。不存在视为成功（幂等）。 */
    [[nodiscard]] auto remove_file(std::string_view path) -> bool;

}  // namespace tethrlink::fs
