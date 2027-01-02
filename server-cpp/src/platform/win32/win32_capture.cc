#ifdef _WIN32

#include "platform/win32/win32_capture.hh"

#include <d3d10.h>
#include <d3dcompiler.h>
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

        // 安全桌面 GDI 回退路径：CPU 侧 BGRA → BT.709 NV12（与 staging 回退路径同色域/量化）。
        void bgra_to_nv12_scaled(const std::uint8_t *src, int pitch, int sw, int sh,
                                 std::uint8_t *dst, int dw, int dh)
        {
            std::uint8_t *y_plane = dst;
            std::uint8_t *uv_plane =
                dst + static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh);
            for (int y = 0; y < dh; ++y)
            {
                const int sy = (sh == dh) ? y : (y * sh / dh);
                const std::uint8_t *row = src + static_cast<std::size_t>(sy) * pitch;
                std::uint8_t *ydst = y_plane + static_cast<std::size_t>(y) * dw;
                for (int x = 0; x < dw; ++x)
                {
                    const int sx = (sw == dw) ? x : (x * sw / dw);
                    const std::uint8_t *px = row + static_cast<std::size_t>(sx) * 4;
                    const int b = px[0];
                    const int g = px[1];
                    const int r = px[2];
                    ydst[x] =
                        static_cast<std::uint8_t>(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
                }
                if ((y & 1) == 0)
                {
                    std::uint8_t *uvdst = uv_plane + static_cast<std::size_t>(y / 2) * dw;
                    for (int x = 0; x < dw; x += 2)
                    {
                        const int sx = (sw == dw) ? x : (x * sw / dw);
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
        }

        // 光标合成用动态加载 D3DCompile（d3dcompiler_47.dll 为 Win10+ 系统自带，无需额外链接库）。
        using D3DCompileFn = HRESULT(WINAPI *)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                               ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                               ID3DBlob **, ID3DBlob **);

        // 全屏三角形（无顶点缓冲，SV_VertexID 生成覆盖整个 viewport 的四边形）。
        constexpr char kCursorVsSource[] = R"hlsl(
struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint vid : SV_VertexID)
{
    float2 c = float2((vid == 1 || vid == 3 || vid == 4) ? 1.0 : 0.0,
                      (vid == 2 || vid == 4 || vid == 5) ? 1.0 : 0.0);
    VSOut o;
    o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);
    o.uv = c;
    return o;
}
)hlsl";

        // 采样解码后的 BGRA 光标位图，配合 SRC_ALPHA / INV_SRC_ALPHA 混合叠加到桌面。
        constexpr char kCursorPsSource[] = R"hlsl(
Texture2D cursor_tex : register(t0);
SamplerState cursor_samp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return cursor_tex.Sample(cursor_samp, uv);
}
)hlsl";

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
            if (mons[i].name == device_name)
                return static_cast<int>(i);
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
            // 锁屏/登录界面（Winlogon 安全桌面）下 Desktop Duplication 可能被系统拒绝：
            // 回退 GDI BitBlt 采集，保证服务进程切到 Winlogon 桌面后仍能投屏。
            if (init_gdi_fallback())
            {
                attached_desktop_.assign(L"Default");
                secure_desktop_ = false;
                last_desktop_poll_ms_ = GetTickCount64();
                return pse::ok();
            }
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
        // 进程/采集线程由服务以 WinSta0\Default 启动：初始状态直接标记为 Default，
        // 避免首次 acquire 把 init() 已建好的 DXGI Duplication/GDI 资源无谓释放重建。
        attached_desktop_.assign(L"Default");
        secure_desktop_ = false;
        last_desktop_poll_ms_ = GetTickCount64();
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

    auto DxgiCapture::update_cursor_state(const DXGI_OUTDUPL_FRAME_INFO &frame_info) -> bool
    {
        bool shape_changed = false;
        if (frame_info.PointerShapeBufferSize > 0 && dupl_ != nullptr)
            shape_changed = fetch_pointer_shape(frame_info.PointerShapeBufferSize);

        bool changed = false;
        // PointerPosition 仅在 LastMouseUpdateTime 非零时有效；Position 是光标形状左上角坐标
        // （不是热区坐标），可以直接作为绘制原点。
        if (frame_info.LastMouseUpdateTime.QuadPart != 0)
        {
            const bool visible = frame_info.PointerPosition.Visible != FALSE;
            const int px = frame_info.PointerPosition.Position.x;
            const int py = frame_info.PointerPosition.Position.y;
            const bool old_visible = cursor_state_valid_ && cursor_visible_;
            const bool new_visible = cursor_state_valid_ && visible;
            const bool pos_same = cursor_x_ == px && cursor_y_ == py;
            // 只在“可见性变化”或“可见状态下位置变化”时认为画面有变化，
            // 避免不可见状态下的位置更新触发无意义重编。
            if (new_visible != old_visible || (new_visible && !pos_same))
                changed = true;
            cursor_visible_ = visible;
            cursor_x_ = px;
            cursor_y_ = py;
            cursor_state_valid_ = true;
        }
        if (shape_changed && cursor_state_valid_ && cursor_visible_)
            changed = true;
        return changed;
    }

    auto DxgiCapture::fetch_pointer_shape(UINT buffer_size) -> bool
    {
        if (dupl_ == nullptr || buffer_size == 0)
            return false;
        UINT need = buffer_size;
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            if (cursor_shape_buf_.size() < static_cast<std::size_t>(need))
                cursor_shape_buf_.resize(static_cast<std::size_t>(need));
            DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
            UINT actual = 0;
            const HRESULT hr =
                dupl_->GetFramePointerShape(static_cast<UINT>(cursor_shape_buf_.size()),
                                            cursor_shape_buf_.data(), &actual, &info);
            if (hr == DXGI_ERROR_MORE_DATA)
            {
                if (actual <= need)
                    break;
                need = actual;
                continue;
            }
            if (FAILED(hr))
            {
                cursor_shape_ready_ = false;
                return false;
            }
            if (!decode_pointer_shape(info, cursor_shape_buf_.data(), cursor_shape_buf_.size()))
            {
                cursor_shape_ready_ = false;
                return false;
            }
            cursor_shape_dirty_ = true;
            return true;
        }
        cursor_shape_ready_ = false;
        return false;
    }

    auto DxgiCapture::decode_pointer_shape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info,
                                           const std::uint8_t *data, std::size_t size) -> bool
    {
        if (data == nullptr || info.Width == 0 || info.Height == 0 || info.Width > 512
            || info.Height > 1024)
            return false;

        if (info.Type == static_cast<UINT>(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME))
        {
            // 单色光标：高度是掩码的两倍（上半 AND，下半 XOR），1bpp 按行对齐 Pitch。
            if (info.Height < 2 || (info.Height & 1u) != 0)
                return false;
            const UINT w = info.Width;
            const UINT h = info.Height / 2;
            const UINT pitch = info.Pitch != 0 ? info.Pitch : (w + 7) / 8;
            const std::size_t mask_bytes = static_cast<std::size_t>(pitch) * h;
            if (size < mask_bytes * 2)
                return false;
            std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4, 0);
            for (UINT y = 0; y < h; ++y)
            {
                const std::uint8_t *and_row = data + static_cast<std::size_t>(y) * pitch;
                const std::uint8_t *xor_row =
                    data + mask_bytes + static_cast<std::size_t>(y) * pitch;
                std::uint8_t *dst = out.data() + static_cast<std::size_t>(y) * w * 4;
                for (UINT x = 0; x < w; ++x)
                {
                    const UINT byte = x >> 3;
                    const UINT bit = 7u - (x & 7u);
                    const bool a = ((and_row[byte] >> bit) & 1u) != 0;  // 1=透出下方桌面
                    const bool v = ((xor_row[byte] >> bit) & 1u) != 0;
                    std::uint8_t *px = dst + static_cast<std::size_t>(x) * 4;
                    if (a && !v)
                    {
                        px[0] = 0;
                        px[1] = 0;
                        px[2] = 0;
                        px[3] = 0;  // 透明
                    }
                    else
                    {
                        // AND=0,XOR=0 黑色；AND=0,XOR=1 白色；
                        // AND=1,XOR=1 的“反色”无法用普通 alpha 还原，近似为白色。
                        const std::uint8_t c =
                            v ? static_cast<std::uint8_t>(255) : static_cast<std::uint8_t>(0);
                        px[0] = c;
                        px[1] = c;
                        px[2] = c;
                        px[3] = 255;
                    }
                }
            }
            cursor_bgra_ = std::move(out);
            cursor_shape_w_ = static_cast<int>(w);
            cursor_shape_h_ = static_cast<int>(h);
            cursor_shape_ready_ = true;
            return true;
        }

        // COLOR / MASKED_COLOR 均为 32bpp BGRA。
        const UINT w = info.Width;
        const UINT h = info.Height;
        const UINT pitch = info.Pitch != 0 ? info.Pitch : w * 4;
        if (pitch < w * 4 || size < static_cast<std::size_t>(pitch) * h)
            return false;
        std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4, 0);
        for (UINT y = 0; y < h; ++y)
        {
            std::memcpy(out.data() + static_cast<std::size_t>(y) * w * 4,
                        data + static_cast<std::size_t>(y) * pitch,
                        static_cast<std::size_t>(w) * 4);
        }
        if (info.Type == static_cast<UINT>(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR))
        {
            // 掩码色光标本来按 XOR 叠加，无法用 alpha 混合精确还原：
            // 全 0 像素视为透明，其余按原色不透明近似。
            for (std::size_t i = 0; i < out.size(); i += 4)
            {
                const bool zero =
                    out[i] == 0 && out[i + 1] == 0 && out[i + 2] == 0 && out[i + 3] == 0;
                out[i + 3] = zero ? static_cast<std::uint8_t>(0) : static_cast<std::uint8_t>(255);
            }
        }
        cursor_bgra_ = std::move(out);
        cursor_shape_w_ = static_cast<int>(w);
        cursor_shape_h_ = static_cast<int>(h);
        cursor_shape_ready_ = true;
        return true;
    }

    auto DxgiCapture::ensure_cursor_pipeline() -> bool
    {
        if (cursor_pipeline_ready_)
            return true;
        if (cursor_pipeline_failed_ || device_ == nullptr)
            return false;

        if (d3dcompiler_mod_ == nullptr)
        {
            d3dcompiler_mod_ = LoadLibraryW(L"d3dcompiler_47.dll");
            if (d3dcompiler_mod_ == nullptr)
                d3dcompiler_mod_ = LoadLibraryW(L"d3dcompiler_43.dll");
        }
        if (d3dcompiler_mod_ == nullptr)
        {
            cursor_pipeline_failed_ = true;
            return false;
        }
        const auto compile = reinterpret_cast<D3DCompileFn>(
            reinterpret_cast<void *>(GetProcAddress(d3dcompiler_mod_, "D3DCompile")));
        if (compile == nullptr)
        {
            cursor_pipeline_failed_ = true;
            return false;
        }

        auto compile_one = [&](const char *src, const char *target, ID3DBlob **out) -> bool {
            ID3DBlob *code = nullptr;
            ID3DBlob *errs = nullptr;
            const HRESULT hr = compile(src, std::strlen(src), "tethrlink_cursor", nullptr, nullptr,
                                       "main", target, 0, 0, &code, &errs);
            if (errs != nullptr)
                errs->Release();
            if (FAILED(hr) || code == nullptr)
            {
                if (code != nullptr)
                    code->Release();
                return false;
            }
            *out = code;
            return true;
        };

        ID3DBlob *vs_blob = nullptr;
        ID3DBlob *ps_blob = nullptr;
        if (!compile_one(kCursorVsSource, "vs_4_0", &vs_blob)
            || !compile_one(kCursorPsSource, "ps_4_0", &ps_blob))
        {
            safe_release(vs_blob);
            safe_release(ps_blob);
            cursor_pipeline_failed_ = true;
            return false;
        }
        const HRESULT vhr = device_->CreateVertexShader(
            vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cursor_vs_);
        const HRESULT phr = device_->CreatePixelShader(
            ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &cursor_ps_);
        vs_blob->Release();
        ps_blob->Release();

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        const HRESULT bhr = device_->CreateBlendState(&bd, &cursor_blend_);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = FALSE;
        rd.MultisampleEnable = FALSE;
        rd.AntialiasedLineEnable = FALSE;
        const HRESULT rhr = device_->CreateRasterizerState(&rd, &cursor_raster_);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        const HRESULT shr = device_->CreateSamplerState(&sd, &cursor_sampler_);

        if (FAILED(vhr) || FAILED(phr) || FAILED(bhr) || FAILED(rhr) || FAILED(shr)
            || cursor_vs_ == nullptr || cursor_ps_ == nullptr || cursor_blend_ == nullptr
            || cursor_raster_ == nullptr || cursor_sampler_ == nullptr)
        {
            cursor_pipeline_failed_ = true;
            return false;
        }
        cursor_pipeline_ready_ = true;
        return true;
    }

    auto DxgiCapture::ensure_composed_textures(UINT width, UINT height, DXGI_FORMAT format) -> bool
    {
        if (clean_bgra_ != nullptr && composed_bgra_ != nullptr && clean_w_ == width
            && clean_h_ == height && clean_fmt_ == format)
            return true;

        safe_release(composed_rtv_);
        safe_release(composed_bgra_);
        safe_release(clean_bgra_);
        clean_w_ = 0;
        clean_h_ = 0;
        clean_fmt_ = DXGI_FORMAT_UNKNOWN;
        clean_valid_ = false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &clean_bgra_))
            || FAILED(device_->CreateTexture2D(&td, nullptr, &composed_bgra_))
            || FAILED(device_->CreateRenderTargetView(composed_bgra_, nullptr, &composed_rtv_)))
        {
            safe_release(composed_rtv_);
            safe_release(composed_bgra_);
            safe_release(clean_bgra_);
            return false;
        }
        clean_w_ = width;
        clean_h_ = height;
        clean_fmt_ = format;
        return true;
    }

    auto DxgiCapture::upload_cursor_texture() -> bool
    {
        const int w = cursor_shape_w_;
        const int h = cursor_shape_h_;
        if (w <= 0 || h <= 0 || device_ == nullptr || context_ == nullptr
            || cursor_bgra_.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4)
            return false;

        if (cursor_tex_ == nullptr || cursor_tex_w_ != w || cursor_tex_h_ != h)
        {
            safe_release(cursor_srv_);
            safe_release(cursor_tex_);
            cursor_tex_w_ = 0;
            cursor_tex_h_ = 0;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DYNAMIC;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &cursor_tex_)))
                return false;
            if (FAILED(device_->CreateShaderResourceView(cursor_tex_, nullptr, &cursor_srv_)))
            {
                safe_release(cursor_tex_);
                return false;
            }
            cursor_tex_w_ = w;
            cursor_tex_h_ = h;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(cursor_tex_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        auto *dst = static_cast<std::uint8_t *>(mapped.pData);
        const std::size_t row_bytes = static_cast<std::size_t>(w) * 4;
        for (int y = 0; y < h; ++y)
        {
            std::memcpy(dst + static_cast<std::size_t>(y) * mapped.RowPitch,
                        cursor_bgra_.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes);
        }
        context_->Unmap(cursor_tex_, 0);
        cursor_shape_dirty_ = false;
        return true;
    }

    void DxgiCapture::draw_cursor_gpu()
    {
        if (!cursor_visible_ || !cursor_state_valid_ || !cursor_shape_ready_ || cursor_shape_w_ <= 0
            || cursor_shape_h_ <= 0 || composed_rtv_ == nullptr)
            return;
        if (!ensure_cursor_pipeline())
            return;
        if (cursor_shape_dirty_ || cursor_srv_ == nullptr || cursor_tex_w_ != cursor_shape_w_
            || cursor_tex_h_ != cursor_shape_h_)
        {
            if (!upload_cursor_texture())
                return;
        }
        if (cursor_srv_ == nullptr)
            return;

        // viewport 允许负坐标，光栅化阶段自动裁剪到渲染目标边界，UV 映射仍保持 1:1 对齐。
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = static_cast<FLOAT>(cursor_x_);
        vp.TopLeftY = static_cast<FLOAT>(cursor_y_);
        vp.Width = static_cast<FLOAT>(cursor_shape_w_);
        vp.Height = static_cast<FLOAT>(cursor_shape_h_);
        vp.MinDepth = 0.0F;
        vp.MaxDepth = 1.0F;

        ID3D11RenderTargetView *rtv = composed_rtv_;
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        context_->OMSetBlendState(cursor_blend_, nullptr, 0xFFFFFFFFu);
        context_->RSSetState(cursor_raster_);
        context_->RSSetViewports(1, &vp);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(cursor_vs_, nullptr, 0);
        context_->PSSetShader(cursor_ps_, nullptr, 0);
        ID3D11SamplerState *sampler = cursor_sampler_;
        context_->PSSetSamplers(0, 1, &sampler);
        ID3D11ShaderResourceView *srv = cursor_srv_;
        context_->PSSetShaderResources(0, 1, &srv);
        context_->Draw(6, 0);
        ID3D11ShaderResourceView *null_srv = nullptr;
        context_->PSSetShaderResources(0, 1, &null_srv);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }

    auto DxgiCapture::blit_gpu_to_nv12(ID3D11Texture2D *input_tex, ID3D11Texture2D **out_nv12,
                                       std::int64_t &out_pts_100ns) noexcept -> bool
    {
        if (video_dev_ == nullptr || video_ctx_ == nullptr || vp_ == nullptr || vp_enum_ == nullptr
            || input_tex == nullptr)
            return false;

        // GPU 零拷贝路径：ID3D11VideoProcessor 单 Pass 完成 BGRA→NV12 + 等比缩放
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;

        ID3D11VideoProcessorInputView *in_view = nullptr;
        const HRESULT ivhr =
            video_dev_->CreateVideoProcessorInputView(input_tex, vp_enum_, &ivd, &in_view);
        if (FAILED(ivhr) || in_view == nullptr)
            return false;

        const std::size_t slot = pool_idx_;
        pool_idx_ = (pool_idx_ + 1) % kPoolSize;

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view;

        const HRESULT bhr = video_ctx_->VideoProcessorBlt(vp_, nv12_views_[slot], 0, 1, &stream);
        in_view->Release();
        if (FAILED(bhr))
            return false;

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
        return true;
    }

    void DxgiCapture::shutdown() noexcept
    {
        shutdown_gdi();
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
        safe_release(composed_rtv_);
        safe_release(composed_bgra_);
        safe_release(clean_bgra_);
        clean_w_ = 0;
        clean_h_ = 0;
        clean_fmt_ = DXGI_FORMAT_UNKNOWN;
        clean_valid_ = false;
        safe_release(cursor_srv_);
        safe_release(cursor_tex_);
        cursor_tex_w_ = 0;
        cursor_tex_h_ = 0;
        safe_release(cursor_vs_);
        safe_release(cursor_ps_);
        safe_release(cursor_blend_);
        safe_release(cursor_raster_);
        safe_release(cursor_sampler_);
        cursor_pipeline_ready_ = false;
        cursor_pipeline_failed_ = false;
        if (d3dcompiler_mod_ != nullptr)
        {
            FreeLibrary(d3dcompiler_mod_);
            d3dcompiler_mod_ = nullptr;
        }
        cursor_shape_buf_.clear();
        cursor_bgra_.clear();
        cursor_shape_w_ = 0;
        cursor_shape_h_ = 0;
        cursor_shape_ready_ = false;
        cursor_shape_dirty_ = false;
        cursor_state_valid_ = false;
        cursor_visible_ = false;
        cursor_x_ = 0;
        cursor_y_ = 0;
        safe_release(vp_);
        safe_release(vp_enum_);
        safe_release(video_ctx_);
        safe_release(video_dev_);
        safe_release(output1_);
        safe_release(context_);
        safe_release(device_);
        release_desktop_attachment();
    }

    void DxgiCapture::release_desktop_attachment() noexcept
    {
        if (attached_desktop_handle_ != nullptr)
        {
            CloseDesktop(attached_desktop_handle_);
            attached_desktop_handle_ = nullptr;
        }
        attached_desktop_.clear();
        secure_desktop_ = false;
        last_desktop_poll_ms_ = 0;
    }

    void DxgiCapture::sync_active_desktop(bool force) noexcept
    {
        const ULONGLONG now = GetTickCount64();
        if (!force && !attached_desktop_.empty() && now - last_desktop_poll_ms_ < 200)
            return;
        last_desktop_poll_ms_ = now;

        HDESK desk =
            OpenInputDesktop(0, FALSE,
                             DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP
                                 | DESKTOP_ENUMERATE | DESKTOP_CREATEWINDOW);
        if (desk == nullptr)
            desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
        if (desk == nullptr)
            return;

        wchar_t name_buf[128]{};
        DWORD needed = 0;
        std::wstring name;
        if (GetUserObjectInformationW(desk, UOI_NAME, name_buf, sizeof(name_buf), &needed))
            name.assign(name_buf);
        if (name.empty() || name == attached_desktop_)
        {
            CloseDesktop(desk);
            return;
        }

        // 切换桌面之前先在旧桌面上释放 DXGI/GDI 资源（DC 属于旧桌面，切走后释放会失败）。
        release_duplication();
        shutdown_gdi();
        has_last_frame_ = false;
        has_cpu_bgra_frame_ = false;
        clean_valid_ = false;
        last_nv12_ = nullptr;
        last_change_ratio_ = 0.0F;

        if (!SetThreadDesktop(desk))
        {
            CloseDesktop(desk);
            return;
        }
        if (attached_desktop_handle_ != nullptr)
            CloseDesktop(attached_desktop_handle_);
        attached_desktop_handle_ = desk;
        attached_desktop_ = name;
        secure_desktop_ = (name != L"Default");
        if (secure_desktop_)
            (void)init_gdi_fallback();
    }

    auto DxgiCapture::compute_frame_change_ratio(const DXGI_OUTDUPL_FRAME_INFO &fi) noexcept
        -> float
    {
        if (dupl_ == nullptr || fi.TotalMetadataBufferSize == 0)
            return 0.0F;
        const UINT bytes = fi.TotalMetadataBufferSize;
        if (metadata_buf_.size() < bytes)
            metadata_buf_.resize(bytes);
        // std::vector 的 operator new 满足 max_align_t 对齐，结构体缓冲区够用。
        const RECT mon{monitor_.left, monitor_.top, monitor_.left + std::max(1, monitor_.width),
                       monitor_.top + std::max(1, monitor_.height)};
        const double total_area =
            static_cast<double>(std::max(1, monitor_.width)) * std::max(1, monitor_.height);
        double area = 0.0;
        auto add_rect = [&](const RECT &r) {
            RECT c{};
            if (IntersectRect(&c, &r, &mon))
                area += static_cast<double>(c.right - c.left) * (c.bottom - c.top);
        };
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            UINT needed = static_cast<UINT>(metadata_buf_.size());
            const HRESULT hr = dupl_->GetFrameMoveRects(
                needed, reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT *>(metadata_buf_.data()), &needed);
            if (hr == DXGI_ERROR_MORE_DATA && needed > metadata_buf_.size())
            {
                metadata_buf_.resize(needed);
                continue;
            }
            if (SUCCEEDED(hr))
            {
                const auto *moves =
                    reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT *>(metadata_buf_.data());
                const std::size_t n = needed / sizeof(DXGI_OUTDUPL_MOVE_RECT);
                for (std::size_t i = 0; i < n; ++i)
                    add_rect(moves[i].DestinationRect);
            }
            break;
        }
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            UINT needed = static_cast<UINT>(metadata_buf_.size());
            const HRESULT hr = dupl_->GetFrameDirtyRects(
                needed, reinterpret_cast<RECT *>(metadata_buf_.data()), &needed);
            if (hr == DXGI_ERROR_MORE_DATA && needed > metadata_buf_.size())
            {
                metadata_buf_.resize(needed);
                continue;
            }
            if (SUCCEEDED(hr))
            {
                const auto *dirty = reinterpret_cast<const RECT *>(metadata_buf_.data());
                const std::size_t n = needed / sizeof(RECT);
                for (std::size_t i = 0; i < n; ++i)
                    add_rect(dirty[i]);
            }
            break;
        }
        const double ratio = area / total_area;
        return static_cast<float>(std::clamp(ratio, 0.0, 1.0));
    }

    auto DxgiCapture::init_gdi_fallback() -> bool
    {
        shutdown_gdi();
        const int sw = monitor_.width > 0 ? monitor_.width : GetSystemMetrics(SM_CXSCREEN);
        const int sh = monitor_.height > 0 ? monitor_.height : GetSystemMetrics(SM_CYSCREEN);
        if (sw <= 0 || sh <= 0 || out_w_ <= 0 || out_h_ <= 0)
            return false;

        HDC screen = GetDC(nullptr);
        if (screen == nullptr)
            return false;
        HDC mem = CreateCompatibleDC(screen);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = sw;
        bmi.bmiHeader.biHeight = -sh;  // top-down，行序与 BGRA 扫描一致
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void *bits = nullptr;
        HBITMAP bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (mem == nullptr || bmp == nullptr || bits == nullptr)
        {
            if (bmp != nullptr)
                DeleteObject(bmp);
            if (mem != nullptr)
                DeleteDC(mem);
            ReleaseDC(nullptr, screen);
            return false;
        }
        gdi_screen_dc_ = screen;
        gdi_mem_dc_ = mem;
        gdi_bmp_ = bmp;
        gdi_old_bmp_ = SelectObject(mem, bmp);
        gdi_bits_ = bits;
        gdi_w_ = sw;
        gdi_h_ = sh;
        gdi_left_ = monitor_.width > 0 ? monitor_.left : 0;
        gdi_top_ = monitor_.height > 0 ? monitor_.top : 0;
        gdi_bgra_.assign(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh) * 4, 0);
        gdi_nv12_.assign(
            static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_) * 3 / 2, 0);
        std::memset(gdi_bits_, 0, gdi_bgra_.size());
        gdi_has_frame_ = false;
        gdi_ready_ = true;
        return true;
    }

    void DxgiCapture::shutdown_gdi() noexcept
    {
        if (gdi_mem_dc_ != nullptr && gdi_old_bmp_ != nullptr)
        {
            SelectObject(gdi_mem_dc_, gdi_old_bmp_);
            gdi_old_bmp_ = nullptr;
        }
        if (gdi_bmp_ != nullptr)
        {
            DeleteObject(gdi_bmp_);
            gdi_bmp_ = nullptr;
        }
        if (gdi_mem_dc_ != nullptr)
        {
            DeleteDC(gdi_mem_dc_);
            gdi_mem_dc_ = nullptr;
        }
        if (gdi_screen_dc_ != nullptr)
        {
            ReleaseDC(nullptr, gdi_screen_dc_);
            gdi_screen_dc_ = nullptr;
        }
        gdi_ready_ = false;
        gdi_has_frame_ = false;
        gdi_bits_ = nullptr;
        gdi_w_ = 0;
        gdi_h_ = 0;
        gdi_left_ = 0;
        gdi_top_ = 0;
        gdi_bgra_.clear();
        gdi_nv12_.clear();
        access_lost_count_ = 0;
    }

    auto DxgiCapture::acquire_gdi(UINT timeout_ms, ID3D11Texture2D **out_nv12,
                                  std::int64_t &out_pts_100ns) -> AcquireStatus
    {
        (void)timeout_ms;
        last_change_ratio_ = 0.0F;
        if (!gdi_ready_ && !init_gdi_fallback())
            return AcquireStatus::Error;
        if (gdi_mem_dc_ == nullptr || gdi_screen_dc_ == nullptr)
            return AcquireStatus::Error;
        if (!BitBlt(gdi_mem_dc_, 0, 0, gdi_w_, gdi_h_, gdi_screen_dc_, gdi_left_, gdi_top_,
                    SRCCOPY | CAPTUREBLT))
            return AcquireStatus::Error;

        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != nullptr)
        {
            ICONINFO ii{};
            if (GetIconInfo(ci.hCursor, &ii))
            {
                const int x = ci.ptScreenPos.x - gdi_left_ - static_cast<int>(ii.xHotspot);
                const int y = ci.ptScreenPos.y - gdi_top_ - static_cast<int>(ii.yHotspot);
                DrawIconEx(gdi_mem_dc_, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
                if (ii.hbmMask != nullptr)
                    DeleteObject(ii.hbmMask);
                if (ii.hbmColor != nullptr)
                    DeleteObject(ii.hbmColor);
            }
        }
        GdiFlush();

        if (gdi_bgra_.size() != static_cast<std::size_t>(gdi_w_) * gdi_h_ * 4)
            return AcquireStatus::Error;
        std::memcpy(gdi_bgra_.data(), gdi_bits_, gdi_bgra_.size());
        if (gdi_nv12_.size()
            != static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_) * 3 / 2)
            gdi_nv12_.assign(
                static_cast<std::size_t>(out_w_) * static_cast<std::size_t>(out_h_) * 3 / 2, 0);
        bgra_to_nv12_scaled(gdi_bgra_.data(), gdi_w_ * 4, gdi_w_, gdi_h_, gdi_nv12_.data(), out_w_,
                            out_h_);

        gdi_has_frame_ = true;
        has_cpu_bgra_frame_ = false;
        last_nv12_ = nullptr;
        has_last_frame_ = true;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const std::int64_t ticks = now.QuadPart - qpc_start_.QuadPart;
        out_pts_100ns = (ticks * 10'000'000LL) / std::max<LONGLONG>(1, qpc_freq_.QuadPart);
        *out_nv12 = nullptr;
        return AcquireStatus::FrameReady;
    }

    auto DxgiCapture::acquire_nv12(UINT timeout_ms, ID3D11Texture2D **out_nv12,
                                   std::int64_t &out_pts_100ns) -> AcquireStatus
    {
        if (out_nv12 == nullptr)
            return AcquireStatus::Error;
        *out_nv12 = nullptr;
        last_change_ratio_ = 0.0F;

        // 锁屏（Winlogon）与 UAC 安全桌面是独立桌面：实时跟随当前输入桌面，
        // Default 走 DXGI，安全桌面走 GDI BitBlt（SYSTEM 进程在 WinSta0 下可访问）。
        sync_active_desktop(false);
        if (gdi_ready_)
            return acquire_gdi(timeout_ms, out_nv12, out_pts_100ns);

        if (dupl_ == nullptr)
        {
            if (!create_duplication().is_ok())
            {
                if (init_gdi_fallback())
                    return acquire_gdi(timeout_ms, out_nv12, out_pts_100ns);
                return AcquireStatus::AccessLost;
            }
        }

        DXGI_OUTDUPL_FRAME_INFO frame_info{};
        IDXGIResource *desktop_res = nullptr;
        const HRESULT hr = dupl_->AcquireNextFrame(timeout_ms, &frame_info, &desktop_res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            return AcquireStatus::Timeout;
        if (hr == DXGI_ERROR_ACCESS_LOST)
        {
            release_duplication();
            ++access_lost_count_;
            sync_active_desktop(true);
            if (gdi_ready_)
                return acquire_gdi(timeout_ms, out_nv12, out_pts_100ns);
            if (access_lost_count_ >= 3 && init_gdi_fallback())
                return acquire_gdi(timeout_ms, out_nv12, out_pts_100ns);
            return AcquireStatus::AccessLost;
        }
        if (FAILED(hr))
            return AcquireStatus::Error;
        access_lost_count_ = 0;

        // 必须在 ReleaseFrame 之前读取光标形状/位置（GetFramePointerShape 仅有帧期间有效）。
        const bool cursor_changed = update_cursor_state(frame_info);

        const bool desktop_changed =
            frame_info.LastPresentTime.QuadPart != 0 || frame_info.AccumulatedFrames != 0;
        if (desktop_changed)
            last_change_ratio_ = compute_frame_change_ratio(frame_info);

        if (!desktop_changed)
        {
            // 纯鼠标指针位置/形状更新：DXGI 采集表面本身不含硬件光标，复用缓存的干净桌面
            // 重新叠加光标即可；上游采集循环按目标帧率节拍调用，不会按指针 125~1000Hz 全屏重编。
            if (desktop_res != nullptr)
                desktop_res->Release();
            (void)dupl_->ReleaseFrame();

            const bool have_clean =
                (vp_ != nullptr) ?
                    (clean_bgra_ != nullptr && composed_bgra_ != nullptr && clean_valid_) :
                    (has_cpu_bgra_frame_ && staging_bgra_ != nullptr);
            if (!cursor_changed || !have_clean)
                return AcquireStatus::Timeout;
            // GPU 合成管线初始化失败（无 d3dcompiler）：画面不会因光标变化，避免无意义重编。
            if (vp_ != nullptr && cursor_pipeline_failed_)
                return AcquireStatus::Timeout;

            if (vp_ == nullptr)
            {
                // CPU 回退路径：staging_bgra_ 仍是无光标的干净桌面，
                // copy_nv12_to_cpu 会按最新光标状态叠加。
                last_nv12_ = nullptr;
                has_last_frame_ = true;
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                const std::int64_t ticks = now.QuadPart - qpc_start_.QuadPart;
                out_pts_100ns = (ticks * 10'000'000LL) / std::max<LONGLONG>(1, qpc_freq_.QuadPart);
                *out_nv12 = nullptr;
                return AcquireStatus::FrameReady;
            }

            context_->CopyResource(composed_bgra_, clean_bgra_);
            draw_cursor_gpu();
            if (!blit_gpu_to_nv12(composed_bgra_, out_nv12, out_pts_100ns))
                return AcquireStatus::Error;
            return AcquireStatus::FrameReady;
        }

        ID3D11Texture2D *src_tex = nullptr;
        const HRESULT qhr = desktop_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                                        reinterpret_cast<void **>(&src_tex));
        desktop_res->Release();
        desktop_res = nullptr;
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

        // GPU 零拷贝路径：先把桌面拷到无光标纹理，再叠加光标，最后单 Pass 转 NV12。
        D3D11_TEXTURE2D_DESC sd{};
        src_tex->GetDesc(&sd);
        if (!ensure_composed_textures(sd.Width, sd.Height, sd.Format))
        {
            src_tex->Release();
            (void)dupl_->ReleaseFrame();
            return AcquireStatus::Error;
        }
        context_->CopyResource(clean_bgra_, src_tex);
        clean_valid_ = true;
        src_tex->Release();
        src_tex = nullptr;
        (void)dupl_->ReleaseFrame();

        // 光标不可见或尚未就绪时跳过整屏 GPU CopyResource，直接把 clean_bgra_ 送入 VideoProcessorBlt。
        const bool need_cursor = cursor_visible_ && cursor_state_valid_ && cursor_shape_ready_
                              && cursor_shape_w_ > 0 && cursor_shape_h_ > 0;
        ID3D11Texture2D *vp_src = clean_bgra_;
        if (need_cursor)
        {
            context_->CopyResource(composed_bgra_, clean_bgra_);
            draw_cursor_gpu();
            vp_src = composed_bgra_;
        }
        if (!blit_gpu_to_nv12(vp_src, out_nv12, out_pts_100ns))
            return AcquireStatus::Error;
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

        if (nv12_tex == nullptr && gdi_ready_ && gdi_has_frame_)
        {
            if (gdi_nv12_.size() != y_size + uv_size)
                return false;
            std::memcpy(dst, gdi_nv12_.data(), y_size + uv_size);
            return true;
        }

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

            // 光标状态：staging_bgra_ 里是干净桌面，这里读取时按最新光标位置/形状叠加。
            const bool cursor_on = cursor_visible_ && cursor_state_valid_ && cursor_shape_ready_
                                && !cursor_bgra_.empty() && cursor_shape_w_ > 0
                                && cursor_shape_h_ > 0;
            const int cx0 = cursor_x_;
            const int cy0 = cursor_y_;
            const int cx1 = cursor_x_ + cursor_shape_w_;
            const int cy1 = cursor_y_ + cursor_shape_h_;
            const int cw = cursor_shape_w_;

            // 取源像素并叠加光标（直通 alpha 混合；无光标区域零额外开销）。
            auto read_bgra = [&](const std::uint8_t *row, int sx, int sy, int &b, int &g, int &r) {
                const std::uint8_t *px = row + static_cast<std::size_t>(sx) * 4;
                b = px[0];
                g = px[1];
                r = px[2];
                if (!cursor_on || sx < cx0 || sx >= cx1 || sy < cy0 || sy >= cy1)
                    return;
                const std::uint8_t *cp =
                    cursor_bgra_.data()
                    + (static_cast<std::size_t>(sy - cy0) * static_cast<std::size_t>(cw)
                       + static_cast<std::size_t>(sx - cx0))
                          * 4;
                const int a = cp[3];
                if (a == 0)
                    return;
                if (a >= 255)
                {
                    b = cp[0];
                    g = cp[1];
                    r = cp[2];
                }
                else
                {
                    b = (cp[0] * a + b * (255 - a)) / 255;
                    g = (cp[1] * a + g * (255 - a)) / 255;
                    r = (cp[2] * a + r * (255 - a)) / 255;
                }
            };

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
                    int b = 0;
                    int g = 0;
                    int r = 0;
                    read_bgra(row, sx, sy, b, g, r);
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
                        int b = 0;
                        int g = 0;
                        int r = 0;
                        read_bgra(row, sx, sy, b, g, r);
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
