#include "app/stream_process.hh"

#include <cstdio>
#include <cstring>

#ifndef _WIN32
#include "platform/linux/gst_stream_pipeline.hh"
#endif

namespace tethrlink::stream
{

    auto parse_stats_line(std::string_view line) -> std::optional<StreamStats>
    {
        static constexpr std::string_view kMark{"tlstream: "};
        if (!line.starts_with(kMark))
            return std::nullopt;
        char buf[512];
        if (line.size() >= sizeof(buf))
            return std::nullopt;
        std::memcpy(buf, line.data(), line.size());
        buf[line.size()] = '\0';

        StreamStats st{};
        unsigned long long frames_total = 0;
        const int head = std::sscanf(buf, "tlstream: %d fps, %lf Mbps, %llu frames total", &st.fps,
                                     &st.mbps, &frames_total);
        if (head != 3)
            return std::nullopt;
        st.frames_total = frames_total;

        const std::string_view tail{buf};
        auto find_value = [&tail](std::string_view label) -> std::optional<std::string_view> {
            const auto at = tail.find(label);
            if (at == std::string_view::npos)
                return std::nullopt;
            return tail.substr(at + label.size());
        };

        if (auto v = find_value("阻塞 "))
        {
            double ms = 0.0;
            unsigned long long n = 0;
            if (std::sscanf(std::string(*v).c_str(), "%lf ms/%llu", &ms, &n) == 2)
            {
                st.stall_ms = ms;
                st.stalls = n;
            }
        }
        if (auto v = find_value("最长 "))
        {
            double ms = 0.0;
            if (std::sscanf(std::string(*v).c_str(), "%lf ms", &ms) == 1)
                st.peak_stall_ms = ms;
        }
        if (auto v = find_value("丢弃 "))
        {
            unsigned long long n = 0;
            if (std::sscanf(std::string(*v).c_str(), "%llu", &n) == 1)
                st.dropped = n;
        }
        if (auto v = find_value("源帧 "))
        {
            unsigned long long n = 0;
            if (std::sscanf(std::string(*v).c_str(), "%llu", &n) == 1)
                st.sources = n;
        }
        return st;
    }

    auto encoder_fragment(const std::optional<enc::EncoderSpec> &spec) -> std::string
    {
        if (!spec)
            return {};
        return spec->to_pipeline_fragment();
    }

    StreamProcess::StreamProcess(std::unique_ptr<GstStreamPipeline> pipeline) noexcept
        : pipeline_(std::move(pipeline))
    {
    }

    StreamProcess::~StreamProcess() = default;
    StreamProcess::StreamProcess(StreamProcess &&other) noexcept = default;
    auto StreamProcess::operator=(StreamProcess &&other) noexcept -> StreamProcess & = default;

    auto StreamProcess::spawn(const StreamSpec &spec) -> Result<StreamProcess>
    {
#ifndef _WIN32
        auto made = GstStreamPipeline::start(spec);
        if (!made.is_ok())
            return pse::err(std::move(made).error());
        return pse::ok(StreamProcess(std::move(*made)));
#else
        (void)spec;
        return pse::err(io_error("Windows 原生视频采集管线尚未实现"));
#endif
    }

    auto StreamProcess::alive() const noexcept -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->alive();
#else
        return false;
#endif
    }

    void StreamProcess::terminate() noexcept
    {
#ifndef _WIN32
        if (pipeline_)
            pipeline_->stop();
#endif
    }

    auto StreamProcess::set_bitrate(int kbps) -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->set_bitrate(kbps);
#else
        (void)kbps;
        return false;
#endif
    }

    auto StreamProcess::set_quality(int quality) -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->set_quality(quality);
#else
        (void)quality;
        return false;
#endif
    }

    auto StreamProcess::request_keyframe() -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->request_keyframe();
#else
        return false;
#endif
    }

    auto StreamProcess::set_privacy(bool on) -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->set_privacy(on);
#else
        (void)on;
        return false;
#endif
    }

    auto StreamProcess::set_input_allowed(bool on) -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->set_input_allowed(on);
#else
        (void)on;
        return false;
#endif
    }

    auto StreamProcess::next_event(StreamEvent &out) -> bool
    {
#ifndef _WIN32
        return pipeline_ != nullptr && pipeline_->next_event(out);
#else
        (void)out;
        return false;
#endif
    }

    void StreamProcess::cancel_events() noexcept
    {
#ifndef _WIN32
        if (pipeline_)
            pipeline_->cancel_events();
#endif
    }

}  // namespace tethrlink::stream
