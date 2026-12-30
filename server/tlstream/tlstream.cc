// tlstream.cpp —— TethrLink 视频管线（现代 C++ / 低占用实现）
// 为什么存在：
// 原 Python 发送链路每帧都要经过解释器。strace -c 实测 futex 占 50.4%、
// 11 万次调用（其中 1.1 万次 EAGAIN），37 个线程互相争抢 GIL —— CPU 不是
// 花在「干活」，是花在「排队等锁」。把这条链路交给 C++，GIL 就不存在了。
// 低占用手段（按收益排序）：
// 1. 脱离 GIL —— 帧处理全程在 GStreamer 流线程，Python 只做控制
// 2. --zero-copy：pipewiresrc(always-copy=false) + DMABuf caps 直通
// vah264enc，帧停留在 GPU 显存，省掉每帧 ~2.4MB 的 CPU 往返。
// 代价：不能再用 compositor 补帧（它是软件元素，会拉回 CPU），
// 所以该模式依赖上游持续产帧；画面静止时可能读超时。
// 3. scatter-gather 发送（sendmsg + iovec），载荷零拷贝
// 4. 统计走单调递增计数，每秒聚合一次，不做逐帧格式化
// 5. pipeline 字符串一次性构建，避免循环内分配
// 现代 C++：RAII 管理 GObject、std::span 表示帧、std::optional 表可选参数、
// constexpr / [[nodiscard]] / enum、删除拷贝构造。
// 用法：
// tlstream --fd=7 --node-id=42 --width=1512 --height=1080 --fps=60
// --encoder="vah264enc bitrate=16000 key-int-max=60" [--zero-copy] [--verbose]
// 编译：
// g++ -O2 -std=c++20 tlstream.cpp -o tlstream
// $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)

extern "C" {
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video-event.h>

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/params.h>
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <getopt.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <print>
#include <random>
#include <span>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace tl
{

    /**
 * ── 源帧计数（mutter 真实出帧率）──────────────────────────────────────────
 * compositor 会把稀疏的源帧补成恒定帧率，所以"输出 60 fps"并不代表
 * mutter 每秒送来 60 个**内容不同**的帧——补出来的都是旧帧复制。
 * 虚拟屏没有硬件光标，光标是被 mutter 画进帧里的，所以真正决定"光标
 * 最多能每秒更新多少次"的是这个源帧率，而不是输出帧率。
 * 在 videoconvert 的 sink pad 上挂探针数真正进入管线的 buffer 即可。
 */
    static std::atomic<std::uint64_t> g_src_frames{0};
    static std::atomic<std::uint64_t> g_src_last{0};

    static GstPadProbeReturn count_src_frame(GstPad *, GstPadProbeInfo *, gpointer)
    {
        g_src_frames.fetch_add(1, std::memory_order_relaxed);
        return GST_PAD_PROBE_OK;
    }

    // ── 协议常量 ────────────────────────────────────────────────────────────────
    constexpr std::size_t kHeaderSize = 4;  // 大端 uint32 长度前缀
    constexpr std::size_t kIvSize = 12;
    constexpr std::size_t kTagSize = 16;

    /**
 * 帧格式 v4：len(4) | iv(8) | tag(8) | ciphertext
 * ciphertext = AES-128-CTR(enc_key, iv8 || 0^8, payload)
 * tag        = HMAC-SHA256(mac_key, iv || ciphertext)[:8]
 * 与 Python 侧 core/frame_auth.py 逐字节一致；PSK 由 TETHRLINK_PSK 提供。
 */
    constexpr char kDefaultPsk[] = "tethrlink-dev-psk";

    struct FrameKeys
    {
        std::array<unsigned char, 32> enc{};
        std::array<unsigned char, 32> mac{};
    };

    [[nodiscard]] const FrameKeys &frame_keys()
    {
        static const FrameKeys keys = [] {
            FrameKeys k{};
            // 优先使用握手时下发的会话密钥（hex），每条连接都不同
            const char *enc_hex = std::getenv("TETHRLINK_ENC_KEY");
            const char *mac_hex = std::getenv("TETHRLINK_MAC_KEY");
            auto from_hex = [](const char *t, unsigned char *out, std::size_t n) {
                if (t == nullptr || std::strlen(t) != n * 2)
                    return false;
                for (std::size_t i = 0; i < n; ++i)
                {
                    unsigned int b = 0;
                    if (std::sscanf(t + i * 2, "%2x", &b) != 1)
                        return false;
                    out[i] = static_cast<unsigned char>(b);
                }
                return true;
            };
            if (from_hex(enc_hex, k.enc.data(), k.enc.size())
                && from_hex(mac_hex, k.mac.data(), k.mac.size()))
            {
                return k;  // 会话密钥可用，直接返回
            }
            std::println(stderr, "[tlstream] 未收到会话密钥，回退到 PSK 派生");

            const char *env = std::getenv("TETHRLINK_PSK");
            std::string psk =
                (env != nullptr && *env != '\0') ?
                    std::string(env) :
                    (std::println(stderr, "[tlstream] TETHRLINK_PSK 未设置，使用内置开发密钥"),
                     std::string(kDefaultPsk));

            unsigned int len = 0;
            unsigned char digest[EVP_MAX_MD_SIZE];
            std::string enc_src = psk + "enc";
            std::string mac_src = psk + "mac";
            EVP_Digest(enc_src.data(), enc_src.size(), digest, &len, EVP_sha256(), nullptr);
            std::memcpy(k.enc.data(), digest, k.enc.size());
            EVP_Digest(mac_src.data(), mac_src.size(), digest, &len, EVP_sha256(), nullptr);
            std::memcpy(k.mac.data(), digest, k.mac.size());
            return k;
        }();
        return keys;
    }

    /**
 * 帧加密算法：`TETHRLINK_FRAME_ALG=gcm` 时走 AES-128-GCM（AEAD，一次遍历），
 * 否则沿用 AES-256-CTR + HMAC-SHA256。由服务端在握手协商后通过环境变量下发
 * （协商位在 TLX1 flags bit3，应答魔数 TLOG/TLOG2 告知客户端）。
 *
 * 两套算法共用同一份 32 字节 enc 密钥：GCM 取前 16 字节作 AES-128 密钥。
 * 帧线上布局不变（[len:4][iv:12][tag:16][ct]）—— tag 就是 GCM 的 16 字节 tag。
 */
    [[nodiscard]] inline bool use_gcm() noexcept
    {
        const char *a = std::getenv("TETHRLINK_FRAME_ALG");
        return a != nullptr && a[0] == 'g' && a[1] == 'c' && a[2] == 'm';
    }

    /** IV 必须是会话内单调计数：CTR 模式下 IV 重用会把两帧明文异或泄漏出去。 */
    [[nodiscard]] std::uint64_t next_iv() noexcept
    {
        static std::atomic<std::uint64_t> counter{
            static_cast<std::uint64_t>(std::random_device{}())};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    /** AES-128-CTR 原地加密（CTR 加解密同操作），out 必须与 payload 等长。 */
    void aes_ctr(std::span<const std::uint8_t> payload,
                 const std::array<unsigned char, kIvSize> &iv8,
                 std::vector<std::uint8_t> &out) noexcept
    {
        out.resize(payload.size() + 16);  // CTR 不改变长度；EVP 需要留块
        std::array<unsigned char, 16> iv16{};
        std::memcpy(iv16.data(), iv8.data(), kIvSize);

        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        int outl = 0;
        int total = 0;
        if (ctx != nullptr
            && EVP_EncryptInit_ex(ctx, EVP_aes_256_ctr(), nullptr, frame_keys().enc.data(),
                                  iv16.data())
                   == 1
            && EVP_EncryptUpdate(ctx, out.data(), &outl, payload.data(),
                                 static_cast<int>(payload.size()))
                   == 1)
        {
            total = outl;
            int fin = 0;
            EVP_EncryptFinal_ex(ctx, out.data() + total, &fin);
            total += fin;
        }
        if (ctx != nullptr)
            EVP_CIPHER_CTX_free(ctx);
        out.resize(static_cast<std::size_t>(total));
    }

    void compute_tag(const std::array<unsigned char, kIvSize> &iv8,
                     std::span<const std::uint8_t> ct, std::uint8_t out[kTagSize]) noexcept
    {
        std::vector<std::uint8_t> mac_input;
        mac_input.reserve(kIvSize + ct.size());
        mac_input.insert(mac_input.end(), iv8.begin(), iv8.end());
        mac_input.insert(mac_input.end(), ct.begin(), ct.end());

        unsigned int len = 0;
        unsigned char digest[EVP_MAX_MD_SIZE];
        HMAC(EVP_sha256(), frame_keys().mac.data(), static_cast<int>(frame_keys().mac.size()),
             mac_input.data(), mac_input.size(), digest, &len);
        std::memcpy(out, digest, kTagSize);
    }
    constexpr int kDefaultFps = 60;
    /**
 * 对端不可写时最多等多久（毫秒）再判定断线。
 * **这个值不能太小。** 原先是 3000ms，注释写的是"给足 TCP 重传的余地"，
 * 但实测它在两种完全正常的场景下会误杀：
 * 1. 客户端刚握手完、正在试 UDP 打洞的那 1.5~2.2 秒里完全不读 TCP
 * （它得等打洞结果才知道要不要用 UDP）。服务端这边照常推流，
 * 发送缓冲区几毫秒就填满 → sendmsg 持续 EAGAIN → 3 秒判死 →
 * 客户端打洞失败回头读 TCP，读到的是 EOF：「连上了但黑屏」。
 * 2. 弱链路（Tailscale 走中继、校园网拥塞）上 CBR 码率瞬间打满队列，
 * 内核重传还没跑完就被判死。
 * 这两条就是用户报的「扩展屏卡顿」的两个主因之一（另一个是编码器识别
 * 失败导致 fps=0，已在本文件下面的编码器探测里修掉）。当时查了很久合成
 * 开销、核显频率、is-platform 开关，其实都不是 —— 先看这里。
 * 判"对端是否还活着"本来就不该用"写得进去"当判据 —— 写不进去只说明
 * 缓冲区满，**对端可能好好地在那儿只是还没读**。真正的死亡判据是
 * 内核报错误（EPIPE/ECONNRESET，那些分支会立刻 return false）或对端
 * FIN（由 peer_watchdog 用 POLLRDHUP 独立检测）。所以这里给足 20 秒，
 * 只用于兜底"对端彻底消失但内核还没察觉"这种极少数情况。
 * 20 秒也不会让平板长时间黑屏而不报错：真断了的时候 peer_watchdog 会先
 * 一步发现 POLLRDHUP，毫秒级别就退出了；这条路径只负责"挂死"的对端。
 */
    constexpr int kSendTimeoutMs = 20000;

    /**
 * 带内信令的 subtype。帧头是 `0xFFFFFFFF`，后面跟 subtype(1)（+ 可选的
 * 一个字节值）。客户端读到 `0xFFFFFFFF` 就不再当视频帧解析。
 *
 * 1 = 服务端主动停止（原有）；2 = 隐私模式状态变了（value 0/1）。
 * 加新的 subtype 必须**三端同时**认识，否则老客户端会把它当"未知 subtype"
 * 而断开 —— 这正是 SUMMARY 里那条"单边扩展 = 静默失败"的由来。
 */
    constexpr std::uint8_t kControlSubtypePrivacy = 2;
    /**
 * 超过这么久没有新帧，就认为画面静止，重发缓存的关键帧给客户端保活。
 * 客户端（Android）的 socket 读超时是 3000 ms。
 * 这个阈值直接决定卡顿频率，别乱调小：每次保活都要重发一个完整 IDR
 * （实测 1512×1080 约 296 KB = 2.37 Mbps·s），而 CBR 目标只有 14.7 Mbps，
 * 相当于一次性吃掉 160 ms 的码率预算，编码器随后要从后面几帧里补回来 ——
 * 表现就是「停一下再动，画面卡一下然后恢复正常」。
 * 实测 900 ms 时 5 分钟触发了 160 次。改成 2000 ms 后，2 秒以内的停顿
 * 完全不触发（那才是绝大多数停顿），仍给 3 秒超时留 1 秒余量。
 */
    constexpr gint64 kIdleThresholdUs = 2000 * 1000;
    constexpr guint kKeepaliveTickMs = 250;
    /**
 * 峰值帧率的采样桶宽度。100 ms 足够容纳 -25%/+25% 的时钟抖动，
 * 又短到能反映出"这一秒里有没有那么一小段是真的在按目标帧率跑"。
 */
    constexpr gint64 kBucketUs = 100 * 1000;
    /** 统计日志超过这个大小就清空重来，避免长期运行把磁盘写满。 */
    constexpr std::uintmax_t kLogMaxBytes = 512 * 1024;
    /** 恒定帧率模式下，补出来的重复帧最多积压多久。见 build_pipeline 的说明。 */
    constexpr int kFixedRateCapMs = 100;

    /** ── RAII：GObject 家族统一用 gst_object_unref ─────────────────────────────── */
    struct GstUnref
    {
        // GLib 用结构体首成员模拟“继承”，C++ 不知道 GstElement→GstObject 的
        // 关系，所以用模板接受任意 GObject 派生指针，内部再显式转换。
        template<typename T> void operator()(T *o) const noexcept
        {
            if (o)
                gst_object_unref(reinterpret_cast<GstObject *>(o));
        }
    };
    template<typename T> using GstHandle = std::unique_ptr<T, GstUnref>;

    struct SampleUnref
    {
        void operator()(GstSample *s) const noexcept
        {
            if (s)
                gst_sample_unref(s);
        }
    };
    using SampleHandle = std::unique_ptr<GstSample, SampleUnref>;

    /** ── 参数 ──────────────────────────────────────────────────────────────────── */
    struct Options
    {
        std::optional<std::string> node_id;
        std::optional<std::string> encoder;
        std::optional<std::string> custom_pipeline;
        int fd = -1;
        int width = 0;
        int height = 0;
        int fps = kDefaultFps;
        bool zero_copy = false;
        bool verbose = false;
        // 调试用：不发 force-key-unit 请求，用来验证"请求不到关键帧时门是否
        // 真的把 P 帧挡在外面"（正常运行时绝不能开，否则恢复要等满一个 gop）。
        bool no_force_keyframe = false;

        // 用 compositor 合成恒定帧率（原版行为）。这是"光标顺滑"的真正来源：
        // 它按固定时钟出帧，节奏均匀；去掉它之后帧只在画面有变化时才产生，
        // 节奏不规则，客户端看着就是"一跳一跳"。
        bool compositor = true;
        // 强制用 CPU 的 compositor 合成，不尝试 GPU。
        // 默认是"能 GPU 就 GPU"：合成这一步用 glvideomixer 比 compositor 便宜
        // 一个数量级（实测 1512x1080@90 单核 354% → 87%）。留这个开关是为了
        // 在 EGL 建不起来的环境（NVIDIA 独占、无 DRM、容器里）能一键回退，
        // 而不是让人去改代码。
        bool cpu_compositor = false;
        // 镜像模式：源是现有显示器（尺寸可能和 --width/--height 不同），
        // 需要 videoscale 等比缩放 + 补黑边，而不是用 caps 强改尺寸。
        bool mirror = false;

        // 补帧到恒定帧率。**实测有害，仅供调试**，理由见 build_pipeline()。
        bool fixed_rate = false;
        int fixed_rate_cap_ms = kFixedRateCapMs;
        // 采样与位深：nv12（默认 8-bit 4:2:0）/ p010（10-bit 4:2:0）/ y444（8-bit 4:4:4）。
        std::string pixfmt = "nv12";
    };

    /** ── 统计（每秒聚合，热路径只做两次加法）──────────────────────────────────── */
    class Stats
    {
    public:
        /**
     * 一帧到达：在一次调用里完成计数、间隔统计、100 ms 桶峰值采样。
     * 峰值帧率是关键指标 —— 平均值低可能只是画面静止（damage 驱动），
     * 只要峰值能顶到目标帧率，说明采集端没有瓶颈。
     */
        void mark_frame(gint64 now_us, std::size_t frame_bytes) noexcept
        {
            ++frames_;
            bytes_ += frame_bytes + kHeaderSize + kTagSize;

            if (prev_us_ != 0)
            {
                const gint64 gap = now_us - prev_us_;
                ++gaps_;
                gap_us_ += gap;
                if (gap > max_gap_us_)
                    max_gap_us_ = gap;
            }
            prev_us_ = now_us;

            if (bucket_start_us_ == 0)
                bucket_start_us_ = now_us;
            ++bucket_frames_;
            const gint64 span = now_us - bucket_start_us_;
            if (span >= kBucketUs)
            {
                const double inst =
                    static_cast<double>(bucket_frames_) * 1e6 / static_cast<double>(span);
                if (inst > peak_fps_)
                    peak_fps_ = inst;
                bucket_frames_ = 0;
                bucket_start_us_ = now_us;
            }
        }

        /**
     * 保活重发的 IDR：算进发送量（确实发出去了），但绝不能算进间隔/峰值，
     * 否则画面一静止就会凭空"多出"帧来，把测量结果污染掉。
     */
        void mark_keepalive(std::size_t frame_bytes) noexcept
        {
            (void)frame_bytes;
            // **不再把保活 IDR 的字节计入发送量。**
            // 实测：保活每 250ms 触发一次，每次都把一个 IDR 的完整大小加进
            // bytes_，于是 stats 报 60 Mbps，而网卡实测只有 5 Mbps、客户端芯片
            // 3.9 Mbps —— 差了一个数量级，把"流量太高"的结论整个带偏。
            // 更关键的是：这些 IDR 只在 last_send 超时才真正重发，绝大多数 tick
            // 只是"记账没发送"。帧数仍要 ++，那是保活是否在跑的指标。
            ++frames_;
        }

        /** 发送侧阻塞统计：socket 满导致 stall 说明是对端/网络慢，不是采集慢。 */
        void mark_stall(std::uint64_t waits, std::uint64_t wait_us,
                        std::uint64_t peak_us = 0) noexcept
        {
            waits_ += waits;
            stall_us_ += wait_us;
            if (peak_us > peak_us_)
                peak_us_ = peak_us;
        }

        /** 关键帧门丢弃的帧数：>0 且持续增长，说明两端参考状态一直在错开。 */
        void mark_dropped() noexcept { ++dropped_; }

        void tick() noexcept
        {
            const std::time_t now = std::time(nullptr);
            if (now == last_report_)
                return;

            if (last_report_ != 0)
            {
                const auto df = frames_ - last_frames_;
                const auto db = bytes_ - last_bytes_;
                const auto dg = gaps_ - last_gaps_;
                const auto dgap = gap_us_ - last_gap_us_;
                const double mbps = static_cast<double>(db) * 8.0 / 1e6;
                const double avg_gap = dg ? static_cast<double>(dgap) / dg / 1000.0 : 0.0;
                const double wait_ms = static_cast<double>(stall_us_) / 1000.0;
                // 单次最长阻塞：和累计值是两件事，日志里都要有。
                const double peak_wait_ms = static_cast<double>(peak_us_) / 1000.0;
                // 这一秒里真正进入管线的源帧数（mutter 的真实出帧）。
                const std::uint64_t src_now = g_src_frames.load(std::memory_order_relaxed);
                const std::uint64_t src_delta =
                    src_now - g_src_last.load(std::memory_order_relaxed);
                g_src_last.store(src_now, std::memory_order_relaxed);

                // 前四个字段是给 Python 侧正则用的，不能动。
                g_print("tlstream: %llu fps, %.2f Mbps, %llu frames total"
                        " | 峰值 %.0f | 间隔 %.2f/%.2f ms | 阻塞 %.1f ms/%llu 次"
                        " | 最长 %.1f ms | 丢弃 %llu | 源帧 %llu\n",
                        static_cast<unsigned long long>(df), mbps,
                        static_cast<unsigned long long>(frames_), peak_fps_, avg_gap,
                        static_cast<double>(max_gap_us_) / 1000.0, wait_ms,
                        static_cast<unsigned long long>(waits_), peak_wait_ms,
                        static_cast<unsigned long long>(dropped_ - last_dropped_),
                        static_cast<unsigned long long>(src_delta));

                // 同时留一份可回读的快照：主程序的 stderr 跟着启动它的终端走，
                // 排查"帧率为什么低"时往往已经找不到了。
                write_log(df, mbps, avg_gap, wait_ms, src_delta, peak_wait_ms);
            }
            last_report_ = now;
            last_frames_ = frames_;
            last_bytes_ = bytes_;
            last_gaps_ = gaps_;
            last_gap_us_ = gap_us_;
            last_dropped_ = dropped_;
            waits_ = 0;
            stall_us_ = 0;
            max_gap_us_ = 0;
            peak_fps_ = 0.0;
            // 单次最长阻塞是"这一秒内"的统计（看板 / 帧率自适应都按每秒读）。
            // 以前漏了清零：一次 8 秒的阻塞会让之后每一行都永远显示 最长 8000ms，
            // 服务端据此判"对端不读"时会被历史峰值永久误杀。
            peak_us_ = 0;
        }

        [[nodiscard]] std::uint64_t frames() const noexcept { return frames_; }

        /**
     * 首次调用时按需打开日志文件（默认 ~/.local/state/tethrlink/stats.log）。
     * 故意延迟到这里：程序启动时可能还没有家目录权限或目录不存在。
     */
        void set_banner(std::string banner) { banner_ = std::move(banner); }

    private:
        /** 把这一秒的汇总追加到日志文件，供事后回读。 */
        void write_log(std::uint64_t df, double mbps, double avg_gap, double wait_ms,
                       std::uint64_t src_delta, double peak_wait_ms) noexcept
        {
            if (!log_tried_)
            {
                log_tried_ = true;
                try
                {
                    std::filesystem::path p;
                    if (const char *env = std::getenv("TETHRLINK_STATS_LOG"))
                    {
                        p = env;
                    }
                    else
                    {
                        p = std::filesystem::path(g_get_home_dir()) / ".local" / "state"
                          / "tethrlink" / "stats.log";
                    }
                    std::filesystem::create_directories(p.parent_path());
                    std::error_code ec;
                    const auto sz = std::filesystem::file_size(p, ec);
                    if (!ec && sz > kLogMaxBytes)
                        std::filesystem::remove(p, ec);
                    log_fp_ = std::fopen(p.c_str(), "a");
                    if (log_fp_ != nullptr)
                    {
                        char stamp[32];
                        const std::time_t t = std::time(nullptr);
                        std::tm tm_buf{};
                        localtime_r(&t, &tm_buf);
                        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_buf);
                        std::fprintf(log_fp_, "\n--- %s %s ---\n", stamp,
                                     banner_.empty() ? "" : banner_.c_str());
                    }
                }
                catch (...)
                {
                    log_fp_ = nullptr;
                }
            }
            if (log_fp_ == nullptr)
                return;

            char stamp[16];
            const std::time_t t = std::time(nullptr);
            std::tm tm_buf{};
            localtime_r(&t, &tm_buf);
            std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm_buf);
            std::fprintf(log_fp_,
                         "%s  %4llu fps  峰值%3.0f  %6.2f Mbps"
                         "  间隔 %5.2f/%6.2f ms  阻塞 %6.1f ms/%llu 次  最长 %6.1f ms"
                         "  丢弃 %llu  源帧 %llu\n",
                         stamp, static_cast<unsigned long long>(df), peak_fps_, mbps, avg_gap,
                         static_cast<double>(max_gap_us_) / 1000.0, wait_ms,
                         static_cast<unsigned long long>(waits_), peak_wait_ms,
                         static_cast<unsigned long long>(dropped_ - last_dropped_),
                         static_cast<unsigned long long>(src_delta));
            std::fflush(log_fp_);
        }

    private:
        std::uint64_t frames_ = 0;
        std::uint64_t bytes_ = 0;
        std::uint64_t gaps_ = 0;
        std::uint64_t gap_us_ = 0;
        gint64 max_gap_us_ = 0;
        std::uint64_t waits_ = 0;
        std::uint64_t stall_us_ = 0;
        std::uint64_t peak_us_ = 0;  // 单次最长阻塞（每秒清零）
        std::uint64_t dropped_ = 0;
        std::uint64_t last_dropped_ = 0;

        gint64 prev_us_ = 0;
        gint64 bucket_start_us_ = 0;
        std::uint64_t bucket_frames_ = 0;
        double peak_fps_ = 0.0;

        std::uint64_t last_frames_ = 0;
        std::uint64_t last_bytes_ = 0;
        std::uint64_t last_gaps_ = 0;
        std::uint64_t last_gap_us_ = 0;
        std::time_t last_report_ = 0;

        std::FILE *log_fp_ = nullptr;
        bool log_tried_ = false;
        std::string banner_;
    };

    /**
 * ── 发送器：DMA 式双槽环形发送 ─────────────────────────────────────────────
 *
 * 旧实现每帧的搬运/分配（按 8 Mbps、60fps 算 ≈ 1000 次/秒）：
 *   1. EVP 把明文加密到 ciphertext（堆 vector，resize，分配/清零）
 *   2. compute_tag 里再分配一个 mac_input 并把 iv+密文整块拷一遍
 *   3. packet.resize 后用 4 次 memcpy 把 len/iv/tag/密文拼成一段连续内存
 *   4. 编码线程在整帧发送期间被锁住（poll 等到可写），GStreamer 流线程停摆
 *
 * 现在按 DMA 描述符的思路：缓冲是**预先分配好的固定槽环**，发送只是一张
 * «槽下标 + 偏移 + 长度» 的描述符，不再把数据搬到新地方。
 *
 *   槽布局（每个槽 on-wire 连续，顺序恰好与协议一致）：
 *     [ len:4 | iv:12 | tag:16 | ciphertext:payload ]
 *   编码线程只写自己的槽（原地加密），写线程只读另一个槽（sendmsg 出去）。
 *   两个槽 = 双缓冲 / ping-pong：加密与发送重叠，互不等待。
 *   槽容量固定（按常见 IDR 取上限），常规帧完全零分配；超大的关键帧才
 *   临时溢出到一次性搬运（极少发生，且关键帧本身可以做一次拷贝）。
 *
 * 安全上的等价性（与旧实现逐字节相同）：
 *   - 加密：AES-256-CTR，key/nonce 取自同一会话密钥；明文不保留。
 *   - 认证：encrypt-then-MAC，HMAC-SHA256(iv ‖ ciphertext) 取前 16 字节。
 *     用 EVP_MAC 流式喂两组数据，不再拼 mac_input（省一整帧拷贝）。
 *   - 计数：IV 仍然单调递增（CTR 下重用 IV 会把两帧明文异或泄漏）。
 *   - 组帧：len/iv/tag 直接写进槽头，密文原地加密在槽内，无额外拷贝。
 */
    /**
 * 槽状态：free = 可写；ready = 已封好等待发送线程取走。
 * 用「空闲槽池 + 就绪队列」表达，比环下标好推理：发送线程发完一帧才把槽
 * 还回池子，绝不出现"生产者覆盖读取中的槽"。
 */
    enum class SlotState
    {
        free,
        ready
    };

    class Sender
    {
    public:
        enum class Result
        {
            sent,
            busy,
            failed
        };

        explicit Sender(int fd) noexcept : fd_{fd} {}
        ~Sender() { stop(); }

        Sender(const Sender &) = delete;
        Sender &operator=(const Sender &) = delete;
        Sender(Sender &&) = delete;
        Sender &operator=(Sender &&) = delete;

        /** 无锁发送器（仅原子与槽下标，不可移动），socket fd 在建立后再补上。 */
        void set_fd(int fd) noexcept { fd_ = fd; }

        /** 供看门狗线程独立监控"对端是否已关闭"用。 */
        [[nodiscard]] int fd() const noexcept { return fd_; }

        /** 读走自上次调用以来累计的阻塞次数与阻塞时长（微秒），并清零。 */
        [[nodiscard]] std::uint64_t take_waits() noexcept
        {
            return waits_.exchange(0, std::memory_order_relaxed);
        }

        [[nodiscard]] std::uint64_t take_stall_us() noexcept
        {
            return wait_us_.exchange(0, std::memory_order_relaxed);
        }

        [[nodiscard]] std::uint64_t take_peak_us() noexcept
        {
            return peak_us_.exchange(0, std::memory_order_relaxed);
        }

        /** 将发送/采样热路径线程定时器松弛压至 1ns 并尽力提权。 */
        static void tune_hot_thread() noexcept
        {
            (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
            struct sched_param sp{};
            sp.sched_priority = 1;
            if (::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &sp) == 0)
                return;
            (void)::setpriority(PRIO_PROCESS, 0, -10);
        }

        /** 启动独立发送线程：加密完一帧就交槽，由它负责 sendmsg 与背压等待。 */
        void start()
        {
            if (worker_.joinable())
                return;
            stop_ = false;
            if (fd_ >= 0)
            {
                const int prio = 6;
                const int one = 1;
                (void)::setsockopt(fd_, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
                (void)::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            }
            worker_ = std::thread([this] { send_loop(); });
        }

        /** 停止发送线程。 */
        void stop() noexcept
        {
            if (!worker_.joinable())
                return;
            stop_.store(true, std::memory_order_release);
            notify_seq_.fetch_add(1, std::memory_order_release);
            notify_seq_.notify_all();
            worker_.join();
        }

        /** write 的结果：sent = 已入队；dropped = 槽满主动丢帧（调用方按需补关键帧）；
     *  failed = 对端已断开。 */
        enum class WriteResult
        {
            sent,
            dropped,
            failed
        };

        /**
     * 编码线程 / 保活路径调用（无锁 MPSC）：取空闲槽、拷入明文并推入就绪环；
     * 加解密与 sendmsg 由唯一写者 send_loop 串行执行，兼顾零互斥竞争与 IV 严格单调。
     */
        [[nodiscard]] WriteResult write(std::span<const std::uint8_t> payload) noexcept
        {
            if (payload.size() > 64u * 1024u * 1024u)
                return WriteResult::failed;
            if (peer_gone_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire))
                return WriteResult::failed;

            std::size_t idx = kSlotCount;
            if (!free_ring_.try_pop(idx))
                return WriteResult::dropped;  // 槽满即丢

            Slot &s = slots_[idx];
            const std::size_t overhead = kHeaderSize + kIvSize + kTagSize;
            const std::size_t need = overhead + payload.size();
            if (s.bytes.size() < kSlotCap)
                s.bytes.resize(kSlotCap);
            if (s.bytes.size() < need)
                s.bytes.resize(need);
            if (!payload.empty())
                std::memcpy(s.bytes.data() + overhead, payload.data(), payload.size());
            s.raw_len = payload.size();

            (void)ready_ring_.try_push(idx);
            notify_seq_.fetch_add(1, std::memory_order_release);
            notify_seq_.notify_one();
            return WriteResult::sent;
        }

        /**
     * 保活路径调用：与 write 相同，但拿不到槽就立刻返回 busy（绝不阻塞）。
     */
        [[nodiscard]] Result try_write(std::span<const std::uint8_t> payload) noexcept
        {
            switch (write(payload))
            {
            case WriteResult::sent: return Result::sent;
            case WriteResult::dropped: return Result::busy;
            case WriteResult::failed: return Result::failed;
            }
            return Result::failed;
        }

        /** 发送线程侧失败时通知主循环（由 Context 设置）。 */
        void set_on_peer_gone(std::function<void()> cb) { on_peer_gone_ = std::move(cb); }

        /**
     * 带内信令：`0xFFFFFFFF` + subtype(1) + value(1)，明文、不加密。
     * 无锁原子挂起，交由唯一写者 send_loop 在帧边界顺带写出，彻底消除 send_mu_。
     */
        [[nodiscard]] bool write_control(std::uint8_t subtype, std::uint8_t value) noexcept
        {
            if (peer_gone_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire)
                || fd_ < 0)
            {
                return false;
            }
            const std::uint32_t packed = 0x80000000u
                                       | (static_cast<std::uint32_t>(subtype) << 8)
                                       | static_cast<std::uint32_t>(value);
            pending_ctrl_.store(packed, std::memory_order_release);
            notify_seq_.fetch_add(1, std::memory_order_release);
            notify_seq_.notify_one();
            return true;
        }

    private:
        /** Vyukov 有界无锁 MPMC/MPSC 索引环（N 必须为 2 的幂）。 */
        template<std::size_t N> class LockFreeIdxQueue
        {
            static_assert((N & (N - 1)) == 0, "N must be a power of 2");

        public:
            explicit LockFreeIdxQueue(bool prefill) noexcept
            {
                for (std::size_t i = 0; i < N; ++i)
                {
                    cells_[i].val = i;
                    cells_[i].seq.store(prefill ? (i + 1) : i, std::memory_order_relaxed);
                }
                if (prefill)
                    tail_.store(N, std::memory_order_relaxed);
            }

            [[nodiscard]] bool try_push(std::size_t val) noexcept
            {
                std::size_t pos = tail_.load(std::memory_order_relaxed);
                for (;;)
                {
                    Cell &c = cells_[pos & (N - 1)];
                    const std::size_t seq = c.seq.load(std::memory_order_acquire);
                    const std::intptr_t diff =
                        static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
                    if (diff == 0)
                    {
                        if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                        {
                            c.val = val;
                            c.seq.store(pos + 1, std::memory_order_release);
                            return true;
                        }
                    }
                    else if (diff < 0)
                    {
                        return false;
                    }
                    else
                    {
                        pos = tail_.load(std::memory_order_relaxed);
                    }
                }
            }

            [[nodiscard]] bool try_pop(std::size_t &val) noexcept
            {
                std::size_t pos = head_.load(std::memory_order_relaxed);
                for (;;)
                {
                    Cell &c = cells_[pos & (N - 1)];
                    const std::size_t seq = c.seq.load(std::memory_order_acquire);
                    const std::intptr_t diff =
                        static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1);
                    if (diff == 0)
                    {
                        if (head_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                        {
                            val = c.val;
                            c.seq.store(pos + N, std::memory_order_release);
                            return true;
                        }
                    }
                    else if (diff < 0)
                    {
                        return false;
                    }
                    else
                    {
                        pos = head_.load(std::memory_order_relaxed);
                    }
                }
            }

        private:
            struct alignas(64) Cell
            {
                std::atomic<std::size_t> seq{0};
                std::size_t val = 0;
            };
            alignas(64) std::array<Cell, N> cells_{};
            alignas(64) std::atomic<std::size_t> head_{0};
            alignas(64) std::atomic<std::size_t> tail_{0};
        };

        /** 槽里的一帧：off/len 指向槽内 [off, off+len)，协议头就在前面。 */
        struct Frame
        {
            std::size_t off = 0;
            std::size_t len = 0;
        };

        struct alignas(64) Slot
        {
            std::vector<std::uint8_t> bytes;
            Frame frame;
            std::size_t tag_off = 0;
            std::size_t raw_len = 0;
        };

        /** 原地就地加密槽内已写入载荷区的明文（仅由 send_loop 单线程调用）。 */
        [[nodiscard]] bool seal_slot_inplace(Slot &s) noexcept
        {
            const std::size_t overhead = kHeaderSize + kIvSize + kTagSize;
            const std::size_t total = overhead + s.raw_len;
            if (total > s.bytes.size())
                return false;

            const std::uint64_t iv_value = next_iv();
            std::uint8_t iv8[kIvSize]{};
            for (int i = 0; i < static_cast<int>(kIvSize); ++i)
            {
                if (i < 8)
                {
                    iv8[static_cast<std::size_t>(i)] =
                        static_cast<std::uint8_t>((iv_value >> (8 * (7 - i))) & 0xFF);
                }
                else
                {
                    static const std::uint32_t salt = std::random_device{}();
                    iv8[static_cast<std::size_t>(i)] =
                        static_cast<std::uint8_t>((salt >> (8 * (11 - i))) & 0xFF);
                }
            }

            std::uint8_t *base = s.bytes.data();
            const std::uint32_t be_len =
                htonl(static_cast<std::uint32_t>(kIvSize + kTagSize + s.raw_len));
            std::memcpy(base, &be_len, kHeaderSize);
            std::memcpy(base + kHeaderSize, iv8, kIvSize);
            s.tag_off = kHeaderSize + kIvSize;
            std::memset(base + s.tag_off, 0, kTagSize);

            std::uint8_t *ct = base + s.tag_off + kTagSize;
            if (use_gcm())
            {
                if (!aes_gcm_seal_inplace(ct, s.raw_len, iv8, base + s.tag_off))
                    return false;
            }
            else if (!aes_ctr_inplace(ct, s.raw_len, iv8))
            {
                return false;
            }
            s.frame.off = 0;
            s.frame.len = total;
            return true;
        }

        /** AES-128-GCM 就地加密并写 16 字节 tag（取 enc 密钥前 16 字节）。 */
        static bool aes_gcm_seal_inplace(std::uint8_t *data, std::size_t size,
                                         const std::uint8_t iv8[kIvSize],
                                         std::uint8_t *tag_out) noexcept
        {
            struct GcmCtx
            {
                EVP_CIPHER_CTX *ctx = nullptr;
                bool seeded = false;
                GcmCtx() { ctx = EVP_CIPHER_CTX_new(); }
                ~GcmCtx()
                {
                    if (ctx != nullptr)
                        EVP_CIPHER_CTX_free(ctx);
                }
                GcmCtx(const GcmCtx &) = delete;
                GcmCtx &operator=(const GcmCtx &) = delete;
            };
            thread_local GcmCtx holder;
            if (holder.ctx == nullptr)
                return false;
            if (!holder.seeded)
            {
                EVP_CIPHER_CTX_reset(holder.ctx);
                if (EVP_EncryptInit_ex(holder.ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr)
                    != 1)
                {
                    return false;
                }
                if (EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_SET_IVLEN,
                                        static_cast<int>(kIvSize), nullptr)
                    != 1)
                {
                    return false;
                }
                if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, frame_keys().enc.data(), iv8)
                    != 1)
                {
                    return false;
                }
                holder.seeded = true;
            }
            else if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv8) != 1)
            {
                holder.seeded = false;
                return false;
            }
            int produced = 0;
            if (size != 0
                && EVP_EncryptUpdate(holder.ctx, data, &produced, data, static_cast<int>(size))
                       != 1)
            {
                holder.seeded = false;
                return false;
            }
            int final_len = 0;
            if (EVP_EncryptFinal_ex(holder.ctx, data + produced, &final_len) != 1)
            {
                holder.seeded = false;
                return false;
            }
            if (static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len) != size)
            {
                holder.seeded = false;
                return false;
            }
            if (EVP_CIPHER_CTX_ctrl(holder.ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagSize),
                                    tag_out)
                != 1)
            {
                holder.seeded = false;
                return false;
            }
            return true;
        }

        /** 发送线程调用：为槽内 [0, len) 的帧补算 HMAC 并回填 tag（GCM 已自带 tag）。 */
        static bool finish_tag(std::uint8_t *base, std::size_t len) noexcept
        {
            if (use_gcm())
                return true;
            const std::size_t tag_off = kHeaderSize + kIvSize;
            if (len < tag_off + kTagSize)
                return false;
            const std::uint8_t *iv8 = base + kHeaderSize;
            const std::uint8_t *ct = base + tag_off + kTagSize;
            const std::size_t ct_len = len - tag_off - kTagSize;
            return mac_compute_tag(iv8, ct, ct_len, base + tag_off);
        }

        static bool aes_ctr_inplace(std::uint8_t *data, std::size_t size,
                                    const std::uint8_t iv8[kIvSize]) noexcept
        {
            if (size == 0)
                return true;
            std::array<unsigned char, 16> iv16{};
            std::memcpy(iv16.data(), iv8, kIvSize);
            struct CtrCtx
            {
                EVP_CIPHER_CTX *ctx = nullptr;
                bool seeded = false;
                CtrCtx() { ctx = EVP_CIPHER_CTX_new(); }
                ~CtrCtx()
                {
                    if (ctx != nullptr)
                        EVP_CIPHER_CTX_free(ctx);
                }
                CtrCtx(const CtrCtx &) = delete;
                CtrCtx &operator=(const CtrCtx &) = delete;
            };
            thread_local CtrCtx holder;
            if (holder.ctx == nullptr)
                return false;
            if (!holder.seeded)
            {
                if (EVP_EncryptInit_ex(holder.ctx, EVP_aes_256_ctr(), nullptr,
                                       frame_keys().enc.data(), iv16.data())
                    != 1)
                {
                    return false;
                }
                holder.seeded = true;
            }
            else if (EVP_EncryptInit_ex(holder.ctx, nullptr, nullptr, nullptr, iv16.data()) != 1)
            {
                holder.seeded = false;
                return false;
            }
            int outl = 0;
            int total = 0;
            bool ok = EVP_EncryptUpdate(holder.ctx, data, &outl, data, static_cast<int>(size)) == 1;
            if (ok)
            {
                total = outl;
                int fin = 0;
                ok = EVP_EncryptFinal_ex(holder.ctx, data + total, &fin) == 1;
                total += fin;
            }
            if (!ok)
                holder.seeded = false;
            return ok && static_cast<std::size_t>(total) == size;
        }

        /** 线程本地的 EVP_MAC 上下文，避免每帧 fetch/free 与重复展开 HMAC 密钥。 */
        struct Mac
        {
            EVP_MAC *mac = nullptr;
            EVP_MAC_CTX *ctx = nullptr;
            bool seeded = false;
            bool ok = false;
            Mac()
            {
                mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
                ctx = mac ? EVP_MAC_CTX_new(mac) : nullptr;
                ok = mac != nullptr && ctx != nullptr;
            }
            ~Mac()
            {
                if (ctx)
                    EVP_MAC_CTX_free(ctx);
                if (mac)
                    EVP_MAC_free(mac);
            }
            Mac(const Mac &) = delete;
            Mac &operator=(const Mac &) = delete;
        };

        static bool mac_compute_tag(const std::uint8_t iv8[kIvSize], const std::uint8_t *ct,
                                    std::size_t ct_len, std::uint8_t *tag_out) noexcept
        {
            thread_local Mac mac;
            if (!mac.ok)
                return false;
            if (!mac.seeded)
            {
                char digest_name[] = "SHA256";
                OSSL_PARAM params[] = {
                    OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
                    OSSL_PARAM_construct_end()};
                if (EVP_MAC_init(mac.ctx, frame_keys().mac.data(), frame_keys().mac.size(), params)
                    != 1)
                    return false;
                mac.seeded = true;
            }
            else if (EVP_MAC_init(mac.ctx, nullptr, 0, nullptr) != 1)
            {
                mac.seeded = false;
                return false;
            }
            if (EVP_MAC_update(mac.ctx, iv8, kIvSize) != 1)
            {
                mac.seeded = false;
                return false;
            }
            if (ct_len && EVP_MAC_update(mac.ctx, ct, ct_len) != 1)
            {
                mac.seeded = false;
                return false;
            }
            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            std::size_t dlen = 0;
            if (EVP_MAC_final(mac.ctx, digest.data(), &dlen, digest.size()) != 1)
            {
                mac.seeded = false;
                return false;
            }
            std::memcpy(tag_out, digest.data(), kTagSize);
            return true;
        }

        static constexpr std::size_t kSlotCount = 4;
        static constexpr std::size_t kSlotCap = 1024 * 1024;  // 1 MiB/槽

        [[nodiscard]] bool flush_video_slot(std::size_t idx) noexcept
        {
            if (peer_gone_.load(std::memory_order_acquire))
            {
                (void)free_ring_.try_push(idx);
                return false;
            }
            Slot &s = slots_[idx];
            const bool sealed =
                seal_slot_inplace(s) && finish_tag(s.bytes.data(), s.frame.len);
            const bool ok = sealed && send_all(s.bytes.data() + s.frame.off, s.frame.len);
            (void)free_ring_.try_push(idx);
            if (!ok)
            {
                fail_peer();
                return false;
            }
            return true;
        }

        void send_loop() noexcept
        {
            tune_hot_thread();
            for (;;)
            {
                // 1) 若有挂起的带内控制帧，由唯一写者顺带发出
                const std::uint32_t ctrl = pending_ctrl_.exchange(0, std::memory_order_acq_rel);
                if (ctrl != 0)
                {
                    const std::uint8_t frame[6] = {
                        0xFF,
                        0xFF,
                        0xFF,
                        0xFF,
                        static_cast<std::uint8_t>((ctrl >> 8) & 0xFF),
                        static_cast<std::uint8_t>(ctrl & 0xFF),
                    };
                    if (!send_all(frame, sizeof(frame)))
                    {
                        fail_peer();
                        return;
                    }
                    continue;
                }

                // 2) 取下一个就绪视频槽
                std::size_t idx = kSlotCount;
                if (ready_ring_.try_pop(idx))
                {
                    if (!flush_video_slot(idx))
                        return;
                    continue;
                }

                if (stop_.load(std::memory_order_acquire))
                    return;

                // 3) 空闲时用 atomic::wait 等待唤醒，零轮询、零 mutex
                const std::uint64_t seen = notify_seq_.load(std::memory_order_acquire);
                if (pending_ctrl_.load(std::memory_order_acquire) != 0
                    || stop_.load(std::memory_order_acquire))
                {
                    continue;
                }
                if (ready_ring_.try_pop(idx))
                {
                    if (!flush_video_slot(idx))
                        return;
                    continue;
                }
                notify_seq_.wait(seen, std::memory_order_relaxed);
            }
        }

        /** 置对端死亡标志，并唤醒等待线程。 */
        void fail_peer() noexcept
        {
            peer_gone_.store(true, std::memory_order_release);
            notify_seq_.fetch_add(1, std::memory_order_release);
            notify_seq_.notify_all();
            if (on_peer_gone_)
            {
                auto cb = on_peer_gone_;  // 拷贝后调用，避免回调里析构自己
                cb();
            }
        }

        /** 把一段连续缓冲写干净。部分发送循环沿用旧实现的行为。 */
        [[nodiscard]] bool send_all(const std::uint8_t *data, std::size_t total) noexcept
        {
            std::size_t sent = 0;
            while (sent < total)
            {
                struct msghdr msg;
                std::memset(&msg, 0, sizeof(msg));
                struct iovec one;
                one.iov_base = const_cast<std::uint8_t *>(data + sent);
                one.iov_len = total - sent;
                msg.msg_iov = &one;
                msg.msg_iovlen = 1;

                const ssize_t n = sendmsg(fd_, &msg, MSG_NOSIGNAL);
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                    {
                        // 分段等待：每 200ms 醒一次看是否该停，避免 stop() 时被
                        // 20 秒的 poll 拖住；总等待预算仍是 kSendTimeoutMs。
                        const gint64 wait_start = g_get_monotonic_time();
                        bool writable = false;
                        bool timed_out = false;
                        for (;;)
                        {
                            struct pollfd pfd;
                            pfd.fd = fd_;
                            pfd.events = POLLOUT;
                            pfd.revents = 0;
                            const int pr = poll(&pfd, 1, 200);
                            if (pr > 0)
                            {
                                writable = true;
                                break;
                            }
                            if (pr < 0)
                            {
                                if (errno == EINTR)
                                    continue;
                                break;
                            }
                            if (stop_.load(std::memory_order_relaxed))
                                break;
                            if (g_get_monotonic_time() - wait_start
                                >= static_cast<gint64>(kSendTimeoutMs) * 1000)
                            {
                                timed_out = true;
                                break;
                            }
                        }
                        const auto waited_us =
                            static_cast<std::uint64_t>(g_get_monotonic_time() - wait_start);
                        if (!writable && waited_us > 0)
                        {
                            // 只有真的等过才算一次阻塞（计数语义与旧版一致）。
                            waits_.fetch_add(1, std::memory_order_relaxed);
                            wait_us_.fetch_add(waited_us, std::memory_order_relaxed);
                            std::uint64_t prev = peak_us_.load(std::memory_order_relaxed);
                            while (waited_us > prev
                                   && !peak_us_.compare_exchange_weak(prev, waited_us))
                            {
                            }
                        }
                        if (writable)
                            continue;
                        if (timed_out)
                            g_printerr("tlstream: 对端 %d ms 内不可写，判定断线\n", kSendTimeoutMs);
                        return false;
                    }
                    g_printerr("tlstream: sendmsg: %s\n", std::strerror(errno));
                    return false;
                }
                if (n == 0)
                {
                    g_print("tlstream: 对端已关闭连接\n");
                    return false;
                }
                sent += static_cast<std::size_t>(n);
            }
            return true;
        }

    private:
        int fd_;
        std::thread worker_;
        std::atomic<bool> stop_{false};
        std::function<void()> on_peer_gone_;

        std::array<Slot, kSlotCount> slots_{};
        LockFreeIdxQueue<kSlotCount> free_ring_{true};
        LockFreeIdxQueue<kSlotCount> ready_ring_{false};
        alignas(64) std::atomic<std::uint64_t> notify_seq_{0};
        alignas(64) std::atomic<std::uint32_t> pending_ctrl_{0};

        std::atomic<bool> peer_gone_{false};

        std::atomic<std::uint64_t> waits_{0};    // EAGAIN 次数
        std::atomic<std::uint64_t> wait_us_{0};  // 等待可写总微秒
        std::atomic<std::uint64_t> peak_us_{0};  // 单次等待最长微秒
    };

    /** ── 运行时上下文 ──────────────────────────────────────────────────────────── */
    struct Context
    {
        // true = JPEG（jpegenc / vajpegenc）。每帧都是完整图像、没有 NAL/IDR
        // 概念：不做关键帧门、不计 IDR、缓存最近一帧用于保活重发。
        bool jpeg = false;
        /** AV1 流（OBU）：关键帧判定走 OBU 头，不走 Annex-B 起始码。 */
        bool av1 = false;
        // true = HEVC(H.265)。IDR 判定、NAL 类型解析都按 HEVC 的位布局走；
        // H.264 用 (byte & 0x1F)，HEVC 用 (byte >> 1) & 0x3F，混用会判错关键帧，
        // 表现为"保活重发后长时间花屏"。
        bool hevc = false;
        Sender sender{-1};
        Stats stats;
        GMainLoop *loop = nullptr;
        GstElement *pipeline = nullptr;
        GstElement *encoder = nullptr;  // 用来发 force-key-unit 请求
        bool verbose = false;
        bool no_force_keyframe = false;
        // 由看门狗线程写、主循环线程读 → 必须是原子量（原来这里是普通 bool，
        // 多线程下是数据竞争）。
        std::atomic<bool> peer_gone{false};
        std::atomic<bool> stopping{false};
        GThread *watchdog = nullptr;
        // stdin 控制线程（bitrate_control_thread）：Python 侧 AUTO 自适应
        // 控制器通过它热更编码器码率，无需重启管线。
        GThread *ctrl_thread = nullptr;

        // 空闲保活：缓存最近一个 IDR access unit。画面静止时 GStreamer 不再产帧，
        // 重发它可以让客户端的读超时不被触发，且按 H.264 语义是视觉无变化的
        // （IDR 重置参考状态，画面仍是屏幕上那一幅）。
        std::mutex idr_mutex;
        // pipewiresrc 尚未送出第 1 帧前，glvideomixer(force-live=true) 会吐全黑空帧；
        // 用 srcprobe 是否已出帧来门控，避免首屏发黑框然后触发大 P 帧尖刺。
        bool wait_first_src = false;
        int pre_src_dropped = 0;
        bool first_src_idr_requested = false;

        std::vector<std::uint8_t> last_idr;
        gint64 last_send_us = 0;

        // 关键帧门。重发缓存 IDR 之后，解码器的参考状态停在那个 IDR 上，
        // 而编码器的参考状态还停在它真正发完的最后一帧上 —— 两端错开了。
        // 此后任何 P 帧都是拿错的底图做差分，解出来就是花屏，一直花到下一个
        // 自然 IDR（gop 一秒，所以"花一下又好了"）。
        // 置位期间非 IDR 一律丢弃，直到新 IDR 把两端重新对齐。
        std::atomic<bool> keyframe_gate{false};

        // 保活阈值（微秒）。<= 0 表示关闭保活，便于现场 A/B 对比。
        // 由 TETHRLINK_KEEPALIVE_MS 覆盖，默认 kIdleThresholdUs。
        gint64 idle_threshold_us = kIdleThresholdUs;
    };
    /**
 * ── 对端存活看门狗 ─────────────────────────────────────────────────────────
 * 为什么需要它：桌面空闲时 mutter 就不再产帧（采集是"有变化才出帧"的），
 * 于是本进程不会 write → 永远看不到 EPIPE → 不知道对端已经走了。
 * 而 Python 侧正卡在等本进程退出 → 双方互等，采集进程和虚拟屏一起卡住。
 * 这里独立监控 socket 的挂断：POLLHUP/POLLERR 或读不到数据即判定对端已走，
 * 然后让主循环退出。
 */
    static gpointer peer_watchdog(gpointer arg)
    {
        auto *ctx = static_cast<Context *>(arg);
        const int fd = ctx->sender.fd();
        if (fd < 0)
            return nullptr;
        while (!ctx->stopping.load(std::memory_order_relaxed)
               && !ctx->peer_gone.load(std::memory_order_relaxed))
        {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN | POLLRDHUP;
            pfd.revents = 0;
            const int pr = poll(&pfd, 1, 500);
            // POLLRDHUP 必须一起判 —— 它被监听却原来没被处理过，而客户端
            // 正常关闭（FIN）只会触发 POLLRDHUP，**不会**触发 POLLHUP（那个
            // 只有双向都断开才置位）。漏掉它的后果是级联的：tlstream 永远
            // 发现不了对端已走 → Python 侧 capture.wait() 一直阻塞 →
            // _client_lock 永不释放 → 之后每个连接都吃 TLBUSY → 客户端
            // 疯狂重连，用户看到的就是"停止后点哪都没反应"。
            if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP)))
            {
                // 挂断或半关闭：用 MSG_PEEK 读一下确认确实没有数据了
                // （半关闭时可能还有已缓冲的输入数据没读完，不能误判）。
                char buf[64];
                const ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_PEEK);
                if (n <= 0)
                {
                    g_printerr("tlstream: 对端已关闭（看门狗检测，revents=0x%x）\n",
                               static_cast<unsigned>(pfd.revents));
                    ctx->peer_gone.store(true, std::memory_order_relaxed);
                    if (ctx->loop)
                        g_main_loop_quit(ctx->loop);
                    break;
                }
            }
        }
        return nullptr;
    }

    /**
 * ── 帧处理：appsink 回调 ────────────────────────────────────────────────────
 * 判断一个 access unit 是不是 IDR（关键帧）。
 * 管线里 h264parse 输出的是 Annex-B（stream-format=byte-stream），NAL 以
 * 00 00 01 / 00 00 00 01 起始码开头，NAL 类型在起始码后第一个字节的低 5 位。
 */
    /**
 * AV1 的关键帧判定：扫描 OBU 流里的 OBU_SEQUENCE_HEADER（type=1）。
 * av1parse 输出的是 OBU 流，每帧一个 access unit（以 OBU_TEMPORAL_DELIMITER
 * type=2 分隔）。关键帧 AU 必带 sequence header（实测 nvav1enc 的 I 帧
 * 都带；P 帧不带），所以拿它当 IDR 的同义词 —— 正好和 H.264/HEVC 的
 * "IDR=关键帧"语义对齐（保活重发 + 关键帧门都依赖这一位）。
 *
 * OBU 头：`forbidden(1) type(4) ext(1) has_size(1) reserved(1)`。
 * has_size 时后面跟 leb128 长度；跳过 payload 后继续扫下一个 OBU。
 */
    static bool av1_has_seq_header(const std::uint8_t *data, std::size_t size)
    {
        std::size_t off = 0;
        while (off + 1 < size)
        {
            const std::uint8_t hdr = data[off];
            const int t = (hdr >> 3) & 0x0F;
            const bool ext = (hdr & 0x04) != 0;
            const bool has_size = (hdr & 0x02) != 0;
            std::size_t p = off + 1 + (ext ? 1 : 0);
            if (t == 1)
                return true;  // OBU_SEQUENCE_HEADER → 关键帧
            if (!has_size)
            {  // 没有 size 字段就扫不下去了（OBU 里最后一个）
                break;
            }
            std::size_t len = 0;
            int shift = 0;
            bool ok = false;
            while (p < size && shift <= 28)
            {
                const std::uint8_t b = data[p++];
                len |= static_cast<std::size_t>(b & 0x7F) << shift;
                if ((b & 0x80) == 0)
                {
                    ok = true;
                    break;
                }
                shift += 7;
            }
            if (!ok)
                break;
            if (p + len > size)
                break;
            off = p + len;
        }
        return false;
    }

    static bool contains_idr(const std::uint8_t *data, std::size_t size, bool hevc = false,
                             bool av1 = false)
    {
        if (av1)
            return av1_has_seq_header(data, size);
        // 用 memchr 跳着找 0x00（SIMD 加速），且遇到第一个 VCL slice NAL 就
        // 立刻定音：alignment=au 下配置 NAL 都在最前面，P 帧无需扫完几十万字节熵数据。
        std::size_t i = 0;
        while (i + 4 < size)
        {
            const auto *zero =
                static_cast<const std::uint8_t *>(std::memchr(data + i, 0, size - 4 - i));
            if (zero == nullptr)
                break;
            i = static_cast<std::size_t>(zero - data);
            std::size_t sc = 0;
            if (data[i + 1] == 0)
            {
                if (data[i + 2] == 1)
                    sc = 3;
                else if (data[i + 2] == 0 && data[i + 3] == 1)
                    sc = 4;
            }
            if (sc && i + sc < size)
            {
                if (hevc)
                {
                    const int t = (data[i + sc] >> 1) & 0x3F;
                    if (t >= 16 && t <= 21)
                        return true;
                    if (t <= 15)
                        return false;
                }
                else
                {
                    const int t = data[i + sc] & 0x1F;
                    if (t == 5)
                        return true;
                    if (t >= 1 && t <= 4)
                        return false;
                }
                i += sc + 1;
                continue;
            }
            i += 1;
        }
        return false;
    }

    /** 写出「4 字节大端长度 + 载荷」。返回 false 表示对端已经走了。 */
    static void request_key_unit(Context *ctx);

    static bool emit_frame(Context *ctx, const std::uint8_t *data, std::size_t size, bool is_idr)
    {
        const gint64 now_us = g_get_monotonic_time();

        /**
     * 关键帧门：保活重发过 IDR 之后，两端参考状态错开，此时的非 IDR 帧
     * 解出来是花屏——一律丢弃，直到下一个自然 IDR 重新对齐。
     * JPEG 每帧独立，不存在参考链，不参与此门（is_idr 恒为 false 但也不该丢）。
     */
        if (!ctx->jpeg && ctx->keyframe_gate.load(std::memory_order_relaxed) && !is_idr)
        {
            ctx->stats.mark_dropped();
            return true;
        }
        if (is_idr)
            ctx->keyframe_gate.store(false, std::memory_order_relaxed);

        {
            const auto wr = ctx->sender.write(std::span<const std::uint8_t>(data, size));
            if (wr == Sender::WriteResult::failed)
            {
                ctx->peer_gone.store(true, std::memory_order_relaxed);
                if (ctx->loop)
                    g_main_loop_quit(ctx->loop);
                return false;
            }
            if (wr == Sender::WriteResult::dropped)
            {
                ctx->stats.mark_dropped();
                // 任何非 JPEG 编码帧被 Sender 丢弃后，只要其中包含参考 P 帧或 IDR，
                // 客户端后续 P 帧就都在拿断链的参考帧解码（刚连接 UDP 打洞攒包、
                // 切流瞬间最易命中）。一律关掉关键帧门并立刻请求新 IDR，保证
                // 下一帧推给客户端的是完整关键帧而非残缺 P 帧。
                if (!ctx->jpeg)
                {
                    ctx->keyframe_gate.store(true, std::memory_order_relaxed);
                    request_key_unit(ctx);
                }
                return true;
            }
        }
        ctx->stats.mark_frame(now_us, size);
        {
            std::lock_guard<std::mutex> lock(ctx->idr_mutex);
            ctx->last_send_us = now_us;
            // JPEG 每帧都是完整图，直接当"关键帧"缓存，静止时保活重发它。
            if (is_idr || ctx->jpeg)
                ctx->last_idr.assign(data, data + size);
        }
        return true;
    }

    /** 请求编码器立刻产出一个 IDR（画面长时间不动时用来恢复客户端）。 */
    static void request_key_unit(Context *ctx)
    {
        if (!ctx->encoder || ctx->no_force_keyframe || ctx->jpeg)
            return;
        GstEvent *ev = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 1);
        if (!gst_element_send_event(ctx->encoder, ev))
            g_printerr("tlstream: 请求关键帧失败\n");
        else if (ctx->verbose)
            g_print("tlstream: 已请求关键帧\n");
    }

    /**
 * ── stdin 控制通道：运行时热更码率 ──────────────────────────────────────────
 * Python 侧 AUTO 自适应控制器往 stdin 写一行 "bitrate <kbps>"，这里解析后
 * 直接 g_object_set 改编码器的 bitrate 属性。nvh264enc / vah264enc /
 * x264enc / vaapih264enc 的 bitrate 都支持运行中修改，CBR 下下一个 GOP 就
 * 生效，不需要重建管线（重建会瞬断视频流）。
 * 线程退出策略：故意不 join —— getline 阻塞在 stdin 上，主循环退出时直接
 * 让进程带走在它就行（PR_SET_PDEATHSIG / 进程退出都会终止它）。
 */
    static void *bitrate_control_thread(void *user)
    {
        auto *ctx = static_cast<Context *>(user);
        std::string line;
        while (!ctx->stopping.load(std::memory_order_relaxed))
        {
            if (!std::getline(std::cin, line))
                break;  // stdin 关闭 → 父进程走了

            // 隐私模式：不在 tlstream 里做任何事，只把它转成一条带内信令帧。
            // 客户端要"服务端 UI 一改、平板立刻跟着变"，而视频 socket 的唯一
            // 帧写者在这里，所以只能由这条线程代发。
            if (line.rfind("privacy ", 0) == 0)
            {
                const int enabled = std::atoi(line.c_str() + 8);
                if (ctx->sender.write_control(kControlSubtypePrivacy, enabled != 0 ? 1 : 0))
                    g_print("tlstream: 隐私模式信令已下发 → %s\n", enabled ? "on" : "off");
                else
                    g_printerr("tlstream: 隐私模式信令发送失败\n");
                continue;
            }

            // 立刻请求关键帧（客户端 0x0B）：编码器 force-key-unit。
            // 用在客户端丢帧/等 IDR 时把"盲等下一个自然关键帧"从最多 1 秒
            // （GOP 一秒）压到一帧时间内。JPEG 每帧都是完整图，不需要关键帧。
            if (line == "keyframe")
            {
                if (ctx->jpeg)
                    continue;
                request_key_unit(ctx);
                g_print("tlstream: 已按客户端请求生成关键帧\n");
                continue;
            }

            // JPEG 画质热更：`quality <0-100>`，直接改编码器的 quality 属性。
            // JPEG 会话没有 bitrate，自适应按链路情况调 quality 控体积。
            if (line.rfind("quality ", 0) == 0)
            {
                const int q = std::atoi(line.c_str() + 8);
                if (q < 0 || q > 100)
                    continue;
                if (!ctx->encoder)
                {
                    g_printerr("tlstream: 收到 quality %d 但没有编码器可设置\n", q);
                    continue;
                }
                g_object_set(G_OBJECT(ctx->encoder), "quality", (guint)q, nullptr);
                g_print("tlstream: JPEG 画质已热更 → %d\n", q);
                continue;
            }

            if (line.rfind("bitrate ", 0) != 0)
                continue;
            const int kbps = std::atoi(line.c_str() + 8);
            if (kbps <= 0 || kbps > 200000)
                continue;
            // JPEG 编码器没有 bitrate 属性（用 quality 控画质），收到码率热更
            // 直接忽略 —— 否则 g_object_set 不存在的属性只会打一条 GLib 警告。
            if (ctx->jpeg)
                continue;
            if (!ctx->encoder)
            {
                g_printerr("tlstream: 收到 bitrate %d 但没有编码器可设置\n", kbps);
                continue;
            }
            // 属性名按编码器不同：NVENC / VA / x264 都是 `bitrate`，SVT-AV1 是
            // `target-bitrate`（还有 `max-bitrate`，CBR 下一起设成同值）。设错属性名
            // g_object_set 只打一条 GLib 警告，码率热更静默失效。
            {
                GParamSpec *ps = g_object_class_find_property(G_OBJECT_GET_CLASS(ctx->encoder),
                                                              "target-bitrate");
                if (ps && ctx->av1)
                {
                    g_object_set(G_OBJECT(ctx->encoder), "target-bitrate", (guint)kbps,
                                 "max-bitrate", (guint)kbps, nullptr);
                }
                else
                {
                    g_object_set(G_OBJECT(ctx->encoder), "bitrate", (guint)kbps, nullptr);
                }
            }
            g_print("tlstream: 码率已热更 → %d kbps\n", kbps);
        }
        return nullptr;
    }

    /** appsink 的 new-sample 回调。 */
    static GstFlowReturn on_sample(GstAppSink *sink, gpointer user_data)
    {
        thread_local bool tuned = false;
        if (!tuned)
        {
            tuned = true;
            (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
            (void)::setpriority(PRIO_PROCESS, 0, -10);
        }
        auto *ctx = static_cast<Context *>(user_data);
        GstSample *sample = gst_app_sink_pull_sample(sink);
        if (!sample)
            return GST_FLOW_OK;

        if (ctx->wait_first_src)
        {
            if (g_src_frames.load(std::memory_order_relaxed) == 0 && ctx->pre_src_dropped < 30)
            {
                ++ctx->pre_src_dropped;
                gst_sample_unref(sample);
                return GST_FLOW_OK;
            }
            ctx->wait_first_src = false;
            if (ctx->pre_src_dropped > 0 && !ctx->jpeg)
            {
                // glvideomixer 在 pipewiresrc 到来前吐过黑帧，编码器参考链已建立在黑屏上；
                // 丢弃残留非 IDR 帧，并请求真桌面 IDR 对齐首屏。
                ctx->keyframe_gate.store(true, std::memory_order_relaxed);
                ctx->first_src_idr_requested = true;
            }
        }

        GstBuffer *buffer = gst_sample_get_buffer(sample);
        GstMapInfo info;
        /**
     * 关于"能不能在 GstBuffer 里原地加密"：不行。
     * 协议帧是 [len:4][iv:12][tag:16][ct]，这 28 字节头必须紧贴在密文前面；
     * GstBuffer 的内存里只有裸 H.264 payload，没有放头的位置。若要在 buffer
     * 里原地加密，就还得再把 [头+密文] 拷进槽 —— 拷贝一次没少。所以这里
     * 保留 READ 映射，由 Sender 的槽（已预分配 1MiB）承担一次拷贝 + 原地
     * 加密。真正被消除的拷贝是：槽不再 resize、音频四层拷贝、RUDP 重组。
     */
        if (buffer && gst_buffer_map(buffer, &info, GST_MAP_READ))
        {
            const bool is_idr =
                !ctx->jpeg
                && contains_idr(static_cast<const std::uint8_t *>(info.data),
                                static_cast<std::size_t>(info.size), ctx->hevc, ctx->av1);
            if (ctx->first_src_idr_requested)
            {
                ctx->first_src_idr_requested = false;
                if (!is_idr)
                    request_key_unit(ctx);
            }
            if (!emit_frame(ctx, static_cast<const std::uint8_t *>(info.data),
                            static_cast<std::size_t>(info.size), is_idr))
            {
                gst_buffer_unmap(buffer, &info);
                gst_sample_unref(sample);
                return GST_FLOW_EOS;
            }
            gst_buffer_unmap(buffer, &info);
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    /** 管线 bus 回调：错误/EOS → 退出主循环。 */
    static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer user_data)
    {
        auto *ctx = static_cast<Context *>(user_data);
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR)
        {
            GError *err = nullptr;
            gchar *dbg = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            g_printerr("tlstream: 管线错误: %s\n", err ? err->message : "unknown");
            if (dbg)
                g_printerr("tlstream:   debug: %s\n", dbg);
            g_clear_error(&err);
            g_free(dbg);
            ctx->peer_gone.store(true, std::memory_order_relaxed);
            if (ctx->loop)
                g_main_loop_quit(ctx->loop);
            return TRUE;
        }
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
        {
            g_print("tlstream: 流结束\n");
            ctx->peer_gone.store(true, std::memory_order_relaxed);
            if (ctx->loop)
                g_main_loop_quit(ctx->loop);
            return TRUE;
        }
        return FALSE;
    }

    /**
 * 空闲保活：画面长时间不动时（mutter 是"有变化才出帧"），客户端的读超时
 * 会被触发。重发缓存的 IDR 即可——按 H.264 语义它视觉上是同一幅画面。
 */
    static gboolean on_keepalive_tick(gpointer user_data)
    {
        auto *ctx = static_cast<Context *>(user_data);
        if (ctx->idle_threshold_us <= 0)
            return TRUE;  // 已关闭保活
        if (ctx->peer_gone.load(std::memory_order_relaxed))
            return FALSE;

        const gint64 now_us = g_get_monotonic_time();
        std::vector<std::uint8_t> idr;
        gint64 last_send = 0;
        {
            std::lock_guard<std::mutex> lock(ctx->idr_mutex);
            last_send = ctx->last_send_us;
            if (last_send == 0 || now_us - last_send < ctx->idle_threshold_us
                || ctx->last_idr.empty())
                return TRUE;
            idr = ctx->last_idr;
        }

        /**
     * 重发 IDR。发送路径不经过 mark_frame（那会把间隔/峰值统计污染成
     * "凭空多出一帧"），单独用 mark_keepalive 记账。
     */
        {
            const auto wr =
                ctx->sender.write(std::span<const std::uint8_t>(idr.data(), idr.size()));
            if (wr == Sender::WriteResult::failed)
            {
                ctx->peer_gone.store(true, std::memory_order_relaxed);
                if (ctx->loop)
                    g_main_loop_quit(ctx->loop);
                return FALSE;
            }
            if (wr == Sender::WriteResult::dropped)
                return TRUE;  // 这一轮放弃，下轮再来
        }
        ctx->stats.mark_keepalive(idr.size());
        {
            std::lock_guard<std::mutex> lock(ctx->idr_mutex);
            ctx->last_send_us = now_us;
        }
        // 两端参考状态错开了 → 关门，直到下一个自然 IDR 重新对齐。
        // JPEG 每帧独立，重发同帧不会让参考链错开，不关门也不请求关键帧。
        if (ctx->jpeg)
        {
            if (ctx->verbose)
                g_print("tlstream: 空闲保活，重发 JPEG 帧 %zu bytes\n", idr.size());
            return TRUE;
        }
        ctx->keyframe_gate.store(true, std::memory_order_relaxed);
        request_key_unit(ctx);
        if (ctx->verbose)
            g_print("tlstream: 空闲保活，重发 IDR %zu bytes（已关门待新关键帧）\n", idr.size());
        return TRUE;
    }

    /**
 * ── 管线构建 ────────────────────────────────────────────────────────────────
 * GPU 合成所需的元素是否齐全。
 * 这里只做**存在性**检查：真能不能建起 EGL 上下文要等管线跑起来才知道
 * （NVIDIA 的 EGL 在 modeset=0 的机器上就建不起来）。那种环境请用
 * --cpu-compositor 显式回退 —— 构建管线时会打印最终选了哪条合成路径，
 * 不用靠猜。
 */
    static bool gst_has_element(const char *name)
    {
        GstElementFactory *factory = gst_element_factory_find(name);
        if (factory == nullptr)
            return false;
        gst_object_unref(factory);
        return true;
    }

    static bool gl_mixer_available()
    {
        static const bool ready = [] {
            for (const char *name : {"glvideomixer", "glupload", "gldownload", "glcolorconvert"})
            {
                if (!gst_has_element(name))
                    return false;
            }
            return true;
        }();
        return ready;
    }

    /** 检查是否具备 NVIDIA cudaupload（允许 GLMemory 在显存内直转 CUDAMemory 送 NVENC）。 */
    static bool cudaupload_available()
    {
        static const bool ready = gst_has_element("cudaupload");
        return ready;
    }

    static bool cudaconvert_available()
    {
        static const bool ready = gst_has_element("cudaconvert");
        return ready;
    }

    static bool should_use_gl_to_cuda(const Options &opt)
    {
        if (!opt.compositor || opt.cpu_compositor || opt.fixed_rate || !gl_mixer_available()
            || !cudaupload_available())
            return false;
        const std::string enc = opt.encoder.value_or("x264enc");
        return enc.find("nv") != std::string::npos;
    }

    /**
 * 合成路径的可读标签。
 * 构建管线时和实际跑起来时各打一次，用的是同一段判断 —— 两处各写一遍的话，
 * 以后加路径（比如换个混合器）必然漏改一处，日志就会互相矛盾。
 */
    static const char *mixer_tag(const Options &opt)
    {
        if (!opt.compositor)
            return "";
        if (opt.cpu_compositor)
            return ", compositor(cpu, 手动指定)";
        if (!gl_mixer_available())
            return ", compositor(cpu, glvideomixer 不可用)";
        if (should_use_gl_to_cuda(opt))
            return ", compositor(gpu->cuda)";
        return ", compositor(gpu)";
    }

    static std::string build_pipeline(const Options &opt)
    {
        if (opt.custom_pipeline)
            return *opt.custom_pipeline;

        // 编码器片段（由调用方拼好：编码器名 + 属性）。
        std::string enc = opt.encoder.value_or("x264enc");
        /** JPEG（jpegenc / vajpegenc）：每帧独立，没有 GOPl/关键帧概念 */
        const bool jpeg = enc.find("jpeg") != std::string::npos;
        /** 编码器名里带 265/hevc 就按 HEVC 走 */
        const bool hevc =
            !jpeg
            && (enc.find("265") != std::string::npos || enc.find("hevc") != std::string::npos);
        /** AV1（nvav1enc / svtav1enc）：OBU 流，走 av1parse，不能用 h264parse。 */
        const bool av1 = !jpeg && !hevc && (enc.find("av1") != std::string::npos);
        /** key-int-max 跟随帧率：gop 一秒。JPEG 没有该属性，加了会协商失败。 */
        if (!jpeg && !av1 && enc.find("key-int-max") == std::string::npos
            && enc.find("gop-size") == std::string::npos)
        {
            enc += " key-int-max=" + std::to_string(opt.fps);
        }

        // 合成方式：**GPU 优先**，不可用或显式要求时退回 CPU compositor。
        // 为什么值得换：实测 1512x1080@90 下，单看"合成"这一步，CPU
        // compositor 吃 354% 单核，glvideomixer 只要 87%
        // （见 server/tools/bench_compositor.py）。这台机器上合成、NVENC、
        // Python 控制线程抢的是同一批核心；CPU 合成一旦跑满，编码线程拿到的
        // 时间片就不稳定，表现出来就是"隔一会儿卡一下"，而帧率计数看着正常。
        // 元素顺序与 Python 侧（capture.py 的 GL 分支）**完全一致**：
        // glupload → glcolorconvert → glvideomixer → glcolorconvert
        // → GLMemory/NV12 → gldownload → NV12
        // 最后必须下载回 NV12 系统内存：nvh264enc 的 sink 只接受系统内存
        // （它自己会插 cudaupload），把 GLMemory 直接丢过去会协商失败、管线
        // 停摆且不报错。
        // ⚠ glvideomixer 没有 `sync` 属性（那是 compositor 的），写了会直接
        // 报"找不到属性 sync"。它的出帧节奏由 force-live + latency 决定：
        // force-live=true  上游静默（虚拟屏静止时 mutter 一帧不交）也照常
        // 出帧，否则客户端会读超时
        // latency=0        不加缓冲延迟，指针才跟手
        const bool use_gl = opt.compositor && !opt.cpu_compositor && gl_mixer_available();
        const bool use_gl_cuda = should_use_gl_to_cuda(opt);
        const bool use_p010 = (opt.pixfmt == "p010") && (hevc || av1) && !jpeg
                           && (!use_gl_cuda || cudaconvert_available());
        const bool use_y444 =
            (opt.pixfmt == "y444") && !av1 && !jpeg && (!use_gl_cuda || cudaconvert_available());
        const std::string src_fmt = use_y444 ? "Y444" : "NV12";
        const std::string cuda_fmt = use_p010 ? "P010_10LE" : (use_y444 ? "Y444" : "NV12");
        const std::string out_fmt = use_p010 ? "P010_10LE" : src_fmt;
        // **不要**在运行时改这里的 framerate。
        // 试过把这段换成具名 capsfilter、再 g_object_set 改 caps 来"降帧"：
        // 命令确实下发成功（日志有回执），但编码器的 caps 不允许流中重新
        // 协商，实际结果是管线卡死 —— 实测帧数从 266 停在 267，输出 0 fps。
        // 用户看到的就是"画面彻底不动"。
        // 所以降帧只能改在**下一次连接**（见 server_core 的 adaptive_fps_cap_）。
        const std::string fps_caps =
            " ! video/x-raw,format=" + out_fmt + ",framerate=" + std::to_string(opt.fps) + "/1";
        // 紧跟合成器的是**只留 1 帧的漏队列**，这是"卡一下然后突然冲到 120fps"
        // 的解药：发送端被 TCP 写满卡住时（stats 里 阻塞 800~1500ms），压力会
        // 一路传到 appsink → 编码器 → 合成器，积压的原始帧就堆在这条链上；
        // 一旦 socket 又能写，它们被一次性灌出去，客户端那一秒能收到 300~600
        // 帧（stats 里 峰值 634）。用户感知就是"突然掉帧、然后猛冲一下"。
        // leaky=downstream（丢弃最旧的）：拥塞时**丢原始帧而不是编码帧**。
        // 这一点很关键 —— 丢编码帧会打断 H.264 参考链，客户端要等下一个 IDR
        // 才能恢复（画面花屏/卡顿）；丢编码前的原始帧只是少显示几帧，参考链
        // 完好。代价是拥塞期间帧率下降，换来的是没有突发、延迟不堆积。
        const std::string tail_queue =
            " ! queue max-size-buffers=1 max-size-time=0 max-size-bytes=0"
            " leaky=downstream";
        const std::string gl_fps_caps = " ! video/x-raw(memory:GLMemory),format=" + src_fmt
                                      + ",framerate=" + std::to_string(opt.fps) + "/1";
        const std::string cuda_upload =
            (use_p010 || use_y444) ? " ! cudaupload ! cudaconvert" : " ! cudaupload";
        const std::string cuda_fps_caps = " ! video/x-raw(memory:CUDAMemory),format=" + cuda_fmt
                                        + ",framerate=" + std::to_string(opt.fps) + "/1";
        const std::string gl_dl_convert = (out_fmt != src_fmt) ? " ! videoconvert" : "";
        const std::string steady =
            !opt.compositor ?
                "" :
                (use_gl ?
                     (use_gl_cuda ? " ! glupload ! glcolorconvert"
                                    " ! glvideomixer background=black latency=0 force-live=true"
                                    " ! glcolorconvert"
                                        + gl_fps_caps + cuda_upload + cuda_fps_caps + tail_queue :
                                    " ! glupload ! glcolorconvert"
                                    " ! glvideomixer background=black latency=0 force-live=true"
                                    " ! glcolorconvert"
                                    " ! video/x-raw(memory:GLMemory),format="
                                        + src_fmt + " ! gldownload" + gl_dl_convert + fps_caps
                                        + tail_queue) :
                     ((out_fmt != src_fmt ? " ! videoconvert" : "")
                      + std::string(" ! compositor background=black") + fps_caps + tail_queue));

        // 补帧：**实测有害，仅供调试**。长空档会一次补出几百帧（8 秒静置 → 约
        // 740 帧、35 Mbps），把 socket 堵住几十毫秒——比不补帧更糟。
        const std::string fill =
            opt.fixed_rate ?
                " ! videorate ! video/x-raw,format=" + out_fmt
                    + ",framerate=" + std::to_string(opt.fps) + "/1"
                    + " ! queue max-size-time="
                    + std::to_string(static_cast<long long>(opt.fixed_rate_cap_ms) * 1000000)
                    + " max-size-buffers=0 max-size-bytes=0 leaky=downstream" :
                "";

        // 镜像模式：pipewiresrc 的源是显示器的原生分辨率，不能再用 caps 指定
        // 宽高（会协商失败），改为 videoscale 等比缩放并用 add-borders 补黑边，
        // 输出成客户端屏幕的比例 —— 客户端是"铺满视图"渲染，只有服务端把比例
        // 做好才不会拉伸。
        const std::string src_caps =
            opt.mirror ? " ! video/x-raw,max-framerate=" + std::to_string(opt.fps) + "/1" :
                         " ! video/x-raw,width=" + std::to_string(opt.width)
                             + ",height=" + std::to_string(opt.height)
                             + ",max-framerate=" + std::to_string(opt.fps) + "/1";

        const std::string scaler =
            opt.mirror ? " ! videoscale add-borders=true"
                         " ! video/x-raw,width="
                             + std::to_string(opt.width) + ",height=" + std::to_string(opt.height)
                             + ",format=" + src_fmt :
                         " ! video/x-raw,format=" + src_fmt;

        const std::string head = std::string("pipewiresrc path=") + *opt.node_id
                               + (opt.zero_copy ? " always-copy=false " : " always-copy=true ")
                               + src_caps + " ! videoconvert name=srcprobe" + scaler + steady
                               + fill;

        /**
     * JPEG 路径：jpegenc / vajpegenc 直接吃 NV12，输出 image/jpeg。
     * 每帧都是独立完整图像，不需要 h264parse（给 h264parse 会协商失败），
     * 用 jpegparse 把每帧切成独立 buffer，保证 appsink 一次拿到一张完整图。
     */
        if (jpeg)
        {
            return head + " ! " + enc
                 + " ! jpegparse"
                   " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
        }
        /**
     * AV1 路径：av1parse 输出 OBU 流（alignment=au）。与 H.264/H.265 的
     * Annex-B 不同，所以关键帧判定不能走 contains_idr 的起始码扫描 ——
     * tlstream 里用 OBU 头判断（见 contains_idr 的 av1 分支）。
     */
        if (av1)
        {
            // svtav1enc 只吃系统内存 I420（NV12 直接链接失败），nvav1enc 吃 NV12；
            // enc 里带 svt 时补一步 videoconvert 到 I420。
            const std::string pre = (enc.find("svt") != std::string::npos) ?
                                        " ! videoconvert ! video/x-raw,format=I420" :
                                        "";
            return head + pre + " ! " + enc
                 + " ! av1parse"
                   " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
        }

        const std::string hevc_profile = use_p010 ? "main-10" : (use_y444 ? "main-444" : "main");
        const std::string h264_profile = use_y444 ? "high-4:4:4" : "high";
        return head +
               // 刻意不写 colorimetry=bt709：nvh264enc 的 sink 只接受
               // video/x-raw(memory:CUDAMemory)，靠 GStreamer 自动插入 cudaupload
               // 完成上传；显式指定 colorimetry 会让自动协商失败、管线停摆
               // 且不报错（实测 0 帧）。
               " ! " + enc +
               // 解析器与 caps 必须和编码器匹配。以前是写死 h264 —— 想换 H.265
               // 只能改这里。按编码器名判断，nvh265enc / vah265enc / x265enc 走
               // h265parse + video/x-h265。profile 用 main：nvh265enc 默认输出
               // Main，写 high 会协商失败（管线直接停摆）。
               (hevc ? " ! h265parse config-interval=-1"
                       " ! video/x-h265,stream-format=byte-stream,alignment=au,profile="
                           + hevc_profile :
                       " ! h264parse config-interval=-1"
                       " ! video/x-h264,stream-format=byte-stream,alignment=au,profile="
                           + h264_profile)
             + " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
    }

    static void usage(const char *prog)
    {
        g_print("用法: %s --fd=N --node-id=ID --width=W --height=H [选项]\n"
                "  --fd=N            要写入的 socket fd（必填）\n"
                "  --node-id=ID      PipeWire 节点 id（必填，除非给 --pipeline）\n"
                "  --width=W --height=H   采集尺寸\n"
                "  --fps=F           帧率（默认 %d）\n"
                "  --encoder=STR     编码器片段，如 \"nvh264enc bitrate=16000\"\n"
                "  --pipeline=STR    完整管线（覆盖上面的一切）\n"
                "  --no-compositor   去掉恒定帧率合成（不推荐）\n"
                "  --cpu-compositor  强制 CPU 合成（默认优先 GPU glvideomixer）\n"
                "  --mirror          镜像模式：源为现有显示器，等比缩放并补黑边\n"
                "  --zero-copy       pipewiresrc 不拷贝缓冲（省 CPU，抓屏线程可降一半）\n"
                "  --pixfmt=FMT      像素格式：nv12（默认）/ p010 / y444\n"
                "  --fixed-rate      用 videorate 补帧（实测有害，仅调试）\n"
                "  --verbose         打印更多日志\n"
                "  --no-force-keyframe  不请求关键帧（仅调试）\n",
                prog, kDefaultFps);
    }

}  // namespace tl

/** main 放在命名空间外，但要用到 tl:: 里的类型与函数。 */
using namespace tl;

/** ── main ──────────────────────────────────────────────────────────────────── */
int main(int argc, char **argv)
{
    /**
     * stdout 连到管道时 glibc 默认全缓冲（4 KB），每秒一行的统计会被
     * 攒在 C 侧缓冲里迟迟不交给 Python —— 表现是带宽上报、AUTO 自适应
     * 完全失效（读线程永远等不到完整行）。这里强制行缓冲。
     */
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    Options opt;
    bool no_compositor = false;

    static struct option long_opts[] = {
        {"fd", required_argument, nullptr, 'f'},
        {"node-id", required_argument, nullptr, 'n'},
        {"width", required_argument, nullptr, 'w'},
        {"height", required_argument, nullptr, 'h'},
        {"fps", required_argument, nullptr, 'r'},
        {"encoder", required_argument, nullptr, 'e'},
        {"pipeline", required_argument, nullptr, 'p'},
        {"compositor", no_argument, nullptr, 'c'},
        {"no-compositor", no_argument, nullptr, 'C'},
        {"cpu-compositor", no_argument, nullptr, 'G'},
        {"fixed-rate", no_argument, nullptr, 'F'},
        {"mirror", no_argument, nullptr, 'M'},
        {"zero-copy", no_argument, nullptr, 'Z'},
        {"verbose", no_argument, nullptr, 'v'},
        {"no-force-keyframe", no_argument, nullptr, 'K'},
        {"pixfmt", required_argument, nullptr, 'X'},
        {"help", no_argument, nullptr, '?'},
        {nullptr, 0, nullptr, 0},
    };

    int c = 0;
    while ((c = getopt_long(argc, argv, "", long_opts, nullptr)) != -1)
    {
        switch (c)
        {
        case 'f': opt.fd = std::atoi(optarg); break;
        case 'n': opt.node_id = std::string(optarg); break;
        case 'w': opt.width = std::atoi(optarg); break;
        case 'h': opt.height = std::atoi(optarg); break;
        case 'r': opt.fps = std::atoi(optarg); break;
        case 'e': opt.encoder = std::string(optarg); break;
        case 'p': opt.custom_pipeline = std::string(optarg); break;
        case 'c': opt.compositor = true; break;
        case 'C': no_compositor = true; break;
        case 'G': opt.cpu_compositor = true; break;
        case 'M': opt.mirror = true; break;
        case 'Z': opt.zero_copy = true; break;
        case 'F': opt.fixed_rate = true; break;
        case 'v': opt.verbose = true; break;
        case 'K': opt.no_force_keyframe = true; break;
        case 'X': opt.pixfmt = optarg; break;
        default: usage(argv[0]); return 1;
        }
    }
    if (no_compositor)
        opt.compositor = false;

    if (opt.fd < 0 || (!opt.node_id && !opt.custom_pipeline) || opt.width <= 0 || opt.height <= 0)
    {
        usage(argv[0]);
        g_printerr("tlstream: 需要 --fd/--node-id/--width/--height，或用 --pipeline\n");
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    gst_init(&argc, &argv);

    /**
     * ── 防僵尸：父进程一死，本进程立刻跟着死 ─────────────────────────
     * Python 侧被 kill -9（或崩了）时，tlstream 会活成孤儿进程：继续
     * 60fps 采集 + 硬编码往一个没人读的 socket 里写数据，白烧 CPU/GPU，
     * 还和新会话抢资源。PR_SET_PDEATHSIG 让内核在父进程消失时直接给我们
     * 发 SIGTERM —— 这是唯一能覆盖"父进程被强杀"的机制，因为那时 Python
     * 的 finally / atexit 根本没机会跑。
     */
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1)
    {
        g_printerr("tlstream: 父进程已退出，放弃启动\n");
        return 3;
    }

    const std::string pipeline_str = build_pipeline(opt);
    /**
     * 把"最终走了哪条合成路径"明确打出来：GPU 合成失败时的现象是
     * "能出画面但 CPU 很高"或"管线起不来"，不打这一行就只能靠猜。
     */
    g_print("tlstream: 合成路径 = %s\n",
            !opt.compositor      ? "无（不合成）" :
            opt.cpu_compositor   ? "CPU compositor（--cpu-compositor 指定）" :
            gl_mixer_available() ? "GPU glvideomixer" :
                                   "CPU compositor（glvideomixer 不可用）");
    g_print("tlstream: pipeline = %s\n", pipeline_str.c_str());

    GError *error = nullptr;
    GstHandle<GstElement> pipeline{gst_parse_launch(pipeline_str.c_str(), &error)};
    if (!pipeline)
    {
        g_printerr("tlstream: 构建失败: %s\n", error ? error->message : "unknown");
        g_clear_error(&error);
        return 1;
    }

    GstHandle<GstElement> sink{gst_bin_get_by_name(GST_BIN(pipeline.get()), "sink")};
    if (!sink)
    {
        g_printerr("tlstream: 找不到名为 sink 的 appsink\n");
        return 1;
    }

    // 数 mutter 的真实出帧（videoconvert 之前 = 源侧）。用于判断"光标内容
    // 最多能每秒更新多少次"——输出帧率是恒定的，骗人。
    bool has_srcprobe = false;
    {
        GstHandle<GstElement> conv{gst_bin_get_by_name(GST_BIN(pipeline.get()), "srcprobe")};
        if (conv)
        {
            GstPad *pad = gst_element_get_static_pad(conv.get(), "sink");
            if (pad)
            {
                gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, count_src_frame, nullptr,
                                  nullptr);
                gst_object_unref(pad);
                has_srcprobe = true;
            }
        }
        else
        {
            g_printerr("tlstream: 找不到 srcprobe（videoconvert），源帧率不可测\n");
        }
    }

    auto ctx = std::make_unique<Context>();
    ctx->wait_first_src = has_srcprobe && !opt.custom_pipeline && opt.compositor;
    {
        // 关键帧判定要按同一套 codec 走：从最终的 --encoder 片段反推，
        // 与 build_pipeline 里选择 parse/caps 的依据保持一致。
        // H.264 用 (byte & 0x1F)==5 判 IDR，HEVC 用 (byte>>1)&0x3F==19/20，
        // 混用会把非关键帧当关键帧（保活重发后长时间花屏）。
        const std::string e = opt.encoder.value_or("");
        ctx->jpeg = e.find("jpeg") != std::string::npos;
        ctx->hevc = !ctx->jpeg
                 && (e.find("265") != std::string::npos || e.find("hevc") != std::string::npos);
        ctx->av1 = !ctx->jpeg && !ctx->hevc && e.find("av1") != std::string::npos;
    }
    ctx->sender.set_fd(opt.fd);
    ctx->sender.set_on_peer_gone([c = ctx.get()] {
        c->peer_gone.store(true, std::memory_order_relaxed);
        if (c->loop)
            g_main_loop_quit(c->loop);
    });
    ctx->sender.start();  // 独立发送线程：加密/发送重叠（DMA 双槽思路）
    ctx->verbose = opt.verbose;
    ctx->no_force_keyframe = opt.no_force_keyframe;
    ctx->pipeline = pipeline.get();

    /**
     * 保活阈值可由环境变量覆盖（毫秒，0 = 关闭）。用来现场对比"卡一下"
     * 到底是不是保活重发 IDR 造成的，不用重新编译。
     */
    if (const char *ka = std::getenv("TETHRLINK_KEEPALIVE_MS"))
    {
        ctx->idle_threshold_us = static_cast<gint64>(std::atoi(ka)) * 1000;
        g_print("tlstream: 保活阈值 = %s ms%s\n", ka,
                ctx->idle_threshold_us <= 0 ? "（已关闭保活）" : "");
    }

    // 找到编码器，供 keepalive 请求 force-key-unit 用。
    // **不要按名字写死。** 这里原来是一串硬编码前缀
    // （nvh264enc / vah264enc / x264enc / openh264enc / vaapih264enc），
    // 全部是 H.264 编码器 —— 换成 H.265 时用的 `vah265enc` 一个都不匹配，
    // 于是 `ctx->encoder` 为 null，日志打出「未识别到视频编码器」。
    // 这是用户报的「扩展屏卡顿」的头号主因，看清楚它的全部后果：
    // 1. **fps 直接掉到 0**（服务端统计 `0 fps, 0.00 Mbps`）—— 根本没有
    // 视频流，用户看到的"卡"其实是画面冻结在最后一帧。
    // 2. 保活路径要靠 encoder 发 force-key-unit 才能产出新 IDR，没有
    // encoder 就发不出来，而 `last_idr` 又是空的 ——
    // on_keepalive_tick 里 `if (ctx->last_idr.empty()) return TRUE;`
    // 直接空转到天荒地老。客户端表现是**有音频、没视频**。
    // 3. 客户端反复重握手，进一步加重"卡"的观感。
    // 排查顺序提醒：遇到"扩展屏卡"，**先看服务端 fps 是不是 0**，再看
    // 这一行有没有打出「未识别到视频编码器」。别一上来查合成开销 / 核显
    // 频率 / is-platform，那些 2026-11-20 都查过，全不是主因。
    // 正确判据是 GStreamer 自己的分类前缀 "Encoder"，它对所有编解码器
    // 通用（H.264/H.265/AV1/VP9 的硬件与软件实现都满足）。
    // 名字匹配只作为兜底，且要覆盖 h265 家族。
    {
        GstIterator *it = gst_bin_iterate_recurse(GST_BIN(pipeline.get()));
        GValue item = G_VALUE_INIT;
        bool found = false;
        while (it && gst_iterator_next(it, &item))
        {
            GstElement *el = GST_ELEMENT(g_value_get_object(&item));
            if (!el)
                continue;
            GstElementFactory *fac = gst_element_get_factory(el);
            const gchar *klass = fac ? gst_element_factory_get_klass(fac) : nullptr;
            const gchar *name = gst_element_get_name(el);
            // 判据用 strstr 而不是前缀：GStreamer 的 klass 实际是
            // "Codec/Encoder/Video/Hardware"（Encoder 在中间），前缀判断
            // 永远为假。结果 ctx->encoder=null，关键帧请求/保活/码率热更
            // 全部静默失效（AV1 实测踩到：nvav1enc 不在下面的名字兜底表里）。
            const bool is_encoder =
                (klass && strstr(klass, "Encoder") != nullptr)
                || (name
                    && (g_str_has_prefix(name, "nvav1enc") || g_str_has_prefix(name, "svtav1enc")
                        || g_str_has_prefix(name, "nvh264enc")
                        || g_str_has_prefix(name, "nvh265enc")
                        || g_str_has_prefix(name, "nvhevcenc")
                        || g_str_has_prefix(name, "vah264enc")
                        || g_str_has_prefix(name, "vah265enc") ||
                        // VA-API low-power 编码器（vah264lpenc / vah265lpenc）：
                        // server-cpp 的候选表现在优先选它。漏了这一行会导致
                        // ctx->encoder=null：码率热更失效、保活无法 force-key-unit，
                        // 客户端等不到关键帧 → 20 秒不读 → 服务端判对端不可写 → 断线。
                        g_str_has_prefix(name, "vah264lpenc")
                        || g_str_has_prefix(name, "vah265lpenc")
                        || g_str_has_prefix(name, "vaapih264enc")
                        || g_str_has_prefix(name, "vaapih265enc")
                        || g_str_has_prefix(name, "x264enc") || g_str_has_prefix(name, "x265enc")
                        || g_str_has_prefix(name, "jpegenc") || g_str_has_prefix(name, "vajpegenc")
                        || g_str_has_prefix(name, "openh264enc")));
            if (is_encoder)
            {
                ctx->encoder = el;
                found = true;
                g_print("tlstream: 编码器 = %s (%s)\n", name ? name : "?", klass ? klass : "?");
            }
            g_value_unset(&item);
            if (found)
                break;
        }
        if (it)
            gst_iterator_free(it);
        if (!ctx->encoder)
            g_print("tlstream: 未识别到视频编码器，保活后可能要多等一个 gop 才恢复\n");
    }

    // 拉起 stdin 码率控制线程（AUTO 自适应依赖；没有它码率只能在启动时定死）。
    ctx->ctrl_thread = g_thread_new("tlstream-ctrl", bitrate_control_thread, ctx.get());
    if (!ctx->ctrl_thread)
        g_printerr("tlstream: stdin 控制线程创建失败（码率热更不可用）\n");

    g_object_set(sink.get(), "emit-signals", TRUE, nullptr);
    g_signal_connect(sink.get(), "new-sample", G_CALLBACK(on_sample), ctx.get());

    GMainLoop *const loop = g_main_loop_new(nullptr, FALSE);
    ctx->loop = loop;

    // 拉起对端存活看门狗（独立线程）。没有它，桌面一空闲（mutter 不再产帧）
    // 本进程就再也发现不了"对端已走"，双方互等到天荒地老。
    ctx->watchdog = g_thread_new("tlstream-peer-watchdog", peer_watchdog, ctx.get());
    if (!ctx->watchdog)
        g_printerr("tlstream: 看门狗线程创建失败（对端断开可能延迟感知）\n");

    GstHandle<GstBus> bus{gst_element_get_bus(pipeline.get())};
    gst_bus_add_watch(bus.get(), on_bus, ctx.get());

    if (gst_element_set_state(pipeline.get(), GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    {
        g_printerr("tlstream: 无法进入 PLAYING\n");
        g_main_loop_unref(loop);
        return 1;
    }

    /** 保活定时器：每 500ms 查一次"是不是太久没发数据了"。 */
    g_timeout_add(500, on_keepalive_tick, ctx.get());

    /**
     * 每秒统计：把发送侧的阻塞情况汇总进 Stats，并落一份可回读的日志。
     * （漏了这个，stats.log 就不会生成，排查时什么都看不到。）
     */
    g_timeout_add(
        1000,
        [](gpointer ud) -> gboolean {
            auto *c = static_cast<Context *>(ud);
            c->stats.mark_stall(c->sender.take_waits(), c->sender.take_stall_us(),
                                c->sender.take_peak_us());
            c->stats.tick();
            return TRUE;
        },
        ctx.get());
    ctx->stats.set_banner("tlstream " + std::to_string(opt.width) + "x" + std::to_string(opt.height)
                          + " @" + std::to_string(opt.fps) + "fps "
                          + (opt.encoder.value_or("x264enc")));

    g_print("tlstream: 已启动 (%dfps, %dx%d%s)\n", opt.fps, opt.width, opt.height, mixer_tag(opt));

    g_main_loop_run(loop);

    // 收尾：停管线、停看门狗、停发送线程、释放 loop。
    // 发送线程必须在 g_main_loop_unref 之前 join —— 它的失败回调会碰
    // ctx->loop，不先停就有 use-after-free 的窗口。
    ctx->sender.stop();
    ctx->stopping.store(true, std::memory_order_relaxed);
    if (ctx->watchdog)
    {
        g_thread_join(ctx->watchdog);
        ctx->watchdog = nullptr;
    }
    // `set_state(NULL)` 只是发起状态切换（返回 ASYNC），真正等线程退出
    // 发生在管道析构时。对端已断开的情况下，appsink/编码器线程可能正卡在
    // 一次写满的 sendmsg 上（对端不读也不发 RST 时 TCP 会一直重传），
    // 析构就会挂住几十秒 —— 表现是 tlstream 明明检测到断开却迟迟不退出，
    // Python 侧的会话锁跟着被占。
    // 对端走了就没有"优雅收尾"的意义：直接 _exit，交给内核回收线程。
    const bool gone = ctx->peer_gone.load(std::memory_order_relaxed);
    if (gone)
    {
        g_print("tlstream: 对端断开，立即退出\n");
        fflush(stdout);
        _exit(1);
    }

    gst_element_set_state(pipeline.get(), GST_STATE_NULL);
    g_main_loop_unref(loop);
    ctx->loop = nullptr;

    return 0;
}
