package com.tethrlink

import android.media.MediaCodecInfo.CodecProfileLevel
import android.media.MediaFormat
import com.tethrlink.input.InputCodec
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CodecCapsTest {

    @Test fun profileMatcherDetects10BitAnd444() {
        assertTrue(
            CodecCaps.supportsExtensionForMime(
                MediaFormat.MIMETYPE_VIDEO_HEVC,
                intArrayOf(CodecProfileLevel.HEVCProfileMain, CodecProfileLevel.HEVCProfileMain10),
            ),
        )
        assertFalse(
            CodecCaps.supportsExtensionForMime(
                MediaFormat.MIMETYPE_VIDEO_HEVC,
                intArrayOf(CodecProfileLevel.HEVCProfileMain),
            ),
        )
        assertTrue(
            CodecCaps.supportsExtensionForMime(
                MediaFormat.MIMETYPE_VIDEO_AV1,
                intArrayOf(CodecProfileLevel.AV1ProfileMain10),
            ),
        )
        assertTrue(
            CodecCaps.supportsExtensionForMime(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                intArrayOf(CodecProfileLevel.AVCProfileHigh444),
            ),
        )
    }

    @Test fun extBlockEncodesExtraCapsAndPreservesBaseBits() {
        val support = CodecCaps.ProfileSupport(hevc10Bit = true, av1_10Bit = true, avc444 = false)
        val caps = CodecCaps.toCapsBits(support, blockedMask = 0)
        assertEquals(CodecCaps.CAP_HEVC_10BIT or CodecCaps.CAP_AV1_10BIT, caps)

        val ext = InputCodec.extBlock(fps = 90, selfDrawnCursor = true, extraCaps = caps)
        // [0..3]="TLX1", [4]=0x4F, [5]=payload[0] (caps), [8]=flags
        assertEquals(0x4F.toByte(), ext[4])
        assertEquals((0x01 or 0x02 or caps).toByte(), ext[5])
        assertEquals(0x38.toByte(), ext[8]) // wantGcm(0x08) | wantFec(0x10) | serverNotice(0x20)
    }

    @Test fun inputBatchPacksCompactMotionAndTouchChunks() {
        val m = InputCodec.subMotionCompact(0.5f, 0.25f)
        val t = InputCodec.subTouchCompact(InputCodec.TOUCH_DOWN, 1, 0.75f, 0.5f)
        val b = InputCodec.button(1, true)
        val w = InputCodec.subWheelCompact(0f, -1.5f)
        val batches = InputCodec.inputBatchFrames(listOf(m, b, w, t))
        assertEquals(1, batches.size)
        val frame = batches[0]
        assertEquals(InputCodec.MSG_INPUT_BATCH, frame[0])
        assertEquals(m.size + b.size + w.size + t.size, frame[1].toInt() and 0xFF)
    }

    @Test fun blockedCodecMaskDropsFailedHighColorBit() {
        val support = CodecCaps.ProfileSupport(hevc10Bit = true, av1_10Bit = true, avc444 = true)
        val mask = (1 shl StreamDecoder.CODEC_AV1)
        val caps = CodecCaps.toCapsBits(support, blockedMask = mask)
        assertEquals(CodecCaps.CAP_HEVC_10BIT or CodecCaps.CAP_AVC_444, caps)
    }

    @Test fun linkStatsEncodesBigEndianSixBytePayload() {
        val frame = InputCodec.linkStats(rttP95Ms = 260, dropDelta = 3, nackDelta = 515)
        assertEquals(8, frame.size)
        assertEquals(InputCodec.MSG_LINK_STATS.toByte(), frame[0])
        assertEquals(6.toByte(), frame[1])
        assertEquals(0x01.toByte(), frame[2])
        assertEquals(0x04.toByte(), frame[3])
        assertEquals(0x00.toByte(), frame[4])
        assertEquals(0x03.toByte(), frame[5])
        assertEquals(0x02.toByte(), frame[6])
        assertEquals(0x03.toByte(), frame[7])
    }

    @Test fun touchAndWheelFramesEncodeExpectedHeadersAndLengths() {
        val touch = InputCodec.touch(InputCodec.TOUCH_DOWN, 2, 0.25f, 0.75f)
        assertEquals(12, touch.size)
        assertEquals(0x0D.toByte(), touch[0])
        assertEquals(10.toByte(), touch[1])
        assertEquals(InputCodec.TOUCH_DOWN.toByte(), touch[2])
        assertEquals(2.toByte(), touch[3])

        val wheel = InputCodec.wheel(0f, 1.0f)
        assertEquals(10, wheel.size)
        assertEquals(0x0E.toByte(), wheel[0])
        assertEquals(8.toByte(), wheel[1])
    }
}
