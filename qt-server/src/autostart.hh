#pragma once

#include <QString>

namespace tl::autostart
{
    /** 当前用户的开机自启动 desktop 文件路径（~/.config/autostart/...）。 */
    QString desktopFilePath();

    /** 是否已开启开机自启动。 */
    bool isEnabled();

    /** 写入 / 删除 ~/.config/autostart 自启动项（登录桌面后自动启动服务端）。 */
    bool enable(QString *error = nullptr);
    bool disable(QString *error = nullptr);

    /** 给界面/CLI 用的简短状态文案。 */
    QString statusText();
}  // namespace tl::autostart
