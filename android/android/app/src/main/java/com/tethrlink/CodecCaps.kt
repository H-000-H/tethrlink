package com.tethrlink

import android.media.MediaCodecInfo
import android.media.MediaCodecInfo.CodecProfileLevel
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build

/**
 * 探测客户端硬件解码器对 10-bit（P010）与 4:4:4（Y444）的支持能力，并维护会话级失败回退状态。
 *
 * 与服务端 `TLX1` payload[0] 扩展位对应：
 * - `CAP_HEVC_10BIT` (`0x04`): `video/hevc` 硬件 `Main10` / `Main10HDR10`
 * - `CAP_AV1_10BIT`  (`0x08`): `video/av1` 硬件 `Main10` / `Main10HDR10`
 * - `CAP_AVC_444`    (`0x20`): `video/avc` 硬件 `High444`
 */
object CodecCaps {

    const val CAP_HEVC_10BIT = 0x04
    const val CAP_AV1_10BIT = 0x08
    const val CAP_AVC_444 = 0x20

    data class ProfileSupport(
        val hevc10Bit: Boolean = false,
        val av1_10Bit: Boolean = false,
        val avc444: Boolean = false,
    ) {
        fun describe(): String = buildList {
            if (hevc10Bit) add("HEVC-10bit")
            if (av1_10Bit) add("AV1-10bit")
            if (avc444) add("AVC-444")
        }.ifEmpty { listOf("8-bit NV12 only") }.joinToString(", ")
    }

    @Volatile private var cachedSupport: ProfileSupport? = null
    // 按 codecId 掩码记录已启动失败并回退到 NV12 的高色深/高采样通道。
    @Volatile private var blockedCodecMask: Int = 0

    /** 纯函数判定：根据给定 MIME 与 profile 列表判断是否支持对应扩展位。 */
    internal fun supportsExtensionForMime(mime: String, profiles: IntArray): Boolean = when {
        mime.equals(MediaFormat.MIMETYPE_VIDEO_HEVC, ignoreCase = true) ->
            profiles.any {
                it == CodecProfileLevel.HEVCProfileMain10 ||
                    it == CodecProfileLevel.HEVCProfileMain10HDR10
            }
        mime.equals(MediaFormat.MIMETYPE_VIDEO_AV1, ignoreCase = true) ->
            profiles.any {
                it == CodecProfileLevel.AV1ProfileMain10 ||
                    it == CodecProfileLevel.AV1ProfileMain10HDR10
            }
        mime.equals(MediaFormat.MIMETYPE_VIDEO_AVC, ignoreCase = true) ->
            profiles.any { it == CodecProfileLevel.AVCProfileHigh444 }
        else -> false
    }

    /** 将 [ProfileSupport] 与回退掩码合成为 `TLX1` payload[0] 高位能力掩码。 */
    fun toCapsBits(support: ProfileSupport, blockedMask: Int = blockedCodecMask): Int {
        var bits = 0
        if (support.hevc10Bit && (blockedMask and (1 shl StreamDecoder.CODEC_H265)) == 0) {
            bits = bits or CAP_HEVC_10BIT
        }
        if (support.av1_10Bit && (blockedMask and (1 shl StreamDecoder.CODEC_AV1)) == 0) {
            bits = bits or CAP_AV1_10BIT
        }
        if (support.avc444 && (blockedMask and (1 shl StreamDecoder.CODEC_H264)) == 0) {
            bits = bits or CAP_AVC_444
        }
        return bits
    }

    /** 若本次协商使用过某高色深/高采样格式且启动即失败，标记该编码器回退 NV12。 */
    fun markFailedIfHighColor(codecId: Int, advertisedExtraCaps: Int): Boolean {
        val capBit = when (codecId) {
            StreamDecoder.CODEC_H265 -> CAP_HEVC_10BIT
            StreamDecoder.CODEC_AV1 -> CAP_AV1_10BIT
            StreamDecoder.CODEC_H264 -> CAP_AVC_444
            else -> 0
        }
        if (capBit == 0 || (advertisedExtraCaps and capBit) == 0) return false
        blockedCodecMask = blockedCodecMask or (1 shl codecId)
        return true
    }

    fun probeHardware(): ProfileSupport {
        cachedSupport?.let { return it }
        synchronized(this) {
            cachedSupport?.let { return it }
            var hevc10 = false
            var av1_10 = false
            var avc444 = false
            runCatching {
                val infos = MediaCodecList(MediaCodecList.ALL_CODECS).codecInfos
                for (info in infos) {
                    if (info.isEncoder) continue
                    val isHardware = if (Build.VERSION.SDK_INT >= 29) {
                        info.isHardwareAccelerated && !info.isSoftwareOnly
                    } else {
                        val name = info.name.lowercase()
                        !name.startsWith("omx.google.") && !name.startsWith("c2.android.")
                    }
                    if (!isHardware) continue
                    for (mime in info.supportedTypes) {
                        val caps = runCatching { info.getCapabilitiesForType(mime) }.getOrNull()
                            ?: continue
                        val profiles = caps.profileLevels.map { it.profile }.toIntArray()
                        when {
                            mime.equals(MediaFormat.MIMETYPE_VIDEO_HEVC, ignoreCase = true) ->
                                if (supportsExtensionForMime(mime, profiles)) hevc10 = true
                            mime.equals(MediaFormat.MIMETYPE_VIDEO_AV1, ignoreCase = true) ->
                                if (supportsExtensionForMime(mime, profiles)) av1_10 = true
                            mime.equals(MediaFormat.MIMETYPE_VIDEO_AVC, ignoreCase = true) ->
                                if (supportsExtensionForMime(mime, profiles)) avc444 = true
                        }
                    }
                }
            }
            return ProfileSupport(
                hevc10Bit = hevc10,
                av1_10Bit = av1_10,
                avc444 = avc444,
            ).also { cachedSupport = it }
        }
    }
}
