package com.recomp.host

import android.content.Context
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.CursorAnchorInfo
import android.view.inputmethod.InputMethodManager

/**
 * Lightweight Android InputConnection -> Win32 IMM32 bridge (WP2.5).
 *
 * Replaces AGDK GameTextInput so desktop Win32 text fields (layer rename, brush size,
 * save dialogs) receive direct WM_IME_COMPOSITION / WM_CHAR events without fullscreen
 * Android extract editors obscuring the canvas.
 */
class Win32InputConnection(
    private val hostView: View,
) : BaseInputConnection(hostView, true) {

    interface NativeImeListener {
        fun onCommitText(text: String)
        fun onComposingText(text: String, cursorPos: Int)
        fun onFinishComposing()
        fun onBackspace(count: Int)
    }

    var listener: NativeImeListener? = null

    override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
        val str = text?.toString().orEmpty()
        if (str.isNotEmpty()) {
            listener?.onCommitText(str)
        }
        return super.commitText(text, newCursorPosition)
    }

    override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
        listener?.onComposingText(text?.toString().orEmpty(), newCursorPosition)
        return super.setComposingText(text, newCursorPosition)
    }

    override fun finishComposingText(): Boolean {
        listener?.onFinishComposing()
        return super.finishComposingText()
    }

    override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
        if (beforeLength > 0) {
            listener?.onBackspace(beforeLength)
        }
        return super.deleteSurroundingText(beforeLength, afterLength)
    }

    override fun sendKeyEvent(event: KeyEvent?): Boolean {
        if (event != null && event.action == KeyEvent.ACTION_DOWN && event.keyCode == KeyEvent.KEYCODE_DEL) {
            listener?.onBackspace(1)
        }
        return super.sendKeyEvent(event)
    }

    /**
     * Reports the Win32 logical caret rectangle so the Android floating IME candidate bar
     * tracks the active SAI 2 text input box.
     */
    fun updateCaretAnchor(leftPx: Float, topPx: Float, bottomPx: Float) {
        val imm = hostView.context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
            ?: return
        val info = CursorAnchorInfo.Builder()
            .setInsertionMarkerLocation(leftPx, topPx, bottomPx, bottomPx, CursorAnchorInfo.FLAG_HAS_VISIBLE_REGION)
            .build()
        imm.updateCursorAnchorInfo(hostView, info)
    }
}
