package com.recomp.host

import android.content.Context
import android.graphics.Matrix
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.CursorAnchorInfo
import android.view.inputmethod.InputMethodManager

/**
 * Lightweight Android InputConnection -> Win32 IMM32 bridge (WP2.4 / Appendix B.3.1).
 *
 * Uses `fullEditor = false` to disable Android's full-document Editable snapshot model
 * (avoiding GameTextInput's Chinese IME duplication/cursor drift bugs on large Win32 documents).
 */
class Win32InputConnection(
    private val hostView: View,
) : BaseInputConnection(hostView, false) {

    interface NativeImeListener {
        fun onSetComposingText(text: String, cursorPos: Int)
        fun onCommitText(text: String)
        fun onFinishComposing()
        fun onDeleteSurrounding(beforeLength: Int, afterLength: Int)
        fun onHardwareKeyEvent(event: KeyEvent)
    }

    var listener: NativeImeListener? = null

    override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
        listener?.onSetComposingText(text?.toString().orEmpty(), newCursorPosition)
        return true
    }

    override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
        val str = text?.toString().orEmpty()
        if (str.isNotEmpty()) {
            listener?.onCommitText(str)
        }
        return true
    }

    override fun finishComposingText(): Boolean {
        listener?.onFinishComposing()
        return true
    }

    override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
        if (beforeLength > 0 || afterLength > 0) {
            listener?.onDeleteSurrounding(beforeLength.coerceAtLeast(0), afterLength.coerceAtLeast(0))
        }
        return true
    }

    override fun sendKeyEvent(event: KeyEvent?): Boolean {
        if (event != null) {
            listener?.onHardwareKeyEvent(event)
        }
        return true
    }

    /**
     * Reports Win32 logical caret coordinates (scaled to SurfaceView physical pixels)
     * so Android's floating IME candidate bar tracks the active text field.
     */
    fun updateCaretAnchor(leftPx: Float, topPx: Float, bottomPx: Float) {
        val imm = hostView.context.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
            ?: return
        val info = CursorAnchorInfo.Builder()
            // Positional marker fields require an explicit local-to-screen
            // matrix; ours are already host-view physical pixels.
            .setMatrix(Matrix())
            .setInsertionMarkerLocation(leftPx, topPx, bottomPx, bottomPx, CursorAnchorInfo.FLAG_HAS_VISIBLE_REGION)
            .build()
        imm.updateCursorAnchorInfo(hostView, info)
    }
}
