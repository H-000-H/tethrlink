#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace tethrlink::core
{

    /** 受管线程集合。 */
    class ThreadGroup
    {
    public:
        ThreadGroup() = default;
        ~ThreadGroup() { join_all(); }

        ThreadGroup(const ThreadGroup &) = delete;
        auto operator=(const ThreadGroup &) -> ThreadGroup & = delete;
        ThreadGroup(ThreadGroup &&) = delete;
        auto operator=(ThreadGroup &&) -> ThreadGroup & = delete;

        // 启动一个线程并接管其句柄。
        template<typename Fn> auto spawn(Fn &&fn) -> void
        {
            auto done = std::make_shared<std::atomic<bool>>(false);

            // 用一个只存在于线程栈上的守卫在返回/异常时置位 done，
            // 这样 reap() 不必关心 fn 是正常返回还是抛出。
            auto body = [fn = std::forward<Fn>(fn), done]() mutable {
                struct CompletionGuard
                {
                    std::shared_ptr<std::atomic<bool>> flag;
                    ~CompletionGuard() { flag->store(true); }
                } guard{done};
                fn();
            };

            std::lock_guard<std::mutex> lock(mutex_);
            entries_.push_back(Entry{std::thread{std::move(body)}, std::move(done)});
        }

        // 回收已经结束的线程。
        auto reap() -> std::size_t
        {
            std::lock_guard<std::mutex> lock(mutex_);
            std::size_t reaped = 0;
            for (auto it = entries_.begin(); it != entries_.end();)
            {
                if (it->done->load(std::memory_order_acquire))
                {
                    if (it->thread.joinable())
                        it->thread.join();
                    it = entries_.erase(it);
                    ++reaped;
                }
                else
                {
                    ++it;
                }
            }
            return reaped;
        }

        /** / 等待并回收全部线程。 */
        auto join_all() -> void
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &entry : entries_)
                if (entry.thread.joinable())
                    entry.thread.join();
            entries_.clear();
        }

        /** / 仍在运行的线程数（含已完成但尚未回收的）。 */
        [[nodiscard]] auto size() const noexcept -> std::size_t
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return entries_.size();
        }

    private:
        struct Entry
        {
            std::thread thread;
            std::shared_ptr<std::atomic<bool>> done;
        };

        mutable std::mutex mutex_;
        std::vector<Entry> entries_;
    };

}  // namespace tethrlink::core
