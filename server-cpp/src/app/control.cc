#include "app/control.hh"

#include <sys/stat.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string_view>

#include "core/json_store.hh"
#include "core/settings.hh"
#include "parson.h"

namespace tethrlink::control
{
    namespace
    {

        /**
 * 生成 32 字节随机数再做 base64。
 * 用 std::random_device 而不是直接读 /dev/urandom：后者要处理 open 失败、
 * 短读、EINTR 三种情况，而 random_device 在 Linux 上就是 /dev/urandom 的
 * 封装。PSK 是客户端身份校验的唯一凭据，熵必须够 —— 32 字节远超需要。
 */
        auto random_base64() -> std::string
        {
            static constexpr char kB64[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

            std::random_device rd;
            std::string raw(32, '\0');
            for (auto &ch : raw)
                ch = static_cast<char>(rd() & 0xFF);

            std::string out;
            out.reserve(44);
            std::size_t i = 0;
            for (; i + 2 < raw.size(); i += 3)
            {
                const auto n = (static_cast<unsigned char>(raw[i]) << 16)
                             | (static_cast<unsigned char>(raw[i + 1]) << 8)
                             | static_cast<unsigned char>(raw[i + 2]);
                out += kB64[(n >> 18) & 0x3F];
                out += kB64[(n >> 12) & 0x3F];
                out += kB64[(n >> 6) & 0x3F];
                out += kB64[n & 0x3F];
            }
            if (i < raw.size())
            {
                const auto b0 = static_cast<unsigned char>(raw[i]);
                const auto b1 = i + 1 < raw.size() ? static_cast<unsigned char>(raw[i + 1]) : 0U;
                const auto n = (b0 << 16) | (b1 << 8);
                out += kB64[(n >> 18) & 0x3F];
                out += kB64[(n >> 12) & 0x3F];
                if (i + 1 < raw.size())
                    out += kB64[(n >> 6) & 0x3F];
                else
                    out += '=';
                out += '=';
            }
            return out;
        }

        auto psk_path() -> std::string
        {
            const char *xdg = std::getenv("XDG_CONFIG_HOME");
            std::string base;
            if (xdg != nullptr && xdg[0] != '\0')
            {
                base = xdg;
            }
            else
            {
                const char *home = std::getenv("HOME");
                base = std::string(home != nullptr ? home : ".") + "/.config";
            }
            return base + "/tethrlink/psk";
        }

    }  // namespace

    Control::Control(Backend &backend, config::ServerConfig cfg) : backend_(backend), cfg_(cfg) {}

    void Control::emit(const std::string &json)
    {
        if (!sink_)
            return;
        std::lock_guard<std::mutex> lock(out_mutex_);
        sink_(json);
    }

    void Control::push_log(const std::string &msg)
    {
        // 走 emit 而不是直接 sink_：并发写 stdout 会把两条 JSON 交错。
        // 注意 emit 内部会再取 out_mutex_，所以这里**不能**先加锁再调 emit
        // （std::mutex 不可重入，会自锁死）。
        std::string out = R"({"ev":"log","msg":)";
        json::append_quoted(out, msg);
        out += "}";
        emit(out);
    }

    auto Control::config_snapshot() const -> std::string
    {
        /**
     * 只在这里加锁，实际拼装交给 config_snapshot_locked()。
     * 这样 handle_set 在持锁块内要生成快照时不会自锁 —— 它调的是
     * 那个不加锁的版本（见其调用点）。
     */
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        return config_snapshot_locked();
    }

    auto Control::config_snapshot_locked() const -> std::string
    {
        // 手拼而不是建 parson 树：字段固定为 9 个，建树的样板代码更长，
        // 而且 parson 的全局格式设置会影响数字要不要带 .0。
        std::string out = "{";
        out += "\"codec\":" + std::to_string(static_cast<int>(cfg_.codec));
        out += ",\"fps\":" + std::to_string(cfg_.fps);
        out += ",\"quality\":" + std::to_string(cfg_.quality);
        out += ",\"bitrate\":" + std::to_string(cfg_.bitrate);
        out += ",\"width\":" + std::to_string(cfg_.width);
        out += ",\"height\":" + std::to_string(cfg_.height);
        out += ",\"port\":" + std::to_string(cfg_.port);
        out += ",\"touch\":";
        out += cfg_.touch_enabled ? "true" : "false";
        out += ",\"privacy\":";
        out += cfg_.privacy_mode ? "true" : "false";
        out += ",\"adapt_fps\":";
        out += cfg_.adapt_fps ? "true" : "false";
        out += "}";
        return out;
    }

    auto Control::state_snapshot() const -> std::string
    {
        const config::ServerState st = backend_.state();
        // 先拿一份 cfg_ 的本地副本再拼串：锁只该覆盖读数，不该覆盖
        // 字符串拼接（那要让主线程的 set 白白等 ticker 拼完）。
        std::uint16_t cfg_port = 0;
        bool cfg_privacy = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg_port = cfg_.port;
            cfg_privacy = cfg_.privacy_mode;
        }
        std::string out = R"({"ev":"state","running":)";
        out += started_.load(std::memory_order_relaxed) ? "true" : "false";
        out += R"(,"connected":)";
        out += st.connected ? "true" : "false";
        out += R"(,"client":)";
        json::append_quoted(out, st.client_name);
        out += R"(,"fps":)" + std::to_string(st.fps);
        out += R"(,"res":)";
        json::append_quoted(out, st.resolution);
        out += R"(,"codec":)";
        json::append_quoted(out, st.codec_name);
        out += R"(,"input":)";
        out += st.input_active ? "true" : "false";
        // 端口没绑上时回落到配置值：界面要显示一个端口，显示 0 只会让人困惑。
        out += R"(,"port":)" + std::to_string(st.port != 0 ? st.port : cfg_port);
        out += R"(,"dropped":)" + std::to_string(st.dropped);
        out += R"(,"overflows":)" + std::to_string(st.overflows);
        // 私密模式推的是**后端的真实状态**，不是界面自己那份配置副本：
        // 平板（`InputType::Privacy`）和本机 Esc 都能改它，只信副本会出现
        // "屏幕已经黑了，界面上开关还显示关"。后端在 apply_privacy 里同时
        // 更新配置与状态，所以读 state 就够。
        out += R"(,"privacy":)";
        out += st.privacy_mode ? "true" : "false";
        out += "}";
        return out;
    }

    void Control::ticker_loop()
    {
        std::string last;
        while (!quit_.load(std::memory_order_relaxed))
        {
            std::string snap = state_snapshot();
            // 与上一条完全相同就跳过。每 0.4 秒刷一遍不变的 JSON 没有价值，
            // 却会把界面的日志面板刷满。
            if (snap != last)
            {
                emit(snap);
                last = std::move(snap);
            }
            // 等 0.4 秒，但 quit 时可以立刻被叫醒。
            std::unique_lock<std::mutex> lock(tick_mutex_);
            tick_cv_.wait_for(lock, std::chrono::milliseconds(400),
                              [this] { return quit_.load(std::memory_order_relaxed); });
        }
    }

    /**
 * 把 settings.json 里用户显式改过的字段写回去。
 *
 * 写的是"下次启动该是什么"，不是"当前运行的是什么"：码率与采集尺寸
 * 属于运行期参数，重启后回默认值是刻意的。
 */
    void Control::persist_settings()
    {
        const std::string path = settings::settings_path();
        settings::SettingsWriter w;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            w.set_string("codec", config::codec_setting_value(cfg_.codec));
            w.set_int("fps", cfg_.fps);
            w.set_int("quality", cfg_.quality);
            w.set_bool("touch_enabled", cfg_.touch_enabled);
            w.set_bool("adapt_fps", cfg_.adapt_fps);
            // 改过端口就记新端口（它本来还没生效），否则保持当前值。
            w.set_int("port", static_cast<int>(pending_port_ != 0 ? pending_port_ : cfg_.port));
        }
        if (!w.write_to(path))
        {
            // 存不下不能让本次生效失败，但必须说一声 —— 否则用户会以为
            // 自己的选择被记住了，下次启动又变回去。
            std::string out = R"({"ev":"log","msg":)";
            json::append_quoted(out, "设置保存失败（本次仍生效）：" + path);
            out += "}";
            emit(out);
        }
    }

    auto Control::read_psk() -> std::string
    {
        const std::string path = psk_path();
        std::FILE *f = std::fopen(path.c_str(), "rb");
        if (f == nullptr)
            return {};
        std::string value;
        char buf[256];
        const std::size_t n = std::fread(buf, 1, sizeof(buf), f);
        std::fclose(f);
        value.assign(buf, n);
        /** 去掉尾部空白（文件可能被编辑器加了换行）。 */
        while (!value.empty()
               && (value.back() == '\n' || value.back() == '\r' || value.back() == ' '
                   || value.back() == '\t'))
        {
            value.pop_back();
        }
        // 短于 16 字符视为无效：那多半是写坏了或被清空，不能当凭据用。
        return value.size() >= 16 ? value : std::string{};
    }

    void Control::handle_psk()
    {
        const std::string value = random_base64();
        const std::string path = psk_path();

        // 先建目录。失败就明确报错 —— 静默失败会让界面显示一个"生成成功"
        // 但下次启动又变回空白的 PSK，用户以为程序有 bug。
        const auto slash = path.rfind('/');
        if (slash != std::string::npos)
        {
            const std::string dir = path.substr(0, slash);
            // 0700：PSK 是身份凭据，同机其他用户不该读到。
            if (::system(("mkdir -p -m 700 '" + dir + "'").c_str()) != 0)
            {
                emit(R"({"ev":"reply","ok":false,"error":"无法创建配置目录"})");
                return;
            }
        }

        std::FILE *f = std::fopen(path.c_str(), "wb");
        if (f == nullptr)
        {
            emit(R"({"ev":"reply","ok":false,"error":"无法写入 PSK 文件"})");
            return;
        }
        std::fwrite(value.data(), 1, value.size(), f);
        std::fclose(f);
        ::chmod(path.c_str(), 0600);

        std::string out = R"({"ev":"reply","ok":true,"psk":)";
        json::append_quoted(out, value);
        out += "}";
        emit(out);
    }

    void Control::handle_set(const std::string &payload)
    {
        json::Value v = json::parse(payload);
        // 顶层必须是对象。解析成功但不是对象（比如是数组）一律当空操作 ——
        // 那多半是界面那边拼错了，报错反而制造噪音。
        const json_object_t *root = v.get() != nullptr ? json_value_get_object(v.get()) : nullptr;
        const json_object_t *obj = root != nullptr ? json::get_object(root, "config") : nullptr;

        /**
     * payload 里没有 config 对象就当作空操作成功，和 Python 版一致：
     * 界面有时会发一个只带 {"cmd":"set"} 的空请求，报错反而是噪音。
     */
        if (obj == nullptr)
        {
            emit(R"({"ev":"reply","ok":true})");
            return;
        }

        // 逐字段套用。这里刻意不复用 apply_settings：那条路的语义是"读文件"，
        // 逐字段回退到默认值；而这里是"运行期热改"，没提到的字段必须保持
        // 当前值不动。两者共用会退化成"改一个字段、其他全被重置"。
        // 整段写入包在一把锁里：ticker 线程每 0.4 秒读 port / privacy_mode，
        // 分开加锁会让它有机会看到一个"改了一半"的配置。
        bool privacy_set = false;
        bool privacy_value = false;
        bool touch_set = false;
        bool touch_value = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (const auto q = json::get_number(obj, "quality"); q.has_value())
                cfg_.quality = static_cast<int>(*q);
            if (const auto o = json::get_string(obj, "orientation"); o.has_value())
                cfg_.orientation = *o;
            if (const auto fps = json::get_number(obj, "fps"); fps.has_value())
                cfg_.fps = static_cast<int>(*fps);
            if (const auto codec = json::get_number(obj, "codec"); codec.has_value())
            {
                cfg_.codec = proto::parse_codec_pref(static_cast<std::uint8_t>(*codec));
                // 运行期显式改编码后，启动期那次"降级成 H.264"的提醒不再适用；
                // 若这里选了本机缺的编码，握手阶段会重新探测并通知客户端。
                cfg_.codec_downgraded_from = proto::CodecPref::Auto;
            }
            if (const auto br = json::get_number(obj, "bitrate"); br.has_value())
                cfg_.bitrate = static_cast<int>(*br);
            // 键名两种都认：界面（mainwindow.cc）发的是 `touch_enabled`
            // （与 settings.json 同名），早期/脚本可能发 `touch`。
            // 只认一个的后果是"点了开关完全没反应"——而且前后端都不报错。
            auto touch = json::get_bool(obj, "touch");
            if (!touch.has_value())
                touch = json::get_bool(obj, "touch_enabled");
            if (touch.has_value())
            {
                cfg_.touch_enabled = *touch;
                touch_set = true;
                touch_value = *touch;
            }
            // 自适应降帧开关：只影响**下一次**推流（帧率管线在会话建立时
            // 定死），当前会话里改它不会立刻生效 —— 这是刻意的，改帧率必须
            // 重建管线，等于黑屏一下，不该由一次勾选触发。
            if (const auto af = json::get_bool(obj, "adapt_fps"); af.has_value())
                cfg_.adapt_fps = *af;
            /**
         * 宽高是一对：只发其中一个时另一个必须归零。否则上一次的绝对尺寸
         * 会残留下来，把"只给高度、宽度按比例"悄悄退化成固定像素。
         */
            if (const auto w = json::get_number(obj, "width"); w.has_value())
            {
                cfg_.width = static_cast<int>(*w);
                if (!json::has(obj, "height"))
                    cfg_.height = 0;
            }
            if (const auto h = json::get_number(obj, "height"); h.has_value())
            {
                cfg_.height = static_cast<int>(*h);
                if (!json::has(obj, "width"))
                    cfg_.width = 0;
            }
            // 同上：界面发 `privacy_mode`，脚本发 `privacy`。
            auto privacy = json::get_bool(obj, "privacy");
            if (!privacy.has_value())
                privacy = json::get_bool(obj, "privacy_mode");
            if (privacy.has_value())
            {
                cfg_.privacy_mode = *privacy;
                privacy_set = true;
                privacy_value = *privacy;
            }
        }

        /**
     * 端口在启动时就 bind 死了（ServerCore 会守住这个值），运行期改不了。
     * 但静默忽略是最差的做法：用户改完什么都没发生，只会当成 bug。
     * 记进 settings，下次启动生效，并当场说明。
     */
        if (const auto p = json::get_number(obj, "port"); p.has_value())
        {
            const int next_port = static_cast<int>(*p);
            if (next_port >= 1024 && next_port <= 65535 && next_port != static_cast<int>(cfg_.port))
            {
                pending_port_ = static_cast<std::uint16_t>(next_port);
                std::string msg = R"({"ev":"log","msg":)";
                json::append_quoted(msg, "监听端口已记为 " + std::to_string(next_port)
                                             + "，重启服务端后生效（当前会话不影响）");
                msg += "}";
                emit(msg);
            }
        }

        /**
     * 热更类操作走 backend。放在锁外：set_quality 可能要等采集管线，
     * 在锁里做会让 ticker 停更，界面看起来像卡死。
     */
        if (json::has(obj, "quality") || json::has(obj, "orientation"))
        {
            backend_.set_quality(cfg_.quality);
            backend_.set_orientation(cfg_.orientation);
        }
        if (privacy_set)
            backend_.set_privacy(privacy_value);
        if (touch_set)
            backend_.set_touch_enabled(touch_value);

        /**
     * 帧率要重开采集管线，只能下次连接生效。当前会话仍在跑旧值，
     * 必须说清楚 —— 否则用户拖完滑块看不见任何变化，只会得出
     * "界面限制不了帧数"的结论。
     */
        if (json::has(obj, "fps"))
        {
            const int live = backend_.live_fps();
            if (live > 0 && live != cfg_.fps)
            {
                std::string msg = R"({"ev":"log","msg":)";
                json::append_quoted(msg, "帧率上限已记为 " + std::to_string(cfg_.fps)
                                             + " fps，下一次连接生效（当前会话仍在跑 "
                                             + std::to_string(live) + " fps）");
                msg += "}";
                emit(msg);
            }
        }

        /**
     * 用户显式改过的项要落盘。codec / fps / 输入开关 / 自适应 / 画质 / 端口
     * 都算"记住我的选择"；码率与采集尺寸是运行期参数，钉死下来会让
     * "我临时调一下码率"变成永久的。
     *
     * 输入开关两个键名都要认：界面发的是 `touch_enabled`，脚本可能发
     * `touch`。只认一个的后果是"改了开关，重启又变回去"。
     */
        if (json::has(obj, "codec") || json::has(obj, "fps") || json::has(obj, "touch")
            || json::has(obj, "touch_enabled") || json::has(obj, "adapt_fps")
            || json::has(obj, "quality") || json::has(obj, "port"))
        {
            persist_settings();
        }

        std::string out = R"({"ev":"reply","ok":true,"config":)";
        out += config_snapshot();
        out += "}";
        emit(out);
    }

    auto Control::dispatch(const std::string &json_line) -> Reply
    {
        json::Value v = json::parse(json_line);
        if (v.get() == nullptr)
            return {false, "控制通道收到非法 JSON"};
        const json_object_t *root = json_value_get_object(v.get());
        if (root == nullptr)
            return {false, "控制通道收到的不是 JSON 对象"};
        const auto cmd = json::get_string(root, "cmd");
        if (!cmd.has_value())
            return {false, "缺少 cmd 字段"};

        if (*cmd == "start")
        {
            if (started_)
                return {true, {}};  // 已在跑，幂等成功
            Reply r = backend_.start();
            if (r.ok)
            {
                started_ = true;
            }
            else
            {
                // 端口被占是最高频的失败，必须告诉用户该杀谁 ——
                // 只说"启动失败"会让人无从下手。
                std::string msg = R"({"ev":"log","msg":)";
                json::append_quoted(msg, "无法启动：" + r.error
                                             + "｜多半是上一次的 TethrLink 没退干净，"
                                               "按上面提示结束旧实例后再启动");
                msg += "}";
                emit(msg);
                return r;
            }
            std::string out = R"({"ev":"reply","ok":true,"config":)";
            out += config_snapshot();
            out += "}";
            emit(out);
            return {true, {}};
        }
        if (*cmd == "stop")
        {
            if (started_)
            {
                backend_.stop();
                started_ = false;
            }
            // 停服务一定要把屏幕点亮：私密模式是给"投屏中"用的，
            // 服务都停了还黑着屏，用户连关机都找不到鼠标。
            {
                std::lock_guard<std::mutex> lock(cfg_mutex_);
                cfg_.privacy_mode = false;
            }
            emit(R"({"ev":"reply","ok":true})");
            return {true, {}};
        }
        if (*cmd == "set")
        {
            // set 自己会发 reply，返回值只用于让调用方知道有没有抛错。
            // 序列化整行再交给 handle_set，避免在这里再解析一次。
            handle_set(json_line);
            return {true, {}};
        }
        if (*cmd == "genpsk")
        {
            handle_psk();
            return {true, {}};
        }
        if (*cmd == "quit")
        {
            if (started_)
            {
                backend_.stop();
                started_ = false;
            }
            emit(R"({"ev":"reply","ok":true})");
            request_quit();
            return {true, {}};
        }
        return {false, "未知命令 " + *cmd};
    }

    auto Control::run() -> int
    {
        // ready 里必须带 config：界面滑块的初值是写死的（帧率 60、质量 90），
        // 后端却从 settings.json 读真值（可能就是 120）。不回填的话，界面
        // 显示的上限和真正生效的上限就是两个数 —— 用户看着"限 60"而服务端
        // 一直按 120 跑，报障成"界面限制不了帧数"。
        std::string ready = R"({"ev":"ready","port":)" + std::to_string(cfg_.port);
        ready += R"(,"psk":)";
        json::append_quoted(ready, read_psk());
        ready += R"(,"touch":)";
        ready += cfg_.touch_enabled ? "true" : "false";
        ready += R"(,"config":)" + config_snapshot() + "}";
        emit(ready);

        /**
     * ready 之后再补发那条延迟提示。放在这里而不是启动时，是因为界面
     * 要先用 ready 初始化控件，之前的任何事件都会被丢掉。
     */
        if (!deferred_notice_.empty())
        {
            std::string out = R"({"ev":"log","msg":)";
            json::append_quoted(out, deferred_notice_);
            out += "}";
            emit(out);
            deferred_notice_.clear();
        }

        // 状态推送独立成线程：命令处理可能长时间阻塞（启动虚拟屏要等 D-Bus
        // 回调，可能几秒），如果状态推送和它挤在同一个线程里，界面会以为
        // 服务端卡死了。
        ticker_ = std::thread([this] { ticker_loop(); });

        std::string line;
        while (!quit_.load(std::memory_order_relaxed) && std::getline(std::cin, line))
        {
            if (line.empty())
                continue;
            const Reply r = dispatch(line);
            if (!r.ok)
            {
                std::string out = R"({"ev":"reply","ok":false,"error":)";
                json::append_quoted(out, r.error);
                out += "}";
                emit(out);
            }
        }

        // 先叫停 ticker 再收摊：它还会调 backend_.state()，
        // 而 stop() 之后那个调用可能已经没有有效对象了。
        quit_.store(true, std::memory_order_relaxed);
        tick_cv_.notify_all();
        if (ticker_.joinable())
            ticker_.join();

        /**
     * 能走到这里有两种情况：quit 命令，或者 stdin EOF（界面没了）。
     * 两种都必须把服务端收干净，否则会留下占着端口的孤儿进程。
     */
        if (started_)
        {
            backend_.stop();
            started_ = false;
        }
        return 0;
    }

}  // namespace tethrlink::control
