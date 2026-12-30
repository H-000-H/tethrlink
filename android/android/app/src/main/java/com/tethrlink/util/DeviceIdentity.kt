package com.tethrlink.util

import android.content.Context
import android.util.Base64
import java.util.UUID

/**
 * 稳定的设备标识。
 *
 * 首次运行生成 16 字节随机串并持久化，之后一直复用 —— 服务端靠它认出
 * 「还是那台平板」，用于地址记忆与日志。刻意不用 ANDROID_ID / IMEI：
 * 前者在部分 ROM 上会重装变值，后者需要额外权限且本就是隐私数据。
 */
object DeviceIdentity {

    private const val PREFS = "tethrlink_device"
    private const val KEY = "device_id"

    fun getOrCreate(context: Context): ByteArray {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val saved = prefs.getString(KEY, null)
        if (saved != null) return Base64.decode(saved, Base64.DEFAULT)
        val id = UUID.randomUUID().toString().replace("-", "")
            .substring(0, 16).toByteArray()
        prefs.edit()
            .putString(KEY, Base64.encodeToString(id, Base64.DEFAULT))
            .apply()
        return id
    }
}
