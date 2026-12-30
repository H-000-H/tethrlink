#include "core/preflight.hh"

namespace tethrlink::preflight
{

    auto probe_encoders(const ElementFinder &finder, std::span<const std::string_view> candidates)
        -> std::vector<std::string>
    {
        std::vector<std::string> available;
        if (!finder)
            return available;  // 没给 finder 就是"什么都探不出来"，不是"全都可用"
        available.reserve(candidates.size());
        for (const auto name : candidates)
            if (finder(name))
                available.emplace_back(name);
        return available;
    }

    auto format_preflight(std::string_view gst_version, std::string_view plugin_path,
                          const std::vector<std::string> &available) -> std::string
    {
        std::string out;
        out += "TethrLink preflight\n";
        out += "  GStreamer version : ";
        out += gst_version;
        out += "\n";
        out += "  Plugin path       : ";
        out += plugin_path;
        out += "\n";
        out += "  H.264 encoders    : ";
        if (available.empty())
        {
            out += "none found — "
                   "WARNING: H.264 streaming will not work. "
                   "Install gstreamer1.0-plugins-ugly (x264enc).";
            return out;
        }
        bool first = true;
        for (const auto &name : available)
        {
            if (!first)
                out += ", ";
            first = false;
            out += name;
        }
        return out;
    }

}  // namespace tethrlink::preflight
