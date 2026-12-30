#ifdef _WIN32

#include "platform/win32/win32_clipboard.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
// clang-format on

#include <array>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/frame_auth.hh"
#include "net/aux_channel.hh"

namespace tethrlink::win32
{
    namespace
    {
        constexpr std::size_t kMaxClipBytes = 1024 * 1024;
        constexpr UINT kWmStopMsg = WM_APP + 1;

        [[nodiscard]] auto read_exact_sock(SOCKET s, std::uint8_t *dst, std::size_t want,
                                           const std::atomic<bool> &stop) -> bool
        {
            std::size_t got = 0;
            while (got < want)
            {
                if (stop.load(std::memory_order_acquire))
                    return false;
                WSAPOLLFD pfd{};
                pfd.fd = s;
                pfd.events = POLLRDNORM;
                const int pr = WSAPoll(&pfd, 1, 250);
                if (pr < 0)
                    return false;
                if (pr == 0)
                    continue;
                if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0
                    && (pfd.revents & POLLRDNORM) == 0)
                {
                    return false;
                }
                const int n = recv(s, reinterpret_cast<char *>(dst + got),
                                   static_cast<int>(want - got), 0);
                if (n <= 0)
                    return false;
                got += static_cast<std::size_t>(n);
            }
            return true;
        }

        [[nodiscard]] auto write_all_sock(SOCKET s, std::span<const std::uint8_t> data,
                                          const std::atomic<bool> &stop) -> bool
        {
            std::size_t sent = 0;
            while (sent < data.size())
            {
                if (stop.load(std::memory_order_acquire))
                    return false;
                const int n = send(s, reinterpret_cast<const char *>(data.data() + sent),
                                   static_cast<int>(data.size() - sent), 0);
                if (n > 0)
                {
                    sent += static_cast<std::size_t>(n);
                    continue;
                }
                if (WSAGetLastError() == WSAEWOULDBLOCK)
                {
                    WSAPOLLFD pfd{};
                    pfd.fd = s;
                    pfd.events = POLLWRNORM;
                    if (WSAPoll(&pfd, 1, 200) < 0)
                        return false;
                    continue;
                }
                return false;
            }
            return true;
        }

        [[nodiscard]] auto open_clipboard_retry(HWND owner) noexcept -> bool
        {
            for (int i = 0; i < 6; ++i)
            {
                if (OpenClipboard(owner) != FALSE)
                    return true;
                Sleep(10);
            }
            return false;
        }

        [[nodiscard]] auto read_win32_clipboard_utf8() -> std::optional<std::string>
        {
            if (IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE)
                return std::nullopt;
            if (!open_clipboard_retry(nullptr))
                return std::nullopt;

            std::optional<std::string> result;
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h != nullptr)
            {
                const auto *wstr = static_cast<const wchar_t *>(GlobalLock(h));
                if (wstr != nullptr)
                {
                    const int wlen = static_cast<int>(std::wcslen(wstr));
                    if (wlen > 0)
                    {
                        const int ulen = WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, nullptr, 0,
                                                             nullptr, nullptr);
                        if (ulen > 0 && static_cast<std::size_t>(ulen) <= kMaxClipBytes)
                        {
                            std::string utf8(static_cast<std::size_t>(ulen), '\0');
                            if (WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, utf8.data(), ulen,
                                                    nullptr, nullptr)
                                == ulen)
                            {
                                result = std::move(utf8);
                            }
                        }
                    }
                    GlobalUnlock(h);
                }
            }
            CloseClipboard();
            return result;
        }

        [[nodiscard]] auto write_win32_clipboard_utf8(const std::string &utf8) -> bool
        {
            if (utf8.empty() || utf8.size() > kMaxClipBytes)
                return false;
            const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                                 static_cast<int>(utf8.size()), nullptr, 0);
            if (wlen <= 0)
                return false;

            const std::size_t bytes = (static_cast<std::size_t>(wlen) + 1) * sizeof(wchar_t);
            HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hmem == nullptr)
                return false;
            auto *dst = static_cast<wchar_t *>(GlobalLock(hmem));
            if (dst == nullptr)
            {
                GlobalFree(hmem);
                return false;
            }
            const int written = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                                    static_cast<int>(utf8.size()), dst, wlen);
            dst[wlen] = L'\0';
            GlobalUnlock(hmem);
            if (written != wlen)
            {
                GlobalFree(hmem);
                return false;
            }

            if (!open_clipboard_retry(nullptr))
            {
                GlobalFree(hmem);
                return false;
            }
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, hmem) == nullptr)
            {
                CloseClipboard();
                GlobalFree(hmem);
                return false;
            }
            CloseClipboard();
            return true;
        }

    }  // namespace

    struct Win32ClipboardServer::Impl
    {
        std::uint16_t port = 0;
        std::mutex psk_mu;
        std::string psk;
        LogFn log_fn;

        std::atomic<bool> stop{false};
        std::atomic<std::uintptr_t> listen_sock{static_cast<std::uintptr_t>(INVALID_SOCKET)};

        std::mutex client_mu;
        SOCKET active_sock = INVALID_SOCKET;
        std::unique_ptr<crypto::FrameCryptor> active_tx;

        std::mutex clip_mu;
        std::string last_clip;

        std::atomic<HWND> watch_hwnd{nullptr};
        std::thread accept_thread;
        std::thread watch_thread;

        void log(const std::string &msg) const
        {
            if (log_fn)
                log_fn(msg);
        }

        static auto CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT
        {
            if (msg == WM_NCCREATE)
            {
                const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(lp);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            auto *self = reinterpret_cast<Impl *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (msg == WM_CLIPBOARDUPDATE && self != nullptr)
            {
                self->on_local_clipboard_changed();
                return 0;
            }
            if (msg == kWmStopMsg)
            {
                DestroyWindow(hwnd);
                return 0;
            }
            if (msg == WM_DESTROY)
            {
                RemoveClipboardFormatListener(hwnd);
                PostQuitMessage(0);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        void on_local_clipboard_changed()
        {
            if (stop.load(std::memory_order_acquire))
                return;
            auto text = read_win32_clipboard_utf8();
            if (!text.has_value() || text->empty())
                return;
            {
                std::lock_guard<std::mutex> lk(clip_mu);
                if (*text == last_clip)
                    return;
                last_clip = *text;
            }
            send_to_client(*text);
        }

        void send_to_client(const std::string &text)
        {
            std::lock_guard<std::mutex> lk(client_mu);
            if (active_sock == INVALID_SOCKET || !active_tx)
                return;
            const auto payload = std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
            auto frame = active_tx->pack(payload);
            if (!frame.is_ok())
                return;
            if (!write_all_sock(active_sock, *frame, stop))
            {
                shutdown(active_sock, SD_BOTH);
            }
        }

        void watch_loop()
        {
            static constexpr wchar_t kClassName[] = L"TethrLinkClipWatchWnd";
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &Impl::wnd_proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kClassName;
            (void)RegisterClassExW(&wc);

            HWND hwnd = CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                        wc.hInstance, this);
            if (hwnd == nullptr)
                return;
            (void)AddClipboardFormatListener(hwnd);
            watch_hwnd.store(hwnd, std::memory_order_release);

            // 记录初始剪贴板，避免启动瞬间无故推送旧内容
            if (auto init_clip = read_win32_clipboard_utf8(); init_clip.has_value())
            {
                std::lock_guard<std::mutex> lk(clip_mu);
                last_clip = std::move(*init_clip);
            }

            MSG msg{};
            while (!stop.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            watch_hwnd.store(nullptr, std::memory_order_release);
        }

        void serve_client(SOCKET conn, const std::string &peer_ip)
        {
            struct Closer
            {
                Impl *self;
                SOCKET s;
                ~Closer()
                {
                    {
                        std::lock_guard<std::mutex> lk(self->client_mu);
                        if (self->active_sock == s)
                        {
                            self->active_sock = INVALID_SOCKET;
                            self->active_tx.reset();
                        }
                    }
                    closesocket(s);
                }
            } closer{this, conn};

            // 1. 握手：读 "TLCB1"(5B) + client_nonce(16B)
            constexpr std::size_t kHelloLen = aux::hello_size(aux::kClipboardMagic);
            std::array<std::uint8_t, kHelloLen> hbuf{};
            if (!read_exact_sock(conn, hbuf.data(), hbuf.size(), stop))
                return;
            const auto hello = aux::parse_hello(hbuf, aux::kClipboardMagic);
            if (!hello.has_value())
                return;

            crypto::Nonce16 server_nonce{};
            (void)BCryptGenRandom(nullptr, server_nonce.data(),
                                  static_cast<ULONG>(server_nonce.size()),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            if (!write_all_sock(conn, server_nonce, stop))
                return;

            std::string cur_psk;
            {
                std::lock_guard<std::mutex> lk(psk_mu);
                cur_psk = psk;
            }
            const crypto::Psk psk_span(reinterpret_cast<const std::uint8_t *>(cur_psk.data()),
                                       cur_psk.size());
            auto keys = crypto::derive_session_keys(hello->client_nonce, server_nonce, psk_span);
            if (!keys.is_ok())
                return;

            {
                std::lock_guard<std::mutex> lk(client_mu);
                if (active_sock != INVALID_SOCKET)
                    shutdown(active_sock, SD_BOTH);
                active_sock = conn;
                active_tx = std::make_unique<crypto::FrameCryptor>(*keys);
            }
            crypto::FrameVerifier rx(*keys);
            log(std::format("  剪贴板同步 : 已连接 ({})", peer_ip));

            // 2. 上行循环：客户端 → 本机剪贴板
            std::vector<std::uint8_t> body;
            while (!stop.load(std::memory_order_acquire))
            {
                std::array<std::uint8_t, 4> hdr{};
                if (!read_exact_sock(conn, hdr.data(), hdr.size(), stop))
                    break;
                const std::uint32_t len = (static_cast<std::uint32_t>(hdr[0]) << 24)
                                        | (static_cast<std::uint32_t>(hdr[1]) << 16)
                                        | (static_cast<std::uint32_t>(hdr[2]) << 8)
                                        | static_cast<std::uint32_t>(hdr[3]);
                if (len < aux::kMinFrameLen || len > kMaxClipBytes + 64)
                    break;
                body.resize(len);
                if (!read_exact_sock(conn, body.data(), body.size(), stop))
                    break;
                auto text = aux::open_text_frame(body, rx);
                if (!text.has_value() || text->empty() || text->size() > kMaxClipBytes)
                    continue;
                {
                    std::lock_guard<std::mutex> lk(clip_mu);
                    last_clip = *text;
                }
                (void)write_win32_clipboard_utf8(*text);
            }
        }

        void accept_loop()
        {
            SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (ls == INVALID_SOCKET)
                return;
            const BOOL reuse = TRUE;
            (void)setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse),
                             sizeof(reuse));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(ls, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0
                || listen(ls, 4) != 0)
            {
                log(std::format("⚠ 剪贴板端口 TCP {} 绑定失败 (WSA={})", port, WSAGetLastError()));
                closesocket(ls);
                return;
            }
            listen_sock.store(static_cast<std::uintptr_t>(ls), std::memory_order_release);

            while (!stop.load(std::memory_order_acquire))
            {
                sockaddr_in peer{};
                int plen = sizeof(peer);
                SOCKET c = accept(ls, reinterpret_cast<sockaddr *>(&peer), &plen);
                if (c == INVALID_SOCKET)
                {
                    if (stop.load(std::memory_order_acquire))
                        break;
                    continue;
                }
                const BOOL one = TRUE;
                (void)setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one),
                                 sizeof(one));
                char ip_str[INET_ADDRSTRLEN]{};
                (void)InetNtopA(AF_INET, &peer.sin_addr, ip_str, sizeof(ip_str));
                serve_client(c, ip_str);
            }

            const SOCKET cur =
                static_cast<SOCKET>(listen_sock.exchange(static_cast<std::uintptr_t>(INVALID_SOCKET),
                                                         std::memory_order_acq_rel));
            if (cur != INVALID_SOCKET)
                closesocket(cur);
        }
    };

    Win32ClipboardServer::Win32ClipboardServer() = default;
    Win32ClipboardServer::~Win32ClipboardServer()
    {
        stop();
    }

    void Win32ClipboardServer::start(std::uint16_t port, std::string psk, LogFn log_fn)
    {
        stop();
        auto impl = std::make_unique<Impl>();
        impl->port = port;
        impl->psk = std::move(psk);
        impl->log_fn = std::move(log_fn);
        impl->watch_thread = std::thread([p = impl.get()] { p->watch_loop(); });
        impl->accept_thread = std::thread([p = impl.get()] { p->accept_loop(); });
        impl_ = std::move(impl);
    }

    void Win32ClipboardServer::update_psk(std::string psk)
    {
        if (!impl_)
            return;
        std::lock_guard<std::mutex> lk(impl_->psk_mu);
        impl_->psk = std::move(psk);
    }

    void Win32ClipboardServer::stop() noexcept
    {
        if (!impl_)
            return;
        impl_->stop.store(true, std::memory_order_release);
        const SOCKET ls = static_cast<SOCKET>(
            impl_->listen_sock.exchange(static_cast<std::uintptr_t>(INVALID_SOCKET),
                                        std::memory_order_acq_rel));
        if (ls != INVALID_SOCKET)
            closesocket(ls);
        {
            std::lock_guard<std::mutex> lk(impl_->client_mu);
            if (impl_->active_sock != INVALID_SOCKET)
                shutdown(impl_->active_sock, SD_BOTH);
        }
        if (HWND hwnd = impl_->watch_hwnd.load(std::memory_order_acquire); hwnd != nullptr)
            (void)PostMessageW(hwnd, kWmStopMsg, 0, 0);
        if (impl_->accept_thread.joinable())
            impl_->accept_thread.join();
        if (impl_->watch_thread.joinable())
            impl_->watch_thread.join();
        impl_.reset();
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
