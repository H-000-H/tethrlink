package com.tethrlink.update

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.Signature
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
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

/**
 * 客户端自升级（与桌面服务端 Updater 同等级别的健壮性）：
 * GitHub API 最新 release → 失败/匿名限流时回退 Releases 页面跳转解析版本 →
 * 版本号规范化比较 → 选择/按版本推导 APK 与 SHA256SUMS 资产 →
 * 后台下载 → SHA256 校验 → 调起系统安装器（授权未知来源后返回自动继续安装）。
 */
object UpdateManager {
    private const val TAG = "TethrLinkUpdate"
    const val API = "https://api.github.com/repos/H-000-H/tethrlink/releases/latest"
    const val RELEASES_LATEST = "https://github.com/H-000-H/tethrlink/releases/latest"
    private const val DOWNLOAD_BASE = "https://github.com/H-000-H/tethrlink/releases/download"
    private const val PREFS = "tethrlink"
    private const val KEY_SKIP_VERSION = "update_skip_version"

    private val checking = AtomicBoolean(false)
    private val downloading = AtomicBoolean(false)
    // 更新检查/下载互不阻塞，放结构化 IO 作用域，替换裸 Thread。
    private val ioScope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    @Volatile
    private var pendingInstallApk: File? = null

    private data class HttpResult(
        val code: Int,
        val body: String,
        val finalUrl: String,
    )

    private data class UpdateTarget(
        val version: String,
        val apkName: String,
        val apkUrl: String,
        val sumsUrl: String,
        val notes: String,
    )

    /** 发起 GET 并手动跟随重定向，保留最终 URL（GitHub Releases 页面靠最终 URL 解析版本）。 */
    private fun httpGet(
        url: String,
        timeoutMs: Int = 15000,
        maxRedirects: Int = 5,
    ): HttpResult {
        var current = URL(url)
        for (hop in 0..maxRedirects) {
            val conn = current.openConnection() as HttpURLConnection
            conn.connectTimeout = timeoutMs
            conn.readTimeout = timeoutMs
            conn.instanceFollowRedirects = false
            conn.setRequestProperty("User-Agent", "TethrLink-Android/${BuildConfig.VERSION_NAME}")
            conn.setRequestProperty(
                "Accept",
                "application/vnd.github+json, text/html;q=0.9, */*;q=0.8",
            )
            conn.setRequestProperty("Cache-Control", "no-cache")
            try {
                val code = conn.responseCode
                if (code in 300..399) {
                    val location = conn.getHeaderField("Location")
                    if (location.isNullOrBlank())
                        error("HTTP $code 重定向缺少 Location")
                    if (hop >= maxRedirects)
                        error("重定向次数过多")
                    current = URL(current, location)
                    continue
                }
                val stream = if (code in 200..299) conn.inputStream else conn.errorStream
                val body = stream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() } ?: ""
                return HttpResult(code, body, current.toString())
            } finally {
                conn.disconnect()
            }
        }
        error("重定向次数过多")
    }

    private fun fetchText(url: String, timeoutMs: Int = 15000): String {
        val r = httpGet(url, timeoutMs)
        if (r.code !in 200..299)
            error("HTTP ${r.code}")
        return r.body
    }

    private fun downloadToFile(url: String, dest: File, timeoutMs: Int = 120000) {
        var current = URL(url)
        for (hop in 0..5) {
            val conn = current.openConnection() as HttpURLConnection
            conn.connectTimeout = 15000
            conn.readTimeout = timeoutMs
            conn.instanceFollowRedirects = false
            conn.setRequestProperty("User-Agent", "TethrLink-Android/${BuildConfig.VERSION_NAME}")
            conn.setRequestProperty("Cache-Control", "no-cache")
            try {
                val code = conn.responseCode
                if (code in 300..399) {
                    val location = conn.getHeaderField("Location")
                    if (location.isNullOrBlank())
                        error("HTTP $code 重定向缺少 Location")
                    if (hop >= 5)
                        error("重定向次数过多")
                    current = URL(current, location)
                    continue
                }
                if (code !in 200..299)
                    error("下载失败 HTTP $code")
                conn.inputStream.use { input ->
                    dest.outputStream().use { output -> input.copyTo(output) }
                }
                if (dest.length() <= 0L)
                    error("下载内容为空")
                return
            } finally {
                conn.disconnect()
            }
        }
        error("重定向次数过多")
    }

    /** 版本号规范化：去掉前导 v/V 与 -pre/+build 后缀，与桌面端 Updater 一致。 */
    fun normalizeVersion(v: String): String {
        var s = v.trim()
        if (s.startsWith("v", ignoreCase = true))
            s = s.substring(1)
        val cut = s.indexOfFirst { it == '-' || it == '+' || it == ' ' }
        if (cut > 0)
            s = s.substring(0, cut)
        return s.trim()
    }

    private fun versionParts(v: String): List<Int> =
        normalizeVersion(v).split('.').map { it.toIntOrNull() ?: 0 }

    /** semver 比较：a > b 返回正数，相等 0，小于负数。 */
    fun compareVersion(a: String, b: String): Int {
        val pa = versionParts(a)
        val pb = versionParts(b)
        for (i in 0 until maxOf(pa.size, pb.size)) {
            val x = pa.getOrElse(i) { 0 }
            val y = pb.getOrElse(i) { 0 }
            if (x != y) return x - y
        }
        return 0
    }

    /** GitHub API 匿名限流/被墙/报错时，从 Releases 页面 /releases/latest 跳转的 /tag/vX.Y.Z 解析版本。 */
    private fun fetchLatestFromWeb(): String {
        val r = httpGet(RELEASES_LATEST, 15000, 5)
        if (r.code !in 200..299)
            error("Releases 页面 HTTP ${r.code}")
        val m = Regex("/tag/v?([0-9][0-9.]*)").find(r.finalUrl)
        val latest = normalizeVersion(m?.groupValues?.getOrNull(1).orEmpty())
        if (latest.isEmpty())
            error("无法从 Releases 页面解析版本号（${r.finalUrl}）")
        return latest
    }

    /** 从 API 资产列表选择 Android APK 与 SHA256SUMS；缺失时按版本号稳定推导下载地址。 */
    private fun resolveTarget(json: JSONObject?, version: String): UpdateTarget {
        var apkName: String? = null
        var apkUrl: String? = null
        var sumsUrl: String? = null
        val expectedName = "tethrlink-$version-android.apk"
        val assets = json?.optJSONArray("assets")
        if (assets != null) {
            for (i in 0 until assets.length()) {
                val item = assets.optJSONObject(i) ?: continue
                val name = item.optString("name")
                val url = item.optString("browser_download_url")
                if (name == "SHA256SUMS" && url.isNotBlank())
                    sumsUrl = url
                val isApk = name == expectedName
                    || (name.endsWith("-android.apk",
                        ignoreCase = true) && name.contains("android", ignoreCase = true))
                    || (name.contains("android", ignoreCase = true)
                        && name.endsWith(".apk", ignoreCase = true))
                if (isApk && url.isNotBlank()) {
                    if (apkName == null || name == expectedName) {
                        apkName = name
                        apkUrl = url
                    }
                }
            }
        }
        val base = "$DOWNLOAD_BASE/v$version/"
        val finalApkName = apkName ?: expectedName
        val finalApkUrl = apkUrl ?: (base + expectedName)
        val finalSumsUrl = sumsUrl ?: (base + "SHA256SUMS")
        val notes = json?.optString("body").orEmpty().trim()
        return UpdateTarget(version, finalApkName, finalApkUrl, finalSumsUrl, notes)
    }

    private fun toastOnUi(activity: Activity, text: String, duration: Int = Toast.LENGTH_SHORT) {
        activity.runOnUiThread {
            if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
            Toast.makeText(activity, text, duration).show()
        }
    }

    fun checkAndPrompt(context: android.content.Context, manual: Boolean = false) {
        val activity = context as? Activity ?: return
        if (!checking.compareAndSet(false, true)) {
            if (manual) toastOnUi(activity, "正在检查更新…")
            return
        }
        if (manual) {
            toastOnUi(activity, "正在检查更新…")
        }
        ioScope.launch {
            try {
                val current = normalizeVersion(BuildConfig.VERSION_NAME)
                var latest = ""
                var releaseJson: JSONObject? = null
                try {
                    val r = httpGet(API, 15000)
                    if (r.code !in 200..299) {
                        val rateHint = if (r.code == 403 || r.code == 429)
                            "（GitHub API 匿名访问限流）" else ""
                        error("HTTP ${r.code}$rateHint")
                    }
                    val json = JSONObject(r.body)
                    val tag = json.optString("tag_name").trim()
                    latest = normalizeVersion(tag)
                    if (latest.isEmpty())
                        error("缺少 tag_name")
                    releaseJson = json
                } catch (e: Exception) {
                    Log.w(TAG, "GitHub API 检查失败：${e.message}，改用 Releases 页面检查")
                    latest = fetchLatestFromWeb()
                    releaseJson = null
                }

                if (compareVersion(latest, current) <= 0) {
                    Log.i(TAG, "已是最新版本 $current（最新 $latest）")
                    if (manual) toastOnUi(activity, "已是最新版本 v$current")
                    return@launch
                }
                val target = resolveTarget(releaseJson, latest)
                val skipped = activity.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE)
                    .getString(KEY_SKIP_VERSION, "") ?: ""
                Log.i(TAG, "发现新版本 v$latest（当前 v$current），APK=${target.apkName}")
                if (!manual && normalizeVersion(skipped) == latest) {
                    Log.i(TAG, "自动检查：已跳过版本 v$latest，不提示更新")
                    return@launch
                }
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    val notes = target.notes
                    val message = buildString {
                        append("当前版本 v$current → 最新版本 v$latest")
                        if (notes.isNotEmpty()) {
                            append("\n\n更新说明：\n")
                            append(if (notes.length > 1200) notes.substring(0, 1200) + "…" else notes)
                        }
                        append("\n\n是否现在下载并安装？也可选择跳过此版本，以后自动检查不再提示。")
                    }
                    AlertDialog.Builder(activity)
                        .setTitle("发现新版本 v$latest")
                        .setMessage(message)
                        .setPositiveButton("立即更新") { _, _ ->
                            downloadVerifyInstall(activity, target)
                        }
                        .setNeutralButton("跳过此版本") { _, _ ->
                            activity.getSharedPreferences(PREFS, android.content.Context.MODE_PRIVATE)
                                .edit().putString(KEY_SKIP_VERSION, latest).apply()
                            toastOnUi(activity, "已跳过 v$latest，可在设置里手动检查更新")
                        }
                        .setNegativeButton("暂不更新", null)
                        .show()
                }
            } catch (e: Exception) {
                Log.w(TAG, "检查更新失败: ${e.message}")
                if (manual) {
                    toastOnUi(activity, "检查更新失败：${e.message}", Toast.LENGTH_LONG)
                }
            } finally {
                checking.set(false)
            }
        }
    }

    private fun downloadVerifyInstall(activity: Activity, target: UpdateTarget) {
        if (!downloading.compareAndSet(false, true)) {
            toastOnUi(activity, "正在下载更新，请稍候…")
            return
        }
        toastOnUi(activity, "正在下载更新…")
        ioScope.launch {
            try {
                val sums = fetchText(target.sumsUrl)
                val expected = sums.lineSequence()
                    .map { it.trim().split(Regex("\\s+")) }
                    .firstOrNull { it.size >= 2 && it.last().removePrefix("*") == target.apkName }
                    ?.first()?.lowercase()
                    ?: error("SHA256SUMS 中找不到 ${target.apkName}")
                if (expected.length != 64 || !expected.all { it in '0'..'9' || it in 'a'..'f' })
                    error("SHA256SUMS 中的校验值格式无效")

                // 用应用内部 cacheDir 而不是 externalCacheDir：后者在部分 ColorOS/Android
                // 版本通过 FileProvider 暴露给系统安装器时会被 FUSE 权限/路径策略拒绝，
                // 表现为包已下载校验通过但安装器打不开/解析失败。
                val dir = File(activity.cacheDir, "updates").apply { mkdirs() }
                val apkFile = File(dir, "tethrlink-${target.version}.apk")
                val tmpFile = File(dir, "tethrlink-${target.version}.apk.part")
                tmpFile.delete()

                downloadToFile(target.apkUrl, tmpFile)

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
                    toastOnUi(activity, "更新包校验失败，已丢弃", Toast.LENGTH_LONG)
                    return@launch
                }
                if (apkFile.exists()) apkFile.delete()
                if (!tmpFile.renameTo(apkFile)) error("保存更新包失败")
                Log.i(TAG, "更新包校验通过：${target.apkName}（$actual）")

                // 先检查签名是否与当前安装版本一致：debug 包/不同渠道签名无法覆盖
                // 正式 release 包，直接调安装器只会得到含糊的“应用未安装”。
                val sigOk = sameSigningCertificate(activity, apkFile)
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    if (!sigOk) {
                        Log.w(TAG, "更新包签名与当前安装版本不一致，无法覆盖安装")
                        AlertDialog.Builder(activity)
                            .setTitle("无法覆盖安装")
                            .setMessage(
                                "下载的更新包签名与当前安装版本不一致（当前可能是调试版或第三方渠道包），" +
                                    "安卓系统不允许直接覆盖安装。\n\n请卸载当前版本后重新安装，" +
                                    "或点“打开下载页”手动下载。",
                            )
                            .setPositiveButton("打开下载页") { _, _ ->
                                runCatching {
                                    activity.startActivity(
                                        Intent(Intent.ACTION_VIEW, Uri.parse(RELEASES_LATEST)),
                                    )
                                }
                            }
                            .setNegativeButton("关闭", null)
                            .show()
                    } else {
                        installApk(activity, apkFile)
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "下载更新失败: ${e.message}")
                toastOnUi(activity, "更新失败：${e.message}", Toast.LENGTH_LONG)
            } finally {
                downloading.set(false)
            }
        }
    }

    private fun certDigest(sig: Signature): String =
        MessageDigest.getInstance("SHA-256").digest(sig.toByteArray())
            .joinToString("") { "%02x".format(it) }

    /** 比较已安装应用与下载 APK 的签名证书，提前识别无法覆盖安装的包。 */
    private fun sameSigningCertificate(activity: Activity, apkFile: File): Boolean {
        return runCatching {
            val pm = activity.packageManager
            val archive = pm.getPackageArchiveInfo(
                apkFile.absolutePath,
                PackageManager.GET_SIGNING_CERTIFICATES,
            ) ?: return false
            val apkDigests = archive.signingInfo?.apkContentsSigners
                ?.map { certDigest(it) }?.toSet()
                ?: archive.signatures?.map { certDigest(it) }?.toSet()
                ?: emptySet()
            val installed = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                pm.getPackageInfo(activity.packageName, PackageManager.GET_SIGNING_CERTIFICATES)
                    .signingInfo?.apkContentsSigners?.map { certDigest(it) }?.toSet() ?: emptySet()
            } else {
                @Suppress("DEPRECATION")
                pm.getPackageInfo(activity.packageName, PackageManager.GET_SIGNATURES)
                    .signatures?.map { certDigest(it) }?.toSet() ?: emptySet()
            }
            apkDigests.isNotEmpty() && installed.isNotEmpty() && apkDigests.intersect(installed).isNotEmpty()
        }.getOrDefault(true) // 无法解析时交给系统安装器按原逻辑处理
    }

    private fun installApk(activity: Activity, apkFile: File) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
            && !activity.packageManager.canRequestPackageInstalls()
        ) {
            pendingInstallApk = apkFile
            toastOnUi(activity, "请允许本应用安装未知应用，返回后自动继续安装", Toast.LENGTH_LONG)
            val intent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${activity.packageName}"),
            )
            activity.startActivity(intent)
            return
        }
        pendingInstallApk = null
        val uri = FileProvider.getUriForFile(
            activity,
            "${activity.packageName}.fileprovider",
            apkFile,
        )
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
            // Android 14+/ColorOS 上只设 FLAG_GRANT_READ_URI_PERMISSION 偶尔不会
            // 把 URI 权限传给安装器；补 ClipData 并显式 grant 给解析到的安装器包。
            clipData = ClipData.newRawUri("apk", uri)
        }
        try {
            val installed = activity.packageManager.queryIntentActivities(
                intent,
                PackageManager.MATCH_DEFAULT_ONLY,
            )
            if (installed.isEmpty()) {
                toastOnUi(activity, "系统没有可用的安装器", Toast.LENGTH_LONG)
                return
            }
            for (ri in installed) {
                activity.grantUriPermission(
                    ri.activityInfo.packageName,
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION,
                )
            }
            activity.startActivity(intent)
        } catch (e: Exception) {
            Log.w(TAG, "调起安装器失败: ${e.message}")
            toastOnUi(activity, "无法调起系统安装器：${e.message}", Toast.LENGTH_LONG)
        }
    }

    /** 从“允许安装未知应用”设置页返回时自动继续安装已下载并校验通过的 APK。 */
    fun resumePendingInstall(activity: Activity) {
        val apk = pendingInstallApk ?: return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
            && !activity.packageManager.canRequestPackageInstalls()
        ) return
        activity.window.decorView.post {
            pendingInstallApk?.let { installApk(activity, it) }
        }
    }
}
