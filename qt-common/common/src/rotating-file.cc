#include "rotating-file.hh"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>   // fsync / close：Windows 走 FlushFileBuffers，不需要这个头
#endif

namespace
{
    /// 把时间点拆成本地时间；localtime_r / localtime_s 在两边名字不一样
    bool fill_local(std::tm &out, std::time_t t) noexcept
    {
#if defined(_WIN32)
        return ::localtime_s(&out, &t) == 0;
#else
        return ::localtime_r(&t, &out) != nullptr;
#endif
    }

    /// 每行前缀 "YYYY-MM-DD HH:MM:SS.mmm "。时间点与毫秒用 chrono 取，本地化仍交给
    /// localtime_r —— std::chrono::zoned_time 要从系统 tzdata 建时区，精简系统
    /// 或容器里拿不到会抛异常，打日志这件事不该成为新的崩溃点。
    std::string time_prefix() noexcept
    {
        using namespace std::chrono;

        const auto now = system_clock::now();
        std::tm    local{};
        if (!fill_local(local, system_clock::to_time_t(now)))
            return {};

        const auto ms =
            static_cast<long long>(duration_cast<milliseconds>(now.time_since_epoch()).count() %
                                   1000);

        char      buf[32];
        const int n = std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d.%03lld ",
                                    local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                                    local.tm_hour, local.tm_min, local.tm_sec, ms);
        if (n <= 0)
            return {};
        return std::string(buf, std::min<std::size_t>(static_cast<std::size_t>(n),
                                                      sizeof buf - 1));
    }
}

namespace app::common
{
    namespace fs = std::filesystem;

    RotatingFile::RotatingFile(fs::path path, std::uintmax_t max_bytes)
        : path_(std::move(path)), max_bytes_(max_bytes)
    {
    }

    bool RotatingFile::open()
    {
        if (file_.is_open())
            return true;
        if (path_.empty())
            return false;

        file_.open(path_, std::ios::out | std::ios::app | std::ios::binary);
        if (!file_.is_open())
            return false;

        file_.seekp(0, std::ios::end);
        written_ = static_cast<std::uintmax_t>(file_.tellp());
        write_banner();
        return true;
    }

    void RotatingFile::close()
    {
        if (!file_.is_open())
            return;
        // 没等到换行的残片也照原样写出去，别在关闭时凭空丢内容
        if (!pending_.empty())
        {
            file_.write(pending_.data(), static_cast<std::streamsize>(pending_.size()));
            pending_.clear();
        }
        file_.close();
    }

    bool RotatingFile::is_open() const
    {
        return file_.is_open();
    }

    void RotatingFile::set_path(fs::path path)
    {
        if (file_.is_open())
            file_.close();
        path_ = std::move(path);
        pending_.clear();
        banner_done_ = false; // 换了文件，新的那段要重新记日期
    }

    void RotatingFile::set_limit(std::uintmax_t max_bytes)
    {
        max_bytes_ = max_bytes;
    }

    void RotatingFile::write_banner()
    {
        if (!stamp_ || banner_done_)
            return;
        banner_done_ = true;

        std::string rec = "\n--- ";
        rec += time_prefix();
        rec += "会话开始 ---\n";

        file_.write(rec.data(), static_cast<std::streamsize>(rec.size()));
        if (file_)
            written_ += rec.size();
    }

    bool RotatingFile::trim()
    {
        file_.close();

        std::error_code ec;
        const auto      size = fs::file_size(path_, ec);
        if (ec)
            return open();

        const std::uintmax_t keep = max_bytes_ / 2;
        if (size <= keep)
            return open();

        std::ifstream in(path_, std::ios::binary);
        if (!in)
            return false;

        in.seekg(static_cast<std::streamoff>(size - keep));
        std::string buf((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        in.close();

        const auto pos = buf.find('\n');
        if (pos != std::string::npos)
            buf.erase(0, pos + 1);

        fs::path tmp = path_;
        tmp += ".tmp";

        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
            if (!out)
                return false;
        }

        fs::rename(tmp, path_, ec);
        if (ec)
        {
            std::error_code ignored;
            fs::remove(tmp, ignored);
            return false;
        }

        // 截断之后是新的一段：重新记一行日期，否则横幅跟着旧内容一起被砍掉，
        // 剩下的日志就再也看不出是哪天写的了。
        banner_done_ = false;
        return open();
    }

    bool RotatingFile::write(std::string_view data)
    {
        if (!open())
            return false;

        if (!stamp_)
            return write_raw(data);

        // 按行缓冲：前缀只能加在一行开头。调用方常常先 write("内容") 再
        // write("\n")，逐段加前缀会得到「前缀+内容」和「前缀+换行」两行垃圾。
        // 缓冲到见到 '\n' 才整行落盘，无论调用方怎么切分都不会错位。
        std::size_t pos = 0;
        while (pos < data.size())
        {
            const std::size_t nl = data.find('\n', pos);
            if (nl == std::string_view::npos)
            {
                pending_.append(data.substr(pos)); // 等下一段把这一行补完
                return true;
            }

            pending_.append(data.substr(pos, nl - pos));

            // 先取走再写：write_raw 可能因为超限触发 trim → close，
            // 那时 pending_ 里若还留着这一行，会被 close 当成残片再写一遍。
            std::string line = std::move(pending_);
            pending_.clear();

            if (!write_stamped_line(line))
                return false;

            pos = nl + 1;
        }
        return true;
    }

    bool RotatingFile::write_stamped_line(std::string_view body)
    {
        std::string rec = time_prefix();
        rec.append(body);
        rec.push_back('\n');
        return write_raw(rec);
    }

    bool RotatingFile::write_raw(std::string_view data)
    {
        if (!open())
            return false;
        if (data.empty())
            return true;

        if (max_bytes_ > 0 && written_ + data.size() > max_bytes_)
        {
            if (!trim())
                return false;
        }

        file_.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!file_)
            return false;

        written_ += data.size();
        return true;
    }

    bool RotatingFile::flush()
    {
        if (!file_.is_open())
            return false;

        // 只刷真正写进盘符的字节：pending_ 里是还没写完的行，提前刷出去会让
        // 下一段的前缀跑到半行末尾。
        file_.flush();
        if (!file_)
            return false;

        if (sync_on_write_.load(std::memory_order_relaxed))
            return sync_to_disk();
        return true;
    }

    bool RotatingFile::sync_to_disk()
    {
#if defined(_WIN32)
        HANDLE handle = CreateFileW(path_.wstring().c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return false;

        const BOOL ok = FlushFileBuffers(handle);
        CloseHandle(handle);
        return ok != FALSE;
#else
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0)
            return false;

        const int rc = ::fsync(fd);
        ::close(fd);
        return rc == 0;
#endif
    }
}
