package com.recomp.host

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Rect
import android.os.Build
import android.os.Bundle
import android.view.Choreographer
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import java.util.concurrent.atomic.AtomicBoolean

/**
 * WP2.5 Route-B desktop host Activity shell (D-01: Restricted AGDK GameActivity track).
 *
 * Key "de-gamified" desktop behaviors:
 *  1. Event-driven presentation: zero continuous 60/120fps render loop while idle;
 *     `requestPresentFrame()` schedules a single Choreographer callback only when dirty.
 *  2. Custom `Win32InputConnection` (`fullEditor = false`, disabling GameTextInput).
 *  3. Edge-gesture exclusion for stylus strokes (`systemGestureExclusionRects`, API 29+).
 *  4. Mouse right-click / stylus secondary button suppression against Android KEYCODE_BACK,
 *     plus physical mouse hover, wheel (`AXIS_VSCROLL`/`AXIS_HSCROLL`), and `PointerIcon`.
 *  5. `LocaleShellController` with live `hudContext` (`createConfigurationContext`) and
 *     graceful `WM_CLOSE -> ExitProcess + SAF flush -> restart` locale switching.
 *
 * TODO(WP2.5-AGDK): Switch superclass to `com.google.androidgamesdk.GameActivity` once
 * AndroidX + Prefab `androidx.games:games-activity` AAR is enabled in Gradle dependencies.
 */
open class RecompGameActivity : Activity(), SurfaceHolder.Callback {

    lateinit var safDialogBridge: SafDialogBridge
        private set

    lateinit var localeController: LocaleShellController
        private set

    lateinit var hudContext: Context
        private set

    private var hostSurfaceView: SurfaceView? = null
    private var activeInputConnection: Win32InputConnection? = null
    private val presentScheduled = AtomicBoolean(false)
    private val surfaceReady = AtomicBoolean(false)

    private val frameCallback = Choreographer.FrameCallback {
        presentScheduled.set(false)
        if (surfaceReady.get()) {
            onEventDrivenPresent()
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        safDialogBridge = SafDialogBridge(this)
        localeController = LocaleShellController(this)
        hudContext = localeController.createHudContext()

        val sv = object : SurfaceView(this) {
            override fun onCheckIsTextEditor(): Boolean = true

            override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
                outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN
                outAttrs.inputType = EditorInfo.TYPE_CLASS_TEXT
                val ic = Win32InputConnection(this)
                activeInputConnection = ic
                return ic
            }
        }
        sv.isFocusable = true
        sv.isFocusableInTouchMode = true
        sv.holder.addCallback(this)
        sv.addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ ->
            applyEdgeGestureExclusion(v)
        }
        hostSurfaceView = sv
        setContentView(sv)
    }

    /**
     * Event-driven frame wakeup (called by Guest EndPaint / dirty-region notify).
     * Guarantees 0% idle render CPU when the desktop canvas is static.
     */
    fun requestPresentFrame() {
        if (!surfaceReady.get()) return
        if (presentScheduled.compareAndSet(false, true)) {
            runOnUiThread {
                Choreographer.getInstance().postFrameCallback(frameCallback)
            }
        }
    }

    protected open fun onEventDrivenPresent() {
        // Native surface present hook (WP2.2 ANativeWindow blit when native library is attached).
    }

    fun setWin32PointerIcon(androidIconType: Int) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.N) return
        val sv = hostSurfaceView ?: return
        runOnUiThread {
            sv.pointerIcon = PointerIcon.getSystemIcon(this, androidIconType)
        }
    }

    fun updateImeCaretAnchor(leftPx: Float, topPx: Float, bottomPx: Float) {
        runOnUiThread {
            activeInputConnection?.updateCaretAnchor(leftPx, topPx, bottomPx)
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        surfaceReady.set(true)
        requestPresentFrame()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        surfaceReady.set(true)
        requestPresentFrame()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceReady.set(false)
    }

    private fun applyEdgeGestureExclusion(view: View) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        val w = view.width
        val h = view.height
        if (w <= 0 || h <= 0) return
        val stripPx = (48f * resources.displayMetrics.density).toInt().coerceAtLeast(32)
        val bandH = (200f * resources.displayMetrics.density).toInt().coerceAtMost(h)
        val top = ((h - bandH) / 2).coerceAtLeast(0)
        view.systemGestureExclusionRects = listOf(
            Rect(0, top, stripPx.coerceAtMost(w), top + bandH),
            Rect((w - stripPx).coerceAtLeast(0), top, w, top + bandH),
        )
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        // Suppress mouse right-click / stylus secondary button mapped to Android BACK
        if (event.keyCode == KeyEvent.KEYCODE_BACK &&
            (event.source and (InputDevice.SOURCE_MOUSE or InputDevice.SOURCE_STYLUS)) != 0
        ) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        if ((ev.source and InputDevice.SOURCE_MOUSE) != 0 ||
            (ev.source and InputDevice.SOURCE_CLASS_POINTER) != 0
        ) {
            when (ev.actionMasked) {
                MotionEvent.ACTION_SCROLL -> {
                    val vScroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                    val hScroll = ev.getAxisValue(MotionEvent.AXIS_HSCROLL)
                    onMouseWheel(vScroll, hScroll, ev.x, ev.y, ev.eventTime)
                    return true
                }
                MotionEvent.ACTION_HOVER_MOVE -> {
                    onMouseHover(ev.x, ev.y, ev.eventTime)
                    return true
                }
            }
        }
        return super.dispatchGenericMotionEvent(ev)
    }

    protected open fun onMouseWheel(vScroll: Float, hScroll: Float, x: Float, y: Float, timeMs: Long) {}
    protected open fun onMouseHover(x: Float, y: Float, timeMs: Long) {}

    @Deprecated("Platform Activity result hook until WP2.5 AndroidX ActivityResultContracts migration")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (safDialogBridge.handleActivityResult(requestCode, resultCode, data)) {
            return
        }
        super.onActivityResult(requestCode, resultCode, data)
    }
}
