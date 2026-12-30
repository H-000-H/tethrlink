// ## 为什么由电脑端做
// `min_refresh_rate` 属于 Android secure settings，应用进程要写它必须
// 持有 WRITE_SECURE_SETTINGS —— ColorOS 连 `pm grant` 都禁止（实测报错）。
// 但电脑这端有 adb，等于天然的 shell 权限，一条命令就能设。服务端又正好
// 知道会话何时开始/结束，所以由它代劳最合适。
// ## 全程 best-effort
// adb 不在、没设备、超时，都只 debug 一行日志，绝不影响投屏。
// `TETHRLINK_NO_ADB_REFRESH=1` 可整体关掉。
// ## 断开时是 delete 而不是写回旧值
// 只动 `min_refresh_rate` 这一个键，断开时 **delete**（回到系统默认），
// 不写死某个值 —— 免得把用户原来的设置覆盖掉。
#pragma once

#include <charconv>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace tethrlink::core
{

    inline constexpr int kRefreshTargetHz = 120;
    inline constexpr double kAdbTimeoutS = 3.0;

    inline constexpr std::string_view kMinRefreshKey = "min_refresh_rate";
    inline constexpr std::string_view kDisableEnv = "TETHRLINK_NO_ADB_REFRESH";

    /**
 * adb 命令执行器。返回 true 表示 exit code == 0。
 * 注入它，测试就不用真的装 adb / 连平板。
 */
    using AdbRunFn = std::function<bool(std::string_view args)>;

    struct RefreshIo
    {
        /** 是否启用（读 env）。返回 false 表示 `TETHRLINK_NO_ADB_REFRESH=1`。 */
        std::function<bool()> enabled;
        // 执行 adb 子命令。`args` 是不含 "adb " 前缀的整串，例如
        // "shell settings put system min_refresh_rate 120"。
        AdbRunFn run;
        /** 读当前值。返回空串表示读不到 / 没设置。 */
        std::function<std::string()> current;
    };

    // ── 可测的纯判定 ────────────────────────────────────────────────────────────

    /**
 * 把 adb `settings get` 的输出转成数值。
 * 前后空白都要自己跳过：`std::from_chars` 不像 `strtod` 那样自动跳过，
 * 而 adb 的输出通常带一个换行。读不出数值（空串 / "null" / "120hz"）
 * 返回 nullopt，调用方据此判定"这个值我不认识"。
 */
    [[nodiscard]] auto parse_refresh_value(std::string_view text) -> std::optional<double>;

    /**
 * 会话结束时是否要 delete 这个键。
 * 判据：当前值能解析、且与 kTargetHz 的差小于 0.01。
 * 关键：**无状态判定**。之前用模块变量 `_boosted` 判断，一旦服务端
 * 在 boost 期间重启，变量归零就永远不会还原，平板会一直挂着 120Hz。
 * 现在先读当前值，确认等于我们设的 120 才删。
 * 解析失败（"null"、"abc"、空串）返回 false —— **不删**。两个理由：
 * ① 读不懂说明这个键的形态和我们写下去的（纯数字）不一样，可能用户
 * 或别的工具改过，不该替用户做决定；
 * ② 这里不允许抛异常：一次脏数据会让整条收尾流程中断，后面的
 * 静音恢复、背光恢复全部不执行 —— 收尾必须一路走到底。
 */
    [[nodiscard]] auto should_release_refresh(std::string_view current) -> bool;

    /**
 * 生产用的 IO：真的去跑 `adb`。
 * 之前只有纯判定和一个状态机，**没有实现**、也没有任何调用点 ——
 * 于是"投屏期间把平板顶到 120Hz"这件事在 C++ 后端从未发生过，
 * 而 Python 一直在做。用户能感知到的差别是画面顺滑度，但很难归因。
 * 只跑裸 `adb`（不加 -s）：与 Python 一致。多设备时 adb 会报错返回非零，
 * 这里按 best-effort 当失败处理，不影响投屏。
 */
    [[nodiscard]] auto make_refresh_io() -> RefreshIo;

    /** 状态机。boost_on / boost_off / boosted 内部持锁，可跨线程并发调用。 */
    class RefreshBoost
    {
    public:
        explicit RefreshBoost(RefreshIo io) : io_(std::move(io)) {}

        /** 会话开始：把面板下限顶到 120Hz。重复调用无副作用。 */
        auto boost_on() -> bool;

        /** 会话结束：确认是我们设的值才 delete。 */
        auto boost_off() -> bool;

        [[nodiscard]] auto boosted() const noexcept -> bool
        {
            std::lock_guard<std::mutex> lock(mu_);
            return boosted_;
        }

    private:
        RefreshIo io_;
        mutable std::mutex mu_;
        bool boosted_ = false;
    };

}  // namespace tethrlink::core
