#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/config.hh"

namespace tethrlink::control
{

    /** 命令处理结果。ok=false 时 error 会原样回给界面。 */
    struct Reply
    {
        bool ok = true;
        std::string error;
    };

    /**
 * 服务端核心的抽象。控制层只依赖这个接口，不直接碰 ServerCore ——
 * 这样控制通道可以在没有桌面环境的机器上单测（喂命令、看回什么）。
 */
    class Backend
    {
    public:
        virtual ~Backend() = default;

        /**
     * 启动监听。失败必须给出人能读懂的原因（端口被占时要说清是谁占的），
     * 不能只回一个 false 让界面自己猜。
     */
        virtual auto start() -> Reply = 0;
        virtual void stop() = 0;

        /**
     * 运行中可热更的两项。其余参数（帧率、编码、码率、分辨率）要重开
     * 采集管线，只能下次连接生效。
     */
        virtual void set_quality(int quality) = 0;
        virtual void set_orientation(const std::string &orientation) = 0;

        /**
     * 隐私模式（关/开电脑屏幕背光）。
     *
     * 必须真的通知后端，不能只改控制层自己那份 `cfg_` 副本：界面那边
     * 切换开关时如果只在本地改字段，背光不会动，表现为"开关完全无效"。
     * 后端在有会话时立即应用并回推状态，没会话时只记下意图等连接后生效。
     */
        virtual void set_privacy(bool on) = 0;

        /**
         * 同步完整配置快照到后端（touch_enabled / codec / fps / bitrate / adapt_fps / 尺寸等），
         * 确保界面改动立即写入运行中的 ServerCore（而非仅停留在控制层副本和 settings.json）。
         */
        virtual void apply_config(const config::ServerConfig &cfg) { (void)cfg; }

        /**
     * 当前会话真实在跑的帧率。配置里写的是"下次生效的目标"，两者在
     * 会话中途改配置时会不同 —— 界面必须能区分，否则用户改完滑块
     * 看不见任何变化，只能得出"限制不了帧数"的结论。
     */
        [[nodiscard]] virtual auto live_fps() const -> int = 0;

        [[nodiscard]] virtual auto state() const -> config::ServerState = 0;
    };

    class Control
    {
    public:
        /**
     * on_event 收到的是**已序列化**的一行 JSON（不含换行）。
     * 由 Control 负责加锁和补换行，调用方不必关心。
     */
        using EventSink = std::function<void(const std::string &line)>;

        explicit Control(Backend &backend, config::ServerConfig cfg);

        /**
     * 主循环：读 stdin 直到 EOF 或 quit。
     * 返回进程退出码。
     */
        auto run() -> int;

        /** 单条命令处理，供测试直接调用。 */
        auto dispatch(const std::string &json_line) -> Reply;

        /** 把配置快照序列化成 JSON 对象（不含外层事件包装）。 */
        [[nodiscard]] auto config_snapshot() const -> std::string;

        void set_sink(EventSink sink) { sink_ = std::move(sink); }

        /**
     * 启动后、ready 之后补发的一条提示（空串表示不发）。
     * 需要这个机制是因为 ready 必须是界面收到的**第一条**事件：
     * 界面要靠它拿端口和配置快照来初始化控件，在它之前的任何事件都会被
     * 丢掉。而"settings 里帧率非法"这种消息又必须在启动时就让人看到，
     * 不能等用户去发现滑块不对。
     */
        void set_deferred_notice(std::string msg) { deferred_notice_ = std::move(msg); }

        /** 请求退出。可从任意线程调用：只置标志，由 run() 的循环观察到。 */
        void request_quit() { quit_.store(true, std::memory_order_relaxed); }

        /**
     * 从任意线程往界面推一行日志。
     * 会话层（ServerCore）在自己的线程里报事件，不能让它们直接写 stdout ——
     * stdout 由 emit() 独占，并发写会把两条 JSON 交错成一行垃圾，
     * 界面那边逐行解析就整条失败了。这里复用 out_mutex_ 串行化。
     */
        void push_log(const std::string &msg);

    private:
        void emit(const std::string &json);
        void handle_set(const std::string &payload);
        void handle_psk();
        /**
     * 只把 settings.json 认识的三项写回去（codec / fps / touch_enabled）。
     * 其余参数是运行期调整，不该被钉死成下次启动的默认值。
     */
        void persist_settings();
        /**
     * 状态推送线程体。只有状态**变化**时才发，且与上一条完全相同时跳过 ——
     * 每 0.4 秒刷一遍不变的 JSON 毫无价值，却会让界面日志面板被刷满。
     */
        void ticker_loop();
        /** 把当前状态序列化成一条 state 事件（不含换行）。 */
        [[nodiscard]] auto state_snapshot() const -> std::string;
        /**
     * 拼装配置快照本体，**不加锁**。给已经在持锁块内的调用方用，
     * 避免自锁（std::mutex 不可重入）。
     */
        [[nodiscard]] auto config_snapshot_locked() const -> std::string;
        /**
     * 读 ~/.config/tethrlink/psk。文件不存在或太短都返回空串 ——
     * 空串在界面上表示"还没生成过"，与"读失败"不作区分：
     * 两者对用户的下一步动作是同一个（点生成）。
     */
        [[nodiscard]] static auto read_psk() -> std::string;

        Backend &backend_;
        config::ServerConfig cfg_;
        // 端口在启动时就 bind 死了，运行期改不了。用户改端口时先记在这里，
        // 由 persist_settings 写进 settings.json，下次启动生效。
        std::uint16_t pending_port_ = 0;
        EventSink sink_;
        std::string deferred_notice_;
        std::mutex out_mutex_;
        std::atomic<bool> quit_{false};
        // started_ 同时被主线程（命令处理）和 ticker 线程（拼 state 快照）读写。
        // 用 atomic 而不是加锁：它只是一个布尔标志，没有需要和别的字段一起
        // 保持一致的复合状态，加锁反而要小心和 out_mutex_ 的嵌套顺序。
        std::atomic<bool> started_{false};
        // ticker 的等待用条件变量而不是 sleep：quit 时要能立刻叫醒它，
        // 否则进程退出会白白多等最多 0.4 秒，而界面那边已经认为它死了。
        std::mutex tick_mutex_;
        std::condition_variable tick_cv_;
        std::thread ticker_;
        // 保护 cfg_ 里会被 ticker 线程读的那几个字段（port / privacy_mode）。
        // ticker 每 0.4 秒拼一次快照，主线程随时可能在 set 里改它们；
        // 不加锁的话 C++ 内存模型下就是数据竞争，表现为界面偶尔显示
        // 一个过期的私密模式状态，且这种偶发问题几乎无法复现。
        mutable std::mutex cfg_mutex_;
    };

}  // namespace tethrlink::control
