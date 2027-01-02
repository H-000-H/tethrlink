#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include "app/control.hh"
#include "core/config.hh"
#include "core/server_core.hh"

namespace tethrlink::app
{

    /**
 * ServerCore 的 Backend 实现。
 * **非拷贝**：它持有 ServerCore（里面有线程）。
 */
    class ServerBackend final : public control::Backend
    {
    public:
        /**
     * 构造时就建好 ServerCore，但**不启动** —— 界面要自己点"启动"。
     * sink 里的 log 会转给控制层，最终变成一行 `{"ev":"log"}`。
     */
        explicit ServerBackend(config::ServerConfig cfg);
        ~ServerBackend() override;

        ServerBackend(const ServerBackend &) = delete;
        auto operator=(const ServerBackend &) -> ServerBackend & = delete;

        auto start() -> control::Reply override;
        void stop() override;

        void set_quality(int quality) override;
        void set_orientation(const std::string &orientation) override;
        void set_privacy(bool on) override;
        void set_touch_enabled(bool on) override;

        [[nodiscard]] auto live_fps() const -> int override;
        [[nodiscard]] auto state() const -> config::ServerState override;

        /**
     * 控制层把"往 stdout 写一行 JSON"注入进来，会话线程的日志才能出门。
     * 必须在 start() 之前设好 —— 否则启动瞬间的几条日志会丢。
     */
        void set_log_sink(std::function<void(const std::string &)> sink);

    private:
        /** 会话开始时把协商结果写进快照。在**会话线程**里调用。 */
        void on_session_started(const core::SessionInfo &info);

        /** 会话结束时把"有人在看"相关的字段清掉。在**会话线程**里调用。 */
        void on_session_stopped();

        config::ServerConfig cfg_;
        core::ServerCore core_;

        // state_ 的读写锁。会话线程写、ticker 线程读。
        mutable std::mutex state_mutex_;
        config::ServerState state_;
        bool session_input_negotiated_ = false;

        std::mutex log_mutex_;
        std::function<void(const std::string &)> log_sink_;
    };

}  // namespace tethrlink::app
