# TethrLink C++ 编码规范

适用于仓库内全部 C++23 代码：`server-cpp/`、`qt-server/`、`qt-client/`。

## 零、四条铁律

1. **禁止轮询与延时等待**（§7）：任何需要等待事件、状态变化或同步的地方一律用事件驱动 / 阻塞原语（`poll`、`WSAPoll`、`eventfd`、`timerfd`、`condition_variable`、信号回调），严禁 `sleep` + 轮询或忙等 `yield` 循环。
2. **错误用返回值表达**（§5）：统一 `pse::Result`，不抛异常。
3. **资源一律 RAII 持有**（§4）：fd 用 `UniqueFd`、堆对象用智能指针、同步用 `lock_guard`/`unique_lock`。
4. **热路径零分配、空间换时间**（§6）：高频路径（视频分片、加解密、250Hz 触控）优先编译期 `consteval` 查表、固定大小数组 + 位图与对象/上下文复用，避免堆分配、红黑树与字符串哈希。

## 一、语言与工具链

- **标准**：C++23（`CMAKE_CXX_STANDARD 23`），Linux 默认 Clang，Windows 支持 MSVC / MinGW-w64。
- **格式化**：严格以根目录 `.clang-format` 为准（LLVM 基底 + Allman 大括号 + 4 空格 + 列宽 100 + `RemoveBracesLLVM: true`），改动后必须执行 `clang-format -i`。
- **编译要求**：`-Wall -Wextra -Wpedantic`，**新增与修改的代码必须零警告**。
- **验证**：改动后必须跑通 `ctest --test-dir server-cpp/build --output-on-failure`；涉及跨平台协议或 `win32/` 时同步验证 `server-cpp/build-win`。

## 二、排版与命名

| 项 | 规则 | 示例 |
|---|---|---|
| 大括号 | Allman（另起一行）；单语句 `if/for/while` 去大括号但另起一行缩进 | 由 `clang-format` 自动维护 |
| 命名空间 | 全小写，内部缩进 4 格，结尾加注释 | `}  // namespace tethrlink::net` |
| 类型 / 枚举 | `PascalCase` | `RudpTunnel`, `ErrorKind::Malformed` |
| 函数 / 变量 | `snake_case`；成员变量尾下划线 | `send_frame`, `udp_fd_` |
| 常量 | `k` + `PascalCase` | `kRudpMaxDatagram`, `kHidToEvdevLut` |
| 函数签名 | 尾置返回类型；无副作用查询标 `[[nodiscard]]` / `noexcept` | `[[nodiscard]] auto valid() const noexcept -> bool` |
| 文件与头 | `.hh` / `.cc`，`#pragma once`，匿名 namespace 放内部辅助 | `rudp_tunnel.hh`, `rudp_tunnel.cc` |

Include 顺序：系统头 → C 标准库 → C++ 标准库 → 项目头（组间空行、组内字典序）。

## 三、目录与职责边界

- `server-cpp/src/platform/{linux,win32}/`：OS 专属采集、编码、输入、加密与系统集成。
- `server-cpp/src/session/`：跨平台会话编排、握手、ABR 统计循环。
- `server-cpp/src/net/`：传输协议、STUN/打洞、RUDP、发现/音频/剪贴板。
- `server-cpp/src/proto/` & `core/`：协议常量、编解码、配置、工具原语。

避免单个 `.cc` 无限制膨胀；公共协议常量只允许定义在 [`server-cpp/src/core/constants.hh`](server-cpp/src/core/constants.hh)。

## 四、所有权与生命周期

- Linux 文件描述符统一用 `UniqueFd`（`core/unique_fd.hh`），禁止裸 `int` 在多分支早退中手写 `close()` 泄漏。
- 持有系统句柄或线程的类删除拷贝构造/赋值，若支持移动须在源对象置安全空态（`fd_ = -1`、`ptr_ = nullptr`）。
- 跨线程回调（如 `RudpTunnel::set_on_input`）必须在目标对象销毁前加锁注销，确保返回时无在途调用，杜绝悬空引用。
- 构造可能失败的类型提供静态工厂返回 `Result<T>`，避免暴露半初始化对象。

## 五、错误处理

- 统一使用 `Result<T> = pse::Result<T, Error>` 与 `Status = pse::Result<void, Error>`（`core/expected.hh`）。
- 错误类别收敛为 5 种：`Malformed`、`Missing`、`TooShort`、`Io`、`Internal`（通过对应辅助函数构造）。
- 外部输入（网络包、D-Bus 返回、配置文件）必须先验长与验签再解析；单帧畸形只丢弃该帧，不无故断会话。
- 可恢复失败禁止静默吞掉，必须打限流且具区分度的日志。

## 六、热路径性能、日志与注释

- **空间换时间**：固定键域映射（如 256 项 HID 键码表、16 槽触控状态、固定环形表）优先用 `constexpr std::array` + 硬件位运算（`std::countr_zero`），替代运行时长 `switch` 与动态哈希表。
- **上下文复用**：加解密/HMAC 热路径通过 `thread_local` 缓存 `EVP_CIPHER_CTX` / `EVP_MAC_CTX` 及轮密钥，仅在会话密钥变化时重新初始化。
- **日志**：统一 `std::format` / `std::println`，高频路径做限流（前 N 次 + 每 M 次）。
- **注释**：解释「为什么这么写」与「实测踩过的坑（现象 → 根因 → 结论）」，不要复述显而易见的代码，改动行为时同步更新注释。

## 七、禁止轮询（事件驱动优先）★

严禁任何形式的 `sleep` + 状态检查循环或忙等自旋。等待外部事件统一使用 OS 事件原语：

| 等待目标 | 正确原语 |
|---|---|
| Socket / 管道 / 多路复用 | `poll` / `epoll`（Linux）、`WSAPoll` / `WSAWaitForMultipleEvents`（Windows） |
| 延迟触发 / 定时 / 超时 | `timerfd` + `poll`、`std::condition_variable::wait_for` |
| 跨线程立即唤醒 | `eventfd`（Linux）、`WSAEvent`（Windows）、`cv.notify_*` |
| 文件变化 / 子进程退出 | `inotify`、`pidfd_open` + `poll` |
| 剪贴板变化（Linux） | X11/XWayland **XFixes 3.0** `XFixesSelectSelectionInput` + ICCCM `xcb_convert_selection` |
| 系统设置 / 显示变化 | GSettings `changed` 信号、D-Bus 信号 |

> **真实教训**：早期剪贴板每 400ms `posix_spawn("wl-paste")` 轮询，导致 Mutter 每 400ms 触发一次 `restacked` 断言——表现为 Dock 周期性抖动、输入法预编辑被清空、打字只出第一个字。现已全面事件驱动化，无任何获批的轮询例外。

## 八、子进程规范（仅限确需外部命令时）

- 使用 `posix_spawnp`，禁止在多线程进程内 `fork()`。
- 显式构造干净环境变量或关闭无关 fd（全部 socket 均需 `SOCK_CLOEXEC`），显式重定向标准流，防止子进程继承监听套接字或管道卡死。
