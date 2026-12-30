package com.tethrlink.update

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.Settings
import android.util.Log
import android.widget.Toast
import androidx.core.content.FileProvider
import com.tethrlink.BuildConfig
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest

/**
 * 客户端自升级：检查 GitHub 最新 release → 比较版本 → 下载 APK 与 SHA256SUMS →
 * 校验 SHA256 → 调起系统安装器。全程在后台线程执行网络/文件操作。
 */
object UpdateManager {
    private const val TAG = "TethrLinkUpdate"
    const val API = "https://api.github.com/repos/H-000-H/tethrlink/releases/latest"

    private fun httpGet(url: String, timeoutMs: Int = 15000): HttpURLConnection {
        val conn = URL(url).openConnection() as HttpURLConnection
        conn.connectTimeout = timeoutMs
        conn.readTimeout = timeoutMs
        conn.setRequestProperty("User-Agent", "TethrLink-Android/${BuildConfig.VERSION_NAME}")
        conn.setRequestProperty("Accept", "application/vnd.github+json")
        return conn
    }

    private fun fetchText(url: String): String {
        val conn = httpGet(url)
        try {
            val code = conn.responseCode
            if (code !in 200..299) error("HTTP $code")
            return conn.inputStream.bufferedReader().use { it.readText() }
        } finally {
            conn.disconnect()
        }
    }

    /** semver 比较：a > b 返回正数，相等 0，小于负数。 */
    fun compareVersion(a: String, b: String): Int {
        fun parts(v: String) = v.trim().removePrefix("v").substringBefore('-')
            .split('.').map { it.toIntOrNull() ?: 0 }
        val pa = parts(a)
        val pb = parts(b)
        for (i in 0 until maxOf(pa.size, pb.size)) {
            val x = pa.getOrElse(i) { 0 }
            val y = pb.getOrElse(i) { 0 }
            if (x != y) return x - y
        }
        return 0
    }

    fun checkAndPrompt(context: android.content.Context, manual: Boolean = false) {
        val activity = context as? Activity ?: return
        if (manual) {
            Toast.makeText(activity, "正在检查更新…", Toast.LENGTH_SHORT).show()
        }
        Thread {
            try {
                val json = JSONObject(fetchText(API))
                val tag = json.optString("tag_name").trim()
                if (tag.isEmpty()) return@Thread
                val current = BuildConfig.VERSION_NAME
                if (compareVersion(tag, current) <= 0) {
                    Log.i(TAG, "已是最新版本 $current（最新 $tag）")
                    if (manual) {
                        activity.runOnUiThread {
                            Toast.makeText(activity, "已是最新版本 v$current", Toast.LENGTH_SHORT).show()
                        }
                    }
                    return@Thread
                }
                val assets = json.optJSONArray("assets") ?: return@Thread
                var apkUrl: String? = null
                var apkName: String? = null
                var sumsUrl: String? = null
                for (i in 0 until assets.length()) {
                    val item = assets.getJSONObject(i)
                    val name = item.optString("name")
                    val url = item.optString("browser_download_url")
                    if (name == "SHA256SUMS") sumsUrl = url
                    if (name.endsWith("-android.apk") || (name.contains("android") && name.endsWith(".apk"))) {
                        apkUrl = url
                        apkName = name
                    }
                }
                if (apkUrl == null || apkName == null || sumsUrl == null) {
                    Log.w(TAG, "release $tag 缺少 APK 或 SHA256SUMS")
                    if (manual) {
                        activity.runOnUiThread {
                            Toast.makeText(activity, "最新版本缺少可安装的 APK", Toast.LENGTH_LONG).show()
                        }
                    }
                    return@Thread
                }
                val version = tag.removePrefix("v")
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    AlertDialog.Builder(activity)
                        .setTitle("发现新版本 $tag")
                        .setMessage("当前版本 $current，是否下载并安装？")
                        .setPositiveButton("立即更新") { _, _ ->
                            downloadVerifyInstall(activity, version, apkName, apkUrl, sumsUrl)
                        }
                        .setNegativeButton("稍后", null)
                        .show()
                }
            } catch (e: Exception) {
                Log.w(TAG, "检查更新失败: ${e.message}")
                if (manual) {
                    activity.runOnUiThread {
                        Toast.makeText(activity, "检查更新失败：${e.message}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }.start()
    }

    private fun downloadVerifyInstall(
        activity: Activity,
        version: String,
        apkName: String,
        apkUrl: String,
        sumsUrl: String,
    ) {
        Toast.makeText(activity, "正在下载更新…", Toast.LENGTH_SHORT).show()
        Thread {
            try {
                val sums = fetchText(sumsUrl)
                val expected = sums.lineSequence()
                    .map { it.trim().split(Regex("\\s+")) }
                    .firstOrNull { it.size >= 2 && it.last() == apkName }
                    ?.first()?.lowercase()
                    ?: error("SHA256SUMS 中找不到 $apkName")

                val dir = File(
                    activity.externalCacheDir ?: activity.cacheDir,
                    "updates",
                ).apply { mkdirs() }
                val apkFile = File(dir, "tethrlink-$version.apk")
                val tmpFile = File(dir, "tethrlink-$version.apk.part")
                tmpFile.delete()

                val conn = httpGet(apkUrl, 60000)
                try {
                    val code = conn.responseCode
                    if (code !in 200..299) error("下载失败 HTTP $code")
                    conn.inputStream.use { input ->
                        tmpFile.outputStream().use { output -> input.copyTo(output) }
                    }
                } finally {
                    conn.disconnect()
                }

                val digest = MessageDigest.getInstance("SHA-256")
                tmpFile.inputStream().use { input ->
                    val buf = ByteArray(64 * 1024)
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        digest.update(buf, 0, n)
                    }
                }
                val actual = digest.digest().joinToString("") { "%02x".format(it) }
                if (actual != expected) {
                    tmpFile.delete()
                    Log.e(TAG, "SHA256 校验失败: 期望 $expected，实际 $actual")
                    activity.runOnUiThread {
                        Toast.makeText(activity, "更新包校验失败，已丢弃", Toast.LENGTH_LONG).show()
                    }
                    return@Thread
                }
                if (apkFile.exists()) apkFile.delete()
                if (!tmpFile.renameTo(apkFile)) error("保存更新包失败")
                Log.i(TAG, "更新包校验通过：$apkName（$actual）")

                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    installApk(activity, apkFile)
                }
            } catch (e: Exception) {
                Log.w(TAG, "下载更新失败: ${e.message}")
                activity.runOnUiThread {
                    Toast.makeText(activity, "更新失败：${e.message}", Toast.LENGTH_LONG).show()
                }
            }
        }.start()
    }

    private fun installApk(activity: Activity, apkFile: File) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
            && !activity.packageManager.canRequestPackageInstalls()
        ) {
            Toast.makeText(activity, "请允许本应用安装未知应用后重试", Toast.LENGTH_LONG).show()
            val intent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${activity.packageName}"),
            )
            activity.startActivity(intent)
            return
        }
        val uri = FileProvider.getUriForFile(
            activity,
            "${activity.packageName}.fileprovider",
            apkFile,
        )
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        activity.startActivity(intent)
    }
}
