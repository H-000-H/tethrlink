# Qt 桌面客户端（`tethrlink-qt`）

运行在 Linux / Windows 上的桌面端接收客户端：发起 `TLHELO` + `TLX1` 握手，解密并经 FFmpeg 解码显示远端画面，支持指针、键盘、剪贴板、音频播放、测速及投屏控制。完整协议见 [`../SUMMARY.md`](../SUMMARY.md)。

> 注：服务端桌面控制界面位于同级目录 [`../qt-server/`](../qt-server/)（已独立维护主题与控件，与本客户端互不耦合）。

## 构建（Linux）

```sh
cmake -S qt-client -B qt-client/build -DCMAKE_BUILD_TYPE=Release
cmake --build qt-client/build -j
./qt-client/build/tethrlink-qt
```

依赖：CMake ≥ 3.22、Qt 6（Core / Widgets / Network / Multimedia）、OpenSSL 3、FFmpeg（`libavcodec` / `libswscale`），公共 Qt 组件位于 `qt-common/`（可通过 `-DQT_COMMON_DIR=...` 覆盖）。

## 构建（Windows）

需要 Qt 6.5+、OpenSSL 3、FFmpeg 5~7（与 Qt Multimedia 配套版本一致）、MSVC 2022 或 MinGW-w64：

```powershell
vcpkg install qtbase qtmultimedia openssl ffmpeg --triplet x64-windows
cmake -S qt-client -B qt-client\build `
    -DCMAKE_TOOLCHAIN_FILE=C:\vcpkg\scripts\buildsystems\vcpkg.cmake `
    -DCMAKE_BUILD_TYPE=Release
cmake --build qt-client\build --config Release
windeployqt.exe qt-client\build\Release\tethrlink-qt.exe
```

## 运行与参数

```sh
./tethrlink-qt                                                # 图形界面启动
./tethrlink-qt --connect 192.168.42.129:51137 --psk '<PSK>'   # 直连指定服务端
./tethrlink-qt --netcheck                                     # 输出链路诊断后退出
```

`--page <0..5>` 可直接定位到指定导航页（0 连接 / 1 画面 / 2 输入 / 3 系统 / 4 诊断 / 5 投屏）。

## 已支持能力

- `TLHELO` + `TLX1`（79B）握手、主机指纹校验与通用 VPN / 局域网链路识别
- 会话密钥派生、帧解密与 H.264 / H.265 / AV1（FFmpeg）/ JPEG 解码
- FIT / CROP / FILL / 按宽缩放、指针/三键/滚轮与键盘（含 UTF-8 `TextInput`）注入
- 扩展 / 镜像模式切换、音频通道、测速、隐私模式同步与远程电源控制

## 已知限制

- 视频解码默认走 FFmpeg 软解（`AV_CODEC_FLAG_LOW_DELAY`），高分辨率高帧率场景 CPU 占用高于硬件解码端（Android）。
- 桌面端无扫码配对，首次连接需通过设置页粘贴或导入服务端 PSK。
