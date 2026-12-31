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
        // 恢复上限：记下最近一次触发拥塞的码率，之后最多回升到它的 90%，
        // 避免「平稳 10s 升 8% → 再次抖动降 25% → 再升」的极限环把用户
        // 每隔几秒到几十秒就看到一次码率/画质波动。
        int recover_ceiling_kbps = start_kbps;
        int ceiling_raise_streak = 0;
        // 建连前几秒的 IDR 突发、P2P 打洞切换与统计冷启动会让 P95 短暂冲高，
        // 若立刻连续降 25% 会在刚连上时糊两三次；前 8 秒只采样不作为降码率依据。
        int stats_ticks = 0;
        // 与 Windows 端一致的底线保护：高分屏且非跨网段时 10 Mbps，其余 8 Mbps。
        const auto effective_floor_kbps = [&]() -> int {
            if (floor_kbps <= 0)
                return 0;
            return std::max(floor_kbps, (out_width >= 2000 && wide_field == 0) ? 10000 : 8000);
        };
        const auto degrade = [&](std::string &what) -> bool {
            if (stats_ticks <= 8)
                return false;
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
            // 一次降 25%：CBR 码率就是总码率，链路饱和后 15% 的小步降级要拖 3~5 秒，
            // 期间拥塞/关键帧请求已经把放大窗口的交互体验拖垮；快速降到可承载区间更稳。
            const int next = std::max(eff_floor, cur_kbps * 75 / 100);
            if (next >= cur_kbps || !proc_ptr->set_bitrate(next))
                return false;
            // 失败点在当前码率附近；恢复时压到失败点的 90%，留出 Wi-Fi 波动余量。
            recover_ceiling_kbps =
                std::min(recover_ceiling_kbps, std::max(eff_floor, cur_kbps * 90 / 100));
            ceiling_raise_streak = 0;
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
            // 恢复步幅放缓到 +6%，并严格受最近失败点限制，稳定后不会反复冲顶。
            const int cap = std::min(start_kbps, recover_ceiling_kbps);
            const int next = std::min(cap, cur_kbps * 106 / 100);
            if (next <= cur_kbps || !proc_ptr->set_bitrate(next))
                return false;
            cur_kbps = next;
            if (tunnel_ptr != nullptr)
                tunnel_ptr->update_pacing_kbps(next);
            what = "码率升到 " + std::to_string(next) + " kbps";
            return true;
        };

        int peer_stall_secs = 0;
        unsigned long long prev_waits = 0;
        int stall_streak = 0;
        int calm_streak = 0;
        int jitter_streak = 0;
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
            ++stats_ticks;
            const bool warming_up = stats_ticks <= 8;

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
                    if (delta > 150 && !warming_up)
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
                        // 相对基线只允许 10ms/35% 的余量：Wi-Fi 链路上 17Mbps 的 120fps
                        // 流会把 RTT P95 从 ~20ms 抬到 ~41ms，但还没到丢包/180ms；
                        // 等丢帧再降码率已经太晚，放大/高速滑动时就是持续小卡顿。
                        const bool jitter_bad =
                            crtt > 0 && baseline_rtt > 0
                            && crtt > std::max(baseline_rtt + 10, baseline_rtt * 135 / 100);
                        latest_jitter_bad = jitter_bad;
                        if (jitter_bad && !warming_up)
                            ++jitter_streak;
                        else
                            jitter_streak = 0;
                        const bool hard_cong = cdrop_delta > 2 || (crtt > 0 && crtt > rtt_limit);
                        if (hard_cong || jitter_streak >= 2)
                        {
                            calm_streak = 0;
                            std::string what;
                            // 相对抖动持续 2 秒也算拥塞：窗口放大等大动态场景下，
                            // 等 P95 超过 180ms 或已经丢帧再降码率已经太晚。
                            if (degrade(what))
                            {
                                jitter_streak = 0;
                                log("客户端链路" + std::string(hard_cong ? "反馈拥塞" : "持续抖动")
                                    + "（丢帧=" + std::to_string(cdrop_delta)
                                    + ", P95=" + std::to_string(crtt) + "ms, 基线="
                                    + std::to_string(baseline_rtt) + "ms）→ " + what);
                            }
                        }
                    }
                }
                if (queue_backed && !warming_up)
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
                }
                else if (waits_now > prev_waits)
                {
                    prev_waits = waits_now;
                    if (!warming_up)
                        ++stall_streak;
                    calm_streak = 0;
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
                    // 高延迟（超过基线相对阈值/持续相对抖动）或丢帧时禁止回升码率。
                    prev_waits = waits_now;
                    calm_streak = 0;
                }
                else
                {
                    prev_waits = waits_now;
                    ++calm_streak;
                    // 15 秒平稳才慢回升 6%：缩短/加大会在临界链路形成
                    //「恢复→抖动→降码率」极限环，每次降码率都会让画面短暂变模糊。
                    if (calm_streak >= 15
                        && (is_jpeg ? cur_quality < start_quality
                                    : cur_kbps < std::min(start_kbps, recover_ceiling_kbps)))
                    {
                        calm_streak = 0;
                        std::string what;
                        if (recover(what))
                            log("链路恢复稳定 → " + what);
                    }
                    // 长时间（>=2 分钟）无抖动时才允许把恢复上限缓慢上探 3%，
                    // 这样网络真的变好时码率还能升回去，但不会每 10 秒试探一次。
                    ++ceiling_raise_streak;
                    if (ceiling_raise_streak >= 120
                        && recover_ceiling_kbps < start_kbps)
                    {
                        ceiling_raise_streak = 0;
                        recover_ceiling_kbps =
                            std::min(start_kbps, recover_ceiling_kbps * 103 / 100);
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
                if (fps_stall_streak >= 3 && !warming_up && bitrate_at_floor && cur_fps > 45 && fps_drops < 3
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
