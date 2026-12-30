#ifdef _WIN32

#include "platform/win32/win32_capture.hh"

#include <d3d10.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace tethrlink::win32
{
    namespace
    {
        template<typename T> void safe_release(T *&ptr) noexcept
        {
            if (ptr != nullptr)
            {
                ptr->Release();
                ptr = nullptr;
            }
        }

        /** 计算等比居中黑边目标矩形（与 Linux videoscale add-borders=true 一致）。 */
        [[nodiscard]] auto compute_letterbox_rect(int src_w, int src_h, int dst_w, int dst_h)
            -> RECT
        {
            if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
                return RECT{0, 0, dst_w, dst_h};
            const double scale = std::min(static_cast<double>(dst_w) / static_cast<double>(src_w),
                                          static_cast<double>(dst_h) / static_cast<double>(src_h));
            const int w = std::max(2, static_cast<int>(std::lround(src_w * scale)) & ~1);
            const int h = std::max(2, static_cast<int>(std::lround(src_h * scale)) & ~1);
            const int x = (dst_w - w) / 2;
            const int y = (dst_h - h) / 2;
            return RECT{x, y, x + w, y + h};
        }

        [[nodiscard]] auto hr_msg(const char *what, HRESULT hr) -> std::string
        {
            return std::format("{} 失败 (HRESULT=0x{:08x})", what, static_cast<std::uint32_t>(hr));
        }

    }  // namespace

    DxgiCapture::~DxgiCapture()
    {
        shutdown();
    }

    auto DxgiCapture::list_monitors() -> std::vector<MonitorGeometry>
    {
        std::vector<MonitorGeometry> result;
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(
                CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
        {
            return result;
        }
        for (UINT ai = 0;; ++ai)
        {
            IDXGIAdapter1 *adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;
            for (UINT oi = 0;; ++oi)
            {
                IDXGIOutput *output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop)
                {
                    MonitorGeometry g{};
                    g.left = desc.DesktopCoordinates.left;
                    g.top = desc.DesktopCoordinates.top;
                    g.width = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                    g.height = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                    DEVMODEW dm{};
                    dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm)
                        && dm.dmDisplayFrequency >= 15)
                    {
                        g.refresh_hz = static_cast<int>(dm.dmDisplayFrequency);
                    }
                    char narrow[64]{};
                    (void)WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, narrow,
                                              static_cast<int>(sizeof(narrow)), nullptr, nullptr);
                    g.name = narrow;
                    result.push_back(std::move(g));
                }
                output->Release();
            }
            adapter->Release();
        }
        factory->Release();
        return result;
    }

    auto DxgiCapture::find_monitor_index_by_name(std::string_view device_name) -> int
    {
        if (device_name.empty())
            return -1;
        const auto mons = list_monitors();
        for (std::size_t i = 0; i < mons.size(); ++i)
        {
            if (mons[i].name == device_name)
                return static_cast<int>(i);
        }
        return -1;
    }

    auto DxgiCapture::detect_primary_monitor(int monitor_index) -> MonitorGeometry
    {
        MonitorGeometry g{};
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(
                CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
        {
            g.width = GetSystemMetrics(SM_CXSCREEN);
            g.height = GetSystemMetrics(SM_CYSCREEN);
            return g;
        }

        int seen = 0;
        for (UINT ai = 0;; ++ai)
        {
            IDXGIAdapter1 *adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;
            for (UINT oi = 0;; ++oi)
            {
                IDXGIOutput *output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop)
                {
                    if (seen == monitor_index)
                    {
                        g.left = desc.DesktopCoordinates.left;
                        g.top = desc.DesktopCoordinates.top;
                        g.width = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                        g.height = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                        DEVMODEW dm{};
                        dm.dmSize = sizeof(dm);
                        if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm)
                            && dm.dmDisplayFrequency >= 15)
                        {
                            g.refresh_hz = static_cast<int>(dm.dmDisplayFrequency);
                        }
                        char narrow[64]{};
                        (void)WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, narrow,
                                                  static_cast<int>(sizeof(narrow)), nullptr,
                                                  nullptr);
                        g.name = narrow;
                        output->Release();
                        adapter->Release();
                        factory->Release();
                        return g;
                    }
                    ++seen;
                }
                output->Release();
            }
            adapter->Release();
        }
        factory->Release();
        g.width = std::max(1, GetSystemMetrics(SM_CXSCREEN));
        g.height = std::max(1, GetSystemMetrics(SM_CYSCREEN));
        return g;
    }

    auto DxgiCapture::init(int out_width, int out_height, int monitor_index) -> Status
    {
        shutdown();
        monitor_index_ = monitor_index;
        out_w_ = (out_width > 0 ? out_width : 1920) & ~1;
        out_h_ = (out_height > 0 ? out_height : 1080) & ~1;

        QueryPerformanceFrequency(&qpc_freq_);
        QueryPerformanceCounter(&qpc_start_);

        IDXGIFactory1 *factory = nullptr;
        HRESULT hr =
            CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory));
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("CreateDXGIFactory1", hr)));

        IDXGIAdapter1 *chosen_adapter = nullptr;
        IDXGIOutput *chosen_output = nullptr;
        int seen = 0;

        for (UINT ai = 0; chosen_output == nullptr; ++ai)
        {
            IDXGIAdapter1 *adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;
            for (UINT oi = 0;; ++oi)
            {
                IDXGIOutput *output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop)
                {
                    if (seen == monitor_index_)
                    {
                        monitor_.left = desc.DesktopCoordinates.left;
                        monitor_.top = desc.DesktopCoordinates.top;
                        monitor_.width =
                            desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                        monitor_.height =
                            desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                        DEVMODEW dm{};
                        dm.dmSize = sizeof(dm);
                        if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm)
                            && dm.dmDisplayFrequency >= 15)
                        {
                            monitor_.refresh_hz = static_cast<int>(dm.dmDisplayFrequency);
                        }
                        chosen_adapter = adapter;
                        chosen_output = output;
                        break;
                    }
                    ++seen;
                }
                output->Release();
            }
            if (chosen_output == nullptr)
                adapter->Release();
        }
        factory->Release();

        if (chosen_output == nullptr || chosen_adapter == nullptr)
            return pse::err(io_error("未找到可用的已连接显示器输出 (DXGI)"));

        hr = chosen_output->QueryInterface(__uuidof(IDXGIOutput1),
                                           reinterpret_cast<void **>(&output1_));
        chosen_output->Release();
        if (FAILED(hr))
        {
            chosen_adapter->Release();
            return pse::err(io_error(hr_msg("QueryInterface(IDXGIOutput1)", hr)));
        }

        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
        };
        D3D_FEATURE_LEVEL got_level = D3D_FEATURE_LEVEL_11_0;
        // 优先带 D3D11_CREATE_DEVICE_VIDEO_SUPPORT（实体 GPU 零拷贝 VideoProcessor + 硬件编码）；
        // 虚拟机 Microsoft Basic Display Adapter 不支持该标志时自动回落纯 BGRA 设备。
        hr = D3D11CreateDevice(chosen_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                               &device_, &got_level, &context_);
        bool has_video_support = SUCCEEDED(hr);
        if (FAILED(hr))
        {
            hr = D3D11CreateDevice(chosen_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &device_, &got_level, &context_);
        }
        chosen_adapter->Release();
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("D3D11CreateDevice", hr)));

        // 开启设备多线程保护（与 Media Foundation IMFDXGIDeviceManager 共享设备必备）
        ID3D10Multithread *mt = nullptr;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread),
                                              reinterpret_cast<void **>(&mt))))
        {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }

        // 将 GPU 渲染管线最大帧延迟压到 1 帧（Sunshine 同款）
        IDXGIDevice1 *dxgi_dev1 = nullptr;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice1),
                                              reinterpret_cast<void **>(&dxgi_dev1))))
        {
            (void)dxgi_dev1->SetMaximumFrameLatency(1);
            dxgi_dev1->Release();
        }

        if (auto st = create_duplication(); !st.is_ok())
        {
            shutdown();
            return st;
        }
        if (has_video_support)
        {
            if (!create_video_processor().is_ok())
            {
                // VideoProcessor 不可用时清理半成品并平滑退回 CPU BGRA→NV12
                for (std::size_t i = 0; i < kPoolSize; ++i)
                {
                    safe_release(nv12_views_[i]);
                    safe_release(nv12_pool_[i]);
                }
                safe_release(vp_);
                safe_release(vp_enum_);
                safe_release(video_ctx_);
                safe_release(video_dev_);
            }
        }
        return pse::ok();
    }

    auto DxgiCapture::create_duplication() -> Status
    {
        release_duplication();
        if (output1_ == nullptr || device_ == nullptr)
            return pse::err(io_error("DXGI 输出或设备未初始化"));

        const HRESULT hr = output1_->DuplicateOutput(device_, &dupl_);
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("IDXGIOutput1::DuplicateOutput", hr)));
        return pse::ok();
    }

    auto DxgiCapture::create_video_processor() -> Status
    {
        HRESULT hr = device_->QueryInterface(__uuidof(ID3D11VideoDevice),
                                             reinterpret_cast<void **>(&video_dev_));
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("QueryInterface(ID3D11VideoDevice)", hr)));

        hr = context_->QueryInterface(__uuidof(ID3D11VideoContext),
                                      reinterpret_cast<void **>(&video_ctx_));
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("QueryInterface(ID3D11VideoContext)", hr)));

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = static_cast<UINT>(std::max(1, monitor_.width));
        desc.InputHeight = static_cast<UINT>(std::max(1, monitor_.height));
        desc.OutputWidth = static_cast<UINT>(out_w_);
        desc.OutputHeight = static_cast<UINT>(out_h_);
        // PLAYBACK_NORMAL 兼顾清晰色度滤波与 2.8K@60fps 核显低延迟（避免 OPTIMAL_QUALITY 在核显上抢占 EU 导致掉帧）
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        hr = video_dev_->CreateVideoProcessorEnumerator(&desc, &vp_enum_);
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("CreateVideoProcessorEnumerator", hr)));

        hr = video_dev_->CreateVideoProcessor(vp_enum_, 0, &vp_);
        if (FAILED(hr))
            return pse::err(io_error(hr_msg("CreateVideoProcessor", hr)));

        // 关闭驱动自动后处理（去噪/锐化/反交错），防止增加隐藏帧延迟与文字发糊
        video_ctx_->VideoProcessorSetStreamAutoProcessingMode(vp_, 0, FALSE);

        // 色彩空间：输入 Full-Range sRGB/BGRA → 输出 BT.709 NV12
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.RGB_Range = 0;  // Full range [0, 255]
        in_cs.YCbCr_Matrix = 1;
        video_ctx_->VideoProcessorSetStreamColorSpace(vp_, 0, &in_cs);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.YCbCr_Matrix = 1;   // BT.709
        out_cs.Nominal_Range = 1;  // 16-235 (standard video range, matches HW H.264/HEVC decoders)
        video_ctx_->VideoProcessorSetOutputColorSpace(vp_, &out_cs);

        D3D11_VIDEO_COLOR black{};
        black.RGBA = {0.0F, 0.0F, 0.0F, 1.0F};
        video_ctx_->VideoProcessorSetOutputBackgroundColor(vp_, FALSE, &black);

        const RECT src_rect{0, 0, monitor_.width, monitor_.height};
        const RECT dst_rect =
            compute_letterbox_rect(monitor_.width, monitor_.height, out_w_, out_h_);
        video_ctx_->VideoProcessorSetStreamSourceRect(vp_, 0, TRUE, &src_rect);
        video_ctx_->VideoProcessorSetStreamDestRect(vp_, 0, TRUE, &dst_rect);
        video_ctx_->VideoProcessorSetOutputTargetRect(vp_, TRUE, &dst_rect);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(out_w_);
        td.Height = static_cast<UINT>(out_h_);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        for (std::size_t i = 0; i < kPoolSize; ++i)
        {
            hr = device_->CreateTexture2D(&td, nullptr, &nv12_pool_[i]);
            if (FAILED(hr))
                return pse::err(io_error(hr_msg("CreateTexture2D(NV12)", hr)));

            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;
            hr = video_dev_->CreateVideoProcessorOutputView(nv12_pool_[i], vp_enum_, &ovd,
                                                            &nv12_views_[i]);
            if (FAILED(hr))
                return pse::err(io_error(hr_msg("CreateVideoProcessorOutputView", hr)));
        }

        return pse::ok();
    }

    void DxgiCapture::release_duplication() noexcept
    {
        safe_release(dupl_);
    }

    void DxgiCapture::shutdown() noexcept
    {
        release_duplication();
        safe_release(staging_nv12_);
        safe_release(staging_bgra_);
        staging_bgra_w_ = 0;
        staging_bgra_h_ = 0;
        has_cpu_bgra_frame_ = false;
        last_nv12_ = nullptr;
        has_last_frame_ = false;
        for (std::size_t i = 0; i < kPoolSize; ++i)
        {
            safe_release(nv12_views_[i]);
            safe_release(nv12_pool_[i]);
        }
        safe_release(vp_);
        safe_release(vp_enum_);
        safe_release(video_ctx_);
        safe_release(video_dev_);
        safe_release(output1_);
        safe_release(context_);
        safe_release(device_);
    }

    auto DxgiCapture::acquire_nv12(UINT timeout_ms, ID3D11Texture2D **out_nv12,
                                   std::int64_t &out_pts_100ns) -> AcquireStatus
    {
        if (out_nv12 == nullptr)
            return AcquireStatus::Error;
        *out_nv12 = nullptr;

        if (dupl_ == nullptr)
        {
            if (!create_duplication().is_ok())
                return AcquireStatus::AccessLost;
        }

        DXGI_OUTDUPL_FRAME_INFO frame_info{};
        IDXGIResource *desktop_res = nullptr;
        const HRESULT hr = dupl_->AcquireNextFrame(timeout_ms, &frame_info, &desktop_res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            return AcquireStatus::Timeout;
        if (hr == DXGI_ERROR_ACCESS_LOST)
        {
            release_duplication();
            return AcquireStatus::AccessLost;
        }
        if (FAILED(hr))
            return AcquireStatus::Error;

        // 纯鼠标指针位置/形状更新（桌面像素无变化，DXGI 表面本身也不含硬件光标）：
        // 直接跳过，避免触摸/移动鼠标时按 125~1000Hz 触发无意义全屏重编导致拥塞卡顿。
        if (frame_info.LastPresentTime.QuadPart == 0 && frame_info.AccumulatedFrames == 0)
        {
            if (desktop_res != nullptr)
                desktop_res->Release();
            (void)dupl_->ReleaseFrame();
            return AcquireStatus::Timeout;
        }

        ID3D11Texture2D *src_tex = nullptr;
        const HRESULT qhr = desktop_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                        reinterpret_cast<void **>(&src_tex));
        desktop_res->Release();
        if (FAILED(qhr) || src_tex == nullptr)
        {
            (void)dupl_->ReleaseFrame();
            return AcquireStatus::Error;
        }

        if (vp_ == nullptr)
        {
            // 基础显卡/VM 回退路径：直接拷到 BGRA staging 纹理，随后在 CPU 侧转 BT.709 NV12
            D3D11_TEXTURE2D_DESC sd{};
            src_tex->GetDesc(&sd);
            if (staging_bgra_ == nullptr || staging_bgra_w_ != sd.Width
                || staging_bgra_h_ != sd.Height)
            {
                safe_release(staging_bgra_);
                D3D11_TEXTURE2D_DESC td{};
                td.Width = sd.Width;
                td.Height = sd.Height;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = sd.Format;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_STAGING;
                td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging_bgra_)))
                {
                    src_tex->Release();
                    (void)dupl_->ReleaseFrame();
                    return AcquireStatus::Error;
                }
                staging_bgra_w_ = sd.Width;
                staging_bgra_h_ = sd.Height;
            }
            context_->CopyResource(staging_bgra_, src_tex);
            src_tex->Release();
            (void)dupl_->ReleaseFrame();
            has_cpu_bgra_frame_ = true;
            last_nv12_ = nullptr;
            has_last_frame_ = true;

            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const std::int64_t ticks = now.QuadPart - qpc_start_.QuadPart;
            out_pts_100ns = (ticks * 10'000'000LL) / std::max<LONGLONG>(1, qpc_freq_.QuadPart);
            *out_nv12 = nullptr;
            return AcquireStatus::FrameReady;
        }

        // GPU 零拷贝路径：ID3D11VideoProcessor 单 Pass 完成 BGRA→NV12 + 等比缩放
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;

        ID3D11VideoProcessorInputView *in_view = nullptr;
        const HRESULT ivhr =
            video_dev_->CreateVideoProcessorInputView(src_tex, vp_enum_, &ivd, &in_view);
        if (FAILED(ivhr) || in_view == nullptr)
        {
            src_tex->Release();
            (void)dupl_->ReleaseFrame();
            return AcquireStatus::Error;
        }

        const std::size_t slot = pool_idx_;
        pool_idx_ = (pool_idx_ + 1) % kPoolSize;

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view;

        const HRESULT bhr = video_ctx_->VideoProcessorBlt(vp_, nv12_views_[slot], 0, 1, &stream);
        in_view->Release();
        src_tex->Release();
        (void)dupl_->ReleaseFrame();

        if (FAILED(bhr))
            return AcquireStatus::Error;

        // 刷出 GPU 命令队列，保证 VideoProcessorBlt 写入在 QSV/NVENC 异步 MFX 读纹理前提交，
        // 消除偶发单帧几毫秒浅花屏/闪烁。
        context_->Flush();

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const std::int64_t ticks = now.QuadPart - qpc_start_.QuadPart;
        out_pts_100ns = (ticks * 10'000'000LL) / std::max<LONGLONG>(1, qpc_freq_.QuadPart);
        *out_nv12 = nv12_pool_[slot];
        last_nv12_ = nv12_pool_[slot];
        has_last_frame_ = true;
        return AcquireStatus::FrameReady;
    }

    auto DxgiCapture::clone_last_nv12() noexcept -> ID3D11Texture2D *
    {
        if (!has_last_frame_)
            return nullptr;
        if (vp_ == nullptr || last_nv12_ == nullptr || context_ == nullptr)
            return nullptr;
        const std::size_t slot = pool_idx_;
        pool_idx_ = (pool_idx_ + 1) % kPoolSize;
        if (nv12_pool_[slot] == nullptr)
            return last_nv12_;
        if (nv12_pool_[slot] != last_nv12_)
        {
            context_->CopyResource(nv12_pool_[slot], last_nv12_);
            context_->Flush();
        }
        last_nv12_ = nv12_pool_[slot];
        return last_nv12_;
    }

    auto DxgiCapture::copy_nv12_to_cpu(ID3D11Texture2D *nv12_tex, std::uint8_t *dst,
                                       std::size_t dst_cap) -> bool
    {
        const std::size_t y_size =
            static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_);
        const std::size_t uv_size = y_size / 2;
        if (dst == nullptr || dst_cap < y_size + uv_size)
            return false;

        if (nv12_tex == nullptr)
        {
            if (!has_cpu_bgra_frame_ || staging_bgra_ == nullptr)
                return false;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context_->Map(staging_bgra_, 0, D3D11_MAP_READ, 0, &mapped)))
                return false;

            const auto *src = static_cast<const std::uint8_t *>(mapped.pData);
            const UINT pitch = mapped.RowPitch;
            const int sw = static_cast<int>(staging_bgra_w_);
            const int sh = static_cast<int>(staging_bgra_h_);
            std::uint8_t *y_plane = dst;
            std::uint8_t *uv_plane = dst + y_size;

            // 快速 BT.709 定点 BGRA → NV12（支持源/目标尺寸一致或等比缩放）
            for (int y = 0; y < out_h_; ++y)
            {
                const int sy = (sh == out_h_) ? y : (y * sh / out_h_);
                const std::uint8_t *row = src + static_cast<std::size_t>(sy) * pitch;
                std::uint8_t *ydst =
                    y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(out_w_);
                for (int x = 0; x < out_w_; ++x)
                {
                    const int sx = (sw == out_w_) ? x : (x * sw / out_w_);
                    const std::uint8_t *px = row + static_cast<std::size_t>(sx) * 4;
                    const int b = px[0];
                    const int g = px[1];
                    const int r = px[2];
                    ydst[x] =
                        static_cast<std::uint8_t>(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
                }
                if ((y & 1) == 0)
                {
                    std::uint8_t *uvdst =
                        uv_plane
                        + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(out_w_);
                    for (int x = 0; x < out_w_; x += 2)
                    {
                        const int sx = (sw == out_w_) ? x : (x * sw / out_w_);
                        const std::uint8_t *px = row + static_cast<std::size_t>(sx) * 4;
                        const int b = px[0];
                        const int g = px[1];
                        const int r = px[2];
                        uvdst[x] = static_cast<std::uint8_t>(
                            ((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
                        uvdst[x + 1] = static_cast<std::uint8_t>(
                            ((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
                    }
                }
            }
            context_->Unmap(staging_bgra_, 0);
            return true;
        }

        if (staging_nv12_ == nullptr)
        {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(out_w_);
            td.Height = static_cast<UINT>(out_h_);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &staging_nv12_)))
                return false;
        }

        context_->CopyResource(staging_nv12_, nv12_tex);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(staging_nv12_, 0, D3D11_MAP_READ, 0, &mapped)))
            return false;

        const auto *src = static_cast<const std::uint8_t *>(mapped.pData);
        const UINT pitch = mapped.RowPitch;
        for (int row = 0; row < out_h_; ++row)
        {
            std::memcpy(dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(out_w_),
                        src + static_cast<std::size_t>(row) * pitch,
                        static_cast<std::size_t>(out_w_));
        }
        const std::uint8_t *uv_src = src + static_cast<std::size_t>(out_h_) * pitch;
        std::uint8_t *uv_dst = dst + y_size;
        for (int row = 0; row < out_h_ / 2; ++row)
        {
            std::memcpy(uv_dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(out_w_),
                        uv_src + static_cast<std::size_t>(row) * pitch,
                        static_cast<std::size_t>(out_w_));
        }
        context_->Unmap(staging_nv12_, 0);
        return true;
    }

}  // namespace tethrlink::win32

#endif  // _WIN32
