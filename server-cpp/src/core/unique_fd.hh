#pragma once

#include <unistd.h>

#include <utility>

namespace tethrlink
{

    /**
     * 独占所有权的文件描述符。
     *
     * 项目里 fd 原来是裸 `int` + 手工 `close()`：早退、异常、多分支路径上
     * 漏一个就是泄漏。泄漏攒到 1024 之后 `socket()` 开始返回 EMFILE，
     * 现场表现是"忽然连不上了"，而日志里只有一句 socket 失败 —— 看不出
     * 是谁泄的。这类问题用工具查（/proc/<pid>/fd 数增长）能定位，但根治
     * 只能靠所有权明确。
     *
     * 只做移动、不做拷贝：fd 是唯一资源，拷一份就是两个所有者。
     */
    class UniqueFd
    {
    public:
        UniqueFd() noexcept = default;
        explicit UniqueFd(int fd) noexcept : fd_(fd) {}

        ~UniqueFd() { reset(); }

        UniqueFd(const UniqueFd &) = delete;
        auto operator=(const UniqueFd &) -> UniqueFd & = delete;

        UniqueFd(UniqueFd &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

        auto operator=(UniqueFd &&other) noexcept -> UniqueFd &
        {
            if (this != &other)
                reset(std::exchange(other.fd_, -1));
            return *this;
        }

        [[nodiscard]] auto get() const noexcept -> int { return fd_; }

        [[nodiscard]] auto valid() const noexcept -> bool { return fd_ >= 0; }

        explicit operator bool() const noexcept { return valid(); }

        /**
         * 交出所有权，不关闭。
         *
         * 用在两处：传给 `posix_spawn` 的子进程（关闭权归子进程），
         * 以及交给别的所有者的成员变量。
         */
        [[nodiscard]] auto release() noexcept -> int { return std::exchange(fd_, -1); }

        /** 接管新 fd，旧的先关掉。传 -1 表示只关闭不接管。 */
        void reset(int fd = -1) noexcept
        {
            if (fd_ >= 0)
                (void)::close(fd_);
            fd_ = fd;
        }

    private:
        int fd_ = -1;
    };

}  // namespace tethrlink
