package com.tethrlink.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class RudpTest {

    private val key = ByteArray(32) { (it + 1).toByte() }

    @Test fun inputStateExtraLandsInHeaderExtraField() {
        val codec = Rudp.Codec(key)
        val state = 0x8000 or 0x0043
        val dg = codec.seal(
            type = Rudp.T_INPUT, flags = 1, seq = 7,
            base = 0, frame = 0, index = 0, total = 0,
            chunk = byteArrayOf(1, 2, 3), extra = state,
        )
        val opened = codec.open(dg, dg.size)
        assertTrue(opened != null)
        assertEquals(state, opened!!.extra)
        assertEquals(0, opened.total)
        assertEquals(3, opened.payloadLen)
    }

    @Test fun earlyNackTriggersImmediatelyOnReorderGapAndLastChunk() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // Frame 1 spanning 6 chunks (total=6)
        val payload = ByteArray(Rudp.MAX_CHUNK * 5 + 100) { (it and 0xFF).toByte() }
        val pkts = sender.fragment(payload, frame = 1)
        assertEquals(6, pkts.size)

        // Deliver chunks 0, 1, 2 — missing 3 — then chunk 4 (gap=1): not immediate yet.
        assertTrue(receiver.feed(pkts[0], pkts[0].size, null).isEmpty())
        assertTrue(receiver.feed(pkts[1], pkts[1].size, null).isEmpty())
        assertTrue(receiver.feed(pkts[2], pkts[2].size, null).isEmpty())
        assertTrue(receiver.feed(pkts[4], pkts[4].size, null).isEmpty())
        assertFalse(receiver.hasImmediateNack())

        // Deliver chunk 5 (FLAG_LAST + maxIndex=5, gap=2 -> sawLast=true): triggers immediate NACK!
        assertTrue(receiver.feed(pkts[5], pkts[5].size, null).isEmpty())
        assertTrue(receiver.hasImmediateNack())

        val nacks = receiver.pendingNacks(now = System.currentTimeMillis())
        assertEquals(1, nacks.size)
        // Once NACK is sent, hasImmediateNack clears until retry interval.
        assertFalse(receiver.hasImmediateNack())

        // Retransmit missing chunk 3 -> frame completes and delivers.
        val resends = sender.onNack(nacks[0], nacks[0].size)
        assertEquals(1, resends.size)
        val out = receiver.feed(resends[0], resends[0].size, null)
        assertEquals(1, out.size)
        assertEquals(payload.size, out[0].len)
        assertTrue(out[0].bytes.copyOf(out[0].len).contentEquals(payload))
    }

    @Test fun earlyNackTriggersOnGap3WithoutLastChunk() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        val payload = ByteArray(Rudp.MAX_CHUNK * 5 + 100) { 0x42 }
        val pkts = sender.fragment(payload, frame = 1)
        assertEquals(6, pkts.size)

        // Deliver chunk 0, skip 1, deliver 2, 3, 4 (maxIndex=4, firstMissing=1 -> gap=3)
        receiver.feed(pkts[0], pkts[0].size, null)
        receiver.feed(pkts[2], pkts[2].size, null)
        receiver.feed(pkts[3], pkts[3].size, null)
        assertFalse(receiver.hasImmediateNack())
        receiver.feed(pkts[4], pkts[4].size, null)
        assertTrue(receiver.hasImmediateNack())
    }

    @Test fun reorderWindowJumpSetsNeedKeyframeAndDropsCleanly() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        val p1 = sender.fragment(ByteArray(128) { 1 }, frame = 1)
        assertEquals(1, receiver.feed(p1[0], p1[0].size, null).size)

        // Skip > MAX_REORDER_FRAMES (64) completely: jump to frame 70
        for (f in 2..69) sender.fragment(ByteArray(128) { f.toByte() }, frame = f)
        val p70 = sender.fragment(ByteArray(128) { 70 }, frame = 70)
        val needKey = BooleanArray(1)
        val out = receiver.feed(p70[0], p70[0].size, needKey)
        assertTrue("Expected needKeyframe when jumping > MAX_REORDER_FRAMES", needKey[0])
        assertEquals(1, out.size)
        assertEquals(70, out[0].frame)
        assertTrue(receiver.droppedFrames >= 68)
    }

    @Test fun completelyLostSinglePacketFrameAdvancesWithoutDeadlockAndTriggersKeyframe() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // Deliver frame 1 cleanly
        val p1 = sender.fragment(ByteArray(64) { 1 }, frame = 1)
        assertEquals(1, receiver.feed(p1[0], p1[0].size, null).size)

        // Frame 2 is completely lost in transit (0 packets reach receiver)
        sender.fragment(ByteArray(64) { 2 }, frame = 2)
        // Frame 3 arrives cleanly right away
        val p3 = sender.fragment(ByteArray(64) { 3 }, frame = 3)
        val needKey1 = BooleanArray(1)
        assertTrue(receiver.feed(p3[0], p3[0].size, needKey1).isEmpty())

        // Simulate time advancing past gapDeadlineMs without using sleep by inspecting pendingNacks
        // and calling with future timestamp
        val unblocked = ArrayList<Rudp.Assembled>(2)
        val needKey2 = BooleanArray(1)
        val futureNow = System.currentTimeMillis() + Rudp.FRAME_DEADLINE_MS + 50L
        receiver.pendingNacks(now = futureNow, needKeyframe = needKey2, unblockedOut = unblocked)
        assertTrue("Expected needKeyframe when frame 2 hole is skipped", needKey2[0])
        assertEquals(1, unblocked.size)
        assertEquals(3, unblocked[0].frame)
        assertTrue(receiver.droppedFrames >= 1)
    }

    @Test fun stalledOldFrameDoesNotSilentlyDropNewerCompleteFrame() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // Frame 1 complete
        val p1 = sender.fragment(ByteArray(64) { 1 }, frame = 1)
        assertEquals(1, receiver.feed(p1[0], p1[0].size, null).size)

        // Frame 2 loses chunk 0 (only chunk 1 delivered) -> stalled
        val p2 = sender.fragment(ByteArray(Rudp.MAX_CHUNK + 64) { 2 }, frame = 2)
        assertTrue(receiver.feed(p2[1], p2[1].size, null).isEmpty())

        // Frame 3 arrives completely right behind frame 2
        val p3 = sender.fragment(ByteArray(64) { 3 }, frame = 3)
        assertTrue(receiver.feed(p3[0], p3[0].size, null).isEmpty())

        // After frameDeadlineMs, pendingNacks must drop frame 2, signal needKeyframe, and unblock frame 3
        val unblocked = ArrayList<Rudp.Assembled>(2)
        val needKey = BooleanArray(1)
        val expiredNow = System.currentTimeMillis() + Rudp.FRAME_DEADLINE_MS + 50L
        receiver.pendingNacks(now = expiredNow, needKeyframe = needKey, unblockedOut = unblocked)
        assertTrue(needKey[0])
        assertEquals(1, unblocked.size)
        assertEquals(3, unblocked[0].frame)
    }

    @Test fun outOfOrderMultiFrameInsertsSortedAndDrainsInOrder() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        val f1 = sender.fragment(ByteArray(32) { 11 }, frame = 1)
        val f2 = sender.fragment(ByteArray(Rudp.MAX_CHUNK + 10) { 22 }, frame = 2)
        val f3 = sender.fragment(ByteArray(32) { 33 }, frame = 3)

        // Prime with frame 1
        assertEquals(1, receiver.feed(f1[0], f1[0].size, null).size)
        // Frame 3 arrives BEFORE frame 2
        assertTrue(receiver.feed(f3[0], f3[0].size, null).isEmpty())
        // Partial frame 2 arrives (chunk 1 of 2 -> triggers immediate NACK via sealNack)
        assertTrue(receiver.feed(f2[1], f2[1].size, null).isEmpty())
        assertTrue(receiver.hasImmediateNack())
        val nacks = receiver.pendingNacks(now = System.currentTimeMillis())
        assertEquals(1, nacks.size)
        val resends = sender.onNack(nacks[0], nacks[0].size)
        assertEquals(1, resends.size)

        // Completing frame 2 must drain both frame 2 and frame 3 in strict order
        val out = receiver.feed(resends[0], resends[0].size, null)
        assertEquals(2, out.size)
        assertEquals(2, out[0].frame)
        assertEquals(3, out[1].frame)
    }

    @Test fun fecRecoversMissingDataChunkWithoutNack() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // Frame payload spanning 5 chunks (last chunk partial)
        val raw = ByteArray(Rudp.MAX_CHUNK * 4 + 321) { ((it * 31) and 0xFF).toByte() }
        val pkts = sender.fragmentWithFec(raw, frame = 1, groupChunks = 8)
        assertEquals(6, pkts.size) // 5 DATA + 1 FEC

        // Drop chunk index 2 (middle) and feed remaining 4 DATA + FEC
        var assembled: Rudp.Assembled? = null
        for ((idx, dg) in pkts.withIndex()) {
            if (idx == 2) continue
            val res = receiver.feed(dg, dg.size, null)
            if (res.isNotEmpty()) assembled = res[0]
        }
        assertTrue(assembled != null)
        assertEquals(raw.size, assembled!!.len)
        for (i in raw.indices) {
            assertEquals("mismatch at $i", raw[i], assembled.bytes[i])
        }
        assertEquals(1L, receiver.fecRecovered)
    }

    @Test fun fecRecoversOutOfOrderMissingLastPartialChunk() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        val raw = ByteArray(Rudp.MAX_CHUNK * 2 + 123) { ((it + 17) and 0xFF).toByte() }
        val pkts = sender.fragmentWithFec(raw, frame = 1, groupChunks = 8)
        assertEquals(4, pkts.size) // 3 DATA + 1 FEC

        // Feed FEC BEFORE chunk 0 & 1, dropping last partial chunk (index 2)
        assertTrue(receiver.feed(pkts[3], pkts[3].size, null).isEmpty())
        assertTrue(receiver.feed(pkts[0], pkts[0].size, null).isEmpty())
        val res = receiver.feed(pkts[1], pkts[1].size, null)
        assertEquals(1, res.size)
        assertEquals(raw.size, res[0].len)
        for (i in raw.indices) {
            assertEquals("mismatch at $i", raw[i], res[0].bytes[i])
        }
    }

    @Test fun pendingNacksCoversMultipleIncompleteFrames() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // Two 2-chunk frames, both lose chunk 0 (only chunk 1 arrives -> earlyTrigger true)
        val f1 = sender.fragment(ByteArray(Rudp.MAX_CHUNK + 64) { 1 }, frame = 1)
        val f2 = sender.fragment(ByteArray(Rudp.MAX_CHUNK + 64) { 2 }, frame = 2)
        assertTrue(receiver.feed(f1[1], f1[1].size, null).isEmpty())
        assertTrue(receiver.feed(f2[1], f2[1].size, null).isEmpty())

        val nacks = receiver.pendingNacks(now = System.currentTimeMillis() + Rudp.NACK_GRACE_MS + 5)
        assertEquals(2, nacks.size)
    }

    @Test fun siphash24MatchesReferenceVector() {
        val sipKey = ByteArray(16) { it.toByte() }
        val sipMsg = ByteArray(15) { it.toByte() }
        val hash = Rudp.siphash24(sipKey, sipMsg)
        assertEquals(0xa129ca6149be45e5UL.toLong(), hash)
    }

    @Test fun fastMacRoundTripAndControlCompat() {
        val fast = Rudp.Codec(key, fastMac = true)
        val classic = Rudp.Codec(key, fastMac = false)
        val payload = ByteArray(100) { (it * 5).toByte() }

        val dataPkt = fast.seal(Rudp.T_DATA, Rudp.FLAG_LAST, 11, 10, 4, 1, 2, payload)
        val opened = fast.open(dataPkt, dataPkt.size)
        assertTrue(opened != null)
        assertEquals(4, opened!!.frame)
        assertEquals(11, opened.seq)

        val tampered = dataPkt.copyOf()
        tampered[14] = (tampered[14].toInt() xor 1).toByte()
        assertTrue(fast.open(tampered, tampered.size) == null)

        // Control / T_INPUT packets stay 100% HMAC-SHA256 compatible with classic Codec
        val inputPkt = fast.seal(Rudp.T_INPUT, 1, 1, 0, 0, 0, 0, payload)
        assertTrue(classic.open(inputPkt, inputPkt.size) != null)
    }

    @Test fun bitsetNackAndFecAcross64ChunkWordBoundary() {
        val sender = Rudp.Sender(key)
        val receiver = Rudp.Receiver(key)

        // 72 chunks (crosses the 64-bit LongArray word boundary at index 63 -> 64)
        val raw = ByteArray(Rudp.MAX_CHUNK * 71 + 777) { ((it * 19 + 7) and 0xFF).toByte() }
        val pkts = sender.fragmentWithFec(raw, frame = 1, groupChunks = 8)
        val dataCount = 72
        assertEquals(dataCount + 9, pkts.size) // 72 DATA + 9 FEC groups

        // Drop chunk 63 (last bit of word 0, recovered by FEC group 7: 56..63),
        // and drop BOTH chunks 64 & 65 (first bits of word 1, so FEC group 8 cannot recover -> must NACK!)
        for (i in 0 until pkts.size) {
            if (i == 63 || i == 64 || i == 65) continue
            assertTrue(receiver.feed(pkts[i], pkts[i].size, null).isEmpty())
        }
        // Chunk 63 must have been recovered via 64-bit bitset + 64-bit XOR FEC
        assertEquals(1L, receiver.fecRecovered)

        // NACK must report ONLY chunks 64 & 65 (and NOT 63 or any other chunk)
        val nacks = receiver.pendingNacks(now = System.currentTimeMillis() + 50L)
        assertEquals(1, nacks.size)
        val resends = sender.onNack(nacks[0], nacks[0].size)
        assertEquals(2, resends.size)

        // Feeding chunk 64 lets FEC group 8 (64..71) recover chunk 65 immediately or feeding both completes frame!
        val out = ArrayList<Rudp.Assembled>(1)
        for (dg in resends) {
            out.addAll(receiver.feed(dg, dg.size, null))
        }
        assertEquals(1, out.size)
        assertEquals(raw.size, out[0].len)
        for (i in raw.indices) {
            assertEquals("mismatch at $i", raw[i], out[0].bytes[i])
        }
    }
}
