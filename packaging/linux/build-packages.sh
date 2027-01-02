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
default_ver="$(tr -d '[:space:]' < "$root/VERSION" 2>/dev/null || echo 0.0.0)"
ver="${TETHRLINK_VER:-${default_ver:-0.0.0}}"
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
        -DTETHRLINK_VERSION="$ver" \
        -DCMAKE_C_COMPILER="$cc_bin" \
        -DCMAKE_CXX_COMPILER="$cxx_bin" \
        "${cxx_stdlib_flags[@]}"
    cmake --build "$bdir" --target "$target" --parallel
    DESTDIR="$stage" cmake --install "$bdir" >/dev/null
    echo "  $d ok"
done

# 把 Qt / GStreamer / FFmpeg 等运行时依赖全部收进 /opt/tethrlink（开箱即用）
echo "== 打包运行时依赖 =="
bash "$root/packaging/linux/bundle-runtime.sh" "$stage"

# 自升级用精简 tarball（仅真实可执行文件，运行库由 /opt/tethrlink/lib 提供）
tar_stage="$root/packaging/linux/stage-tar"
rm -rf "$tar_stage"
mkdir -p "$tar_stage"
cp -f "$stage/opt/tethrlink/bin/tethrlink-core" "$stage/opt/tethrlink/bin/tethrlink-server" "$stage/opt/tethrlink/bin/tethrlink-qt" "$tar_stage/"
tar -C "$tar_stage" -czf "$out_dir/tethrlink-linux-x64.tar.gz" .
rm -rf "$tar_stage"
echo "生成：$out_dir/tethrlink-linux-x64.tar.gz"

# ── 1. Debian 包 (.deb) ──────────────────────────────────────────────────────
echo "== 生成 .deb =="
deb_root="$stage/DEBIAN"
mkdir -p "$deb_root"

# Qt / GStreamer / FFmpeg 等已随包打进 /opt/tethrlink，这里只依赖目标系统
# 必需的 glibc、GPU 图形库（与驱动匹配）和 PipeWire / VA-API 运行时。
depends="libc6, libgl1, libegl1, libva2, libpipewire-0.3-0t64"

cat > "$deb_root/control" <<EOF
Package: tethrlink
Version: $ver
Section: net
Priority: optional
Architecture: amd64
Maintainer: TethrLink <noreply@example.com>
Depends: $depends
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
Requires:       glibc, mesa-libGL, mesa-libEGL, libva, pipewire-libs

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
cp -a "$stage"/usr "$stage"/opt %{buildroot}/

%files
/opt/tethrlink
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
cp -a "$stage/usr" "$stage/opt" "$arch_dir/"
arch_size="$(du -sk "$arch_dir/usr" "$arch_dir/opt" | awk '{s+=$1} END{print s}')"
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
depend = glibc
depend = libglvnd
depend = libva
depend = pipewire
EOF
arch_file="$out_dir/tethrlink-linux-x86_64.pkg.tar.zst"
rm -f "$arch_file"
tar -C "$arch_dir" --zstd -cf "$arch_file" .PKGINFO usr opt
echo "生成：$arch_file"
