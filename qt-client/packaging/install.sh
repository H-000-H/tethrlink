#!/usr/bin/env bash
# 安装到当前用户（不需要 root）：
#   ./packaging/install.sh            # 装到 ~/.local
#   PREFIX=/usr sudo ./packaging/install.sh
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$here")"
# 关键：GNOME Shell 的 PATH 里没有 ~/.local/bin，装到那里 .desktop 会被
# TryExec 判成无效而**整个隐藏**（不是图标缺失，是应用直接不出现）。
# 所以默认装 /usr/local，它一定在会话 PATH 里。
prefix="${PREFIX:-/usr/local}"

bindir="$prefix/bin"
appdir="$prefix/share/applications"
icondir="$prefix/share/icons/hicolor/scalable/apps"

cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$root/build" -j"$(nproc)" >/dev/null

if [ ! -w "$prefix" ] && [ "$(id -u)" -ne 0 ]; then
    echo "需要写 $prefix，请用 sudo 运行，或指定 PREFIX=$HOME/.local（注意 PATH 问题）" >&2
    exit 1
fi

install -d "$bindir" "$appdir" "$icondir"
install -m755 "$root/build/tethrlink-qt" "$bindir/tethrlink-qt"
install -m644 "$here/tethrlink-qt.svg" "$icondir/tethrlink-qt.svg"
install -m644 "$here/tethrlink.desktop" "$appdir/tethrlink.desktop"

command -v update-desktop-database >/dev/null && update-desktop-database "$appdir" || true
command -v gtk-update-icon-cache >/dev/null && gtk-update-icon-cache -f -t "$prefix/share/icons/hicolor" >/dev/null 2>&1 || true

echo "installed:"
echo "  $bindir/tethrlink-qt"
echo "  $appdir/tethrlink.desktop"
echo "  $icondir/tethrlink-qt.svg"
