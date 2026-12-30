package com.tethrlink

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.widget.Button
import android.widget.ImageButton
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.google.android.material.slider.Slider

/**
 * TethrLink – Settings Activity (v0.9.4)
 *
 * Stores user preferences for FPS, JPEG quality, and codec.
 * These are saved locally and will be synced to the server in a future version.
 */
class SettingsActivity : AppCompatActivity() {

    companion object {
        const val PREFS_NAME      = "tethrlink_settings"
        const val KEY_FPS         = "pref_fps"
        const val KEY_QUALITY     = "pref_quality"
        const val KEY_CODEC       = "pref_codec"
        const val DEFAULT_FPS     = 60
        const val DEFAULT_QUALITY = 85
        const val DEFAULT_CODEC   = "jpeg"
        // 版本号只留一个来源：build.gradle.kts 的 versionName。
        // 这里原来硬编码 "v0.9.4"，build.gradle 早已是 2.x，两处对不上 ——
        // 用户看到「关于」写着 0.9.4 而安装包是 2.0.2，只会以为装错了。
        // 注意不能用 const：const 要求编译期常量，而 BuildConfig 是静态字段。
        val APP_VERSION           = "v" + BuildConfig.VERSION_NAME
        const val GITHUB_URL      = "https://github.com/princesavsaviya/TethrLink"
        // ── 上游署名（GPL-3.0 要求保留来源与版权声明，不要删）──────────────
        // 本应用是 princesavsaviya/TethrLink 的派生作品，整体同样以 GPL-3.0
        // 分发。界面上必须能看出来源，仓库里另有 LICENSE / NOTICE 两份全文。
        const val UPSTREAM_AUTHOR  = "princesavsaviya"
        const val UPSTREAM_PROJECT = "TethrLink"
        const val LICENSE_NAME     = "GNU General Public License v3.0"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_settings)
        enableImmersiveMode()

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

        val sliderFps     = findViewById<Slider>(R.id.sliderFps)
        val tvFpsValue    = findViewById<TextView>(R.id.tvFpsValue)
        val sliderQuality = findViewById<Slider>(R.id.sliderQuality)
        val tvQualityValue = findViewById<TextView>(R.id.tvQualityValue)
        val btnCodecJpeg  = findViewById<Button>(R.id.btnCodecJpeg)
        val btnCodecH264  = findViewById<Button>(R.id.btnCodecH264)
        val tvVersion     = findViewById<TextView>(R.id.tvVersion)

        // ── Load saved values ─────────────────────────────────────────────────
        val savedFps     = prefs.getInt(KEY_FPS, DEFAULT_FPS)
        val savedQuality = prefs.getInt(KEY_QUALITY, DEFAULT_QUALITY)
        val savedCodec   = prefs.getString(KEY_CODEC, DEFAULT_CODEC) ?: DEFAULT_CODEC

        sliderFps.value    = savedFps.toFloat()
        tvFpsValue.text    = savedFps.toString()
        sliderQuality.value = savedQuality.toFloat()
        tvQualityValue.text = savedQuality.toString()
        tvVersion.text     = APP_VERSION

        updateCodecButtons(btnCodecJpeg, btnCodecH264, savedCodec)

        // ── Listeners ─────────────────────────────────────────────────────────
        sliderFps.addOnChangeListener { _, value, _ ->
            val fps = value.toInt()
            tvFpsValue.text = fps.toString()
            prefs.edit().putInt(KEY_FPS, fps).apply()
        }

        sliderQuality.addOnChangeListener { _, value, _ ->
            val quality = value.toInt()
            tvQualityValue.text = quality.toString()
            prefs.edit().putInt(KEY_QUALITY, quality).apply()
        }

        btnCodecJpeg.setOnClickListener {
            prefs.edit().putString(KEY_CODEC, "jpeg").apply()
            updateCodecButtons(btnCodecJpeg, btnCodecH264, "jpeg")
        }

        btnCodecH264.setOnClickListener {
            prefs.edit().putString(KEY_CODEC, "h264").apply()
            updateCodecButtons(btnCodecJpeg, btnCodecH264, "h264")
        }

        findViewById<Button>(R.id.btnGithub).setOnClickListener {
            startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(GITHUB_URL)))
        }

        // 上游署名行：来源 + 许可，一眼可见（GPL-3.0 的署名要求）
        findViewById<TextView>(R.id.tvUpstream).text =
            "派生自 $UPSTREAM_AUTHOR/$UPSTREAM_PROJECT（$LICENSE_NAME）\n" +
            "本应用同样以 GPL-3.0 分发"

        findViewById<Button>(R.id.btnLicense).setOnClickListener { showLicense() }

        findViewById<ImageButton>(R.id.btnBack).setOnClickListener {
            finish()
        }
    }

    /**
     * 显示 GPL-3.0 全文。
     *
     * 为什么随包带全文（`assets/LICENSE`）而不是只放一个链接：GPL-3.0 要求
     * 分发时把许可文本一并给出。离线设备上只有一个超链接，等于没有许可文本。
     */
    private fun showLicense() {
        val text = runCatching {
            assets.open("LICENSE").bufferedReader().use { it.readText() }
        }.getOrElse {
            "$UPSTREAM_PROJECT\n$GITHUB_URL\n\n$LICENSE_NAME\n\n" +
                "（本地许可文本读取失败，请到仓库根目录查看 LICENSE）"
        }
        val body = TextView(this).apply {
            setText(text)
            setTextIsSelectable(true)
            textSize = 12f
            setPadding(48, 32, 48, 32)
        }
        val scroll = android.widget.ScrollView(this).apply { addView(body) }
        android.app.AlertDialog.Builder(this)
            .setTitle(LICENSE_NAME)
            .setView(scroll)
            .setPositiveButton("关闭", null)
            .show()
    }

    private fun updateCodecButtons(btnJpeg: Button, btnH264: Button, selected: String) {
        btnJpeg.setBackgroundResource(
            if (selected == "jpeg") R.drawable.bg_codec_selected
            else R.drawable.bg_codec_unselected
        )
        btnH264.setBackgroundResource(
            if (selected == "h264") R.drawable.bg_codec_selected
            else R.drawable.bg_codec_unselected
        )
        btnJpeg.setTextColor(
            resources.getColor(
                if (selected == "jpeg") R.color.brand_light else R.color.text_hint, theme
            )
        )
        btnH264.setTextColor(
            resources.getColor(
                if (selected == "h264") R.color.brand_light else R.color.text_hint, theme
            )
        )
    }

    private fun enableImmersiveMode() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }
}
