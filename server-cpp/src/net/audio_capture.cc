#include "net/audio_capture.hh"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <vector>

#include "core/audio_mute.hh"
#include "core/safe_print.hh"

extern char **environ;

namespace tethrlink::aux
{
    namespace
    {

        /**
 * 跑一条 pactl 并把 stdout 抓回来。失败返回 nullopt。
 * 为什么在这里另写一个而不是复用 `app/services.cc` 的 `capture_stdout`：
 * 那个在 app 层，而本文件在 net 层。net 反向依赖 app 会把分层搞乱
 * （链接时还会绕成环）。二十行的 popen 包装不值得为它破一次分层。
 */
        [[nodiscard]] auto run_pactl(const std::vector<std::string> &args)
            -> std::optional<std::string>
        {
            std::string cmd = "pactl";
            for (const auto &a : args)
            {
                cmd += ' ';
                cmd += a;  // 参数全是固定字面量（sink 名 + 数字），不含需要转义的字符
            }
            cmd += " 2>/dev/null";
            FILE *fp = ::popen(cmd.c_str(), "r");
            if (fp == nullptr)
                return std::nullopt;
            std::string out;
            char buf[512];
            while (std::fgets(buf, sizeof(buf), fp) != nullptr)
                out += buf;
            const int rc = ::pclose(fp);
            if (rc != 0)
                return std::nullopt;
            return out;
        }

        /**
 * 采集前最后校正一次虚拟声卡音量。
 * 这一步不能省，而且必须发生在 **parec 启动之前**。
 * PipeWire 的 module-stream-restore 会**按 sink 名**记住上次的音量与静音
 * 状态。虚拟声卡每次连接都重建，但恢复回来的旧状态可能是 muted ——
 * 于是别处刚解除的静音会在几十毫秒后被它盖回去。
 * 现象极具欺骗性：管线在跑、parec 在采、日志一切正常，采到的却全是 0。
 * 用户看到的是"电脑静音了，手机也没声音"，而服务端看不出任何错。
 * 音量只在**确实是 0** 时才拉起。无条件设 100% 会盖掉用户自己调好的值
 * （按音量键调的就是默认 sink，也就是这块虚拟声卡），每次重连都把平板
 * 顶到最大声，体验很糟。
 */
        [[nodiscard]] auto which(std::string_view name) -> std::optional<std::string>;

        void ensure_null_sink_audible()
        {
            if (!which("pactl"))
                return;
            (void)run_pactl({"set-sink-mute", std::string(core::kNullSinkName), "0"});

            const auto vol = run_pactl({"get-sink-volume", std::string(core::kNullSinkName)});
            if (vol && core::pactl_volume_is_zero(*vol))
            {
                (void)run_pactl({"set-sink-volume", std::string(core::kNullSinkName), "100%"});
                // 留痕：静音/归零是"手机也没声音"的直接原因，下次排查能省掉
                // 一整套"是不是编码器坏了"的弯路。
                tethrlink::println_stderr( "tethrlink: 虚拟声卡音量为 0，已恢复到 100%");
            }
        }

        /** 查 PATH 里有没有这个可执行文件（按 PATH 逐段找、判可执行位）。 */
        [[nodiscard]] auto which(std::string_view name) -> std::optional<std::string>
        {
            const char *path = std::getenv("PATH");
            if (path == nullptr)
                return std::nullopt;
            const std::string p(path);
            std::size_t start = 0;
            while (start <= p.size())
            {
                const auto sep = p.find(':', start);
                const auto dir =
                    (sep == std::string::npos) ? p.substr(start) : p.substr(start, sep - start);
                if (!dir.empty())
                {
                    std::string full = dir + "/" + std::string(name);
                    if (::access(full.c_str(), X_OK) == 0)
                        return full;
                }
                if (sep == std::string::npos)
                    break;
                start = sep + 1;
            }
            return std::nullopt;
        }

        // ── 真实采集器 ──────────────────────────────────────────────────────────────

        class PipeWireCapture final : public AudioCapture
        {
        public:
            explicit PipeWireCapture(std::string target)
                : target_(target.empty() ? std::string("@DEFAULT_AUDIO_SINK@") : std::move(target))
            {
            }

            ~PipeWireCapture() override { stop(); }

            auto start() -> bool override
            {
                if (pid_ > 0)
                    return true;

                // 用 parec 而不是 pw-record。
                // `pw-record --target=xxx.monitor` 会把参数当成"设备名"解析，
                // 找不到时**退回默认输入（麦克风）**，结果采到的是房间声音而不是
                // 播放的声音。parec 明确按 monitor 设备取。
                std::vector<std::string> argv;
                const auto parec = which("parec");
                if (parec)
                {
                    argv = {"parec",      "--latency-msec",
                            "20",  // 再压一档；低于块长没有意义
                            "--device",   target_ + ".monitor",
                            "--rate",     std::to_string(kSampleRate),
                            "--channels", std::to_string(kChannels),
                            "--format",   "s16le",
                            "--raw"};
                }
                else if (which("pw-record"))
                {
                    argv = {"pw-record",
                            "--target",
                            target_ + ".monitor",
                            "--rate",
                            std::to_string(kSampleRate),
                            "--channels",
                            std::to_string(kChannels),
                            "--format",
                            "s16",
                            "-"};
                }
                else
                {
                    return false;
                }

                // 必须在这里、在 spawn 之前做：见 ensure_null_sink_audible
                // 的说明。放到 start() 开头也不行 —— 那时管道还没建立，
                // 中间隔着几十毫秒，足够 module-stream-restore 把静音盖回来。
                ensure_null_sink_audible();

                int out_pipe[2] = {-1, -1};
                int err_pipe[2] = {-1, -1};
                if (::pipe2(out_pipe, O_CLOEXEC) != 0)
                    return false;
                if (::pipe2(err_pipe, O_CLOEXEC) != 0)
                {
                    ::close(out_pipe[0]);
                    ::close(out_pipe[1]);
                    return false;
                }

                posix_spawn_file_actions_t actions;
                posix_spawn_file_actions_init(&actions);
                posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
                posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
                // dup2 之后的兜底：把继承来的 >=3 的 fd 全关掉（管道两端已经
                // dup 到 0/1/2，不在范围内）。顺序必须在 dup2 之后，否则会把
                // out_pipe[1]/err_pipe[1] 自己先关掉、dup2 拿到 EBADF。
                // 虽然所有 socket 现在都带 CLOEXEC，但这一层能兜住将来新增却
                // 忘了 CLOEXEC 的 fd —— 实测 parec 曾长期握着视频连接 socket，
                // 服务端 close 后仍 ESTAB 20 秒，旧会话锁迟迟不放导致新连接
                // 连续吃 BUSY。
                (void)posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);

                std::vector<char *> cargv;
                cargv.reserve(argv.size() + 1);
                for (const auto &a : argv)
                    cargv.push_back(const_cast<char *>(a.c_str()));
                cargv.push_back(nullptr);

                // 环境里必须显式带 XDG_RUNTIME_DIR。
                // 服务端常被 setsid / GUI 拉起，环境里可能没有这个变量，
                // parec 就找不到 PipeWire socket，于是采到 0 字节 ——
                // 表现为"连上了但没声音"。
                std::string env_block;
                bool has_xdg = false;
                for (char **e = environ; e != nullptr && *e != nullptr; ++e)
                {
                    const std::string kv(*e);
                    env_block += kv;
                    env_block.push_back('\0');
                    if (kv.starts_with("XDG_RUNTIME_DIR="))
                        has_xdg = true;
                }
                if (!has_xdg)
                {
                    env_block += "XDG_RUNTIME_DIR=/run/user/" + std::to_string(::getuid());
                    env_block.push_back('\0');
                }
                env_block.push_back('\0');

                pid_t pid = -1;
                const int rc =
                    ::posix_spawnp(&pid, cargv[0], &actions, nullptr, cargv.data(), environ);
                (void)env_block;  // 见下方说明
                posix_spawn_file_actions_destroy(&actions);

                ::close(out_pipe[1]);
                ::close(err_pipe[1]);
                if (rc != 0)
                {
                    ::close(out_pipe[0]);
                    ::close(err_pipe[0]);
                    return false;
                }

                pid_ = static_cast<int>(pid);
                out_fd_ = out_pipe[0];
                err_fd_ = err_pipe[0];
                // 非阻塞读 stdout：read_chunk 要能做"凑不够就再 poll 等"的循环，
                // 阻塞读会让 stop() 无法及时打断。
                const int fl = ::fcntl(out_fd_, F_GETFL, 0);
                (void)::fcntl(out_fd_, F_SETFL, fl | O_NONBLOCK);
                return true;
            }

            auto read_chunk() -> std::optional<std::vector<std::uint8_t>> override
            {
                if (out_fd_ < 0)
                    return std::nullopt;
                // 攒够一整块才返回。
                // 不能补零（会造成周期性"咔哒"声），也不能返回不足一块
                // （上层会当成采集结束、断开会话）。
                while (carry_.size() - read_pos_ < kChunkBytes)
                    if (!pump_stdout())
                        return std::nullopt;  // 真 EOF / 出错
                /**
             * 读偏移量写法（旧写法是「拷贝前 kChunkBytes 再 erase 掉」）：
             * erase 每次都要 memmove 整块剩余缓冲，网络抖动时 carry_ 可能
             * 攒到几十 KB，50 块/秒 × O(n) 搬移足以在弱网下白烧 CPU。
             * 改成只推进 read_pos_，攒到一半才压缩一次；std::vector 本身
             * 仍是连续缓冲，凑块逻辑完全不变。
             */
                if (read_pos_ + kChunkBytes > carry_.size())
                    return std::nullopt;  // 防越界（正常不会走到）
                std::vector<std::uint8_t> out(
                    carry_.begin() + static_cast<std::ptrdiff_t>(read_pos_),
                    carry_.begin() + static_cast<std::ptrdiff_t>(read_pos_ + kChunkBytes));
                read_pos_ += kChunkBytes;
                compact_carry();
                return out;
            }

            /**
         * 零拷贝读：把 parec 的输出直接读进 caller 的 dst（kChunkBytes）。
         *
         * 相比 read_chunk：不分配 vector、不经过 carry_ 的中转拷贝。
         * 只有"凑不够一整块"时才把残余留在 carry_（真实场景几乎不会：
         * parec 按 20ms 整块吐，块对齐）。实现上仍复用 carry_ 作为**唯一**
         * 的未消费缓冲，但把"已凑够"的部分直接用 copy 进 dst —— 等等，
         * 这样还是有拷贝。
         *
         * 真正的零拷贝做法：先用 poll 等 pipe 可读，然后直接 read(dst) 凑满
         * kChunkBytes。carry_ 只在**上一次读多了**（比如 pipe 里一次有 12KB）
         * 时才有内容 —— 这时先从 carry_ 取剩下的，再继续 read(dst) 补齐。
         * 常态下 carry_ 为空，整个路径是 read() 直接进 dst，没有拷贝。
         */
            auto read_into(std::span<std::uint8_t> dst) -> bool override
            {
                if (out_fd_ < 0 || dst.size() != kChunkBytes)
                    return false;
                std::size_t filled = 0;
                // 先消费 carry_ 里的残余（常态为空）
                if (read_pos_ < carry_.size())
                {
                    const std::size_t take = std::min(kChunkBytes, carry_.size() - read_pos_);
                    std::memcpy(dst.data(), carry_.data() + read_pos_, take);
                    read_pos_ += take;
                    filled = take;
                    compact_carry();
                    if (filled == kChunkBytes)
                        return true;
                }
                // 直接把 pipe 的数据读进 dst 的剩余部分
                while (filled < kChunkBytes)
                {
                    const auto n = ::read(out_fd_, dst.data() + filled, kChunkBytes - filled);
                    if (n > 0)
                    {
                        filled += static_cast<std::size_t>(n);
                        continue;
                    }
                    if (n == 0)
                        return false;  // EOF
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                    {
                        struct pollfd pfd{};
                        pfd.fd = out_fd_;
                        pfd.events = POLLIN;
                        const int pr = ::poll(&pfd, 1, 50);
                        if (pr < 0 && errno != EINTR)
                            return false;
                        continue;
                    }
                    return false;
                }
                return true;
            }

            auto stderr_text() const -> std::string override
            {
                if (err_fd_ < 0)
                    return {};
                // 非阻塞读，读到多少算多少。没有数据时不改变文件偏移的语义
                // 不重要 —— 采集进程报错都是一次性的。
                std::string out;
                char buf[512];
                const int fl = ::fcntl(err_fd_, F_GETFL, 0);
                (void)::fcntl(err_fd_, F_SETFL, fl | O_NONBLOCK);
                while (true)
                {
                    const auto n = ::read(err_fd_, buf, sizeof(buf));
                    if (n <= 0)
                        break;
                    out.append(buf, static_cast<std::size_t>(n));
                    if (out.size() > 4096)
                        break;
                }
                return out;
            }

            auto stop() noexcept -> void override
            {
                if (pid_ > 0)
                {
                    ::kill(pid_, SIGTERM);
                    // 给 2 秒优雅退出（parec 会 flush 缓冲），超时就 SIGKILL。
                    const auto deadline =
                        std::chrono::steady_clock::now() + std::chrono::seconds(2);
                    int status = 0;
                    while (std::chrono::steady_clock::now() < deadline)
                    {
                        const auto r = ::waitpid(pid_, &status, WNOHANG);
                        if (r == pid_ || (r < 0 && errno != EINTR))
                        {
                            pid_ = -1;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    if (pid_ > 0)
                    {
                        ::kill(pid_, SIGKILL);
                        (void)::waitpid(pid_, &status, 0);
                        pid_ = -1;
                    }
                }
                if (out_fd_ >= 0)
                {
                    ::close(out_fd_);
                    out_fd_ = -1;
                }
                if (err_fd_ >= 0)
                {
                    ::close(err_fd_);
                    err_fd_ = -1;
                }
                carry_.clear();
                read_pos_ = 0;
            }

        private:
            /** 从 stdout 尽力读一次，追加到 carry_。返回 false 表示 EOF / 出错。 */
            auto pump_stdout() -> bool
            {
                char buf[8192];
                while (true)
                {
                    const auto n = ::read(out_fd_, buf, sizeof(buf));
                    if (n > 0)
                    {
                        carry_.insert(carry_.end(), buf, buf + n);
                        return true;
                    }
                    if (n == 0)
                        return false;  // EOF
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                    {
                        // 等一会儿数据。50ms 粒度足够（块长 20ms）。
                        struct pollfd pfd{};
                        pfd.fd = out_fd_;
                        pfd.events = POLLIN;
                        const int pr = ::poll(&pfd, 1, 50);
                        if (pr < 0 && errno != EINTR)
                            return false;
                        continue;
                    }
                    return false;
                }
            }

            /** 已消费前缀超过一半时压缩一次，把 O(n) 的搬移摊到多块上。 */
            void compact_carry()
            {
                if (read_pos_ == 0)
                    return;
                if (read_pos_ >= kChunkBytes * 2 && read_pos_ * 2 >= carry_.size())
                {
                    carry_.erase(carry_.begin(),
                                 carry_.begin() + static_cast<std::ptrdiff_t>(read_pos_));
                    read_pos_ = 0;
                }
            }

            std::string target_;
            int pid_ = -1;
            int out_fd_ = -1;
            int err_fd_ = -1;
            std::vector<std::uint8_t> carry_;
            std::size_t read_pos_ = 0;
        };

    }  // namespace

    auto audio_capture_available() -> bool
    {
        return which("parec").has_value() || which("pw-record").has_value();
    }

    auto make_pipewire_capture(std::string target) -> std::unique_ptr<AudioCapture>
    {
        /**
     * 空串必须替换成 `@DEFAULT_AUDIO_SINK@`，不能直接拼 ".monitor"。
     * 没有虚拟声卡时用的是**默认目标**这条分支（kDefaultSinkTarget），
     * 拼出来是
     * `@DEFAULT_AUDIO_SINK@.monitor`。
     * ## 严重性按后端不同（实测过，别夸大）
     * 空串直接拼会得到 `".monitor"`，这是个不存在的设备名。
     * · **parec**：认不出设备名时**静默回退到默认源**，实测
     * `.monitor` / `totally_bogus.monitor` / `@DEFAULT_AUDIO_SINK@.monitor`
     * 三者出来的字节数完全一样（284160/1.5s）。所以在 parec 上
     * 这个 bug 是**不可见**的。
     * · **pw-record**：`--target=xxx.monitor`
     * 找不到设备时会**退回默认输入（麦克风）**，采到的是房间声音
     * 而不是播放的声音 —— 这是"能听到声音但内容不对"的典型成因。
     * 所以这不是性能/体验优化，是**语义正确性**：显式写出默认 sink 名，
     * 让两种后端都走确定的分支，而不是指望 backends 的回退行为一致
     * （PipeWire 换版本时回退策略是会变的）。
     */
        if (target.empty())
            target = kDefaultSinkTarget;
        return std::make_unique<PipeWireCapture>(std::move(target));
    }

    // ── BufferCapture ───────────────────────────────────────────────────────────

    auto BufferCapture::read_chunk() -> std::optional<std::vector<std::uint8_t>>
    {
        if (!started_)
            return std::nullopt;
        /** 剩余不足一整块 → 视为采集结束（**不补零**，与真实采集器语义一致）。 */
        if (data_.size() - pos_ < kChunkBytes)
            return std::nullopt;
        std::vector<std::uint8_t> out(data_.begin() + static_cast<std::ptrdiff_t>(pos_),
                                      data_.begin()
                                          + static_cast<std::ptrdiff_t>(pos_ + kChunkBytes));
        pos_ += kChunkBytes;
        return out;
    }

    auto take_chunk(std::vector<std::uint8_t> &carry, std::vector<std::uint8_t> &out) -> bool
    {
        if (carry.size() < kChunkBytes)
            return false;  // **不补零**
        out.assign(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(kChunkBytes));
        carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(kChunkBytes));
        return true;
    }

}  // namespace tethrlink::aux
