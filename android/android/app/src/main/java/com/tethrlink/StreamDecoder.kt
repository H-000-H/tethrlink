package com.tethrlink

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.media.MediaCodec
import android.media.MediaFormat
import android.util.Log
import android.view.Surface
import java.util.ArrayDeque
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * TethrLink Stream Decoder (v0.9.1)
 * H.264: MediaCodec async mode with unified drain logic
 * JPEG:  BitmapFactory → onBitmap callback
 */

class StreamDecoder(
    private var surface: Surface,
    val codec: Int,
    private val width: Int,
    private val height: Int,
    private val onBitmap: ((Bitmap) -> Unit)? = null,
    /** 流的目标帧率，用于生成均匀的呈现时间戳。 */
    private val frameRateHz: Int = 60,
    /**
     * 画面节奏模式。
     *  false = 低延迟：帧到即上屏，不做任何缓冲（操作最跟手）
     *  true  = 平滑：压 2 帧再按均匀节拍上屏，把链路抖动摊平（+约 33ms）
     */
    private val smoothMode: Boolean = false,
    private val onCodecError: ((String) -> Unit)? = null,
    /** 等待关键帧期间持续丢弃残缺 P 帧时周期性重发关键帧请求，防止首发 IDR 丢失导致长时定格。 */
    private val onStillWaitingKeyframe: (() -> Unit)? = null,
) {
    companion object {
        const val CODEC_H264 = 1
        const val CODEC_JPEG = 2
        /**
         * H.265(HEVC)。服务端握手报文里就是这一个字节，值 3（1=H.264、2=JPEG）。
         * 平板上有硬件解码器 c2.mtk.hevc.decoder.lowlatency，比软解省一半以上功耗。
         */
        const val CODEC_H265 = 3
        /**
         * AV1（值 4）。服务端输出 OBU 流（av1parse，alignment=tu，一帧一个 AU：
         * 关键帧 AU 自带 OBU_SEQUENCE_HEADER，P 帧不带）。平板有
         * c2.mtk.av1.decoder.lowlatency 硬解，同画质比 HEVC 再省 ~25~35% 码率。
         */
        const val CODEC_AV1 = 4
        private const val TAG = "StreamDecoder"
        // 原值 60：最坏情况下 60 个 NAL × 接近 1MB 的 IDR ≈ 几十 MB 堆积，
        // 弱网 + 高码率时足以触发系统杀后台。降到 24（≈7MB 封顶）依然
        // 足够吸收网络突发；满了 put() 会阻塞读循环，形成天然背压。
        private const val QUEUE_CAPACITY = 24
    }

    @Volatile private var released = false

    /**
     * 是否还在等首个配置（H.264/HEVC 的 SPS/PPS，AV1 的 sequence header）。
     *
     * 原来是**文件级** `@Volatile private var waitingForSps = true`，全进程
     * 共用一份：JPEG→H.265 切换时，前一个会话（H.264/HEVC）把它设成 false 后
     * 新解码器一上来就跳过等待，或者反过来在没收到 SPS 时把切片喂进解码器，
     * 表现是「换编码后前几秒黑屏/花屏，甚至整屏黑」。改成实例字段，每个
     * 解码器各管各的。
     */
    @Volatile private var waitingForSps = true
    /** 丢帧后关门等待下一个关键帧，绝不把断参考链的 P 帧喂给硬解，彻底杜绝弱网花屏。 */
    @Volatile private var waitingForKeyframe = false
    private var keyframeGateDrops = 0
    private var lastKeyframeRetryMs = 0L
    private var mediaCodec: MediaCodec? = null

    /** 调试用：只打印前几帧的 NAL 构成，避免刷屏。 */
    private var diagFrameCount = 0

    // ── 帧计数（给"应用帧率 / 本机丢帧"看板用）────────────────────────────
    // 界面原来只显示"网络收到多少帧"（onDecodedFrame 里 frameCount++），
    // 解码器实际渲染出几帧、有没有丢，完全看不到。这里分开数：
    //   received  —— decodeFrame 被调用（解出来的完整帧送进解码器）
    //   rendered  —— 解码器真正吐出一帧并 releaseOutputBuffer 上屏
    //   dropped   —— 没能进解码器（等 SPS 被丢 / 输入缓冲装不下被丢）
    // 三者对不上就是"帧到了但没显示"的直接证据。
    private val cntReceived = AtomicLong()
    private val cntRendered = AtomicLong()
    private val cntDropped = AtomicLong()

    val receivedFrames: Long get() = cntReceived.get()
    val renderedFrames: Long get() = cntRendered.get()
    val droppedFrames: Long get() = cntDropped.get()

    // ── 呈现时间戳（PTS）─────────────────────────────────────────────────
    // 以前每个输入缓冲的 PTS 直接取 System.nanoTime()，也就是"这一帧什么时候
    // 被喂进解码器"。后果：网络上 3~5 ms 的到达抖动会原样变成呈现抖动 ——
    // 一帧晚到就错过当前 vsync，被 SurfaceFlinger 压成显示 33 ms，看起来
    // 就是"帧率明明是 60，却一顿一顿"。
    // 现在按 1/fps 均匀递增（落后于真实时间时才重新对齐），抖动被吸收进
    // 一帧的余量里，代价是约 +1 帧延迟（16.7 ms），对远程桌面可接受。
    private val frameDurUs: Long = (1_000_000.0 / frameRateHz.coerceAtLeast(1)).toLong()
    private var nextPtsUs: Long = 0L

    // ── 呈现时钟（与上面的 PTS 是两件事）─────────────────────────────────
    // PTS 决定解码器内部的时序；这里决定"这一帧什么时候上屏"。突发到达的
    // 几帧如果都立刻显示，就白白丢了平滑的机会（一帧只停留 0~16ms）。
    // 留 2 帧余量：足以把 20~30ms 的到达抖动摊平，又不至于让人感觉到延迟。
    private val frameDurNs: Long = frameDurUs * 1000L
    // 低延迟模式下余量为 0（帧到即显示）；平滑模式压 2 帧。
    private val minLeadNs: Long = if (smoothMode) frameDurNs * 2 else 0L
    /**
     * 高延迟/高抖动中继自动微平滑开关（由外层根据 RUDP RTT P95 动态切换）：
     * 局域网 / 蜂窝直连（RTT P95 < 80ms）保持关闭，0ms 额外延迟；
     * 高延迟中继（RTT P95 >= 140ms）自动开启 1 帧均匀步调（带 3 帧硬上限防延迟累积），
     * 防止成簇到达的帧堆在同一 VSync 被 SurfaceFlinger 丢弃造成肉眼卡顿。
     */
    @Volatile var adaptiveJitterSmooth: Boolean = false
    private var nextPresentNs: Long = 0L

    /**
     * 解码器是否真的起来了。
     *
     * setupH264Decoder() 失败时只打一行日志（消息还常常是空的），对象照样
     * 可用 —— 帧能读、FPS 能涨，但一帧都不会解码出来。调用方必须检查这个
     * 属性并按连接失败处理，否则界面会永远停在上一帧。
     */
    val isReady: Boolean get() = codec == CODEC_JPEG || mediaCodec != null

    /**
     * 回前台时把新的输出 Surface 接回来。
     *
     * 为什么需要：SurfaceView 退到后台会走 surfaceDestroyed，原来的 Surface
     * 被释放；回前台 surfaceCreated 给的是**另一个** Surface 对象。而
     * `configure(format, surface, …)` 只在构造时绑定一次，之后解码器一直往
     * 那个已经失效的 Surface 上丢帧 —— 解码线程照跑、socket 也连着、FPS 还在
     * 涨，但屏幕上什么都没有。用户看到的就是"明明还连着却黑屏，只能重连"。
     *
     * `setOutputSurface` 是 API 23 引入的，能在不重建解码器（不丢关键帧、
     * 不断流）的前提下换目标。低于 23 只能返回 false，由调用方提示重连。
     */
    fun rebindSurface(newSurface: Surface): Boolean {
        // 注意：这里**不能**一上来就 `if (released) return false`。
        // 退后台时 Surface 被释放，codec 往往抛一个 non-transient 的
        // CodecException，onError 会把 released 置 true —— 那正是我们要救的
        // 场景，不是真的"已释放"。真 release 过的 codec 会在下面
        // setOutputSurface 抛异常，自然返回 false，不会误判。
        if (mediaCodec == null && codec != CODEC_JPEG) return false
        // JPEG 模式是 Canvas 直接画，没有 MediaCodec，换掉引用就够了
        surface = newSurface
        val mc = mediaCodec ?: return true
        if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.M) return false
        return try {
            mc.setOutputSurface(newSurface)
            // 重绑成功说明这条 codec 还活着，把误判的 released 撤回来，
            // 否则后续所有输出帧都会被 `if (released) return` 丢掉。
            released = false
            // 新 Surface 尺寸可能不同，呈现时钟从零开始，避免第一帧被
            // 一个很远的 nextPresentNs 压住
            nextPresentNs = 0L
            Log.i(TAG, "Surface 已重绑（回到前台）")
            true
        } catch (e: Exception) {
            Log.w(TAG, "Surface 重绑失败: ${e.javaClass.simpleName} ${e.message}")
            false
        }
    }

    /**
     * 是否是 HEVC 流。
     *
     * 之所以要单独开个属性：MediaCodec 的回调/辅助函数参数也叫 `codec`
     * （类型是 MediaCodec），在那个作用域里写 `codec == CODEC_H265` 会被
     * 解析成 MediaCodec 与 Int 比较，直接编译不过。用成员属性就没有遮蔽。
     */
    private val isHevc: Boolean get() = codec == CODEC_H265
    /** 是否是 AV1 流（OBU，不是 Annex-B：不分 NAL，整帧 AU 直接喂解码器）。 */
    private val isAv1: Boolean get() = codec == CODEC_AV1

    /**
     * 复用的帧缓冲：解密明文直接落进 [data]，无需切片/重拼即入队，送入
     * MediaCodec 后归还缓冲池，避免每帧分配和 GC 抖动。
     */
    class FrameBuf(initialCap: Int = 64 * 1024) {
        var data: ByteArray = ByteArray(initialCap)
        var len: Int = 0
        var isConfig: Boolean = false
        var isKeyframe: Boolean = false

        fun ensureCapacity(need: Int) {
            if (data.size < need) {
                data = ByteArray(maxOf(need, data.size * 2))
            }
        }
    }

    // 以单一 queueLock 护住两个 ArrayDeque，消除每帧 LinkedBlockingQueue 节点分配与双锁开销；
    // feedLock 串行化 MediaCodec.queueInputBuffer 调用顺序，严格保序喂帧。
    private val queueLock = Object()
    private val feedLock = Any()
    private val nalQueue = ArrayDeque<FrameBuf>(QUEUE_CAPACITY)
    private val framePool = ConcurrentLinkedQueue<FrameBuf>()
    private val poolSize = AtomicInteger(0)
    private val availableIndices = ArrayDeque<Int>(16)

    private fun enqueueFrame(fb: FrameBuf) {
        synchronized(queueLock) {
            // 新关键帧到达时清空队列中积压的过期非配置帧（保留 SPS/PPS），
            // 无论是否开启弱网微平滑都立即让干净的 IDR 上屏，防止旧帧排队延迟滚雪球。
            if (fb.isKeyframe && !fb.isConfig && !smoothMode && nalQueue.isNotEmpty()) {
                val keepCount = nalQueue.size
                for (i in 0 until keepCount) {
                    val queued = nalQueue.removeFirst()
                    if (queued.isConfig) {
                        nalQueue.addLast(queued)
                    } else {
                        cntDropped.incrementAndGet()
                        releaseFrameBuf(queued)
                    }
                }
                queueLock.notifyAll()
            }
            while (nalQueue.size >= QUEUE_CAPACITY && !released) {
                try {
                    queueLock.wait()
                } catch (e: InterruptedException) {
                    releaseFrameBuf(fb)
                    Thread.currentThread().interrupt()
                    return
                }
            }
            if (released) {
                releaseFrameBuf(fb)
                return
            }
            nalQueue.addLast(fb)
        }
        drainQueue()
    }

    fun acquireFrameBuf(minSize: Int): FrameBuf {
        val fb = framePool.poll()
        if (fb != null) {
            poolSize.decrementAndGet()
            fb.ensureCapacity(minSize)
            fb.len = 0
            fb.isConfig = false
            fb.isKeyframe = false
            return fb
        }
        return FrameBuf(maxOf(minSize, 64 * 1024))
    }

    fun releaseFrameBuf(fb: FrameBuf) {
        fb.len = 0
        fb.isConfig = false
        fb.isKeyframe = false
        if (poolSize.get() < QUEUE_CAPACITY + 6) {
            poolSize.incrementAndGet()
            framePool.offer(fb)
        }
    }

    init {
        if (codec == CODEC_H264 || codec == CODEC_H265 || codec == CODEC_AV1) setupVideoDecoder()
    }

    /**
     * 创建硬件解码器。MIME 按 codec 选：video/avc、video/hevc 或 video/av01。
     *
     * 函数名原为 setupH264Decoder，加 H.265 后改名 —— 否则调用处改成
     * `setupH264Decoder()` 起 HEVC 解码器，读代码的人会被误导。
     */
    private fun setupVideoDecoder() {
        if (!surface.isValid) {
            Log.e(TAG, "Surface invalid")
            return
        }
        try {
            val mime = when (codec) {
                CODEC_H265 -> MediaFormat.MIMETYPE_VIDEO_HEVC
                CODEC_AV1  -> MediaFormat.MIMETYPE_VIDEO_AV1
                else       -> MediaFormat.MIMETYPE_VIDEO_AVC
            }
            val format = MediaFormat.createVideoFormat(mime, width, height).apply {
                // Generous input size to prevent overflow/truncation
                setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 1024 * 1024)
                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.M) {
                    setInteger(MediaFormat.KEY_PRIORITY, 0)
                    setInteger(MediaFormat.KEY_OPERATING_RATE, maxOf(frameRateHz * 2, 120))
                }
                // 厂商硬解零缓冲提示（高通 / 联发科 / 通用 C2）；不支持的解码器会在下方 catch 回退标准低延迟配置。
                setInteger("vendor.qti-ext-dec-low-latency.enable", 1)
                setInteger("vendor.rtc-ext-dec-low-latency.enable", 1)
                setInteger("vendor.low-latency.enable", 1)
                setInteger("vdec-lowlatency", 1)
            }

            val mc = MediaCodec.createDecoderByType(mime)

            mc.setCallback(object : MediaCodec.Callback() {

                override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
                    if (released) return
                    synchronized(queueLock) {
                        availableIndices.addLast(index)
                    }
                    drainQueue()
                }

                override fun onOutputBufferAvailable(
                    codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo
                ) {
                    if (released) return
                    try {
                        // ⚠️ 不能用 releaseOutputBuffer(index, true)：那个重载
                        // 是"立刻上屏"，会完全忽略我们喂进去的 PTS。链路上的
                        // 成簇到达（实测每秒有 2~6 帧晚到 40ms 以上、最差
                        // 300ms+）因此会原样变成视觉抖动 —— 帧率显示 60，
                        // 画面却一顿一顿。
                        //
                        // 带时间戳的重载（API 21+）把"何时显示"交给合成器：
                        // 我们按 1/fps 生成一条均匀的呈现时钟，突发到的几帧会
                        // 被摊在接下来的若干 vsync 上显示，视觉上就顺了。
                        // 代价是固定约 2 帧（33ms）的缓冲余量 —— 比"不规律的
                        // 顿挫"划算得多，且只影响呈现，不影响输入延迟。
                        val usePacing = smoothMode || adaptiveJitterSmooth
                        if (!usePacing) {
                            // 低延迟：直接 releaseOutputBuffer(index, true) 立即提交给
                            // SurfaceFlinger 在最近一次 VSync 上屏，避免带时间戳重载偶尔
                            // 错过当前 VSync 窗口引入半帧~1 帧额外排队延迟。
                            nextPresentNs = 0L
                            codec.releaseOutputBuffer(index, true)
                        } else {
                            val nowNs = System.nanoTime()
                            val leadNs = if (smoothMode) minLeadNs else frameDurNs
                            val maxLeadNs = frameDurNs * 3L
                            var target = nextPresentNs
                            if (target == 0L || target < nowNs + leadNs) {
                                target = nowNs + leadNs
                            } else if (target > nowNs + maxLeadNs) {
                                // 硬上限夹紧：防止时钟微偏或突发队列把呈现延迟越滚越大。
                                target = nowNs + maxLeadNs
                            }
                            nextPresentNs = target + frameDurNs
                            codec.releaseOutputBuffer(index, target)
                        }
                        cntRendered.incrementAndGet()
                    } catch (e: Exception) {
                        Log.w(TAG, "Output Error: ${e.message}")
                    }
                }

                override fun onError(codec: MediaCodec, e: MediaCodec.CodecException) {
                    Log.e(TAG, "Codec error: ${e.diagnosticInfo} " +
                            "recoverable=${e.isRecoverable} transient=${e.isTransient}")
                    if (!e.isTransient) {
                        released = true
                        if (cntRendered.get() == 0L) {
                            onCodecError?.invoke(e.diagnosticInfo)
                        }
                    }
                }

                override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
                    Log.i(TAG, "Format changed: $format")
                }
            })

            try {
                mc.configure(format, surface, null, 0)
            } catch (e: Exception) {
                if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.M) {
                    // 部分厂商解码器不认自定义 operating-rate/priority，剥掉后重试默认低延迟配置。
                    val fallback = MediaFormat.createVideoFormat(mime, width, height).apply {
                        setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 1024 * 1024)
                        setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                    }
                    mc.configure(fallback, surface, null, 0)
                } else {
                    throw e
                }
            }
            mc.start()
            mediaCodec = mc
            Log.i(TAG, "async decoder started codec=$codec mime=$mime ${width}x$height")

        } catch (e: Exception) {
            // 带上异常类型：CodecException / IllegalStateException 的 message
            // 经常是 null，只打 e.message 就得到一行空白的 "Setup failed:"，
            // 排查时等于什么信息都没有。
            Log.e(TAG, "Setup failed: ${e.javaClass.simpleName}: ${e.message}")
        }
    }


    /**
     * 读 NAL 单元类型。**H.264 与 HEVC 的位布局不同**：
     *   H.264: nal_unit_type = 首字节 & 0x1F（1..12）
     *   HEVC : nal_unit_type = (首字节 >> 1) & 0x3F（VPS=32 SPS=33 PPS=34）
     * 用错布局会把 PPS/切片判成配置帧，表现是解码器收不到 SPS、画面全黑。
     */
    private fun getNalType(data: ByteArray, offset: Int = 0, limit: Int = data.size): Int {
        val avail = limit - offset
        val off = when {
            avail >= 4 && data[offset] == 0.toByte() && data[offset + 1] == 0.toByte() &&
                data[offset + 2] == 1.toByte() -> offset + 3
            avail >= 5 && data[offset] == 0.toByte() && data[offset + 1] == 0.toByte() &&
                data[offset + 2] == 0.toByte() && data[offset + 3] == 1.toByte() -> offset + 4
            else -> -1
        }
        if (off < 0 || off >= limit) return -1
        val b = data[off].toInt()
        return if (codec == CODEC_H265) (b shr 1) and 0x3F else b and 0x1F
    }

    private fun isConfigNalType(nalType: Int): Boolean =
        if (isHevc) (nalType == 32 || nalType == 33 || nalType == 34)
        else (nalType == 7 || nalType == 8)

    /** RUDP 丢弃整帧或切换通道后调用：关门丢弃残缺参考链的 P 帧，直到下一个干净关键帧重新对齐。 */
    fun onFrameDropped() {
        if (codec == CODEC_JPEG) return
        waitingForKeyframe = true
        keyframeGateDrops = 0
        lastKeyframeRetryMs = System.currentTimeMillis()
    }

    private fun noteWaitingKeyframeDrop() {
        keyframeGateDrops++
        cntDropped.incrementAndGet()
        val now = System.currentTimeMillis()
        if (now - lastKeyframeRetryMs >= 400L) {
            lastKeyframeRetryMs = now
            onStillWaitingKeyframe?.invoke()
        }
    }

    private fun isKeyframeNalType(nalType: Int): Boolean =
        if (isHevc) (nalType in 16..21) else (nalType == 5)
    private fun isVclNalType(nalType: Int): Boolean =
        if (isHevc) (nalType in 0..31) else (nalType in 1..5)

    /**
     * AV1（OBU 流）：关键帧 AU 里一定带 OBU_SEQUENCE_HEADER（type=1），
     * P 帧不带 —— 实测 nvav1enc + av1parse 每帧一个 AU、首 OBU 是
     * OBU_TEMPORAL_DELIMITER(type=2)，关键帧后面紧跟 sequence header。
     *
     * 这里与 tlstream 的 av1_has_seq_header 是同一套判据，改一边要改另一边。
     * OBU 头：forbidden(1) type(4) ext(1) has_size(1) reserved(1)；
     * has_size 时后面跟 leb128 长度，跳过 payload 继续扫。
     */
    private fun av1IsKeyframe(data: ByteArray, size: Int = data.size): Boolean {
        var off = 0
        while (off + 1 < size) {
            val hdr = data[off].toInt() and 0xFF
            val t = (hdr shr 3) and 0x0F
            val ext = (hdr and 0x04) != 0
            val hasSize = (hdr and 0x02) != 0
            if (t == 1) return true
            if (!hasSize) break
            var p = off + 1 + (if (ext) 1 else 0)
            var len = 0
            var shift = 0
            var ok = false
            while (p < size && shift <= 28) {
                val b = data[p++].toInt() and 0xFF
                len = len or ((b and 0x7F) shl shift)
                if ((b and 0x80) == 0) { ok = true; break }
                shift += 7
            }
            if (!ok || p + len > size) break
            off = p + len
        }
        return false
    }

    /** 兼容旧调用点：拷进池化 FrameBuf 后走同一套零拷贝入队。 */
    fun decodeFrame(data: ByteArray) {
        if (released) return
        val fb = acquireFrameBuf(data.size)
        System.arraycopy(data, 0, fb.data, 0, data.size)
        fb.len = data.size
        decodeFrameOwned(fb)
    }

    /**
     * 零拷贝消费已解密进 [fb] 的整帧明文，接管 [fb] 所有权并最终归还池中。
     */
    fun decodeFrameOwned(fb: FrameBuf) {
        if (released) {
            releaseFrameBuf(fb)
            return
        }
        cntReceived.incrementAndGet()
        when (codec) {
            CODEC_H264, CODEC_H265 -> decodeH26xOwned(fb)
            CODEC_AV1 -> decodeAv1Owned(fb)
            CODEC_JPEG -> {
                decodeJpeg(fb.data, fb.len)
                releaseFrameBuf(fb)
            }
            else -> releaseFrameBuf(fb)
        }
    }

    private fun decodeH26xOwned(fb: FrameBuf) {
        val data = fb.data
        val totalLen = fb.len
        try {
            // 快路径：alignment=au 下若首 NAL 就是 VCL slice（约 98% 的 P 帧），
            // 说明本帧没有 SPS/PPS/VPS 配置 NAL，直接零拷贝、零扫描整帧入队。
            val firstType = getNalType(data, 0, totalLen)
            if (isVclNalType(firstType)) {
                if (waitingForSps) {
                    cntDropped.incrementAndGet()
                    releaseFrameBuf(fb)
                    return
                }
                if (waitingForKeyframe) {
                    if (isKeyframeNalType(firstType)) {
                        waitingForKeyframe = false
                        keyframeGateDrops = 0
                    } else {
                        noteWaitingKeyframeDrop()
                        releaseFrameBuf(fb)
                        return
                    }
                }
                if (diagFrameCount++ < 5) {
                    Log.d(TAG, "frame#${diagFrameCount} size=$totalLen fastSlice type=$firstType isHevc=$isHevc")
                }
                fb.isConfig = false
                fb.isKeyframe = isKeyframeNalType(firstType)
                enqueueFrame(fb)
                return
            }

            // 一般路径（IDR / 含 SPS/PPS/VPS / 前置 SEI）：只扫描起止偏移，不 copyOfRange。
            var cap = 8
            var starts = IntArray(cap)
            var count = 0
            var i = 0
            while (i < totalLen - 2) {
                if (data[i] == 0.toByte() && data[i + 1] == 0.toByte()) {
                    val scLen = when {
                        data[i + 2] == 1.toByte() -> 3
                        i < totalLen - 3 && data[i + 2] == 0.toByte() && data[i + 3] == 1.toByte() -> 4
                        else -> 0
                    }
                    if (scLen > 0) {
                        if (count == cap) {
                            cap *= 2
                            starts = starts.copyOf(cap)
                        }
                        starts[count++] = i
                        val nt = getNalType(data, i, totalLen)
                        i += scLen
                        // 遇到第一个 VCL slice 后，同 AU 内不会再有配置 NAL，提前停止扫描余下几百 KB。
                        if (isVclNalType(nt)) break
                        continue
                    }
                }
                i++
            }

            if (count == 0) {
                fb.isConfig = false
                enqueueFrame(fb)
                return
            }

            var hasConfig = false
            var hasKeyframe = false
            var configSize = 0
            var videoSize = 0
            for (j in 0 until count) {
                val s = starts[j]
                val e = if (j + 1 < count) starts[j + 1] else totalLen
                val nt = getNalType(data, s, e)
                if (isConfigNalType(nt)) {
                    hasConfig = true
                    configSize += (e - s)
                } else {
                    if (isKeyframeNalType(nt)) hasKeyframe = true
                    videoSize += (e - s)
                }
            }

            if (diagFrameCount++ < 5) {
                Log.d(TAG, "frame#${diagFrameCount} size=$totalLen nals=$count hasConfig=$hasConfig isHevc=$isHevc")
            }

            if (!hasConfig) {
                if (waitingForSps) {
                    cntDropped.incrementAndGet()
                    releaseFrameBuf(fb)
                    return
                }
                if (waitingForKeyframe) {
                    if (hasKeyframe) {
                        waitingForKeyframe = false
                        keyframeGateDrops = 0
                    } else {
                        noteWaitingKeyframeDrop()
                        releaseFrameBuf(fb)
                        return
                    }
                }
                fb.isConfig = false
                fb.isKeyframe = hasKeyframe
                enqueueFrame(fb)
                return
            }

            if (configSize > 0) {
                val cfgFb = acquireFrameBuf(configSize)
                var off = 0
                for (j in 0 until count) {
                    val s = starts[j]
                    val e = if (j + 1 < count) starts[j + 1] else totalLen
                    if (isConfigNalType(getNalType(data, s, e))) {
                        val l = e - s
                        System.arraycopy(data, s, cfgFb.data, off, l)
                        off += l
                    }
                }
                cfgFb.len = off
                cfgFb.isConfig = true
                enqueueFrame(cfgFb)
            }

            if (videoSize > 0) {
                val passVideo = if (!waitingForKeyframe) {
                    true
                } else if (hasKeyframe) {
                    waitingForKeyframe = false
                    keyframeGateDrops = 0
                    true
                } else {
                    false
                }
                if (passVideo) {
                    val vidFb = acquireFrameBuf(videoSize)
                    var off = 0
                    for (j in 0 until count) {
                        val s = starts[j]
                        val e = if (j + 1 < count) starts[j + 1] else totalLen
                        if (!isConfigNalType(getNalType(data, s, e))) {
                            val l = e - s
                            System.arraycopy(data, s, vidFb.data, off, l)
                            off += l
                        }
                    }
                    vidFb.len = off
                    vidFb.isConfig = false
                    vidFb.isKeyframe = hasKeyframe
                    enqueueFrame(vidFb)
                } else {
                    noteWaitingKeyframeDrop()
                }
            }

            releaseFrameBuf(fb)
        } catch (e: Exception) {
            releaseFrameBuf(fb)
        }
    }

    /**
     * AV1：OBU 流，一帧就是一个完整 access unit（td + [sequence header] + frame），
     * 整帧 AU 直接入队喂解码器。
     */
    private fun decodeAv1Owned(fb: FrameBuf) {
        val key = av1IsKeyframe(fb.data, fb.len)
        if (diagFrameCount++ < 5) {
            Log.d(TAG, "AV1 frame#${diagFrameCount} size=${fb.len} key=$key")
        }
        if (waitingForSps || waitingForKeyframe) {
            if (!key) {
                if (waitingForSps) {
                    cntDropped.incrementAndGet()
                } else {
                    noteWaitingKeyframeDrop()
                }
                releaseFrameBuf(fb)
                return
            } else {
                if (waitingForSps) Log.i(TAG, "AV1 首个关键帧（含 OBU_SEQUENCE_HEADER），开始解码")
                waitingForSps = false
                waitingForKeyframe = false
                keyframeGateDrops = 0
            }
        }
        fb.isConfig = false
        fb.isKeyframe = key
        enqueueFrame(fb)
    }

    private fun drainQueue() {
        val mc = mediaCodec ?: return
        synchronized(feedLock) {
            while (true) {
                val index: Int
                val fb: FrameBuf
                synchronized(queueLock) {
                    if (released || nalQueue.isEmpty() || availableIndices.isEmpty()) return
                    index = availableIndices.removeFirst()
                    fb = nalQueue.removeFirst()
                    queueLock.notifyAll()
                }
                feedInputBuffer(mc, index, fb)
            }
        }
    }

    private fun feedInputBuffer(codec: MediaCodec, index: Int, fb: FrameBuf) {
        try {
            val buf = codec.getInputBuffer(index) ?: return
            if (fb.len > buf.capacity()) {
                cntDropped.incrementAndGet()
                onFrameDropped()
                codec.queueInputBuffer(index, 0, 0, 0, 0)
                return
            }

            buf.clear()
            buf.put(fb.data, 0, fb.len)

            var flags = 0
            if (!isAv1) {
                if (fb.isConfig) {
                    flags = MediaCodec.BUFFER_FLAG_CODEC_CONFIG
                    waitingForSps = false
                    Log.d(TAG, "Queued pure CODEC_CONFIG buffer.")
                } else if (waitingForSps) {
                    cntDropped.incrementAndGet()
                    codec.queueInputBuffer(index, 0, 0, 0, 0)
                    return
                }
            }

            val nowUs = System.nanoTime() / 1000
            val ptsUs = if (!smoothMode) {
                nowUs
            } else when {
                nextPtsUs == 0L -> nowUs
                nextPtsUs > nowUs + 100_000L -> nowUs
                nextPtsUs < nowUs -> nowUs
                else -> nextPtsUs
            }
            nextPtsUs = ptsUs + frameDurUs
            codec.queueInputBuffer(index, 0, fb.len, ptsUs, flags)
        } catch (e: Exception) {
            Log.w(TAG, "Input Error: ${e.message}")
        } finally {
            releaseFrameBuf(fb)
        }
    }

    private fun decodeJpeg(data: ByteArray, len: Int = data.size) {
        BitmapFactory.decodeByteArray(data, 0, len)?.let {
            onBitmap?.invoke(it)
            cntRendered.incrementAndGet()
        } ?: run { cntDropped.incrementAndGet() }
    }

    /**
     * 用新的 Surface 重建解码器。
     *
     * 什么时候必须走这条：退到后台时 Surface 被销毁，部分 ROM 会把绑定在
     * 那个 Surface 上的 MediaCodec 直接打进 **Released** 状态（实测日志
     * `setSurface() is valid only at Executing states; currently at Released`）。
     * 这时 `setOutputSurface` 永远失败，只能重新 create/configure/start。
     *
     * 代价：丢掉已排队的 NAL，得等下一个 IDR 才出画面。服务端 GOP=90，
     * 也就是最多 ~1 秒，比"黑屏到用户手动重连"好得多。
     */
    @Synchronized
    fun restart(newSurface: Surface): Boolean {
        try {
            mediaCodec?.stop()
        } catch (_: Exception) {
        }
        try {
            mediaCodec?.release()
        } catch (_: Exception) {
        }
        mediaCodec = null
        // 队列里是旧 codec 的输入，属于"上一代"数据；留着只会在新 codec 上
        // 解出花屏，直接丢掉等下一个关键帧。
        synchronized(queueLock) {
            while (nalQueue.isNotEmpty()) {
                releaseFrameBuf(nalQueue.removeFirst())
            }
            availableIndices.clear()
            queueLock.notifyAll()
        }
        nextPtsUs = 0L
        nextPresentNs = 0L
        released = false
        // 新解码器没有任何参数集，必须重新等 SPS/PPS（AV1 等 sequence header）
        waitingForSps = true
        waitingForKeyframe = false
        keyframeGateDrops = 0
        surface = newSurface
        setupVideoDecoder()
        val ok = mediaCodec != null
        Log.i(TAG, "解码器已重建：ok=$ok")
        return ok
    }

    fun release() {
        released = true
        synchronized(queueLock) {
            while (nalQueue.isNotEmpty()) {
                releaseFrameBuf(nalQueue.removeFirst())
            }
            availableIndices.clear()
            queueLock.notifyAll()
        }
        try {
            mediaCodec?.stop()
            mediaCodec?.release()
        } catch (e: Exception) {
            Log.w(TAG, "Release Error: ${e.message}")
        }
        mediaCodec = null
    }
}