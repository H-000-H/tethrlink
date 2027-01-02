#ifdef _WIN32

#include "platform/win32/win32_encoder.hh"

#include "platform/win32/win32_capture.hh"

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <initguid.h>
#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
// clang-format on

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tethrlink::win32
{
    namespace
    {
        template<typename T> void safe_release(T *&p) noexcept
        {
            if (p != nullptr)
            {
                p->Release();
                p = nullptr;
            }
        }

        [[nodiscard]] auto hr_str(const char *what, HRESULT hr) -> std::string
        {
            return std::format("{} 失败 (0x{:08x})", what, static_cast<std::uint32_t>(hr));
        }

        void set_codec_bool(ICodecAPI *api, const GUID &guid, bool val) noexcept
        {
            if (api == nullptr)
                return;
            VARIANT v{};
            v.vt = VT_BOOL;
            v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
            (void)api->SetValue(&guid, &v);
        }

        void set_codec_ui4(ICodecAPI *api, const GUID &guid, std::uint32_t val) noexcept
        {
            if (api == nullptr)
                return;
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = val;
            (void)api->SetValue(&guid, &v);
        }

        [[nodiscard]] auto detect_keyframe_annexb(const std::uint8_t *data, std::size_t size,
                                                  bool hevc) noexcept -> bool
        {
            std::size_t i = 0;
            while (i + 4 < size)
            {
                const auto *z =
                    static_cast<const std::uint8_t *>(std::memchr(data + i, 0, size - 4 - i));
                if (z == nullptr)
                    break;
                i = static_cast<std::size_t>(z - data);
                std::size_t sc = 0;
                if (data[i + 1] == 0)
                {
                    if (data[i + 2] == 1)
                        sc = 3;
                    else if (data[i + 2] == 0 && data[i + 3] == 1)
                        sc = 4;
                }
                if (sc != 0 && i + sc < size)
                {
                    if (hevc)
                    {
                        const int t = (data[i + sc] >> 1) & 0x3F;
                        if (t >= 16 && t <= 21)
                            return true;
                        if (t <= 15)
                            return false;
                    }
                    else
                    {
                        const int t = data[i + sc] & 0x1F;
                        if (t == 5)
                            return true;
                        if (t >= 1 && t <= 4)
                            return false;
                    }
                    i += sc + 1;
                    continue;
                }
                ++i;
            }
            return false;
        }

        /**
         * 事件驱动异步 MFT 回调泵：用 IMFMediaEventGenerator::BeginGetEvent + Win32 Event
         * 替代每帧 Sleep(1) 轮询，消除 Intel QSV / NVENC / AMF 每帧 1~2ms 唤醒延迟。
         */
        class AsyncEventPump final : public IMFAsyncCallback
        {
        public:
            AsyncEventPump() noexcept : wake_ev_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

            AsyncEventPump(const AsyncEventPump &) = delete;
            auto operator=(const AsyncEventPump &) -> AsyncEventPump & = delete;

            [[nodiscard]] auto start(IMFMediaEventGenerator *eg) noexcept -> bool
            {
                if (eg == nullptr || wake_ev_ == nullptr)
                    return false;
                ev_gen_ = eg;
                ev_gen_->AddRef();
                const HRESULT hr = ev_gen_->BeginGetEvent(this, nullptr);
                if (FAILED(hr))
                {
                    ev_gen_->Release();
                    ev_gen_ = nullptr;
                    return false;
                }
                return true;
            }

            void close() noexcept
            {
                closed_.store(true, std::memory_order_release);
                if (wake_ev_ != nullptr)
                    (void)SetEvent(wake_ev_);
            }

            [[nodiscard]] auto pop(const std::atomic<bool> *cancel, int timeout_ms,
                                   MediaEventType &out_type) noexcept -> bool
            {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                for (;;)
                {
                    if (cancel != nullptr && cancel->load(std::memory_order_acquire))
                        return false;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        if (!queue_.empty())
                        {
                            out_type = queue_.front();
                            queue_.pop_front();
                            if (queue_.empty() && !failed_
                                && !closed_.load(std::memory_order_acquire) && wake_ev_ != nullptr)
                                (void)ResetEvent(wake_ev_);
                            return true;
                        }
                        if (failed_ || closed_.load(std::memory_order_acquire))
                            return false;
                        if (wake_ev_ != nullptr)
                            (void)ResetEvent(wake_ev_);
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline)
                        return false;
                    const auto remain_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                            .count();
                    const DWORD wait_ms =
                        static_cast<DWORD>(std::clamp<std::int64_t>(remain_ms, 1, 50));
                    (void)WaitForSingleObject(wake_ev_, wait_ms);
                }
            }

            // IUnknown
            STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
            {
                if (ppv == nullptr)
                    return E_POINTER;
                if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback))
                {
                    *ppv = static_cast<IMFAsyncCallback *>(this);
                    AddRef();
                    return S_OK;
                }
                *ppv = nullptr;
                return E_NOINTERFACE;
            }

            STDMETHODIMP_(ULONG) AddRef() override
            {
                return ref_.fetch_add(1, std::memory_order_relaxed) + 1;
            }

            STDMETHODIMP_(ULONG) Release() override
            {
                const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (r == 0)
                    delete this;
                return r;
            }

            // IMFAsyncCallback
            STDMETHODIMP GetParameters(DWORD *flags, DWORD *queue) override
            {
                if (flags != nullptr)
                    *flags = MFASYNC_FAST_IO_PROCESSING_CALLBACK;
                if (queue != nullptr)
                    *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
                return S_OK;
            }

            STDMETHODIMP Invoke(IMFAsyncResult *res) override
            {
                IMFMediaEvent *ev = nullptr;
                const HRESULT hr = (ev_gen_ != nullptr && res != nullptr) ?
                                       ev_gen_->EndGetEvent(res, &ev) :
                                       E_FAIL;
                if (closed_.load(std::memory_order_acquire))
                {
                    if (ev != nullptr)
                        ev->Release();
                    return S_OK;
                }
                if (SUCCEEDED(hr) && ev != nullptr)
                {
                    MediaEventType mt = MEUnknown;
                    (void)ev->GetType(&mt);
                    ev->Release();
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        queue_.push_back(mt);
                        if (wake_ev_ != nullptr)
                            (void)SetEvent(wake_ev_);
                    }
                    if (!closed_.load(std::memory_order_acquire) && mt != MEError)
                    {
                        const HRESULT nhr = ev_gen_->BeginGetEvent(this, nullptr);
                        if (FAILED(nhr))
                        {
                            std::lock_guard<std::mutex> lock(mu_);
                            failed_ = true;
                            if (wake_ev_ != nullptr)
                                (void)SetEvent(wake_ev_);
                        }
                    }
                }
                else
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    failed_ = true;
                    if (wake_ev_ != nullptr)
                        (void)SetEvent(wake_ev_);
                }
                return S_OK;
            }

        private:
            ~AsyncEventPump() noexcept
            {
                if (ev_gen_ != nullptr)
                {
                    ev_gen_->Release();
                    ev_gen_ = nullptr;
                }
                if (wake_ev_ != nullptr)
                {
                    CloseHandle(wake_ev_);
                    wake_ev_ = nullptr;
                }
            }

            std::atomic<ULONG> ref_{1};
            IMFMediaEventGenerator *ev_gen_ = nullptr;
            std::mutex mu_;
            std::deque<MediaEventType> queue_;
            bool failed_ = false;
            std::atomic<bool> closed_{false};
            HANDLE wake_ev_ = nullptr;
        };

    }  // namespace

    struct MfEncoder::Impl
    {
        Config cfg{};
        OnEncodedFrame on_frame;
        bool mf_started = false;
        bool hardware = false;
        bool async_mft = false;
        bool d3d_zero_copy = false;
        bool hevc = false;
        std::string name;

        IMFTransform *mft = nullptr;
        IMFMediaEventGenerator *ev_gen = nullptr;
        AsyncEventPump *event_pump = nullptr;
        ICodecAPI *codec_api = nullptr;
        IMFDXGIDeviceManager *dxgi_mgr = nullptr;
        UINT dxgi_reset_token = 0;
        DWORD in_stream_id = 0;
        DWORD out_stream_id = 0;
        MFT_OUTPUT_STREAM_INFO out_info{};

        std::mutex api_mu;
        std::atomic<bool> force_kf{false};
        std::atomic<int> pending_bitrate_kbps{0};
        // 快速滚动等大面积运动帧的瞬时 VBV 弹性：仅临时抬高 MaxBitRate/BufferSize，
        // 长期 MeanBitRate 不变（不扰动 ABR/Tailscale 链路），静止后立刻回落。
        std::atomic<bool> motion_boost{false};
        bool applied_boost = false;
        int live_kbps = 0;
        int pending_need_input = 0;
        std::int64_t next_pts_100ns = 0;
        std::string last_err;
        std::vector<std::uint8_t> cpu_nv12_buf;

        ~Impl() { shutdown(); }

        void shutdown() noexcept
        {
            std::lock_guard<std::mutex> lock(api_mu);
            if (event_pump != nullptr)
                event_pump->close();
            if (mft != nullptr)
            {
                (void)mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                (void)mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                IMFShutdown *sd = nullptr;
                if (SUCCEEDED(
                        mft->QueryInterface(__uuidof(IMFShutdown), reinterpret_cast<void **>(&sd))))
                {
                    (void)sd->Shutdown();
                    sd->Release();
                }
            }
            if (event_pump != nullptr)
            {
                event_pump->Release();
                event_pump = nullptr;
            }
            safe_release(codec_api);
            safe_release(ev_gen);
            safe_release(mft);
            safe_release(dxgi_mgr);
            if (mf_started)
            {
                (void)MFShutdown();
                mf_started = false;
            }
        }

        [[nodiscard]] auto try_activate_mft(const GUID &subtype, bool want_hw,
                                            ID3D11Device *d3d_device) -> Status
        {
            MFT_REGISTER_TYPE_INFO out_type{};
            out_type.guidMajorType = MFMediaType_Video;
            out_type.guidSubtype = subtype;

            const UINT32 flags = want_hw ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT
                                            | MFT_ENUM_FLAG_SORTANDFILTER) :
                                           (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER);

            IMFActivate **activates = nullptr;
            UINT32 count = 0;
            HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &out_type,
                                   &activates, &count);
            if (FAILED(hr) || count == 0)
            {
                if (activates != nullptr)
                    CoTaskMemFree(activates);
                return pse::err(
                    io_error(want_hw ? "未找到硬件 MFT 编码器" : "未找到软件 MFT 编码器"));
            }

            std::string last_err = "所有候选 MFT 初始化失败";
            // 双 GPU 笔记本（如 Intel 核显主屏 + NVIDIA 独显扩展屏）上：
            // 第 1 轮优先选与采集 D3D11 设备同卡零拷贝的硬件 MFT（避免核显 QSV 吃独显帧回退 CPU 拷贝），
            // 若全都不支持同卡零拷贝，第 2 轮再放宽允许任意可用硬件 MFT。
            const int passes = (want_hw && d3d_device != nullptr) ? 2 : 1;
            for (int pass = 0; pass < passes; ++pass)
            {
                const bool require_d3d = (pass == 0 && want_hw && d3d_device != nullptr);
                for (UINT32 i = 0; i < count; ++i)
                {
                    IMFActivate *act = activates[i];
                    wchar_t *fname = nullptr;
                    UINT32 fname_len = 0;
                    std::string candidate_name = want_hw ? "HW-MFT" : "SW-MFT";
                    if (SUCCEEDED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fname,
                                                          &fname_len))
                        && fname != nullptr)
                    {
                        char narrow[256]{};
                        (void)WideCharToMultiByte(CP_UTF8, 0, fname, -1, narrow,
                                                  static_cast<int>(sizeof(narrow)), nullptr,
                                                  nullptr);
                        candidate_name = narrow;
                        CoTaskMemFree(fname);
                    }

                    IMFTransform *cand = nullptr;
                    hr = act->ActivateObject(__uuidof(IMFTransform),
                                             reinterpret_cast<void **>(&cand));
                    if (FAILED(hr) || cand == nullptr)
                    {
                        last_err = hr_str("ActivateObject", hr);
                        continue;
                    }

                    // 第 1 轮传 d3d_device 要求同卡零拷贝；第 2 轮不传 d3d_device（nullptr），
                    // 避免跨卡驱动收到不匹配的 D3D11 设备后内部状态被污染导致 SetOutputType 报 0xc00d6d76 回退纯软编。
                    if (auto st = configure_mft(cand, subtype, want_hw,
                                                require_d3d ? d3d_device : nullptr, candidate_name,
                                                require_d3d);
                        st.is_ok())
                    {
                        for (UINT32 j = 0; j < count; ++j)
                            activates[j]->Release();
                        CoTaskMemFree(activates);
                        return pse::ok();
                    }
                    else
                    {
                        last_err = candidate_name + ": " + st.error().message;
                        cand->Release();
                    }
                }
            }

            for (UINT32 j = 0; j < count; ++j)
                activates[j]->Release();
            CoTaskMemFree(activates);
            return pse::err(io_error(last_err));
        }

        [[nodiscard]] auto configure_mft(IMFTransform *cand, const GUID &subtype, bool want_hw,
                                         ID3D11Device *d3d_device, const std::string &cand_name,
                                         bool require_d3d) -> Status
        {
            // 1) 解锁 Async MFT（NVIDIA / Intel / AMD 硬件 MFT 几乎全是异步的）
            IMFAttributes *attrs = nullptr;
            bool is_async = false;
            if (SUCCEEDED(cand->GetAttributes(&attrs)) && attrs != nullptr)
            {
                UINT32 async_flag = 0;
                if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag != 0)
                {
                    is_async = true;
                    const HRESULT uhr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    if (FAILED(uhr))
                    {
                        attrs->Release();
                        return pse::err(io_error(hr_str("MF_TRANSFORM_ASYNC_UNLOCK", uhr)));
                    }
                }
                (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
                attrs->Release();
            }

            IMFMediaEventGenerator *eg = nullptr;
            if (is_async)
            {
                const HRESULT ehr = cand->QueryInterface(__uuidof(IMFMediaEventGenerator),
                                                         reinterpret_cast<void **>(&eg));
                if (FAILED(ehr) || eg == nullptr)
                    return pse::err(
                        io_error(hr_str("QueryInterface(IMFMediaEventGenerator)", ehr)));
            }

            // 2) 绑定 D3D11 设备管理器实现零拷贝 GPU 纹理直传
            IMFDXGIDeviceManager *mgr = nullptr;
            UINT token = 0;
            bool use_d3d = false;
            if (want_hw && d3d_device != nullptr)
            {
                if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &mgr)) && mgr != nullptr)
                {
                    if (SUCCEEDED(mgr->ResetDevice(d3d_device, token))
                        && SUCCEEDED(cand->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                          reinterpret_cast<ULONG_PTR>(mgr))))
                    {
                        use_d3d = true;
                    }
                    else
                    {
                        mgr->Release();
                        mgr = nullptr;
                    }
                }
            }
            if (require_d3d && !use_d3d)
            {
                safe_release(eg);
                return pse::err(io_error("与当前采集 GPU 适配器不匹配（跳过跨卡拷贝）"));
            }

            // 3) 查流 ID
            DWORD in_id = 0;
            DWORD out_id = 0;
            if (FAILED(cand->GetStreamIDs(1, &in_id, 1, &out_id)))
            {
                in_id = 0;
                out_id = 0;
            }

            // 4) 先设低延迟 CodecAPI（部分 MFT 必须在 SetOutputType 前打开 LowLatency）
            ICodecAPI *capi = nullptr;
            (void)cand->QueryInterface(IID_ICodecAPI, reinterpret_cast<void **>(&capi));
            if (capi != nullptr)
            {
                set_codec_bool(capi, CODECAPI_AVLowLatencyMode, true);
                set_codec_ui4(capi, CODECAPI_AVEncCommonRateControlMode,
                              eAVEncCommonRateControlMode_CBR);
                set_codec_ui4(capi, CODECAPI_AVEncCommonMeanBitRate,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 1000u);
                set_codec_ui4(capi, CODECAPI_AVEncMPVDefaultBPictureCount, 0u);
                // 与 Linux client_session.cc 对齐：GOP = 2 秒（有按需 RequestKeyframe 兜底），
                // 避免每 1 秒一次 160KB IDR 突发打爆 Wi-Fi / Tailscale 上行队列。
                set_codec_ui4(capi, CODECAPI_AVEncMPVGOPSize,
                              static_cast<std::uint32_t>(std::max(1, cfg.fps) * 2));
                // 兼顾 2.8K@60fps 核显低延迟编码速度与文字清晰度：
                // QualityVsSpeed=25（QSV 对应均衡低延迟 TU4，单帧 <5ms），默认 VBV 缓冲 ~384ms
                // （48×kbps），给滚动/窗口切换留足码控余量改善默认显示观感，同时避免 VBV 过窄
                // 导致 Intel HEVC 丢帧/跳过输出；快速滚动时再临时放大到 64×kbps 与 1.9×峰值。
                set_codec_ui4(capi, CODECAPI_AVEncCommonQualityVsSpeed, 25u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonMaxBitRate,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 1300u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonBufferSize,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 48u);
                if (!hevc)
                    set_codec_bool(capi, CODECAPI_AVEncH264CABACEnable, true);
            }

            // 5) 设置输出类型（H.264 / HEVC Annex-B）
            IMFMediaType *out_mt = nullptr;
            HRESULT hr = MFCreateMediaType(&out_mt);
            if (FAILED(hr))
            {
                safe_release(capi);
                safe_release(mgr);
                safe_release(eg);
                return pse::err(io_error(hr_str("MFCreateMediaType(out)", hr)));
            }
            (void)out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)out_mt->SetGUID(MF_MT_SUBTYPE, subtype);
            (void)out_mt->SetUINT32(MF_MT_AVG_BITRATE,
                                    static_cast<UINT32>(cfg.bitrate_kbps) * 1000u);
            (void)out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            (void)MFSetAttributeSize(out_mt, MF_MT_FRAME_SIZE, static_cast<UINT32>(cfg.width),
                                     static_cast<UINT32>(cfg.height));
            (void)MFSetAttributeRatio(out_mt, MF_MT_FRAME_RATE, static_cast<UINT32>(cfg.fps), 1);
            (void)MFSetAttributeRatio(out_mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (!hevc)
                (void)out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);

            hr = cand->SetOutputType(out_id, out_mt, 0);
            out_mt->Release();
            if (FAILED(hr))
            {
                safe_release(capi);
                safe_release(mgr);
                safe_release(eg);
                return pse::err(io_error(hr_str("SetOutputType", hr)));
            }

            // 6) 设置输入类型（NV12）
            IMFMediaType *in_mt = nullptr;
            hr = MFCreateMediaType(&in_mt);
            if (FAILED(hr))
            {
                safe_release(capi);
                safe_release(mgr);
                safe_release(eg);
                return pse::err(io_error(hr_str("MFCreateMediaType(in)", hr)));
            }
            (void)in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            (void)in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            (void)MFSetAttributeSize(in_mt, MF_MT_FRAME_SIZE, static_cast<UINT32>(cfg.width),
                                     static_cast<UINT32>(cfg.height));
            (void)MFSetAttributeRatio(in_mt, MF_MT_FRAME_RATE, static_cast<UINT32>(cfg.fps), 1);
            (void)MFSetAttributeRatio(in_mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            (void)in_mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            (void)in_mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            (void)in_mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

            hr = cand->SetInputType(in_id, in_mt, 0);
            in_mt->Release();
            if (FAILED(hr))
            {
                safe_release(capi);
                safe_release(mgr);
                safe_release(eg);
                return pse::err(io_error(hr_str("SetInputType(NV12)", hr)));
            }

            // 再次确认 LowLatency + 0 B-frames + 码率/画质档（部分 MFT 在 SetInputType 后会重置参数）
            if (capi != nullptr)
            {
                set_codec_bool(capi, CODECAPI_AVLowLatencyMode, true);
                set_codec_ui4(capi, CODECAPI_AVEncMPVDefaultBPictureCount, 0u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonMeanBitRate,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 1000u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonMaxBitRate,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 1300u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonBufferSize,
                              static_cast<std::uint32_t>(cfg.bitrate_kbps) * 48u);
                set_codec_ui4(capi, CODECAPI_AVEncCommonQualityVsSpeed, 25u);
            }

            hr = cand->GetOutputStreamInfo(out_id, &out_info);
            if (FAILED(hr))
                out_info = {};

            hr = cand->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            if (SUCCEEDED(hr))
                hr = cand->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            if (FAILED(hr))
            {
                safe_release(capi);
                safe_release(mgr);
                safe_release(eg);
                return pse::err(io_error(hr_str("MFT_MESSAGE_NOTIFY_START_OF_STREAM", hr)));
            }

            mft = cand;
            ev_gen = eg;
            if (is_async && eg != nullptr)
            {
                auto *pump = new AsyncEventPump();
                if (pump->start(eg))
                    event_pump = pump;
                else
                    pump->Release();
            }
            codec_api = capi;
            dxgi_mgr = mgr;
            dxgi_reset_token = token;
            in_stream_id = in_id;
            out_stream_id = out_id;
            hardware = want_hw;
            async_mft = is_async;
            d3d_zero_copy = use_d3d;
            name = cand_name;
            live_kbps = cfg.bitrate_kbps;
            applied_boost = false;
            return pse::ok();
        }

        void emit_output_sample(IMFSample *sample)
        {
            if (sample == nullptr || !on_frame)
                return;
            IMFMediaBuffer *buf = nullptr;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || buf == nullptr)
                return;
            BYTE *ptr = nullptr;
            DWORD max_len = 0;
            DWORD cur_len = 0;
            if (SUCCEEDED(buf->Lock(&ptr, &max_len, &cur_len)) && ptr != nullptr && cur_len > 0)
            {
                UINT32 clean = 0;
                bool is_kf = SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &clean))
                          && clean != 0;
                if (!is_kf)
                    is_kf = detect_keyframe_annexb(ptr, cur_len, hevc);
                on_frame(std::span<const std::uint8_t>(ptr, cur_len), is_kf);
                (void)buf->Unlock();
            }
            buf->Release();
        }

        enum class DrainResult
        {
            Emitted,
            StreamChanged,
            NeedMoreInput,
            Error
        };

        [[nodiscard]] auto renegotiate_output_type() noexcept -> bool
        {
            IMFMediaType *new_mt = nullptr;
            const HRESULT ghr = mft->GetOutputAvailableType(out_stream_id, 0, &new_mt);
            if (FAILED(ghr) || new_mt == nullptr)
                return false;
            const HRESULT shr = mft->SetOutputType(out_stream_id, new_mt, 0);
            new_mt->Release();
            if (FAILED(shr))
                return false;
            if (FAILED(mft->GetOutputStreamInfo(out_stream_id, &out_info)))
                out_info = {};
            return true;
        }

        [[nodiscard]] auto drain_one_output() -> DrainResult
        {
            const int max_attempts = async_mft ? 1 : 2;
            for (int attempt = 0; attempt < max_attempts; ++attempt)
            {
                MFT_OUTPUT_DATA_BUFFER odb{};
                odb.dwStreamID = out_stream_id;
                const bool mft_provides =
                    (out_info.dwFlags
                     & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))
                    != 0;
                IMFSample *alloc_sample = nullptr;
                if (!mft_provides)
                {
                    if (FAILED(MFCreateSample(&alloc_sample)) || alloc_sample == nullptr)
                        return DrainResult::Error;
                    IMFMediaBuffer *mb = nullptr;
                    const DWORD sz = std::max<DWORD>(out_info.cbSize, 1024u * 1024u);
                    if (FAILED(MFCreateMemoryBuffer(sz, &mb)) || mb == nullptr)
                    {
                        alloc_sample->Release();
                        return DrainResult::Error;
                    }
                    (void)alloc_sample->AddBuffer(mb);
                    mb->Release();
                    odb.pSample = alloc_sample;
                }

                DWORD status = 0;
                const HRESULT hr = mft->ProcessOutput(0, 1, &odb, &status);
                if (odb.pEvents != nullptr)
                    odb.pEvents->Release();

                if (SUCCEEDED(hr) && odb.pSample != nullptr)
                    emit_output_sample(odb.pSample);

                if (odb.pSample != nullptr)
                    odb.pSample->Release();
                else if (alloc_sample != nullptr)
                    alloc_sample->Release();

                if (SUCCEEDED(hr))
                    return DrainResult::Emitted;

                if (hr == MF_E_TRANSFORM_STREAM_CHANGE)
                {
                    // Intel QSV 等硬件 MFT 首帧常返回 STREAM_CHANGE 要求重协商输出媒体类型
                    // （补齐 SPS/PPS 与实际 stride）。Async MFT 每次 METransformHaveOutput 只允许
                    // 调一次 ProcessOutput，重协商后回到事件循环等待下一事件即可。
                    if (!renegotiate_output_type())
                        return DrainResult::Error;
                    if (async_mft)
                        return DrainResult::StreamChanged;
                    continue;
                }

                if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
                    return DrainResult::NeedMoreInput;

                last_err = hr_str("ProcessOutput", hr);
                return DrainResult::Error;
            }
            return DrainResult::NeedMoreInput;
        }

        [[nodiscard]] auto make_input_sample(ID3D11Texture2D *nv12_tex, DxgiCapture &capture,
                                             std::int64_t pts_100ns) -> IMFSample *
        {
            IMFSample *sample = nullptr;
            if (FAILED(MFCreateSample(&sample)) || sample == nullptr)
                return nullptr;

            IMFMediaBuffer *buf = nullptr;
            if (d3d_zero_copy && nv12_tex != nullptr)
            {
                if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_tex, 0, FALSE,
                                                     &buf)))
                {
                    sample->Release();
                    return nullptr;
                }
                IMF2DBuffer *b2d = nullptr;
                if (SUCCEEDED(
                        buf->QueryInterface(__uuidof(IMF2DBuffer), reinterpret_cast<void **>(&b2d)))
                    && b2d != nullptr)
                {
                    DWORD len = 0;
                    if (SUCCEEDED(b2d->GetContiguousLength(&len)))
                        (void)buf->SetCurrentLength(len);
                    b2d->Release();
                }
            }
            else
            {
                const std::size_t nv12_bytes = static_cast<std::size_t>(cfg.width)
                                             * static_cast<std::size_t>(cfg.height) * 3 / 2;
                if (cpu_nv12_buf.size() < nv12_bytes)
                    cpu_nv12_buf.resize(nv12_bytes);
                if (!capture.copy_nv12_to_cpu(nv12_tex, cpu_nv12_buf.data(), cpu_nv12_buf.size()))
                {
                    sample->Release();
                    return nullptr;
                }
                if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(nv12_bytes), &buf))
                    || buf == nullptr)
                {
                    sample->Release();
                    return nullptr;
                }
                BYTE *dst = nullptr;
                DWORD max_l = 0;
                if (SUCCEEDED(buf->Lock(&dst, &max_l, nullptr)) && dst != nullptr
                    && max_l >= nv12_bytes)
                {
                    std::memcpy(dst, cpu_nv12_buf.data(), nv12_bytes);
                    (void)buf->Unlock();
                    (void)buf->SetCurrentLength(static_cast<DWORD>(nv12_bytes));
                }
                else
                {
                    buf->Release();
                    sample->Release();
                    return nullptr;
                }
            }

            (void)sample->AddBuffer(buf);
            buf->Release();
            // 使用单调平滑的合成 PTS（每帧严格递增 1/fps），避免静态画面长时间无帧后
            // PTS 突跳 2 秒导致 NVENC/QSV 码率控制 VBV 失常并把背景压糊。
            (void)pts_100ns;
            const std::int64_t dur_100ns = 10'000'000LL / std::max(1, cfg.fps);
            (void)sample->SetSampleTime(next_pts_100ns);
            (void)sample->SetSampleDuration(dur_100ns);
            next_pts_100ns += dur_100ns;
            return sample;
        }

        [[nodiscard]] auto poll_next_event(const std::atomic<bool> *cancel, int timeout_ms,
                                           MediaEventType &out_type) -> bool
        {
            if (event_pump != nullptr)
                return event_pump->pop(cancel, timeout_ms, out_type);

            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            for (;;)
            {
                if (cancel != nullptr && cancel->load(std::memory_order_acquire))
                    return false;
                IMFMediaEvent *ev = nullptr;
                const HRESULT ehr = ev_gen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
                if (SUCCEEDED(ehr) && ev != nullptr)
                {
                    out_type = MEUnknown;
                    (void)ev->GetType(&out_type);
                    ev->Release();
                    return true;
                }
                if (ehr != MF_E_NO_EVENTS_AVAILABLE)
                    return false;
                if (std::chrono::steady_clock::now() >= deadline)
                    return false;
                std::this_thread::yield();
            }
        }

        [[nodiscard]] auto encode_one(ID3D11Texture2D *nv12_tex, DxgiCapture &capture,
                                      std::int64_t pts_100ns, const std::atomic<bool> *cancel)
            -> bool
        {
            if (mft == nullptr)
            {
                last_err = "mft 未初始化";
                return false;
            }
            last_err.clear();

            // 所有 CodecAPI 参数热更（码率与强制关键帧）严格串行在编码线程、ProcessInput 前应用，
            // 彻底杜绝 stats_thread 跨线程并发调用 Intel HEVC MFT ICodecAPI::SetValue 导致编码器卡死超时！
            bool rate_changed = false;
            if (const int new_kbps = pending_bitrate_kbps.exchange(0, std::memory_order_acq_rel);
                new_kbps > 0)
            {
                live_kbps = new_kbps;
                rate_changed = true;
            }
            if (codec_api != nullptr && live_kbps > 0)
            {
                const bool boost = motion_boost.load(std::memory_order_acquire);
                if (boost != applied_boost || rate_changed)
                {
                    set_codec_ui4(codec_api, CODECAPI_AVEncCommonMeanBitRate,
                                  static_cast<std::uint32_t>(live_kbps) * 1000u);
                    set_codec_ui4(codec_api, CODECAPI_AVEncCommonMaxBitRate,
                                  static_cast<std::uint32_t>(live_kbps) * (boost ? 1900u : 1300u));
                    set_codec_ui4(codec_api, CODECAPI_AVEncCommonBufferSize,
                                  static_cast<std::uint32_t>(live_kbps) * (boost ? 64u : 48u));
                    applied_boost = boost;
                }
            }
            if (force_kf.exchange(false, std::memory_order_acq_rel))
                set_codec_ui4(codec_api, CODECAPI_AVEncVideoForceKeyFrame, 1u);

            IMFSample *in_sample = make_input_sample(nv12_tex, capture, pts_100ns);
            if (in_sample == nullptr)
            {
                last_err = "make_input_sample 失败";
                return false;
            }

            if (async_mft && ev_gen != nullptr)
            {
                // 异步硬件 MFT（NVENC/QSV/AMF）：按 METransformNeedInput /
                // METransformHaveOutput 事件驱动，配合非阻塞轮询与超时/取消检查，
                // 绝不发生无限 GetEvent(0) 死锁导致会话卡死与 BUSY 无法释放。
                bool fed = false;
                if (pending_need_input > 0)
                {
                    --pending_need_input;
                    const HRESULT phr = mft->ProcessInput(in_stream_id, in_sample, 0);
                    if (FAILED(phr))
                    {
                        last_err = hr_str("ProcessInput(pending)", phr);
                        in_sample->Release();
                        return false;
                    }
                    fed = true;
                }

                bool got_out = false;
                while (!got_out)
                {
                    MediaEventType mt = MEUnknown;
                    if (!poll_next_event(cancel, 1500, mt))
                    {
                        last_err = std::format("poll_next_event 超时/取消 (fed={}, pending={})",
                                               fed ? 1 : 0, pending_need_input);
                        in_sample->Release();
                        return false;
                    }

                    if (mt == METransformNeedInput)
                    {
                        if (!fed)
                        {
                            const HRESULT phr = mft->ProcessInput(in_stream_id, in_sample, 0);
                            fed = true;
                            if (FAILED(phr))
                            {
                                last_err = hr_str("ProcessInput", phr);
                                in_sample->Release();
                                return false;
                            }
                        }
                        else
                        {
                            // 驱动需要多一帧预热（或 VBV 跳过本帧）才产出输出：记下 NeedInput 额度，
                            // 下一帧直接 ProcessInput，绝不阻塞死等。
                            ++pending_need_input;
                            break;
                        }
                    }
                    else if (mt == METransformHaveOutput)
                    {
                        const auto dr = drain_one_output();
                        if (dr == DrainResult::Error)
                        {
                            in_sample->Release();
                            return false;
                        }
                        if (dr == DrainResult::Emitted && fed)
                            got_out = true;
                    }
                    else if (mt == MEError)
                    {
                        last_err = "MFT 上报 MEError";
                        in_sample->Release();
                        return false;
                    }
                }
                in_sample->Release();
                return true;
            }

            // 同步 MFT（系统软编回退）
            const HRESULT phr = mft->ProcessInput(in_stream_id, in_sample, 0);
            in_sample->Release();
            if (FAILED(phr) && phr != MF_E_NOTACCEPTING)
            {
                last_err = hr_str("Sync ProcessInput", phr);
                return false;
            }
            while (drain_one_output() == DrainResult::Emitted)
            {
            }
            return true;
        }
    };

    MfEncoder::MfEncoder() = default;
    MfEncoder::~MfEncoder() = default;

    auto MfEncoder::init(const Config &cfg, ID3D11Device *d3d_device, OnEncodedFrame on_frame)
        -> Status
    {
        auto impl = std::make_unique<Impl>();
        impl->cfg = cfg;
        impl->on_frame = std::move(on_frame);
        impl->hevc = (cfg.codec == proto::CodecPref::H265);

        const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr))
            return pse::err(io_error(hr_str("MFStartup", hr)));
        impl->mf_started = true;

        const GUID subtype = impl->hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;

        // 1) 优先硬件 MFT（NVENC / QSV / AMF）+ D3D11 零拷贝
        if (auto st = impl->try_activate_mft(subtype, true, d3d_device); st.is_ok())
        {
            impl_ = std::move(impl);
            return pse::ok();
        }

        // 2) 若请求 HEVC 但无硬件 HEVC 编码器，自动回落到硬件 H.264
        if (impl->hevc)
        {
            impl->hevc = false;
            if (auto st = impl->try_activate_mft(MFVideoFormat_H264, true, d3d_device); st.is_ok())
            {
                impl_ = std::move(impl);
                return pse::ok();
            }
        }

        // 3) 最终兜底：系统内置同步 H.264 软件编码器
        if (auto st = impl->try_activate_mft(MFVideoFormat_H264, false, nullptr); st.is_ok())
        {
            impl_ = std::move(impl);
            return pse::ok();
        }
        else
        {
            return st;
        }
    }

    void MfEncoder::shutdown() noexcept
    {
        if (impl_)
            impl_->shutdown();
        impl_.reset();
    }

    auto MfEncoder::encode_frame(ID3D11Texture2D *nv12_tex, DxgiCapture &capture,
                                 std::int64_t pts_100ns, const std::atomic<bool> *cancel) -> bool
    {
        return impl_ != nullptr && impl_->encode_one(nv12_tex, capture, pts_100ns, cancel);
    }

    auto MfEncoder::set_bitrate_kbps(int kbps) -> bool
    {
        if (!impl_ || kbps <= 0 || kbps > 200000)
            return false;
        // 延迟到编码线程 ProcessInput 前安全生效，绝不跨线程调用 Intel HEVC MFT ICodecAPI
        impl_->pending_bitrate_kbps.store(kbps, std::memory_order_release);
        return true;
    }

    void MfEncoder::request_keyframe() noexcept
    {
        if (impl_)
            impl_->force_kf.store(true, std::memory_order_release);
    }

    void MfEncoder::set_motion_boost(bool on) noexcept
    {
        if (impl_)
            impl_->motion_boost.store(on, std::memory_order_release);
    }

    auto MfEncoder::encoder_name() const -> std::string
    {
        return impl_ ? impl_->name : std::string{};
    }

    auto MfEncoder::is_hardware() const noexcept -> bool
    {
        return impl_ != nullptr && impl_->hardware;
    }

    auto MfEncoder::is_hevc() const noexcept -> bool
    {
        return impl_ != nullptr && impl_->hevc;
    }

    auto MfEncoder::last_error() const -> std::string
    {
        return impl_ ? impl_->last_err : std::string{};
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
