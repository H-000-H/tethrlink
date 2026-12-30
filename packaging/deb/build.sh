#!/usr/bin/env bash
#
# 打一个包含三端的 .deb：服务端界面 + C++ 后端 + 桌面客户端。
#
# 刻意不依赖 dpkg-deb（Arch 上不一定有）：deb 就是个 ar 归档，里面三个成员
#   debian-binary / control.tar.xz / data.tar.xz
# 用 ar + tar 手搓出来，在任何 Linux 上都能跑。
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
here="$root/packaging/deb"
ver="0.9.5"
arch="amd64"
out="$here/tethrlink_${ver}_${arch}.deb"
stage="$here/stage"

echo "== 构建三端 =="
for d in server-cpp qt-server qt-client; do
    cmake -S "$root/$d" -B "$root/$d/build" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr >/dev/null
    cmake --build "$root/$d/build" -j"$(nproc)" >/dev/null
    echo "  $d ok"
done

echo "== 组装 =="
rm -rf "$stage"
mkdir -p "$stage/DEBIAN"
DESTDIR="$stage" cmake --install "$root/server-cpp/build" >/dev/null
DESTDIR="$stage" cmake --install "$root/qt-server/build" >/dev/null
DESTDIR="$stage" cmake --install "$root/qt-client/build" >/dev/null

cat > "$stage/DEBIAN/control" <<EOF
Package: tethrlink
Version: $ver
Section: net
Priority: optional
Architecture: $arch
Maintainer: TethrLink <noreply@example.com>
Depends: libqt6core6, libqt6gui6, libqt6widgets6, libqt6network6, libqt6multimedia6,
 libqrencode4, libgstreamer1.0-0, libgstreamer-plugins-base1.0-0, libglib2.0-0,
 libssl3, libnotify4, libpipewire-0.3-0, libavcodec60, libavformat60, libavutil58,
 libswscale7
Recommends: gstreamer1.0-plugins-base, gstreamer1.0-plugins-good,
 gstreamer1.0-plugins-bad, gstreamer1.0-libav
Description: TethrLink - 把平板当作第二块显示器
 GNOME/Wayland 下新建虚拟屏，编码后通过 TCP 推到客户端；支持输入注入、
 音频回传与跨设备剪贴板。包含服务端界面（tethrlink-server）、C++ 后端
 （tethrlink-core）与桌面客户端（tethrlink-qt）。
 .
 需要 GNOME 会话提供 org.gnome.Mutter.ScreenCast / RemoteDesktop。
EOF

echo "== 打包 =="
( cd "$stage/DEBIAN" && tar --owner=0 --group=0 -cJf "$here/control.tar.xz" . )
( cd "$stage" && tar --owner=0 --group=0 -cJf "$here/data.tar.xz" ./usr )
printf '2.0\n' > "$here/debian-binary"

rm -f "$out"
( cd "$here" && ar rcs "$out" debian-binary control.tar.xz data.tar.xz )

rm -f "$here/debian-binary" "$here/control.tar.xz" "$here/data.tar.xz"
echo
echo "生成：$out"
ls -lh "$out"
echo "成员："
ar t "$out" | sed 's/^/  /'
