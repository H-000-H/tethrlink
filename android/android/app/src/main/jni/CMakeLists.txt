cmake_minimum_required(VERSION 3.22)
project(tethrlink_opus C)

# libopus 静态库由 scripts/build-opus-android.sh 预编译到 app/src/main/jni/libs/<abi>/libopus.a
# （源码不落在仓库里：opus-1.5.2 源码 7.8MB，没必要进版本库；下载与构建脚本在同目录。）
set(OPUS_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/libs/${ANDROID_ABI}")

if(NOT EXISTS "${OPUS_LIB_DIR}/libopus.a")
    message(FATAL_ERROR
        "缺少 ${OPUS_LIB_DIR}/libopus.a —— 先跑 scripts/build-opus-android.sh 预编译 libopus")
endif()

add_library(tethrlink_opus SHARED opus_jni.c)
target_include_directories(tethrlink_opus PRIVATE "${OPUS_LIB_DIR}/include")
target_link_libraries(tethrlink_opus "${OPUS_LIB_DIR}/libopus.a")
# Android 15+/16KB 页大小设备兼容：让 .so 的 ELF LOAD 段按 16KB 对齐（消除系统兼容性弹窗）
target_link_options(tethrlink_opus PRIVATE "-Wl,-z,max-page-size=16384")
