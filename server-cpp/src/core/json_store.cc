#include "core/json_store.hh"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

// parson 是 C 头文件，且它自己在 `extern "C"` 里；这里不额外包 extern "C"。
#include "parson.h"

namespace tethrlink::json
{

    namespace
    {

        /**
 * parson 有两处全局可变设置，且**明确不是线程安全的**：
 * - 数字序列化格式（默认 `%1.17g`，会把 90 写成 `90.0`）
 * - 斜杠转义
 * 只在第一次用到时设一次。用 function-local static 而不是全局对象，
 * 避免静态初始化顺序问题；C++11 起局部静态的初始化是线程安全的。
 * 设完就不再改，因此后续并发读 parson 不受影响。
 */
        void configure_parson_once()
        {
            static const bool once = [] {
                // `%.17g`：整数值不带小数点（90 而非 90.0），非整数保留足够精度。
                // 必须换掉默认值 —— 写成 `90.0` 的话回读时按浮点解析，而
                // `fps` 要求整数值，于是静默回退成默认值，界面上看不出任何异常。
                json_set_float_serialization_format("%.17g");
                // 不转义斜杠：路径类配置值（plugin path、设备名）写出来更可读，
                // 且 JSON 规范里 `/` 本来就不需要转义。
                json_set_escape_slashes(0);
                return true;
            }();
            static_cast<void>(once);
        }

        /**
 * 把 std::string_view 转成 parson 要的 NUL 结尾 C 串。
 * 输入来自文件内容，可能含内嵌 NUL —— parson 会在那里截断，
 * parson 的行为是"截断"而不是报错。所以先检查。
 */
        auto has_embedded_nul(std::string_view s) -> bool
        {
            return s.find('\0') != std::string_view::npos;
        }

    }  // namespace

    void ValueDeleter::operator()(json_value_t *v) const noexcept
    {
        if (v != nullptr)
            json_value_free(v);
    }

    auto parse(std::string_view text) -> Value
    {
        configure_parson_once();
        if (text.empty() || has_embedded_nul(text))
            return {};
        /**
     * parson 要求以 NUL 结尾；string_view 不保证，复制一份。
     * 配置文件只有几百字节，这次复制比维护一个"保证 NUL 结尾"的不变式便宜。
     */
        std::string owned(text);
        return Value{json_parse_string_with_comments(owned.c_str())};
    }

    auto has(const json_object_t *obj, std::string_view key) -> bool
    {
        if (obj == nullptr)
            return false;
        const std::string k(key);
        return json_object_has_value(obj, k.c_str()) == 1;
    }

    auto get_object(const json_object_t *obj, std::string_view key) -> json_object_t *
    {
        if (obj == nullptr)
            return nullptr;
        const std::string k(key);
        /**
     * get_object 在"不存在"和"存在但不是 object"两种情况下都返回 nullptr，
     * 这正是我们要的：两种情况下调用方的"没有这个字段"分支都成立。
     */
        return json_object_get_object(obj, k.c_str());
    }

    auto get_number(const json_object_t *obj, std::string_view key) -> std::optional<double>
    {
        if (obj == nullptr)
            return std::nullopt;
        const std::string k(key);
        const JSON_Value *v = json_object_get_value(obj, k.c_str());
        if (json_value_get_type(v) != JSONNumber)
            return std::nullopt;
        return json_value_get_number(v);
    }

    auto get_bool(const json_object_t *obj, std::string_view key) -> std::optional<bool>
    {
        if (obj == nullptr)
            return std::nullopt;
        const std::string k(key);
        const JSON_Value *v = json_object_get_value(obj, k.c_str());
        /**
     * 显式判类型，不用 json_object_get_boolean 的 -1 哨兵：
     * -1 是 int，与 false(0) 只差一个值，容易在后续比较里被误当成"假"。
     */
        if (json_value_get_type(v) != JSONBoolean)
            return std::nullopt;
        return json_value_get_boolean(v) != 0;
    }

    auto get_string(const json_object_t *obj, std::string_view key) -> std::optional<std::string>
    {
        if (obj == nullptr)
            return std::nullopt;
        const std::string k(key);
        const JSON_Value *v = json_object_get_value(obj, k.c_str());
        if (json_value_get_type(v) != JSONString)
            return std::nullopt;
        /** 用带长度的版本：parson 的字符串允许内嵌 NUL，`c_str()` 会截断。 */
        return std::string(json_value_get_string(v), json_value_get_string_len(v));
    }

    auto keys(const json_object_t *obj) -> std::vector<std::string>
    {
        std::vector<std::string> out;
        if (obj == nullptr)
            return out;
        const std::size_t n = json_object_get_count(obj);
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            const char *name = json_object_get_name(obj, i);
            if (name != nullptr)
                out.emplace_back(name);
        }
        return out;
    }

    namespace
    {

        /** parson 返回的字符串由它自己 malloc，必须用 json_free_serialized_string 释放。 */
        auto take_serialized(char *raw) -> std::string
        {
            if (raw == nullptr)
                return {};
            std::string out(raw);
            json_free_serialized_string(raw);
            return out;
        }

    }  // namespace

    auto serialize(const json_value_t *v) -> std::string
    {
        configure_parson_once();
        if (v == nullptr)
            return {};
        // parson 的序列化接口不收 const，但它确实不修改树；用 C++ 风格转换
        // 以保持 -Wold-style-cast 干净。JSON_Value 与 json_value_t 是同一个类型
        // 在 C / C++ 两侧的两个名字。
        auto *mutable_v = const_cast<JSON_Value *>(v);
        return take_serialized(json_serialize_to_string(mutable_v));
    }

    auto serialize_pretty(const json_value_t *v) -> std::string
    {
        configure_parson_once();
        if (v == nullptr)
            return {};
        auto *mutable_v = const_cast<JSON_Value *>(v);
        return take_serialized(json_serialize_to_string_pretty(mutable_v));
    }

    void append_quoted(std::string &out, std::string_view s)
    {
        out.push_back('"');
        for (const char ch : s)
        {
            const auto c = static_cast<unsigned char>(ch);
            switch (ch)
            {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20)
                {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0F]);
                }
                else
                {
                    out.push_back(ch);
                }
                break;
            }
        }
        out.push_back('"');
    }

    auto reindent(std::string_view json_text, std::string_view indent) -> std::string
    {
        if (json_text.find('\n') == std::string_view::npos)
            return std::string(json_text);
        std::string out;
        out.reserve(json_text.size() + 16);
        std::size_t start = 0;
        bool first_line = true;
        while (start <= json_text.size())
        {
            const std::size_t nl = json_text.find('\n', start);
            const std::size_t end = (nl == std::string_view::npos) ? json_text.size() : nl;
            if (!first_line)
            {
                out.push_back('\n');
                out.append(indent);
            }
            first_line = false;
            out.append(json_text.substr(start, end - start));
            if (nl == std::string_view::npos)
                break;
            start = nl + 1;
        }
        return out;
    }

}  // namespace tethrlink::json
