#include "app/server_backend.hh"

#include <utility>

namespace tethrlink::app
{

    ServerBackend::ServerBackend(config::ServerConfig cfg)
        : cfg_(std::move(cfg)),
          // Sink 在构造时就要交给 ServerCore，但此时 `this` 还没构造完 ——
          // 只要 ServerCore 在构造里不调用 sink 就安全（它确实不调，
          // 真正的调用只发生在 start() 之后）。这一点是**隐式契约**，
          // 改动 ServerCore 构造函数时务必保住。
          core_(cfg_, core::SessionSink{
                          .log =
                              [this](const std::string &line) {
                                  std::lock_guard<std::mutex> lk(log_mutex_);
                                  if (log_sink_)
                                      log_sink_(line);
                              },
                          .on_started =
                              [this](const core::SessionInfo &info) { on_session_started(info); },
                          .on_stopped = [this] { on_session_stopped(); },
                      })
    {
        // 初始快照：界面在 start 之前也会读 state()，得给个像样的值。
        state_.running = false;
        state_.port = cfg_.port;
        state_.device_width = cfg_.device_width;
        state_.device_height = cfg_.device_height;
    }

    ServerBackend::~ServerBackend()
    {
        // core_ 声明在 state_ / log_sink_ 之前，成员逆序析构会先销毁 log_sink_。
        // 必须在析构函数体里先停掉 core_ 并 join 所有会话线程，防止收尾回调踩到已析构成员。
        core_.stop();
    }

    void ServerBackend::set_log_sink(std::function<void(const std::string &)> sink)
    {
        std::lock_guard<std::mutex> lk(log_mutex_);
        log_sink_ = std::move(sink);
    }

    auto ServerBackend::start() -> control::Reply
    {
        auto r = core_.start();
        if (!r.is_ok())
            return {false, r.error().message};

        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.running = true;
        state_.port = cfg_.port;
        state_.device_width = cfg_.device_width;
        state_.device_height = cfg_.device_height;
        return {true, {}};
    }

    void ServerBackend::stop()
    {
        // 先把"我在停"写进快照，再真正停 —— 见文件头。
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            state_.running = false;
            state_.connected = false;
            state_.client_name.clear();
            state_.fps = 0;
            state_.resolution.clear();
            state_.codec_name.clear();
            state_.input_active = false;
            state_.dropped = 0;
            state_.overflows = 0;
        }
        core_.stop();
    }

    void ServerBackend::set_quality(int quality)
    {
        // 质量（画质档位）不影响握手，只影响采集管线的参数。
        // 必须写回 ServerCore，不能只改本类的 cfg_ ——
        // 那个副本只用于"没连接时界面预览尺寸"，会话层根本不看它。
        // 之前就是这么写错的：滑块动了、日志说"下次连接生效"，但下次
        // 连接读的还是构造时那份，表现是"改了完全没反应"且不报错。
        auto cfg = core_.config();
        cfg.quality = quality;
        core_.update_config(cfg);
        cfg_.quality = quality;
    }

    void ServerBackend::set_orientation(const std::string &orientation)
    {
        // 同 set_quality：朝向决定采集侧长边算宽还是算高，
        // 是会话层在起管线时用的。
        auto cfg = core_.config();
        cfg.orientation = orientation;
        core_.update_config(cfg);
        cfg_.orientation = orientation;
    }

    void ServerBackend::set_privacy(bool on)
    {
        // 同 set_quality：隐私开关的真正执行（背光 + 状态信令）在 ServerCore，
        // 必须写回它的配置，只改本类 cfg_ 不会产生任何效果。
        auto cfg = core_.config();
        cfg.privacy_mode = on;
        core_.update_config(cfg);
        cfg_.privacy_mode = on;
    }

    void ServerBackend::apply_config(const config::ServerConfig &cfg)
    {
        // 将控制层最新配置（含 touch_enabled / fps / codec / bitrate / adapt_fps / 分辨率）
        // 立即同步进 ServerCore，确保热更项实时生效、且下一次连接读到最新值。
        auto merged = core_.config();
        merged.quality = cfg.quality;
        merged.orientation = cfg.orientation;
        merged.fps = cfg.fps;
        merged.codec = cfg.codec;
        merged.codec_downgraded_from = cfg.codec_downgraded_from;
        merged.bitrate = cfg.bitrate;
        merged.touch_enabled = cfg.touch_enabled;
        merged.adapt_fps = cfg.adapt_fps;
        merged.width = cfg.width;
        merged.height = cfg.height;
        core_.update_config(merged);
        cfg_ = merged;
    }

    auto ServerBackend::live_fps() const -> int
    {
        // 没连接就没有"当前会话的帧率"。返回 0 让控制层跳过
        // "下次生效"那条提示 —— 没在跑的时候说"下次连接生效"是废话。
        // 有连接时**必须**向会话层要，不能读本类那份 —— 那份是协商时写进去
        // 的目标帧率，不是 tlstream 实测推出去多少。两者在机器扛不住时会
        // 差很远，而界面要的恰恰是后者。
        bool connected = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            connected = state_.connected;
        }
        if (!connected)
            return 0;
        return core_.stream_state().fps;
    }

    auto ServerBackend::state() const -> config::ServerState
    {
        config::ServerState st;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            st = state_;
        }
        /**
     * 实时计数从会话层取。`on_session_started` 里给的是"协商那一刻"的
     * 值，之后每秒都在变（fps 会跳、dropped 会涨），必须逐次向会话层要。
     * 只在有会话时覆盖：没会话时会话层那份是上次的残留，
     * 拿来用会让界面在断开后还显示"120 fps / 丢 3 帧"。
     */
        // 隐私模式一律以 ServerCore 的真实状态为准：平板（InputType::Privacy）
        // 和界面开关都会改它，只读本类快照会永远停在旧值。
        const config::ServerState live = core_.stream_state();
        st.privacy_mode = live.privacy_mode;
        if (st.connected)
        {
            st.fps = live.fps;
            st.dropped = live.dropped;
            st.overflows = live.overflows;
            st.input_active = live.input_active;
        }
        return st;
    }

    void ServerBackend::on_session_started(const core::SessionInfo &info)
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.connected = true;
        state_.client_name = info.device_name;
        state_.fps = info.fps;
        // 分辨率串要和控制层拼法一致：`1280x720` 小写 x，不带空格。
        // 界面直接拿去显示，不做二次解析。
        state_.resolution = std::to_string(info.width) + "x" + std::to_string(info.height);
        state_.codec_name = info.codec_name;
        state_.input_active = info.input_negotiated;
        state_.active_width = info.width;
        state_.active_height = info.height;
        /** 设备上报的尺寸也更新一份：下次没连接时界面预览要用。 */
        if (info.screen_w > 0 && info.screen_h > 0)
        {
            state_.device_width = static_cast<int>(info.screen_w);
            state_.device_height = static_cast<int>(info.screen_h);
        }
    }

    void ServerBackend::on_session_stopped()
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        state_.connected = false;
        state_.client_name.clear();
        state_.fps = 0;
        state_.resolution.clear();
        state_.codec_name.clear();
        // 输入是"当前会话确实在注入"才算数。会话没了就不再注入。
        state_.input_active = false;
        state_.dropped = 0;
        state_.overflows = 0;
    }

}  // namespace tethrlink::app
