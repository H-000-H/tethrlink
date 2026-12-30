#pragma once

#include <mutex>
#include <print>
#include <utility>

namespace tethrlink
{
    namespace detail
    {
        inline std::mutex stderr_print_mu;
    }

    // libstdc++ 的 std::println(FILE*) 内部走 _IO_write_ptr / putc_unlocked，不加 FILE 锁。
    // 多线程同时 std::println(stderr, ...) 会数据竞争并写坏 stderr 缓冲状态，统一串行化。
    template <typename... Args>
    inline void println_stderr(std::format_string<Args...> fmt, Args &&...args)
    {
        std::lock_guard<std::mutex> lock(detail::stderr_print_mu);
        std::println(stderr, fmt, std::forward<Args>(args)...);
    }
}
