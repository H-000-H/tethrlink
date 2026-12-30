package com.tethrlink.ui

import androidx.compose.animation.*
import androidx.compose.animation.core.*
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextFieldDefaults
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.*
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.tethrlink.R
import kotlinx.coroutines.delay

// ConnectionState is defined in ConnectionState.kt (same package).
// All 4 states are represented as expanding step cards.
// The active step expands to show its full visualization and controls.

@Composable
fun ConnectionScreen_OptionC(
    state: ConnectionState,
    tetherAddress: String?,
    hasRememberedServer: Boolean,
    // The real discovery log, owned by the activity. This used to be a
    // hardcoded script played out on a timer, which meant the panel always
    // ended on "No server found yet, retrying..." no matter what was
    // actually happening — and named a port (5353) and subnet
    // (192.168.42.0/24) the app has not used in a long time. A diagnostic
    // panel that cannot show a failure is worse than none: issue #2 was
    // reported with a screenshot of it, and the screenshot said nothing.
    logLines: List<String>,
    onEnableTether: () -> Unit,
    onStartExtending: () -> Unit,
    // 测链路 + 读平板参数 → 给出整套配置推荐
    onTestAndRecommend: () -> Unit = {},
    // 测速进行中的提示（含倒计时）；null 表示空闲。测速期间按钮变成它。
    measureStatus: String? = null,
    onConnectToLastKnown: () -> Unit,
    // 手动接入：回调带上"哪个模式"，调用方按模式分别记忆地址。
    onConnectManual: (String, String, Int) -> Unit = { _, _, _ -> },
    // 各模式上次成功连接的地址（调用方从 SharedPreferences 取）。
    initialAddrs: Map<String, String> = emptyMap(),
    // 接入方式：usb / wifi / ssh —— 三种路径的界面不同，记忆在调用方。
    initialMode: String = "usb",
    onModeChange: (String) -> Unit = {},
    // 客户端选帧率（服务端只做上限）。
    selectedFps: Int = 120,
    onFpsChange: (Int) -> Unit = {},
    // 副屏 / 镜像。
    selectedMirror: Boolean = false,
    onMirrorChange: (Boolean) -> Unit = {},
    // 画面缩放：fit（等比留边）/ fill（拉伸铺满）/ crop（裁切铺满）
    selectedScale: String = "fit",
    onScaleChange: (String) -> Unit = {},
    // 编码由客户端决定：0=自动 1=H.264 2=JPEG 3=H.265
    selectedCodec: Int = 0,
    onCodecChange: (Int) -> Unit = {},
    // 扫码配对：把电脑上「配对二维码」里的密钥收进来
    paired: Boolean = false,
    onScanPair: () -> Unit = {},
    autoConnect: Boolean = false,
    onAutoConnectChange: (Boolean) -> Unit = {},
    // 断线后是否自动重连。默认**关**：断链时停在断开状态等用户自己点，
    // 而不是每 3 秒撞一次注定失败的连接。详见 MainActivityV2 的 watchdog。
    autoReconnect: Boolean = false,
    onAutoReconnectChange: (Boolean) -> Unit = {},
    selectedBitrate: Int = 0,
    onBitrateChange: (Int) -> Unit = {},
    // 画面节奏模式：
    //   false = 低延迟（帧到即上屏，操作跟手，链路上有抖动时能看出一顿一顿）
    //   true  = 平滑（留 2 帧呈现余量，把抖动摊平，代价约 +33ms 延迟）
    smoothMode: Boolean = false,
    onSmoothModeChange: (Boolean) -> Unit = {},
    // 输入模式："both"=鼠标+多点触控；"mouse"=仅鼠标；"touch"=仅触碰。
    touchMode: String = "both",
    onTouchModeChange: (String) -> Unit = {},
    // 界面语言：true=英文，false=中文（技术名词如 USB/Wi-Fi/H.264 不翻译）。
    english: Boolean = false,
    onEnglishChange: (Boolean) -> Unit = {},
    // 请求分辨率："auto" / "native" / "WxH"。非 auto 时服务端按显式覆盖处理。
    resolution: String = "auto",
    nativeResolution: String = "",
    onResolutionChange: (String) -> Unit = {},
    // 串流时是否阻止平板休眠（默认常亮）。关掉后由系统息屏策略接管。
    keepScreenOn: Boolean = true,
    onKeepScreenOnChange: (Boolean) -> Unit = {}
) {
    // 双语助手：技术名词（USB/Wi-Fi/SSH/Tailscale/H.264）不翻译，其余都走这里。
    fun L(zh: String, en: String) = if (english) en else zh

    // Derived step flags
    val step1Done = state != ConnectionState.NoUsb
    val step2Done = state == ConnectionState.Scanning || state is ConnectionState.ServerFound
    val step3Done = state is ConnectionState.ServerFound

    val step1Active = state == ConnectionState.NoUsb
    val step2Active = state == ConnectionState.TetherOff
    val step3Active = state == ConnectionState.Scanning
    val step4Active = state is ConnectionState.ServerFound

    var pulseState by remember { mutableStateOf(0) }

    // Guidance only earns its place once scanning has had a real chance to
    // succeed on its own — showing it instantly would just be noise, and an
    // elapsed-time counter would imply that waiting longer helps, which it
    // doesn't. A flat delay before the one actionable hint is the honest
    // middle ground.
    var showScanGuidance by remember { mutableStateOf(false) }


    // 接入方式与手动地址：提到顶层，USB 卡片与网络面板共用。
    var mode by remember { mutableStateOf(initialMode) }
    var manualAddr by remember(mode, initialAddrs) {
        mutableStateOf(initialAddrs[mode].orEmpty())
    }

    val inf = rememberInfiniteTransition(label = "conn_c")
    val radarRotation by inf.animateFloat(
        initialValue = 0f, targetValue = 360f,
        animationSpec = infiniteRepeatable(tween(5000, easing = LinearEasing)),
        label = "radar"
    )
    val cursorBlink by inf.animateFloat(
        initialValue = 0f, targetValue = 1f,
        animationSpec = infiniteRepeatable(keyframes { durationMillis = 1000; 0f at 500 }),
        label = "cursor"
    )

    LaunchedEffect(Unit) {
        while (true) { pulseState = (pulseState + 1) % 4; delay(700) }
    }
    LaunchedEffect(state) {
        showScanGuidance = false
        if (state == ConnectionState.Scanning) {
            delay(6000)
            showScanGuidance = true
        }
    }

    val bg = Brush.verticalGradient(listOf(Color(0xFF070714), Color(0xFF0B0B1F)))

    Box(Modifier.fillMaxSize().background(bg)) {
        Column(Modifier.fillMaxSize()) {

            // ── Header ──────────────────────────────────────────────────────
            Row(
                modifier = Modifier.fillMaxWidth().padding(horizontal = 20.dp, vertical = 12.dp),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    androidx.compose.foundation.Image(
                        painter = painterResource(R.drawable.ic_launcher_foreground),
                        contentDescription = "Logo",
                        modifier = Modifier.size(28.dp).clip(RoundedCornerShape(8.dp))
                    )
                    Spacer(Modifier.width(8.dp))
                    Text("TethrLink", color = Color.White, fontSize = 18.sp, fontWeight = FontWeight.Bold, letterSpacing = (-0.01).sp)
                }
                // 语言胶囊和版本号并排（原来两者塞在同一个 Box 里 → 直接重叠）
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp)
                ) {
                    Box(
                        modifier = Modifier
                            .background(Color.White.copy(0.10f), RoundedCornerShape(20.dp))
                            .clickable { onEnglishChange(!english) }
                            .padding(horizontal = 12.dp, vertical = 5.dp)
                    ) {
                        // 显示**当前**界面语言，而不是"点一下会切到哪"——
                        // 后者容易让人误以为现在就是英文。
                        Text(
                            if (english) "Language: English" else "语言: 中文",
                            color = Color.White.copy(0.80f), fontSize = 11.sp,
                            fontWeight = FontWeight.SemiBold
                        )
                    }
                    Text(
                        if (english) "version: v1.0.0 mod" else "版本: v1.0.0 mod",
                        color = Color.White.copy(0.35f), fontSize = 10.sp
                    )
                }
            }

            // ── Step cards ───────────────────────────────────────────────────
            Column(
                modifier = Modifier
                    .weight(1f).fillMaxWidth()
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = 20.dp)
                    .padding(top = 8.dp, bottom = 32.dp),
                verticalArrangement = Arrangement.Center
            ) {
                // ── 接入方式（USB / Wi-Fi / SSH / Tailscale）─────────────────
                TethrGroup(title = L("接入方式", "CONNECTION TYPE")) {
                    TethrSegmented(
                        options = listOf(
                            "usb" to "USB", "wifi" to "Wi-Fi",
                            "ssh" to "SSH", "tail" to "VPN"
                        ),
                        selected = mode,
                        onSelect = { mode = it; onModeChange(it) }
                    )
                }

                // ── 延迟模式 ────────────────────────────────────────────────
                // 同一路 60fps 流，两种模式的差别只在"什么时候上屏"：
                // 低延迟是帧到即显示（跟手，但链路抖动会变成一顿一顿）；
                // 平滑是压 2 帧再均匀显示（画面顺，代价约 +33ms 延迟）。
                TethrGroup(
                    title = L("延迟模式", "LATENCY"),
                    desc = L(
                        "低延迟是帧到即上屏，跟手；平滑会压 2 帧再均匀显示，约 +33ms。",
                        "Low latency shows frames as they arrive; smooth paces them with two frames of slack (~+33 ms)."
                    )
                ) {
                    TethrSegmented(
                        options = listOf(
                            false to L("低延迟", "LOW LATENCY"),
                            true to L("平滑", "SMOOTH")
                        ),
                        selected = smoothMode,
                        onSelect = { onSmoothModeChange(it) }
                    )
                }

                // ── 帧率（客户端选，服务端只做上限）─────────────────────────
                TethrGroup(
                    title = L("帧率", "FRAME RATE"),
                    desc = L(
                        "部分厂商会限制屏幕刷新率，实际帧率可能低于所选值。",
                        "Some vendors cap the panel refresh rate, so the actual rate may be lower."
                    )
                ) {
                    TethrSegmented(
                        options = listOf(30, 60, 90, 120, 144).map { it to "$it" },
                        selected = selectedFps,
                        onSelect = { onFpsChange(it) }
                    )
                }

                // ── 分辨率：自动 / 适配 / 1080p / 2K / 自定义 ───────────────
                TethrGroup(title = L("分辨率", "RESOLUTION")) {
                    val presets = listOf(
                        "auto" to L("自动", "AUTO"),
                        "fit" to L("适配", "Fit width"),
                        "1920x1080" to "1080p",
                        "2560x1440" to "2K",
                    )
                    val isPreset = presets.any { it.first == resolution }
                    val ctx = LocalContext.current
                    TethrSegmented(
                        options = presets + ("custom" to if (isPreset) L("自定义", "Custom") else resolution),
                        selected = if (isPreset) resolution else "custom",
                        onSelect = { key ->
                            if (key != "custom") {
                                onResolutionChange(key)
                            } else {
                                val et = android.widget.EditText(ctx).apply {
                                    hint = L("宽x高，如 2000x1200", "WxH, e.g. 2000x1200")
                                    if (!isPreset) setText(resolution)
                                }
                                android.app.AlertDialog.Builder(ctx)
                                    .setTitle(L("自定义分辨率", "Custom resolution"))
                                    .setMessage(L("填 宽x高，范围 320~4096", "Enter WxH, range 320~4096"))
                                    .setView(et)
                                    .setPositiveButton(L("确定", "OK")) { _, _ ->
                                        val v = et.text.toString().trim().replace("×", "x")
                                        if (v.isNotEmpty()) onResolutionChange(v)
                                    }
                                    .setNegativeButton(L("取消", "Cancel"), null)
                                    .show()
                            }
                        }
                    )
                }

                // ── 屏幕：串流时是否阻止平板休眠 ────────────────────────────
                TethrGroup(title = L("屏幕", "SCREEN")) {
                    TethrRow(
                        title = L("串流时常亮", "Keep screen on"),
                        sub = L("关闭后由系统的息屏策略接管", "Turn off to let the system timeout take over"),
                        trailing = { TethrSwitch(keepScreenOn) { onKeepScreenOnChange(it) } }
                    )
                }

                // ── 显示模式：扩展副屏 / 镜像主屏 ───────────────────────────
                TethrGroup(title = L("显示模式", "VIEW MODE")) {
                    TethrSegmented(
                        options = listOf(
                            false to L("扩展", "EXTEND"),
                            true to L("镜像", "MIRROR")
                        ),
                        selected = selectedMirror,
                        onSelect = { onMirrorChange(it) }
                    )
                }

                // ── 缩放方式：比例不一致时的处理 ────────────────────────────
                TethrGroup(
                    title = L("缩放方式", "SCALING"),
                    desc = L(
                        "FIT 等比留黑边 · FILL 拉伸铺满 · CROP 裁切铺满（不改比例）",
                        "FIT letterboxes · FILL stretches · CROP crops (keeps aspect)"
                    )
                ) {
                    TethrSegmented(
                        options = listOf(
                            "fit" to L("等比留边", "FIT"),
                            "fill" to L("拉伸铺满", "FILL"),
                            "crop" to L("裁切铺满", "CROP")
                        ),
                        selected = selectedScale,
                        onSelect = { onScaleChange(it) }
                    )
                }

                // ── 启动行为 ────────────────────────────────────────────────
                TethrGroup(title = L("启动", "LAUNCH")) {
                    TethrRow(
                        title = L("自动连接", "Auto connect"),
                        sub = L("打开后启动即连上次的设备", "Connect to the last device on launch"),
                        trailing = { TethrSwitch(autoConnect) { onAutoConnectChange(it) } }
                    )
                    TethrDivider()
                    // 和上面的「自动连接」是两件事：
                    //   自动连接 = 启动时自己连上一次的设备
                    //   自动重连 = 连接中途断了之后自己重试
                    // 默认关掉自动重连，是因为默认重连会在"服务端端口变了"
                    // 这种情况下每 3 秒撞一次、永远失败，日志刷屏且抢焦点；
                    // 用户主动断开/息屏时也会被莫名其妙地连回去。
                    TethrRow(
                        title = L("断线自动重连", "Auto reconnect"),
                        sub = L(
                            "关：断链后停下等你手动重连（推荐）\n开：每 1/2/4/8 秒自动重试",
                            "Off: stop and wait for you\nOn: retry after 1/2/4/8s"
                        ),
                        trailing = { TethrSwitch(autoReconnect) { onAutoReconnectChange(it) } }
                    )
                }

                // ── 配对：扫码把电脑上的密钥收进来 ──────────────────────────
                TethrGroup(title = L("配对", "PAIRING")) {
                    TethrRow(
                        title = if (paired) L("已配对 · 重新扫码", "Paired · scan again")
                        else L("扫描电脑上的配对二维码", "Scan the pairing QR on your PC"),
                        sub = L(
                            "密钥只存在手机的硬件密钥库里，不会写死在应用代码中",
                            "Key lives in Android Keystore — never hard-coded in the app"
                        ),
                        trailing = {
                            TethrChip(
                                if (paired) L("已配对", "PAIRED") else L("未配对", "NOT PAIRED"),
                                if (paired) TethrTone.Ok else TethrTone.Accent
                            )
                        },
                        onClick = { onScanPair() }
                    )
                }

                // ── 编码方式 ────────────────────────────────────────────────
                TethrGroup(
                    title = L("编码方式", "CODEC"),
                    desc = L(
                        "由客户端指定，服务端照办；H.26x / AV1 需 C++ 管线与对应硬解，JPEG 兼容性最好",
                        "Client picks the codec; H.26x / AV1 need the C++ pipeline and hardware decode, JPEG is the safe fallback"
                    )
                ) {
                    TethrSegmented(
                        options = listOf(
                            0 to L("自动", "AUTO"),
                            1 to "H.264",
                            3 to "H.265",
                            4 to "AV1",
                            2 to "JPEG"
                        ),
                        selected = selectedCodec,
                        onSelect = { onCodecChange(it) }
                    )
                }

                // ── 码率：弱网降到 3M，直连可以放开到 45M ───────────────────
                //
                // 高码率档只在 USB / Wi-Fi 给：动辄 20~45 Mbps，走流量一小时就是
                // 10~20 GB —— 那不是"放宽"，那是烧钱。公网/VPN 服务端本来也会把
                // 阶梯封在 8 Mbps。
                TethrGroup(
                    title = L("码率", "BANDWIDTH"),
                    desc = L(
                        "「自动」按链路实测带宽自适应（USB/局域网可爬到 60M，公网封顶 8M）",
                        "AUTO adapts to the measured link (up to 60M on USB/LAN, 8M over the internet)"
                    )
                ) {
                    TethrSegmented(
                        options = listOf(
                            0 to L("自动", "AUTO"),
                            1500 to "1.5M",
                            3000 to "3M",
                            6000 to "6M",
                            10000 to "10M"
                        ),
                        selected = selectedBitrate,
                        onSelect = { onBitrateChange(it) }
                    )
                    if (mode == "usb" || mode == "wifi") {
                        TethrDivider()
                        TethrSegmented(
                            options = listOf(
                                16000 to "16M",
                                20000 to "20M",
                                30000 to "30M",
                                45000 to "45M"
                            ),
                            selected = selectedBitrate,
                            onSelect = { onBitrateChange(it) }
                        )
                    }
                }

                if (mode == "usb") {
                TethrSectionLabel(L("连接步骤", "SETUP PROGRESS"))

                // ── Step 1: USB-C Connection ─────────────────────────────
                ConnStepCard_C(
                    stepNumber = 1,
                    title = L("连接数据线", "USB-C connection"),
                    subtitle = L("用 USB 线把平板接到电脑（仅 USB 模式需要）", "Connect the tablet to the PC with a USB cable (USB mode only)"),
                    isActive = step1Active,
                    isDone = step1Done
                ) {
                    // Mini pulse visualization — scales to card width
                    BoxWithConstraints(Modifier.fillMaxWidth().padding(vertical = 20.dp)) {
                        val viz = minOf(maxWidth * 0.75f, 160.dp)
                        val s = viz.value / 160f
                        Box(Modifier.size(viz).align(Alignment.Center), contentAlignment = Alignment.Center) {
                            Box(Modifier.size(155.dp * s).border(1.dp, Color(0xFF6366F1).copy(alpha = if (pulseState == 0) 0.4f else 0.08f), CircleShape))
                            Box(Modifier.size(115.dp * s).border(1.dp, Color(0xFF6366F1).copy(alpha = if (pulseState == 1) 0.5f else 0.12f), CircleShape))
                            Box(Modifier.size(80.dp * s).border(1.dp, Color(0xFF6366F1).copy(alpha = if (pulseState == 2) 0.6f else 0.18f), CircleShape))
                            Box(
                                modifier = Modifier.size(50.dp * s)
                                    .background(Brush.linearGradient(listOf(Color(0xFF6366F1).copy(if (pulseState == 3) 0.3f else 0.12f), Color(0xFF8B5CF6).copy(if (pulseState == 3) 0.3f else 0.12f))), CircleShape)
                                    .border(1.dp, Color(0xFF6366F1).copy(0.3f), CircleShape),
                                contentAlignment = Alignment.Center
                            ) {
                                Canvas(Modifier.size(22.dp * s)) {
                                    val path = Path().apply {
                                        moveTo(size.width * 0.6f, 0f); lineTo(size.width * 0.2f, size.height * 0.55f)
                                        lineTo(size.width * 0.45f, size.height * 0.55f); lineTo(size.width * 0.35f, size.height)
                                        lineTo(size.width * 0.8f, size.height * 0.4f); lineTo(size.width * 0.55f, size.height * 0.4f); close()
                                    }
                                    drawPath(path, Color(0xFF8B5CF6), style = Stroke(1.5.dp.toPx(), join = StrokeJoin.Round))
                                }
                            }
                        }
                    }
                    Text(
                        "Plug a USB-C cable between your Android\ndevice and your Linux machine.",
                        color = Color.White.copy(0.45f), fontSize = 13.sp, lineHeight = 20.sp,
                        textAlign = TextAlign.Center,
                        modifier = Modifier.fillMaxWidth().padding(bottom = 20.dp)
                    )
                }

                ConnStepConnector_C(reached = step1Done)

                // ── Step 2: Enable USB Tethering ─────────────────────────
                ConnStepCard_C(
                    stepNumber = 2,
                    title = L("开启 USB 网络共享", "Enable USB tethering"),
                    subtitle = L("在系统设置的「网络共享」里打开", "Turn it on in system network sharing settings"),
                    isActive = step2Active,
                    isDone = step2Done
                ) {
                    // Power icon visualization — scales to card width
                    BoxWithConstraints(Modifier.fillMaxWidth().padding(vertical = 20.dp)) {
                        val viz = minOf(maxWidth * 0.75f, 160.dp)
                        val s = viz.value / 160f
                        Box(Modifier.size(viz).align(Alignment.Center), contentAlignment = Alignment.Center) {
                            Box(Modifier.size(155.dp * s).border(1.dp, Color(0xFF6366F1).copy(0.08f), CircleShape))
                            Box(Modifier.size(115.dp * s).border(1.dp, Color(0xFF6366F1).copy(0.13f), CircleShape))
                            Box(
                                modifier = Modifier.size(72.dp * s)
                                    .background(Brush.linearGradient(listOf(Color(0xFF6366F1).copy(0.18f), Color(0xFF8B5CF6).copy(0.22f))), CircleShape)
                                    .border(1.5.dp, Color(0xFF6366F1).copy(0.4f), CircleShape),
                                contentAlignment = Alignment.Center
                            ) {
                                Canvas(Modifier.size(34.dp * s)) {
                                    val sw = 2.dp.toPx(); val cx = size.width / 2f; val cy = size.height / 2f; val r = size.minDimension * 0.34f
                                    drawArc(Color(0xFF8B5CF6), -45f, 270f, false, Offset(cx - r, cy - r), Size(r * 2f, r * 2f), style = Stroke(sw, cap = StrokeCap.Round))
                                    drawLine(Brush.verticalGradient(listOf(Color(0xFF6366F1), Color(0xFF8B5CF6)), startY = cy - r * 1.35f, endY = cy - r * 0.1f), Offset(cx, cy - r * 1.35f), Offset(cx, cy - r * 0.1f), sw, StrokeCap.Round)
                                }
                            }
                        }
                    }
                    Text(
                        "USB-C is connected. Open Tethering settings\nto create the network link.",
                        color = Color.White.copy(0.45f), fontSize = 13.sp, lineHeight = 20.sp,
                        textAlign = TextAlign.Center,
                        modifier = Modifier.fillMaxWidth().padding(bottom = 16.dp)
                    )
                    Box(
                        modifier = Modifier.fillMaxWidth()
                            .background(Brush.linearGradient(listOf(Color(0xFF6366F1), Color(0xFF8B5CF6))), RoundedCornerShape(12.dp))
                            .clickable { onEnableTether() }.padding(14.dp),
                        contentAlignment = Alignment.Center
                    ) { Text("Open USB Tethering Settings", color = Color.White, fontSize = 14.sp, fontWeight = FontWeight.Bold) }
                    Text(
                        "Settings → Network → Hotspot & Tethering",
                        color = Color.White.copy(0.28f), fontSize = 11.sp, textAlign = TextAlign.Center,
                        modifier = Modifier.fillMaxWidth().padding(top = 8.dp, bottom = 16.dp)
                    )
                }

                ConnStepConnector_C(reached = step2Done)

                // ── Step 3: Linux Server Scan ─────────────────────────────
                ConnStepCard_C(
                    stepNumber = 3,
                    title = L("搜索服务端", "Search for server"),
                    subtitle = L("自动发现同一网络内的电脑", "Auto-discover the PC on the same network"),
                    isActive = step3Active,
                    isDone = step3Done
                ) {
                    // Radar visualization — scales to card width
                    BoxWithConstraints(Modifier.fillMaxWidth().padding(vertical = 20.dp)) {
                        val viz = minOf(maxWidth * 0.75f, 160.dp)
                        val s = viz.value / 160f
                        Box(Modifier.size(viz).align(Alignment.Center), contentAlignment = Alignment.Center) {
                            Box(
                                modifier = Modifier.size(110.dp * s)
                                    .background(Color(0xFF6366F1).copy(0.05f), CircleShape)
                                    .border(1.dp, Color(0xFF6366F1).copy(0.15f), CircleShape),
                                contentAlignment = Alignment.Center
                            ) {
                                Canvas(Modifier.fillMaxSize().then(Modifier.graphicsLayer { rotationZ = radarRotation })) {
                                    drawCircle(brush = Brush.sweepGradient(0f to Color.Transparent, 0.5f to Color.Transparent, 1f to Color(0xFF8B5CF6).copy(0.4f)), radius = size.width / 4, style = Stroke(size.width / 2))
                                    drawLine(Color(0xFF8B5CF6).copy(0.8f), center, center.copy(x = center.x + size.width / 2), 2.dp.toPx())
                                }
                                Canvas(Modifier.fillMaxSize()) {
                                    drawCircle(Color(0xFF6366F1).copy(0.2f), (size.width /2) * 0.7f, style = Stroke(1.dp.toPx()))
                                    drawCircle(Color(0xFF6366F1).copy(0.2f), (size.width / 2) * 0.4f, style = Stroke(1.dp.toPx()))
                                    drawLine(Color(0xFF6366F1).copy(0.1f), Offset(center.x, 0f), Offset(center.x, size.height), 1.dp.toPx())
                                    drawLine(Color(0xFF6366F1).copy(0.1f), Offset(0f, center.y), Offset(size.width, center.y), 1.dp.toPx())
                                }
                            }
                        }
                    }
                    // Tether address — proves the cable/tethering half of the
                    // link is genuinely working, independent of whether a
                    // server has been found yet. Shown as soon as it's known
                    // (not delayed like the guidance below): it's a fact
                    // about the current state, not an escalation.
                    if (tetherAddress != null) {
                        Row(
                            modifier = Modifier.fillMaxWidth().padding(bottom = 12.dp)
                                .background(Color(0xFF4ADE80).copy(0.08f), RoundedCornerShape(10.dp))
                                .border(1.dp, Color(0xFF4ADE80).copy(0.2f), RoundedCornerShape(10.dp))
                                .padding(horizontal = 12.dp, vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Box(Modifier.size(7.dp).background(Color(0xFF4ADE80), CircleShape))
                            Spacer(Modifier.width(8.dp))
                            Text("USB connected · $tetherAddress", color = Color(0xFF86EFAC), fontSize = 12.sp, fontWeight = FontWeight.Medium)
                        }
                    }
                    // Terminal log
                    Column(
                        modifier = Modifier.fillMaxWidth()
                            .background(Color.Black.copy(0.4f), RoundedCornerShape(10.dp))
                            .border(1.dp, Color(0xFF6366F1).copy(0.2f), RoundedCornerShape(10.dp))
                            .padding(12.dp)
                    ) {
                        Text("▸ TETHRLINK LOG", color = Color(0xFF8B5CF6).copy(0.7f), fontSize = 10.sp, letterSpacing = 0.06.sp)
                        Spacer(Modifier.height(6.dp))
                        logLines.forEachIndexed { i, msg ->
                            val c = if (i == logLines.size - 1) Color(0xFFA7F3D0).copy(0.8f) else Color.White.copy(0.3f)
                            Row {
                                Text("$ ", color = Color(0xFF6366F1).copy(0.6f), fontSize = 10.sp, fontFamily = FontFamily.Monospace)
                                Text(msg, color = c, fontSize = 10.sp, fontFamily = FontFamily.Monospace)
                            }
                        }
                        Text("▋", color = Color(0xFF6366F1).copy(0.6f), fontSize = 10.sp, modifier = Modifier.alpha(if (cursorBlink > 0.5f) 1f else 0f))
                    }

                    // Escalation: the most likely cause of a stuck scan, and
                    // (if we have one) a direct way around a discovery
                    // beacon that isn't getting through. Held back a few
                    // seconds so it reads as help, not noise.
                    AnimatedVisibility(
                        visible = showScanGuidance,
                        enter = fadeIn(tween(500)) + expandVertically(tween(500), expandFrom = Alignment.Top),
                        exit = fadeOut(tween(200))
                    ) {
                        Column(Modifier.fillMaxWidth().padding(top = 14.dp)) {
                            Text(
                                L("确认电脑上已启动 TethrLink 并点了「启动服务」。",
                                  "Make sure TethrLink is running on your computer and you've pressed Start Server."),
                                color = Color.White.copy(0.5f),
                                fontSize = 12.sp,
                                lineHeight = 18.sp,
                                textAlign = TextAlign.Center,
                                modifier = Modifier.fillMaxWidth()
                            )
                            // 搜索阶段也放一个入口：之前只在"找到服务端"后才出现，
                            // 用户会以为功能消失了。
                            Spacer(Modifier.height(12.dp))
                            Box(
                                modifier = Modifier.fillMaxWidth()
                                    .background(Color.White.copy(0.07f), RoundedCornerShape(12.dp))
                                    .border(1.dp, Color.White.copy(0.12f), RoundedCornerShape(12.dp))
                                    .clickable(enabled = measureStatus == null) { onTestAndRecommend() }
                                    .padding(vertical = 12.dp),
                                contentAlignment = Alignment.Center
                            ) {
                                Text(
                                    measureStatus ?: L("测速并推荐配置", "Test link & recommend"),
                                    color = if (measureStatus == null) Color.White.copy(0.85f)
                                            else Color(0xFFFBBF24),
                                    fontSize = 13.sp, fontWeight = FontWeight.SemiBold
                                )
                            }

                            if (hasRememberedServer) {
                                Spacer(Modifier.height(12.dp))
                                Box(
                                    modifier = Modifier.fillMaxWidth()
                                        .border(1.dp, Color(0xFF6366F1).copy(0.4f), RoundedCornerShape(12.dp))
                                        .clickable { onConnectToLastKnown() }
                                        .padding(14.dp),
                                    contentAlignment = Alignment.Center
                                ) {
                                    Text("Connect to Last Known Server", color = Color(0xFFA5B4FC), fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                                }
                            }
                        }
                    }

                    // ── SSH 隧道 / 手动连接 ──────────────────────────────
                    // 发现广播走的是 USB 网段；SSH 隧道（-L 转发到本机回环）
                    // 或跨网段接入时没有广播可听，必须允许手填地址。
                    // 地址格式 host:port，端口缺省 51137。
                    Column(Modifier.fillMaxWidth().padding(top = 14.dp)) {
                        Text(
                            "SSH TUNNEL / MANUAL CONNECT",
                            color = Color(0xFF8B5CF6).copy(0.7f),
                            fontSize = 10.sp,
                            letterSpacing = 0.06.sp
                        )
                        Spacer(Modifier.height(6.dp))
                        OutlinedTextField(
                            value = manualAddr,
                            onValueChange = { manualAddr = it },
                            singleLine = true,
                            textStyle = androidx.compose.ui.text.TextStyle(
                                color = Color.White,
                                fontSize = 12.sp,
                                fontFamily = FontFamily.Monospace
                            ),
                            colors = TextFieldDefaults.colors(
                                focusedContainerColor = Color.Black.copy(0.4f),
                                unfocusedContainerColor = Color.Black.copy(0.4f),
                                focusedIndicatorColor = Color(0xFF6366F1).copy(0.6f),
                                unfocusedIndicatorColor = Color(0xFF6366F1).copy(0.25f),
                                cursorColor = Color(0xFFA5B4FC)
                            ),
                            modifier = Modifier.fillMaxWidth()
                        )
                        Spacer(Modifier.height(8.dp))
                        Box(
                            modifier = Modifier.fillMaxWidth()
                                .border(1.dp, Color(0xFF6366F1).copy(0.4f), RoundedCornerShape(12.dp))
                                .clickable {
                                    val trimmed = manualAddr.trim()
                                    val host: String
                                    val port: Int
                                    val idx = trimmed.lastIndexOf(':')
                                    if (idx > 0) {
                                        host = trimmed.substring(0, idx)
                                        port = trimmed.substring(idx + 1).toIntOrNull() ?: 51137
                                    } else {
                                        host = trimmed
                                        port = 51137
                                    }
                                    if (host.isNotEmpty()) onConnectManual(mode, host, port)
                                }
                                .padding(14.dp),
                            contentAlignment = Alignment.Center
                        ) {
                            Text("Connect Manually", color = Color(0xFFA5B4FC), fontSize = 13.sp, fontWeight = FontWeight.SemiBold)
                        }
                    }

                    Spacer(Modifier.height(16.dp))
                }

                ConnStepConnector_C(reached = step3Done)

                // ── Step 4: Server Found ──────────────────────────────────
                ConnStepCard_C(
                    stepNumber = 4,
                    title = L("服务端已连接", "Server connected"),
                    subtitle = if (selectedMirror) L("准备开始镜像", "Ready to mirror")
                               else L("准备开始扩展桌面", "Ready to extend the desktop"),
                    isActive = step4Active,
                    isDone = false
                ) {
                    val serverState = state as? ConnectionState.ServerFound ?: return@ConnStepCard_C

                    // Success banner
                    Box(
                        modifier = Modifier.fillMaxWidth().padding(top = 16.dp)
                            .background(Color(0xFF4ADE80).copy(0.1f), RoundedCornerShape(12.dp))
                            .border(1.dp, Color(0xFF4ADE80).copy(0.2f), RoundedCornerShape(12.dp))
                            .padding(12.dp)
                    ) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Box(
                                modifier = Modifier.size(36.dp)
                                    .background(Color(0xFF4ADE80).copy(0.15f), RoundedCornerShape(10.dp)),
                                contentAlignment = Alignment.Center
                            ) {
                                Canvas(Modifier.size(20.dp)) {
                                    val path = Path().apply {
                                        moveTo(size.width * 0.15f, size.height * 0.5f)
                                        lineTo(size.width * 0.42f, size.height * 0.75f)
                                        lineTo(size.width * 0.85f, size.height * 0.25f)
                                    }
                                    drawPath(path, Color(0xFF4ADE80), style = Stroke(2.dp.toPx(), cap = StrokeCap.Round, join = StrokeJoin.Round))
                                }
                            }
                            Spacer(Modifier.width(12.dp))
                            Column {
                                Text(L("已发现服务端", "Server found"), color = Color(0xFF4ADE80), fontSize = 13.sp, fontWeight = FontWeight.Bold)
                                // 原来这里写死 "Signal strength: Excellent" —— 没有任何依据。
                                // 改成显示真实的接入地址；没地址时说明还在等。
                                Text(
                                    tetherAddress ?: L("等待服务端广播地址…", "Waiting for the server announcement…"),
                                    color = Color.White.copy(0.45f), fontSize = 11.sp
                                )
                            }
                        }
                    }

                    Spacer(Modifier.height(12.dp))

                    // Server info
                    Column(
                        modifier = Modifier.fillMaxWidth()
                            .background(Color.White.copy(0.04f), RoundedCornerShape(12.dp))
                            .border(1.dp, Color.White.copy(0.08f), RoundedCornerShape(12.dp))
                            .padding(14.dp)
                    ) {
                        Text(L("服务端信息", "SERVER INFO"), color = Color.White.copy(0.35f), fontSize = 10.sp, letterSpacing = 1.sp)
                        Spacer(Modifier.height(8.dp))
                        ConnInfoRow_C(L("主机名", "Hostname"), serverState.hostname)
                        Box(Modifier.fillMaxWidth().height(1.dp).background(Color.White.copy(0.05f)))
                        ConnInfoRow_C(L("IP 地址", "IP Address"), serverState.ip)
                        Box(Modifier.fillMaxWidth().height(1.dp).background(Color.White.copy(0.05f)))
                        ConnInfoRow_C(L("系统", "System"), serverState.system)
                    }

                    Spacer(Modifier.height(16.dp))

                    // 测速并推荐：按真实链路与平板能力生成整套配置
                    Box(
                        modifier = Modifier.fillMaxWidth()
                            .background(Color.White.copy(0.07f), RoundedCornerShape(12.dp))
                            .border(1.dp, Color.White.copy(0.12f), RoundedCornerShape(12.dp))
                            .clickable(enabled = measureStatus == null) { onTestAndRecommend() }
                            .padding(vertical = 12.dp),
                        contentAlignment = Alignment.Center
                    ) {
                        Text(
                            L("测速并推荐配置", "Test link & recommend"),
                            color = Color.White.copy(0.85f), fontSize = 13.sp,
                            fontWeight = FontWeight.SemiBold
                        )
                    }

                    Spacer(Modifier.height(10.dp))

                    // Start button
                    Box(
                        modifier = Modifier.fillMaxWidth()
                            .background(Brush.linearGradient(listOf(Color(0xFF6366F1), Color(0xFF8B5CF6))), RoundedCornerShape(14.dp))
                            .clickable { onStartExtending() }.padding(16.dp),
                        contentAlignment = Alignment.Center
                    ) {
                        Text(
                            (if (selectedMirror) L("开始镜像  →", "Start Mirroring  →")
                                          else L("开始扩展  →", "Start Extending  →")),
                            color = Color.White, fontSize = 16.sp, fontWeight = FontWeight.Bold
                        )
                    }
                    // 这行以前是假的：resolutions/refreshRates 是一组硬编码的
                    // remember 状态，跟设置毫无关系，所以永远显示 "1920×1080 · 60 Hz · Right"。
                    // 现在按**真实设置**拼：分辨率档位 + 帧率 + 扩展/镜像。
                    val resLabel = when (resolution) {
                        "auto" -> L("自动分辨率", "Auto resolution")
                        "fit" -> L("按屏幕比例适配", "Fit to screen aspect")
                        "native" -> L("平板原生分辨率", "Tablet native resolution")
                        else -> resolution.replace("x", "×")
                    }
                    Text(
                        resLabel + " · " + selectedFps.toString() + L(" 帧/秒 · ", " fps · ") +
                            (if (selectedMirror) L("镜像", "MIRROR") else L("扩展", "EXTEND")),
                        color = Color.White.copy(0.32f), fontSize = 11.sp,
                        modifier = Modifier.padding(top = 8.dp, bottom = 16.dp)
                    )
                }
                } else {
                    // ── Wi-Fi / SSH：直接填地址连接 ──────────────────────
                    val panelTitle = when (mode) {
                        "ssh" -> "SSH TUNNEL"
                        "tail" -> "VPN / MESH"
                        else -> "WI-FI / LAN"
                    }
                    val panelHint = buildString {
                        // 取当前填的主机部分，用于"地址族"一致性检查。
                        val filledHost = manualAddr.substringBeforeLast(':', manualAddr).trim()
                        when (mode) {
                            "ssh" -> {
                                append(L("在平板上用 SSH 把端口转发到本机（如 -L 15137:127.0.0.1:51137），这里填 127.0.0.1:15137。",
                                    "Forward the port over SSH from the tablet (e.g. -L 15137:127.0.0.1:51137), then enter 127.0.0.1:15137 here."))
                                val loopback = filledHost == "127.0.0.1" ||
                                    filledHost == "localhost" || filledHost == "::1"
                                if (filledHost.isNotEmpty() && !loopback) {
                                    append(L("\n\n⚠️ 现在填的是 $filledHost —— 这不是隧道地址，而是直连地址。", "\n\n⚠️ $filledHost is a direct address, not a tunnel address."))
                                    append(L("走它等于跳过 SSH 隧道。要用隧道请改成 127.0.0.1:<本地端口>。",
                                        "Using it bypasses the SSH tunnel. Use 127.0.0.1:<local port> instead."))
                                }
                            }
                            "tail" -> {
                                append(L("支持 EasyTier、Tailscale、ZeroTier、WireGuard 等任意虚拟局域网软件。填电脑在虚拟网里的 IP:51137（如 100.126.126.1:51137 或 10.126.126.1:51137），跨网络都能连。",
                                    "Works with EasyTier, Tailscale, ZeroTier, WireGuard, or any virtual LAN. Enter the PC's virtual IP:51137 (e.g. 100.126.126.1:51137 or 10.126.126.1:51137)."))
                            }
                            else -> {
                                append(L("电脑和本机在同一个局域网时，填电脑 NETWORK ACCESS 里显示的 IP，格式 IP:51137。记得在电脑端把本机网段加进白名单。",
                                    "On the same LAN, enter the IP shown under NETWORK ACCESS on the PC, as IP:51137."))
                                // 最容易踩的坑：Wi-Fi 模式里填了 Tailscale 地址 ——
                                // 界面写着 Wi-Fi，流量其实全走 Tailscale。实测用户
                                // 的 addr_wifi 就是这么被写成 100.89.x.x 的。
                                if (filledHost.isNotEmpty() && (isTailscaleAddress(filledHost) || com.tethrlink.isLocalVpnOverlayPeer(filledHost))) {
                                    append(L("\n\n⚠️ $filledHost 是虚拟组网 / VPN 地址。", "\n\n⚠️ $filledHost is a VPN / virtual-LAN address."))
                                    append(L("用它在 Wi-Fi 模式下同样能连，但实际走的是虚拟组网（EasyTier / Tailscale / ZeroTier 等），不是本地局域网：",
                                        "It connects in Wi-Fi mode too, but traffic goes over the overlay VPN, not the local LAN:"))
                                    append(L("建议切到 VPN 组网模式，或改填电脑的物理局域网 IP",
                                        "Switch to VPN mode or use the PC's physical LAN IP"))
                                    append(L("（如 192.168.x / 172.x）。",
                                        "(e.g. 192.168.x / 172.x)."))
                                }
                            }
                        }
                    }
                    // 地址校验：错误时红框 + 红字原因 + 禁用 Connect
                    val addrError = validateAddress(manualAddr, mode, english)
                    val canConnect = addrError == null
                    Column(
                        modifier = Modifier.fillMaxWidth()
                            .background(Color.White.copy(0.04f), RoundedCornerShape(14.dp))
                            .border(
                                1.dp,
                                if (canConnect) Color(0xFF6366F1).copy(0.28f)
                                else Color(0xFFEF4444).copy(0.65f),
                                RoundedCornerShape(14.dp)
                            )
                            .padding(16.dp)
                    ) {
                        Text(
                            panelTitle,
                            color = Color(0xFF8B5CF6).copy(0.8f),
                            fontSize = 12.sp, fontWeight = FontWeight.SemiBold, letterSpacing = 0.06.sp
                        )
                        Spacer(Modifier.height(8.dp))
                        Text(
                            panelHint,
                            color = Color.White.copy(0.45f), fontSize = 12.sp, lineHeight = 18.sp
                        )
                        Spacer(Modifier.height(12.dp))
                        OutlinedTextField(
                            value = manualAddr,
                            onValueChange = { manualAddr = it },
                            singleLine = true,
                            textStyle = androidx.compose.ui.text.TextStyle(
                                color = Color.White, fontSize = 13.sp,
                                fontFamily = FontFamily.Monospace
                            ),
                            isError = addrError != null,
                            colors = TextFieldDefaults.colors(
                                focusedContainerColor = Color.Black.copy(0.4f),
                                unfocusedContainerColor = Color.Black.copy(0.4f),
                                focusedIndicatorColor = if (addrError == null)
                                    Color(0xFF6366F1).copy(0.6f) else Color(0xFFEF4444),
                                unfocusedIndicatorColor = if (addrError == null)
                                    Color(0xFF6366F1).copy(0.25f) else Color(0xFFEF4444).copy(0.7f),
                                cursorColor = Color(0xFFA5B4FC),
                                errorContainerColor = Color.Black.copy(0.4f),
                                errorIndicatorColor = Color(0xFFEF4444)
                            ),
                            modifier = Modifier.fillMaxWidth()
                        )
                        if (addrError != null) {
                            Spacer(Modifier.height(6.dp))
                            Text(
                                "✕ $addrError",
                                color = Color(0xFFF87171), fontSize = 11.sp, lineHeight = 16.sp
                            )
                        }
                        Spacer(Modifier.height(12.dp))
                        // 无线 / 隧道模式下也提供同一个测速推荐入口
                        Box(
                            modifier = Modifier.fillMaxWidth()
                                .padding(bottom = 10.dp)
                                .background(Color.White.copy(0.07f), RoundedCornerShape(12.dp))
                                .border(1.dp, Color.White.copy(0.12f), RoundedCornerShape(12.dp))
                                .clickable(enabled = measureStatus == null) { onTestAndRecommend() }
                                .padding(vertical = 12.dp),
                            contentAlignment = Alignment.Center
                        ) {
                            Text(
                                measureStatus ?: L("测速并推荐配置", "Test link & recommend"),
                                color = if (measureStatus == null) Color.White.copy(0.85f)
                                        else Color(0xFFFBBF24),
                                fontSize = 13.sp, fontWeight = FontWeight.SemiBold
                            )
                        }

                        Box(
                            modifier = Modifier.fillMaxWidth()
                                .background(
                                    if (canConnect)
                                        Brush.linearGradient(listOf(Color(0xFF6366F1), Color(0xFF8B5CF6)))
                                    else
                                        Brush.linearGradient(listOf(
                                            Color(0xFF3F3F46), Color(0xFF3F3F46))),
                                    RoundedCornerShape(12.dp)
                                )
                                .clickable(enabled = canConnect) {
                                    val trimmed = manualAddr.trim()
                                    val idx = trimmed.lastIndexOf(':')
                                    val host = if (idx > 0) trimmed.substring(0, idx) else trimmed
                                    val port = if (idx > 0) trimmed.substring(idx + 1).toIntOrNull() ?: 51137
                                               else 51137
                                    onConnectManual(mode, host, port)
                                }
                                .padding(14.dp),
                            contentAlignment = Alignment.Center
                        ) {
                            Text(
                                if (canConnect) "Connect" else L("地址无效，无法连接", "Invalid address"),
                                color = if (canConnect) Color.White else Color.White.copy(0.45f),
                                fontSize = 15.sp, fontWeight = FontWeight.Bold
                            )
                        }
                        Spacer(Modifier.height(10.dp))
                        Text(
                            L("连接成功后地址会被记住，下次打开自动连。", "The address is remembered after a successful connection."),
                            color = Color.White.copy(0.25f), fontSize = 11.sp,
                            modifier = Modifier.fillMaxWidth(), textAlign = TextAlign.Center
                        )
                    }
                }
            }
        }
    }
}

// ── Step card ─────────────────────────────────────────────────────────────────

@Composable
private fun ConnStepCard_C(
    stepNumber: Int,
    title: String,
    subtitle: String,
    isActive: Boolean,
    isDone: Boolean,
    body: (@Composable ColumnScope.() -> Unit)? = null
) {
    val borderColor by animateColorAsState(
        targetValue = when {
            isDone -> Color(0xFF4ADE80).copy(0.35f)
            isActive -> Color(0xFF6366F1).copy(0.45f)
            else -> Color.White.copy(0.07f)
        },
        animationSpec = tween(600), label = "border$stepNumber"
    )
    val bgAlpha by animateFloatAsState(
        targetValue = if (isActive) 0.06f else 0.03f,
        animationSpec = tween(600), label = "bg$stepNumber"
    )
    val circleColor by animateColorAsState(
        targetValue = if (isDone) Color(0xFF4ADE80) else if (isActive) Color(0xFF6366F1) else Color(0xFF6366F1).copy(0.3f),
        animationSpec = tween(600), label = "circle$stepNumber"
    )
    val titleAlpha by animateFloatAsState(
        targetValue = if (isDone || isActive) 1f else 0.4f,
        animationSpec = tween(600), label = "title$stepNumber"
    )

    Column(
        modifier = Modifier.fillMaxWidth()
            .animateContentSize(spring(stiffness = Spring.StiffnessMediumLow))
            .background(Color.White.copy(bgAlpha), RoundedCornerShape(16.dp))
            .border(1.dp, borderColor, RoundedCornerShape(16.dp))
            .padding(16.dp)
    ) {
        // Header row
        Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
            Box(
                modifier = Modifier.size(32.dp)
                    .background(circleColor.copy(0.15f), CircleShape)
                    .border(1.5.dp, circleColor.copy(0.5f), CircleShape),
                contentAlignment = Alignment.Center
            ) {
                if (isDone) {
                    Canvas(Modifier.size(14.dp)) {
                        val path = Path().apply { moveTo(size.width * 0.1f, size.height * 0.5f); lineTo(size.width * 0.4f, size.height * 0.8f); lineTo(size.width * 0.9f, size.height * 0.2f) }
                        drawPath(path, Color(0xFF4ADE80), style = Stroke(2.dp.toPx(), cap = StrokeCap.Round, join = StrokeJoin.Round))
                    }
                } else { Text("$stepNumber", color = circleColor, fontSize = 13.sp, fontWeight = FontWeight.Bold) }
            }
            Spacer(Modifier.width(12.dp))
            Column(Modifier.weight(1f)) {
                Text(title, color = Color.White.copy(titleAlpha), fontSize = 15.sp, fontWeight = FontWeight.SemiBold)
                Text(subtitle, color = Color.White.copy(0.35f), fontSize = 12.sp)
            }
            if (isActive) Box(Modifier.size(8.dp).background(Color(0xFF6366F1), CircleShape))
            if (isDone) Box(
                Modifier.background(Color(0xFF4ADE80).copy(0.12f), RoundedCornerShape(6.dp))
                    .border(1.dp, Color(0xFF4ADE80).copy(0.3f), RoundedCornerShape(6.dp))
                    .padding(horizontal = 8.dp, vertical = 3.dp)
            ) { Text("✓", color = Color(0xFF4ADE80), fontSize = 11.sp, fontWeight = FontWeight.SemiBold) }
        }

        // Expandable body
        AnimatedVisibility(
            visible = isActive && body != null,
            enter = fadeIn(tween(400)) + expandVertically(tween(500, easing = FastOutSlowInEasing), expandFrom = Alignment.Top),
            exit = fadeOut(tween(300)) + shrinkVertically(tween(400, easing = FastOutSlowInEasing), shrinkTowards = Alignment.Top)
        ) {
            Column(Modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
                Box(Modifier.fillMaxWidth().padding(top = 14.dp).height(1.dp).background(Color.White.copy(0.07f)))
                body?.invoke(this)
            }
        }
    }
}

// ── Step connector ────────────────────────────────────────────────────────────

@Composable
private fun ConnStepConnector_C(reached: Boolean) {
    val color by animateColorAsState(
        targetValue = if (reached) Color(0xFF4ADE80).copy(0.4f) else Color(0xFF6366F1).copy(0.2f),
        animationSpec = tween(700), label = "conn"
    )
    Box(Modifier.padding(start = 31.dp).width(2.dp).height(20.dp).background(color, RoundedCornerShape(1.dp)))
}

// ── Server info row ───────────────────────────────────────────────────────────

@Composable
private fun ConnInfoRow_C(label: String, value: String) {
    Row(Modifier.fillMaxWidth().padding(vertical = 8.dp), horizontalArrangement = Arrangement.SpaceBetween, verticalAlignment = Alignment.CenterVertically) {
        Text(label, color = Color.White.copy(0.4f), fontSize = 12.sp)
        Text(value, color = Color.White.copy(0.8f), fontSize = 12.sp, fontWeight = FontWeight.Medium)
    }
}

// ── Previews ─────────────────────────────────────────────────────────────────

@Preview(showBackground = true, backgroundColor = 0xFF070714)
@Composable fun PreviewConnC_NoUSB() = ConnectionScreen_OptionC(
    ConnectionState.NoUsb, tetherAddress = null, hasRememberedServer = false,
    logLines = emptyList(), onEnableTether = {}, onStartExtending = {}, onConnectToLastKnown = {}
)

@Preview(showBackground = true, backgroundColor = 0xFF070714)
@Composable fun PreviewConnC_TetherOff() = ConnectionScreen_OptionC(
    ConnectionState.TetherOff, tetherAddress = null, hasRememberedServer = false,
    logLines = emptyList(), onEnableTether = {}, onStartExtending = {}, onConnectToLastKnown = {}
)

@Preview(showBackground = true, backgroundColor = 0xFF070714)
@Composable fun PreviewConnC_Scanning() = ConnectionScreen_OptionC(
    ConnectionState.Scanning, tetherAddress = "10.125.32.147", hasRememberedServer = true,
    logLines = listOf("USB tethering active...", "Listening on UDP port 8765...", "Waiting for TethrLink broadcast..."),
    onEnableTether = {}, onStartExtending = {}, onConnectToLastKnown = {}
)

@Preview(showBackground = true, backgroundColor = 0xFF070714)
@Composable fun PreviewConnC_ServerFound() = ConnectionScreen_OptionC(
    ConnectionState.ServerFound("prince-desktop", "192.168.42.129", "Linux x86_64"),
    tetherAddress = "10.125.32.147", hasRememberedServer = true,
    logLines = listOf("Server found: prince-desktop (192.168.42.129)"),
    onEnableTether = {}, onStartExtending = {}, onConnectToLastKnown = {}
)


/**
 * 地址合法性校验。返回 null 表示可以连接，否则返回给用户看的原因。
 *
 * 之前这里只做 `host.isNotEmpty()`，于是输入 "abc"、"1.2.3"、"1.2.3.4:99999"
 * 全都直接发起连接：失败后弹出的是 ConnectException 之类的底层错误，
 * 用户根本看不出"是我填错了"还是"电脑没开"。校验放在输入框旁边才是对的。
 */
internal fun validateAddress(raw: String, mode: String, english: Boolean = false): String? {
    // 校验提示也要跟随语言，否则英文界面里会蹦出中文错误
    fun m(zh: String, en: String) = if (english) en else zh
    val s = raw.trim()
    if (s.isEmpty()) {
        return if (mode == "ssh") m("请填写隧道地址，例如 127.0.0.1:15137", "Enter the tunnel address, e.g. 127.0.0.1:15137")
               else m("请填写电脑地址，例如 192.168.1.10:51137", "Enter the PC address, e.g. 192.168.1.10:51137")
    }
    if (s.contains(' ')) return m("地址里不能有空格", "No spaces allowed")
    val idx = s.lastIndexOf(':')
    val host = if (idx > 0) s.substring(0, idx) else s
    val portStr = if (idx > 0) s.substring(idx + 1) else null
    if (host.isBlank()) return m("缺少主机部分（冒号前面）", "Missing host before the colon")
    if (host.startsWith(":") || host.startsWith(".")) return m("主机名格式不正确", "Invalid hostname")
    if (portStr != null) {
        if (portStr.isBlank()) return m("冒号后面缺少端口", "Missing port after the colon")
        val p = portStr.toIntOrNull() ?: return m("端口必须是数字", "Port must be a number")
        if (p !in 1..65535) return m("端口必须在 1~65535 之间", "Port must be 1~65535")
    }
    // 形如 "1.2.3" / "192.168.1.a" —— 看着像 IP 但不是
    val looksLikeIp = host.all { it.isDigit() || it == '.' }
    if (looksLikeIp) {
        val parts = host.split('.')
        if (parts.size != 4) return m("IP 需要四段，例如 192.168.1.10", "IP needs four parts, e.g. 192.168.1.10")
        if (parts.any { it.isEmpty() || (it.toIntOrNull() ?: -1) !in 0..255 }) {
            return m("IP 每段必须在 0~255 之间", "Each IP part must be 0~255")
        }
    }
    return null
}

/**
 * 是否属于 Tailscale 的 CGNAT 网段 100.64.0.0/10（即 100.64.x.x ~ 100.127.x.x）。
 *
 * 用来发现m("模式与地址不匹配", "Address does not match the mode")：Wi-Fi 模式填了 100.x、或 TAIL 模式填了 192.168.x。
 * 这两种情况都能连上，但走的链路完全不同 —— 用户看到的标签会和实际不符。
 */
internal fun isTailscaleAddress(host: String): Boolean {
    val parts = host.trim().split('.')
    if (parts.size != 4) return false
    val a = parts[0].toIntOrNull() ?: return false
    val b = parts[1].toIntOrNull() ?: return false
    return a == 100 && b in 64..127
}
