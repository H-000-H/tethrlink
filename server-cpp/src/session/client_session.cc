#include "core/server_core.hh"

#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <unistd.h>

extern char **environ;

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "app/desktop_bridge.hh"
#include "app/stream_process.hh"
#include "core/capture_encoder.hh"
#include "core/constants.hh"
#include "core/session_control.hh"
#include "core/display_detect.hh"
#include "core/encoder.hh"
#include "core/encoder_probe.hh"
#include "core/privacy.hh"
#include "core/settings.hh"
#include "net/rudp_tunnel.hh"
#include "platform/linux/display_wake.hh"
#include "platform/linux/sleep_inhibitor.hh"
#include "proto/protocol_ext.hh"
#include "session/session_internal.hh"

namespace tethrlink::core
{

    void ServerCore::client_thread(int conn_fd, std::string peer_ip)
    {
        SessionInfo info;
        std::string reply;
        bool got_lock = false;

        const config::ServerConfig cfg = [this] {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            return cfg_;
        }();

        crypto::SessionKeys keys{};
        auto bridge_owner = std::unique_ptr<bridge::DesktopBridge>();
        platform::SleepInhibitor sleep_inhibitor;
        // 会话级控制协程调度器（Boost.Asio awaitable/co_spawn，缺 Boost 时回退标准库队列）：
        // 把声音路由/隐私屏/电源等阻塞副作用从输入线程挪走，输入线程只投递立即返回。
        SessionControl control_exec("tl-session-control");

        struct Guard
        {
            ServerCore &self;
            int fd;
            bool &locked;
            std::vector<std::unique_ptr<stream::StreamProcess>> *procs;
            std::unique_ptr<bridge::DesktopBridge> *bridge_slot;
            std::atomic<bool> *stats_stop;
            std::thread *stats_thread;
            std::unique_ptr<net::RudpTunnel> *tunnel_slot;
            SessionControl *control_exec;
            ~Guard()
            {
                // 先注销 UDP 带内输入回调（阻塞等在途注入返回），再拆除桌面桥，防止悬空引用。
                if (tunnel_slot != nullptr && *tunnel_slot)
                    (*tunnel_slot)->set_on_input({});
                if (bridge_slot != nullptr && *bridge_slot)
                {
                    (*bridge_slot)->shutdown();
                    bridge_slot->reset();
                }
                // 输入线程已停，排空控制协程后再恢复音频/退出，避免任务访问已析构对象。
                if (control_exec != nullptr)
                    control_exec->flush();
                self.audio_router_.restore();
                self.refresh_boost_.boost_off();
                {
                    std::lock_guard<std::mutex> lock(self.live_stream_mutex_);
                    self.live_stream_ = nullptr;
                    self.live_bridge_ = nullptr;
                    self.live_client_wants_input_ = false;
                    self.live_client_wants_notice_ = false;
                }
                if (stats_stop != nullptr)
                    stats_stop->store(true, std::memory_order_relaxed);
                // 先停管线唤醒阻塞在 next_event() 的统计线程，再 join，最后销毁 procs，
                // 避免统计线程仍持有 proc_ptr 时对象被析构。
                if (procs != nullptr)
                    for (auto &p : *procs)
                        p->terminate();
                if (stats_thread != nullptr && stats_thread->joinable())
                    stats_thread->join();
                if (procs != nullptr)
                    procs->clear();
                if (tunnel_slot != nullptr && *tunnel_slot)
                {
                    (*tunnel_slot)->stop(true);
                    tunnel_slot->reset();
                }
                if (locked)
                    self.release_udp_channel();
                if (fd >= 0)
                    self.close_client_fd(fd);
                if (locked)
                    self.release_session_lock();
            }
        };

        std::vector<std::unique_ptr<stream::StreamProcess>> procs;
        std::atomic<bool> stats_stop{false};
        std::thread stats_thread;
        std::unique_ptr<net::RudpTunnel> udp_tunnel;
        Guard guard{*this,         conn_fd,     got_lock,      &procs,
                    &bridge_owner, &stats_stop, &stats_thread, &udp_tunnel, &control_exec};

        detail::set_socket_timeouts(conn_fd, detail::kHandshakeTimeout);

        if (auto st = handshake(conn_fd, peer_ip, info, reply, keys, cfg); !st.is_ok())
        {
            log("握手失败：" + st.error().message);
            return;
        }

        if (!acquire_session_lock(info.device_id))
        {
            log("拒绝连接（BUSY）：已有会话在运行");
            (void)::send(conn_fd, proto::kMagicBusy.data(), proto::kMagicBusy.size(), MSG_NOSIGNAL);
            return;
        }
        got_lock = true;

        // 息屏状态下先点亮主机显示器并重置空闲计时：避免建屏/首帧采到黑屏，
        // 也让锁屏界面显示出来供对端输入密码解锁（对应 Windows 的 wake_display_on_connect）。
        (void)platform::wake_display([this](const std::string &msg) { log(msg); });

        // ── 从这一刻起，本线程独占这条会话 ────────────────────────────────────
        const int fps = info.fps;
        const bool is_wide = detail::peer_is_wide(peer_ip);
        const double bpp = is_wide ? 0.07 : 0.1;
        int kbps = cfg.bitrate > 0 ? cfg.bitrate :
                                     enc::default_bitrate_kbps(info.width, info.height, fps, bpp);
        if (info.client_bitrate > 0)
        {
            const int cap = cfg.bitrate > 0 ? cfg.bitrate : 0;
            const int use = cap > 0 ? std::min(cap, info.client_bitrate) : info.client_bitrate;
            if (use != kbps)
            {
                log("客户端请求 " + std::to_string(info.client_bitrate) + " kbps → 本次按 "
                    + std::to_string(use) + " kbps（服务端"
                    + (cap > 0 ? "上限 " + std::to_string(cap) : std::string("AUTO，不截断"))
                    + "）");
            }
            kbps = use;
        }
        const int derived_kbps = kbps;
        // 客户端启用自适应时，如果直接按链路推导上限（跨网 HEVC 1080p 约 8.7 Mbps）起播，
        // 会把 Tailscale/移动热点这类 3~5 Mbps 的链路瞬间打满：首帧 IDR 丢包 → 黑屏 →
        // 反复关键帧请求 → 再丢包 → 发送队列积压甚至断开。跨网自适应统一从客户端配置的
        // 码率底线起步，稳定后再由 ABR 慢慢上探到推导上限。
        if (info.client_adapt && is_wide && info.adapt_floor_kbps > 0
            && derived_kbps > info.adapt_floor_kbps)
        {
            log("跨网自适应：起始码率按底线 " + std::to_string(info.adapt_floor_kbps)
                + " kbps 起步（上限 " + std::to_string(derived_kbps) + " kbps，稳定后逐步上探）");
            kbps = info.adapt_floor_kbps;
        }
        // 跨网段/Tailscale 中继拉长自然 GOP（10 秒）：丢包仍由客户端 on_keyframe 立刻补 IDR，
        // 避免无丢包时每 4 秒硬插一个关键帧在 Wi-Fi 上造成周期性微卡顿。
        const int gop_frames = is_wide ? (fps * 10) : fps;
        // NVENC 直接关闭周期性自然 IDR：日志里每 10 秒一次关键帧会把一帧 intra 编码
        // 塞进很小的 VBV，导致画面周期性「糊一下」。丢包/手工刷新时客户端会发
        // RequestKeyframe，服务端 force-key-unit 立刻补一个 IDR，不依赖定时关键帧。
        const int nv_gop_frames = -1;
        enc::EncoderConfig enc_cfg{
            .bitrate_kbps = kbps,
            .gop_length = is_wide ? (fps * 10) : (fps * 2),
            .rate_control = std::string(enc::rc::kCbr),
            .low_latency = true,
            .fps = fps,
        };

        proto::CodecPref use_codec = info.effective_codec;
        std::optional<enc::EncoderSpec> spec;
        if (use_codec == proto::CodecPref::H265)
        {
            if (const auto hevc = probe::hevc_encoder_element())
            {
                spec = enc::EncoderSpec{};
                spec->element = *hevc;
                spec->is_hardware = true;
                const bool is_nv = spec->element.starts_with("nv");
                const auto add = [&spec](std::string k, std::string v) {
                    spec->props.emplace_back(std::move(k), std::move(v));
                };
                add("bitrate", std::to_string(kbps));
                add(is_nv ? "gop-size" : "key-int-max",
                    std::to_string(is_nv ? nv_gop_frames : gop_frames));
                if (is_nv)
                {
                    // 限顶 VBR + P4 low-latency + ≥1200 kbit VBV：
                    // 静止桌面自动降码率不塞爆无线/跨网队列，动态/IDR 保留 1.3x 突发余量且
                    // VBV 下限 >=150KB，彻底消除低码率下 CBR+小 VBV 把关键帧压到 QP50 花屏/马赛克。
                    add("rc-mode", "vbr");
                    add("max-bitrate", std::to_string(std::max(kbps + 500, kbps * 130 / 100)));
                    add("preset", "p4");
                    add("tune", "low-latency");
                    add("zerolatency", "true");
                    add("spatial-aq", "true");
                    add("aq-strength", "8");
                    add("rc-lookahead", "0");
                    add("nonref-p", "true");
                    add("vbv-buffer-size",
                        std::to_string(std::max(1200, kbps * 12 / std::max(1, fps))));
                }
                else
                {
                    add("rate-control", "cbr");
                    // vah265enc 的 mbbrc 是 GstVaFeature 枚举而不是布尔值，
                    // 传 "true" 会让 gst_parse_launch 属性设置失败、编码器元素
                    // 缺失，会话直接 not-linked 黑屏；默认 auto 即可，不要传。
                    add("target-usage", "7");
                }
                spec->rate_control = std::string(is_nv ? enc::rc::kVbr : enc::rc::kCbr);
            }
            else
            {
                log("要 H.265 但本机没有 HEVC 编码器 → 本次用 H.264");
                spec = capture::select_encoder(enc_cfg, info.width, info.height);
            }
        }
        else if (use_codec == proto::CodecPref::Av1)
        {
            if (const auto av1 = probe::av1_encoder_element())
            {
                spec = enc::EncoderSpec{};
                spec->element = *av1;
                spec->is_hardware = av1->starts_with("nv");
                const bool is_nv = spec->element.starts_with("nv");
                const auto add = [&spec](std::string k, std::string v) {
                    spec->props.emplace_back(std::move(k), std::move(v));
                };
                if (is_nv)
                {
                    add("bitrate", std::to_string(kbps));
                    add("max-bitrate", std::to_string(std::max(kbps + 500, kbps * 130 / 100)));
                    add("gop-size", std::to_string(is_nv ? nv_gop_frames : gop_frames));
                    add("rc-mode", "vbr");
                    add("preset", "p4");
                    add("tune", "low-latency");
                    add("zerolatency", "true");
                    add("spatial-aq", "true");
                    add("aq-strength", "8");
                    add("rc-lookahead", "0");
                    add("nonref-p", "true");
                    add("vbv-buffer-size",
                        std::to_string(std::max(1200, kbps * 12 / std::max(1, fps))));
                }
                else
                {
                    add("target-bitrate", std::to_string(kbps));
                    add("max-bitrate", std::to_string(kbps));
                    add("intra-period-length", std::to_string(gop_frames));
                    add("preset", "10");
                    add("parameters-string", "pred-struct=1:rtc=1:aq-mode=2");
                }
                spec->rate_control = std::string(enc::rc::kCbr);
            }
            else
            {
                log("要 AV1 但本机没有 AV1 编码器 → 本次用 H.264");
                use_codec = proto::CodecPref::H264;
                info.effective_codec = proto::CodecPref::H264;
                info.codec_name = "H.264";
                spec = capture::select_encoder(enc_cfg, info.width, info.height);
            }
        }
        else if (use_codec == proto::CodecPref::Jpeg)
        {
            if (const auto jpeg_el = probe::jpeg_encoder_element())
            {
                const int jpeg_q = std::min(cfg.quality, detail::kJpegQualityCap);
                if (jpeg_q != cfg.quality)
                {
                    log("JPEG 画质 " + std::to_string(cfg.quality) + " 超出链路安全上限 → 本次按 "
                        + std::to_string(jpeg_q));
                }
                spec = enc::EncoderSpec{};
                spec->element = *jpeg_el;
                spec->is_hardware = jpeg_el->starts_with("va");
                spec->rate_control = "quality";
                spec->props.emplace_back("quality", std::to_string(jpeg_q));
            }
            else
            {
                log("要 JPEG 但本机没有 JPEG 编码器 → 本次用 H.264");
                use_codec = proto::CodecPref::H264;
                info.effective_codec = proto::CodecPref::H264;
                info.codec_name = "H.264";
                spec = capture::select_encoder(enc_cfg, info.width, info.height);
            }
        }
        else
        {
            spec = capture::select_encoder(enc_cfg, info.width, info.height);
        }

        if (!spec && use_codec != proto::CodecPref::H265)
        {
            log("⚠ 没有任何编码器能在 " + std::to_string(info.width) + "×"
                + std::to_string(info.height) + " 下工作");
            return;
        }
        log(capture::describe(spec, kbps, cfg.bitrate > 0 ? "configured" : "derived"));

        if (::send(conn_fd, reply.data(), reply.size(), MSG_NOSIGNAL) < 0)
        {
            log("发送握手应答失败：" + std::string(std::strerror(errno)));
            return;
        }

        // ── UDP 打洞（P2P 视频直连）──────────────────────────────────────────
        // UDP 与 TCP 两条关键帧请求通道共用节流时间戳：高延迟中继（如 400ms+ DERP）
        // 下避免每 400ms 叠加一个大 IDR 把链路彻底堵死成 0 帧；局域网仍保持 400ms 快速恢复。
        struct KeyframeGate
        {
            std::atomic<std::int64_t> last_sent_ms{0};
            std::atomic<std::int64_t> backoff_ms{0};
        };
        auto kf_gate = std::make_shared<KeyframeGate>();
        auto trigger_keyframe = [this, kf_gate, is_wide](bool log_tcp) {
            const auto now = detail::now_ms();
            const int rtt_p95 = client_rtt_p95_ms_.load(std::memory_order_relaxed);
            // 关键帧冷却必须远小于解码器的等待门限：之前跨网最小 1000ms、上浮到 2200ms，
            // 导致 82ms 链路上一旦丢一帧就要等 1~2 秒才有 IDR，画面直接变成 PPT。
            // 客户端本身有 250~350ms 请求节流，这里跨网 350ms / 局域网 400ms 足够防风暴。
            const std::int64_t min_cd = is_wide ? 350 : 400;
            std::int64_t cooldown =
                std::clamp<std::int64_t>(static_cast<std::int64_t>(rtt_p95) * 3 / 4, min_cd, 900);
            const std::int64_t backoff = kf_gate->backoff_ms.load(std::memory_order_relaxed);
            if (backoff > cooldown)
                cooldown = backoff;
            auto prev = kf_gate->last_sent_ms.load(std::memory_order_relaxed);
            if (prev > 0 && now - prev < cooldown)
                return;
            if (!kf_gate->last_sent_ms.compare_exchange_strong(prev, now, std::memory_order_relaxed))
                return;
            if (is_wide && prev > 0)
            {
                const std::int64_t gap = now - prev;
                // 退避上限按链路延迟分档：真正的高延迟中继（RTT>=220ms）退到 1.4 秒，
                // 像 Tailscale 直连（RTT 100ms 左右）只退到 700ms。直连丢一帧若退到 1.4 秒，
                // 解码器等 IDR 的整段时间画面就停在上一帧，统计出来只剩 1 FPS。
                const std::int64_t max_backoff = rtt_p95 >= 220 ? 1400 : 700;
                if (gap < 1200)
                {
                    // 连续请求退避：上一次 IDR 发出后不到 1.2 秒又来要关键帧，说明那张 IDR
                    // 大概率没被完整解码（拥塞丢包/发送队列积压）。继续每 350ms 重发一张
                    // 100KB+ 的 IDR 会把有效码率翻倍，把丢包链路彻底打死成死循环；
                    // 逐步退避，让队列排空后再补关键帧。
                    kf_gate->backoff_ms.store(
                        std::min<std::int64_t>(max_backoff, std::max(cooldown, min_cd) * 2),
                        std::memory_order_relaxed);
                }
                else if (gap > 2000)
                {
                    kf_gate->backoff_ms.store(0, std::memory_order_relaxed);
                }
            }
            std::lock_guard<std::mutex> lock(live_stream_mutex_);
            if (live_stream_ != nullptr && live_stream_->alive())
            {
                const bool ok = live_stream_->request_keyframe();
                if (ok && log_tcp)
                    log("收到客户端关键帧请求 → 已下发视频管线");
            }
        };

        {
            const bool client_tcp_only = info.client_tcp_only;
            if (udp_fd_ >= 0 && !client_tcp_only)
            {
                auto on_kf = [trigger_keyframe] { trigger_keyframe(false); };
                auto on_ls = [this](int rtt_p95_ms, int drop_delta, int nack_delta) {
                    client_rtt_p95_ms_.store(rtt_p95_ms, std::memory_order_relaxed);
                    if (drop_delta > 0)
                    {
                        client_drop_accum_.fetch_add(static_cast<std::uint64_t>(drop_delta),
                                                     std::memory_order_relaxed);
                    }
                    if (nack_delta > 0)
                    {
                        client_nack_accum_.fetch_add(static_cast<std::uint64_t>(nack_delta),
                                                     std::memory_order_relaxed);
                    }
                    client_link_stats_seq_.fetch_add(1, std::memory_order_release);
                };
                (void)attach_udp_tunnel(info.device_name, peer_ip, keys, udp_tunnel, conn_fd,
                                        info.client_fec, std::move(on_kf), std::move(on_ls),
                                        info.client_public_endpoints);
                if (udp_tunnel != nullptr)
                    udp_tunnel->update_pacing_kbps(kbps);
            }
            else if (client_tcp_only)
            {
                log("客户端要求仅 TCP —— 跳过 UDP 等待");
            }
        }

        // ── 连接桌面桥（虚拟屏 + 输入配对）────────────────────────────────────
        if (!bridge::bridge_available())
        {
            log("✗ desktop-bridge 不可用");
            return;
        }

        const auto log_sink = [this](int level, const std::string &msg) {
            const char *mark = level >= 3 ? "✗ " : (level == 2 ? "⚠ " : "");
            log(std::string("  [bridge] ") + mark + msg);
        };

        auto connected = bridge::DesktopBridge::connect(log_sink);
        if (!connected.is_ok())
        {
            log("✗ 连接 desktop-bridge 失败：" + connected.error().message);
            return;
        }
        bridge_owner = std::make_unique<bridge::DesktopBridge>(std::move(*connected));

        bridge::SessionSpec bspec;
        bspec.width = info.width;
        bspec.height = info.height;
        bspec.fps = info.fps;
        bspec.want_input = info.input_negotiated;
        bspec.paste_clipboard_write = paste_clipboard_write_;
        bspec.paste_clipboard_mark = paste_clipboard_mark_;
        bspec.cursor = info.client_draws_cursor ? 0 : 1;
        bspec.mirror = info.mirror;
        bspec.keys = keys;

        if (info.mirror)
        {
            if (const auto conn = display::detect_primary_connector(); conn.has_value())
                bspec.connector = *conn;
            else
                log("⚠ 镜像模式探测不到主屏 connector，建会话大概率会失败");
        }
        bspec.setup_timeout_ms = 10000;

        // 控制类回调全部投递到串行协程调度器：输入线程只做 co_spawn 投递，不阻塞，
        // 工作线程按 FIFO 依次恢复协程执行，保证隐私/音效/电源操作顺序不被打乱。
        bspec.on_audio_route = [this, &control_exec](int mode) {
            control_exec.post([this, mode] {
                const bool ok = audio_router_.apply(mode);
                std::string msg =
                    "声音路由切换："
                    + std::string(mode == kAudioRoutePhoneOnly ? "只有手机有声" : "电脑和手机都有声");
                if (!ok)
                    msg += "（失败：" + audio_router_.last_error() + "）";
                else if (mode == kAudioRoutePhoneOnly)
                    msg += "（已切到虚拟声卡，电脑静音、采集不受影响）";
                else
                    msg += "（物理声卡恢复输出）";
                log(msg);
                invalidate_audio_capture();
            });
        };

        bspec.on_privacy = [this, &control_exec](bool on) {
            control_exec.post([this, on] { (void)apply_privacy(on); });
        };

        bspec.on_power = [this, &control_exec, &sleep_inhibitor,
                          bridge_ptr = bridge_owner.get()](int action) {
            control_exec.post([this, action, bridge_ptr, &sleep_inhibitor] {
                if (action == 5)
                {
                    log("收到客户端安全组合键指令：Ctrl+Alt+Del");
                    if (bridge_ptr != nullptr)
                        bridge_ptr->inject_sas();
                    return;
                }
                const char *bin = nullptr;
                const char *arg1 = nullptr;
                const char *label = nullptr;
                switch (action)
                {
                case 1:
                    bin = "systemctl";
                    arg1 = "reboot";
                    label = "重启";
                    break;
                case 2:
                    bin = "systemctl";
                    arg1 = "poweroff";
                    label = "关机";
                    break;
                case 3:
                    bin = "loginctl";
                    arg1 = "lock-session";
                    label = "锁屏";
                    break;
                case 4:
                    // 用户主动要求睡眠：先放掉会话级与常驻防挂起抑制，
                    // 否则 logind 会拒绝本次挂起；常驻抑制 5 秒后自动恢复。
                    sleep_inhibitor.release();
                    platform::service_keep_awake_pause(5);
                    bin = "systemctl";
                    arg1 = "suspend";
                    label = "睡眠";
                    break;
                default: return;
                }
                log(std::string("收到客户端系统/电源指令：") + label + " (" + bin + " " + arg1
                    + ")");
                posix_spawn_file_actions_t acts;
                posix_spawn_file_actions_init(&acts);
                posix_spawn_file_actions_addopen(&acts, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
                posix_spawn_file_actions_addopen(&acts, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
                posix_spawn_file_actions_addopen(&acts, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
                char *argv[] = {const_cast<char *>(bin), const_cast<char *>(arg1), nullptr};
                pid_t pid = -1;
                const int rc = ::posix_spawnp(&pid, bin, &acts, nullptr, argv, environ);
                posix_spawn_file_actions_destroy(&acts);
                if (rc != 0)
                    log(std::string("系统/电源指令执行失败（posix_spawn: ") + std::strerror(rc)
                        + "）");
            });
        };

        bspec.on_request_keyframe = [trigger_keyframe] { trigger_keyframe(true); };

        if (const auto route = detail::resolve_audio_route(); route.has_value())
        {
            if (audio_router_.apply(*route))
            {
                invalidate_audio_capture();
                log(std::string("声音路由：")
                    + (*route == kAudioRoutePhoneOnly ?
                           "只有手机有声（已切到虚拟声卡，物理音箱不出声）" :
                           "电脑和手机都有声"));
            }
            else
            {
                log("⚠ 声音路由准备失败：" + audio_router_.last_error() + "（电脑仍会出声）");
            }
        }
        else
        {
            (void)audio_router_.apply(kAudioRouteBoth);
            log("声音路由：设置里关掉了本机静音（mute_host=false），两边都出声");
        }

        if (refresh_boost_.boost_on())
            log("已将平板面板下限设为 120Hz（投屏期间）");

        client_rtt_p95_ms_.store(0, std::memory_order_relaxed);
        client_drop_accum_.store(0, std::memory_order_relaxed);
        client_nack_accum_.store(0, std::memory_order_relaxed);
        client_link_stats_seq_.store(0, std::memory_order_relaxed);
        bspec.on_link_stats = [this, tunnel_ptr = udp_tunnel.get()](int rtt_p95_ms, int drop_delta,
                                                                    int nack_delta) {
            client_rtt_p95_ms_.store(rtt_p95_ms, std::memory_order_relaxed);
            if (tunnel_ptr != nullptr)
                tunnel_ptr->report_client_stats(rtt_p95_ms, drop_delta);
            if (drop_delta > 0)
            {
                client_drop_accum_.fetch_add(static_cast<std::uint64_t>(drop_delta),
                                             std::memory_order_relaxed);
            }
            if (nack_delta > 0)
            {
                client_nack_accum_.fetch_add(static_cast<std::uint64_t>(nack_delta),
                                             std::memory_order_relaxed);
            }
            client_link_stats_seq_.fetch_add(1, std::memory_order_release);
        };

        const auto outcome = bridge_owner->attach(conn_fd, bspec);
        if (outcome.kind == bridge::AttachOutcome::Kind::Busy)
        {
            log("拒绝连接（BUSY）：desktop-bridge 报告 —— "
                + (outcome.reason.empty() ? "已有会话在运行" : outcome.reason));
            (void)::send(conn_fd, proto::kMagicBusy.data(), proto::kMagicBusy.size(), MSG_NOSIGNAL);
            return;
        }
        if (outcome.kind == bridge::AttachOutcome::Kind::Failed)
        {
            log("✗ 建虚拟屏失败：" + outcome.reason);
            return;
        }

        const auto &att = outcome.info;
        if (att.node_id <= 0)
        {
            log("✗ desktop-bridge 没有给出有效 node_id（" + std::to_string(att.node_id)
                + "），本次不推流");
            return;
        }

        log("虚拟屏就绪：节点 " + std::to_string(att.node_id) + "，" + std::to_string(att.width)
            + "×" + std::to_string(att.height) + " @ " + std::to_string(att.fps) + " fps，输入="
            + (att.input ? "可用" : (info.input_negotiated ? "配对失败" : "未请求")));

        // 绑定带内 UDP 实时输入通道与 P2P 自动恢复（带冷却）
        if (udp_tunnel != nullptr)
        {
            udp_tunnel->set_on_log([this](const std::string &m) { log(m); });
            udp_tunnel->set_allow_udp_recover(info.client_wants_notice);
            if (!info.client_public_endpoints.empty())
            {
                std::vector<net::Endpoint> cands;
                for (const auto &[ip, port] : info.client_public_endpoints)
                {
                    if (auto addr = net::Ipv4::parse(ip); addr.has_value() && port > 0)
                        cands.push_back(net::Endpoint{*addr, port});
                }
                udp_tunnel->set_probe_candidates(std::move(cands));
            }
        }
        if (att.input && udp_tunnel != nullptr)
        {
            auto *bridge_ptr = bridge_owner.get();
            udp_tunnel->set_on_input(
                [bridge_ptr](std::span<const std::uint8_t> raw_frames, std::uint16_t state_extra) {
                    bridge_ptr->inject_udp_input(raw_frames, state_extra);
                });
            log("输入通道已接入 RUDP 带内低延迟通道（支持触控/鼠标 P2P 直连）");
        }

        // ── 色彩位深/采样探测协商 ─────────────────────────────────────────────
        // 跨网段/中继（is_wide）优先 8-bit NV12，减小关键帧体积与转换开销、降低卡顿；
        // 局域网/USB 仍按客户端硬件能力自动升级 10-bit P010 / 4:4:4。
        std::string use_pixfmt = "nv12";
        if (spec.has_value() && !is_wide)
        {
            const ext::Capabilities ext_caps{info.client_ext_caps};
            const int blocked = blocked_pixfmt_mask_.load(std::memory_order_relaxed);
            if (use_codec == proto::CodecPref::Av1 && ext_caps.supports_av1_10bit()
                && (blocked & 1) == 0
                && probe::pixel_format_supported(probe::PixelFormat::P010, spec->element))
            {
                use_pixfmt = "p010";
            }
            else if (use_codec == proto::CodecPref::H265 && ext_caps.supports_hevc_10bit()
                     && (blocked & 1) == 0
                     && probe::pixel_format_supported(probe::PixelFormat::P010, spec->element))
            {
                use_pixfmt = "p010";
            }
            else if (use_codec == proto::CodecPref::H264 && ext_caps.supports_avc_444()
                     && (blocked & 2) == 0
                     && probe::pixel_format_supported(probe::PixelFormat::Y444, spec->element))
            {
                use_pixfmt = "y444";
            }
        }
        info.pixel_format = use_pixfmt;
        log("色彩格式协商："
            + std::string(use_pixfmt == "p010" ? "10-bit 4:2:0 (P010)" :
                                                 (use_pixfmt == "y444" ? "8-bit 4:4:4 (Y444)" :
                                                                         "8-bit 4:2:0 (NV12)")));

        // ── 启动进程内视频管线（零子进程、零 socketpair IPC）────────────────────
        {
            stream::StreamSpec sspec;
            sspec.node_id = att.node_id;
            sspec.width = att.width;
            sspec.height = att.height;
            sspec.fps = att.fps;
            sspec.mirror = info.mirror;
            sspec.pixel_format = use_pixfmt;
            sspec.encoder_fragment = stream::encoder_fragment(spec);
            sspec.keys = keys;
            sspec.udp_tunnel = udp_tunnel.get();
            sspec.socket_fd = (udp_tunnel == nullptr) ? conn_fd : -1;
            // 编码器提醒：回退 H.264 / 只能用软件编码时告诉平板，别让用户对着
            // 卡顿或"选了 H.265 其实跑 H.264"自己猜。
            {
                std::uint8_t notice_mask = info.notice_mask;
                if (info.client_wants_notice && spec.has_value() && !spec->is_hardware
                    && use_codec == proto::CodecPref::H264)
                    notice_mask |= proto::kNoticeSoftwareEncoder;
                sspec.notice_mask = notice_mask;
            }

            auto proc = stream::StreamProcess::spawn(sspec);
            if (!proc.is_ok())
            {
                log("✗ 启动进程内视频管线失败：" + proc.error().message);
                return;
            }
            procs.push_back(std::make_unique<stream::StreamProcess>(std::move(*proc)));
            log(std::string("进程内视频管线已启动（传输=")
                + (udp_tunnel != nullptr ? "UDP 直推" : "TCP 直连") + "）");
            {
                std::lock_guard<std::mutex> lock(live_stream_mutex_);
                live_stream_ = procs.back().get();
                live_bridge_ = bridge_owner.get();
                live_client_wants_input_ = info.input_negotiated;
                live_client_wants_notice_ = info.client_wants_notice;
            }
            if (info.client_wants_notice)
            {
                (void)procs.back()->set_input_allowed(att.input && bridge_owner->input_allowed());
            }
            {
                bool want_privacy = false;
                {
                    std::lock_guard<std::mutex> lock(cfg_mutex_);
                    want_privacy = cfg_.privacy_mode;
                }
                if (want_privacy)
                {
                    // apply_privacy 内部会同时把状态信令推给客户端。
                    (void)apply_privacy(true);
                }
                else
                {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_.privacy_mode = false;
                    }
                    push_privacy_to_client(false);
                }
            }
            // 投屏期间禁止主机休眠/息屏：否则主机空闲挂起后，平板再怎么点
            // 都唤不醒它，更进不了登录界面。
            sleep_inhibitor.acquire([this](const std::string &msg) { log(msg); });
        }

        // ── 统计与自适应码率控制线程 ──────────────────────────────────────────
        if (!procs.empty())
        {
            auto *proc_ptr = procs.front().get();
            const int start_kbps = kbps;
            const int max_kbps = derived_kbps;
            const int floor_kbps = info.client_adapt ? std::max(600, info.adapt_floor_kbps) : 0;
            const int out_width = info.width;
            const std::string stat_peer_ip = peer_ip;
            const int max_fps_field = info.fps;
            const bool adapt_fps_field = cfg.adapt_fps;
            const int wide_field = detail::peer_is_wide(peer_ip) ? 1 : 0;
            net::RudpTunnel *tunnel_ptr = udp_tunnel.get();
            const bool is_jpeg = (use_codec == proto::CodecPref::Jpeg);
            const int start_quality = cfg.quality;
            stats_thread =
                std::thread([this, &stats_stop, proc_ptr, start_kbps, max_kbps, floor_kbps,
                             out_width, stat_peer_ip, max_fps_field, wide_field, adapt_fps_field,
                             conn_fd, tunnel_ptr, is_jpeg, start_quality, use_pixfmt] {
                    run_stream_stats_loop(stats_stop, proc_ptr, start_kbps, max_kbps, floor_kbps,
                                          out_width, stat_peer_ip, max_fps_field, wide_field,
                                          adapt_fps_field, conn_fd, tunnel_ptr, is_jpeg,
                                          start_quality, use_pixfmt);
                });
        }

        {
            std::lock_guard<std::mutex> lock(info_mutex_);
            last_session_ = info;
        }
        if (sink_.on_started)
            sink_.on_started(info);

        bool udp_fallback_logged = false;
        while (running_.load(std::memory_order_acquire))
        {
            session_heartbeat_at_.store(detail::now_ms());
            if (session_evict_.load(std::memory_order_relaxed))
            {
                log("会话被看门狗驱逐 → 结束会话");
                break;
            }
            if (session_peer_dead_.load(std::memory_order_relaxed))
            {
                log("对端持续不读（发送阻塞）→ 主动结束会话并放锁");
                break;
            }
            const bool bridge_alive = bridge_owner->is_active();
            bool stream_alive = false;
            for (const auto &p : procs)
            {
                if (p->alive())
                {
                    stream_alive = true;
                    break;
                }
            }
            if (!bridge_alive)
            {
                log("桥侧会话已结束 → 结束会话");
                break;
            }
            if (!stream_alive)
            {
                log("视频管线已退出 → 结束会话");
                break;
            }
            if (udp_tunnel != nullptr && udp_tunnel->fallback_active() && !udp_fallback_logged)
            {
                udp_fallback_logged = true;
                log("UDP 通道失效 → 视频已切回 TCP（会话继续，不重连）");
            }
            if (udp_tunnel != nullptr && udp_tunnel->stopped() && !udp_tunnel->fallback_active())
            {
                log("UDP 隧道已停止 → 结束会话");
                break;
            }
            std::unique_lock<std::mutex> slk(session_loop_mu_);
            session_loop_cv_.wait_for(slk, std::chrono::milliseconds(200), [this]() {
                return !running_.load(std::memory_order_acquire)
                    || session_evict_.load(std::memory_order_acquire)
                    || session_peer_dead_.load(std::memory_order_relaxed);
            });
        }

        const bool was_evicted = session_evict_.load(std::memory_order_acquire);
        log("客户端断开：" + info.device_name);
        teardown_started_at_.store(detail::now_ms());

        if (udp_tunnel != nullptr)
            udp_tunnel->set_on_input({});
        if (bridge_owner)
        {
            bridge_owner->shutdown();
            bridge_owner.reset();
        }
        // 输入读取线程已退出，等所有已投递的后台控制任务跑完，再恢复音频/隐私状态。
        control_exec.flush();
        {
            std::lock_guard<std::mutex> lock(live_stream_mutex_);
            live_stream_ = nullptr;
            live_bridge_ = nullptr;
            live_client_wants_input_ = false;
            live_client_wants_notice_ = false;
        }
        stats_stop.store(true, std::memory_order_relaxed);
        for (auto &p : procs)
            p->terminate();
        if (stats_thread.joinable())
            stats_thread.join();
        procs.clear();
        detail::send_stop_control_frame(conn_fd);
        log("已发送停止控制帧（服务端主动结束会话）");
        // 会话已结束，立刻解除休眠/息屏抑制，避免断开后还拖着主机保持唤醒。
        sleep_inhibitor.release();
        if (::tethrlink::privacy::is_active(privacy_ctx_))
            (void)apply_privacy(false);
        audio_router_.restore();
        refresh_boost_.boost_off();
        if (!was_evicted)
            std::this_thread::sleep_for(detail::kReconnectCooldown);

        if (sink_.on_stopped)
            sink_.on_stopped();
    }

}  // namespace tethrlink::core
