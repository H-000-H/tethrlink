package com.tethrlink

import android.os.Handler
import com.tethrlink.input.InputCodec
import com.tethrlink.input.PointerAction
import android.view.MotionEvent
import android.view.inputmethod.InputMethodManager
import kotlinx.coroutines.launch

/**
 * 输入发送：指针 / 滚轮 / 键盘（HID 用法码 + Unicode 码点两条路）。
 *
 * 从 MainActivityV2 里拆出来的。原来那个文件 3900 多行、七十来个函数，
 * 找一个"按键到底怎么发出去的"要翻过整个连接流程，改一行得先确认没碰到
 * 别的东西。这里只放"怎么把事件编码后写进 socket"，连接、渲染、UI 都不在这里。
 *
 * 这些函数原来都是 Activity 的成员，改成扩展函数是为了**零逻辑改动**地搬家：
 * 函数体一个字没动，`this` 仍然是那个 Activity，只是换了文件。
 * 因此它们依赖的字段在 Activity 里由 private 放宽到了 internal。
 */

internal data class TouchWireEvent(
    val phase: Int,
    val slot: Int,
    val x: Float,
    val y: Float,
)

internal fun MainActivityV2.sendKeyboardCp(cp: Int) {
    if (!canSendRemoteInput()) return
    enqueueDiscreteInputFrames(listOf(InputCodec.keyboard(cp)))
}


    /**
     * 隐私模式开关上行。
     *
     * 服务端收到后真的会关掉电脑那块屏的背光，并把状态写进配置 ——
     * 界面那边的开关靠 0.4 秒的状态快照自动跟上，所以这里不需要等回包。
     */
internal fun MainActivityV2.sendPrivacy(enabled: Boolean) {
    if (!canSendRemoteInput()) return
    enqueueDiscreteInputFrames(listOf(InputCodec.privacy(enabled)))
}


    /**
     * 按键发送：**优先走 HID 用法码**（服务端 uinput 真实键盘设备）。
     *
     * 旧的 [sendKeyboardCp] 发的是 Unicode 码点，服务端只能靠合成器
     * 当前 keymap 反查 keysym —— 组合键、外接键盘的 shift 在那边都
     * 无法表达。HID 路径按下/抬起各发一帧，修饰键随帧带过去。
     *
     * 打不出来的字符（中文等）回落到码点路径，至少不会整个丢掉。
     */
internal fun MainActivityV2.sendKeyCh(ch: Char, ctrl: Boolean = false, alt: Boolean = false) {
    val packed = InputCodec.charToHidPacked(ch)
    val mods = (if (ctrl) InputCodec.Mods.CTRL else 0) or
               (if (alt) InputCodec.Mods.ALT else 0)
    if (packed == 0) {
        if (mods != 0) return          // 组合键没有码点形态，直接不发
        sendKeyboardCp(ch.code)
        return
    }
    val usage = packed and 0xFF
    val needShift = (packed and 0x100) != 0
    val m = mods or (if (needShift) InputCodec.Mods.SHIFT else 0)
    if (!canSendRemoteInput()) return
    // 按下/抬起两帧必须相邻且顺序固定：以前每个键 ioScope.launch 去抢锁，
    // Dispatchers.IO 不保证调度顺序，快速组合键会出现抬起先于按下/字母先于修饰键。
    enqueueDiscreteInputFrames(
        listOf(
            InputCodec.keyHid(usage, true, m),
            InputCodec.keyHid(usage, false, m),
        )
    )
}


    /**
     * 物理键盘（蓝牙 / 外接）的 HID 映射：KeyEvent → (usage, modifiers)。
     * 返回 null 表示这个键不往远端发（音量键、Home 等）。
     *
     * 抽成函数是因为有**两个**入口要用：
     *   1) imeEdit.setOnKeyListener —— 输入框有焦点时；
     *   2) Activity.dispatchKeyEvent —— 输入框没焦点时。
     * 后者才是常态：imeEdit 在屏幕外（translationX=-2000dp）、平时不抢焦点，
     * 蓝牙键盘的按键只会走到 Activity 这一层。以前没重写 dispatchKeyEvent，
     * 按键到了 decorView 就没人接，直接丢掉 —— 表现就是"软键盘手打能到，
     * 蓝牙键盘敲了没反应"。
     */
/**
 * Android KeyCode → HID 用法码（**物理键位**）。
 *
 * 为什么不能用 `KeyEvent.unicodeChar` 反查：
 *   · 按住 Ctrl 时 unicodeChar 是**控制字符**（Ctrl+C → 0x03），会被
 *     "可打印字符"的判断直接丢掉 —— 组合键里的那个字母根本发不出去，
 *     表现就是"按了 Ctrl+C 只有 Ctrl 过去了，字母没了"。
 *   · 它还会随 Shift / CapsLock 变化（'a' 与 'A' 不同），拿字符当键位
 *     本身就不成立：键位是物理的。
 *
 * 有了这张表，修饰键（0xE0~0xE7，由 hidForKey 单独发）加上普通键的物理
 * 键位，组合键才真正成立：Ctrl down → C down → C up → Ctrl up。
 */
/**
 * 预计算 256 项 Android KeyCode → USB HID Usage O(1) 查表（空间换时间，1KB）：
 * 单次数组读取替代 105 分支 when 跳转链，0 表示不映射。
 */
private val KEYCODE_TO_HID_LUT: IntArray = IntArray(256).apply {
    this[android.view.KeyEvent.KEYCODE_A] = 0x04
    this[android.view.KeyEvent.KEYCODE_B] = 0x05
    this[android.view.KeyEvent.KEYCODE_C] = 0x06
    this[android.view.KeyEvent.KEYCODE_D] = 0x07
    this[android.view.KeyEvent.KEYCODE_E] = 0x08
    this[android.view.KeyEvent.KEYCODE_F] = 0x09
    this[android.view.KeyEvent.KEYCODE_G] = 0x0A
    this[android.view.KeyEvent.KEYCODE_H] = 0x0B
    this[android.view.KeyEvent.KEYCODE_I] = 0x0C
    this[android.view.KeyEvent.KEYCODE_J] = 0x0D
    this[android.view.KeyEvent.KEYCODE_K] = 0x0E
    this[android.view.KeyEvent.KEYCODE_L] = 0x0F
    this[android.view.KeyEvent.KEYCODE_M] = 0x10
    this[android.view.KeyEvent.KEYCODE_N] = 0x11
    this[android.view.KeyEvent.KEYCODE_O] = 0x12
    this[android.view.KeyEvent.KEYCODE_P] = 0x13
    this[android.view.KeyEvent.KEYCODE_Q] = 0x14
    this[android.view.KeyEvent.KEYCODE_R] = 0x15
    this[android.view.KeyEvent.KEYCODE_S] = 0x16
    this[android.view.KeyEvent.KEYCODE_T] = 0x17
    this[android.view.KeyEvent.KEYCODE_U] = 0x18
    this[android.view.KeyEvent.KEYCODE_V] = 0x19
    this[android.view.KeyEvent.KEYCODE_W] = 0x1A
    this[android.view.KeyEvent.KEYCODE_X] = 0x1B
    this[android.view.KeyEvent.KEYCODE_Y] = 0x1C
    this[android.view.KeyEvent.KEYCODE_Z] = 0x1D
    this[android.view.KeyEvent.KEYCODE_1] = 0x1E
    this[android.view.KeyEvent.KEYCODE_2] = 0x1F
    this[android.view.KeyEvent.KEYCODE_3] = 0x20
    this[android.view.KeyEvent.KEYCODE_4] = 0x21
    this[android.view.KeyEvent.KEYCODE_5] = 0x22
    this[android.view.KeyEvent.KEYCODE_6] = 0x23
    this[android.view.KeyEvent.KEYCODE_7] = 0x24
    this[android.view.KeyEvent.KEYCODE_8] = 0x25
    this[android.view.KeyEvent.KEYCODE_9] = 0x26
    this[android.view.KeyEvent.KEYCODE_0] = 0x27
    this[android.view.KeyEvent.KEYCODE_ENTER] = 0x28
    this[android.view.KeyEvent.KEYCODE_ESCAPE] = 0x29
    this[android.view.KeyEvent.KEYCODE_DEL] = 0x2A
    this[android.view.KeyEvent.KEYCODE_TAB] = 0x2B
    this[android.view.KeyEvent.KEYCODE_SPACE] = 0x2C
    this[android.view.KeyEvent.KEYCODE_MINUS] = 0x2D
    this[android.view.KeyEvent.KEYCODE_EQUALS] = 0x2E
    this[android.view.KeyEvent.KEYCODE_LEFT_BRACKET] = 0x2F
    this[android.view.KeyEvent.KEYCODE_RIGHT_BRACKET] = 0x30
    this[android.view.KeyEvent.KEYCODE_BACKSLASH] = 0x31
    this[android.view.KeyEvent.KEYCODE_SEMICOLON] = 0x33
    this[android.view.KeyEvent.KEYCODE_APOSTROPHE] = 0x34
    this[android.view.KeyEvent.KEYCODE_GRAVE] = 0x35
    this[android.view.KeyEvent.KEYCODE_COMMA] = 0x36
    this[android.view.KeyEvent.KEYCODE_PERIOD] = 0x37
    this[android.view.KeyEvent.KEYCODE_SLASH] = 0x38
    this[android.view.KeyEvent.KEYCODE_CAPS_LOCK] = 0x39
    this[android.view.KeyEvent.KEYCODE_F1] = 0x3A
    this[android.view.KeyEvent.KEYCODE_F2] = 0x3B
    this[android.view.KeyEvent.KEYCODE_F3] = 0x3C
    this[android.view.KeyEvent.KEYCODE_F4] = 0x3D
    this[android.view.KeyEvent.KEYCODE_F5] = 0x3E
    this[android.view.KeyEvent.KEYCODE_F6] = 0x3F
    this[android.view.KeyEvent.KEYCODE_F7] = 0x40
    this[android.view.KeyEvent.KEYCODE_F8] = 0x41
    this[android.view.KeyEvent.KEYCODE_F9] = 0x42
    this[android.view.KeyEvent.KEYCODE_F10] = 0x43
    this[android.view.KeyEvent.KEYCODE_F11] = 0x44
    this[android.view.KeyEvent.KEYCODE_F12] = 0x45
    this[android.view.KeyEvent.KEYCODE_SYSRQ] = 0x46
    this[android.view.KeyEvent.KEYCODE_SCROLL_LOCK] = 0x47
    this[android.view.KeyEvent.KEYCODE_BREAK] = 0x48
    this[android.view.KeyEvent.KEYCODE_INSERT] = 0x49
    this[android.view.KeyEvent.KEYCODE_MOVE_HOME] = 0x4A
    this[android.view.KeyEvent.KEYCODE_PAGE_UP] = 0x4B
    this[android.view.KeyEvent.KEYCODE_FORWARD_DEL] = 0x4C
    this[android.view.KeyEvent.KEYCODE_MOVE_END] = 0x4D
    this[android.view.KeyEvent.KEYCODE_PAGE_DOWN] = 0x4E
    this[android.view.KeyEvent.KEYCODE_DPAD_RIGHT] = 0x4F
    this[android.view.KeyEvent.KEYCODE_DPAD_LEFT] = 0x50
    this[android.view.KeyEvent.KEYCODE_DPAD_DOWN] = 0x51
    this[android.view.KeyEvent.KEYCODE_DPAD_UP] = 0x52
    this[android.view.KeyEvent.KEYCODE_NUM_LOCK] = 0x53
    this[android.view.KeyEvent.KEYCODE_NUMPAD_DIVIDE] = 0x54
    this[android.view.KeyEvent.KEYCODE_NUMPAD_MULTIPLY] = 0x55
    this[android.view.KeyEvent.KEYCODE_NUMPAD_SUBTRACT] = 0x56
    this[android.view.KeyEvent.KEYCODE_NUMPAD_ADD] = 0x57
    this[android.view.KeyEvent.KEYCODE_NUMPAD_ENTER] = 0x58
    this[android.view.KeyEvent.KEYCODE_NUMPAD_1] = 0x59
    this[android.view.KeyEvent.KEYCODE_NUMPAD_2] = 0x5A
    this[android.view.KeyEvent.KEYCODE_NUMPAD_3] = 0x5B
    this[android.view.KeyEvent.KEYCODE_NUMPAD_4] = 0x5C
    this[android.view.KeyEvent.KEYCODE_NUMPAD_5] = 0x5D
    this[android.view.KeyEvent.KEYCODE_NUMPAD_6] = 0x5E
    this[android.view.KeyEvent.KEYCODE_NUMPAD_7] = 0x5F
    this[android.view.KeyEvent.KEYCODE_NUMPAD_8] = 0x60
    this[android.view.KeyEvent.KEYCODE_NUMPAD_9] = 0x61
    this[android.view.KeyEvent.KEYCODE_NUMPAD_0] = 0x62
    this[android.view.KeyEvent.KEYCODE_NUMPAD_DOT] = 0x63
}

internal fun keyCodeToHid(kc: Int): Int? {
    if (kc !in 0..255) return null
    val u = KEYCODE_TO_HID_LUT[kc]
    return if (u != 0) u else null
}


internal fun MainActivityV2.hidForKey(e: android.view.KeyEvent): Pair<Int, Int>? {
    val meta = e.metaState
    val metaMods =
        (if ((meta and android.view.KeyEvent.META_CTRL_ON) != 0) InputCodec.Mods.CTRL else 0) or
        (if ((meta and android.view.KeyEvent.META_ALT_ON) != 0) InputCodec.Mods.ALT else 0) or
        (if ((meta and android.view.KeyEvent.META_SHIFT_ON) != 0) InputCodec.Mods.SHIFT else 0) or
        (if ((meta and android.view.KeyEvent.META_META_ON) != 0) InputCodec.Mods.META else 0)
    // 修饰键：HID 里它们是独立的 usage（0xE0~0xE7），没有 unicodeChar。
    val modUsage = when (e.keyCode) {
        android.view.KeyEvent.KEYCODE_CTRL_LEFT -> 0xE0
        android.view.KeyEvent.KEYCODE_SHIFT_LEFT -> 0xE1
        android.view.KeyEvent.KEYCODE_ALT_LEFT -> 0xE2
        android.view.KeyEvent.KEYCODE_META_LEFT -> 0xE3
        android.view.KeyEvent.KEYCODE_CTRL_RIGHT -> 0xE4
        android.view.KeyEvent.KEYCODE_SHIFT_RIGHT -> 0xE5
        android.view.KeyEvent.KEYCODE_ALT_RIGHT -> 0xE6
        android.view.KeyEvent.KEYCODE_META_RIGHT -> 0xE7
        else -> null
    }
    if (modUsage != null) {
        val bitIdx = modUsage - 0xE0
        when (e.action) {
            android.view.KeyEvent.ACTION_DOWN ->
                hwModifierUsageMask = hwModifierUsageMask or (1 shl bitIdx)
            android.view.KeyEvent.ACTION_UP ->
                hwModifierUsageMask = hwModifierUsageMask and (1 shl bitIdx).inv()
        }
        hwModifierBits = modifierBitsFromUsageMask(hwModifierUsageMask)
        android.util.Log.i(
            "TethrLink",
            "key mod: kc=${e.keyCode} usage=0x${modUsage.toString(16)} " +
                "down=${e.action == android.view.KeyEvent.ACTION_DOWN} " +
                "held=0x${hwModifierBits.toString(16)}",
        )
        // 修饰键自身也带上其它所有按住的修饰位，避免部分 ROM metaState 缺位。
        return modUsage to (hwModifierBits or metaMods)
    }
    // 普通键：按物理键位发，并合并本地跟踪的物理修饰位，防止 ROM 的 metaState 漏掉 Ctrl/Alt。
    val usage = keyCodeToHid(e.keyCode) ?: return null
    val m = metaMods or hwModifierBits
    if (m != 0) {
        android.util.Log.i(
            "TethrLink",
            "key combo: kc=${e.keyCode} usage=0x${usage.toString(16)} " +
                "mods=0x${m.toString(16)} down=${e.action == android.view.KeyEvent.ACTION_DOWN}",
        )
    }
    return usage to m
}

/** HID 修饰键 usage 位图（bit0..bit7 对应 0xE0..0xE7）→ 协议 mods 位。 */
internal fun modifierBitsFromUsageMask(mask: Int): Int {
    var m = 0
    if ((mask and ((1 shl 0) or (1 shl 4))) != 0) m = m or InputCodec.Mods.CTRL
    if ((mask and ((1 shl 1) or (1 shl 5))) != 0) m = m or InputCodec.Mods.SHIFT
    if ((mask and ((1 shl 2) or (1 shl 6))) != 0) m = m or InputCodec.Mods.ALT
    if ((mask and ((1 shl 3) or (1 shl 7))) != 0) m = m or InputCodec.Mods.META
    return m
}

/** 焦点丢失/断连时把仍按住的物理修饰键补抬起，避免远端 Ctrl/Alt 卡住。 */
internal fun MainActivityV2.releaseHardwareModifiers() {
    // 合并真实物理修饰键和按 metaState 自动补发的修饰键，二者都要抬起来。
    val mask = hwModifierUsageMask or (remoteModBits and 0x0F)
    hwModifierUsageMask = 0
    hwModifierBits = 0
    remoteModBits = 0
    if (mask == 0 || !inputSupported || inputOutputStream == null) return
    val frames = ArrayList<ByteArray>(8)
    for (i in 0 until 8) {
        if ((mask and (1 shl i)) != 0) {
            frames.add(InputCodec.keyHid(0xE0 + i, false, 0))
        }
    }
    enqueueDiscreteInputFrames(frames)
}


    /** 纯命令键（退格/回车/方向键/快捷组合键），HID 用法码。 */
internal fun MainActivityV2.sendKeyHid(
    usage: Int,
    ctrl: Boolean = false,
    shift: Boolean = false,
    alt: Boolean = false,
    meta: Boolean = false,
) {
    if (!canSendRemoteInput()) return
    val m = (if (ctrl) InputCodec.Mods.CTRL else 0) or (if (shift) InputCodec.Mods.SHIFT else 0) or
            (if (alt) InputCodec.Mods.ALT else 0) or (if (meta) InputCodec.Mods.META else 0)
    enqueueDiscreteInputFrames(
        listOf(
            InputCodec.keyHid(usage, true, m),
            InputCodec.keyHid(usage, false, m),
        )
    )
}
internal fun MainActivityV2.dispatchPointerActions(actions: List<PointerAction>, keepalive: Boolean = false) {
        if (actions.isEmpty() || !canSendRemoteInput()) return
        if (inputOutputStream == null) return
        if (!keepalive) {
            lastPointerInputAt = android.os.SystemClock.uptimeMillis()
            // 延迟取样基准：用户真实输入发出的时刻。**不能**放发送泵里记 ——
            // 250ms 一次的当前位置心跳也会写它，而且读完不消费；结果"输入→
            // 画面"变成"离上次写包多久"，滑一下读数是 13 → 985 → 1990ms
            // 一路涨到 2 秒上限。这里只在非心跳输入入队时打点，下一帧到达
            // 取一次样本后清零（见 updateFpsBlocking）。
            lastInputSentAtMs = android.os.SystemClock.elapsedRealtime()
        }

        val discrete = ArrayList<ByteArray>(actions.size)
        for (action in actions) {
            when (action) {
                // 只留最新：同一批里出现多个 Move 时，前面的必然被后面的覆盖
                is PointerAction.Move -> {
                    pendingMove = action.x to action.y
                    if (!keepalive) {
                        lastMoveX = action.x
                        lastMoveY = action.y
                    }
                }
                is PointerAction.Button -> discrete.add(InputCodec.button(action.button, action.pressed))
                is PointerAction.Scroll -> discrete.add(InputCodec.axis(action.dx, action.dy))
                is PointerAction.Wheel -> discrete.add(InputCodec.subWheelCompact(action.dx, action.dy))
            }
        }

        val out: java.io.OutputStream
        val startPump: Boolean
        synchronized(inputOutLock) {
            val batchItems = ArrayList<ByteArray>(1 + discrete.size)
            // Move 排在离散事件**之前**：一批里的 Move 是按下前的定位，
            // 先落位再按，否则第一下点击会打在上一个位置。
            if (pendingMove != null) {
                val (mx, my) = pendingMove!!
                // 使用 libei 时指针注入耗时 < 0.1ms，只按 4ms (250Hz) + nanoTime
                // 做高频去抖，避免 60Hz 显示周期把 100/125Hz 鼠标折半砍成卡顿的 30Hz。
                val nowNs = System.nanoTime()
                val elapsedNs = nowNs - lastMoveEnqueuedAtNs
                val mustFlush = discrete.isNotEmpty() || moveThrottleDropped ||
                    elapsedNs >= POINTER_MOTION_MIN_INTERVAL_NS
                if (mustFlush) {
                    pendingMove = null
                    lastMoveEnqueuedAtNs = nowNs
                    moveThrottleDropped = false
                    inputHandler.removeCallbacks(moveFlushRunnable)
                    batchItems.add(InputCodec.subMotionCompact(mx, my))
                } else {
                    moveThrottleDropped = true
                    inputHandler.removeCallbacks(moveFlushRunnable)
                    inputHandler.postDelayed(
                        moveFlushRunnable,
                        (POINTER_MOTION_MIN_INTERVAL_NS / 1_000_000L).coerceAtLeast(1L),
                    )
                }
            }
            batchItems.addAll(discrete)
            if (batchItems.isNotEmpty()) {
                for (f in InputCodec.inputBatchFrames(batchItems)) {
                    inputOutQueue.addLast(f)
                }
            }
            // 队列异常膨胀说明写端卡住了（网络堵）。优先淘汰纯运动帧（Move / Touch Move），
            // 保留离散的按键释放与触控抬起事件，防止丢抬起帧造成远端按键/触点锁死。
            trimInputQueueLocked()
            out = inputOutputStream ?: return
            startPump = !inputPumpRunning
            if (startPump) inputPumpRunning = true
        }

        if (startPump) {
            ioScope.launch { pumpInputWrites(out) }
        }
    }


    /**
     * 单线程发送泵：一直取队列头部写出去，直到队列空。
     *
     * 全程只占 ioScope 的一个任务 —— 不管用户拖多快，`synchronized`
     * 上的竞争都只有这一处。写失败（连接断了）直接清空队列并结束，
     * 下次有新事件到达时会重新起泵。
     */
internal fun MainActivityV2.canSendRealtimeInputOverUdp(): Boolean =
    hostUdpInput && (udpTransport?.isOpen == true)

private fun isRealtimeInputFrame(frame: ByteArray): Boolean {
    if (frame.isEmpty()) return false
    return when (frame[0]) {
        InputCodec.MSG_MOTION,
        InputCodec.MSG_MOTION_REL,
        InputCodec.MSG_BUTTON,
        InputCodec.MSG_AXIS,
        InputCodec.MSG_WHEEL,
        InputCodec.MSG_TOUCH,
        InputCodec.MSG_INPUT_BATCH -> true
        else -> false
    }
}

private fun isEdgeRealtimeFrame(frame: ByteArray): Boolean {
    if (frame.size < 2) return true
    return when (frame[0]) {
        InputCodec.MSG_MOTION, InputCodec.MSG_MOTION_REL -> false
        InputCodec.MSG_TOUCH -> frame.size < 3 || frame[2].toInt() != InputCodec.TOUCH_MOVE
        InputCodec.MSG_INPUT_BATCH -> {
            var off = 2
            while (off + 2 <= frame.size) {
                val st = frame[off]
                val slen = frame[off + 1].toInt() and 0xFF
                off += 2
                if (off + slen > frame.size) break
                when (st) {
                    InputCodec.MSG_MOTION -> {}
                    InputCodec.MSG_TOUCH -> {
                        if (slen < 1 || frame[off].toInt() != InputCodec.TOUCH_MOVE) return true
                    }
                    else -> return true
                }
                off += slen
            }
            false
        }
        else -> true
    }
}

/** 在发送泵单线程内按帧精确推进触点/鼠标键权威位图，供 RUDP extra 状态对账（零跨线程竞态）。 */
private fun MainActivityV2.trackRealtimeInputFrame(frame: ByteArray) {
    if (frame.size < 2) return
    when (frame[0]) {
        InputCodec.MSG_BUTTON -> {
            if (frame.size >= 4) {
                val btn = frame[2].toInt() and 0xFF
                val down = frame[3].toInt() != 0
                if (btn in 0..2) {
                    val bit = 1 shl btn
                    udpTrackMouseMask = if (down) (udpTrackMouseMask or bit) else (udpTrackMouseMask and bit.inv())
                }
            }
        }
        InputCodec.MSG_TOUCH -> {
            if (frame.size >= 4) {
                val phase = frame[2].toInt() and 0xFF
                val slot = frame[3].toInt() and 0xFF
                applyTrackedTouch(phase, slot)
            }
        }
        InputCodec.MSG_INPUT_BATCH -> {
            var off = 2
            while (off + 2 <= frame.size) {
                val st = frame[off]
                val slen = frame[off + 1].toInt() and 0xFF
                off += 2
                if (off + slen > frame.size) break
                when (st) {
                    InputCodec.MSG_BUTTON -> {
                        if (slen >= 2) {
                            val btn = frame[off].toInt() and 0xFF
                            val down = frame[off + 1].toInt() != 0
                            if (btn in 0..2) {
                                val bit = 1 shl btn
                                udpTrackMouseMask =
                                    if (down) (udpTrackMouseMask or bit) else (udpTrackMouseMask and bit.inv())
                            }
                        }
                    }
                    InputCodec.MSG_TOUCH -> {
                        if (slen >= 2) {
                            applyTrackedTouch(
                                frame[off].toInt() and 0xFF,
                                frame[off + 1].toInt() and 0xFF,
                            )
                        }
                    }
                }
                off += slen
            }
        }
    }
}

private fun MainActivityV2.applyTrackedTouch(phase: Int, slot: Int) {
    when (phase) {
        InputCodec.TOUCH_DOWN, InputCodec.TOUCH_MOVE -> {
            if (slot in 0..9) udpTrackTouchMask = udpTrackTouchMask or (1 shl slot)
        }
        InputCodec.TOUCH_UP -> {
            if (slot in 0..9) udpTrackTouchMask = udpTrackTouchMask and (1 shl slot).inv()
        }
        InputCodec.TOUCH_CANCEL -> {
            if (slot == 255) {
                udpTrackTouchMask = 0
            } else if (slot in 0..9) {
                udpTrackTouchMask = udpTrackTouchMask and (1 shl slot).inv()
            }
        }
    }
}

internal fun MainActivityV2.pumpInputWrites(out: java.io.OutputStream) {
        com.tethrlink.net.KernelTune.tuneThread(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY)
        val batch = ArrayList<ByteArray>(16)
        val udpRtBatch = ArrayList<ByteArray>(16)
        val tcpBatch = ArrayList<ByteArray>(16)
        val wireBuf = java.io.ByteArrayOutputStream(256)
        while (true) {
            batch.clear()
            synchronized(inputOutLock) {
                while (batch.size < 16) {
                    val head = inputOutQueue.pollFirst() ?: break
                    batch.add(head)
                }
                if (batch.isEmpty()) {
                    inputPumpRunning = false
                    return
                }
            }
            try {
                // 当服务端支持带内 RUDP 输入且 P2P UDP 通道已打通时，实时触控/鼠标/滚轮帧
                // 直接走 P2P UDP（18ms 零队头阻塞），彻底绕开 VPN DERP TCP 64~300ms 卡顿；
                // 键盘/文本/系统控制帧继续走加密 TCP 通道，保证严格保序与机密性。
                val udp = if (canSendRealtimeInputOverUdp()) udpTransport else null
                if (udp != null) {
                    udpRtBatch.clear()
                    tcpBatch.clear()
                    var hasEdge = false
                    val prevTouchMask = udpTrackTouchMask
                    val prevMouseMask = udpTrackMouseMask
                    for (frame in batch) {
                        if (isRealtimeInputFrame(frame)) {
                            udpRtBatch.add(frame)
                            trackRealtimeInputFrame(frame)
                            if (!hasEdge && isEdgeRealtimeFrame(frame)) hasEdge = true
                        } else {
                            tcpBatch.add(frame)
                        }
                    }
                    val releasedAny =
                        ((prevTouchMask and udpTrackTouchMask.inv()) != 0) ||
                        ((prevMouseMask and udpTrackMouseMask.inv()) != 0)
                    val stateExtra = 0x8000 or
                        (udpTrackTouchMask and 0x03FF) or
                        ((udpTrackMouseMask and 0x07) shl 10)
                    if (udpRtBatch.isNotEmpty()) {
                        // 按单包载荷上限分组，每组恰好一个 UDP 报文（原子成败）：
                        // 避免一个大包拆成多报文后部分发出再失败，整批重走 TCP 导致点击/滚轮重复执行。
                        val failedRt = ArrayList<ByteArray>()
                        var s = 0
                        while (s < udpRtBatch.size) {
                            var e = s
                            var bytes = 0
                            while (e < udpRtBatch.size) {
                                val sz = udpRtBatch[e].size
                                if (e > s && bytes + sz > com.tethrlink.net.Rudp.MAX_CHUNK) break
                                bytes += sz
                                e++
                            }
                            val group = udpRtBatch.subList(s, e)
                            val lastGroup = e == udpRtBatch.size
                            val groupHasEdge = hasEdge && (group.any { isEdgeRealtimeFrame(it) })
                            if (!udp.sendInput(group, groupHasEdge, stateExtra, lastGroup && releasedAny)) {
                                failedRt.addAll(group)
                            }
                            s = e
                        }
                        // 仅把未发出的组无缝回退 TCP，绝不丢事件也不重发已发出的帧。
                        if (failedRt.isNotEmpty()) tcpBatch.addAll(0, failedRt)
                    }
                    if (tcpBatch.isEmpty()) continue
                } else {
                    tcpBatch.clear()
                    for (frame in batch) {
                        if (isRealtimeInputFrame(frame)) trackRealtimeInputFrame(frame)
                        tcpBatch.add(frame)
                    }
                }

                // sealInput 会推进 FrameCrypto 的 IV 计数器，而服务端按 IV 严格递增
                // 做防重放 —— 将当前积压的一批帧在同一把锁里顺序 seal 后一次 write+flush，
                // 减少系统调用与 TCP 小包分裂，同时保证 IV 严格单调。
                synchronized(inputWriteLock) {
                    if (tcpBatch.size == 1) {
                        out.write(sealInput(tcpBatch[0]))
                    } else {
                        wireBuf.reset()
                        for (frame in tcpBatch) {
                            wireBuf.write(sealInput(frame))
                        }
                        wireBuf.writeTo(out)
                    }
                    out.flush()
                }
            } catch (_: Exception) {
                // 写失败绝不能把视频带下水（视频才是产品，输入是附加）。
                synchronized(inputOutLock) {
                    inputOutQueue.clear()
                    pendingMove = null
                    udpTrackTouchMask = 0
                    udpTrackMouseMask = 0
                    inputPumpRunning = false
                }
                return
            }
        }
    }

    /** 软键盘当前是否真的显示（imeActive 只是用户意图；息屏/锁屏后系统会把手势隐藏的键盘收掉）。 */
internal fun MainActivityV2.isImeVisibleNow(): Boolean {
        val rect = android.graphics.Rect()
        imeEdit.getWindowVisibleDisplayFrame(rect)
        val root = imeEdit.rootView
        val rootH = (root?.height ?: 0).takeIf { it > 0 } ?: resources.displayMetrics.heightPixels
        return imeEdit.hasFocus() && (rootH - rect.bottom) > (rootH * 0.15).toInt()
    }

    /** 显示并聚焦平板软键盘（恢复 imeActive 状态）。 */
internal fun MainActivityV2.showImeKeyboard() {
        val imm = getSystemService(android.content.Context.INPUT_METHOD_SERVICE)
            as android.view.inputmethod.InputMethodManager
        imeActive = true
        imeForwarded = 0
        imeEdit.resetImeState()
        imeEdit.setText("")
        // 触摸模式下必须用 requestFocusFromTouch，否则焦点不落在
        // 视图上，IMM 会用 fallback 连接弹键盘（mServedView=null），
        // 输入法打的字根本到不了我们的 TextWatcher
        imeEdit.isFocusableInTouchMode = true
        imeEdit.requestFocusFromTouch()
        val show = {
            val shown = imm.showSoftInput(imeEdit, 0)
            android.util.Log.i("TethrLink",
                "ime show: shown=$shown focus=${imeEdit.hasFocus()} winToken=${imeEdit.windowToken != null}")
            shown
        }
        imeEdit.postDelayed({ if (!show()) imeEdit.postDelayed({ show() }, 400) }, 150)
    }

    /** 收起平板软键盘并清除 imeActive 状态。 */
internal fun MainActivityV2.hideImeKeyboard() {
        val imm = getSystemService(android.content.Context.INPUT_METHOD_SERVICE)
            as android.view.inputmethod.InputMethodManager
        imeActive = false
        imeEdit.clearFocus()
        imm.hideSoftInputFromWindow(imeEdit.windowToken, 0)
    }

    /** 开/关平板原生键盘（悬浮 ⌨ 与菜单按钮共用）。 */
internal fun MainActivityV2.toggleIme() {
        android.util.Log.i("TethrLink",
            "ime toggle: active=$imeActive visible=${isImeVisibleNow()}")
        // 以**实际可见性**为准：息屏/锁屏后 imeActive 可能仍为 true 但系统已隐藏键盘，
        // 此时点 ⌨ 应该重新弹出键盘，而不是逻辑上再"关闭"一次。
        if (imeActive && isImeVisibleNow()) {
            hideImeKeyboard()
        } else {
            showImeKeyboard()
        }
    }


    /**
     * 键盘桥：**只转发已经落定的文本**，不管输入法预编辑。
     *
     * 规则：`ed` 里 committedLength 之后的部分如果还是 composing（输入法
     * 正在拼、随时会被改写或丢弃），一个字符都不发；一旦落定（用户选了
     * 候选词、或者英文键盘直接上屏），就把落定区间逐字符发给电脑。
     * 输入框本身在每次转发后立刻清空并重置 imeForwarded —— 它只是个
     * 中转站，不需要留历史，留着反而会让退格和候选词的 diff 全部算错。
     */
/**
 * 整段 UTF-8 文本上屏（0x0A TextInput 帧），一次 commit 一个写锁一次 flush。
 *
 * 服务端对纯 ASCII 直接发按键；含非 ASCII 整串写剪贴板 + Shift+Insert 粘贴
 * （RustDesk Wayland 方案），并自带 1~2 秒防回环过滤，不会把这段文本再推回平板。
 */
internal fun MainActivityV2.sendImeText(text: String) {
    if (!canSendRemoteInput() || !imeActive || text.isEmpty()) return
    val frames = InputCodec.textInputFrames(text)
    if (frames.isEmpty()) return
    android.util.Log.i("TethrLink", "ime commitText -> '$text' (${text.length} chars, ${frames.size} frames)")
    enqueueDiscreteInputFrames(frames)
}

internal fun MainActivityV2.enqueueDiscreteInputFrames(frames: List<ByteArray>): Boolean {
    if (frames.isEmpty()) return false
    val out: java.io.OutputStream
    val startPump: Boolean
    synchronized(inputOutLock) {
        for (f in frames) inputOutQueue.addLast(f)
        trimInputQueueLocked()
        out = inputOutputStream ?: return false
        startPump = !inputPumpRunning
        if (startPump) inputPumpRunning = true
    }
    if (startPump) {
        ioScope.launch { pumpInputWrites(out) }
    }
    return true
}

/**
 * 原生多点触控批量上行（0x0D）：EDGE（DOWN/UP/CANCEL）直接保序入队，
 * 纯 MOVE 在一个显示刷新周期内按 slot 合并最新坐标，防止高频触屏塞满发送泵。
 */
internal fun MainActivityV2.dispatchTouchBatch(events: List<TouchWireEvent>) {
    if (events.isEmpty() || !canSendRemoteInput()) return
    if (inputOutputStream == null) return
    val nowNs = System.nanoTime()
    // 原生触控不能刷新 lastPointerInputAt，否则会触发 pointerKeepalive
    // 在手指操作期间周期性重发鼠标坐标，把指针从触摸节奏里拽回来。
    lastInputSentAtMs = android.os.SystemClock.elapsedRealtime()

    val hasEdge = events.any { it.phase != InputCodec.TOUCH_MOVE }
    val out: java.io.OutputStream
    val startPump: Boolean
    synchronized(inputOutLock) {
        if (hasEdge) {
            inputHandler.removeCallbacks(touchFlushRunnable)
            for (e in events) {
                if (e.slot in 0..31) {
                    pendingTouchMask = pendingTouchMask and (1 shl e.slot).inv()
                    pendingTouchSlots[e.slot] = null
                }
            }
            val batchItems = ArrayList<ByteArray>(Integer.bitCount(pendingTouchMask) + events.size)
            var m = pendingTouchMask
            while (m != 0) {
                val s = Integer.numberOfTrailingZeros(m)
                m = m and (m - 1)
                val stale = pendingTouchSlots[s]
                pendingTouchSlots[s] = null
                if (stale != null) {
                    batchItems.add(InputCodec.subTouchCompact(stale.phase, stale.slot, stale.x, stale.y))
                }
            }
            pendingTouchMask = 0
            touchThrottleDropped = false
            lastTouchEnqueuedAtNs = nowNs
            for (e in events) {
                batchItems.add(InputCodec.subTouchCompact(e.phase, e.slot, e.x, e.y))
            }
            for (f in InputCodec.inputBatchFrames(batchItems)) {
                inputOutQueue.addLast(f)
            }
        } else {
            for (e in events) {
                if (e.slot in 0..31) {
                    pendingTouchSlots[e.slot] = e
                    pendingTouchMask = pendingTouchMask or (1 shl e.slot)
                }
            }
            val elapsedNs = nowNs - lastTouchEnqueuedAtNs
            if (touchThrottleDropped || elapsedNs >= POINTER_MOTION_MIN_INTERVAL_NS) {
                lastTouchEnqueuedAtNs = nowNs
                touchThrottleDropped = false
                inputHandler.removeCallbacks(touchFlushRunnable)
                val batchItems = ArrayList<ByteArray>(Integer.bitCount(pendingTouchMask))
                var m = pendingTouchMask
                while (m != 0) {
                    val s = Integer.numberOfTrailingZeros(m)
                    m = m and (m - 1)
                    val e = pendingTouchSlots[s]
                    pendingTouchSlots[s] = null
                    if (e != null) {
                        batchItems.add(InputCodec.subTouchCompact(e.phase, e.slot, e.x, e.y))
                    }
                }
                pendingTouchMask = 0
                for (f in InputCodec.inputBatchFrames(batchItems)) {
                    inputOutQueue.addLast(f)
                }
            } else {
                touchThrottleDropped = true
                inputHandler.removeCallbacks(touchFlushRunnable)
                inputHandler.postDelayed(
                    touchFlushRunnable,
                    (POINTER_MOTION_MIN_INTERVAL_NS / 1_000_000L).coerceAtLeast(1L),
                )
            }
        }
        trimInputQueueLocked()
        out = inputOutputStream ?: return
        startPump = !inputPumpRunning
        if (startPump) inputPumpRunning = true
    }
    if (startPump) {
        ioScope.launch { pumpInputWrites(out) }
    }
}

/** 相对移动（跨屏鼠标锁定模式）：不做坐标合并、不随队列裁剪丢弃，逐段位移叠加到远端光标。 */
internal fun MainActivityV2.dispatchRelativeMotion(dx: Float, dy: Float) {
    if ((kotlin.math.abs(dx) < 1e-3f && kotlin.math.abs(dy) < 1e-3f) || !canSendRemoteInput()) return
    if (inputOutputStream == null) return
    lastInputSentAtMs = android.os.SystemClock.elapsedRealtime()
    val out: java.io.OutputStream
    val startPump: Boolean
    synchronized(inputOutLock) {
        inputOutQueue.addLast(InputCodec.motionRel(dx, dy))
        trimInputQueueLocked()
        out = inputOutputStream ?: return
        startPump = !inputPumpRunning
        if (startPump) inputPumpRunning = true
    }
    if (startPump) {
        ioScope.launch { pumpInputWrites(out) }
    }
}

/** 仅在队列超限时优先剔除可覆盖的纯移动帧，保护离散按键/触控边沿事件不被丢弃。 */
internal fun MainActivityV2.trimInputQueueLocked() {
    if (inputOutQueue.size <= INPUT_OUT_QUEUE_CAP) return
    val it = inputOutQueue.iterator()
    while (it.hasNext() && inputOutQueue.size > INPUT_OUT_QUEUE_CAP) {
        if (isCoalesceableMotionFrame(it.next())) it.remove()
    }
    while (inputOutQueue.size > INPUT_OUT_QUEUE_CAP * 2) {
        inputOutQueue.pollFirst()
    }
}

private fun isCoalesceableMotionFrame(frame: ByteArray): Boolean {
    if (frame.size < 2) return false
    val type = frame[0]
    if (type == InputCodec.MSG_MOTION) return true
    if (type == InputCodec.MSG_TOUCH && frame.size >= 3) {
        return frame[2].toInt() == InputCodec.TOUCH_MOVE
    }
    if (type == InputCodec.MSG_INPUT_BATCH && frame.size >= 5) {
        val sub = frame[2]
        if (sub == InputCodec.MSG_MOTION && frame.size == 8) return true
        if (sub == InputCodec.MSG_TOUCH && frame.size == 10 && frame[4].toInt() == InputCodec.TOUCH_MOVE) {
            return true
        }
    }
    return false
}

/** 批量 HID 按键点击（退格/Delete/Enter），进统一泵队列排队并在锁内顺序 seal。 */
internal fun MainActivityV2.sendImeKeyTaps(usage: Int, count: Int) {
    if (!canSendRemoteInput() || !imeActive || count <= 0) return
    val taps = count.coerceAtMost(64)
    val frames = ArrayList<ByteArray>(taps * 2)
    for (i in 0 until taps) {
        frames.add(InputCodec.keyHid(usage, true, 0))
        frames.add(InputCodec.keyHid(usage, false, 0))
    }
    enqueueDiscreteInputFrames(frames)
}

/**
 * 物理键 / IME sendKeyEvent 共用的 HID 转换发送。
 *
 * 除发送按键本身外，还会把事件 metaState 里携带、但还没显式发给远端的修饰键
 * 补成独立的 HID 修饰键帧（0xE0~0xE3），并在抬键后回收多余的修饰位：
 * - 有些平板 ROM 会先把 Ctrl/Alt 键事件吞掉，只在后续字母的 metaState 里带修饰位；
 * - 有些 ROM 的 ACTION_UP metaState 会丢修饰位，旧逻辑会让服务端自动按下的 Ctrl 卡住。
 * 显式发送后，Ctrl↓ → C↓ → C↑ → Ctrl↑ 始终完整且保序，组合键在外部键盘上稳定生效。
 */
internal fun MainActivityV2.enqueuePhysicalHidKey(ev: android.view.KeyEvent): Boolean {
    if (!canSendRemoteInput() || inputOutputStream == null) return false
    if (ev.action != android.view.KeyEvent.ACTION_DOWN &&
        ev.action != android.view.KeyEvent.ACTION_UP) {
        return false
    }
    if (ev.repeatCount > 0) return true
    val down = ev.action == android.view.KeyEvent.ACTION_DOWN
    val mapped = hidForKey(ev) ?: return false
    val (usage, mods) = mapped
    val want = mods and 0x0F
    val frames = ArrayList<ByteArray>(6)
    val modBitIdx = when (usage) {
        0xE0, 0xE4 -> 0
        0xE1, 0xE5 -> 1
        0xE2, 0xE6 -> 2
        0xE3, 0xE7 -> 3
        else -> -1
    }
    if (modBitIdx >= 0) {
        val bit = 1 shl modBitIdx
        frames.add(InputCodec.keyHid(usage, down, want))
        if (down) remoteModBits = remoteModBits or bit
        else remoteModBits = remoteModBits and bit.inv()
    } else if (down) {
        val missing = want and remoteModBits.inv()
        for (i in 0 until 4) {
            val bit = 1 shl i
            if ((missing and bit) != 0) {
                frames.add(InputCodec.keyHid(0xE0 + i, true, 0))
                remoteModBits = remoteModBits or bit
            }
        }
        frames.add(InputCodec.keyHid(usage, true, want))
    } else {
        frames.add(InputCodec.keyHid(usage, false, want))
        val stale = remoteModBits and want.inv()
        for (i in 0 until 4) {
            val bit = 1 shl i
            if ((stale and bit) != 0) {
                frames.add(InputCodec.keyHid(0xE0 + i, false, 0))
                remoteModBits = remoteModBits and bit.inv()
            }
        }
    }
    return enqueueDiscreteInputFrames(frames)
}

/** 物理键 / IME sendKeyEvent 共用的 HID 转换发送。 */
internal fun MainActivityV2.sendImeHidKey(ev: android.view.KeyEvent): Boolean =
    enqueuePhysicalHidKey(ev)

internal fun MainActivityV2.setupImeBridge() {
        // 预编辑与落定完全交给 ImeBridgeEditText 的自定义 InputConnection，
        // 不再用 TextWatcher diff（旧写法把组字中的拼音字母当英文发出去，且漏掉中文）。
        imeEdit.onCommitText = { text -> sendImeText(text) }
        imeEdit.onBackspace = { count -> sendImeKeyTaps(0x2A, count) }   // HID Backspace
        imeEdit.onForwardDelete = { count -> sendImeKeyTaps(0x4C, count) } // HID Delete
        imeEdit.onEnter = { sendImeKeyTaps(0x28, 1) }                       // HID Enter
        imeEdit.onImeKeyEvent = { ev -> sendImeHidKey(ev) }

        // 物理键盘（蓝牙键盘 / 平板外接）走 KeyEvent，IME 那条路完全收不到。
        // 这次全部转成 HID 用法码 —— 修饰键组合（Shift/Ctrl/Alt）才真正生效。
        imeEdit.setOnKeyListener { _, _, ev -> sendImeHidKey(ev) }
        kbBtn.setOnClickListener { toggleIme() }
    }

