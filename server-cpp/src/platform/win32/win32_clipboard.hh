#pragma once

#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tethrlink::win32
{

    /**
     * Windows 原生剪贴板双向同步服务端（TCP `video_port + 2`，默认 8767，不与 UDP 8767 冲突）。
     *
     * 协议与 Android `ClipboardSync.kt` / Linux `clipboard_server.cc` 逐字节一致：
     *   · 握手：客户端发 "TLCB1"(5B) + client_nonce(16B)，服务端回 server_nonce(16B)
     *   · 帧格式：`len(4B BE) | iv(12B) | tag(16B) | ct(UTF-8)`（v5 CTR+HMAC）
     *   · 本地监听采用 `HWND_MESSAGE` + `AddClipboardFormatListener`（WM_CLIPBOARDUPDATE 事件驱动，零轮询）
     */
    class Win32ClipboardServer
    {
    public:
        using LogFn = std::function<void(const std::string &)>;

        Win32ClipboardServer();
        ~Win32ClipboardServer();

        Win32ClipboardServer(const Win32ClipboardServer &) = delete;
        auto operator=(const Win32ClipboardServer &) -> Win32ClipboardServer & = delete;

        void start(std::uint16_t port, std::string psk, LogFn log_fn);
        void update_psk(std::string psk);
        void stop() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
