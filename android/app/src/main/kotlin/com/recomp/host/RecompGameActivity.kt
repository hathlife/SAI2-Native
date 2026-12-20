package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.graphics.Rect
import android.os.Build
import android.os.Bundle
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection

/**
 * P0 host Activity skeleton for desktop x64 recompiled apps (Route B).
 *
 * Implements edge-gesture exclusion for stylus drawing, suppresses unintended Android
 * back-navigation from mouse right-click / stylus secondary button, and owns the
 * Win32InputConnection (IMM32) and SafDialogBridge (comdlg32/IFileDialog) bridges.
 *
 * TODO(WP2.5 / D-01): Switch superclass to AGDK `GameActivity` once AndroidX + Prefab
 * `androidx.games:games-activity` is enabled in Gradle dependencies.
 */
open class RecompGameActivity : Activity() {
    lateinit var safDialogBridge: SafDialogBridge
        private set

    private var imeSurfaceView: View? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        safDialogBridge = SafDialogBridge(this)

        val hostView = object : View(this) {
            override fun onCheckIsTextEditor(): Boolean = true

            override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
                outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN
                outAttrs.inputType = EditorInfo.TYPE_CLASS_TEXT
                return Win32InputConnection(this)
            }
        }
        hostView.isFocusable = true
        hostView.isFocusableInTouchMode = true
        hostView.addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ ->
            applyEdgeGestureExclusion(v)
        }
        imeSurfaceView = hostView
        setContentView(hostView)
    }

    /**
     * Exempt left/right screen edges from Android system back gesture so stylus strokes
     * starting near canvas borders are not stolen by navigation gestures.
     */
    private fun applyEdgeGestureExclusion(view: View) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        val w = view.width
        val h = view.height
        if (w <= 0 || h <= 0) return
        val stripPx = (48f * resources.displayMetrics.density).toInt().coerceAtLeast(32)
        // Android caps systemGestureExclusionRects at 200dp per edge; center around drawing band.
        val bandH = (200f * resources.displayMetrics.density).toInt().coerceAtMost(h)
        val top = ((h - bandH) / 2).coerceAtLeast(0)
        view.systemGestureExclusionRects = listOf(
            Rect(0, top, stripPx.coerceAtMost(w), top + bandH),
            Rect((w - stripPx).coerceAtLeast(0), top, w, top + bandH),
        )
    }

    /**
     * Suppress mouse right-click / stylus secondary button from being translated into Android BACK.
     */
    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_BACK &&
            (event.source and (InputDevice.SOURCE_MOUSE or InputDevice.SOURCE_STYLUS)) != 0
        ) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        return super.dispatchGenericMotionEvent(ev)
    }

    @Deprecated("Platform Activity result hook until WP2.5 AndroidX ActivityResultContracts migration")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (safDialogBridge.handleActivityResult(requestCode, resultCode, data)) {
            return
        }
        super.onActivityResult(requestCode, resultCode, data)
    }
}
