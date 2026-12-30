#ifdef _WIN32

#include "platform/win32/win32_discovery.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
// clang-format on

#include <chrono>
#include <cstring>

#include "core/host_fingerprint.hh"
#include "core/json_store.hh"

namespace tethrlink::win32
{
    namespace
    {
        constexpr std::uint16_t kDiscoveryPort = 8767;

        [[nodiscard]] auto host_name_utf8() -> std::string
        {
            char buf[256]{};
            DWORD len = static_cast<DWORD>(sizeof(buf) - 1);
            if (!GetComputerNameA(buf, &len) || len == 0)
                return "Windows-PC";
            return std::string(buf, len);
        }

        [[nodiscard]] auto make_announcement_json(std::uint16_t port, int w, int h) -> std::string
        {
            const std::string name = host_name_utf8();
            std::string out;
            out.reserve(240);
            out += "{\"app\":";
            json::append_quoted(out, "TethrLink");
            out += ",\"name\":";
            json::append_quoted(out, name);
            out += ",\"hostname\":";
            json::append_quoted(out, name);
            out += ",\"system\":";
            json::append_quoted(out, "Windows (DXGI Mirror)");
            out += ",\"port\":";
            out += std::to_string(port);
            out += ",\"resolution\":";
            json::append_quoted(out, std::to_string(w) + "x" + std::to_string(h));
            out += ",\"version\":";
            json::append_quoted(out, "0.4");
            out += ",\"connect\":";
            json::append_quoted(out, core::uname_hash_hex());
            out += '}';
            return out;
        }
    }  // namespace

    Win32Discovery::~Win32Discovery()
    {
        stop();
    }

    void Win32Discovery::start(std::uint16_t video_port, int monitor_w, int monitor_h)
    {
        stop();
        payload_ = make_announcement_json(video_port, monitor_w, monitor_h);
        stop_.store(false, std::memory_order_release);
        thread_ = std::thread([this] { run_loop(); });
    }

    void Win32Discovery::stop() noexcept
    {
        stop_.store(true, std::memory_order_release);
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

    void Win32Discovery::run_loop()
    {
        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET)
            return;

        const BOOL one = TRUE;
        (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one),
                         sizeof(one));
        (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&one),
                         sizeof(one));

        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_port = htons(kDiscoveryPort);
        bind_addr.sin_addr.s_addr = INADDR_ANY;
        (void)bind(sock, reinterpret_cast<const sockaddr *>(&bind_addr), sizeof(bind_addr));

        sockaddr_in bcast{};
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(kDiscoveryPort);
        bcast.sin_addr.s_addr = INADDR_BROADCAST;

        auto last_bcast = std::chrono::steady_clock::now() - std::chrono::seconds(5);
        char rx[256]{};

        while (!stop_.load(std::memory_order_acquire))
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_bcast >= std::chrono::seconds(2))
            {
                (void)sendto(sock, payload_.data(), static_cast<int>(payload_.size()), 0,
                             reinterpret_cast<const sockaddr *>(&bcast), sizeof(bcast));
                last_bcast = now;
            }

            WSAPOLLFD pfd{};
            pfd.fd = sock;
            pfd.events = POLLRDNORM;
            const int pr = WSAPoll(&pfd, 1, 250);
            if (pr > 0 && (pfd.revents & POLLRDNORM) != 0)
            {
                sockaddr_in src{};
                int slen = sizeof(src);
                const int n =
                    recvfrom(sock, rx, sizeof(rx), 0, reinterpret_cast<sockaddr *>(&src), &slen);
                if (n > 0)
                {
                    // 忽略自己发出的广播包
                    if (static_cast<std::size_t>(n) == payload_.size()
                        && std::memcmp(rx, payload_.data(), payload_.size()) == 0)
                    {
                        continue;
                    }
                    (void)sendto(sock, payload_.data(), static_cast<int>(payload_.size()), 0,
                                 reinterpret_cast<const sockaddr *>(&src), sizeof(src));
                }
            }
        }

        closesocket(sock);
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
