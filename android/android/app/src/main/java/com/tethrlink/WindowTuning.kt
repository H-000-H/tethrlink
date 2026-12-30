package com.tethrlink

import android.content.pm.ActivityInfo
import android.view.SurfaceView
import android.view.View
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.tethrlink.settings.reapplySurfaceScaling
/**
 * 从 MainActivityV2 拆出来的。
 *
 * 这些函数原本都是 Activity 的成员，改成扩展函数是为了**零逻辑改动**地搬家：
 * 函数体一个字没动，`this` 仍然是那个 Activity，只是换了文件。
 * 它们依赖的字段在 Activity 里由 private 放宽到了 internal。
 */

    // ── Immersive mode ────────────────────────────────────────────────────────

    internal fun MainActivityV2.enableImmersiveMode() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }


    /**
     * 投屏中且 App 在前台时，隐藏 Android 自己的鼠标箭头。
     *
     * 为什么必须藏：画面里已经有一个由 mutter 烤进像素的光标
     * （cursor-mode=1，见服务端 virtual_display 的注释）。再叠一个系统光标
     * 就是"两个箭头"，而且系统那个不跟远端同步，看着像拖影。
     *
     * 为什么不能全局藏：`setPointerIcon` 是**每个 View 各自生效**的，
     * 只影响指针在这几个 View 上时的样子。App 退到后台、桌面由别的
     * View 接管，光标本来就会自己回来；这里仍然显式恢复一次，是因为
     * 个别 ROM 会把窗口层的 pointerIcon 缓存下来，不还原就会出现
     * "退出 App 后鼠标也没了"。
     *
     * 兼容性：TYPE_NULL 需要 API 24，minSdk 是 21，低版本直接跳过
     * （老设备上顶多多一个箭头，不影响功能）。
     */
    /** 鼠标来源：平板侧鼠标（ANDROID_MOUSE）与 PC 自身鼠标/触控板（PC_MOUSE）。 */
    internal enum class MouseSource { ANDROID_MOUSE, PC_MOUSE }

    /**
     * 按来源区分本地光标显隐（流内已由服务端烧入 PC 光标 selfDrawnCursor=false）：
     * - ANDROID_MOUSE（连平板的鼠标）：隐藏 Android 本地指针，统一使用流内光标；
     * - PC_MOUSE（PC 自己的鼠标/触控板）：同样只显示流内 PC 自己的光标，保证丝滑不双影。
     */
    internal fun MainActivityV2.shouldHideLocalPointer(): Boolean {
        if (!surfaceViewReady() || !streaming || !hasWindowFocus()) return false
        return when (mouseSource) {
            MouseSource.ANDROID_MOUSE -> true
            MouseSource.PC_MOUSE -> true
        }
    }

    internal fun MainActivityV2.syncPointerVisibility() {
        if (!surfaceViewReady()) return
        if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.N) return
        val icon: android.view.PointerIcon? = if (shouldHideLocalPointer()) blankPointerIcon() else null
        runCatching {
            sv().pointerIcon = icon
            window?.decorView?.pointerIcon = icon
        }
    }

    /**
     * "看不见的光标"。
     *
     * 原先用的是 `PointerIcon.TYPE_NULL`，那是 API 里最直白的写法，但**实测
     * 在 ColorOS 上会被直接忽略**，光标照常画出来 —— 表现就是投屏时平板上
     * 同时有远端烧进画面的光标和系统光标两个箭头。
     *
     * 换成 1×1 全透明位图做的自定义 PointerIcon：系统一定会按它绘制，
     * 画出来是空的，效果等价于"隐藏"，而且不依赖 ROM 对特殊常量的支持。
     * 位图与图标对象都缓存，避免每次鼠标事件都新建对象。
     */
    private var cachedBlankPointerIcon: android.view.PointerIcon? = null

    internal fun MainActivityV2.blankPointerIcon(): android.view.PointerIcon? {
        if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.N) return null
        cachedBlankPointerIcon?.let { return it }
        return runCatching {
            val bmp = android.graphics.Bitmap.createBitmap(
                1, 1, android.graphics.Bitmap.Config.ARGB_8888,
            )
            bmp.eraseColor(android.graphics.Color.TRANSPARENT)
            android.view.PointerIcon.create(bmp, 0f, 0f).also { cachedBlankPointerIcon = it }
        }.getOrNull()
    }


    // ── Discovery ─────────────────────────────────────────────────────────────

    /**
     * 按用户选的缩放方式调整 SurfaceView。
     *
     *   fit   —— 等比缩放、留黑边（默认；镜像 16:9 放 7:5 屏时不变形）
     *   fill  —— 拉伸铺满（会变形，但画面最大）
     *   crop  —— 等比放大铺满，超出的部分裁掉（不变形、无黑边）
     */
    internal fun MainActivityV2.applySurfaceScaling(videoW: Int, videoH: Int) {
        if (videoW <= 0 || videoH <= 0) return
        val parent = sv().parent as? android.view.ViewGroup
        if (parent == null) {
            android.util.Log.w("TethrLink", "surface scaling: parent 不是 ViewGroup，跳过")
            return
        }
        val pw = parent.width
        val ph = parent.height
        if (pw <= 0 || ph <= 0) {
            // 布局还没完成（常见于刚进投屏页）。**必须重试**：原来这里默默
            // return，而所有调用点都是"一次性 post"，一旦这次赶在布局之前
            // 就永远没有人再调，缩放在整个会话里都不生效（表现为 fit/fill/crop
            // 三个模式看起来毫无区别，永远是 match_parent 铺满）。
            //
            // ⚠ 别把这里当成「扩展屏没有黑边」的原因 —— 曾经这么写过，是错的。
            // 扩展模式本来就不该有黑边：虚拟屏按设备比例建，和面板同比例，
            // fit 缩放后恰好铺满；镜像模式的源是主屏比例，那时才会留边。
            // 判断"缩放到底有没有生效"看这行日志的 -> 后面：
            //   surface fit: 源WxH -> 目标WxH (parent 父WxH)
            android.util.Log.i("TethrLink",
                "surface scaling: parent 尚未布局（${pw}x$ph），等下一帧重试")
            sv().post { applySurfaceScaling(videoW, videoH) }
            return
        }

        val mode = scaleState.value
        val scaleX = pw.toFloat() / videoW
        val scaleY = ph.toFloat() / videoH
        val targetW: Int
        val targetH: Int
        when (mode) {
            "fill" -> { targetW = pw; targetH = ph }
            "crop" -> {
                val s = maxOf(scaleX, scaleY)
                targetW = (videoW * s).toInt().coerceAtLeast(1)
                targetH = (videoH * s).toInt().coerceAtLeast(1)
            }
            else -> {   // fit
                val s = minOf(scaleX, scaleY)
                targetW = (videoW * s).toInt().coerceAtLeast(1)
                targetH = (videoH * s).toInt().coerceAtLeast(1)
            }
        }
        val lp = sv().layoutParams
        // 只在**已经是确定尺寸**时做去重。lp 还停留在 match_parent(-1) /
        // wrap_content(-2) 时绝不能当作"已经对了"就 return —— 那会让第一次
        // 调用因为 -1 != targetW 而通过，但若 targetW 恰好等于上一轮的
        // match_parent 语义值就会漏掉。判据收紧成 >0 才比较。
        if (lp.width > 0 && lp.height > 0 &&
            lp.width == targetW && lp.height == targetH) {
            return
        }
        lp.width = targetW
        lp.height = targetH
        if (lp is android.widget.FrameLayout.LayoutParams) {
            lp.gravity = android.view.Gravity.CENTER
        }
        sv().layoutParams = lp
        android.util.Log.i("TethrLink",
            "surface $mode: ${videoW}x$videoH -> ${targetW}x$targetH (parent ${pw}x$ph)")
    }


    // ── Orientation helpers ───────────────────────────────────────────────────

    /**
     * 投屏期间锁定屏幕方向（默认横屏），按 [MainActivityV2.streamLandscape]
     * 选横/竖。用固定的 LANDSCAPE / PORTRAIT 而不是 SENSOR_LANDSCAPE：
     * 投屏中不能跟着平板的自动旋转/传感器乱转。
     */
    internal fun MainActivityV2.applyStreamOrientation() {
        requestedOrientation = if (streamLandscape)
            ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
        else
            ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
        findViewById<android.widget.Button>(R.id.orientationBtn)?.text =
            if (streamLandscape) "竖屏" else "横屏"
        // 旋转会改父容器尺寸，重新按当前缩放模式铺一次画面
        surfaceView.post { reapplySurfaceScaling() }
    }

    /** 进入投屏：默认横屏并锁定。 */
    internal fun MainActivityV2.lockToLandscape() {
        streamLandscape = true
        applyStreamOrientation()
    }

    /** 看板里的横/竖切换按钮。 */
    internal fun MainActivityV2.toggleStreamOrientation() {
        streamLandscape = !streamLandscape
        applyStreamOrientation()
    }


    internal fun MainActivityV2.unlockOrientation() {
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_FULL_USER
    }

