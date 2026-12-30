// Opus 解码 JNI 桥（Android）。
//
// 只暴露解码：服务端编码，客户端解码。libopus 是纯 C、无外部依赖，
// 编译成静态库后直接链接进 libtethrlink_opus.so。
//
// 为什么用 JNI 而不是 MediaCodec：平板上的 c2.android.opus.decoder 是
// 异步/排队模型，每帧要过一遍 Android 编解码框架（BufferQueue + 线程
// 切换），20ms 一帧的音频用它会引入额外延迟与抖动；而且老设备未必有
// 这个 codec。libopus 直接解一帧 25µs，没有队列。

#include <jni.h>

#include <opus/opus.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>

#define SAMPLE_RATE 48000
#define CHANNELS 2
#define FRAME_SAMPLES 960 /* 20ms */
#define PCM_BYTES (FRAME_SAMPLES * CHANNELS * 2)

JNIEXPORT jlong JNICALL
Java_com_tethrlink_input_OpusDecoder_nativeCreate(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    int err = 0;
    OpusDecoder *d = opus_decoder_create(SAMPLE_RATE, CHANNELS, &err);
    if (d == NULL || err != OPUS_OK) {
        if (d != NULL) opus_decoder_destroy(d);
        return 0;
    }
    return (jlong)(intptr_t)d;
}

JNIEXPORT void JNICALL
Java_com_tethrlink_input_OpusDecoder_nativeDestroy(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    if (handle != 0) {
        opus_decoder_destroy((OpusDecoder *)(intptr_t)handle);
    }
}

// 解一帧到 out（长度须 >= PCM_BYTES）。返回写出的字节数；失败 -1。
// packet == null 或 len == 0 走 PLC（丢包隐藏），由 libopus 合成一帧。
JNIEXPORT jint JNICALL
Java_com_tethrlink_input_OpusDecoder_nativeDecode(JNIEnv *env, jclass cls, jlong handle,
                                                  jbyteArray packet, jint len,
                                                  jbyteArray out) {
    (void)cls;
    if (handle == 0 || out == NULL) return -1;
    if ((*env)->GetArrayLength(env, out) < PCM_BYTES) return -1;

    OpusDecoder *d = (OpusDecoder *)(intptr_t)handle;
    jbyte *outPtr = (*env)->GetPrimitiveArrayCritical(env, out, NULL);
    if (outPtr == NULL) return -1;

    int n = -1;
    if (packet == NULL || len <= 0) {
        n = opus_decode(d, NULL, 0, (opus_int16 *)outPtr, FRAME_SAMPLES, 0);
    } else {
        if ((*env)->GetArrayLength(env, packet) < len) {
            (*env)->ReleasePrimitiveArrayCritical(env, out, outPtr, JNI_ABORT);
            return -1;
        }
        jbyte *pktPtr = (*env)->GetPrimitiveArrayCritical(env, packet, NULL);
        if (pktPtr == NULL) {
            (*env)->ReleasePrimitiveArrayCritical(env, out, outPtr, JNI_ABORT);
            return -1;
        }
        n = opus_decode(d, (const unsigned char *)pktPtr, len, (opus_int16 *)outPtr,
                        FRAME_SAMPLES, 0);
        (*env)->ReleasePrimitiveArrayCritical(env, packet, pktPtr, JNI_ABORT);
    }

    /* 短帧（n < FRAME_SAMPLES，例如 10ms 包）时把剩余部分补零，保证
       输出始终是 20ms 一整块，播放端不需要处理变长。 */
    if (n > 0 && n < FRAME_SAMPLES) {
        memset(outPtr + n * CHANNELS * 2, 0, (size_t)(FRAME_SAMPLES - n) * CHANNELS * 2);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, out, outPtr, 0);
    if (n <= 0) return -1;
    return n * CHANNELS * 2;
}

// 解码器复位（重连时清掉 PLC 内部状态）。
JNIEXPORT void JNICALL
Java_com_tethrlink_input_OpusDecoder_nativeReset(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    if (handle != 0) {
        /* libopus 没有 opus_decoder_reset()，复位走 ctl 的 OPUS_RESET_STATE */
        opus_decoder_ctl((OpusDecoder *)(intptr_t)handle, OPUS_RESET_STATE);
    }
}

// 将当前热路径线程的 Linux timer_slack 压低至 1ns，消除 futex/poll 50µs 唤醒合并。
JNIEXPORT jint JNICALL
Java_com_tethrlink_net_KernelTune_nativeSetTimerSlackMin(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
}
