#pragma once

namespace tethrlink::app
{

    /** 跑控制通道直到 stdin EOF 或收到 quit 命令。返回进程退出码。 */
    auto run_control_service() -> int;

}  // namespace tethrlink::app
