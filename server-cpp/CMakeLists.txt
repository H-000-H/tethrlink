cmake_minimum_required(VERSION 3.25)

# ── 工具链：clang ───────────────────────────────────────────────────────────
#
# 必须在 `project()` **之前**设。CMake 在执行 project() 时就完成了编译器
# 探测，之后再 set 只是改了个变量，构建仍旧用探测到的那个 —— 而且不会
# 报任何错，很容易以为已经换过去了。
#
# `if(NOT DEFINED)` 让命令行能覆盖：`-DCMAKE_CXX_COMPILER=g++` 仍有效，
# 方便做"两个编译器各编一遍"的对照验证。
#
# 为什么选 clang 而不是继续用 gcc：
#   · 本工程大量用 `std::expected` + `std::print`（C++23）。clang 23 的
#     诊断信息带完整的 note 链，gcc 在模板实例化失败时常常只给一行
#     "required from here" 就不再展开；
#   · 同一份代码 clang 的告警更细（-Wshadow 在捕获列表上也生效）；
#   · clang-format / clang-tidy 与编译器同源，格式与诊断的"同一套世界观"，
#     不会出现"格式化器认为对、编译器认为错"的撕裂。
if(NOT CMAKE_HOST_WIN32 AND NOT CMAKE_TOOLCHAIN_FILE)
    if(NOT DEFINED CMAKE_C_COMPILER)
        set(CMAKE_C_COMPILER clang)
    endif()
    if(NOT DEFINED CMAKE_CXX_COMPILER)
        set(CMAKE_CXX_COMPILER clang++)
    endif()
endif()

# parson 是 C 代码，所以 LANGUAGES 里必须带上 C。
# 单独为它开 C 语言：混在一起编译会让 parson.c 被当成 C++，
# 而它在 C++ 下有几处（隐式 void* 转换之类）编译不过。
project(tethrlink-server
    VERSION 0.1.0
    DESCRIPTION "TethrLink 服务端（C++ 重写，逐步从 Python 迁移）"
    LANGUAGES C CXX)

# 版本号：优先命令行传入（发布流水线按 tag 注入），否则读仓库根目录 VERSION。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION")
if(NOT DEFINED TETHRLINK_VERSION)
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../VERSION" _tl_ver LIMIT_COUNT 1)
    string(STRIP "${_tl_ver}" TETHRLINK_VERSION)
    if(TETHRLINK_VERSION STREQUAL "")
        set(TETHRLINK_VERSION "0.0.0")
    endif()
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# 要标准库行为一致，不要 gnu++23 的方言扩展
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# 剪贴板同步：编译期开关，默认开。
#
# 实现是 X11/XFixes 常驻事件驱动（libxcb + xcb-xfixes），零 posix_spawn、
# 零定时轮询：一条 xcb 连接贯穿读、写、等待变化，XWayland 把 Wayland
# 剪贴板桥接成 X11 CLIPBOARD，因此 GNOME/mutter 下也能收到事件。
# 旧实现每 400ms spawn 一个 wl-paste 导致 mutter restack 断言 / Dock 抖 /
# 输入法预编辑串被丢弃，已彻底移除（见 STYLE.md §7）。
# 安全阀：cmake -DTETHRLINK_ENABLE_CLIPBOARD=OFF .. 可不编译这条链路。
option(TETHRLINK_ENABLE_CLIPBOARD "编译剪贴板同步（X11 XFixes 事件驱动）" ON)

if(WIN32)
    # ── Windows 原生低延迟镜像服务端（单进程、零外部 DLL 依赖）──────────────
    # 复用全仓跨平台协议/握手/RUDP/几何模块，底层直连 DXGI + D3D11 + Media
    # Foundation 硬件编码 + Windows CNG (BCrypt) + SendInput / InjectTouchInput。
    set(PARSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/json")
    add_library(parson STATIC "${PARSON_DIR}/parson.c")
    target_include_directories(parson PUBLIC "${PARSON_DIR}")
    if(NOT MSVC)
        target_compile_options(parson PRIVATE -w)
    endif()

    add_executable(tethrlink-server
        src/proto/input_protocol.cc
        src/proto/protocol_ext.cc
        src/proto/input_dispatch.cc
        src/core/geometry.cc
        src/core/json_store.cc
        src/net/ipv4.cc
        src/net/handshake.cc
        src/net/aux_channel.cc
        src/net/opus_codec.cc
        src/net/rudp.cc
        src/platform/host_platform.cc
        src/platform/win32/win32_crypto.cc
        src/platform/win32/win32_fingerprint.cc
        src/platform/win32/win32_capture.cc
        src/platform/win32/win32_virtual_display.cc
        src/platform/win32/win32_encoder.cc
        src/platform/win32/win32_input.cc
        src/platform/win32/win32_clipboard.cc
        src/platform/win32/win32_audio.cc
        src/platform/win32/win32_rudp.cc
        src/platform/win32/win32_discovery.cc
        src/platform/win32/win32_backlight.cc
        src/platform/win32/win32_server.cc
        src/platform/win32/win32_control.cc
        src/platform/win32/win32_autostart.cc
        src/platform/win32/win32_main.cc
    )
    target_include_directories(tethrlink-server PRIVATE src)
    target_compile_definitions(tethrlink-server PRIVATE
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        NOMINMAX
        UNICODE
        TETHRLINK_VERSION="${TETHRLINK_VERSION}"
    )
    target_link_libraries(tethrlink-server PRIVATE
        parson
        d3d11
        dxgi
        mfplat
        mfuuid
        mf
        strmiids
        ws2_32
        bcrypt
        user32
        advapi32
        wtsapi32
        userenv
        shell32
        avrt
        winmm
        iphlpapi
        ole32
        oleaut32
        wbemuuid
        gdi32
    )
    set(OPUS_ROOT "" CACHE PATH "Windows 静态 libopus 安装前缀（含 include/opus 与 lib/opus.lib）")
    if(OPUS_ROOT AND EXISTS "${OPUS_ROOT}/include/opus/opus.h")
        find_library(WIN32_OPUS_LIB NAMES opus libopus PATHS "${OPUS_ROOT}/lib" NO_DEFAULT_PATH)
        if(WIN32_OPUS_LIB)
            target_include_directories(tethrlink-server PRIVATE "${OPUS_ROOT}/include")
            target_link_libraries(tethrlink-server PRIVATE "${WIN32_OPUS_LIB}")
            target_compile_definitions(tethrlink-server PRIVATE TETHRLINK_HAVE_OPUS=1)
            message(STATUS "Windows 音频编码：Opus 已启用 (${WIN32_OPUS_LIB})")
        endif()
    endif()
    set_target_properties(tethrlink-server PROPERTIES OUTPUT_NAME "tethrlink-core")
    if(MINGW)
        target_compile_options(tethrlink-server PRIVATE -Wall -Wextra -Wpedantic)
        # 静态链接 MinGW 运行时，生成单个免依赖 tethrlink-core.exe
        target_link_libraries(tethrlink-server PRIVATE stdc++exp)
        target_link_options(tethrlink-server PRIVATE -static -static-libgcc -static-libstdc++)
    elseif(MSVC)
        target_compile_options(tethrlink-server PRIVATE /W4 /utf-8)
    endif()
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-video-1.0 gstreamer-app-1.0)
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET libcrypto)
pkg_check_modules(XCB REQUIRED IMPORTED_TARGET xcb xcb-xfixes)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(LIBEI REQUIRED IMPORTED_TARGET libei-1.0)
# Opus：音频链路压缩（PCM 1.5Mbps → Opus ~96kbps）。找不到就退回裸 PCM。
pkg_check_modules(OPUS IMPORTED_TARGET opus)

# ── JSON 模块（src/json）────────────────────────────────────────────────────
set(PARSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/json")
add_library(parson STATIC "${PARSON_DIR}/parson.c")
target_include_directories(parson PUBLIC "${PARSON_DIR}")
target_compile_options(parson PRIVATE -w)

# ── 核心库 ──────────────────────────────────────────────────────────────────
# 拆成库的原因：测试要链接同一批源文件，但不能带 main()。
# 迁移期的每个模块都应该能单独链接、单独测。
add_library(tlcore STATIC
    src/proto/input_protocol.cc
    src/proto/protocol_ext.cc
    src/proto/input_dispatch.cc
    src/core/geometry.cc
    src/core/frame_auth.cc
    src/net/ipv4.cc
    src/net/link.cc
    src/core/host_fingerprint.cc
    src/core/metrics.cc
    src/core/preflight.cc
    src/core/json_store.cc
    src/core/fs_util.cc
    src/core/settings.cc
    src/core/config.cc
    src/core/encoder_probe.cc
    src/core/encoder.cc
    src/core/display_detect.cc
    src/core/capture_encoder.cc
    src/core/profiles.cc
    src/core/privacy.cc
    src/net/p2p.cc
    src/net/rudp.cc
    src/net/discovery.cc
    src/net/udp_channel.cc
    src/net/rudp_tunnel.cc
    src/net/aux_channel.cc
    src/net/audio_capture.cc
    src/net/audio_server.cc
    src/net/opus_codec.cc
    src/net/speedtest_server.cc
    src/net/handshake.cc
    src/net/tcp_metrics.cc
    src/core/refresh_boost.cc
    src/core/local_hotkey.cc
    src/core/audio_mute.cc
    src/platform/host_platform.cc
)

if(TETHRLINK_ENABLE_CLIPBOARD)
    # 只有开关打开时才编译这两份，并把宏传给所有下游（server_core / services）。
    target_sources(tlcore PRIVATE
        src/net/clipboard_server.cc
        src/net/clipboard_system.cc)
    target_link_libraries(tlcore PUBLIC PkgConfig::XCB)
    target_compile_definitions(tlcore PUBLIC TETHRLINK_ENABLE_CLIPBOARD=1)
    message(STATUS "剪贴板同步：开启（X11 XFixes 事件驱动，零 spawn）")
else()
    message(STATUS "剪贴板同步：关闭（-DTETHRLINK_ENABLE_CLIPBOARD=ON 可开）")
endif()

target_include_directories(tlcore PUBLIC src)
target_link_libraries(tlcore PRIVATE PkgConfig::OPENSSL)
if(OPUS_FOUND)
    target_link_libraries(tlcore PUBLIC PkgConfig::OPUS)
    target_compile_definitions(tlcore PUBLIC TETHRLINK_HAVE_OPUS=1)
    message(STATUS "音频编码：Opus 可用（${OPUS_VERSION}）")
else()
    message(STATUS "音频编码：未找到 libopus，退回裸 PCM")
endif()
# GIO / GStreamer 是 PUBLIC：display_detect 与 capture_encoder 的头文件虽然
# 不暴露 GVariant / GstElement，但它们的 .cc 需要，而链接期测试也要能解析
# 这些符号（config_test 之外的模块会间接引用到）。
target_link_libraries(tlcore PUBLIC PkgConfig::GIO PkgConfig::GST)
# udp_channel 的 PunchWaiter 用 std::thread。glibc 2.34 起 pthread 已并入
# libc，但显式声明一下，换环境（musl、老发行版）时不用再回来改。
find_package(Threads REQUIRED)
target_link_libraries(tlcore PRIVATE Threads::Threads)
# parson 是 PUBLIC：json_store.hpp 里 `Value` 的删除器要碰到 raw 指针，
# 但完整定义只在 .cc 里用 —— 所以这里其实可以是 PRIVATE，
# 但头文件里 forward-declare 了 json_value_t，链接期仍需要它。
target_link_libraries(tlcore PUBLIC parson)

target_compile_options(tlcore PRIVATE
    -Wall -Wextra -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Wcast-align
    -Wunused
    -Woverloaded-virtual
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
)

target_compile_definitions(tlcore PRIVATE _GLIBCXX_ASSERTIONS)

# ── 会话与平台后端层 ──────────────────────────────────────────────────────────
# 将平台差异（Linux GNOME/Mutter/libei vs 未来 Windows IddCx/DXGI/SendInput）
# 收到 platform/ 下统一接口之后，并与 session/ 里的握手、ABR、连接编排解耦。
if(WIN32)
    set(TETHRLINK_PLATFORM_BACKEND_SOURCES
        # Windows 原生采集与输入后端扩展分支（IddCx / DXGI / SendInput）：
        src/platform/win32/win32_backend.cc
        src/app/stream_process.cc
        src/app/desktop_bridge.cc
    )
    set(TETHRLINK_PLATFORM_LIBS)
else()
    set(TETHRLINK_PLATFORM_BACKEND_SOURCES
        src/app/stream_process.cc
        src/app/dbus_util.cc
        src/app/virtual_display.cc
        src/app/desktop_bridge.cc
        src/platform/linux/gst_stream_pipeline.cc
        src/platform/linux/rd/rd_session.cc
        src/platform/linux/rd/rd_eis.cc
        src/platform/linux/rd/rd_pointer.cc
        src/platform/linux/rd/rd_touch_keyboard.cc
        src/platform/linux/click_feedback.cc
        src/platform/linux/sleep_inhibitor.cc
        src/platform/linux/gnome_lock_screen.cc
        src/platform/linux/display_wake.cc
    )
    set(TETHRLINK_PLATFORM_LIBS PkgConfig::GIO PkgConfig::GST PkgConfig::OPENSSL PkgConfig::LIBEI PkgConfig::XCB PkgConfig::CAIRO pthread)
endif()

add_library(tlcore_session STATIC
    src/core/server_core.cc
    src/session/handshake_handler.cc
    src/session/stream_stats_runner.cc
    src/session/client_session.cc
    ${TETHRLINK_PLATFORM_BACKEND_SOURCES}
)
target_link_libraries(tlcore_session PUBLIC tlcore ${TETHRLINK_PLATFORM_LIBS})

# 会话控制调度：优先用 Boost.Asio awaitable 真实协程（co_spawn/co_await/co_return），
# 未安装 Boost>=1.80 的平台回退到标准库 std::jthread 串行队列（接口一致）。
find_package(Boost 1.80 QUIET CONFIG)
if(Boost_FOUND)
    if(TARGET Boost::headers)
        target_link_libraries(tlcore_session PUBLIC Boost::headers)
    else()
        target_include_directories(tlcore_session SYSTEM PUBLIC ${Boost_INCLUDE_DIRS})
    endif()
    target_compile_definitions(tlcore_session PUBLIC TETHRLINK_HAVE_BOOST_ASIO=1)
    message(STATUS "会话控制调度：Boost.Asio awaitable 协程（Boost ${Boost_VERSION}）")
else()
    message(STATUS "会话控制调度：标准库 SerialWorker（未找到 Boost >= 1.80）")
endif()

# 把 tlstream / desktop-bridge 的产物路径注入进来：
# `stream_process.cc` 里那句 "TETHRLINK_TLSTREAM_BIN" 只在安装后才对，
# 开发时用构建树里的同一批二进制。
set(TLSTREAM_BUILD_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../server/tlstream/tlstream"
    CACHE FILEPATH "tlstream 二进制（开发时用构建产物）")

# ── 桌面桥：纯 C++ / GDBus，无 FFI ────────────────────────────────────────
#
# ## 这条链路的三次形态
#
#   1. `spawn desktop-bridge serve` 子进程 + socketpair + SCM_RIGHTS
#      —— 收尾靠父子进程间的约定：父进程崩了子进程带着 mutter 会话变孤儿，
#      桌面留下幻影显示器，下一次连接撞上未销毁的虚拟屏。
#   2. `libtethrlink_bridge.a`（Rust/zbus）静态直链
#      —— 收尾变成同步返回，但输入一直不通：三层线程模型（tokio runtime +
#      输入读线程 + 会话锁）里任一层状态机出错都表现为"输入没反应"，而且
#      D-Bus 失败被 `unwrap_or(false)` 吞掉，日志干干净净。
#   3. **纯 C++ + GDBus**（当前）
#      —— 编排层只有一条线程跑输入读循环，注入方法返回 `bool` 且第一次
#      失败就把 stream 路径打出来。拆成三个小模块：
#
#        dbus_util        GDBus 调用 / 内省 / 错误翻译
#        remote_desktop   输入注入会话（指针/按钮/滚轮/键盘/触摸）
#        virtual_display  ScreenCast 虚拟屏（建/拆/清扫）
#
# ## 依赖
#
# 只要 gio-2.0 + gio-unix-2.0（上面已经 `pkg_check_modules(GIO ...)` 过了）。
# 不再需要 Rust 工具链、不再需要 cargo build、不再有静态库路径要对齐 ——
# 那几处"改了没生效"的历史坑一并消失。
#
# ★ pthread 仍然要显式链接：`std::thread` 是桥的输入读线程本体
#   （glibc 2.34 之后 libpthread 并进了 libc，但显式链接无害，而且老发行版
#   还需要它）。
set(BRIDGE_SYSTEM_LIBS pthread)
target_link_libraries(tlcore_session PUBLIC PkgConfig::GIO ${BRIDGE_SYSTEM_LIBS})

target_compile_options(tlcore_session PRIVATE
    -Wall -Wextra -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Wcast-align
    -Wunused
    -Woverloaded-virtual
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
)
target_compile_definitions(tlcore_session PRIVATE _GLIBCXX_ASSERTIONS)

# ── 可执行程序 ──────────────────────────────────────────────────────────────
# 放在 tlcore_session 之后：CMake 要求 target_link_libraries 引用的目标
# **先定义后使用**，否则 configure 阶段直接报 "Cannot specify link libraries
# for target tethrlink-server which is not built by this project"。
#
# services.cc 是"组装层"（把已迁完的服务接成子命令），只属于主程序，
# 不进 tlcore —— 测试不需要它，也不需要它带来的 posix_spawn 依赖。
#
# server_backend.cc 从阶段 5 起进主程序：它把会话层接成控制通道的
# Backend，是 `control` 子命令能真正推流的关键。
add_executable(tethrlink-server
    src/main.cc
    src/app/services.cc
    src/app/control.cc
    src/app/control_main.cc
    src/app/server_backend.cc
    src/app/probe_main.cc
)

target_link_libraries(tethrlink-server PRIVATE
    tlcore_session
    PkgConfig::GIO
    PkgConfig::GST
)

# ★ 产物名必须和 qt-server 的同名目标区分开。
#
# `tethrlink-server` 这个名字**已经属于 Qt 界面**：它的 .desktop 里
# `Exec=tethrlink-server`、图标名叫 tethrlink-server、install.sh 也装到
# `$prefix/bin/tethrlink-server`。如果后端也输出这个名字，两者装到同一
# 目录下就会互相覆盖 —— 而且更隐蔽的后果是：界面用 QProcess 按名字
# 找后端时，会找到**界面自己**，然后递归启动自己，症状是进程数暴涨
# 而界面永远连不上。
#
# 所以后端产物叫 `tethrlink-core`，与现有数据目录 /usr/local/lib/tethrlink
# 的语义一致：core 是服务端核心，server 是界面外壳。
set_target_properties(tethrlink-server PROPERTIES OUTPUT_NAME "tethrlink-core")

# 不用 -Werror：迁移期会有大量"读了但暂时没用"的变量，
# 那属于还没写完，不值得为它中断构建。
target_compile_options(tethrlink-server PRIVATE
    -Wall -Wextra -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Wcast-align
    -Wunused
    -Woverloaded-virtual
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
)

target_compile_definitions(tethrlink-server PRIVATE
    _GLIBCXX_ASSERTIONS
    TETHRLINK_VERSION="${TETHRLINK_VERSION}")

# ── 测试 ────────────────────────────────────────────────────────────────────
enable_testing()

# 访客过滤：USB 网段判定
add_executable(link_test tests/link_test.cc)
target_link_libraries(link_test PRIVATE tlcore)
target_compile_options(link_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME link_test COMMAND link_test)

# 配置解析：逐字段回退、非法帧率不夹值、编码枚举往返
add_executable(config_test tests/config_test.cc)
target_link_libraries(config_test PRIVATE tlcore)
target_compile_options(config_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME config_test COMMAND config_test)

# 握手解析：魔数长度、设备名清理顺序、扩展块不被吞进设备名、分片到达
add_executable(handshake_test tests/handshake_test.cc)
target_link_libraries(handshake_test PRIVATE tlcore)
target_compile_options(handshake_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME handshake_test COMMAND handshake_test)

# tlstream 统计行解析：跨语言契约（Python 版抓同一行），错了解析会静默
# 失败，表现是界面 fps 恒为 0 —— 所以值得单独测。
add_executable(stream_stats_test tests/stream_stats_test.cc)
target_link_libraries(stream_stats_test PRIVATE tlcore_session)
target_compile_options(stream_stats_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME stream_stats_test COMMAND stream_stats_test)

# 声音路由：虚拟声卡的建/拆命令序列。漏任何一步的症状都是"某处没声音"，
# 肉眼和日志都很难定位 —— 所以按命令序列测。
add_executable(audio_route_test tests/audio_route_test.cc)
target_link_libraries(audio_route_test PRIVATE tlcore)
target_compile_options(audio_route_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME audio_route_test COMMAND audio_route_test)

# 采集尺寸推导：同一份配置换设备后必须仍然成立（参数与面板无关）。
add_executable(geometry_test tests/geometry_test.cc)
target_link_libraries(geometry_test PRIVATE tlcore)
target_compile_options(geometry_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME geometry_test COMMAND geometry_test)

# 标准库串行工作队列：FIFO/异常隔离/flush
add_executable(serial_worker_test tests/serial_worker_test.cc)
target_link_libraries(serial_worker_test PRIVATE tlcore)
target_compile_options(serial_worker_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME serial_worker_test COMMAND serial_worker_test)

# 会话控制协程调度器：非阻塞投递/FIFO/异常隔离/flush
add_executable(session_control_test tests/session_control_test.cc)
target_link_libraries(session_control_test PRIVATE tlcore_session)
target_compile_options(session_control_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME session_control_test COMMAND session_control_test)

# ── 手工验证工具 ────────────────────────────────────────────────────────────
# 不进 ctest：它需要活的 GNOME/Wayland 会话和已构建的 desktop-bridge。
# 在无头环境上它必然失败，而"必然失败的测试"最终只会被加进 skip 列表。
add_executable(bridge_probe tools/bridge_probe.cc)
target_link_libraries(bridge_probe PRIVATE tlcore_session)
target_compile_options(bridge_probe PRIVATE -Wall -Wextra -Wpedantic)

# `rd_probe` 验的是**注入层**（不是编排层）：每条注入方法都检查返回值，
# 一次 `true` 就代表一次 mutter 接受了的 D-Bus 往返。
#
# 和 `bridge_probe` 分工明确：那个发线上字节走完整解码路径，只能证明
# "帧发出去了"；这个直接调 `rd::Session`，能证明"变成桌面上的动作了"。
# 这次故障的历史正是"帧到了、线程在跑、桌面没反应"，只验一层永远定位不到。
add_executable(rd_probe tools/rd_probe.cc)
target_link_libraries(rd_probe PRIVATE tlcore_session)
target_compile_options(rd_probe PRIVATE -Wall -Wextra -Wpedantic)

# ── 安装 ────────────────────────────────────────────────────────────────────
# 产物名由上面的 OUTPUT_NAME 改成 tethrlink-core，与 Qt 界面的
# tethrlink-server 装进同一个 bin 目录也不会互相覆盖。
include(GNUInstallDirs)
install(TARGETS tethrlink-server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
