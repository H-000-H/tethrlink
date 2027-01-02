#ifdef _WIN32

#include "platform/win32/win32_server.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <avrt.h>
#include <bcrypt.h>
#include <powerbase.h>
#include <timeapi.h>
#include <wtsapi32.h>
// clang-format on

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <print>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/constants.hh"
#include "core/frame_auth.hh"
#include "core/host_fingerprint.hh"
#include "net/byte_order.hh"
#include "net/handshake.hh"
#include "platform/win32/win32_audio.hh"
#include "platform/win32/win32_capture.hh"
#include "platform/win32/win32_clipboard.hh"
#include "platform/win32/win32_discovery.hh"
#include "platform/win32/win32_encoder.hh"
#include "platform/win32/win32_input.hh"
#include "platform/win32/win32_rudp.hh"
#include "platform/win32/win32_virtual_display.hh"
#include "proto/input_protocol.hh"
#include "proto/protocol_ext.hh"

namespace tethrlink::win32
{
    namespace
    {
        [[nodiscard]] auto now_ms() noexcept -> std::int64_t
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        [[nodiscard]] auto be_f32(const std::uint8_t *p) noexcept -> float
        {
            const std::uint32_t bits =
                (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
                | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
            float out = 0.0F;
            std::memcpy(&out, &bits, sizeof(out));
            return out;
        }

        [[nodiscard]] auto be_u16(const std::uint8_t *p) noexcept -> std::uint16_t
        {
            return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8)
                                              | static_cast<std::uint16_t>(p[1]));
        }

        [[nodiscard]] auto be_i16(const std::uint8_t *p) noexcept -> std::int16_t
        {
            return static_cast<std::int16_t>(be_u16(p));
        }

        void set_recv_timeout_ms(SOCKET s, DWORD ms) noexcept
        {
            (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms),
                             sizeof(ms));
        }

        void set_send_timeout_ms(SOCKET s, DWORD ms) noexcept
        {
            if (s != INVALID_SOCKET)
                (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&ms),
                                 sizeof(ms));
        }

        [[nodiscard]] auto send_all_tcp(SOCKET s, const std::uint8_t *data, std::size_t len,
                                        const std::atomic<bool> &stop) -> bool
        {
            std::size_t off = 0;
            while (off < len)
            {
                if (stop.load(std::memory_order_acquire))
                    return false;
                const int n = send(s, reinterpret_cast<const char *>(data + off),
                                   static_cast<int>(len - off), 0);
                if (n > 0)
                {
                    off += static_cast<std::size_t>(n);
                    continue;
                }
                const int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK)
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

        [[nodiscard]] auto peer_in_vpn_adapter(std::uint32_t peer_host_order) noexcept -> bool
        {
            ULONG buf_len = 16384;
            std::vector<std::uint8_t> buf(buf_len);
            auto *addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
            ULONG rc = GetAdaptersAddresses(
                AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                nullptr, addrs, &buf_len);
            if (rc == ERROR_BUFFER_OVERFLOW)
            {
                buf.resize(buf_len);
                addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
                rc = GetAdaptersAddresses(AF_INET,
                                          GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST
                                              | GAA_FLAG_SKIP_DNS_SERVER,
                                          nullptr, addrs, &buf_len);
            }
            if (rc != NO_ERROR)
                return false;

            auto contains_ci = [](const wchar_t *haystack, const wchar_t *needle) noexcept -> bool {
                if (haystack == nullptr || needle == nullptr)
                    return false;
                const std::size_t nlen = std::wcslen(needle);
                for (const wchar_t *p = haystack; *p != L'\0'; ++p)
                    if (_wcsnicmp(p, needle, nlen) == 0)
                        return true;
                return false;
            };

            for (auto *a = addrs; a != nullptr; a = a->Next)
            {
                if (a->OperStatus != IfOperStatusUp)
                    continue;
                const bool is_vpn_type = (a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PPP
                                          || a->IfType == IF_TYPE_PROP_VIRTUAL);
                const bool is_vpn_name = contains_ci(a->Description, L"Wintun")
                                      || contains_ci(a->Description, L"EasyTier")
                                      || contains_ci(a->Description, L"Tailscale")
                                      || contains_ci(a->Description, L"ZeroTier")
                                      || contains_ci(a->Description, L"WireGuard")
                                      || contains_ci(a->Description, L"TAP-Windows")
                                      || contains_ci(a->Description, L"OpenVPN")
                                      || contains_ci(a->Description, L"NetBird")
                                      || contains_ci(a->FriendlyName, L"EasyTier")
                                      || contains_ci(a->FriendlyName, L"Tailscale")
                                      || contains_ci(a->FriendlyName, L"ZeroTier")
                                      || contains_ci(a->FriendlyName, L"WireGuard")
                                      || contains_ci(a->FriendlyName, L"et")
                                      || contains_ci(a->FriendlyName, L"tun");
                if (!is_vpn_type && !is_vpn_name)
                    continue;

                for (auto *u = a->FirstUnicastAddress; u != nullptr; u = u->Next)
                {
                    if (u->Address.lpSockaddr == nullptr
                        || u->Address.lpSockaddr->sa_family != AF_INET)
                        continue;
                    const auto *sin = reinterpret_cast<const sockaddr_in *>(u->Address.lpSockaddr);
                    const std::uint32_t local_ip = ntohl(sin->sin_addr.s_addr);
                    const UINT8 plen = u->OnLinkPrefixLength;
                    std::uint32_t mask = 0;
                    if (plen >= 32)
                    {
                        // /32 点对点接口：CGNAT 按 /10，私网按 /24 判定。
                        if ((local_ip & 0xFFC00000u) == 0x64400000u)
                            mask = 0xFFC00000u;
                        else
                            mask = 0xFFFFFF00u;
                    }
                    else if (plen > 0)
                    {
                        mask = ~((1u << (32 - plen)) - 1u);
                    }
                    if (mask != 0 && (local_ip & mask) == (peer_host_order & mask))
                        return true;
                }
            }
            return false;
        }

        /** 判断对端是否走虚拟组网/VPN（Tailscale / EasyTier / ZeroTier / WireGuard）或广域网。 */
        [[nodiscard]] auto peer_is_wide(std::string_view ip) noexcept -> bool
        {
            unsigned a = 0, b = 0, c = 0, d = 0;
            if (std::sscanf(std::string(ip).c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
                return false;
            if (a == 127)
                return false;
            const std::uint32_t host_ip = (a << 24) | (b << 16) | (c << 8) | d;
            if (peer_in_vpn_adapter(host_ip))
                return true;
            if (a == 10)
                return false;
            if (a == 192 && b == 168)
                return false;
            if (a == 172 && b >= 16 && b <= 31)
                return false;
            return true;  // 100.64.0.0/10 CGNAT 及公网
        }

        [[nodiscard]] auto default_bitrate_kbps(int w, int h, int fps, bool hevc = false,
                                                bool wide = false) noexcept -> int
        {
            // Tailscale (WireGuard over Wi-Fi) 突发带宽通常在 18~25 Mbps：
            // 超过后会引发 RUDP 大量 NACK 重传（200~350ms 卡顿）；
            // HEVC 在 16~18 Mbps 下即可达到 H.264 35 Mbps 的 2.8K 文字锐度，兼顾丝滑与清晰。
            if (wide)
            {
                const double bpp = hevc ? 0.055 : 0.070;
                const int cap = hevc ? 18000 : 20000;
                const double bps = static_cast<double>(w) * static_cast<double>(h)
                                 * static_cast<double>(fps) * bpp;
                return std::clamp(static_cast<int>(bps / 1000.0), 8000, cap);
            }
            const double bpp = hevc ? 0.075 : 0.11;
            const int cap = hevc ? 30000 : 40000;
            const double bps =
                static_cast<double>(w) * static_cast<double>(h) * static_cast<double>(fps) * bpp;
            return std::clamp(static_cast<int>(bps / 1000.0), 10000, cap);
        }

        [[nodiscard]] auto encode_udp_coord_line(std::uint16_t port,
                                                 const std::vector<std::string> &locals,
                                                 const std::vector<StunEndpoint> &externals,
                                                 bool native_touch,
                                                 const std::string &stun_target = {}) -> std::string
        {
            std::string addrs;
            for (std::size_t i = 0; i < locals.size(); ++i)
            {
                if (i > 0)
                    addrs.push_back(',');
                addrs += locals[i];
            }
            const std::string ext_ip = externals.empty() ? "-" : externals.front().ip;
            const std::uint16_t ext_port = externals.empty() ? 0 : externals.front().port;
            const int stable = externals.empty() ? 0 : 1;
            std::string caps;
            if (native_touch)
                caps += "nt=1";
            if (port > 0)
            {
                if (!caps.empty())
                    caps.push_back(',');
                caps += "uinput=1,fmac=1";
            }
            if (externals.size() > 1)
            {
                if (!caps.empty())
                    caps.push_back(',');
                caps += "ext=";
                for (std::size_t i = 1; i < externals.size() && i < 5; ++i)
                {
                    if (i > 1)
                        caps.push_back(';');
                    caps += externals[i].ip + ":" + std::to_string(externals[i].port);
                }
            }
            if (!stun_target.empty())
            {
                if (!caps.empty())
                    caps.push_back(',');
                caps += "stun=" + stun_target;
            }
            // 主机平台标识：客户端据此保留 Windows 原生触控单指通路。
            if (!caps.empty())
                caps.push_back(',');
            caps += "os=win";
            return std::format("TLPI1|{}|{}|0|{}|{}|{}|{}\n", ext_ip, ext_port, stable, port, addrs,
                               caps);
        }

        /** 4 槽无锁帧发送器（加密与网络发送与 DXGI/MF 编码完全解耦）。 */
        class WinFrameSender
        {
        public:
            enum class WriteResult
            {
                Sent,
                Dropped,
                Failed
            };

            WinFrameSender(const crypto::SessionKeys &keys, Win32RudpTunnel *tunnel,
                           SOCKET tcp_sock) noexcept
                : cryptor_(keys),
                  tunnel_(tunnel),
                  tcp_sock_(tcp_sock)
            {
            }

            ~WinFrameSender() { stop(); }

            WinFrameSender(const WinFrameSender &) = delete;
            auto operator=(const WinFrameSender &) -> WinFrameSender & = delete;

            void start()
            {
                if (worker_.joinable())
                    return;
                stop_.store(false, std::memory_order_release);
                worker_ = std::thread([this] { send_loop(); });
            }

            void stop() noexcept
            {
                if (!worker_.joinable())
                    return;
                stop_.store(true, std::memory_order_release);
                notify_seq_.fetch_add(1, std::memory_order_release);
                notify_seq_.notify_all();
                worker_.join();
            }

            [[nodiscard]] auto peer_dead() const noexcept -> bool
            {
                return peer_dead_.load(std::memory_order_acquire);
            }

            /**
             * 发送 6 字节非加密控制帧（`FF FF FF FF subtype value`），
             * 用于把隐私模式等状态同步给客户端。与视频帧共用同一条连接，
             * 所以 TCP 路径必须和 send_loop 的发送互斥。
             */
            [[nodiscard]] auto write_control(std::uint8_t subtype, std::uint8_t value) noexcept
                -> bool
            {
                if (peer_dead_.load(std::memory_order_acquire)
                    || stop_.load(std::memory_order_acquire))
                {
                    return false;
                }
                if (tunnel_ != nullptr)
                    return tunnel_->push_control(subtype, value);
                const std::array<std::uint8_t, 6> frame{0xFF, 0xFF, 0xFF, 0xFF, subtype, value};
                std::lock_guard<std::mutex> lock(tcp_write_mu_);
                return send_all_tcp(tcp_sock_, frame.data(), frame.size(), stop_);
            }

            [[nodiscard]] auto write(std::span<const std::uint8_t> payload) noexcept -> WriteResult
            {
                if (peer_dead_.load(std::memory_order_acquire)
                    || stop_.load(std::memory_order_acquire))
                {
                    return WriteResult::Failed;
                }
                std::size_t idx = kSlotCount;
                if (!free_ring_.try_pop(idx))
                    return WriteResult::Dropped;

                constexpr std::size_t kOverhead = 4 + proto::kIvLen + proto::kTagLen;
                Slot &s = slots_[idx];
                const std::size_t need = kOverhead + payload.size();
                if (s.bytes.size() < kSlotCap)
                    s.bytes.resize(kSlotCap);
                if (s.bytes.size() < need)
                    s.bytes.resize(need);
                if (!payload.empty())
                    std::memcpy(s.bytes.data() + kOverhead, payload.data(), payload.size());
                s.raw_len = payload.size();

                (void)ready_ring_.try_push(idx);
                notify_seq_.fetch_add(1, std::memory_order_release);
                notify_seq_.notify_one();
                return WriteResult::Sent;
            }

            [[nodiscard]] auto take_stall_count() noexcept -> std::uint64_t
            {
                return stalls_.exchange(0, std::memory_order_relaxed);
            }

            [[nodiscard]] auto take_peak_stall_ms() noexcept -> double
            {
                return static_cast<double>(peak_us_.exchange(0, std::memory_order_relaxed))
                     / 1000.0;
            }

        private:
            template<std::size_t N> class LockFreeRing
            {
            public:
                explicit LockFreeRing(bool prefill) noexcept
                {
                    for (std::size_t i = 0; i < N; ++i)
                    {
                        cells_[i].val = i;
                        cells_[i].seq.store(prefill ? (i + 1) : i, std::memory_order_relaxed);
                    }
                    if (prefill)
                        tail_.store(N, std::memory_order_relaxed);
                }

                [[nodiscard]] auto try_push(std::size_t v) noexcept -> bool
                {
                    std::size_t pos = tail_.load(std::memory_order_relaxed);
                    for (;;)
                    {
                        Cell &c = cells_[pos & (N - 1)];
                        const std::size_t seq = c.seq.load(std::memory_order_acquire);
                        const std::intptr_t diff =
                            static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
                        if (diff == 0)
                        {
                            if (tail_.compare_exchange_weak(pos, pos + 1,
                                                            std::memory_order_relaxed))
                            {
                                c.val = v;
                                c.seq.store(pos + 1, std::memory_order_release);
                                return true;
                            }
                        }
                        else if (diff < 0)
                        {
                            return false;
                        }
                        else
                        {
                            pos = tail_.load(std::memory_order_relaxed);
                        }
                    }
                }

                [[nodiscard]] auto try_pop(std::size_t &v) noexcept -> bool
                {
                    std::size_t pos = head_.load(std::memory_order_relaxed);
                    for (;;)
                    {
                        Cell &c = cells_[pos & (N - 1)];
                        const std::size_t seq = c.seq.load(std::memory_order_acquire);
                        const std::intptr_t diff =
                            static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1);
                        if (diff == 0)
                        {
                            if (head_.compare_exchange_weak(pos, pos + 1,
                                                            std::memory_order_relaxed))
                            {
                                v = c.val;
                                c.seq.store(pos + N, std::memory_order_release);
                                return true;
                            }
                        }
                        else if (diff < 0)
                        {
                            return false;
                        }
                        else
                        {
                            pos = head_.load(std::memory_order_relaxed);
                        }
                    }
                }

            private:
                struct alignas(64) Cell
                {
                    std::atomic<std::size_t> seq{0};
                    std::size_t val = 0;
                };
                alignas(64) std::array<Cell, N> cells_{};
                alignas(64) std::atomic<std::size_t> head_{0};
                alignas(64) std::atomic<std::size_t> tail_{0};
            };

            struct alignas(64) Slot
            {
                std::vector<std::uint8_t> bytes;
                std::size_t raw_len = 0;
            };

            void send_loop()
            {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                constexpr std::size_t kOverhead = 4 + proto::kIvLen + proto::kTagLen;

                for (;;)
                {
                    std::size_t idx = kSlotCount;
                    if (ready_ring_.try_pop(idx))
                    {
                        Slot &s = slots_[idx];
                        const std::size_t wire_len = kOverhead + s.raw_len;
                        bool ok = cryptor_.seal_in_place(s.bytes, s.raw_len);
                        if (ok)
                        {
                            const auto t0 = std::chrono::steady_clock::now();
                            if (tunnel_ != nullptr)
                            {
                                ok = tunnel_->push_framed(
                                    std::span<const std::uint8_t>(s.bytes.data(), wire_len));
                            }
                            else
                            {
                                std::lock_guard<std::mutex> lock(tcp_write_mu_);
                                ok = send_all_tcp(tcp_sock_, s.bytes.data(), wire_len, stop_);
                            }
                            const auto dt_us = static_cast<std::uint64_t>(
                                std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count());
                            if (dt_us >= 5000)
                            {
                                stalls_.fetch_add(1, std::memory_order_relaxed);
                                std::uint64_t prev = peak_us_.load(std::memory_order_relaxed);
                                while (dt_us > prev && !peak_us_.compare_exchange_weak(prev, dt_us))
                                {
                                }
                            }
                        }
                        (void)free_ring_.try_push(idx);
                        if (!ok)
                        {
                            peer_dead_.store(true, std::memory_order_release);
                            return;
                        }
                        continue;
                    }

                    if (stop_.load(std::memory_order_acquire))
                        return;

                    const std::uint64_t seen = notify_seq_.load(std::memory_order_acquire);
                    if (stop_.load(std::memory_order_acquire))
                        return;
                    if (ready_ring_.try_pop(idx))
                    {
                        // 已在检查窗口内入队，立刻回到顶部消费
                        (void)ready_ring_.try_push(idx);
                        continue;
                    }
                    notify_seq_.wait(seen, std::memory_order_relaxed);
                }
            }

            static constexpr std::size_t kSlotCount = 4;
            static constexpr std::size_t kSlotCap = 1024 * 1024;

            crypto::FrameCryptor cryptor_;
            Win32RudpTunnel *tunnel_ = nullptr;
            SOCKET tcp_sock_ = INVALID_SOCKET;
            std::mutex tcp_write_mu_;

            std::array<Slot, kSlotCount> slots_{};
            LockFreeRing<kSlotCount> free_ring_{true};
            LockFreeRing<kSlotCount> ready_ring_{false};
            alignas(64) std::atomic<std::uint64_t> notify_seq_{0};
            std::atomic<bool> stop_{false};
            std::atomic<bool> peer_dead_{false};
            std::atomic<std::uint64_t> stalls_{0};
            std::atomic<std::uint64_t> peak_us_{0};
            std::thread worker_;
        };

    }  // namespace

    MirrorServer::MirrorServer(MirrorServerConfig cfg) : cfg_(std::move(cfg))
    {
        // 上次可能停在 --screen-off 的背光 0 状态；worker 重新拉起时先恢复，
        // 避免重启/升级后把用户留在黑屏里。
        (void)Win32Backlight::restore_dimmed_screen();
        state_.privacy = cfg_.privacy_mode;
        // 隐私模式下本机低层键盘钩子拦截物理键，Ctrl+P 作为本机退出隐私模式的紧急出口。
        backlight_.set_local_exit_handler(
            [this] { std::thread([this] { apply_privacy(false, true); }).detach(); });
    }

    MirrorServer::~MirrorServer()
    {
        stop_sync();
    }

    void MirrorServer::set_log_fn(LogFn fn)
    {
        std::lock_guard<std::mutex> lock(log_mu_);
        log_fn_ = std::move(fn);
    }

    namespace
    {
        void run_hidden_cmd(std::wstring cmdline)
        {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si,
                               &pi))
            {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }

        void exec_win32_power_action(input::PowerAction act, Win32InputInjector &injector,
                                     const std::function<void(const std::string &)> &log_fn)
        {
            switch (act)
            {
            case input::PowerAction::Reboot:
                log_fn("收到客户端系统指令：重启主机");
                run_hidden_cmd(L"shutdown.exe /r /t 0 /f");
                break;
            case input::PowerAction::Shutdown:
                log_fn("收到客户端系统指令：关闭主机");
                run_hidden_cmd(L"shutdown.exe /s /t 0 /f");
                break;
            case input::PowerAction::Lock: {
                log_fn("收到客户端系统指令：锁定屏幕");
                bool locked = false;
                const DWORD sid = WTSGetActiveConsoleSessionId();
                HANDLE tok = nullptr;
                if (sid != 0xFFFFFFFFu && WTSQueryUserToken(sid, &tok))
                {
                    STARTUPINFOW si{};
                    si.cb = sizeof(si);
                    si.dwFlags = STARTF_USESHOWWINDOW;
                    si.wShowWindow = SW_HIDE;
                    si.lpDesktop = const_cast<wchar_t *>(L"WinSta0\\Default");
                    std::wstring cmd = L"rundll32.exe user32.dll,LockWorkStation";
                    PROCESS_INFORMATION pi{};
                    if (CreateProcessAsUserW(tok, nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                    {
                        CloseHandle(pi.hThread);
                        CloseHandle(pi.hProcess);
                        locked = true;
                    }
                    CloseHandle(tok);
                }
                if (!locked)
                    (void)LockWorkStation();
                break;
            }
            case input::PowerAction::Sleep: {
                log_fn("收到客户端系统指令：系统睡眠");
                HMODULE mod = LoadLibraryW(L"powrprof.dll");
                if (mod != nullptr)
                {
                    using SetSuspendFn = BOOLEAN(WINAPI *)(BOOLEAN, BOOLEAN, BOOLEAN);
                    auto fn = reinterpret_cast<SetSuspendFn>(
                        GetProcAddress(mod, "SetSuspendState"));
                    if (fn != nullptr)
                        (void)fn(FALSE, FALSE, FALSE);
                    FreeLibrary(mod);
                }
                break;
            }
            case input::PowerAction::SendSas: {
                log_fn("收到客户端系统指令：发送 Ctrl+Alt+Del (SAS)");
                bool sent = false;
                HMODULE mod = LoadLibraryW(L"sas.dll");
                if (mod != nullptr)
                {
                    using SendSasFn = VOID(WINAPI *)(BOOL);
                    auto fn = reinterpret_cast<SendSasFn>(GetProcAddress(mod, "SendSAS"));
                    if (fn != nullptr)
                    {
                        fn(FALSE);
                        sent = true;
                    }
                    FreeLibrary(mod);
                }
                if (!sent)
                {
                    (void)injector.key_hid(0x4C, true, 0x05);
                    (void)injector.key_hid(0x4C, false, 0x05);
                }
                break;
            }
            }
        }
    }  // namespace

    void MirrorServer::update_config(const MirrorServerConfig &cfg)
    {
        bool privacy_changed = false;
        bool privacy_now = false;
        bool touch_changed = false;
        bool touch_now = true;
        bool connected = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            privacy_changed = cfg_.privacy_mode != cfg.privacy_mode;
            privacy_now = cfg.privacy_mode;
            touch_changed = cfg_.touch_enabled != cfg.touch_enabled;
            touch_now = cfg.touch_enabled;
            cfg_ = cfg;
        }
        if (touch_changed)
        {
            const bool eff =
                touch_now && live_client_wants_input_.load(std::memory_order_acquire);
            live_input_allowed_.store(eff, std::memory_order_release);
            bool is_conn = false;
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                is_conn = state_.connected;
                if (is_conn)
                    state_.input_active = eff;
            }
            if (is_conn)
            {
                std::function<void(std::uint8_t, std::uint8_t)> notifier;
                std::function<void()> releaser;
                {
                    std::lock_guard<std::mutex> lock(privacy_mu_);
                    notifier = control_notifier_;
                    if (!eff)
                        releaser = live_input_release_;
                }
                if (releaser)
                    releaser();
                if (notifier && live_client_wants_notice_.load(std::memory_order_acquire))
                    notifier(proto::kControlSubtypeInput, eff ? 1U : 0U);
                emit_log(eff ? "输入控制权限已实时恢复：允许客户端控制指针、触控与键盘" :
                               "输入控制权限已实时关闭：已禁止客户端一切输入与系统控制（仅观看）");
            }
        }
        if (privacy_changed)
        {
            {
                std::lock_guard<std::mutex> lock(state_mu_);
                connected = state_.connected;
                if (!connected)
                    state_.privacy = privacy_now;
            }
            if (connected)
            {
                // 正在投屏：立刻应用并通知客户端。
                apply_privacy(privacy_now, true);
            }
            else
            {
                // 没连接时只记意图，不实际关屏（否则人被锁在黑屏外面）。
                emit_log(privacy_now ? "隐私模式已记为开（客户端连接后生效）" :
                                       "隐私模式已记为关（客户端连接后生效）");
            }
        }
        if (!cfg.psk.empty())
        {
            std::lock_guard<std::mutex> lock(audio_srv_mu_);
            if (active_audio_srv_ != nullptr)
                active_audio_srv_->update_psk(cfg.psk);
            if (active_clipboard_srv_ != nullptr)
                active_clipboard_srv_->update_psk(cfg.psk);
        }
    }

    auto MirrorServer::state() const -> LiveState
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        return state_;
    }

    void MirrorServer::apply_privacy(bool on, bool notify_client)
    {
        bool ok = false;
        std::function<void(std::uint8_t, std::uint8_t)> notifier;
        {
            std::lock_guard<std::mutex> lock(privacy_mu_);
            {
                std::lock_guard<std::mutex> cfg_lock(cfg_mu_);
                cfg_.privacy_mode = on;
            }
            {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                state_.privacy = on;
            }
            ok = backlight_.set_enabled(on);
            if (notify_client)
                notifier = control_notifier_;
        }
        // 在锁外发送：写 socket 可能阻塞，不能拽着 privacy_mu_ 挡住会话收尾。
        // 回调捕获的是 sender 的 shared_ptr，即使此刻 sender 正在析构也安全。
        if (notifier)
            notifier(proto::kControlSubtypePrivacy, on ? 1U : 0U);
        if (on)
        {
            emit_log(ok ? "隐私模式 → 开（逐显示器隐私遮挡 + 本机输入拦截，远端画面不受影响；本机 "
                          "Ctrl+P 可退出）" :
                          "隐私模式 → 开（隐私遮挡失败：系统不支持 "
                          "exclude-from-capture/低层输入钩子且显卡不支持 gamma 调节）");
        }
        else
        {
            emit_log("隐私模式 → 关（已恢复本地显示与输入）");
        }
    }

    void MirrorServer::end_privacy_session()
    {
        bool was_active = false;
        {
            std::lock_guard<std::mutex> lock(privacy_mu_);
            {
                std::lock_guard<std::mutex> cfg_lock(cfg_mu_);
                cfg_.privacy_mode = false;
            }
            {
                std::lock_guard<std::mutex> state_lock(state_mu_);
                was_active = state_.privacy;
                state_.privacy = false;
            }
            if (was_active || backlight_.active())
                (void)backlight_.set_enabled(false);
        }
        if (was_active)
            emit_log("隐私模式 → 关（会话结束已恢复本地显示）");
    }

    void MirrorServer::emit_log(const std::string &msg) const
    {
        LogFn fn;
        {
            std::lock_guard<std::mutex> lock(log_mu_);
            fn = log_fn_;
        }
        if (fn)
            fn(msg);
        else
            std::println("{}", msg);
    }

    auto MirrorServer::start_async() -> std::string
    {
        if (bg_thread_.joinable())
            return {};
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            if (cfg_.psk.empty())
            {
                auto psk = crypto::load_psk();
                if (!psk.is_ok())
                    return psk.error().message;
                cfg_.psk.assign(reinterpret_cast<const char *>(psk->data()), psk->size());
            }
        }
        stop_.store(false, std::memory_order_release);
        bg_thread_ = std::thread([this] { (void)run(); });
        return {};
    }

    void MirrorServer::stop_sync() noexcept
    {
        request_stop();
        if (bg_thread_.joinable())
            bg_thread_.join();
    }

    void MirrorServer::request_stop() noexcept
    {
        stop_.store(true, std::memory_order_release);
        const SOCKET ls = static_cast<SOCKET>(listen_sock_);
        if (ls != INVALID_SOCKET)
        {
            listen_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
            closesocket(ls);
        }
    }

    auto MirrorServer::run() -> int
    {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        {
            emit_log("✗ WSAStartup 失败");
            return 1;
        }

        MirrorServerConfig snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            if (cfg_.psk.empty())
            {
                auto psk = crypto::load_psk();
                if (!psk.is_ok())
                {
                    emit_log("✗ " + psk.error().message);
                    WSACleanup();
                    return 1;
                }
                cfg_.psk.assign(reinterpret_cast<const char *>(psk->data()), psk->size());
            }
            else if (cfg_.psk.size() < proto::kMinPskLen)
            {
                emit_log(std::format("✗ --psk 太短（至少 {} 字节）", proto::kMinPskLen));
                WSACleanup();
                return 1;
            }
            snap = cfg_;
        }

        const MonitorGeometry mon = DxgiCapture::detect_primary_monitor(snap.monitor_index);
        emit_log("TethrLink Windows 镜像服务端（单进程低延迟 DXGI + MF 硬件编码）");
        emit_log(std::format("  镜像显示器 : {} ({}×{} @ {}Hz, 偏移 {},{})",
                             mon.name.empty() ? "Primary" : mon.name, mon.width, mon.height,
                             mon.refresh_hz, mon.left, mon.top));
        emit_log(std::format("  监听端口   : TCP/UDP {} (视频) · TCP {} (剪贴板) · TCP {} (音频)",
                             snap.port, static_cast<std::uint16_t>(snap.port + 2),
                             static_cast<std::uint16_t>(snap.port + 3)));
        emit_log(std::format("  主机指纹   : {}", core::uname_hash_hex().substr(0, 16)));
        const auto ips = enumerate_local_ipv4s();
        if (!ips.empty())
        {
            std::string joined;
            for (std::size_t i = 0; i < ips.size(); ++i)
            {
                if (i > 0)
                    joined += ", ";
                joined += ips[i];
            }
            emit_log("  本机地址   : " + joined);
        }

        Win32Discovery discovery;
        Win32ClipboardServer clipboard_srv;
        Win32AudioServer audio_srv;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(snap.port);
        addr.sin_addr.s_addr = INADDR_ANY;

        // 锁屏切换/服务接管端口时，旧实例退出与端口释放可能有短暂延迟：
        // 绑定遇端口占用时退避重试，直到成功或收到停止请求，避免 UI 后端因一时占用直接退出。
        SOCKET listen_s = INVALID_SOCKET;
        bool bind_ok = false;
        for (int attempt = 0; !stop_.load(std::memory_order_acquire); ++attempt)
        {
            listen_s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (listen_s == INVALID_SOCKET)
            {
                emit_log("✗ 创建监听 socket 失败");
                WSACleanup();
                return 1;
            }
            // SO_EXCLUSIVEADDRUSE：Windows 上 SO_REUSEADDR 允许多个 socket 同时绑定同一端口
            // （安全桌面 worker 与 Default 桌面 GUI 后端会互相抢 8765，客户端连到谁随机），
            // 改用独占绑定确保任一时刻只有一个后端监听。
            const BOOL exclusive = TRUE;
            (void)setsockopt(listen_s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                             reinterpret_cast<const char *>(&exclusive), sizeof(exclusive));
            if (bind(listen_s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0
                && listen(listen_s, 4) == 0)
            {
                bind_ok = true;
                break;
            }
            const int err = WSAGetLastError();
            closesocket(listen_s);
            listen_s = INVALID_SOCKET;
            if (err != WSAEADDRINUSE)
            {
                emit_log(std::format("✗ 绑定/监听端口 {} 失败 (WSA={})", snap.port, err));
                WSACleanup();
                return 1;
            }
            if (attempt == 0)
                emit_log(std::format("端口 {} 暂时被占用，等待旧实例释放后重试…", snap.port));
            Sleep(500);
        }
        if (!bind_ok)
        {
            WSACleanup();
            return 1;
        }
        listen_sock_ = static_cast<std::uintptr_t>(listen_s);

        discovery.start(snap.port, mon.width, mon.height);
        clipboard_srv.start(static_cast<std::uint16_t>(snap.port + 2), snap.psk,
                            [this](const std::string &m) { emit_log(m); });
        audio_srv.start(static_cast<std::uint16_t>(snap.port + 3), snap.psk,
                        [this](const std::string &m) { emit_log(m); });
        {
            std::lock_guard<std::mutex> lock(audio_srv_mu_);
            active_audio_srv_ = &audio_srv;
            active_clipboard_srv_ = &clipboard_srv;
        }
        struct AudioSrvGuard
        {
            std::mutex &mu;
            Win32AudioServer *&aptr;
            Win32ClipboardServer *&cptr;
            ~AudioSrvGuard()
            {
                std::lock_guard<std::mutex> lk(mu);
                aptr = nullptr;
                cptr = nullptr;
            }
        } audio_srv_guard{audio_srv_mu_, active_audio_srv_, active_clipboard_srv_};
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            state_.running = true;
            state_.port = snap.port;
        }
        emit_log("等待客户端连接…");

        while (!stop_.load(std::memory_order_acquire))
        {
            sockaddr_in peer{};
            int peer_len = sizeof(peer);
            SOCKET client = accept(listen_s, reinterpret_cast<sockaddr *>(&peer), &peer_len);
            if (client == INVALID_SOCKET)
            {
                if (stop_.load(std::memory_order_acquire))
                    break;
                continue;
            }
            const BOOL one = TRUE;
            (void)setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one),
                             sizeof(one));

            char ip_str[INET_ADDRSTRLEN]{};
            (void)InetNtopA(AF_INET, &peer.sin_addr, ip_str, sizeof(ip_str));
            std::string peer_ip(ip_str);

            bool expected = false;
            if (!session_busy_.compare_exchange_strong(expected, true))
            {
                emit_log(std::format("拒绝连接 {}（BUSY：已有会话运行中）", peer_ip));
                (void)send(client, reinterpret_cast<const char *>(proto::kMagicBusy.data()),
                           static_cast<int>(proto::kMagicBusy.size()), 0);
                closesocket(client);
                continue;
            }

            std::thread([this, client, peer_ip = std::move(peer_ip)]() mutable {
                struct BusyGuard
                {
                    std::atomic<bool> &flag;
                    ~BusyGuard() { flag.store(false, std::memory_order_release); }
                } busy_guard{session_busy_};
                handle_client(static_cast<std::uintptr_t>(client), std::move(peer_ip));
            }).detach();
        }

        // 等待仍在收尾的活动会话执行完 Win32VirtualDisplay::deactivate() 与声音路由恢复
        for (int w = 0; w < 30 && session_busy_.load(std::memory_order_acquire); ++w)
            Sleep(100);

        audio_srv.stop();
        clipboard_srv.stop();
        discovery.stop();
        // 兜底：无论会话线程是否已收尾，退出前都把物理显示器亮度恢复，
        // 并清掉隐私意图（与 Linux 停服务语义一致）。
        backlight_.restore();
        (void)Win32Backlight::restore_dimmed_screen();
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            cfg_.privacy_mode = false;
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            state_ = {};
        }
        const SOCKET ls = static_cast<SOCKET>(listen_sock_);
        if (ls != INVALID_SOCKET)
        {
            listen_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
            closesocket(ls);
        }
        WSACleanup();
        return 0;
    }

    void MirrorServer::handle_client(std::uintptr_t client_sock_raw, std::string peer_ip)
    {
        const SOCKET conn = static_cast<SOCKET>(client_sock_raw);
        struct SockCloser
        {
            SOCKET s;
            ~SockCloser()
            {
                if (s != INVALID_SOCKET)
                    closesocket(s);
            }
        } closer{conn};

        // 会话期间阻止主机休眠与息屏，并在接入瞬间主动尝试唤醒已熄灭的显示器：
        // · PowerRequestDisplayRequired + ES_DISPLAY_REQUIRED 阻止会话期间再次息屏；
        // · 在独立短线程上切入当前活动输入桌面（含锁屏 Winlogon）发送 SC_MONITORPOWER(-1)
        //   与零净位移相对鼠标微动（+1px / -1px），避免污染当前采集线程的桌面绑定。
        // 注：此流程可立刻唤醒非 Modern Standby（S3 / 桌面 DPMS 息屏）主机到锁屏界面；
        // 若主机已进入 Modern Standby（S0ix DRIPS），内核会忽略所有用户态唤醒 API（需 VHF
        // 内核虚拟 HID 驱动或使用 --screen-off 零背光模式）。
        struct ExecutionStateGuard
        {
            HANDLE power_req = nullptr;
            bool sys_req = false;
            bool disp_req = false;
            bool armed = false;

            static void wake_display_on_connect() noexcept
            {
                std::thread([] {
                    HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
                    if (desk == nullptr)
                    {
                        desk = OpenInputDesktop(0, FALSE,
                                                DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS
                                                    | DESKTOP_SWITCHDESKTOP);
                    }
                    if (desk != nullptr)
                        (void)SetThreadDesktop(desk);

                    (void)SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, -1);

                    INPUT nudge[2]{};
                    nudge[0].type = INPUT_MOUSE;
                    nudge[0].mi.dwFlags = MOUSEEVENTF_MOVE;
                    nudge[0].mi.dx = 1;
                    nudge[0].mi.dy = 0;
                    nudge[0].mi.dwExtraInfo = kInjectedInputMarker;
                    nudge[1].type = INPUT_MOUSE;
                    nudge[1].mi.dwFlags = MOUSEEVENTF_MOVE;
                    nudge[1].mi.dx = -1;
                    nudge[1].mi.dy = 0;
                    nudge[1].mi.dwExtraInfo = kInjectedInputMarker;
                    (void)SendInput(2, nudge, sizeof(INPUT));

                    if (desk != nullptr)
                        CloseDesktop(desk);
                }).join();
            }

            ExecutionStateGuard()
            {
                REASON_CONTEXT ctx{};
                ctx.Version = POWER_REQUEST_CONTEXT_VERSION;
                ctx.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
                ctx.Reason.SimpleReasonString =
                    const_cast<LPWSTR>(L"TethrLink 远程会话保持显示与系统唤醒");
                power_req = PowerCreateRequest(&ctx);
                if (power_req != nullptr && power_req != INVALID_HANDLE_VALUE)
                {
                    sys_req = (PowerSetRequest(power_req, PowerRequestSystemRequired) != FALSE);
                    disp_req = (PowerSetRequest(power_req, PowerRequestDisplayRequired) != FALSE);
                }
                else
                {
                    power_req = nullptr;
                }
                if (SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED
                                            | ES_DISPLAY_REQUIRED)
                    != 0)
                {
                    armed = true;
                }
                wake_display_on_connect();
            }

            ~ExecutionStateGuard()
            {
                if (power_req != nullptr)
                {
                    if (disp_req)
                        (void)PowerClearRequest(power_req, PowerRequestDisplayRequired);
                    if (sys_req)
                        (void)PowerClearRequest(power_req, PowerRequestSystemRequired);
                    CloseHandle(power_req);
                }
                if (armed)
                    (void)SetThreadExecutionState(ES_CONTINUOUS);
            }
        } execution_guard;

        // ── 1. 读取 TLHELO ───────────────────────────────────────────────────
        set_recv_timeout_ms(conn, 5000);
        net::HelloReader reader;
        std::array<std::uint8_t, 256> tmp{};
        while (!reader.done())
        {
            const int n =
                recv(conn, reinterpret_cast<char *>(tmp.data()), static_cast<int>(tmp.size()), 0);
            if (n <= 0)
            {
                if (reader.buffered() >= net::kHelloFixedLen && reader.finish_with_partial())
                    break;
                emit_log(std::format("握手失败（{}）：hello 读取中断", peer_ip));
                return;
            }
            reader.feed(std::span<const std::uint8_t>(tmp.data(), static_cast<std::size_t>(n)));
        }
        if (!reader.done())
        {
            emit_log(std::format("握手失败（{}）：hello 魔数不符", peer_ip));
            return;
        }
        const MirrorServerConfig cfg = [this] {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            return cfg_;
        }();
        const auto &hello = reader.hello();
        emit_log(std::format("接入客户端：{} ({}) — 设备屏 {}×{}", hello.device_name, peer_ip,
                             hello.screen_w, hello.screen_h));

        // ── 2. 读取 TLX1 扩展块 ──────────────────────────────────────────────
        set_recv_timeout_ms(conn, 1500);
        const auto left = reader.leftover();
        std::vector<std::uint8_t> ext_buf(left.begin(), left.end());
        auto fill_to = [&](std::size_t want) -> bool {
            while (ext_buf.size() < want)
            {
                const int n = recv(conn, reinterpret_cast<char *>(tmp.data()),
                                   static_cast<int>(tmp.size()), 0);
                if (n <= 0)
                    return false;
                ext_buf.insert(ext_buf.end(), tmp.begin(), tmp.begin() + n);
            }
            return true;
        };
        if (!fill_to(proto::kExtHeaderLen))
        {
            emit_log("握手失败：缺少 TLX1 扩展块");
            return;
        }
        std::array<std::uint8_t, proto::kExtHeaderLen> ext_hdr{};
        std::copy_n(ext_buf.begin(), proto::kExtHeaderLen, ext_hdr.begin());
        const auto parsed_hdr = ext::parse_header(ext_hdr);
        if (!parsed_hdr.is_ok())
        {
            emit_log("握手失败：TLX1 头部无效");
            return;
        }
        const auto cap_len = static_cast<std::size_t>(parsed_hdr->cap_len);
        if (cap_len > 0 && !fill_to(proto::kExtHeaderLen + cap_len))
        {
            emit_log("握手失败：TLX1 载荷不完整");
            return;
        }
        const std::vector<std::uint8_t> ext_payload(
            ext_buf.begin() + proto::kExtHeaderLen,
            ext_buf.begin() + static_cast<std::ptrdiff_t>(proto::kExtHeaderLen + cap_len));

        // ── 3. 身份、指纹与会话密钥派生 ──────────────────────────────────────
        const auto id = ext::parse_client_identity(ext_hdr, ext_payload);
        if (!id.has_value() || !ext::identity_matches(id->tag, id->version))
        {
            emit_log("握手失败：客户端身份校验不通过");
            return;
        }
        const auto peer_connect = ext::parse_client_connect(ext_hdr, ext_payload);
        if (!peer_connect.has_value() || !ext::connect_matches(*peer_connect))
        {
            emit_log("握手失败：connect 指纹不匹配（请在客户端刷新发现或重新配对）");
            return;
        }
        const auto client_nonce = ext::parse_client_nonce(ext_hdr, ext_payload);
        if (!client_nonce.has_value())
        {
            emit_log("握手失败：缺少客户端随机数");
            return;
        }

        crypto::Nonce16 server_nonce{};
        (void)BCryptGenRandom(nullptr, server_nonce.data(), static_cast<ULONG>(server_nonce.size()),
                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);

        const crypto::Psk psk_span(reinterpret_cast<const std::uint8_t *>(cfg.psk.data()),
                                   cfg.psk.size());
        auto derived = crypto::derive_session_keys(*client_nonce, server_nonce, psk_span);
        if (!derived.is_ok())
        {
            emit_log("握手失败：" + derived.error().message);
            return;
        }
        crypto::SessionKeys keys = *derived;

        const auto req_caps = ext::parse_capabilities(ext_hdr, ext_payload);
        const bool client_wants_input = req_caps.has_value() && req_caps->wants_pointer_input();
        const bool want_input = cfg.touch_enabled && client_wants_input;
        const auto flags = ext::parse_requested_flags(ext_hdr, ext_payload);
        const bool client_wants_notice = (flags & proto::kFlagServerNotice) != 0;
        const bool want_mirror = (flags & 0x01) != 0;
        const bool client_adapt = (flags & 0x02) != 0;
        const bool client_tcp_only = (flags & 0x04) != 0;
        const bool client_fec = (flags & proto::kFlagFec) != 0;
        if ((flags & proto::kFlagAesGcm) != 0)
            keys.alg = proto::FrameAlg::AesGcm;
        const auto req_size = ext::parse_requested_size(ext_hdr, ext_payload);

        const int req_bitrate = ext::parse_requested_bitrate(ext_hdr, ext_payload);
        const int floor_kbps =
            client_adapt ? std::max(600, req_bitrate > 0 ? req_bitrate : 1500) : 0;

        const bool is_wide = peer_is_wide(peer_ip);
        const auto req_codec = ext::parse_codec_preference(ext_hdr, ext_payload);
        proto::CodecPref use_codec = proto::CodecPref::H264;
        if (cfg.codec == proto::CodecPref::Auto)
        {
            // 自动模式默认优先 H.264（Intel QSV / NVENC H.264 MFT 在 2800×2000 等非 32 对齐分辨率下最稳定，
            // 避免部分 Intel HEVC MFT 驱动触发 MEError 意外断流）；仅在客户端显式指定 H.265 时启用 HEVC。
            use_codec = (req_codec == proto::CodecPref::H265) ? proto::CodecPref::H265 :
                                                                proto::CodecPref::H264;
        }
        else if (cfg.codec == proto::CodecPref::H265)
        {
            use_codec = proto::CodecPref::H265;
        }
        else if (cfg.codec == proto::CodecPref::H264)
        {
            use_codec = proto::CodecPref::H264;
        }
        else
        {
            emit_log("提示：Windows 端当前仅支持 H.264 / H.265 编码，已自动回落到 H.264");
            use_codec = proto::CodecPref::H264;
        }

        const int req_fps = ext::parse_requested_fps(ext_hdr, ext_payload);
        const int cap_fps = cfg.fps > 0 ? cfg.fps : 60;
        const int eff_fps = std::clamp(req_fps > 0 ? req_fps : cap_fps, 15, cap_fps);

        // ── 4. 扩展屏 / 镜像显示器选择 + DXGI 采集 + MF 硬件编码器 ───────────
        Win32VirtualDisplay vdd;
        int chosen_monitor_idx = cfg.monitor_index;
        MonitorGeometry mon = DxgiCapture::detect_primary_monitor(chosen_monitor_idx);
        bool extended_active = false;

        if (!want_mirror)
        {
            // 按客户端请求尺寸或平板原生分辨率推导扩展屏分辨率：
            // 允许直通 2.8K 平板（如 2800×2000）做 1:1 点对点输出，避免 2048 截断导致平板端二次插值发糊；
            // 仅对超过 2880 的超宽/4K 屏做自动封顶，兼顾 60fps 硬编稳定。
            int want_w = 0;
            int want_h = 0;
            if (req_size.width > 0 && req_size.height > 0)
            {
                want_w = req_size.width;
                want_h = req_size.height;
            }
            else if (req_size.height > 0 && hello.screen_w > 0 && hello.screen_h > 0)
            {
                want_h = req_size.height;
                const int long_s = std::max(hello.screen_w, hello.screen_h);
                const int short_s = std::min(hello.screen_w, hello.screen_h);
                want_w = std::max(640, (want_h * long_s) / std::max(1, short_s));
            }
            else if (cfg.width > 0 && cfg.height > 0)
            {
                want_w = cfg.width;
                want_h = cfg.height;
            }
            else if (hello.screen_w > 0 && hello.screen_h > 0)
            {
                const int long_s = std::max(hello.screen_w, hello.screen_h);
                const int short_s = std::min(hello.screen_w, hello.screen_h);
                if (long_s > 2880)
                {
                    want_w = 2880;
                    want_h = std::max(480, (2880 * short_s) / long_s);
                }
                else
                {
                    want_w = long_s;
                    want_h = short_s;
                }
            }
            else
            {
                want_w = mon.width;
                want_h = mon.height;
            }
            want_w &= ~1;
            want_h &= ~1;

            if (auto ext_mon = vdd.activate(want_w, want_h, eff_fps,
                                            [this](const std::string &m) { emit_log(m); });
                ext_mon.has_value())
            {
                chosen_monitor_idx = ext_mon->dxgi_index;
                mon = ext_mon->geometry;
                extended_active = true;
                emit_log(std::format("  显示模式   : 扩展副屏 {} ({} · {}×{} @ {}Hz, 偏移 {},{})",
                                     ext_mon->device_name, ext_mon->friendly_name, mon.width,
                                     mon.height, mon.refresh_hz, mon.left, mon.top));
            }
            else
            {
                emit_log("  显示模式   : 请求扩展屏但未检测到 "
                         "Virtual-Display-Driver（MttVDD）或第二块屏，已回落主屏镜像");
            }
        }
        else
        {
            emit_log(std::format("  显示模式   : 主屏镜像 {} ({}×{} @ {}Hz)", mon.name, mon.width,
                                 mon.height, mon.refresh_hz));
        }

        int raw_w = mon.width;
        int raw_h = mon.height;
        if (!extended_active)
        {
            if (cfg.width > 0 && cfg.height > 0)
            {
                raw_w = cfg.width;
                raw_h = cfg.height;
            }
            else if (cfg.height > 0 && mon.height > 0)
            {
                raw_h = cfg.height;
                raw_w = std::max(64, (cfg.height * mon.width) / mon.height);
            }
            else if (cfg.width > 0 && mon.width > 0)
            {
                raw_w = cfg.width;
                raw_h = std::max(64, (cfg.width * mon.height) / mon.width);
            }
        }
        const int out_w = std::max(64, raw_w & ~1);
        const int out_h = std::max(64, raw_h & ~1);
        int cur_kbps = cfg.bitrate_kbps > 0 ?
                           cfg.bitrate_kbps :
                           default_bitrate_kbps(out_w, out_h, eff_fps,
                                                use_codec == proto::CodecPref::H265, is_wide);
        if (!client_adapt && req_bitrate > 0)
            cur_kbps = std::clamp(req_bitrate, 1000, 60000);
        const int start_kbps = cur_kbps;

        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        struct ComGuard
        {
            ~ComGuard() { CoUninitialize(); }
        } com_guard;

        DxgiCapture capture;
        if (auto st = capture.init(out_w, out_h, chosen_monitor_idx); !st.is_ok())
        {
            emit_log("✗ DXGI 采集初始化失败：" + st.error().message);
            return;
        }

        // 先构造编码器探测实际可用 codec（例如无 HEVC 硬编时回落 H.264，握手应答必须如实告知客户端）
        std::atomic<bool> session_stop{false};
        std::unique_ptr<Win32RudpTunnel> udp_tunnel;
        std::shared_ptr<WinFrameSender> sender;

        std::mutex idr_mu;
        std::vector<std::uint8_t> last_idr;
        std::int64_t last_send_ms = 0;
        std::atomic<bool> keyframe_gate{false};
        std::atomic<std::uint64_t> frames_total{0};
        std::atomic<std::uint64_t> bytes_total{0};
        std::atomic<std::uint64_t> dropped_total{0};
        std::atomic<std::uint64_t> src_total{0};

        MfEncoder encoder;
        MfEncoder::Config ecfg{};
        ecfg.width = out_w;
        ecfg.height = out_h;
        ecfg.fps = eff_fps;
        ecfg.bitrate_kbps = cur_kbps;
        ecfg.codec = use_codec;

        auto on_encoded = [&](std::span<const std::uint8_t> annexb, bool is_kf) {
            if (sender == nullptr || session_stop.load(std::memory_order_acquire))
                return;
            if (keyframe_gate.load(std::memory_order_relaxed) && !is_kf)
            {
                dropped_total.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (is_kf)
                keyframe_gate.store(false, std::memory_order_relaxed);

            const auto wr = sender->write(annexb);
            if (wr == WinFrameSender::WriteResult::Failed)
            {
                session_stop.store(true, std::memory_order_release);
                return;
            }
            if (wr == WinFrameSender::WriteResult::Dropped)
            {
                dropped_total.fetch_add(1, std::memory_order_relaxed);
                keyframe_gate.store(true, std::memory_order_relaxed);
                encoder.request_keyframe();
                return;
            }

            frames_total.fetch_add(1, std::memory_order_relaxed);
            bytes_total.fetch_add(annexb.size() + 32, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(idr_mu);
                last_send_ms = now_ms();
                if (is_kf)
                    last_idr.assign(annexb.begin(), annexb.end());
            }
        };

        if (auto st =
                encoder.init(ecfg, capture.has_gpu_vp() ? capture.device() : nullptr, on_encoded);
            !st.is_ok())
        {
            emit_log("✗ 硬件/软件编码器初始化失败：" + st.error().message);
            return;
        }
        use_codec = encoder.is_hevc() ? proto::CodecPref::H265 : proto::CodecPref::H264;
        emit_log(std::format("  编码器     : {} ({}, {} @ {}fps, {} kbps, ABR={})",
                             encoder.encoder_name(),
                             encoder.is_hardware() ? "硬件零拷贝" : "软件回退",
                             use_codec == proto::CodecPref::H265 ? "H.265" : "H.264", eff_fps,
                             cur_kbps, floor_kbps > 0 ? "开" : "关"));

        // ── 5. 提前切换声音路由 + 准备 UDP 通道并发送握手应答 ────────────────
        // 在发送 TLOK2 前切好 Process Loopback（仅平板有声），避免客户端连上 TCP 8768 后
        // 先开物理扬声器再触发 mid-stream 切源造成首秒卡顿与延迟偏移；断开时由 RAII 自动还原。
        {
            std::lock_guard<std::mutex> lk(audio_srv_mu_);
            if (active_audio_srv_ != nullptr)
                active_audio_srv_->set_phone_only(true);
        }
        struct AudioRouteRestoreGuard
        {
            std::mutex &mu;
            Win32AudioServer *&ptr;
            ~AudioRouteRestoreGuard()
            {
                std::lock_guard<std::mutex> lk(mu);
                if (ptr != nullptr)
                {
                    ptr->disconnect_client();
                    ptr->restore_route();
                }
            }
        } audio_route_guard{audio_srv_mu_, active_audio_srv_};

        SOCKET udp_sock = INVALID_SOCKET;
        if (cfg.enable_udp && !client_tcp_only)
        {
            udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (udp_sock != INVALID_SOCKET)
            {
                // 与 TCP 监听一致使用独占绑定，避免同一端口上残留/重叠 socket 分走 POKE 包导致打洞概率性失败。
                const BOOL exclusive = TRUE;
                (void)setsockopt(udp_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                                 reinterpret_cast<const char *>(&exclusive), sizeof(exclusive));
                // 与 Linux probe_udp_socket 对齐：Windows 默认 SO_RCVBUF 只有 64KB，
                // 高帧率下客户端 NACK/补包成簇到达会被内核直接丢弃（造成 NACK 风暴与 RTT 虚高）。
                const int rcvbuf = 8 * 1024 * 1024;
                (void)setsockopt(udp_sock, SOL_SOCKET, SO_RCVBUF,
                                 reinterpret_cast<const char *>(&rcvbuf), sizeof(rcvbuf));
                sockaddr_in uaddr{};
                uaddr.sin_family = AF_INET;
                uaddr.sin_port = htons(cfg.port);
                uaddr.sin_addr.s_addr = INADDR_ANY;
                if (bind(udp_sock, reinterpret_cast<const sockaddr *>(&uaddr), sizeof(uaddr)) != 0)
                {
                    closesocket(udp_sock);
                    udp_sock = INVALID_SOCKET;
                }
            }
        }

        const bool use_gcm = keys.alg == proto::FrameAlg::AesGcm;
        const auto magic =
            use_gcm ?
                (want_input ? std::span(proto::kMagicOk2Gcm) : std::span(proto::kMagicOkGcm)) :
                (want_input ? std::span(proto::kMagicOk2) : std::span(proto::kMagicOk));
        std::string reply(magic.begin(), magic.end());
        reply.resize(magic.size() + 9, '\0');
        net::put_be32(reinterpret_cast<std::uint8_t *>(reply.data()) + magic.size(),
                      static_cast<std::uint32_t>(out_w));
        net::put_be32(reinterpret_cast<std::uint8_t *>(reply.data()) + magic.size() + 4,
                      static_cast<std::uint32_t>(out_h));
        reply[magic.size() + 8] = static_cast<char>(use_codec);
        reply.append(reinterpret_cast<const char *>(server_nonce.data()), server_nonce.size());
        const auto connect_hash = core::uname_hash();
        reply.append(reinterpret_cast<const char *>(connect_hash.data()), connect_hash.size());
        std::vector<StunEndpoint> udp_externals;
        std::string udp_stun_target;
        if (udp_sock != INVALID_SOCKET)
        {
            udp_externals = probe_stun_mappings(udp_sock, 900, &udp_stun_target);
            if (!udp_externals.empty())
            {
                std::string desc;
                for (std::size_t i = 0; i < udp_externals.size(); ++i)
                {
                    if (i > 0)
                        desc += " / ";
                    desc += udp_externals[i].ip + ":" + std::to_string(udp_externals[i].port);
                }
                emit_log("  UDP 公网出口: " + desc);
            }
            else
            {
                emit_log("  UDP 公网出口: 未获取到映射，将下发全部本机网卡地址供逐个自适应尝试");
            }
        }
        // 原生触控能力按真实 InjectTouchInput 初始化结果上报；服务进程若无法初始化则报 nt=0，
        // Android 端会自动回退到触控板/鼠标手势模型，而不是发来的触点被服务端直接丢弃。
        const bool native_touch_ok = want_input && Win32InputInjector::probe_native_touch();
        reply +=
            (udp_sock != INVALID_SOCKET) ?
                encode_udp_coord_line(cfg.port, enumerate_local_ipv4s(), udp_externals,
                                      native_touch_ok, udp_stun_target) :
                std::format("TLPI1|-|0|0|0|0||{}\n", native_touch_ok ? "nt=1,os=win" : "os=win");

        if (!send_all_tcp(conn, reinterpret_cast<const std::uint8_t *>(reply.data()), reply.size(),
                          stop_))
        {
            if (udp_sock != INVALID_SOCKET)
                closesocket(udp_sock);
            return;
        }

        // ── 6. 等待 UDP 打洞（局域网 1200ms / 广域跨出口 2600ms，超时自动走 TCP）──
        std::atomic<int> client_rtt_p95{0};
        std::atomic<std::uint64_t> client_drop_accum{0};
        std::atomic<std::uint64_t> client_stats_seq{0};
        std::atomic<std::int64_t> last_kf_req_ms{0};
        auto request_kf_throttled = [&encoder, &keyframe_gate, &client_rtt_p95, &last_kf_req_ms,
                                     is_wide]() noexcept {
            const auto now = now_ms();
            const int rtt = client_rtt_p95.load(std::memory_order_relaxed);
            const std::int64_t min_cd = is_wide ? 1000 : 400;
            const std::int64_t cd =
                std::clamp<std::int64_t>(static_cast<std::int64_t>(rtt) * 3 / 2, min_cd, 2200);
            auto prev = last_kf_req_ms.load(std::memory_order_relaxed);
            if (prev > 0 && now - prev < cd)
                return;
            if (!last_kf_req_ms.compare_exchange_strong(prev, now, std::memory_order_relaxed))
                return;
            keyframe_gate.store(true, std::memory_order_relaxed);
            encoder.request_keyframe();
        };

        if (udp_sock != INVALID_SOCKET)
        {
            sockaddr_in udp_peer{};
            bool fast_mac = false;
            const int punch_ms = is_wide ? 3400 : 1500;
            if (wait_udp_punch(udp_sock, keys, punch_ms, udp_peer, stop_, &fast_mac))
            {
                udp_tunnel = std::make_unique<Win32RudpTunnel>(
                    udp_sock, udp_peer, keys, conn, client_fec,
                    [request_kf_throttled] { request_kf_throttled(); },
                    [&](int rtt, int drop_d, int /*nack_d*/) {
                        client_rtt_p95.store(rtt, std::memory_order_relaxed);
                        if (drop_d > 0)
                            client_drop_accum.fetch_add(static_cast<std::uint64_t>(drop_d),
                                                        std::memory_order_relaxed);
                        client_stats_seq.fetch_add(1, std::memory_order_release);
                    },
                    fast_mac);
                udp_tunnel->set_on_log([this](const std::string &msg) { emit_log(msg); });
                udp_tunnel->set_allow_udp_recover(client_wants_notice);
                udp_tunnel->start();
                udp_sock = INVALID_SOCKET;  // 所有权已交予 Win32RudpTunnel
                emit_log(std::format("  传输通道   : UDP RUDP 直推（FEC={}，校验={}，加密={}）",
                                     client_fec ? "开" : "关",
                                     fast_mac ? "SipHash-2-4" : "HMAC-SHA256",
                                     use_gcm ? "AES-128-GCM" : "CTR+HMAC"));
            }
            else
            {
                closesocket(udp_sock);
                udp_sock = INVALID_SOCKET;
                emit_log(std::format("  传输通道   : TCP 直连（UDP 打洞超时，加密={}）",
                                     use_gcm ? "AES-128-GCM" : "CTR+HMAC"));
            }
        }
        else
        {
            emit_log(std::format("  传输通道   : TCP 直连（加密={}）",
                                 use_gcm ? "AES-128-GCM" : "CTR+HMAC"));
        }

        sender = std::make_shared<WinFrameSender>(keys, udp_tunnel.get(), conn);
        sender->start();

        // 注册隐私状态下发回调（shared_ptr 持有 sender，避免与收尾析构竞态）。
        {
            std::lock_guard<std::mutex> lock(privacy_mu_);
            control_notifier_ = [sender](std::uint8_t subtype, std::uint8_t value) {
                (void)sender->write_control(subtype, value);
            };
        }
        struct NotifierGuard
        {
            std::mutex *mu;
            std::function<void(std::uint8_t, std::uint8_t)> *fn;
            void clear() noexcept
            {
                std::lock_guard<std::mutex> lock(*mu);
                *fn = nullptr;
            }
            ~NotifierGuard() { clear(); }
        } privacy_guard{&privacy_mu_, &control_notifier_};

        // 客户端已经通过握手；如果之前用 --screen-off 只关了背光，此时恢复亮度
        // （如果同时开了隐私模式，下面 apply_privacy 会按隐私逻辑重新压到 0）。
        (void)Win32Backlight::restore_dimmed_screen();

        // 会话开始时应用隐私意图，并把当前状态同步给客户端（平板端按钮靠它刷新）。
        bool want_privacy = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            want_privacy = cfg_.privacy_mode;
        }
        if (want_privacy)
        {
            apply_privacy(true, false);
        }
        else
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            state_.privacy = false;
        }
        (void)sender->write_control(proto::kControlSubtypePrivacy, want_privacy ? 1U : 0U);

        // ── 7. 加密输入通道线程（鼠标 + 原生多点触控 + 键盘 + UTF-16 文本）──
        Win32InputInjector input_injector(capture.monitor());
        live_client_wants_input_.store(client_wants_input, std::memory_order_release);
        live_client_wants_notice_.store(client_wants_notice, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            live_input_allowed_.store(cfg_.touch_enabled && client_wants_input,
                                      std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(privacy_mu_);
            live_input_release_ = [&input_injector]() { input_injector.release_all(); };
        }
        struct InputLiveGuard
        {
            MirrorServer *self;
            ~InputLiveGuard()
            {
                self->live_input_allowed_.store(false, std::memory_order_release);
                self->live_client_wants_input_.store(false, std::memory_order_release);
                self->live_client_wants_notice_.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> lock(self->privacy_mu_);
                self->live_input_release_ = nullptr;
            }
        } input_live_guard{this};
        if (client_wants_notice)
        {
            (void)sender->write_control(
                proto::kControlSubtypeInput,
                live_input_allowed_.load(std::memory_order_acquire) ? 1U : 0U);
        }

        emit_log(std::format("  输入注入   : 鼠标/键盘={}，原生多点触控={}{}",
                             want_input ? "开" : "关",
                             (client_wants_input && input_injector.touch_ready()) ? "可用" :
                                                                                    "不可用",
                             (client_wants_input && !input_injector.touch_ready()) ?
                                 std::format("（err={}，触控回退鼠标模拟）",
                                             Win32InputInjector::native_touch_init_error()) :
                                 ""));

        // 将带内 UDP 实时输入（kTypeInput = 9）接入 Win32InputInjector（内置互斥锁线程安全），
        // 避免触控/鼠标绕行 VPN TCP 中继产生卡顿；每批均动态校验 live_input_allowed_。
        if (client_wants_input && udp_tunnel != nullptr)
        {
            udp_tunnel->set_on_input([this, &input_injector](
                                         std::span<const std::uint8_t> raw_frames,
                                         std::uint16_t state_extra) {
                if (!live_input_allowed_.load(std::memory_order_acquire))
                    return;
                std::size_t off = 0;
                bool touch_open = false;
                while (off + 2 <= raw_frames.size())
                {
                    const auto type = static_cast<proto::InputType>(raw_frames[off]);
                    const std::size_t len = raw_frames[off + 1];
                    off += 2;
                    if (off + len > raw_frames.size())
                        break;
                    const auto *payload = raw_frames.data() + off;
                    off += len;
                    if (type != proto::InputType::Touch && touch_open)
                    {
                        input_injector.flush_touch_frame();
                        touch_open = false;
                    }
                    switch (type)
                    {
                    case proto::InputType::PointerMotion:
                        if (len == 8)
                            (void)input_injector.move_to(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::PointerButton:
                        if (len == 2)
                            (void)input_injector.button(payload[0], payload[1] != 0);
                        break;
                    case proto::InputType::PointerAxis:
                        if (len == 8)
                            input_injector.axis(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::PointerWheel:
                        if (len == 8)
                            input_injector.wheel(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::Touch:
                        if (len == 10
                            && input_injector.touch_event(payload[0], payload[1],
                                                          be_f32(payload + 2), be_f32(payload + 6),
                                                          false))
                        {
                            touch_open = true;
                        }
                        break;
                    case proto::InputType::InputBatch: {
                        std::size_t boff = 0;
                        bool btouch = false;
                        while (boff + 2 <= len)
                        {
                            const auto stype = static_cast<proto::InputType>(payload[boff]);
                            const std::size_t slen = payload[boff + 1];
                            boff += 2;
                            if (boff + slen > len)
                                break;
                            const auto *sp = payload + boff;
                            boff += slen;
                            if (stype == proto::InputType::PointerMotion)
                            {
                                if (slen == 4)
                                {
                                    (void)input_injector.move_to(
                                        static_cast<float>(be_u16(sp)) / 65535.0F,
                                        static_cast<float>(be_u16(sp + 2)) / 65535.0F);
                                }
                                else if (slen == 8)
                                {
                                    (void)input_injector.move_to(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::PointerButton && slen == 2)
                            {
                                (void)input_injector.button(sp[0], sp[1] != 0);
                            }
                            else if (stype == proto::InputType::PointerAxis)
                            {
                                if (slen == 4)
                                {
                                    input_injector.axis(static_cast<float>(be_i16(sp)) / 256.0F,
                                                        static_cast<float>(be_i16(sp + 2))
                                                            / 256.0F);
                                }
                                else if (slen == 8)
                                {
                                    input_injector.axis(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::PointerWheel)
                            {
                                if (slen == 4)
                                {
                                    input_injector.wheel(static_cast<float>(be_i16(sp)) / 256.0F,
                                                         static_cast<float>(be_i16(sp + 2))
                                                             / 256.0F);
                                }
                                else if (slen == 8)
                                {
                                    input_injector.wheel(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::Touch)
                            {
                                if (slen == 6
                                    && input_injector.touch_event(
                                        sp[0], sp[1], static_cast<float>(be_u16(sp + 2)) / 65535.0F,
                                        static_cast<float>(be_u16(sp + 4)) / 65535.0F, false))
                                {
                                    btouch = true;
                                }
                                else if (slen == 10
                                         && input_injector.touch_event(sp[0], sp[1], be_f32(sp + 2),
                                                                       be_f32(sp + 6), false))
                                {
                                    btouch = true;
                                }
                            }
                        }
                        if (btouch)
                            input_injector.flush_touch_frame();
                        break;
                    }
                    default: break;
                    }
                }
                if (touch_open)
                    input_injector.flush_touch_frame();
                if ((state_extra & 0x8000U) != 0U)
                {
                    input_injector.reconcile_input_state(
                        static_cast<std::uint16_t>(state_extra & 0x03FFU),
                        static_cast<std::uint8_t>((state_extra >> 10) & 0x07U));
                }
            });
            emit_log("  实时输入   : RUDP 带内低延迟通道（支持触控/鼠标 P2P 直连）");
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            state_.connected = true;
            state_.client_name = hello.device_name;
            state_.resolution = std::format("{}×{}", out_w, out_h);
            state_.codec_name = (use_codec == proto::CodecPref::H265) ? "H.265" : "H.264";
            state_.input_active = want_input;
            state_.fps = 0;
            state_.dropped = 0;
            state_.overflows = 0;
        }

        std::thread input_thread([&] {
            set_recv_timeout_ms(conn, 0);
            set_send_timeout_ms(conn, 2000);
            crypto::FrameVerifier verifier(keys);
            std::vector<std::uint8_t> rx_buf;
            rx_buf.reserve(8192);
            std::array<std::uint8_t, 4096> chunk{};
            bool touch_open = false;

            while (!stop_.load(std::memory_order_acquire)
                   && !session_stop.load(std::memory_order_acquire))
            {
                WSAPOLLFD pfd{};
                pfd.fd = conn;
                pfd.events = POLLRDNORM;
                const int pr = WSAPoll(&pfd, 1, 200);
                if (pr < 0)
                    break;
                if (pr == 0)
                    continue;
                if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0
                    && (pfd.revents & POLLRDNORM) == 0)
                {
                    break;
                }

                const int n = recv(conn, reinterpret_cast<char *>(chunk.data()),
                                   static_cast<int>(chunk.size()), 0);
                if (n <= 0)
                    break;
                rx_buf.insert(rx_buf.end(), chunk.begin(), chunk.begin() + n);

                std::size_t off = 0;
                while (off + 2 <= rx_buf.size())
                {
                    const auto type = static_cast<proto::InputType>(rx_buf[off]);
                    const std::size_t len = rx_buf[off + 1];
                    if (off + 2 + len > rx_buf.size())
                        break;
                    const std::uint8_t *body = rx_buf.data() + off + 2;
                    off += 2 + len;

                    if (len < proto::kIvLen + proto::kTagLen)
                        continue;
                    auto opened = verifier.open_typed_frame(
                        static_cast<std::uint8_t>(type), crypto::Bytes(body, proto::kIvLen),
                        crypto::Bytes(body + proto::kIvLen, proto::kTagLen),
                        crypto::Bytes(body + proto::kIvLen + proto::kTagLen,
                                      len - proto::kIvLen - proto::kTagLen));
                    if (!opened.has_value())
                        continue;
                    const auto *payload = opened->data();
                    const std::size_t plen = opened->size();

                    if (type != proto::InputType::Touch && touch_open)
                    {
                        input_injector.flush_touch_frame();
                        touch_open = false;
                    }

                    const bool can_control = live_input_allowed_.load(std::memory_order_acquire);
                    switch (type)
                    {
                    case proto::InputType::PointerMotion:
                        if (can_control && plen == 8)
                            (void)input_injector.move_to(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::PointerButton:
                        if (can_control && plen == 2)
                            (void)input_injector.button(payload[0], payload[1] != 0);
                        break;
                    case proto::InputType::PointerAxis:
                        if (can_control && plen == 8)
                            input_injector.axis(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::PointerWheel:
                        if (can_control && plen == 8)
                            input_injector.wheel(be_f32(payload), be_f32(payload + 4));
                        break;
                    case proto::InputType::Touch:
                        if (can_control && plen == 10)
                        {
                            if (input_injector.touch_event(payload[0], payload[1],
                                                           be_f32(payload + 2), be_f32(payload + 6),
                                                           false))
                            {
                                touch_open = true;
                            }
                        }
                        break;
                    case proto::InputType::Keyboard:
                        if (can_control)
                        {
                            if (auto cp = input::decode_keyboard(
                                    std::span<const std::uint8_t>(payload, plen));
                                cp.is_ok())
                            {
                                (void)input_injector.input_codepoint(*cp);
                            }
                        }
                        break;
                    case proto::InputType::KeyHid:
                        if (can_control)
                        {
                            if (auto hid = input::decode_key_hid(
                                    std::span<const std::uint8_t>(payload, plen));
                                hid.is_ok())
                            {
                                (void)input_injector.key_hid(hid->usage, hid->pressed,
                                                             hid->modifiers);
                            }
                        }
                        break;
                    case proto::InputType::TextInput:
                        if (can_control && plen > 0)
                        {
                            (void)input_injector.input_text(
                                std::string_view(reinterpret_cast<const char *>(payload), plen));
                        }
                        break;
                    case proto::InputType::Privacy:
                        if (!can_control)
                            emit_log("已拦截客户端隐私模式请求（当前禁止远程控制）");
                        else if (plen >= 1)
                            apply_privacy(payload[0] != 0, true);
                        break;
                    case proto::InputType::Power:
                        if (!can_control)
                        {
                            emit_log("已拦截客户端系统/电源指令（当前禁止远程控制）");
                        }
                        else if (auto act = input::decode_power(
                                     std::span<const std::uint8_t>(payload, plen));
                                 act.is_ok())
                        {
                            exec_win32_power_action(
                                *act, input_injector,
                                [this](const std::string &m) { emit_log(m); });
                        }
                        break;
                    case proto::InputType::AudioRoute:
                        if (auto phone_only = input::decode_audio_route(
                                std::span<const std::uint8_t>(payload, plen));
                            phone_only.is_ok())
                        {
                            std::lock_guard<std::mutex> lk(audio_srv_mu_);
                            if (active_audio_srv_ != nullptr)
                                active_audio_srv_->set_phone_only(*phone_only);
                        }
                        break;
                    case proto::InputType::RequestKeyframe:
                        request_kf_throttled();
                        break;
                    case proto::InputType::LinkStats:
                        if (plen >= 6)
                        {
                            client_rtt_p95.store((static_cast<int>(payload[0]) << 8)
                                                     | static_cast<int>(payload[1]),
                                                 std::memory_order_relaxed);
                            const int drop_d =
                                (static_cast<int>(payload[2]) << 8) | static_cast<int>(payload[3]);
                            if (drop_d > 0)
                                client_drop_accum.fetch_add(static_cast<std::uint64_t>(drop_d),
                                                            std::memory_order_relaxed);
                            client_stats_seq.fetch_add(1, std::memory_order_release);
                        }
                        break;
                    case proto::InputType::InputBatch: {
                        if (!can_control)
                            break;
                        std::size_t boff = 0;
                        bool btouch = false;
                        while (boff + 2 <= plen)
                        {
                            const auto stype = static_cast<proto::InputType>(payload[boff]);
                            const std::size_t slen = payload[boff + 1];
                            boff += 2;
                            if (boff + slen > plen)
                                break;
                            const auto *sp = payload + boff;
                            boff += slen;
                            if (stype == proto::InputType::PointerMotion)
                            {
                                if (slen == 4)
                                {
                                    (void)input_injector.move_to(
                                        static_cast<float>(be_u16(sp)) / 65535.0F,
                                        static_cast<float>(be_u16(sp + 2)) / 65535.0F);
                                }
                                else if (slen == 8)
                                {
                                    (void)input_injector.move_to(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::PointerButton && slen == 2)
                            {
                                (void)input_injector.button(sp[0], sp[1] != 0);
                            }
                            else if (stype == proto::InputType::PointerAxis)
                            {
                                if (slen == 4)
                                {
                                    input_injector.axis(static_cast<float>(be_i16(sp)) / 256.0F,
                                                        static_cast<float>(be_i16(sp + 2))
                                                            / 256.0F);
                                }
                                else if (slen == 8)
                                {
                                    input_injector.axis(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::PointerWheel)
                            {
                                if (slen == 4)
                                {
                                    input_injector.wheel(static_cast<float>(be_i16(sp)) / 256.0F,
                                                         static_cast<float>(be_i16(sp + 2))
                                                             / 256.0F);
                                }
                                else if (slen == 8)
                                {
                                    input_injector.wheel(be_f32(sp), be_f32(sp + 4));
                                }
                            }
                            else if (stype == proto::InputType::Touch)
                            {
                                if (slen == 6)
                                {
                                    if (input_injector.touch_event(
                                            sp[0], sp[1],
                                            static_cast<float>(be_u16(sp + 2)) / 65535.0F,
                                            static_cast<float>(be_u16(sp + 4)) / 65535.0F, false))
                                    {
                                        btouch = true;
                                    }
                                }
                                else if (slen == 10)
                                {
                                    if (input_injector.touch_event(sp[0], sp[1], be_f32(sp + 2),
                                                                   be_f32(sp + 6), false))
                                    {
                                        btouch = true;
                                    }
                                }
                            }
                        }
                        if (btouch)
                            input_injector.flush_touch_frame();
                        break;
                    }
                    default: break;
                    }
                }
                if (touch_open)
                {
                    input_injector.flush_touch_frame();
                    touch_open = false;
                }
                if (off > 0)
                    rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<std::ptrdiff_t>(off));
            }
            input_injector.release_all();
            session_stop.store(true, std::memory_order_release);
        });

        // ── 8. 统计 + TLSTAT + 自适应码率主循环（运行在独立线程，每秒一次）───
        std::thread stats_thread([&] {
            SOCKET stat_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            sockaddr_in stat_addr{};
            stat_addr.sin_family = AF_INET;
            stat_addr.sin_port = htons(8766);
            const bool stat_ready = stat_sock != INVALID_SOCKET
                                 && InetPtonA(AF_INET, peer_ip.c_str(), &stat_addr.sin_addr) == 1;

            std::uint64_t prev_f = 0;
            std::uint64_t prev_b = 0;
            std::uint64_t prev_d = 0;
            std::uint64_t prev_src = 0;
            std::uint64_t prev_nacks = 0;
            std::uint64_t prev_cseq = 0;
            std::uint64_t prev_cdrops = 0;
            int baseline_rtt = 0;
            int calm = 0;
            int last_abr_rtt = 0;
            std::int64_t last_abr_drop_ms = 0;
            int bad_udp_streak = 0;

            std::mutex mu;
            std::condition_variable cv;
            std::unique_lock<std::mutex> lk(mu);

            while (!stop_.load(std::memory_order_acquire)
                   && !session_stop.load(std::memory_order_acquire))
            {
                cv.wait_for(lk, std::chrono::seconds(1), [&] {
                    return stop_.load(std::memory_order_acquire)
                        || session_stop.load(std::memory_order_acquire);
                });
                if (stop_.load(std::memory_order_acquire)
                    || session_stop.load(std::memory_order_acquire))
                {
                    break;
                }

                const auto f = frames_total.load(std::memory_order_relaxed);
                const auto b = bytes_total.load(std::memory_order_relaxed);
                const auto d = dropped_total.load(std::memory_order_relaxed);
                const auto s = src_total.load(std::memory_order_relaxed);
                const auto df = f - prev_f;
                const auto db = b - prev_b;
                const auto dd = d - prev_d;
                const auto ds = s - prev_src;
                prev_f = f;
                prev_b = b;
                prev_d = d;
                prev_src = s;

                const double mbps = static_cast<double>(db) * 8.0 / 1e6;
                const auto stalls = sender->take_stall_count();
                const double peak_ms = sender->take_peak_stall_ms();
                {
                    std::lock_guard<std::mutex> lock(state_mu_);
                    state_.fps = static_cast<int>(df);
                    state_.dropped = static_cast<int>(dd);
                    state_.overflows = static_cast<int>(stalls);
                }

                if (floor_kbps > 0)
                {
                    // 广域/VPN/TCP 回退链路底线放宽到 2.5 Mbps，拥塞时真正让出带宽而不是卡在 8000 kbps；
                    // 局域网高分屏仍保留 10 Mbps 保护底线。恢复需 6s 冷却 + RTT 回到基线附近，消除 8000↔8709 振荡。
                    const bool tcp_fb = (udp_tunnel != nullptr && udp_tunnel->fallback_active());
                    const int eff_floor = (is_wide || tcp_fb) ?
                                              std::clamp(floor_kbps, 600, 2500) :
                                              std::max(floor_kbps, out_w >= 2000 ? 10000 : 6000);
                    bool congested = (stalls > 1);
                    std::uint64_t nack_delta = 0;
                    if (udp_tunnel != nullptr && !tcp_fb)
                    {
                        const auto sn = udp_tunnel->stats().nacks;
                        nack_delta = sn - prev_nacks;
                        if (nack_delta > 25)
                            congested = true;
                        prev_nacks = sn;
                    }
                    std::uint64_t drop_delta = 0;
                    int rtt = last_abr_rtt;
                    const auto cseq = client_stats_seq.load(std::memory_order_acquire);
                    const bool fresh_rtt = (cseq != prev_cseq);
                    if (fresh_rtt)
                    {
                        prev_cseq = cseq;
                        const auto cd = client_drop_accum.load(std::memory_order_relaxed);
                        drop_delta = cd - prev_cdrops;
                        prev_cdrops = cd;
                        rtt = client_rtt_p95.load(std::memory_order_relaxed);
                        last_abr_rtt = rtt;
                        if (rtt > 0)
                        {
                            if (baseline_rtt == 0 || rtt < baseline_rtt)
                                baseline_rtt = rtt;
                            else if (calm >= 15)
                                baseline_rtt = std::min(rtt, baseline_rtt + 1);
                        }
                    }
                    const int rtt_limit =
                        std::max(180, baseline_rtt > 0 ? (baseline_rtt * 2 + 50) : 200);
                    if (drop_delta > 2 || (fresh_rtt && rtt > 0 && rtt > rtt_limit))
                        congested = true;
                    // 中继高延迟 + 持续丢包（DERP 350ms + 大量 NACK/关键帧跟丢导致黑屏）：
                    // 连续 4 轮确认后主动切回 TCP 字节流，避免 UDP 隧道里无限卡关键帧黑屏。
                    // 只在 UDP 真处于“严重丢包/关键帧跟丢导致黑屏”状态时才回退 TCP（如 nacks=33 drops=16/s）。
                    // 纯中继 RTT 高（350ms）但 fps 正常、丢包很少时保持 UDP，避免 TCP 队头阻塞让帧率更差。
                    if (!tcp_fb && udp_tunnel != nullptr && last_abr_rtt >= 220)
                    {
                        if (nack_delta >= 20 || drop_delta >= 5)
                            ++bad_udp_streak;
                        else
                            bad_udp_streak = std::max(0, bad_udp_streak - 1);
                        if (bad_udp_streak >= 5)
                        {
                            emit_log(
                                std::format("⚠ UDP 持续高延迟高丢包 (rtt={}ms)，自动回退 TCP 通道",
                                            last_abr_rtt));
                            udp_tunnel->request_tcp_fallback();
                            bad_udp_streak = 0;
                        }
                    }
                    else
                    {
                        bad_udp_streak = 0;
                    }
                    if (congested)
                    {
                        calm = 0;
                        last_abr_drop_ms = now_ms();
                        const int next = std::max(eff_floor, cur_kbps * 85 / 100);
                        if (next < cur_kbps && encoder.set_bitrate_kbps(next))
                        {
                            cur_kbps = next;
                            emit_log(std::format("ABR 降码率 → {} kbps (stalls={} nacks={} "
                                                 "drops={} rtt={}ms base={}ms)",
                                                 cur_kbps, stalls, nack_delta, drop_delta, rtt,
                                                 baseline_rtt));
                        }
                    }
                    else if (now_ms() - last_abr_drop_ms >= 6000
                             && (last_abr_rtt <= 0 || baseline_rtt <= 0
                                 || last_abr_rtt <= baseline_rtt + 30))
                    {
                        if (fresh_rtt || now_ms() - last_abr_drop_ms >= 15000)
                            ++calm;
                        if (calm >= 6 && cur_kbps < start_kbps)
                        {
                            calm = 0;
                            const int next = std::min(start_kbps, cur_kbps * 108 / 100);
                            if (next > cur_kbps && encoder.set_bitrate_kbps(next))
                            {
                                cur_kbps = next;
                                emit_log(std::format("ABR 恢复码率 → {} kbps", cur_kbps));
                            }
                        }
                    }
                    else
                    {
                        calm = 0;
                    }
                }

                if (stat_ready)
                {
                    const auto stat = std::format(
                        R"({{"app":"TLSTAT","fps":{},"mbps":{:.2f},"kbps":{},"maxfps":{},"src":{},"peakms":{:.1f},"cong":{},"drop":{},"wide":0}})",
                        df, mbps, cur_kbps, eff_fps, ds, peak_ms, stalls, dd);
                    (void)sendto(stat_sock, stat.data(), static_cast<int>(stat.size()), 0,
                                 reinterpret_cast<const sockaddr *>(&stat_addr), sizeof(stat_addr));
                }
            }
            if (stat_sock != INVALID_SOCKET)
                closesocket(stat_sock);
        });

        // ── 9. DXGI 采集 → D3D11 NV12 → MF 硬件编码热循环（MMCSS 高优先级）──
        struct TimerResGuard
        {
            TimerResGuard() noexcept { (void)timeBeginPeriod(1); }
            ~TimerResGuard() noexcept { (void)timeEndPeriod(1); }
        } timer_res_guard;
        DWORD mmcss_idx = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Games", &mmcss_idx);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        const UINT frame_timeout_ms =
            static_cast<UINT>(std::clamp(1000 / std::max(1, eff_fps), 8, 50));
        // 固定节拍时钟（精确对齐 eff_fps，避免 144Hz 屏下按 13.6ms 跑成 72fps 与 60Hz 平板拍频抖动）
        const auto frame_period = std::chrono::microseconds(1'000'000 / std::max(1, eff_fps));
        auto next_frame_due = std::chrono::steady_clock::now();
        // 静态锐化精修（Parsec/Sunshine 同款）：运动停下后用同一张最新帧补编 3 帧极小 P 帧，
        // 把残差压到肉眼无损；此后静止保活也只补编轻量 P 帧，绝不重发陈旧模糊 IDR 或强插模糊关键帧。
        int static_refine_left = 0;
        std::int64_t last_static_encode_ms = 0;
        int consec_encode_err = 0;
        int consec_capture_err = 0;
        // 运动自适应码控：DXGI 脏矩形占比 → EMA → 快速滚动时临时抬高 VBV 峰值/缓冲，
        // 避免 CBR 低 VBV 下滚动帧残差大导致量化飙升一瞬模糊；停滑 160ms 后立即回落。
        float motion_ema = 0.0F;
        bool scroll_boost = false;
        std::int64_t last_capture_ms = 0;
        bool last_secure_logged = false;

        // 高精度可等待定时器（Win10 1803+ 亚毫秒级唤醒），消除 Sleep(1..16) 抖动与 1ms yield 自旋。
        struct HighResPaceTimer
        {
            HANDLE h = nullptr;
            HighResPaceTimer() noexcept
            {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
                constexpr DWORD kHighResFlag = 0x00000002u;
#else
                constexpr DWORD kHighResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
                h = CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_ALL_ACCESS);
                if (h == nullptr)
                    h = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
            ~HighResPaceTimer() noexcept
            {
                if (h != nullptr)
                    CloseHandle(h);
            }
            void wait_us(std::int64_t us) noexcept
            {
                if (us <= 0)
                    return;
                const std::int64_t clamped = std::min<std::int64_t>(us, 16'000);
                if (h != nullptr)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -(clamped * 10LL);  // 相对时间，单位 100ns
                    if (SetWaitableTimer(h, &due, 0, nullptr, nullptr, FALSE) != FALSE)
                    {
                        (void)WaitForSingleObject(h, 32);
                        return;
                    }
                }
                const DWORD ms = static_cast<DWORD>(clamped / 1000);
                if (ms >= 1)
                    Sleep(ms);
            }
        } pace_timer;

        while (!stop_.load(std::memory_order_acquire)
               && !session_stop.load(std::memory_order_acquire))
        {
            if (sender->peer_dead())
                break;
            if (udp_tunnel != nullptr && udp_tunnel->stopped() && !udp_tunnel->fallback_active())
                break;

            const auto pace_now = std::chrono::steady_clock::now();
            if (pace_now < next_frame_due)
            {
                const auto wait_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(next_frame_due - pace_now)
                        .count();
                pace_timer.wait_us(wait_us);
                continue;
            }

            ID3D11Texture2D *nv12_tex = nullptr;
            std::int64_t pts_100ns = 0;
            const auto st = capture.acquire_nv12(frame_timeout_ms, &nv12_tex, pts_100ns);
            const bool secure_now = capture.is_secure_desktop();
            if (secure_now != last_secure_logged)
            {
                last_secure_logged = secure_now;
                emit_log(secure_now ? "检测到锁屏/UAC 安全桌面，已切换采集与输入，会话保持" :
                                      "已返回 Default 桌面，恢复 DXGI 采集");
            }
            if (st == DxgiCapture::AcquireStatus::FrameReady)
            {
                const auto cap_now = std::chrono::steady_clock::now();
                if (cap_now - next_frame_due > frame_period * 2)
                    next_frame_due = cap_now + frame_period;
                else
                    next_frame_due += frame_period;
                src_total.fetch_add(1, std::memory_order_relaxed);
                if (!encoder.encode_frame(nv12_tex, capture, pts_100ns, &session_stop))
                {
                    if (!session_stop.load(std::memory_order_acquire))
                    {
                        ++consec_encode_err;
                        emit_log(std::format("⚠ 编码帧异常 ({}/3)：{}", consec_encode_err,
                                             encoder.last_error()));
                        if (consec_encode_err >= 3)
                            break;
                    }
                    else
                    {
                        break;
                    }
                    continue;
                }
                consec_encode_err = 0;
                consec_capture_err = 0;
                const float change_ratio = capture.last_change_ratio();
                motion_ema = motion_ema * 0.55F + change_ratio * 0.45F;
                const bool want_boost = change_ratio >= 0.10F && motion_ema >= 0.16F;
                if (want_boost != scroll_boost)
                {
                    scroll_boost = want_boost;
                    encoder.set_motion_boost(scroll_boost);
                }
                last_capture_ms = now_ms();
                static_refine_left = 3;
                last_static_encode_ms = last_capture_ms;
                continue;
            }

            if (st == DxgiCapture::AcquireStatus::Timeout)
            {
                consec_capture_err = 0;
                const auto now = now_ms();
                motion_ema *= 0.92F;
                if (scroll_boost && now - last_capture_ms >= 160)
                {
                    scroll_boost = false;
                    encoder.set_motion_boost(false);
                }
                // 1) 运动刚停下：间隔 50ms 拷贝最新帧到新 NV12 槽位补编 3 个轻量 P 帧锐化收敛
                if (static_refine_left > 0 && capture.has_last_frame()
                    && (now - last_static_encode_ms) >= 50)
                {
                    --static_refine_left;
                    last_static_encode_ms = now;
                    if (!encoder.encode_frame(capture.clone_last_nv12(), capture, 0, &session_stop))
                    {
                        if (!session_stop.load(std::memory_order_acquire))
                        {
                            ++consec_encode_err;
                            emit_log(std::format("⚠ 静态锐化帧异常 ({}/3)：{}", consec_encode_err,
                                                 encoder.last_error()));
                            if (consec_encode_err >= 3)
                                break;
                        }
                        else
                        {
                            break;
                        }
                    }
                    else
                    {
                        consec_encode_err = 0;
                    }
                    continue;
                }

                // 2) 长时间静止保活（每 1500ms 补编 1 个轻量 P 帧，不覆盖旧 IDR、不强刷模糊关键帧）
                std::int64_t last_sent = 0;
                {
                    std::lock_guard<std::mutex> lock(idr_mu);
                    last_sent = last_send_ms;
                }
                if (last_sent != 0 && (now - last_sent) >= 1500 && capture.has_last_frame())
                {
                    last_static_encode_ms = now;
                    if (!encoder.encode_frame(capture.clone_last_nv12(), capture, 0, &session_stop))
                    {
                        if (!session_stop.load(std::memory_order_acquire))
                        {
                            ++consec_encode_err;
                            emit_log(std::format("⚠ 静止保活帧异常 ({}/3)：{}", consec_encode_err,
                                                 encoder.last_error()));
                            if (consec_encode_err >= 3)
                                break;
                        }
                        else
                        {
                            break;
                        }
                    }
                    else
                    {
                        consec_encode_err = 0;
                    }
                }
                continue;
            }

            if (st == DxgiCapture::AcquireStatus::AccessLost)
            {
                // UAC / 全屏切换 / 锁屏：下次 acquire_nv12 自动重建 Duplication 或切到安全桌面；
                // 若持续拿不到桌面则退避，避免没有采到帧时忙等占满 CPU。
                consec_capture_err = 0;
                motion_ema = 0.0F;
                if (scroll_boost)
                {
                    scroll_boost = false;
                    encoder.set_motion_boost(false);
                }
                encoder.request_keyframe();
                Sleep(50);
                continue;
            }
            ++consec_capture_err;
            emit_log(std::format("⚠ DXGI 采集瞬时错误 ({}/10)，退避重试并重建 Duplication",
                                 consec_capture_err));
            if (consec_capture_err >= 10)
            {
                emit_log("✗ DXGI 采集持续异常，结束当前会话");
                break;
            }
            if (consec_capture_err % 2 == 0)
            {
                capture.reset_duplication();
                encoder.request_keyframe();
            }
            Sleep(100);
            next_frame_due = std::chrono::steady_clock::now();
            continue;
        }

        if (mmcss != nullptr)
            (void)AvRevertMmThreadCharacteristics(mmcss);

        // ── 10. 优雅收尾（保证无悬空引用与卡键）──────────────────────────────
        session_stop.store(true, std::memory_order_release);
        // 先断开隐私状态回调，确保 sender 停掉/析构期间不会再被其它线程调用。
        privacy_guard.clear();
        sender->stop();
        // 仅在服务端真的被用户停止时发送 subtype=1（"服务端已停止投屏"），
        // 若是编码/链路异常退出则静默断开连接，让平板端自动无感重连而非报错停在停止页！
        const bool server_stopping = stop_.load(std::memory_order_acquire);
        if (udp_tunnel != nullptr)
        {
            udp_tunnel->set_on_input({});
            if (server_stopping)
                (void)udp_tunnel->push_control(1, 0);
            udp_tunnel->stop(server_stopping);
        }
        else if (server_stopping)
        {
            const std::uint8_t stop_ctl[6] = {0xFF, 0xFF, 0xFF, 0xFF, 1, 0};
            (void)send(conn, reinterpret_cast<const char *>(stop_ctl), sizeof(stop_ctl), 0);
        }
        shutdown(conn, SD_BOTH);

        if (input_thread.joinable())
            input_thread.join();
        if (stats_thread.joinable())
            stats_thread.join();

        udp_tunnel.reset();
        sender.reset();
        end_privacy_session();
        encoder.shutdown();
        capture.shutdown();
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            state_.connected = false;
            state_.client_name.clear();
            state_.fps = 0;
            state_.dropped = 0;
            state_.overflows = 0;
            state_.input_active = false;
            state_.privacy = false;
        }
        emit_log("客户端已断开：" + hello.device_name);
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
