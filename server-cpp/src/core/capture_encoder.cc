#include "core/capture_encoder.hh"

#include <fcntl.h>
#include <gst/gst.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <print>
#include <sstream>
#include <vector>

#include "core/profiles.hh"
#include "core/safe_print.hh"

extern char **environ;

namespace tethrlink::capture
{
    namespace
    {

        /**
 * 每个候选单次验证的超时（秒）。
 * 5 秒对"编码器能不能跑"这个问题是很宽的余量：命令行实测一次实跑
 * 60–84 ms。这里**不要**为了照顾插件加载而调大 —— 调大只会让"这台机器
 * 确实没有可用 H.264 编码器"这种情况下的启动时间成倍增长。
 * 插件加载那笔一次性开销由 warm_registry() 单独付掉，见它的说明。
 */
        constexpr int kVerifyTimeoutSeconds = 5;

        /**
 * 实跑尝试次数。2 = 首次 + 一次重试。
 * 不要调大：真正的协商失败（v4l2h264enc 的 Internal data stream error、
 * openh264enc 无可用格式）重试多少次都一样，调大只会让"这台机器确实没有
 * 可用 H.264 编码器"这种情况下的启动时间成倍增长。
 */
        constexpr int kVerifyAttempts = 2;

        struct GstInitOnce
        {
            GstInitOnce() { gst_init(nullptr, nullptr); }
        };

        /**
 * Gst 的初始化是幂等的，但必须在任何 Gst 调用之前完成过一次。
 * ElementFactory 在 gst_init 之前对所有元素（包括硬件）都返回空，
 * 而这里可能就是进程里第一个碰 Gst 的地方。
 */
        void ensure_gst()
        {
            static GstInitOnce once;
            (void)once;
        }

        /**
 * 把所有候选元素的插件 .so 先加载一遍。
 *
 * factory_find 只查 registry 不加载插件，真正的 dlopen 在首次 create 时发生，
 * 叠加 VA 驱动与 DRM 初始化要几百毫秒到数秒。不预热的话这笔开销会算进
 * 排在前面的软编码器头上，轮到 vah264enc 时 5 秒预算已耗尽，被误判超时。
 *
 * 用 set_state(READY)：刚好覆盖 dlopen + 设备打开，不做协商与起流。
 * 失败全部忽略 —— 最坏只是回到原来的误判风险。
 */
        void warm_registry()
        {
            ensure_gst();

            for (const auto &name : enc::candidates())
            {
                GstElementFactory *factory = gst_element_factory_find(name.c_str());
                if (factory == nullptr)
                    continue;  // 没装这个元素，本来就会被 candidates 循环跳过
                // create 这一步就是 dlopen + 类初始化，正是要付的那笔钱。
                GstElement *el = gst_element_factory_create(factory, nullptr);
                gst_object_unref(factory);
                if (el == nullptr)
                {
                    tethrlink::println_stderr( "tethrlink: 编码器 {} 实例化失败（热身阶段）",
                                 name.c_str());
                    continue;
                }

                // 只把元素 state 拉到 READY 再放掉：READY 已经完成插件加载与
                // 设备打开（VA 的上下文就是这一步建的），但不需要协商、不需要
                // 起流线程 —— 比真跑一条管线便宜一个量级。
                (void)gst_element_set_state(el, GST_STATE_READY);
                (void)gst_element_set_state(el, GST_STATE_NULL);
                gst_object_unref(el);
            }
        }

        /**
 * 确保 worker 线程上已经跑过一次 registry 唤醒。
 * 走到 `encoder_runs()` 的调用点有两类：`probe` 子命令的主线程，和
 * `tethrlink-core control` 里处理连接的那个会话线程。两类都只需要在
 * **第一次**付这笔钱，之后 registry 是进程级的、一直热的。
 */
        void warm_once()
        {
            static std::once_flag flag;
            std::call_once(flag, [] { warm_registry(); });
        }

        // 缓存：key 由 (配置, 尺寸) 组成。
        // 尺寸必须是 key 的一部分，不能只当参数：一个编码器在一个分辨率下能用、
        // 在另一个下不行（level 与帧尺寸上限），所以换了尺寸的设备必须重新验证，
        // 而不是继承别的尺寸得出的结论。
        std::mutex g_cache_mutex;
        std::map<std::string, enc::EncoderSpec> g_cache;

        auto cache_key(const enc::EncoderConfig &cfg, int w, int h) -> std::string
        {
            return cfg.rate_control + "|" + std::to_string(cfg.gop_length) + "|"
                 + std::to_string(cfg.bitrate_kbps) + "|" + (cfg.low_latency ? "1" : "0") + "|"
                 + std::to_string(w) + "x" + std::to_string(h);
        }

        auto self_exe_is_tethrlink_core() -> std::optional<std::string>
        {
            std::error_code ec;
            const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
            if (ec || exe.empty())
                return std::nullopt;
            if (exe.filename() == "tethrlink-core")
                return exe.string();
            return std::nullopt;
        }

        /**
         * 通过短命子进程 `_select-encoder` 完成 GStreamer/CUDA/VAAPI 实跑探测，
         * 避免把 libnvrtc / libcuda / Mesa / GStreamer 永久加载进持久化主进程。
         */
        auto spawn_select_encoder(const std::string &exe_path, const enc::EncoderConfig &config,
                                  int width, int height,
                                  std::optional<enc::EncoderSpec> &out) -> bool
        {
            int pipefd[2] = {-1, -1};
            if (::pipe2(pipefd, O_CLOEXEC) != 0)
                return false;

            posix_spawn_file_actions_t acts;
            posix_spawn_file_actions_init(&acts);
            posix_spawn_file_actions_addopen(&acts, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_adddup2(&acts, pipefd[1], STDOUT_FILENO);
            posix_spawn_file_actions_addclose(&acts, pipefd[0]);
            posix_spawn_file_actions_addclose(&acts, pipefd[1]);

            const std::string w_s = std::to_string(width);
            const std::string h_s = std::to_string(height);
            const std::string br_s = std::to_string(config.bitrate_kbps);
            const std::string gop_s = std::to_string(config.gop_length);
            const std::string ll_s = config.low_latency ? "1" : "0";
            std::vector<std::string> args = {
                exe_path, "_select-encoder", w_s, h_s, br_s, gop_s, ll_s, config.rate_control,
            };
            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (auto &a : args)
                argv.push_back(a.data());
            argv.push_back(nullptr);

            pid_t pid = -1;
            const int sp = ::posix_spawn(&pid, exe_path.c_str(), &acts, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&acts);
            ::close(pipefd[1]);
            if (sp != 0)
            {
                ::close(pipefd[0]);
                return false;
            }

            std::string body;
            std::array<char, 1024> buf{};
            for (;;)
            {
                const ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (n == 0)
                    break;
                body.append(buf.data(), static_cast<std::size_t>(n));
            }
            ::close(pipefd[0]);

            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                return WIFEXITED(status) && WEXITSTATUS(status) == 2;  // 2 = 探测完成但无可用编码器

            enc::EncoderSpec parsed;
            bool got_element = false;
            std::istringstream iss(body);
            std::string line;
            while (std::getline(iss, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.rfind("ELEMENT\t", 0) == 0)
                {
                    parsed.element = line.substr(8);
                    got_element = !parsed.element.empty();
                }
                else if (line.rfind("HW\t", 0) == 0)
                {
                    parsed.is_hardware = (line.substr(3) == "1");
                }
                else if (line.rfind("RC\t", 0) == 0)
                {
                    parsed.rate_control = line.substr(3);
                }
                else if (line.rfind("PROP\t", 0) == 0)
                {
                    const auto tab = line.find('\t', 5);
                    if (tab != std::string::npos)
                        parsed.props.emplace_back(line.substr(5, tab - 5), line.substr(tab + 1));
                }
            }
            if (!got_element)
                return false;
            out = std::move(parsed);
            return true;
        }

    }  // namespace

    auto probe_rate_controls(const std::string &element) -> std::vector<std::string>
    {
        ensure_gst();

        // "元素存在吗"必须先问，而且要在"有没有 rc 属性"之前问。
        // 原来第一步是 `rc_property(element)`，为空就直接返回"三种都支持"。
        // 而 `rc_property` 只认识本工程有适配器的那些元素 —— 于是**任何**名字
        // （包括本机根本没装的 `nvh264enc`）都会拿到一张"全支持"的通行证。
        // 下游 `build_spec` 有 known 白名单，但缓存路径曾经绕过它，最后表现为
        // "选了个不存在的编码器"。
        // 查工厂只读 registry，不加载插件，成本可以忽略。
        GstElementFactory *factory = gst_element_factory_find(element.c_str());
        if (factory == nullptr)
            return {};

        // 没有 rc 属性的元素：静态表认为三种都支持，交给运行时验证。
        // 转成 std::string 再喂 GObject C API：string_view 不保证以 NUL 结尾，
        // data() 直接传给 g_object_class_find_property / gst_util_set_object_arg
        // 是未定义行为（目前恰好指向字面量，但这是巧合不是契约）。
        const std::string prop_name{enc::rc_property(element)};
        if (prop_name.empty())
        {
            gst_object_unref(factory);
            return {std::string(enc::rc::kCbr), std::string(enc::rc::kVbr),
                    std::string(enc::rc::kCqp)};
        }

        GstElement *el = gst_element_factory_create(factory, nullptr);
        gst_object_unref(factory);
        if (el == nullptr)
            return {};

        /**
     * 属性不存在就当作"码率控制按别的属性走"，与 Python 版一致：
     * 返回全集让运行时验证去裁决，而不是在这里武断地拒绝。
     */
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(el), prop_name.data()) == nullptr)
        {
            gst_object_unref(el);
            return {std::string(enc::rc::kCbr), std::string(enc::rc::kVbr),
                    std::string(enc::rc::kCqp)};
        }

        std::vector<std::string> modes;
        GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(el), prop_name.data());

        for (const auto &mode : {enc::rc::kCbr, enc::rc::kVbr, enc::rc::kCqp})
        {
            const std::string nick = enc::rc_nick(element, mode);

            // 用 gst_util_set_object_arg 而不是 g_object_set：rate-control 是
            // Enum 属性，g_object_set 传字符串会被 GObject 判为类型不符，
            // 直接 CRITICAL 并 abort（不是"设不上"那么温和）。这个辅助函数
            // 专门负责按元素定义的 Enum 把 nick 字符串转成枚举值。
            gst_util_set_object_arg(G_OBJECT(el), prop_name.data(), nick.c_str());

            // 读回实际值核对。必须走 GValue：对 Enum 属性用 g_object_get 配
            // gchar** 同样是类型不符，会崩。取到的枚举值再用 GEnumClass
            // 反查 nick 来比对。
            GValue value = G_VALUE_INIT;
            g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(pspec));
            g_object_get_property(G_OBJECT(el), prop_name.data(), &value);

            bool matched = false;
            if (G_VALUE_HOLDS_ENUM(&value))
            {
                auto *enum_class = G_ENUM_CLASS(g_type_class_ref(G_PARAM_SPEC_VALUE_TYPE(pspec)));
                if (const GEnumValue *ev = g_enum_get_value(enum_class, g_value_get_enum(&value)))
                    matched = nick == ev->value_nick;
                g_type_class_unref(enum_class);
            }
            else if (G_VALUE_HOLDS_STRING(&value))
            {
                const char *s = g_value_get_string(&value);
                matched = s != nullptr && nick == s;
            }
            g_value_unset(&value);

            if (matched)
                modes.emplace_back(mode);
        }
        gst_object_unref(el);
        return modes;
    }

    auto encoder_runs_once(const enc::EncoderSpec &spec, int width, int height, int timeout_s)
        -> bool
    {
        ensure_gst();

        // NV12 + 90/1：与真实采集管线一致的格式与帧率。换个格式可能让
        // 编码器走到另一条内部路径，验过的结论就不成立了。
        const bool need_i420 = spec.element == "openh264enc" || spec.element == "x264enc";
        const std::string desc = "videotestsrc num-buffers=2 ! "
                                 "video/x-raw,format=NV12,width="
                               + std::to_string(width) + ",height=" + std::to_string(height)
                               + ",framerate=90/1 ! "
                               + (need_i420 ? "videoconvert ! video/x-raw,format=I420 ! " : "")
                               + spec.to_pipeline_fragment() + " ! fakesink sync=false";

        GError *err = nullptr;
        GstElement *pipeline = gst_parse_launch(desc.c_str(), &err);
        if (pipeline == nullptr)
        {
            if (err != nullptr)
                g_error_free(err);
            return false;
        }

        bool ok = false;
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE)
        {
            GstBus *bus = gst_element_get_bus(pipeline);
            GstMessage *msg = gst_bus_timed_pop_filtered(
                bus, timeout_s * GST_SECOND,
                static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
            if (msg == nullptr)
            {
                // 超时：管线卡住了，和报错一样不能接受。
                tethrlink::println_stderr( "tethrlink: 编码器实跑无消息 {}（{}s 未到 EOS 也未报错）",
                             spec.element.c_str(), timeout_s);
            }
            else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
            {
                // 只有 EOS 算通过。
                // 注意别写成"没收到 ERROR 就算过" —— GStreamer 的
                // `GST_STATE_CHANGE_FAILURE` 会让 `set_state` 直接返回失败，
                // 但**管线不报 ERROR 消息**：那是"根本没能开始"，不是"跑完了"。
                // 把前者当后者，就会出现"日志写着超时、判定却是可用"的荒唐结论。
                ok = true;
            }
            else
            {
                // 失败原因必须留下。原来这里只是 unref，于是"所有候选都失败"
                // 在下游只表现为一句「回退到内置 x264enc」，而 x264enc 常常
                // 根本没装 —— 看到那句的人会以为编码器缺了，实际可能是
                // VA 驱动被占、管线协商失败、或者超时。
                GError *gerr = nullptr;
                gchar *dbg = nullptr;
                gst_message_parse_error(msg, &gerr, &dbg);
                std::string detail = gerr != nullptr ? gerr->message : std::string("未知错误");
                if (dbg != nullptr && *dbg != '\0')
                {
                    detail += " [";
                    detail += dbg;
                    detail += "]";
                }
                tethrlink::println_stderr( "tethrlink: 编码器实跑失败 {}: {}", spec.element.c_str(),
                             detail.c_str());
                if (gerr != nullptr)
                    g_error_free(gerr);
                g_free(dbg);
            }
            if (msg != nullptr)
                gst_message_unref(msg);
            gst_object_unref(bus);
        }
        else
        {
            // 连 PLAYING 都进不去：元素缺插件、设备打不开、caps 协商不动。
            // 这条**必须**留日志 —— 它是 v4l2/openh264 在这台机器上被判死的
            // 真实原因，而上面那个分支根本走不到（没消息可 parse）。
            tethrlink::println_stderr( "tethrlink: 编码器无法进入 PLAYING {}（{} 被拒）",
                         spec.element.c_str(), spec.to_pipeline_fragment().c_str());
        }

        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        return ok;
    }

    auto encoder_runs(const enc::EncoderSpec &spec, int width, int height) -> bool
    {
        /**
     * 计时之前先把 registry 跑热。
     * 这一句是"进程内第一次实跑必然超时"的真正解法 —— 之前看着像 VA-API
     * 初始化慢，实际是**插件 .so 还没加载**：registry 只存记录，dlopen 要等
     * 第一次 create。8 个候选共用这 5 秒预算，排在前面的软编码器把时间
     * 花完，`vah264enc` 就被判成不可用。
     * 把它和"重试"分开的理由：重试是拿时间换正确性（治不了根），预热是
     * 把不该计入的开销挪出计时区间（治根）。两者都留着 —— 预热后仍然超时
     * 的情形（GPU 被别的东西占住）靠重试兜住。
     */
        warm_once();

        /**
     * 只对**超时**重试：真正的 ERROR（协商失败、驱动拒绝）重试多少次都一样，
     * 重试只会把启动时间拖长。
     */
        for (int attempt = 0; attempt < kVerifyAttempts; ++attempt)
        {
            if (encoder_runs_once(spec, width, height, kVerifyTimeoutSeconds))
                return true;
            // 最后一次不必再等一轮长超时。
            if (attempt + 1 < kVerifyAttempts)
            {
                tethrlink::println_stderr(
                             "tethrlink: {} 首次实跑未通过，重试一次"
                             "（插件/驱动首帧初始化较慢）",
                             spec.element.c_str());
            }
        }
        return false;
    }

    auto gstreamer_fingerprint() -> std::string
    {
        ensure_gst();
        std::string version;
        gchar *ver = gst_version_string();
        if (ver != nullptr)
        {
            version = ver;
            g_free(ver);
        }

        // 排序后拼接，保证同一环境下指纹稳定（registry 的顺序不保证）。
        // 这里用的是 `gst_element_factory_find`，它的回答会**随进程状态变化**：
        // `nvcodec` 插件在 CUDA 初始化失败（本机无可用 CUDA）时不会注册任何
        // 元素，但一旦被 `gst_plugin_load()` 强载过（例如被 gst_parse_launch
        // 顺带加载），`nvh264enc` 就会出现在工厂表里 —— 尽管它根本跑不起来。
        // 后果不是"指纹不准"这么轻：缓存写成"nvh264enc 可用"，下次启动指纹
        // 对得上，于是选出来的就是那个跑不起来的元素。所以指纹只用来判断
        // "环境换过没有"，**绝不能**当成"这个元素能用"的证明 —— 真正的判据
        // 永远是后面那次实跑。
        // 按 candidates() 的**优先级顺序**记录可用元素（不排序）：
        // 指纹的作用是"环境换过没有"，而候选优先级本身就是环境决策的一部分。
        // 以前这里 sort 过，导致调整编码器优先级（例如把 vah264lpenc 提到
        // vah264enc 前面）后指纹不变，旧缓存仍然命中、新顺序永远不生效。
        std::vector<std::string> present;
        for (const auto &name : enc::candidates())
            if (gst_element_factory_find(name.c_str()) != nullptr)
                present.push_back(name);

        std::string out = version + "|";
        for (std::size_t i = 0; i < present.size(); ++i)
        {
            if (i != 0)
                out += ',';
            out += present[i];
        }
        return out;
    }

    auto select_encoder(const enc::EncoderConfig &config, int width, int height)
        -> std::optional<enc::EncoderSpec>
    {
        const std::string key = cache_key(config, width, height);
        {
            std::lock_guard<std::mutex> lock(g_cache_mutex);
            if (const auto it = g_cache.find(key); it != g_cache.end())
                return it->second;
        }

        if (const auto exe = self_exe_is_tethrlink_core())
        {
            std::optional<enc::EncoderSpec> isolated;
            if (spawn_select_encoder(*exe, config, width, height, isolated))
            {
                if (isolated.has_value())
                {
                    std::lock_guard<std::mutex> lock(g_cache_mutex);
                    g_cache[key] = *isolated;
                }
                return isolated;
            }
        }
        return select_encoder_in_process(config, width, height);
    }

    auto select_encoder_in_process(const enc::EncoderConfig &config, int width, int height)
        -> std::optional<enc::EncoderSpec>
    {
        const std::string key = cache_key(config, width, height);
        {
            std::lock_guard<std::mutex> lock(g_cache_mutex);
            if (const auto it = g_cache.find(key); it != g_cache.end())
                return it->second;
        }

        // 先用缓存里记录的"上次哪个元素能用"做快速路径，但仍要实测 ——
        // 缓存过的不代表现在还能用（GPU 被别的进程占了、驱动换了）。
        // 实测比全量探测便宜得多。
        const std::string fp = gstreamer_fingerprint();
        {
            profiles::ProfileStore store;
            store.load();
            const auto cached = store.get_encoder(fp);
            if (!cached.has_value())
            {
                // 指纹对不上时**必须**说清楚，否则排查会绕大弯。
                // 本机踩过：缓存里 uninstall 之前存的是 nvh264enc，而指纹是
                // `GStreamer 1.28.9|nvh264enc,openh264enc,...` —— 这一条被
                // "缓存命中了"的判断当成有效记录，于是整个探测流程被跳过
                // （没有 eprintln），选出来的元素在本机根本不存在，最后表现
                // 成"编码器明明 probe 通、跑流却回退到 x264enc"。
                // `stored_fingerprint` 为空 = 没有缓存文件，属于正常首跑，
                // 不用吵；非空但不匹配才是值得看一眼的。
                const auto stored = store.encoder_fingerprint();
                if (!stored.empty())
                {
                    tethrlink::println_stderr(
                                 "tethrlink: 编码器缓存指纹已失效，重新探测\n"
                                 "  缓存: {}\n  当前: {}",
                                 std::string(stored).c_str(), fp.c_str());
                }
            }
            if (cached.has_value())
            {
                const auto element = cached->get_string("element");
                const auto rate_control = cached->get_string("rate_control");
                // element 为空说明这条记录不可用（写坏了或旧格式），
                // 直接走全量探测 —— 缓存坏了只该多花一次探测时间，
                // 不能变成"永远连不上"。
                if (element.has_value() && !element->empty())
                {
                    const std::string rc_mode = rate_control.value_or(std::string(enc::rc::kCbr));
                    // 先按全量探测的**同一个**判据过一遍：这个元素能不能设上
                    // 码率控制。
                    // 之前缓存路径跳过了这一步，直接 build_spec + 实跑，
                    // 于是一个"根本不存在于本机寄存器"的名字（旧缓存里的
                    // nvh264enc）也能走到实跑。而实跑在它身上是会**通过**的：
                    // `gst_parse_launch` 只是解析不通就报错，但只要元素恰好
                    // 能被解析出来，管线照样到 EOS —— 判据就被绕过了。
                    // 走 probe_rate_controls 之后，未知元素返回空表，和全量
                    // 探测的结论完全一致，不存在"两条路径两个答案"。
                    const std::vector<std::string> avail = probe_rate_controls(*element);
                    if (avail.empty())
                    {
                        tethrlink::println_stderr(
                                     "tethrlink: 缓存记录的编码器 {} 在本机不可用，"
                                     "忽略缓存重新探测",
                                     element->c_str());
                    }
                    else
                    {
                        // 只复用"贵的那一半"：用哪个元素、这个驱动接受哪种控制模式。
                        // 所有与分辨率相关的属性都按**本次**配置重新构建 ——
                        // 原样重放缓存的属性会让管线跑在旧码率上，而日志报的是
                        // 新算出来的数，两边不一致。
                        const enc::EncoderConfig rebuilt_cfg{config.bitrate_kbps, config.gop_length,
                                                             rc_mode, config.low_latency,
                                                             config.fps};
                        if (auto rebuilt = enc::build_spec(*element, rebuilt_cfg, avail);
                            rebuilt.has_value())
                        {
                            // 缓存候选和全量探测走**同一道**实跑验证，没有任何
                            // 后门。实跑一次几十毫秒，比"连不上"便宜太多。
                            if (encoder_runs(*rebuilt, width, height))
                            {
                                std::lock_guard<std::mutex> lock(g_cache_mutex);
                                g_cache[key] = *rebuilt;
                                return rebuilt;
                            }
                            tethrlink::println_stderr(
                                         "tethrlink: 缓存记录的编码器 {} 实跑未通过，"
                                         "忽略缓存重新探测",
                                         element->c_str());
                        }
                    }
                }
            }
        }

        // 全量探测。
        std::optional<enc::EncoderSpec> chosen;
        for (const auto &element : enc::candidates())
        {
            const std::vector<std::string> modes = probe_rate_controls(element);
            if (modes.empty())
                continue;
            auto spec = enc::build_spec(element, config, modes);
            if (!spec.has_value())
                continue;
            if (!encoder_runs(*spec, width, height))
                continue;
            chosen = spec;
            break;
        }

        if (chosen.has_value())
        {
            std::lock_guard<std::mutex> lock(g_cache_mutex);
            g_cache[key] = *chosen;

            // 写回磁盘缓存。**不存 props** —— 属性依赖分辨率与码率，
            // 永远按实时配置重建；真正值得缓存的（因为探测很贵）只有
            // 元素名和驱动实际接受的码率控制模式。
            profiles::ProfileStore store;
            store.load();
            profiles::Record record;
            record.set_string("element", chosen->element);
            record.set_bool("is_hardware", chosen->is_hardware);
            record.set_string("rate_control", chosen->rate_control);
            store.set_encoder(fp, record);
            // 缓存写失败不算错误：这份缓存的唯一作用是"下次跳过探测"，
            // 写不进去就下次再探一遍。为此中断一次成功的编码器选择是本末倒置。
            (void)store.save();
        }
        // 失败不缓存：缓存"没有可用编码器"会锁死到进程结束，一次瞬时失败
        // 就得重启才能恢复硬件编码。每次重探是有界的（每个候选 5 秒）。
        return chosen;
    }

    auto describe(const std::optional<enc::EncoderSpec> &spec, int bitrate_kbps,
                  const std::string &bitrate_source) -> std::string
    {
        if (!spec.has_value())
        {
            return "H.264: 没有可用编码器 —— 回退到内置 x264enc"
                   "（CBR 25000 kbps）。目标 "
                 + std::to_string(bitrate_kbps) + " kbps（" + bitrate_source + "）**未被使用**。";
        }

        const std::string kind = spec->is_hardware ? "hardware" : "software";
        // 前缀按实际编码器给，不要写死 H.264：H.265 / JPEG 的日志也印
        // "H.264: nvh265enc" 会把人往错方向带（实测就被误导过一次）。
        const bool is_hevc = spec->element.find("265") != std::string::npos
                          || spec->element.find("hevc") != std::string::npos;
        const bool is_av1 = spec->element.find("av1") != std::string::npos;
        const std::string codec_tag = is_av1 ? "AV1" : is_hevc ? "H.265" : "H.264";
        // JPEG：没有码率/码率控制，画质由 quality 决定，单独一条描述。
        if (spec->element.find("jpeg") != std::string::npos)
        {
            std::string quality = "90";
            for (const auto &[k, v] : spec->props)
                if (k == "quality")
                    quality = v;
            return "JPEG: " + spec->element + " (" + kind + ") — quality=" + quality
                 + "，每帧独立编码";
        }
        if (spec->rate_control == enc::rc::kCqp)
        {
            std::string quantizers;
            for (const auto &[k, v] : spec->props)
            {
                const auto &names = enc::cqp_properties(spec->element);
                if (std::find(names.begin(), names.end(), k) != names.end())
                {
                    if (!quantizers.empty())
                        quantizers += ", ";
                    quantizers += k + "=" + v;
                }
            }
            if (quantizers.empty())
                quantizers = "编码器默认";
            return codec_tag + ": " + spec->element + " (" + kind
                 + ") — rate-control=cqp，固定量化参数 " + quantizers
                 + "。本机硬件不支持 CBR，目标 " + std::to_string(bitrate_kbps) + " kbps（"
                 + bitrate_source + "）**未被使用**。";
        }
        return codec_tag + ": " + spec->element + " (" + kind
             + ") — rate-control=" + spec->rate_control + "，" + std::to_string(bitrate_kbps)
             + " kbps（" + bitrate_source + "）";
    }

}  // namespace tethrlink::capture
