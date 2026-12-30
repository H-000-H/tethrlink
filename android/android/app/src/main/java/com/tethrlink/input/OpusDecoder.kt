package com.tethrlink.input

/**
 * Opus 解码（服务端编码，客户端解码）。
 *
 * 对应 `app/src/main/jni/opus_jni.c`：libopus 是纯 C、无依赖，编译成静态库
 * 链接进 `libtethrlink_opus.so`。为什么不用 MediaCodec（平板上确实有
 * `c2.android.opus.decoder`）：
 *   · MediaCodec 是异步排队模型，每帧过一遍框架（BufferQueue + 线程切换），
 *     20ms 一帧的音频会被它加几十毫秒的延迟，而且和视频解码器抢同一套资源；
 *   · libopus 解一帧 25µs，同步调用，没有队列，也不会在老设备上缺席。
 *
 * 采样参数与服务端 `net/opus_codec.hh` 一致：48kHz / 立体声 / 20ms = 960 采样，
 * 解出来 3840 字节 s16le PCM（正好是旧链路 PCM 一块）。
 *
 * 线程约束：一个实例只能在一个线程上用（音频播音线程）；libopus 解码器非线程安全。
 */
class OpusDecoder private constructor(
    private var handle: Long,
) {
    companion object {
        /** 20ms PCM 一块的字节数（48k×2ch×16bit）。 */
        const val PCM_BYTES = 3840

        /**
         * 尝试加载 native 库并创建解码器；库里没有（比如非 arm64 构建）
         * 或创建失败返回 null，调用方应当据此回退到 PCM。
         */
        fun createOrNull(): OpusDecoder? {
            return try {
                System.loadLibrary("tethrlink_opus")
                val h = nativeCreate()
                if (h == 0L) null else OpusDecoder(h)
            } catch (_: Throwable) {
                null
            }
        }

        @JvmStatic private external fun nativeCreate(): Long
        @JvmStatic private external fun nativeDestroy(handle: Long)
        @JvmStatic private external fun nativeDecode(
            handle: Long, packet: ByteArray?, len: Int, out: ByteArray): Int
        @JvmStatic private external fun nativeReset(handle: Long)
    }

    /**
     * 解一帧到 [out]（长度须 >= [PCM_BYTES]）。返回写出的字节数；失败 -1。
     *
     * [packet] 传 null 或 [len] <= 0 走丢包隐藏（PLC）—— 丢包处用解码器
     * 内部状态合成一帧，避免硬断点（"咔哒"声）。
     */
    fun decode(packet: ByteArray?, len: Int, out: ByteArray): Int {
        val h = handle
        if (h == 0L) return -1
        return nativeDecode(h, packet, len, out)
    }

    /** 复位解码器内部状态（重连 / 切流时用，清掉 PLC 与残留信号）。 */
    fun reset() {
        if (handle != 0L) nativeReset(handle)
    }

    fun close() {
        val h = handle
        handle = 0L
        if (h != 0L) nativeDestroy(h)
    }
}
