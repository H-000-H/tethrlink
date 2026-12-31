#pragma once

namespace tethrlink::win32
{
    /** 安装开机自启动：优先注册系统服务（SYSTEM 启动到登录/锁屏桌面，支持输入锁屏密码）；
     *  无管理员权限时回退到当前用户登录自启动（Run 键）。返回 0=服务已装，2=仅用户级 Run，1=失败。 */
    int autostart_install();

    /** 卸载开机自启动（服务 + Run 键）。 */
    int autostart_uninstall();

    /** 打印自启动状态。 */
    int autostart_status();

    /** 以系统服务方式运行（SCM 调用：tethrlink-server.exe --service）。 */
    int service_run();

    /** UAC 提权后的实际安装/卸载入口。 */
    int autostart_install_elevated(bool uninstall);
}  // namespace tethrlink::win32
