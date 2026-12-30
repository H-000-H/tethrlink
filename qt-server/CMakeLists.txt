cmake_minimum_required(VERSION 3.22)

# ── 工具链：clang ───────────────────────────────────────────────────────────
#
# 必须在 `project()` **之前**设，否则 CMake 已经把编译器探测完了，
# 这两行不起作用（而且是静默不起作用 —— 构建照样成功，只是还在用 gcc）。
#
# `if(NOT DEFINED)` 的判断不能省：命令行显式传了 `-DCMAKE_CXX_COMPILER=…`
# 时应当以命令行为准。没有这层判断，用户想临时换编译器会发现改不动，
# 而报错信息里一个字都不提是被 CMakeLists 覆盖了。
if(NOT CMAKE_HOST_WIN32 AND NOT CMAKE_TOOLCHAIN_FILE)
    if(NOT DEFINED CMAKE_C_COMPILER)
        set(CMAKE_C_COMPILER clang)
    endif()
    if(NOT DEFINED CMAKE_CXX_COMPILER)
        set(CMAKE_CXX_COMPILER clang++)
    endif()
endif()

project(tethrlink-server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 公共 Qt 组件（RotatingFile 日志等）
set(QT_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../qt-common"
    CACHE PATH "公共 Qt 组件源码根目录")

find_package(Qt6 REQUIRED COMPONENTS Core Widgets Network)
if(NOT WIN32)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        # 二维码：有 libqrencode 就本地生成，没有也不阻断构建（控件会显示占位文案）
        pkg_check_modules(QRENCODE IMPORTED_TARGET libqrencode)
    endif()
endif()

add_subdirectory(${QT_COMMON_DIR}/common   qf_common)

if(WIN32)
    set(TL_GUI_FLAG WIN32)
else()
    set(TL_GUI_FLAG)
endif()

add_executable(tethrlink-server ${TL_GUI_FLAG}
    src/main.cc
    src/mainwindow.cc
    src/mainwindow.hh
    src/core/control.cc
    src/core/control.hh
    src/ui/qrcode.cc
    src/ui/qrcode.hh
    src/ui/qrcodegen.cc
    src/ui/qrcodegen.hh
    src/ui/page_helpers.hh
    src/ui/pages_primary.cc
    src/ui/pages_control.cc
    src/ui/server_theme.cc
    src/ui/server_theme.hh
    src/ui/server_widgets.cc
    src/ui/server_widgets.hh
)

target_include_directories(tethrlink-server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(tethrlink-server PRIVATE
    log_component
    Qt6::Core Qt6::Widgets Qt6::Network
)

if (QRENCODE_FOUND)
    target_link_libraries(tethrlink-server PRIVATE PkgConfig::QRENCODE)
    target_compile_definitions(tethrlink-server PRIVATE HAVE_QRENCODE)
else()
    message(STATUS "使用项目内 ISO 18004 QR Code 编码器（无需 libqrencode）")
endif()

# ── 安装 ────────────────────────────────────────────────────────────────────
# desktop 文件里的 Exec 是裸名字 `tethrlink-server`，所以必须落在 bin 下。
include(GNUInstallDirs)
install(TARGETS tethrlink-server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(UNIX AND NOT APPLE)
    install(FILES packaging/tethrlink-server.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES packaging/tethrlink-server.svg
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
endif()
