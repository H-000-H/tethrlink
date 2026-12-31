#pragma once

// 会话控制调度器：
// - 找到 Boost.Asio（>=1.80）时使用正宗的 C++20 awaitable 协程（co_spawn +
//   co_await + co_return），由 Asio 的单线程 strand 按 FIFO 串行恢复；不再手写
//   coroutine_handle/promise_type 之类的底层协程框架。
//   C++ 标准库本身只有 <coroutine> 底层机制（以及同步的 std::generator），
//   没有异步 Task / 调度器运行时，因此需要 Asio 这样的成熟运行时来承载
//   async awaitable。
// - 找不到 Boost.Asio 的平台（例如未安装 Boost 的 Windows 环境）保留同样
//   接口的 std::jthread 串行队列回退，保证行为一致。
//
// 目的：会话里的声音路由/隐私屏/电源等阻塞控制调用从输入读取线程挪走，
// 输入线程只投递任务立即返回；后台按提交流水顺序执行，析构/退出 flush()
// 等全部任务完成后才恢复会话状态。

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <string>
#include <utility>

#include "core/serial_worker.hh"

#ifdef TETHRLINK_HAVE_BOOST_ASIO
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#endif

namespace tethrlink::core
{

#ifdef TETHRLINK_HAVE_BOOST_ASIO

    class SessionControl
    {
    public:
        explicit SessionControl(std::string name = "tethrlink-session-control")
            : name_(std::move(name)),
              pool_(1),
              strand_(boost::asio::make_strand(pool_.get_executor()))
        {
        }

        ~SessionControl()
        {
            // 先等已提交的控制协程全部结束，再停线程池，避免任务访问已析构的会话。
            flush();
            stopping_ = true;
            pool_.join();
        }

        SessionControl(const SessionControl &) = delete;
        auto operator=(const SessionControl &) -> SessionControl & = delete;
        SessionControl(SessionControl &&) = delete;
        auto operator=(SessionControl &&) -> SessionControl & = delete;

        auto post(std::function<void()> fn) -> void
        {
            if (!fn || stopping_)
                return;
            // co_spawn 只调度到 strand 工作线程，调用方（输入线程）立即返回；
            // 同一 strand 上按投递顺序 FIFO 恢复，保证音效/隐私/电源顺序。
            boost::asio::co_spawn(
                strand_,
                run_job(name_, std::move(fn)),
                boost::asio::detached);
        }

        /** 等待调用前已提交的任务全部执行完（不能在工作线程内部调用）。 */
        auto flush() -> void
        {
            if (stopping_)
                return;
            auto done = std::make_shared<std::promise<void>>();
            auto future = done->get_future();
            boost::asio::post(strand_, [done = std::move(done)] { done->set_value(); });
            future.wait();
        }

        [[nodiscard]] auto name() const noexcept -> const std::string & { return name_; }

    private:
        // 真正的工作协程：co_await 子协程，co_return 结束；异常在协程内兜住，
        // 单个任务失败不会终止 strand 或影响后续控制操作。
        static auto run_blocking(std::function<void()> fn) -> boost::asio::awaitable<void>
        {
            fn();
            co_return;
        }

        static auto run_job(std::string name, std::function<void()> fn) -> boost::asio::awaitable<void>
        {
            try
            {
                co_await run_blocking(std::move(fn));
            }
            catch (const std::exception &e)
            {
                std::fprintf(stderr, "[session-control:%s] 任务异常: %s\n", name.c_str(), e.what());
            }
            catch (...)
            {
                std::fprintf(stderr, "[session-control:%s] 任务异常（未知）\n", name.c_str());
            }
            co_return;
        }

        std::string name_;
        boost::asio::thread_pool pool_;
        boost::asio::strand<boost::asio::thread_pool::executor_type> strand_;
        std::atomic<bool> stopping_{false};
    };

#else

    class SessionControl
    {
    public:
        explicit SessionControl(std::string name = "tethrlink-session-control")
            : worker_(std::move(name))
        {
        }

        auto post(std::function<void()> fn) -> void { worker_.post(std::move(fn)); }
        auto flush() -> void { worker_.flush(); }
        [[nodiscard]] auto name() const noexcept -> const std::string & { return worker_.name(); }

    private:
        SerialWorker worker_;
    };

#endif

}  // namespace tethrlink::core
