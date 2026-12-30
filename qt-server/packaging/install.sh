#!/usr/bin/env bash
# 安装服务端应用（需要 root：装到 /usr/local）
#   sudo ./packaging/install.sh
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$here")"
prefix="/usr/local"

if [ "$(id -u)" -ne 0 ]; then
    echo "需要 root（要写 $prefix 与 /usr/share）" >&2
    exit 1
fi

# 构建必须以普通用户身份跑：用 root 跑 cmake 会把 build/ 里的文件变成 root 所有，
# 之后用户自己再编译就会卡在 "cmake -E touch: failed to update ..."。
if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ]; then
    sudo -u "$SUDO_USER" cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
    sudo -u "$SUDO_USER" cmake --build "$root/build" -j"$(nproc)" >/dev/null
else
    cmake -S "$root" -B "$root/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$root/build" -j"$(nproc)" >/dev/null
fi

install -Dm755 "$root/build/tethrlink-server" "$prefix/bin/tethrlink-server"
install -Dm644 "$here/tethrlink-server.desktop" "/usr/share/applications/tethrlink-server.desktop"
install -Dm644 "$here/tethrlink-server.svg" "/usr/share/icons/hicolor/scalable/apps/tethrlink-server.svg"

# C++ 后端（阶段 5 起的正式后端）：产物名 tethrlink-core。
#
# ★ 它**不能**也叫 tethrlink-server —— 那是上面界面自己的名字。
#   两个同名文件装到同一个 bin 目录下只会互相覆盖，且先装谁后装谁
#   决定结果，重装一次行为就变一次。
#
# 后端是可选的：构建过 server-cpp 就装，没有就只装 Python 版。
# 界面侧的查找顺序是「先 tethrlink-core，找不到再回退 Python」，
# 所以这里不装也不会让应用坏掉，只是跑在 Python 后端上。
core_bin=""
for cand in "$root/../server-cpp/build/tethrlink-core" "$root/build/tethrlink-core"; do
    if [ -x "$cand" ]; then
        core_bin="$cand"
        break
    fi
done
if [ -n "$core_bin" ]; then
    install -Dm755 "$core_bin" "$prefix/bin/tethrlink-core"
else
    echo "提示：没找到 C++ 后端（$root/../server-cpp/build/tethrlink-core），" >&2
    echo "      将只安装 Python 后端，界面会自动回退到它。" >&2
fi

# 服务端逻辑（Python）：整包复制到稳定路径，C++ 界面按这个路径启动它
#
# 目录布局变过两次：最早是 tethrlink-core/server（与 qt-server 平级），现在
# 是 tethrlink/server（仓库内）。写死一个路径的结果是脚本直接 cp 失败、
# 装不上新代码 —— 于是 /usr/local/lib/tethrlink/server 一直停在几天前的旧
# 副本，界面里的改动自然"看不见效果"。两个位置都试，找不到就明确报错。
server_src=""
for cand in "$root/../tethrlink-core/server" "$root/../server"; do
    if [ -f "$cand/server/app/control.py" ]; then
        server_src="$(cd "$cand" && pwd)"
        break
    fi
done
if [ -z "$server_src" ]; then
    echo "找不到 Python 服务端目录（试过 $root/../tethrlink-core/server 和 $root/../server）" >&2
    exit 1
fi
install -d "$prefix/lib/tethrlink"
rm -rf "$prefix/lib/tethrlink/server"
cp -r "$server_src" "$prefix/lib/tethrlink/server"
find "$prefix/lib/tethrlink/server" -name '__pycache__' -type d -prune -exec rm -rf {} +

update-desktop-database /usr/share/applications || true
gtk-update-icon-cache -f -t /usr/share/icons/hicolor >/dev/null 2>&1 || true

echo "installed:"
echo "  $prefix/bin/tethrlink-server（Qt 界面）"
echo "  /usr/share/applications/tethrlink-server.desktop"
if [ -n "$core_bin" ]; then
    echo "  $prefix/bin/tethrlink-core（C++ 后端，首选）"
fi
echo "  $prefix/lib/tethrlink/server（Python 后端，回退）"
