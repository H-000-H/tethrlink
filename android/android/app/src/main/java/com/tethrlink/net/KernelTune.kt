package com.tethrlink.net

import android.os.Process

/**
 * 热路径线程的内核与调度优先级调优：
 *   1. 通过 `android.os.Process.setThreadPriority` 提升到实时音频/紧急显示 nice 档位；
 *   2. 通过 NDK JNI 调 `prctl(PR_SET_TIMERSLACK, 1)`，消掉系统默认的 50µs 唤醒合并迟滞。
 * 全程尽力而为，非 arm64 或权限受限时静默忽略。
 */
object KernelTune {

    private val nativeReady: Boolean by lazy {
        runCatching {
            System.loadLibrary("tethrlink_opus")
            true
        }.getOrDefault(false)
    }

    fun tuneThread(priority: Int) {
        runCatching { Process.setThreadPriority(priority) }
        if (nativeReady) {
            runCatching { nativeSetTimerSlackMin() }
        }
    }

    @JvmStatic private external fun nativeSetTimerSlackMin(): Int
}
