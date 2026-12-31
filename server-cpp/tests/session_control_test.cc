// 会话控制调度器自测：输入线程非阻塞投递、FIFO 顺序、异常隔离、flush 收尾。
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

#include "core/session_control.hh"

namespace
{

    using tethrlink::core::SessionControl;

    int failures = 0;

    void check(bool cond, const char *what)
    {
        std::printf("  %s %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ++failures;
    }

}  // namespace

auto main() -> int
{
    std::printf("== session_control_test (%s) ==\n",
#ifdef TETHRLINK_HAVE_BOOST_ASIO
                "Boost.Asio awaitable"
#else
                "SerialWorker fallback"
#endif
    );

    SessionControl control("session-control-test");
    const auto caller = std::this_thread::get_id();
    std::vector<int> order;
    bool finished = false;
    bool ran_off_caller = false;

    control.post([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        order.push_back(1);
        finished = true;
        ran_off_caller = std::this_thread::get_id() != caller;
    });
    // 前一个任务抛异常，后面的任务仍要按 FIFO 继续执行。
    control.post([] { throw std::runtime_error("control task failed"); });
    for (int i = 2; i <= 4; ++i)
        control.post([&, i] { order.push_back(i); });

    control.flush();
    check(finished, "flush() 会等到已提交任务全部结束");
    check(ran_off_caller, "任务在独立工作线程执行");
    check(order == std::vector<int>({1, 2, 3, 4}), "严格 FIFO，异常不阻断后续任务");

    control.post([&] { order.push_back(5); });
    control.flush();
    check(order == std::vector<int>({1, 2, 3, 4, 5}), "flush 后可以继续投递并保持顺序");

    if (failures == 0)
        std::printf("全部通过\n");
    else
        std::printf("失败 %d 项\n", failures);
    return failures == 0 ? 0 : 1;
}
