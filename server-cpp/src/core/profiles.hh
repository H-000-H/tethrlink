#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tethrlink::profiles
{

    inline constexpr std::string_view kAppDir = "tethrlink";
    inline constexpr std::string_view kFilename = "profiles.json";

    /**
 * 缓存位置。优先级：
 * 1. $SNAP_USER_COMMON —— Snap 沙箱里宿主的真实 cache 目录不可写
 * 2. $XDG_CACHE_HOME
 * 3. ~/.cache
 */
    [[nodiscard]] auto profile_path() -> std::string;

    /**
 * 一份"任意 JSON 对象"的轻量包装，用于 record。
 * 缓存里存的东西（编码器名、位率、设备尺寸）不归本模块解释 ——
 * 调用方存进去什么、取出来就是什么。做成通用对象而不是结构体，
 * 是为了让加字段不必改缓存格式版本。
 */
    class Record
    {
    public:
        Record();
        ~Record();
        Record(const Record &);
        Record &operator=(const Record &);
        Record(Record &&) noexcept;
        Record &operator=(Record &&) noexcept;

        [[nodiscard]] static auto parse(std::string_view json_text) -> Record;

        [[nodiscard]] auto get_string(std::string_view key) const -> std::optional<std::string>;
        [[nodiscard]] auto get_number(std::string_view key) const -> std::optional<double>;
        [[nodiscard]] auto get_bool(std::string_view key) const -> std::optional<bool>;

        void set_string(std::string_view key, std::string_view value);
        void set_int(std::string_view key, std::int64_t value);
        void set_bool(std::string_view key, bool value);

        [[nodiscard]] auto empty() const -> bool;
        [[nodiscard]] auto to_json() const -> std::string;

    private:
        struct Impl;
        explicit Record(std::shared_ptr<Impl> impl);

        std::shared_ptr<Impl> impl_;
    };

    class ProfileStore
    {
    public:
        /**
     * `path` 为空表示用 profile_path()。允许注入是为了让测试写临时目录，
     * 不去碰用户真实的 ~/.cache —— 测一次就清掉用户探了两秒的编码器缓存，
     * 下次启动白等一遍，这种"测试副作用"没人会去查。
     */
        explicit ProfileStore(std::string path = {});

        ProfileStore(const ProfileStore &) = delete;
        ProfileStore &operator=(const ProfileStore &) = delete;

        /** 读盘。**从不失败**：文件不存在/损坏/顶级不是 object 都保持空状态。 */
        void load();

        /**
     * 写盘。失败返回 false（只读目录、磁盘满）。缓存的契约：
     * 写不进去只是下次启动慢一点，绝不能让调用方崩。
     */
        [[nodiscard]] auto save() const -> bool;

        /**
     * ── 编码器记录 ──────────────────────────────────────────────────────────
     * 只在指纹**完全相同**时返回缓存。驱动或插件变了就失效 ——
     * "这个编码器能用"是关于硬件和驱动的断言，不是关于本程序的断言。
     * 空指纹永远不匹配：那是"还不知道本机装的是什么"，拿来当 key 会让
     * 所有机器共用一条记录。
     */
        [[nodiscard]] auto get_encoder(std::string_view fingerprint) const -> std::optional<Record>;
        void set_encoder(std::string_view fingerprint, const Record &record);

        // ── 设备记录 ────────────────────────────────────────────────────────────

        [[nodiscard]] auto get_device(std::string_view device_id) const -> std::optional<Record>;
        void set_device(std::string_view device_id, const Record &record);

        /** 已知的全部设备 id。诊断用（"这个客户端以前连过"）。 */
        [[nodiscard]] auto device_ids() const -> std::vector<std::string>;

        /**
     * 缓存里记录的那份 GStreamer 指纹。
     * 存在的唯一目的是**把"没有缓存"和"缓存已失效"区分开**：两者在
     * `get_encoder()` 里都是 nullopt，但前者是正常首跑（静默重新探测即可），
     * 后者说明环境变过（装了/卸了插件），值得在日志里说一句 —— 否则
     * "缓存命中但选了本机没装的元素"这类问题，从日志里一个字都看不出来。
     */
        [[nodiscard]] auto encoder_fingerprint() const -> const std::string &
        {
            return encoder_fingerprint_;
        }

        [[nodiscard]] auto path() const -> const std::string & { return path_; }

    private:
        std::string path_;

        // 缓存内容原样保留为 JSON 文本 —— 本模块不解释字段，
        // 于是"以后加字段"不需要任何迁移代码，也不会在保存时丢掉不认识的键。
        // 设备用 vector 而不是 map：parson 的 names[] 是插入序，读出来什么顺序
        // 就写回什么顺序，用户手翻 profiles.json 时看到的顺序不会自己变。
        std::string encoder_fingerprint_;
        std::string encoder_record_json_;
        // 是否有 encoder 记录。
        // 不能用 `encoder_record_json_.empty()` 代替：store 是短命的
        // （每次选择都新造一个 load，只在自己选中时 save 一次），那种写法会让
        // 没选中编码器的那一刻把 `"encoder": {"fingerprint":"…","record":null}`
        // 写进文件，下一次读回来就成了"指纹对得上、记录却是空的"。
        bool has_encoder_record_ = false;
        std::vector<std::pair<std::string, std::string>> devices_;
    };

}  // namespace tethrlink::profiles
