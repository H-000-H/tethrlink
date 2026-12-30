#include "net/clipboard_server.hh"

#include "core/safe_print.hh"

#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace tethrlink::aux
{
    namespace
    {
        struct XcbFreeDeleter
        {
            void operator()(void *p) const noexcept { std::free(p); }
        };

        template <typename T>
        using XcbPtr = std::unique_ptr<T, XcbFreeDeleter>;

        /**
 * X11/XFixes 常驻剪贴板后端。
 *
 * 为什么是 X11 而不是 Wayland data-control：
 * · GNOME/mutter 51 不实现 zwlr_data_control_v1，也不实现
 *   ext_data_control_v1；`wl-paste --watch` 直接报 "Watch mode requires
 *   a compositor that supports the data-control protocol"。
 * · Wayland 的 wl_data_device.selection 只发给有键盘焦点的客户端，
 *   本进程无窗口、永远没有焦点。
 * · XWayland（DISPLAY=:0）把 Wayland 剪贴板桥接为 X11 CLIPBOARD，并
 *   实现 XFixes 1.0。因此 XFixesSelectSelectionInput 是本机唯一真正
 *   事件驱动的变更源：Wayland 原生应用或 X11 应用复制文本，XWayland
 *   都会更新 X11 CLIPBOARD 的 owner 并发出 XFixesSelectionNotify。
 *
 * 与旧实现的本质区别：
 * · 一条 xcb_connection_t 常驻整个进程生命周期，read/write/wait_change
 *   全部复用它，零 posix_spawn、零 wl-paste/wl-copy、零定时唤醒。
 * · 所有 xcb 请求只在 driver 线程执行（xcb 连接不是线程安全的），
 *   外部调用通过命令队列 + std::promise 同步等待 driver 的结果。
 * · wait_change 在条件变量上阻塞等待 XFixes 事件，由 shutdown() 显式
 *   唤醒退出，不依赖任何超时或轮询。
 */
        class X11Clipboard
        {
        public:
            X11Clipboard() : conn_(::xcb_connect(nullptr, nullptr))
            {
                if (conn_ == nullptr || ::xcb_connection_has_error(conn_) != 0)
                {
                    init_error_ = io_error("无法连接 X11（DISPLAY 未设置或 Xwayland 不可用）");
                    return;
                }
                const auto *setup = ::xcb_get_setup(conn_);
                auto roots = ::xcb_setup_roots_iterator(setup);
                if (roots.rem == 0)
                {
                    init_error_ = internal("X11 没有 root 窗口");
                    return;
                }
                root_ = roots.data->root;

                const auto *ext = ::xcb_get_extension_data(conn_, &xcb_xfixes_id);
                if (ext == nullptr || !ext->present)
                {
                    init_error_ = internal("X11 不支持 XFixes 扩展");
                    return;
                }
                xfixes_first_event_ = ext->first_event;
                /**
         * 必须协商到 XCB_XFIXES_MAJOR_VERSION（当前 3.0）：实测 XWayland 26.1
         * 在只协商 1.0 时 SelectSelectionInput 会成功，但**从不投递**
         * XFixesSelectionNotify；协商 3.0 后事件立即正常到达。
         */
                auto *version = ::xcb_xfixes_query_version_reply(
                    conn_,
                    ::xcb_xfixes_query_version(conn_, XCB_XFIXES_MAJOR_VERSION,
                                               XCB_XFIXES_MINOR_VERSION),
                    nullptr);
                if (version == nullptr || version->major_version < 1)
                {
                    init_error_ = internal("XFixes 版本查询失败");
                    std::free(version);
                    return;
                }
                std::free(version);

                clipboard_ = intern_atom("CLIPBOARD");
                utf8_string_ = intern_atom("UTF8_STRING");
                text_atom_ = intern_atom("TEXT");
                targets_atom_ = intern_atom("TARGETS");
                incr_atom_ = intern_atom("INCR");
                if (clipboard_ == XCB_ATOM_NONE || utf8_string_ == XCB_ATOM_NONE)
                {
                    init_error_ = internal("X11 缺少 CLIPBOARD / UTF8_STRING atom");
                    return;
                }

                // 在 root 上订阅全局 CLIPBOARD 的 owner 变化 / 窗口销毁 / 客户端断开。
                constexpr std::uint32_t kMask =
                    XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER
                    | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY
                    | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE;
                ::xcb_xfixes_select_selection_input(conn_, root_, clipboard_, kMask);

                property_atom_ = intern_atom("TETHRLINK_CLIPBOARD");
                // 两个不可见 1x1 窗口：owner_win_ 持有我们写入的 CLIPBOARD，
                // requestor_win_ 作为 convert_selection 的接收方读取别人的内容。
                owner_win_ = ::xcb_generate_id(conn_);
                requestor_win_ = ::xcb_generate_id(conn_);
                ::xcb_create_window(conn_, XCB_COPY_FROM_PARENT, owner_win_, root_, 0, 0, 1, 1, 0,
                                    XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, nullptr);
                ::xcb_create_window(conn_, XCB_COPY_FROM_PARENT, requestor_win_, root_, 0, 0, 1, 1,
                                    0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0,
                                    nullptr);
                ::xcb_flush(conn_);

                // 单次 xcb_change_property 能安全塞进的最大字节数（留 1KB 协议余量）。
                // 超过这个长度客户端需要 INCR 分块，这里拒绝而不是让 xcb 连接
                // 因 BadLength 直接断开；kMaxClipboardBytes 默认远低于此上限。
                const auto max_req_words = ::xcb_get_maximum_request_length(conn_);
                max_prop_bytes_ =
                    max_req_words > 256 ? static_cast<std::size_t>(max_req_words - 256) * 4 : 0;

                if (::pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0)
                {
                    init_error_ = io_error(std::string("pipe2 失败: ") + std::strerror(errno));
                    return;
                }
                ready_ = true;
                driver_ = std::thread{[this] { drive(); }};
            }

            X11Clipboard(const X11Clipboard &) = delete;
            auto operator=(const X11Clipboard &) -> X11Clipboard & = delete;

            ~X11Clipboard()
            {
                shutdown();
                if (wake_[0] >= 0)
                {
                    ::close(wake_[0]);
                    ::close(wake_[1]);
                }
                if (conn_ != nullptr)
                    ::xcb_disconnect(conn_);
            }

            [[nodiscard]] auto ready() const noexcept -> bool { return ready_; }
            [[nodiscard]] auto init_error() const noexcept -> const Error & { return init_error_; }

            /** 读一次 CLIPBOARD 的文本内容；空剪贴板 / 非文本返回 nullopt。 */
            [[nodiscard]] auto read() -> Result<std::optional<std::string>>
            {
                if (!ready_)
                    return pse::err(init_error_);
                return submit(
                    [this]() -> Result<std::optional<std::string>> { return read_on_driver(); });
            }

            /** 成为 CLIPBOARD owner，之后由 driver 线程应答 SelectionRequest。 */
            [[nodiscard]] auto write(std::string_view text) -> Status
            {
                if (!ready_)
                    return pse::err(init_error_);
                if (text.size() > max_prop_bytes_)
                    return pse::err(internal("剪贴板文本超过 X11 单次属性长度上限"));
                return submit([this, held = std::string(text)]() mutable -> Status {
                    held_text_ = std::move(held);
                    ::xcb_set_selection_owner(conn_, owner_win_, clipboard_, XCB_CURRENT_TIME);
                    ::xcb_flush(conn_);
                    if (::xcb_connection_has_error(conn_) != 0)
                        return pse::err(io_error("X11 连接断开（写剪贴板）"));
                    return pse::ok();
                });
            }

            /** 阻塞等待下一次 XFixes 变更事件；返回 false 表示已 shutdown。 */
            [[nodiscard]] auto wait_change() -> Result<bool>
            {
                if (!ready_)
                    return pse::err(init_error_);
                std::unique_lock lock(mu_);
                const auto seen = generation_;
                cv_.wait(lock, [&] { return generation_ != seen || stopping_; });
                return pse::ok(!stopping_);
            }

            /** 唤醒所有 wait_change 并终止 driver 线程。 */
            auto shutdown() noexcept -> void
            {
                {
                    std::lock_guard lock(mu_);
                    stopping_ = true;
                    // 必须同时清掉未执行的任务：promise 析构会唤醒 future.get()（抛 broken_promise，
                    // 由 submit 捕获转成错误返回）。否则 drive() 看到 stopping_ 直接退出，
                    // 已入队任务永远留在 tasks_ 里，调用方永久挂死。
                    clear_tasks_locked();
                }
                cv_.notify_all();
                wake();
                if (driver_.joinable() && driver_.get_id() != std::this_thread::get_id())
                    driver_.join();
            }

        private:
            void clear_tasks_locked() noexcept
            {
                // 先 swap 到局部再析构，避免析构 lambda 时仍处于 mu_ 临界区（这里只做 promise 析构，很快）。
                std::deque<std::function<void()>> doomed;
                doomed.swap(tasks_);
                (void)doomed;
            }

            /** 在 driver 线程同步执行 fn，返回其结果（不持有 mu_）。 */
            template<typename F> auto submit(F &&fn) -> decltype(fn())
            {
                using R = decltype(fn());
                auto promise = std::make_shared<std::promise<R>>();
                auto future = promise->get_future();
                {
                    std::lock_guard lock(mu_);
                    if (stopping_)
                        return R(pse::err(internal("剪贴板后端已停止")));
                    // 必须把 promise 所有权 move 进任务 lambda：若 submit 栈上仍保留 shared_ptr，
                    // 清空任务时 promise 不会析构（引用计数不归零），就不会触发 broken_promise 唤醒 future.get()。
                    tasks_.emplace_back(
                        [fn = std::forward<F>(fn),
                         p = std::move(promise)]() mutable { p->set_value(fn()); });
                }
                wake();
                try
                {
                    return future.get();
                }
                catch (const std::future_error &)
                {
                    return R(pse::err(internal("剪贴板后端已停止")));
                }
            }

            auto wake() noexcept -> void
            {
                if (wake_[1] < 0)
                    return;
                const char byte = 1;
                // 队列可能积压，pipe 满时无妨：driver 一旦被唤醒就会清空所有任务。
                (void)::write(wake_[1], &byte, 1);
            }

            auto intern_atom(std::string_view name) -> xcb_atom_t
            {
                auto *reply = ::xcb_intern_atom_reply(
                    conn_,
                    ::xcb_intern_atom(conn_, false, static_cast<std::uint16_t>(name.size()),
                                      name.data()),
                    nullptr);
                if (reply == nullptr)
                    return XCB_ATOM_NONE;
                const auto atom = reply->atom;
                std::free(reply);
                return atom;
            }

            auto drive() noexcept -> void
            {
                const int xcb_fd = ::xcb_get_file_descriptor(conn_);
                while (true)
                {
                    {
                        std::lock_guard lock(mu_);
                        if (stopping_)
                        {
                            clear_tasks_locked();
                            return;
                        }
                    }
                    struct pollfd pfds[2] = {};
                    pfds[0].fd = xcb_fd;
                    pfds[0].events = POLLIN;
                    pfds[1].fd = wake_[0];
                    pfds[1].events = POLLIN;
                    const int pr = ::poll(pfds, 2, -1);  // 事件等待，不是轮询
                    if (pr < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        {
                            std::lock_guard lock(mu_);
                            stopping_ = true;
                            clear_tasks_locked();
                        }
                        cv_.notify_all();
                        return;
                    }
                    if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0
                        || (pfds[1].revents & (POLLERR | POLLNVAL)) != 0)
                    {
                        {
                            std::lock_guard lock(mu_);
                            stopping_ = true;
                            clear_tasks_locked();
                        }
                        cv_.notify_all();
                        return;
                    }
                    if (pfds[1].revents & POLLIN)
                    {
                        char buf[256];
                        while (::read(wake_[0], buf, sizeof(buf)) > 0)
                        {
                        }
                        drain_tasks();
                    }
                    if (pfds[0].revents & POLLIN)
                        drain_xcb();
                }
            }

            auto drain_tasks() -> void
            {
                std::deque<std::function<void()>> batch;
                {
                    std::lock_guard lock(mu_);
                    batch.swap(tasks_);
                }
                for (auto &task : batch)
                {
                    {
                        std::lock_guard lock(mu_);
                        if (stopping_)
                            return;  // batch 剩余任务析构 → broken_promise → 调用方立即收到错误
                    }
                    task();
                }
            }

            /** 分发一条 xcb 事件；select_notify_out 供同步读剪贴板时接收应答。 */
            auto dispatch_event(const xcb_generic_event_t &ev,
                                const xcb_selection_notify_event_t **select_notify_out = nullptr)
                -> void
            {
                const auto type = ev.response_type & ~0x80;
                if (type == XCB_SELECTION_REQUEST)
                {
                    handle_selection_request(
                        *reinterpret_cast<const xcb_selection_request_event_t *>(&ev));
                }
                else if (type == XCB_SELECTION_NOTIFY && select_notify_out != nullptr)
                {
                    *select_notify_out =
                        reinterpret_cast<const xcb_selection_notify_event_t *>(&ev);
                }
                else if (type == xfixes_first_event_ + XCB_XFIXES_SELECTION_NOTIFY)
                {
                    const auto *notify =
                        reinterpret_cast<const xcb_xfixes_selection_notify_event_t *>(&ev);
                    if (notify->selection == clipboard_ && notify->owner != owner_win_)
                    {
                        std::lock_guard lock(mu_);
                        ++generation_;
                        cv_.notify_all();
                    }
                }
            }

            auto drain_xcb() -> void
            {
                while (true)
                {
                    xcb_generic_event_t *raw = ::xcb_poll_for_event(conn_);
                    if (raw == nullptr)
                        break;
                    XcbPtr<xcb_generic_event_t> ev(raw);
                    dispatch_event(*ev);
                }
            }

            /** 从 get_property 的应答里取出 8-bit 文本；INCR 分块暂不支持。 */
            [[nodiscard]] auto text_from_property(const xcb_get_property_reply_t *prop) const
                -> Result<std::optional<std::string>>
            {
                if (prop == nullptr || prop->format != 8 || prop->type == XCB_ATOM_NONE
                    || prop->type == incr_atom_)
                {
                    return pse::ok(std::nullopt);
                }
                const auto *data = static_cast<const char *>(::xcb_get_property_value(prop));
                const auto len = static_cast<std::size_t>(::xcb_get_property_value_length(prop));
                return pse::ok(std::optional<std::string>(std::in_place, data, len));
            }

            /** 快速路径：有些 owner（如 xclip）会预先把文本挂在自己窗口的属性上。 */
            [[nodiscard]] auto read_owner_property(xcb_window_t owner, std::uint32_t long_length)
                -> Result<std::optional<std::string>>
            {
                const std::array<xcb_atom_t, 3> targets{utf8_string_, text_atom_, XCB_ATOM_STRING};
                for (const auto target : targets)
                {
                    if (target == XCB_ATOM_NONE)
                        continue;
                    auto *prop_reply =
                        ::xcb_get_property_reply(conn_,
                                                 ::xcb_get_property(conn_, false, owner, target,
                                                                    XCB_ATOM_ANY, 0, long_length),
                                                 nullptr);
                    XcbPtr<xcb_get_property_reply_t> prop(prop_reply);
                    if (auto text = text_from_property(prop.get()); text.is_ok() && *text)
                        return text;
                }
                return pse::ok(std::nullopt);
            }

            /**
     * 标准 ICCCM 读法：convert_selection -> SelectionNotify -> get_property。
     * XWayland 与多数 GTK/Qt 应用不会把数据预先挂在 owner 窗口上，
     * 只在收到 SelectionRequest 时才填属性，所以必须走这一条。
     *
     * 这里在 driver 线程内 poll(xcb_fd) 等 SelectionNotify，是事件等待而非
     * 轮询；2s 上限只是防止恶意 owner 不应答把 driver 永久挂住（安全阀）。
     */
            [[nodiscard]] auto read_via_convert(std::uint32_t long_length)
                -> Result<std::optional<std::string>>
            {
                if (utf8_string_ == XCB_ATOM_NONE || property_atom_ == XCB_ATOM_NONE)
                    return pse::ok(std::nullopt);
                ::xcb_convert_selection(conn_, requestor_win_, clipboard_, utf8_string_,
                                        property_atom_, XCB_CURRENT_TIME);
                ::xcb_flush(conn_);

                const int xcb_fd = ::xcb_get_file_descriptor(conn_);
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
                while (true)
                {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline)
                        return pse::err(io_error("等待 X11 SelectionNotify 超时"));
                    const int left_ms = static_cast<int>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                            .count());
                    struct pollfd pfd{};
                    pfd.fd = xcb_fd;
                    pfd.events = POLLIN;
                    const int pr = ::poll(&pfd, 1, left_ms);
                    if (pr < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        return pse::err(io_error("等待 X11 剪贴板事件失败"));
                    }
                    if (pr == 0)
                        continue;
                    const xcb_selection_notify_event_t *answer = nullptr;
                    while (true)
                    {
                        xcb_generic_event_t *raw = ::xcb_poll_for_event(conn_);
                        if (raw == nullptr)
                            break;
                        XcbPtr<xcb_generic_event_t> ev(raw);
                        dispatch_event(*ev, &answer);
                        if (answer == nullptr || answer->requestor != requestor_win_
                            || answer->selection != clipboard_)
                        {
                            answer = nullptr;
                            continue;
                        }
                        if (answer->property == XCB_ATOM_NONE)
                            return pse::ok(std::nullopt);
                        auto *prop_reply = ::xcb_get_property_reply(
                            conn_,
                            ::xcb_get_property(conn_, false, requestor_win_, property_atom_,
                                               XCB_ATOM_ANY, 0, long_length),
                            nullptr);
                        XcbPtr<xcb_get_property_reply_t> prop(prop_reply);
                        ::xcb_delete_property(conn_, requestor_win_, property_atom_);
                        ::xcb_flush(conn_);
                        return text_from_property(prop.get());
                    }
                }
            }

            [[nodiscard]] auto read_on_driver() -> Result<std::optional<std::string>>
            {
                if (::xcb_connection_has_error(conn_) != 0)
                    return pse::err(io_error("X11 连接断开（读剪贴板）"));
                auto *owner_reply = ::xcb_get_selection_owner_reply(
                    conn_, ::xcb_get_selection_owner(conn_, clipboard_), nullptr);
                XcbPtr<xcb_get_selection_owner_reply_t> owner(owner_reply);
                if (owner == nullptr)
                    return pse::err(io_error("X11 查询 CLIPBOARD owner 失败"));
                if (owner->owner == XCB_WINDOW_NONE)
                    return pse::ok(std::nullopt);
                const auto long_length = static_cast<std::uint32_t>(kMaxClipboardBytes / 4 + 1);
                if (auto direct = read_owner_property(owner->owner, long_length);
                    direct.is_ok() && *direct)
                {
                    return direct;
                }
                return read_via_convert(long_length);
            }

            auto send_selection_notify(const xcb_selection_request_event_t &req,
                                       xcb_atom_t property) noexcept -> void
            {
                xcb_selection_notify_event_t notify{};
                notify.response_type = XCB_SELECTION_NOTIFY;
                notify.sequence = 0;
                notify.time = req.time;
                notify.requestor = req.requestor;
                notify.selection = req.selection;
                notify.target = req.target;
                notify.property = property;
                ::xcb_send_event(conn_, false, req.requestor, XCB_EVENT_MASK_NO_EVENT,
                                 reinterpret_cast<const char *>(&notify));
            }

            auto handle_selection_request(const xcb_selection_request_event_t &req) noexcept -> void
            {
                if (req.selection != clipboard_ || req.owner != owner_win_)
                    return;
                if (req.target == targets_atom_ && targets_atom_ != XCB_ATOM_NONE)
                {
                    const std::array<xcb_atom_t, 4> targets{utf8_string_, text_atom_,
                                                            XCB_ATOM_STRING, targets_atom_};
                    ::xcb_change_property(
                        conn_, XCB_PROP_MODE_REPLACE, req.requestor, req.property, XCB_ATOM_ATOM,
                        32, static_cast<std::uint32_t>(targets.size()), targets.data());
                    send_selection_notify(req, req.property);
                }
                else if (req.target == utf8_string_ || req.target == text_atom_
                         || req.target == XCB_ATOM_STRING)
                {
                    ::xcb_change_property(
                        conn_, XCB_PROP_MODE_REPLACE, req.requestor, req.property, req.target, 8,
                        static_cast<std::uint32_t>(held_text_.size()), held_text_.data());
                    send_selection_notify(req, req.property);
                }
                else
                {
                    send_selection_notify(req, XCB_ATOM_NONE);
                }
                ::xcb_flush(conn_);
            }

            xcb_connection_t *conn_ = nullptr;
            xcb_window_t root_ = XCB_WINDOW_NONE;
            xcb_window_t owner_win_ = XCB_WINDOW_NONE;
            xcb_window_t requestor_win_ = XCB_WINDOW_NONE;
            xcb_atom_t property_atom_ = XCB_ATOM_NONE;
            xcb_atom_t clipboard_ = XCB_ATOM_NONE;
            xcb_atom_t utf8_string_ = XCB_ATOM_NONE;
            xcb_atom_t text_atom_ = XCB_ATOM_NONE;
            xcb_atom_t targets_atom_ = XCB_ATOM_NONE;
            xcb_atom_t incr_atom_ = XCB_ATOM_NONE;
            std::uint8_t xfixes_first_event_ = 0;
            std::size_t max_prop_bytes_ = 0;

            int wake_[2] = {-1, -1};
            std::thread driver_;

            // 保护 tasks_ / generation_ / stopping_ 与 cv_ 的互斥量。
            std::mutex mu_;
            std::condition_variable cv_;
            std::deque<std::function<void()>> tasks_;
            std::uint64_t generation_ = 0;
            bool stopping_ = false;

            // 只在 driver 线程访问。
            std::string held_text_;

            // 只读：true 表示 xcb 连接与 driver 均已就绪。
            bool ready_ = false;
            Error init_error_{ErrorKind::Internal, {}};
        };

    }  // namespace

    auto system_clipboard_io() -> ClipboardIo
    {
        // shared_ptr 保证多个 Session 共用同一条 xcb 连接与同一个 driver 线程。
        auto backend = std::make_shared<X11Clipboard>();
        ClipboardIo io;

        io.read = [backend]() -> Result<std::optional<std::string>> { return backend->read(); };
        io.write = [backend](std::string_view text) -> Status { return backend->write(text); };
        io.wait_change = [backend]() -> Result<bool> { return backend->wait_change(); };
        io.shutdown = [backend]() { backend->shutdown(); };
        io.log = [](std::string_view msg) { tethrlink::println_stderr("[clipboard] {}", msg); };

        // 文本粘贴注入的防回环记录（对齐 RustDesk input_service.rs 的
        // WAYLAND_CLIPBOARD_INPUT_FILTER_WINDOW 机制）：文本写入剪贴板后，合成器
        // 异步桥接与业务处理存在几十到几百毫秒延迟，过滤窗口取 2 秒，最多留 64 条。
        struct PasteRecords
        {
            std::mutex mu;
            std::deque<std::pair<std::chrono::steady_clock::time_point, std::string>> items;
        };
        auto records = std::make_shared<PasteRecords>();
        static constexpr auto kRecordWindow = std::chrono::milliseconds(2000);

        io.note_paste_text = [records](std::string_view text) {
            if (text.empty())
                return;
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard lock(records->mu);
            while (!records->items.empty() && now - records->items.front().first > kRecordWindow)
                records->items.pop_front();
            while (records->items.size() >= 64)
                records->items.pop_front();
            records->items.emplace_back(now, std::string(text));
        };

        io.is_paste_echo = [records](std::string_view text) -> bool {
            if (text.empty())
                return false;
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard lock(records->mu);
            while (!records->items.empty() && now - records->items.front().first > kRecordWindow)
                records->items.pop_front();
            for (const auto &[ts, saved] : records->items)
                if (saved == text)
                    return true;
            return false;
        };

        if (!backend->ready())
            io.log("X11 剪贴板初始化失败: " + backend->init_error().message);
        return io;
    }

}  // namespace tethrlink::aux
