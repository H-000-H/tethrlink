#pragma once

#include <gio/gio.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/expected.hh"

namespace tethrlink::dbus_util
{

    // ── 服务名与对象路径 ──────────────────────────────────────────────────────
    // 这些名字直接来自 mutter 的接口定义，写错一个字母是"方法不存在"而不是
    // 编译错误，所以集中放一处，任何调用点都只用常量。

    inline constexpr std::string_view kScreenCastBus = "org.gnome.Mutter.ScreenCast";
    inline constexpr std::string_view kScreenCastPath = "/org/gnome/Mutter/ScreenCast";
    inline constexpr std::string_view kScreenCastIface = "org.gnome.Mutter.ScreenCast";
    inline constexpr std::string_view kScreenCastSessionIface =
        "org.gnome.Mutter.ScreenCast.Session";
    inline constexpr std::string_view kScreenCastStreamIface = "org.gnome.Mutter.ScreenCast.Stream";

    inline constexpr std::string_view kRemoteDesktopBus = "org.gnome.Mutter.RemoteDesktop";
    inline constexpr std::string_view kRemoteDesktopPath = "/org/gnome/Mutter/RemoteDesktop";
    inline constexpr std::string_view kRemoteDesktopIface = "org.gnome.Mutter.RemoteDesktop";
    inline constexpr std::string_view kRemoteDesktopSessionIface =
        "org.gnome.Mutter.RemoteDesktop.Session";

    inline constexpr std::string_view kPropertiesIface = "org.freedesktop.DBus.Properties";
    inline constexpr std::string_view kIntrospectableIface = "org.freedesktop.DBus.Introspectable";

    /**
 * 单次 D-Bus 调用的默认超时。mutter 处理注入是同步的，正常在毫秒级；
 * 8s 只用来兜"合成器卡死"这种极端情况，避免调用线程被永久钉住。
 */
    inline constexpr int kDefaultTimeoutMs = 8000;

    /**
 * 建屏时等 `PipeWireStreamAdded` 的上限。mutter 要先协商出 PipeWire 格式
 * 才会发这个信号，冷启动实测 1~2s，留足余量。
 */
    inline constexpr int kStreamSignalTimeoutMs = 10000;

    /** 会话总线连接。不可拷贝，可移动。 */
    class Bus
    {
    public:
        Bus() = default;
        ~Bus();

        Bus(const Bus &) = delete;
        auto operator=(const Bus &) -> Bus & = delete;
        Bus(Bus &&other) noexcept;
        auto operator=(Bus &&other) noexcept -> Bus &;

        /**
     * 连上当前会话总线。没有图形会话时这里就失败，所以失败信息里要写清
     * "需要图形会话"，而不是把 errno 一样的底层消息抛给用户。
     */
        static auto connect() -> Result<Bus>;

        [[nodiscard]] auto raw() const noexcept -> GDBusConnection * { return conn_; }
        [[nodiscard]] auto valid() const noexcept -> bool { return conn_ != nullptr; }

    private:
        GDBusConnection *conn_ = nullptr;
    };

    /** 一次同步方法调用。 */
    [[nodiscard]] auto call(const Bus &bus, std::string_view destination,
                            std::string_view object_path, std::string_view interface,
                            std::string_view method, GVariant *params = nullptr,
                            const char *reply_type = nullptr, int timeout_ms = kDefaultTimeoutMs)
        -> Result<GVariant *>;

    /**
 * 同上，但丢弃返回值。用于 `Start` / `Stop` / `Notify*` —— 它们的返回值
 * 是空元组，取出来也只是为了立刻 unref。
 */
    [[nodiscard]] auto call_void(const Bus &bus, std::string_view destination,
                                 std::string_view object_path, std::string_view interface,
                                 std::string_view method, GVariant *params = nullptr,
                                 int timeout_ms = kDefaultTimeoutMs) -> Result<void>;

    /** 发出去就走，**不等回复**。 */
    [[nodiscard]] auto send_void(const Bus &bus, std::string_view destination,
                                 std::string_view object_path, std::string_view interface,
                                 std::string_view method, GVariant *params = nullptr)
        -> Result<void>;

    /** 读一个字符串属性。 */
    [[nodiscard]] auto get_string_property(const Bus &bus, std::string_view destination,
                                           std::string_view object_path, std::string_view interface,
                                           std::string_view property) -> Result<std::string>;

    /** 从内省 XML 里取**根节点的直接子节点名**（不递归，也不取孙节点）。 */
    [[nodiscard]] auto parse_child_nodes(std::string_view xml) -> std::vector<std::string>;

    /** 递归枚举 `base` 之下的叶子对象路径，最多下钻 `max_depth` 层。 */
    [[nodiscard]] auto leaf_paths(const Bus &bus, std::string_view service, std::string_view base,
                                  int max_depth) -> std::vector<std::string>;

    // ── 便捷类型转换 ──────────────────────────────────────────────────────────
    // GVariant 的解包 API 要求先声明容器类型再逐字段取。这几个小函数只为
    // 消除重复的 `char* path = nullptr; g_variant_get(r, "(&o)", &path);`。

    /** 取一个 `(o)` 返回值里的对象路径。 */
    [[nodiscard]] auto take_object_path(GVariant *reply) -> std::string;

    /** 取一个 `(v)` 返回值里的字符串（`Properties.Get` 的返回形状）。 */
    [[nodiscard]] auto take_string_from_variant(GVariant *reply) -> std::string;

}  // namespace tethrlink::dbus_util
