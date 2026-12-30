#!/usr/bin/env bash
#
# 把 Linux 三端二进制所需的运行时依赖（Qt 库与插件、GStreamer 库与插件、
# FFmpeg / OpenSSL / Cairo / libei 等）全部收进 /opt/tethrlink，并在 /usr/bin
# 目标机器无需再装 qt6/gstreamer/ffmpeg 等“奇怪的东西”。
#
# 用法：packaging/linux/bundle-runtime.sh <stage 目录>
# 约定 stage 目录里已有 usr/bin/tethrlink-core|tethrlink-server|tethrlink-qt。
set -euo pipefail

stage="${1:?用法: bundle-runtime.sh <stage>}"
stage="$(cd "$stage" && pwd)"
opt="$stage/opt/tethrlink"

# 不进包的基础系统 / 显卡驱动库：必须由目标系统提供（与 GPU 驱动强绑定）。
# 其余依赖全部递归复制进 /opt/tethrlink/lib。
exclude_re='^(linux-vdso|ld-linux|libc\.so|libm\.so|libdl\.so|libpthread\.so|librt\.so|libresolv\.so|libutil\.so|libnsl\.so|libanl\.so|libcrypt\.so|libGL\.|libGLX|libEGL\.|libOpenGL|libGLdispatch|libdrm\.|libgbm\.|libvulkan|libcuda|libnvcuda|libnvidia|libnvoptix|libnvcuvid|libva\.|libva-x11|libva-drm|libva-wayland|libpipewire-0\.3|libspa-)'

rm -rf "$opt"
mkdir -p "$opt/bin" "$opt/lib" "$opt/qtplugins" "$opt/gst" "$opt/libexec/gstreamer-1.0"

# ── 1. 收二进制并生成 /usr/bin 包装脚本 ──────────────────────────────────────
for name in tethrlink-core tethrlink-server tethrlink-qt; do
    bin="$stage/usr/bin/$name"
    [[ -f "$bin" ]] || continue
    cp -a "$bin" "$opt/bin/$name"
    cat > "$bin" <<EOF
#!/bin/sh
# TethrLink 自带运行时启动器（依赖已随包安装到 /opt/tethrlink）
TL=/opt/tethrlink
export LD_LIBRARY_PATH="\$TL/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export QT_PLUGIN_PATH="\$TL/qtplugins"
export QT_QPA_PLATFORM_PLUGIN_PATH="\$TL/qtplugins/platforms"
export GST_PLUGIN_PATH_1_0="\$TL/gst"
export GST_PLUGIN_SYSTEM_PATH_1_0="\$TL/gst"
export GST_PLUGIN_SCANNER="\$TL/libexec/gstreamer-1.0/gst-plugin-scanner"
exec "\$TL/bin/$name" "\$@"
EOF
    chmod 0755 "$bin" "$opt/bin/$name"
done

# ── 2. 找 Qt 插件目录与 GStreamer 插件目录（兼容 Debian/Ubuntu 与 Arch/Fedora 路径）──
qt_plugins=""
for cmd in qtpaths6 qtpaths; do
    if command -v "$cmd" >/dev/null 2>&1; then
        cand="$("$cmd" --plugin-dir 2>/dev/null || true)"
        if [[ -n "$cand" && -d "$cand" ]]; then qt_plugins="$cand"; break; fi
    fi
done
if [[ -z "$qt_plugins" ]]; then
    for cand in /usr/lib/x86_64-linux-gnu/qt6/plugins /usr/lib/qt6/plugins /usr/lib64/qt6/plugins; do
        if [[ -d "$cand" ]]; then qt_plugins="$cand"; break; fi
    done
fi
if [[ -n "$qt_plugins" ]]; then
    # 只带运行必需的插件子目录（平台/主题/图片格式/多媒体/TLS 等），避免把
    # sqldrivers、Qt5 插件等无关大块塞进包里。
    for sub in platforms platformthemes platforminputcontexts imageformats iconengines \
               multimedia mediaservice audio tls networkinformation \
               xcbglintegrations egldeviceintegrations \
               wayland-decoration-client wayland-graphics-integration-client \
               wayland-shell-integration; do
        if [[ -d "$qt_plugins/$sub" ]]; then
            mkdir -p "$opt/qtplugins/$sub"
            cp -aL "$qt_plugins/$sub/." "$opt/qtplugins/$sub/"
        fi
    done
    echo "  Qt 插件：$qt_plugins"
else
    echo "  警告：未找到 Qt 插件目录" >&2
fi

gst_dir="$(pkg-config --variable=pluginsdir gstreamer-1.0 2>/dev/null || true)"
if [[ -z "$gst_dir" || ! -d "$gst_dir" ]]; then
    for cand in /usr/lib/x86_64-linux-gnu/gstreamer-1.0 /usr/lib/gstreamer-1.0 /usr/lib64/gstreamer-1.0; do
        if [[ -d "$cand" ]]; then gst_dir="$cand"; break; fi
    done
fi
if [[ -n "$gst_dir" && -d "$gst_dir" ]]; then
    # 只收推流/采集/音频实际会用的插件，避免把全部第三方插件及其庞大依赖
    # （GTK/LLVM/各种解码器）打进来。
    gst_keep='^libgst(coreelements|videoconvertscale|videoconvert|videoscale|videorate|pipewire|va|nvcodec|x264|openh264|jpeg|opus|audioconvert|audioresample|audiorate|volume|autodetect|videoparsersbad|audioparsers|videotestsrc|app|playback|typefindfunctions|multifile|libav|videofilter|deinterlace)\.so$'
    shopt -s nullglob
    for plugin in "$gst_dir"/libgst*.so; do
        if [[ "$(basename "$plugin")" =~ $gst_keep ]]; then
            cp -L "$plugin" "$opt/gst/"
        fi
    done
    shopt -u nullglob
    echo "  GStreamer 插件：$gst_dir（已选 $(find "$opt/gst" -type f | wc -l) 个）"
else
    echo "  警告：未找到 GStreamer 插件目录" >&2
fi

scanner=""
for cand in \
    "$(pkg-config --variable=pluginscannerdir gstreamer-1.0 2>/dev/null || true)/gst-plugin-scanner" \
    /usr/libexec/gstreamer-1.0/gst-plugin-scanner \
    /usr/lib/gstreamer-1.0/gst-plugin-scanner \
    /usr/lib/x86_64-linux-gnu/gstreamer-1.0/gst-plugin-scanner; do
    if [[ -f "$cand" && -x "$cand" ]]; then scanner="$cand"; break; fi
done
if [[ -n "$scanner" ]]; then
    cp -L "$scanner" "$opt/libexec/gstreamer-1.0/gst-plugin-scanner"
    chmod 0755 "$opt/libexec/gstreamer-1.0/gst-plugin-scanner"
fi

# ── 3. 递归收集 ldd 依赖到 /opt/tethrlink/lib ────────────────────────────────
declare -A seen=()
queue=()
enqueue() {
    local f="$1"
    [[ -f "$f" ]] || return 0
    [[ -n "${seen[$f]:-}" ]] && return 0
    seen["$f"]=1
    queue+=("$f")
}

while IFS= read -r -d '' f; do enqueue "$f"; done < <(
    find "$opt/bin" "$opt/qtplugins" "$opt/gst" "$opt/libexec" -type f \( -perm -u+x -o -name '*.so*' \) -print0
)

idx=0
while (( idx < ${#queue[@]} )); do
    f="${queue[$idx]}"
    idx=$((idx + 1))
    while IFS= read -r line; do
        # 形如：libfoo.so.1 => /usr/lib/x86_64-linux-gnu/libfoo.so.1 (0x...)
        if [[ "$line" != *" => /"* ]]; then continue; fi
        dep="${line#*=> }"
        dep="${dep%% (*}"
        base="$(basename "$dep")"
        [[ "$dep" == /opt/* ]] && continue
        if [[ "$base" =~ $exclude_re ]]; then continue; fi
        target="$opt/lib/$base"
        if [[ ! -e "$target" ]]; then
            cp -L "$dep" "$target"
            chmod 0644 "$target"
        fi
        enqueue "$dep"
    done < <(timeout 5 ldd "$f" 2>/dev/null || true)
done

# 复制实际路径的依赖后，如果队列里有已复制的系统路径，不再重复处理
echo "  已打包运行时库：$(find "$opt/lib" -type f | wc -l) 个"
