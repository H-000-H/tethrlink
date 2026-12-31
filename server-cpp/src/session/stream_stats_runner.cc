#include "core/server_core.hh"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <format>

#include "app/stream_process.hh"
#include "core/unique_fd.hh"
#include "net/tcp_metrics.hh"
#include "session/session_internal.hh"

namespace tethrlink::core
{

    void ServerCore::run_stream_stats_loop(std::atomic<bool> &stats_stop,
                                           stream::StreamProcess *proc_ptr, int start_kbps,
                                           int floor_kbps, int out_width,
                                           const std::string &stat_peer_ip, int max_fps_field,
                                           int wide_field, bool adapt_fps_field, int conn_fd,
                                           net::RudpTunnel *tunnel_ptr, bool is_jpeg,
                                           int start_quality, const std::string &use_pixfmt)
    {
        if (proc_ptr == nullptr)
            return;

        UniqueFd stat_fd{::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
        sockaddr_in stat_addr{};
        bool stat_ready = false;
        if (stat_fd.valid())
        {
            stat_addr.sin_family = AF_INET;
            stat_addr.sin_port = htons(8766);
            stat_ready = ::inet_pton(AF_INET, stat_peer_ip.c_str(), &stat_addr.sin_addr) == 1;
        }

        int cur_kbps = start_kbps;
        int cur_quality = start_quality;
        // 与 Windows 端一致的底线保护：高分屏且非跨网段时 10 Mbps，其余 8 Mbps。
        const auto effective_floor_kbps = [&]() -> int {
            if (floor_kbps <= 0)
                return 0;
            return std::max(floor_kbps, (out_width >= 2000 && wide_field == 0) ? 10000 : 8000);
        };
        const auto degrade = [&](std::string &what) -> bool {
            if (is_jpeg)
            {
                const int next = std::max(detail::kJpegQualityFloor, cur_quality - 8);
                if (next >= cur_quality || !proc_ptr->set_quality(next))
                    return false;
                cur_quality = next;
                what = "JPEG 画质降到 " + std::to_string(next);
                return true;
            }
            const int eff_floor = effective_floor_kbps();
            const int next = std::max(eff_floor, cur_kbps * 85 / 100);
            if (next >= cur_kbps || !proc_ptr->set_bitrate(next))
                return false;
            cur_kbps = next;
            if (tunnel_ptr != nullptr)
                tunnel_ptr->update_pacing_kbps(next);
            what = "码率降到 " + std::to_string(next) + " kbps";
            return true;
        };
        const auto recover = [&](std::string &what) -> bool {
            if (is_jpeg)
            {
                const int next = std::min(start_quality, cur_quality + 4);
                if (next <= cur_quality || !proc_ptr->set_quality(next))
                    return false;
                cur_quality = next;
                what = "JPEG 画质升到 " + std::to_string(next);
                return true;
            }
            const int next = std::min(start_kbps, cur_kbps * 112 / 100);
            if (next <= cur_kbps || !proc_ptr->set_bitrate(next))
                return false;
            cur_kbps = next;
            if (tunnel_ptr != nullptr)
                tunnel_ptr->update_pacing_kbps(next);
            what = "码率升到 " + std::to_string(next) + " kbps";
            return true;
        };

        // 运行中补帧节拍帧率：链路抖动/丢帧时临时下调（同帧码率预算下总码率与包率近似按比例下降），
        // 平稳后再逐步恢复，避免高帧率高码率把 Wi-Fi/跨网链路打满导致延迟与画面割裂。
        int cur_pace_fps = max_fps_field;
        const int pace_floor = std::min(max_fps_field, 60);
        const auto pace_down = [&](std::string &what) -> bool {
            if (is_jpeg || max_fps_field <= 60 || cur_pace_fps <= pace_floor)
                return false;
            const int next = std::max(pace_floor, cur_pace_fps - 30);
            if (next >= cur_pace_fps || !proc_ptr->set_pace_fps(next))
                return false;
            cur_pace_fps = next;
            what = "补帧节拍降到 " + std::to_string(next) + " fps";
            return true;
        };
        const auto pace_up = [&](std::string &what) -> bool {
            if (is_jpeg || max_fps_field <= 60 || cur_pace_fps >= max_fps_field)
                return false;
            const int next = std::min(max_fps_field, cur_pace_fps + 30);
            if (next <= cur_pace_fps || !proc_ptr->set_pace_fps(next))
                return false;
            cur_pace_fps = next;
            what = "补帧节拍升到 " + std::to_string(next) + " fps";
            return true;
        };

        int peer_stall_secs = 0;
        unsigned long long prev_waits = 0;
        int stall_streak = 0;
        int calm_streak = 0;
        int pace_calm_streak = 0;
        int pace_jitter_streak = 0;
        int queue_backed_streak = 0;
        std::uint64_t prev_nacks = 0;
        int nack_streak = 0;
        std::uint64_t last_frames_total = 0;
        std::uint64_t prev_client_drops = client_drop_accum_.load(std::memory_order_relaxed);
        std::uint64_t prev_client_seq = client_link_stats_seq_.load(std::memory_order_relaxed);
        int baseline_rtt = 0;
        int cur_fps = max_fps_field;
        int fps_stall_streak = 0;
        int fps_drops = 0;
        int secs_since_fps_drop = 99;
        std::deque<std::string> recent;

        stream::StreamEvent ev{};
        while (!stats_stop.load(std::memory_order_relaxed) && proc_ptr->next_event(ev))
        {
            if (!ev.stats.has_value())
            {
                std::string line = std::move(ev.log_line);
                if (!line.empty())
                {
                    const bool loud = line.find("ERROR") != std::string::npos
                                   || line.find("Error") != std::string::npos
                                   || line.find("error") != std::string::npos
                                   || line.find("WARN") != std::string::npos
                                   || line.find("失败") != std::string::npos
                                   || line.find("错误") != std::string::npos;
                    if (loud)
                        log("  [stream] " + line);
                    recent.push_back(std::move(line));
                    while (recent.size() > 40)
                        recent.pop_front();
                }
                ev = {};
                continue;
            }
            const auto &st = ev.stats;

            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                state_.fps = st->fps;
                state_.dropped = static_cast<int>(st->dropped);
                state_.overflows = static_cast<int>(st->stalls);
                last_frames_total = st->frames_total;
            }

            if (st->peak_stall_ms >= 5000.0)
            {
                if (++peer_stall_secs >= 2)
                {
                    log("发送持续阻塞（峰值 " + std::to_string(static_cast<int>(st->peak_stall_ms))
                        + "ms）→ 判定对端不读，结束会话");
                    session_peer_dead_.store(true, std::memory_order_relaxed);
                }
            }
            else
            {
                peer_stall_secs = 0;
            }

            std::uint64_t latest_cdrop_delta = 0;
            bool latest_jitter_bad = false;
            const int latest_crtt = client_rtt_p95_ms_.load(std::memory_order_relaxed);
            int rtt_limit = std::max(180, baseline_rtt > 0 ? (baseline_rtt * 2 + 50) : 200);
            const bool udp_active = (tunnel_ptr != nullptr && !tunnel_ptr->fallback_active());

            if (floor_kbps > 0 && proc_ptr != nullptr)
            {
                bool queue_backed = false;
                if (conn_fd >= 0 && !udp_active)
                {
                    if (const auto m = net::read_link_metrics(conn_fd); m.has_value())
                    {
                        const double rate_bps = m->delivery_bps > 0 ?
                                                    static_cast<double>(m->delivery_bps) :
                                                    static_cast<double>(cur_kbps) * 1000.0;
                        const double queued_ms =
                            rate_bps > 0 ?
                                static_cast<double>(m->notsent_bytes) * 8.0 * 1000.0 / rate_bps :
                                0.0;
                        queue_backed = queued_ms > 120.0;
                    }
                }
                if (udp_active)
                {
                    const auto sn = tunnel_ptr->stats().nacks;
                    const auto delta = sn - prev_nacks;
                    prev_nacks = sn;
                    if (delta > 150)
                        ++nack_streak;
                    else
                        nack_streak = 0;
                    if (nack_streak >= 2)
                    {
                        nack_streak = 0;
                        std::string what;
                        if (degrade(what))
                        {
                            calm_streak = 0;
                            log("UDP 丢片偏多（NACK " + std::to_string(delta) + "/s）→ " + what);
                        }
                    }
                }
                {
                    const auto cseq = client_link_stats_seq_.load(std::memory_order_acquire);
                    if (cseq != prev_client_seq)
                    {
                        prev_client_seq = cseq;
                        const auto cdrops_now = client_drop_accum_.load(std::memory_order_relaxed);
                        const auto cdrop_delta = cdrops_now - prev_client_drops;
                        prev_client_drops = cdrops_now;
                        latest_cdrop_delta = cdrop_delta;
                        const int crtt = client_rtt_p95_ms_.load(std::memory_order_relaxed);
                        // 基线 RTT 相对膨胀判定（与 Windows 端一致）：适配高基线链路，
                        // 避免把 190ms 这类正常延迟误判成拥塞。
                        if (crtt > 0)
                        {
                            if (baseline_rtt == 0 || crtt < baseline_rtt)
                                baseline_rtt = crtt;
                            else if (calm_streak >= 10)
                                baseline_rtt = std::min(crtt, baseline_rtt + 1);
                            rtt_limit = std::max(180, baseline_rtt * 2 + 50);
                        }
                        const bool jitter_bad =
                            crtt > 0 && baseline_rtt > 0
                            && crtt > std::max(85, baseline_rtt * 2);
                        latest_jitter_bad = jitter_bad;
                        if (jitter_bad)
                            ++pace_jitter_streak;
                        else
                            pace_jitter_streak = 0;
                        if (cdrop_delta > 2 || (crtt > 0 && crtt > rtt_limit))
                        {
                            calm_streak = 0;
                            pace_calm_streak = 0;
                            std::string what;
                            if (degrade(what))
                            {
                                calm_streak = 0;
                                log("客户端链路反馈拥塞（丢帧=" + std::to_string(cdrop_delta)
                                    + ", P95=" + std::to_string(crtt) + "ms, 基线="
                                    + std::to_string(baseline_rtt) + "ms）→ " + what);
                            }
                            std::string pw;
                            if (pace_down(pw))
                            {
                                pace_jitter_streak = 0;
                                log("客户端链路反馈拥塞（丢帧=" + std::to_string(cdrop_delta)
                                    + ", P95=" + std::to_string(crtt) + "ms, 基线="
                                    + std::to_string(baseline_rtt) + "ms）→ " + pw);
                            }
                        }
                        else if (pace_jitter_streak >= 2)
                        {
                            pace_jitter_streak = 0;
                            pace_calm_streak = 0;
                            std::string pw;
                            if (pace_down(pw))
                            {
                                log("客户端链路相对抖动（P95=" + std::to_string(crtt)
                                    + "ms, 基线=" + std::to_string(baseline_rtt) + "ms）→ "
                                    + pw);
                            }
                        }
                    }
                }
                if (queue_backed)
                {
                    ++queue_backed_streak;
                    if (queue_backed_streak >= 2)
                    {
                        queue_backed_streak = 0;
                        std::string what;
                        if (degrade(what))
                        {
                            calm_streak = 0;
                            log("发送队列积压 → " + what);
                        }
                    }
                }
                else
                {
                    queue_backed_streak = 0;
                }
                const auto waits_now = st->stalls;
                const bool link_unhealthy = queue_backed || nack_streak > 0
                                         || latest_cdrop_delta > 2 || latest_crtt > rtt_limit
                                         || latest_jitter_bad;
                if (queue_backed)
                {
                    prev_waits = waits_now;
                    calm_streak = 0;
                    pace_calm_streak = 0;
                }
                else if (waits_now > prev_waits)
                {
                    prev_waits = waits_now;
                    ++stall_streak;
                    calm_streak = 0;
                    pace_calm_streak = 0;
                    if (stall_streak >= 2)
                    {
                        stall_streak = 0;
                        std::string what;
                        if (degrade(what))
                            log("网络拥塞（发送阻塞）→ " + what);
                    }
                }
                else if (link_unhealthy)
                {
                    // 高延迟（超过基线相对阈值）或持续丢帧时禁止回升码率/节拍帧率。
                    prev_waits = waits_now;
                    calm_streak = 0;
                    pace_calm_streak = 0;
                }
                else
                {
                    prev_waits = waits_now;
                    ++calm_streak;
                    ++pace_calm_streak;
                    if (calm_streak >= 4
                        && (is_jpeg ? cur_quality < start_quality : cur_kbps < start_kbps))
                    {
                        calm_streak = 0;
                        std::string what;
                        if (recover(what))
                            log("链路恢复稳定 → " + what);
                    }
                    if (pace_calm_streak >= 12 && cur_pace_fps < max_fps_field)
                    {
                        pace_calm_streak = 0;
                        std::string what;
                        if (pace_up(what))
                            log("链路持续平稳 → " + what);
                    }
                }
            }

            if (adapt_fps_field && floor_kbps > 0 && proc_ptr != nullptr)
            {
                ++secs_since_fps_drop;
                // 仅当 P2P UDP 本身确实拥塞且编码同时阻塞时才降帧；
                // 其他录屏软件（如 ToDesk）抢占采集/硬编导致的短暂阻塞不能直接锁死帧率。
                const bool ue_congested = udp_active && (latest_cdrop_delta > 0 || latest_crtt > 320);
                const bool congested_at_fps = ue_congested && st->peak_stall_ms > 180.0;
                if (congested_at_fps)
                    ++fps_stall_streak;
                else
                    fps_stall_streak = 0;
                const bool bitrate_at_floor = cur_kbps <= floor_kbps + 200;
                if (fps_stall_streak >= 3 && bitrate_at_floor && cur_fps > 45 && fps_drops < 3
                    && secs_since_fps_drop >= 6)
                {
                    const int next_fps = std::max(45, cur_fps - 15);
                    cur_fps = next_fps;
                    ++fps_drops;
                    fps_stall_streak = 0;
                    secs_since_fps_drop = 0;
                    adaptive_fps_cap_.store(next_fps);
                    adaptive_fps_cap_at_ms_.store(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    log("链路持续拥塞（P95=" + std::to_string(latest_crtt) + "ms，峰值阻塞 "
                        + std::to_string(static_cast<int>(st->peak_stall_ms))
                        + "ms，码率已在底线）→ 帧率上限记为 " + std::to_string(next_fps)
                        + " fps，下一次连接生效（会话中改会打断编码器）");
                }
            }

            if (stat_ready)
            {
                const auto stat = std::format(
                    R"({{"app":"TLSTAT","fps":{},"mbps":{:.2f},"kbps":{},"maxfps":{},"src":{},"peakms":{:.1f},"cong":{},"drop":{},"wide":{}}})",
                    st->fps, st->mbps, cur_kbps, max_fps_field, st->sources, st->peak_stall_ms,
                    st->stalls, st->dropped, wide_field);
                (void)::sendto(stat_fd.get(), stat.data(), stat.size(), 0,
                               reinterpret_cast<const sockaddr *>(&stat_addr), sizeof(stat_addr));
            }
            ev = {};
        }

        if (!stats_stop.load(std::memory_order_relaxed)
            && !session_evict_.load(std::memory_order_relaxed)
            && !session_peer_dead_.load(std::memory_order_relaxed) && last_frames_total == 0
            && use_pixfmt != "nv12")
        {
            const int bit = (use_pixfmt == "p010") ? 1 : 2;
            blocked_pixfmt_mask_.fetch_or(bit, std::memory_order_relaxed);
            log("⚠ 扩展色彩格式 " + use_pixfmt + " 启动 0 帧退出 → 下次自动回落 NV12");
        }
        if (!recent.empty())
        {
            log("视频管线已退出，最后 " + std::to_string(recent.size()) + " 行输出：");
            for (const auto &line : recent)
                log("  [stream] " + line);
        }
    }

}  // namespace tethrlink::core
