package com.tethrlink.input

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRouting
import android.media.AudioTrack
import android.os.Build
import java.io.DataInputStream
import java.net.Socket
import java.security.SecureRandom
import kotlin.concurrent.thread

/**
 * 接收电脑声音并播放。
 *
 * 走独立端口（视频端口 + 1），协议和视频一样是 v5 加密帧：
 *   客户端 → "TLAU1" + client_nonce(16)
 *   服务端 → server_nonce(16)
 *   之后   → len(4) | iv(12) | tag(16) | ct，ct 是 20ms 的 PCM
 *
 * 为什么独立端口：视频帧头没有 type 字段，往同一连接里塞音频就得改协议，
 * 而视频刚稳定，不值得为声音冒险。
 */
class AudioPlayer(
    private val host: String,
    private val port: Int,
    private val psk: String,
    private val onLog: (String) -> Unit,
) {
    private companion object {
        const val SAMPLE_RATE = 48000
        const val CHUNK_FRAMES = 960          // 20ms @ 48kHz
        const val CHUNK_BYTES = 3840          // 20ms 48k 立体声 s16
        const val MAGIC = "TLAU1"
        /** TLAU2 = 客户端能解 Opus（见 server-cpp/net/aux_channel.hh 的能力协商注释）。 */
        const val MAGIC_OPUS = "TLAU2"
        /** Opus 单帧压缩后上限（96kbps 20ms ≈ 240B，留足余量给 VBR 尖峰）。 */
        const val OPUS_MAX_PACKET = 1500
    }

    @Volatile private var running = false
    @Volatile private var routingChanged = false
    private var muted = false
    private var writtenBytes = 0L
    private var prevPlayedBytes = 0L
    private var droppedChunks = 0
    private var chunks = 0
    private var peak = 0
    private var socket: Socket? = null
    private var track: AudioTrack? = null
    private var routingListener: Any? = null
    /** 当前会话的 Opus 解码器（null = 服务端/本端未协商 Opus，走 PCM）。 */
    @Volatile private var opusDec: OpusDecoder? = null

    fun start() {
        if (running) return
        running = true
        thread(name = "tl-audio", isDaemon = true) { runLoop() }
    }

    /** 静音/取消静音。只改播放音量，不中断音频流（断流再开会有一大段延迟）。 */
    fun setMuted(muted: Boolean) {
        this.muted = muted
        runCatching { track?.setVolume(if (muted) 0f else 1f) }
    }

    fun isMuted(): Boolean = muted

    /** 释放跟踪：必须先 flush，否则缓冲里剩下的音频会被一次性放出来。 */
    private fun releaseTrack() {
        runCatching {
            track?.let { t ->
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
                    (routingListener as? AudioRouting.OnRoutingChangedListener)?.let { l ->
                        runCatching { t.removeOnRoutingChangedListener(l) }
                    }
                }
                routingListener = null
                val played = (t.playbackHeadPosition.toLong() and 0xFFFFFFFFL) * 4L
                val queuedMs = ((writtenBytes - played).coerceAtLeast(0) * 1000L) / 192000L
                android.util.Log.i("TethrLink", "音频停止：积压 ${queuedMs}ms（这就是感知延迟）")
                t.setVolume(0f)
                t.pause()
                t.flush()
                t.stop()
                t.release()
            }
        }
        track = null
    }

    /**
     * 创建低延迟 AudioTrack（同时用于首连与耳机插拔/蓝牙后期连接后的无缝重建）：
     *   1. USAGE_GAME 绕过 ColorOS/Dolby 音乐后处理 DSP 并触发蓝牙低延迟模式；
     *   2. 优先让 AudioTrack.Builder 走 FastMixer 原生最小缓冲，API 24+ 压紧写入窗口到 40ms，
     *      API 31+ 把起播阈值压到 20ms；
     *   3. 监听 OnRoutingChangedListener：后期连蓝牙耳机/拔插耳机触发 AudioFlinger 重建轨道
     *      并重置 playbackHeadPosition 时，立即安全重建并重置 writtenBytes，彻底杜绝无声锁死。
     */
    private fun buildTrack(): AudioTrack {
        val attrs = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_GAME)
            .setContentType(AudioAttributes.CONTENT_TYPE_UNKNOWN)
            .build()
        val fmt = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(SAMPLE_RATE)
            .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
            .build()
        // 显式给 4 块（80ms = 3840 帧）作为低延迟抖动缓冲容量：
        // 不传 bufferSize 时 FastMixer 默认只给 512 帧（10.6ms），比单块 20ms Opus 帧还短，
        // 必然频繁触发硬件 underrun 产生细微电流/爆音；80ms 仍保持 FastMixer 低延迟且能平稳吸收 Wi-Fi 抖动。
        val desiredCapBytes = CHUNK_BYTES * 4
        val t = try {
            AudioTrack.Builder()
                .setAudioAttributes(attrs)
                .setAudioFormat(fmt)
                .setBufferSizeInBytes(desiredCapBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .build()
        } catch (_: Throwable) {
            val minBuf = AudioTrack.getMinBufferSize(
                SAMPLE_RATE,
                AudioFormat.CHANNEL_OUT_STEREO,
                AudioFormat.ENCODING_PCM_16BIT,
            )
            AudioTrack.Builder()
                .setAudioAttributes(attrs)
                .setAudioFormat(fmt)
                .setBufferSizeInBytes(maxOf(minBuf, desiredCapBytes))
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .build()
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            // 活动写入窗口设为 80ms（4 块）：既防止蓝牙 A2DP 攒满 200ms，又给足 Wi-Fi 抖动余量实现零 underrun
            val wantFrames = minOf(t.bufferCapacityInFrames, CHUNK_FRAMES * 4)
            if (wantFrames >= CHUNK_FRAMES * 2) {
                runCatching { t.setBufferSizeInFrames(wantFrames) }
            }
            val initialDevId = runCatching { t.routedDevice?.id ?: -1 }.getOrDefault(-1)
            var lastDevId = initialDevId
            val listener = AudioRouting.OnRoutingChangedListener { router ->
                val newId = runCatching { router?.routedDevice?.id ?: -1 }.getOrDefault(-1)
                if (newId != -1 && lastDevId != -1 && newId != lastDevId) {
                    android.util.Log.i("TethrLink", "音频: 路由变化 $lastDevId -> $newId，标记重建轨道")
                    routingChanged = true
                }
                if (newId != -1) lastDevId = newId
            }
            routingListener = listener
            runCatching { t.addOnRoutingChangedListener(listener, null) }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // 攒满 2 块（40ms）后起播：彻底消除首块刚写完就因网络 22ms 抖动欠载产生的电流声
            val startFrames = minOf(t.bufferSizeInFrames, CHUNK_FRAMES * 2).coerceAtLeast(CHUNK_FRAMES)
            runCatching { t.setStartThresholdInFrames(startFrames) }
        }
        android.util.Log.i("TethrLink",
            "音频: AudioTrack cap=${t.bufferCapacityInFrames}f buf=${t.bufferSizeInFrames}f " +
            "(${t.bufferSizeInFrames * 1000 / SAMPLE_RATE}ms) perf=${t.performanceMode}")
        writtenBytes = 0L
        prevPlayedBytes = 0L
        routingChanged = false
        track = t
        t.setVolume(if (muted) 0f else 1f)
        t.play()
        return t
    }

    fun stop() {
        running = false
        runCatching { socket?.close() }
        // 断开时**必须先 flush 再 release**：直接 stop 会把缓冲区里
        // 剩下的音频一次性播出来 —— 就是"按 END 时突然一段很响的声音"。
        releaseTrack()
        socket = null
    }

    private fun runLoop() {
        try {
            com.tethrlink.net.KernelTune.tuneThread(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO)
            android.util.Log.i("TethrLink", "音频: 连接 $host:$port")
            // 握手魔数同时兼作能力协商：先试 TLAU2（Opus）；若服务端不支持 Opus
            // （如 Windows WASAPI 裸 PCM 服务端）会在握手阶段直接关闭连接（EOF），
            // 这里按 aux_channel.hh 协议自动退回 TLAU1（裸 48kHz PCM）重连一次。
            val tryOpus = OpusDecoder.createOrNull()
            var s: Socket? = null
            var input: DataInputStream? = null
            var clientNonce = ByteArray(16)
            var serverNonce = ByteArray(16)
            var activeOpus: OpusDecoder? = tryOpus

            fun dialAndHandshake(useOpus: Boolean): Boolean {
                val sock = Socket(host, port).apply {
                    tcpNoDelay = true
                    runCatching { receiveBufferSize = 8192 }
                    runCatching { trafficClass = 0xB8 }
                }
                socket = sock
                val out = sock.getOutputStream()
                val inp = DataInputStream(sock.getInputStream())
                val cn = ByteArray(16).also { SecureRandom().nextBytes(it) }
                out.write((if (useOpus) MAGIC_OPUS else MAGIC).toByteArray())
                out.write(cn)
                out.flush()
                val sn = ByteArray(16)
                return try {
                    inp.readFully(sn)
                    s = sock
                    input = inp
                    clientNonce = cn
                    serverNonce = sn
                    true
                } catch (_: java.io.EOFException) {
                    runCatching { sock.close() }
                    socket = null
                    false
                }
            }

            if (tryOpus != null) {
                if (!dialAndHandshake(true)) {
                    android.util.Log.i("TethrLink", "音频: 服务端不支持 Opus (TLAU2)，自动回退 PCM (TLAU1)")
                    runCatching { tryOpus.close() }
                    activeOpus = null
                    if (!running || !dialAndHandshake(false)) {
                        throw java.io.EOFException("TLAU1 handshake failed")
                    }
                }
            } else {
                if (!dialAndHandshake(false)) {
                    throw java.io.EOFException("TLAU1 handshake failed")
                }
            }

            val conn = s!!
            val connIn = input!!
            val crypto = FrameCrypto(psk, clientNonce, serverNonce)
            opusDec = activeOpus
            if (activeOpus != null) {
                android.util.Log.i("TethrLink", "音频: 协商 Opus 解码")
            } else {
                android.util.Log.i("TethrLink", "音频: 使用 48kHz PCM (TLAU1)")
            }

            var t = buildTrack()
            onLog("音频已连接")

            conn.soTimeout = 4000      // 4 秒超时，覆盖静音间隔与短时 Wi-Fi 抖动
            // 读缓冲要能装下最大的帧：Opus 时载荷是压缩后的小包（≤1.5KB），
            // PCM 时是 3840。按 PCM 大小分配，两种模式共用。
            val buf = ByteArray(4 + 12 + 16 + CHUNK_BYTES)
            // 解密输出也复用（旧路径 crypto.open 每 20ms new 一个 ByteArray）
            val pcmBuf = ByteArray(CHUNK_BYTES)
            // Opus 帧解密后的临时载荷（≤1.5KB）
            val opusBuf = ByteArray(OPUS_MAX_PACKET)
            var recv = 0; var fail = 0; var wrote = 0
            var needFadeIn = false
            var lastReport = System.currentTimeMillis()

            while (running) {
                val len = try {
                    connIn.readInt()
                } catch (e: java.net.SocketTimeoutException) {
                    // 4 秒没数据：不一定出错（音源可能静音/暂停），只记录不退出
                    if (System.currentTimeMillis() - lastReport > 3000) {
                        android.util.Log.i("TethrLink",
                            "音频: 收=$recv 解密失败=$fail 已写=$wrote（无数据保活）")
                        lastReport = System.currentTimeMillis()
                    }
                    continue
                }
                if (len <= 28 || len > buf.size) break
                var got = 0
                while (got < len && running) {
                    val r = try {
                        connIn.read(buf, got, len - got)
                    } catch (_: java.net.SocketTimeoutException) {
                        continue
                    }
                    if (r <= 0) {
                        got = -1
                        break
                    }
                    got += r
                }
                if (got < len) break
                recv++

                // 解密目标：Opus 时解到 opusBuf（小包），PCM 时直接解到 pcmBuf。
                val dec = opusDec
                val plainBuf = if (dec != null) opusBuf else pcmBuf
                val plainLen = crypto.openInto(buf, len, plainBuf)
                if (plainLen < 0) {
                    fail++
                } else {
                    val pcmLen: Int
                    val pcm: ByteArray
                    if (dec != null) {
                        // 静音 DTX 保活包（1 字节 0x00）：跳过 Opus 解码避免触发 PLC。
                        if (plainLen == 1) continue
                        // Opus 包 → 解码成 3840 字节 PCM。解码失败（坏包）时
                        // 用 PLC 补一帧，保持播放节奏不断。
                        val n = dec.decode(opusBuf, plainLen, pcmBuf)
                        if (n <= 0) {
                            fail++
                            val plc = dec.decode(null, 0, pcmBuf)
                            if (plc <= 0) continue
                            pcmLen = plc
                        } else {
                            pcmLen = n
                        }
                        pcm = pcmBuf
                    } else {
                        pcmLen = plainLen
                        pcm = pcmBuf
                    }
                    // 蓝牙耳机后期连接 / 拔插耳机时 Android 会销毁 FastMixer 轨道并把
                    // playbackHeadPosition 清零；此处立刻重建低延迟轨道避免永久丢块无声。
                    if (routingChanged || t.state != AudioTrack.STATE_INITIALIZED) {
                        android.util.Log.i("TethrLink", "音频: 检测到输出设备切换，重建 AudioTrack")
                        releaseTrack()
                        t = buildTrack()
                    }

                    // 实时追帧（平衡零爆音与低延迟）：
                    // 1. 仅当内核 TCP 接收缓冲囤积 ≥8 帧 Opus（≥2200B，约 160ms 真拥塞）或 ≥5 帧 PCM 时才丢帧追前沿，
                    //    避免正常 40-60ms Wi-Fi 微突发误丢块造成波形断裂电流声；
                    // 2. 写入一律用 WRITE_BLOCKING 保证每块 20ms 完整写入，绝不用 NON_BLOCKING 把一帧拦腰截断；
                    // 3. 若真的丢过块或重建轨道，对下一块前 3ms（144 帧）做线性淡入消除咔哒声。
                    val sockBacklogThreshold = if (dec != null) 2200 else CHUNK_BYTES * 5
                    val sockBehind = runCatching { connIn.available() >= sockBacklogThreshold }
                        .getOrDefault(false)
                    val playedBytes = (t.playbackHeadPosition.toLong() and 0xFFFFFFFFL) * 4L
                    if (playedBytes < prevPlayedBytes) {
                        android.util.Log.i("TethrLink",
                            "音频: playbackHead 重置 ($prevPlayedBytes -> $playedBytes)，重同步积压计数")
                        writtenBytes = playedBytes
                        needFadeIn = true
                    }
                    prevPlayedBytes = playedBytes
                    var queued = (writtenBytes - playedBytes).coerceAtLeast(0L)
                    if (playedBytes > 0 && queued > CHUNK_BYTES * 25L) {
                        android.util.Log.i("TethrLink",
                            "音频: 检测到输出切换引发的异常积压 ${queued * 1000L / 192000L}ms，重同步轨道")
                        writtenBytes = playedBytes
                        queued = 0L
                        needFadeIn = true
                    }
                    val activeBufBytes = (t.bufferSizeInFrames.toLong() * 4L)
                        .coerceIn(CHUNK_BYTES * 4L, CHUNK_BYTES * 6L)
                    val maxQueuedBytes = activeBufBytes + CHUNK_BYTES * 2L
                    if (sockBehind || (playedBytes > 0 && queued > maxQueuedBytes)) {
                        droppedChunks++
                        needFadeIn = true
                    } else {
                        if (needFadeIn && pcmLen >= 576) {
                            // 3ms（144 立体声帧 = 576B）平滑淡入，彻底消除不连续跳变爆音
                            val fadeFrames = 144
                            for (f in 0 until fadeFrames) {
                                val gain = f.toFloat() / fadeFrames
                                val off = f * 4
                                val l = ((pcm[off].toInt() and 0xFF) or (pcm[off + 1].toInt() shl 8)).toShort()
                                val r = ((pcm[off + 2].toInt() and 0xFF) or (pcm[off + 3].toInt() shl 8)).toShort()
                                val nl = (l * gain).toInt()
                                val nr = (r * gain).toInt()
                                pcm[off] = (nl and 0xFF).toByte()
                                pcm[off + 1] = ((nl shr 8) and 0xFF).toByte()
                                pcm[off + 2] = (nr and 0xFF).toByte()
                                pcm[off + 3] = ((nr shr 8) and 0xFF).toByte()
                            }
                            needFadeIn = false
                        }
                        var n = t.write(pcm, 0, pcmLen, AudioTrack.WRITE_BLOCKING)
                        if (n == AudioTrack.ERROR_DEAD_OBJECT
                            || n == AudioTrack.ERROR_INVALID_OPERATION) {
                            android.util.Log.i("TethrLink",
                                "音频: AudioTrack write 返回 $n（设备切换失效），立即重建")
                            releaseTrack()
                            t = buildTrack()
                            n = t.write(pcm, 0, pcmLen, AudioTrack.WRITE_BLOCKING)
                        }
                        if (n > 0) {
                            writtenBytes += n
                            wrote++
                        } else {
                            droppedChunks++
                            needFadeIn = true
                        }
                    }
                    chunks++
                    for (i in 0 until pcmLen step 2) {
                        val v = ((pcm[i].toInt() and 0xFF) or (pcm[i + 1].toInt() shl 8))
                        val a = if (v > 32767) 65536 - v else if (v < -32768) -v else kotlin.math.abs(v)
                        if (a > peak) peak = a
                    }
                }
                val now = System.currentTimeMillis()
                if (now - lastReport >= 1000) {
                    val curPlayed = (t.playbackHeadPosition.toLong() and 0xFFFFFFFFL) * 4L
                    val qMs = ((writtenBytes - curPlayed).coerceAtLeast(0L) * 1000L) / 192000L
                    android.util.Log.i("TethrLink",
                        "音频: 收=$recv 解密失败=$fail 已写=$wrote 丢块=$droppedChunks 积压=${qMs}ms 峰值=$peak")
                    lastReport = now
                    peak = 0
                }
            }
        } catch (e: Exception) {
            android.util.Log.i("TethrLink", "音频失败: ${e.javaClass.simpleName} ${e.message}")
            if (running) onLog("音频中断：${e.javaClass.simpleName}")
        } finally {
            running = false
            // 走同一条释放路径：异常断开时也不能把缓冲留在那里
            releaseTrack()
            runCatching { opusDec?.close() }
            opusDec = null
            runCatching { socket?.close() }
            socket = null
        }
    }
}
