package com.tethrlink

import com.tethrlink.connect.autoConnectSaved
import com.tethrlink.connect.queryConnectFor
import com.tethrlink.connect.showConnectionState
import com.tethrlink.connect.showStreamingScreen
import com.tethrlink.connect.startDiscoveryListener
import com.tethrlink.connect.startSshConnectLoop
import com.tethrlink.connect.startStateLoop
import com.tethrlink.connect.startStreamingFromMode
import com.tethrlink.input.applyPan
import com.tethrlink.input.handleRecognizerTimer
import com.tethrlink.input.cancelActiveNativeTouches
import com.tethrlink.input.handleGenericMotion
import com.tethrlink.input.handleSurfaceTouch
import com.tethrlink.input.handleCapturedPointer
import com.tethrlink.input.toggleMouseLock
import com.tethrlink.input.disableMouseLock
import com.tethrlink.input.setZoom
import com.tethrlink.input.syncMouseButtons
import com.tethrlink.session.applyLinkStats
import com.tethrlink.session.currentLatencyMs
import com.tethrlink.session.dp
import com.tethrlink.session.pillStatusText
import com.tethrlink.session.refreshDropChip
import com.tethrlink.session.refreshLinkBadgeUi
import com.tethrlink.session.renderDetailPanel
import com.tethrlink.session.renderTransportRows
import com.tethrlink.session.transportLabel
import com.tethrlink.session.parseHostPort
import com.tethrlink.session.startStreaming
import com.tethrlink.session.updateFpsCap
import com.tethrlink.settings.addrFor
import com.tethrlink.settings.applyKeepScreenOn
import com.tethrlink.settings.applyRefreshRateHint
import com.tethrlink.settings.applySurfaceFrameRate
import com.tethrlink.settings.autoConnectEnabled
import com.tethrlink.settings.boolFor
import com.tethrlink.settings.currentRefreshHz
import com.tethrlink.settings.installCrashLogger
import com.tethrlink.settings.intFor
import com.tethrlink.settings.normalizeInputMode
import com.tethrlink.settings.panelMaxRefresh
import com.tethrlink.settings.prefs
import com.tethrlink.settings.reapplySurfaceScaling
import com.tethrlink.settings.reloadSettingsForMode
import com.tethrlink.settings.requestedAdapt
import com.tethrlink.settings.requestedAdaptFloor
import com.tethrlink.settings.requestedBitrate
import com.tethrlink.settings.requestedCodec
import com.tethrlink.settings.requestedEncAlg
import com.tethrlink.settings.requestedFps
import com.tethrlink.settings.requestedMirror
import com.tethrlink.settings.requestedResolution
import com.tethrlink.settings.requestedTouchMode
import com.tethrlink.settings.requestedTransport
import com.tethrlink.settings.resolveMirrorDefault
import com.tethrlink.settings.sanitizeModeAddrs
import com.tethrlink.settings.saveAdapt
import com.tethrlink.settings.saveAdaptFloor
import com.tethrlink.settings.saveAddrFor
import com.tethrlink.settings.saveAllowControl
import com.tethrlink.settings.saveAutoPrivacy
import com.tethrlink.settings.saveBitrate
import com.tethrlink.settings.saveCodec
import com.tethrlink.settings.saveEncAlg
import com.tethrlink.settings.saveEnglish
import com.tethrlink.settings.saveFps
import com.tethrlink.settings.saveKeepScreenOn
import com.tethrlink.settings.saveMirror
import com.tethrlink.settings.saveMode
import com.tethrlink.settings.saveResolution
import com.tethrlink.settings.saveScale
import com.tethrlink.settings.saveSmooth
import com.tethrlink.settings.saveSingleFingerSens
import com.tethrlink.settings.saveTouchMode
import com.tethrlink.settings.saveTransport
import com.tethrlink.settings.saveTwoFingerSens
import com.tethrlink.settings.savedSingleFingerSens
import com.tethrlink.settings.savedTwoFingerSens
import com.tethrlink.settings.savedAllowControl
import com.tethrlink.settings.savedAutoPrivacy
import com.tethrlink.settings.savedEnglish
import com.tethrlink.settings.savedKeepScreenOn
import com.tethrlink.settings.savedMode
import com.tethrlink.settings.savedResolution
import com.tethrlink.settings.strFor
import com.tethrlink.settings.udpPunchBudgetMs
import com.tethrlink.settings.userWantsFps

import android.app.KeyguardManager
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.graphics.Canvas
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.provider.Settings
import android.view.MotionEvent

import com.tethrlink.input.FrameCrypto
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewConfiguration
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.platform.ComposeView
import androidx.core.content.ContextCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import android.util.Base64
import org.json.JSONObject
import com.tethrlink.input.GestureInterpreter
import com.tethrlink.input.InputCodec
import com.tethrlink.input.LongPressDetector
import com.tethrlink.input.TouchPointerRecognizer
import com.tethrlink.input.ScrollAxisLocker
import com.tethrlink.input.NormalisedPoint
import com.tethrlink.input.PointerAction
import com.tethrlink.input.VideoGeometry
import com.tethrlink.net.HelloMessage
import com.tethrlink.ui.ConnectionState
import com.tethrlink.ui.confirmPower
import com.tethrlink.ui.sendPower
import com.tethrlink.ui.hideFailBanner
import com.tethrlink.ui.showConnectFailureDialog
import com.tethrlink.ui.showFailBanner
import com.tethrlink.ui.showServerNoticeBanner
import com.tethrlink.ui.showTailscaleFailureDialog
// 新版连接页：版式照桌面服务端重写（白底卡片、标题在卡片外、一行一个设置项）。
// 旧的 ConnectionScreen_OptionC 仍保留在工程里，需要回退时只改这一行。
import com.tethrlink.ui.ConnectionScreen_Teth
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.DataInputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.Socket

/**
 * MainActivityV2 — drives ConnectionScreen_OptionC instead of four
 * individual screens. All streaming / discovery logic is unchanged.
 *
 * To activate: change android:name in AndroidManifest.xml to
 * ".MainActivityV2" (or swap with MainActivity there).
 */
class MainActivityV2 : AppCompatActivity() {

    // ── 看板配色 ──────────────────────────────────────────────────────────
    // 三档 + 一个"没有值"。分开定义是因为四格各自判断阈值，颜色必须统一，
    // 否则会出现"丢帧黄、卡顿绿"这种自相矛盾的读数。
    // 随浅/深皮肤动态取值：深色保持原看板色，浅色用深色文字保证可读性。
    internal val COLOR_GOOD: Int
        get() = if (com.tethrlink.ui.TethColor.isDark) 0xFF4ADE80.toInt() else 0xFF168A4A.toInt()
    internal val COLOR_WARN: Int
        get() = if (com.tethrlink.ui.TethColor.isDark) 0xFFFBBF24.toInt() else 0xFFC77700.toInt()
    internal val COLOR_BAD: Int
        get() = if (com.tethrlink.ui.TethColor.isDark) 0xFFF87171.toInt() else 0xFFD9303E.toInt()
    internal val COLOR_NORMAL: Int
        get() = if (com.tethrlink.ui.TethColor.isDark) 0xFFFFFFFF.toInt() else 0xFF1E2A3B.toInt()
    internal val COLOR_DIM: Int
        get() = if (com.tethrlink.ui.TethColor.isDark) 0x66FFFFFF else 0x991E2A3B.toInt()
    internal val _sL = java.util.Locale.US

    // ── Network constants ─────────────────────────────────────────────────────
    internal val DEFAULT_SERVER_PORT   = 51137
    internal val DISCOVERY_PORT        = 8765
    /** 服务端的指纹应答口（见 discovery.py 的 PROBE_PORT）。 */
    internal val FINGERPRINT_PORT      = 8767

    /**
     * 控制帧哨兵：服务端的视频帧长度前缀是 4 字节大端，写这个值表示
     * "这不是一帧视频，是一条信令"。合帧上限只有 8 MiB，所以不可能是
     * 合法长度（见服务端 constants.py 的 PAUSE_FRAME_MAGIC）。
     */
    internal val PAUSE_FRAME_MAGIC     = 0xFFFFFFFF.toInt()

    /** 控制帧子类型：服务端主动停止（用户点了停止 / 关了服务端）。 */
    internal val PAUSE_SUBTYPE_STOPPED = 1

    /**
     * 带内信令 subtype：隐私模式状态，后面跟一个字节（0/1）。
     *
     * 与 [PAUSE_SUBTYPE_STOPPED] 同一条通道（帧头 `0xFFFFFFFF`），区别是它
     * **不是**会话结束，读到就更新界面开关、继续读下一帧。
     * 服务端在两种时机发它：会话刚建立（把 PC 的当前状态推过来，覆盖平板
     * 上次留下的旧值），以及 PC 界面改了开关。
     */
    internal val CONTROL_SUBTYPE_PRIVACY = 2

    /**
     * 带内信令 subtype=3：服务端 UDP 通道失效，已把视频流切回这条 TCP。
     * 收到后本地退役 UDP 通道（不发 BYE）、接着用主循环读 TCP 帧 —— 同一会话
     * 继续，不重连、不重建管线。
     */
    internal val CONTROL_SUBTYPE_FALLBACK = 3

    /**
     * 带内信令 subtype=4：服务端编码器提醒（value 是位掩码，见下）。
     * 只在握手 flags bit5 置位时才会收到；不是会话结束，弹顶部横幅提醒用户。
     */
    internal val CONTROL_SUBTYPE_NOTICE = 4
    /** 带内信令 subtype=5：服务端实时切换输入控制权限（0=禁止仅观看 / 1=允许控制）。 */
    internal val CONTROL_SUBTYPE_INPUT = 5
    /** 带内信令 subtype=6：服务端探测 P2P 恢复健康，通知客户端从 TCP 无损切回 UDP 直连。 */
    internal val CONTROL_SUBTYPE_SWITCH_UDP = 6
    internal val SERVER_NOTICE_HEVC_MISSING = 0x01
    internal val SERVER_NOTICE_AV1_MISSING = 0x02
    internal val SERVER_NOTICE_JPEG_MISSING = 0x04
    internal val SERVER_NOTICE_SOFTWARE_ENCODER = 0x08

    // ── Timeout constants ─────────────────────────────────────────────────────
    internal val CONNECT_TIMEOUT_MS    = 5000
    internal val STREAM_TIMEOUT_MS     = 3000
    internal val SURFACE_TIMEOUT_MS    = 5000L
    internal val SILENT_FRAME_LIMIT_MS = 3000L
    // 静默「久到离谱」的阈值：超过它就不是"编码器慢"能解释的了，
    // 大概率是对端半开连接（拔网线 / 平板切网 / 服务端挂起），而 TCP
    // 自己还没感知到。此时主动断开交给重连，否则界面永远停在黑屏。
    //
    // 取 20s 的理由：mutter 重建虚拟屏（改分辨率/换显示器）实测最长要
    // 8~12s 才吐第一个关键帧，15s 会在正常重建时误杀；而 30s 又太久，
    // 用户早就在等着了。20s 落在"确实不正常"和"再等等"之间。
    internal val SILENT_FATAL_MS       = 20_000L
    // 流内重同步的容忍次数。连续这么多次都滑不回合法边界，说明这条流
    // 已经彻底不是"帧头 + 载荷"了，继续滑下去只会把后续每一帧都读歪。
    internal val RESYNC_MAX_ATTEMPTS   = 3
    internal val PRE_STREAM_DELAY_MS   = 500L
    internal val READ_BUF_SIZE         = 1024 * 1024
    // 单帧上限：H.264 一帧（含 IDR）在 1512×1080 下约 300 KB，留足余量。
    // 超过它必然是长度前缀失步，不是真的帧 —— 见读循环里的校验。
    internal val MAX_FRAME_BYTES       = 8 * 1024 * 1024
    // Bounded blocking receive, so a superseded discovery listener notices
    // it has been cancelled instead of parking in receive() until a packet
    // happens to arrive.
    internal val DISCOVERY_RECEIVE_TIMEOUT_MS = 1000
    // Backoff before rebuilding discovery after it failed outright (e.g. the
    // port could not be bound), so a persistent failure retries calmly
    // rather than spinning.
    internal val DISCOVERY_RESTART_DELAY_MS   = 2000L

    // ── FPS 胶囊静置淡化 ──────────────────────────────────────────────────────
    // 胶囊常驻右上角且背景不透明，会压在投屏内容上。静置后淡化到 34%，
    // 触碰或点击立刻恢复。3.5s 是"看完一眼数字后不再需要它"的经验值。
    private val FPS_PILL_IDLE_MS   = 3500L
    private val FPS_PILL_FADE_MS   = 400L
    private val FPS_PILL_IDLE_ALPHA = 0.34f

    // ── Protocol magic bytes ──────────────────────────────────────────────────
    internal val MAGIC_HELLO = "TLHELO".toByteArray()
    internal val MAGIC_OK    = "TLOK__".toByteArray()
    internal val MAGIC_OK2   = "TLOK2_".toByteArray() // OK + server negotiated pointer input
    // 应答魔数的 GCM 变体：本连接帧用 AES-128-GCM（服务端按客户端能力位选择）
    internal val MAGIC_OK_GCM  = "TLOG__".toByteArray()
    internal val MAGIC_OK2_GCM = "TLOG2_".toByteArray()
    internal val MAGIC_BUSY  = "TLBUSY".toByteArray()

    // ── Touch input ───────────────────────────────────────────────────────────
    // Polling interval for the long-press deadline: no touch event arrives
    // while a finger rests still, so this has to be checked on a timer.
    private val LONG_PRESS_POLL_INTERVAL_MS = 50L
    // 双指滚动松手后的惯性（fling）刷新间隔：~60fps 驱动 GestureInterpreter.flingTick。
    private val FLING_FRAME_MS = 16L

    // ── Device identity ───────────────────────────────────────────────────────
    internal val DEVICE_ID: ByteArray by lazy {
        com.tethrlink.util.DeviceIdentity.getOrCreate(this)
    }

    internal lateinit var composeUiContainer: ComposeView

    // Single state drives all 4 setup screens — replaces the Int(1..4) flag
    internal val connectionState = mutableStateOf<ConnectionState>(ConnectionState.NoUsb)

    // The tablet's own USB tether address, refreshed each time Scanning is
    // entered. Shown to the user as proof the cable/tethering half of the
    // link is working, independent of whether a server has been found.
    internal val tetherAddressState = mutableStateOf<String?>(null)

    // The last server we actually completed a handshake with, kept for the
    // lifetime of the activity (not persisted across process death). Lets
    // the Scanning screen offer a direct connect that bypasses discovery
    // entirely, rather than only being tried silently after a disconnect
    // (see startStreaming's reconnect path below).
    internal var lastKnownIp:   String? = null
    internal var lastKnownPort: Int     = DEFAULT_SERVER_PORT
    internal val hasRememberedServerState = mutableStateOf(false)

    // ── Screen 5: Streaming ───────────────────────────────────────────────────
    internal lateinit var surfaceView:       SurfaceView

    /**
     * 给拆出去的扩展函数用的访问器。
     *
     * `::surfaceView.isInitialized` 这种属性引用**只在声明它的类里**可用，
     * 扩展函数写在别的文件中会报 "Backing field is not accessible"。
     * 所以把"是否已初始化"和"取实例"这两件事包成方法暴露出去。
     */
    internal fun surfaceViewReady(): Boolean = ::surfaceView.isInitialized
    internal fun sv(): SurfaceView = surfaceView
    internal lateinit var fpsPill:           LinearLayout
    // 连接失败常驻提示条（投屏页顶部）
    internal lateinit var failBanner:        LinearLayout
    internal lateinit var failBannerText:    TextView
    internal var lastFailedAddr: String? = null
    internal var lastFailedPort: Int = 0
    /**
     * FPS 胶囊的静置淡化。
     *
     * 胶囊是**唤出菜单的唯一可靠入口**（ColorOS 会截走返回手势），所以不能
     * 直接藏掉。但它常驻在右上角、背景是 90% 不透明的深色块 —— 正好压在
     * 投屏内容上，看视频/看文档都很碍事。
     *
     * 折中：静置 [FPS_PILL_IDLE_MS] 后淡到 [FPS_PILL_IDLE_ALPHA]，触碰画面
     * 或点胶囊立刻恢复满不透明。这样"平时几乎看不见，要用时一碰就有"。
     */
    private val fpsPillIdleRunnable = Runnable {
        if (!::fpsPill.isInitialized) return@Runnable
        if (fpsPill.visibility != View.VISIBLE) return@Runnable
        if (!prefs().getBoolean("fps_pill_autofade", true)) return@Runnable
        fpsPill.animate()
            .alpha(FPS_PILL_IDLE_ALPHA)
            .setDuration(FPS_PILL_FADE_MS)
            .start()
    }
    internal lateinit var overlayFps:        TextView
    private lateinit var qualityDot:        View
    internal lateinit var streamOverlay:     FrameLayout
    internal lateinit var overlayServerName: TextView
    internal lateinit var overlayFpsLarge:   TextView
    internal lateinit var overlayMode:       TextView
    internal lateinit var overlayResolution: TextView
    internal lateinit var overlayCodec:      TextView
    internal lateinit var overlayBitrate:    TextView
    internal lateinit var overlayLatency:    TextView
    internal lateinit var overlayDrop:       TextView
    internal lateinit var overlayStall:      TextView
    internal lateinit var overlaySrcFps:     TextView
    internal lateinit var detailToggle:      TextView
    private lateinit var detailToggleRow:   LinearLayout
    internal lateinit var detailHint:        TextView
    internal lateinit var detailPanel:       LinearLayout
    internal lateinit var detailScroll:      android.widget.ScrollView
    internal lateinit var inputModeBtn:      Button
    internal lateinit var resetViewBtn:      Button
    internal var mouseLockBtn: Button? = null
    internal var lastCapRawX = 0f
    internal var lastCapRawY = 0f
    private lateinit var disconnectBtn:     Button
    internal lateinit var kbBtn:             Button
    internal lateinit var imeBtn:            Button
    private lateinit var audioBtn:          Button
    @Volatile internal var audioRoutePhoneOnly = true   // 默认：只有手机有声
    internal lateinit var privacyBtn:        Button

    @Volatile internal var privacyMode = false

    @Volatile internal var userEndedSession = false
    @Volatile internal var lastFrameAtMs = 0L           // 最近收到画面的时刻（看门狗用）

    /**
     * UDP 通道已被收包线程判定断线（`onLost`）或收到服务端 BYE。
     *
     * watchdog 看到它就直接按"已断链"处理 —— 不再依赖 lastFrameAtMs 是否归零。
     * 以前 onLost 把 lastFrameAtMs 清成 0，而 watchdog 判据是
     * `lastFrameAtMs > 0 && idle > 8000`，清掉后反而永远不触发，画面就
     * 一直停在最后一帧（服务端关闭后客户端不退出、界面冻结的直接原因）。
     */
    @Volatile internal var udpLost = false
    /** UDP 静默时刻（用于给服务端切回 TCP 留宽限期，见 watchdog）。 */
    @Volatile internal var udpLostAtMs = 0L

    /**
     * 画面停顿的「已提示档位」。
     *
     * `noteStall()` 会从 IO 线程 / UDP 收包线程调用，`onDecodedFrame()` 会在
     * 帧恢复时把它归零 —— 两边不在同一线程，所以用 volatile 而不是普通字段。
     * 值：0 = 无停顿，1 = 已提示过 >1s，2 = >3s，3 = >10s。
     */
    @Volatile internal var stallNotedTier = 0
    // 上一次连接是否失败过 / 失败原因（一句人话）。
    //
    // 为什么要单独存：概览页的状态芯片原来是「待连接」，而「待连接」既可能
    // 是"还没开始"、也可能是"刚才失败了"，用户分不清该不该重试。把失败
    // 这件事记下来，卡片就能明确说「上次没连上」并把主按钮换成「重试」。
    // 连接成功时清掉，避免成功之后还挂着旧错误。
    //
    // 用 mutableStateOf 而不是普通 @Volatile 字段：这个值要参与 Compose 重组。
    // 普通字段改动**不会**触发重组，界面会一直停在"没失败"的样子 —— 那个
    // 现象排查起来非常费劲（改了代码、logcat 也对，就是界面不更新）。
    internal val lastConnectFailedState = mutableStateOf(false)
    internal val lastConnectErrorState = mutableStateOf<String?>(null)
    internal var watchdogJob: Job? = null
    internal lateinit var connChip:          android.widget.TextView
    internal lateinit var fpsCapChip:        android.widget.TextView
    internal lateinit var imeEdit:           ImeBridgeEditText

    // ── Discovered server ─────────────────────────────────────────────────────
    internal var discoveredIp:       String? = null
    internal var discoveredPort:     Int     = DEFAULT_SERVER_PORT
    internal var discoveredName:     String  = "TethrLink Server"
    internal var discoveredHostname: String  = ""
    internal var discoveredSystem:   String  = ""
    internal var discoveredRes:      String  = ""

    // ── Coroutines ────────────────────────────────────────────────────────────
    // SupervisorJob + 异常处理器：子任务（输入泵/心跳/解码/更新）互不连坐，
    // 单个协程异常不会取消整个会话作用域，也不会静默丢失异常。
    internal val ioScope        = CoroutineScope(
        SupervisorJob() + Dispatchers.IO + CoroutineExceptionHandler { _, e ->
            android.util.Log.e("TethrLink", "ioScope 未捕获异常: ${e.message}", e)
        }
    )
    internal var streamJob:     Job? = null
    internal var clipboardSync: com.tethrlink.net.ClipboardSync? = null
    internal var pendingClipTest: String? = null
    internal var listenJob:     Job? = null
    internal var stateJob:      Job? = null
    // 服务端链路统计（UDP 8766，每秒一包）：End 覆盖层的全部实时指标。
    // 收包与解析都在 net/StatsChannel 里，这里只负责把数字放进界面。
    internal val statsChannel by lazy {
        com.tethrlink.net.StatsChannel(
            ioScope,
            onStats = { s ->
                applyLinkStats(s)
                // 顺带刷新分辨率/帧率 —— 每秒一次，跟着实际流走。
                // 只在握手时写一次的话，改完设置重连、或服务端换了尺寸，
                // 这两个数字会一直停在旧值上（用户会以为没生效）。
                val w = streamWidthPx
                val h = streamHeightPx
                if (w > 0 && h > 0) overlayResolution.text = w.toString() + "×" + h
            },
            onServerFpsCap = { cap -> updateFpsCap(cap) }
        )
    }

    // ── 看板：链路实时数据状态（逻辑见 session/StatsBoard.kt）──────────────
    internal var lastLinkStats: com.tethrlink.net.LinkStats? = null
    @Volatile internal var lastInputSentAtMs = 0L
    internal var measuredLatencyMs = -1
    internal var measuredLatencyAtMs = 0L
    internal var lastDroppedSeen = -1
    @Volatile internal var droppedPerSec = -1
    internal var detailExpanded = false
    internal var mergedStats: com.tethrlink.net.LinkStats? = null
    internal var discoverySocket: DatagramSocket? = null

    internal val discoveryGeneration = java.util.concurrent.atomic.AtomicInteger(0)

    internal var networkCallback: android.net.ConnectivityManager.NetworkCallback? = null

    @Volatile internal var preferManualWifiAddr = false

    @Volatile internal var discoveryAddrFails = 0
    @Volatile internal var discoveryAddrBlocked: String? = null

    /** 同一个发现地址连续失败几次就放弃（5s 超时 × 3 ≈ 15s，够用户看清提示）。 */
    internal val DISCOVERY_ADDR_FAIL_LIMIT = 3

    /**
     * "已有一个连接尝试在进行中"的互斥闸门。
     *
     * ★ 为什么必须是原子量：`startStreaming` 的调用点分散在发现协程、
     * watchdog 重连、UI 回调、Intent 处理里，它们彼此不共享锁。之前只有
     * `streaming` 布尔判断，而 `streaming` 要等会话 teardown 才清回 false ——
     * 一次失败要 5s 超时，这 5s 里广播（每 2s 一条）能再进来两次，加上
     * watchdog，实测叠到 **4 个线程同时 connecting**，日志刷屏、界面狂闪。
     *
     * 用 AtomicBoolean 的 compareAndSet 而不是普通 bool：普通 bool 的
     * 读-判断-写三步之间都有竞态窗口。
     */
    internal val connecting = java.util.concurrent.atomic.AtomicBoolean(false)
    /** 连接进行中又收到的新目标（切换设备/手填地址），旧尝试结束后立即改连。 */
    @Volatile internal var pendingConnect: Pair<String, Int>? = null

    /** UDP 帧解密失败计数（见 onUdpFrame 里的说明）。 */
    internal val udpDecryptFails = java.util.concurrent.atomic.AtomicLong(0)

    // 会话代次。每次 startStreaming 递增，watchdog 记住自己那一代，
    // 发现代次变了就静默退场 —— 否则重连后旧 watchdog 还活着，会和新的
    // 一起抢着关 socket、抢着重连，表现是"刚连上又被踹下去"。
    internal val streamGeneration = java.util.concurrent.atomic.AtomicInteger(0)

    /**
     * 服务端主动结束了会话（收到了控制帧）。
     *
     * 单独一个类型是为了让错误处理能把它和"链路断了"分开：前者不是故障，
     * 不该弹"连接失败"对话框 —— 那是用户自己在电脑上点了停止。
     */
    internal class ServerPausedException(message: String) : Exception(message)

    /**
     * 服务端主动停止了投屏。
     *
     * 置位后不再自动重连：服务端已经不听 accept 了，自动重试只会连着失败
     * 然后弹"连接失败"对话框 —— 用户自己点的停止，被报成错误。
     * 只有用户手动点连接（进 startStreaming）才清掉。
     */
    @Volatile internal var serverPaused = false
    // 自动重连或高色深回退期间保留最后一帧画面，只挂顶部重连横幅而不切回连接页。
    @Volatile internal var autoReconnecting = false
    @Volatile internal var highColorFallbackRetry = false
    @Volatile internal var lastAdvertisedExtraCaps = 0

    // True from the moment a stream attempt starts until its teardown has
    // finished with it. Discovery's loop guard reads this instead of
    // `streamJob?.isActive`: that job is still active while running the very
    // finally block that restarts discovery, so a fresh listener could see
    // "still streaming" and exit before its first receive().
    @Volatile internal var streaming = false
    /** 投屏期间锁定的方向：true = 横屏（默认），false = 竖屏；不跟随系统自动旋转。 */
    @Volatile internal var streamLandscape = true
        set(value) {
            field = value
            // 投屏开关直接决定"要不要藏起 Android 自己的鼠标箭头"，
            // 在这里统一挂钩，省得去改 5 处 streaming = false 的赋值点还漏掉。
            if (::surfaceView.isInitialized) {
                surfaceView.post { syncPointerVisibility() }
                // 再补一次：连上的瞬间界面正在从设置页切到投屏页
                // （compose 容器 GONE / surfaceView VISIBLE），布局与焦点
                // 都还没稳定，此时设进去的图标会被随后的一次 layout 顶掉。
                // 300ms 是实测能覆盖这段切换的保守值。
                surfaceView.postDelayed({ syncPointerVisibility() }, 300)
            }
        }

    /**
     * 当前连接真正在用的解码器。
     *
     * `decoder` 在连接协程里是**局部变量**，Surface 重建回调（Activity 层）
     * 拿不到它，所以在这里留一个引用：SurfaceView 退后台再回来时，
     * 要把新 Surface 塞回解码器，否则画面永远黑着（见 StreamDecoder.rebindSurface）。
     */
    @Volatile internal var activeDecoder: StreamDecoder? = null

    internal var effectiveFps: Int = 0
    internal var panelActualHz: Int = 0
    internal var frameCount  = 0
    internal var fpsLastTime = System.currentTimeMillis()
    internal val fpsSamples  = ArrayDeque<Int>()
    internal val renderedSamples = ArrayDeque<Int>()
    internal var lastRenderedTotal = 0L
    internal var lastDecoderDroppedTotal = 0L
    @Volatile internal var appRenderedFps = -1
    @Volatile internal var clientDropPerSec = 0
    @Volatile internal var clientDropTotal = 0L
    internal var lastLinkStatsDropTotal = 0L
    internal var lastLinkStatsNackTotal = 0L

    internal val logLines = mutableListOf<String>()
    internal val logState = mutableStateOf<List<String>>(emptyList())

    // ── Touch input state (set up per connection, torn down on disconnect) ────
    // Written from the streaming coroutine (IO dispatcher), read from the main
    // thread inside the touch listener and the long-press poll — volatile for
    // cross-thread visibility.
    @Volatile internal var inputSupported: Boolean = false
    @Volatile internal var hostInputAllowed: Boolean = true
    @Volatile internal var inputOutputStream: java.io.OutputStream? = null

    internal fun canSendRemoteInput(): Boolean =
        inputSupported && hostInputAllowed && allowControlState.value

    internal fun applyRemoteInputAllowed(allowed: Boolean) {
        hostInputAllowed = allowed
        if (allowed) {
            inputSupported = true
        } else {
            cancelActiveNativeTouches()
            if (mouseButtonsHeld != 0) syncMouseButtons(0)
            if (mouseLockEnabled || surfaceView.hasPointerCapture()) disableMouseLock()
            releaseHardwareModifiers()
        }
        syncOverlayControlPermLabel()
        val msg = if (allowed) "服务端已允许输入控制" else "服务端已禁止输入控制（仅观看）"
        appendLog(msg)
        android.widget.Toast.makeText(this, msg, android.widget.Toast.LENGTH_SHORT).show()
    }

    internal fun syncOverlayControlPermLabel() {
        val btn = findViewById<android.widget.Button>(R.id.controlPermBtn) ?: return
        btn.text = when {
            !inputSupported || !hostInputAllowed -> "服务端仅看"
            allowControlState.value -> "控制:开"
            else -> "仅观看"
        }
    }

    internal fun saveScreenshotToGallery() {
        if (!streaming || !surfaceView.holder.surface.isValid ||
            surfaceView.width <= 0 || surfaceView.height <= 0
        ) {
            android.widget.Toast.makeText(this, "当前暂无可截取画面", android.widget.Toast.LENGTH_SHORT).show()
            return
        }
        if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.N) {
            android.widget.Toast.makeText(this, "当前系统版本不支持画面截图", android.widget.Toast.LENGTH_SHORT).show()
            return
        }
        val bmp = android.graphics.Bitmap.createBitmap(
            surfaceView.width, surfaceView.height, android.graphics.Bitmap.Config.ARGB_8888,
        )
        android.view.PixelCopy.request(
            surfaceView,
            bmp,
            { res ->
                if (res != android.view.PixelCopy.SUCCESS) {
                    bmp.recycle()
                    runOnUiThread {
                        android.widget.Toast.makeText(this, "截图失败（code=$res）", android.widget.Toast.LENGTH_SHORT).show()
                    }
                    return@request
                }
                ioScope.launch {
                    val savedPath = runCatching {
                        val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.US)
                            .format(java.util.Date())
                        val name = "tethrlink-$stamp.png"
                        if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.Q) {
                            val cv = android.content.ContentValues().apply {
                                put(android.provider.MediaStore.Images.Media.DISPLAY_NAME, name)
                                put(android.provider.MediaStore.Images.Media.MIME_TYPE, "image/png")
                                put(
                                    android.provider.MediaStore.Images.Media.RELATIVE_PATH,
                                    android.os.Environment.DIRECTORY_PICTURES + "/TethrLink",
                                )
                            }
                            val uri = contentResolver.insert(
                                android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI, cv,
                            ) ?: error("MediaStore insert failed")
                            contentResolver.openOutputStream(uri)?.use { out ->
                                bmp.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, out)
                            } ?: error("openOutputStream failed")
                            "Pictures/TethrLink/$name"
                        } else {
                            val dir = java.io.File(
                                getExternalFilesDir(android.os.Environment.DIRECTORY_PICTURES),
                                "TethrLink",
                            )
                            dir.mkdirs()
                            val file = java.io.File(dir, name)
                            java.io.FileOutputStream(file).use { out ->
                                bmp.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, out)
                            }
                            file.absolutePath
                        }
                    }
                    bmp.recycle()
                    runOnUiThread {
                        savedPath.onSuccess { p ->
                            appendLog("截图已保存：$p")
                            android.widget.Toast.makeText(this@MainActivityV2, "截图已保存：$p", android.widget.Toast.LENGTH_SHORT).show()
                        }.onFailure { e ->
                            appendLog("截图保存失败：${e.message}")
                            android.widget.Toast.makeText(this@MainActivityV2, "截图保存失败", android.widget.Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            },
            android.os.Handler(android.os.Looper.getMainLooper()),
        )
    }
    /** 外接键盘当前按住的 HID 修饰位，以及具体按住的修饰键 usage 位图（0xE0~0xE7）。 */
    @Volatile internal var hwModifierBits: Int = 0
    @Volatile internal var hwModifierUsageMask: Int = 0
    /** 已显式发给远端的修饰键位（含按 metaState 自动补发的位），用于去重与抬键回收。 */
    @Volatile internal var remoteModBits: Int = 0
    @Volatile internal var gestureInterpreter: GestureInterpreter? = null
    @Volatile internal var activeSocket: java.net.Socket? = null

    @Volatile internal var streamWidthPx: Int = 0
    @Volatile internal var streamHeightPx: Int = 0
    @Volatile internal var streamLetterboxed: Boolean = false

    // Guards the shared socket output stream so a batch of pointer actions is
    // written as one contiguous unit rather than interleaved with another.
    internal val inputWriteLock = Object()

    // 指针发送队列的上限。正常情况下队列长度只有个位数（单个发送泵即时
    // 取走），超过这个数说明写端堵住了；此时宁可丢旧位置也不能让一串
    // 过时的光标坐标慢慢倒出去 —— 那看起来正是"光标自己乱跑"。
    internal val INPUT_OUT_QUEUE_CAP = 128

    internal var heartbeatJob: kotlinx.coroutines.Job? = null

    // ── 多设备屏幕墙注册表状态 ────────────────────────────────────────────────
    internal val registeredDevicesState =
        mutableStateOf<List<com.tethrlink.input.RegisteredDevice>>(emptyList())
    internal val activeDeviceIdState = mutableStateOf<String?>(null)
    internal val pendingQrPairState =
        mutableStateOf<com.tethrlink.input.ParsedPairingQr?>(null)
    private var scanTargetDeviceId: String? = null

    private fun refreshDeviceRegistry() {
        val devices = com.tethrlink.input.DeviceRegistry.loadAll(this)
        registeredDevicesState.value = devices
        activeDeviceIdState.value = com.tethrlink.input.DeviceRegistry.activeId(this)
    }

    private fun activateRegisteredDevice(
        dev: com.tethrlink.input.RegisteredDevice,
        connectNow: Boolean,
    ) {
        if (dev.psk.isNotBlank()) {
            com.tethrlink.input.PairingStore.save(this, dev.psk)
        }
        saveMode(dev.mode)
        if (dev.mode != "usb" && dev.host.isNotBlank()) {
            saveAddrFor(dev.mode, dev.host, dev.port)
        }
        reloadSettingsForMode()
        com.tethrlink.input.DeviceRegistry.setActiveId(this, dev.id)
        if (connectNow) {
            registeredDevicesState.value =
                com.tethrlink.input.DeviceRegistry.touchConnected(this, dev.id)
        } else {
            refreshDeviceRegistry()
        }
        activeDeviceIdState.value = dev.id
        appendLog("已切换设备：${dev.name}（${dev.mode} ${dev.displayAddress()}）")
        if (connectNow) {
            userEndedSession = false
            if (dev.mode == "usb") {
                startStreamingFromMode()
            } else if (dev.host.isNotBlank()) {
                if (dev.mode == "wifi") preferManualWifiAddr = true
                // 目标明确：同步更新重试/失败提示使用的地址，避免沿用上一次
                // 测试遗留的局域网 IP（例如 Tailscale 模式下却显示 172.x）。
                lastKnownIp = dev.host
                lastKnownPort = dev.port
                startStreaming(dev.host, dev.port)
            }
        }
    }

    // 扫码配对：ZXing 的 CaptureActivity 自带相机预览与权限申请，
    // 扫到 tethrlink://pair?psk=...（及可选 name/host/port/mode）后存入 Keystore 并登记进设备表。
    private val scanLauncher = registerForActivityResult(
        com.journeyapps.barcodescanner.ScanContract()
    ) { result ->
        val contents = result.contents
        val targetId = scanTargetDeviceId
        scanTargetDeviceId = null
        if (contents.isNullOrBlank()) return@registerForActivityResult
        val parsed = com.tethrlink.input.DeviceRegistry.parsePairingUri(contents)
        if (parsed == null) {
            appendLog("配对失败：二维码内容无法识别")
            return@registerForActivityResult
        }
        if (com.tethrlink.input.PairingStore.save(this, parsed.psk)) {
            appendLog("配对完成，密钥已存入 Android Keystore")
        } else {
            appendLog("配对失败：Keystore 写入异常")
            return@registerForActivityResult
        }
        if (targetId != null) {
            val existing = registeredDevicesState.value.firstOrNull { it.id == targetId }
            if (existing != null) {
                val updated = existing.copy(
                    psk = parsed.psk,
                    name = parsed.name?.takeIf { existing.name.isBlank() } ?: existing.name,
                    host = parsed.host?.takeIf { existing.host.isBlank() } ?: existing.host,
                    port = parsed.port ?: existing.port,
                )
                val (list, saved) = com.tethrlink.input.DeviceRegistry.upsert(this, updated)
                registeredDevicesState.value = list
                activeDeviceIdState.value = saved.id
                com.tethrlink.input.DeviceRegistry.setActiveId(this, saved.id)
                appendLog("已更新「${saved.name}」的二维码配对密钥")
                return@registerForActivityResult
            }
        }
        // 新设备扫码：弹出登记表确认名称/接入方式/地址并写入注册表
        pendingQrPairState.value = parsed
    }

    /**
     * 出站输入统一加密：帧格式是 type(1)|len(1)|payload，
     * 交给 FrameCrypto.seal 把 payload 换成 iv|tag|ct。
     * 未握手时 current 为空，退回明文（此时也还没建立会话）。
     */
    internal fun sealInput(frame: ByteArray): ByteArray {
        val crypto = FrameCrypto.current ?: return frame
        if (frame.size < 3) return frame
        val type = frame[0].toInt() and 0xFF
        return crypto.seal(type, frame.copyOfRange(2, frame.size))
    }

    private fun launchPairingScan(targetDevice: com.tethrlink.input.RegisteredDevice? = null) {
        scanTargetDeviceId = targetDevice?.id
        val options = com.journeyapps.barcodescanner.ScanOptions().apply {
            setDesiredBarcodeFormats(com.journeyapps.barcodescanner.ScanOptions.QR_CODE)
            setPrompt(
                if (targetDevice != null) "为「${targetDevice.name}」扫描新的配对二维码"
                else "扫描电脑上的配对二维码"
            )
            setBeepEnabled(false)
            setOrientationLocked(false)
        }
        try {
            scanLauncher.launch(options)
        } catch (e: Exception) {
            scanTargetDeviceId = null
            appendLog("扫码界面无法启动：${e.javaClass.simpleName} ${e.message ?: ""}")
        }
    }
    @Volatile internal var frameCrypto: FrameCrypto? = null
    /** 本次会话的 UDP 视频通道；null 表示画面走 TCP。 */
    @Volatile internal var udpTransport: com.tethrlink.net.UdpVideoTransport? = null

    /** UDP 整帧放弃的次数（RUDP 超时）。只用于日志与看板，不参与控制流。 */
    internal val udpKeyframeWaits = java.util.concurrent.atomic.AtomicLong(0)
    /** 上次主动请求关键帧的时刻（限流：同一次丢帧只发一次，别把上行刷爆）。 */
    @Volatile internal var lastKeyframeReqAtMs = 0L

    /**
     * 让服务端立刻产一个关键帧（0x0B RequestKeyframe）。
     *
     * 用在丢帧后盲等 IDR 的场景：不发只能等下一个自然关键帧（GOP 1 秒），
     * 发了服务端 force-key-unit，通常一两帧内恢复。限流 300ms ——
     * 连续丢多帧时只发一次，避免把客户端上行刷满（也让服务端不会反复
     * 强制编码器出 I 帧，那反而会把码率顶爆）。
     *
     * 只走 inputOutputStream（TCP 控制连接）：UDP 视频通道是下行，没有
     * 上行；服务端收到后在 tlstream 的 stdin 发 `keyframe` 命令。
     */
    /** 1Hz 上报客户端 RUDP 拥塞统计（P95 RTT / 丢帧增量 / NACK 增量），驱动服务端主动自适应。 */
    internal fun sendLinkStats(rttP95Ms: Int, dropDelta: Int, nackDelta: Int) {
        if (inputOutputStream == null) return
        if (FrameCrypto.current == null) return
        enqueueDiscreteInputFrames(
            listOf(InputCodec.linkStats(rttP95Ms, dropDelta, nackDelta))
        )
    }

    internal fun requestKeyframeIfNeeded() {
        val now = System.currentTimeMillis()
        // 高延迟/弱网自适应节流：避免 300ms 一次连发关键帧请求引发 IDR 风暴把画面压糊。
        val rttP95 = com.tethrlink.net.UdpVideoTransport.Rtt.stats().p95.coerceAtLeast(0)
        val cooldownMs = if (rttP95 >= 60) (rttP95 * 4L).coerceIn(900L, 1800L) else 350L
        if (now - lastKeyframeReqAtMs < cooldownMs) return
        lastKeyframeReqAtMs = now
        if (inputOutputStream == null) return
        if (FrameCrypto.current == null) return
        enqueueDiscreteInputFrames(listOf(InputCodec.requestKeyframe()))
    }

    /**
     * 单个候选地址的打洞超时。
     *
     * 同网段正常情况下第一包往返就通（实测 7ms），2s 已经非常宽裕；
     * 跨网段（Tailscale 直连 / 公网）稍微慢一点，但也在这个量级。
     * 拖长了只是让"UDP 不通"的情况多等几秒，而那时用户盯着的是黑屏。
     *
     * ⚠ 历史上这里和服务端的看门狗撞过车：tlstream 原来有一条"对端
     * 3000ms 内不可写就判定断线"的规则，而这个值也恰好是 3000 —— 两者
     * **同时到期**，日志里表现为：
     *     19:18:48  客户端开始打洞（最多 3s）
     *     19:18:53  tlstream: 对端 3000 ms 内不可写，判定断线
     *     19:18:56  C++ 管线退出，返回码 1
     * 打洞还没结束，服务端已经把 TCP 连接关了；客户端接下来读帧立刻
     * `EOFException`，屏幕全黑、只有鼠标能动。
     *
     * 根因在服务端那侧（它不该把"缓冲区满"当成"对端死了"），已把
     * kSendTimeoutMs 放宽到 20s。这边保持 2s 不动，理由是用户体感：
     * 打洞超过 2 秒还没成，多等也不会有奇迹，不如赶快退回 TCP 上画面。
     */
    internal val UDP_PUNCH_TIMEOUT_MS = 2000

    /**
     * 同网段（或回环）地址打洞的总时限。
     *
     * 这是主战场：Wi-Fi 模式下 90% 的连接都该走这条路，所以给得比较宽。
     * 服务端看门狗已经放宽到 20s，这里不再受它约束，纯粹是"等多久算白等"
     * 的产品判断。
     */
    internal val UDP_PUNCH_TOTAL_BUDGET_MS = 2200L

    internal val UDP_PUNCH_FALLBACK_BUDGET_MS = 2600L

    /**
     * 等 UDP 坐标行的上限。
     *
     * 服务端把「握手应答 + 坐标行」一次写出，但两者到达时刻由网络决定：
     * 读完 31 字节应答时坐标往往还在路上。这是**上限**不是固定等待 ——
     * 正常情况下第一次轮询就到了，只有服务端真没追加（老版本 / 仅 TCP）
     * 时才会等满。
     */
    internal val UDP_COORD_WAIT_MS = 200
    internal var lastFailureToastMs = 0L
    internal var tailscaleErrorDialog: androidx.appcompat.app.AlertDialog? = null
    internal var audioPlayer: com.tethrlink.input.AudioPlayer? = null

    /**
     * 预共享密钥。来自配对（扫码），存于本地；**没有内置默认值** ——
     * 写死在 APK 里的密钥用 strings 就能提取，那样的加密等于没有。
     */
    internal fun sessionPsk(): String {
        val k = com.tethrlink.input.PairingStore.load(this)
        // 打印指纹：密钥对不上时，这是唯一能在两端对照的信息。
        // 之前存了什么完全不可见，只能靠猜"是不是没扫上"。
        android.util.Log.i("TethrLink", "PSK 指纹: " +
            (if (k.isEmpty()) "(空)" else k.take(8) + "…  len=" + k.length))
        return k
    }

    // True from a down that landed on video until the matching up/cancel, so a
    // down rejected by VideoGeometry (touch on a letterbox bar) can't leave a
    // later move/up calling into GestureInterpreter without a matching down.
    // Volatile: reset from the streaming coroutine's teardown (IO dispatcher)
    // but read/written from the main-thread touch listener.
    @Volatile internal var touchGestureActive = false

    companion object {
        /**
         * 主触点的 slot 编号。
         *
         * mutter 的 `NotifyTouchDown/Motion` 按 slot 区分触点，`NotifyTouchUp`
         * 只收 slot。当前客户端只发单点，所以恒为 0 —— 但协议里仍然带这个
         * 字段，多指手势将来要靠它（`NotifyTouch*` 是完整的多点接口，能
         * 表达真实的双指缩放，只是客户端还没发）。
         */
        private const val TOUCH_SLOT_PRIMARY = 0
    }

    // ── Foreground / lock suspension (cooperative, not a security boundary —
    // the real boundary is server-side; a modified client could ignore this) ──
    // True whenever input must not be sent even though a session is active:
    // backgrounded, split-screen, or the screen locked. Touched only from the
    // main thread (lifecycle callbacks, the registered receiver, and the
    // touch listener), so unlike the fields above these don't need @Volatile.
    internal var inputSuspended = false
    private var isActivityResumed = false
    private var screenOffReceiver: BroadcastReceiver? = null
    /** 息屏/锁屏前软键盘是开着的：解锁回来后自动恢复键盘，方便直接输入电脑锁屏密码。 */
    private var imeRestorePending: Boolean = false

    // ── Back press: reveal/dismiss the streaming overlay ─────────────────────
    // The surface has no tap-to-reveal click listener (see onCreate): a tap
    // on the video always risks being pointer input, so it can never
    // unambiguously mean "show the overlay" — not just while touch input is
    // active. Back press is therefore the only way to bring the overlay back
    // up while streaming; the overlay keeps its own tap-to-dismiss (also in
    // onCreate) so it can still be closed once revealed. Enabled only while
    // the streaming screen is showing (see showStreamingScreen/
    // showConnectionState), so back keeps its normal "leave the activity"
    // meaning everywhere else.
    internal val overlayBackCallback = object : OnBackPressedCallback(false) {
        override fun handleOnBackPressed() {
            if (mouseLockEnabled || (android.os.Build.VERSION.SDK_INT >= 26 && ::surfaceView.isInitialized && surfaceView.hasPointerCapture())) {
                disableMouseLock()
                return
            }
            if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
                mouseSyntheticPrimary = false
                syncMouseButtons(0)
            }
            streamOverlay.visibility =
                if (streamOverlay.visibility == View.VISIBLE) View.GONE else View.VISIBLE
        }
    }

    internal val inputHandler = Handler(Looper.getMainLooper())
    internal val SPEEDTEST_PORT = 51138
    internal val POINTER_KEEPALIVE_MS = 250L
    // 心跳只在"刚刚还有人在操作"的窗口内重发。之前是无条件一直发，
    // 于是最后一次触摸的位置每 250ms 被重新断言一次 —— 本机鼠标能移动，
    // 但立刻被拽回那个点，看起来就是"鼠标不受控制地钉在屏幕中间"。
    private val POINTER_KEEPALIVE_WINDOW_MS = 2500L
    @Volatile internal var lastPointerInputAt = 0L

    // 指针心跳：把"当前位置"每 250ms 重发一次。
    //
    // 为什么需要：远端是用 uinput 绝对坐标设备注入的，扩展屏（多输出）下
    // 合成器要持续收到运动事件才会重新计算光标在哪块输出上；一旦静止，
    // 光标就"睡"在原地，表现为移动来了却不跟手 —— 这与用户观察到的
    // "按住左键才动""卡卡的"完全一致。周期性重发同一位置是最小代价的唤醒。
    internal var lastMoveX = -1f
    internal var lastMoveY = -1f
    internal var mouseButtonsHeld = 0
    internal var mouseSyntheticPrimary = false
    // 触碰/混合模式流内不嵌远端光标：按最近输入源（鼠标 vs 手指）决定本地光标图标显隐
    @Volatile internal var selfDrawnCursorStream = false
    @Volatile internal var mouseSource = com.tethrlink.MouseSource.ANDROID_MOUSE
    internal var mouseLockEnabled = false
    @Volatile internal var lastPointerWasMouse = false
    internal val pointerSlotMap = HashMap<Int, Int>()
    /** 空间换时间：32 槽原始数组 + 位图替代 HashMap<Int, NormalisedPoint>/Pair/HashSet（零装箱）。 */
    internal val touchCoordX = FloatArray(32)
    internal val touchCoordY = FloatArray(32)
    internal val touchDownNormX = FloatArray(32)
    internal val touchDownNormY = FloatArray(32)
    internal val touchDownPxX = FloatArray(32)
    internal val touchDownPxY = FloatArray(32)
    internal var touchActiveMask = 0
    internal var touchMovedMask = 0
    internal var udpTrackTouchMask = 0
    internal var udpTrackMouseMask = 0
    internal val pointerKeepalive = object : Runnable {
        override fun run() {
            // libei 指针自带精确定位与 region 映射，无需定期重发幽灵指针移动来抢占触控。
        }
    }
    internal val longPressPoll = object : Runnable {
        override fun run() {
            val interpreter = gestureInterpreter ?: return
            dispatchPointerActions(interpreter.checkLongPress(SystemClock.uptimeMillis()))
            inputHandler.postDelayed(this, LONG_PRESS_POLL_INTERVAL_MS)
        }
    }
    // 默认 both 模式：Moonlight 风格触控→鼠标识别器 + 单一次性定时器驱动（无轮询）
    internal val touchPointerRecognizer = TouchPointerRecognizer()
    internal val touchRecognizerTimer = object : Runnable {
        override fun run() = handleRecognizerTimer()
    }
    // 原生触控通路的「长按 = 鼠标右键」与「轻点再按住拖 = 鼠标左键拖拽」：
    // 长按采用 650ms 一次性 Handler 定时器（非轮询），触发前仅取消远端原生触点
    // （resetLongPress=false，避免把刚置位的 FIRED 状态当成需要补发裸 ReleaseRightButton），
    // 定位光标后再发右键按下，松手时由 SurfaceTouchController 抬起右键。
    internal val longPressDetector = LongPressDetector()
    internal val tapDragEscalator = com.tethrlink.input.TapDragEscalator()
    internal var longPressNormPos = NormalisedPoint(0.5f, 0.5f)
    internal val nativeLongPressRunnable = object : Runnable {
        override fun run() {
            val actions = longPressDetector.checkTimeout(SystemClock.uptimeMillis())
            if (actions.contains(LongPressDetector.Action.FireRightClick)) {
                cancelActiveNativeTouches(resetLongPress = false)
                longPressDetector.markFiredAfterNativeCancel()
                surfaceView.performHapticFeedback(
                    android.view.HapticFeedbackConstants.LONG_PRESS,
                )
                dispatchPointerActions(
                    listOf(
                        PointerAction.Move(longPressNormPos.x, longPressNormPos.y),
                        PointerAction.Button(InputCodec.BUTTON_RIGHT, true),
                    ),
                )
            }
        }
    }
    // 双指滑动松手后的惯性滚动：每 ~16ms 取一次 flingTick，直到速度衰减到阈值或被打断。
    internal val flingRunnable = object : Runnable {
        override fun run() {
            val interpreter = gestureInterpreter ?: return
            if (!interpreter.isFlinging) return
            dispatchPointerActions(interpreter.flingTick(SystemClock.uptimeMillis()))
            if (interpreter.isFlinging) inputHandler.postDelayed(this, FLING_FRAME_MS)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        installCrashLogger()
        setContentView(R.layout.activity_main)
        com.tethrlink.ui.TethTheme.load(this)
        com.tethrlink.update.UpdateManager.checkAndPrompt(this)

        // 首次升级自动迁移旧版地址与 PSK 到多设备注册表
        com.tethrlink.input.DeviceRegistry.seedFromLegacyIfEmpty(
            ctx = this,
            legacyMode = savedMode(),
            legacyAddrs = mapOf(
                "wifi" to addrFor("wifi"),
                "ssh" to addrFor("ssh"),
                "tail" to addrFor("tail"),
            ),
            legacyPsk = com.tethrlink.input.PairingStore.load(this),
        )
        // 修复旧测试遗留的错误绑定（如 Wi-Fi 条目填了 100.x 组网地址），
        // 并让全局"模式 + 地址"始终吃当前激活设备的绑定，而不是被测试
        // 改脏的旧 addr_* 槽位覆盖。
        val devices = com.tethrlink.input.DeviceRegistry.repairBindings(this)
        registeredDevicesState.value = devices
        val activeId = com.tethrlink.input.DeviceRegistry.activeId(this)
        val active = devices.firstOrNull { it.id == activeId } ?: devices.firstOrNull()
        if (active != null) {
            if (active.id != activeId) com.tethrlink.input.DeviceRegistry.setActiveId(this, active.id)
            if (savedMode() != active.mode) saveMode(active.mode)
            if (active.mode != "usb" && active.host.isNotBlank()) {
                saveAddrFor(active.mode, active.host, active.port)
            }
            reloadSettingsForMode()
            activeDeviceIdState.value = active.id
        } else {
            activeDeviceIdState.value = null
        }
        sanitizeModeAddrs()

        composeUiContainer = findViewById(R.id.composeUiContainer)
        composeUiContainer.setContent {
            ConnectionScreen_Teth(
                state = connectionState.value,
                tetherAddress = tetherAddressState.value,
                // Wi-Fi/Tailscale 的"当前可用地址"由广播发现给出模型，
                // 界面直接显示它 —— 用户不再需要手填一个会过期的 IP。
                discoveredAddress = discoveredIp?.let { "$it:$discoveredPort" },
                hasRememberedServer = hasRememberedServerState.value,
                lastConnectFailed = lastConnectFailedState.value,
                lastErrorMessage = lastConnectErrorState.value,
                logLines = logState.value,
                onEnableTether = {
                    try {
                        startActivity(Intent("android.settings.TETHER_SETTINGS"))
                    } catch (_: Exception) {
                        startActivity(Intent(Settings.ACTION_WIRELESS_SETTINGS))
                    }
                },
                onTestDevice = { dev -> testAndRecommend(dev) },
                measureStatus = measureStatusState.value,
                onStartExtending = { startStreamingFromMode() },
                onConnectToLastKnown = {
                    // 用户明确想连 —— 解除"主动退出"的封锁。
                    userEndedSession = false
                    lastKnownIp?.let { ip -> startStreaming(ip, lastKnownPort) }
                },
                onConnectManual = { m, host, port ->
                    saveMode(m)
                    saveAddrFor(m, host, port)
                    // 用户明确填了地址并点了连接 —— 意图就是"连这个"，
                    // 别让自动发现抢走。手填值优先。
                    if (m == "wifi") preferManualWifiAddr = true
                    userEndedSession = false   // 用户明确要连，解除封锁
                    lastKnownIp = host
                    lastKnownPort = port
                    startStreaming(host, port)
                },
                initialAddrs = mapOf(
                    "wifi" to addrFor("wifi"),
                    "ssh" to addrFor("ssh"),
                    "tail" to addrFor("tail"),
                ),
                initialMode = savedMode(),
                onModeChange = { m ->
                    saveMode(m)          // 先把模式落盘，pKey() 才会指向新模式的键
                    // 模式选择与已注册设备绑定：切到某模式时，如果注册表里
                    // 有绑定该模式的设备，自动切到最近使用的那台并采用它的
                    // 地址，后续连接直接吃已注册设备的绑定。
                    val devices = registeredDevicesState.value
                    val current = devices.firstOrNull { it.id == activeDeviceIdState.value }
                    if (current != null && current.mode != m) {
                        val same = devices.filter { it.mode == m }
                            .maxByOrNull { it.lastConnectedMs }
                        if (same != null) {
                            if (same.mode != "usb" && same.host.isNotBlank()) {
                                saveAddrFor(same.mode, same.host, same.port)
                            }
                            com.tethrlink.input.DeviceRegistry.setActiveId(this, same.id)
                            activeDeviceIdState.value = same.id
                        }
                    }
                    reloadSettingsForMode()
                },
                selectedFps = fpsState.value,
                onFpsChange = { f -> fpsState.value = f; saveFps(f) },
                selectedMirror = mirrorState.value,
                onMirrorChange = { v -> mirrorState.value = v; saveMirror(v) },
                selectedScale = scaleState.value,
                onScaleChange = { m -> saveScale(m) },
                selectedCodec = codecState.value,
                onCodecChange = { c -> saveCodec(c) },
                selectedEnc = encState.value,
                onEncChange = { e -> saveEncAlg(e) },
                selectedTransport = transportState.value,
                onTransportChange = { t -> saveTransport(t) },
                paired = com.tethrlink.input.PairingStore.isPaired(this),
                autoConnect = autoConnectEnabled(),
                onAutoConnectChange = { on ->
                    prefs().edit().putBoolean("auto_connect", on).apply()
                    recreate()
                },
                autoReconnect = prefs().getBoolean("auto_reconnect", false),
                onAutoReconnectChange = { on ->
                    prefs().edit().putBoolean("auto_reconnect", on).apply()
                },
                onScanPair = { launchPairingScan() },
                selectedBitrate = bitrateState.value,
                onBitrateChange = { br -> saveBitrate(br) },
                selectedAdapt = adaptState.value,
                onAdaptChange = { v -> saveAdapt(v) },
                selectedAdaptFloor = adaptFloorState.value,
                onAdaptFloorChange = { v -> saveAdaptFloor(v) },
                smoothMode = smoothState.value,
                onSmoothModeChange = { v -> saveSmooth(v) },
                touchMode = touchModeState.value,
                onTouchModeChange = { m -> saveTouchMode(m) },
                singleFingerSens = singleFingerSensState.value,
                onSingleFingerSensChange = { v -> saveSingleFingerSens(v) },
                twoFingerSens = twoFingerSensState.value,
                onTwoFingerSensChange = { v -> saveTwoFingerSens(v) },
                english = englishState.value,
                onEnglishChange = { v -> saveEnglish(v); englishState.value = v },
                resolution = resolutionState.value,
                nativeResolution = windowManager.currentWindowMetrics.bounds.width().toString() +
                    "x" + windowManager.currentWindowMetrics.bounds.height().toString(),
                onResolutionChange = { v -> saveResolution(v); resolutionState.value = v },
                keepScreenOn = keepScreenOnState.value,
                onKeepScreenOnChange = { v ->
                    saveKeepScreenOn(v)
                    keepScreenOnState.value = v
                    applyKeepScreenOn()
                },
                autoPrivacy = autoPrivacyState.value,
                onAutoPrivacyChange = { v -> saveAutoPrivacy(v) },
                allowControl = allowControlState.value,
                onAllowControlChange = { v -> saveAllowControl(v) },
                fpsPillAutoFade = fpsPillAutoFadeState.value,
                onFpsPillAutoFadeChange = { v ->
                    prefs().edit().putBoolean("fps_pill_autofade", v).apply()
                    fpsPillAutoFadeState.value = v
                    // 立刻生效：刚从"始终不透明"切到"淡化"时，不该还要
                    // 等下一次静置才看出区别。
                    wakeFpsPill()
                },
                registeredDevices = registeredDevicesState.value,
                activeDeviceId = activeDeviceIdState.value,
                onSelectDevice = { dev, connectNow ->
                    activateRegisteredDevice(dev, connectNow)
                },
                onSaveDevice = { dev, connectNow ->
                    val (list, saved) = com.tethrlink.input.DeviceRegistry.upsert(this, dev)
                    registeredDevicesState.value = list
                    activateRegisteredDevice(saved, connectNow)
                },
                onDeleteDevice = { dev ->
                    registeredDevicesState.value =
                        com.tethrlink.input.DeviceRegistry.remove(this, dev.id)
                    activeDeviceIdState.value =
                        com.tethrlink.input.DeviceRegistry.activeId(this)
                    appendLog("已删除设备：${dev.name}")
                },
                pendingQrPair = pendingQrPairState.value,
                onDismissPendingQr = { pendingQrPairState.value = null },
                onScanForDevice = { target -> launchPairingScan(target) },
            )
        }

        surfaceView       = findViewById(R.id.surfaceView)
        // SurfaceView 退到后台会 surfaceDestroyed、Surface 被释放；回来时
        // surfaceCreated 给的是**另一个** Surface 对象。而解码器的输出目标
        // 在构造时就绑死了，不会自己换 —— 结果就是连接还在、FPS 还在涨、
        // 屏幕全黑，只能断开重连。这里长期盯着重建事件，把新 Surface 接回去。
        // （连接流程里那个一次性 callback 用完就 removeCallback，互不干扰）
        surfaceView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) {
                rebindDecoderSurface("surfaceCreated")
            }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, h2: Int) {
                // 只改尺寸不用重绑：MediaCodec 会按新 Surface 的 buffer 自动适配，
                // 频繁 setOutputSurface 反而会闪一次黑。
            }
            override fun surfaceDestroyed(h: SurfaceHolder) {
                // 不动解码器：硬停会切断解码管线、丢掉后续关键帧，回前台更糟。
            }
        })
        // 父容器尺寸变了（旋转、分屏、折叠展开）就重算一次比例；
        // 否则旋转后仍沿用旧尺寸，fit/crop 就都退化成"铺满"。
        surfaceView.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            reapplySurfaceScaling()
        }
        com.tethrlink.ui.TethTheme.onThemeChanged = { runOnUiThread { if (::streamOverlay.isInitialized) applyBoardTheme() } }
        fpsPill           = findViewById(R.id.fpsPill)
        failBanner        = findViewById(R.id.failBanner)
        failBannerText    = findViewById(R.id.failBannerText)
        findViewById<Button>(R.id.failBannerRetry).setOnClickListener {
            val a = lastFailedAddr
            if (a != null) {
                autoReconnecting = false
                hideFailBanner()
                startStreaming(a, lastFailedPort)
            }
        }
        findViewById<Button>(R.id.failBannerClose).setOnClickListener {
            autoReconnecting = false
            hideFailBanner()
        }
        overlayFps        = findViewById(R.id.overlayFps)
        qualityDot        = findViewById(R.id.qualityDot)
        streamOverlay     = findViewById(R.id.streamOverlay)
        overlayServerName = findViewById(R.id.overlayServerName)
        overlayFpsLarge   = findViewById(R.id.overlayFpsLarge)
        overlayMode       = findViewById(R.id.overlayMode)
        overlayResolution = findViewById(R.id.overlayResolution)
        overlayCodec      = findViewById(R.id.overlayCodec)
        overlayBitrate    = findViewById(R.id.overlayBitrate)
        overlayLatency    = findViewById(R.id.overlayLatency)
        overlayDrop       = findViewById(R.id.overlayDrop)
        overlayStall      = findViewById(R.id.overlayStall)
        overlaySrcFps     = findViewById(R.id.overlaySrcFps)
        detailToggle      = findViewById(R.id.detailToggle)
        detailToggleRow   = findViewById(R.id.detailToggleRow)
        detailHint        = findViewById(R.id.detailHint)
        detailScroll      = findViewById(R.id.detailScroll)
        detailPanel       = findViewById(R.id.detailPanel)
        // 详情默认折叠：串流时这块面板挡画面，多数人只想知道"卡不卡"。
        // 展开状态在本次会话内保留（不落盘）—— 排查时连开重连还在，关掉
        // 应用再进来重新收起，正好。
        detailScroll.visibility = if (detailExpanded) View.VISIBLE else View.GONE
        detailToggle.text = if (detailExpanded) "▾ 详情" else "▸ 详情"
        detailToggleRow.setOnClickListener {
            detailExpanded = !detailExpanded
            detailToggle.text = if (detailExpanded) "▾ 详情" else "▸ 详情"
            detailScroll.visibility = if (detailExpanded) View.VISIBLE else View.GONE
            // 展开时立刻用最近一包数据填满，不等下一秒的包 —— 否则会有
            // 最多 1 秒的空白，看起来像"点了没反应"。
            val stats = lastLinkStats
            if (stats != null) renderDetailPanel(stats) else renderDetailPanelBare()
        }
        disconnectBtn     = findViewById(R.id.disconnectBtn)
        kbBtn             = findViewById(R.id.kbBtn)
        kbBtn.visibility  = View.GONE   // 键盘转发暂撤：中文走电脑输入法即可
        imeEdit           = findViewById(R.id.imeEdit)
        imeBtn            = findViewById(R.id.imeBtn)
        connChip          = findViewById(R.id.connChip)
        fpsCapChip        = findViewById(R.id.fpsCapChip)
        imeBtn.setOnClickListener { toggleIme() }
        // 鼠标可直达的安卓导航入口：回安卓主页（Home）与打开/收起投屏看板（鼠标无法侧滑返回时也能退出）
        findViewById<View>(R.id.androidHomeBtn).setOnClickListener {
            if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
                mouseSyntheticPrimary = false
                syncMouseButtons(0)
            }
            startActivity(
                android.content.Intent(android.content.Intent.ACTION_MAIN)
                    .addCategory(android.content.Intent.CATEGORY_HOME)
                    .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
            )
        }
        mouseLockBtn = findViewById<Button>(R.id.mouseLockBtn)
        mouseLockBtn?.setOnClickListener { toggleMouseLock() }
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            surfaceView.setOnCapturedPointerListener { _, ev -> handleCapturedPointer(ev) }
        }
        findViewById<View>(R.id.navBoardBtn).setOnClickListener {
            overlayBackCallback.handleOnBackPressed()
        }

        // 声音路由开关：0=电脑+手机都有声，1=只有手机有声（默认）。
        // 会改变电脑是否出声，属于"影响外部环境"的操作，必须二次确认。
        audioBtn = findViewById(R.id.audioBtn)
        audioBtn.text = if (audioRoutePhoneOnly) "🔊 手机" else "🔊 两边"

        privacyBtn = findViewById(R.id.privacyBtn)
        renderPrivacyBtn()
        privacyBtn.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式，无法切换隐私屏", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            val target = !privacyMode
            val desc = if (target) "关掉电脑那块屏（背光关闭），投屏与声音继续"
                       else "恢复电脑屏幕亮度"
            androidx.appcompat.app.AlertDialog.Builder(this)
                .setTitle("隐私模式")
                .setMessage("切换为：$desc\n\n确定吗？")
                .setPositiveButton("确定") { _, _ ->
                    // 只发请求，不等本地改：真正生效以服务端回来的信令为准，
                    // 否则服务端关屏失败时界面会显示"已开启"而屏幕亮着。
                    sendPrivacy(target)
                    appendLog(if (target) "已请求开启隐私模式…" else "已请求关闭隐私模式…")
                }
                .setNegativeButton("取消", null)
                .show()
        }
        audioBtn.setOnClickListener {
            val target = !audioRoutePhoneOnly
            val desc = if (target) "只有手机会有声音，电脑静音" else "电脑和手机都会有声音"
            androidx.appcompat.app.AlertDialog.Builder(this)
                .setTitle("切换声音输出")
                .setMessage("切换为：$desc\n\n确定吗？")
                .setPositiveButton("确定") { _, _ ->
                    audioRoutePhoneOnly = target
                    audioBtn.text = if (target) "🔊 手机" else "🔊 两边"
                    val mode = if (target) 1 else 0
                    if (inputOutputStream == null) {
                        appendLog("音效切换失败：未连接")
                    } else {
                        // 与其他控制帧共用统一发送泵：顺序 seal/write/flush，不在 UI 线程阻塞。
                        val ok = enqueueDiscreteInputFrames(listOf(InputCodec.audioRoute(mode)))
                        if (ok) {
                            android.util.Log.i(
                                "TethrLink", "声音路由已发送: mode=$mode")
                            appendLog(if (target) "已切换：只有手机有声" else "已切换：两边都有声")
                        } else {
                            // 发送失败就把按钮状态改回去，别让界面撒谎。
                            audioRoutePhoneOnly = !target
                            audioBtn.text = if (!target) "🔊 手机" else "🔊 两边"
                        }
                    }
                }
                .setNegativeButton("取消", null)
                .show()
        }
        findViewById<android.view.View>(R.id.lockBtn)?.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式，无法锁屏", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            sendPower(3)
            android.widget.Toast.makeText(this, "已请求锁定远端屏幕", android.widget.Toast.LENGTH_SHORT).show()
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.sleepBtn)?.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式，无法让主机睡眠", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            confirmPower(4, "电脑睡眠", "让目标电脑进入睡眠状态？投屏会立即断开。")
        }
        findViewById<android.view.View>(R.id.rebootBtn)?.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式，无法重启电脑", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            confirmPower(1, "重启电脑", "投屏会立刻中断。重启后需要用任意可远程登录的工具，或到电脑前登录。")
        }
        findViewById<android.view.View>(R.id.shutdownBtn)?.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式，无法关闭电脑", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            confirmPower(2, "关机", "关机后只能到电脑前手动开机。")
        }
        setupImeBridge()

        // 常亮由设置项控制（默认开）。关掉后交给系统息屏策略。
        keepScreenOnState.value = savedKeepScreenOn()
        autoPrivacyState.value = savedAutoPrivacy()
        allowControlState.value = savedAllowControl()
        fpsPillAutoFadeState.value = prefs().getBoolean("fps_pill_autofade", true)
        resolutionState.value = savedResolution()
        englishState.value = savedEnglish()
        touchModeState.value = normalizeInputMode(prefs().getString("touch_mode", "both"))
        singleFingerSensState.value = savedSingleFingerSens()
        twoFingerSensState.value = savedTwoFingerSens()
        applyKeepScreenOn()
        enableImmersiveMode()

        applyBoardTheme()
        // No tap-to-reveal click listener on the surface: a tap on the video
        // must be unambiguous pointer input (when negotiated) rather than
        // competing with revealing the overlay. See overlayBackCallback
        // below for the (now sole) way to bring the overlay back up.
        surfaceView.setOnTouchListener { _, event -> handleSurfaceTouch(event) }
        // 物理鼠标/触控板：悬停移动与滚轮走 onGenericMotionEvent，不是
        // onTouchEvent。之前只接了触摸，于是"鼠标悬停不动、按住左键才动"
        // （按住时系统会把移动合成为 touch 事件）——这就是扩展屏下鼠标失灵的原因。
        surfaceView.isFocusable = true
        surfaceView.isFocusableInTouchMode = true
        surfaceView.requestFocus()
        surfaceView.setOnGenericMotionListener { _, event -> handleGenericMotion(event) }
        streamOverlay.setOnClickListener {
            if (mouseButtonsHeld != 0 || mouseSyntheticPrimary) {
                mouseSyntheticPrimary = false
                syncMouseButtons(0)
            }
            streamOverlay.visibility = View.GONE
        }
        // ColorOS 把返回手势截走了（"再滑一次返回"），Back 唤不出菜单 ——
        // 右上角 FPS 胶囊是常驻可见的，点它切换菜单，最可靠。
        fpsPill.setOnClickListener {
            streamOverlay.visibility =
                if (streamOverlay.visibility == View.VISIBLE) View.GONE else View.VISIBLE
            // 点胶囊 = 用户明确要交互，把胶囊唤醒到满不透明，
            // 否则刚点完它就淡下去，看着像"点漏了"。
            wakeFpsPill()
        }
        fpsPill.isClickable = true

        // 快捷控制行：输入权限 / 输入模式 / 截图 / 刷新画面 / 重连 / 视图复位
        inputModeBtn = findViewById(R.id.inputModeBtn)
        resetViewBtn = findViewById(R.id.resetViewBtn)
        syncOverlayInputModeLabel()
        syncOverlayControlPermLabel()
        findViewById<android.view.View>(R.id.controlPermBtn)?.setOnClickListener {
            if (!inputSupported || !hostInputAllowed) {
                android.widget.Toast.makeText(
                    this, "目标主机已禁止输入控制（请到电脑端「输入与权限」开启）",
                    android.widget.Toast.LENGTH_SHORT,
                ).show()
                return@setOnClickListener
            }
            val next = !allowControlState.value
            saveAllowControl(next)
            android.widget.Toast.makeText(
                this,
                if (next) "已开启远端输入控制" else "已切换为仅观看模式（不发送任何输入）",
                android.widget.Toast.LENGTH_SHORT,
            ).show()
        }
        findViewById<android.view.View>(R.id.screenshotBtn)?.setOnClickListener {
            streamOverlay.visibility = View.GONE
            saveScreenshotToGallery()
        }
        inputModeBtn.setOnClickListener {
            val next = when (requestedTouchMode()) {
                "both" -> "touch"
                "touch" -> "mouse"
                else -> "both"
            }
            saveTouchMode(next)
            val toastLabel = when (next) {
                "touch" -> "已切换：仅触控（禁用鼠标）"
                "mouse" -> "已切换：仅鼠标（禁用触屏）"
                else -> "已切换：鼠标 + 触碰"
            }
            android.widget.Toast.makeText(this, toastLabel, android.widget.Toast.LENGTH_SHORT).show()
            if (detailExpanded) {
                lastLinkStats?.let { renderDetailPanel(it) } ?: renderDetailPanelBare()
            }
        }
        findViewById<android.view.View>(R.id.keyframeBtn)?.setOnClickListener {
            val udpOk = udpTransport?.sendKeyframeRequest() == true
            requestKeyframeIfNeeded()
            appendLog(if (udpOk) "已发送 UDP 关键帧刷新请求" else "已发送关键帧刷新请求")
            android.widget.Toast.makeText(this, "已请求刷新画面", android.widget.Toast.LENGTH_SHORT).show()
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.reconnectBtn)?.setOnClickListener {
            val targetIp = lastKnownIp
            if (!targetIp.isNullOrBlank()) {
                userEndedSession = false
                autoReconnecting = false
                streamOverlay.visibility = View.GONE
                appendLog("手动一键重连：$targetIp:$lastKnownPort")
                startStreaming(targetIp, lastKnownPort)
            } else {
                android.widget.Toast.makeText(this, "暂无重连目标地址", android.widget.Toast.LENGTH_SHORT).show()
            }
        }
        resetViewBtn.setOnClickListener {
            setZoom(1f)
            resetViewBtn.text = "视图 100%"
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.orientationBtn)?.setOnClickListener {
            toggleStreamOrientation()
            streamOverlay.visibility = View.GONE
        }

        // 触摸常用键行：Esc / 桌面(Win) / 回车 / 退格
        findViewById<android.view.View>(R.id.keyEscBtn)?.setOnClickListener {
            sendKeyHid(0x29)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyWinBtn)?.setOnClickListener {
            // 「PC 桌面」= 显示桌面：发送 Win+D（HID 'd' = 0x07，修饰位 META），不是单按 Win 打开开始菜单。
            sendKeyHid(0x07, meta = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyEnterBtn)?.setOnClickListener {
            sendKeyHid(0x28)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyBackspaceBtn)?.setOnClickListener {
            sendKeyHid(0x2A)
            streamOverlay.visibility = View.GONE
        }
        // 组合键行：SAS / 任务管理器 / 大小写 / 常用 Ctrl、Shift、Alt 组合
        findViewById<android.view.View>(R.id.keySasBtn)?.setOnClickListener {
            if (!canSendRemoteInput()) {
                android.widget.Toast.makeText(this, "当前为仅观看模式", android.widget.Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            sendPower(5)
            android.widget.Toast.makeText(this, "已发送 Ctrl+Alt+Del", android.widget.Toast.LENGTH_SHORT).show()
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyTaskMgrBtn)?.setOnClickListener {
            sendKeyHid(0x29, ctrl = true, shift = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyCapsBtn)?.setOnClickListener {
            sendKeyHid(0x39)
            android.widget.Toast.makeText(this, "已切换远端大小写锁定 (Caps Lock)", android.widget.Toast.LENGTH_SHORT).show()
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyCopyBtn)?.setOnClickListener {
            sendKeyHid(0x06, ctrl = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyPasteBtn)?.setOnClickListener {
            sendKeyHid(0x19, ctrl = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyUndoBtn)?.setOnClickListener {
            sendKeyHid(0x1D, ctrl = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keySelectAllBtn)?.setOnClickListener {
            sendKeyHid(0x04, ctrl = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyTermPasteBtn)?.setOnClickListener {
            sendKeyHid(0x19, ctrl = true, shift = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyAltTabBtn)?.setOnClickListener {
            sendKeyHid(0x2B, alt = true)
            streamOverlay.visibility = View.GONE
        }
        findViewById<android.view.View>(R.id.keyAltF4Btn)?.setOnClickListener {
            sendKeyHid(0x3D, alt = true)
            streamOverlay.visibility = View.GONE
        }
        disconnectBtn.setOnClickListener {
            // 1) 关 socket —— 读循环立刻抛错并走完整 finally 清理；
            // 2) 再 cancel job 兜底；
            // 3) 主动把 UI 切回连接页，不等状态机绕一圈。
            try { activeSocket?.close() } catch (_: Exception) {}
            activeSocket = null
            // 音频是**独立连接**（端口+3），只关视频 socket 它不会停 ——
            // 之前按 END 回到界面后还能听见声音，就是这个原因。
            runCatching { audioPlayer?.stop() }
            audioPlayer = null
            statsChannel.stop()
            surfaceView.removeCallbacks(boardTicker)
            streamJob?.cancel()
            streamJob = null
            streaming = false
            // 用户主动结束：把自动连接彻底按住，直到他再点一次连接。
            userEndedSession = true
            autoReconnecting = false
            highColorFallbackRetry = false
            hideFailBanner()
            // 用户主动断开：闸门也要放开，否则"断开 → 再点连接"会被直接
            // 当成重复请求挡掉，看起来像点了没反应。
            connecting.set(false)
            streamOverlay.visibility = View.GONE
            surfaceView.visibility = View.GONE
            ioScope.launch { showConnectionState(ConnectionState.Scanning) }
            startStateLoop()
        }

        onBackPressedDispatcher.addCallback(this, overlayBackCallback)

        // Belt-and-suspenders for the lock case: onPause (below) already
        // suspends input the moment the activity loses focus, which covers
        // locking in the normal case, but this reacts the instant the screen
        // actually turns off regardless of exactly how lifecycle callbacks
        // land. ACTION_SCREEN_OFF is a protected system broadcast, so
        // RECEIVER_NOT_EXPORTED is the correct (and required, on API 33+) flag.
        screenOffReceiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                when (intent.action) {
                    Intent.ACTION_SCREEN_OFF -> suspendInput()
                    Intent.ACTION_USER_PRESENT -> {
                        // 平板唤醒并解锁后：恢复输入通道，并在之前开着软键盘时自动弹回键盘
                        resumeInputIfInFront()
                        maybeRestoreImeAfterWake()
                    }
                }
            }
        }
        ContextCompat.registerReceiver(
            this,
            screenOffReceiver,
            IntentFilter().apply {
                addAction(Intent.ACTION_SCREEN_OFF)
                addAction(Intent.ACTION_USER_PRESENT)
            },
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )

        startStateLoop()
        // 由 Intent 直接连接（SSH 隧道 / 自动化）。示例：
        //   adb shell am start -n com.tethrlink/.MainActivityV2 \
        //       --es host 127.0.0.1 --ei port 15137
        // 调试入口：--es psk <密钥> 直接写入配对存储并连接，
        // 用于绕过扫码、排除"手机里存的到底是哪把钥匙"这类问题。
        // 调试入口：--es setaddr "wifi=1.2.3.4:51137;tail=100.x:51137"
        // 直接写各模式的地址记忆。设备上改 SharedPreferences 会被 SELinux 挡，
        // 只能由 App 自己写。
        intent.getStringExtra("setaddr")?.let { spec ->
            spec.split(";").forEach { kv ->
                val i = kv.indexOf('=')
                if (i > 0) {
                    val mode = kv.substring(0, i).trim()
                    val addr = kv.substring(i + 1).trim()
                    if (mode.isNotEmpty() && addr.isNotEmpty()) {
                        prefs().edit().putString("addr_$mode", addr).apply()
                        appendLog("已设置 $mode 地址 = $addr")
                    }
                }
            }
        }
        intent.getStringExtra("psk")?.takeIf { it.length >= 16 }?.let { k ->
            val ok = com.tethrlink.input.PairingStore.save(this, k)
            appendLog(if (ok) "已通过 intent 写入配对密钥" else "密钥写入失败")
        }
        // 调试入口：--es cliptest "文本" 走一遍「平板 → 电脑」的上行。
        // adb 没有设置剪贴板的命令，只能让 App 自己发一段。
        pendingClipTest = intent.getStringExtra("cliptest")
        handleConnectIntent(intent)
        if (autoConnectEnabled()) autoConnectSaved()
    }

    // ── 记住上次地址（平板不好查电脑 IP，一次输入以后自动连）───────────
    // ── 偏好/帧率/接入模式存储已拆入 settings/SettingsPrefs.kt ─────────────
    internal val fpsState by lazy { mutableStateOf(intFor("fps", 120)) }
    internal val bitrateState by lazy { mutableStateOf(intFor("bitrate", 0)) }
    internal val adaptState by lazy { mutableStateOf(boolFor("adapt_network", true)) }
    internal val adaptFloorState by lazy { mutableStateOf(intFor("adapt_floor", 1800)) }
    internal val smoothState by lazy { mutableStateOf(boolFor("smooth", false)) }
    internal val encState by lazy { mutableStateOf(prefs().getInt("enc_alg", 0).coerceIn(0, 1)) }
    internal val codecState by lazy { mutableStateOf(intFor("codec", 0).coerceIn(0, 4)) }
    internal val TRANSPORT_UDP_FIRST = 0
    internal val TRANSPORT_TCP_ONLY = 1
    internal val TRANSPORT_UDP_ONLY = 2
    internal val transportState by lazy { mutableStateOf(requestedTransport()) }
    internal val scaleState by lazy { mutableStateOf(strFor("scale", "fit")) }
    internal val mirrorState by lazy { mutableStateOf(resolveMirrorDefault()) }

    internal val refreshTicker = object : Runnable {
        override fun run() {
            if (!streaming) return
            val fps = requestedFps()
            applyRefreshRateHint(fps)
            applySurfaceFrameRate(fps)
            // 间隔 3 秒。实测 1 秒并不会更稳（ColorOS 依旧会打回 50Hz），
            // 只是白耗电，所以回到 3 秒。
            surfaceView.postDelayed(this, 3000L)
        }
    }

    // 看板每秒重绘一次。
    //
    // 为什么不能只靠服务端那一包来刷新：延迟是**客户端**算出来的（输入发出
    // → 画面到达），它跟 UDP 统计包的到达时刻不同步。只靠收包刷新的话，
    // 用户点完屏要等最多 1 秒才看到延迟变化，而且"统计包停了"这种情况
    // 永远刷不出来（因为根本没有包来触发重绘）—— 数据陈旧必须自己会暴露。
    internal val boardTicker = object : Runnable {
        override fun run() {
            if (!streaming) return
            val stats = lastLinkStats
            if (stats != null) {
                // 数据超过 3 秒没来：把**所有**依赖统计包的格子刷成"--"，而不
                // 是继续挂着旧数字。只刷其中一格会让界面自相矛盾（卡顿是"--"
                // 但丢帧还红着），用户反而不知道该信谁。
                val age = android.os.SystemClock.elapsedRealtime() - stats.receivedAtMs
                if (age > 3000) {
                    for (tv in arrayOf(overlayStall, overlaySrcFps)) {
                        tv.text = "--"
                        tv.setTextColor(COLOR_DIM)
                    }
                    // 丢帧格子仍保留本机解码丢帧（不依赖服务端统计包）。
                    refreshDropChip()
                }
                val lat = currentLatencyMs()
                overlayLatency.text = if (lat >= 0) "$lat ms" else "--"
                overlayLatency.setTextColor(
                    when {
                        lat < 0 -> COLOR_DIM
                        lat <= 40 -> COLOR_GOOD
                        lat <= 90 -> COLOR_WARN
                        else -> COLOR_BAD
                    }
                )
                if (detailExpanded) renderDetailPanel(stats)
            } else if (detailExpanded) {
                // 服务端统计包一直没到（UDP 8766 被挡 / 仅 TCP / 老版本）时，
                // 详情面板不该停在展开瞬间快照：本地渲染帧率、丢帧、延迟和传输
                // 通道都是客户端自己数的，每秒继续刷新，TCP 模式也能看到实时 fps。
                renderDetailPanelBare()
            }
            surfaceView.postDelayed(this, 1000L)
        }
    }

    /**
     * 没有服务端统计时的详情面板：只画客户端自己算得出来的部分。
     *
     * 存在的理由：看板的价值在于排查问题，而"统计包没了"本身就是一种
     * 要排查的状态。这时把能显示的都显示出来，比给用户一个空白面板有用。
     */
    internal fun renderDetailPanelBare() {
        detailPanel.removeAllViews()
        fun row(label: String, value: String, color: Int = COLOR_NORMAL) {
            val r = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(0, dp(3), 0, dp(3))
            }
            r.addView(TextView(this).apply {
                text = label
                setTextColor(COLOR_DIM)
                textSize = 11f
                layoutParams = LinearLayout.LayoutParams(0, -2, 1f)
            })
            r.addView(TextView(this).apply {
                text = value
                setTextColor(color)
                textSize = 11f
                typeface = android.graphics.Typeface.MONOSPACE
            })
            detailPanel.addView(r)
        }
        row("统计包", "未收到（看板数据不可用）", COLOR_BAD)
        row("应用渲染帧率", if (appRenderedFps >= 0) "$appRenderedFps fps" else "--")
        row("本机解码丢帧", if (activeDecoder != null) "$clientDropPerSec/s（累计 $clientDropTotal）" else "--",
            if (clientDropPerSec > 0) COLOR_WARN else COLOR_GOOD)
        val lat = currentLatencyMs()
        row("输入→画面", if (lat >= 0) "$lat ms" else "--")
        renderTransportRows { label, value, color -> row(label, value, color) }
    }

    internal var viewZoom = 1f
    internal var zoomPrevSpan = 0f
    internal var zoomPanPrevCx = 0f
    internal var zoomPanPrevCy = 0f
    internal var zoomDragPrimed = false
    private var zoomSettleAt = 0L
    internal var zoomAnchorX = 0f
    internal var zoomAnchorY = 0f
    internal var pinchActive = false
    internal var pinchConsumedGesture = false
    internal var zoomBaseSpan = 0f
    internal var zoomBaseCx = 0f
    internal var zoomBaseCy = 0f
    internal var twoFingerScrollLocked = false
    internal var twoFingerScrollActive = false
    internal var twoFingerScrollCooldown = false
    /** 本轮手势一旦包含过两根及以上手指，直到全部抬起前都本地消费，防止剩余手指补发单指事件/触发复制。 */
    internal var multiFingerConsumed = false
    internal var twoFingerLastCxNorm = 0f
    internal var twoFingerLastCyNorm = 0f
    internal var twoFingerLastMoveMs = 0L
    internal var twoFingerVelX = 0f
    internal var twoFingerVelY = 0f
    /** 双指滚动主轴锁定器，避免上下滑时手指漂移触发左右滚轮。 */
    internal val twoFingerScrollLocker = ScrollAxisLocker()
    internal var twoFingerFlingVx = 0f
    internal var twoFingerFlingVy = 0f
    internal var twoFingerFlingActive = false
    internal val twoFingerFlingRunnable: Runnable = object : Runnable {
        override fun run() {
            if (!twoFingerFlingActive) return
            val dx = twoFingerFlingVx * 16f
            val dy = twoFingerFlingVy * 16f
            if (kotlin.math.abs(dx) < 0.0005f && kotlin.math.abs(dy) < 0.0005f) {
                twoFingerFlingActive = false
                twoFingerFlingVx = 0f
                twoFingerFlingVy = 0f
                return
            }
            dispatchPointerActions(listOf(PointerAction.Scroll(dx, dy)))
            twoFingerFlingVx *= 0.94f
            twoFingerFlingVy *= 0.94f
            inputHandler.postDelayed(this, 16L)
        }
    }
    internal val PINCH_ENTER_RATIO = 1.18f
    private var lastTapAt = 0L
    private var panPrevCx = 0f
    private var panPrevCy = 0f
    internal var zoomDragX = 0f
    internal var zoomDragY = 0f
    internal var zoomDragged = false

    internal val keepScreenOnState = mutableStateOf(true)
    internal val autoPrivacyState = mutableStateOf(false)
    internal val allowControlState = mutableStateOf(true)
    internal val fpsPillAutoFadeState = mutableStateOf(true)
    internal val resolutionState = mutableStateOf("auto")
    internal val englishState = mutableStateOf(false)
    internal val touchModeState = mutableStateOf("both")
    internal val singleFingerSensState = mutableStateOf(1.0f)
    internal val twoFingerSensState = mutableStateOf(1.0f)
    /** 当前会话的服务端是否原生支持多点触控（Windows InjectTouchInput / Linux libei → nt=1）。 */
    @Volatile internal var hostNativeTouch = false
    /** 当前会话的服务端是否为 Linux（caps `os=linux`）：单指改走触控板模型，Windows 保留原生触控。 */
    @Volatile internal var hostIsLinux = false
    @Volatile internal var hostUdpInput = false
    @Volatile internal var activeGcmSession = false

    internal fun syncOverlayInputModeLabel() {
        if (!::inputModeBtn.isInitialized) return
        inputModeBtn.text = when (requestedTouchMode()) {
            "touch" -> "仅触控"
            "mouse" -> "仅鼠标"
            else -> "触+鼠"
        }
    }

    internal val measureStatusState = mutableStateOf<String?>(null)
    internal var measureJob: kotlinx.coroutines.Job? = null
    internal var sshFailStreak = 0
    internal var sshLoopActive = false

    // startSshConnectLoop() 与 autoConnectSaved() 已迁至 connect/NetworkConnector.kt

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleConnectIntent(intent)
    }

    /** 解析 "host"/"port" extras 并直接发起连接（隧道/自动化用）。 */
    private fun handleConnectIntent(intent: Intent?) {
        val host = intent?.getStringExtra("host")?.trim().orEmpty()
        android.util.Log.i("TethrLink", "handleConnectIntent host=$host")
        if (host.isEmpty()) return
        // 外部意图要求连接（自动化 / 隧道）—— 同样是用户意图，解除封锁。
        userEndedSession = false
        val port = intent?.getIntExtra("port", DEFAULT_SERVER_PORT) ?: DEFAULT_SERVER_PORT
        android.util.Log.i("TethrLink", "connect via intent -> $host:$port")
        // 这里的地址来自 Intent / 发现结果 / 自动连接 —— **不写记忆**。
        // 之前写记忆导致：用 Tailscale 地址（100.x）连成功一次后，
        // 它就被写进当前模式的槽位，覆盖掉用户手输的 127.0.0.1，
        // 下次进界面看到的是 100.x，想用 USB 反而连不上。
        // 记忆只应该在用户**手动输入并连接**时写入（见 onConnectManual 那条路径）。
        intent?.getStringExtra("scale")?.let { saveScale(it) }
        intent?.getBooleanExtra("mirror", false)?.let { saveMirror(it) }
        intent?.getIntExtra("codec", -1)?.takeIf { it >= 0 }?.let { saveCodec(it) }
        intent?.getIntExtra("bitrate", -1)?.takeIf { it >= 0 }?.let { saveBitrate(it) }
        appendLog("Connect (intent): $host:$port")
        // 等 UI 与状态机就绪再连，避免和发现流程抢 startup
        inputHandler.postDelayed({ startStreaming(host, port) }, 800)
    }

    override fun onResume() {
        super.onResume()
        isActivityResumed = true
        if (::streamOverlay.isInitialized) applyBoardTheme()
        // `streaming` rather than `streamJob?.isActive`: during a busy-retry
        // hand-off the old job is finished while a new attempt is already
        // pending, and restarting the state loop there would cancel it.
        if (!streaming) startStateLoop()
        resumeInputIfInFront()
        maybeRestoreImeAfterWake()
        syncPointerVisibility()
        rebindDecoderSurface("onResume")
        com.tethrlink.update.UpdateManager.resumePendingInstall(this)
    }

    /**
     * 回前台时把解码器的输出重新接到当前 Surface 上。
     *
     * 为什么不能只靠 `surfaceCreated`：退到后台再回来，有的 ROM 并不销毁
     * SurfaceView 的 Surface（只是 SurfaceFlinger 把 layer 藏起来），
     * `surfaceCreated` 根本不触发；也有触发得比 Surface 真正可用更早的情况。
     * 所以这里"立刻试一次，失败 300ms 再试一次"，把两条路都兜住。
     */
    internal fun rebindDecoderSurface(tag: String) {
        val dec = activeDecoder ?: return
        val attempt = {
            val s = surfaceView.holder.surface
            val valid = s != null && s.isValid
            if (!valid) {
                android.util.Log.i("TethrLink", "rebindDecoderSurface($tag) valid=false")
                false
            } else {
                // 先热重绑（setOutputSurface，不丢帧）；
                // 退后台期间 codec 可能已被系统打进 Released 状态，那就只能重建。
                var ok = dec.rebindSurface(s!!)
                if (!ok) {
                    android.util.Log.i(
                        "TethrLink", "rebindDecoderSurface($tag) 热重绑失败，重建解码器")
                    ok = dec.restart(s!!)
                }
                android.util.Log.i("TethrLink", "rebindDecoderSurface($tag) valid=true ok=$ok")
                ok
            }
        }
        if (!attempt()) {
            surfaceView.postDelayed({ if (streaming) attempt() }, 300)
        }
    }

    override fun onPause() {
        super.onPause()
        isActivityResumed = false
        if (mouseLockEnabled || (android.os.Build.VERSION.SDK_INT >= 26 && ::surfaceView.isInitialized && surfaceView.hasPointerCapture())) {
            disableMouseLock()
        }
        // Also covers onStop: Android always calls onPause before onStop, so
        // input is already released by the time the activity is fully hidden.
        suspendInput()
        // 退到后台立刻把系统鼠标还原。注意不能只靠 syncPointerVisibility()：
        // 它在 onPause 阶段可能仍读到 hasWindowFocus()==true（焦点回调晚于
        // pause），而 streaming 也没断，于是会继续隐藏 —— 用户切到别的 App
        // 就会发现鼠标没了。
        if (::surfaceView.isInitialized &&
            android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.N) {
            runCatching {
                surfaceView.pointerIcon = null
                window?.decorView?.pointerIcon = null
            }
        }
    }

    // Split-screen can change without a pause/resume in between (e.g.
    // dragging the divider), so it needs its own hook. The 1-arg overload is
    // deprecated in favour of the 2-arg one, but overriding this one is what
    // actually works from API 24 onward: the platform's default 2-arg
    // implementation (API 26+) forwards to this method, and API 24-25 —
    // which predate the 2-arg overload — call this one directly.
    @Suppress("DEPRECATION")
    override fun onMultiWindowModeChanged(isInMultiWindowMode: Boolean) {
        super.onMultiWindowModeChanged(isInMultiWindowMode)
        if (isInMultiWindowMode) suspendInput() else resumeInputIfInFront()
    }

    // ── State loop / 网络监听已迁至 connect/NetworkConnector.kt ─────────────

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) enableImmersiveMode()
        else releaseHardwareModifiers()
        syncPointerVisibility()
    }

    /**
     * 鼠标事件兜底：部分 ROM 会在每次 hover 时把 `pointerIcon` 重置回系统
     * 默认箭头，只在 onResume / streaming 变化时设置一次是不够的 ——
     * 用户实测"连上之后光标又冒出来了"就是这个原因。
     *
     * 这里只在**鼠标来源**的事件上补设一次，触摸事件不进来，开销可以忽略。
     * 注意不要在这里改返回值：事件仍要交给 super 去分发，否则远端收不到
     * 悬停/点击（投屏时的指针操作正是靠这条链路）。
     */
    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        if (streaming && ev.isFromSource(android.view.InputDevice.SOURCE_MOUSE) &&
            ::surfaceView.isInitialized
        ) {
            // 与 syncPointerVisibility 共用同一判定：混合/触碰模式下物理鼠标移动要恢复
            // 本地箭头（服务端未把光标烧进流），只有 mouse 模式才需要隐藏本地箭头。
            val icon = if (shouldHideLocalPointer()) blankPointerIcon() else null
            runCatching {
                surfaceView.pointerIcon = icon
                window?.decorView?.pointerIcon = icon
            }
        }
        return super.dispatchGenericMotionEvent(ev)
    }



    /**
     * 服务端推来的隐私模式状态（带内信令 subtype=2）。
     *
     * 调用点已经包在 `runOnUiThread` 里，所以这里可以放心碰控件。
     * 它是**唯一**让本地开关变色的来源：连接建立时服务端会先推一次当前
     * 状态（"刚连上两边不一致听 PC 的"就是这一步），之后 PC 界面每改一次
     * 也会推一次。
     */
    internal fun applyRemotePrivacy(on: Boolean) {
        if (privacyMode == on) return
        privacyMode = on
        renderPrivacyBtn()
        appendLog(if (on) "隐私模式：电脑屏幕已关" else "隐私模式：电脑屏幕已恢复")
    }

    /** 隐私按钮文案跟着状态走。 */
    internal fun renderPrivacyBtn() {
        if (!::privacyBtn.isInitialized) return
        privacyBtn.text = if (privacyMode) "隐私·开" else "隐私"
    }

    internal fun appendLog(line: String) {
        logLines.add(line)
        if (logLines.size > 6) logLines.removeAt(0)
        // Snapshot — the caller keeps mutating `logLines`, and Compose needs
        // a value that won't change underneath it.
        logState.value = logLines.toList()
    }

    /**
     * 服务端编码器提醒（带内信令 subtype=4）。调用点已包在 runOnUiThread 里。
     *
     * 电脑端缺 H.265/AV1/JPEG 编码器只能回退 H.264，或者只能用软件 H.264
     * （卡顿、CPU 高）时，以前只有电脑端日志里有一行，平板上完全无感 ——
     * 用户根本不知道自己在跑什么编码。这里用顶部常驻横幅 + 日志提醒。
     */
    internal fun applyServerNotice(mask: Int) {
        val parts = mutableListOf<String>()
        if ((mask and SERVER_NOTICE_HEVC_MISSING) != 0)
            parts += "电脑端缺少 HEVC (H.265) 编码器，本次已回退到 H.264"
        if ((mask and SERVER_NOTICE_AV1_MISSING) != 0)
            parts += "电脑端缺少 AV1 编码器，本次已回退到 H.264"
        if ((mask and SERVER_NOTICE_JPEG_MISSING) != 0)
            parts += "电脑端缺少 JPEG 编码器，本次已回退到 H.264"
        if ((mask and SERVER_NOTICE_SOFTWARE_ENCODER) != 0)
            parts += "电脑端没有可用的硬件 H.264 编码器，正在用软件编码（可能卡顿/CPU 占用高）"
        if (parts.isEmpty())
            parts += "电脑端编码器异常（code=$mask）"
        val msg = "⚠ " + parts.joinToString("；")
        appendLog(msg)
        showServerNoticeBanner(msg)
    }

    /** "host:port" / "host" → Pair；主机名为空时返回 null。 */
    // ── 流建连 / 帧读取 / 解码循环已拆入 session/StreamFraming.kt 与 session/StreamSessionRunner.kt ──

    // ── Touch input（核心路由已拆入 input/SurfaceTouchController.kt）─────────

    internal fun hideFpsPill() {
        if (!::fpsPill.isInitialized) return
        if (::surfaceView.isInitialized) surfaceView.removeCallbacks(fpsPillIdleRunnable)
        fpsPill.animate().cancel()
        fpsPill.alpha = 1f
        fpsPill.visibility = View.GONE
    }

    internal fun wakeFpsPill() {
        if (!::fpsPill.isInitialized || !::surfaceView.isInitialized) return
        surfaceView.removeCallbacks(fpsPillIdleRunnable)
        fpsPill.animate().cancel()
        fpsPill.alpha = 1f
        if (fpsPill.visibility == View.VISIBLE) {
            surfaceView.postDelayed(fpsPillIdleRunnable, FPS_PILL_IDLE_MS)
        }
    }

    // ── 键盘输入桥：平板 IME → 电脑 ────────────────────────────────────
    /**
     * 已转发给电脑的字符数。
     *
     * 旧实现用「前后文本求公共前后缀再 diff」来推断按了哪个键，这在
     * **输入法预编辑（composing）** 下是错的：拼音键盘每敲一个字母都可能
     * 重写整段 composing text，退格、选择候选词会一次性替换一长串，diff
     * 出来的既不是用户按的键，也常常算出「无变化」—— 表现就是平板打字
     * 英文也传不过去。现在改成：输入框内容只当**已确认文本**的缓冲，
     * composing 区间一律不算数，落定（commit）后才逐字符转发。
     */
    internal var imeForwarded: Int = 0
    internal var imeActive: Boolean = false

    // ── 电源控制与错误提示弹窗已拆入 ui/SessionDialogs.kt ─────────────────────────────

    /**
     * 物理键盘兜底：输入框没焦点时按键直接在这里处理。
     *
     * 为什么不干脆让 imeEdit 一直持有焦点：它会随 SoftInput 弹出，屏外控件
     * 抢焦点在部分 ROM 上会把画面顶上去；而且软键盘一旦显示，物理键盘的
     * 修饰键状态和中文输入会互相打架。两条路径各管一段更干净：
     *   - imeEdit 有焦点 → 交给 onKeyListener（保持原有行为）
     *   - 没焦点 → 这里发，蓝牙键盘随时可用
     */
    override fun dispatchKeyEvent(event: android.view.KeyEvent): Boolean {
        // 跨屏鼠标（指针锁定）期间本地 Esc 用于退出锁定，不发给远端避免误触远端菜单。
        if (mouseLockEnabled && event.keyCode == android.view.KeyEvent.KEYCODE_ESCAPE) {
            if (event.action == android.view.KeyEvent.ACTION_UP) disableMouseLock()
            return true
        }
        if (!canSendRemoteInput() || inputOutputStream == null) {
            return super.dispatchKeyEvent(event)
        }
        val down = when (event.action) {
            android.view.KeyEvent.ACTION_DOWN -> true
            android.view.KeyEvent.ACTION_UP -> false
            // ACTION_MULTIPLE 等不走这里
            else -> return super.dispatchKeyEvent(event)
        }
        // 长按重复：远端那颗键已经按下去了，重复帧没有意义，但必须消费掉，
        // 否则系统会把它当未处理事件继续播按键音。
        if (event.repeatCount > 0) return true

        // 物理键盘所有按键（包括输入框有焦点时的组合键）都直接走 HID 发送，
        // 不再交给 EditText/输入法；否则 Ctrl+C/V/A 会被本机文本编辑快捷键吞掉。
        // enqueuePhysicalHidKey 还会按 metaState 补齐/回收修饰键，避免部分 ROM
        // 漏报修饰键或 ACTION_UP 丢 metaState 导致组合键失效、修饰键卡住。
        if (enqueuePhysicalHidKey(event)) {
            if (down) {
                android.util.Log.d(
                    "TethrLink",
                    "hw key: kc=${event.keyCode} action=${event.action} meta=0x${event.metaState.toString(16)}",
                )
            }
            return true
        }
        return super.dispatchKeyEvent(event)
    }



    /**
     * 指针事件发送：**合并移动、不合并点击**。
     *
     * 以前每个触摸事件都 ioScope.launch 一个新协程，然后在 synchronized 上
     * 排队按**提交顺序**逐条写出。拖动时 MotionEvent 能到 120/s，于是排队
     * 里很快积下几十个"过时位置"，它们一条条按顺序发出去 —— 光标的观感
     * 就是"走到某处又被拽回去"。合成器只看最新坐标，历史上那些中间位置
     * 不但没用，反而把真实位置推到了队尾。
     *
     * 现在：Move 只保存最新值并置脏标记，由**唯一**一个发送者取走后写；
     * 它取的那一刻是哪个位置就发哪个，中间的全部丢弃（这是正确的降采样）。
     * 按钮和滚轮是离散事件，一条都不能丢，所以和 Move 一样进同一个队列
     * 按序发出 —— 顺序仍然保证"先移动、后按下"，点击照样落在正确位置。
     */
    internal val inputOutQueue = java.util.ArrayDeque<ByteArray>()
    internal val inputOutLock = Any()
    internal var inputPumpRunning = false
    /** 待发的最新位置（归一化）。null 表示没有待发的移动。 */
    internal var pendingMove: Pair<Float, Float>? = null

    /**
     * Move 事件的最小发送间隔（纳秒），由屏幕刷新周期决定。
     *
     * 为什么需要这一层：触摸屏采样率（OPD2405 是 144Hz）通常高于服务端的
     * 注入消费速率（虚拟屏 90FPS，且 mutter 每帧还要走一趟 D-Bus 往返，
     * 实测 p90 16ms）。上游产得比下游快，队列就一直涨，用户看到的是一直
     * 追不上手指的"拖影式"延迟 —— 手上感觉就是"卡卡的、黏黏的"。
     *
     * 丢中间采样是安全的：光标是绝对定位，合成器只关心最新坐标，历史上
     * 的位置没有任何价值。这和 dispatchPointerActions 里 pendingMove 的
     * 合并策略是同一套道理，只是那层按"一批"合并，这层按"时间"合并。
     *
     * 注意**只对 Move 生效**：按钮和滚轮是离散事件，一条都不能丢（丢一个
     * release 会让按钮卡在按下状态）。
     */
    internal val pointerMoveMinIntervalNs: Long by lazy {
        // 取不到刷新率就按 60Hz 兜底（约 16.7ms），比不节流好。
        val hz = try {
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
                display?.refreshRate?.takeIf { it > 1f } ?: 60f
            } else {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay.refreshRate.takeIf { it > 1f } ?: 60f
            }
        } catch (_: Throwable) {
            60f
        }
        (1_000_000_000.0 / hz).toLong()
    }
    internal val POINTER_MOTION_MIN_INTERVAL_NS: Long = 4_000_000L
    /** 上一次真正把 Move 排进队列的时刻（System.nanoTime 基）。 */
    internal var lastMoveEnqueuedAtNs = 0L
    /** 被节流丢弃过一次：下一次必须放行，否则慢速小位移会被永久吞掉。 */
    internal var moveThrottleDropped = false

    /**
     * 节流后残留的 Move 的补发任务。
     *
     * 没有它就有个洞：手指快速划一下然后**停住/抬起**，最后一个位置因为
     * 没到刷新周期被压住，之后再没有新事件来触发发送 —— 光标就永远停在
     * 半路上，用户看到的是"拖到一半卡住"。这个任务是那次发送的兜底。
     */
    internal var lastTouchEnqueuedAtNs = 0L
    internal var touchThrottleDropped = false
    internal val pendingTouchSlots = arrayOfNulls<TouchWireEvent>(32)
    internal var pendingTouchMask = 0

    internal val touchFlushRunnable = Runnable {
        var out: java.io.OutputStream? = null
        var startPump = false
        synchronized(inputOutLock) {
            if (pendingTouchMask != 0) {
                touchThrottleDropped = false
                lastTouchEnqueuedAtNs = System.nanoTime()
                var m = pendingTouchMask
                pendingTouchMask = 0
                val batchItems = ArrayList<ByteArray>(Integer.bitCount(m))
                while (m != 0) {
                    val s = Integer.numberOfTrailingZeros(m)
                    m = m and (m - 1)
                    val e = pendingTouchSlots[s]
                    pendingTouchSlots[s] = null
                    if (e != null) {
                        batchItems.add(InputCodec.subTouchCompact(e.phase, e.slot, e.x, e.y))
                    }
                }
                for (f in InputCodec.inputBatchFrames(batchItems)) {
                    inputOutQueue.addLast(f)
                }
                trimInputQueueLocked()
                out = inputOutputStream
                if (out != null && !inputPumpRunning) {
                    inputPumpRunning = true
                    startPump = true
                }
            }
        }
        if (startPump) {
            val o = out ?: return@Runnable
            ioScope.launch { pumpInputWrites(o) }
        }
    }

    internal val moveFlushRunnable = Runnable {
        var out: java.io.OutputStream? = null
        var startPump = false
        synchronized(inputOutLock) {
            val mv = pendingMove
            if (mv != null) {
                pendingMove = null
                moveThrottleDropped = false
                lastMoveEnqueuedAtNs = System.nanoTime()
                inputOutQueue.addLast(InputCodec.motion(mv.first, mv.second))
                trimInputQueueLocked()
                out = inputOutputStream
                if (out != null && !inputPumpRunning) {
                    inputPumpRunning = true
                    startPump = true
                }
            }
        }
        if (startPump) {
            val o = out ?: return@Runnable
            ioScope.launch { pumpInputWrites(o) }
        }
    }



    // ── Foreground / lock suspension ─────────────────────────────────────────

    private fun isScreenLocked(): Boolean =
        (getSystemService(KEYGUARD_SERVICE) as? KeyguardManager)?.isKeyguardLocked ?: false

    private fun isInMultiWindowModeCompat(): Boolean =
        android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.N && isInMultiWindowMode

    /**
     * Releases anything held and clears gesture state, so a button is never
     * left down on the PC just because the app stopped being in front. Safe
     * to call at any time, session or no session: with no interpreter
     * ([gestureInterpreter] null) it degrades to just setting the flag and
     * cancelling the poll, and [GestureInterpreter.onCancel] itself is a
     * no-op when nothing is held.
     */
    private fun suspendInput() {
        // 系统在息屏/锁屏时会强制收起软键盘；记下用户之前是否开着，解锁返回后恢复。
        if (imeActive && ::imeEdit.isInitialized) {
            imeRestorePending = true
            hideImeKeyboard()
        }
        inputSuspended = true
        inputHandler.removeCallbacks(longPressPoll)
        inputHandler.removeCallbacks(flingRunnable)
        touchGestureActive = false
        cancelActiveNativeTouches()
        syncMouseButtons(0)
        val interpreter = gestureInterpreter ?: return
        dispatchPointerActions(interpreter.onCancel())
    }

    /**
     * Lifts the suspension, but only if the activity is genuinely in front
     * right now. Called from more than one lifecycle hook, each of which only
     * knows about its own cause — this re-checks all three so that clearing
     * one (e.g. the lock screen) can't override another that's still true
     * (e.g. still in split-screen).
     */
    internal fun resumeInputIfInFront() {
        if (isActivityResumed && !isInMultiWindowModeCompat() && !isScreenLocked()) {
            inputSuspended = false
        }
    }

    /** 平板唤醒并解除锁屏后恢复软键盘（仅在息屏/锁屏前软键盘是开启状态时）。 */
    private fun maybeRestoreImeAfterWake() {
        if (!imeRestorePending) return
        if (!isActivityResumed || isScreenLocked()) return
        imeRestorePending = false
        if (!::imeEdit.isInitialized) return
        imeEdit.postDelayed({
            if (isActivityResumed && !isScreenLocked() && !isImeVisibleNow()) {
                showImeKeyboard()
            }
        }, 300)
    }



    // ── FPS ───────────────────────────────────────────────────────────────────

    private suspend fun updateFps() {
        frameCount++
        val now = System.currentTimeMillis()

        // 端到端一段：用户刚发过输入 → 这一刻画面到了。差值就是
        // 「手指动 → 看到反应」。只在已经发过输入之后才算，因为画面自己
        // 在动（比如播视频）时算出来的数毫无意义。
        // 上限 2 秒：超过就不是延迟，是断流，那种情况看门狗会处理。
        val sentAt = lastInputSentAtMs
        if (sentAt > 0L) {
            val d = (android.os.SystemClock.elapsedRealtime() - sentAt).toInt()
            if (d in 0..2000) {
                measuredLatencyMs = d
                measuredLatencyAtMs = android.os.SystemClock.elapsedRealtime()
            }
            lastInputSentAtMs = 0L
        }

        if (now - fpsLastTime >= 1000) {
            val raw = frameCount
            frameCount  = 0
            fpsLastTime = now

            // 3 秒滚动平均，**只影响显示**，不影响解码/渲染节奏。
            // 为什么要平滑：TCP 是流式的，发送端一旦被写满，帧会攒起来然后
            // 一次性到达 —— 到达率这一秒 20、下一秒 120，数字狂跳但整秒的
            // 平均其实没变。真实卡顿要靠服务端"拥塞时丢旧帧"去治（见
            // tlstream 的 leaky queue），这里只是别让读数误导判断。
            fpsSamples.add(raw)
            while (fpsSamples.size > 3) fpsSamples.removeAt(0)
            val fps = fpsSamples.average().toInt()

            val displayFps = if (appRenderedFps >= 0) appRenderedFps else fps
            withContext(Dispatchers.Main) {
                overlayFps.text      = pillStatusText(displayFps)
                overlayFpsLarge.text = "$displayFps FPS"
                refreshLinkBadgeUi()
                qualityDot.setBackgroundResource(
                    when {
                        displayFps >= 25 -> R.drawable.dot_green
                        displayFps >= 15 -> R.drawable.dot_yellow
                        else             -> R.drawable.dot_red
                    }
                )
            }
        }
    }

    /**
     * [updateFps] 的同步版本，给 UDP 收包线程用。
     *
     * 收包线程不是协程，调不了 suspend 函数；而把 `withContext(Main)` 的
     * 那一段搬到这里，会变成"每帧都往主线程 post 一次" —— 120fps 下就是
     * 每秒 120 个消息，主线程光处理这些就别干别的了。所以这里只在
     * **满一秒**时才 post 一次，与协程版的节奏完全一致。
     */
    internal fun updateFpsBlocking() {
        val isFirstFrame = frameCount == 0
        frameCount++
        if (isFirstFrame && autoReconnecting) {
            autoReconnecting = false
            runOnUiThread { hideFailBanner() }
        }
        val now = System.currentTimeMillis()

        val sentAt = lastInputSentAtMs
        if (sentAt > 0L) {
            val d = (android.os.SystemClock.elapsedRealtime() - sentAt).toInt()
            if (d in 0..2000) {
                measuredLatencyMs = d
                measuredLatencyAtMs = android.os.SystemClock.elapsedRealtime()
            }
            // 一个输入样本只取一次：不消费的话每来一帧都会重新算
            // "now - sentAt"，手停后数字继续涨到 2 秒上限。
            lastInputSentAtMs = 0L
        }

        if (now - fpsLastTime < 1000) return
        val raw = frameCount
        frameCount  = 0
        fpsLastTime = now
        fpsSamples.add(raw)
        while (fpsSamples.size > 3) fpsSamples.removeAt(0)
        val fps = fpsSamples.average().toInt()

        // 解码器真实渲染帧率 & 本机丢帧（输入装不下 / 等 SPS 丢弃）
        val dec = activeDecoder
        if (dec != null) {
            val rn = dec.renderedFrames
            val dn = dec.droppedFrames
            val rDelta = (rn - lastRenderedTotal).coerceAtLeast(0L).toInt()
            val dDelta = (dn - lastDecoderDroppedTotal).coerceAtLeast(0L).toInt()
            lastRenderedTotal = rn
            lastDecoderDroppedTotal = dn
            renderedSamples.add(rDelta)
            while (renderedSamples.size > 3) renderedSamples.removeAt(0)
            appRenderedFps = renderedSamples.average().toInt()
            clientDropPerSec = dDelta
            clientDropTotal = dn
        }
        val appFps = if (appRenderedFps >= 0) appRenderedFps else fps

        // 每秒打一行链路质量，供 adb 直接采集做 UDP/TCP 对比：
        //   adb logcat -s TethrLinkRtt
        //
        // 一行里放两个**不同量纲**的数，缺一不可：
        //   · rtt  —— 心跳往返，纯链路时延（只有 UDP 有；TCP 模式没这行）
        //   · input —— 手指落下 → 画面出现变化，端到端交互延迟。这个两边
        //              都能测，也才是用户嘴上说的"跟不跟手"。
        // 只报 rtt 会得到"UDP 很快"这种漂亮但没用的结论 —— 真正决定体感的
        // 是 input。
        val lat = currentLatencyMs()
        udpTransport?.let { t ->
            val snap = t.snapshot()
            val r = snap.rtt
            val dropDelta = (snap.dropped - lastLinkStatsDropTotal).coerceAtLeast(0L).toInt()
            val nackDelta = (snap.nacks - lastLinkStatsNackTotal).coerceAtLeast(0L).toInt()
            lastLinkStatsDropTotal = snap.dropped
            lastLinkStatsNackTotal = snap.nacks
            if (r.n > 0) {
                android.util.Log.i("TethrLinkRtt",
                    "RTT UDP last=${t.lastRttMs} avg=${r.avg} p50=${r.p50} " +
                    "p95=${r.p95} max=${r.max} n=${r.n} fps=$fps input=$lat")
                // 记录最近一次真实 P2P 视频链路的质量，供测速推荐参考：
                // 组网地址只承载握手/控制，视频走 P2P UDP 直连，TCP 测速的
                // 中继吞吐不能代表 P2P 链路能力。
                prefs().edit()
                    .putLong("p2p_last_at", System.currentTimeMillis())
                    .putInt("p2p_last_rtt", r.p50)
                    .putInt("p2p_last_fps", appFps)
                    .putInt("p2p_last_kbps", lastLinkStats?.kbps ?: 0)
                    .apply()
                // 滞回切换中继微平滑：P95 >= 80ms 自动摊平突发成簇帧，P95 < 50ms 恢复 0ms 直出。
                if (dec != null) {
                    if (r.p95 >= 80) dec.adaptiveJitterSmooth = true
                    else if (r.p95 < 50) dec.adaptiveJitterSmooth = false
                }
                sendLinkStats(r.p95.toInt(), dropDelta, nackDelta)
            }
        }
        // TCP 模式没有 UDP transport，但 input 延迟照样要报 —— 否则两边
        // 没法用同一把尺子对比。前缀固定 "RTT TCP"，grep 一下就能分开统计。
        if (udpTransport == null && lat >= 0) {
            android.util.Log.i("TethrLinkRtt",
                "RTT TCP fps=$fps render=$appFps drop=$clientDropPerSec input=$lat")
        }

        runOnUiThread {
            // 胶囊显示**应用帧率** + 链路状态（P2P/直连/VPN/TCP 与实时 RTT），
            // 不展开面板也能一眼确认是否走 P2P 直连。
            overlayFps.text      = pillStatusText(appFps)
            overlayFpsLarge.text = "$appFps FPS"
            refreshLinkBadgeUi()
            qualityDot.setBackgroundResource(
                when {
                    appFps >= 25 -> R.drawable.dot_green
                    appFps >= 15 -> R.drawable.dot_yellow
                    else         -> R.drawable.dot_red
                }
            )
            refreshDropChip()
            if (detailExpanded) lastLinkStats?.let { renderDetailPanel(it) }
        }
    }

    // refreshDropChip() 已迁至 session/StatsBoard.kt

    // ── Device ID ─────────────────────────────────────────────────────────────

    override fun onConfigurationChanged(newConfig: android.content.res.Configuration) {
        super.onConfigurationChanged(newConfig)
        // 看板里切换横/竖屏后父容器尺寸变了：重新按缩放模式铺画面并同步按钮文案
        surfaceView.post { reapplySurfaceScaling() }
        findViewById<Button>(R.id.orientationBtn)?.text = if (streamLandscape) "竖屏" else "横屏"
    }

    override fun onDestroy() {
        super.onDestroy()
        stateJob?.cancel()
        streamJob?.cancel()
        listenJob?.cancel()
        statsChannel.stop()
        surfaceView.removeCallbacks(boardTicker)
        ioScope.cancel()
        inputHandler.removeCallbacks(longPressPoll)
        inputHandler.removeCallbacks(flingRunnable)
        screenOffReceiver?.let { unregisterReceiver(it) }
        screenOffReceiver = null
        networkCallback?.let { cb ->
            runCatching {
                getSystemService(android.net.ConnectivityManager::class.java)
                    ?.unregisterNetworkCallback(cb)
            }
        }
        networkCallback = null
        tailscaleErrorDialog?.dismiss()
        tailscaleErrorDialog = null
    }
}

/** 64 个十六进制字符 → 32 字节。长度不对说明记录坏了，返回全零让服务端拒。 */
internal fun connectFromHex(hex: String): ByteArray {
    if (hex.length != 64) return ByteArray(32)
    return ByteArray(32) { i -> hex.substring(i * 2, i * 2 + 2).toInt(16).toByte() }
}
