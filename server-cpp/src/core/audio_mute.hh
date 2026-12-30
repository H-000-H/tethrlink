#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::core
{

    /** 虚拟声卡名。所有判定都按这个名字认卡，改它等于换设备 */
    inline constexpr std::string_view kNullSinkName = "tethrlink_remote";
    inline constexpr std::string_view kNullSinkDescription = "TethrLink Remote";

    /** 路由模式：0 = 本机与对端都出声，1 = 只给对端（默认）。 */
    inline constexpr int kAudioRouteBoth = 0;
    inline constexpr int kAudioRoutePhoneOnly = 1;

    /**
 * 命令执行器：输入是 argv（不含程序名之外的东西由实现组装），
 * 返回 stdout.strip()；失败/超时返回 nullopt。
 */
    using AudioRunFn = std::function<std::optional<std::string>(const std::vector<std::string> &)>;

    struct AudioMuteIo
    {
        std::function<bool(std::string_view)> has_tool;  // shutil.which
        AudioRunFn run;
    };

    // ── 可测的纯判定 ────────────────────────────────────────────────────────────

    /**
 * pactl `get-sink-mute` 的输出是否表示"已静音"。
 * 输出形如 "Mute: yes"，所以判定是子串包含而不是整串相等。
 */
    [[nodiscard]] auto pactl_muted(std::string_view out) noexcept -> bool;

    /** wpctl `get-volume` 的输出是否表示"已静音"。 */
    [[nodiscard]] auto wpctl_muted(std::string_view out) noexcept -> bool;

    /**
 * pactl `get-sink-volume` 的输出是否表示"音量为 0"。
 * 这里必须同时匹配两个**看起来重复**的模式：
 * `"/   0%"` 与 `" 0% "`
 * 它们对应 pactl 两种不同格式：
 * · "Volume: front-left: 0 /   0% / ..."   → "/   0%"
 * · " 0% "（多声道时某个声道写成 " 0% "）  → " 0% "
 * 只写其中一个就会漏：某台机器上"手机没声音"查半天，最后发现是
 * 虚拟声卡音量为 0 而这里没识别出来。
 */
    [[nodiscard]] auto pactl_volume_is_zero(std::string_view out) noexcept -> bool;

    /**
 * 从 `pactl list short sinks` 里挑出虚拟声卡所在的行号（tab 前那个数字）。
 * 逐行找含虚拟声卡名的那行，取第一个 tab 之前的数字。
 * 返回 nullopt 表示没找到。
 */
    [[nodiscard]] auto find_null_sink_id(std::string_view listing) -> std::optional<std::string>;

    /**
 * `pactl list short sinks` 里有几行是虚拟声卡。
 * verify_ready() 用这个数判故障：0 个 = "虚拟声卡不存在"，
 * >1 个 = "虚拟声卡重复，请重启服务端"（重复 load 会建出两张同名
 * sink，播放流进 A、采集读 B，结果永远是静音）。
 */
    [[nodiscard]] auto count_null_sinks(std::string_view listing) noexcept -> std::size_t;

    /** 退路：没有记录原默认 sink 时，选第一张**不是**虚拟声卡的。 */
    [[nodiscard]] auto first_real_sink_id(std::string_view listing) -> std::optional<std::string>;

    /**
 * 从 `wpctl inspect @DEFAULT_AUDIO_SINK@` 的输出里抠出 `id: N`。
 * 输出形如 `id: 42`，取冒号后第一个数字。
 */
    [[nodiscard]] auto extract_wpctl_id(std::string_view inspect) -> std::optional<std::string>;

    /**
 * pw-cli create-node 的输出里找第一个纯数字 token。
 * 先去掉引号（输出里的节点名带引号），再取第一个全数字的 token。
 */
    [[nodiscard]] auto first_numeric_token(std::string_view out) -> std::optional<std::string>;

    /**
 * 会话级开关，从 settings.json 的 `mute_host` 读，默认 true。
 * **用 parson 解析**，不手撸字符串匹配 —— 后者会在
 * `{"mute_host": "false"}`（字符串）上误判成 true。字符串值按
 * "非空即真"处理：写配置文件的人把它写成字符串是常事，
 * 这时报错退出反而更糟。
 */
    [[nodiscard]] auto parse_mute_enabled(std::string_view json_text) -> bool;

    /**
 * 路由模式，从 settings.json 的 `audio_route` 读，默认 kAudioRoutePhoneOnly。
 * 解析不出来就返回默认值 —— 一个写错的字段不该让投屏起不来。
 */
    [[nodiscard]] auto parse_route_mode(std::string_view json_text) -> int;

    /**
 * ── 执行层 ─────────────────────────────────────────────────────────────────
 * 上面全是纯判定。真正的 `pactl load-module` / `set-default-sink` 也需要一个
 * 实现 —— 这块以前**完全缺失**，于是 audio_mute.cc 在整棵 server-cpp 里没有
 * 任何 include 点，客户端发来的 0x07 路由指令被 switch 的 default 分支静默
 * 丢掉，结果是「路由设成只有手机有声，但电脑照样响」。
 */
    [[nodiscard]] auto make_audio_io() -> AudioMuteIo;

    /**
 * 声音路由器。持有「虚拟声卡建没建」和「连接前的默认 sink」，供反复
 * apply / restore 复用（0x07 可以在会话中来回切）。
 */
    class AudioRouter
    {
    public:
        explicit AudioRouter(AudioMuteIo io = make_audio_io());

        /**
     * 应用路由。PHONE_ONLY：建虚拟声卡并把默认输出切过去（电脑不响、
     * 采集它的 monitor 仍有满幅信号）；BOTH：拆掉虚拟声卡。幂等。
     */
        [[nodiscard]] auto apply(int mode) -> bool;

        /** 恢复连接前状态：默认输出切回真实声卡、卸载模块。绝不改用户的静音。 */
        auto restore() noexcept -> void;

        /**
     * 采集应该用哪个 sink：虚拟声卡生效时是 `kNullSinkName`，
     * 否则空串（= 默认 sink）。AudioServer 每次连入时取一次。
     */
        [[nodiscard]] auto capture_target() const -> std::string;

        /**
     * 启动时清掉上一轮崩溃留下的虚拟声卡。
     * 不清的话：上次异常退出把默认输出留在了虚拟声卡上，用户开机后
     * **整机没声音**，而且看不出原因 —— 症状和「投屏没声音」完全不同，
     * 会被当成系统故障查很久。
     */
        auto sweep_orphan() noexcept -> void;

        [[nodiscard]] auto mode() const noexcept -> int
        {
            std::lock_guard<std::mutex> lock(mu_);
            return mode_;
        }
        [[nodiscard]] auto null_sink_active() const noexcept -> bool
        {
            std::lock_guard<std::mutex> lock(mu_);
            return !module_id_.empty();
        }
        [[nodiscard]] auto last_error() const -> std::string
        {
            std::lock_guard<std::mutex> lock(mu_);
            return last_error_;
        }

    private:
        [[nodiscard]] auto create_null_sink() -> bool;
        auto destroy_null_sink() noexcept -> void;

        mutable std::mutex mu_;
        AudioMuteIo io_;
        std::string module_id_;     // module-null-sink 的模块号（空 = 没建）
        std::string prev_default_;  // 连接前的默认 sink 名
        int mode_ = kAudioRoutePhoneOnly;
        std::string last_error_;
    };

}  // namespace tethrlink::core
