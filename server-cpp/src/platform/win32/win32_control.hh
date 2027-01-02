#pragma once

#ifdef _WIN32

#include <string>

namespace tethrlink::win32
{

    /**
 * Windows 端 `tethrlink-core.exe control` 入口：
 * 与 `qt-server` 界面走同一套 stdin/stdout 行式 JSON 控制协议
 * （ready / state / log / reply + start / stop / set / genpsk / quit）。
 */
    auto run_control_mode() -> int;

    /** GUI 控制后端中继：请求系统服务在活动会话 Default 桌面以 SYSTEM 拉起 worker 并转发 stdin/stdout。 */
    auto run_control_relay_mode() -> int;

    /** 系统服务拉起的 SYSTEM worker 入口：把命名管道接到 stdin/stdout 后复用 run_control_mode()。 */
    auto run_control_pipe_worker(const std::wstring &pipe_name) -> int;

}  // namespace tethrlink::win32

#endif  // _WIN32
