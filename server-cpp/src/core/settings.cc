#include "core/settings.hh"

#include <cmath>
#include <string>
#include <utility>

#include "core/fs_util.hh"
#include "core/json_store.hh"

// RawSettings::Impl 里存的是 `json_object_t*`，所以这里需要完整声明。
// 头文件里没有它 —— 整个 pimpl 的存在意义就是别让 GUI/headless
// 为了 include settings.hpp 而连 parson 一起拖进来。
#include "parson.h"

namespace tethrlink::settings
{

    namespace
    {

        // JSON 字符串转义与多行重缩进都在 json_store 里 —— settings 和 profiles
        // 都要写 JSON，这些工具不该各写一份。

    }  // namespace

    struct RawSettings::Impl
    {
        // 空对象时 tree 为空，所有取数都返回"没有"。
        std::shared_ptr<json::Value> tree;
        json_object_t *object = nullptr;
    };

    RawSettings::RawSettings() : impl_(std::make_shared<Impl>()) {}

    RawSettings::RawSettings(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

    RawSettings::~RawSettings() = default;
    RawSettings::RawSettings(const RawSettings &) = default;
    RawSettings &RawSettings::operator=(const RawSettings &) = default;
    RawSettings::RawSettings(RawSettings &&) noexcept = default;
    RawSettings &RawSettings::operator=(RawSettings &&) noexcept = default;

    auto RawSettings::load_from(std::string_view path) -> RawSettings
    {
        auto impl = std::make_shared<Impl>();
        // 文件不存在是**正常路径**（全新安装），不是错误 ——
        // 与"存在但读不了"一样，都退化成空对象。
        auto text = fs::read_file(path);
        if (!text)
            return RawSettings(impl);
        auto tree = std::make_shared<json::Value>(json::parse(*text));
        if (!*tree)
        {
            // 解析失败：坏 JSON / 截断 / 编码错。整份当空，
            // 由 resolve_* 逐字段回退默认值。
            return RawSettings(impl);
        }
        // 顶级必须是 object：数组 / 标量 / null 都当作"读不出配置"，
        // 逐字段回退默认值，而不是整份作废后报错。
        json_object_t *obj = json_value_get_object(tree->get());
        if (obj == nullptr)
            return RawSettings(impl);
        impl->tree = std::move(tree);
        impl->object = obj;
        return RawSettings(impl);
    }

    auto RawSettings::load() -> RawSettings
    {
        return load_from(settings_path());
    }

    auto RawSettings::contains(std::string_view key) const -> bool
    {
        return json::has(impl_->object, key);
    }

    auto RawSettings::get_string(std::string_view key) const -> std::optional<std::string>
    {
        return json::get_string(impl_->object, key);
    }

    auto RawSettings::get_bool(std::string_view key) const -> std::optional<bool>
    {
        return json::get_bool(impl_->object, key);
    }

    auto RawSettings::get_number(std::string_view key) const -> std::optional<double>
    {
        return json::get_number(impl_->object, key);
    }

    auto RawSettings::get_object(std::string_view key) const -> RawSettings
    {
        auto impl = std::make_shared<Impl>();
        json_object_t *child = json::get_object(impl_->object, key);
        if (child == nullptr)
            return RawSettings(impl);
        // 子对象与父共用同一棵树：父被释放时子跟着失效，这是对的 ——
        // 没人应该持有一个脱离了整份文件的子树。
        impl->tree = impl_->tree;
        impl->object = child;
        return RawSettings(impl);
    }

    auto RawSettings::keys() const -> std::vector<std::string>
    {
        return json::keys(impl_->object);
    }

    auto RawSettings::empty() const -> bool
    {
        return impl_->object == nullptr;
    }

    // ── 写 ──────────────────────────────────────────────────────────────────────

    void SettingsWriter::set_string(std::string_view key, std::string_view value)
    {
        entries_.push_back(
            Entry{std::string(key), Entry::Kind::String, std::string(value), false, 0});
    }

    void SettingsWriter::set_bool(std::string_view key, bool value)
    {
        entries_.push_back(Entry{std::string(key), Entry::Kind::Bool, {}, value, 0});
    }

    void SettingsWriter::set_int(std::string_view key, std::int64_t value)
    {
        entries_.push_back(Entry{std::string(key), Entry::Kind::Int, {}, false, value});
    }

    auto SettingsWriter::write_to(std::string_view path) const -> bool
    {
        // 先读旧文件，**保留不归我们管的键**。
        // 原来这里是"把自己的几条键拼成一份新文件、整份覆盖"。settings.json
        // 里除了本进程写的 codec/fps/touch_enabled 之外，还有别的来源：
        // Python 后端的 `audio_route` / `mute_host`，以及以后任何新字段。
        // 整份覆盖的后果是：用户在界面上改一次帧率，声音路由设置就消失了
        // —— 表现为"设好的『只给手机』自己变回去了"。
        // 用 parson 建树再序列化：多一层间接，但换来的是"改我认识的键、
        // 别人的键原样留着"，这在两套后端共用一个配置文件时是必须的。
        const std::string file{path};
        JSON_Value *root = json_parse_file(file.c_str());
        JSON_Object *obj = root != nullptr ? json_value_get_object(root) : nullptr;
        if (obj == nullptr)
        {
            if (root != nullptr)
                json_value_free(root);
            root = json_value_init_object();
            obj = root != nullptr ? json_value_get_object(root) : nullptr;
        }
        if (obj == nullptr)
        {
            if (root != nullptr)
                json_value_free(root);
            return false;
        }

        for (const auto &e : entries_)
        {
            switch (e.kind)
            {
            case Entry::Kind::String:
                (void)json_object_set_string(obj, e.key.c_str(), e.str.c_str());
                break;
            case Entry::Kind::Bool:
                (void)json_object_set_boolean(obj, e.key.c_str(), e.boolean);
                break;
            case Entry::Kind::Int:
                (void)json_object_set_number(obj, e.key.c_str(), static_cast<double>(e.integer));
                break;
            }
        }

        char *text = json_serialize_to_string_pretty(root);
        json_value_free(root);
        if (text == nullptr)
            return false;
        std::string out{text};
        json_free_serialized_string(text);
        out += "\n";  // 人读友好；也避免某些编辑器显示"文件末尾无换行"
        return fs::write_file_atomic(path, out);
    }

    auto SettingsWriter::write() const -> bool
    {
        return write_to(settings_path());
    }

    // ── 生效值 ──────────────────────────────────────────────────────────────────

    auto settings_path() -> std::string
    {
        return fs::join(fs::join(fs::config_home(), kAppDir), kFilename);
    }

    auto resolve_codec(const RawSettings &raw) -> std::string
    {
        const auto stored = raw.get_string("codec");
        if (!stored)
            return std::string(kDefaultCodec);
        for (const auto valid : kValidCodecs)
            if (*stored == valid)
                return *stored;
        return std::string(kDefaultCodec);
    }

    auto resolve_touch_enabled(const RawSettings &raw) -> bool
    {
        /** 第一优先：真正的 JSON 布尔。 */
        if (const auto b = raw.get_bool("touch_enabled"); b.has_value())
            return *b;

        /**
     * 第二优先：字符串形态 `"true"` / `"false"`。
     * 默认值是 true 之后，这一条**不能省**。
     * 用户手改 JSON 时把 false 写成带引号的 "false" 是很常见的笔误；
     * 以前默认 false，读不出来正好也是 false —— "看起来生效了"。
     * 现在默认 true，读不出来就是**开启**，用户以为关掉了、实际每一下
     * 触摸都还在往机器上送。远程控制开不开是这个项目里最不能误判的
     * 配置，所以这里按字面值认，而不是一律回退默认。
     * 只认这两个词。其它字符串（"no" / "off" / 乱码）仍然回退默认 ——
     * 猜一个近似值比明确回退更容易让人误判。
     */
        if (const auto s = raw.get_string("touch_enabled"); s.has_value())
        {
            if (*s == "true")
                return true;
            if (*s == "false")
                return false;
        }

        return kDefaultTouchEnabled;
    }

    auto resolve_adapt_fps(const RawSettings &raw) -> bool
    {
        if (const auto b = raw.get_bool("adapt_fps"); b.has_value())
            return *b;
        /**
     * 字符串形态只认字面 true/false；其它（"yes"/乱码）回退默认，
     * 沿用 touch_enabled 的做法：猜近似值比明确回退更容易让人误判。
     */
        if (const auto s = raw.get_string("adapt_fps"); s.has_value())
        {
            if (*s == "true")
                return true;
            if (*s == "false")
                return false;
        }
        return kDefaultAdaptFps;
    }

    auto resolve_fps(const RawSettings &raw) -> int
    {
        const auto stored = raw.get_number("fps");
        if (!stored)
            return kDefaultFps;
        // 必须是整数值：90.5 这种不该被静默取整成一档奇怪的帧率
        // （编码器只认整数帧率，取整会让界面上显示的值和实际跑的值不一致）。
        const double v = *stored;
        if (!std::isfinite(v) || v != std::trunc(v))
            return kDefaultFps;
        /** 范围先卡住，再做 int 转换 —— 直接强转一个 1e300 是未定义行为。 */
        if (v < static_cast<double>(kValidFps.front()) || v > static_cast<double>(kValidFps.back()))
            return kDefaultFps;
        const int as_int = static_cast<int>(v);
        for (const auto valid : kValidFps)
            if (as_int == valid)
                return as_int;
        return kDefaultFps;
    }

}  // namespace tethrlink::settings
