#include "core/server_core.hh"

#include <arpa/inet.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <vector>

#include "core/constants.hh"
#include "core/display_detect.hh"
#include "core/encoder_probe.hh"
#include "core/frame_auth.hh"
#include "core/geometry.hh"
#include "core/host_fingerprint.hh"
#include "net/byte_order.hh"
#include "net/handshake.hh"
#include "net/link.hh"
#include "net/p2p.hh"
#include "proto/protocol_ext.hh"
#include "session/session_internal.hh"

namespace tethrlink::core
{

    namespace
    {

        /** 读出全部可用字节，直到 HelloReader 收齐或对端关闭/超时。 */
        auto read_hello(int fd, net::HelloReader &reader) -> Status
        {
            std::array<std::uint8_t, 256> buf{};
            while (!reader.done())
            {
                const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
                if (n == 0)
                {
                    if (reader.buffered() > 0 && reader.finish_with_partial())
                        return pse::ok();
                    return pse::err(io_error("对端在 hello 阶段关闭"));
                }
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                    {
                        if (reader.buffered() >= net::kHelloFixedLen
                            && reader.finish_with_partial())
                        {
                            return pse::ok();
                        }
                        return pse::err(io_error("读 hello 超时"));
                    }
                    return pse::err(io_error(std::string("recv 失败：") + std::strerror(errno)));
                }
                reader.feed(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
            }
            return pse::ok();
        }

        struct ExtBlock
        {
            std::array<std::uint8_t, proto::kExtHeaderLen> header{};
            std::vector<std::uint8_t> payload;
            bool present = false;
        };

        auto read_ext_block(int fd, const std::vector<std::uint8_t> &leftover) -> ExtBlock
        {
            ExtBlock block;
            std::vector<std::uint8_t> buf(leftover);

            auto fill_to = [&](std::size_t want) -> bool {
                std::array<std::uint8_t, 256> tmp{};
                while (buf.size() < want)
                {
                    const ssize_t n = ::recv(fd, tmp.data(), tmp.size(), 0);
                    if (n <= 0)
                        return false;
                    buf.insert(buf.end(), tmp.begin(),
                               tmp.begin() + static_cast<std::ptrdiff_t>(n));
                }
                return true;
            };

            if (!fill_to(proto::kExtHeaderLen))
                return block;
            std::copy_n(buf.begin(), proto::kExtHeaderLen, block.header.begin());

            const auto parsed = ext::parse_header(block.header);
            if (!parsed.is_ok())
                return block;

            const auto cap_len = static_cast<std::size_t>(parsed->cap_len);
            if (cap_len > 0 && !fill_to(proto::kExtHeaderLen + cap_len))
                return block;
            block.payload.assign(buf.begin() + proto::kExtHeaderLen,
                                 buf.begin()
                                     + static_cast<std::ptrdiff_t>(proto::kExtHeaderLen + cap_len));
            block.present = true;
            return block;
        }

        struct Geometry
        {
            int width;
            int height;
        };

        auto resolve_geometry(const config::ServerConfig &cfg, bool mirror,
                              const ext::RequestedSize &requested, std::uint32_t device_w,
                              std::uint32_t device_h, int monitor_w, int monitor_h) -> Geometry
        {
            if (mirror)
                return {monitor_w, monitor_h};

            if (requested.width > 0)
            {
                if (requested.height == 0)
                {
                    const int want_w = std::min<int>(requested.width, monitor_w);
                    const int h = std::max(
                        2, static_cast<int>(std::lround(static_cast<double>(want_w) * monitor_h
                                                        / std::max(1, monitor_w))));
                    return {want_w, h};
                }
                return {requested.width, requested.height};
            }
            if (requested.height > 0)
            {
                const auto sized = geom::resolve_to_height(
                    requested.height, static_cast<int>(device_w), static_cast<int>(device_h),
                    monitor_w, monitor_h, geom::orientation_from(cfg.orientation));
                return {sized.width, sized.height};
            }

            if (cfg.width > 0 && cfg.height > 0)
                return {cfg.width, cfg.height};
            if (cfg.height > 0)
            {
                const auto sized = geom::resolve_to_height(
                    cfg.height, static_cast<int>(device_w), static_cast<int>(device_h), monitor_w,
                    monitor_h, geom::orientation_from(cfg.orientation));
                return {sized.width, sized.height};
            }

            const auto sized = geom::resolve_capture_size(
                static_cast<int>(device_w), static_cast<int>(device_h), cfg.width, cfg.height,
                monitor_w, monitor_h,
                /*max_w=*/0, /*max_h=*/0, geom::orientation_from(cfg.orientation));
            return {sized.width, sized.height};
        }

    }  // namespace

    // ── UDP 直连（P2P）───────────────────────────────────────────────────────

    void ServerCore::open_udp_channel(bool run_stun)
    {
        const char *off = std::getenv("TETHRLINK_UDP");
        if (off != nullptr && std::strcmp(off, "0") == 0)
        {
            log("UDP 直连已通过 TETHRLINK_UDP=0 关闭 —— 走 TCP");
            return;
        }
        std::uint16_t port = 0;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            port = cfg_.port;
        }
        if (port == 0)
            return;
        auto probed = net::probe_udp_socket(port, run_stun ? 1.0 : 0.0);
        if (probed.fd < 0)
        {
            log("UDP 主通道不可用 —— 走 TCP");
            return;
        }
        if (udp_fd_ >= 0)
            ::close(udp_fd_);
        udp_fd_ = probed.fd;
        udp_coord_ = probed.coordinate;
        if (run_stun && udp_coord_.has_value())
        {
            log("UDP 主通道已就绪（端口 " + std::to_string(port) + "，" + udp_coord_->describe()
                + "）");
        }
    }

    void ServerCore::release_udp_channel()
    {
        // 保留上次 STUN 探测到的外网映射，快速重绑本地 UDP 端口（<1ms），
        // 避免在持会话锁收尾期间同步阻塞 3~6s 做 STUN 导致重连吃 BUSY。
        const auto prev_external = udp_coord_.has_value() ? udp_coord_->external : std::nullopt;
        const auto prev_extras =
            udp_coord_.has_value() ? udp_coord_->extra_externals : std::vector<net::Mapping>{};
        const bool prev_stable = udp_coord_.has_value() && udp_coord_->stable;
        udp_coord_.reset();
        if (udp_fd_ >= 0)
        {
            ::close(udp_fd_);
            udp_fd_ = -1;
        }
        open_udp_channel(/*run_stun=*/false);
        if (udp_coord_.has_value() && prev_external.has_value()
            && !udp_coord_->external.has_value())
        {
            udp_coord_->external = prev_external;
            udp_coord_->extra_externals = prev_extras;
            udp_coord_->stable = prev_stable;
        }
    }

    auto ServerCore::attach_udp_tunnel(const std::string &device_name, const std::string &client_ip,
                                       const crypto::SessionKeys &keys,
                                       std::unique_ptr<net::RudpTunnel> &out_tunnel, int tcp_fd,
                                       bool enable_fec, std::function<void()> on_keyframe,
                                       std::function<void(int, int, int)> on_link_stats,
                                       const std::vector<std::pair<std::string, std::uint16_t>>
                                           &client_public_endpoints) -> bool
    {
        if (udp_fd_ < 0 || !udp_coord_.has_value())
            return false;
        const double now_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        if (const auto it = udp_skip_until_.find(client_ip);
            it != udp_skip_until_.end() && it->second > now_s)
        {
            log("该客户端上次 UDP 打洞未双向验证通过 —— 跳过等待，直接走 TCP");
            return false;
        }
        double window = net::kPunchWaitS;
        {
            const auto addrs = net::local_addresses();
            if (!client_ip.empty())
            {
                const auto prefix = client_ip.substr(0, client_ip.rfind('.'));
                for (const auto &a : addrs)
                {
                    const auto sa = a.to_string();
                    if (sa.substr(0, sa.rfind('.')) == prefix)
                    {
                        window = 0.6;
                        break;
                    }
                }
            }
        }

        std::vector<net::Endpoint> proactive_peers;
        for (const auto &[ip_text, port] : client_public_endpoints)
        {
            if (port == 0)
                continue;
            if (const auto ip = net::Ipv4::parse(ip_text); ip.has_value())
                proactive_peers.push_back(net::Endpoint{*ip, port});
        }
        if (!proactive_peers.empty())
        {
            std::string desc;
            for (const auto &ep : proactive_peers)
            {
                if (!desc.empty())
                    desc += " / ";
                desc += ep.to_string();
            }
            log("打洞主动探测客户端端点：" + desc);
        }
        net::PunchWaiter waiter(udp_fd_, keys, window, std::move(proactive_peers));
        if (!waiter.start())
            return false;
        const auto res = waiter.wait(window + net::kConfirmS + 0.15);
        waiter.stop();
        waiter.join(0.6);

        if (!res.ok())
        {
            if (res.reason == net::PunchFailure::OneWay)
            {
                log("UDP 单向可达（收到 POKE 但收不到客户端回话）—— 本次会话走 TCP");
                // 仅单向丢包才短暂跳过 15s（不再因一次高延迟超时把客户拉黑 5 分钟导致“仅 UDP”连续失败）
                if (!client_ip.empty())
                    udp_skip_until_[client_ip] = now_s + 15.0;
            }
            else
            {
                log("UDP 未在 " + std::to_string(window).substr(0, 3)
                    + "s 内收到 POKE —— 本次会话走 TCP");
            }
            return false;
        }

        auto made =
            net::RudpTunnel::create(udp_fd_, *res.peer, keys, tcp_fd, enable_fec,
                                    std::move(on_keyframe), std::move(on_link_stats), res.fast_mac);
        if (made.is_err())
        {
            log("建 RUDP 隧道失败：" + made.error().message);
            return false;
        }
        udp_fd_ = -1;
        out_tunnel = std::move(*made);
        out_tunnel->start();
        log("RUDP 隧道建立：" + res.peer->to_string() + "（" + device_name
            + (res.fast_mac ? "，SipHash-2-4 快速校验" : "") + "）");
        return true;
    }

    auto ServerCore::handshake(int conn_fd, const std::string &peer_ip, SessionInfo &info,
                               std::string &reply, crypto::SessionKeys &keys,
                               const config::ServerConfig &cfg) -> Status
    {
        // ── 1. hello ──────────────────────────────────────────────────────────
        net::HelloReader reader;
        if (auto st = read_hello(conn_fd, reader); !st.is_ok())
            return st;
        if (reader.hello().device_id.empty())
            return pse::err(malformed("不是本公司协议（hello 魔数不符）"));

        const auto &hello = reader.hello();
        info.device_id = hello.device_id;
        info.device_name = hello.device_name;
        info.screen_w = hello.screen_w;
        info.screen_h = hello.screen_h;
        log("Incoming: " + info.device_name + " — screen " + std::to_string(hello.screen_w) + "×"
            + std::to_string(hello.screen_h));

        // ── 2. 扩展块 ─────────────────────────────────────────────────────────
        detail::set_socket_timeouts(conn_fd, detail::kExtReadTimeout);
        const auto ext_leftover = reader.leftover();
        const auto block = read_ext_block(
            conn_fd, std::vector<std::uint8_t>(ext_leftover.begin(), ext_leftover.end()));

        if (!block.present)
            return pse::err(missing("缺少 TLX1 扩展块（本分支要求身份与指纹校验）"));

        // ── 3. 身份校验 ───────────────────────────────────────────────────────
        const auto identity = ext::parse_client_identity(block.header, block.payload);
        if (!identity)
            return pse::err(missing("缺少身份字段（扩展块 < 31 字节）"));
        if (!ext::identity_matches(identity->tag, identity->version))
        {
            return pse::err(
                malformed("身份不符 tag=" + identity->tag + " version=" + identity->version));
        }
        log("客户端身份通过：" + identity->tag + " " + identity->version);

        // ── 4. 机器指纹 ───────────────────────────────────────────────────────
        const auto peer_connect = ext::parse_client_connect(block.header, block.payload);
        if (!peer_connect)
            return pse::err(missing("缺少 connect 字段（扩展块 < 63 字节）"));
        if (!ext::connect_matches(*peer_connect))
        {
            auto prefix16 = [](const auto &bytes) {
                std::string out;
                out.reserve(16);
                for (std::size_t i = 0; i < 8; ++i)
                    out += std::format("{:02x}", static_cast<unsigned>(bytes[i]));
                return out;
            };
            return pse::err(malformed(
                "connect 不符（对方不是本机当前指纹，常见于服务端升级内核后客户端缓存了旧指纹）："
                "peer="
                + prefix16(*peer_connect) + " local=" + prefix16(uname_hash())));
        }

        // ── 5. nonce 与会话密钥 ──────────────────────────────────────────────
        const auto client_nonce = ext::parse_client_nonce(block.header, block.payload);
        if (!client_nonce)
            return pse::err(missing("缺少会话随机数（扩展块 < 79 字节）"));

        // 可选 V4 尾部：客户端握手前 STUN 得到的自身公网 IPv4:port（可多出口）。
        // 老客户端没有这段，照常走原来的单向打洞。
        if (const auto pubs = ext::parse_client_public_endpoints(block.header, block.payload);
            !pubs.empty())
        {
            std::string desc;
            for (const auto &pub : pubs)
            {
                std::string ip = std::format("{}.{}.{}.{}", pub.ip[0], pub.ip[1], pub.ip[2],
                                             pub.ip[3]);
                info.client_public_endpoints.emplace_back(ip, pub.port);
                if (!desc.empty())
                    desc += " / ";
                desc += ip + ":" + std::to_string(pub.port);
            }
            log("客户端公网端点：" + desc);
        }

        crypto::Nonce16 server_nonce{};
        if (::getrandom(server_nonce.data(), server_nonce.size(), 0)
            != static_cast<ssize_t>(server_nonce.size()))
        {
            return pse::err(io_error("getrandom 失败"));
        }

        const auto psk = crypto::load_psk();
        if (!psk.is_ok())
            return pse::err(psk.error());
        const auto derived = crypto::derive_session_keys(*client_nonce, server_nonce, *psk);
        if (!derived.is_ok())
            return pse::err(derived.error());
        keys = *derived;

        // ── 6. 能力与请求参数 ─────────────────────────────────────────────────
        const auto req_caps = ext::parse_capabilities(block.header, block.payload);
        info.client_ext_caps = req_caps.has_value() ? req_caps->raw : 0;
        info.input_negotiated =
            cfg.touch_enabled && req_caps.has_value() && req_caps->wants_pointer_input();
        info.client_draws_cursor = req_caps.has_value() && req_caps->draws_own_cursor();

        const auto flags = ext::parse_requested_flags(block.header, block.payload);
        const bool wants_server_notice = (flags & proto::kFlagServerNotice) != 0;
        info.client_wants_notice = wants_server_notice;
        const char *env_mode = std::getenv("TETHRLINK_MODE");
        info.mirror =
            (flags & 0x01) != 0 || (env_mode != nullptr && std::strcmp(env_mode, "mirror") == 0);

        info.client_bitrate = ext::parse_requested_bitrate(block.header, block.payload);
        info.client_adapt = (flags & 0x02) != 0;
        info.client_tcp_only = (flags & 0x04) != 0;
        info.client_fec = (flags & proto::kFlagFec) != 0;

        if ((flags & proto::kFlagAesGcm) != 0)
            keys.alg = proto::FrameAlg::AesGcm;
        log("握手扩展：flags=0x" + std::format("{:02x}", static_cast<unsigned>(flags))
            + "，请求码率=" + std::to_string(info.client_bitrate) + " kbps");
        log(keys.alg == proto::FrameAlg::AesGcm ? "帧加密：AES-128-GCM（AEAD）" :
                                                  "帧加密：AES-256-CTR + HMAC-SHA256");
        if (info.client_adapt)
        {
            info.adapt_floor_kbps =
                info.client_bitrate > 0 ? std::max(600, info.client_bitrate) : 1500;
            log("客户端启用自适应网络：码率底线 " + std::to_string(info.adapt_floor_kbps)
                + " kbps（上限仍按链路推导）");
            info.client_bitrate = 0;
        }

        const auto requested_size = ext::parse_requested_size(block.header, block.payload);
        if (requested_size.width > 0)
        {
            log("客户端请求分辨率：" + std::to_string(requested_size.width) + "×"
                + std::to_string(requested_size.height));
        }

        info.client_codec = ext::parse_codec_preference(block.header, block.payload);
        if (info.client_codec != proto::CodecPref::Auto)
            log("客户端指定编码：" + std::string(config::codec_name(info.client_codec)));

        {
            proto::CodecPref want =
                info.client_codec != proto::CodecPref::Auto ? info.client_codec : cfg.codec;
            std::uint8_t notice = 0;
            if (want == proto::CodecPref::H265 && !probe::hevc_encoder_available())
            {
                log("要 H.265 但本机没有 HEVC 编码器 → 本次用 H.264");
                notice |= proto::kNoticeHevcMissing;
                want = proto::CodecPref::H264;
            }
            if (want == proto::CodecPref::Jpeg && !probe::jpeg_encoder_available())
            {
                log("要 JPEG 但本机没有 JPEG 编码器 → 本次用 H.264");
                notice |= proto::kNoticeJpegMissing;
                want = proto::CodecPref::H264;
            }
            if (want == proto::CodecPref::Av1 && !probe::av1_encoder_available())
            {
                log("要 AV1 但本机没有 AV1 编码器 → 本次用 H.264");
                notice |= proto::kNoticeAv1Missing;
                want = proto::CodecPref::H264;
            }
            // 启动时 settings 里选了本机缺的编码器，apply_settings 已把 cfg.codec
            // 降级成 H.264 并记下原本要的是什么。客户端没指定编码（Auto）时也提醒它。
            if (info.client_codec == proto::CodecPref::Auto && want == proto::CodecPref::H264)
            {
                if (cfg.codec_downgraded_from == proto::CodecPref::H265)
                    notice |= proto::kNoticeHevcMissing;
                else if (cfg.codec_downgraded_from == proto::CodecPref::Av1)
                    notice |= proto::kNoticeAv1Missing;
            }
            if (wants_server_notice)
                info.notice_mask = notice;
            info.effective_codec = want;
            info.codec_name = want == proto::CodecPref::H265 ? "H.265" :
                              want == proto::CodecPref::Av1  ? "AV1" :
                              want == proto::CodecPref::Jpeg ? "JPEG" :
                                                               "H.264";
        }

        const int client_fps = ext::parse_requested_fps(block.header, block.payload);
        const int cap_fps = cfg.fps > 0 ? cfg.fps : 60;
        const int want_fps = client_fps > 0 ? client_fps : cap_fps;
        info.fps = std::min(cap_fps, want_fps);
        if (info.effective_codec == proto::CodecPref::Jpeg && info.fps > detail::kJpegFpsCap)
        {
            log("JPEG 每帧独立编码、体积大 → 本次帧率按 " + std::to_string(detail::kJpegFpsCap)
                + " fps（请求 " + std::to_string(info.fps) + " fps）");
            info.fps = detail::kJpegFpsCap;
        }
        if (!cfg.adapt_fps)
        {
            adaptive_fps_cap_.store(0);
            adaptive_fps_cap_at_ms_.store(0);
        }
        else
        {
            const int remembered = adaptive_fps_cap_.load();
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto at_ms = adaptive_fps_cap_at_ms_.load();
            const bool expired = remembered <= 0 || at_ms <= 0 || now_ms - at_ms > 120'000;
            if (expired)
            {
                if (remembered > 0)
                {
                    log("自适应降帧记录已过期（120s）→ 本次恢复完整帧率");
                    adaptive_fps_cap_.store(0);
                    adaptive_fps_cap_at_ms_.store(0);
                }
            }
            else if (info.fps > remembered)
            {
                log("上次会话因编码阻塞把帧率上限记为 " + std::to_string(remembered) + " fps → 本次按 "
                    + std::to_string(remembered) + " fps（自适应降帧，120s 后自动恢复）");
                info.fps = remembered;
            }
        }

        if (info.fps > 0 && info.fps != cap_fps)
        {
            log("客户端请求 " + std::to_string(want_fps) + " fps → 本次按 "
                + std::to_string(info.fps) + " fps（服务端上限 " + std::to_string(cap_fps) + "）");
        }

        // ── 7. 推流尺寸 ──────────────────────────────────────────────────────
        int monitor_w = display::kFallbackWidth;
        int monitor_h = display::kFallbackHeight;
        if (const auto res = display::detect_primary_resolution())
        {
            monitor_w = res->first;
            monitor_h = res->second;
        }
        const auto geo = resolve_geometry(cfg_, info.mirror, requested_size, info.screen_w,
                                          info.screen_h, monitor_w, monitor_h);
        info.width = geo.width;
        info.height = geo.height;
        log("Starting — " + std::to_string(geo.width) + "×" + std::to_string(geo.height) + " @ "
            + std::to_string(info.fps) + " FPS" + (info.mirror ? "（镜像）" : ""));

        // ── 8. 应答 ──────────────────────────────────────────────────────────
        const bool use_gcm = keys.alg == proto::FrameAlg::AesGcm;
        const auto magic = use_gcm ? (info.input_negotiated ? std::span(proto::kMagicOk2Gcm) :
                                                              std::span(proto::kMagicOkGcm)) :
                                     (info.input_negotiated ? std::span(proto::kMagicOk2) :
                                                              std::span(proto::kMagicOk));
        reply.assign(magic.begin(), magic.end());
        reply.resize(magic.size() + 4 + 4 + 1, '\0');
        net::put_be32(reinterpret_cast<std::uint8_t *>(reply.data()) + magic.size(),
                      static_cast<std::uint32_t>(info.width));
        net::put_be32(reinterpret_cast<std::uint8_t *>(reply.data()) + magic.size() + 4,
                      static_cast<std::uint32_t>(info.height));
        reply[magic.size() + 8] = static_cast<char>(info.effective_codec);
        reply.append(reinterpret_cast<const char *>(server_nonce.data()), server_nonce.size());
        const auto connect = uname_hash();
        reply.append(reinterpret_cast<const char *>(connect.data()), connect.size());

        // 默认在支持输入时声明 nt=1（原生多点触控，对齐 Windows InjectTouchInput）；
        // 如需强制客户端退回鼠标模拟，可设 TETHRLINK_NATIVE_TOUCH=0。
        const char *nt_env = ::getenv("TETHRLINK_NATIVE_TOUCH");
        const bool advertise_native_touch =
            info.input_negotiated && (nt_env == nullptr || std::string_view(nt_env) != "0");
        // 跨网段 / VPN 组网握手前实时刷新一次多出口 STUN（<=0.65s），确保校园网/运营商
        // NAT 映射处于热态不过期；局域网/USB 直连跳过，零额外开销。
        if (udp_fd_ >= 0 && udp_coord_.has_value() && detail::peer_is_wide(peer_ip))
        {
            std::string stun_target;
            const auto fresh = net::resolve_mappings_multi(udp_fd_, 0.65, &stun_target);
            if (!fresh.empty())
            {
                if (!stun_target.empty())
                    udp_coord_->stun_target = stun_target;
                udp_coord_->external = fresh.front();
                udp_coord_->stable = true;
                udp_coord_->extra_externals.assign(fresh.begin() + 1, fresh.end());
                log("UDP 公网出口刷新：" + udp_coord_->describe());
            }
        }
        if (udp_coord_.has_value())
            reply += udp_coord_->encode(advertise_native_touch);
        else
            reply += net::PeerCoordinate{}.encode(advertise_native_touch);
        reply.push_back('\n');

        return pse::ok();
    }

}  // namespace tethrlink::core
