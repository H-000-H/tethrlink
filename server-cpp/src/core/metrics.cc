#include "core/metrics.hh"

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace tethrlink::metrics
{

    auto counter_from_name(std::string_view name) noexcept -> pse::Result<Counter, std::string_view>
    {
        /**
     * 线性扫描。9 个元素，比构造哈希表跳转更快，也不需要在静态
     * 初始化期分配内存 —— `frames_encoded` 有可能在全局对象的构造函数里
     * 就被打一次（采集器构造时初始化基线）。
     */
        for (std::size_t i = 0; i < kCounterCount; ++i)
            if (kCounterNames[i] == name)
                return pse::ok(static_cast<Counter>(i));
        return pse::err(name);
    }

    auto StreamMetrics::incr(Counter c, std::int64_t n) -> void
    {
        const auto i = static_cast<std::size_t>(c);
        if (i >= kCounterCount)
            return;  // 枚举越界只可能来自把整数强转成 Counter，直接忽略
        const std::lock_guard lock(mutex_);
        values_[i] += n;
    }

    auto StreamMetrics::incr(std::string_view name, std::int64_t n) -> bool
    {
        const auto c = counter_from_name(name);
        if (!c)
            return false;
        incr(*c, n);
        return true;
    }

    auto StreamMetrics::snapshot() const -> Snapshot
    {
        const std::lock_guard lock(mutex_);
        return values_;
    }

    void StreamMetrics::reset() noexcept
    {
        const std::lock_guard lock(mutex_);
        values_.fill(0);
    }

    auto StreamMetrics::get(Counter c) const noexcept -> std::int64_t
    {
        const auto i = static_cast<std::size_t>(c);
        if (i >= kCounterCount)
            return 0;
        const std::lock_guard lock(mutex_);
        return values_[i];
    }

    auto dump(const StreamMetrics::Snapshot &s) -> std::string
    {
        // 输出格式：`{'a': 1, 'b': 2}` —— 键按字典序、单引号、`': '`、`, ` 分隔。
        // 测试逐字比对这个字符串，所以顺序必须稳定。
        std::vector<std::pair<std::string_view, std::int64_t>> items;
        items.reserve(kCounterCount);
        for (std::size_t i = 0; i < kCounterCount; ++i)
            items.emplace_back(kCounterNames[i], s[i]);
        std::ranges::sort(items, {}, &std::pair<std::string_view, std::int64_t>::first);

        std::string out = "{";
        bool first = true;
        for (const auto &[name, value] : items)
        {
            if (!first)
                out += ", ";
            first = false;
            out += "'";
            out += name;
            out += "': ";
            out += std::to_string(value);
        }
        out += "}";
        return out;
    }

}  // namespace tethrlink::metrics
