cmake_minimum_required(VERSION 3.22)
project(tethrlink-qt LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 公共 Qt 组件根目录
if(NOT QT_COMMON_DIR)
    set(QT_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../qt-common")
endif()
set(QT_COMMON_DIR "${QT_COMMON_DIR}" CACHE PATH "公共 Qt 组件源码根目录")
if(NOT EXISTS "${QT_COMMON_DIR}/ui/page/CMakeLists.txt")
    message(FATAL_ERROR "找不到公共 Qt 组件：${QT_COMMON_DIR}"
                        "（用 -DQT_COMMON_DIR=<路径> 指定）")
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Widgets Network Multimedia)
find_package(OpenSSL REQUIRED)

# FFmpeg：Linux 走 pkg-config；Windows/macOS 走 FFMPEG_ROOT（vcpkg 也行）。
# 统一暴露成 FFMPEG::FFMPEG，两种平台下面的链接行就不用分叉。
if(WIN32 OR APPLE)
    set(FFMPEG_ROOT "" CACHE PATH "FFmpeg 安装根目录（含 include/ 与 lib/）")
    find_path(AVCODEC_INCLUDE_DIR libavcodec/avcodec.h
              HINTS "${FFMPEG_ROOT}/include" "$ENV{FFMPEG_ROOT}/include")
    find_library(AVCODEC_LIBRARY NAMES avcodec
                 HINTS "${FFMPEG_ROOT}/lib" "$ENV{FFMPEG_ROOT}/lib")
    find_library(AVFORMAT_LIBRARY NAMES avformat
                 HINTS "${FFMPEG_ROOT}/lib" "$ENV{FFMPEG_ROOT}/lib")
    find_library(AVUTIL_LIBRARY NAMES avutil
                 HINTS "${FFMPEG_ROOT}/lib" "$ENV{FFMPEG_ROOT}/lib")
    find_library(SWSCALE_LIBRARY NAMES swscale
                 HINTS "${FFMPEG_ROOT}/lib" "$ENV{FFMPEG_ROOT}/lib")
    if(NOT AVCODEC_INCLUDE_DIR OR NOT AVCODEC_LIBRARY)
        message(FATAL_ERROR "找不到 FFmpeg。设 -DFFMPEG_ROOT=<含 include/ 和 lib/ 的目录>")
    endif()
    add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
    target_include_directories(FFMPEG::FFMPEG INTERFACE "${AVCODEC_INCLUDE_DIR}")
    target_link_libraries(FFMPEG::FFMPEG INTERFACE
        "${AVCODEC_LIBRARY}" "${AVFORMAT_LIBRARY}"
        "${AVUTIL_LIBRARY}" "${SWSCALE_LIBRARY}")
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavcodec libavformat libavutil libswscale)
    add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
    target_link_libraries(FFMPEG::FFMPEG INTERFACE PkgConfig::FFMPEG)
endif()

# 复用 qt-common 的页面基类（模式 1/2/3 的容器）和日志组件。
# 它们各自是独立 target，直接把自己的目录 add 进来即可。
add_subdirectory(${QT_COMMON_DIR}/ui/page  qf_page)
add_subdirectory(${QT_COMMON_DIR}/common   qf_common)

set(SRC
    src/main.cc
    src/mainwindow.cc
    src/core/protocol.cc
    src/core/crypto.cc
    src/core/session.cc
    src/core/clipboard.cc
    src/core/netcheck.cc
    src/core/p2p.cc
    src/core/rudp.cc
    src/core/udptransport.cc
    src/video/decoder.cc
    src/ui/streamview.cc
    src/ui/pages.cc
    src/ui/theme.cc
    src/ui/widgets.cc
)

set(HEADS
    src/mainwindow.hh
    src/core/protocol.hh
    src/core/crypto.hh
    src/core/session.hh
    src/core/clipboard.hh
    src/core/netcheck.hh
    src/core/p2p.hh
    src/core/rudp.hh
    src/core/udptransport.hh
    src/video/decoder.hh
    src/ui/streamview.hh
    src/ui/pages.hh
    src/ui/theme.hh
    src/ui/widgets.hh
)

add_executable(tethrlink-qt ${SRC} ${HEADS})

target_include_directories(tethrlink-qt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(tethrlink-qt PRIVATE
    page_component
    log_component
    Qt6::Core Qt6::Widgets Qt6::Network Qt6::Multimedia
    OpenSSL::Crypto
    FFMPEG::FFMPEG
)

# ── 安装 ────────────────────────────────────────────────────────────────────
# 三端（界面 / 后端 / 桌面客户端）共用一套 deb，二进制都必须落在 bin 下。
include(GNUInstallDirs)
install(TARGETS tethrlink-qt RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES packaging/tethrlink.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES packaging/tethrlink-qt.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
