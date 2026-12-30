#pragma once

#include <cstdint>

namespace tethrlink::app
{

    /**
 * 三个服务的默认端口，对应默认主端口 51137 的 P+1/P+2/P+3。
 * 注意音频是 +3 不是 +1：51138 早已被测速端点占用（历史上还常被上一次
 * 会话的遗留进程占着），所以音频排到了 +3。
 */
    inline constexpr std::uint16_t kDefaultSpeedtestPort = 51138;
    inline constexpr std::uint16_t kDefaultClipboardPort = 51139;
    inline constexpr std::uint16_t kDefaultAudioPort = 51140;

    /** 跑剪贴板通道直到收到 SIGINT/SIGTERM。返回进程退出码。 */
    auto run_clipboard_service(std::uint16_t port) -> int;

    /** 跑音频通道。返回进程退出码。 */
    auto run_audio_service(std::uint16_t port) -> int;

    /** 跑测速端点。返回进程退出码。 */
    auto run_speedtest_service(std::uint16_t port) -> int;

}  // namespace tethrlink::app
