#ifdef _WIN32

#include "platform/win32/win32_audio.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <bcrypt.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propidl.h>
#include <timeapi.h>
// clang-format on

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/frame_auth.hh"
#include "net/aux_channel.hh"
#include "net/opus_codec.hh"

namespace tethrlink::win32
{
    namespace
    {
        constexpr int kTargetRate = 48000;
        constexpr std::size_t kChunkFrames = 960;               // 20ms @ 48kHz
        constexpr std::size_t kChunkBytes = kChunkFrames * 4u;  // 立体声 s16le = 3840B
        constexpr std::size_t kChunkSamples = kChunkFrames * 2u;
        constexpr std::size_t kFrameOverhead = 4 + proto::kIvLen + proto::kTagLen;

        // 显式定义标准 COM / WASAPI / PolicyConfig GUID，避免 MSVC 与 MinGW 链接符号差异
        constexpr GUID kClsidMMDeviceEnumerator = {
            0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
        constexpr GUID kIidIMMDeviceEnumerator = {
            0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
        constexpr GUID kIidIAudioClient = {
            0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
        constexpr GUID kIidIAudioCaptureClient = {
            0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
        constexpr GUID kIidIAudioEndpointVolume = {
            0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};
        constexpr GUID kSubformatPcm = {
            0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
        constexpr GUID kSubformatIeeeFloat = {
            0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

        // PKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, pid 14
        constexpr PROPERTYKEY kPkeyFriendlyName = {
            {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

        // Windows 7/10/11 IPolicyConfig（Sunshine / AudioSwitch 同款，用于切换默认播放设备）
        constexpr GUID kClsidPolicyConfigClient = {
            0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
        constexpr GUID kIidIPolicyConfig = {
            0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

        struct IPolicyConfigMinimal : public IUnknown
        {
            virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
            virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *,
                                                              WAVEFORMATEX *) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
            virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY &,
                                                               PROPVARIANT *) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY &,
                                                               PROPVARIANT *) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId,
                                                                 ERole role) = 0;
            virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
        };

        // Win10 2004+ / Win11 Process Loopback ABI（不依赖特定 SDK 头文件版本）
        constexpr const wchar_t *kVirtualProcessLoopbackId = L"VAD\\Process_Loopback";
        constexpr int kActivationTypeProcessLoopback = 1;
        constexpr int kProcessLoopbackExcludeTree = 1;

        struct ProcessLoopbackParamsAbi
        {
            DWORD TargetProcessId;
            int ProcessLoopbackMode;
        };

        struct AudioClientActivationParamsAbi
        {
            int ActivationType;
            ProcessLoopbackParamsAbi ProcessLoopbackParams;
        };

        using ActivateAudioInterfaceAsyncFn = HRESULT(WINAPI *)(
            LPCWSTR deviceInterfacePath, REFIID riid, PROPVARIANT *activationParams,
            IActivateAudioInterfaceCompletionHandler *completionHandler,
            IActivateAudioInterfaceAsyncOperation **activationOperation);

        constexpr GUID kIidIUnknown = {
            0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
        constexpr GUID kIidActivateHandler = {
            0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};
        constexpr GUID kIidAgileObject = {
            0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

        class ActivationWaiter final : public IActivateAudioInterfaceCompletionHandler
        {
        public:
            ActivationWaiter() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
            ~ActivationWaiter()
            {
                if (client_ != nullptr)
                    client_->Release();
                if (event_ != nullptr)
                    CloseHandle(event_);
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
            {
                if (ppv == nullptr)
                    return E_POINTER;
                if (std::memcmp(&riid, &kIidIUnknown, sizeof(GUID)) == 0
                    || std::memcmp(&riid, &kIidActivateHandler, sizeof(GUID)) == 0
                    || std::memcmp(&riid, &kIidAgileObject, sizeof(GUID)) == 0)
                {
                    *ppv = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
                    AddRef();
                    return S_OK;
                }
                *ppv = nullptr;
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG r = --ref_;
                if (r == 0)
                    delete this;
                return r;
            }

            HRESULT STDMETHODCALLTYPE
            ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override
            {
                HRESULT act_hr = E_FAIL;
                IUnknown *unk = nullptr;
                if (SUCCEEDED(op->GetActivateResult(&act_hr, &unk)) && SUCCEEDED(act_hr)
                    && unk != nullptr)
                {
                    (void)unk->QueryInterface(kIidIAudioClient, reinterpret_cast<void **>(&client_));
                    unk->Release();
                }
                result_hr_ = act_hr;
                if (event_ != nullptr)
                    SetEvent(event_);
                return S_OK;
            }

            [[nodiscard]] auto wait_client(DWORD timeout_ms) -> IAudioClient *
            {
                if (event_ == nullptr || WaitForSingleObject(event_, timeout_ms) != WAIT_OBJECT_0)
                    return nullptr;
                if (FAILED(result_hr_) || client_ == nullptr)
                    return nullptr;
                IAudioClient *out = client_;
                client_ = nullptr;
                return out;
            }

        private:
            std::atomic<ULONG> ref_{1};
            HANDLE event_ = nullptr;
            HRESULT result_hr_ = E_FAIL;
            IAudioClient *client_ = nullptr;
        };

        [[nodiscard]] auto wide_to_utf8(const std::wstring &ws) -> std::string
        {
            if (ws.empty())
                return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                              nullptr, 0, nullptr, nullptr);
            if (n <= 0)
                return {};
            std::string out(static_cast<std::size_t>(n), '\0');
            (void)WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      out.data(), n, nullptr, nullptr);
            return out;
        }

        [[nodiscard]] auto to_lower_wide(std::wstring s) -> std::wstring
        {
            for (wchar_t &ch : s)
                ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        }

        [[nodiscard]] auto is_dedicated_tethrlink_virtual_audio(const std::wstring &friendly)
            -> bool
        {
            // 严禁劫持第三方软件（ToDesk / Steam / VoiceMeeter 等）的虚拟声卡：
            // 仅当存在专属 "TethrLink" 虚拟声卡或用户显式通过 TETHRLINK_VIRTUAL_AUDIO 指定时才切换；
            // 默认走 Windows 10/11 原生 Process Loopback + 物理扬声器静音，零外部驱动、零侵扰。
            const std::wstring low = to_lower_wide(friendly);
            if (low.find(L"tethrlink") != std::wstring::npos)
                return true;
            wchar_t env_buf[256]{};
            const DWORD env_len = GetEnvironmentVariableW(L"TETHRLINK_VIRTUAL_AUDIO", env_buf, 256);
            if (env_len > 0 && env_len < 256)
            {
                const std::wstring want = to_lower_wide(std::wstring(env_buf, env_len));
                if (!want.empty() && low.find(want) != std::wstring::npos)
                    return true;
            }
            return false;
        }

        [[nodiscard]] auto read_device_friendly_name(IMMDevice *dev) -> std::wstring
        {
            if (dev == nullptr)
                return {};
            IPropertyStore *store = nullptr;
            if (FAILED(dev->OpenPropertyStore(STGM_READ, &store)) || store == nullptr)
                return {};
            PROPVARIANT var{};
            PropVariantInit(&var);
            std::wstring name;
            if (SUCCEEDED(store->GetValue(kPkeyFriendlyName, &var)) && var.vt == VT_LPWSTR
                && var.pwszVal != nullptr)
            {
                name = var.pwszVal;
            }
            PropVariantClear(&var);
            store->Release();
            return name;
        }

        [[nodiscard]] auto read_device_id(IMMDevice *dev) -> std::wstring
        {
            if (dev == nullptr)
                return {};
            LPWSTR raw = nullptr;
            if (FAILED(dev->GetId(&raw)) || raw == nullptr)
                return {};
            std::wstring out(raw);
            CoTaskMemFree(raw);
            return out;
        }

        [[nodiscard]] auto set_default_render_endpoint(const std::wstring &dev_id) -> bool
        {
            if (dev_id.empty())
                return false;
            IPolicyConfigMinimal *cfg = nullptr;
            HRESULT hr = CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                                          kIidIPolicyConfig, reinterpret_cast<void **>(&cfg));
            if (FAILED(hr) || cfg == nullptr)
                return false;
            const HRESULT r1 = cfg->SetDefaultEndpoint(dev_id.c_str(), eConsole);
            (void)cfg->SetDefaultEndpoint(dev_id.c_str(), eMultimedia);
            (void)cfg->SetDefaultEndpoint(dev_id.c_str(), eCommunications);
            cfg->Release();
            return SUCCEEDED(r1);
        }

        void ensure_endpoint_audible(IMMDeviceEnumerator *en, const std::wstring &dev_id)
        {
            if (en == nullptr || dev_id.empty())
                return;
            IMMDevice *dev = nullptr;
            if (FAILED(en->GetDevice(dev_id.c_str(), &dev)) || dev == nullptr)
                return;
            IAudioEndpointVolume *vol = nullptr;
            if (SUCCEEDED(dev->Activate(kIidIAudioEndpointVolume, CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(&vol)))
                && vol != nullptr)
            {
                (void)vol->SetMute(FALSE, nullptr);
                float level = 1.0F;
                if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&level)) && level < 0.05F)
                    (void)vol->SetMasterVolumeLevelScalar(1.0F, nullptr);
                vol->Release();
            }
            dev->Release();
        }

        [[nodiscard]] auto set_endpoint_mute(IMMDeviceEnumerator *en, const std::wstring &dev_id,
                                             bool mute, bool *prev_mute = nullptr) -> bool
        {
            if (en == nullptr || dev_id.empty())
                return false;
            IMMDevice *dev = nullptr;
            if (FAILED(en->GetDevice(dev_id.c_str(), &dev)) || dev == nullptr)
                return false;
            IAudioEndpointVolume *vol = nullptr;
            bool ok = false;
            if (SUCCEEDED(dev->Activate(kIidIAudioEndpointVolume, CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(&vol)))
                && vol != nullptr)
            {
                if (prev_mute != nullptr)
                {
                    BOOL cur = FALSE;
                    if (SUCCEEDED(vol->GetMute(&cur)))
                        *prev_mute = (cur != FALSE);
                }
                ok = SUCCEEDED(vol->SetMute(mute ? TRUE : FALSE, nullptr));
                vol->Release();
            }
            dev->Release();
            return ok;
        }

        [[nodiscard]] auto read_exact_timeout(SOCKET s, std::uint8_t *dst, std::size_t want,
                                              int timeout_ms, const std::atomic<bool> &stop) -> bool
        {
            const DWORD t0 = GetTickCount();
            std::size_t got = 0;
            while (got < want)
            {
                if (stop.load(std::memory_order_acquire))
                    return false;
                const DWORD elapsed = GetTickCount() - t0;
                if (static_cast<int>(elapsed) >= timeout_ms)
                    return false;
                WSAPOLLFD pfd{};
                pfd.fd = s;
                pfd.events = POLLRDNORM;
                const int rem = std::min(200, timeout_ms - static_cast<int>(elapsed));
                const int pr = WSAPoll(&pfd, 1, rem);
                if (pr < 0)
                    return false;
                if (pr == 0)
                    continue;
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

        [[nodiscard]] auto float_to_s16(float v) noexcept -> std::int16_t
        {
            const float c = std::clamp(v, -1.0F, 1.0F);
            return static_cast<std::int16_t>(std::lrint(c * 32767.0F));
        }

        /**
         * 3 槽无锁 ping-pong 音频发送器（对齐 Linux `audio_server.cc` 的 `AudioSender`）：
         * 采集线程把 20ms 加密帧交给写线程异步 send；若 TCP 拥塞全忙则丢弃旧块保实时，
         * 彻底消除声画逐渐越拖越慢的积压延迟。
         */
        class WinAudioSender
        {
        public:
            // 4 槽（80ms 弹性发送队列）：既吸收短暂 Wi-Fi 微抖动防止丢帧爆音，又严控不堆积大延迟
            static constexpr std::size_t kSlots = 4;

            WinAudioSender(SOCKET s, const std::atomic<bool> &parent_stop)
                : sock_(s),
                  parent_stop_(parent_stop)
            {
                for (auto &slot : slots_)
                    slot.bytes.resize(kFrameOverhead + kChunkBytes);
            }

            ~WinAudioSender() { stop(); }

            void start()
            {
                if (worker_.joinable())
                    return;
                stop_.store(false, std::memory_order_release);
                dead_.store(false, std::memory_order_release);
                worker_ = std::thread([this] { loop(); });
            }

            void stop() noexcept
            {
                stop_.store(true, std::memory_order_release);
                ready_seq_.fetch_add(1, std::memory_order_release);
                ready_seq_.notify_all();
                if (worker_.joinable())
                    worker_.join();
            }

            [[nodiscard]] auto dead() const noexcept -> bool
            {
                return dead_.load(std::memory_order_acquire);
            }

            /** 返回可写槽缓冲区；3 槽全忙时返回 nullptr（调用方直接丢弃该 20ms 块保实时）。 */
            [[nodiscard]] auto acquire() noexcept -> std::vector<std::uint8_t> *
            {
                Slot &s = slots_[next_write_];
                if (s.state.load(std::memory_order_acquire) != SlotState::free)
                    return nullptr;
                s.state.store(SlotState::writing, std::memory_order_relaxed);
                return &s.bytes;
            }

            void commit(std::size_t len) noexcept
            {
                Slot &s = slots_[next_write_];
                s.len = len;
                s.state.store(SlotState::ready, std::memory_order_release);
                next_write_ = (next_write_ + 1) % kSlots;
                ready_seq_.fetch_add(1, std::memory_order_release);
                ready_seq_.notify_one();
            }

            void cancel() noexcept
            {
                slots_[next_write_].state.store(SlotState::free, std::memory_order_release);
            }

        private:
            enum class SlotState : std::uint8_t
            {
                free,
                writing,
                ready
            };

            struct alignas(64) Slot
            {
                std::vector<std::uint8_t> bytes;
                std::size_t len = 0;
                std::atomic<SlotState> state{SlotState::free};
            };

            void loop()
            {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
                for (;;)
                {
                    Slot &s = slots_[next_read_];
                    while (s.state.load(std::memory_order_acquire) != SlotState::ready)
                    {
                        if (stop_.load(std::memory_order_acquire)
                            || parent_stop_.load(std::memory_order_acquire))
                        {
                            return;
                        }
                        const std::uint64_t seen = ready_seq_.load(std::memory_order_acquire);
                        if (s.state.load(std::memory_order_acquire) == SlotState::ready
                            || stop_.load(std::memory_order_acquire)
                            || parent_stop_.load(std::memory_order_acquire))
                        {
                            break;
                        }
                        ready_seq_.wait(seen, std::memory_order_relaxed);
                    }
                    const bool ok = write_all_sock(
                        sock_, std::span<const std::uint8_t>(s.bytes.data(), s.len), stop_);
                    s.state.store(SlotState::free, std::memory_order_release);
                    next_read_ = (next_read_ + 1) % kSlots;
                    if (!ok)
                    {
                        dead_.store(true, std::memory_order_release);
                        return;
                    }
                }
            }

            SOCKET sock_;
            const std::atomic<bool> &parent_stop_;
            std::array<Slot, kSlots> slots_{};
            std::size_t next_write_ = 0;
            std::size_t next_read_ = 0;
            alignas(64) std::atomic<std::uint64_t> ready_seq_{0};
            std::atomic<bool> stop_{false};
            std::atomic<bool> dead_{false};
            std::thread worker_;
        };

        struct WasapiLoopback
        {
            IMMDeviceEnumerator *enumerator = nullptr;
            IMMDevice *device = nullptr;
            IAudioClient *client = nullptr;
            IAudioCaptureClient *capture = nullptr;
            WAVEFORMATEX *wfx = nullptr;

            int src_rate = 48000;
            int src_channels = 2;
            bool is_float = true;
            int bits = 32;
            bool using_process_loopback = false;
            std::string endpoint_label;

            double resample_pos = 0.0;
            float prev_l = 0.0F;
            float prev_r = 0.0F;
            bool has_prev = false;

            ~WasapiLoopback() { close(); }

            void close() noexcept
            {
                if (client != nullptr)
                    (void)client->Stop();
                if (capture != nullptr)
                {
                    capture->Release();
                    capture = nullptr;
                }
                if (wfx != nullptr)
                {
                    CoTaskMemFree(wfx);
                    wfx = nullptr;
                }
                if (client != nullptr)
                {
                    client->Release();
                    client = nullptr;
                }
                if (device != nullptr)
                {
                    device->Release();
                    device = nullptr;
                }
                if (enumerator != nullptr)
                {
                    enumerator->Release();
                    enumerator = nullptr;
                }
                resample_pos = 0.0;
                has_prev = false;
                using_process_loopback = false;
                endpoint_label.clear();
            }

            /** 尝试打开 Win10 2004+/Win11 Process Loopback（主静音时仍可采集全部应用混音）。 */
            [[nodiscard]] auto open_process_loopback() -> bool
            {
                close();
                HMODULE mmdev = GetModuleHandleW(L"mmdevapi.dll");
                if (mmdev == nullptr)
                    mmdev = LoadLibraryW(L"mmdevapi.dll");
                if (mmdev == nullptr)
                    return false;
                auto fn = reinterpret_cast<ActivateAudioInterfaceAsyncFn>(
                    reinterpret_cast<void *>(GetProcAddress(mmdev, "ActivateAudioInterfaceAsync")));
                if (fn == nullptr)
                    return false;

                AudioClientActivationParamsAbi params{};
                params.ActivationType = kActivationTypeProcessLoopback;
                params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
                params.ProcessLoopbackParams.ProcessLoopbackMode = kProcessLoopbackExcludeTree;

                PROPVARIANT act_var{};
                act_var.vt = VT_BLOB;
                act_var.blob.cbSize = sizeof(params);
                act_var.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

                auto *waiter = new ActivationWaiter();
                IActivateAudioInterfaceAsyncOperation *op = nullptr;
                HRESULT hr = fn(kVirtualProcessLoopbackId, kIidIAudioClient, &act_var, waiter, &op);
                if (FAILED(hr))
                {
                    waiter->Release();
                    return false;
                }
                client = waiter->wait_client(2000);
                if (op != nullptr)
                    op->Release();
                waiter->Release();
                if (client == nullptr)
                    return false;

                // Process Loopback 固定支持指定 48kHz 立体声 PCM16
                WAVEFORMATEX fmt{};
                fmt.wFormatTag = WAVE_FORMAT_PCM;
                fmt.nChannels = 2;
                fmt.nSamplesPerSec = kTargetRate;
                fmt.wBitsPerSample = 16;
                fmt.nBlockAlign = fmt.nChannels * (fmt.wBitsPerSample / 8);
                fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;

                constexpr REFERENCE_TIME kBufDur = 100'000;  // 10ms 低延迟缓冲
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                        kBufDur, 0, &fmt, nullptr);
                if (FAILED(hr))
                {
                    close();
                    return false;
                }
                hr = client->GetService(kIidIAudioCaptureClient,
                                        reinterpret_cast<void **>(&capture));
                if (FAILED(hr) || capture == nullptr)
                {
                    close();
                    return false;
                }
                if (FAILED(client->Start()))
                {
                    close();
                    return false;
                }

                src_rate = kTargetRate;
                src_channels = 2;
                is_float = false;
                bits = 16;
                using_process_loopback = true;
                endpoint_label = "Process Loopback (静音前混音)";
                return true;
            }

            /** 打开指定渲染设备（空串则取系统当前默认播放设备）的 WASAPI Loopback。 */
            [[nodiscard]] auto open_endpoint(const std::wstring &target_id) -> bool
            {
                close();
                HRESULT hr = CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                              kIidIMMDeviceEnumerator,
                                              reinterpret_cast<void **>(&enumerator));
                if (FAILED(hr) || enumerator == nullptr)
                    return false;

                if (!target_id.empty())
                    hr = enumerator->GetDevice(target_id.c_str(), &device);
                else
                    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
                if (FAILED(hr) || device == nullptr)
                    return false;

                endpoint_label = wide_to_utf8(read_device_friendly_name(device));
                if (endpoint_label.empty())
                    endpoint_label = "默认播放设备";

                hr = device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void **>(&client));
                if (FAILED(hr) || client == nullptr)
                    return false;

                hr = client->GetMixFormat(&wfx);
                if (FAILED(hr) || wfx == nullptr)
                    return false;

                src_rate = static_cast<int>(wfx->nSamplesPerSec);
                src_channels = static_cast<int>(wfx->nChannels);
                bits = static_cast<int>(wfx->wBitsPerSample);
                if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
                {
                    is_float = true;
                }
                else if (wfx->wFormatTag == WAVE_FORMAT_PCM)
                {
                    is_float = false;
                }
                else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                         && wfx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)))
                {
                    const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wfx);
                    if (std::memcmp(&ext->SubFormat, &kSubformatIeeeFloat, sizeof(GUID)) == 0)
                        is_float = true;
                    else if (std::memcmp(&ext->SubFormat, &kSubformatPcm, sizeof(GUID)) == 0)
                        is_float = false;
                    else
                        return false;
                }
                else
                {
                    return false;
                }

                if (src_rate < 8000 || src_rate > 384000 || src_channels < 1)
                    return false;
                if (is_float && bits != 32)
                    return false;
                if (!is_float && bits != 16 && bits != 32)
                    return false;

                // 10ms 低延迟共享环回缓冲（紧贴硬件周期，最小化采集侧延迟）
                constexpr REFERENCE_TIME kBufDur = 100'000;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                        kBufDur, 0, wfx, nullptr);
                if (FAILED(hr))
                    return false;

                hr = client->GetService(kIidIAudioCaptureClient,
                                        reinterpret_cast<void **>(&capture));
                if (FAILED(hr) || capture == nullptr)
                    return false;

                return SUCCEEDED(client->Start());
            }

            void decode_sample_lr(const std::uint8_t *base, std::size_t frame_idx, float &l,
                                  float &r) const noexcept
            {
                const std::size_t stride =
                    static_cast<std::size_t>(src_channels) * static_cast<std::size_t>(bits / 8);
                const std::uint8_t *fp = base + frame_idx * stride;
                if (is_float)
                {
                    const auto *f = reinterpret_cast<const float *>(fp);
                    l = f[0];
                    r = (src_channels >= 2) ? f[1] : f[0];
                }
                else if (bits == 16)
                {
                    const auto *s = reinterpret_cast<const std::int16_t *>(fp);
                    l = static_cast<float>(s[0]) / 32768.0F;
                    r = static_cast<float>((src_channels >= 2) ? s[1] : s[0]) / 32768.0F;
                }
                else
                {
                    const auto *s = reinterpret_cast<const std::int32_t *>(fp);
                    l = static_cast<float>(s[0]) / 2147483648.0F;
                    r = static_cast<float>((src_channels >= 2) ? s[1] : s[0]) / 2147483648.0F;
                }
            }

            void drain_stale() noexcept
            {
                if (capture == nullptr)
                    return;
                UINT32 pkt_frames = 0;
                while (SUCCEEDED(capture->GetNextPacketSize(&pkt_frames)) && pkt_frames > 0)
                {
                    BYTE *data = nullptr;
                    UINT32 num_frames = 0;
                    DWORD flags = 0;
                    if (FAILED(capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr)))
                        break;
                    (void)capture->ReleaseBuffer(num_frames);
                }
            }

            [[nodiscard]] auto pump_into(std::vector<std::int16_t> &out_s16, bool &any_audible)
                -> bool
            {
                UINT32 pkt_frames = 0;
                HRESULT hr = capture->GetNextPacketSize(&pkt_frames);
                if (FAILED(hr))
                    return false;

                while (pkt_frames > 0)
                {
                    BYTE *data = nullptr;
                    UINT32 num_frames = 0;
                    DWORD flags = 0;
                    hr = capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
                    if (FAILED(hr))
                        return false;

                    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                    if (num_frames > 0)
                    {
                        if (src_rate == kTargetRate)
                        {
                            out_s16.reserve(out_s16.size()
                                            + static_cast<std::size_t>(num_frames) * 2);
                            for (UINT32 i = 0; i < num_frames; ++i)
                            {
                                if (silent)
                                {
                                    out_s16.push_back(0);
                                    out_s16.push_back(0);
                                }
                                else
                                {
                                    float l = 0.0F;
                                    float r = 0.0F;
                                    decode_sample_lr(data, i, l, r);
                                    const std::int16_t sl = float_to_s16(l);
                                    const std::int16_t sr = float_to_s16(r);
                                    if (sl != 0 || sr != 0)
                                        any_audible = true;
                                    out_s16.push_back(sl);
                                    out_s16.push_back(sr);
                                }
                            }
                        }
                        else
                        {
                            const double step =
                                static_cast<double>(src_rate) / static_cast<double>(kTargetRate);
                            while (resample_pos < static_cast<double>(num_frames))
                            {
                                const std::int64_t idx =
                                    static_cast<std::int64_t>(std::floor(resample_pos));
                                const float frac =
                                    static_cast<float>(resample_pos - static_cast<double>(idx));
                                float l0 = 0.0F, r0 = 0.0F, l1 = 0.0F, r1 = 0.0F;
                                if (!silent)
                                {
                                    if (idx < 0)
                                    {
                                        l0 = has_prev ? prev_l : 0.0F;
                                        r0 = has_prev ? prev_r : 0.0F;
                                    }
                                    else
                                    {
                                        decode_sample_lr(data, static_cast<std::size_t>(idx), l0,
                                                         r0);
                                    }
                                    const std::size_t idx1 = std::min<std::size_t>(
                                        static_cast<std::size_t>(
                                            std::max<std::int64_t>(0, idx + 1)),
                                        static_cast<std::size_t>(num_frames - 1));
                                    decode_sample_lr(data, idx1, l1, r1);
                                }
                                const std::int16_t sl = float_to_s16(l0 + (l1 - l0) * frac);
                                const std::int16_t sr = float_to_s16(r0 + (r1 - r0) * frac);
                                if (sl != 0 || sr != 0)
                                    any_audible = true;
                                out_s16.push_back(sl);
                                out_s16.push_back(sr);
                                resample_pos += step;
                            }
                            resample_pos -= static_cast<double>(num_frames);
                            if (silent)
                            {
                                prev_l = 0.0F;
                                prev_r = 0.0F;
                            }
                            else
                            {
                                decode_sample_lr(data, num_frames - 1, prev_l, prev_r);
                            }
                            has_prev = true;
                        }
                    }

                    (void)capture->ReleaseBuffer(num_frames);
                    hr = capture->GetNextPacketSize(&pkt_frames);
                    if (FAILED(hr))
                        return false;
                }
                return true;
            }
        };

    }  // namespace

    struct Win32AudioServer::Impl
    {
        std::uint16_t port = 0;
        std::mutex psk_mu;
        std::string psk;
        LogFn log_fn;
        std::atomic<bool> stop{false};
        std::atomic<bool> client_cancel{false};
        std::atomic<std::uintptr_t> listen_sock{static_cast<std::uintptr_t>(INVALID_SOCKET)};
        std::atomic<std::uintptr_t> active_client_sock{static_cast<std::uintptr_t>(INVALID_SOCKET)};
        std::mutex client_mu;
        std::thread client_thread;
        std::thread accept_thread;

        // 声音路由状态（互斥保护，供 set_phone_only / restore_route / serve_client 共享）
        std::mutex route_mu;
        bool route_active = false;
        bool phone_only = false;
        bool use_process_loopback = false;
        bool switched_to_virtual = false;
        bool muted_real_speaker = false;
        bool real_speaker_was_muted = false;
        std::wstring saved_real_id;
        std::wstring virtual_id;
        std::wstring virtual_name;
        std::wstring capture_target_id;
        std::atomic<std::uint64_t> capture_epoch{0};

        void log(const std::string &msg) const
        {
            if (log_fn)
                log_fn(msg);
        }

        void discover_endpoints_locked(IMMDeviceEnumerator *en)
        {
            if (en == nullptr)
                return;

            // 先检查当前默认播放设备：若不是虚拟声卡就记为"原始真实扬声器"
            if (saved_real_id.empty())
            {
                IMMDevice *def = nullptr;
                if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))
                    && def != nullptr)
                {
                    const std::wstring id = read_device_id(def);
                    const std::wstring name = read_device_friendly_name(def);
                    if (!id.empty() && !is_dedicated_tethrlink_virtual_audio(name))
                        saved_real_id = id;
                    def->Release();
                }
            }

            // 遍历所有活动播放设备，找出虚拟声卡（以及兜底的真实扬声器）
            virtual_id.clear();
            virtual_name.clear();
            IMMDeviceCollection *coll = nullptr;
            if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll))
                && coll != nullptr)
            {
                UINT count = 0;
                if (SUCCEEDED(coll->GetCount(&count)))
                {
                    for (UINT i = 0; i < count; ++i)
                    {
                        IMMDevice *d = nullptr;
                        if (FAILED(coll->Item(i, &d)) || d == nullptr)
                            continue;
                        const std::wstring id = read_device_id(d);
                        const std::wstring name = read_device_friendly_name(d);
                        d->Release();
                        if (id.empty())
                            continue;
                        if (is_dedicated_tethrlink_virtual_audio(name))
                        {
                            if (virtual_id.empty())
                            {
                                virtual_id = id;
                                virtual_name = name;
                            }
                        }
                        else if (saved_real_id.empty())
                        {
                            saved_real_id = id;
                        }
                    }
                }
                coll->Release();
            }
        }

        void apply_route(bool want_phone_only)
        {
            const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool com_init = SUCCEEDED(com_hr);

            IMMDeviceEnumerator *en = nullptr;
            (void)CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                   kIidIMMDeviceEnumerator, reinterpret_cast<void **>(&en));

            std::string log_msg;
            {
                std::lock_guard<std::mutex> lk(route_mu);
                discover_endpoints_locked(en);
                route_active = true;
                phone_only = want_phone_only;

                if (want_phone_only)
                {
                    if (!virtual_id.empty())
                    {
                        // 方案 1（与 Linux 虚拟声卡同构）：切系统默认播放到本机虚拟声卡，
                        // 物理扬声器自动静音，Loopback 直采虚拟声卡，零回声。
                        if (muted_real_speaker && !saved_real_id.empty())
                        {
                            (void)set_endpoint_mute(en, saved_real_id, real_speaker_was_muted);
                            muted_real_speaker = false;
                        }
                        if (set_default_render_endpoint(virtual_id))
                        {
                            ensure_endpoint_audible(en, virtual_id);
                            switched_to_virtual = true;
                            use_process_loopback = false;
                            capture_target_id = virtual_id;
                            log_msg = "声音路由 → 仅平板有声（已切到虚拟声卡："
                                    + wide_to_utf8(virtual_name) + "）";
                        }
                    }
                    else
                    {
                        // 方案 2（无虚拟声卡时的零驱动回落）：Win10 2004+/Win11 Process Loopback
                        // 采集静音前混音 + 静音物理扬声器。
                        switched_to_virtual = false;
                        use_process_loopback = true;
                        capture_target_id.clear();
                        if (!muted_real_speaker && !saved_real_id.empty())
                        {
                            bool prev = false;
                            if (set_endpoint_mute(en, saved_real_id, true, &prev))
                            {
                                real_speaker_was_muted = prev;
                                muted_real_speaker = true;
                            }
                        }
                        log_msg = "声音路由 → 仅平板有声（已静音电脑扬声器，启用 Process Loopback）";
                    }
                }
                else
                {
                    // 切回「两边都有声」：恢复物理扬声器默认设备与静音状态
                    if (switched_to_virtual && !saved_real_id.empty())
                    {
                        (void)set_default_render_endpoint(saved_real_id);
                        switched_to_virtual = false;
                    }
                    if (muted_real_speaker && !saved_real_id.empty())
                    {
                        (void)set_endpoint_mute(en, saved_real_id, real_speaker_was_muted);
                        muted_real_speaker = false;
                    }
                    use_process_loopback = false;
                    capture_target_id = saved_real_id;
                    log_msg = "声音路由 → 电脑和平板两边都有声";
                }
                capture_epoch.fetch_add(1, std::memory_order_release);
            }

            if (en != nullptr)
                en->Release();
            if (com_init)
                CoUninitialize();
            if (!log_msg.empty())
                log(log_msg);
        }

        void restore_route_now() noexcept
        {
            const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool com_init = SUCCEEDED(com_hr);

            IMMDeviceEnumerator *en = nullptr;
            (void)CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                   kIidIMMDeviceEnumerator, reinterpret_cast<void **>(&en));

            bool restored = false;
            {
                std::lock_guard<std::mutex> lk(route_mu);
                if (switched_to_virtual && !saved_real_id.empty())
                {
                    (void)set_default_render_endpoint(saved_real_id);
                    switched_to_virtual = false;
                    restored = true;
                }
                if (muted_real_speaker && !saved_real_id.empty())
                {
                    (void)set_endpoint_mute(en, saved_real_id, real_speaker_was_muted);
                    muted_real_speaker = false;
                    restored = true;
                }
                route_active = false;
                phone_only = false;
                use_process_loopback = false;
                capture_target_id.clear();
                capture_epoch.fetch_add(1, std::memory_order_release);
            }

            if (en != nullptr)
                en->Release();
            if (com_init)
                CoUninitialize();
            if (restored)
                log("声音路由已恢复到电脑原有播放设备");
        }

        [[nodiscard]] auto open_capture_for_current_route(WasapiLoopback &cap) -> bool
        {
            bool want_proc = false;
            std::wstring target;
            {
                std::lock_guard<std::mutex> lk(route_mu);
                want_proc = use_process_loopback;
                target = capture_target_id;
            }
            if (want_proc)
            {
                if (cap.open_process_loopback())
                    return true;
                // 若系统不支持 Process Loopback，解除静音并退回默认端点，避免采集全零
                {
                    std::lock_guard<std::mutex> lk(route_mu);
                    if (muted_real_speaker && !saved_real_id.empty())
                    {
                        IMMDeviceEnumerator *en = nullptr;
                        if (SUCCEEDED(CoCreateInstance(kClsidMMDeviceEnumerator, nullptr,
                                                       CLSCTX_ALL, kIidIMMDeviceEnumerator,
                                                       reinterpret_cast<void **>(&en)))
                            && en != nullptr)
                        {
                            (void)set_endpoint_mute(en, saved_real_id, real_speaker_was_muted);
                            en->Release();
                        }
                        muted_real_speaker = false;
                    }
                    use_process_loopback = false;
                }
                log("提示：当前系统未启用 Process Loopback，已回落到默认播放设备采集");
            }
            return cap.open_endpoint(target);
        }

        void kick_active_client() noexcept
        {
            std::lock_guard<std::mutex> lk(client_mu);
            client_cancel.store(true, std::memory_order_release);
            const SOCKET cur = static_cast<SOCKET>(active_client_sock.exchange(
                static_cast<std::uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel));
            if (cur != INVALID_SOCKET)
            {
                (void)shutdown(cur, SD_BOTH);
                closesocket(cur);
            }
            if (client_thread.joinable())
                client_thread.join();
            client_cancel.store(false, std::memory_order_release);
        }

        void serve_client(SOCKET conn, const std::string &peer_ip)
        {
            struct Closer
            {
                std::atomic<std::uintptr_t> &slot;
                SOCKET s;
                ~Closer()
                {
                    std::uintptr_t expected = static_cast<std::uintptr_t>(s);
                    if (slot.compare_exchange_strong(expected,
                                                     static_cast<std::uintptr_t>(INVALID_SOCKET),
                                                     std::memory_order_acq_rel))
                    {
                        closesocket(s);
                    }
                }
            } closer{active_client_sock, conn};

            auto cancelled = [&]() noexcept {
                return stop.load(std::memory_order_acquire)
                    || client_cancel.load(std::memory_order_acquire);
            };

            constexpr std::size_t kHelloLen = aux::hello_size(aux::kAudioMagic);
            std::array<std::uint8_t, kHelloLen> hbuf{};
            if (!read_exact_timeout(conn, hbuf.data(), hbuf.size(), 8000, client_cancel)
                || cancelled())
                return;

            // 能力协商（对齐 Linux audio_server.cc）：
            //   · 若编译了 libopus（TETHRLINK_HAVE_OPUS），接受 TLAU2（Opus 96kbps 低延迟，体积缩 16×）；
            //   · 同时兼容老客户端的 TLAU1（裸 48kHz PCM）；
            //   · 未编 libopus 时拒绝 TLAU2 让客户端立刻回退 TLAU1。
            std::unique_ptr<aux::OpusEncoder> opus;
            auto hello = aux::parse_hello(hbuf, aux::kAudioMagicOpus);
            if (hello.has_value())
            {
                auto enc = std::make_unique<aux::OpusEncoder>();
                if (!enc->ok())
                    return;  // 本构建无 libopus：关闭连接让客户端立即回退 TLAU1
                opus = std::move(enc);
            }
            else
            {
                hello = aux::parse_hello(hbuf, aux::kAudioMagic);
                if (!hello.has_value())
                    return;
            }

            // 压小内核 TCP 发送缓冲（8KB），防止 Tailscale/Wi-Fi 抖动时在内核里暗攒 300ms+ 音频
            const int sndbuf = 8192;
            (void)setsockopt(conn, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf),
                             sizeof(sndbuf));

            crypto::Nonce16 server_nonce{};
            (void)BCryptGenRandom(nullptr, server_nonce.data(),
                                  static_cast<ULONG>(server_nonce.size()),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            if (!write_all_sock(conn, server_nonce, client_cancel) || cancelled())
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
            crypto::FrameCryptor tx(*keys);

            (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            struct ComGuard
            {
                ~ComGuard() { CoUninitialize(); }
            } com_guard;

            // 1ms 时钟粒度：让 Sleep(2) 真正睡 2ms（否则默认 15.6ms 会引入抖动与额外延迟）
            struct TimerGuard
            {
                TimerGuard() noexcept { (void)timeBeginPeriod(1); }
                ~TimerGuard() noexcept { (void)timeEndPeriod(1); }
            } timer_guard;

            DWORD mmcss_idx = 0;
            HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_idx);

            std::uint64_t seen_epoch = capture_epoch.load(std::memory_order_acquire);
            WasapiLoopback cap;
            if (!open_capture_for_current_route(cap))
            {
                if (mmcss != nullptr)
                    (void)AvRevertMmThreadCharacteristics(mmcss);
                log("⚠ 音频 WASAPI Loopback 初始化失败（未找到可用播放设备）");
                return;
            }
            cap.drain_stale();
            log(std::format("  音频推送   : {} ({}, {}Hz {}ch → {})", cap.endpoint_label, peer_ip,
                            cap.src_rate, cap.src_channels,
                            opus ? "Opus 96kbps (TLAU2)" : "48kHz PCM (TLAU1)"));

            WinAudioSender sender(conn, client_cancel);
            sender.start();

            std::vector<std::int16_t> pcm_fifo;
            pcm_fifo.reserve(kChunkSamples * 4);
            int silent_chunks = 0;

            while (!cancelled() && !sender.dead())
            {
                // 检测客户端是否断开
                WSAPOLLFD pfd{};
                pfd.fd = conn;
                pfd.events = POLLRDNORM;
                if (WSAPoll(&pfd, 1, 0) > 0)
                {
                    char tmp = 0;
                    if (recv(conn, &tmp, 1, MSG_PEEK) <= 0)
                        break;
                }

                // 声音路由切换热重绑（例如平板点击「🔊 手机 ↔ 🔊 两边」）
                const std::uint64_t cur_epoch = capture_epoch.load(std::memory_order_acquire);
                if (cur_epoch != seen_epoch)
                {
                    seen_epoch = cur_epoch;
                    pcm_fifo.clear();
                    silent_chunks = 0;
                    Sleep(30);  // 等系统默认设备切换稳定
                    if (open_capture_for_current_route(cap))
                    {
                        cap.drain_stale();
                        log(std::format("  音频切源   : {} ({}Hz {}ch)", cap.endpoint_label,
                                        cap.src_rate, cap.src_channels));
                    }
                    continue;
                }

                bool any_audible = false;
                if (!cap.pump_into(pcm_fifo, any_audible))
                {
                    Sleep(120);
                    if (cancelled() || !open_capture_for_current_route(cap))
                        break;
                    cap.drain_stale();
                    pcm_fifo.clear();
                    continue;
                }

                // 实时前沿限幅：FIFO 最多保留 3 块（60ms），避免 WASAPI 轻微调度抖动误截断样本产生爆音
                constexpr std::size_t kMaxFifoSamples = kChunkSamples * 3u;
                if (pcm_fifo.size() > kMaxFifoSamples)
                {
                    const std::size_t drop = pcm_fifo.size() - kMaxFifoSamples;
                    pcm_fifo.erase(pcm_fifo.begin(),
                                   pcm_fifo.begin() + static_cast<std::ptrdiff_t>(drop));
                }

                while (pcm_fifo.size() >= kChunkSamples && !cancelled() && !sender.dead())
                {
                    // 静音门限 >= 16（-66dBFS）：过滤 Process Loopback 抖动底噪（峰值 ±1）
                    bool chunk_audible = false;
                    for (std::size_t i = 0; i < kChunkSamples; ++i)
                    {
                        const int v = static_cast<int>(pcm_fifo[i]);
                        if (v >= 16 || v <= -16)
                        {
                            chunk_audible = true;
                            break;
                        }
                    }
                    silent_chunks = chunk_audible ? 0 : (silent_chunks + 1);

                    // 连续静音超过 300ms（15 块）再停发正文，避免句间短停顿反复硬切引入微弱咔哒声；
                    // Opus 模式下每 25 块（500ms）发 1B DTX 保活包（0x00），防止客户端读超时。
                    if (silent_chunks <= 15)
                    {
                        if (auto *slot = sender.acquire(); slot != nullptr)
                        {
                            std::size_t plain_len = 0;
                            if (opus)
                            {
                                const int encoded = opus->encode(
                                    std::span<const std::uint8_t>(
                                        reinterpret_cast<const std::uint8_t *>(pcm_fifo.data()),
                                        kChunkBytes),
                                    std::span<std::uint8_t>(slot->data() + kFrameOverhead,
                                                            aux::kOpusMaxPacket));
                                if (encoded > 0)
                                    plain_len = static_cast<std::size_t>(encoded);
                            }
                            else
                            {
                                std::memcpy(slot->data() + kFrameOverhead, pcm_fifo.data(),
                                            kChunkBytes);
                                plain_len = kChunkBytes;
                            }

                            if (plain_len > 0 && tx.seal_in_place(*slot, plain_len))
                                sender.commit(kFrameOverhead + plain_len);
                            else
                                sender.cancel();
                        }
                    }
                    else if (opus && (silent_chunks % 25) == 0)
                    {
                        if (auto *slot = sender.acquire(); slot != nullptr)
                        {
                            (*slot)[kFrameOverhead] = 0x00;  // 1B DTX 静音保活
                            if (tx.seal_in_place(*slot, 1))
                                sender.commit(kFrameOverhead + 1);
                            else
                                sender.cancel();
                        }
                    }

                    pcm_fifo.erase(pcm_fifo.begin(),
                                   pcm_fifo.begin() + static_cast<std::ptrdiff_t>(kChunkSamples));
                }

                if (pcm_fifo.size() < kChunkSamples)
                    Sleep(2);
            }

            sender.stop();
            if (mmcss != nullptr)
                (void)AvRevertMmThreadCharacteristics(mmcss);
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
                log(std::format("⚠ 音频端口 TCP {} 绑定失败 (WSA={})", port, WSAGetLastError()));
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
                // 新连接到达立刻踢掉旧连接（防止半开僵尸连接阻塞后期重连）
                kick_active_client();
                {
                    std::lock_guard<std::mutex> lk(client_mu);
                    active_client_sock.store(static_cast<std::uintptr_t>(c),
                                             std::memory_order_release);
                    client_thread =
                        std::thread([this, c, ip = std::string(ip_str)] { serve_client(c, ip); });
                }
            }

            kick_active_client();

            const SOCKET cur = static_cast<SOCKET>(listen_sock.exchange(
                static_cast<std::uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel));
            if (cur != INVALID_SOCKET)
                closesocket(cur);
        }
    };

    Win32AudioServer::Win32AudioServer() = default;
    Win32AudioServer::~Win32AudioServer()
    {
        stop();
    }

    void Win32AudioServer::start(std::uint16_t port, std::string psk, LogFn log_fn)
    {
        stop();
        auto impl = std::make_unique<Impl>();
        impl->port = port;
        impl->psk = std::move(psk);
        impl->log_fn = std::move(log_fn);
        impl->accept_thread = std::thread([p = impl.get()] { p->accept_loop(); });
        impl_ = std::move(impl);
    }

    void Win32AudioServer::update_psk(std::string psk)
    {
        if (!impl_)
            return;
        std::lock_guard<std::mutex> lk(impl_->psk_mu);
        impl_->psk = std::move(psk);
    }

    void Win32AudioServer::set_phone_only(bool phone_only)
    {
        if (impl_)
            impl_->apply_route(phone_only);
    }

    void Win32AudioServer::restore_route() noexcept
    {
        if (impl_)
            impl_->restore_route_now();
    }

    void Win32AudioServer::disconnect_client() noexcept
    {
        if (impl_)
            impl_->kick_active_client();
    }

    void Win32AudioServer::stop() noexcept
    {
        if (!impl_)
            return;
        impl_->restore_route_now();
        impl_->stop.store(true, std::memory_order_release);
        impl_->kick_active_client();
        const SOCKET ls = static_cast<SOCKET>(impl_->listen_sock.exchange(
            static_cast<std::uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel));
        if (ls != INVALID_SOCKET)
            closesocket(ls);
        if (impl_->accept_thread.joinable())
            impl_->accept_thread.join();
        impl_.reset();
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
