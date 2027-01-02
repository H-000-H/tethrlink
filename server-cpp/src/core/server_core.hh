#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/audio_mute.hh"
#include "core/config.hh"
#include "core/expected.hh"
#include "core/frame_auth.hh"
#include "core/privacy.hh"
#include "core/refresh_boost.hh"
#include "net/audio_server.hh"
#include "net/p2p.hh"
#include "net/rudp_tunnel.hh"
#include "net/udp_channel.hh"
#ifdef TETHRLINK_ENABLE_CLIPBOARD
#include "net/clipboard_server.hh"
#endif
#include "net/discovery.hh"
#include "net/speedtest_server.hh"

/**
 * 前置声明而不是 include `app/stream_process.hpp`：这里只需要一个指针，
 * 而 core 层反过来依赖 app 层的头会让编译依赖变成一个环。
 */
namespace tethrlink::stream
{
    class StreamProcess;
}

namespace tethrlink::bridge
{
    class DesktopBridge;
}

namespace tethrlink::core
{

    /** 一路会话的协商结果。握手完成后填好，写进日志和 state。 */
    struct SessionInfo
    {
        std::string device_id;  // 16 字节的等价 hex
        std::string device_name;
        std::uint32_t screen_w = 0;  // 客户端上报的屏幕尺寸
        std::uint32_t screen_h = 0;
        int width = 0;  // 实际推流尺寸
        int height = 0;
        int fps = 60;
        std::string codec_name;             // "H.264" / "H.265"
        std::string pixel_format = "nv12";  // "nv12" / "p010" / "y444"
        std::uint8_t client_ext_caps = 0;   // TLX1 payload[9] 扩展能力位
        bool input_negotiated = false;
        // 客户端声明"光标我自己画"。为真时服务端要把合成器的光标藏掉，
        // 否则屏幕上会有两个指针（一个跟手、一个滞后半帧）。
        bool client_draws_cursor = false;
        bool mirror = false;

        // 客户端在握手扩展块里请求的码率（kbps）。0 = 没提要求，按链路推导。
        // 以前这里没有这两个字段，C++ 也就一直用 `default_bitrate_kbps()`
        // 硬算（1920×1080@90 × 0.07bpp ≈ 13 Mbps）。而客户端实际请求的是
        // 4~5 Mbps 量级，Python 版尊重这个请求（server_core.py 的
        // `self._config.bitrate = use_br`），C++ 却无视它 —— 结果码率高出
        // 两三倍，网络/解码跟不上，画面每秒出现 1~2 次 40~100ms 的空档。
        // 用户看到的是"指针/画面莫名其妙卡在某处"。
        int client_bitrate = 0;
        // 客户端开了「自适应网络」：此时上面那个码率字段的语义变成**底线**，
        // 不能拿它当固定码率去覆盖 config.bitrate（那会把 AUTO 顶掉）。
        bool client_adapt = false;
        // 自适应降档的硬底线（kbps）。0 表示客户端没指定，用默认 1500。
        int adapt_floor_kbps = 0;
        // 客户端要求「仅 TCP」（TLX1 flags bit2）。为真时 UDP 打洞一次都不等 ——
        // 它压根不会发 POKE。不存下来的话，client_thread 拿不到这个决定，
        // 每次都会白等一个打洞预算。
        bool client_tcp_only = false;
        // 客户端声明支持 RUDP XOR FEC（TLX1 flags bit4）。
        bool client_fec = false;
        /**
     * 客户端在握手扩展块里指定的编码偏好（0=自动，交回服务端配置）。
     * 旧 Python 版读这个字段（`parse_codec_preference` → 覆盖 codec）；C++ 版
     * 只读了 fps/码率/尺寸/标志，漏了它 —— 于是 App 里「编码」一栏选了
     * H.264/H.265 完全没用，服务端永远按自己 settings.json 的 codec 跑，
     * 且应答里的 codec 字节也是 cfg.codec 而不是实际协商结果。
     */
        proto::CodecPref client_codec = proto::CodecPref::Auto;
        // 握手阶段定下来的**实际**编码（已做本机能力回落）：应答里的 codec
        // 字节与 client_thread 拉管线都以它为准，保证"客户端按哪个解码器建"
        // 和"服务端实际编哪个"是同一个值。以前应答里写的是 cfg.codec ——
        // 配置 H.265 但本机没有 HEVC 编码器时，应答仍报 H.265，客户端按 HEVC
        // 去解 H.264 流，全黑。
        proto::CodecPref effective_codec = proto::CodecPref::H264;
        // 客户端声明接受 kControlSubtypeNotice 提醒（TLX1 flags bit5）。
        // 老客户端没这一位：绝不向它发 subtype=4，否则会被当成会话结束。
        bool client_wants_notice = false;
        // 需要推给客户端（Android）的编码器提醒掩码（proto::kNotice*）。
        std::uint8_t notice_mask = 0;
        // 客户端在 TLX1 可选 V4 尾部的自身公网 IPv4:port（握手前 STUN 得到，可多出口）。
        // 非空时服务端在打洞等待窗内主动向它们发 UDP 探针，打开严格 NAT 的入站过滤。
        std::vector<std::pair<std::string, std::uint16_t>> client_public_endpoints;
    };

    /**
 * 会话层对外暴露的回调。全部在会话线程里调用，实现方不要在里面阻塞。
 * 为什么要回调而不是直接改 ServerState：状态推送由控制层的 ticker 统一
 * 负责去重，会话层只报"事实变了"，不关心界面怎么显示。
 */
    struct SessionSink
    {
        std::function<void(const std::string &line)> log;
        std::function<void(const SessionInfo &info)> on_started;
        std::function<void()> on_stopped;
    };

    /**
 * 会话层。
 * **非拷贝**：它持有线程、锁与子进程句柄。
 */
    class ServerCore
    {
    public:
        ServerCore(config::ServerConfig cfg, SessionSink sink);
        ~ServerCore();

        ServerCore(const ServerCore &) = delete;
        auto operator=(const ServerCore &) -> ServerCore & = delete;

        /**
     * 在配置端口上监听并开始 accept。
     * 端口被占用时返回错误且**不顺延**：辅助通道是 P+1/+2/+3 按基址算的，
     * 主端口挪走会让三个辅助通道全绑到别人的端口上，症状是"主画面能连、
     * 声音剪贴板全无"，而日志里只有三行 INFO。
     */
        auto start() -> Status;

        void stop();

        [[nodiscard]] auto running() const noexcept -> bool
        {
            return running_.load(std::memory_order_relaxed);
        }

        /** 当前会话是否在推流。界面用它区分"服务在跑"和"有人在看"。 */
        [[nodiscard]] auto session_active() const -> bool;

        /** 最近一次会话的协商结果（没有会话时是默认值）。 */
        [[nodiscard]] auto last_session() const -> std::optional<SessionInfo>;

        /**
     * 更新"下次连接生效"的那几项配置（质量 / 朝向 / 帧率 / 编码 / 码率）。
     * ## 为什么必须走这里，而不能让调用方自己留一份 cfg
     * `ServerCore` 构造时**拷**了一份 cfg。控制层如果改自己那份副本，
     * 两份就分家了：界面上滑块动了、日志里也说"下次连接生效"，但下次
     * 连接读的还是构造时那份 —— 表现是"改了完全没反应"，而且不报错。
     * ## 线程边界
     * 这些字段在**会话线程**里读（握手阶段决定编码、起管线时算码率），
     * 而本函数由**控制线程**调用。所以内部持 `cfg_mutex_`：
     * 写整份、读整份，不做字段级同步 —— 逐字段加锁会让"读编码时读到
     * 新值、读码率时读回旧值"这种撕裂出现，而它们本来必须配套。
     */
        void update_config(const config::ServerConfig &cfg);

        /** 读一份当前配置的副本（持锁拷贝）。给控制层拼快照用。 */
        [[nodiscard]] auto config() const -> config::ServerConfig;

        /**
     * 会话层的实时运行计数（fps / dropped / overflows）。
     * 这三个值由 tlstream 的统计行驱动，只在**有会话时**更新；
     * 没有会话时是上一次会话结束时的残留 —— 调用方（适配层）负责
     * 在 on_stopped 里把它们清掉，不要把"上次的 fps"当成"现在的"。
     */
        [[nodiscard]] auto stream_state() const -> config::ServerState;

        /**
     * 应用隐私模式（关/开电脑这块屏的背光）。
     *
     * 三个入口都走它，保证"配置、界面状态、硬件"三者永远一致：
     * · 界面改（`update_config` 里发现 privacy_mode 变了）
     * · 平板改（`InputType::Privacy` → `on_privacy` 回调）
     * · 会话开始/结束（按配置应用 / 无条件恢复）
     *
     * 返回 false 表示背光没关成（没有可写设备、读不到当前亮度、备份存不下），
     * 但配置与界面状态仍会更新 —— 让用户至少看到"意图已记录"。
     */
        auto apply_privacy(bool on) -> bool;

        /** 把当前隐私状态转成带内信令发给客户端（经 tlstream，它是唯一帧写者）。 */
        void push_privacy_to_client(bool on);

    private:
        /** accept 循环线程体。 */
        void accept_loop();

        /** 单个客户端的完整生命周期。在自己的线程里跑。 */
        void client_thread(int conn_fd, std::string peer_ip);

        /**
     * 握手：读 hello → 读 TLX1 → 校验 → 派生密钥。成功返回应答要发的字节。
     * `keys` 是**出参**：会话密钥在握手阶段派生，但唯一的使用者是
     * 后面拉起 tlstream 的那一段。放进 SessionInfo 是不对的 ——
     * SessionInfo 会被写进 `last_session_` 并通过 `on_started` 交给
     * 界面层，把密钥放进去等于把它散播到所有读状态的地方。
     */
        auto handshake(int conn_fd, const std::string &peer_ip, SessionInfo &info,
                       std::string &reply, crypto::SessionKeys &keys,
                       const config::ServerConfig &cfg) -> Status;

        /** 抢会话锁。失败返回 false（调用方回 BUSY）；同已认证设备重连会自动驱逐旧僵尸会话。 */
        auto acquire_session_lock(std::string_view device_id = {}) -> bool;
        void release_session_lock();

        /** 看门狗：上一个会话收尾卡死时强行放锁。 */
        auto reap_stuck_teardown() -> bool;

        void log(const std::string &line);

        /**
     * 通知音频通道"采集目标变了"（声音路由切换后必须重启采集）。
     * 用锁保护 `audio_server_`：会话线程（0x07 切换）和 stop() 线程
     * 都会碰这个 unique_ptr，不加锁的话 stop() 里那次 reset 可能正好
     * 落在会话线程取指针和调用之间 —— 典型 use-after-free，而且只在
     * "一边断开一边切路由"这种竞态下才复现。
     */
        auto invalidate_audio_capture() noexcept -> void;

        // 配置本体 + 保护它的锁。
        // `cfg_` **只在持 cfg_mutex_ 时碰**：控制线程通过 update_config()
        // 整份写，会话线程在 client_thread 入口整份拷一份快照，start()
        // 只取 port。三处都持锁，不存在读到一半被改的情况。
        config::ServerConfig cfg_;
        mutable std::mutex cfg_mutex_;

        SessionSink sink_;

        std::atomic<bool> running_{false};

        // 「自适应降帧」得出的帧率上限，对**下一次连接**生效。
        // 为什么不是当前会话即时生效：改帧率必须重新协商编码器 caps，
        // 实测在活跃管线里改 caps 会让编码器停摆（帧数卡住、输出 0 fps）。
        // 所以退一步：本会话记下"这台链路撑不住 90fps"，下一次连接直接
        // 从更低的上限起步。0 = 没有降过。
        std::atomic<int> adaptive_fps_cap_{0};
        /** 自适应降帧记录时间（steady_clock ms），120s 后过期，避免一次抖动永久锁低帧率。 */
        std::atomic<std::int64_t> adaptive_fps_cap_at_ms_{0};
        // 扩展像素格式回退掩码：bit0 = p010 曾 0 帧失败，bit1 = y444 曾 0 帧失败。
        std::atomic<int> blocked_pixfmt_mask_{0};

        // 客户端 1Hz 上报的 RUDP 链路拥塞快照（InputType::LinkStats 0x0C）。
        std::atomic<int> client_rtt_p95_ms_{0};
        std::atomic<std::uint64_t> client_drop_accum_{0};
        std::atomic<std::uint64_t> client_nack_accum_{0};
        std::atomic<std::uint64_t> client_link_stats_seq_{0};
        int listen_fd_ = -1;
        std::thread accept_thread_;

        // 局域网播报器。start() 起、stop() 停。
        // 缺了它客户端就扫不到服务端（界面显示"没有可连接的服务器"），
        // 而端口其实是通的 —— 这个症状极易被误判成"服务端没启动"或
        // "配对失败"。见 net/discovery.hpp 里 Broadcaster 的说明。
        std::unique_ptr<net::Broadcaster> broadcaster_;

        // 音频转发（客户端 51140）。
        // net/audio_server.cc 和 audio_capture.cc 都写好了（含 pw-record /
        // parec 双后端、默认 sink 解析），但 server-cpp 从来没启动过它 ——
        // 于是 C++ 后端**完全没有声音**，客户端一直报
        // "音频失败: ECONNREFUSED 51140"。Python 是在 server_core.py 里用
        // 线程起 AudioServer 的。
        // 采集目标传空串：make_pipewire_capture 会把它换成
        // `@DEFAULT_AUDIO_SINK@`，对 parec 和 pw-record 都是确定行为。
        std::unique_ptr<::tethrlink::aux::AudioServer> audio_server_;

        /**
     * 剪贴板通道（主端口 +2）。**编译期可选**，见 CMakeLists 里的
     * `TETHRLINK_ENABLE_CLIPBOARD`（默认开）。
     *
     * 走 X11 XFixes 3.0 常驻事件驱动，零 spawn、零轮询；关掉它的唯一理由是
     * 在有 X 依赖的精简环境里做安全阀（`-DTETHRLINK_ENABLE_CLIPBOARD=OFF`）。
     */
#ifdef TETHRLINK_ENABLE_CLIPBOARD
        std::unique_ptr<::tethrlink::aux::ClipboardServer> clipboard_server_;
#endif

        // 输入法文本粘贴注入用的剪贴板写入与防回环登记（与 ClipboardIo 共享后端）。
        // 在 start() 建剪贴板服务前填好、stop() 清空；不受 TETHRLINK_ENABLE_CLIPBOARD
        // 开关影响声明（关闭时为空，文本注入回退 Ctrl+Shift+U hex）。
        std::function<bool(std::string_view)> paste_clipboard_write_;
        std::function<void(std::string_view)> paste_clipboard_mark_;

        // 声音路由器：pactl 建/拆不出声的虚拟声卡，决定"电脑响不响"。
        // 与 audio_server_ 是**两件事**：
        // · audio_server_ 负责把声音推给平板（通道、加密、帧）
        // · 这里负责本机播放落在哪块声卡上
        // 以前 C++ 只有判定函数（core/audio_mute.cc），没有任何执行代码，
        // 于是客户端那个「🔊 手机 / 🔊 两边」开关完全无效 —— 服务端收到
        // 0x07 就丢，电脑一直在响。默认路由是"只给手机"：建虚拟声卡、
        // 把默认输出切过去，物理音箱自然没有输入；采集读虚拟声卡的
        // monitor，仍是满幅信号，所以平板那边照样有声音。
        ::tethrlink::core::AudioRouter audio_router_;

        // 投屏期间把平板面板下限顶到 120Hz（adb），断开还原。
        // 这个类原来只有纯判定和状态机，既没有 adb 执行器也没有调用点，
        // 所以 C++ 后端从来没做过这件事 —— Python 一直在做。平板停在 60Hz
        // 时，90fps 的流会被面板"抽帧"，看起来就是"帧率上不去、不够顺"。
        ::tethrlink::core::RefreshBoost refresh_boost_{::tethrlink::core::make_refresh_io()};

        /**
     * 隐私模式：关掉电脑这块屏的背光，采集与声音继续。
     *
     * 状态**不放这里**，只信 `cfg_.privacy_mode`（那是持久化的那一份）+
     * 落盘的备份文件（进程重启后还要知道自己上次关过屏）。这个上下文只负责
     * 接触 sysfs，可以安全地被多个线程共用。
     */
        ::tethrlink::privacy::SysfsContext privacy_ctx_{::tethrlink::privacy::system_context()};

        // 测速端点（端口 +1，默认 51138）。
        // 以前 C++ 只把它做成 `tethrlink-server speedtest` 子命令，主服务
        // 从来不启动它 —— 客户端点「测速并推荐配置」直接吃 ECONNREFUSED。
        // 随主服务一同启动的独立吞吐测速端口（P+1）。
        std::unique_ptr<::tethrlink::net::SpeedtestServer> speedtest_;
        mutable std::mutex audio_mutex_;  // 保护 audio_server_ 指针本身

        // 活跃会话线程计数 + 条件变量：stop() 关闭监听后等待会话收尾归零，
        // 保证 Mutter ScreenCast/RemoteDesktop 与进程内视频管线干净拆除、不留幻影屏。
        std::mutex stop_mu_;
        std::mutex sessions_mutex_;
        std::condition_variable sessions_cv_;
        int active_sessions_ = 0;
        // 跟踪所有已创建的会话线程与未关闭的客户端 fd：stop() 必须 join 干净，
        // 不能留下 detach 游离线程在 ServerCore 析构后继续访问成员。
        std::vector<std::thread> client_threads_;
        std::vector<int> client_fds_;
        void close_client_fd(int fd) noexcept;

        // 会话锁。用 mutex + 手写 owner 而不是 try_lock：需要记录"谁持有"
        // 和"何时开始收尾"，才能区分"有活人在用"和"上一会话卡死了"。
        std::mutex session_mutex_;
        std::mutex session_wait_mu_;
        std::condition_variable session_wait_cv_;
        std::mutex session_loop_mu_;
        std::condition_variable session_loop_cv_;
        std::mutex active_device_mu_;
        std::string active_device_id_;
        std::atomic<int> session_owner_thread_{0};
        std::atomic<std::int64_t> session_acquired_at_{0};  // steady_clock 毫秒
        std::atomic<std::int64_t> teardown_started_at_{0};  // 0 = 未进入收尾

        /**
     * 会话线程的活体心跳，等待循环里每轮（200ms）刷新。
     *
     * 存在的唯一目的是把"正在流式"和"线程死了"分开。原来用
     * `now - session_acquired_at_` 判卡死，那对**任何运行超过宽限期的正常
     * 会话**都成立 —— 于是客户端每次重连都会把好会话误标成"收尾中"，
     * 后续连接全部 BUSY，实测 3 秒的重连被拖成 16 秒进不去。
     */
        std::atomic<std::int64_t> session_heartbeat_at_{0};  // 0 = 尚未进入等待循环

        /**
     * 看门狗驱逐标记。置位后会话线程自己走收尾并放锁 ——
     * 跨线程 unlock 是 UB，只能请它自己退。
     */
        std::atomic<bool> session_evict_{false};

        /**
     * 对端长时间不读（视频管线发送持续阻塞 >= 5s 连续 2 秒）时由统计线程置位，
     * 会话主循环看到后主动结束会话并释放锁，避免重连吃 BUSY。
     */
        std::atomic<bool> session_peer_dead_{false};

        /**
     * 当前活跃会话的进程内视频管线指针（无会话时为空）。
     * 供控制线程实时下发隐私状态带内信令（subtype=2）与关键帧请求；须在锁内判空。
     */
        std::mutex live_stream_mutex_;
        ::tethrlink::stream::StreamProcess *live_stream_ = nullptr;
        ::tethrlink::bridge::DesktopBridge *live_bridge_ = nullptr;
        bool live_client_wants_input_ = false;
        bool live_client_wants_notice_ = false;

        mutable std::mutex info_mutex_;
        std::optional<SessionInfo> last_session_;

        // 运行态每秒快照（fps / dropped / overflows），由进程内视频管线统计事件驱动更新。
        mutable std::mutex state_mutex_;
        config::ServerState state_;

        // ── UDP 直连（P2P）────────────────────────────────────────────────
        // 进程级：整个运行期间持有，打完洞后交给隧道（所有权移交），
        // 会话结束时再重建 —— 见 _release_udp_main_channel 的教训。
        int udp_fd_ = -1;
        // 最近一次探测到的打洞坐标（给握手应答那一行用）。
        std::optional<net::PeerCoordinate> udp_coord_;
        // 已证明打不通的客户端 → 跳过打洞等待的截止时刻（秒，单调时钟）。
        // 用户可能换网络，所以有 TTL（300s）。
        std::map<std::string, double> udp_skip_until_;

        /** 打开（或重新打开）主通道的 UDP 侧并刷新坐标。失败只降级，不影响 TCP。 */
        void open_udp_channel(bool run_stun = true);
        /** 会话结束后重建 UDP socket（所有权被隧道拿走时尤其必须）。 */
        void release_udp_channel();
        /**
     * 等客户端打洞并把隧道建起来。成功返回 true 并给出隧道；失败返回 false。
     * 只在会话线程调用；调用前应答必须已 sendall 出去。
     */
        auto attach_udp_tunnel(const std::string &device_name, const std::string &client_ip,
                               const crypto::SessionKeys &keys,
                               std::unique_ptr<net::RudpTunnel> &out_tunnel, int tcp_fd = -1,
                               bool enable_fec = false, std::function<void()> on_keyframe = {},
                               std::function<void(int, int, int)> on_link_stats = {},
                               const std::vector<std::pair<std::string, std::uint16_t>>
                                   &client_public_endpoints = {}) -> bool;

        /** 统计事件消费 + ABR 自适应码率/画质控制器循环（独立运行在 stats_thread 上）。 */
        void run_stream_stats_loop(std::atomic<bool> &stats_stop, stream::StreamProcess *proc_ptr,
                                   int start_kbps, int max_kbps, int floor_kbps, int out_width,
                                   const std::string &stat_peer_ip, int max_fps_field,
                                   int wide_field, bool adapt_fps_field, int conn_fd,
                                   net::RudpTunnel *tunnel_ptr, bool is_jpeg, int start_quality,
                                   const std::string &use_pixfmt);
    };

}  // namespace tethrlink::core
