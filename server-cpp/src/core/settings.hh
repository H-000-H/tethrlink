#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tethrlink::settings
{

    inline constexpr std::string_view kAppDir = "tethrlink";
    inline constexpr std::string_view kFilename = "settings.json";

    /**
 * 这几个默认值必须与 `config::ServerConfig` 里的同名字段保持一致。
 * 一个缺失/损坏/字段非法的 settings 文件，产出的配置必须和全新安装
 * **完全一样**，而不是某个"看起来也合理"的第三值。
 */
    inline constexpr std::string_view kDefaultCodec = "h264";

    /**
 * 默认开启输入。它与客户端的能力声明是**与关系**
 * （`client_wants_input && touch_enabled`），所以一旦这里是 false，
 * 输入读取线程根本不会启动，客户端发上来的每个触摸/按键都到不了分发层 ——
 * 日志里一句键盘记录都没有，排查时完全看不出是协商被拒。
 */
    inline constexpr bool kDefaultTouchEnabled = true;

    /**
 * 「延迟高时自动降帧」开关。**默认关闭**。
 * 降帧会牺牲画面的顺滑度换取更低的延迟，是不是值得由用户自己判断：
 * 有人拿平板当扩展屏敲代码（模糊一点无所谓，卡顿不能忍），也有人
 * 就是拿来看视频（掉帧很明显）。默认关 = 不替用户做这个取舍。
 * 打开后仍然只在"码率已降到地板且编码持续阻塞"时才生效，见
 * server_core.cc 里的帧率自适应段。
 */
    inline constexpr bool kDefaultAdaptFps = false;

    /**
 * 帧率是用户意图的一部分（30/60/90/120/144），和 codec 一样持久化。
 * 默认 90：实测 90 与 60 帧的平板解码负载完全相同（46%），
 * 但输出节奏更密（11.1ms vs 16.7ms）；120 会把平板 CPU 顶到 64%。
 */
    inline constexpr int kDefaultFps = 90;

    inline constexpr std::array<std::string_view, 4> kValidCodecs{"h264", "h265", "jpeg", "av1"};

    /**
 * 必须与 GUI 侧帧率下拉框的取值集合一致。不一致的后果是：界面里选中的
 * 那一挡在读取时被判非法、静默回退成 kDefaultFps ——
 * 表现为"服务端明明选了 144，客户端拿到的上限却是 90"，日志里一句提示都没有。
 */
    inline constexpr std::array<int, 5> kValidFps{30, 60, 90, 120, 144};

    /**
 * ~/.config/tethrlink/settings.json。遵守 XDG_CONFIG_HOME，
 * 未设置时用其规范默认值 ~/.config。
 */
    [[nodiscard]] auto settings_path() -> std::string;

    /**
 * 原始键值。读失败时是"空对象"而不是错误 —— 文件不存在和文件损坏
 * 在调用方看来是同一件事：按默认值跑。
 * 保留成通用键值容器（而不是解析成三个字段的结构体）的原因：以后加设置项
 * 不必改 load 的签名，旧调用点也不会因为多一个字段而重新编译。
 * 用 pimpl 把 parson 完全挡在头文件外：GUI 和 headless 两条启动路径都要
 * include 本头文件，它们不该为了读一个 JSON 而引入一个 C 库的声明。
 */
    class RawSettings
    {
    public:
        /** 空对象：所有键都不存在。 */
        RawSettings();
        ~RawSettings();
        RawSettings(const RawSettings &);
        RawSettings &operator=(const RawSettings &);
        RawSettings(RawSettings &&) noexcept;
        RawSettings &operator=(RawSettings &&) noexcept;

        /** 从文件读。永不失败。 */
        [[nodiscard]] static auto load_from(std::string_view path) -> RawSettings;
        /** 从默认位置读（settings_path()）。 */
        [[nodiscard]] static auto load() -> RawSettings;

        [[nodiscard]] auto contains(std::string_view key) const -> bool;

        /**
     * 这三个都不做类型转换：类型不符一律返回"没有"，交给 resolve_* 回退。
     * 类型不符一律当"没设置过"——理由见 json_store.hpp 里关于严格类型
     * 判断的说明（宽松转换会把字符串 "false" 读成 true）。
     */
        [[nodiscard]] auto get_string(std::string_view key) const -> std::optional<std::string>;
        [[nodiscard]] auto get_bool(std::string_view key) const -> std::optional<bool>;
        [[nodiscard]] auto get_number(std::string_view key) const -> std::optional<double>;
        /** 嵌套对象。不是 object（比如是数组或字符串）时返回空。 */
        [[nodiscard]] auto get_object(std::string_view key) const -> RawSettings;

        /** 键集合。parson 用哈希表，顺序不保证稳定，仅用于诊断输出。 */
        [[nodiscard]] auto keys() const -> std::vector<std::string>;

        [[nodiscard]] auto empty() const -> bool;

    private:
        struct Impl;
        explicit RawSettings(std::shared_ptr<Impl> impl);
        std::shared_ptr<Impl> impl_;
    };

    /**
 * 写 settings。返回 false 表示没写成功 —— 只读 home、磁盘满、路径不可写，
 * 一律降级成"这次的选择下次启动不再记得"，绝不让调用方崩。
 * 走临时文件 + rename（临时名带 PID），这样写到一半被打断也不会留下
 * 半份文件让下次启动读不了。
 */
    class SettingsWriter
    {
    public:
        /** 键值对按插入顺序写出。 */
        SettingsWriter() = default;

        void set_string(std::string_view key, std::string_view value);
        void set_bool(std::string_view key, bool value);
        void set_int(std::string_view key, std::int64_t value);

        /** 写到指定路径。返回 false 表示失败。 */
        [[nodiscard]] auto write_to(std::string_view path) const -> bool;
        [[nodiscard]] auto write() const -> bool;

    private:
        /**
     * 完整定义必须在这里：std::vector<Entry> 是成员，容器要求元素类型
     * 在实例化点就完整。放 .cc 里会得到"对不完全类型的非法使用"。
     */
        struct Entry
        {
            enum class Kind : std::uint8_t
            {
                String,
                Bool,
                Int
            };
            std::string key;
            Kind kind = Kind::String;
            std::string str;
            bool boolean = false;
            std::int64_t integer = 0;
        };
        std::vector<Entry> entries_;
    };

    // ── 生效值 ──────────────────────────────────────────────────────────────────
    // 这三个才是调用方真正要的：把原始键值解析成一个保证合法的配置值。

    /** 存着的编码格式，缺失或非法时返回 kDefaultCodec。 */
    [[nodiscard]] auto resolve_codec(const RawSettings &raw) -> std::string;

    /**
 * 存着的输入开关，缺失或非布尔时返回 kDefaultTouchEnabled。
 * 严格判布尔而不是判真值：手改出来的 `"touch_enabled": "false"`
 * 是一句**真值为真**的字符串，宽松转换会把它当成开启 ——
 * 用户以为关掉了，实际每一下触摸都还在往机器上送。
 */
    [[nodiscard]] auto resolve_touch_enabled(const RawSettings &raw) -> bool;

    /**
 * 「延迟高时自动降帧」。严格判布尔，理由同 touch_enabled：手改出来的
 * `"adapt_fps": "true"` 不能因为宽松读取被当成开启 —— 这个开关会实际
 * 改变画面节奏，静默打开比没打开更让人困惑。
 */
    [[nodiscard]] auto resolve_adapt_fps(const RawSettings &raw) -> bool;

    /**
 * 存着的帧率，缺失或不在 kValidFps 内时返回 kDefaultFps。
 * 只接受整数：`"fps": 0` 或 `"fps": "90"` 都不能变成一条编码器跑不动的管线。
 * 这里的"整数"判定是 double 的整值性 —— parson 内部所有数字都是 double，
 * 超出 2^53 的整数会失真，但帧率不会那么大。
 */
    [[nodiscard]] auto resolve_fps(const RawSettings &raw) -> int;

}  // namespace tethrlink::settings
