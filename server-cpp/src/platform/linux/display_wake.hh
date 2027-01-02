#pragma once

#include <functional>
#include <string>

namespace tethrlink::platform
{
    /**
 * 唤醒已息屏的 Linux 主机显示器（GNOME Wayland）。
 *
 * 背景：主机息屏（DPMS 关闭 / 空闲黑屏）后，远程客户端接入时即使能建好
 * 捕获会话，显示器也不会自己亮回来，用户看到的是黑屏或停在息屏状态。
 *
 * 实现：
 *   · best-effort 调 org.freedesktop.ScreenSaver.SimulateUserActivity
 *     （GNOME 通常返回 NotSupported，失败忽略）；
 *   · 通过 /dev/uinput 创建临时虚拟鼠标，发一组净位移为 0 的相对微移
 *     （+1px / -1px），在内核输入层重置空闲计时，等同于用户动了一下鼠标，
 *     让 GNOME Shell 自行点亮屏幕并回到锁屏/桌面。
 * 任意一步成功即返回 true；失败原因通过 log 输出。
 */
    auto wake_display(std::function<void(const std::string &)> log = {}) -> bool;

}  // namespace tethrlink::platform
