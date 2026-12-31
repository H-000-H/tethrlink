// 标准库串行工作队列自测：FIFO 顺序、异常隔离、flush 收尾、独立工作线程。
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

#include "core/serial_worker.hh"

namespace
{

    using tethrlink::core::SerialWorker;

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
    std::printf("== serial_worker_test ==\n");

    SerialWorker worker("serial-worker-test");
    const auto caller = std::this_thread::get_id();
    std::vector<int> order;
    bool finished = false;
    bool ran_off_caller = false;

    worker.post([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        order.push_back(1);
        finished = true;
        ran_off_caller = std::this_thread::get_id() != caller;
    });
    // 前一个任务抛异常，后面的任务仍要按 FIFO 继续执行。
    worker.post([] { throw std::runtime_error("control task failed"); });
    for (int i = 2; i <= 4; ++i)
        worker.post([&, i] { order.push_back(i); });

    worker.flush();
    check(finished, "flush() 会等到已提交任务全部结束");
    check(ran_off_caller, "SerialWorker 在独立工作线程执行任务");
    check(order == std::vector<int>({1, 2, 3, 4}), "严格 FIFO，异常不阻断后续任务");
    check(worker.pending() == 0, "执行完成后队列为空");

    if (failures == 0)
        std::printf("全部通过\n");
    else
        std::printf("失败 %d 项\n", failures);
    return failures == 0 ? 0 : 1;
}
