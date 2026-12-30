#pragma once

#include <cstdint>
#include <string>

#include "app/dbus_util.hh"
#include "core/expected.hh"

namespace tethrlink::sc
{

    /**
 * mutter 的 cursor-mode（`org.gnome.Mutter.ScreenCast.xml` 对 `RecordVirtual`
 * 的官方定义）。
 */
    enum class CursorMode : std::uint8_t
    {
        Hidden = 0,    // 光标完全不进流
        Embedded = 1,  // 光标被 mutter **烧进画面像素**
        Metadata = 2,  // 光标位置作为 PipeWire metadata 随帧下发
    };

    /** 建屏请求。 */
    struct DisplayRequest
    {
        int width = 1920;
        int height = 1080;
        int fps = 60;
        // 镜像模式：录现有显示器（`RecordMonitor`）而不是新建虚拟屏。
        bool mirror = false;
        // 镜像模式下要录的 connector（`eDP-1` 之类）。扩展模式不需要。
        std::string connector;
        CursorMode cursor_mode = CursorMode::Embedded;
        // 与输入配对时，这里放 RemoteDesktop 会话的 SessionId。
        // 非空会作为 `remote-desktop-session-id` 传给 CreateSession，从此两个
        // 会话绑在一起：只有 RemoteDesktop 会话的 Start/Stop 生效。
        std::string remote_desktop_session_id;
        // 配对会话的**对象路径**（不是 SessionId）。
        // 两个值都要：SessionId 用于 CreateSession 的属性，对象路径用于调
        // Start()。混用会得到一个静默失败 —— mutter 不报"路径不对"，它只会
        // 拒绝启动。
        std::string remote_desktop_session_path;
        // 建屏硬超时。**必须有**：`PipeWireStreamAdded` 迟迟不来是常见失败，
        // 没有超时就会永久占住会话锁，之后每个连接都收到 BUSY。
        int setup_timeout_ms = dbus_util::kStreamSignalTimeoutMs;

        [[nodiscard]] auto paired() const noexcept -> bool
        {
            return !remote_desktop_session_id.empty();
        }
    };

    /** 建屏成功后拿到的信息。 */
    struct Geometry
    {
        int node_id = 0;  // PipeWire 节点号，给 tlstream 的 `--node-id=`
        int width = 0;
        int height = 0;
        int fps = 0;
        // 输入注入的 `stream` 参数必须是**这个**真实路径。
        std::string stream_path;
        std::string session_path;
        bool paired = false;
    };

    /** 一个活着的虚拟显示会话。 */
    class VirtualDisplay
    {
    public:
        VirtualDisplay() = default;
        ~VirtualDisplay();

        VirtualDisplay(const VirtualDisplay &) = delete;
        auto operator=(const VirtualDisplay &) = delete;
        VirtualDisplay(VirtualDisplay &&other) noexcept;
        auto operator=(VirtualDisplay &&other) noexcept -> VirtualDisplay &;

        // 建一块虚拟屏（或镜像录主屏），返回时 `node_id` 已经拿到。
        static auto open(const dbus_util::Bus &bus, const DisplayRequest &req)
            -> Result<VirtualDisplay>;

        [[nodiscard]] auto geometry() const noexcept -> const Geometry & { return geom_; }
        [[nodiscard]] auto valid() const noexcept -> bool { return !geom_.session_path.empty(); }

        // 显式关闭。幂等。
        void close();

    private:
        const dbus_util::Bus *bus_ = nullptr;
        Geometry geom_{};
    };

    /** 启动时清扫残留会话。 */
    struct SweepReport
    {
        int screencast_sessions = 0;
        int remote_desktop_sessions = 0;
        // 真正清不掉的会话。**这个数 > 0 才需要警告**。
        int failed = 0;
        // 从没 `Start()` 过的 RemoteDesktop 空壳。
        // mutter 一创建 Session 对象就把它挂到对象树上，但没 Start 过的会话对
        // `Stop()` 报 "Session not started"，而 `RemoteDesktop` 接口没有销毁
        // 方法 —— 只能等持有它的 D-Bus 连接断开，由 mutter 自己回收。
        // 这类会话**不占任何资源**：没 Start 就没有 PipeWire 流、没有虚拟屏，
        // 也不会让新建会话 BUSY。所以单独计数、不报警 —— 混进 `failed` 会让
        // 日志里常驻一条"清理失败"，久了就没人看它了。
        int stale_untouched = 0;
    };

    [[nodiscard]] auto sweep_orphans(const dbus_util::Bus &bus) -> SweepReport;

}  // namespace tethrlink::sc
