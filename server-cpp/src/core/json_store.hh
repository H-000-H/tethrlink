#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
struct json_value_t;
struct json_object_t;
}

namespace tethrlink::json
{

    struct ValueDeleter
    {
        void operator()(json_value_t *v) const noexcept;
    };

    /** 一棵 JSON 树的拥有者。不可拷贝（树是独占的），可以移动。 */
    using Value = std::unique_ptr<json_value_t, ValueDeleter>;

    /**
 * 从字符串解析。解析失败返回空指针 —— 调用方一律当作"这份文件读不了"
 * 并回退到默认值，不做部分解析。
 * 用 `_with_comments` 变体：parson 的严格模式会拒绝带 `//` 的文件，
 * 而用户手改 settings.json 时加注释是常事；宽松一点不会改变合法 JSON 的
 * 解析结果，只是把"手改坏了"从"整份配置作废"降级成"照常读"。
 */
    [[nodiscard]] auto parse(std::string_view text) -> Value;

    // ── 对象取数 ────────────────────────────────────────────────────────────────
    // 这几个都不做类型强转：类型不符一律返回"没有"。
    // 必须严格，不能退化成"真值判断"：`"touch_enabled": "false"` 是一个
    // 非空字符串，真值为真 —— 宽松转换会把用户手改的"关掉"读成"开启"，
    // 而远程控制开不开恰恰是这个项目里最不能误判的一类配置。

    [[nodiscard]] auto has(const json_object_t *obj, std::string_view key) -> bool;

    /** 子对象。存在但不是 object（比如是数组或字符串）时返回空。 */
    [[nodiscard]] auto get_object(const json_object_t *obj, std::string_view key)
        -> json_object_t *;

    /**
 * 数字。存在但不是 number 时返回 nullopt。
 * 注意 parson 内部用 double 存所有数字，超出 2^53 的整数会失真 ——
 * 配置里出现的都是 fps/width 这类小整数，不做额外的精度兜底。
 */
    [[nodiscard]] auto get_number(const json_object_t *obj, std::string_view key)
        -> std::optional<double>;

    /**
 * 布尔。存在但不是 boolean 时返回 nullopt。
 * 不能退化成"真值判断"：字符串 `"false"` 的真值为真。
 */
    [[nodiscard]] auto get_bool(const json_object_t *obj, std::string_view key)
        -> std::optional<bool>;

    /** 字符串。存在但不是 string 时返回 nullopt。 */
    [[nodiscard]] auto get_string(const json_object_t *obj, std::string_view key)
        -> std::optional<std::string>;

    /**
 * 键的插入顺序。parson 用哈希表存对象，遍历顺序不保证；
 * 需要"原样保留用户文件里的键"的场合（比如 settings 的 raw dict）得自己
 * 另外记一份顺序。这个函数返回遍历可见的那份顺序，只用于序列化。
 */
    [[nodiscard]] auto keys(const json_object_t *obj) -> std::vector<std::string>;

    // ── 序列化 ──────────────────────────────────────────────────────────────────

    /** 紧凑输出（无空白）。 */
    [[nodiscard]] auto serialize(const json_value_t *v) -> std::string;

    /** 带缩进输出。用于落盘，让人手改得动。 */
    [[nodiscard]] auto serialize_pretty(const json_value_t *v) -> std::string;

    // ── 手写 JSON 的小工具 ──────────────────────────────────────────────────────
    // 写配置时（settings / profiles）只有一两层键值，走 parson 建树再序列化
    // 要多写几十行，还会碰到 parson 的全局格式设置（那是进程级可变状态，
    // 为了让 fps 写成 `90` 而不是 `90.0` 就得动它）。这两个函数足够拼出
    // 合法 JSON，且不碰任何全局状态。

    /**
 * 追加一个 JSON 字符串字面量（含两侧引号）。
 * 转义按 RFC 8259：`"` `\` 和 U+0000–U+001F 必须转义，其余原样输出 ——
 * 含非 ASCII。配置文件允许 UTF-8，把中文设备名转成 \uXXXX 只会让
 * 用户手改时看不懂。
 */
    void append_quoted(std::string &out, std::string_view s);

    /**
 * 把一段**多行** JSON 文本的每一行重新缩进到 `indent`，用于把一段
 * 子对象嵌进更外层的结构里。单行输入原样返回。
 */
    [[nodiscard]] auto reindent(std::string_view json_text, std::string_view indent) -> std::string;

}  // namespace tethrlink::json
