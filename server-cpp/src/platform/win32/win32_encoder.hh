#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "core/constants.hh"
#include "core/expected.hh"

namespace tethrlink::win32
{

    class DxgiCapture;

    /**
 * Windows Media Foundation 低延迟硬件视频编码器（自动选用 NVENC / Intel QSV / AMD AMF MFT，
 * 无硬件 MFT 时平滑回退系统软编 H.264 MFT）。
 *
 * 零拷贝主路径：
 *   · 通过 `IMFDXGIDeviceManager` 与 `DxgiCapture` 共享同一 `ID3D11Device`；
 *   · 每帧直接用 `MFCreateDXGISurfaceBuffer` 包装 GPU NV12 `ID3D11Texture2D` 喂给 MFT；
 *   · 开启 `CODECAPI_AVLowLatencyMode = TRUE`、`BPictureCount = 0`、`CBR` 与 `GOP = fps`；
 *   · 支持运行中热更码率（`set_bitrate_kbps`）与即时请求 IDR（`request_keyframe`）；
 *   · 同时完整驱动 Async MFT（硬件编码器默认异步，由 `IMFMediaEventGenerator` 事件驱动）与
 *     Sync MFT（软件回退），零轮询等待。
 */
    class MfEncoder
    {
    public:
        struct Config
        {
            int width = 1920;
            int height = 1080;
            int fps = 60;
            int bitrate_kbps = 12000;
            proto::CodecPref codec = proto::CodecPref::H264;  // H264 或 H265
        };

        using OnEncodedFrame =
            std::function<void(std::span<const std::uint8_t> annexb, bool is_keyframe)>;

        MfEncoder();
        ~MfEncoder();

        MfEncoder(const MfEncoder &) = delete;
        auto operator=(const MfEncoder &) -> MfEncoder & = delete;

        /** 初始化编码器并启动。`d3d_device` 非空时启用 D3D11 零拷贝 GPU 硬件路径。 */
        [[nodiscard]] auto init(const Config &cfg, ID3D11Device *d3d_device,
                                OnEncodedFrame on_frame) -> Status;

        void shutdown() noexcept;

        /** 送入一帧 NV12 GPU 纹理（若当前为 CPU 回退模式则经 `capture.copy_nv12_to_cpu` 读取）。 */
        [[nodiscard]] auto encode_frame(ID3D11Texture2D *nv12_tex, DxgiCapture &capture,
                                        std::int64_t pts_100ns,
                                        const std::atomic<bool> *cancel = nullptr) -> bool;

        /** 运行中热更编码器目标码率（kbps）。 */
        [[nodiscard]] auto set_bitrate_kbps(int kbps) -> bool;

        /** 请求下一帧强制输出 IDR 关键帧。 */
        void request_keyframe() noexcept;

        /** 快速滚动等大面积运动帧的瞬时 VBV 码率弹性开关（只调 MaxBitRate/BufferSize）。 */
        void set_motion_boost(bool on) noexcept;

        [[nodiscard]] auto encoder_name() const -> std::string;
        [[nodiscard]] auto is_hardware() const noexcept -> bool;
        [[nodiscard]] auto is_hevc() const noexcept -> bool;
        [[nodiscard]] auto last_error() const -> std::string;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

}  // namespace tethrlink::win32

#endif  // _WIN32
