#include "core/config.hh"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>

#include "core/encoder_probe.hh"
#include "core/settings.hh"

namespace tethrlink::config
{
    namespace
    {

        /**
 * 从 settings 里取一个数字并当整数用。
 * parson 只有 double，所以要挡掉 NaN 和明显越界的情况 —— 直接
 * static_cast 一个 1e300 是未定义行为，而配置文件是用户可以手改的。
 */
        [[nodiscard]] auto as_int(const std::optional<double> &v) -> std::optional<int>
        {
            if (!v.has_value() || !std::isfinite(*v))
                return std::nullopt;
            if (*v < -1.0e9 || *v > 1.0e9)
                return std::nullopt;
            return static_cast<int>(*v);
        }

    }  // namespace

    /**
 * 把 settings 套进配置。只覆盖用户显式设置过、且取值合法的字段。
 * 注意 fps 的处理与其余字段略有不同：不在 kValidFps 集合里的值会被
 * 判为非法并保留默认值，而不是夹到边界。
 * codec_downgraded 会被置 true 的唯一情况是"配置要 H.265 但本机没有
 * 可用的 HEVC 编码器"。调用方据此在日志里说清楚回退原因 —— 静默回退
 * 会让用户以为自己在跑 H.265，实际是 H.264，码率表现对不上。
 */
    void apply_settings(const settings::RawSettings &raw, ServerConfig &cfg, bool *codec_downgraded)
    {
        if (const auto codec = raw.get_string("codec"); codec.has_value())
        {
            // 只认这三个字符串。拼错的 "h256" 必须回退，而不是当成 H.264 悄悄跑。
            // H.265 不能只看配置就采信：配置写 h265 而机器没有 HEVC 编码器时，
            // 管线里元素根本不存在，tlstream 照样打印"已启动"，客户端显示
            // "已连接 H.265"却一帧都收不到 —— 每层都自认为成功，极难定位。
            // 所以这里真去探测，探测不到就回退 H.264 并让调用方知道发生了回退。
            if (*codec == "h265")
            {
                if (probe::hevc_encoder_available())
                {
                    cfg.codec = proto::CodecPref::H265;
                    cfg.codec_downgraded_from = proto::CodecPref::Auto;
                }
                else
                {
                    cfg.codec = proto::CodecPref::H264;
                    cfg.codec_downgraded_from = proto::CodecPref::H265;
                    if (codec_downgraded != nullptr)
                        *codec_downgraded = true;
                }
            }
            else if (*codec == "h264")
            {
                cfg.codec = proto::CodecPref::H264;
                cfg.codec_downgraded_from = proto::CodecPref::Auto;
            }
            else if (*codec == "jpeg")
            {
                cfg.codec = proto::CodecPref::Jpeg;
                cfg.codec_downgraded_from = proto::CodecPref::Auto;
            }
            else if (*codec == "av1")
            {
                // 同 H.265 的谨慎：配置写 av1 但本机没有 AV1 编码器时必须回退，
                // 否则 tlstream 拿着不存在的元素起管线，又是"连上、全黑、日志干净"。
                if (probe::av1_encoder_available())
                {
                    cfg.codec = proto::CodecPref::Av1;
                    cfg.codec_downgraded_from = proto::CodecPref::Auto;
                }
                else
                {
                    cfg.codec = proto::CodecPref::H264;
                    cfg.codec_downgraded_from = proto::CodecPref::Av1;
                    if (codec_downgraded != nullptr)
                        *codec_downgraded = true;
                }
            }
        }

        // 开关的默认值是 true（见 config.hpp），所以这里的"读不出来"不再
        // 等价于"关掉"—— 它等价于**开启**。这比默认 false 时更危险：
        // 用户手改 `"touch_enabled": "false"`（写成字符串），宽松读取会
        // 读不出布尔 → 回退默认 → 输入依旧开着。用户以为关掉了，实际
        // 每一下触摸都还在往机器上送。
        // 所以这里交给 `settings::resolve_touch_enabled` 统一判定：它只认
        // 真正的 JSON 布尔，也顺带处理字符串形态（见该函数的注释）。
        // 两个入口（这里和 GUI 的 control.cc）必须走同一套语义，否则
        // "命令行起了是关的、GUI 起了是开的"这种差异极难查。
        cfg.touch_enabled = settings::resolve_touch_enabled(raw);
        cfg.adapt_fps = settings::resolve_adapt_fps(raw);

        if (const auto fps = as_int(raw.get_number("fps")); fps.has_value())
        {
            const auto &valid = settings::kValidFps;
            if (std::find(valid.begin(), valid.end(), *fps) != valid.end())
                cfg.fps = *fps;
            // 非法值保持默认，调用方可通过 fps_was_rejected() 判断（见下）
        }

        // JPEG 质量与监听端口都是用户在界面上会改的东西，不读回来就会出现
        // "改完重启又变回去"—— 界面有控件、后端不认，比没有控件更误导。
        if (const auto q = as_int(raw.get_number("quality"));
            q.has_value() && *q >= 40 && *q <= 100)
        {
            cfg.quality = *q;
        }
        if (const auto p = as_int(raw.get_number("port"));
            p.has_value() && *p >= 1024 && *p <= 65535)
        {
            cfg.port = static_cast<std::uint16_t>(*p);
        }
    }

    /**
 * 判断 settings 里的帧率是否因非法被丢弃。
 * 单独暴露出来是为了让控制层能在日志里说清楚"你选的这档没用上"，
 * 而不是让用户对着一个纹丝不动的滑块猜。
 */
    [[nodiscard]] auto fps_was_rejected(const settings::RawSettings &raw) -> bool
    {
        const auto fps = as_int(raw.get_number("fps"));
        if (!fps.has_value())
            return false;  // 没设置过不算被拒
        const auto &valid = settings::kValidFps;
        return std::find(valid.begin(), valid.end(), *fps) == valid.end();
    }

    /** 编码枚举转字符串。界面和日志共用这一处转换。 */
    [[nodiscard]] auto codec_name(proto::CodecPref codec) noexcept -> std::string_view
    {
        switch (codec)
        {
        case proto::CodecPref::H264: return "H.264";
        case proto::CodecPref::H265: return "H.265";
        case proto::CodecPref::Jpeg: return "JPEG";
        case proto::CodecPref::Av1: return "AV1";
        case proto::CodecPref::Auto: return "自动";
        }
        return "未知";
    }

    /**
 * 编码枚举转 settings.json 里的字符串。与 apply_settings 的解析必须互逆 ——
 * 不互逆的后果是"存下去 A、读回来 B"，而两边看起来都合法，最难查。
 */
    [[nodiscard]] auto codec_setting_value(proto::CodecPref codec) noexcept -> std::string_view
    {
        switch (codec)
        {
        case proto::CodecPref::H265: return "h265";
        case proto::CodecPref::Jpeg: return "jpeg";
        case proto::CodecPref::Av1: return "av1";
        case proto::CodecPref::H264:
        case proto::CodecPref::Auto:
        default: return "h264";
        }
    }

}  // namespace tethrlink::config
