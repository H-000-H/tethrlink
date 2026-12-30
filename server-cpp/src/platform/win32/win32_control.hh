#pragma once

#ifdef _WIN32

namespace tethrlink::win32
{

    /**
 * Windows 端 `tethrlink-core.exe control` 入口：
 * 与 `qt-server` 界面走同一套 stdin/stdout 行式 JSON 控制协议
 * （ready / state / log / reply + start / stop / set / genpsk / quit）。
 */
    auto run_control_mode() -> int;

}  // namespace tethrlink::win32

#endif  // _WIN32
