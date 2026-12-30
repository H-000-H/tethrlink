package com.tethrlink.input

import android.content.Context
import android.net.Uri
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import org.json.JSONArray
import org.json.JSONObject
import java.security.KeyStore
import java.util.UUID
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * 已注册电脑设备条目（面向多设备 / 屏幕墙快速切换）。
 *
 * 每一台电脑同时记录连接方式、地址、端口与配对密钥（PSK）；切换设备时
 * 一键同步到 [PairingStore] 与模式偏好，无需每次手动重填 IP / 端口 / 密钥。
 */
data class RegisteredDevice(
    val id: String = UUID.randomUUID().toString(),
    val name: String,
    val host: String,
    val port: Int = 51137,
    val mode: String = "tail",
    val psk: String = "",
    val lastConnectedMs: Long = 0L,
) {
    /** 形如 `100.93.59.83:51137` 的展示地址；USB 纯自动发现时返回空串。 */
    fun displayAddress(): String =
        if (host.isBlank()) "" else "$host:$port"

    /** 密钥脱敏指纹，便于与电脑「配对」页核对而不在界面暴露完整密钥。 */
    fun pskFingerprint(): String =
        if (psk.isBlank()) "" else psk.take(8) + "…"
}

/** 二维码 `tethrlink://pair?...` 解析结果。兼容旧版仅带 `psk` 与新版带设备元信息。 */
data class ParsedPairingQr(
    val psk: String,
    val name: String? = null,
    val host: String? = null,
    val port: Int? = null,
    val mode: String? = null,
)

/**
 * 多设备注册表持久化：整张表（含每台设备的 PSK）通过 Android Keystore
 * AES-256-GCM 信封加密后落盘，与 [PairingStore] 保持同等安全边界。
 */
object DeviceRegistry {

    private const val PREFS = "tethrlink_device_registry"
    private const val KEY_BLOB = "devices_ciphertext"
    private const val KEY_ACTIVE_ID = "active_device_id"
    private const val KEY_ALIAS = "tethrlink_pairing_key"
    private const val ANDROID_KEYSTORE = "AndroidKeyStore"
    private const val TRANSFORMATION = "AES/GCM/NoPadding"
    private const val IV_LEN = 12
    private const val TAG_BITS = 128

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    private fun keystoreKey(): SecretKey {
        val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
        (ks.getEntry(KEY_ALIAS, null) as? KeyStore.SecretKeyEntry)?.let { return it.secretKey }

        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE)
        generator.init(
            KeyGenParameterSpec.Builder(
                KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build(),
        )
        return generator.generateKey()
    }

    /** 解析 `tethrlink://pair?psk=...&name=...&host=...&port=...&mode=...`。 */
    fun parsePairingUri(raw: String): ParsedPairingQr? {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return null
        val uri = runCatching { Uri.parse(trimmed) }.getOrNull() ?: return null
        val psk = uri.getQueryParameter("psk")?.trim().orEmpty()
        if (psk.isEmpty()) return null
        val name = uri.getQueryParameter("name")?.trim()?.takeIf { it.isNotEmpty() }
        val host = uri.getQueryParameter("host")?.trim()?.takeIf { it.isNotEmpty() }
        val port = uri.getQueryParameter("port")?.trim()?.toIntOrNull()
            ?.takeIf { it in 1..65535 }
        val mode = uri.getQueryParameter("mode")?.trim()?.lowercase()
            ?.takeIf { it in setOf("usb", "wifi", "ssh", "tail") }
            ?: host?.let { inferModeFromHost(it) }
        return ParsedPairingQr(psk = psk, name = name, host = host, port = port, mode = mode)
    }

    /** 按 IP 段自动推断默认接入方式（100.64/10 或本机 VPN 虚拟网卡子网 → tail，127.0.0.1 → ssh，其余 → wifi）。 */
    fun inferModeFromHost(host: String): String {
        val h = host.trim()
        if (h == "127.0.0.1" || h.equals("localhost", ignoreCase = true)) return "ssh"
        if (com.tethrlink.isLocalVpnOverlayPeer(h)) return "tail"
        val parts = h.split('.')
        if (parts.size == 4) {
            val a = parts[0].toIntOrNull()
            val b = parts[1].toIntOrNull()
            if (a == 100 && b != null && b in 64..127) return "tail"
        }
        return "wifi"
    }

    /** 读取全部已注册设备，按最近连接时间倒序。 */
    fun loadAll(ctx: Context): List<RegisteredDevice> {
        val raw = decryptJson(ctx) ?: return emptyList()
        return runCatching {
            val arr = JSONArray(raw)
            val list = ArrayList<RegisteredDevice>(arr.length())
            for (i in 0 until arr.length()) {
                val o = arr.optJSONObject(i) ?: continue
                val id = o.optString("id", "").ifBlank { UUID.randomUUID().toString() }
                val name = o.optString("name", "").ifBlank { o.optString("host", "PC") }
                val host = o.optString("host", "").trim()
                val port = o.optInt("port", 51137).coerceIn(1, 65535)
                val mode = o.optString("mode", "tail")
                    .takeIf { it in setOf("usb", "wifi", "ssh", "tail") } ?: "tail"
                val psk = o.optString("psk", "")
                val lastMs = o.optLong("lastConnectedMs", 0L)
                list.add(RegisteredDevice(id, name, host, port, mode, psk, lastMs))
            }
            list.sortedByDescending { it.lastConnectedMs }
        }.getOrDefault(emptyList())
    }

    /** 写入整张设备表（加密存储）。 */
    fun saveAll(ctx: Context, devices: List<RegisteredDevice>): Boolean {
        val arr = JSONArray()
        for (d in devices) {
            arr.put(
                JSONObject().apply {
                    put("id", d.id)
                    put("name", d.name)
                    put("host", d.host)
                    put("port", d.port)
                    put("mode", d.mode)
                    put("psk", d.psk)
                    put("lastConnectedMs", d.lastConnectedMs)
                },
            )
        }
        return encryptJson(ctx, arr.toString())
    }

    /**
     * 新增或更新一台设备：
     * - 优先按 `id` 命中更新；
     * - 否则若存在同 `mode + host + port`（非空 host）则原地合并，避免重复登记；
     * - 返回更新后的完整列表与最终保存的条目。
     */
    fun upsert(ctx: Context, device: RegisteredDevice): Pair<List<RegisteredDevice>, RegisteredDevice> {
        val list = loadAll(ctx).toMutableList()
        val byId = list.indexOfFirst { it.id == device.id }
        val byAddr = if (byId < 0 && device.host.isNotBlank()) {
            list.indexOfFirst {
                it.mode == device.mode &&
                    it.host.equals(device.host, ignoreCase = true) &&
                    it.port == device.port
            }
        } else {
            -1
        }
        val idx = if (byId >= 0) byId else byAddr
        val merged = if (idx >= 0) {
            val prev = list[idx]
            device.copy(
                id = prev.id,
                psk = device.psk.ifBlank { prev.psk },
                lastConnectedMs = maxOf(device.lastConnectedMs, prev.lastConnectedMs),
            ).also { list[idx] = it }
        } else {
            device.also { list.add(0, it) }
        }
        val sorted = list.sortedByDescending { it.lastConnectedMs }
        saveAll(ctx, sorted)
        return sorted to merged
    }

    /**
     * 广播发现到的设备直接写入已注册设备表：
     * - 同 host+port 原地更新；USB 模式按“唯一 USB 设备”原地更新地址；
     * - 否则新增一条，并保留 PairingStore 里已有的配对密钥。
     */
    fun upsertDiscovered(
        ctx: Context,
        name: String,
        host: String,
        port: Int,
        mode: String,
        psk: String,
    ): Pair<List<RegisteredDevice>, RegisteredDevice> {
        val list = loadAll(ctx).toMutableList()
        var idx = list.indexOfFirst {
            it.host.equals(host, ignoreCase = true) && it.port == port
        }
        if (idx < 0 && mode == "usb") {
            idx = list.indexOfFirst { it.mode == "usb" }
        }
        val cleanHost = host.trim()
        val cleanName = name.trim().ifBlank { cleanHost }
        val merged = if (idx >= 0) {
            val prev = list[idx]
            prev.copy(
                name = prev.name.ifBlank { cleanName },
                host = cleanHost,
                port = port,
                mode = mode,
                psk = psk.ifBlank { prev.psk },
            ).also { list[idx] = it }
        } else {
            RegisteredDevice(
                name = cleanName,
                host = cleanHost,
                port = port,
                mode = mode,
                psk = psk,
            ).also { list.add(0, it) }
        }
        val sorted = list.sortedByDescending { it.lastConnectedMs }
        saveAll(ctx, sorted)
        if (activeId(ctx) == null) setActiveId(ctx, merged.id)
        return sorted to merged
    }

    fun remove(ctx: Context, id: String): List<RegisteredDevice> {
        val next = loadAll(ctx).filterNot { it.id == id }
        saveAll(ctx, next)
        if (activeId(ctx) == id) setActiveId(ctx, next.firstOrNull()?.id)
        return next
    }

    /** Tailscale / CGNAT 地址段 100.64.0.0/10。 */
    private fun isCgnatHost(host: String): Boolean {
        val p = host.trim().split('.')
        if (p.size != 4) return false
        val a = p[0].toIntOrNull() ?: return false
        val b = p[1].toIntOrNull() ?: return false
        return a == 100 && b in 64..127
    }

    /**
     * 修复历史测试/迁移遗留的错误绑定：
     * - Wi-Fi 模式却填了 Tailscale 100.x 地址 → 归正为 tail；
     * - 同一 (mode, host, port) 的重复设备去重（保留最近连接的）；
     * - activeId 失效时回落到列表第一项。
     */
    fun repairBindings(ctx: Context): List<RegisteredDevice> {
        val before = loadAll(ctx)
        val seen = mutableSetOf<String>()
        val repaired = before.mapNotNull { dev ->
            var d = dev
            if (d.mode == "wifi" && isCgnatHost(d.host)) d = d.copy(mode = "tail")
            val host = d.host.trim()
            if (d.mode != "usb" && host.isEmpty()) return@mapNotNull null
            val key = if (d.mode == "usb") "usb" else "${d.mode}|${host.lowercase()}|${d.port}"
            if (!seen.add(key)) return@mapNotNull null
            d
        }.sortedByDescending { it.lastConnectedMs }
        if (repaired != before) saveAll(ctx, repaired)
        val aid = activeId(ctx)
        if (aid == null || repaired.none { it.id == aid }) {
            setActiveId(ctx, repaired.firstOrNull()?.id)
        }
        return repaired
    }

    fun activeId(ctx: Context): String? =
        prefs(ctx).getString(KEY_ACTIVE_ID, null)?.takeIf { it.isNotBlank() }

    fun setActiveId(ctx: Context, id: String?) {
        prefs(ctx).edit().apply {
            if (id.isNullOrBlank()) remove(KEY_ACTIVE_ID) else putString(KEY_ACTIVE_ID, id)
        }.apply()
    }

    /** 标记某台设备刚连接成功，刷新时间戳与当前激活项。 */
    fun touchConnected(ctx: Context, id: String): List<RegisteredDevice> {
        val now = System.currentTimeMillis()
        val list = loadAll(ctx).map {
            if (it.id == id) it.copy(lastConnectedMs = now) else it
        }.sortedByDescending { it.lastConnectedMs }
        saveAll(ctx, list)
        setActiveId(ctx, id)
        return list
    }

    /**
     * 首次升级自动迁移：如果注册表为空但旧版已存过地址或 PSK，
     * 自动沉淀为第一条设备，用户升级后不会丢配置。
     */
    fun seedFromLegacyIfEmpty(
        ctx: Context,
        legacyMode: String,
        legacyAddrs: Map<String, String>,
        legacyPsk: String,
    ): List<RegisteredDevice> {
        val existing = loadAll(ctx)
        if (existing.isNotEmpty()) return existing

        val seeded = mutableListOf<RegisteredDevice>()
        val order = listOf(legacyMode, "tail", "wifi", "ssh").distinct()
        for (m in order) {
            val raw = legacyAddrs[m]?.trim().orEmpty()
            if (raw.isEmpty() || (m == "ssh" && raw == "127.0.0.1:15137" && legacyMode != "ssh")) {
                continue
            }
            val idx = raw.lastIndexOf(':')
            val host = if (idx > 0) raw.substring(0, idx).trim() else raw
            val port = if (idx > 0) raw.substring(idx + 1).toIntOrNull() ?: 51137 else 51137
            if (host.isEmpty()) continue
            val label = when (m) {
                "tail" -> "VPN 组网主机"
                "wifi" -> "局域网主机"
                "ssh" -> "SSH 隧道主机"
                else -> "USB 主机"
            }
            seeded.add(
                RegisteredDevice(
                    name = label,
                    host = host,
                    port = port,
                    mode = m,
                    psk = legacyPsk,
                    lastConnectedMs = if (m == legacyMode) System.currentTimeMillis() else 0L,
                ),
            )
        }
        if (seeded.isNotEmpty()) {
            saveAll(ctx, seeded)
            setActiveId(ctx, seeded.first().id)
        }
        return seeded
    }

    private fun encryptJson(ctx: Context, json: String): Boolean = try {
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.ENCRYPT_MODE, keystoreKey())
        val ct = cipher.doFinal(json.toByteArray(Charsets.UTF_8))
        val blob = cipher.iv + ct
        prefs(ctx).edit()
            .putString(KEY_BLOB, Base64.encodeToString(blob, Base64.NO_WRAP))
            .apply()
        true
    } catch (_: Exception) {
        false
    }

    private fun decryptJson(ctx: Context): String? {
        return try {
            val encoded = prefs(ctx).getString(KEY_BLOB, null) ?: return null
            val blob = Base64.decode(encoded, Base64.NO_WRAP)
            if (blob.size <= IV_LEN) return null
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(
                Cipher.DECRYPT_MODE,
                keystoreKey(),
                GCMParameterSpec(TAG_BITS, blob, 0, IV_LEN),
            )
            String(cipher.doFinal(blob, IV_LEN, blob.size - IV_LEN), Charsets.UTF_8)
        } catch (_: Exception) {
            null
        }
    }
}
