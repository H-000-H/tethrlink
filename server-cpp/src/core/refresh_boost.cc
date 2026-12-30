#include "core/refresh_boost.hh"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

namespace tethrlink::core
{
    namespace
    {

        /** 去掉首尾空白。adb 的 stdout 常带 \n。 */
        [[nodiscard]] auto trim(std::string_view s) noexcept -> std::string_view
        {
            const auto is_space = [](char c) noexcept {
                return std::isspace(static_cast<unsigned char>(c)) != 0;
            };
            while (!s.empty() && is_space(s.front()))
                s.remove_prefix(1);
            while (!s.empty() && is_space(s.back()))
                s.remove_suffix(1);
            return s;
        }

    }  // namespace

    auto parse_refresh_value(std::string_view text) -> std::optional<double>
    {
        const auto s = trim(text);
        if (s.empty())
            return std::nullopt;
        double value = 0.0;
        const char *first = s.data();
        const char *last = s.data() + s.size();
        const auto [end, ec] = std::from_chars(first, last, value);
        if (ec != std::errc{} || end != last)
        {
            // end != last：像 "120hz" 这种带尾巴的也算"读不懂" ——
            // 不能把前缀数字当成答案，否则 120 后面的单位会被静默忽略。
            return std::nullopt;
        }
        return value;
    }

    auto should_release_refresh(std::string_view current) -> bool
    {
        const auto v = parse_refresh_value(current);
        return v && std::abs(*v - static_cast<double>(kRefreshTargetHz)) < 0.01;
    }

    namespace
    {

        /**
 * 跑一条 adb 子命令。统一套 timeout：adbd 重连时 adb 会一直挂着，
 * 而这两处都跑在会话建立/收尾路径上，挂住就是整条连接卡死。
 */
        [[nodiscard]] auto run_adb(const std::string &args, bool want_stdout)
            -> std::optional<std::string>
        {
            std::string cmd = "timeout 1.2s adb " + args;
            cmd += want_stdout ? " 2>/dev/null" : " >/dev/null 2>&1";
            FILE *fp = ::popen(cmd.c_str(), "r");
            if (fp == nullptr)
                return std::nullopt;
            std::string out;
            if (want_stdout)
            {
                char buf[256];
                while (std::fgets(buf, sizeof buf, fp) != nullptr)
                    out += buf;
                while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
                    out.pop_back();
            }
            const int rc = ::pclose(fp);
            if (rc != 0)
                return std::nullopt;
            return out;
        }

    }  // namespace

    auto make_refresh_io() -> RefreshIo
    {
        RefreshIo io;
        io.enabled = [] {
            const char *v = std::getenv(kDisableEnv.data());
            return !(v != nullptr && std::strcmp(v, "1") == 0);
        };
        io.run = [](std::string_view args) {
            // 写命令不需要输出，但也要等它跑完才知道成败。
            return run_adb(std::string(args), false).has_value();
        };
        io.current = [] {
            return run_adb("shell settings get system " + std::string(kMinRefreshKey), true)
                .value_or("");
        };
        return io;
    }

    auto RefreshBoost::boost_on() -> bool
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (boosted_)
            return true;
        /** 每次调用都过一遍 enabled()，它负责检查 TETHRLINK_NO_ADB_REFRESH。 */
        if (!io_.enabled || !io_.enabled() || !io_.run)
            return false;
        const std::string args = "shell settings put system " + std::string(kMinRefreshKey) + " "
                               + std::to_string(kRefreshTargetHz);
        if (io_.run(args))
        {
            boosted_ = true;
            return true;
        }
        return false;
    }

    auto RefreshBoost::boost_off() -> bool
    {
        /**
     * 不依赖 boosted_：服务端可能在 boost 期间重启。
     * 永远以"当前实际值"为准。
     */
        std::lock_guard<std::mutex> lock(mu_);
        if (!io_.enabled || !io_.enabled() || !io_.run || !io_.current)
        {
            boosted_ = false;
            return false;
        }
        const auto cur = io_.current();
        if (should_release_refresh(cur))
        {
            const std::string args = "shell settings delete system " + std::string(kMinRefreshKey);
            if (io_.run(args))
            {
                boosted_ = false;
                return true;
            }
        }
        boosted_ = false;
        return false;
    }

}  // namespace tethrlink::core
