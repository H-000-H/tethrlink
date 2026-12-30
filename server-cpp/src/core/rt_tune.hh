#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>

namespace tethrlink::core
{

    /**
 * 将当前热路径线程调至最低定时器合并抖动（timer_slack=1ns）并尽力提权：
 *   - prctl(PR_SET_TIMERSLACK, 1) 非特权可直接生效，避免 poll/condvar 唤醒被推迟 50µs；
 *   - 若进程具备 CAP_SYS_NICE / RLIMIT_RTPRIO，则尝试 SCHED_FIFO(1)；否则尽力调 nice。
 * 全程 best-effort，权限不足时静默降级，不中断主路径。
 */
    inline void tune_realtime_thread(int niceness = -12, bool try_fifo = true) noexcept
    {
        (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
        if (try_fifo)
        {
            struct sched_param sp{};
            sp.sched_priority = 1;
            if (::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &sp) == 0)
                return;
        }
        (void)::setpriority(PRIO_PROCESS, 0, niceness);
    }

    /**
 * 对 TCP 热路径套接字打开极低延迟标志：
 *   TCP_NODELAY + TCP_QUICKACK + SO_PRIORITY + IP_TOS。
 */
    inline void tune_low_latency_tcp(int fd, int priority = 6, int tos = 0x80) noexcept
    {
        if (fd < 0)
            return;
        const int one = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
        // 注意：Linux 的 IP_TOS 会用 rt_tos2priority() 覆盖 sk_priority，必须先设 IP_TOS 再设 SO_PRIORITY。
        (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
        (void)::setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));
    }

    /** Linux 下 TCP_QUICKACK 会在内核回完包后自动重置，在 recv() 后刷新一次即可持续抑制 40ms 延迟确认。 */
    inline void refresh_tcp_quickack(int fd) noexcept
    {
        if (fd < 0)
            return;
        const int one = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
    }

    /**
 * 对 UDP 视频套接字设置内核队列优先级（SO_PRIORITY + IP_TOS）与 NAPI 忙等微秒阈值（SO_BUSY_POLL）。
 */
    inline void tune_low_latency_udp(int fd, int priority = 6, int tos = 0x80,
                                     int busy_poll_us = 50) noexcept
    {
        if (fd < 0)
            return;
        // 先 IP_TOS 后 SO_PRIORITY：防止 IP_TOS 内部的 rt_tos2priority() 把 sk_priority 清回 0。
        (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
        (void)::setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));
        if (busy_poll_us > 0)
            (void)::setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &busy_poll_us, sizeof(busy_poll_us));
    }

}  // namespace tethrlink::core
