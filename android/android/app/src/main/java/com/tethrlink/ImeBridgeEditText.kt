package com.tethrlink

import android.content.Context
import android.util.AttributeSet
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.ExtractedText
import android.view.inputmethod.ExtractedTextRequest
import android.view.inputmethod.InputConnection
import android.widget.EditText

/**
 * 软键盘 IME 桥接输入框（参考 Moonlight / Termux / bVNC 的自定义 InputConnection 做法）。
 *
 * 为什么不靠 TextWatcher diff 原输入框文本：
 * 中文输入法在组字阶段反复调用 setComposingText 改写拼音串，随后再用候选词替换，
 * 有时还带没有 COMPOSING span 的中间态。TextWatcher 只能看到长度变化，一旦把
 * 未落定的拼音当成英文按键发出去，就会出现满屏乱跳的 m/s/k 与错位的汉字；
 * `ed.clear()` 还会重入回调打乱 IME 的游标假设。
 *
 * 这里直接把 InputConnection 的三个核心动词变成事件：
 *   · commitText            → 整段 UTF-8 发给远端（服务端非 ASCII 走剪贴板粘贴）；
 *   · setComposingText      → 只在内存里记住预编辑串（供 IME 查询），**不上屏也不发远端**；
 *   · deleteSurroundingText → 发 Backspace / Delete HID 按键。
 * 输入框本身永远保持空串，本地不留历史、不做 diff。
 */
class ImeBridgeEditText @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = android.R.attr.editTextStyle,
) : EditText(context, attrs, defStyleAttr) {

    var onCommitText: ((String) -> Unit)? = null
    var onBackspace: ((Int) -> Unit)? = null
    var onForwardDelete: ((Int) -> Unit)? = null
    var onEnter: (() -> Unit)? = null
    var onImeKeyEvent: ((KeyEvent) -> Boolean)? = null

    // 预编辑串保存在 View 上而不是 InputConnection 内：部分系统/中文输入法在等待候选
    // 期间会重建或重新绑定 InputConnection，若新连接查询到空串会误判组字已被取消，
    // 表现为「打字后不尽快选词，组字突然被中断/清空」。
    private var composingText: String = ""

    fun resetImeState() {
        composingText = ""
    }

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        super.onCreateInputConnection(outAttrs)
        // 布局里原来是 textVisiblePassword|textNoSuggestions，中文输入法在这个模式下
        // 会被迫切到英文直出。这里改回普通文本，让中文 IME 正常工作在我们的内存预编辑上。
        outAttrs.inputType = EditorInfo.TYPE_CLASS_TEXT or
            EditorInfo.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or
            EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_ACTION_DONE
        return ImeBridgeConnection(this)
    }

    private inner class ImeBridgeConnection(target: View) : BaseInputConnection(target, false) {
        // 仅用于给 IME 自己查询 getTextBeforeCursor / getExtractedText / delete 用，从不写进 EditText。
        private var composing: String
            get() = composingText
            set(value) { composingText = value }

        override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
            composingText = ""
            if (!text.isNullOrEmpty()) {
                onCommitText?.invoke(text.toString())
            }
            return true
        }

        override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
            composingText = text?.toString() ?: ""
            return true
        }

        override fun setComposingRegion(start: Int, end: Int): Boolean {
            // 预编辑区域没有可查询的本地文本，保持为空串即可，避免 IME 误以为远端已有未提交文本。
            composingText = ""
            return true
        }

        override fun finishComposingText(): Boolean {
            // 只丢弃预编辑串，**绝不把未选定的拼音/预编辑内容发到远端**。
            // 中文输入法在收起键盘、失焦、取消组字或替换候选前都可能调用 finishComposingText，
            // 之前这里把 composing 当提交发出去，导致半截拼音进入远端输入框；随后 IME 的
            // 清理动作又触发 deleteSurroundingText，把已经输入的内容一起删掉。
            composingText = ""
            return true
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            return deleteInternal(beforeLength, afterLength)
        }

        override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int): Boolean {
            return deleteInternal(beforeLength, afterLength)
        }

        private fun deleteInternal(beforeLength: Int, afterLength: Int): Boolean {
            val before = beforeLength.coerceAtLeast(0)
            val after = afterLength.coerceAtLeast(0)
            if (composing.isNotEmpty()) {
                // 删除的是预编辑区内部：只改内存串，不向远端发退格
                val cut = before.coerceAtMost(composing.length)
                composing = composing.dropLast(cut)
                return true
            }
            if (before > 0) onBackspace?.invoke(before.coerceAtMost(64))
            if (after > 0) onForwardDelete?.invoke(after.coerceAtMost(64))
            return true
        }

        override fun getTextBeforeCursor(n: Int, flags: Int): CharSequence {
            if (n <= 0 || composing.isEmpty()) return ""
            val start = (composing.length - n).coerceAtLeast(0)
            return composing.subSequence(start, composing.length)
        }

        override fun getTextAfterCursor(n: Int, flags: Int): CharSequence = ""
        override fun getSelectedText(flags: Int): CharSequence? = null

        // 默认 BaseInputConnection 从空 EditText 读取文本，中文输入法（搜狗/百度/系统输入法）
        // 在等待候选期间会通过 getExtractedText 重新同步编辑框内容；若拿到空串会认为组字
        // 已被宿主取消，从而突然中断/清空正在输入的拼音。这里返回内存中的预编辑串。
        override fun getExtractedText(request: ExtractedTextRequest?, flags: Int): ExtractedText {
            val et = ExtractedText()
            et.text = composing
            et.startOffset = 0
            et.partialStartOffset = -1
            et.partialEndOffset = -1
            et.selectionStart = composing.length
            et.selectionEnd = composing.length
            et.flags = 0
            return et
        }
        override fun setSelection(start: Int, end: Int): Boolean = true
        override fun beginBatchEdit(): Boolean = true
        override fun endBatchEdit(): Boolean = true
        override fun clearMetaKeyStates(states: Int): Boolean = true
        override fun reportFullscreenMode(enabled: Boolean): Boolean = false

        override fun sendKeyEvent(event: KeyEvent): Boolean {
            return onImeKeyEvent?.invoke(event) ?: super.sendKeyEvent(event)
        }

        override fun performEditorAction(actionCode: Int): Boolean {
            onEnter?.invoke()
            return true
        }
    }

    /** 供外部主动清空时保持状态一致（文本本来就恒为空）。 */
    override fun setText(text: CharSequence?, type: BufferType?) {
        super.setText("", type)
    }
}
