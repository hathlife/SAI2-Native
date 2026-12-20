package org.ra3native

import android.app.GameManager
import android.app.GameState
import android.app.NativeActivity
import android.content.Context
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.view.Display
import android.view.HapticFeedbackConstants
import android.view.KeyEvent
import android.view.PointerIcon
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.FrameLayout

// NativeActivity cannot show a soft keyboard on its own (its view is not a text editor), so a tiny invisible EditText
// provides the input connection and forwards every typed character / key to the native side.
open class MainActivity : NativeActivity() {
    private var edit: EditText? = null
    private var multicastLock: WifiManager.MulticastLock? = null
    private var shown: Boolean = false
    private var firstResume: Boolean = true

    override fun onCreate(savedInstanceState: Bundle?) {
        running = true
        running113 = this is MainActivity113
        hideSystemUi() // before the window is shown: the game's surface starts at the full screen size
        super.onCreate(savedInstanceState)
        hideSystemUi()
        hidePointer()
        window.decorView.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ -> sendViewSize() }
        // Wi-Fi drops broadcast/multicast packets unless a multicast lock is held: LAN games find each other by broadcast
        try {
            val wm = applicationContext.getSystemService(WIFI_SERVICE) as? WifiManager
            if (wm != null) {
                multicastLock = wm.createMulticastLock("ra3-lan").apply {
                    setReferenceCounted(false)
                    acquire()
                }
            }
        } catch (_: Exception) {
        }
    }

    // the game draws its own cursor (the game's cursors, like on the PC): no system mouse arrow on top of it.
    // The decor view's pointer icon applies wherever its children do not set their own.
    private fun hidePointer() {
        try {
            val none = PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL)
            val decor = window.decorView
            decor.pointerIcon = none
            setPointerIconAll(decor, none)
        } catch (_: Exception) {
        }
    }

    // full screen without the status and navigation bars (as the launcher); a swipe from the edge shows them for a moment
    @Suppress("DEPRECATION")
    internal fun hideSystemUi() {
        try {
            val w = window
            w.addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN)
            val d = w.decorView
            d.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                )
            if (Build.VERSION.SDK_INT >= 30) {
                w.setDecorFitsSystemWindows(false)
                val c = w.insetsController
                if (c != null) {
                    c.hide(WindowInsets.Type.systemBars())
                    c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                }
            }
        } catch (_: Exception) {
        }
    }

    // a short buzz for an on-screen button (called from native code via JNI GetMethodID("haptic", "()V"))
    @Suppress("DEPRECATION")
    fun haptic() {
        runOnUiThread {
            try {
                window.decorView.performHapticFeedback(
                    HapticFeedbackConstants.VIRTUAL_KEY,
                    HapticFeedbackConstants.FLAG_IGNORE_VIEW_SETTING
                )
            } catch (_: Exception) {
            }
        }
    }

    // Android 13+: tell the system a game is being played (and loading at first); some phones raise the clocks for it
    internal fun gameState(loading: Boolean) {
        if (Build.VERSION.SDK_INT < 33) return
        try {
            val gm = getSystemService(Context.GAME_SERVICE) as? GameManager
            gm?.setGameState(GameState(loading, GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE))
        } catch (_: Throwable) {
        }
    }

    override fun onResume() {
        super.onResume()
        hideSystemUi()
        gameState(firstResume)
        if (firstResume) {
            firstResume = false
            window.decorView.postDelayed({ gameState(false) }, 25000L) // (loading: about the first 25 s)
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            hideSystemUi()
            hidePointer() // (back from another app or the keyboard; views added later: the keyboard's text field)
            window.decorView.post { sendViewSize() }
        }
        if (hasFocus && captureMouse()) {
            val d = window.decorView
            d.post {
                try {
                    d.requestPointerCapture()
                } catch (_: Exception) {
                }
            }
        }
    }

    // Mouse capture (launcher: Controls -> MOUSE CAPTURE): the game takes the mouse, the system cursor goes away and the
    // game's own cursor follows the mouse's motion. AUTO: in Samsung DeX or on an external screen, where the system
    // cursor stayed over the game and drifted from the game's (#20). The capture ends when the game loses focus.
    private fun captureMouse(): Boolean {
        val mode = getSharedPreferences("launcher", MODE_PRIVATE).getInt("mouse_capture", 0)
        if (mode == 1) return true
        if (mode == 2) return false
        try {
            @Suppress("DEPRECATION")
            val dsp = if (Build.VERSION.SDK_INT >= 30) display else windowManager.defaultDisplay
            if (dsp != null && dsp.displayId != Display.DEFAULT_DISPLAY) return true
        } catch (_: Throwable) {
        }
        try {
            val c = resources.configuration
            val v = c.javaClass.getField("semDesktopModeEnabled").getInt(c)
            val on = c.javaClass.getField("SEM_DESKTOP_MODE_ENABLED").getInt(null)
            if (v == on) return true
        } catch (_: Throwable) {
        }
        return false
    }

    // the size that touch and mouse coordinates come in: the native side compares it with the picture's surface
    private fun sendViewSize() {
        val d = window.decorView
        if (d.width > 0) {
            try {
                nativeViewSize(d.width, d.height)
            } catch (_: Throwable) {
                // before the natives are registered
            }
        }
    }

    // called from native code via JNI GetMethodID("toggleKeyboard", "()V")
    @Suppress("DEPRECATION")
    fun toggleKeyboard() {
        runOnUiThread {
            val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return@runOnUiThread
            var field = edit
            if (field == null) {
                field = EditText(this@MainActivity).apply {
                    alpha = 0.01f
                    inputType = (
                        InputType.TYPE_CLASS_TEXT
                            or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                            or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
                        )
                    imeOptions = (
                        EditorInfo.IME_ACTION_DONE
                            or EditorInfo.IME_FLAG_NO_EXTRACT_UI
                            or EditorInfo.IME_FLAG_NO_FULLSCREEN
                        )
                    addTextChangedListener(object : TextWatcher {
                        override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
                        override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {
                            if (s == null) return
                            var i = start
                            while (i < start + count && i < s.length) {
                                nativeChar(s[i].code)
                                i++
                            }
                        }

                        override fun afterTextChanged(e: Editable?) {
                            if (e != null && e.isNotEmpty()) e.clear()
                        }
                    })
                    setOnKeyListener { _, keyCode, ev ->
                        if (keyCode == KeyEvent.KEYCODE_BACK) return@setOnKeyListener false
                        // volume keys belong to the system
                        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP
                            || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
                            || keyCode == KeyEvent.KEYCODE_VOLUME_MUTE
                        ) {
                            return@setOnKeyListener false
                        }
                        if (ev.action == KeyEvent.ACTION_DOWN || ev.action == KeyEvent.ACTION_UP) {
                            nativeKey(keyCode, ev.action == KeyEvent.ACTION_DOWN)
                        }
                        true
                    }
                    setOnEditorActionListener { _, _, _ ->
                        nativeKey(KeyEvent.KEYCODE_ENTER, true)
                        nativeKey(KeyEvent.KEYCODE_ENTER, false)
                        true
                    }
                }
                edit = field
                addContentView(field, FrameLayout.LayoutParams(8, 8))
            }
            if (!shown) {
                field.visibility = View.VISIBLE
                field.requestFocus()
                imm.showSoftInput(field, InputMethodManager.SHOW_FORCED)
                shown = true
            } else {
                imm.hideSoftInputFromWindow(field.windowToken, 0)
                field.clearFocus()
                field.visibility = View.GONE // otherwise it keeps the focus and swallows hardware keys
                shown = false
            }
        }
    }

    companion object {
        @JvmField
        @Volatile
        var running: Boolean = false // the game runs in this process (the launcher then just brings it back)

        @JvmField
        @Volatile
        var running113: Boolean = false // ... and it is the Steam build (MainActivity113)

        // registered from native code via RegisterNatives on org/ra3native/MainActivity
        @JvmStatic
        external fun nativeChar(codeUnit: Int)

        @JvmStatic
        external fun nativeKey(androidKey: Int, down: Boolean)

        @JvmStatic
        external fun nativeViewSize(w: Int, h: Int)

        private fun setPointerIconAll(v: View, icon: PointerIcon?) {
            v.pointerIcon = icon
            if (v is ViewGroup) {
                for (i in 0 until v.childCount) {
                    setPointerIconAll(v.getChildAt(i), icon)
                }
            }
        }
    }
}
