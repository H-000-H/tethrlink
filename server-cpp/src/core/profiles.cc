#include "core/profiles.hh"

#include <string>
#include <utility>

#include "core/fs_util.hh"
#include "core/json_store.hh"
#include "parson.h"

namespace tethrlink::profiles
{

    // ── Record ──────────────────────────────────────────────────────────────────

    struct Record::Impl
    {
        json::Value tree;  // 空表示"没有这份记录"
        json_object_t *object = nullptr;
    };

    Record::Record() : impl_(std::make_shared<Impl>()) {}

    Record::Record(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

    Record::~Record() = default;
    Record::Record(const Record &) = default;
    Record &Record::operator=(const Record &) = default;
    Record::Record(Record &&) noexcept = default;
    Record &Record::operator=(Record &&) noexcept = default;

    auto Record::parse(std::string_view json_text) -> Record
    {
        auto impl = std::make_shared<Impl>();
        if (json_text.empty())
            return Record(impl);
        impl->tree = json::parse(json_text);
        if (!impl->tree)
            return Record(impl);
        json_object_t *obj = json_value_get_object(impl->tree.get());
        if (obj == nullptr)
        {
            // 记录不是 object（被手改成了数组或标量）→ 当作没有。
            // 缓存里的东西本来就该被怀疑，重新探一遍比猜它的意图安全。
            return Record(std::make_shared<Impl>());
        }
        impl->object = obj;
        return Record(impl);
    }

    auto Record::get_string(std::string_view key) const -> std::optional<std::string>
    {
        return json::get_string(impl_->object, key);
    }

    auto Record::get_number(std::string_view key) const -> std::optional<double>
    {
        return json::get_number(impl_->object, key);
    }

    auto Record::get_bool(std::string_view key) const -> std::optional<bool>
    {
        return json::get_bool(impl_->object, key);
    }

    namespace
    {

        /**
 * 确保 impl.object 存在。延迟建树：一个 Record 可能是"从空开始累积"的，
 * 构造时不必先造一棵空对象树。
 * 这里收的是「树引用 + 对象指针」而不是 Impl 本身 —— Impl 是 Record 的
 * 私有嵌套类型，自由函数取不到它，但它的两个字段的类型都是公开可用的。
 */
        auto ensure_object(json::Value &tree, json_object_t *&object) -> json_object_t *
        {
            if (object != nullptr)
                return object;
            tree = json::Value{json_value_init_object()};
            object = tree ? json_value_get_object(tree.get()) : nullptr;
            return object;
        }

    }  // namespace

    void Record::set_string(std::string_view key, std::string_view value)
    {
        json_object_t *obj = ensure_object(impl_->tree, impl_->object);
        if (obj == nullptr)
            return;
        /**
     * 用带长度的版本：值里可能有内嵌 NUL（协议里身份串是零填充的定长字段，
     * 取出来再存回去时尾部可能带 NUL）。
     */
        const std::string k(key);
        json_object_set_string_with_len(obj, k.c_str(), value.data(), value.size());
    }

    void Record::set_int(std::string_view key, std::int64_t value)
    {
        json_object_t *obj = ensure_object(impl_->tree, impl_->object);
        if (obj == nullptr)
            return;
        /**
     * parson 只有 double 版本的 set_number。位率、分辨率这类值远小于 2^53，
     * 转成 double 是精确的。
     */
        const std::string k(key);
        json_object_set_number(obj, k.c_str(), static_cast<double>(value));
    }

    void Record::set_bool(std::string_view key, bool value)
    {
        json_object_t *obj = ensure_object(impl_->tree, impl_->object);
        if (obj == nullptr)
            return;
        const std::string k(key);
        json_object_set_boolean(obj, k.c_str(), value ? 1 : 0);
    }

    auto Record::empty() const -> bool
    {
        return impl_->object == nullptr;
    }

    auto Record::to_json() const -> std::string
    {
        if (!impl_->tree)
            return "{}";
        /**
     * 紧凑格式：这份文本主要用于**嵌入**更外层的结构（profiles.json 里
     * encoder.record 和 devices.<id>），由 ProfileStore::save 统一缩进。
     * 单独 pretty 再嵌进去会得到两层互相不对齐的缩进。
     */
        return json::serialize(impl_->tree.get());
    }

    // ── ProfileStore ────────────────────────────────────────────────────────────

    ProfileStore::ProfileStore(std::string path)
        : path_(path.empty() ? profile_path() : std::move(path))
    {
    }

    auto profile_path() -> std::string
    {
        /**
     * Snap 优先：沙箱里宿主机的 ~/.cache 是只读的，不换路径的话每次启动
     * 都探一遍编码器（约两秒），而界面上看不出为什么慢。
     */
        if (auto snap = fs::snap_user_common())
            return fs::join(fs::join(*snap, kAppDir), kFilename);
        return fs::join(fs::join(fs::cache_home(), kAppDir), kFilename);
    }

    void ProfileStore::load()
    {
        encoder_fingerprint_.clear();
        encoder_record_json_.clear();
        devices_.clear();
        // 这份标记必须在每次 load 时归位。
        // ProfileStore 是**短命的**：`select_encoder` 每次新造一个再 load，
        // 而 save 只在"选中了编码器"的那一刻调一次。漏掉这行的话，
        // save 里那句 `if (encoder_record_json_.empty()) out += "{}"`
        // 永远不成立 —— record 空、指纹非空，写出去的是
        // `"encoder": {  "fingerprint": "...",  "record": null }`。
        // 下次 load 读回来 record 空、指纹非空，于是在日志里表现为
        // "指纹对得上但缓存记录被忽略"，且每次都被覆盖，永远修不好。
        has_encoder_record_ = false;

        auto text = fs::read_file(path_);
        if (!text)
            return;  // 没有缓存是正常状态
        json::Value tree = json::parse(*text);
        if (!tree)
            return;  // 坏 JSON → 当没有，下次 save 会覆盖掉
        json_object_t *root = json_value_get_object(tree.get());
        if (root == nullptr)
            return;  // 顶级不是 object

        /** encoder：指纹 + 记录 */
        if (json_object_t *enc = json::get_object(root, "encoder"))
        {
            if (auto fp = json::get_string(enc, "fingerprint"))
                encoder_fingerprint_ = *fp;
            if (json_object_t *rec = json::get_object(enc, "record"))
            {
                // 原样留成文本，避免在本模块解释它的字段
                const JSON_Value *rec_value = json_object_get_wrapping_value(rec);
                encoder_record_json_ = json::serialize(rec_value);
                has_encoder_record_ = true;
            }
        }

        /** devices：按插入序保留 */
        if (json_object_t *devs = json::get_object(root, "devices"))
        {
            for (auto &id : json::keys(devs))
            {
                if (json_object_t *rec = json::get_object(devs, id))
                {
                    const JSON_Value *rec_value = json_object_get_wrapping_value(rec);
                    devices_.emplace_back(std::move(id), json::serialize(rec_value));
                }
                // 不是 object 的设备条目直接丢掉 —— 缓存里不该有它
            }
        }
    }

    auto ProfileStore::save() const -> bool
    {
        // 手工拼顶层对象。只有两层，走 parson 建树再序列化要多写几十行，
        // 而且 parson 的全局格式设置是进程级状态，为写一份缓存去改它不值得。
        // 缩进用 2 空格、pretty 输出：这份文件是给人排查时看的
        // （"这台机器上次认了哪个编码器"），机器读它不介意空白。
        std::string out = "{\n";

        out += "  \"encoder\": ";
        if (!has_encoder_record_)
        {
            out += "{}";
        }
        else
        {
            out += "{\n";
            out += "    \"fingerprint\": ";
            json::append_quoted(out, encoder_fingerprint_);
            out += ",\n";
            out += "    \"record\": ";
            out += json::reindent(encoder_record_json_, "    ");
            out += "\n  }";
        }

        out += ",\n  \"devices\": ";
        if (devices_.empty())
        {
            out += "{}";
        }
        else
        {
            out += "{";
            bool first = true;
            for (const auto &[id, json_text] : devices_)
            {
                if (!first)
                    out += ",";
                first = false;
                out += "\n    ";
                json::append_quoted(out, id);
                out += ": ";
                out += json::reindent(json_text, "    ");
            }
            out += "\n  }";
        }

        out += "\n}";
        return fs::write_file_atomic(path_, out);
    }

    auto ProfileStore::get_encoder(std::string_view fingerprint) const -> std::optional<Record>
    {
        /** 空指纹永不匹配，见头文件注释。 */
        if (fingerprint.empty() || encoder_record_json_.empty())
            return std::nullopt;
        if (encoder_fingerprint_ != fingerprint)
            return std::nullopt;
        return Record::parse(encoder_record_json_);
    }

    void ProfileStore::set_encoder(std::string_view fingerprint, const Record &record)
    {
        encoder_fingerprint_ = std::string(fingerprint);
        encoder_record_json_ = record.to_json();
        has_encoder_record_ = true;
    }

    auto ProfileStore::get_device(std::string_view device_id) const -> std::optional<Record>
    {
        for (const auto &[id, json_text] : devices_)
            if (id == device_id)
                return Record::parse(json_text);
        return std::nullopt;
    }

    void ProfileStore::set_device(std::string_view device_id, const Record &record)
    {
        auto json_text = record.to_json();
        for (auto &[id, existing] : devices_)
        {
            if (id == device_id)
            {
                existing = std::move(json_text);
                return;
            }
        }
        devices_.emplace_back(std::string(device_id), std::move(json_text));
    }

    auto ProfileStore::device_ids() const -> std::vector<std::string>
    {
        std::vector<std::string> out;
        out.reserve(devices_.size());
        for (const auto &[id, unused] : devices_)
        {
            static_cast<void>(unused);
            out.push_back(id);
        }
        return out;
    }

}  // namespace tethrlink::profiles
