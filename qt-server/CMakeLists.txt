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

set(CMAKE_AUTORCC ON)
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

# Windows exe 资源图标使用，保证 Windows 构建也带图标。
set(TL_ICON_RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/tethrlink-server.qrc)
if(WIN32)
    enable_language(RC)
    set(TETHRLINK_ICON_ICO "${CMAKE_CURRENT_SOURCE_DIR}/packaging/tethrlink-server.ico")
    # 资源里的版本号：Windows 自升级后由 PowerShell 读取 ProductVersion 校验。
    string(REPLACE "." ";" _tl_vparts "${TETHRLINK_VERSION}")
    list(LENGTH _tl_vparts _tl_vlen)
    while(_tl_vlen LESS 4)
        list(APPEND _tl_vparts "0")
        list(LENGTH _tl_vparts _tl_vlen)
    endwhile()
    list(GET _tl_vparts 0 _tl_va)
    list(GET _tl_vparts 1 _tl_vb)
    list(GET _tl_vparts 2 _tl_vc)
    list(GET _tl_vparts 3 _tl_vd)
    set(TETHRLINK_FILEVERSION "${_tl_va},${_tl_vb},${_tl_vc},${_tl_vd}")
    configure_file(packaging/tethrlink-server.rc.in
                   ${CMAKE_CURRENT_BINARY_DIR}/tethrlink-server.rc @ONLY)
    list(APPEND TL_ICON_RESOURCES ${CMAKE_CURRENT_BINARY_DIR}/tethrlink-server.rc)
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
    src/updater.cc
    src/updater.hh
    src/autostart.cc
    src/autostart.hh
    ${TL_ICON_RESOURCES}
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
target_compile_definitions(tethrlink-server PRIVATE TETHRLINK_VERSION="${TETHRLINK_VERSION}")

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
