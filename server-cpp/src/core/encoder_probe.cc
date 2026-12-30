#include "core/encoder_probe.hh"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <print>
#include <thread>
#include <vector>

extern char **environ;

namespace tethrlink::probe
{
    namespace
    {

        /**
 * 子进程只写 /dev/null。任何输出我们都不关心 —— 这个调用的语义是
 * "退出码是否为 0"，不是"打印了什么"。之前用管道读 stdout 判断，
 * 结果 gst-inspect 在某些插件上的输出格式变化就把判断带偏了。
 *
 * 用 posix_spawnp + waitpid，**不用 fork + freopen + execvp**：
 * fork 之后只能调用 async-signal-safe 的函数，而 freopen 要拿 libc 的
 * stdio 锁 —— 本函数在多线程的 client 线程里被调用（握手阶段探测编码器），
 * 一旦别的线程正持有该锁，子进程就会永久卡死在 freopen 上，整条会话线程
 * 停在"客户端指定编码"之后再无下文（实测复现过）。posix_spawnp 由 libc
 * 用 spawn/CLONE_VFORK 实现，文件重定向走 file_actions，全程不碰 stdio。
 */
        auto run_quiet(const std::vector<std::string> &argv, int timeout_s = 6) -> bool
        {
            if (argv.empty() || argv[0].empty())
                return false;
            std::vector<char *> args;
            args.reserve(argv.size() + 1);
            for (const auto &a : argv)
                args.push_back(const_cast<char *>(a.c_str()));
            args.push_back(nullptr);

            posix_spawn_file_actions_t acts;
            posix_spawn_file_actions_init(&acts);
            posix_spawn_file_actions_addopen(&acts, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_addopen(&acts, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&acts, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

            pid_t pid = -1;
            const int rc = ::posix_spawnp(&pid, args[0], &acts, nullptr, args.data(), environ);
            posix_spawn_file_actions_destroy(&acts);
            if (rc != 0)
                return false;  // spawn 失败按"不可用"处理，失败方向朝保守

            // 有界等待：GPU 编码器/驱动卡死时子进程可能永不退出，这里绝不能让
            // 握手线程或设置界面无限等待（曾出现 svtav1enc 永久阻塞）。
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
            int status = 0;
            for (;;)
            {
                const pid_t r = ::waitpid(pid, &status, WNOHANG);
                if (r == pid)
                    break;
                if (r < 0 && errno != EINTR)
                    return false;
                if (r == 0 && std::chrono::steady_clock::now() >= deadline)
                {
                    ::kill(pid, SIGKILL);
                    (void)::waitpid(pid, &status, 0);
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }

        /** 同一元素验证结果（含失败）在进程内只算一次。 */
        template <typename Fn>
        auto cached_check(const std::string &key, Fn &&fn) -> bool
        {
            static std::mutex mu;
            static std::map<std::string, bool> cache;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (const auto it = cache.find(key); it != cache.end())
                    return it->second;
            }
            const bool ok = fn();
            std::lock_guard<std::mutex> lock(mu);
            cache[key] = ok;
            return ok;
        }

        /** VA-API HEVC 实跑验证：只用 gst-inspect 存在不够，属性/驱动不兼容时
         *  管线会建不出来（画面全黑）或 GPU 挂起。 */
        auto va_h265_runs() -> bool
        {
            return cached_check("va_h265_runs", [] {
                return run_quiet({"gst-launch-1.0", "-q",
                                  "videotestsrc", "num-buffers=2", "!",
                                  "video/x-raw,format=NV12,width=320,height=240,framerate=30/1",
                                  "!", "vah265enc", "bitrate=2000", "key-int-max=30",
                                  "rate-control=cbr", "target-usage=7", "!", "h265parse",
                                  "!", "fakesink", "sync=false"},
                                   8);
            });
        }

        /** VA-API JPEG 实跑验证，失败时回退软件 jpegenc。 */
        auto va_jpeg_runs() -> bool
        {
            return cached_check("va_jpeg_runs", [] {
                return run_quiet({"gst-launch-1.0", "-q",
                                  "videotestsrc", "num-buffers=2", "!",
                                  "video/x-raw,format=NV12,width=320,height=240,framerate=30/1",
                                  "!", "vajpegenc", "quality=80", "!", "fakesink",
                                  "sync=false"},
                                   8);
            });
        }

        /**
 * VA-API 元素存在还不够：没有渲染节点时一建管线就失败。
 * 漏掉这条的后果是"配置有效、日志干净、画面全黑"。
 */
        auto render_node_present() -> bool
        {
            return ::access("/dev/dri/renderD128", F_OK) == 0;
        }

    }  // namespace

    auto element_available(const std::string &element) -> bool
    {
        static std::mutex mu;
        static std::map<std::string, bool> cache;

        {
            std::lock_guard<std::mutex> lock(mu);
            if (const auto it = cache.find(element); it != cache.end())
                return it->second;
        }

        const bool ok = run_quiet({"gst-inspect-1.0", element});

        std::lock_guard<std::mutex> lock(mu);
        cache[element] = ok;
        return ok;
    }

    auto hevc_encoder_element() -> std::optional<std::string>
    {
        /** 顺序有意义：NVIDIA 硬编优先。 */
        static constexpr const char *kCandidates[] = {"nvh265enc", "vah265enc"};

        for (const char *el : kCandidates)
        {
            if (!element_available(el))
                continue;
            // VA-API 的额外条件：必须真有渲染节点，并且实跑 2 帧验证通过
            // （属性/驱动不兼容时只查元素存在会把会话带进黑屏/GPU 卡死）。
            if (std::string(el).starts_with("vah"))
            {
                if (!render_node_present() || !va_h265_runs())
                    continue;
            }
            return std::string(el);
        }
        return std::nullopt;
    }

    auto hevc_encoder_available() -> bool
    {
        return hevc_encoder_element().has_value();
    }

    auto jpeg_encoder_element() -> std::optional<std::string>
    {
        /**
     * 顺序有意义：VA-API 硬编优先（同尺寸下比软件 jpegenc 快一个数量级），
     * 软件 jpegenc 兜底（任何装了 gst-plugins-good 的机器都有）。
     */
        static constexpr const char *kCandidates[] = {"vajpegenc", "jpegenc"};

        for (const char *el : kCandidates)
        {
            if (!element_available(el))
                continue;
            // VA-API 的额外条件：必须真有渲染节点并实跑验证通过。
            if (std::string(el).starts_with("va") && (!render_node_present() || !va_jpeg_runs()))
                continue;
            return std::string(el);
        }
        return std::nullopt;
    }

    auto jpeg_encoder_available() -> bool
    {
        return jpeg_encoder_element().has_value();
    }

    auto av1_encoder_element() -> std::optional<std::string>
    {
        /**
     * AV1 编码器：只允许 nvav1enc（RTX 40 系起有 NVENC AV1）。
     *
     * 不再把 svtav1enc 作为兜底：实测 svtav1enc 4.3 在本机低延迟实时参数下
     * 首帧就卡死在 svt_av1_enc_get_packet（画面全黑），收尾 set_state(NULL)
     * 又被它阻塞导致会话锁永久占用。宁可回退 H.264，也不接这条故障路径。
     */
        static constexpr const char *kCandidates[] = {"nvav1enc"};

        for (const char *el : kCandidates)
        {
            if (!element_available(el))
                continue;
            return std::string(el);
        }
        return std::nullopt;
    }

    auto av1_encoder_available() -> bool
    {
        return av1_encoder_element().has_value();
    }

    auto pixel_format_supported(PixelFormat fmt, const std::string &encoder_element) -> bool
    {
        if (fmt == PixelFormat::Nv12)
            return true;
        if (!encoder_element.starts_with("nv"))
            return false;
        if (fmt == PixelFormat::Y444 && encoder_element == "nvav1enc")
            return false;  // nvav1enc 仅暴露 Main profile（4:2:0），无 4:4:4 profile
        if (!element_available("glvideomixer") || !element_available("cudaupload")
            || !element_available("cudaconvert"))
        {
            return false;
        }

        const std::string key =
            encoder_element + ":" + std::to_string(static_cast<int>(fmt));
        static std::mutex mu;
        static std::map<std::string, bool> cache;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (const auto it = cache.find(key); it != cache.end())
                return it->second;
        }

        const std::string gl_fmt = (fmt == PixelFormat::Y444) ? "Y444" : "NV12";
        const std::string cu_fmt = (fmt == PixelFormat::Y444) ? "Y444" : "P010_10LE";

        // 用 1 帧无 force-live 的真实硬件管线做一次性实跑探测：能完整过完 GPU 转换+编码才算通过。
        const bool ok = run_quiet({"gst-launch-1.0", "-q",
                                   "videotestsrc", "num-buffers=1",
                                   "!", "video/x-raw,width=320,height=240,framerate=60/1,format=BGRx",
                                   "!", "glupload",
                                   "!", "glcolorconvert",
                                   "!", "glvideomixer",
                                   "!", "glcolorconvert",
                                   "!", "video/x-raw(memory:GLMemory),format=" + gl_fmt
                                            + ",width=320,height=240,framerate=60/1",
                                   "!", "cudaupload",
                                   "!", "cudaconvert",
                                   "!", "video/x-raw(memory:CUDAMemory),format=" + cu_fmt
                                            + ",width=320,height=240,framerate=60/1",
                                   "!", encoder_element, "zerolatency=true",
                                   "!", "fakesink"});

        std::lock_guard<std::mutex> lock(mu);
        cache[key] = ok;
        return ok;
    }

}  // namespace tethrlink::probe
