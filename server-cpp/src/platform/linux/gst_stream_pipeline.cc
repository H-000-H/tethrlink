#include "platform/linux/gst_stream_pipeline.hh"

#include <arpa/inet.h>
#include <fcntl.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/rt_tune.hh"
#include "net/rudp_tunnel.hh"

namespace tethrlink::stream
{
    namespace
    {
        constexpr std::size_t kHeaderSize = 4;
        constexpr std::size_t kIvSize = 12;
        constexpr std::size_t kTagSize = 16;
        constexpr std::uint8_t kControlSubtypePrivacy = 2;
        constexpr std::uint8_t kControlSubtypeInput = 5;
        constexpr int kSendTimeoutMs = 20000;
        constexpr gint64 kIdleThresholdUs = 2000 * 1000;
        constexpr gint64 kBucketUs = 100 * 1000;
        constexpr std::uintmax_t kLogMaxBytes = 512 * 1024;
        constexpr std::size_t kMaxEventQueue = 128;

        void ensure_gst_initialized()
        {
            static std::once_flag once;
            std::call_once(once, [] {
                if (!gst_is_initialized())
                    gst_init(nullptr, nullptr);
            });
        }

        struct GstUnref
        {
            template<typename T> void operator()(T *o) const noexcept
            {
                if (o != nullptr)
                    gst_object_unref(reinterpret_cast<GstObject *>(o));
            }
        };
        template<typename T> using GstHandle = std::unique_ptr<T, GstUnref>;

        [[nodiscard]] auto gst_has_element(const char *name) -> bool
        {
            GstElementFactory *factory = gst_element_factory_find(name);
            if (factory == nullptr)
                return false;
            gst_object_unref(factory);
            return true;
        }

        [[nodiscard]] auto gl_mixer_available() -> bool
        {
            static const bool ready = [] {
                for (const char *name : {"glupload", "gldownload", "glcolorconvert"})
                {
                    if (!gst_has_element(name))
                        return false;
                }
                return true;
            }();
            return ready;
        }

        [[nodiscard]] auto cudaupload_available() -> bool
        {
            static const bool ready = gst_has_element("cudaupload");
            return ready;
        }

        [[nodiscard]] auto cudaconvert_available() -> bool
        {
            static const bool ready = gst_has_element("cudaconvert");
            return ready;
        }

        struct PipelineOptions
        {
            int node_id = 0;
            int width = 0;
            int height = 0;
            int fps = 60;
            bool mirror = false;
            bool compositor = true;
            bool cpu_compositor = false;
            // 默认走 PipeWire 零拷贝（DMA-BUF）路线；协商失败时 start() 会自动回退到拷贝模式。
            bool zero_copy = true;
            std::string encoder;
            std::string pixfmt = "nv12";
            std::uint8_t notice_mask = 0;
        };

        /**
         * NVIDIA 编码走系统内存 → CUDA 直传：pipewiresrc always-copy=true 输出
         * 系统内存 BGRx，cudaupload 上传到 CUDAMemory，cudaconvert 在独显上转 NV12，
         * 直接喂给 nvh264enc。不要经过 glupload/glcolorconvert：那一步在核显上把
         * RGB→NV12 转色只有 ~55 fps（1080p120），还会和桌面合成器抢核显。
         */
        [[nodiscard]] auto should_use_cuda(const PipelineOptions &opt) -> bool
        {
            if (!opt.compositor || opt.cpu_compositor || !cudaupload_available()
                || !cudaconvert_available())
            {
                return false;
            }
            const std::string enc = opt.encoder.empty() ? "x264enc" : opt.encoder;
            return enc.find("nv") != std::string::npos && enc.find("jpeg") == std::string::npos;
        }

        [[nodiscard]] auto mixer_tag(const PipelineOptions &opt) -> const char *
        {
            if (!opt.compositor)
                return "";
            if (opt.cpu_compositor)
                return ", compositor(cpu, 手动指定)";
            if (should_use_cuda(opt))
                return ", convert(cuda)";
            if (!gl_mixer_available())
                return ", convert(cpu, GL 元素不可用)";
            return ", convert(gpu)";
        }

        [[nodiscard]] auto build_pipeline_desc(const PipelineOptions &opt) -> std::string
        {
            std::string enc = opt.encoder.empty() ? "x264enc" : opt.encoder;
            const bool jpeg = enc.find("jpeg") != std::string::npos;
            const bool hevc =
                !jpeg
                && (enc.find("265") != std::string::npos || enc.find("hevc") != std::string::npos);
            const bool av1 = !jpeg && !hevc && (enc.find("av1") != std::string::npos);

            if (!jpeg && !av1 && enc.find("key-int-max") == std::string::npos
                && enc.find("gop-size") == std::string::npos)
            {
                enc += " key-int-max=" + std::to_string(opt.fps);
            }

            const bool use_cuda = should_use_cuda(opt);
            const bool use_gl =
                opt.compositor && !opt.cpu_compositor && !use_cuda && gl_mixer_available();
            const bool use_p010 = (opt.pixfmt == "p010") && (hevc || av1) && !jpeg
                               && (!use_cuda || cudaconvert_available());
            const bool use_y444 = (opt.pixfmt == "y444") && !av1 && !jpeg
                               && (!use_cuda || cudaconvert_available());
            const std::string src_fmt = use_y444 ? "Y444" : "NV12";
            const std::string cuda_fmt = use_p010 ? "P010_10LE" : (use_y444 ? "Y444" : "NV12");
            const std::string out_fmt = use_p010 ? "P010_10LE" : src_fmt;

            // 不能用固定 framerate：去掉合成器后没有元素负责补帧/改帧率，
            // 强制固定帧率会让可变帧率的 pipewiresrc 协商失败（管线进不了 PLAYING）。
            // 源端已由 max-framerate 限制上限，编码器按真实采集节奏收帧即可。
            const std::string fps_caps = " ! video/x-raw,format=" + out_fmt;
            // leaky=downstream：拥塞时丢弃队列里的旧帧、保留最新帧（upstream 会丢新帧保旧帧）。
            const std::string tail_queue =
                " ! queue max-size-buffers=1 max-size-time=0 max-size-bytes=0"
                " leaky=downstream";
            const std::string gl_fps_caps = " ! video/x-raw(memory:GLMemory),format=" + src_fmt;
            const std::string cuda_fps_caps = " ! video/x-raw(memory:CUDAMemory),format=" + cuda_fmt;
            const std::string gl_dl_convert = (out_fmt != src_fmt) ? " ! videoconvert" : "";

            // 单路采集不需要合成器：挂 glvideomixer/compositor 会被固定 framerate
            // 强行补帧到目标帧率（源帧只有 50~80 fps 时也按 120 fps 重复输出），
            // 重复帧照样吃编码算力、CBR 码率与网络带宽，还把真实帧节奏拖乱。
            const std::string steady =
                !opt.compositor ?
                    "" :
                    (use_cuda ?
                         " ! cudaupload ! cudaconvert" + cuda_fps_caps + tail_queue :
                         (use_gl ?
                              " ! glupload ! glcolorconvert"
                              " ! video/x-raw(memory:GLMemory),format="
                                  + src_fmt + " ! gldownload" + gl_dl_convert + fps_caps
                                  + tail_queue :
                              ((out_fmt != src_fmt ? " ! videoconvert" : "") + fps_caps
                               + tail_queue)));

            const std::string src_caps =
                opt.mirror ? " ! video/x-raw,max-framerate=" + std::to_string(opt.fps) + "/1" :
                             " ! video/x-raw,width=" + std::to_string(opt.width)
                                 + ",height=" + std::to_string(opt.height)
                                 + ",max-framerate=" + std::to_string(opt.fps) + "/1";

            // GL/CUDA 路径自己负责转色，前面只保留尺寸约束，禁止在 GPU 上传前强制 NV12。
            const bool gpu_upload = use_gl || use_cuda;
            const std::string scaler_format = gpu_upload ? "" : ",format=" + src_fmt;
            const std::string scaler =
                opt.mirror ? " ! videoscale add-borders=true"
                             " ! video/x-raw,width="
                                 + std::to_string(opt.width)
                                 + ",height=" + std::to_string(opt.height) + scaler_format :
                             (gpu_upload ? "" : " ! video/x-raw,format=" + src_fmt);

            // CUDA 直传必须让 pipewiresrc 输出系统内存（cudaupload 不接受 DMA-BUF）；
            // 其余路径仍按 opt.zero_copy 走 DMA-BUF。
            const bool use_dmabuf = opt.zero_copy && !use_cuda;
            const std::string head = std::string("pipewiresrc path=") + std::to_string(opt.node_id)
                                   + (use_dmabuf ? " always-copy=false " : " always-copy=true ")
                                   + src_caps + " ! identity name=srcprobe"
                                   + (gpu_upload ? "" : " ! videoconvert") + scaler + steady;

            if (jpeg)
            {
                return head + " ! " + enc
                     + " ! jpegparse"
                       " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
            }
            if (av1)
            {
                const std::string pre = (enc.find("svt") != std::string::npos) ?
                                            " ! videoconvert ! video/x-raw,format=I420" :
                                            "";
                return head + pre + " ! " + enc
                     + " ! av1parse"
                       " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
            }

            const std::string hevc_profile =
                use_p010 ? "main-10" : (use_y444 ? "main-444" : "main");
            const bool openh264 = !hevc && enc.find("openh264enc") != std::string::npos;
            const std::string h264_profile = use_y444 ? "high-4:4:4" : "high";
            // 软编 x264enc / openh264enc 只收 I420，不接受上游的 NV12，需显式转格式。
            const std::string h264_pre =
                (!hevc && (openh264 || enc.find("x264enc") != std::string::npos)) ?
                    " ! videoconvert ! video/x-raw,format=I420" :
                    "";
            // openh264enc 只输出 constrained-baseline，caps 里钉 profile=high
            // 会让 h264parse 协商失败（报错落到源端就是 pipewiresrc not-negotiated）。
            const std::string h264_caps =
                std::string(" ! video/x-h264,stream-format=byte-stream,alignment=au")
                + (openh264 ? "" : ",profile=" + h264_profile);
            return head + h264_pre + " ! " + enc
                 + (hevc ? " ! h265parse config-interval=-1"
                           " ! video/x-h265,stream-format=byte-stream,alignment=au,profile="
                               + hevc_profile :
                           " ! h264parse config-interval=-1" + h264_caps)
                 + " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
        }

        /**
         * CUDA 路线拆成「采集」+「补帧编码」两条管线：
         * 采集 appsink 只收 pipewiresrc 的真实帧；独立节拍线程按 opt.fps 固定节拍把
         * 最新帧（没有新帧时复制上一帧，零拷贝共享 GstMemory）推进 appsrc。
         * 这样输出节奏与 Windows 的 next_frame_due 采集循环一致，源端 75~90fps 抖动
         * 不会再原样变成客户端的一顿一顿；静止超过窗口后停止补帧，恢复原有保活。
         */
        [[nodiscard]] auto build_cuda_capture_desc(const PipelineOptions &opt) -> std::string
        {
            const std::string src_caps =
                opt.mirror ? " ! video/x-raw,max-framerate=" + std::to_string(opt.fps) + "/1" :
                             " ! video/x-raw,width=" + std::to_string(opt.width)
                                 + ",height=" + std::to_string(opt.height)
                                 + ",max-framerate=" + std::to_string(opt.fps) + "/1";
            const std::string scaler =
                opt.mirror ? " ! videoscale add-borders=true"
                             " ! video/x-raw,width="
                                 + std::to_string(opt.width)
                                 + ",height=" + std::to_string(opt.height) :
                             "";
            return std::string("pipewiresrc path=") + std::to_string(opt.node_id)
                 + " always-copy=true " + src_caps + " ! identity name=srcprobe" + scaler
                 + " ! appsink name=srcsink max-buffers=1 drop=true sync=false emit-signals=true";
        }

        [[nodiscard]] auto build_cuda_encode_desc(const PipelineOptions &opt) -> std::string
        {
            std::string enc = opt.encoder.empty() ? "nvh264enc" : opt.encoder;
            const bool hevc =
                enc.find("265") != std::string::npos || enc.find("hevc") != std::string::npos;
            const bool av1 = !hevc && enc.find("av1") != std::string::npos;
            if (!av1 && enc.find("key-int-max") == std::string::npos
                && enc.find("gop-size") == std::string::npos)
            {
                enc += " key-int-max=" + std::to_string(opt.fps);
            }
            const bool use_p010 = (opt.pixfmt == "p010") && (hevc || av1);
            const bool use_y444 = (opt.pixfmt == "y444") && !av1;
            const std::string cuda_fmt = use_p010 ? "P010_10LE" : (use_y444 ? "Y444" : "NV12");
            const std::string tail_queue =
                " ! queue max-size-buffers=1 max-size-time=0 max-size-bytes=0"
                " leaky=downstream";
            const std::string body =
                "appsrc name=framesrc is-live=true format=time max-buffers=2 max-bytes=0"
                " max-time=0 leaky-type=1 ! cudaupload ! cudaconvert"
                " ! video/x-raw(memory:CUDAMemory),format="
                + cuda_fmt + tail_queue;
            if (av1)
            {
                return body + " ! " + enc
                     + " ! av1parse"
                       " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
            }
            if (hevc)
            {
                const std::string profile =
                    use_p010 ? "main-10" : (use_y444 ? "main-444" : "main");
                return body + " ! " + enc
                     + " ! h265parse config-interval=-1"
                       " ! video/x-h265,stream-format=byte-stream,alignment=au,profile="
                     + profile
                     + " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
            }
            return body + " ! " + enc
                 + " ! h264parse config-interval=-1"
                   " ! video/x-h264,stream-format=byte-stream,alignment=au,profile=high"
                   " ! appsink name=sink emit-signals=true max-buffers=1 drop=false sync=false";
        }

        [[nodiscard]] auto av1_has_seq_header(const std::uint8_t *data, std::size_t size) -> bool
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
                    return true;
                if (!has_size)
                    break;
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
                if (!ok || p + len > size)
                    break;
                off = p + len;
            }
            return false;
        }

        [[nodiscard]] auto contains_idr(const std::uint8_t *data, std::size_t size, bool hevc,
                                        bool av1) -> bool
        {
            if (av1)
                return av1_has_seq_header(data, size);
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
                if (sc != 0 && i + sc < size)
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

        /** 线程安全的事件队列：承载每秒 StreamStats 与管线日志，替代 stdout 管道。 */
        class EventChannel
        {
        public:
            void push_stats(const StreamStats &st)
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (closed_)
                    return;
                if (queue_.size() >= kMaxEventQueue)
                    queue_.pop_front();
                queue_.push_back(StreamEvent{.stats = st, .log_line = {}});
                cv_.notify_one();
            }

            void push_log(std::string line)
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (closed_)
                    return;
                if (queue_.size() >= kMaxEventQueue)
                    queue_.pop_front();
                queue_.push_back(StreamEvent{.stats = std::nullopt, .log_line = std::move(line)});
                cv_.notify_one();
            }

            void close() noexcept
            {
                std::lock_guard<std::mutex> lock(mu_);
                closed_ = true;
                cv_.notify_all();
            }

            [[nodiscard]] auto pop(StreamEvent &out) -> bool
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this] { return !queue_.empty() || closed_; });
                if (queue_.empty())
                    return false;
                out = std::move(queue_.front());
                queue_.pop_front();
                return true;
            }

        private:
            std::mutex mu_;
            std::condition_variable cv_;
            std::deque<StreamEvent> queue_;
            bool closed_ = false;
        };

        /** 每秒聚合统计 + ~/.local/state/tethrlink/stats.log 落盘（按会话实例隔离）。 */
        class SessionStats
        {
        public:
            ~SessionStats()
            {
                if (log_fp_ != nullptr)
                {
                    std::fclose(log_fp_);
                    log_fp_ = nullptr;
                }
            }

            void set_banner(std::string banner) { banner_ = std::move(banner); }

            void mark_frame(gint64 now_us, std::size_t frame_bytes) noexcept
            {
                ++frames_;
                bytes_ += frame_bytes + kHeaderSize + kTagSize;

                if (prev_us_ != 0)
                {
                    const gint64 gap = now_us - prev_us_;
                    ++gaps_;
                    gap_us_ += static_cast<std::uint64_t>(gap);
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

            void mark_keepalive() noexcept { ++frames_; }

            void mark_stall(std::uint64_t waits, std::uint64_t wait_us,
                            std::uint64_t peak_us) noexcept
            {
                waits_ += waits;
                stall_us_ += wait_us;
                if (peak_us > peak_us_)
                    peak_us_ = peak_us;
            }

            void mark_dropped() noexcept { ++dropped_; }

            [[nodiscard]] auto tick(std::uint64_t src_now) noexcept -> std::optional<StreamStats>
            {
                const std::time_t now = std::time(nullptr);
                if (now == last_report_)
                    return std::nullopt;

                std::optional<StreamStats> out;
                if (last_report_ != 0)
                {
                    const auto df = frames_ - last_frames_;
                    const auto db = bytes_ - last_bytes_;
                    const auto dg = gaps_ - last_gaps_;
                    const auto dgap = gap_us_ - last_gap_us_;
                    const auto ddrop = dropped_ - last_dropped_;
                    const auto src_delta = src_now - last_src_;
                    const double mbps = static_cast<double>(db) * 8.0 / 1e6;
                    const double avg_gap =
                        dg != 0 ? static_cast<double>(dgap) / static_cast<double>(dg) / 1000.0 :
                                  0.0;
                    const double wait_ms = static_cast<double>(stall_us_) / 1000.0;
                    const double peak_wait_ms = static_cast<double>(peak_us_) / 1000.0;

                    StreamStats st{};
                    st.fps = static_cast<int>(df);
                    st.mbps = mbps;
                    st.frames_total = frames_;
                    st.dropped = ddrop;
                    st.stalls = waits_;
                    st.stall_ms = wait_ms;
                    st.peak_stall_ms = peak_wait_ms;
                    st.sources = src_delta;
                    out = st;

                    write_log(df, mbps, avg_gap, wait_ms, src_delta, peak_wait_ms, ddrop);
                }
                last_report_ = now;
                last_frames_ = frames_;
                last_bytes_ = bytes_;
                last_gaps_ = gaps_;
                last_gap_us_ = gap_us_;
                last_dropped_ = dropped_;
                last_src_ = src_now;
                waits_ = 0;
                stall_us_ = 0;
                max_gap_us_ = 0;
                peak_fps_ = 0.0;
                peak_us_ = 0;
                return out;
            }

        private:
            void write_log(std::uint64_t df, double mbps, double avg_gap, double wait_ms,
                           std::uint64_t src_delta, double peak_wait_ms,
                           std::uint64_t ddrop) noexcept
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
                            const auto header = std::format("\n--- {} {} ---\n", stamp, banner_);
                            (void)std::fwrite(header.data(), 1, header.size(), log_fp_);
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
                try
                {
                    const auto line = std::format(
                        "{}  {:4} fps  峰值{:3.0f}  {:6.2f} Mbps"
                        "  间隔 {:5.2f}/{:6.2f} ms  阻塞 {:6.1f} ms/{} 次  最长 {:6.1f} ms"
                        "  丢弃 {}  源帧 {}\n",
                        stamp, df, peak_fps_, mbps, avg_gap,
                        static_cast<double>(max_gap_us_) / 1000.0, wait_ms, waits_, peak_wait_ms,
                        ddrop, src_delta);
                    (void)std::fwrite(line.data(), 1, line.size(), log_fp_);
                    std::fflush(log_fp_);
                }
                catch (...)
                {
                }
            }

            std::uint64_t frames_ = 0;
            std::uint64_t bytes_ = 0;
            std::uint64_t gaps_ = 0;
            std::uint64_t gap_us_ = 0;
            gint64 max_gap_us_ = 0;
            std::uint64_t waits_ = 0;
            std::uint64_t stall_us_ = 0;
            std::uint64_t peak_us_ = 0;
            std::uint64_t dropped_ = 0;
            std::uint64_t last_dropped_ = 0;
            std::uint64_t last_src_ = 0;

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
     * 4 槽无锁发送器（进程内直通版）：
     *   · 生产端（appsink on_sample / 保活定时器）无锁取空闲槽拷入明文并入就绪环；
     *   · 消费端（唯一 send_loop 线程）原地加密（AES-128-GCM 或 AES-256-CTR+HMAC）后，
     *     UDP 模式直调 `RudpTunnel::push_framed()`，TCP 模式直调 `sendmsg()`；
     *   · 加密上下文、IV 计数、eventfd 严格按实例持有，避免跨会话密钥污染。
     */
        class FrameSender
        {
        public:
            enum class WriteResult
            {
                sent,
                dropped,
                failed
            };

            FrameSender(const crypto::SessionKeys &keys, net::RudpTunnel *tunnel, int tcp_fd,
                        EventChannel &events, int fps) noexcept
                : keys_(keys),
                  use_gcm_(keys.alg == proto::FrameAlg::AesGcm),
                  tunnel_(tunnel),
                  tcp_fd_(tcp_fd),
                  events_(events),
                  fps_(fps)
            {
                std::random_device rd;
                iv_counter_ =
                    (static_cast<std::uint64_t>(rd()) << 32) | static_cast<std::uint64_t>(rd());
                iv_salt_ = static_cast<std::uint32_t>(rd());
                wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            }

            ~FrameSender()
            {
                stop();
                if (cipher_ctx_ != nullptr)
                    EVP_CIPHER_CTX_free(cipher_ctx_);
                if (hmac_ctx_ != nullptr)
                    EVP_MAC_CTX_free(hmac_ctx_);
                if (hmac_ != nullptr)
                    EVP_MAC_free(hmac_);
                if (wake_fd_ >= 0)
                    ::close(wake_fd_);
                if (tcp_fd_ >= 0)
                    ::close(tcp_fd_);
            }

            FrameSender(const FrameSender &) = delete;
            auto operator=(const FrameSender &) -> FrameSender & = delete;

            [[nodiscard]] auto tcp_fd() const noexcept -> int { return tcp_fd_; }

            [[nodiscard]] auto take_waits() noexcept -> std::uint64_t
            {
                return waits_.exchange(0, std::memory_order_relaxed);
            }

            [[nodiscard]] auto take_stall_us() noexcept -> std::uint64_t
            {
                return wait_us_.exchange(0, std::memory_order_relaxed);
            }

            [[nodiscard]] auto take_peak_us() noexcept -> std::uint64_t
            {
                return peak_us_.exchange(0, std::memory_order_relaxed);
            }

            void set_on_peer_gone(std::function<void()> cb) { on_peer_gone_ = std::move(cb); }

            // 上游已经按固定帧率节拍出帧（CUDA 补帧节拍器）时，发送端不再二次等待，
            // 否则两层 8.33ms 节拍会叠加半帧~一帧延迟。
            void set_input_paced(bool paced) { input_paced_.store(paced, std::memory_order_relaxed); }

            void start()
            {
                if (worker_.joinable())
                    return;
                stop_.store(false, std::memory_order_release);
                if (tunnel_ == nullptr && tcp_fd_ >= 0)
                {
                    const int prio = 6;
                    const int one = 1;
                    (void)::setsockopt(tcp_fd_, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
                    (void)::setsockopt(tcp_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                }
                worker_ = std::thread([this] { send_loop(); });
            }

            void stop() noexcept
            {
                if (!worker_.joinable())
                    return;
                stop_.store(true, std::memory_order_release);
                if (wake_fd_ >= 0)
                {
                    const std::uint64_t one = 1;
                    (void)::write(wake_fd_, &one, sizeof(one));
                }
                notify_seq_.fetch_add(1, std::memory_order_release);
                notify_seq_.notify_all();
                worker_.join();
            }

            [[nodiscard]] auto write(std::span<const std::uint8_t> payload) noexcept -> WriteResult
            {
                if (payload.size() > 64u * 1024u * 1024u)
                    return WriteResult::failed;
                if (peer_gone_.load(std::memory_order_acquire)
                    || stop_.load(std::memory_order_acquire))
                {
                    return WriteResult::failed;
                }

                std::size_t idx = kSlotCount;
                if (!free_ring_.try_pop(idx))
                    return WriteResult::dropped;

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

            [[nodiscard]] auto write_control(std::uint8_t subtype, std::uint8_t value) noexcept
                -> bool
            {
                if (peer_gone_.load(std::memory_order_acquire)
                    || stop_.load(std::memory_order_acquire))
                {
                    return false;
                }
                if (tunnel_ == nullptr && tcp_fd_ < 0)
                    return false;
                const std::uint32_t packed = 0x80000000u
                                           | (static_cast<std::uint32_t>(subtype) << 8)
                                           | static_cast<std::uint32_t>(value);
                pending_ctrl_.store(packed, std::memory_order_release);
                notify_seq_.fetch_add(1, std::memory_order_release);
                notify_seq_.notify_one();
                return true;
            }

        private:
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

                [[nodiscard]] auto try_push(std::size_t val) noexcept -> bool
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
                            if (tail_.compare_exchange_weak(pos, pos + 1,
                                                            std::memory_order_relaxed))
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

                [[nodiscard]] auto try_pop(std::size_t &val) noexcept -> bool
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
                            if (head_.compare_exchange_weak(pos, pos + 1,
                                                            std::memory_order_relaxed))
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

            struct alignas(64) Slot
            {
                std::vector<std::uint8_t> bytes;
                std::size_t raw_len = 0;
                std::size_t wire_len = 0;
            };

            [[nodiscard]] auto seal_gcm_inplace(std::uint8_t *data, std::size_t size,
                                                const std::uint8_t iv[kIvSize],
                                                std::uint8_t *tag_out) noexcept -> bool
            {
                if (cipher_ctx_ == nullptr)
                    cipher_ctx_ = EVP_CIPHER_CTX_new();
                if (cipher_ctx_ == nullptr)
                    return false;

                if (!cipher_seeded_)
                {
                    EVP_CIPHER_CTX_reset(cipher_ctx_);
                    if (EVP_EncryptInit_ex(cipher_ctx_, EVP_aes_128_gcm(), nullptr, nullptr,
                                           nullptr)
                        != 1)
                    {
                        return false;
                    }
                    if (EVP_CIPHER_CTX_ctrl(cipher_ctx_, EVP_CTRL_GCM_SET_IVLEN,
                                            static_cast<int>(kIvSize), nullptr)
                        != 1)
                    {
                        return false;
                    }
                    if (EVP_EncryptInit_ex(cipher_ctx_, nullptr, nullptr, keys_.enc.data(), iv)
                        != 1)
                    {
                        return false;
                    }
                    cipher_seeded_ = true;
                }
                else if (EVP_EncryptInit_ex(cipher_ctx_, nullptr, nullptr, nullptr, iv) != 1)
                {
                    cipher_seeded_ = false;
                    return false;
                }

                int produced = 0;
                if (size != 0
                    && EVP_EncryptUpdate(cipher_ctx_, data, &produced, data, static_cast<int>(size))
                           != 1)
                {
                    cipher_seeded_ = false;
                    return false;
                }
                int final_len = 0;
                if (EVP_EncryptFinal_ex(cipher_ctx_, data + produced, &final_len) != 1)
                {
                    cipher_seeded_ = false;
                    return false;
                }
                if (static_cast<std::size_t>(produced) + static_cast<std::size_t>(final_len)
                    != size)
                {
                    cipher_seeded_ = false;
                    return false;
                }
                if (EVP_CIPHER_CTX_ctrl(cipher_ctx_, EVP_CTRL_GCM_GET_TAG,
                                        static_cast<int>(kTagSize), tag_out)
                    != 1)
                {
                    cipher_seeded_ = false;
                    return false;
                }
                return true;
            }

            [[nodiscard]] auto seal_ctr_inplace(std::uint8_t *data, std::size_t size,
                                                const std::uint8_t iv[kIvSize]) noexcept -> bool
            {
                if (size == 0)
                    return true;
                std::array<unsigned char, 16> iv16{};
                std::memcpy(iv16.data(), iv, kIvSize);

                if (cipher_ctx_ == nullptr)
                    cipher_ctx_ = EVP_CIPHER_CTX_new();
                if (cipher_ctx_ == nullptr)
                    return false;

                if (!cipher_seeded_)
                {
                    if (EVP_EncryptInit_ex(cipher_ctx_, EVP_aes_256_ctr(), nullptr,
                                           keys_.enc.data(), iv16.data())
                        != 1)
                    {
                        return false;
                    }
                    cipher_seeded_ = true;
                }
                else if (EVP_EncryptInit_ex(cipher_ctx_, nullptr, nullptr, nullptr, iv16.data())
                         != 1)
                {
                    cipher_seeded_ = false;
                    return false;
                }

                int outl = 0;
                int total = 0;
                bool ok =
                    EVP_EncryptUpdate(cipher_ctx_, data, &outl, data, static_cast<int>(size)) == 1;
                if (ok)
                {
                    total = outl;
                    int fin = 0;
                    ok = EVP_EncryptFinal_ex(cipher_ctx_, data + total, &fin) == 1;
                    total += fin;
                }
                if (!ok)
                    cipher_seeded_ = false;
                return ok && static_cast<std::size_t>(total) == size;
            }

            [[nodiscard]] auto compute_hmac_tag(const std::uint8_t iv[kIvSize],
                                                const std::uint8_t *ct, std::size_t ct_len,
                                                std::uint8_t *tag_out) noexcept -> bool
            {
                if (hmac_ == nullptr)
                    hmac_ = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
                if (hmac_ != nullptr && hmac_ctx_ == nullptr)
                    hmac_ctx_ = EVP_MAC_CTX_new(hmac_);
                if (hmac_ctx_ == nullptr)
                    return false;

                if (!hmac_seeded_)
                {
                    char digest_name[] = "SHA256";
                    OSSL_PARAM params[] = {
                        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
                        OSSL_PARAM_construct_end()};
                    if (EVP_MAC_init(hmac_ctx_, keys_.mac.data(), keys_.mac.size(), params) != 1)
                        return false;
                    hmac_seeded_ = true;
                }
                else if (EVP_MAC_init(hmac_ctx_, nullptr, 0, nullptr) != 1)
                {
                    hmac_seeded_ = false;
                    return false;
                }

                if (EVP_MAC_update(hmac_ctx_, iv, kIvSize) != 1)
                {
                    hmac_seeded_ = false;
                    return false;
                }
                if (ct_len != 0 && EVP_MAC_update(hmac_ctx_, ct, ct_len) != 1)
                {
                    hmac_seeded_ = false;
                    return false;
                }
                std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
                std::size_t dlen = 0;
                if (EVP_MAC_final(hmac_ctx_, digest.data(), &dlen, digest.size()) != 1)
                {
                    hmac_seeded_ = false;
                    return false;
                }
                std::memcpy(tag_out, digest.data(), kTagSize);
                return true;
            }

            [[nodiscard]] auto seal_slot_inplace(Slot &s) noexcept -> bool
            {
                const std::size_t overhead = kHeaderSize + kIvSize + kTagSize;
                const std::size_t total = overhead + s.raw_len;
                if (total > s.bytes.size())
                    return false;

                const std::uint64_t iv_val = iv_counter_++;
                std::uint8_t iv[kIvSize]{};
                for (std::size_t i = 0; i < 8; ++i)
                    iv[i] = static_cast<std::uint8_t>((iv_val >> (8 * (7 - i))) & 0xFFu);
                for (std::size_t i = 8; i < kIvSize; ++i)
                    iv[i] = static_cast<std::uint8_t>((iv_salt_ >> (8 * (11 - i))) & 0xFFu);

                std::uint8_t *base = s.bytes.data();
                const std::uint32_t be_len =
                    htonl(static_cast<std::uint32_t>(kIvSize + kTagSize + s.raw_len));
                std::memcpy(base, &be_len, kHeaderSize);
                std::memcpy(base + kHeaderSize, iv, kIvSize);
                std::uint8_t *tag_ptr = base + kHeaderSize + kIvSize;
                std::uint8_t *ct = tag_ptr + kTagSize;
                std::memset(tag_ptr, 0, kTagSize);

                if (use_gcm_)
                {
                    if (!seal_gcm_inplace(ct, s.raw_len, iv, tag_ptr))
                        return false;
                }
                else
                {
                    if (!seal_ctr_inplace(ct, s.raw_len, iv))
                        return false;
                    if (!compute_hmac_tag(iv, ct, s.raw_len, tag_ptr))
                        return false;
                }

                s.wire_len = total;
                return true;
            }

            void record_stall_us(std::uint64_t waited_us) noexcept
            {
                if (waited_us == 0)
                    return;
                waits_.fetch_add(1, std::memory_order_relaxed);
                wait_us_.fetch_add(waited_us, std::memory_order_relaxed);
                std::uint64_t prev = peak_us_.load(std::memory_order_relaxed);
                while (waited_us > prev && !peak_us_.compare_exchange_weak(prev, waited_us))
                {
                }
            }

            [[nodiscard]] auto send_tcp_all(const std::uint8_t *data, std::size_t total) noexcept
                -> bool
            {
                std::size_t sent = 0;
                while (sent < total)
                {
                    if (stop_.load(std::memory_order_acquire))
                        return false;
                    struct msghdr msg{};
                    struct iovec one{};
                    one.iov_base = const_cast<std::uint8_t *>(data + sent);
                    one.iov_len = total - sent;
                    msg.msg_iov = &one;
                    msg.msg_iovlen = 1;

                    const ssize_t n = ::sendmsg(tcp_fd_, &msg, MSG_NOSIGNAL);
                    if (n < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                        {
                            const gint64 wait_start = g_get_monotonic_time();
                            bool writable = false;
                            bool timed_out = false;
                            for (;;)
                            {
                                const gint64 elapsed_us = g_get_monotonic_time() - wait_start;
                                const gint64 remain_ms =
                                    static_cast<gint64>(kSendTimeoutMs) - (elapsed_us / 1000);
                                if (remain_ms <= 0)
                                {
                                    timed_out = true;
                                    break;
                                }
                                struct pollfd pfds[2]{};
                                pfds[0].fd = tcp_fd_;
                                pfds[0].events = POLLOUT;
                                pfds[1].fd = wake_fd_;
                                pfds[1].events = POLLIN;
                                const int pr = ::poll(pfds, wake_fd_ >= 0 ? 2 : 1,
                                                      static_cast<int>(remain_ms));
                                if (pr < 0)
                                {
                                    if (errno == EINTR)
                                        continue;
                                    break;
                                }
                                if (pr == 0)
                                {
                                    timed_out = true;
                                    break;
                                }
                                if (wake_fd_ >= 0 && (pfds[1].revents & POLLIN) != 0)
                                    break;
                                if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                                    break;
                                if ((pfds[0].revents & POLLOUT) != 0)
                                {
                                    writable = true;
                                    break;
                                }
                            }
                            const auto waited_us =
                                static_cast<std::uint64_t>(g_get_monotonic_time() - wait_start);
                            if (waited_us > 0)
                                record_stall_us(waited_us);
                            if (writable)
                                continue;
                            if (timed_out)
                            {
                                events_.push_log(
                                    std::format("对端 {} ms 内不可写，判定断线", kSendTimeoutMs));
                            }
                            return false;
                        }
                        events_.push_log(std::string("sendmsg: ") + std::strerror(errno));
                        return false;
                    }
                    if (n == 0)
                    {
                        events_.push_log("对端已关闭连接");
                        return false;
                    }
                    sent += static_cast<std::size_t>(n);
                }
                return true;
            }

            [[nodiscard]] auto flush_video_slot(std::size_t idx, bool presealed = false) noexcept -> bool
            {
                if (peer_gone_.load(std::memory_order_acquire))
                {
                    (void)free_ring_.try_push(idx);
                    return false;
                }
                Slot &s = slots_[idx];
                const bool sealed = presealed || seal_slot_inplace(s);
                bool ok = false;
                if (sealed)
                {
                    if (tunnel_ != nullptr)
                    {
                        const gint64 t0 = g_get_monotonic_time();
                        ok = tunnel_->push_framed(
                            std::span<const std::uint8_t>(s.bytes.data(), s.wire_len));
                        if (tunnel_->fallback_active())
                        {
                            const auto dt = static_cast<std::uint64_t>(g_get_monotonic_time() - t0);
                            if (dt >= 5000)
                                record_stall_us(dt);
                        }
                    }
                    else
                    {
                        ok = send_tcp_all(s.bytes.data(), s.wire_len);
                    }
                }
                (void)free_ring_.try_push(idx);
                if (!ok)
                {
                    fail_peer();
                    return false;
                }
                return true;
            }

            void fail_peer() noexcept
            {
                peer_gone_.store(true, std::memory_order_release);
                notify_seq_.fetch_add(1, std::memory_order_release);
                notify_seq_.notify_all();
                if (on_peer_gone_)
                {
                    auto cb = on_peer_gone_;
                    cb();
                }
            }

            void send_loop() noexcept
            {
                core::tune_realtime_thread(-10, true);
                const gint64 period_us = fps_ > 0 ? 1'000'000 / fps_ : 0;
                gint64 next_due_us = 0;
                // 固定帧率节拍：上游出帧抖动（PipeWire/GPU 同步毛刺）时把成簇帧摊匀，
                // 避免客户端收到 2~3 帧突发后接 30~46ms 空档。
                auto pace_video = [&]() noexcept {
                    if (period_us <= 0
                        || input_paced_.load(std::memory_order_relaxed))
                        return;
                    gint64 now = g_get_monotonic_time();
                    if (next_due_us == 0 || now - next_due_us > period_us * 6)
                        next_due_us = now;
                    // 用绝对时钟精确睡到目标时刻，避免 g_usleep 分段粒度带来的抖动。
                    if (now < next_due_us
                        && stop_.load(std::memory_order_acquire) == false
                        && peer_gone_.load(std::memory_order_acquire) == false)
                    {
                        struct timespec ts{};
                        ts.tv_sec = static_cast<time_t>(next_due_us / 1'000'000);
                        ts.tv_nsec = static_cast<long>((next_due_us % 1'000'000) * 1000);
                        while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR)
                        {
                        }
                        now = g_get_monotonic_time();
                    }
                    if (stop_.load(std::memory_order_acquire)
                        || peer_gone_.load(std::memory_order_acquire))
                        return;
                    next_due_us += period_us;
                    if (next_due_us < now - period_us)
                        next_due_us = now + period_us;
                };
                // 先在节拍等待前完成帧加密/认证，把 CPU 开销挪出“到点即发”的关键路径；
                // 到点后只剩 RUDP 分片与 sendmmsg。
                auto send_ready_slot = [&](std::size_t idx) noexcept -> bool {
                    const bool sealed = seal_slot_inplace(slots_[idx]);
                    pace_video();
                    return flush_video_slot(idx, sealed);
                };
                for (;;)
                {
                    const std::uint32_t ctrl = pending_ctrl_.exchange(0, std::memory_order_acq_rel);
                    if (ctrl != 0)
                    {
                        const auto subtype = static_cast<std::uint8_t>((ctrl >> 8) & 0xFFu);
                        const auto value = static_cast<std::uint8_t>(ctrl & 0xFFu);
                        bool ok = false;
                        if (tunnel_ != nullptr)
                        {
                            ok = tunnel_->push_control(subtype, value);
                        }
                        else
                        {
                            const std::uint8_t frame[6] = {0xFF, 0xFF, 0xFF, 0xFF, subtype, value};
                            ok = send_tcp_all(frame, sizeof(frame));
                        }
                        if (!ok && !stop_.load(std::memory_order_acquire))
                        {
                            // 仅 TCP 通道控制帧写失败才视作连接断开；UDP 模式下控制帧写失败
                            // 不误杀正在跑的 UDP 流（例如无 tcp_fd）。
                            if (tunnel_ == nullptr)
                            {
                                fail_peer();
                                return;
                            }
                        }
                        continue;
                    }

                    std::size_t idx = kSlotCount;
                    if (ready_ring_.try_pop(idx))
                    {
                        if (!send_ready_slot(idx))
                            return;
                        continue;
                    }

                    if (stop_.load(std::memory_order_acquire))
                        return;

                    const std::uint64_t seen = notify_seq_.load(std::memory_order_acquire);
                    if (pending_ctrl_.load(std::memory_order_acquire) != 0
                        || stop_.load(std::memory_order_acquire))
                    {
                        continue;
                    }
                    if (ready_ring_.try_pop(idx))
                    {
                        if (!send_ready_slot(idx))
                            return;
                        continue;
                    }
                    notify_seq_.wait(seen, std::memory_order_relaxed);
                }
            }

            static constexpr std::size_t kSlotCount = 4;
            static constexpr std::size_t kSlotCap = 1024 * 1024;

            crypto::SessionKeys keys_;
            bool use_gcm_ = false;
            net::RudpTunnel *tunnel_ = nullptr;
            int tcp_fd_ = -1;
            int wake_fd_ = -1;
            EventChannel &events_;
            int fps_ = 60;

            EVP_CIPHER_CTX *cipher_ctx_ = nullptr;
            bool cipher_seeded_ = false;
            EVP_MAC *hmac_ = nullptr;
            EVP_MAC_CTX *hmac_ctx_ = nullptr;
            bool hmac_seeded_ = false;
            std::uint64_t iv_counter_ = 1;
            std::uint32_t iv_salt_ = 0;

            std::thread worker_;
            std::atomic<bool> stop_{false};
            std::atomic<bool> peer_gone_{false};
            std::function<void()> on_peer_gone_;

            std::array<Slot, kSlotCount> slots_{};
            LockFreeIdxQueue<kSlotCount> free_ring_{true};
            LockFreeIdxQueue<kSlotCount> ready_ring_{false};
            alignas(64) std::atomic<std::uint64_t> notify_seq_{0};
            alignas(64) std::atomic<std::uint32_t> pending_ctrl_{0};
            std::atomic<bool> input_paced_{false};

            std::atomic<std::uint64_t> waits_{0};
            std::atomic<std::uint64_t> wait_us_{0};
            std::atomic<std::uint64_t> peak_us_{0};
        };

    }  // namespace

    struct GstStreamPipeline::Impl
    {
        PipelineOptions opt;
        EventChannel events;
        FrameSender sender;
        SessionStats stats;

        bool jpeg = false;
        bool hevc = false;
        bool av1 = false;
        bool wait_first_src = false;
        int pre_src_dropped = 0;
        bool first_src_idr_requested = false;
        gint64 idle_threshold_us = kIdleThresholdUs;

        std::atomic<std::uint64_t> src_frames{0};
        std::atomic<bool> peer_gone{false};
        std::atomic<bool> stopping{false};
        std::atomic<bool> running{false};
        std::atomic<bool> keyframe_gate{false};

        std::mutex idr_mu;
        std::vector<std::uint8_t> last_idr;
        gint64 last_send_us = 0;

        std::mutex ctrl_mu;
        GstElement *encoder = nullptr;  // 仅在 pipeline 存活期间有效，受 ctrl_mu 保护

        std::mutex loop_mu;
        GMainContext *main_ctx = nullptr;
        GMainLoop *main_loop = nullptr;

        int wd_wake_fd = -1;
        std::thread watchdog_thread;
        std::thread runner_thread;

        // CUDA 补帧节拍器：采集 appsink 回调放入最新帧，pacer_thread 按固定帧率推进 appsrc。
        std::mutex raw_mu;
        GstSample *latest_raw_sample = nullptr;
        std::mutex pacer_mu;
        std::condition_variable pacer_cv;
        std::thread pacer_thread;

        // 启动握手：runner_thread 完成 gst_parse_launch + set_state(PLAYING) 后通知 start()
        std::mutex init_mu;
        std::condition_variable init_cv;
        bool init_done = false;
        std::string init_error;

        // 收尾有界 join：runner_thread 退出时置 runner_done 并唤醒 stop()。
        // 若编码器元素卡在 GStreamer 内部（曾出现 svtav1enc get_packet 永久阻塞，
        // 导致 set_state(NULL) 死等），stop() 超时后 detach 管线线程，
        // 保证会话收尾有界、会话锁必被释放。
        std::mutex runner_mu;
        std::condition_variable runner_cv;
        bool runner_done = false;

        Impl(PipelineOptions o, const crypto::SessionKeys &keys, net::RudpTunnel *tunnel,
             int tcp_dup)
            : opt(std::move(o)),
              sender(keys, tunnel, tcp_dup, events, opt.fps)
        {
            jpeg = opt.encoder.find("jpeg") != std::string::npos;
            hevc = !jpeg
                && (opt.encoder.find("265") != std::string::npos
                    || opt.encoder.find("hevc") != std::string::npos);
            av1 = !jpeg && !hevc && (opt.encoder.find("av1") != std::string::npos);

            if (const char *ka = std::getenv("TETHRLINK_KEEPALIVE_MS"))
                idle_threshold_us = static_cast<gint64>(std::atoi(ka)) * 1000;

            wd_wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        }

        ~Impl()
        {
            stop();
            if (wd_wake_fd >= 0)
            {
                ::close(wd_wake_fd);
                wd_wake_fd = -1;
            }
        }

        void quit_loop() noexcept
        {
            std::lock_guard<std::mutex> lock(loop_mu);
            if (main_ctx != nullptr && main_loop != nullptr)
            {
                g_main_loop_ref(main_loop);
                g_main_context_invoke(
                    main_ctx,
                    [](gpointer data) -> gboolean {
                        auto *lp = static_cast<GMainLoop *>(data);
                        g_main_loop_quit(lp);
                        g_main_loop_unref(lp);
                        return G_SOURCE_REMOVE;
                    },
                    main_loop);
            }
        }

        void request_key_unit() noexcept
        {
            if (jpeg)
                return;
            GstElement *enc = nullptr;
            {
                std::lock_guard<std::mutex> lock(ctrl_mu);
                if (encoder != nullptr && !stopping.load(std::memory_order_acquire))
                    enc = GST_ELEMENT(gst_object_ref(encoder));
            }
            if (enc == nullptr)
                return;
            GstEvent *ev =
                gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 1);
            (void)gst_element_send_event(enc, ev);
            gst_object_unref(enc);
        }

        [[nodiscard]] auto emit_frame(const std::uint8_t *data, std::size_t size,
                                      bool is_idr) noexcept -> bool
        {
            const gint64 now_us = g_get_monotonic_time();
            // 编码统计必须在任何发送/丢弃判断之前记：TCP 拥塞时 FrameSender 队列满
            // 会丢弃新帧，但编码器仍在 60fps 产出；否则看板/状态里的「编码帧率」
            // 在 TCP 模式会显示 0（源/编码 59/0），用户看不到实际 fps。
            stats.mark_frame(now_us, size);
            if (!jpeg && keyframe_gate.load(std::memory_order_relaxed) && !is_idr)
            {
                stats.mark_dropped();
                return true;
            }
            if (is_idr)
                keyframe_gate.store(false, std::memory_order_relaxed);

            const auto wr = sender.write(std::span<const std::uint8_t>(data, size));
            if (wr == FrameSender::WriteResult::failed)
            {
                peer_gone.store(true, std::memory_order_release);
                quit_loop();
                return false;
            }
            if (wr == FrameSender::WriteResult::dropped)
            {
                stats.mark_dropped();
                if (!jpeg)
                {
                    keyframe_gate.store(true, std::memory_order_relaxed);
                    request_key_unit();
                }
                return true;
            }

            {
                std::lock_guard<std::mutex> lock(idr_mu);
                last_send_us = now_us;
                if (is_idr || jpeg)
                    last_idr.assign(data, data + size);
            }
            return true;
        }

        static auto on_src_probe(GstPad * /*pad*/, GstPadProbeInfo * /*info*/, gpointer user_data)
            -> GstPadProbeReturn
        {
            auto *self = static_cast<Impl *>(user_data);
            self->src_frames.fetch_add(1, std::memory_order_relaxed);
            return GST_PAD_PROBE_OK;
        }

        static auto on_capture_sample(GstAppSink *sink, gpointer user_data) -> GstFlowReturn
        {
            auto *self = static_cast<Impl *>(user_data);
            if (self->stopping.load(std::memory_order_acquire)
                || self->peer_gone.load(std::memory_order_acquire))
            {
                return GST_FLOW_EOS;
            }
            GstSample *sample = gst_app_sink_pull_sample(sink);
            if (sample == nullptr)
                return GST_FLOW_OK;
            {
                std::lock_guard<std::mutex> lock(self->raw_mu);
                if (self->latest_raw_sample != nullptr)
                    gst_sample_unref(self->latest_raw_sample);
                self->latest_raw_sample = sample;
            }
            return GST_FLOW_OK;
        }

        void pacer_loop(GstElement *appsrc) noexcept
        {
            (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
            core::tune_realtime_thread(-10, true);
            using Clock = std::chrono::steady_clock;
            const int fps = std::max(1, opt.fps);
            const auto period = std::chrono::microseconds(1'000'000 / fps);
            const std::uint64_t dur_ns = static_cast<std::uint64_t>(1'000'000'000LL / fps);
            auto next_due = Clock::now() + period;
            GstBuffer *last_buf = nullptr;
            std::uint64_t pts_ns = 0;
            bool caps_set = false;
            // 与 Sunshine 的采集/编码循环一致：没有新采集帧时持续重复上一帧，
            // 保持恒定帧节奏。静止后若停发（此前 250ms 截断），客户端会收到
            // 数百 ms~数秒的收帧空档并触发保活 IDR/丢帧补关键帧，恢复运动时
            // 表现为明显卡顿与割裂；重复帧在静态画面下码率极低，没必要停。

            while (!stopping.load(std::memory_order_acquire)
                   && !peer_gone.load(std::memory_order_acquire))
            {
                {
                    std::unique_lock<std::mutex> lock(pacer_mu);
                    pacer_cv.wait_until(lock, next_due, [this] {
                        return stopping.load(std::memory_order_acquire)
                            || peer_gone.load(std::memory_order_acquire);
                    });
                }
                if (stopping.load(std::memory_order_acquire)
                    || peer_gone.load(std::memory_order_acquire))
                {
                    break;
                }
                const auto now_clk = Clock::now();
                next_due += period;
                if (next_due < now_clk)
                    next_due = now_clk + period;  // 卡顿恢复后不追补成簇帧

                GstSample *sample = nullptr;
                {
                    std::lock_guard<std::mutex> lock(raw_mu);
                    sample = latest_raw_sample;
                    latest_raw_sample = nullptr;
                }

                GstBuffer *src_buf = nullptr;
                if (sample != nullptr)
                {
                    GstBuffer *b = gst_sample_get_buffer(sample);
                    if (b != nullptr)
                    {
                        if (last_buf != nullptr)
                            gst_buffer_unref(last_buf);
                        last_buf = gst_buffer_ref(b);
                        src_buf = last_buf;
                    }
                    if (!caps_set)
                    {
                        GstCaps *caps = gst_sample_get_caps(sample);
                        if (caps != nullptr && gst_caps_get_size(caps) > 0)
                        {
                            const GstStructure *st = gst_caps_get_structure(caps, 0);
                            const gchar *fmt =
                                st != nullptr ? gst_structure_get_string(st, "format") : nullptr;
                            gchar *caps_str =
                                g_strdup_printf("video/x-raw,format=%s,width=%d,height=%d,"
                                                "framerate=%d/1",
                                                fmt != nullptr ? fmt : "BGRx", opt.width,
                                                opt.height, opt.fps);
                            GstCaps *fixed = gst_caps_from_string(caps_str);
                            g_free(caps_str);
                            if (fixed != nullptr)
                            {
                                gst_app_src_set_caps(GST_APP_SRC(appsrc), fixed);
                                gst_caps_unref(fixed);
                                caps_set = true;
                            }
                        }
                    }
                    gst_sample_unref(sample);
                }
                if (src_buf == nullptr)
                {
                    if (last_buf == nullptr)
                        continue;
                    src_buf = last_buf;
                }

                GstBuffer *out = gst_buffer_copy(src_buf);
                if (out == nullptr)
                    continue;
                GST_BUFFER_PTS(out) = pts_ns;
                GST_BUFFER_DURATION(out) = dur_ns;
                pts_ns += dur_ns;
                const GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(appsrc), out);
                if (fr != GST_FLOW_OK && fr != GST_FLOW_FLUSHING)
                {
                    events.push_log(std::format("补帧推送失败: flow={}", static_cast<int>(fr)));
                    peer_gone.store(true, std::memory_order_release);
                    quit_loop();
                    break;
                }
            }
            if (last_buf != nullptr)
                gst_buffer_unref(last_buf);
            {
                std::lock_guard<std::mutex> lock(raw_mu);
                if (latest_raw_sample != nullptr)
                {
                    gst_sample_unref(latest_raw_sample);
                    latest_raw_sample = nullptr;
                }
            }
        }

        static auto on_sample(GstAppSink *sink, gpointer user_data) -> GstFlowReturn
        {
            thread_local bool tuned = false;
            if (!tuned)
            {
                tuned = true;
                (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
                (void)::setpriority(PRIO_PROCESS, 0, -10);
            }
            auto *self = static_cast<Impl *>(user_data);
            if (self->stopping.load(std::memory_order_acquire)
                || self->peer_gone.load(std::memory_order_acquire))
            {
                return GST_FLOW_EOS;
            }

            GstSample *sample = gst_app_sink_pull_sample(sink);
            if (sample == nullptr)
                return GST_FLOW_OK;

            if (self->wait_first_src)
            {
                if (self->src_frames.load(std::memory_order_relaxed) == 0
                    && self->pre_src_dropped < 30)
                {
                    ++self->pre_src_dropped;
                    gst_sample_unref(sample);
                    return GST_FLOW_OK;
                }
                self->wait_first_src = false;
                if (self->pre_src_dropped > 0 && !self->jpeg)
                {
                    self->keyframe_gate.store(true, std::memory_order_relaxed);
                    self->first_src_idr_requested = true;
                }
            }

            GstBuffer *buffer = gst_sample_get_buffer(sample);
            GstMapInfo info{};
            if (buffer != nullptr && gst_buffer_map(buffer, &info, GST_MAP_READ))
            {
                const auto *ptr = static_cast<const std::uint8_t *>(info.data);
                const auto len = static_cast<std::size_t>(info.size);
                const bool is_idr = !self->jpeg && contains_idr(ptr, len, self->hevc, self->av1);
                if (self->first_src_idr_requested)
                {
                    self->first_src_idr_requested = false;
                    if (!is_idr)
                        self->request_key_unit();
                }
                const bool ok = self->emit_frame(ptr, len, is_idr);
                gst_buffer_unmap(buffer, &info);
                if (!ok)
                {
                    gst_sample_unref(sample);
                    return GST_FLOW_EOS;
                }
            }
            gst_sample_unref(sample);
            return GST_FLOW_OK;
        }

        static auto on_bus_sync(GstBus * /*bus*/, GstMessage *msg, gpointer user_data)
            -> GstBusSyncReply
        {
            auto *self = static_cast<Impl *>(user_data);
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR)
            {
                GError *err = nullptr;
                gchar *dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                self->events.push_log(std::string("管线错误: ")
                                      + (err != nullptr ? err->message : "unknown"));
                if (dbg != nullptr)
                    self->events.push_log(std::string("  debug: ") + dbg);
                g_clear_error(&err);
                g_free(dbg);
                self->peer_gone.store(true, std::memory_order_release);
                self->quit_loop();
                gst_message_unref(msg);
                return GST_BUS_DROP;
            }
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
            {
                self->events.push_log("视频流结束 (EOS)");
                self->peer_gone.store(true, std::memory_order_release);
                self->quit_loop();
                gst_message_unref(msg);
                return GST_BUS_DROP;
            }
            gst_message_unref(msg);
            return GST_BUS_DROP;
        }

        static auto on_keepalive_tick(gpointer user_data) -> gboolean
        {
            auto *self = static_cast<Impl *>(user_data);
            if (self->idle_threshold_us <= 0)
                return G_SOURCE_CONTINUE;
            if (self->stopping.load(std::memory_order_acquire)
                || self->peer_gone.load(std::memory_order_acquire))
            {
                return G_SOURCE_REMOVE;
            }

            const gint64 now_us = g_get_monotonic_time();
            std::vector<std::uint8_t> idr;
            {
                std::lock_guard<std::mutex> lock(self->idr_mu);
                if (self->last_send_us == 0 || now_us - self->last_send_us < self->idle_threshold_us
                    || self->last_idr.empty())
                {
                    return G_SOURCE_CONTINUE;
                }
                idr = self->last_idr;
            }

            const auto wr =
                self->sender.write(std::span<const std::uint8_t>(idr.data(), idr.size()));
            if (wr == FrameSender::WriteResult::failed)
            {
                self->peer_gone.store(true, std::memory_order_release);
                self->quit_loop();
                return G_SOURCE_REMOVE;
            }
            if (wr == FrameSender::WriteResult::dropped)
                return G_SOURCE_CONTINUE;

            self->stats.mark_keepalive();
            {
                std::lock_guard<std::mutex> lock(self->idr_mu);
                self->last_send_us = now_us;
            }
            if (!self->jpeg)
            {
                self->keyframe_gate.store(true, std::memory_order_relaxed);
                self->request_key_unit();
            }
            return G_SOURCE_CONTINUE;
        }

        static auto on_stats_tick(gpointer user_data) -> gboolean
        {
            auto *self = static_cast<Impl *>(user_data);
            if (self->stopping.load(std::memory_order_acquire))
                return G_SOURCE_REMOVE;
            self->stats.mark_stall(self->sender.take_waits(), self->sender.take_stall_us(),
                                   self->sender.take_peak_us());
            if (auto st = self->stats.tick(self->src_frames.load(std::memory_order_relaxed));
                st.has_value())
            {
                self->events.push_stats(*st);
            }
            return G_SOURCE_CONTINUE;
        }

        void watchdog_loop() noexcept
        {
            const int fd = sender.tcp_fd();
            if (fd < 0)
                return;
            while (!stopping.load(std::memory_order_acquire)
                   && !peer_gone.load(std::memory_order_acquire))
            {
                struct pollfd pfds[2]{};
                pfds[0].fd = fd;
                pfds[0].events = POLLIN | POLLRDHUP;
                pfds[1].fd = wd_wake_fd;
                pfds[1].events = POLLIN;
                const int pr = ::poll(pfds, wd_wake_fd >= 0 ? 2 : 1, -1);
                if (pr < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (wd_wake_fd >= 0 && (pfds[1].revents & POLLIN) != 0)
                    break;
                if ((pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL | POLLRDHUP)) != 0)
                {
                    char buf[64];
                    const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_PEEK);
                    if (n <= 0)
                    {
                        events.push_log(std::format("对端已关闭（看门狗检测，revents=0x{:x}）",
                                                    static_cast<unsigned>(pfds[0].revents)));
                        peer_gone.store(true, std::memory_order_release);
                        quit_loop();
                        break;
                    }
                }
            }
        }

        void notify_init(std::string err)
        {
            {
                std::lock_guard<std::mutex> lock(init_mu);
                init_error = std::move(err);
                init_done = true;
            }
            init_cv.notify_all();
        }

        void run_pipeline(bool has_tunnel)
        {
            struct RunnerDoneGuard
            {
                Impl *self;
                ~RunnerDoneGuard()
                {
                    {
                        std::lock_guard<std::mutex> lock(self->runner_mu);
                        self->runner_done = true;
                    }
                    self->runner_cv.notify_all();
                }
            } runner_done_guard{this};
            ensure_gst_initialized();

            GMainContext *ctx = g_main_context_new();
            g_main_context_push_thread_default(ctx);
            GMainLoop *loop = g_main_loop_new(ctx, FALSE);

            const bool paced_cuda = should_use_cuda(opt);
            events.push_log(
                std::string("合成路径 = ")
                + (!opt.compositor ?
                       "无（不合成）" :
                       (opt.cpu_compositor ?
                            "CPU videoconvert" :
                            (paced_cuda ?
                                 "CUDA cudaupload->cudaconvert + 固定帧率补帧节拍" :
                                 (gl_mixer_available() ? "GPU glcolorconvert" :
                                                         "CPU videoconvert（GL 元素不可用）")))));

            GstHandle<GstElement> capture_pipe;
            GstHandle<GstElement> srcsink;
            GstHandle<GstBus> cap_bus;
            if (paced_cuda)
            {
                const std::string cap_str = build_cuda_capture_desc(opt);
                events.push_log("pipeline(capture) = " + cap_str);
                GError *cap_err = nullptr;
                capture_pipe.reset(gst_parse_launch(cap_str.c_str(), &cap_err));
                if (!capture_pipe)
                {
                    const std::string msg = std::string("GStreamer 采集管线构建失败: ")
                                          + (cap_err != nullptr ? cap_err->message : "unknown");
                    g_clear_error(&cap_err);
                    g_main_loop_unref(loop);
                    g_main_context_pop_thread_default(ctx);
                    g_main_context_unref(ctx);
                    events.close();
                    notify_init(msg);
                    return;
                }
                srcsink.reset(gst_bin_get_by_name(GST_BIN(capture_pipe.get()), "srcsink"));
                if (!srcsink)
                {
                    (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                    capture_pipe.reset();
                    g_main_loop_unref(loop);
                    g_main_context_pop_thread_default(ctx);
                    g_main_context_unref(ctx);
                    events.close();
                    notify_init("找不到名为 srcsink 的采集 appsink");
                    return;
                }
            }

            const std::string pipeline_str =
                paced_cuda ? build_cuda_encode_desc(opt) : build_pipeline_desc(opt);
            events.push_log("pipeline = " + pipeline_str);

            GError *error = nullptr;
            GstHandle<GstElement> pipeline{gst_parse_launch(pipeline_str.c_str(), &error)};
            if (!pipeline)
            {
                const std::string msg = std::string("GStreamer 管线构建失败: ")
                                      + (error != nullptr ? error->message : "unknown");
                g_clear_error(&error);
                if (srcsink)
                    g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
                srcsink.reset();
                if (capture_pipe)
                {
                    (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                    capture_pipe.reset();
                }
                g_main_loop_unref(loop);
                g_main_context_pop_thread_default(ctx);
                g_main_context_unref(ctx);
                events.close();
                notify_init(msg);
                return;
            }

            GstHandle<GstElement> sink{gst_bin_get_by_name(GST_BIN(pipeline.get()), "sink")};
            if (!sink)
            {
                if (srcsink)
                    g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
                srcsink.reset();
                if (capture_pipe)
                {
                    (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                    capture_pipe.reset();
                }
                if (pipeline)
                    (void)gst_element_set_state(pipeline.get(), GST_STATE_NULL);
                g_main_loop_unref(loop);
                g_main_context_pop_thread_default(ctx);
                g_main_context_unref(ctx);
                events.close();
                notify_init("找不到名为 sink 的 appsink");
                return;
            }

            bool has_srcprobe = false;
            {
                GstElement *probe_owner = paced_cuda ? capture_pipe.get() : pipeline.get();
                GstHandle<GstElement> conv{
                    gst_bin_get_by_name(GST_BIN(probe_owner), "srcprobe")};
                if (conv)
                {
                    GstPad *pad = gst_element_get_static_pad(conv.get(), "sink");
                    if (pad != nullptr)
                    {
                        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, on_src_probe, this,
                                          nullptr);
                        gst_object_unref(pad);
                        has_srcprobe = true;
                    }
                }
            }
            wait_first_src = has_srcprobe;

            // 查找管线内的编码器元素（供热更码率/画质与 force-key-unit 使用）
            {
                GstIterator *it = gst_bin_iterate_recurse(GST_BIN(pipeline.get()));
                GValue item = G_VALUE_INIT;
                bool found = false;
                while (it != nullptr && gst_iterator_next(it, &item) == GST_ITERATOR_OK)
                {
                    GstElement *el = GST_ELEMENT(g_value_get_object(&item));
                    if (el != nullptr)
                    {
                        GstElementFactory *fac = gst_element_get_factory(el);
                        const gchar *klass =
                            fac != nullptr ? gst_element_factory_get_klass(fac) : nullptr;
                        gchar *name = gst_element_get_name(el);  // 需调用方 g_free
                        const bool is_encoder =
                            (klass != nullptr && std::strstr(klass, "Encoder") != nullptr)
                            || (name != nullptr
                                && (g_str_has_prefix(name, "nvav1enc")
                                    || g_str_has_prefix(name, "svtav1enc")
                                    || g_str_has_prefix(name, "nvh264enc")
                                    || g_str_has_prefix(name, "nvh265enc")
                                    || g_str_has_prefix(name, "nvhevcenc")
                                    || g_str_has_prefix(name, "vah264enc")
                                    || g_str_has_prefix(name, "vah265enc")
                                    || g_str_has_prefix(name, "vah264lpenc")
                                    || g_str_has_prefix(name, "vah265lpenc")
                                    || g_str_has_prefix(name, "vaapih264enc")
                                    || g_str_has_prefix(name, "vaapih265enc")
                                    || g_str_has_prefix(name, "x264enc")
                                    || g_str_has_prefix(name, "x265enc")
                                    || g_str_has_prefix(name, "jpegenc")
                                    || g_str_has_prefix(name, "vajpegenc")
                                    || g_str_has_prefix(name, "openh264enc")));
                        if (is_encoder)
                        {
                            {
                                std::lock_guard<std::mutex> lock(ctrl_mu);
                                encoder = el;
                            }
                            found = true;
                            events.push_log(std::format("编码器 = {} ({})",
                                                        name != nullptr ? name : "?",
                                                        klass != nullptr ? klass : "?"));
                        }
                        g_free(name);
                    }
                    g_value_unset(&item);
                    if (found)
                        break;
                }
                if (it != nullptr)
                    gst_iterator_free(it);
                if (!found)
                    events.push_log("未识别到视频编码器，保活/热更可能不可用");
            }

            {
                std::lock_guard<std::mutex> lock(loop_mu);
                main_ctx = ctx;
                main_loop = loop;
            }

            GstHandle<GstElement> appsrc;
            if (paced_cuda)
            {
                appsrc.reset(gst_bin_get_by_name(GST_BIN(pipeline.get()), "framesrc"));
                if (!appsrc)
                {
                    (void)gst_element_set_state(pipeline.get(), GST_STATE_NULL);
                    if (srcsink)
                        g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
                    srcsink.reset();
                    if (capture_pipe)
                    {
                        (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                        capture_pipe.reset();
                    }
                    sink.reset();
                    pipeline.reset();
                    g_main_loop_unref(loop);
                    g_main_context_pop_thread_default(ctx);
                    g_main_context_unref(ctx);
                    events.close();
                    notify_init("找不到名为 framesrc 的 appsrc");
                    return;
                }
            }

            sender.set_on_peer_gone([this] {
                peer_gone.store(true, std::memory_order_release);
                quit_loop();
            });
            sender.set_input_paced(paced_cuda);
            sender.start();

            g_object_set(sink.get(), "emit-signals", TRUE, nullptr);
            const gulong sig_id =
                g_signal_connect(sink.get(), "new-sample", G_CALLBACK(on_sample), this);

            GstHandle<GstBus> bus{gst_element_get_bus(pipeline.get())};
            gst_bus_set_sync_handler(bus.get(), on_bus_sync, this, nullptr);

            gulong cap_sig_id = 0;
            if (paced_cuda)
            {
                cap_bus.reset(gst_element_get_bus(capture_pipe.get()));
                gst_bus_set_sync_handler(cap_bus.get(), on_bus_sync, this, nullptr);
                g_object_set(srcsink.get(), "emit-signals", TRUE, nullptr);
                cap_sig_id = g_signal_connect(srcsink.get(), "new-sample",
                                             G_CALLBACK(on_capture_sample), this);
                if (gst_element_set_state(capture_pipe.get(), GST_STATE_PLAYING)
                    == GST_STATE_CHANGE_FAILURE)
                {
                    g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
                    gst_bus_set_sync_handler(cap_bus.get(), nullptr, nullptr, nullptr);
                    g_signal_handler_disconnect(sink.get(), sig_id);
                    g_object_set(sink.get(), "emit-signals", FALSE, nullptr);
                    gst_bus_set_sync_handler(bus.get(), nullptr, nullptr, nullptr);
                    {
                        std::lock_guard<std::mutex> lock(ctrl_mu);
                        encoder = nullptr;
                    }
                    sender.stop();
                    {
                        std::lock_guard<std::mutex> lock(loop_mu);
                        main_loop = nullptr;
                        main_ctx = nullptr;
                    }
                    (void)gst_element_set_state(pipeline.get(), GST_STATE_NULL);
                    (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                    appsrc.reset();
                    sink.reset();
                    bus.reset();
                    srcsink.reset();
                    cap_bus.reset();
                    pipeline.reset();
                    capture_pipe.reset();
                    g_main_loop_unref(loop);
                    g_main_context_pop_thread_default(ctx);
                    g_main_context_unref(ctx);
                    events.close();
                    notify_init("GStreamer 采集管线无法进入 PLAYING 状态");
                    return;
                }
            }

            if (gst_element_set_state(pipeline.get(), GST_STATE_PLAYING)
                == GST_STATE_CHANGE_FAILURE)
            {
                g_signal_handler_disconnect(sink.get(), sig_id);
                g_object_set(sink.get(), "emit-signals", FALSE, nullptr);
                gst_bus_set_sync_handler(bus.get(), nullptr, nullptr, nullptr);
                if (paced_cuda)
                {
                    g_signal_handler_disconnect(srcsink.get(), cap_sig_id);
                    g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
                    gst_bus_set_sync_handler(cap_bus.get(), nullptr, nullptr, nullptr);
                    (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                    srcsink.reset();
                    cap_bus.reset();
                    capture_pipe.reset();
                }
                {
                    std::lock_guard<std::mutex> lock(ctrl_mu);
                    encoder = nullptr;
                }
                sender.stop();
                {
                    std::lock_guard<std::mutex> lock(loop_mu);
                    main_loop = nullptr;
                    main_ctx = nullptr;
                }
                (void)gst_element_set_state(pipeline.get(), GST_STATE_NULL);
                appsrc.reset();
                g_main_loop_unref(loop);
                g_main_context_pop_thread_default(ctx);
                g_main_context_unref(ctx);
                events.close();
                notify_init("GStreamer 管线无法进入 PLAYING 状态");
                return;
            }

            if (paced_cuda)
            {
                pacer_thread = std::thread([this, src = appsrc.get()] { pacer_loop(src); });
            }

            GSource *ka_src = g_timeout_source_new(500);
            g_source_set_callback(ka_src, on_keepalive_tick, this, nullptr);
            g_source_attach(ka_src, ctx);

            GSource *st_src = g_timeout_source_new(1000);
            g_source_set_callback(st_src, on_stats_tick, this, nullptr);
            g_source_attach(st_src, ctx);

            stats.set_banner(std::format("inproc {}x{} @{}fps {}", opt.width, opt.height, opt.fps,
                                         opt.encoder.empty() ? "x264enc" : opt.encoder));
            events.push_log(std::format("视频管线已启动 ({}fps, {}x{}{})", opt.fps, opt.width,
                                        opt.height, mixer_tag(opt)));
            if (opt.notice_mask != 0)
                sender.write_control(proto::kControlSubtypeNotice, opt.notice_mask);

            // 仅 TCP 直连模式启对端挂断看门狗；UDP 模式由 RudpTunnel 负责对端保活与断线感知。
            if (!has_tunnel && sender.tcp_fd() >= 0)
                watchdog_thread = std::thread([this] { watchdog_loop(); });

            running.store(true, std::memory_order_release);
            notify_init({});

            if (!stopping.load(std::memory_order_acquire)
                && !peer_gone.load(std::memory_order_acquire))
            {
                g_main_loop_run(loop);
            }

            // ── 安全收尾（进程内绝不可调用 _exit）────────────────────────────────
            stopping.store(true, std::memory_order_release);
            running.store(false, std::memory_order_release);

            // 0) 停补帧节拍线程：先唤醒，再等它退出（它会 unref 自持的缓存帧）。
            pacer_cv.notify_all();
            if (pacer_thread.joinable())
                pacer_thread.join();

            // 1) 先断掉 appsink 信号与控制引用，阻止新帧/新控制指令进入管线
            if (paced_cuda && srcsink && cap_sig_id != 0)
            {
                g_signal_handler_disconnect(srcsink.get(), cap_sig_id);
                g_object_set(srcsink.get(), "emit-signals", FALSE, nullptr);
            }
            g_signal_handler_disconnect(sink.get(), sig_id);
            g_object_set(sink.get(), "emit-signals", FALSE, nullptr);
            {
                std::lock_guard<std::mutex> lock(ctrl_mu);
                encoder = nullptr;
            }

            // 2) 停发送线程与看门狗（均由 eventfd / atomic::notify 毫秒级唤醒）
            sender.stop();
            if (wd_wake_fd >= 0)
            {
                const std::uint64_t one = 1;
                (void)::write(wd_wake_fd, &one, sizeof(one));
            }
            if (watchdog_thread.joinable())
                watchdog_thread.join();

            // 3) 拆除 GLib 事件源与总线同步处理器并置管线为 NULL
            g_source_destroy(ka_src);
            g_source_unref(ka_src);
            g_source_destroy(st_src);
            g_source_unref(st_src);
            gst_bus_set_sync_handler(bus.get(), nullptr, nullptr, nullptr);
            if (paced_cuda && cap_bus)
            {
                gst_bus_set_sync_handler(cap_bus.get(), nullptr, nullptr, nullptr);
                (void)gst_element_set_state(capture_pipe.get(), GST_STATE_NULL);
                srcsink.reset();
                cap_bus.reset();
                capture_pipe.reset();
            }

            (void)gst_element_set_state(pipeline.get(), GST_STATE_NULL);
            appsrc.reset();
            sink.reset();
            bus.reset();
            pipeline.reset();

            {
                std::lock_guard<std::mutex> lock(loop_mu);
                main_loop = nullptr;
                main_ctx = nullptr;
            }
            g_main_loop_unref(loop);
            g_main_context_pop_thread_default(ctx);
            g_main_context_unref(ctx);
            events.close();
        }

        void stop() noexcept
        {
            stopping.store(true, std::memory_order_release);
            pacer_cv.notify_all();
            if (wd_wake_fd >= 0)
            {
                const std::uint64_t one = 1;
                (void)::write(wd_wake_fd, &one, sizeof(one));
            }
            quit_loop();
            // 先关闭事件队列：即使管线线程卡在 GStreamer 内部，统计线程也能立刻退出。
            events.close();
            {
                std::unique_lock<std::mutex> lock(runner_mu);
                if (runner_thread.joinable())
                {
                    if (runner_thread.get_id() == std::this_thread::get_id())
                    {
                        // 泄漏兜底路径下由管线线程自己析构 Impl，不能 join 自己。
                        runner_thread.detach();
                    }
                    else
                    {
                        // 2s 上限：正常管线收尾只需几十~几百毫秒；同时保证
                        // 整条会话收尾落在 ServerCore 驱逐等待窗口（3.5s）内。
                        const bool done = runner_cv.wait_for(
                            lock, std::chrono::seconds(2), [this] { return runner_done; });
                        if (done)
                        {
                            std::thread t = std::move(runner_thread);
                            lock.unlock();
                            t.join();
                        }
                        else
                        {
                            // 线程卡死在 GStreamer 内部：放弃 join（Impl 由线程 lambda 的
                            // shared_ptr 保活），绝不让会话锁被永久占用。
                            runner_thread.detach();
                        }
                    }
                }
            }
        }
    };

    GstStreamPipeline::GstStreamPipeline(std::shared_ptr<Impl> impl) noexcept
        : impl_(std::move(impl))
    {
    }

    GstStreamPipeline::~GstStreamPipeline()
    {
        stop();
    }

    auto GstStreamPipeline::start(const StreamSpec &spec)
        -> Result<std::unique_ptr<GstStreamPipeline>>
    {
        if (spec.udp_tunnel == nullptr && spec.socket_fd < 0)
            return pse::err(io_error("StreamSpec 既无 UDP 隧道也无有效 TCP socket_fd"));
        if (spec.node_id <= 0 || spec.width <= 0 || spec.height <= 0 || spec.fps <= 0)
            return pse::err(io_error("StreamSpec 视频参数无效（node_id/width/height/fps）"));

        // 默认零拷贝（always-copy=false）；显式 TETHRLINK_ZERO_COPY=0 可关闭，
        // 显式 =1 时锁定零拷贝且不做拷贝回退。
        const char *zc_env = std::getenv("TETHRLINK_ZERO_COPY");
        bool zero_copy = !(zc_env != nullptr && std::strcmp(zc_env, "0") == 0);
        const bool allow_copy_fallback = !(zc_env != nullptr && std::strcmp(zc_env, "1") == 0);

        for (int attempt = 0; attempt < 2; ++attempt)
        {
            int tcp_dup = -1;
            if (spec.udp_tunnel == nullptr)
            {
                tcp_dup = ::dup(spec.socket_fd);
                if (tcp_dup < 0)
                    return pse::err(
                        io_error("dup(socket_fd) 失败：" + std::string(std::strerror(errno))));
                (void)::fcntl(tcp_dup, F_SETFD, FD_CLOEXEC);
            }

            PipelineOptions opt{};
            opt.node_id = spec.node_id;
            opt.width = spec.width;
            opt.height = spec.height;
            opt.fps = spec.fps;
            opt.mirror = spec.mirror;
            opt.encoder = spec.encoder_fragment;
            opt.pixfmt = spec.pixel_format.empty() ? "nv12" : spec.pixel_format;
            opt.notice_mask = spec.notice_mask;
            opt.zero_copy = zero_copy;

            if (const char *comp = std::getenv("TETHRLINK_COMPOSITOR");
                comp != nullptr && std::strcmp(comp, "0") == 0)
            {
                opt.compositor = false;
            }
            if (const char *cpu_comp = std::getenv("TETHRLINK_CPU_COMPOSITOR");
                cpu_comp != nullptr && std::strcmp(cpu_comp, "1") == 0)
            {
                opt.cpu_compositor = true;
            }

            auto impl = std::make_shared<Impl>(std::move(opt), spec.keys, spec.udp_tunnel, tcp_dup);
            const bool has_tunnel = (spec.udp_tunnel != nullptr);
            {
                std::lock_guard<std::mutex> lock(impl->runner_mu);
                impl->runner_thread =
                    std::thread([p = impl, has_tunnel] { p->run_pipeline(has_tunnel); });
            }

            std::string init_err;
            {
                std::unique_lock<std::mutex> lock(impl->init_mu);
                impl->init_cv.wait(lock, [&impl] { return impl->init_done; });
                init_err = impl->init_error;
            }
            if (init_err.empty())
            {
                return pse::ok(
                    std::unique_ptr<GstStreamPipeline>(new GstStreamPipeline(std::move(impl))));
            }

            impl->stop();
            impl.reset();
            if (zero_copy && allow_copy_fallback)
            {
                // 下游（例如 CPU compositor / videoconvert）不接受 DMA-BUF 时协商会失败：
                // 自动退回 always-copy=true，保证默认零拷贝不会让整条管线起不来。
                zero_copy = false;
                continue;
            }
            return pse::err(io_error(init_err));
        }
        return pse::err(io_error("视频管线启动失败"));
    }

    void GstStreamPipeline::stop() noexcept
    {
        if (impl_)
            impl_->stop();
    }

    auto GstStreamPipeline::alive() const noexcept -> bool
    {
        if (!impl_)
            return false;
        return impl_->running.load(std::memory_order_acquire)
            && !impl_->peer_gone.load(std::memory_order_acquire)
            && !impl_->stopping.load(std::memory_order_acquire);
    }

    auto GstStreamPipeline::set_bitrate(int kbps) -> bool
    {
        if (!impl_ || kbps <= 0 || kbps > 200000 || impl_->jpeg)
            return false;
        GstElement *enc = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl_->ctrl_mu);
            if (impl_->encoder != nullptr && !impl_->stopping.load(std::memory_order_acquire))
                enc = GST_ELEMENT(gst_object_ref(impl_->encoder));
        }
        if (enc == nullptr)
            return false;

        GParamSpec *ps = g_object_class_find_property(G_OBJECT_GET_CLASS(enc), "target-bitrate");
        const guint max_kbps = static_cast<guint>(std::max(kbps + 500, kbps * 130 / 100));
        if (ps != nullptr && impl_->av1)
        {
            g_object_set(G_OBJECT(enc), "target-bitrate", static_cast<guint>(kbps), "max-bitrate",
                         max_kbps, nullptr);
        }
        else
        {
            g_object_set(G_OBJECT(enc), "bitrate", static_cast<guint>(kbps), nullptr);
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(enc), "max-bitrate") != nullptr)
                g_object_set(G_OBJECT(enc), "max-bitrate", max_kbps, nullptr);
        }
        // 动态调码率时同步缩/放 VBV，且保底 1200 kbit（≥150KB）：
        // 避免低码率（2500 kbps）时把 VBV 压成 40KB，导致每次 IDR 都被量化到 QP50 花屏。
        if (GParamSpec *vbv = g_object_class_find_property(G_OBJECT_GET_CLASS(enc), "vbv-buffer-size");
            vbv != nullptr && impl_->opt.fps > 0)
        {
            const guint vbv_kbits =
                static_cast<guint>(std::max(1200, kbps * 12 / std::max(1, impl_->opt.fps)));
            g_object_set(G_OBJECT(enc), "vbv-buffer-size", vbv_kbits, nullptr);
        }
        gst_object_unref(enc);
        return true;
    }

    auto GstStreamPipeline::set_quality(int quality) -> bool
    {
        if (!impl_ || quality < 0 || quality > 100)
            return false;
        GstElement *enc = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl_->ctrl_mu);
            if (impl_->encoder != nullptr && !impl_->stopping.load(std::memory_order_acquire))
                enc = GST_ELEMENT(gst_object_ref(impl_->encoder));
        }
        if (enc == nullptr)
            return false;
        g_object_set(G_OBJECT(enc), "quality", static_cast<guint>(quality), nullptr);
        gst_object_unref(enc);
        return true;
    }

    auto GstStreamPipeline::request_keyframe() -> bool
    {
        if (!impl_ || !alive())
            return false;
        if (impl_->jpeg)
            return true;
        impl_->request_key_unit();
        return true;
    }

    auto GstStreamPipeline::set_privacy(bool on) -> bool
    {
        if (!impl_ || !alive())
            return false;
        return impl_->sender.write_control(kControlSubtypePrivacy, on ? 1 : 0);
    }

    auto GstStreamPipeline::set_input_allowed(bool on) -> bool
    {
        if (!impl_ || !alive())
            return false;
        return impl_->sender.write_control(kControlSubtypeInput, on ? 1 : 0);
    }

    auto GstStreamPipeline::next_event(StreamEvent &out) -> bool
    {
        if (!impl_)
            return false;
        return impl_->events.pop(out);
    }

    void GstStreamPipeline::cancel_events() noexcept
    {
        if (impl_)
            impl_->events.close();
    }

}  // namespace tethrlink::stream
