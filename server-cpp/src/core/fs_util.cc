#include "core/fs_util.hh"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace tethrlink::fs
{

    namespace
    {

        auto getenv_opt(const char *name) -> std::optional<std::string>
        {
            const char *raw = std::getenv(name);
            /**
     * XDG 规范：变量存在但为空等同于未设置。不能直接拿空串去拼路径 ——
     * 那会得到相对路径，落在当前工作目录里。
     */
            if (raw == nullptr || raw[0] == '\0')
                return std::nullopt;
            return std::string(raw);
        }

        /** mkdir -p。已存在（包括已存在的目录）算成功。 */
        auto make_dirs(std::string_view path) -> bool
        {
            if (path.empty())
                return false;
            // 逐段累加并 mkdir。之所以不先 split 再 join：绝对路径开头的 '/' 会在
            // split 后丢失，导致相对路径建到当前工作目录里。
            std::string current;
            std::size_t i = 0;
            while (i < path.size())
            {
                std::size_t end = path.find('/', i);
                if (end == std::string_view::npos)
                    end = path.size();
                if (end > i)
                {
                    if (!current.empty() && current.back() != '/')
                        current.push_back('/');
                    current.append(path.substr(i, end - i));
                    if (::mkdir(current.c_str(), 0755) != 0 && errno != EEXIST)
                        return false;
                }
                else if (i == 0 && path.front() == '/')
                {
                    // 绝对路径的根：`/` 本身不能 mkdir，但要保留在 current 里。
                    current.push_back('/');
                }
                i = end + 1;
            }
            return true;
        }

        auto dir_of(std::string_view path) -> std::string
        {
            const auto slash = path.rfind('/');
            if (slash == std::string_view::npos)
                return ".";
            if (slash == 0)
                return "/";
            return std::string(path.substr(0, slash));
        }

        /**
 * 文件名去扩展名：`settings.json` -> `settings`。
 * 只去掉最后一段扩展名：`a.b.json` → `a.b`。
 */
        auto stem_of(std::string_view path) -> std::string
        {
            const auto slash = path.rfind('/');
            const auto start = (slash == std::string_view::npos) ? 0 : slash + 1;
            const auto filename = path.substr(start);
            const auto dot = filename.rfind('.');
            if (dot == std::string_view::npos || dot == 0)
                return std::string(filename);
            return std::string(filename.substr(0, dot));
        }

    }  // namespace

    auto read_file(std::string_view path) -> std::optional<std::string>
    {
        std::ifstream in(std::string(path), std::ios::binary);
        if (!in)
            return std::nullopt;
        std::string data;
        in.seekg(0, std::ios::end);
        const auto size = in.tellg();
        if (size > 0)
            data.reserve(static_cast<std::size_t>(size));
        in.seekg(0, std::ios::beg);
        // 不用 operator>> / getline：它们会动换行和空白，JSON 里字符串内的
        // 空白是有意义的。istreambuf_iterator 逐字节拷贝，原样保留。
        data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (in.bad())
            return std::nullopt;
        return data;
    }

    auto write_file_atomic(std::string_view path, std::string_view data) -> bool
    {
        const std::string dir = dir_of(path);
        if (!make_dirs(dir))
            return false;

        // 临时文件名带 PID：两个进程同时保存不会互相踩。
        std::string tmp;
        tmp.reserve(path.size() + 24);
        tmp.append(dir);
        if (tmp.back() != '/')
            tmp.push_back('/');
        tmp += stem_of(path);
        tmp += '.';
        tmp += std::to_string(::getpid());
        tmp += ".tmp";

        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            out.flush();
            if (!out)
            {
                // 写到一半失败（磁盘满）必须删掉临时文件，否则会留下垃圾，
                // 而且下次保存时同名临时文件会被覆盖 —— 看起来像成功了。
                out.close();
                ::unlink(tmp.c_str());
                return false;
            }
        }

        if (::rename(tmp.c_str(), std::string(path).c_str()) != 0)
        {
            ::unlink(tmp.c_str());
            return false;
        }
        return true;
    }

    auto home_dir() -> std::string
    {
        if (auto h = getenv_opt("HOME"))
            return *h;
        return "/";
    }

    auto config_home() -> std::string
    {
        if (auto x = getenv_opt("XDG_CONFIG_HOME"))
            return *x;
        return join(home_dir(), ".config");
    }

    auto cache_home() -> std::string
    {
        if (auto x = getenv_opt("XDG_CACHE_HOME"))
            return *x;
        return join(home_dir(), ".cache");
    }

    auto state_home() -> std::string
    {
        if (auto x = getenv_opt("XDG_STATE_HOME"))
            return *x;
        return join(join(home_dir(), ".local"), "state");
    }

    auto snap_user_common() -> std::optional<std::string>
    {
        return getenv_opt("SNAP_USER_COMMON");
    }

    auto join(std::string_view a, std::string_view b) -> std::string
    {
        if (a.empty())
            return std::string(b);
        if (b.empty())
            return std::string(a);
        std::string out(a);
        if (out.back() != '/' && b.front() != '/')
            out.push_back('/');
        else if (out.back() == '/' && b.front() == '/')
            out.pop_back();
        out.append(b);
        return out;
    }

    auto is_file(std::string_view path) -> bool
    {
        struct stat st{};
        if (::stat(std::string(path).c_str(), &st) != 0)
            return false;
        return S_ISREG(st.st_mode);
    }

    auto remove_file(std::string_view path) -> bool
    {
        if (::unlink(std::string(path).c_str()) == 0)
            return true;
        // 本来就不存在 —— 幂等语义下算成功。
        return errno == ENOENT;
    }

}  // namespace tethrlink::fs
