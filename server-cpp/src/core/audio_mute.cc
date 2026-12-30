#include "core/audio_mute.hh"

#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <parson.h>

namespace tethrlink::core
{
    namespace
    {

        [[nodiscard]] auto contains(std::string_view hay, std::string_view needle) noexcept -> bool
        {
            return hay.find(needle) != std::string_view::npos;
        }

        /** 按 '\t' 切出第一个字段（pactl `list short` 的输出）。 */
        [[nodiscard]] auto first_tab_field(std::string_view line) -> std::string_view
        {
            const auto pos = line.find('\t');
            return pos == std::string_view::npos ? line : line.substr(0, pos);
        }

        [[nodiscard]] auto is_digits(std::string_view s) noexcept -> bool
        {
            if (s.empty())
                return false;
            for (const char c : s)
                if (c < '0' || c > '9')
                    return false;
            return true;
        }

    }  // namespace

    auto pactl_muted(std::string_view out) noexcept -> bool
    {
        return contains(out, "yes");
    }

    auto wpctl_muted(std::string_view out) noexcept -> bool
    {
        return contains(out, "MUTED");
    }

    auto pactl_volume_is_zero(std::string_view out) noexcept -> bool
    {
        /** 两个模式缺一不可，理由见头文件。 */
        return contains(out, "/   0%") || contains(out, " 0% ");
    }

    auto find_null_sink_id(std::string_view listing) -> std::optional<std::string>
    {
        std::size_t pos = 0;
        while (pos < listing.size())
        {
            auto end = listing.find('\n', pos);
            if (end == std::string_view::npos)
                end = listing.size();
            auto line = listing.substr(pos, end - pos);
            // 去掉行尾 \r，pactl 在终端里偶尔会带。
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            if (contains(line, kNullSinkName))
                return std::string(first_tab_field(line));
            pos = end + 1;
        }
        return std::nullopt;
    }

    auto count_null_sinks(std::string_view listing) noexcept -> std::size_t
    {
        std::size_t count = 0;
        std::size_t pos = 0;
        while (pos < listing.size())
        {
            auto end = listing.find('\n', pos);
            if (end == std::string_view::npos)
                end = listing.size();
            const auto line = listing.substr(pos, end - pos);
            if (contains(line, kNullSinkName))
                ++count;
            pos = end + 1;
        }
        return count;
    }

    auto first_real_sink_id(std::string_view listing) -> std::optional<std::string>
    {
        std::size_t pos = 0;
        while (pos < listing.size())
        {
            auto end = listing.find('\n', pos);
            if (end == std::string_view::npos)
                end = listing.size();
            auto line = listing.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            if (!line.empty() && !contains(line, kNullSinkName))
                return std::string(first_tab_field(line));
            pos = end + 1;
        }
        return std::nullopt;
    }

    auto extract_wpctl_id(std::string_view inspect) -> std::optional<std::string>
    {
        // 取 `id:` 之后的第一段连续数字。
        const auto at = inspect.find("id:");
        if (at == std::string_view::npos)
            return std::nullopt;
        std::size_t i = at + 3;
        while (i < inspect.size() && std::isspace(static_cast<unsigned char>(inspect[i])) != 0)
            ++i;
        const std::size_t begin = i;
        while (i < inspect.size() && inspect[i] >= '0' && inspect[i] <= '9')
            ++i;
        if (i == begin)
            return std::nullopt;
        return std::string(inspect.substr(begin, i - begin));
    }

    auto first_numeric_token(std::string_view out) -> std::optional<std::string>
    {
        // 先把单双引号换成空格再切分，所以 `42`、`"42"`、`'42'` 都会被取成 42。
        std::string normalized;
        normalized.reserve(out.size());
        for (const char c : out)
            normalized.push_back((c == '\'' || c == '"') ? ' ' : c);

        std::size_t pos = 0;
        while (pos < normalized.size())
        {
            while (pos < normalized.size()
                   && std::isspace(static_cast<unsigned char>(normalized[pos])) != 0)
            {
                ++pos;
            }
            const std::size_t begin = pos;
            while (pos < normalized.size()
                   && std::isspace(static_cast<unsigned char>(normalized[pos])) == 0)
            {
                ++pos;
            }
            if (begin < pos)
            {
                const auto token = std::string_view(normalized).substr(begin, pos - begin);
                if (is_digits(token))
                    return std::string(token);
            }
        }
        return std::nullopt;
    }

    auto parse_mute_enabled(std::string_view json_text) -> bool
    {
        // parson 按 NUL 结尾解析，string_view 切片末尾不保证有 \0，先拷贝成 std::string。
        const std::string text(json_text);
        JSON_Value *root = json_parse_string(text.c_str());
        if (root == nullptr)
            return true;  // 解析失败 → 保持默认（开）
        JSON_Object *obj = json_value_get_object(root);
        if (obj == nullptr)
        {
            json_value_free(root);
            return true;
        }
        const JSON_Value *v = json_object_get_value(obj, "mute_host");
        bool out = true;
        if (v != nullptr)
        {
            // 取值语义：JSON false → 关，字符串 "false" → **开**（非空即真），
            // 数字 0 → 关。这是配置里最常见的三种写法，必须一起处理。
            switch (json_value_get_type(v))
            {
            case JSONBoolean: out = json_value_get_boolean(v) != 0; break;
            case JSONNumber: out = json_value_get_number(v) != 0.0; break;
            case JSONString: {
                const char *s = json_value_get_string(v);
                out = s != nullptr && *s != '\0';
                break;
            }
            case JSONNull: out = false; break;
            default:
                out = true;  // dict / array 非空 → True
                break;
            }
        }
        json_value_free(root);
        return out;
    }

    auto parse_route_mode(std::string_view json_text) -> int
    {
        const std::string text(json_text);
        JSON_Value *root = json_parse_string(text.c_str());
        if (root == nullptr)
            return kAudioRoutePhoneOnly;
        JSON_Object *obj = json_value_get_object(root);
        int out = kAudioRoutePhoneOnly;
        if (obj != nullptr)
        {
            const JSON_Value *v = json_object_get_value(obj, "audio_route");
            if (v != nullptr)
            {
                // 数字和**数字字符串**都要认（`{"audio_route": "0"}` 是常见写法）：
                // int(0) → 0、int("0") → 0、int("1") → 1、int(2) → 2
                // 只处理 JSONNumber 会让 `{"audio_route": "0"}` 错判成
                // PHONE_ONLY（默认值碰巧是 1，掩盖了 bug）。
                double n = 0.0;
                bool have = false;
                if (json_value_get_type(v) == JSONNumber)
                {
                    n = json_value_get_number(v);
                    have = true;
                }
                else if (json_value_get_type(v) == JSONString)
                {
                    const char *s = json_value_get_string(v);
                    if (s != nullptr)
                    {
                        double parsed = 0.0;
                        const char *end = s + std::strlen(s);
                        const auto [ptr, ec] = std::from_chars(s, end, parsed);
                        if (ec == std::errc{} && ptr == end)
                        {
                            n = parsed;
                            have = true;
                        }
                        // 非数字串（"abc"）→ 当作没写，保持默认值。
                    }
                }
                if (have)
                {
                    // 任何非零值（含负数、小数）都归一到 PHONE_ONLY ——
                    // 只有显式的 0 才是"两边都出声"。
                    out = (n != 0.0) ? kAudioRoutePhoneOnly : kAudioRouteBoth;
                }
            }
        }
        json_value_free(root);
        return out;
    }

    // ── 执行层 ─────────────────────────────────────────────────────────────────

    namespace
    {

        /**
 * 单引号包裹。所有参数都是本文件里的常量，这里只是防御性写法 ——
 * 一旦哪天有人把 sink 名做成可配置的，也不会变成注入点。
 */
        [[nodiscard]] auto shell_quote(std::string_view s) -> std::string
        {
            std::string out = "'";
            for (const char c : s)
                if (c == '\'')
                    out += "'\\''";
                else
                    out += c;
            out += "'";
            return out;
        }

        /**
 * 跑一条命令收 stdout。非零退出返回 nullopt。
 * 统一套 `timeout 1.5s`：pactl 正常是几十毫秒，但 PipeWire 在设备热插拔
 * 时会把 D-Bus 调用挂住。这里跑在**会话建立/收尾**路径上，一旦挂住就是
 * 整个连接卡死，比放弃这一次切换糟得多（Python 版同样是 1.2 秒上限）。
 */
        [[nodiscard]] auto run_capture(const std::string &cmd) -> std::optional<std::string>
        {
            FILE *fp = ::popen(cmd.c_str(), "r");
            if (fp == nullptr)
                return std::nullopt;
            std::string out;
            char buf[512];
            while (std::fgets(buf, sizeof buf, fp) != nullptr)
                out += buf;
            const int rc = ::pclose(fp);
            if (rc != 0)
                return std::nullopt;
            while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
                out.pop_back();
            return out;
        }

    }  // namespace

    auto make_audio_io() -> AudioMuteIo
    {
        AudioMuteIo io;
        io.has_tool = [](std::string_view tool) {
            return run_capture("command -v " + shell_quote(tool) + " >/dev/null 2>&1").has_value();
        };
        io.run = [](const std::vector<std::string> &argv) -> std::optional<std::string> {
            if (argv.empty())
                return std::nullopt;
            std::string cmd = "timeout 1.5s";
            for (const auto &arg : argv)
            {
                cmd += ' ';
                cmd += shell_quote(arg);
            }
            cmd += " 2>/dev/null";
            return run_capture(cmd);
        };
        return io;
    }

    AudioRouter::AudioRouter(AudioMuteIo io) : io_(std::move(io)) {}

    auto AudioRouter::create_null_sink() -> bool
    {
        if (!io_.run)
        {
            last_error_ = "没有命令执行器";
            return false;
        }
        const std::string sink_name{kNullSinkName};

        /** 记录连接前的默认输出 —— 断开时要切回去。必须**在**改默认输出之前取。 */
        if (prev_default_.empty())
        {
            if (const auto cur = io_.run({"pactl", "get-default-sink"});
                cur.has_value() && !cur->empty())
            {
                prev_default_ = *cur;
            }
        }

        const auto listing = io_.run({"pactl", "list", "short", "sinks"}).value_or("");

        /**
     * 已经存在就复用。重复 load 会建出两张同名 sink：播放流进 A、采集读 B，
     * 结果永远是静音，而 `pactl list` 里看起来一切正常。
     */
        if (find_null_sink_id(listing).has_value())
        {
            if (module_id_.empty())
                module_id_ = "existing";
            (void)io_.run({"pactl", "set-default-sink", sink_name});
            (void)io_.run({"pactl", "set-sink-mute", sink_name, "0"});
            return true;
        }

        const auto mod =
            io_.run({"pactl", "load-module", "module-null-sink", "sink_name=" + sink_name,
                     "sink_properties=device.description="
                     "TethRLink_Remote"});
        if (!mod.has_value() || mod->empty())
        {
            last_error_ = "load-module module-null-sink 失败（缺 pactl / pulseaudio-utils？）";
            return false;
        }
        module_id_ = *mod;

        // 新版 module-null-sink 建出来默认 **MUTED / 音量 0**，不解除的话
        // monitor 采到的全是 0 —— 症状是「电脑不响，手机也没声音」，比
        // 「电脑还在响」更难查。
        (void)io_.run({"pactl", "set-sink-mute", sink_name, "0"});
        // 音量只在**确实是 0** 时才拉起来：无条件设 100% 会盖掉用户自己
        // 按音量键调好的值，每次重连都把平板音量顶到最大。
        const auto vol = io_.run({"pactl", "get-sink-volume", sink_name}).value_or("");
        if (pactl_volume_is_zero(vol))
            (void)io_.run({"pactl", "set-sink-volume", sink_name, "100%"});
        (void)io_.run({"pactl", "set-default-sink", sink_name});
        return true;
    }

    auto AudioRouter::destroy_null_sink() noexcept -> void
    {
        if (!io_.run)
            return;
        const std::string sink_name{kNullSinkName};

        // 先把默认输出切回真实声卡。删掉当前默认设备会让系统**没有输出**，
        // 用户看到的是「设备都在、就是一点声音没有」。
        std::string restore_to = prev_default_;
        if (restore_to.empty() || restore_to == sink_name)
        {
            const auto listing = io_.run({"pactl", "list", "short", "sinks"}).value_or("");
            restore_to = first_real_sink_id(listing).value_or("");
        }
        if (!restore_to.empty())
            (void)io_.run({"pactl", "set-default-sink", restore_to});

        // 必须走 `unload-module`：pactl 返回的是**模块号**，拿它去
        // `pw-cli destroy` 需要的是全局对象 id，传错只会静默失败 ——
        // 表现为「退出后虚拟声卡还在」，下次再建一张，同名 sink 越叠越多。
        const auto mods = io_.run({"pactl", "list", "short", "modules"}).value_or("");
        std::string module_to_unload;
        std::size_t start = 0;
        while (start <= mods.size())
        {
            const auto nl = mods.find('\n', start);
            const auto line =
                mods.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
            if (line.find("null-sink") != std::string::npos
                && line.find(sink_name) != std::string::npos)
            {
                const auto tab = line.find('\t');
                module_to_unload = line.substr(0, tab);
                break;
            }
            if (nl == std::string::npos)
                break;
            start = nl + 1;
        }
        if (!module_to_unload.empty())
            (void)io_.run({"pactl", "unload-module", module_to_unload});
        module_id_.clear();
        prev_default_.clear();
    }

    auto AudioRouter::apply(int mode) -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        mode_ = (mode == kAudioRouteBoth) ? kAudioRouteBoth : kAudioRoutePhoneOnly;
        if (mode_ == kAudioRoutePhoneOnly)
        {
            if (create_null_sink())
            {
                last_error_.clear();
                return true;
            }
            return false;
        }
        destroy_null_sink();
        last_error_.clear();
        return true;
    }

    auto AudioRouter::restore() noexcept -> void
    {
        /**
     * 什么都没建过就**一次 pactl 都不要跑**。
     * restore 有两个调用点（显式收尾 + Guard 兜底），不早退的话每条连接
     * 都要多跑三四条命令；pactl 每条都可能卡到 1.5 秒超时，收尾时间直接
     * 翻倍，而下一个连接就卡在会话锁上等。
     */
        std::lock_guard<std::mutex> lock(mu_);
        if (module_id_.empty() && prev_default_.empty())
            return;
        destroy_null_sink();
        module_id_.clear();
        prev_default_.clear();
    }

    auto AudioRouter::capture_target() const -> std::string
    {
        std::lock_guard<std::mutex> lock(mu_);
        return !module_id_.empty() ? std::string(kNullSinkName) : std::string{};
    }

    auto AudioRouter::sweep_orphan() noexcept -> void
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!io_.run)
            return;
        const auto listing = io_.run({"pactl", "list", "short", "sinks"}).value_or("");
        if (find_null_sink_id(listing) == std::nullopt)
            return;
        /**
     * 有残留：默认输出可能还停在虚拟声卡上（用户会以为整机没声音）。
     * 走同一条销毁路径，prev_default_ 为空时自动退回首张真实声卡。
     */
        destroy_null_sink();
    }

}  // namespace tethrlink::core
