#!/usr/bin/env bash
# 把 build-win 的产物和运行期 DLL 收进 dist-win/，可直接拷到 Windows 上跑。
#
#   ./scripts/pack-win.sh            # 默认读 ~/qt-win/6.8.1/mingw_64 与 ~/win-deps
#   WIN_QT_DIR=... WIN_DEPS_ROOT=... ./scripts/pack-win.sh
#
# 没有用 windeployqt：那是 Windows exe，在 Linux 上得靠 wine 才跑得动；
# 我们需要的 DLL 就是固定那几个，直接列出来更可控、也更容易看懂缺了什么。
set -euo pipefail

cd "$(dirname "$0")/.."

WIN_QT_DIR="${WIN_QT_DIR:-$HOME/qt-win/6.8.1/mingw_64}"
WIN_DEPS_ROOT="${WIN_DEPS_ROOT:-$HOME/win-deps}"
OUT="${OUT:-dist-win}"

EXE="build-win/tethrlink-qt.exe"
[ -f "$EXE" ] || { echo "先交叉编译：cmake --build build-win"; exit 1; }

rm -rf "$OUT"
mkdir -p "$OUT"/{platforms,styles,imageformats}

cp "$EXE" "$OUT"/

# Qt 运行时（只取用到的模块）
for dll in Qt6Core Qt6Gui Qt6Widgets Qt6Network Qt6Multimedia Qt6MultimediaWidgets; do
    cp "$WIN_QT_DIR/bin/$dll.dll" "$OUT"/
done

# Qt 插件：平台（必需）、样式（原生观感）、图片格式（图标/JPEG）
cp "$WIN_QT_DIR/plugins/platforms/qwindows.dll" "$OUT/platforms/"
cp "$WIN_QT_DIR/plugins/styles/qmodernwindowsstyle.dll" "$OUT/styles/" 2>/dev/null || true
cp "$WIN_QT_DIR/plugins/imageformats/qjpeg.dll" "$OUT/imageformats/" 2>/dev/null || true
cp "$WIN_QT_DIR/plugins/imageformats/qico.dll" "$OUT/imageformats/" 2>/dev/null || true

# FFmpeg：用 Qt 自带的那一套（6.8 是 7.1 / avcodec-61），版本必须和
# 我们链接的导入库一致，否则运行时会因为缺符号而直接退出。
for dll in avcodec-61 avformat-61 avutil-59 swscale-8 swresample-5; do
    cp "$WIN_QT_DIR/bin/$dll.dll" "$OUT"/ 2>/dev/null || true
done

# OpenSSL（只用 libcrypto）
cp "$WIN_DEPS_ROOT"/openssl/mingw64/bin/libcrypto-*.dll "$OUT"/

# MinGW 运行时（Arch 的 mingw-w64-gcc 提供）
MINGW_BIN="/usr/x86_64-w64-mingw32/bin"
for dll in libstdc++-6 libgcc_s_seh-1 libwinpthread-1; do
    cp "$MINGW_BIN/$dll.dll" "$OUT"/
done

echo "==> $OUT ($(du -sh "$OUT" | cut -f1))"
ls "$OUT"
