#include "core/local_hotkey.hh"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace tethrlink::core
{

    auto parse_input_event(std::span<const std::uint8_t> bytes) -> std::optional<InputEvent>
    {
        if (bytes.size() < kInputEventSize)
            return std::nullopt;
        InputEvent out;
        /**
     * timeval 占前 16 字节（本机 64 位 time_t + suseconds_t），跳过。
     * 用 memcpy 逐字段取，避免对未对齐缓冲做 reinterpret_cast。
     */
        std::memcpy(&out.type, bytes.data() + 16, sizeof(out.type));
        std::memcpy(&out.code, bytes.data() + 18, sizeof(out.code));
        std::memcpy(&out.value, bytes.data() + 20, sizeof(out.value));
        return out;
    }

    auto has_escape_press(std::span<const std::uint8_t> data) -> bool
    {
        std::size_t off = 0;
        while (off + kInputEventSize <= data.size())
        {
            const auto ev = parse_input_event(data.subspan(off, kInputEventSize));
            if (ev && ev->type == kEvKey && ev->code == kKeyEscape && ev->value == kKeyPressed)
                return true;
            off += kInputEventSize;
        }
        return false;
    }

    // ── 监听循环 ────────────────────────────────────────────────────────────────

    class LocalHotkey::Impl
    {
    public:
        explicit Impl(HotkeyIo io) : io_(std::move(io)) {}

        ~Impl() { stop(); }

        auto start() -> bool
        {
            if (running_.load())
                return true;
            // 先枚举一遍设备：一个都没有就直接返回 false ——
            // 这样调用方能提示用户去配 udev 规则。
            if (!io_.enumerate)
                return false;
            const auto paths = io_.enumerate();
            if (paths.empty())
                return false;
            running_.store(true);
            thread_ = std::thread{[this] { run(); }};
            return true;
        }

        auto stop() noexcept -> void
        {
            stopping_.store(true);
            if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
                thread_.join();
            running_.store(false);
        }

    private:
        auto run() -> void
        {
            // 定期重扫：键盘可能热插拔，10 秒一次足够。
            constexpr auto kRescanInterval = std::chrono::seconds(10);

            auto next_rescan = std::chrono::steady_clock::now();
            while (!stopping_.load() && !(io_.stopping && io_.stopping()))
            {
                if (std::chrono::steady_clock::now() >= next_rescan)
                {
                    rescan();
                    next_rescan = std::chrono::steady_clock::now() + kRescanInterval;
                }
                if (fds_.empty())
                {
                    std::this_thread::sleep_for(std::chrono::seconds(5));
                    continue;
                }
                if (!io_.read)
                    break;
                auto data = io_.read();
                if (!data.empty() && has_escape_press(data))
                {
                    // 回调出错不能掀掉监听：它是外部代码，判断错了也不该让
                    // 本机 Esc 从此失效。
                    if (io_.on_escape && !io_.on_escape())
                        break;
                }
            }
            close_all();
        }

        auto close_all() noexcept -> void
        {
            if (!io_.close)
            {
                fds_.clear();
                return;
            }
            for (const int fd : fds_)
                io_.close(fd);
            fds_.clear();
        }

        auto rescan() noexcept -> void
        {
            close_all();
            if (!io_.enumerate || !io_.open)
                return;
            for (const auto &path : io_.enumerate())
            {
                const int fd = io_.open(path);
                if (fd >= 0)
                    fds_.push_back(fd);
            }
        }

        HotkeyIo io_;
        std::vector<int> fds_;
        std::thread thread_;
        std::atomic<bool> running_{false};
        std::atomic<bool> stopping_{false};
    };

    LocalHotkey::LocalHotkey(HotkeyIo io) : impl_(std::make_unique<Impl>(std::move(io))) {}

    LocalHotkey::~LocalHotkey() = default;

    auto LocalHotkey::start() -> bool
    {
        return impl_->start();
    }

    auto LocalHotkey::stop() noexcept -> void
    {
        impl_->stop();
    }

}  // namespace tethrlink::core
