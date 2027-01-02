package com.tethrlink.ui

import com.tethrlink.BuildConfig
import com.tethrlink.input.DeviceRegistry
import com.tethrlink.input.ParsedPairingQr
import com.tethrlink.input.RegisteredDevice

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * 连接页 —— 按 Apple iOS / iPadOS HIG 重做 + 多设备屏幕墙注册表：
 *
 *   · 宽屏（平板横屏）采用 iPadOS Split View 侧栏（216dp）+ 0.5dp 分割线 + 右侧大标题滚动区；
 *   · 概览页首屏直接展示「状态卡」+「已注册设备表（屏幕墙）」，切换不同电脑一键直连；
 *   · 二维码扫描配对后自动弹登记弹窗并写入加密注册表，配对页同样以表格展示全部已绑定密钥。
 */
@Composable
fun ConnectionScreen_Teth(
    state: ConnectionState,
    tetherAddress: String?,
    hasRememberedServer: Boolean,
    logLines: List<String>,
    discoveredAddress: String? = null,
    onEnableTether: () -> Unit,
    onStartExtending: () -> Unit,
    onTestDevice: (RegisteredDevice) -> Unit = {},
    measureStatus: String? = null,
    onConnectToLastKnown: () -> Unit,
    onConnectManual: (String, String, Int) -> Unit = { _, _, _ -> },
    initialAddrs: Map<String, String> = emptyMap(),
    initialMode: String = "usb",
    onModeChange: (String) -> Unit = {},
    selectedFps: Int = 120,
    onFpsChange: (Int) -> Unit = {},
    selectedMirror: Boolean = false,
    onMirrorChange: (Boolean) -> Unit = {},
    selectedScale: String = "fit",
    onScaleChange: (String) -> Unit = {},
    selectedCodec: Int = 0,
    onCodecChange: (Int) -> Unit = {},
    selectedEnc: Int = 0,
    onEncChange: (Int) -> Unit = {},
    selectedTransport: Int = 0,
    onTransportChange: (Int) -> Unit = {},
    paired: Boolean = false,
    onScanPair: () -> Unit = {},
    autoConnect: Boolean = false,
    onAutoConnectChange: (Boolean) -> Unit = {},
    autoReconnect: Boolean = false,
    onAutoReconnectChange: (Boolean) -> Unit = {},
    selectedBitrate: Int = 0,
    onBitrateChange: (Int) -> Unit = {},
    selectedAdapt: Boolean = true,
    onAdaptChange: (Boolean) -> Unit = {},
    selectedAdaptFloor: Int = 4000,
    onAdaptFloorChange: (Int) -> Unit = {},
    smoothMode: Boolean = false,
    onSmoothModeChange: (Boolean) -> Unit = {},
    touchMode: String = "both",
    onTouchModeChange: (String) -> Unit = {},
    singleFingerSens: Float = 1.0f,
    onSingleFingerSensChange: (Float) -> Unit = {},
    twoFingerSens: Float = 1.0f,
    onTwoFingerSensChange: (Float) -> Unit = {},
    english: Boolean = false,
    onEnglishChange: (Boolean) -> Unit = {},
    resolution: String = "auto",
    nativeResolution: String = "",
    onResolutionChange: (String) -> Unit = {},
    keepScreenOn: Boolean = true,
    onKeepScreenOnChange: (Boolean) -> Unit = {},
    autoPrivacy: Boolean = false,
    onAutoPrivacyChange: (Boolean) -> Unit = {},
    allowControl: Boolean = true,
    onAllowControlChange: (Boolean) -> Unit = {},
    fpsPillAutoFade: Boolean = true,
    onFpsPillAutoFadeChange: (Boolean) -> Unit = {},
    lastConnectFailed: Boolean = false,
    lastErrorMessage: String? = null,
    // ── 多设备屏幕墙注册表 ───────────────────────────────────────────────
    registeredDevices: List<RegisteredDevice> = emptyList(),
    activeDeviceId: String? = null,
    onSelectDevice: (RegisteredDevice, Boolean) -> Unit = { _, _ -> },
    onSaveDevice: (RegisteredDevice, Boolean) -> Unit = { _, _ -> },
    onDeleteDevice: (RegisteredDevice) -> Unit = {},
    pendingQrPair: ParsedPairingQr? = null,
    onDismissPendingQr: () -> Unit = {},
    onScanForDevice: (RegisteredDevice?) -> Unit = { onScanPair() },
) {
    fun L(zh: String, en: String) = if (english) en else zh

    val tabs = listOf(
        L("概览", "Overview"),
        L("画面与输入", "Display & Input"),
        L("配对与诊断", "Pairing & Diag"),
    )
    var tab by remember { mutableStateOf(0) }
    var addressDialogFor by remember { mutableStateOf<String?>(null) }
    var editingDevice by remember { mutableStateOf<RegisteredDevice?>(null) }
    var creatingNewDevice by remember { mutableStateOf(false) }

    var mode by remember(initialMode) { mutableStateOf(initialMode) }
    var addrs by remember(initialAddrs) { mutableStateOf(initialAddrs) }

    val effectiveHost = when (mode) {
        "usb" -> null
        "tail" -> addrs["tail"]
        else -> discoveredAddress?.substringBefore(':') ?: addrs[mode]
    }?.substringBefore(':')?.trim().orEmpty()
    val tailscaleAddr = effectiveHost.isNotEmpty() &&
        (isTailscaleAddress(effectiveHost) || com.tethrlink.isLocalVpnOverlayPeer(effectiveHost))

    fun modeTag(m: String): String = when (m) {
        "tail" -> "VPN 组网"
        "wifi" -> "Wi-Fi"
        "ssh" -> "SSH"
        else -> "USB"
    }

    val body: @Composable () -> Unit = {
        when (tab) {
            // ══ 概览 ═══════════════════════════════════════════════════════
            0 -> {
                StatusCard(
                    state = state, english = english, mode = mode,
                    hasRememberedServer = hasRememberedServer,
                    lastConnectFailed = lastConnectFailed,
                    lastErrorMessage = lastErrorMessage,
                    activeDevice = registeredDevices.firstOrNull { it.id == activeDeviceId },
                    onEnableTether = onEnableTether, onStart = onStartExtending,
                    onConnectLast = onConnectToLastKnown,
                )
                Spacer(Modifier.height(TethSpace.section))

                // ── 已注册设备表（屏幕墙快速切换）────────────────────────────
                TethGroup(
                    title = L("已注册设备（屏幕墙）", "Registered Devices"),
                    subtitle = measureStatus ?: L(
                        "每台电脑独立记住地址、接入方式与配对密钥；发现/扫描到的电脑会自动登记到这里，点「测速」对单台设备测链路并推荐配置。",
                        "Each PC keeps its own address, transport, and pairing key. Discovered PCs are registered here automatically; tap Test on a device to measure its link.",
                    ),
                    headerAction = {
                        Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                            TethButton(
                                text = L("扫码登记", "Scan QR"),
                                primary = false,
                                compact = true,
                                onClick = { onScanForDevice(null) },
                            )
                            TethButton(
                                text = L("+ 添加", "+ Add"),
                                primary = true,
                                compact = true,
                                onClick = { creatingNewDevice = true },
                            )
                        }
                    },
                ) {
                    if (registeredDevices.isEmpty()) {
                        Column(
                            Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 16.dp, vertical = 18.dp),
                        ) {
                            Text(
                                L("还没有登记电脑", "No devices registered yet"),
                                color = TethColor.textPrimary,
                                fontSize = 15.sp,
                                fontWeight = FontWeight.Medium,
                            )
                            Spacer(Modifier.height(4.dp))
                            Text(
                                L(
                                    "扫描电脑「配对」页二维码即可自动登记密钥和地址，或点右上角「+ 添加」手动登记。",
                                    "Scan the PC's pairing QR to register automatically, or tap + Add.",
                                ),
                                color = TethColor.textSecond,
                                fontSize = 13.sp,
                                lineHeight = 18.sp,
                            )
                        }
                    } else {
                        registeredDevices.forEachIndexed { idx, dev ->
                            if (idx > 0) TethDivider()
                            val isActive = dev.id == activeDeviceId
                            val addrText = if (dev.mode == "usb") {
                                L("USB 自动发现", "USB auto-discovery")
                            } else {
                                dev.displayAddress().ifBlank { L("未填地址", "No address") }
                            }
                            Row(
                                Modifier
                                    .fillMaxWidth()
                                    .clickableNoRipple {
                                        mode = dev.mode
                                        if (dev.host.isNotBlank()) {
                                            addrs = addrs + (dev.mode to dev.displayAddress())
                                        }
                                        onSelectDevice(dev, true)
                                    }
                                    .padding(horizontal = 16.dp, vertical = 12.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Column(Modifier.weight(1f)) {
                                    Row(
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    ) {
                                        Text(
                                            dev.name,
                                            color = TethColor.textPrimary,
                                            fontSize = 15.sp,
                                            fontWeight = FontWeight.SemiBold,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        if (isActive) {
                                            TethChip(L("当前", "Active"), Tone.Accent)
                                        }
                                        if (dev.psk.isNotBlank()) {
                                            TethChip(L("已绑密钥", "Paired"), Tone.Ok)
                                        } else {
                                            TethChip(L("无密钥", "No key"), Tone.Warn)
                                        }
                                    }
                                    Spacer(Modifier.height(3.dp))
                                    Text(
                                        "${modeTag(dev.mode)} · $addrText" +
                                            if (dev.psk.isNotBlank()) " · ${dev.pskFingerprint()}" else "",
                                        color = TethColor.textSecond,
                                        fontSize = 12.sp,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                Spacer(Modifier.width(10.dp))
                                TethButton(
                                    text = L("编辑", "Edit"),
                                    primary = false,
                                    compact = true,
                                    onClick = { editingDevice = dev },
                                )
                                Spacer(Modifier.width(6.dp))
                                TethButton(
                                    text = L("测速", "Test"),
                                    primary = false,
                                    compact = true,
                                    onClick = { onTestDevice(dev) },
                                )
                                Spacer(Modifier.width(6.dp))
                                TethButton(
                                    text = L("连接", "Connect"),
                                    primary = true,
                                    compact = true,
                                    onClick = {
                                        mode = dev.mode
                                        if (dev.host.isNotBlank()) {
                                            addrs = addrs + (dev.mode to dev.displayAddress())
                                        }
                                        onSelectDevice(dev, true)
                                    },
                                )
                            }
                        }
                    }
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(L("临时连接", "Quick Connection")) {
                    val editable = mode != "usb"
                    val manual = addrs[mode]?.takeIf { it.isNotBlank() }
                    val auto = discoveredAddress
                    val addr = when (mode) {
                        "usb" -> tetherAddress ?: "—"
                        "wifi" -> auto ?: manual ?: L("自动发现中…", "Scanning…")
                        else -> manual ?: L("未设置", "Not set")
                    }
                    val hint = when (mode) {
                        "usb" -> L("USB 共享自动发现，无需填写",
                                   "Auto-discovered over USB tethering")
                        "wifi" -> when {
                            auto != null -> L(
                                "已自动发现，已配对设备会直接连接",
                                "Found automatically — paired devices connect on their own")
                            manual != null -> L(
                                "使用手填地址（自动发现没成功时的保底）",
                                "Using the manual address (fallback when auto-discovery fails)")
                            else -> L(
                                "同一 Wi-Fi 下自动搜索；搜不到可点这里手填",
                                "Searching this Wi-Fi — tap to enter an address manually")
                        }
                        "tail" -> L("虚拟组网 IP（EasyTier / Tailscale / ZeroTier / WireGuard），如 100.126.126.1:51137",
                                    "VPN / mesh IP (EasyTier, Tailscale, ZeroTier, WireGuard)")
                        "ssh" -> L("先用 adb forward 或 SSH 把本机端口转到电脑 51137，如 127.0.0.1:15137",
                                   "Forward a local port to PC 51137 via adb/SSH, e.g. 127.0.0.1:15137")
                        else -> L("格式 192.168.1.10:51137", "e.g. 192.168.1.10:51137")
                    }
                    TethRow(
                        title = L("电脑地址", "Server address"),
                        subtitle = hint,
                        onClick = { if (editable) addressDialogFor = mode },
                        trailing = {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Text(
                                    addr,
                                    color = TethColor.textSecond,
                                    fontSize = 14.sp,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.widthIn(max = 210.dp),
                                )
                                if (editable) {
                                    Spacer(Modifier.width(6.dp))
                                    Text("›", color = TethColor.textThird, fontSize = 18.sp)
                                }
                            }
                        },
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("接入方式", "Transport"),
                        subtitle = L("决定平板通过哪条路找到电脑。",
                                     "How the tablet reaches the PC."),
                        value = mode,
                        options = listOf(
                            "usb" to L("USB · 最稳", "USB · most stable"),
                            "wifi" to L("Wi-Fi · 需同网段", "Wi-Fi · same subnet"),
                            "ssh" to L("SSH · 端口转发", "SSH · port forward"),
                            "tail" to L("VPN 组网 · 跨网络", "VPN / Mesh · anywhere"),
                        ),
                        onSelect = { m -> mode = m; onModeChange(m) },
                    )
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(L("行为", "Behaviour")) {
                    TethRow(
                        title = L("串流时常亮", "Keep screen on"),
                        subtitle = L("关闭后由系统息屏策略接管。",
                                     "Off = system sleep policy applies."),
                        trailing = { TethSwitch(keepScreenOn, onKeepScreenOnChange) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("自动连接", "Auto connect"),
                        subtitle = L("打开后启动即连上次的电脑。",
                                     "Connect to the last server on launch."),
                        trailing = { TethSwitch(autoConnect, onAutoConnectChange) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("断线自动重连", "Auto reconnect"),
                        subtitle = L(
                            "关掉后断线就停住等你手动点，不会反复撞一个连不上的地址。",
                            "Off = stay disconnected instead of retrying forever.",
                        ),
                        trailing = { TethSwitch(autoReconnect, onAutoReconnectChange) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("连接后自动开启隐私屏", "Auto privacy screen on connect"),
                        subtitle = L(
                            "进入投屏后立即请求熄灭电脑屏幕（投屏与声音继续），退出自动恢复。",
                            "Automatically blank the PC screen on connect (stream & audio continue).",
                        ),
                        trailing = { TethSwitch(autoPrivacy, onAutoPrivacyChange) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("允许控制远端输入", "Allow remote input control"),
                        subtitle = L(
                            "关闭后进入仅观看模式，不向电脑发送触控、鼠标、键盘或电源指令（投屏中可随时切换）。",
                            "Off = view-only mode; blocks touch, mouse, keyboard, and power actions (live toggleable).",
                        ),
                        trailing = { TethSwitch(allowControl, onAllowControlChange) },
                    )
                }
            }

            // ══ 画面与输入 ═════════════════════════════════════════════════
            1 -> {
                TethGroup(
                    L("画面参数", "Video"),
                    subtitle = L(
                        "改完在下次连接生效；帧率上限受服务端与面板双重限制。",
                        "Applied on next connection; fps is capped by server and panel.",
                    ),
                ) {
                    TethSelectRow(
                        title = L("帧率", "Frame rate"),
                        subtitle = L("部分厂商会限制面板刷新率，实际可能低于所选值。",
                                     "Some OEMs cap the panel refresh rate."),
                        value = selectedFps,
                        options = listOf(30, 60, 90, 120, 144).map { it to "$it fps" },
                        onSelect = onFpsChange,
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("分辨率", "Resolution"),
                        subtitle = if (nativeResolution.isNotBlank())
                            L("设备原生 $nativeResolution", "Panel native $nativeResolution") else null,
                        value = resolution,
                        options = listOf(
                            "auto" to L("自动 · 铺满", "Auto · fills"),
                            "native" to L("跟随屏幕", "Panel native"),
                            "pc" to L("按电脑比例 · 留边", "PC aspect · bars"),
                            "h720" to L("720 高", "720 tall"),
                            "h1080" to L("1080 高", "1080 tall"),
                            "h1440" to L("1440 高", "1440 tall"),
                        ),
                        onSelect = onResolutionChange,
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("接入方式", "Transport"),
                        subtitle = L("决定平板通过哪条路找到电脑。",
                                     "How the tablet reaches the PC."),
                        value = mode,
                        options = listOf(
                            "usb" to L("USB · 最稳", "USB · most stable"),
                            "wifi" to L("Wi-Fi · 需同网段", "Wi-Fi · same subnet"),
                            "ssh" to L("SSH · 端口转发", "SSH · port forward"),
                            "tail" to L("VPN 组网 · 跨网络", "VPN / Mesh · anywhere"),
                        ),
                        onSelect = { m -> mode = m; onModeChange(m) },
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("显示模式", "Display mode"),
                        subtitle = L("扩展：电脑多一块屏；镜像：复制当前桌面。",
                                     "Extend adds a screen; Mirror duplicates the desktop."),
                        value = selectedMirror,
                        options = listOf(false to L("扩展", "Extend"),
                                         true to L("镜像", "Mirror")),
                        onSelect = onMirrorChange,
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("缩放方式", "Scaling"),
                        subtitle = L("等比留边不变形；拉伸铺满会变形；裁切铺满无黑边。",
                                     "Fit keeps aspect; Fill stretches; Crop fills without bars."),
                        value = selectedScale,
                        options = listOf(
                            "fit" to L("等比留边", "Fit"),
                            "fill" to L("拉伸铺满", "Fill"),
                            "crop" to L("裁切铺满", "Crop"),
                        ),
                        onSelect = onScaleChange,
                    )
                    if (!selectedMirror) {
                        TethDivider()
                        TethExplainRow(
                            title = L("扩展模式为何没有黑边", "Why no bars in Extend"),
                            chip = L("正常", "Normal"),
                            body = L(
                                "虚拟屏按平板比例创建，与画面完全同比例，" +
                                    "等比留边会直接铺满 —— 这是正常的。想看黑边请切到镜像。",
                                "The virtual display is created at the panel's aspect " +
                                    "ratio, so Fit fills the screen. Switch to Mirror for bars.",
                            ),
                        )
                    }
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(L("编码与链路", "Codec & Link")) {
                    TethSelectRow(
                        title = L("画面传输", "Transport"),
                        subtitle = when (selectedTransport) {
                            1 -> L("强制 TCP。重传和排序交给内核，丢包时会有停顿。",
                                   "TCP only. Kernel handles retransmit; stalls on loss.")
                            2 -> L("只走 UDP，打不通就直接报错，不会退回 TCP。",
                                   "UDP only, errors out instead of falling back to TCP.")
                            else -> L("视频默认走 UDP：丢包只影响一帧，不会堵住后面的画面；UDP 打不通时才用 TCP。",
                                      "Video uses UDP by default: a lost packet costs one frame, not a stall.")
                        },
                        value = selectedTransport,
                        options = listOf(0 to L("UDP 优先", "UDP first"),
                                         1 to L("仅 TCP", "TCP only"),
                                         2 to L("仅 UDP", "UDP only")),
                        onSelect = onTransportChange,
                    )
                    TethDivider()
                    TethExplainRow(
                        title = L("P2P（UDP 直连）触发条件", "P2P / UDP trigger conditions"),
                        chip = L("说明", "Info"),
                        body = L(
                            "同时满足才会尝试 P2P：① 电脑端启用 UDP 通道，并在握手后返回 UDP 坐标；" +
                                "② 本端传输没有选「仅 TCP」。\n" +
                                "尝试顺序：同网段直连 → 公网 STUN 地址打洞 → 握手地址（虚拟组网/兜底）打洞；" +
                                "跨网段总预算约 2.6 秒，并给兜底地址预留 0.7 秒。\n" +
                                "只有双向打洞确认成功，视频才走 UDP；失败或超时会自动回落 TCP（选「仅 UDP」则直接报错）。" +
                                "运行中 UDP 中断时，服务端会通知回退，客户端自动切回 TCP 不断流。",
                            "P2P is attempted only when: ① the PC has UDP enabled and returns a UDP " +
                                "coordinate after the handshake; ② the transport is not set to TCP only.\n" +
                                "Candidate order: same-subnet direct → public STUN hole punch → " +
                                "handshake address (overlay/fallback); the WAN budget is ~2.6s with 0.7s " +
                                "reserved for the fallback address.\n" +
                                "Video uses UDP only after the punch is confirmed both ways; otherwise it " +
                                "falls back to TCP (UDP-only mode reports an error). If UDP drops mid-session " +
                                "the server signals a fallback and the client switches to TCP without stalling.",
                        ),
                    )
                    if (tailscaleAddr) {
                        TethDivider()
                        TethExplainRow(
                            title = L("虚拟组网链路说明", "VPN / Mesh link"),
                            chip = L("通用组网", "Any overlay"),
                            body = L(
                                "支持 EasyTier、Tailscale、ZeroTier、WireGuard 等任意虚拟局域网软件。" +
                                    "两端通过虚拟网互通后默认走低延迟 UDP（RUDP+FEC），若中继不支持 UDP 会自动回落 TCP。",
                                "Works with EasyTier, Tailscale, ZeroTier, WireGuard, or any virtual LAN. " +
                                    "Uses low-latency UDP (RUDP+FEC) by default and falls back to TCP if needed.",
                            ),
                        )
                    }
                    TethDivider()
                    TethSelectRow(
                        title = L("延迟模式", "Latency mode"),
                        subtitle = L("低延迟：帧到即上屏；平滑：压 2 帧摊平抖动，约 +33ms。",
                                     "Low latency: immediate; Smooth: buffer 2 frames (+33ms)."),
                        value = smoothMode,
                        options = listOf(false to L("低延迟", "Low latency"),
                                         true to L("平滑", "Smooth")),
                        onSelect = onSmoothModeChange,
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("加密算法", "Encryption"),
                        subtitle = L("AES-128-GCM：单次遍历的 AEAD，速度最快；CTR+HMAC：兼容旧算法。",
                                     "AES-128-GCM: single-pass AEAD, fastest; CTR+HMAC: fallback."),
                        value = selectedEnc,
                        options = listOf(0 to "AES-128-GCM", 1 to "CTR+HMAC"),
                        onSelect = onEncChange,
                    )
                    TethDivider()
                    TethSelectRow(
                        title = L("编码", "Codec"),
                        subtitle = L("自动在 H.264/H.265 之间择优；H.265 公网更省码率。",
                                     "Auto picks H.264/H.265; H.265 saves bitrate over WAN."),
                        value = selectedCodec,
                        options = listOf(0 to L("自动", "Auto"), 1 to "H.264",
                                         3 to "H.265", 4 to "AV1", 2 to "JPEG"),
                        onSelect = onCodecChange,
                    )
                    TethDivider()
                    TethRow(
                        title = L("自适应网络", "Adaptive network"),
                        subtitle = if (selectedAdapt)
                            L("链路一拥塞就自动降码率（优先保延迟不卡），降到底线为止。",
                              "Lowers bitrate on congestion to keep latency low.")
                        else
                            L("固定码率，不随链路变化；拥塞时会出现排队延迟。",
                              "Fixed bitrate; congestion shows up as queueing delay."),
                        trailing = { TethSwitch(selectedAdapt, onAdaptChange) },
                    )
                    TethDivider()
                    if (selectedAdapt) {
                        TethSelectRow(
                            title = L("最低码率（底线）", "Bitrate floor"),
                            subtitle = L("降到这里就停，不再往下掉画质。",
                                         "Stop degrading at this bitrate."),
                            value = selectedAdaptFloor,
                            options = listOf(
                                1500 to "1.5 Mbps",
                                3000 to "3 Mbps",
                                4000 to "4 Mbps",
                                6000 to "6 Mbps",
                                8000 to "8 Mbps",
                            ),
                            onSelect = onAdaptFloorChange,
                        )
                    } else {
                        TethSelectRow(
                            title = L("码率", "Bitrate"),
                            subtitle = L("0 = 由链路测速决定。", "0 = decided by the speed test."),
                            value = selectedBitrate,
                            options = listOf(
                                0 to L("自动", "Auto"),
                                8000 to "8 Mbps",
                                12000 to "12 Mbps",
                                16000 to "16 Mbps",
                                24000 to "24 Mbps",
                            ),
                            onSelect = onBitrateChange,
                        )
                    }
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(
                    L("输入", "Input"),
                    subtitle = L(
                        "输入是否可用由服务端的「输入」开关决定；这里选鼠标与触屏通路。",
                        "Server-side toggle enables input; choose active mouse and touch channels.",
                    ),
                ) {
                    TethSelectRow(
                        title = L("输入模式", "Input mode"),
                        subtitle = L("轻点左键、长按右键、单指滑原生跟手、双指平滑滚动带惯性、双指外扩放大画布。",
                                     "Tap = left click, long press = right click, 1-finger native swipe, 2-finger smooth inertial scroll, pinch to magnify."),
                        value = touchMode,
                        options = listOf(
                            "both" to L("鼠标 + 触碰（默认）", "Mouse + Touch"),
                            "mouse" to L("仅鼠标 · 禁用触屏", "Mouse only"),
                            "touch" to L("仅触碰 · 禁用鼠标", "Touch only"),
                        ),
                        onSelect = onTouchModeChange,
                    )
                    TethDivider()
                    TethSliderRow(
                        title = L("单指上滑灵敏度", "Single-finger swipe sensitivity"),
                        subtitle = L("调节单指滑动与滚屏速度；默认 1.0x 与手指 1:1 同步。",
                                     "Adjust single-finger swipe speed; default 1.0x tracks 1:1."),
                        value = singleFingerSens,
                        defaultValue = 1.0f,
                        defaultLabel = L("默认", "Default"),
                        resetLabel = L("重置", "Reset"),
                        onValueChange = onSingleFingerSensChange,
                    )
                    TethDivider()
                    TethSliderRow(
                        title = L("双指上移灵敏度", "Two-finger scroll sensitivity"),
                        subtitle = L("调节双指平滑滚动与甩动惯性倍率；默认 1.0x。",
                                     "Adjust two-finger smooth scroll & fling gain; default 1.0x."),
                        value = twoFingerSens,
                        defaultValue = 1.0f,
                        defaultLabel = L("默认", "Default"),
                        resetLabel = L("重置", "Reset"),
                        onValueChange = onTwoFingerSensChange,
                    )
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(
                    L("投屏叠加层", "Streaming Overlays"),
                    subtitle = L("投屏画面上常驻显示的元素。", "Elements drawn on top of the stream."),
                ) {
                    TethRow(
                        title = L("帧率胶囊自动淡化", "Fade the FPS pill"),
                        subtitle = if (fpsPillAutoFade)
                            L("静置 3.5 秒后半透明，触碰画面或点击即恢复。",
                              "Fades after 3.5s idle; touch or tap to restore.")
                        else
                            L("始终不透明，方便随时看实时帧率。",
                              "Always opaque for easy reading."),
                        trailing = { TethSwitch(fpsPillAutoFade, onFpsPillAutoFadeChange) },
                    )
                }
            }

            // ══ 配对与诊断 ═════════════════════════════════════════════════
            else -> {
                TethGroup(
                    L("二维码绑定表", "QR Pairing Registry"),
                    subtitle = L(
                        "每次扫码都会将电脑密钥与地址登记到下表（Android Keystore 硬件加密存储），换设备无需重扫。",
                        "Each QR scan registers the host and key in this Keystore-encrypted table.",
                    ),
                    headerAction = {
                        TethButton(
                            text = L("扫码新增设备", "Scan New QR"),
                            primary = true,
                            compact = true,
                            onClick = { onScanForDevice(null) },
                        )
                    },
                ) {
                    TethRow(
                        title = L("当前活跃配对状态", "Active pairing status"),
                        subtitle = if (paired) {
                            L("已加载密钥，连接时自动校验身份", "Key loaded; identity verified on connect")
                        } else {
                            L("尚未绑定密钥，请扫码登记电脑", "No key bound yet; scan a PC QR code")
                        },
                        trailing = {
                            TethChip(
                                if (paired) L("已配对", "Paired") else L("未配对", "Unpaired"),
                                if (paired) Tone.Ok else Tone.Warn,
                            )
                        },
                    )
                    if (registeredDevices.isNotEmpty()) {
                        TethDivider()
                        // 表头行
                        Row(
                            Modifier
                                .fillMaxWidth()
                                .background(TethColor.surfaceAlt)
                                .padding(horizontal = 16.dp, vertical = 8.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                L("设备 / 地址", "Device / Address"),
                                color = TethColor.textThird,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                                modifier = Modifier.weight(1.4f),
                            )
                            Text(
                                L("密钥指纹", "Key Fingerprint"),
                                color = TethColor.textThird,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                                modifier = Modifier.weight(0.9f),
                            )
                            Text(
                                L("操作", "Action"),
                                color = TethColor.textThird,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                        registeredDevices.forEach { dev ->
                            TethDivider()
                            Row(
                                Modifier
                                    .fillMaxWidth()
                                    .padding(horizontal = 16.dp, vertical = 11.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Column(Modifier.weight(1.4f)) {
                                    Text(
                                        dev.name,
                                        color = TethColor.textPrimary,
                                        fontSize = 14.sp,
                                        fontWeight = FontWeight.Medium,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                    Text(
                                        "${modeTag(dev.mode)} · ${dev.displayAddress().ifBlank { "USB" }}",
                                        color = TethColor.textSecond,
                                        fontSize = 11.sp,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                Text(
                                    dev.pskFingerprint().ifBlank { L("未绑定", "Unbound") },
                                    color = if (dev.psk.isNotBlank()) TethColor.textPrimary else TethColor.warn,
                                    fontSize = 12.sp,
                                    fontFamily = FontFamily.Monospace,
                                    modifier = Modifier.weight(0.9f),
                                )
                                TethButton(
                                    text = L("重扫", "Re-scan"),
                                    primary = false,
                                    compact = true,
                                    onClick = { onScanForDevice(dev) },
                                )
                            }
                        }
                    }
                }
                Spacer(Modifier.height(TethSpace.section))

                TethGroup(
                    L("运行日志", "Log"),
                    subtitle = L("${logLines.size} 条记录",
                                 if (logLines.size == 1) "1 line" else "${logLines.size} lines"),
                ) {
                    Column(
                        Modifier
                            .fillMaxWidth()
                            .height(220.dp)
                            .background(Color(0xFF1C1C1E))
                            .padding(horizontal = 14.dp, vertical = 12.dp),
                    ) {
                        if (logLines.isEmpty()) {
                            Text(L("暂无日志", "No log yet"),
                                 color = Color(0xFF8E8E93), fontSize = 12.sp)
                        } else {
                            val scroll = rememberScrollState()
                            androidx.compose.runtime.LaunchedEffect(logLines.size) {
                                scroll.animateScrollTo(scroll.maxValue)
                            }
                            Column(Modifier.fillMaxSize().verticalScroll(scroll)) {
                                logLines.takeLast(200).forEach {
                                    Text(
                                        it,
                                        color = Color(0xFFE5E5EA),
                                        fontSize = 11.sp,
                                        lineHeight = 16.sp,
                                        fontFamily = FontFamily.Monospace,
                                    )
                                }
                            }
                        }
                    }
                }
                Spacer(Modifier.height(TethSpace.section))

                val ctx = androidx.compose.ui.platform.LocalContext.current
                TethGroup(L("关于", "About")) {
                    TethRow(
                        title = L("版本", "Version"),
                        subtitle = L("H-000-H/tethrlink · GPL-3.0",
                                     "H-000-H/tethrlink · GPL-3.0"),
                        trailing = {
                            Text("v" + BuildConfig.VERSION_NAME,
                                 color = TethColor.textThird, fontSize = 13.sp)
                        },
                    )
                    TethDivider()
                    TethRow(
                        title = L("检查更新", "Check for updates"),
                        subtitle = L("当前 v${BuildConfig.VERSION_NAME} · 检查 GitHub 并安装最新版本",
                                     "Current v${BuildConfig.VERSION_NAME} · Check GitHub and install the latest version"),
                        onClick = { com.tethrlink.update.UpdateManager.checkAndPrompt(ctx, true) },
                        trailing = { Text("↻", color = TethColor.textThird, fontSize = 16.sp) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("项目主页", "Project"),
                        subtitle = "github.com/H-000-H/tethrlink",
                        onClick = { openUrl(ctx, UPSTREAM_URL) },
                        trailing = { Text("↗", color = TethColor.textThird, fontSize = 14.sp) },
                    )
                    TethDivider()
                    TethRow(
                        title = L("开源许可", "License"),
                        subtitle = "GNU General Public License v3.0",
                        onClick = { showLicenseDialog(ctx) },
                        trailing = { Text("›", color = TethColor.textThird, fontSize = 18.sp) },
                    )
                }
            }
        }
    }

    TethAppTheme {
    BoxWithConstraints(Modifier.fillMaxSize().background(TethColor.bg)) {
        val wide = maxWidth >= 600.dp

        if (wide) {
            // ══ iPadOS Split View 侧栏 + 0.5dp 分割线 + 右侧大标题内容区 ══
            Row(Modifier.fillMaxSize()) {
                Column(
                    Modifier
                        .width(216.dp)
                        .fillMaxHeight()
                        .background(TethColor.sidebarBg)
                        .padding(vertical = 22.dp),
                ) {
                    Row(
                        Modifier
                            .fillMaxWidth()
                            .padding(start = 20.dp, end = 16.dp, bottom = 22.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            "TethrLink",
                            color = TethColor.textPrimary,
                            fontSize = 20.sp,
                            fontWeight = FontWeight.Bold,
                            letterSpacing = (-0.4).sp,
                            modifier = Modifier.weight(1f),
                        )
                        val uiCtx = androidx.compose.ui.platform.LocalContext.current
                        Box(
                            Modifier
                                .clip(RoundedCornerShape(999.dp))
                                .background(TethColor.surfaceAlt)
                                .clickableNoRipple { TethTheme.toggle(uiCtx) }
                                .padding(horizontal = 10.dp, vertical = 4.dp),
                        ) {
                            Text(
                                if (TethColor.isDark) "浅色" else "深色",
                                color = TethColor.textSecond,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                        Spacer(Modifier.width(6.dp))
                        Box(
                            Modifier
                                .clip(RoundedCornerShape(999.dp))
                                .background(TethColor.bgDeep)
                                .clickableNoRipple { onEnglishChange(!english) }
                                .padding(horizontal = 10.dp, vertical = 4.dp),
                        ) {
                            Text(
                                if (english) "EN" else "中文",
                                color = TethColor.textSecond,
                                fontSize = 11.sp,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                    }
                    tabs.forEachIndexed { i, label -> NavItem(label, i == tab) { tab = i } }
                }
                Box(
                    Modifier
                        .width(0.5.dp)
                        .fillMaxHeight()
                        .background(TethColor.divider),
                )
                Column(
                    Modifier
                        .weight(1f)
                        .fillMaxHeight()
                        .verticalScroll(rememberScrollState())
                        .padding(horizontal = 32.dp, vertical = 24.dp),
                ) {
                    Box(Modifier.widthIn(max = 860.dp)) {
                        Column {
                            Text(
                                tabs[tab],
                                color = TethColor.textPrimary,
                                fontSize = 28.sp,
                                fontWeight = FontWeight.Bold,
                                letterSpacing = (-0.5).sp,
                                modifier = Modifier.padding(start = 4.dp, bottom = 18.dp),
                            )
                            body()
                        }
                    }
                    Spacer(Modifier.height(28.dp))
                }
            }
        } else {
            // ══ iPhone 风格顶部大标题 + 分段胶囊导航 ══════════════════════
            Column(Modifier.fillMaxSize()) {
                Row(
                    Modifier
                        .fillMaxWidth()
                        .padding(start = TethSpace.page, end = TethSpace.page, top = 18.dp, bottom = 10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        "TethrLink",
                        color = TethColor.textPrimary,
                        fontSize = 24.sp,
                        fontWeight = FontWeight.Bold,
                        letterSpacing = (-0.4).sp,
                    )
                    Spacer(Modifier.weight(1f))
                    val uiCtx = androidx.compose.ui.platform.LocalContext.current
                    Box(
                        Modifier
                            .clip(RoundedCornerShape(999.dp))
                            .background(TethColor.surfaceAlt)
                            .clickableNoRipple { TethTheme.toggle(uiCtx) }
                            .padding(horizontal = 12.dp, vertical = 5.dp),
                    ) {
                        Text(
                            if (TethColor.isDark) "浅色" else "深色",
                            color = TethColor.textSecond,
                            fontSize = 12.sp,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                    Spacer(Modifier.width(8.dp))
                    Box(
                        Modifier
                            .clip(RoundedCornerShape(999.dp))
                            .background(TethColor.bgDeep)
                            .clickableNoRipple { onEnglishChange(!english) }
                            .padding(horizontal = 12.dp, vertical = 5.dp),
                    ) {
                        Text(
                            if (english) "EN" else "中文",
                            color = TethColor.textSecond,
                            fontSize = 12.sp,
                            fontWeight = FontWeight.SemiBold,
                        )
                    }
                }
                Row(
                    Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = TethSpace.page, vertical = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    tabs.forEachIndexed { i, label ->
                        val on = i == tab
                        Box(
                            Modifier
                                .clip(RoundedCornerShape(999.dp))
                                .background(if (on) TethColor.accent else TethColor.surface)
                                .clickableNoRipple { tab = i }
                                .padding(horizontal = 14.dp, vertical = 7.dp),
                        ) {
                            Text(
                                label,
                                color = if (on) Color.White else TethColor.textSecond,
                                fontSize = 13.sp,
                                fontWeight = if (on) FontWeight.SemiBold else FontWeight.Medium,
                            )
                        }
                    }
                }
                Column(
                    Modifier
                        .fillMaxSize()
                        .verticalScroll(rememberScrollState())
                        .padding(horizontal = TethSpace.page),
                ) {
                    Spacer(Modifier.height(14.dp))
                    body()
                    Spacer(Modifier.height(40.dp))
                }
            }
        }
    }

    // ── 临时地址输入弹窗 ────────────────────────────────────────────────────
    val dialogMode = addressDialogFor
    if (dialogMode != null) {
        var text by remember(dialogMode) { mutableStateOf(addrs[dialogMode] ?: "") }
        AlertDialog(
            onDismissRequest = { addressDialogFor = null },
            title = { Text(L("输入电脑地址", "Server Address"), fontSize = 17.sp, fontWeight = FontWeight.SemiBold) },
            text = {
                OutlinedTextField(
                    value = text,
                    onValueChange = { text = it },
                    singleLine = true,
                    placeholder = { Text("100.126.126.1:51137", fontSize = 13.sp) },
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    val raw = text.trim()
                    if (raw.isNotEmpty()) {
                        val idx = raw.lastIndexOf(':')
                        val host = if (idx > 0) raw.substring(0, idx) else raw
                        val port = if (idx > 0) raw.substring(idx + 1).toIntOrNull() ?: 51137 else 51137
                        addressDialogFor = null
                        addrs = addrs + (dialogMode to "$host:$port")
                        onConnectManual(dialogMode, host, port)
                    }
                }) { Text(L("连接", "Connect"), color = TethColor.accent, fontWeight = FontWeight.SemiBold) }
            },
            dismissButton = {
                TextButton(onClick = { addressDialogFor = null }) { Text(L("取消", "Cancel")) }
            },
        )
    }

    // ── 新增 / 编辑 / 二维码登记设备弹窗 ────────────────────────────────────
    val qrSeed = pendingQrPair
    val editSeed = editingDevice
    if (qrSeed != null || editSeed != null || creatingNewDevice) {
        val isQr = qrSeed != null
        val isEdit = editSeed != null && !isQr
        val defaultMode = qrSeed?.mode ?: editSeed?.mode ?: mode
        val fallbackAddr = when {
            qrSeed?.host != null -> "${qrSeed.host}:${qrSeed.port ?: 51137}"
            editSeed != null -> editSeed.displayAddress()
            else -> addrs[defaultMode].orEmpty().ifBlank { discoveredAddress.orEmpty() }
        }
        val defaultName = qrSeed?.name
            ?: editSeed?.name
            ?: L("电脑 ${registeredDevices.size + 1}", "PC ${registeredDevices.size + 1}")
        val defaultPsk = qrSeed?.psk ?: editSeed?.psk ?: ""

        DeviceEditorDialog(
            english = english,
            title = when {
                isQr -> L("二维码配对 · 登记设备", "Register Scanned Device")
                isEdit -> L("编辑设备", "Edit Device")
                else -> L("添加设备", "Add Device")
            },
            initialId = editSeed?.id,
            initialName = defaultName,
            initialMode = defaultMode,
            initialAddr = fallbackAddr,
            initialPsk = defaultPsk,
            modeAddrs = addrs,
            discoveredAddr = discoveredAddress.orEmpty(),
            canDelete = isEdit,
            onDismiss = {
                if (isQr) onDismissPendingQr()
                editingDevice = null
                creatingNewDevice = false
            },
            onDelete = {
                if (editSeed != null) onDeleteDevice(editSeed)
                editingDevice = null
            },
            onSave = { dev, connectNow ->
                if (isQr) onDismissPendingQr()
                editingDevice = null
                creatingNewDevice = false
                mode = dev.mode
                if (dev.host.isNotBlank()) {
                    addrs = addrs + (dev.mode to dev.displayAddress())
                }
                onSaveDevice(dev, connectNow)
            },
        )
    }
}

    }

@Composable
private fun DeviceEditorDialog(
    english: Boolean,
    title: String,
    initialId: String?,
    initialName: String,
    initialMode: String,
    initialAddr: String,
    initialPsk: String,
    modeAddrs: Map<String, String> = emptyMap(),
    discoveredAddr: String = "",
    canDelete: Boolean,
    onDismiss: () -> Unit,
    onDelete: () -> Unit,
    onSave: (RegisteredDevice, Boolean) -> Unit,
) {
    fun L(zh: String, en: String) = if (english) en else zh

    var name by remember(initialId, initialName) { mutableStateOf(initialName) }
    var devMode by remember(initialId, initialMode) { mutableStateOf(initialMode) }
    var addrText by remember(initialId, initialAddr) { mutableStateOf(initialAddr) }
    var pskText by remember(initialId, initialPsk) { mutableStateOf(initialPsk) }

    fun buildDevice(): RegisteredDevice? {
        val cleanName = name.trim().ifBlank { addrText.trim().substringBefore(':').ifBlank { "PC" } }
        val raw = addrText.trim()
        val (host, port) = if (devMode == "usb") {
            "" to 51137
        } else {
            val idx = raw.lastIndexOf(':')
            val h = if (idx > 0) raw.substring(0, idx).trim() else raw
            val p = if (idx > 0) raw.substring(idx + 1).trim().toIntOrNull() ?: 51137 else 51137
            h to p.coerceIn(1, 65535)
        }
        if (devMode != "usb" && host.isBlank()) return null
        return RegisteredDevice(
            id = initialId ?: java.util.UUID.randomUUID().toString(),
            name = cleanName,
            host = host,
            port = port,
            mode = devMode,
            psk = pskText.trim(),
        )
    }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title, fontSize = 17.sp, fontWeight = FontWeight.SemiBold) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                OutlinedTextField(
                    value = name,
                    onValueChange = { name = it },
                    singleLine = true,
                    label = { Text(L("设备名称（如 Windows 笔记本 / Arch 主机）", "Device name")) },
                )
                Row(
                    Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    listOf(
                        "tail" to "VPN 组网",
                        "wifi" to "Wi-Fi",
                        "usb" to "USB",
                        "ssh" to "SSH",
                    ).forEach { (m, label) ->
                        val on = devMode == m
                        Box(
                            Modifier
                                .clip(RoundedCornerShape(8.dp))
                                .background(if (on) TethColor.accent else TethColor.surfaceAlt)
                                .clickableNoRipple {
                                    if (devMode != m) {
                                        devMode = m
                                        if (m != "usb") {
                                            // 切换绑定模式时同步切换该模式已记住的地址，
                                            // 没有则用发现的局域网地址（避免沿用上一模式的 100.x / 172.x）。
                                            val saved = modeAddrs[m].orEmpty().trim()
                                            addrText = when {
                                                saved.isNotBlank() -> saved
                                                m == "wifi" && discoveredAddr.isNotBlank() -> discoveredAddr
                                                else -> ""
                                            }
                                        }
                                    }
                                }
                                .padding(horizontal = 12.dp, vertical = 6.dp),
                        ) {
                            Text(
                                label,
                                color = if (on) Color.White else TethColor.textSecond,
                                fontSize = 12.sp,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                    }
                }
                if (devMode != "usb") {
                    OutlinedTextField(
                        value = addrText,
                        onValueChange = {
                            addrText = it
                            val hostPart = it.substringBefore(':').trim()
                            if (hostPart.count { ch -> ch == '.' } == 3) {
                                val inferred = DeviceRegistry.inferModeFromHost(hostPart)
                                if (inferred == "tail") devMode = "tail"
                            }
                        },
                        singleLine = true,
                        label = { Text(L("地址与端口（如 100.126.126.1:51137）", "Host:Port")) },
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
                    )
                }
                OutlinedTextField(
                    value = pskText,
                    onValueChange = { pskText = it },
                    singleLine = true,
                    label = {
                        Text(
                            if (pskText.isNotBlank())
                                L("配对密钥（已填入 · ${pskText.take(8)}…）", "Pairing key (${pskText.take(8)}…)")
                            else
                                L("配对密钥（可选，扫码会自动填入）", "Pairing key (optional)"),
                        )
                    },
                )
                if (canDelete) {
                    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.Start) {
                        TethButton(
                            text = L("删除此设备", "Delete device"),
                            danger = true,
                            compact = true,
                            onClick = onDelete,
                        )
                    }
                }
            }
        },
        confirmButton = {
            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                TextButton(onClick = {
                    buildDevice()?.let { onSave(it, false) }
                }) { Text(L("仅保存", "Save")) }
                TextButton(onClick = {
                    buildDevice()?.let { onSave(it, true) }
                }) {
                    Text(
                        L("保存并连接", "Save & Connect"),
                        color = TethColor.accent,
                        fontWeight = FontWeight.SemiBold,
                    )
                }
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text(L("取消", "Cancel")) }
        },
    )
}

/** iPadOS 侧栏导航项：10dp 圆角浅蓝选态，清爽无厚重指示条。 */
@Composable
private fun NavItem(label: String, selected: Boolean, onClick: () -> Unit) {
    Row(
        Modifier
            .fillMaxWidth()
            .padding(horizontal = 12.dp, vertical = 2.dp)
            .clip(RoundedCornerShape(10.dp))
            .background(if (selected) TethColor.accentSoft else Color.Transparent)
            .clickableNoRipple(onClick)
            .padding(horizontal = 14.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            label,
            color = if (selected) TethColor.accentText else TethColor.textPrimary,
            fontSize = 15.sp,
            fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
            letterSpacing = (-0.2).sp,
        )
    }
}

/** 顶部状态卡：iOS 卡片风格（纯白 + 细边 + 高对比实心主按钮）。 */
@Composable
private fun StatusCard(
    state: ConnectionState,
    english: Boolean,
    mode: String,
    hasRememberedServer: Boolean,
    lastConnectFailed: Boolean,
    lastErrorMessage: String?,
    activeDevice: RegisteredDevice?,
    onEnableTether: () -> Unit,
    onStart: () -> Unit,
    onConnectLast: () -> Unit,
) {
    fun L(zh: String, en: String) = if (english) en else zh

    val usbMode = mode == "usb"
    val modeLabel = when (mode) {
        "wifi" -> "Wi-Fi"
        "ssh" -> "SSH"
        "tail" -> "VPN 组网"
        else -> "USB"
    }

    val (title, detail, chip, tone) = when {
        state is ConnectionState.ServerFound -> Quad(
            L("找到电脑", "PC Found"), "${state.system} · ${state.ip}",
            L("可连接", "Ready"), Tone.Ok,
        )
        lastConnectFailed -> Quad(
            L("$modeLabel 上次没连上", "Last Attempt Failed"),
            lastErrorMessage?.takeIf { it.isNotBlank() }
                ?: L("点「重试」再连一次，或在下方「已注册设备」中切换其他电脑。",
                     "Tap Retry, or pick another PC from Registered Devices below."),
            L("上次失败", "Failed"), Tone.Warn,
        )
        !usbMode -> Quad(
            activeDevice?.name ?: L("$modeLabel 直连", "Direct via $modeLabel"),
            if (activeDevice != null) {
                L(
                    "当前设备：${activeDevice.displayAddress()} · 点「开始投屏」立即连接，或在下方一键切换其他主机。",
                    "Active host: ${activeDevice.displayAddress()}. Tap Start Streaming or switch below.",
                )
            } else {
                L(
                    "点「开始投屏」连接当前地址，或在下方登记多台电脑实现一键切换。",
                    "Tap Start Streaming, or register multiple PCs below for one-tap switching.",
                )
            },
            L("待连接", "Idle"), Tone.Accent,
        )
        state is ConnectionState.NoUsb -> Quad(
            L("未检测到 USB 连接", "No USB Connection"),
            L("插上数据线，或在下方「已注册设备」中选择 Wi-Fi / VPN 组网主机。",
              "Plug in a cable, or choose a Wi-Fi / VPN host below."),
            L("未连接", "Idle"), Tone.Neutral,
        )
        state is ConnectionState.TetherOff -> Quad(
            L("需要打开 USB 网络共享", "Enable USB Tethering"),
            L("在平板的「个人热点」里打开 USB 共享，电脑才能出现在列表里。",
              "Turn on USB tethering so the PC can be discovered."),
            L("待开始", "Pending"), Tone.Warn,
        )
        else -> Quad(
            L("正在查找电脑…", "Searching for PC…"),
            L("保持 USB 共享或同一网络，通常几秒内就能找到。",
              "Keep tethering or the same network on; usually a few seconds."),
            L("查找中", "Scanning"), Tone.Accent,
        )
    }

    Column(
        Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(TethColor.radiusCard))
            .background(TethColor.surface)
            .border(0.5.dp, TethColor.hairline, RoundedCornerShape(TethColor.radiusCard))
            .padding(20.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(
                title,
                color = TethColor.textPrimary,
                fontSize = 20.sp,
                fontWeight = FontWeight.Bold,
                letterSpacing = (-0.3).sp,
                modifier = Modifier.weight(1f),
            )
            TethChip(chip, tone)
        }
        Spacer(Modifier.height(6.dp))
        Text(detail, color = TethColor.textSecond, fontSize = 13.sp, lineHeight = 19.sp)
        Spacer(Modifier.height(16.dp))
        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            when {
                lastConnectFailed ->
                    TethButton(L("重试", "Retry"), onClick = onStart)
                state is ConnectionState.ServerFound || !usbMode ->
                    TethButton(L("开始投屏", "Start Streaming"), onClick = onStart)
                state is ConnectionState.Scanning -> {}
                else -> TethButton(L("打开 USB 共享设置", "Open Tethering Settings"),
                                   onClick = onEnableTether)
            }
            if (hasRememberedServer && !lastConnectFailed) {
                TethButton(L("连上次的电脑", "Reconnect Last"),
                           primary = false, onClick = onConnectLast)
            }
        }
    }
}


private data class Quad<A, B, C, D>(val a: A, val b: B, val c: C, val d: D)

private const val UPSTREAM_URL = "https://github.com/H-000-H/tethrlink"

private fun openUrl(ctx: android.content.Context, url: String) {
    runCatching {
        ctx.startActivity(
            android.content.Intent(android.content.Intent.ACTION_VIEW, android.net.Uri.parse(url)),
        )
    }
}

private fun showLicenseDialog(ctx: android.content.Context) {
    val text = runCatching {
        ctx.assets.open("LICENSE").bufferedReader().use { it.readText() }
    }.getOrElse {
        "TethrLink\n" + UPSTREAM_URL + "\n\nGNU General Public License v3.0\n\n" +
            "（本地许可文本读取失败，请到仓库根目录查看 LICENSE）"
    }
    val body = android.widget.TextView(ctx).apply {
        setText(text)
        setTextIsSelectable(true)
        textSize = 12f
        setPadding(48, 32, 48, 32)
    }
    val scroll = android.widget.ScrollView(ctx).apply { addView(body) }
    android.app.AlertDialog.Builder(ctx)
        .setTitle("GNU General Public License v3.0")
        .setView(scroll)
        .setPositiveButton("关闭", null)
        .show()
}
