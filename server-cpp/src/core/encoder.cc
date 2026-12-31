#include "core/encoder.hh"

#include <algorithm>
#include <cmath>

namespace tethrlink::enc
{
    namespace
    {

        /**
 * 走 CQP 时统一用的量化参数。21 对桌面内容是视觉无损的，
 * 同时体积可控。
 */
        constexpr std::string_view kCqpQuantizer = "21";

        void apply_cqp(EncoderSpec &spec)
        {
            for (const auto &name : cqp_properties(spec.element))
                spec.props.emplace_back(std::string(name), std::string(kCqpQuantizer));
        }

        void set(EncoderSpec &spec, std::string key, std::string value)
        {
            spec.props.emplace_back(std::move(key), std::move(value));
        }

        // ── 各厂商适配器 ────────────────────────────────────────────────────────────

        auto adapt_x264(const EncoderConfig &cfg)
            -> std::vector<std::pair<std::string, std::string>>
        {
            EncoderSpec s{"x264enc", false, cfg.rate_control, {}};
            set(s, "key-int-max", std::to_string(cfg.gop_length));
            set(s, "bframes", "0");
            if (cfg.low_latency)
            {
                // medium 不是实时预设，它用延迟换质量，而这份质量在压缩链路里
                // 没人看得出来。
                set(s, "speed-preset", "ultrafast");
                set(s, "tune", "zerolatency");
            }
            if (cfg.rate_control == rc::kCqp)
            {
                set(s, "pass", "qual");
                apply_cqp(s);
            }
            else
            {
                set(s, "pass", "cbr");
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps));
            }
            return s.props;
        }

        auto adapt_nvenc(const EncoderConfig &cfg)
            -> std::vector<std::pair<std::string, std::string>>
        {
            // NVENC 没有 "cqp" 这个取值（它拼作 constqp），码率控制挂在 rc-mode
            // 而不是 rate-control。两处都实测过。
            EncoderSpec s{"nvh264enc", true, cfg.rate_control, {}};
            set(s, "gop-size", std::to_string(cfg.gop_length));
            set(s, "bframes", "0");
            if (cfg.low_latency)
            {
                set(s, "preset", "p1");
                set(s, "tune", "ultra-low-latency");
                set(s, "zerolatency", "true");
                // 屏内容（SCC）导向：AQ 把文字/边缘的量化压细、平坦区放松。
                // 与 H.265 路径同一套（server_core.cc 有实测数据：同画质省 ~10%）；
                // 两条路各写各的，改参数时别只改一边。
                set(s, "spatial-aq", "true");
                set(s, "aq-strength", "15");
                // 前瞻攒帧违背低延迟，显式关掉
                set(s, "rc-lookahead", "0");
                // 非参考 P 帧：丢一个片不影响后续帧解码（RUDP 丢包恢复更快）
                set(s, "nonref-p", "true");
                // VBV 取 1 帧预算（Sunshine NVENC 同款：bitrate/framerate），
                // 而不是 0.5 秒。0.5s 缓冲下强制关键帧/场景切换可瞬间冲到 20~24Mbps，
                // 在 Wi-Fi/跨网链路直接打爆队列并触发丢帧→再请求关键帧的恶性循环。
                // 2 帧 VBV：给快速滚动/复杂帧一点跨帧借码空间，避免 1 帧预算下
                // NVENC 在大动态帧瞬间压低 QP 导致「糊一下」；2 帧仍只有几十 KB，
                // 不会像 0.5s 缓冲那样打爆 Wi-Fi 队列。
                set(s, "vbv-buffer-size",
                    std::to_string(std::max(1, cfg.bitrate_kbps * 2 / std::max(1, cfg.fps))));
            }
            set(s, "rc-mode", rc_nick("nvh264enc", cfg.rate_control));
            if (cfg.rate_control == rc::kCqp)
                apply_cqp(s);
            else
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps));
            return s.props;
        }

        auto adapt_vaapi(const EncoderConfig &cfg)
            -> std::vector<std::pair<std::string, std::string>>
        {
            EncoderSpec s{"vaapih264enc", true, cfg.rate_control, {}};
            set(s, "keyframe-period", std::to_string(cfg.gop_length));
            set(s, "max-bframes", "0");
            set(s, "rate-control", rc_nick("vaapih264enc", cfg.rate_control));
            if (cfg.rate_control == rc::kCqp)
                apply_cqp(s);
            else
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps));
            return s.props;
        }

        auto adapt_va(const EncoderConfig &cfg) -> std::vector<std::pair<std::string, std::string>>
        {
            // 新版 va 插件的属性拼法是 b-frames / key-int-max，与旧 vaapi 不同。
            EncoderSpec s{"vah264lpenc", true, cfg.rate_control, {}};
            set(s, "key-int-max", std::to_string(cfg.gop_length));
            set(s, "b-frames", "0");
            // 注意：此处**不要**给 vah264lpenc 加 ref-frames=1 / target-usage=7。
            // 实测（2026-12-28 17:20）加上并在运行中热更码率后，vah264lpenc 会停在
            // 16fps→0fps 永不恢复（tlstream 线程全卡在 pipewiresrc 的 g_cond_wait），
            // 客户端 20s 收不到帧被判对端不可写，整个会话死掉、后续重连全吃 BUSY。
            set(s, "rate-control", rc_nick("vah264lpenc", cfg.rate_control));
            if (cfg.rate_control == rc::kCqp)
            {
                // vah264lpenc 在 Intel 上只提供 cqp，所以走这个适配器的
                // Intel 用户全都会落到这里。显式设 QP 是他们唯一的质量锚点。
                apply_cqp(s);
            }
            else
            {
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps));
            }
            return s.props;
        }

        auto adapt_qsv(const EncoderConfig &cfg) -> std::vector<std::pair<std::string, std::string>>
        {
            EncoderSpec s{"qsvh264enc", true, cfg.rate_control, {}};
            set(s, "gop-size", std::to_string(cfg.gop_length));
            set(s, "b-frames", "0");
            /**
     * rate-control 在 CQP 模式下也要设：只在非 CQP 分支里设会让 CQP
     * 模式完全不发这个属性，从而继承元素默认值。
     */
            set(s, "rate-control", rc_nick("qsvh264enc", cfg.rate_control));
            if (cfg.rate_control == rc::kCqp)
                apply_cqp(s);
            else
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps));
            return s.props;
        }

        auto adapt_v4l2(const EncoderConfig &cfg)
            -> std::vector<std::pair<std::string, std::string>>
        {
            // v4l2 编码器通过 extra-controls 串调参，而不是独立属性。
            // 具体设备暴露哪些 control 是设备相关的，猜一个名字会让元素在
            // 未知 control 上直接报错，所以这里只设通用项。
            EncoderSpec s{"v4l2h264enc", true, cfg.rate_control, {}};
            if (cfg.rate_control == rc::kCqp)
                return s.props;  // CQP 在 v4l2 上无从表达，交给运行时验证兜底
            set(s, "extra-controls",
                "controls,video_bitrate=" + std::to_string(cfg.bitrate_kbps * 1000)
                    + ",h264_i_frame_period=" + std::to_string(cfg.gop_length));
            return s.props;
        }

        auto adapt_openh264(const EncoderConfig &cfg)
            -> std::vector<std::pair<std::string, std::string>>
        {
            // openh264enc 完全不暴露 B 帧控制属性（查过它的属性表，没有
            // bframes / b-frames / 等价物）。**不要"补"一个** —— 会解析失败。
            EncoderSpec s{"openh264enc", false, cfg.rate_control, {}};
            set(s, "gop-size", std::to_string(cfg.gop_length));
            if (cfg.rate_control != rc::kCqp)
            {
                // 单位是 bps，其余编码器都是 kbps。搞错就是 1000 倍的码率。
                set(s, "bitrate", std::to_string(cfg.bitrate_kbps * 1000));
            }
            return s.props;
        }

    }  // namespace

    auto EncoderSpec::to_pipeline_fragment() const -> std::string
    {
        if (props.empty())
            return element;
        std::string out = element;
        for (const auto &[k, v] : props)
        {
            out += ' ';
            out += k;
            out += '=';
            out += v;
        }
        return out;
    }

    auto default_bitrate_kbps(int width, int height, int fps, double bits_per_pixel) -> int
    {
        const double raw = static_cast<double>(width) * height * fps * bits_per_pixel / 1000.0;
        if (!std::isfinite(raw))
            return kMinBitrateKbps;
        const auto as_int = static_cast<int>(raw);
        return std::clamp(as_int, kMinBitrateKbps, kMaxBitrateKbps);
    }

    auto candidates() -> const std::vector<std::string> &
    {
        /** 顺序即优先级：硬件在前，软件兜底。 */
        static const std::vector<std::string> kList{
            // vah264enc 排前：实测 vah264lpenc 在本机（i7-13700H）会间歇性停帧
            // （16fps→0fps 不恢复），不可作为默认。候选顺序改了记得让
            // gstreamer_fingerprint 跟着变（它按本表顺序记录，缓存自动失效）。
            "nvh264enc",  "vah264enc",   "vah264lpenc", "vaapih264enc",
            "qsvh264enc", "v4l2h264enc", "x264enc",     "openh264enc",
        };
        return kList;
    }

    auto is_hardware(const std::string &element) -> bool
    {
        static const std::vector<std::string> kHw{
            "nvh264enc", "vah264enc", "vah264lpenc", "vaapih264enc", "qsvh264enc", "v4l2h264enc",
        };
        return std::find(kHw.begin(), kHw.end(), element) != kHw.end();
    }

    auto rc_property(const std::string &element) -> std::string_view
    {
        if (element == "x264enc")
            return "pass";
        if (element == "nvh264enc")
            return "rc-mode";
        if (element == "vaapih264enc")
            return "rate-control";
        if (element == "vah264enc")
            return "rate-control";
        if (element == "vah264lpenc")
            return "rate-control";
        if (element == "qsvh264enc")
            return "rate-control";
        // v4l2 / openh264 没有独立的码率控制属性，返回空由调用方判断。
        return {};
    }

    auto rc_modes(const std::string &element) -> const std::vector<std::string> &
    {
        static const std::vector<std::string> kAll{std::string(rc::kCbr), std::string(rc::kVbr),
                                                   std::string(rc::kCqp)};
        static const std::vector<std::string> kX264{std::string(rc::kCbr), std::string(rc::kCqp)};
        static const std::vector<std::string> kEmpty;

        /** x264enc 没有 vbr 取值（它的 pass=vbr 是两遍编码的一种，语义不同）。 */
        if (element == "x264enc")
            return kX264;
        /**
     * 没有 rc 属性的元素，声明"全都支持"：它们通过别的属性表达，
     * 静态表无从判断，交给运行时验证。
     */
        if (rc_property(element).empty())
            return kAll;
        if (element == "nvh264enc" || element == "vah264enc" || element == "vah264lpenc"
            || element == "vaapih264enc" || element == "qsvh264enc")
        {
            return kAll;
        }
        return kEmpty;
    }

    auto rc_nick(const std::string &element, std::string_view mode) -> std::string
    {
        /** 只有 nvh264enc 有特殊拼写，其余元素的取值与规范名一致。 */
        if (element == "nvh264enc")
        {
            if (mode == rc::kCbr)
                return "cbr-ld-hq";  // 低延迟高质量 CBR
            if (mode == rc::kVbr)
                return "vbr-hq";
            if (mode == rc::kCqp)
                return "constqp";
        }
        if (element == "x264enc" && mode == rc::kCqp)
            return "qual";
        return std::string(mode);
    }

    auto cqp_properties(const std::string &element) -> const std::vector<std::string> &
    {
        static const std::vector<std::string> kQuantizer{"quantizer"};
        static const std::vector<std::string> kQpConst{"qp-const"};
        static const std::vector<std::string> kInitQp{"init-qp"};
        static const std::vector<std::string> kQpiQpp{"qpi", "qpp"};
        static const std::vector<std::string> kQpIQpP{"qp-i", "qp-p"};
        static const std::vector<std::string> kEmpty;

        if (element == "x264enc")
            return kQuantizer;
        if (element == "nvh264enc")
            return kQpConst;
        if (element == "vaapih264enc")
            return kInitQp;
        /**
     * va 与 qsv 插件按帧类型分开设量化参数。B 帧被禁用，
     * 所以只需要 I 和 P 两个。
     */
        if (element == "vah264enc" || element == "vah264lpenc")
            return kQpiQpp;
        if (element == "qsvh264enc")
            return kQpIQpP;
        return kEmpty;
    }

    auto build_spec(const std::string &element, const EncoderConfig &config,
                    const std::vector<std::string> &available_rate_controls)
        -> std::optional<EncoderSpec>
    {
        // 先确认有适配器。没有适配器的元素不能凭空猜属性。
        const bool known = element == "x264enc" || element == "nvh264enc"
                        || element == "vaapih264enc" || element == "vah264enc"
                        || element == "vah264lpenc" || element == "qsvh264enc"
                        || element == "v4l2h264enc" || element == "openh264enc";
        if (!known)
            return std::nullopt;

        EncoderConfig cfg = config;
        const auto &avail = available_rate_controls;
        const bool wanted_ok =
            std::find(avail.begin(), avail.end(), cfg.rate_control) != avail.end();
        if (!wanted_ok)
        {
            // 想要的控制模式不可用。有条兜底就降级到 CQP，没有就放弃这个元素 ——
            // 降级比拒绝好：能出画面的 CQP 远胜于"连不上"。
            if (std::find(avail.begin(), avail.end(), rc::kCqp) == avail.end())
                return std::nullopt;
            cfg.rate_control = std::string(rc::kCqp);
        }

        EncoderSpec spec{element, is_hardware(element), cfg.rate_control, {}};
        if (element == "x264enc")
            spec.props = adapt_x264(cfg);
        else if (element == "nvh264enc")
            spec.props = adapt_nvenc(cfg);
        else if (element == "vaapih264enc")
            spec.props = adapt_vaapi(cfg);
        else if (element == "vah264enc" || element == "vah264lpenc")
            spec.props = adapt_va(cfg);
        else if (element == "qsvh264enc")
            spec.props = adapt_qsv(cfg);
        else if (element == "v4l2h264enc")
            spec.props = adapt_v4l2(cfg);
        else
            spec.props = adapt_openh264(cfg);
        return spec;
    }

}  // namespace tethrlink::enc
