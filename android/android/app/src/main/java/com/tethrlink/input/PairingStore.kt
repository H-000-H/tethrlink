package com.tethrlink.input

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * 配对密钥的存储：**密钥本体只落在 Android Keystore 里**。
 *
 * 做法是标准的信封加密：
 *   - Keystore 里生成一把 AES-256 密钥（硬件支持时由 TEE/SE 保护，不可导出）
 *   - 用它把 PSK 加密成密文，密文存 SharedPreferences
 *   - 使用时把密文解回来
 *
 * 这样反汇编 APK 只能看到"Keystore 里有个叫 xxx 的别名"，拿不到 PSK 本体；
 * 把 prefs 文件拷走也没用 —— 解密必须在同一台设备上由 Keystore 完成。
 */
object PairingStore {

    private const val PREFS = "tethrlink_pairing"
    private const val KEY_PSK = "psk_ciphertext"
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

    /** 保存 PSK（覆盖旧值）。返回是否成功。 */
    fun save(ctx: Context, psk: String): Boolean = try {
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.ENCRYPT_MODE, keystoreKey())
        val ct = cipher.doFinal(psk.toByteArray())
        val blob = cipher.iv + ct
        prefs(ctx).edit()
            .putString(KEY_PSK, Base64.encodeToString(blob, Base64.NO_WRAP))
            .apply()
        true
    } catch (_: Exception) {
        false
    }

    /** 读回 PSK；从未配对或解密失败返回空串。 */
    fun load(ctx: Context): String {
        return try {
            val encoded = prefs(ctx).getString(KEY_PSK, null) ?: return ""
            val blob = Base64.decode(encoded, Base64.NO_WRAP)
            if (blob.size <= IV_LEN) return ""
            val cipher = Cipher.getInstance(TRANSFORMATION)
            cipher.init(
                Cipher.DECRYPT_MODE,
                keystoreKey(),
                GCMParameterSpec(TAG_BITS, blob, 0, IV_LEN),
            )
            String(cipher.doFinal(blob, IV_LEN, blob.size - IV_LEN))
        } catch (_: Exception) {
            ""
        }
    }

    fun isPaired(ctx: Context): Boolean = load(ctx).isNotEmpty()

    fun clear(ctx: Context) {
        prefs(ctx).edit().remove(KEY_PSK).apply()
    }
}
