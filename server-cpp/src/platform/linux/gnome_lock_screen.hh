#pragma once

#include <string>

namespace tethrlink::platform
{

    /**
 * GNOME Wayland 锁屏远程访问扩展的安装/启用结果。
 *
 * 背景：GNOME Shell 锁屏时会调用 `inhibit_remote_access`，导致
 * `org.gnome.Mutter.ScreenCast` / `RemoteDesktop` 创建会话直接被拒
 * （`Session creation inhibited`）。成熟开源方案（Deskflow 等）使用
 * GNOME Shell 扩展 “Allow Locked Remote Desktop” 在锁屏期间放行远程桌面。
 * 这里把等价的扩展内置到 TethrLink 并幂等安装/启用。
 */
    struct GnomeLockExtensionResult
    {
        bool gnome_desktop = false;            // 当前是否 GNOME 桌面
        bool installed = false;                // 本次是否写入了扩展文件
        bool enabled = false;                  // 扩展是否已在 org.gnome.shell enabled-extensions 中
        bool new_enabled = false;              // 本次是否新加入启用列表
        bool loaded = false;                   // GNOME Shell 当前是否已加载该扩展
        bool user_extensions_disabled = false; // 用户级扩展被全局禁用
        std::string detail;                    // 给日志/界面展示的说明
    };

    /**
 * 幂等确保 GNOME Shell “Allow Locked Remote Desktop” 扩展已写入用户扩展目录并启用。
 * 非 GNOME 桌面直接跳过。首次安装后 GNOME Shell 通常需要重新登录桌面才会加载扩展。
 */
    auto ensure_gnome_locked_remote_desktop() -> GnomeLockExtensionResult;

}  // namespace tethrlink::platform
