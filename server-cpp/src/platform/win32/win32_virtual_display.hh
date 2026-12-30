#pragma once

#ifdef _WIN32

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "platform/win32/win32_capture.hh"

namespace tethrlink::win32
{

    /**
     * Windows 原生扩展屏控制器（对接开源 SignPath 签名 VirtualDrivers/Virtual-Display-Driver / MttVDD）：
     *
     * 工作流（零管理员运行期依赖，断开自动还原拓扑）：
     *   1. 探测系统是否已安装开源 Virtual Display Driver（MttVDD，严禁劫持 ToDesk 等第三方驱动）；
     *   2. 若请求的平板分辨率（如 7:5 的 2048×1464 / 2800×2000）不在 `vdd_settings.xml` 中，
     *      自动写入并通过 UTF-16LE 命名管道 `\\.\pipe\MTTVirtualDisplayPipe` 发 `RELOAD_DRIVER`；
     *   3. 通过 Windows CCD API（`QueryDisplayConfig` / `SetDisplayConfig`）保存连接前的活动拓扑，
     *      激活虚拟显示器为扩展副屏（主屏右侧），并用 `ChangeDisplaySettingsExW` 切到目标分辨率与刷新率；
     *   4. 返回虚拟副屏的 GDI 设备名（如 `\\.\DISPLAY2`）和 `MonitorGeometry`，交由 DXGI 采集与
     *      多点触控/鼠标注入；
     *   5. 会话结束或析构时（RAII）自动恢复连接前的原始显示拓扑，不残留幽灵扩展屏。
     */
    class Win32VirtualDisplay
    {
    public:
        using LogFn = std::function<void(const std::string &)>;

        struct ActiveMonitor
        {
            std::string device_name;  // 例如 "\\\\.\\DISPLAY2"
            std::string friendly_name;
            int dxgi_index = -1;
            MonitorGeometry geometry{};
            bool is_virtual_vdd = false;
        };

        Win32VirtualDisplay();
        ~Win32VirtualDisplay();

        Win32VirtualDisplay(const Win32VirtualDisplay &) = delete;
        auto operator=(const Win32VirtualDisplay &) -> Win32VirtualDisplay & = delete;

        /** 快速检测系统是否已安装开源 Virtual-Display-Driver（MttVDD）。 */
        [[nodiscard]] static auto is_vdd_installed() -> bool;

        /**
         * 为扩展屏会话准备并激活副屏：
         *   · 优先激活开源 MttVDD 虚拟显示器并匹配 `req_w × req_h @ req_fps`；
         *   · 若未安装 MttVDD 但本机已有第二块非主显示器，直接复用第二块物理屏；
         *   · 均不可用时返回 nullopt（调用方平滑回落主屏镜像）。
         */
        [[nodiscard]] auto activate(int req_w, int req_h, int req_fps, const LogFn &log_fn)
            -> std::optional<ActiveMonitor>;

        /** 恢复激活前的原始显示拓扑（幂等，析构时自动调用）。 */
        void deactivate() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
