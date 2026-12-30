#!/usr/bin/env bash
# 预编译 libopus（Android arm64 静态库）供 app/src/main/jni 的 JNI 桥链接。
#
# 为什么需要：Android 端音频解码要从裸 PCM 换成 Opus（省 ~1.4Mbps，且
# 有 PLC 兜丢包）。Android 没有系统可直接调用的 libopus（public.libraries
# 里没有），所以只能把 libopus 打进 APK。
#
# 产物：android/android/app/src/main/jni/libs/<abi>/libopus.a 与 include/
# 运行时依赖：NDK（$ANDROID_HOME/ndk 或 ~/Android/Sdk/ndk）。
set -euo pipefail

OPUS_VER="1.5.2"
OPUS_URL="https://downloads.xiph.org/releases/opus/opus-${OPUS_VER}.tar.gz"
ABI="${1:-arm64-v8a}"
NDK_ROOT="${ANDROID_HOME:-$HOME/Android/Sdk}/ndk"
# NDK 版本必须和 Gradle 实际用的是同一个（AGP 默认选它认识的最新稳定版，
# 本机是 26.1）。用更新的 NDK 编出来的静态库去链旧 NDK 的 clang，符号与
# 运行时库版本不一致，轻则告警重则 NFC/链接失败。可用 NDK_VERSION 覆盖。
NDK_VERSION="${NDK_VERSION:-}"
NDK="${NDK_ROOT}/${NDK_VERSION:-$(ls "${NDK_ROOT}" | sort -V | head -1)}"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${ROOT}/android/android/app/src/main/jni/libs/${ABI}"
WORK="$(mktemp -d /tmp/opus-android-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT

echo "[1/3] 下载 opus-${OPUS_VER}"
curl -fsSL "${OPUS_URL}" -o "${WORK}/opus.tgz"
tar xzf "${WORK}/opus.tgz" -C "${WORK}"

echo "[2/3] 用 ${NDK} 交叉编译（${ABI}）"
cmake -S "${WORK}/opus-${OPUS_VER}" -B "${WORK}/build" \
    -DCMAKE_TOOLCHAIN_FILE="${NDK}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="${ABI}" -DANDROID_PLATFORM=android-21 \
    -DCMAKE_BUILD_TYPE=Release \
    -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF \
    -DOPUS_BUILD_PROGRAMS=OFF -DBUILD_SHARED_LIBS=OFF >/dev/null
cmake --build "${WORK}/build" -j8 >/dev/null

echo "[3/3] 安装到 ${OUT}"
mkdir -p "${OUT}/include/opus"
cp "${WORK}/build/libopus.a" "${OUT}/libopus.a"
cp "${WORK}/opus-${OPUS_VER}"/include/*.h "${OUT}/include/opus/"
ls -la "${OUT}/libopus.a"
