# 交叉编译到 Windows x86_64（MinGW-w64）
#
# 用法：
#   cmake -B build-win -S . -DCMAKE_TOOLCHAIN_FILE=toolchain-mingw64.cmake
#
# 需要三份"Windows 侧"的东西（都可覆盖）：
#   WIN_QT_DIR    Qt for Windows 的 MinGW 版（含 lib/cmake/Qt6、lib/libQt6*.a、bin/*.dll）
#   WIN_DEPS_ROOT 里面放 ffmpeg/mingw64 与 openssl/mingw64（含 include 与 lib/*.dll.a）
#
# 宿主工具（moc / rcc / uic）不能是 Windows 的 exe —— 在 Linux 上跑不了，
# 所以还要一份同版本的 **Linux** Qt 作为 QT_HOST_PATH。

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(TOOLCHAIN_PREFIX x86_64-w64-mingw32)
set(CMAKE_C_COMPILER   ${TOOLCHAIN_PREFIX}-gcc)
set(CMAKE_CXX_COMPILER ${TOOLCHAIN_PREFIX}-g++)
set(CMAKE_RC_COMPILER  ${TOOLCHAIN_PREFIX}-windres)
set(CMAKE_AR           ${TOOLCHAIN_PREFIX}-ar)
set(CMAKE_RANLIB       ${TOOLCHAIN_PREFIX}-ranlib)
set(CMAKE_STRIP        ${TOOLCHAIN_PREFIX}-strip)

if(NOT WIN_QT_DIR)
    set(WIN_QT_DIR "$ENV{HOME}/qt-win/6.8.1/mingw_64")
endif()
if(NOT WIN_DEPS_ROOT)
    set(WIN_DEPS_ROOT "$ENV{HOME}/win-deps")
endif()

# Qt 的 cmake 会自己带上 lib/cmake/Qt6
set(CMAKE_PREFIX_PATH "${WIN_QT_DIR}" CACHE STRING "Windows Qt prefix")

set(CMAKE_FIND_ROOT_PATH
    "${WIN_QT_DIR}"
    "${WIN_DEPS_ROOT}/ffmpeg/mingw64"
    "${WIN_DEPS_ROOT}/openssl/mingw64")

# 程序（moc 等）在宿主上找，库/头文件只在目标根里找
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
