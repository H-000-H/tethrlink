#pragma once

// 基于 C++20 标准库的串行后台工作队列：std::jthread + std::mutex +
// std::condition_variable + std::deque<std::function<void()>>。
//
// C++ 标准库的 <coroutine> 只提供底层协程句柄与 awaitable 机制，没有现成的
// Task / Executor 运行时；项目也没有引入第三方协程库。这里不再手写协程框架，
// 直接用标准线程/同步原语实现同样的并发目标：
// 会话里阻塞的控制类副作用（声音路由、隐私屏、电源指令）从输入线程挪到
// 独立串行工作线程，输入线程 post() 立即返回，后台按 FIFO 执行，析构/退出时
// flush() + join 保证顺序和对象生命周期。

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace tethrlink::core
{

    class SerialWorker
    {
    public:
        explicit SerialWorker(std::string name = "tethrlink-worker")
            : name_(std::move(name)),
              worker_([this](std::stop_token st) { run(std::move(st)); })
        {
        }

        ~SerialWorker()
        {
            // 析构时先跑完已提交任务，避免业务对象先析构而任务捕获的 this 悬空。
            flush();
            {
                std::lock_guard<std::mutex> lock(mu_);
                stopping_ = true;
            }
            worker_.request_stop();
            cv_.notify_all();
        }

        SerialWorker(const SerialWorker &) = delete;
        auto operator=(const SerialWorker &) -> SerialWorker & = delete;
        SerialWorker(SerialWorker &&) = delete;
        auto operator=(SerialWorker &&) -> SerialWorker & = delete;

        auto post(std::function<void()> fn) -> void
        {
            if (!fn)
                return;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopping_)
                    return;
                jobs_.push_back(std::move(fn));
                ++posted_;
            }
            cv_.notify_one();
        }

        /** 等待调用前已提交的任务全部执行完（不能在工作线程内部调用）。 */
        auto flush() -> void
        {
            std::uint64_t target = 0;
            {
                std::lock_guard<std::mutex> lock(mu_);
                target = posted_;
            }
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [&] { return completed_ >= target; });
        }

        [[nodiscard]] auto pending() const noexcept -> std::size_t
        {
            std::lock_guard<std::mutex> lock(mu_);
            return jobs_.size();
        }

        [[nodiscard]] auto name() const noexcept -> const std::string & { return name_; }

    private:
        auto run(std::stop_token st) -> void
        {
            for (;;)
            {
                std::function<void()> fn;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    cv_.wait(lock, [&] { return st.stop_requested() || !jobs_.empty(); });
                    if (jobs_.empty())
                        return;
                    fn = std::move(jobs_.front());
                    jobs_.pop_front();
                }

                try
                {
                    fn();
                }
                catch (const std::exception &e)
                {
                    // 控制任务失败不能拖垮整个工作线程；继续执行后续任务。
                    std::fprintf(stderr, "[worker:%s] 任务异常: %s\n", name_.c_str(), e.what());
                }
                catch (...)
                {
                    std::fprintf(stderr, "[worker:%s] 任务异常（未知）\n", name_.c_str());
                }

                {
                    std::lock_guard<std::mutex> lock(mu_);
                    ++completed_;
                }
                cv_.notify_all();
            }
        }

        std::string name_;
        mutable std::mutex mu_;
        std::condition_variable cv_;
        std::deque<std::function<void()>> jobs_;
        bool stopping_ = false;
        std::uint64_t posted_ = 0;
        std::uint64_t completed_ = 0;
        std::jthread worker_;
    };

}  // namespace tethrlink::core
