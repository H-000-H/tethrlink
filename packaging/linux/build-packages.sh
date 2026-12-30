#!/usr/bin/env bash
#
# 打一个同时包含 deb + rpm + Arch pkg.tar.zst 的 Linux 包（服务端 Qt 界面 + C++ 后端 + 桌面客户端）。
#
# 用法：
#   packaging/linux/build-packages.sh [输出目录，默认 dist/]
# 环境变量：
#   CC / CXX        指定 C/C++ 编译器（默认 clang / clang++，C++23 libstdc++）
#   TETHRLINK_VER   包版本号（默认 0.9.5）
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ver="${TETHRLINK_VER:-0.9.5}"
out_dir="${1:-$root/dist}"
if [[ "$out_dir" != /* ]]; then
    out_dir="$root/$out_dir"
fi
mkdir -p "$out_dir"

cc_bin="${CC:-clang}"
cxx_bin="${CXX:-clang++}"
cxx_stdlib_flags=()
if [[ "${TETHRLINK_LIBCXX:-0}" == "1" ]]; then
    cxx_stdlib_flags=(-DCMAKE_CXX_FLAGS="-stdlib=libc++" -DCMAKE_EXE_LINKER_FLAGS="-stdlib=libc++")
fi

stage="$root/packaging/linux/stage"
rm -rf "$stage"
mkdir -p "$stage"

echo "== 构建三端 (CC=$cc_bin CXX=$cxx_bin) =="
for entry in "server-cpp:tethrlink-server" "qt-server:tethrlink-server" "qt-client:tethrlink-qt"; do
    d="${entry%%:*}"
    target="${entry##*:}"
    bdir="$root/$d/build"
    rm -rf "$bdir"
    cmake -S "$root/$d" -B "$bdir" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/usr \
        -DCMAKE_C_COMPILER="$cc_bin" \
        -DCMAKE_CXX_COMPILER="$cxx_bin" \
        "${cxx_stdlib_flags[@]}"
    cmake --build "$bdir" --target "$target" --parallel
    DESTDIR="$stage" cmake --install "$bdir" >/dev/null
    echo "  $d ok"
done

# ── 1. Debian 包 (.deb) ──────────────────────────────────────────────────────
echo "== 生成 .deb =="
deb_root="$stage/DEBIAN"
mkdir -p "$deb_root"

depends="libglib2.0-0t64, libgstreamer1.0-0, libgstreamer-plugins-base1.0-0, libpipewire-0.3-0t64, libssl3t64, libxcb1, libxcb-xfixes0, libcairo2, libei1, libopus0, libqt6core6t64, libqt6gui6t64, libqt6widgets6t64, libqt6network6t64, libqt6multimedia6, libavcodec60, libavformat60, libavutil58, libswscale7"
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
    shlib_out="$(cd "$stage" && dpkg-shlibdeps -O ./usr/bin/tethrlink-core ./usr/bin/tethrlink-server ./usr/bin/tethrlink-qt 2>/dev/null || true)"
    detected="${shlib_out#shlibs:Depends=}"
    if [[ -n "$detected" && "$detected" != "$shlib_out" ]]; then
        depends="$detected"
    fi
fi

cat > "$deb_root/control" <<EOF
Package: tethrlink
Version: $ver
Section: net
Priority: optional
Architecture: amd64
Maintainer: TethrLink <noreply@example.com>
Depends: $depends
Recommends: gstreamer1.0-plugins-base, gstreamer1.0-plugins-good, gstreamer1.0-plugins-bad, gstreamer1.0-libav
Description: TethrLink - 把平板当作第二块显示器
 GNOME/Wayland 下新建虚拟屏，编码后通过 TCP/UDP 推到客户端；支持输入注入、
 音频回传与跨设备剪贴板。包含服务端界面（tethrlink-server）、C++ 后端
 （tethrlink-core）与桌面客户端（tethrlink-qt）。
EOF

chmod 0755 "$stage/DEBIAN"
chmod 0755 "$stage/usr/bin/"*
deb_file="$out_dir/tethrlink-linux-amd64.deb"
rm -f "$deb_file"
dpkg-deb --root-owner-group -b "$stage" "$deb_file"
echo "生成：$deb_file"

# ── 2. RPM 包 (.rpm) ─────────────────────────────────────────────────────────
echo "== 生成 .rpm =="
rpm_top="$root/packaging/linux/rpmbuild"
rm -rf "$rpm_top"
mkdir -p "$rpm_top/SPECS" "$rpm_top/BUILD" "$rpm_top/RPMS" "$rpm_top/SRPMS"

cat > "$rpm_top/SPECS/tethrlink.spec" <<EOF
Name:           tethrlink
Version:        $ver
Release:        1%{?dist}
Summary:        TethrLink - 把平板当作第二块显示器
License:        MIT
BuildArch:      x86_64
AutoReq:        no
AutoProv:       no
Requires:       qt6-qtbase, qt6-qtmultimedia, glib2, gstreamer1, gstreamer1-plugins-base, openssl-libs, libxcb, cairo, libei, opus, pipewire-libs
Requires:       (ffmpeg-libs or ffmpeg-free)

%description
GNOME/Wayland 下新建虚拟屏，编码后推到平板客户端；支持输入注入、音频回传与跨设备剪贴板。
包含服务端界面（tethrlink-server）、C++ 后端（tethrlink-core）与桌面客户端（tethrlink-qt）。

%prep
# 预编译二进制打包，无需 prep

%build
# 预编译二进制打包，无需 build

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}
cp -a "$stage"/usr %{buildroot}/

%files
/usr/bin/tethrlink-core
/usr/bin/tethrlink-server
/usr/bin/tethrlink-qt
/usr/share/applications/tethrlink-server.desktop
/usr/share/applications/tethrlink.desktop
/usr/share/icons/hicolor/scalable/apps/tethrlink-server.svg
/usr/share/icons/hicolor/scalable/apps/tethrlink-qt.svg

%changelog
* Wed Dec 30 2026 TethrLink <noreply@example.com> - $ver-1
- Automated GitHub Actions build
EOF

rpmbuild -bb "$rpm_top/SPECS/tethrlink.spec" \
    --define "_topdir $rpm_top" \
    --define "_build_id_links none" \
    --define "debug_package %{nil}"

rpm_built="$(find "$rpm_top/RPMS" -name 'tethrlink-*.x86_64.rpm' | head -n 1)"
rpm_file="$out_dir/tethrlink-linux-x86_64.rpm"
cp -f "$rpm_built" "$rpm_file"
echo "生成：$rpm_file"

# ── 3. Arch Linux 包 (.pkg.tar.zst) ─────────────────────────────────────────
echo "== 生成 .pkg.tar.zst =="
arch_dir="$root/packaging/linux/archpkg"
rm -rf "$arch_dir"
mkdir -p "$arch_dir"
cp -a "$stage/usr" "$arch_dir/usr"
arch_size="$(du -sk "$arch_dir/usr" | cut -f1)"
cat > "$arch_dir/.PKGINFO" <<EOF
pkgname = tethrlink
pkgbase = tethrlink
pkgver = $ver-1
pkgdesc = TethrLink - 把平板当作第二块显示器
url = https://github.com/H-000-H/tethrlink
builddate = $(date +%s)
packager = TethrLink <noreply@example.com>
size = $arch_size
arch = x86_64
license = GPL-3.0-only
depend = qt6-base
depend = qt6-multimedia
depend = glib2
depend = gstreamer
depend = gstreamer-plugins-base
depend = openssl
depend = libxcb
depend = cairo
depend = libei
depend = opus
depend = pipewire
optdepend = ffmpeg: Qt 桌面客户端视频解码
EOF
arch_file="$out_dir/tethrlink-linux-x86_64.pkg.tar.zst"
rm -f "$arch_file"
tar -C "$arch_dir" --zstd -cf "$arch_file" .PKGINFO usr
echo "生成：$arch_file"
