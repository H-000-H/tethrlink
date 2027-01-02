#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/expected.hh"

namespace tethrlink::win32
{

    /**
 * 显示器几何信息（物理像素坐标，要求进程已启用 Per-Monitor-V2 DPI 感知）。
 * 用于绝对鼠标与原生多点触控的坐标映射（含多屏偏移）。
 */
    struct MonitorGeometry
    {
        int left = 0;
        int top = 0;
        int width = 1920;
        int height = 1080;
        int refresh_hz = 60;
        std::string name;
    };

    /**
 * 零拷贝 GPU 桌面采集 + 硬件色彩转换与缩放器（参考 Sunshine / OBS 低延迟管线）：
 *
 *   DXGI Desktop Duplication (BGRA8 GPU 纹理)
 *     ──> ID3D11VideoProcessorBlt (单次 GPU Pass: BT.709 BGRA→NV12 + 等比黑边缩放)
 *     ──> 输出 NV12 ID3D11Texture2D（直接送入硬件编码器，全程不经系统内存）
 *
 * 关键低延迟配置：
 *   · IDXGIDevice1::SetMaximumFrameLatency(1) 限制渲染队列为 1 帧；
 *   · ID3D10Multithread::SetMultithreadProtected(TRUE) 支持与 MF 硬件编码器共享同一 D3D11 设备；
 *   · VideoProcessorSetStreamAutoProcessingMode(FALSE) 关闭驱动降噪/锐化等隐藏缓冲延迟；
 *   · 遇到 UAC / 锁屏 / 全屏切换触发的 DXGI_ERROR_ACCESS_LOST 自动重建 Duplication。
 */
    class DxgiCapture
    {
    public:
        DxgiCapture() = default;
        ~DxgiCapture();

        DxgiCapture(const DxgiCapture &) = delete;
        auto operator=(const DxgiCapture &) -> DxgiCapture & = delete;

        /** 查询指定索引显示器物理分辨率与坐标（用于握手协商与输入映射）。 */
        [[nodiscard]] static auto detect_primary_monitor(int monitor_index = 0) -> MonitorGeometry;

        /** 枚举所有当前挂载到桌面的活动 DXGI 显示器。 */
        [[nodiscard]] static auto list_monitors() -> std::vector<MonitorGeometry>;

        /** 按 GDI 设备名（如 "\\\\.\\DISPLAY2"）查找当前 DXGI 索引，找不到返回 -1。 */
        [[nodiscard]] static auto find_monitor_index_by_name(std::string_view device_name) -> int;

        /** 初始化 D3D11 设备、DXGI Desktop Duplication 与 GPU VideoProcessor。 */
        [[nodiscard]] auto init(int out_width, int out_height, int monitor_index = 0) -> Status;

        void shutdown() noexcept;

        /** 仅释放 Desktop Duplication（保留 D3D11 设备与纹理池），下次 acquire 自动重建。 */
        void reset_duplication() noexcept { release_duplication(); }

        enum class AcquireStatus
        {
            FrameReady,  // 成功抓取并已 GPU 转为 NV12 写入当前输出纹理
            Timeout,     // timeout_ms 内桌面无新帧（静态画面）
            AccessLost,  // 桌面切换（UAC/全屏/锁屏），内部将自动尝试重建
            Error,
        };

        /**
     * 阻塞等待 DWM 提交下一帧（零轮询）。
     *   · 硬件 GPU 路径（has_gpu_vp()==true）：在 GPU 内直接转为 NV12 并返回 `*out_nv12`；
     *   · 基础显卡/VM 回退路径（has_gpu_vp()==false）：返回 `*out_nv12 = nullptr`，
     *     最新帧已缓存于内部 CPU NV12 缓冲，随后由 `copy_nv12_to_cpu` 直接取出。
     */
        [[nodiscard]] auto acquire_nv12(UINT timeout_ms, ID3D11Texture2D **out_nv12,
                                        std::int64_t &out_pts_100ns) -> AcquireStatus;

        /** 若硬件编码器不可用、需退回 CPU 编码时，把最新 NV12 帧读到系统内存缓冲。 */
        [[nodiscard]] auto copy_nv12_to_cpu(ID3D11Texture2D *nv12_tex, std::uint8_t *dst,
                                            std::size_t dst_cap) -> bool;

        [[nodiscard]] auto has_last_frame() const noexcept -> bool { return has_last_frame_; }
        /** 最近一帧 DXGI 脏矩形/移动矩形占当前屏比例（0..1），用于运动自适应码控。 */
        [[nodiscard]] auto last_change_ratio() const noexcept -> float { return last_change_ratio_; }
        /** 当前采集线程是否附着在锁屏/UAC 安全桌面。 */
        [[nodiscard]] auto is_secure_desktop() const noexcept -> bool { return secure_desktop_; }
        /** 复制一份最新帧到池中全新 NV12 槽位（GPU 显存内拷贝 <0.05ms），避免把同一表面指针重复塞给 HEVC MFT。 */
        [[nodiscard]] auto clone_last_nv12() noexcept -> ID3D11Texture2D *;

        [[nodiscard]] auto device() const noexcept -> ID3D11Device * { return device_; }
        [[nodiscard]] auto context() const noexcept -> ID3D11DeviceContext * { return context_; }
        [[nodiscard]] auto has_gpu_vp() const noexcept -> bool { return vp_ != nullptr; }
        [[nodiscard]] auto monitor() const noexcept -> const MonitorGeometry & { return monitor_; }
        [[nodiscard]] auto out_width() const noexcept -> int { return out_w_; }
        [[nodiscard]] auto out_height() const noexcept -> int { return out_h_; }

    private:
        [[nodiscard]] auto create_duplication() -> Status;
        [[nodiscard]] auto create_video_processor() -> Status;
        void release_duplication() noexcept;

        // 锁屏（Winlogon）与 UAC 授权运行在独立安全桌面：SYSTEM 后端保持同一进程与连接存活，
        // 采集线程实时切到当前输入桌面（Default ↔ Winlogon/安全桌面）并释放/重建对应采集路径。
        void sync_active_desktop(bool force = false) noexcept;
        void release_desktop_attachment() noexcept;
        [[nodiscard]] auto compute_frame_change_ratio(const DXGI_OUTDUPL_FRAME_INFO &fi) noexcept
            -> float;

        // ── 安全桌面（锁屏/登录界面）GDI BitBlt 回退采集 ──
        // 锁屏/UAC 的 Winlogon 安全桌面上 DXGI Desktop Duplication 可能返回
        // E_ACCESSDENIED/持续 ACCESS_LOST；参考 RustDesk 等成熟实现，此时改用
        // GDI BitBlt（进程本身运行在 Winlogon 桌面，可抓到登录界面）并在 CPU 转 NV12。
        [[nodiscard]] auto init_gdi_fallback() -> bool;
        [[nodiscard]] auto acquire_gdi(UINT timeout_ms, ID3D11Texture2D **out_nv12,
                                       std::int64_t &out_pts_100ns) -> AcquireStatus;
        void shutdown_gdi() noexcept;

        // ── 桌面光标合成（DXGI 指针形状 + GPU 混合 / CPU 回退叠加）──
        auto update_cursor_state(const DXGI_OUTDUPL_FRAME_INFO &frame_info) -> bool;
        [[nodiscard]] auto fetch_pointer_shape(UINT buffer_size) -> bool;
        [[nodiscard]] auto decode_pointer_shape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info,
                                                const std::uint8_t *data, std::size_t size)
            -> bool;
        [[nodiscard]] auto ensure_cursor_pipeline() -> bool;
        [[nodiscard]] auto ensure_composed_textures(UINT width, UINT height, DXGI_FORMAT format)
            -> bool;
        [[nodiscard]] auto upload_cursor_texture() -> bool;
        void draw_cursor_gpu();
        [[nodiscard]] auto blit_gpu_to_nv12(ID3D11Texture2D *input_tex,
                                            ID3D11Texture2D **out_nv12,
                                            std::int64_t &out_pts_100ns) noexcept -> bool;

        int monitor_index_ = 0;
        int out_w_ = 0;
        int out_h_ = 0;
        MonitorGeometry monitor_{};

        ID3D11Device *device_ = nullptr;
        ID3D11DeviceContext *context_ = nullptr;
        IDXGIOutput1 *output1_ = nullptr;
        IDXGIOutputDuplication *dupl_ = nullptr;

        ID3D11VideoDevice *video_dev_ = nullptr;
        ID3D11VideoContext *video_ctx_ = nullptr;
        ID3D11VideoProcessorEnumerator *vp_enum_ = nullptr;
        ID3D11VideoProcessor *vp_ = nullptr;

        // 6 槽循环 NV12 GPU 纹理池，给足 Intel HEVC/QSV 内部参考帧异步管线余量，绝不覆写使用中的表面
        static constexpr std::size_t kPoolSize = 6;
        ID3D11Texture2D *nv12_pool_[kPoolSize]{};
        ID3D11VideoProcessorOutputView *nv12_views_[kPoolSize]{};
        std::size_t pool_idx_ = 0;
        ID3D11Texture2D *last_nv12_ = nullptr;
        bool has_last_frame_ = false;

        // 软件编码回退用的 CPU staging 纹理（按需懒创建）
        ID3D11Texture2D *staging_nv12_ = nullptr;
        ID3D11Texture2D *staging_bgra_ = nullptr;
        UINT staging_bgra_w_ = 0;
        UINT staging_bgra_h_ = 0;
        bool has_cpu_bgra_frame_ = false;
        LARGE_INTEGER qpc_freq_{};
        LARGE_INTEGER qpc_start_{};

        // GDI 安全桌面回退状态
        bool gdi_ready_ = false;
        bool gdi_has_frame_ = false;
        int gdi_w_ = 0;
        int gdi_h_ = 0;
        int gdi_left_ = 0;
        int gdi_top_ = 0;
        HDC gdi_screen_dc_ = nullptr;
        HDC gdi_mem_dc_ = nullptr;
        HBITMAP gdi_bmp_ = nullptr;
        HGDIOBJ gdi_old_bmp_ = nullptr;
        void *gdi_bits_ = nullptr;
        std::vector<std::uint8_t> gdi_bgra_;
        std::vector<std::uint8_t> gdi_nv12_;
        int access_lost_count_ = 0;
        // 当前线程附着的桌面与模式（Default / Winlogon 等安全桌面）
        HDESK attached_desktop_handle_ = nullptr;
        std::wstring attached_desktop_;
        bool secure_desktop_ = false;
        ULONGLONG last_desktop_poll_ms_ = 0;
        float last_change_ratio_ = 0.0F;
        std::vector<std::uint8_t> metadata_buf_;

        // 光标状态（CPU 侧，GPU 上传与 CPU 回退合成共用）
        bool cursor_state_valid_ = false;
        bool cursor_visible_ = false;
        int cursor_x_ = 0;
        int cursor_y_ = 0;
        int cursor_shape_w_ = 0;
        int cursor_shape_h_ = 0;
        bool cursor_shape_ready_ = false;
        bool cursor_shape_dirty_ = false;
        std::vector<std::uint8_t> cursor_shape_buf_;
        std::vector<std::uint8_t> cursor_bgra_;  // 解码后的直通 alpha BGRA 光标位图

        // GPU 光标合成资源
        UINT clean_w_ = 0;
        UINT clean_h_ = 0;
        DXGI_FORMAT clean_fmt_ = DXGI_FORMAT_UNKNOWN;
        bool clean_valid_ = false;                  // clean_bgra_ 是否已有有效桌面内容
        ID3D11Texture2D *clean_bgra_ = nullptr;     // 无光标的干净桌面
        ID3D11Texture2D *composed_bgra_ = nullptr;  // 干净桌面 + 光标，作为 VideoProcessor 输入
        ID3D11RenderTargetView *composed_rtv_ = nullptr;
        ID3D11Texture2D *cursor_tex_ = nullptr;
        ID3D11ShaderResourceView *cursor_srv_ = nullptr;
        int cursor_tex_w_ = 0;
        int cursor_tex_h_ = 0;
        ID3D11VertexShader *cursor_vs_ = nullptr;
        ID3D11PixelShader *cursor_ps_ = nullptr;
        ID3D11BlendState *cursor_blend_ = nullptr;
        ID3D11RasterizerState *cursor_raster_ = nullptr;
        ID3D11SamplerState *cursor_sampler_ = nullptr;
        bool cursor_pipeline_ready_ = false;
        bool cursor_pipeline_failed_ = false;
        HMODULE d3dcompiler_mod_ = nullptr;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
