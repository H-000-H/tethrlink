#pragma once

namespace tethrlink::app
{

    /**
 * 跑一遍环境探测，把结论打到 stdout。返回进程退出码。
 * 全部失败也返回 0：这是诊断工具，输出本身就是结果。只有参数错误才返回
 * 非零 —— 让脚本能区分"探测结果不理想"和"我调用错了"。
 */
    auto run_probe() -> int;

}  // namespace tethrlink::app
