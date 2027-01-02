#include "app/desktop_bridge.hh"

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <utility>

#include "core/constants.hh"
#include "core/rt_tune.hh"
#include "proto/input_protocol.hh"
#include "proto/protocol_ext.hh"

#ifndef _WIN32
#include "platform/linux/gnome_lock_screen.hh"
#endif

namespace tethrlink::bridge
{

    namespace
    {

        /**
 * 输入读线程单次读的上限。协议帧是 `type(1) + len(1) + payload(≤255)`，
 * 所以 4KB 足够装下十几帧，一次 `recv` 就能拿一批 —— 减少系统调用。
 */
        constexpr std::size_t kReadChunk = 4096;

        auto be_f32(const std::uint8_t *p) -> float
        {
            const std::uint32_t bits =
                (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
                | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
            float out = 0.0F;
            std::memcpy(&out, &bits, sizeof out);
            return out;
        }

        auto be_u32(const std::uint8_t *p) noexcept -> std::uint32_t
        {
            return (static_cast<std::uint32_t>(p[0]) << 24)
                 | (static_cast<std::uint32_t>(p[1]) << 16)
                 | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
        }

        auto be_u16(const std::uint8_t *p) noexcept -> std::uint16_t
        {
            return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8)
                                              | static_cast<std::uint16_t>(p[1]));
        }

        auto be_i16(const std::uint8_t *p) noexcept -> std::int16_t
        {
            return static_cast<std::int16_t>(be_u16(p));
        }

    }  // namespace

    auto bridge_available() -> bool
    {
        // 纯 C++ 实现，链接期就确定了。所以恒为 true —— 上层不必再考虑
        // "无桥降级"，那种"能连上但全黑"的状态是最难排查的。
        return true;
    }

    // ── DesktopBridge ─────────────────────────────────────────────────────────

    DesktopBridge::~DesktopBridge()
    {
        shutdown();
    }

    DesktopBridge::DesktopBridge(DesktopBridge &&other) noexcept
        : bus_(std::move(other.bus_)),
          display_(std::move(other.display_)),
          input_(std::move(other.input_)),
          reader_(std::move(other.reader_)),
          reader_stop_(other.reader_stop_.load()),
          client_gone_(other.client_gone_.load()),
          has_input_session_(other.has_input_session_.load()),
          input_allowed_(other.input_allowed_.load()),
          session_locked_(other.session_locked_.load()),
          log_(std::move(other.log_))
    {
        // 源对象不能再拆一次会话 —— 会话已经交给新对象了。
        other.session_locked_.store(false);
        other.reader_stop_.store(false);
    }

    auto DesktopBridge::operator=(DesktopBridge &&other) noexcept -> DesktopBridge &
    {
        if (this != &other)
        {
            shutdown();
            bus_ = std::move(other.bus_);
            display_ = std::move(other.display_);
            input_ = std::move(other.input_);
            reader_ = std::move(other.reader_);
            reader_stop_.store(other.reader_stop_.load());
            client_gone_.store(other.client_gone_.load());
            has_input_session_.store(other.has_input_session_.load());
            input_allowed_.store(other.input_allowed_.load());
            session_locked_.store(other.session_locked_.load());
            log_ = std::move(other.log_);

            other.session_locked_.store(false);
            other.reader_stop_.store(false);
        }
        return *this;
    }

    void DesktopBridge::log(int level, const std::string &msg) const
    {
        if (log_)
        {
            // 回调可能抛 —— 日志失败不能影响任何逻辑。
            try
            {
                log_(level, msg);
            }
            catch (...)
            {
            }
        }
    }

    auto DesktopBridge::connect(LogFn log) -> Result<DesktopBridge>
    {
        auto bus = dbus_util::Bus::connect();
        if (!bus.is_ok())
            return pse::err(bus.error());

        DesktopBridge out;
        out.bus_ = std::make_unique<dbus_util::Bus>(std::move(*bus));
        out.log_ = std::move(log);

        // 清扫只能在这里跑，且只跑一次：此刻本进程还没有任何会话，
        // 不存在误杀自己的可能。放在建屏路径上会把刚建好的输入会话停掉，
        // 那是"配对失效 → 永远等不到 PipeWireStreamAdded → 锁被占住"
        // 那条故障链的起点。
        const auto report = sc::sweep_orphans(*out.bus_);
        if (report.screencast_sessions > 0 || report.remote_desktop_sessions > 0)
        {
            out.log(1, "清扫残留会话：ScreenCast " + std::to_string(report.screencast_sessions)
                           + " 个，RemoteDesktop " + std::to_string(report.remote_desktop_sessions)
                           + " 个");
        }
        if (report.failed > 0)
        {
            out.log(2, "有 " + std::to_string(report.failed)
                           + " 个残留会话没能清掉 —— 可能挡住本次连接");
        }
        if (report.stale_untouched > 0)
        {
            // 空壳不占资源，只是 D-Bus 连接断开后会被 mutter 自己回收。
            out.log(1, std::to_string(report.stale_untouched)
                           + " 个未启动过的会话空壳（无害，连接断开后自动回收）");
        }
        return pse::ok(std::move(out));
    }

    auto DesktopBridge::attach(int client_fd, const SessionSpec &spec) -> AttachOutcome
    {
        AttachOutcome out;

        // 先搬回调：0x07 在读线程里解出来，那边看不到 spec。
        on_audio_route_ = spec.on_audio_route;
        on_privacy_ = spec.on_privacy;
        on_power_ = spec.on_power;
        on_request_keyframe_ = spec.on_request_keyframe;
        on_link_stats_ = spec.on_link_stats;

        if (bus_ == nullptr)
        {
            out.kind = AttachOutcome::Kind::Failed;
            out.reason = "桥句柄无效（未 connect 或已 move）";
            return out;
        }

        // 已有会话在跑 → BUSY。这是**应当告诉客户端**的状态，不是内部错误。
        bool expected = false;
        if (!session_locked_.compare_exchange_strong(expected, true))
        {
            out.kind = AttachOutcome::Kind::Busy;
            out.reason = "已有会话在运行";
            return out;
        }

        /**
     * 从这里开始任何失败路径都必须把锁放回去，否则之后每个连接都收到
     * BUSY。用一个守卫保证这件事，而不是在每个 return 前手写一遍 ——
     * 漏一个就是"连一次就废"。
     */
        struct LockGuard
        {
            std::atomic<bool> *locked;
            bool armed = true;
            ~LockGuard()
            {
                if (armed)
                    locked->store(false);
            }
        } lock_guard{&session_locked_};

        /**
     * ── 1. 输入会话（可选）─────────────────────────────────────────────
     * 输入配对失败**不**让整条会话失败：纯视频照跑比完全连不上好。
     * 所以这里失败只降级，并记一条日志。
     */
        // 解密器始终随会话创建：即使处于「仅观看」模式（want_input=false），
        // 客户端仍需通过加密控制通道发送身份心跳、关键帧请求、声音路由和链路统计。
        verifier_ = std::make_unique<crypto::FrameVerifier>(spec.keys);
        has_input_session_.store(false, std::memory_order_release);
        input_allowed_.store(false, std::memory_order_release);

        if (spec.want_input)
        {
            auto sess = rd::Session::create(*bus_);
            if (!sess.is_ok())
            {
                log(2, "输入配对失败，本次会话只有视频：" + sess.error().message);
            }
            else
            {
                input_ = std::make_unique<rd::Session>(std::move(*sess));
                input_->set_clipboard_paste_hooks(spec.paste_clipboard_write,
                                                  spec.paste_clipboard_mark);
                has_input_session_.store(true, std::memory_order_release);
                input_allowed_.store(true, std::memory_order_release);
                log(1, "输入会话已创建：" + input_->path() + "（id " + input_->session_id() + "）");
            }
        }

        // ── 2. 虚拟屏 ──────────────────────────────────────────────────────
        sc::DisplayRequest req;
        req.width = spec.width;
        req.height = spec.height;
        req.fps = spec.fps;
        req.mirror = spec.mirror;
        req.connector = spec.connector;
        req.cursor_mode =
            static_cast<sc::CursorMode>((spec.cursor < 0 || spec.cursor > 2) ? 1 : spec.cursor);
        req.setup_timeout_ms = spec.setup_timeout_ms > 0 ? spec.setup_timeout_ms : 10000;
        if (input_ != nullptr)
        {
            req.remote_desktop_session_id = input_->session_id();
            req.remote_desktop_session_path = input_->path();
        }

        auto display = sc::VirtualDisplay::open(*bus_, req);
        if (!display.is_ok())
        {
            // 建屏失败时输入会话也要拆掉，否则它会留在总线上挡住后续连接。
            if (input_ != nullptr)
            {
                input_->dispose();
                input_.reset();
            }
            out.kind = AttachOutcome::Kind::Failed;
            out.reason = display.error().message;
#ifndef _WIN32
            if (out.reason.find("Session creation inhibited") != std::string::npos)
            {
                // 锁屏时 GNOME Shell 会 inhibit 远程访问会话。此时再确保一次内置的
                // Allow Locked Remote Desktop 扩展已安装/启用，并把可操作提示带回界面。
                const auto lock_ext = platform::ensure_gnome_locked_remote_desktop();
                log(2, "锁屏远程访问：" + lock_ext.detail);
                out.reason += "（" + lock_ext.detail + "）";
            }
#endif
            // 放锁 —— 失败不该让下一次连接收到 BUSY。
            lock_guard.armed = false;
            session_locked_.store(false);
            return out;
        }
        display_ = std::make_unique<sc::VirtualDisplay>(std::move(*display));

        const auto &geom = display_->geometry();

        /**
     * ── 3. 回填 stream 路径给输入会话 ──────────────────────────────────
     * 这一步是整套东西的关键：`NotifyPointerMotionAbsolute` /
     * `NotifyTouch*` 的 `stream` 参数**必须**是真实的 stream object path。
     * 传别的值 mutter 报 `No screen cast active`，而那条消息会把人引向
     * "没建 ScreenCast 会话"的错方向。本项目为此付过一次完整排查代价。
     * 不再调 `input_->start()`：配对场景下 `VirtualDisplay::open()` 内部
     * 已经通过 RemoteDesktop 会话的 `Start()` 启动过了，而且**必须**是
     * 它启动的（ScreenCast 侧自己 Start 会被拒）。在这里再调一次会得到
     * `GDBus.Error:...: Already started` —— 那条错误看起来像失败，实际
     * 会话是好的，只会让人误判成"输入不可用"。
     * 非配对（want_input=false）时压根没有输入会话，也走不到这里。
     */
        if (input_ != nullptr)
        {
            input_->bind_stream(geom.stream_path, geom.width, geom.height, geom.fps);
            input_->mark_started();
        }

        out.kind = AttachOutcome::Kind::Started;
        out.info.node_id = geom.node_id;
        out.info.width = geom.width;
        out.info.height = geom.height;
        out.info.fps = geom.fps;
        out.info.input = (input_ != nullptr);

        /**
     * ── 4. 控制与输入读线程 ─────────────────────────────────────────────
     * 桥自己 `dup` 一份 fd：原 fd 归会话线程，推流还要用它。
     * 即使仅观看模式（input_ == nullptr）也要启动读线程，确保能及时感知对端
     * FIN、复核身份心跳，并处理关键帧请求 / 链路统计 / 声音路由。
     */
        if (client_fd >= 0)
        {
            const int owned = ::dup(client_fd);
            if (owned < 0)
            {
                log(2, "dup 客户端 fd 失败，控制与输入通道不可用："
                           + std::string(std::strerror(errno)));
                if (input_ != nullptr)
                {
                    input_->dispose();
                    input_.reset();
                }
                has_input_session_.store(false, std::memory_order_release);
                input_allowed_.store(false, std::memory_order_release);
                out.info.input = false;
            }
            else
            {
                reader_stop_.store(false);
                client_gone_.store(false);
                auto *stop_flag = &reader_stop_;
                reader_ = std::thread([this, owned, stop_flag] {
                    run_reader(owned, stop_flag);
                    ::close(owned);
                });
            }
        }

        // 会话建立成功，锁保持到 shutdown。此时不能再放锁 —— 那会让第二个
        // 连接进来再建一块虚拟屏。
        lock_guard.armed = false;
        return out;
    }

    void DesktopBridge::run_reader(int fd, std::atomic<bool> *stop)
    {
        // 开读之前先把修饰键放一遍。stream 此时已经 bind 完成，注入才真正
        // 生效 —— 放在 attach 里做会被 mutter 回 Invalid key event（stream
        // 还没就绪），等于白放。上一轮无论是断线、被杀还是客户端切后台，
        // 留下的 Shift/Ctrl/Super 都在 XKB 里，evdev 查不到；卡住的 Super
        // 会让后续每个按键都变成 GNOME 快捷键，表现就是"打字跳走、Dock 乱弹"。
        {
            std::lock_guard<std::mutex> lk(input_dispatch_mu_);
            if (input_ != nullptr)
                input_->release_all();
        }

        // 累积缓冲：TCP 是字节流，一次 recv 可能拿到半帧或多帧。
        std::array<std::uint8_t, kReadChunk> chunk{};
        std::array<std::uint8_t, kReadChunk * 2> buf{};
        std::size_t used = 0;

        core::tune_realtime_thread(-12, true);
        core::tune_low_latency_tcp(fd, 6, 0x80);
        // 20ms 超时设在循环外一次就好，不再每帧 recv 前重复系统调用 setsockopt。
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 20 * 1000;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        int identity_failures = 0;
        bool identity_verified = false;  // 只记第一次，避免每 10 秒刷一行

        while (!stop->load(std::memory_order_relaxed))
        {
            const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
            if (n == 0)
                break;  // 对端关闭
            if (n < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                {
                    // 没有新数据，但可能还有被节流留下的 pending 位置。
                    // 手指停住时不会再有事件进来，只能靠这里补发 —— 否则
                    // 光标会永远停在上一个"来得及发出"的位置。
                    std::lock_guard<std::mutex> lk(input_dispatch_mu_);
                    if (input_ != nullptr)
                        (void)input_->flush_pending();
                    continue;
                }
                break;  // 真错误
            }
            core::refresh_tcp_quickack(fd);

            // 输入链路的第一个观测点。
            // 客户端"触摸有反应但桌面不动"时，必须能一眼分清是"数据没到"
            // 还是"到了但没派发成功"。没有这行日志，两种情况下服务端都
            // 完全安静，只能靠 strace —— 而 strace 附加上去未必能跟到
            // 这个 reader 线程，很容易得出"没收到"的错误结论。
            // 节流：前 5 次 + 每 200 次，正常使用不会刷屏。
            {
                thread_local int recv_diag = 0;
                if (++recv_diag <= 5 || recv_diag % 200 == 0)
                {
                    log(1, "输入流：收到 " + std::to_string(n)
                               + " 字节，首字节 type=" + std::to_string(static_cast<int>(chunk[0]))
                               + "（第 " + std::to_string(recv_diag) + " 次）");
                }
            }

            // 追加到累积缓冲。缓冲满了还没凑出一帧说明发来的东西不是本协议，
            // 直接丢弃整段（而不是无限增长）。
            const auto add = static_cast<std::size_t>(n);
            if (used + add > buf.size())
            {
                used = 0;
                continue;
            }
            std::memcpy(buf.data() + used, chunk.data(), add);
            used += add;

            // ── 拆帧 ──────────────────────────────────────────────────────
            std::size_t pos = 0;
            int bad_frames = 0;  // 验签/解密失败的帧数，本轮结束统一记一次
            bool touch_batch_open = false;

            while (used - pos >= proto::kInputHeaderLen)
            {
                const auto type = static_cast<proto::InputType>(buf[pos]);
                const std::size_t len = buf[pos + 1];
                if (used - pos < proto::kInputHeaderLen + len)
                    break;  // 半帧，等更多字节
                const std::uint8_t *body = buf.data() + pos + proto::kInputHeaderLen;
                pos += proto::kInputHeaderLen + len;

                // ── 解密 ──────────────────────────────────────────────────
                // 线上 payload 是 `iv(12) | tag(16) | ciphertext`，帧头那两个
                // 字节 len 指的是**密文体的长度**（12+16+明文长度）。
                // 这里必须解开再按明文解析。直接拿密文当明文，长度永远对不上
                // （motion 明文 8 字节 → 线上 36），于是每一帧都被"长度不对"
                // 的判断静默丢弃：客户端日志一切正常（事件确实发出去了）、
                // 服务端也一声不吭，只有桌面纹丝不动。这就是"输入完全识别
                // 不到"的真正原因。
                // Python 侧是对的：input_dispatch.py 先用 verifier 验签解密，
                // 再把明文交给 parse_messages。
                std::vector<std::uint8_t> plain_storage;
                const std::uint8_t *payload = body;
                std::size_t plen = len;

                if (verifier_ != nullptr)
                {
                    if (len < proto::kIvLen + proto::kTagLen)
                    {
                        ++bad_frames;
                        continue;  // 装不下 iv+tag，不可能是合法帧
                    }
                    const crypto::Bytes iv(body, proto::kIvLen);
                    const crypto::Bytes tag(body + proto::kIvLen, proto::kTagLen);
                    const crypto::Bytes ct(body + proto::kIvLen + proto::kTagLen,
                                           len - proto::kIvLen - proto::kTagLen);
                    auto opened =
                        verifier_->open_typed_frame(static_cast<std::uint8_t>(type), iv, tag, ct);
                    if (!opened.has_value())
                    {
                        ++bad_frames;
                        continue;  // 验签/IV 失败：丢这一帧，但不断连接
                    }
                    plain_storage = std::move(*opened);
                    payload = plain_storage.data();
                    plen = plain_storage.size();
                }

                // ── 身份心跳（0x10）────────────────────────────────────
                // 握手时已经校验过一次身份，但会话可能跑几小时。Python 会在
                // 每次心跳**重新**核对，这里以前落在 default 里被静默跳过 ——
                // 于是"密钥/版本不对"的客户端能一直连着，只是输入不生效，
                // 日志里一条线索都没有。
                if (type == proto::InputType::Identity)
                {
                    const auto id = crypto::parse_identity_payload(crypto::Bytes(payload, plen));
                    if (id.has_value() && ::tethrlink::ext::identity_matches(id->tag, id->version))
                    {
                        if (identity_failures != 0)
                        {
                            log(1, "身份复核恢复通过（此前失败 " + std::to_string(identity_failures)
                                       + " 次）");
                        }
                        else if (!identity_verified)
                        {
                            // 第一次心跳成功记一行：证明"每 10 秒复核"这条链
                            // 真的在跑（否则这分支和没接上看起来一模一样）。
                            log(1, "身份心跳已开始复核（每 10 秒一次）");
                            identity_verified = true;
                        }
                        identity_failures = 0;
                    }
                    else
                    {
                        ++identity_failures;
                        log(1, "身份复核失败 " + std::to_string(identity_failures) + "/10（tag="
                                   + (id.has_value() ? id->tag : std::string("?")) + " version="
                                   + (id.has_value() ? id->version : std::string("?")) + "）");
                        if (identity_failures >= 10)
                        {
                            log(1, "身份复核连续失败，主动断开该连接");
                            return;
                        }
                    }
                    continue;
                }

                {
                    const bool can_control = input_allowed_.load(std::memory_order_acquire);
                    std::lock_guard<std::mutex> lk(input_dispatch_mu_);
                    if (type != proto::InputType::Touch && touch_batch_open && input_ != nullptr)
                    {
                        input_->flush_touch_frame();
                        touch_batch_open = false;
                    }

                    switch (type)
                    {
                    case proto::InputType::PointerMotion:
                    case proto::InputType::PointerMotionRelative:
                    case proto::InputType::PointerButton:
                    case proto::InputType::PointerAxis:
                    case proto::InputType::PointerWheel:
                    case proto::InputType::Touch:
                    case proto::InputType::InputBatch:
                        if (can_control && input_ != nullptr)
                        {
                            dispatch_realtime_frame_locked(static_cast<std::uint8_t>(type), payload,
                                                           plen, touch_batch_open);
                        }
                        break;

                    case proto::InputType::Keyboard:
                        // 客户端所有帧的 payload 都固定 8 字节（码点在前 4 字节），
                        // 原来写 `plen == 4` 就永远不成立 —— 中文等走码点的字符
                        // 全被静默丢弃，日志里连一条痕迹都没有。
                        if (can_control && input_ != nullptr && plen >= 4)
                        {
                            const std::uint32_t cp = be_u32(payload);
                            static std::atomic<int> cp_budget{200};
                            if (cp_budget.fetch_sub(1, std::memory_order_relaxed) > 0)
                                log(0, std::format("码点 U+{:04X}", cp));
                            if (!input_->key_codepoint(cp))
                            {
                                // 旧客户端对中文走 0x04 单码点：keysym 路径在 GNOME 上只认
                                // 当前 keymap，CJK 会被 mutter 丢弃。这里回落到文本注入，
                                // 让老协议发中文也能到电脑（兼容微信/终端等粘贴目标）。
                                std::string utf8;
                                if (cp < 0x80U)
                                {
                                    utf8.push_back(static_cast<char>(cp));
                                }
                                else if (cp < 0x800U)
                                {
                                    utf8.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
                                    utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                                }
                                else if (cp < 0x10000U && !(cp >= 0xD800U && cp <= 0xDFFFU))
                                {
                                    utf8.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
                                    utf8.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
                                    utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                                }
                                else if (cp >= 0x10000U && cp <= 0x10FFFFU)
                                {
                                    utf8.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
                                    utf8.push_back(
                                        static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
                                    utf8.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
                                    utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                                }
                                if (!utf8.empty())
                                    (void)input_->input_text(utf8);
                            }
                        }
                        break;

                    case proto::InputType::TextInput:
                        // Android 软键盘 commitText 发来的整段 UTF-8（type=0x0A）。
                        if (can_control && input_ != nullptr && plen > 0)
                        {
                            (void)input_->input_text(
                                std::string_view(reinterpret_cast<const char *>(payload), plen));
                        }
                        break;

                    case proto::InputType::KeyHid:
                        // 走 decode_key_hid 而不是裸读 payload：modifiers 位是组合键
                        // 的全部信息，以前只取前两字节，Shift/Ctrl 一律被丢掉。
                        if (can_control && input_ != nullptr)
                        {
                            if (auto hid = ::tethrlink::input::decode_key_hid(
                                    std::span<const std::uint8_t>(payload,
                                                                  static_cast<std::size_t>(plen)));
                                hid.is_ok())
                            {
                                // 键位级日志：字符错乱时只有这里能看出注入的是哪个码，
                                // 限流 200 条，够覆盖一次手工复现又不至于淹掉日志。
                                static std::atomic<int> budget{200};
                                if (budget.fetch_sub(1, std::memory_order_relaxed) > 0)
                                {
                                    log(0,
                                        std::format("按键 usage=0x{:02x} pressed={} mods=0x{:02x}",
                                                    hid->usage, hid->pressed, hid->modifiers));
                                }
                                (void)input_->key_hid(hid->usage, hid->pressed, hid->modifiers);
                            }
                        }
                        break;

                    case proto::InputType::AudioRoute:
                        if (plen >= 1 && on_audio_route_)
                            on_audio_route_(payload[0] != 0 ? 1 : 0);
                        break;

                    case proto::InputType::Privacy:
                        if (!can_control)
                        {
                            log(1, "已拦截客户端隐私模式请求（当前禁止远程控制）");
                        }
                        else if (plen >= 1)
                        {
                            const bool on = payload[0] != 0;
                            if (on_privacy_)
                            {
                                on_privacy_(on);
                            }
                            else
                            {
                                log(1, std::string("隐私模式请求（无处理回调）：")
                                           + (on ? "开" : "关"));
                            }
                        }
                        break;

                    case proto::InputType::RequestKeyframe:
                        if (on_request_keyframe_)
                            on_request_keyframe_();
                        else
                            log(1, std::string("客户端请求关键帧（无处理回调）"));
                        break;

                    case proto::InputType::LinkStats:
                        if (plen >= 6 && on_link_stats_)
                        {
                            const int rtt_p95 =
                                (static_cast<int>(payload[0]) << 8) | static_cast<int>(payload[1]);
                            const int drop_d =
                                (static_cast<int>(payload[2]) << 8) | static_cast<int>(payload[3]);
                            const int nack_d =
                                (static_cast<int>(payload[4]) << 8) | static_cast<int>(payload[5]);
                            on_link_stats_(rtt_p95, drop_d, nack_d);
                        }
                        break;

                    case proto::InputType::Power:
                        if (!can_control)
                        {
                            log(1, "已拦截客户端系统/电源指令（当前禁止远程控制）");
                        }
                        else if (auto act = ::tethrlink::input::decode_power(
                                     std::span<const std::uint8_t>(payload, plen));
                                 act.is_ok())
                        {
                            const int action = static_cast<int>(*act);
                            if (on_power_)
                                on_power_(action);
                            else
                                log(1, "系统/电源指令（无处理回调）：action="
                                           + std::to_string(action));
                        }
                        break;

                    default: break;
                    }
                }
            }

            // 把没消费完的尾巴挪到前面。
            if (pos > 0)
            {
                const std::size_t left = used - pos;
                if (left > 0)
                    std::memmove(buf.data(), buf.data() + pos, left);
                used = left;
            }

            // 一整批帧处理完，再发那一次合并后的指针位置与原子触控帧。
            {
                std::lock_guard<std::mutex> lk(input_dispatch_mu_);
                if (input_ != nullptr)
                {
                    (void)input_->flush_pending();
                    if (touch_batch_open)
                        input_->flush_touch_frame();
                }
            }

            // 解密失败的帧要留证据：正常情况下应该恒为 0，一旦持续非零就说明
            // 密钥或 IV 状态对不上（例如客户端重连后服务端还拿着上一轮的
            // verifier）。完全不打日志的话，症状和"输入根本没发"无法区分。
            if (bad_frames > 0)
            {
                static int bad_diag = 0;
                if (++bad_diag <= 5 || bad_diag % 100 == 0)
                {
                    log(2, "输入流：本轮 " + std::to_string(bad_frames)
                               + " 帧验签/解密失败（累计第 " + std::to_string(bad_diag) + " 次）");
                }
            }
        }

        // 读线程退出的所有路径（对端 FIN、socket 错误）都意味着客户端没了。
        // 主动停止（stop 旗）也会走到这里，但那种情况随后就 shutdown 了，
        // 多置一次标志无害。
        client_gone_.store(true, std::memory_order_relaxed);
    }

    void DesktopBridge::dispatch_realtime_frame_locked(std::uint8_t raw_type,
                                                       const std::uint8_t *payload,
                                                       std::size_t plen, bool &touch_batch_open)
    {
        if (input_ == nullptr)
            return;
        const auto type = static_cast<proto::InputType>(raw_type);
        switch (type)
        {
        case proto::InputType::PointerMotion:
            if (plen == 8)
            {
                if (input_->move_to(be_f32(payload), be_f32(payload + 4)))
                    (void)input_->flush_pending();
            }
            break;
        case proto::InputType::PointerMotionRelative:
            if (plen == 8)
                (void)input_->move_relative(be_f32(payload), be_f32(payload + 4));
            break;
        case proto::InputType::PointerButton:
            if (plen == 2)
                (void)input_->button(payload[0], payload[1] != 0);
            break;
        case proto::InputType::PointerAxis:
            if (plen == 8)
                input_->axis(be_f32(payload), be_f32(payload + 4));
            break;
        case proto::InputType::PointerWheel:
            if (plen == 8)
                input_->wheel(be_f32(payload), be_f32(payload + 4));
            break;
        case proto::InputType::Touch:
            if (plen == 10)
            {
                if (input_->touch_event(payload[0], payload[1], be_f32(payload + 2),
                                        be_f32(payload + 6), /*commit=*/false))
                {
                    touch_batch_open = true;
                }
            }
            break;
        case proto::InputType::InputBatch: {
            std::size_t off = 0;
            bool batch_touch = false;
            while (off + 2 <= plen)
            {
                const auto stype = static_cast<proto::InputType>(payload[off]);
                const std::size_t slen = payload[off + 1];
                off += 2;
                if (off + slen > plen)
                    break;
                const auto *sp = payload + off;
                off += slen;
                switch (stype)
                {
                case proto::InputType::PointerMotion:
                    if (slen == 4)
                    {
                        (void)input_->move_to(static_cast<float>(be_u16(sp)) / 65535.0F,
                                              static_cast<float>(be_u16(sp + 2)) / 65535.0F);
                    }
                    else if (slen == 8)
                    {
                        (void)input_->move_to(be_f32(sp), be_f32(sp + 4));
                    }
                    break;
                case proto::InputType::PointerMotionRelative:
                    if (slen == 8)
                        (void)input_->move_relative(be_f32(sp), be_f32(sp + 4));
                    break;
                case proto::InputType::PointerButton:
                    if (slen == 2)
                    {
                        (void)input_->flush_pending();
                        (void)input_->button(sp[0], sp[1] != 0);
                    }
                    break;
                case proto::InputType::PointerAxis:
                    if (slen == 8)
                    {
                        (void)input_->flush_pending();
                        input_->axis(be_f32(sp), be_f32(sp + 4));
                    }
                    break;
                case proto::InputType::PointerWheel:
                    if (slen == 4)
                    {
                        (void)input_->flush_pending();
                        input_->wheel(static_cast<float>(be_i16(sp)) / 256.0F,
                                      static_cast<float>(be_i16(sp + 2)) / 256.0F);
                    }
                    else if (slen == 8)
                    {
                        (void)input_->flush_pending();
                        input_->wheel(be_f32(sp), be_f32(sp + 4));
                    }
                    break;
                case proto::InputType::Touch:
                    if (slen == 6)
                    {
                        if (input_->touch_event(sp[0], sp[1],
                                                static_cast<float>(be_u16(sp + 2)) / 65535.0F,
                                                static_cast<float>(be_u16(sp + 4)) / 65535.0F,
                                                /*commit=*/false))
                        {
                            batch_touch = true;
                        }
                    }
                    else if (slen == 10)
                    {
                        if (input_->touch_event(sp[0], sp[1], be_f32(sp + 2), be_f32(sp + 6),
                                                /*commit=*/false))
                        {
                            batch_touch = true;
                        }
                    }
                    break;
                default: break;
                }
            }
            (void)input_->flush_pending();
            if (batch_touch)
                input_->flush_touch_frame();
            break;
        }
        default: break;
        }
    }

    void DesktopBridge::set_input_allowed(bool on)
    {
        const bool eff = on && has_input_session_.load(std::memory_order_acquire);
        input_allowed_.store(eff, std::memory_order_release);
        if (!eff)
        {
            std::lock_guard<std::mutex> lk(input_dispatch_mu_);
            if (input_ != nullptr)
                input_->release_all();
        }
    }

    void DesktopBridge::inject_sas()
    {
        if (!input_allowed_.load(std::memory_order_acquire))
            return;
        std::lock_guard<std::mutex> lk(input_dispatch_mu_);
        if (input_ == nullptr)
            return;
        // HID Delete (0x4C) + Ctrl|Alt (0x01 | 0x04 = 0x05)
        (void)input_->key_hid(0x4C, true, 0x05);
        (void)input_->key_hid(0x4C, false, 0x05);
    }

    void DesktopBridge::inject_udp_input(std::span<const std::uint8_t> raw_frames,
                                         std::uint16_t state_extra)
    {
        const bool has_state_sync = (state_extra & 0x8000U) != 0U;
        if ((raw_frames.size() < proto::kInputHeaderLen && !has_state_sync)
            || reader_stop_.load(std::memory_order_acquire)
            || !input_allowed_.load(std::memory_order_acquire))
        {
            return;
        }
        std::lock_guard<std::mutex> lk(input_dispatch_mu_);
        if (input_ == nullptr || !input_allowed_.load(std::memory_order_acquire))
            return;
        std::size_t pos = 0;
        bool touch_batch_open = false;
        while (pos + proto::kInputHeaderLen <= raw_frames.size())
        {
            const std::uint8_t raw_type = raw_frames[pos];
            const std::size_t len = raw_frames[pos + 1];
            pos += proto::kInputHeaderLen;
            if (pos + len > raw_frames.size())
                break;
            const auto *payload = raw_frames.data() + pos;
            pos += len;
            if (static_cast<proto::InputType>(raw_type) != proto::InputType::Touch
                && touch_batch_open)
            {
                input_->flush_touch_frame();
                touch_batch_open = false;
            }
            dispatch_realtime_frame_locked(raw_type, payload, len, touch_batch_open);
        }
        (void)input_->flush_pending();
        if (touch_batch_open)
            input_->flush_touch_frame();
        if (has_state_sync)
        {
            input_->reconcile_input_state(static_cast<std::uint16_t>(state_extra & 0x03FFU),
                                          static_cast<std::uint8_t>((state_extra >> 10) & 0x07U));
        }
    }

    void DesktopBridge::shutdown()
    {
        // 先让读线程退出并 join —— 它是唯一读客户端 fd 的人，也是唯一在
        // 调注入方法的人。等它退干净，后面的 D-Bus 调用才不会和它抢。
        reader_stop_.store(true, std::memory_order_release);
        if (reader_.joinable())
            reader_.join();

        /**
     * 拆除顺序：先输入，后显示。
     * 配对之后 ScreenCast 会话的 `Stop()` 会被 mutter 拒绝
     * （`Must be stopped from remote desktop session`），能拆掉两者的是
     * RemoteDesktop 会话的 `Stop()`。顺序反了会话就拆不干净，虚拟屏残留
     * 在桌面上变成幻影显示器，而且之后每一轮输入注入的坐标都整体偏移。
     */
        {
            std::lock_guard<std::mutex> lk(input_dispatch_mu_);
            if (input_ != nullptr)
            {
                input_->dispose();
                input_.reset();
            }
        }
        if (display_ != nullptr)
        {
            display_->close();
            display_.reset();
        }

        // 只有真的拆完了才放锁。提前放锁会让下一次 attach 撞上一个还在销毁
        // 中的 mutter 会话 —— 那正是"连了一次之后就用不了了"那个故障。
        session_locked_.store(false);
    }

    auto DesktopBridge::is_active() const -> bool
    {
        if (display_ == nullptr)
            return false;
        // 客户端走了就算会话结束，不等虚拟屏自己失效 —— 它不会自己失效。
        if (client_gone_.load(std::memory_order_relaxed))
            return false;
        return display_->valid();
    }

    void DesktopBridge::set_log(LogFn log)
    {
        log_ = std::move(log);
    }

}  // namespace tethrlink::bridge
