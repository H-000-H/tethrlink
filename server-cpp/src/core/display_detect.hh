#pragma once

#include <cstdint>

#include "core/expected.hh"
#include <optional>
#include <string>
#include <utility>

namespace tethrlink::display
{

    /** 探测不到任何分辨率时的回退值。 */
    inline constexpr int kFallbackWidth = 1920;
    inline constexpr int kFallbackHeight = 1080;

    /**
 * 主显示器的分辨率。
 * 优先问 mutter（Wayland 下唯一可靠来源），失败再退到 `xrandr --query`。
 * 两条路都失败返回 nullopt —— 由调用方决定回退到什么。
 */
    [[nodiscard]] auto detect_primary_resolution() -> std::optional<std::pair<int, int>>;

    /** 主显示器的 connector 名（如 eDP-2）。镜像模式的 RecordMonitor 需要它。 */
    [[nodiscard]] auto detect_primary_connector() -> std::optional<std::string>;

    /** 解析最终要用的分辨率：显式配置优先，否则探测，再否则回退。 */
    [[nodiscard]] auto resolve_resolution(int requested_w, int requested_h) -> std::pair<int, int>;

    /** 当前是 Wayland 还是 x11。 */
    [[nodiscard]] auto session_type() -> std::string;

    /**
 * 尽力说清楚是谁占着这个端口（Linux / ss）。查不到返回空串。
 * 单独暴露是因为辅助通道（音频 / 剪贴板 / 测速）绑不上时也要用它 ——
 * 只说 "EADDRINUSE" 用户没法知道该杀谁。
 */
    [[nodiscard]] auto describe_port_holder(std::uint16_t port) -> std::string;

    /** 端口被占用。带上占用者描述，让上层能给出"怎么修"而不是一句 errno。 */
    class PortInUse
    {
    public:
        PortInUse(std::uint16_t port, std::string holder) : port_(port), holder_(std::move(holder))
        {
        }

        [[nodiscard]] auto port() const noexcept -> std::uint16_t { return port_; }
        [[nodiscard]] auto holder() const -> const std::string & { return holder_; }
        /** 给人看的完整说明，含建议执行的命令。 */
        [[nodiscard]] auto message() const -> std::string;

    private:
        std::uint16_t port_;
        std::string holder_;
    };

    /**
 * 在**固定**端口上监听，抢不到就报错，不静默顺延。
 * 绝不顺延的理由
 * 顺延会把故障从"启动时的显式错误"变成"运行时的玄学"：
 * · 主端口挪到 51141 后，+1/+2/+3 三个辅助通道仍按 51137 算，
 * 51138/51139/51140 全被上个实例占着 → 音频、剪贴板、测速全灭，
 * 日志里只有三行 INFO 级的"监听失败"；
 * · 客户端存着 51137，服务端在 51141 等，用户看到"连不上"，
 * 而服务端日志写着 "Server ready" —— 两边都没有一句指向真因的话。
 * 真因永远是"上一个实例没退干净"。这种状态必须显式暴露。
 * 成功返回监听 socket 的 fd（调用方负责 close）。
 */
    [[nodiscard]] auto bind_server_socket(std::uint16_t preferred_port) -> Result<int>;

}  // namespace tethrlink::display
