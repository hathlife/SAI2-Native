package org.ra3native

import android.animation.ValueAnimator
import android.app.Activity
import android.app.AlertDialog
import android.app.GameManager
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.graphics.Bitmap
import android.graphics.BitmapShader
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.LinearGradient
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.net.Uri
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.GLES20
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.os.storage.StorageManager
import android.os.storage.StorageVolume
import android.provider.Settings
import android.text.TextUtils
import android.util.DisplayMetrics
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.view.Window
import android.view.WindowManager
import android.view.animation.DecelerateInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import org.json.JSONObject
import java.io.BufferedOutputStream
import java.io.BufferedReader
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.FileReader
import java.io.InputStreamReader
import java.io.RandomAccessFile
import java.net.HttpURLConnection
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.util.ArrayDeque
import java.util.Locale
import java.util.Random
import java.util.regex.Pattern
import java.util.zip.ZipFile
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

// Start screen: settings in the style of the game's menus, then launches the game (MainActivity).
// Settings go to <app data>/launcher.cfg, which the native side reads at start.
class LauncherActivity : Activity() {
    internal lateinit var prefs: SharedPreferences
    internal lateinit var condensed: Typeface
    internal lateinit var condensedBold: Typeface
    private lateinit var langValue: TextView
    private lateinit var modValue: TextView
    private lateinit var gameText: TextView
    private lateinit var playButton: TextView
    private lateinit var warnText: TextView
    private lateinit var statusText: TextView

    // mods: "<folder>/<file>.skudef" under the Mods folder of the game folder; "" = the game without a mod
    private val mods = ArrayList<String>()
    private var backdrop: Backdrop? = null
    @Volatile
    private var busy: Boolean = false
    private var languages = ArrayList<String>()
    private var gamePath: String = ""
    private lateinit var rootView: FrameLayout
    internal var padEditor: GamepadEditor? = null // the gamepad set-up while it is open

    private val tabPages = arrayOfNulls<LinearLayout>(TABS.size)
    private val tabLabels = arrayOfNulls<TextView>(TABS.size)
    private val resetters = ArrayList<MutableList<() -> Unit>>()
    private var curReset: MutableList<() -> Unit>? = null // the tab being built: how to put its options back to their defaults
    private var tabIndicator: View? = null
    private lateinit var tabRow: LinearLayout
    private lateinit var optScroll: ScrollView
    private var curTab: Int = -1

    private var filesOk: Boolean = false
    private var checkGen: Int = 0

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (MainActivity.running) { // the game is already running in this process: go back to it
            startActivity(
                Intent(this, if (MainActivity.running113) MainActivity113::class.java else MainActivity::class.java)
                    .addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT)
            )
            finish()
            return
        }
        requestWindowFeature(Window.FEATURE_NO_TITLE)
        @Suppress("DEPRECATION")
        window.setFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN, WindowManager.LayoutParams.FLAG_FULLSCREEN)
        prefs = getSharedPreferences("launcher", MODE_PRIVATE)
        condensed = Typeface.create("sans-serif-condensed", Typeface.NORMAL)
        condensedBold = Typeface.create("sans-serif-condensed", Typeface.BOLD)
        gamePath = prefs.getString("gamepath", "") ?: ""
        if (gamePath.isEmpty()) gamePath = readText(File(filesDir, "gamepath.txt")).trim()
        buildUi()
        checkUpdate()
    }

    // At the start: is there a newer stable release on GitHub? (SYSTEM > CHECK FOR UPDATES; test builds do not ask.)
    // Silent when offline or GitHub does not answer; at most every 6 hours, and a skipped version is not offered again.
    private fun checkUpdate() {
        val cur = BuildConfig.VERSION_NAME
        if (!prefs.getBoolean("update_check", true) || !cur.matches(Regex("\\d+(\\.\\d+){1,2}"))) return
        if (System.currentTimeMillis() - prefs.getLong("update_checked_at", 0L) < 6L * 3600L * 1000L) return
        Thread({
            try {
                val c = URL("https://api.github.com/repos/blackorange-sketch/RA3-Native/releases/latest")
                    .openConnection() as HttpURLConnection
                c.connectTimeout = 5000
                c.readTimeout = 5000
                c.setRequestProperty("Accept", "application/vnd.github+json")
                if (c.responseCode != 200) return@Thread
                val sb = StringBuilder()
                BufferedReader(InputStreamReader(c.inputStream, Charsets.UTF_8)).use { r ->
                    while (true) {
                        val line = r.readLine() ?: break
                        sb.append(line).append('\n')
                    }
                }
                val o = JSONObject(sb.toString())
                val tag = o.optString("tag_name", "")
                val v = if (tag.startsWith("v")) tag.substring(1) else tag
                val url = o.optString("html_url", "https://github.com/blackorange-sketch/RA3-Native/releases/latest")
                val notes = o.optString("body", "")
                prefs.edit().putLong("update_checked_at", System.currentTimeMillis()).apply()
                if (!newerVersion(v, cur) || v == (prefs.getString("update_skip", "") ?: "")) return@Thread
                runOnUiThread { showUpdate(v, cur, url, notes) }
            } catch (_: Exception) {
            }
        }, "update-check").start()
    }

    private fun showUpdate(v: String, cur: String, url: String, notes: String) {
        if (isFinishing || isDestroyed) return
        // the first lines of the release notes, without the Markdown marks
        val brief = StringBuilder()
        var lines = 0
        for (l in notes.split("\n")) {
            var t = l.replace(Regex("[#*`_>|]"), "")
                .replace(Regex("\\[([^\\]]*)\\]\\([^)]*\\)"), "$1")
                .trim()
            if (t.isEmpty() || t.startsWith("---")) continue
            if (t.startsWith("- ")) t = "•  ${t.substring(2)}"
            brief.append(t).append('\n')
            if (++lines >= 8) break
        }
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Update available: v$v")
            .setMessage("You have v$cur.\n\n${brief.toString().trim()}")
            .setPositiveButton("DOWNLOAD") { _, _ ->
                try {
                    startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)))
                } catch (_: Exception) {
                }
            }
            .setNeutralButton("SKIP THIS VERSION") { _, _ ->
                prefs.edit().putString("update_skip", v).apply()
            }
            .setNegativeButton("LATER", null)
            .show()
    }

    override fun onResume() {
        super.onResume()
        if (!::prefs.isInitialized) return
        refreshGame()
        // first start: settings suggested for the GPU (once; again from GRAPHICS > RECOMMENDED SETTINGS)
        if (!prefs.getBoolean("auto_setup_done", false)) {
            Handler(Looper.getMainLooper()).postDelayed({ autoSetup(false) }, 900L)
        }
        hideSystemUi()
        backdrop?.setRunning(true)
    }

    override fun onPause() {
        super.onPause()
        backdrop?.setRunning(false) // no animation behind the game or another app
    }

    @Suppress("DEPRECATION")
    private fun hideSystemUi() {
        window.decorView.systemUiVisibility = (
            View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            )
    }

    internal fun dp(v: Float): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, resources.displayMetrics).toInt()

    private fun hasStorage(): Boolean =
        Build.VERSION.SDK_INT < 30 || Environment.isExternalStorageManager()

    // ---------------------------------------------------------------- UI
    // options in tabs; toggles switch with a tap anywhere on their row, percent values are sliders
    private fun buildUi() {
        val root = FrameLayout(this)
        rootView = root
        val bd = Backdrop(this)
        backdrop = bd
        root.addView(bd, FrameLayout.LayoutParams(-1, -1))

        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(dp(28f), dp(14f), dp(28f), dp(22f))
        }
        root.addView(row, FrameLayout.LayoutParams(-1, -1))

        // left: title and main buttons
        val left = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        row.addView(left, LinearLayout.LayoutParams(0, -1, 1f))

        left.addView(label("COMMAND & CONQUER", 11f, TEXT_DIM, true, 0.3f))
        val title = label("RED ALERT 3", 34f, RED, true, 0.04f).apply {
            isSingleLine = true
            setShadowLayer(dp(10f).toFloat(), 0f, dp(2f).toFloat(), 0xcc000000.toInt())
        }
        left.addView(title)
        val sub = label(if (BuildConfig.STEAM) "NATIVE  •  ANDROID  •  STEAM" else "NATIVE  •  ANDROID", 10f, YELLOW, true, 0.35f).apply {
            setPadding(dp(2f), dp(2f), 0, dp(12f))
        }
        left.addView(sub)

        playButton = menuButton("PLAY", true).apply { setOnClickListener { play() } }
        left.addView(playButton, buttonLp())
        setPlayEnabled(false)
        val folder = menuButton("GAME FOLDER", false).apply { setOnClickListener { chooseFolder() } }
        left.addView(folder, buttonLp())
        val exit = menuButton("EXIT", false).apply { setOnClickListener { finishAndRemoveTask() } }
        left.addView(exit, buttonLp())

        left.addView(View(this), LinearLayout.LayoutParams(1, 0, 1f))
        gameText = label("", 10f, TEXT_DIM, false, 0f)
        left.addView(gameText)
        left.addView(label(versionLabel(), 9f, 0xff6b7176.toInt(), false, 0.2f))

        // right: settings panel
        val panel = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = PanelDrawable()
            setPadding(dp(16f), dp(10f), dp(16f), dp(10f))
        }
        val plp = LinearLayout.LayoutParams(dp(350f), -1).apply { leftMargin = dp(24f) }
        row.addView(panel, plp)

        // tabs, with a red bar sliding under the chosen one
        tabRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        for (i in TABS.indices) {
            val k = i
            val tl = label(TABS[i], 12f, TEXT_DIM, true, 0.15f).apply {
                gravity = Gravity.CENTER
                setPadding(0, dp(7f), 0, dp(7f))
                background = rowBg()
                setOnClickListener { selectTab(k, true) }
            }
            tabLabels[i] = tl
            tabRow.addView(tl, LinearLayout.LayoutParams(0, -2, 1f))
        }
        panel.addView(tabRow, LinearLayout.LayoutParams(-1, -2))
        val bar = FrameLayout(this)
        val rule = View(this).apply { setBackgroundColor(0x66d0161a) }
        bar.addView(rule, FrameLayout.LayoutParams(-1, dp(1f), Gravity.BOTTOM))
        tabIndicator = View(this).apply { setBackgroundColor(RED) }
        bar.addView(tabIndicator, FrameLayout.LayoutParams(0, dp(3f), Gravity.BOTTOM))
        panel.addView(bar, LinearLayout.LayoutParams(-1, dp(3f)))
        // the bar follows the tab once the row knows its size (and after a size change)
        tabRow.addOnLayoutChangeListener { _, l, _, r, _, ol, _, or, _ ->
            if (r - l != or - ol) placeIndicator(false)
        }

        optScroll = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_NEVER
        }
        val pages = FrameLayout(this)
        optScroll.addView(pages)
        panel.addView(optScroll, LinearLayout.LayoutParams(-1, 0, 1f))
        for (i in TABS.indices) {
            val pg = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(0, dp(6f), 0, dp(6f))
                visibility = View.GONE
            }
            pages.addView(pg, FrameLayout.LayoutParams(-1, -2))
            tabPages[i] = pg
            resetters.add(ArrayList())
        }

        // GAME
        var pg = tabPages[0]!!
        curReset = resetters[0]
        langValue = chooserRow(
            pg,
            "INTERFACE LANGUAGE",
            "Language files found in the game folder (tap the name for the list)",
            ::stepLanguage,
            ::pickLanguage
        )
        modValue = chooserRow(
            pg,
            "MOD",
            "Mods in the Mods folder of the game folder (copy them there from Documents/Red Alert 3/Mods)",
            ::stepMod,
            ::pickMod
        )
        showMod()
        toggleRow(pg, "CUTSCENES", "Intro, briefings and campaign videos", "cutscenes", true)
        warnText = label("", 10f, YELLOW, false, 0f).apply { setPadding(0, dp(8f), 0, 0) }
        pg.addView(warnText)

        // CONTROLS
        pg = tabPages[1]!!
        curReset = resetters[1]
        sliderRow(pg, "HUD SIZE", "Enlarges the minimap, build menu and other corner panels", "ui_scale", UI_SCALES, 110)
        sliderRow(pg, "BUTTON SIZE", "Size of the on-screen hotkey buttons", "button_size", intArrayOf(80, 90, 100, 110, 120, 130, 140, 150, 160, 180, 200), 100)
        sliderRow(pg, "BUTTON OPACITY", "How solid the on-screen buttons are (lower: more of the map shows through)", "button_opacity", intArrayOf(30, 40, 50, 60, 70, 80, 90, 100), 100)
        sliderRow(pg, "CAMERA ROTATION", "How fast a two-finger drag turns the camera", "rotate_speed", intArrayOf(100, 200, 300, 400, 500, 600, 700, 800, 900, 1000), 300)
        toggleRow(pg, "DRAG THE MAP", "Swipe moves the map under your finger (off: swipe moves the camera, like the mouse)", "pan_invert", false)
        listRow(
            pg,
            "TOUCH CONTROLS",
            "GESTURES: tap clicks where you touch, swipe scrolls  •  TOUCHPAD: the finger moves a cursor like on a laptop (tap clicks, hold or tap-and-drag selects, two fingers scroll and zoom, three turn the camera)",
            "touch_mode",
            arrayOf("GESTURES", "TOUCHPAD"),
            intArrayOf(0, 1),
            0
        )
        listRow(
            pg,
            "MOUSE CAPTURE",
            "The game takes the mouse: no system cursor, the game's cursor follows the mouse. AUTO: in Samsung DeX or on an external screen. Switch apps with Alt+Tab or the taskbar while it is on",
            "mouse_capture",
            arrayOf("AUTO", "ON", "OFF"),
            intArrayOf(0, 1, 2),
            0
        )
        sliderRow(pg, "MOUSE SPEED", "How fast a captured mouse moves the cursor (without the capture the system sets it)", "mouse_speed", intArrayOf(25, 50, 75, 100, 125, 150, 175, 200, 250, 300, 400), 100)
        toggleRow(pg, "BUTTON VIBRATION", "A short buzz when an on-screen button is pressed", "button_haptics", true)
        toggleRow(pg, "HIDE BUTTONS WITH MOUSE / GAMEPAD", "The on-screen buttons hide while a mouse or gamepad is used, and come back with the next touch", "hide_buttons", true)
        sliderRow(pg, "CURSOR SPEED", "How fast the gamepad stick and the touchpad move the cursor", "cursor_speed", intArrayOf(25, 50, 75, 100, 125, 150, 175, 200, 250, 300), 100)
        listRow(
            pg,
            "STICK RESPONSE",
            "How the gamepad stick moves the cursor. NORMAL: precise near the centre, builds up speed, fastest when held at the edge  •  SOFT: slower and gentler  •  SHARP: full speed at once",
            "stick_response",
            arrayOf("SOFT", "NORMAL", "SHARP"),
            intArrayOf(0, 1, 2),
            1
        )
        sliderRow(pg, "GAMEPAD MAP SCROLL", "How fast the gamepad stick scrolls the map", "pad_pan_speed", intArrayOf(50, 75, 100, 125, 150, 175, 200), 100)
        val padRow = optionRow(pg, "GAMEPAD", "Buttons and sticks of a connected gamepad: what each one does (a mouse and a keyboard work as on a PC)")
        val setUp = arrow("SET UP  ▶").apply { setOnClickListener { openGamepad() } }
        padRow.addView(setUp)

        // GRAPHICS
        pg = tabPages[2]!!
        curReset = resetters[2]
        listRow(
            pg,
            "RENDER RESOLUTION",
            "The game renders at this share of the screen height, the upscaler enlarges it (lower: faster and cooler). With the Vulkan renderer only the 3D is scaled: menus and the sidebar stay sharp. AUTO: picked at each start from the GPU clock the phone allows. GAME SETTING: the resolution in the game's options",
            "render_scale",
            arrayOf("GAME SETTING", "AUTO", "100%", "85%", "75%", "67%", "50%"),
            intArrayOf(0, -1, 100, 85, 75, 67, 50),
            0
        )
        listRow(
            pg,
            "UPSCALER",
            "How the picture is enlarged to the screen: SGSR (made for Snapdragon, sharp, cheap), FSR 1 (AMD, two passes), BILINEAR (soft)",
            "upscaler",
            arrayOf("BILINEAR", "SGSR", "FSR 1"),
            intArrayOf(0, 1, 2),
            1
        )
        toggleRow(pg, "FRAME PACING", "Every frame stays on the screen for the same time, as with V-sync on a PC: steadier motion at 30 FPS. Off: each frame shows as soon as it is ready", "frame_pacing", true)
        toggleRow(pg, "ANTI-ALIASING (FXAA)", "Smooths the jagged edges of units, buildings and terrain. Only the 3D: the interface and text stay sharp. One light pass on the GPU", "fxaa", false)
        toggleRow(pg, "WIDE SCREEN", "The game fills the whole screen instead of 16:9 (more of the map, buttons on top)", "wide_screen", false)
        toggleRow(pg, "VULKAN RENDERER", "Experimental: draws with Vulkan instead of OpenGL ES (off: OpenGL ES)", "vulkan", vulkanDefault())
        toggleRow(pg, "FAST SHADERS", "Lower precision in pixel shaders: faster on Mali and weaker GPUs, rare visual glitches", "fast_shaders", false)
        toggleRow(pg, "PERFORMANCE OVERLAY", "Frame time, GPU time, GPU clock, battery and temperatures under the FPS counter", "perf_overlay", false)
        val recRow = optionRow(pg, "RECOMMENDED SETTINGS", "Renderer, render resolution and upscaler suggested for this phone's GPU")
        val recBtn = arrow("CHECK  ▶").apply { setOnClickListener { autoSetup(true) } }
        recRow.addView(recBtn)

        // SYSTEM
        pg = tabPages[3]!!
        curReset = resetters[3]
        toggleRow(pg, "CHECK FOR UPDATES", "At the start, looks for a new stable version on GitHub and offers to download it", "update_check", true)
        toggleRow(
            pg,
            "LOG FILE",
            "Writes /sdcard/${if (BuildConfig.STEAM) "ra3_native_steam.log" else "ra3_native.log"} for bug reports, and a short copy, ${if (BuildConfig.STEAM) "ra3_native_steam_short.log" else "ra3_native_short.log"} (a few KB: settings, speed, frame pacing, errors)",
            "log",
            logDefault()
        )

        for (i in TABS.indices) {
            if (resetters[i].isNotEmpty()) resetButton(tabPages[i]!!, i)
        }
        curReset = null

        statusText = label("", 10f, YELLOW, true, 0.15f)
        val slp = FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM or Gravity.LEFT).apply {
            leftMargin = dp(28f)
            bottomMargin = dp(14f)
        }
        root.addView(statusText, slp)

        setContentView(root)
        selectTab(prefs.getInt("tab", 0), false)
        animateIn(left, panel)
    }

    // the screen comes together: the title and buttons slide in one after another, the panel from the right
    private fun animateIn(left: LinearLayout, panel: View) {
        val di = DecelerateInterpolator(2f)
        for (i in 0 until left.childCount) {
            val c = left.getChildAt(i)
            c.alpha = 0f
            c.translationX = -dp(40f).toFloat()
            c.animate().alpha(1f).translationX(0f).setStartDelay(80L + 55L * i).setDuration(420L).setInterpolator(di).start()
        }
        panel.alpha = 0f
        panel.translationX = dp(70f).toFloat()
        panel.animate().alpha(1f).translationX(0f).setStartDelay(160L).setDuration(520L).setInterpolator(di).start()
    }

    // Adreno 7xx and newer (Snapdragon 8 Gen 1 and later): Vulkan with the 3D at 85% (interface sharp), SGSR; older Adreno,
    // Mali / Immortalis, PowerVR, Xclipse: OpenGL ES (the Vulkan renderer is tested on Adreno only) at 75%, SGSR
    private fun autoSetup(asked: Boolean) {
        Thread {
            val gpu = gpuName()
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                prefs.edit().putBoolean("auto_setup_done", true).apply()
                var vk = false
                var scale = 75
                val up = 1
                val why: String
                val m = Pattern.compile("Adreno[^0-9]*([0-9]{3})").matcher(gpu)
                if (m.find()) {
                    val n = m.group(1)!!.toInt()
                    when {
                        n >= 800 -> {
                            vk = true
                            scale = 100
                            why = "a very fast Adreno: Vulkan, full resolution"
                        }
                        n >= 700 -> {
                            vk = true
                            scale = -1
                            why = "a fast Adreno: Vulkan, the 3D's resolution picked at each start from the GPU clock the phone allows, menus sharp"
                        }
                        n >= 600 -> {
                            scale = 75
                            why = "an Adreno 600-series: OpenGL ES at 75%"
                        }
                        else -> {
                            scale = 67
                            why = "an older Adreno: OpenGL ES at 67%"
                        }
                    }
                } else if (gpu.isEmpty()) {
                    why = "the GPU could not be read: OpenGL ES at 75%"
                } else {
                    why = "not an Adreno (the Vulkan renderer is tested on Adreno only): OpenGL ES at 75%"
                }
                val fvk = vk
                val fscale = scale
                val msg = (
                    "GPU: ${gpu.ifEmpty { "unknown" }}\n\nSuggested for $why:\n\n"
                        + "•  RENDERER: ${if (vk) "VULKAN" else "OPENGL ES"}\n"
                        + "•  RENDER RESOLUTION: ${if (scale < 0) "AUTO" else "$scale%"}\n"
                        + "•  UPSCALER: SGSR\n\nEverything can be changed later in GRAPHICS."
                    )
                AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("RECOMMENDED SETTINGS")
                    .setMessage(msg)
                    .setPositiveButton("APPLY") { _, _ ->
                        prefs.edit().putBoolean("vulkan", fvk).putInt("render_scale", fscale).putInt("upscaler", up).apply()
                        status("RECOMMENDED SETTINGS APPLIED", YELLOW)
                        recreate()
                    }
                    .setNegativeButton(if (asked) "CANCEL" else "KEEP MINE", null)
                    .show()
            }
        }.start()
    }

    // what may hold the GPU's clock down, for the log: battery saver, the thermal status, Android's game mode, charge
    private fun deviceState(): String {
        val b = StringBuilder()
        try {
            val pm = getSystemService(POWER_SERVICE) as? PowerManager
            if (pm != null) {
                b.append("battery saver ").append(if (pm.isPowerSaveMode) "ON" else "off")
                val ts = arrayOf("none", "light", "moderate", "severe", "critical", "emergency", "shutdown")
                val t = pm.currentThermalStatus
                b.append(", thermal status ").append(if (t in ts.indices) ts[t] else t.toString())
                b.append(", idle ").append(if (pm.isDeviceIdleMode) "yes" else "no")
            }
            if (Build.VERSION.SDK_INT >= 31) {
                val gm = getSystemService(Context.GAME_SERVICE) as? GameManager
                if (gm != null) {
                    val gn = arrayOf("unsupported", "standard", "performance", "battery", "custom")
                    val g = gm.gameMode
                    b.append(", game mode ").append(if (g in gn.indices) gn[g] else g.toString())
                }
            }
            val bm = getSystemService(BATTERY_SERVICE) as? BatteryManager
            if (bm != null) {
                b.append(", battery ")
                    .append(bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY))
                    .append("%")
                    .append(if (bm.isCharging) " charging" else "")
            }
            b.append(", ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(", Android ").append(Build.VERSION.RELEASE)
        } catch (e: Throwable) {
            b.append(" (").append(e.javaClass.simpleName).append(')')
        }
        return b.toString().replace('\n', ' ')
    }

    private fun openGamepad() {
        if (padEditor != null) return
        padEditor = GamepadEditor(this).also { it.open(rootView) }
    }

    override fun dispatchKeyEvent(e: KeyEvent): Boolean {
        val pe = padEditor
        if (pe != null) {
            if (pe.onKey(e)) return true
            if (e.keyCode == KeyEvent.KEYCODE_BACK) {
                if (e.action == KeyEvent.ACTION_UP) pe.close()
                return true
            }
        }
        return super.dispatchKeyEvent(e)
    }

    override fun dispatchGenericMotionEvent(e: MotionEvent): Boolean {
        val pe = padEditor
        if (pe != null && pe.onMotion(e)) return true
        return super.dispatchGenericMotionEvent(e)
    }

    private fun selectTab(index: Int, anim: Boolean) {
        val i = max(0, min(TABS.size - 1, index))
        val old = curTab
        if (old == i) return
        curTab = i
        prefs.edit().putInt("tab", i).apply()
        for (k in TABS.indices) {
            tabLabels[k]?.setTextColor(if (k == i) TEXT else TEXT_DIM)
            tabPages[k]?.visibility = if (k == i) View.VISIBLE else View.GONE
        }
        optScroll.scrollTo(0, 0)
        placeIndicator(anim)
        if (anim && old >= 0) {
            val pg = tabPages[i]!!
            pg.alpha = 0f
            pg.translationX = dp(if (old < i) 28f else -28f).toFloat()
            pg.animate().alpha(1f).translationX(0f).setDuration(230L).setInterpolator(DecelerateInterpolator()).start()
            tabLabels[i]?.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
        }
    }

    private fun placeIndicator(anim: Boolean) {
        val ind = tabIndicator ?: return
        if (curTab < 0) return
        val tl = tabLabels[curTab] ?: return
        if (tl.width == 0) return
        val lp = ind.layoutParams
        if (lp.width != tl.width) {
            lp.width = tl.width
            ind.layoutParams = lp
        }
        if (anim) {
            ind.animate().translationX(tl.left.toFloat()).setDuration(240L).setInterpolator(DecelerateInterpolator()).start()
        } else {
            ind.animate().cancel()
            ind.translationX = tl.left.toFloat()
        }
    }

    internal fun status(text: String, color: Int) {
        runOnUiThread {
            if (text != statusText.text.toString()) {
                statusText.alpha = 0.2f
                statusText.animate().alpha(1f).setDuration(200L).start()
            }
            statusText.text = text
            statusText.setTextColor(color)
        }
    }

    private fun buttonLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(dp(230f), dp(40f)).apply { bottomMargin = dp(9f) }

    internal fun label(s: String, sp: Float, color: Int, bold: Boolean, spacing: Float): TextView =
        TextView(this).apply {
            text = s
            setTextSize(TypedValue.COMPLEX_UNIT_SP, sp)
            setTextColor(color)
            typeface = if (bold) condensedBold else condensed
            letterSpacing = spacing
            includeFontPadding = false
        }

    private fun arrow(s: String): TextView = label(s, 12f, YELLOW, true, 0f).apply {
        gravity = Gravity.CENTER
        setPadding(dp(9f), dp(5f), dp(9f), dp(5f))
        background = bevel(STEEL_LIGHT, STEEL, STEEL_EDGE, 0xff5a6066.toInt(), 0xff33373b.toInt())
        pressable(this)
    }

    // angled red/steel button, as in the game's menus
    private fun menuButton(s: String, primary: Boolean): TextView = label(s, 15f, TEXT, true, 0.2f).apply {
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(18f), 0, dp(14f), 0)
        background = ButtonDrawable(primary)
        isClickable = true
        pressable(this)
    }

    // shrinks a little under the finger (the click itself goes on as usual)
    internal fun pressable(v: View) {
        v.setOnTouchListener { x, e ->
            val a = e.actionMasked
            if (a == MotionEvent.ACTION_DOWN && x.isEnabled) {
                x.animate().scaleX(0.96f).scaleY(0.96f).setDuration(70L).start()
            } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                x.animate().scaleX(1f).scaleY(1f).setDuration(160L).start()
            }
            false
        }
    }

    internal fun bevel(top: Int, bottom: Int, edge: Int, topP: Int, bottomP: Int): StateListDrawable {
        val n = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(top, bottom)).apply {
            setStroke(dp(1f), edge)
        }
        val p = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(topP, bottomP)).apply {
            setStroke(dp(1f), RED_GLOW)
        }
        return StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_pressed), p)
            addState(intArrayOf(), n)
        }
    }

    // a faint highlight while pressed (rows and tabs)
    private fun rowBg(): StateListDrawable = StateListDrawable().apply {
        val p = GradientDrawable().apply { setColor(0x26ffffff) }
        addState(intArrayOf(android.R.attr.state_pressed), p)
        addState(intArrayOf(), ColorDrawable(0))
        setExitFadeDuration(180)
    }

    private fun optionRow(parent: LinearLayout, name: String, hint: String): LinearLayout {
        val r = LinearLayout(this).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(4f), dp(7f), dp(4f), dp(7f))
        }
        val txt = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(label(name, 12f, TEXT, true, 0.1f))
            val h = label(hint, 9.5f, TEXT_DIM, false, 0f).apply { setPadding(0, dp(2f), dp(8f), 0) }
            addView(h)
        }
        r.addView(txt, LinearLayout.LayoutParams(0, -2, 1f))
        parent.addView(r)
        val sep = View(this).apply { setBackgroundColor(0x22ffffff) }
        parent.addView(sep, LinearLayout.LayoutParams(-1, 1))
        return r
    }

    // a value with arrows; the value itself opens the full list
    private fun chooserRow(
        parent: LinearLayout,
        name: String,
        hint: String,
        step: (Int) -> Unit,
        pick: () -> Unit
    ): TextView {
        val r = optionRow(parent, name, hint)
        val sel = LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL }
        val prev = arrow("◀")
        val next = arrow("▶")
        val v = label("", 12f, TEXT, true, 0.12f).apply {
            gravity = Gravity.CENTER
            minWidth = dp(84f)
            maxWidth = dp(150f)
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.END
            setPadding(dp(6f), dp(5f), dp(6f), dp(5f))
            background = rowBg()
            setOnClickListener { pick() }
        }
        prev.setOnClickListener {
            step(-1)
            bump(v)
        }
        next.setOnClickListener {
            step(1)
            bump(v)
        }
        sel.addView(prev)
        sel.addView(v)
        sel.addView(next)
        r.addView(sel)
        return v
    }

    private fun bump(v: View) {
        v.animate().cancel()
        v.scaleX = 0.86f
        v.scaleY = 0.86f
        v.alpha = 0.4f
        v.animate().scaleX(1f).scaleY(1f).alpha(1f).setDuration(180L).start()
        v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
    }

    // a percent value: drag the slider (or tap a point on it)
    private fun sliderRow(parent: LinearLayout, name: String, hint: String, key: String, values: IntArray, def: Int) {
        val r = optionRow(parent, name, hint)
        val value = label("", 13f, YELLOW, true, 0.1f).apply {
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
            minWidth = dp(52f)
        }
        r.addView(value)
        val s = StepSlider(this, values, indexOf(values, prefs.getInt(key, def)))
        val lp = LinearLayout.LayoutParams(-1, dp(32f)).apply { bottomMargin = dp(2f) }
        parent.addView(s, parent.indexOfChild(r) + 1, lp)
        val show: () -> Unit = { value.text = "${prefs.getInt(key, def)}%" }
        s.listener = { i ->
            prefs.edit().putInt(key, values[i]).apply()
            show()
        }
        show()
        curReset?.add {
            prefs.edit().remove(key).apply()
            s.setIndex(indexOf(values, def), true)
            show()
        }
    }

    // a value from a list (stored as a number): arrows, and the full list on its name
    private fun listRow(
        parent: LinearLayout,
        name: String,
        hint: String,
        key: String,
        labels: Array<String>,
        values: IntArray,
        def: Int
    ) {
        lateinit var holder: TextView
        val cur: () -> Int = {
            val v = prefs.getInt(key, def)
            var i = 0
            for (k in values.indices) if (values[k] == v) i = k
            i
        }
        val show: () -> Unit = { holder.text = labels[cur()] }
        holder = chooserRow(
            parent,
            name,
            hint,
            { d ->
                val i = (cur() + d + values.size) % values.size
                prefs.edit().putInt(key, values[i]).apply()
                show()
            },
            {
                pickFrom(name, labels.asList(), cur()) { k ->
                    prefs.edit().putInt(key, values[k]).apply()
                    show()
                    bump(holder)
                }
            }
        )
        show()
        curReset?.add {
            prefs.edit().remove(key).apply()
            show()
        }
    }

    private fun toggleRow(parent: LinearLayout, name: String, hint: String, key: String, def: Boolean) {
        val r = optionRow(parent, name, hint)
        val sw = SwitchView(this, prefs.getBoolean(key, def))
        r.addView(sw, LinearLayout.LayoutParams(dp(54f), dp(26f)))
        r.isClickable = true
        r.background = rowBg()
        r.setOnClickListener { v ->
            val on = !prefs.getBoolean(key, def)
            prefs.edit().putBoolean(key, on).apply()
            sw.set(on, true)
            v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
        }
        curReset?.add {
            prefs.edit().remove(key).apply()
            sw.set(prefs.getBoolean(key, def), true)
        }
    }

    private fun resetButton(page: LinearLayout, tab: Int) {
        val b = label("RESET TO DEFAULTS", 10f, TEXT_DIM, true, 0.15f).apply {
            gravity = Gravity.CENTER
            setPadding(dp(12f), dp(7f), dp(12f), dp(7f))
            background = bevel(
                0xff24272b.toInt(),
                0xff1a1c1f.toInt(),
                0xff3d4247.toInt(),
                0xff3a3f45.toInt(),
                0xff24272b.toInt()
            )
            pressable(this)
            setOnClickListener { v ->
                for (rr in resetters[tab]) rr()
                status("${TABS[tab]} OPTIONS RESET", YELLOW)
                v.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            }
        }
        val lp = LinearLayout.LayoutParams(-2, -2).apply {
            gravity = Gravity.END
            topMargin = dp(12f)
        }
        page.addView(b, lp)
    }

    // a list to pick from, in the launcher's dark style
    internal fun pickFrom(title: String, items: List<String>, checked: Int, onPick: (Int) -> Unit) {
        if (items.isEmpty()) return
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(title)
            .setSingleChoiceItems(items.toTypedArray(), checked) { dlg, which ->
                dlg.dismiss()
                onPick(which)
            }
            .setNegativeButton("CANCEL", null)
            .show()
    }

    private fun pickLanguage() {
        val names = languages.map { it.uppercase(Locale.ROOT).replace('_', ' ') }
        pickFrom("INTERFACE LANGUAGE", names, languages.indexOf(prefs.getString("language", "") ?: "")) { i ->
            prefs.edit().putString("language", languages[i]).apply()
            showLanguage()
            bump(langValue)
            if (gamePath.isNotEmpty()) checkFiles()
        }
    }

    private fun pickMod() {
        val names = mods.map { modLabel(it) }
        pickFrom("MOD", names, mods.indexOf(prefs.getString("mod", "") ?: "")) { i ->
            prefs.edit().putString("mod", mods[i]).apply()
            showMod()
            bump(modValue)
        }
    }

    // ---------------------------------------------------------------- game folder and languages
    private fun refreshGame() {
        if (!hasStorage()) {
            gameText.text = "STORAGE ACCESS NEEDED  \u2022  tap PLAY to grant it"
            setPlayEnabled(true)
            playButton.setOnClickListener { requestStorage() }
            gameText.setTextColor(YELLOW)
            languages = arrayListOf(prefs.getString("language", "russian") ?: "russian")
            showLanguage()
            return
        }
        // a remembered game file that is not this app's build any more: look in its folder again
        if (gamePath.isNotEmpty() && File(gamePath).exists()) {
            val p = File(gamePath).parentFile
            val g = if (p == null) null else gameFileIn(p)
            val np = g?.absolutePath ?: ""
            if (np != gamePath) {
                gamePath = np
                prefs.edit().putString("gamepath", gamePath).apply()
            }
        }
        if ((gamePath.isEmpty() || !File(gamePath).exists()) && !busy) {
            // search in the background, the stripe bar runs meanwhile
            busy = true
            backdrop?.setIndeterminate(true)
            status("SEARCHING FOR THE GAME...", YELLOW)
            Thread {
                val found = findGame()
                runOnUiThread {
                    busy = false
                    backdrop?.setIndeterminate(false)
                    backdrop?.setProgress(0f)
                    if (found != null) {
                        gamePath = found
                        prefs.edit().putString("gamepath", gamePath).apply()
                        status("", YELLOW)
                    } else {
                        gamePath = ""
                        status("", YELLOW)
                    }
                    showGame()
                }
            }.start()
            return
        }
        showGame()
    }

    private fun showGame() {
        playButton.setOnClickListener { play() }
        if (gamePath.isEmpty()) {
            gameText.text =
                (if (BuildConfig.STEAM) "STEAM VERSION (ra3_1.13.game) NOT FOUND" else "GAME (ra3_1.12.game) NOT FOUND") +
                    "  \u2022  choose GAME FOLDER"
            gameText.setTextColor(YELLOW)
            setPlayEnabled(false)
        } else {
            gameText.text = "GAME: ${gameRoot()}"
            gameText.setTextColor(TEXT_DIM)
        }
        scanLanguages()
    }

    private fun gameRoot(): String {
        var dir = File(gamePath).parentFile
        if (dir != null && dir.name.equals("data", ignoreCase = true) && dir.parentFile != null) {
            dir = dir.parentFile
        }
        return dir?.absolutePath ?: ""
    }

    private fun scanLanguages() {
        languages.clear()
        val files = if (gamePath.isEmpty()) null else File(gameRoot()).listFiles()
        if (files != null) {
            val suffix = "_${gameVersion()}.skudef"
            for (f in files) {
                val n = f.name.lowercase(Locale.ROOT)
                // RA3_<language>_<version>.SkuDef: the language config of the game build in use (1.12, Steam 1.13)
                if (n.startsWith("ra3_") && n.endsWith(suffix)) {
                    val l = n.substring(4, n.length - suffix.length)
                    if (l.isNotEmpty() && l !in languages) languages.add(l)
                }
            }
        }
        languages.sort()
        if (languages.isEmpty()) languages.add(prefs.getString("language", "russian") ?: "russian")
        val cur = prefs.getString("language", "") ?: ""
        if (cur !in languages) {
            prefs.edit().putString("language", if ("english" in languages) "english" else languages[0]).apply()
        }
        showLanguage()
        scanMods()
        checkFiles()
    }

    // ---------------------------------------------------------------- mods
    private fun scanMods() {
        mods.clear()
        mods.add("")
        val md = if (gamePath.isEmpty()) null else childCI(File(gameRoot()), "Mods")
        val dirs = md?.listFiles()
        if (dirs != null) {
            val found = ArrayList<String>()
            for (d in dirs) {
                if (!d.isDirectory) continue
                val fs = d.listFiles()
                var best: String? = null
                if (fs != null) {
                    for (f in fs) {
                        if (f.isFile && f.name.lowercase(Locale.ROOT).endsWith(".skudef") &&
                            (best == null || cmpVersion(f.name, best) > 0)
                        ) {
                            best = f.name
                        }
                    }
                }
                if (best != null) found.add("${d.name}/$best")
            }
            found.sortWith(String.CASE_INSENSITIVE_ORDER)
            mods.addAll(found)
        }
        if ((prefs.getString("mod", "") ?: "") !in mods) prefs.edit().putString("mod", "").apply()
        showMod()
    }

    private fun stepMod(d: Int) {
        var i = mods.indexOf(prefs.getString("mod", "") ?: "")
        i = ((if (i < 0) 0 else i) + d + mods.size) % mods.size
        prefs.edit().putString("mod", mods[i]).apply()
        showMod()
    }

    private fun showMod() {
        if (!::modValue.isInitialized) return
        modValue.text = modLabel(prefs.getString("mod", "") ?: "")
    }

    private fun modLabel(m: String): String {
        if (m.isEmpty()) return if (mods.size > 1) "NONE" else "NONE FOUND"
        val f = m.substring(m.indexOf('/') + 1)
        return f.substring(0, f.length - ".skudef".length).replace('_', ' ').uppercase(Locale.ROOT)
    }

    private fun stepLanguage(d: Int) {
        if (languages.isEmpty()) return
        var i = languages.indexOf(prefs.getString("language", languages[0]) ?: languages[0])
        i = ((if (i < 0) 0 else i) + d + languages.size) % languages.size
        prefs.edit().putString("language", languages[i]).apply()
        showLanguage()
        if (gamePath.isNotEmpty()) checkFiles()
    }

    private fun showLanguage() {
        val def = if (languages.isEmpty()) "russian" else languages[0]
        val l = prefs.getString("language", def) ?: def
        langValue.text = l.uppercase(Locale.ROOT).replace('_', ' ')
        warnText.text = if (languages.size <= 1) "Only one language is installed in this copy of the game." else ""
    }

    // internal storage first, then memory cards and USB drives
    private fun storageRoots(): List<File> {
        val roots = ArrayList<File>()
        val seen = ArrayList<String>()
        val cand = ArrayList<File>()
        cand.add(Environment.getExternalStorageDirectory())
        try {
            val sm = getSystemService(Context.STORAGE_SERVICE) as StorageManager
            for (v in sm.storageVolumes) {
                var d: File? = null
                if (Build.VERSION.SDK_INT >= 30) {
                    d = v.directory
                } else {
                    try {
                        d = StorageVolume::class.java.getMethod("getPathFile").invoke(v) as? File
                    } catch (_: Exception) {
                    }
                }
                if (d != null) cand.add(d)
            }
        } catch (_: Exception) {
        }
        val st = File("/storage").listFiles()
        if (st != null) {
            for (f in st) {
                if (f.name != "emulated" && f.name != "self") cand.add(f)
            }
        }
        for (f in cand) {
            val key = try {
                f.canonicalPath
            } catch (_: Exception) {
                f.absolutePath
            }
            if (key in seen || f.listFiles() == null) continue
            seen.add(key)
            roots.add(f)
        }
        return roots
    }

    private fun rootLabel(root: File): String {
        if (root == Environment.getExternalStorageDirectory()) return "Internal storage"
        try {
            val sm = getSystemService(Context.STORAGE_SERVICE) as StorageManager
            val v = sm.getStorageVolume(root)
            if (v != null) return v.getDescription(this)
        } catch (_: Exception) {
        }
        return root.name
    }

    private fun gameVersion(): String = if (BuildConfig.STEAM) "1.13" else "1.12"
    private fun steamBuild(): Boolean = BuildConfig.STEAM
    private fun gameActivity(): Class<*> = if (steamBuild()) MainActivity113::class.java else MainActivity::class.java

    // the game file up to three levels below the root of the internal storage, a memory card or a USB drive
    private fun findGame(): String? {
        val q = ArrayDeque<File>()
        val depth = ArrayDeque<Int>()
        for (r in storageRoots()) {
            q.add(r)
            depth.add(0)
        }
        var visited = 0
        while (q.isNotEmpty() && visited++ < 20000) {
            val d = q.poll()!!
            val dd = depth.poll()!!
            val list = d.listFiles() ?: continue
            for (f in list) {
                if (isGameFile(f.name)) {
                    val g = gameFileIn(d)
                    return (g ?: f).absolutePath
                }
                if (f.isDirectory && dd < 3 && !f.name.startsWith(".") && !f.name.equals("android", ignoreCase = true)) {
                    q.add(f)
                    depth.add(dd + 1)
                }
            }
        }
        return null
    }

    private fun chooseFolder() {
        if (!hasStorage()) {
            requestStorage()
            return
        }
        browse(if (gamePath.isEmpty()) Environment.getExternalStorageDirectory() else File(gameRoot()))
    }

    private fun browse(dir: File) {
        val list = dir.listFiles()
        val dirs = ArrayList<File>()
        if (list != null) {
            for (f in list) if (f.isDirectory && !f.name.startsWith(".")) dirs.add(f)
        }
        dirs.sortWith { a, c -> a.name.compareTo(c.name, ignoreCase = true) }
        // at the top of a storage the other storages (memory card, USB drive) are offered instead of ".."
        val roots = storageRoots()
        val isRoot = roots.any { it.absolutePath == dir.absolutePath }
        val others = ArrayList<File>()
        if (isRoot || dir.parentFile == null) {
            for (r in roots) if (r.absolutePath != dir.absolutePath) others.add(r)
        }
        val canUp = !isRoot && dir.parentFile != null
        val names = ArrayList<String>()
        if (canUp) names.add("\u2191  ..")
        for (r in others) names.add("\u21C4  ${rootLabel(r)}")
        for (f in dirs) names.add("\u25A0  ${f.name}")
        val game = findIn(dir)
        val bld = AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(if (isRoot) rootLabel(dir) else dir.absolutePath)
            .setItems(names.toTypedArray()) { _, which ->
                var i = which
                if (canUp) {
                    if (i == 0) {
                        dir.parentFile?.let { browse(it) }
                        return@setItems
                    }
                    i--
                }
                if (i < others.size) {
                    browse(others[i])
                    return@setItems
                }
                browse(dirs[i - others.size])
            }
            .setNegativeButton("CANCEL", null)
        if (game != null) {
            bld.setPositiveButton("USE THIS FOLDER") { _, _ ->
                gamePath = game.absolutePath
                prefs.edit().putString("gamepath", gamePath).apply()
                refreshGame()
            }
        }
        bld.show()
    }

    // the game file in this folder or in its Data subfolder
    private fun findIn(dir: File): File? {
        for (base in arrayOf(dir, File(dir, "Data"), File(dir, "data"))) {
            val g = gameFileIn(base)
            if (g != null) return g
        }
        return null
    }

    private fun requestStorage() {
        try {
            startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
        } catch (_: Exception) {
            startActivity(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
        }
    }

    // ---------------------------------------------------------------- launch
    // (the look of a disabled PLAY is drawn by the button, so the view's alpha stays free for the entrance animation)
    private fun setPlayEnabled(on: Boolean) {
        playButton.isEnabled = on
        playButton.setTextColor(if (on) TEXT else 0xff8a6a6a.toInt())
        (playButton.background as ButtonDrawable).setReady(on)
    }

    private fun play() {
        if (!hasStorage()) {
            requestStorage()
            return
        }
        if (busy || !filesOk) return
        status("STARTING...", YELLOW)
        launch()
    }

    // runs in the background when the launcher opens (and after the language or folder changes): PLAY unlocks when done
    private fun checkFiles() {
        filesOk = false
        setPlayEnabled(false)
        if (gamePath.isEmpty()) {
            status("GAME NOT FOUND - CHOOSE THE GAME FOLDER", RED_GLOW)
            return
        }
        val gen = ++checkGen
        busy = true
        backdrop?.setProgress(0f)
        val lang = prefs.getString("language", "russian") ?: "russian"
        val ver = gameVersion()
        val gameFile = File(gamePath)
        Thread {
            // the files the language configuration asks for (RA3_<lang>_<version>.SkuDef and the configs it chains to)
            val root = File(gameRoot())
            val files = ArrayList<String>()
            val configs = ArrayDeque<String>()
            configs.add("RA3_${lang}_${ver}.SkuDef")
            val seen = ArrayList<String>()
            while (configs.isNotEmpty()) {
                val c = configs.poll()!!
                if (c.lowercase(Locale.ROOT) in seen) continue
                seen.add(c.lowercase(Locale.ROOT))
                val cf = resolve(root, c)
                files.add(c)
                if (cf == null) continue
                for (line in readText(cf).split("\n")) {
                    val w = line.trim().split(Regex("\\s+"), limit = 2)
                    if (w.size < 2) continue
                    if (w[0].equals("add-big", ignoreCase = true)) files.add(w[1].trim())
                    else if (w[0].equals("add-config", ignoreCase = true)) configs.add(w[1].trim())
                }
            }
            files.add("Data/${gameFile.name}")
            val missing = ArrayList<String>()
            val start = System.currentTimeMillis()
            for (i in files.indices) {
                val f = files[i]
                val h = resolve(root, f)
                if (h == null || !h.canRead() || h.length() == 0L) missing.add(f.replace('\\', '/'))
                else if (f.lowercase(Locale.ROOT).endsWith(".big")) preloadIndex(h)
                if (gen != checkGen) return@Thread // superseded by a newer check
                status("LOADING GAME FILES  ${i + 1} / ${files.size}", YELLOW)
                val pr = (i + 1) / files.size.toFloat()
                runOnUiThread { backdrop?.setProgress(pr) }
                // keep the bar readable even when the check is instant
                val due = start + (1200f * pr).toLong()
                val now = System.currentTimeMillis()
                if (due > now) {
                    try {
                        Thread.sleep(due - now)
                    } catch (_: InterruptedException) {
                    }
                }
            }
            // the exact build: the recompiled code only runs the file it was made from
            val sha = sha256(gameFile)
            val buildOk = GAME_SHA256.any { it == sha }
            val libOk = hasLibrary(if (steamBuild()) "ra3native113" else "ra3native")
            runOnUiThread {
                if (gen != checkGen) return@runOnUiThread
                busy = false
                if (!libOk) {
                    status("THIS APK HAS NO GAME LIBRARY - REINSTALL IT", RED_GLOW)
                    return@runOnUiThread
                }
                // the game skips archives that are not there (e.g. MapsExtra.big is absent from many copies):
                // only the executable and the language configuration itself are required
                val critical = missing.any {
                    val l = it.lowercase(Locale.ROOT)
                    l.endsWith(".game") || l.endsWith(".skudef")
                }
                // another build of the executable (another edition or language, a patched copy): it often runs the same
                // code, so it is allowed with a warning instead of being refused
                if (!critical && !buildOk) {
                    filesOk = true
                    setPlayEnabled(true)
                    status(
                        "UNKNOWN GAME BUILD (${gameFile.name} SHA-256 ${if (sha.length > 12) sha.substring(0, 12) else sha}...) - MAY NOT WORK, SEE THE README",
                        YELLOW
                    )
                } else if (!critical) {
                    filesOk = true
                    setPlayEnabled(true)
                    status("READY", 0xff7ddc6a.toInt())
                } else {
                    status(
                        "MISSING: ${missing[0]}${if (missing.size > 1) "  (+${missing.size - 1} MORE)" else ""}  -  CHECK THE GAME FOLDER",
                        RED_GLOW
                    )
                }
            }
        }.start()
    }

    // the native library is in the APK (installs keep libraries inside the APK, uncompressed, instead of extracting them)
    private fun hasLibrary(name: String): Boolean {
        val file = "lib$name.so"
        if (File(applicationInfo.nativeLibraryDir, file).exists()) return true
        return try {
            ZipFile(applicationInfo.sourceDir).use { z ->
                z.getEntry("lib/arm64-v8a/$file") != null
            }
        } catch (_: Exception) {
            false
        }
    }

    private fun launch() {
        val cfg = StringBuilder()
        cfg.append("language=").append(prefs.getString("language", "russian") ?: "russian").append('\n')
        cfg.append("cutscenes=").append(if (prefs.getBoolean("cutscenes", true)) 1 else 0).append('\n')
        val modVal = prefs.getString("mod", "") ?: ""
        if (modVal.isNotEmpty()) cfg.append("mod=").append(modVal).append('\n')
        cfg.append("log=").append(if (prefs.getBoolean("log", logDefault())) 1 else 0).append('\n')
        cfg.append("ui_scale=").append(prefs.getInt("ui_scale", 110)).append('\n')
        cfg.append("wide_screen=").append(if (prefs.getBoolean("wide_screen", false)) 1 else 0).append('\n')
        cfg.append("renderer=").append(if (prefs.getBoolean("vulkan", vulkanDefault())) "vulkan" else "opengl").append('\n')
        cfg.append("render_scale=").append(prefs.getInt("render_scale", 0)).append('\n')
        cfg.append("upscaler=").append(prefs.getInt("upscaler", 1)).append('\n')
        cfg.append("frame_pacing=").append(if (prefs.getBoolean("frame_pacing", true)) 1 else 0).append('\n')
        cfg.append("fxaa=").append(if (prefs.getBoolean("fxaa", false)) 1 else 0).append('\n')
        cfg.append("perf_overlay=").append(if (prefs.getBoolean("perf_overlay", false)) 1 else 0).append('\n')
        cfg.append("fast_shaders=").append(if (prefs.getBoolean("fast_shaders", false)) 1 else 0).append('\n')
        cfg.append("button_size=").append(prefs.getInt("button_size", 100)).append('\n')
        cfg.append("button_opacity=").append(prefs.getInt("button_opacity", 100)).append('\n')
        cfg.append("rotate_speed=").append(prefs.getInt("rotate_speed", 300)).append('\n')
        cfg.append("pan_invert=").append(if (prefs.getBoolean("pan_invert", false)) 1 else 0).append('\n')
        cfg.append("touch_mode=").append(prefs.getInt("touch_mode", 0)).append('\n')
        cfg.append("cursor_speed=").append(prefs.getInt("cursor_speed", 100)).append('\n')
        cfg.append("stick_response=").append(prefs.getInt("stick_response", 1)).append('\n')
        cfg.append("mouse_speed=").append(prefs.getInt("mouse_speed", 100)).append('\n')
        cfg.append("pad_pan_speed=").append(prefs.getInt("pad_pan_speed", 100)).append('\n')
        for (i in GamepadEditor.KEYS.indices) {
            val key = GamepadEditor.KEYS[i]
            cfg.append("pad_").append(key).append('=')
                .append(prefs.getString("pad_$key", GamepadEditor.DEFAULTS[i]) ?: GamepadEditor.DEFAULTS[i])
                .append('\n')
        }
        // the second layer: its button, and the buttons that do something else while it is held
        cfg.append("pad_shift=").append(prefs.getString("pad_shift", "none") ?: "none").append('\n')
        for (i in 0 until GamepadEditor.LS) {
            val key = GamepadEditor.KEYS[i]
            val v2 = prefs.getString("pad2_$key", "same") ?: "same"
            if (v2 != "same") cfg.append("pad2_").append(key).append('=').append(v2).append('\n')
        }
        for (r in 0 until 8) {
            cfg.append("pad_radial_").append(r).append('=').append(GamepadEditor.radialValue(prefs, r)).append('\n')
        }
        cfg.append("button_haptics=").append(if (prefs.getBoolean("button_haptics", true)) 1 else 0).append('\n')
        cfg.append("device=").append(deviceState()).append('\n')
        cfg.append("hide_buttons=").append(if (prefs.getBoolean("hide_buttons", true)) 1 else 0).append('\n')
        if (gamePath.isNotEmpty()) cfg.append("gamepath=").append(gamePath).append('\n')
        try {
            FileOutputStream(File(filesDir, "launcher.cfg")).use { o ->
                o.write(cfg.toString().toByteArray(Charsets.UTF_8))
            }
        } catch (_: Exception) {
        }
        writeLoadingScreen()
        startActivity(Intent(this, gameActivity()))
        finish()
    }

    // ---------------------------------------------------------------- the game's loading screen
    // The screen the game shows while it starts is drawn by the native side; here its still parts are painted in the
    // launcher's style and fonts (the backdrop, the titles, LOADING) with the glyphs of the percentage and a few tips,
    // to <files>/loading.bin (redrawn when the build or the screen size changes). The native side adds the moving parts.
    @Suppress("DEPRECATION")
    private fun writeLoadingScreen() {
        try {
            val dm = DisplayMetrics()
            windowManager.defaultDisplay.getRealMetrics(dm)
            val w = max(dm.widthPixels, dm.heightPixels)
            val h = min(dm.widthPixels, dm.heightPixels)
            if (w <= 0 || h <= 0) return
            val out = File(filesDir, "loading.bin")
            val stampFile = File(filesDir, "loading.stamp")
            val stamp = "${BuildConfig.BUILD_ID} ${w}x${h} 1"
            if (out.exists() && readText(stampFile).trim() == stamp) return

            val bg = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
            val c = Canvas(bg)
            val p = Paint(Paint.ANTI_ALIAS_FLAG)
            p.shader = LinearGradient(0f, 0f, 0f, h.toFloat(), 0xff0d0e11.toInt(), 0xff040404.toInt(), Shader.TileMode.CLAMP)
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            p.shader = RadialGradient(w * 0.5f, h * 0.42f, max(w, h) * 0.55f, 0x70a00d10, 0x00000000, Shader.TileMode.CLAMP)
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            // smoke and two searchlights, as the launcher's backdrop (still)
            val r = Random(7)
            val cols = intArrayOf(0x2a5a0b0d, 0x22303338, 0x20701013, 0x1c2a2c30)
            for (col in cols) {
                val rad = max(w, h) * (0.22f + 0.1f * r.nextFloat())
                val x = w * (0.1f + 0.8f * r.nextFloat())
                val y = h * (0.25f + 0.6f * r.nextFloat())
                p.shader = RadialGradient(x, y, rad, col, 0x00000000, Shader.TileMode.CLAMP)
                c.drawCircle(x, y, rad, p)
            }
            val len = h * 1.25f
            val half = h * 0.16f
            val beam = Path().apply {
                moveTo(-dp(6f).toFloat(), 0f)
                lineTo(dp(6f).toFloat(), 0f)
                lineTo(half, -len)
                lineTo(-half, -len)
                close()
            }
            p.shader = LinearGradient(0f, 0f, 0f, -len, 0x24fff1d6, 0x00fff1d6, Shader.TileMode.CLAMP)
            c.save()
            c.translate(w * 0.2f, h + dp(10f).toFloat())
            c.rotate(-18f)
            c.drawPath(beam, p)
            c.restore()
            c.save()
            c.translate(w * 0.78f, h + dp(10f).toFloat())
            c.rotate(20f)
            c.drawPath(beam, p)
            c.restore()
            p.shader = null
            p.color = 0x10ffffff
            val stepY = max(2, dp(3f))
            var yLine = 0
            while (yLine < h) {
                c.drawRect(0f, yLine.toFloat(), w.toFloat(), (yLine + 1).toFloat(), p)
                yLine += stepY
            }
            p.shader = RadialGradient(
                w * 0.5f,
                h * 0.5f,
                max(w, h) * 0.72f,
                intArrayOf(0x00000000, 0x00000000, 0xb0000000.toInt()),
                floatArrayOf(0f, 0.55f, 1f),
                Shader.TileMode.CLAMP
            )
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            p.shader = null
            p.color = 0x55d0161a
            c.drawRect(0f, dp(6f).toFloat(), w.toFloat(), dp(7f).toFloat(), p)

            // titles, centred
            val t = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                typeface = condensedBold
                textAlign = Paint.Align.CENTER
            }
            val cy = h * 0.40f
            t.textSize = h * 0.034f
            t.letterSpacing = 0.3f
            t.color = TEXT_DIM
            c.drawText("COMMAND & CONQUER", w / 2f, cy - h * 0.115f, t)
            t.textSize = h * 0.13f
            t.letterSpacing = 0.04f
            t.color = RED
            t.setShadowLayer(h * 0.02f, 0f, h * 0.006f, 0xcc000000.toInt())
            c.drawText("RED ALERT 3", w / 2f, cy, t)
            t.clearShadowLayer()
            t.textSize = h * 0.028f
            t.letterSpacing = 0.35f
            t.color = YELLOW
            c.drawText(if (BuildConfig.STEAM) "NATIVE  •  ANDROID  •  STEAM" else "NATIVE  •  ANDROID", w / 2f, cy + h * 0.06f, t)
            // a red rule under the titles
            p.color = RED
            c.drawRect(w / 2f - h * 0.22f, cy + h * 0.085f, w / 2f + h * 0.22f, cy + h * 0.085f + dp(2f), p)
            // LOADING, the percentage follows it (glyphs below, drawn by the native side)
            val g = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                typeface = condensedBold
                textSize = h * 0.04f
                letterSpacing = 0.2f
            }
            val loading = "LOADING  "
            val lw = g.measureText(loading)
            val pw = g.measureText("100%")
            val lx = w / 2f - (lw + pw) / 2f
            val fm = g.fontMetrics
            val gh = ceil((fm.descent - fm.ascent).toDouble()).toInt() + 2
            val base = cy + h * 0.2f
            g.color = TEXT
            c.drawText(loading, lx, base, g)
            val pctX = (lx + lw).toInt()
            val pctY = (base + fm.ascent).toInt() - 1
            val tipY = (h * 0.80f).toInt()

            val hdr = ByteBuffer.allocate(4 * 10).order(ByteOrder.LITTLE_ENDIAN)
            hdr.put(byteArrayOf('R'.code.toByte(), 'A'.code.toByte(), '3'.code.toByte(), 'L'.code.toByte()))
                .putInt(1).putInt(w).putInt(h).putInt(pctX).putInt(pctY).putInt(YELLOW).putInt(w / 2).putInt(tipY).putInt(TEXT_DIM)
            BufferedOutputStream(FileOutputStream(out), 1 shl 20).use { o ->
                o.write(hdr.array())
                val px = ByteBuffer.allocate(bg.byteCount)
                bg.copyPixelsToBuffer(px) // R, G, B, A in memory (opaque, so premultiplying changes nothing)
                o.write(px.array(), 0, w * h * 4)
                bg.recycle()
                // the glyphs 0-9 and %, one height
                val gl = "0123456789%"
                val glyphs = arrayOfNulls<ByteArray>(gl.length)
                val gw = IntArray(gl.length)
                for (i in gl.indices) {
                    val ch = gl.substring(i, i + 1)
                    gw[i] = max(1, ceil(g.measureText(ch).toDouble()).toInt())
                    glyphs[i] = alphaOf(ch, g, gw[i], gh, -fm.ascent + 1f)
                }
                o.write(le(gh))
                for (gwVal in gw) o.write(le(gwVal))
                for (aBytes in glyphs) o.write(aBytes!!)
                // the tips
                val tp = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                    typeface = condensedBold
                    textSize = h * 0.028f
                    letterSpacing = 0.12f
                }
                val tfm = tp.fontMetrics
                val th = ceil((tfm.descent - tfm.ascent).toDouble()).toInt() + 2
                o.write(le(TIPS.size))
                for (tip in TIPS) {
                    val s = "TIP  •  $tip"
                    val tw = min(w, ceil(tp.measureText(s).toDouble()).toInt() + 2)
                    o.write(le(tw))
                    o.write(le(th))
                    o.write(alphaOf(s, tp, tw, th, -tfm.ascent + 1f))
                }
            }
            FileOutputStream(stampFile).use { so -> so.write(stamp.toByteArray(Charsets.UTF_8)) }
        } catch (_: Throwable) {
            File(filesDir, "loading.bin").delete() // the plain loading screen then
        }
    }

    // ---------------------------------------------------------------- drawing
    // Animated battlefield backdrop: drifting smoke, two searchlights sweeping the night sky, embers rising, slowly
    // scrolling scan lines; hazard stripes along the bottom edge double as the progress bar. About 30 frames a
    // second while the launcher is in front, nothing while it is not.
    private inner class Backdrop(c: Context) : View(c) {
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        val scan = Paint()
        val beam = Paint(Paint.ANTI_ALIAS_FLAG)
        val ember = Paint(Paint.ANTI_ALIAS_FLAG)
        val smoke = arrayOfNulls<Paint>(6)
        val smokeX = FloatArray(6)
        val smokeY = FloatArray(6)
        val smokeR = FloatArray(6)
        val smokeS = FloatArray(6)
        val smokePh = FloatArray(6)
        val ex = FloatArray(EMBERS)
        val ey = FloatArray(EMBERS)
        val evx = FloatArray(EMBERS)
        val evy = FloatArray(EMBERS)
        val elife = FloatArray(EMBERS)
        val emax = FloatArray(EMBERS)
        val esz = FloatArray(EMBERS)
        val rnd = Random(3)
        val scanM = Matrix()
        var base: Shader? = null
        var vignette: Shader? = null
        var glow: Shader? = null
        var beamPath: Path? = null
        var target: Float = 0f
        var shown: Float = 0f
        private var indeterminate: Boolean = false
        private var running: Boolean = true
        val t0: Long = System.currentTimeMillis()
        var last: Long = 0L

        fun setProgress(v: Float) {
            target = v
            if (v < shown) shown = v
            invalidate()
        }

        fun setIndeterminate(on: Boolean) {
            indeterminate = on
            invalidate()
        }

        fun setRunning(on: Boolean) {
            running = on
            last = 0L
            if (on) invalidate()
        }

        override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) {
            base = LinearGradient(0f, 0f, 0f, h.toFloat(), 0xff0d0e11.toInt(), 0xff040404.toInt(), Shader.TileMode.CLAMP)
            glow = RadialGradient(w * 0.3f, h * 0.38f, max(w, h) * 0.62f, 0x70a00d10, 0x00000000, Shader.TileMode.CLAMP)
            vignette = RadialGradient(
                w * 0.5f,
                h * 0.5f,
                max(w, h) * 0.72f,
                intArrayOf(0x00000000, 0x00000000, 0xb0000000.toInt()),
                floatArrayOf(0f, 0.55f, 1f),
                Shader.TileMode.CLAMP
            )
            // scan lines: one bright row in three
            val step = max(2, dp(3f))
            val sb = Bitmap.createBitmap(1, step, Bitmap.Config.ARGB_8888)
            sb.setPixel(0, 0, 0x10ffffff)
            scan.shader = BitmapShader(sb, Shader.TileMode.REPEAT, Shader.TileMode.REPEAT)
            // smoke: large soft clouds, dark red and grey
            val cols = intArrayOf(0x2a5a0b0d, 0x22303338, 0x20701013, 0x1c2a2c30, 0x24480a0c, 0x1a3a3d42)
            for (i in smoke.indices) {
                smokeR[i] = max(w, h) * (0.22f + 0.1f * rnd.nextFloat())
                smokeX[i] = w * (0.1f + 0.8f * rnd.nextFloat())
                smokeY[i] = h * (0.25f + 0.6f * rnd.nextFloat())
                smokeS[i] = 0.00006f + 0.00008f * rnd.nextFloat()
                smokePh[i] = rnd.nextFloat() * 6.28f
                smoke[i] = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                    shader = RadialGradient(0f, 0f, smokeR[i], cols[i], 0x00000000, Shader.TileMode.CLAMP)
                }
            }
            // a searchlight beam pointing up from its foot, fading out with distance
            val len = h * 1.25f
            val half = h * 0.16f
            beamPath = Path().apply {
                moveTo(-dp(6f).toFloat(), 0f)
                lineTo(dp(6f).toFloat(), 0f)
                lineTo(half, -len)
                lineTo(-half, -len)
                close()
            }
            beam.shader = LinearGradient(0f, 0f, 0f, -len, 0x2cfff1d6, 0x00fff1d6, Shader.TileMode.CLAMP)
            for (i in 0 until EMBERS) spawnEmber(i, w, h, true)
        }

        fun spawnEmber(i: Int, w: Int, h: Int, anywhere: Boolean) {
            ex[i] = rnd.nextFloat() * w
            ey[i] = if (anywhere) rnd.nextFloat() * h else (h + dp(4f)).toFloat()
            evx[i] = (rnd.nextFloat() - 0.5f) * dp(14f)
            evy[i] = -(dp(16f) + rnd.nextFloat() * dp(36f))
            emax[i] = 3f + rnd.nextFloat() * 5f
            elife[i] = if (anywhere) rnd.nextFloat() * emax[i] else 0f
            esz[i] = dp(1f) + rnd.nextFloat() * dp(1.8f)
        }

        override fun onDraw(c: Canvas) {
            val w = width
            val h = height
            val baseShader = base ?: return
            val now = System.currentTimeMillis()
            val t = now - t0
            val dt = if (last == 0L) 0f else min(0.1f, (now - last) / 1000f)
            last = now

            p.shader = baseShader
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            p.shader = glow
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            p.shader = null
            // smoke drifting in slow loops
            for (i in smoke.indices) {
                val sp = smoke[i] ?: continue
                val a = t * smokeS[i] + smokePh[i]
                val x = smokeX[i] + sin(a.toDouble()).toFloat() * w * 0.08f
                val y = smokeY[i] + cos((a * 0.7f).toDouble()).toFloat() * h * 0.06f
                c.save()
                c.translate(x, y)
                c.drawCircle(0f, 0f, smokeR[i], sp)
                c.restore()
            }
            // searchlights from below the horizon, sweeping out of step
            val bp = beamPath
            if (bp != null) {
                val s1 = sin(t * 0.00042).toFloat() * 24f - 12f
                val s2 = sin(t * 0.00031 + 2.1).toFloat() * 22f + 14f
                c.save()
                c.translate(w * 0.18f, (h + dp(10f)).toFloat())
                c.rotate(s1)
                c.drawPath(bp, beam)
                c.restore()
                c.save()
                c.translate(w * 0.62f, (h + dp(10f)).toFloat())
                c.rotate(s2)
                c.drawPath(bp, beam)
                c.restore()
            }
            // embers rising and swaying, fading at the end of their life
            for (i in 0 until EMBERS) {
                elife[i] += dt
                if (elife[i] >= emax[i] || ey[i] < -dp(10f)) {
                    spawnEmber(i, w, h, false)
                    continue
                }
                ex[i] += (evx[i] + sin((t * 0.002) + i).toFloat() * dp(6f)) * dt
                ey[i] += evy[i] * dt
                val k = elife[i] / emax[i]
                val fade = if (k < 0.15f) k / 0.15f else 1f - (k - 0.15f) / 0.85f
                val al = (220f * max(0f, fade)).toInt()
                ember.color = (al shl 24) or (if (i % 3 == 0) 0xffd27a else 0xff8a2a)
                c.drawCircle(ex[i], ey[i], esz[i], ember)
            }
            // scan lines creeping down
            scanM.setTranslate(0f, (t / 60f) % max(2, dp(3f)))
            scan.shader?.setLocalMatrix(scanM)
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), scan)
            p.shader = vignette
            c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), p)
            p.shader = null

            // red bar + hazard stripes at the bottom
            val bh = dp(8f)
            p.color = RED_DARK
            c.drawRect(0f, (h - bh - dp(3f)).toFloat(), w.toFloat(), (h - bh).toFloat(), p)
            p.color = 0xff111111.toInt()
            c.drawRect(0f, (h - bh).toFloat(), w.toFloat(), h.toFloat(), p)
            // hazard stripes double as the progress bar: dim track, bright filled part (or a moving block while searching)
            val off = if (indeterminate) (t / 12f) % (bh * 2) else 0f
            var fillFrom = 0f
            var fillTo = w * max(0f, min(1f, shown))
            if (indeterminate) {
                val span = w * 0.25f
                val pos = (t / 4f) % (w + span)
                fillFrom = pos - span
                fillTo = pos
            }
            val s = Path()
            var x = -bh * 2f + off
            while (x < w + bh) {
                s.reset()
                s.moveTo(x, h.toFloat())
                s.lineTo(x + bh, (h - bh).toFloat())
                s.lineTo(x + bh * 2f, (h - bh).toFloat())
                s.lineTo(x + bh, h.toFloat())
                s.close()
                val lit = x + bh >= fillFrom && x <= fillTo
                p.color = if (lit) YELLOW else 0x40ffc21a
                c.drawPath(s, p)
                x += bh * 2f
            }
            if (!indeterminate && shown < target) shown = min(target, shown + 0.04f)
            // thin top rule
            p.color = 0x55d0161a
            c.drawRect(0f, dp(6f).toFloat(), w.toFloat(), dp(7f).toFloat(), p)

            if (running) postInvalidateDelayed(33L)
            else if (indeterminate || shown < target) postInvalidateOnAnimation()
        }
    }

    // steel panel with bevelled edge and a red corner notch
    private inner class PanelDrawable : Drawable() {
        val p = Paint(Paint.ANTI_ALIAS_FLAG)

        override fun draw(c: Canvas) {
            val b = bounds
            val cut = dp(18f).toFloat()
            val path = Path().apply {
                moveTo(b.left + cut, b.top.toFloat())
                lineTo(b.right.toFloat(), b.top.toFloat())
                lineTo(b.right.toFloat(), b.bottom - cut)
                lineTo(b.right - cut, b.bottom.toFloat())
                lineTo(b.left.toFloat(), b.bottom.toFloat())
                lineTo(b.left.toFloat(), b.top + cut)
                close()
            }
            p.style = Paint.Style.FILL
            p.shader = LinearGradient(0f, b.top.toFloat(), 0f, b.bottom.toFloat(), 0xe6202327.toInt(), 0xe6101214.toInt(), Shader.TileMode.CLAMP)
            c.drawPath(path, p)
            p.shader = null
            p.style = Paint.Style.STROKE
            p.strokeWidth = dp(1.5f).toFloat()
            p.color = STEEL_EDGE
            c.drawPath(path, p)
            p.style = Paint.Style.FILL
            p.color = RED
            val notch = Path().apply {
                moveTo(b.left.toFloat(), b.top + cut)
                lineTo(b.left + cut, b.top.toFloat())
                lineTo(b.left + cut + dp(6f), b.top.toFloat())
                lineTo(b.left.toFloat(), b.top + cut + dp(6f))
                close()
            }
            c.drawPath(notch, p)
            // rivets in the corners
            p.color = 0xff5a6066.toInt()
            val rr = dp(1.6f).toFloat()
            val inset = dp(7f).toFloat()
            c.drawCircle(b.right - inset, b.top + inset, rr, p)
            c.drawCircle(b.left + inset, b.bottom - inset, rr, p)
        }

        override fun setAlpha(alpha: Int) {}
        override fun setColorFilter(colorFilter: ColorFilter?) {}
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
    }

    // slanted menu button; brighter while pressed; the primary one (PLAY) breathes and a shine runs across it when ready
    private inner class ButtonDrawable(val primary: Boolean) : Drawable() {
        var pressed: Boolean = false
        var disabled: Boolean = false
        var pulse: Float = 0f
        var shine: Float = -1f
        var anim: ValueAnimator? = null
        val p = Paint(Paint.ANTI_ALIAS_FLAG)

        fun setReady(on: Boolean) {
            disabled = !on
            if (on && primary && anim == null) {
                anim = ValueAnimator.ofFloat(0f, 1f).apply {
                    duration = 2600L
                    repeatCount = ValueAnimator.INFINITE
                    addUpdateListener { a ->
                        val f = a.animatedValue as Float
                        pulse = 0.5f - 0.5f * cos(f * Math.PI * 2.0).toFloat()
                        shine = if (f < 0.45f) f / 0.45f else -1f
                        invalidateSelf()
                    }
                    start()
                }
            } else if (!on && anim != null) {
                anim?.cancel()
                anim = null
                pulse = 0f
                shine = -1f
            }
            invalidateSelf()
        }

        override fun isStateful(): Boolean = true

        override fun onStateChange(state: IntArray): Boolean {
            val pr = android.R.attr.state_pressed in state
            if (pr != pressed) {
                pressed = pr
                invalidateSelf()
                return true
            }
            return false
        }

        override fun draw(c: Canvas) {
            val b = bounds
            val sl = dp(14f).toFloat()
            val path = Path().apply {
                moveTo(b.left.toFloat(), b.top.toFloat())
                lineTo(b.right - sl, b.top.toFloat())
                lineTo(b.right.toFloat(), b.top + b.height() / 2f)
                lineTo(b.right - sl, b.bottom.toFloat())
                lineTo(b.left.toFloat(), b.bottom.toFloat())
                close()
            }
            val top: Int
            val bot: Int
            val edge: Int
            when {
                primary && disabled -> {
                    top = 0xff4a1416.toInt()
                    bot = 0xff2a0c0d.toInt()
                    edge = 0xff5a2a2a.toInt()
                }
                primary -> {
                    top = if (pressed) 0xffff4a3e.toInt() else RED
                    bot = if (pressed) RED else RED_DARK
                    edge = blend(0xffff7a6e.toInt(), 0xffffe08a.toInt(), pulse)
                }
                else -> {
                    top = if (pressed) 0xff5e646a.toInt() else STEEL_LIGHT
                    bot = if (pressed) STEEL_LIGHT else STEEL
                    edge = if (pressed) RED_GLOW else STEEL_EDGE
                }
            }
            p.style = Paint.Style.FILL
            p.shader = LinearGradient(0f, b.top.toFloat(), 0f, b.bottom.toFloat(), top, bot, Shader.TileMode.CLAMP)
            c.drawPath(path, p)
            p.shader = null
            if (shine >= 0f) {
                // a bright band sweeping left to right
                val x = b.left - b.height() + (b.width() + b.height() * 2f) * shine
                c.save()
                c.clipPath(path)
                p.shader = LinearGradient(
                    x - b.height(),
                    0f,
                    x + b.height(),
                    0f,
                    intArrayOf(0x00ffffff, 0x50ffffff, 0x00ffffff),
                    null,
                    Shader.TileMode.CLAMP
                )
                c.drawRect(b, p)
                p.shader = null
                c.restore()
            }
            p.style = Paint.Style.STROKE
            p.strokeWidth = dp(1.5f) + if (primary) dp(1f) * pulse else 0f
            p.color = edge
            c.drawPath(path, p)
            // accent bar on the left
            p.style = Paint.Style.FILL
            p.color = if (primary) (if (disabled) 0xff6a5a20.toInt() else YELLOW) else RED
            c.drawRect(b.left.toFloat(), b.top.toFloat(), (b.left + dp(5f)).toFloat(), b.bottom.toFloat(), p)
        }

        override fun setAlpha(alpha: Int) {}
        override fun setColorFilter(colorFilter: ColorFilter?) {}
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
    }

    // on/off switch: a steel track that turns red, with a knob sliding across
    private inner class SwitchView(c: Context, var on: Boolean) : View(c) {
        var pos: Float = if (on) 1f else 0f
        var anim: ValueAnimator? = null
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        val r = RectF()

        fun set(v: Boolean, animate: Boolean) {
            on = v
            anim?.cancel()
            if (!animate) {
                pos = if (v) 1f else 0f
                invalidate()
                return
            }
            anim = ValueAnimator.ofFloat(pos, if (v) 1f else 0f).apply {
                duration = 170L
                interpolator = DecelerateInterpolator()
                addUpdateListener { a ->
                    pos = a.animatedValue as Float
                    invalidate()
                }
                start()
            }
        }

        override fun onDraw(c: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            val inset = dp(1f).toFloat()
            r.set(inset, inset + dp(2f), w - inset, h - inset - dp(2f))
            val rad = dp(3f).toFloat()
            p.style = Paint.Style.FILL
            p.shader = LinearGradient(
                0f,
                r.top,
                0f,
                r.bottom,
                blend(STEEL, RED, pos),
                blend(0xff1c1e21.toInt(), RED_DARK, pos),
                Shader.TileMode.CLAMP
            )
            c.drawRoundRect(r, rad, rad, p)
            p.shader = null
            p.style = Paint.Style.STROKE
            p.strokeWidth = dp(1f).toFloat()
            p.color = blend(STEEL_EDGE, 0xffff6a5e.toInt(), pos)
            c.drawRoundRect(r, rad, rad, p)
            // ON / OFF letters on the free side
            p.style = Paint.Style.FILL
            p.typeface = condensedBold
            p.textSize = dp(9f).toFloat()
            p.textAlign = Paint.Align.CENTER
            val kw = h - dp(2f)
            val kx = r.left + (r.width() - kw) * pos
            p.color = blend(0x00ffffff, TEXT, pos)
            c.drawText("ON", r.left + (r.width() - kw) / 2f, h / 2f + dp(3f), p)
            p.color = blend(TEXT_DIM, 0x00ffffff, pos)
            c.drawText("OFF", r.right - (r.width() - kw) / 2f, h / 2f + dp(3f), p)
            // the knob
            r.set(kx + dp(1f), dp(1f).toFloat(), kx + kw - dp(1f), h - dp(1f))
            p.shader = LinearGradient(0f, r.top, 0f, r.bottom, 0xffd9dcdf.toInt(), 0xff8d939a.toInt(), Shader.TileMode.CLAMP)
            c.drawRoundRect(r, rad, rad, p)
            p.shader = null
            p.color = blend(0xff3a3f45.toInt(), YELLOW, pos)
            c.drawRect(r.centerX() - dp(1f), r.top + dp(5f), r.centerX() + dp(1f), r.bottom - dp(5f), p)
        }
    }

    // a row of steps: drag along it (or tap a point); snaps to the values, ticks under the finger
    private inner class StepSlider(c: Context, val values: IntArray, var index: Int) : View(c) {
        var shown: Float = index.toFloat()
        var downX: Float = 0f
        var downY: Float = 0f
        var dragging: Boolean = false
        var listener: ((Int) -> Unit)? = null
        var anim: ValueAnimator? = null
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        val slop: Int = ViewConfiguration.get(c).scaledTouchSlop

        fun xOf(i: Float): Float {
            val l = dp(14f).toFloat()
            val r = (width - dp(14f)).toFloat()
            return if (values.size < 2) l else l + (r - l) * i / (values.size - 1)
        }

        fun nearest(x: Float): Int {
            val l = dp(14f).toFloat()
            val r = (width - dp(14f)).toFloat()
            val i = ((x - l) / max(1f, r - l) * (values.size - 1)).roundToInt()
            return max(0, min(values.size - 1, i))
        }

        fun setIndex(i: Int, animate: Boolean) {
            index = i
            anim?.cancel()
            if (!animate) {
                shown = i.toFloat()
                invalidate()
                return
            }
            anim = ValueAnimator.ofFloat(shown, i.toFloat()).apply {
                duration = 140L
                interpolator = DecelerateInterpolator()
                addUpdateListener { a ->
                    shown = a.animatedValue as Float
                    invalidate()
                }
                start()
            }
        }

        fun moveTo(x: Float) {
            val i = nearest(x)
            if (i == index) return
            setIndex(i, true)
            performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK)
            listener?.invoke(i)
        }

        override fun onTouchEvent(e: MotionEvent): Boolean {
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    downX = e.x
                    downY = e.y
                    dragging = false
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (!dragging && abs(e.x - downX) > slop && abs(e.x - downX) > abs(e.y - downY)) {
                        dragging = true
                        parent?.requestDisallowInterceptTouchEvent(true) // the panel does not scroll away under the drag
                        invalidate()
                    }
                    if (dragging) moveTo(e.x)
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    if (!dragging) moveTo(e.x) // a tap: straight to that point
                    dragging = false
                    parent?.requestDisallowInterceptTouchEvent(false)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    dragging = false
                    invalidate()
                    return true
                }
            }
            return super.onTouchEvent(e)
        }

        override fun onDraw(c: Canvas) {
            val cy = height / 2f
            val x0 = xOf(0f)
            val x1 = xOf((values.size - 1).toFloat())
            val xs = xOf(shown)
            p.style = Paint.Style.FILL
            p.color = 0xff2a2d31.toInt()
            c.drawRect(x0, cy - dp(2f), x1, cy + dp(2f), p)
            p.color = 0xff4a4f55.toInt()
            c.drawRect(x0, cy - dp(2f), x1, cy - dp(1f), p)
            p.shader = LinearGradient(x0, 0f, max(x0 + 1f, xs), 0f, RED_DARK, RED, Shader.TileMode.CLAMP)
            c.drawRect(x0, cy - dp(2f), xs, cy + dp(2f), p)
            p.shader = null
            for (i in values.indices) {
                val x = xOf(i.toFloat())
                p.color = if (i <= shown + 0.01f) 0xffffc21a.toInt() else 0x55ffffff
                c.drawRect(x - dp(0.75f), cy + dp(5f), x + dp(0.75f), cy + dp(8f), p)
            }
            // the thumb: a diamond, bigger while dragged
            val s = dp(if (dragging) 10f else 8f).toFloat()
            val d = Path().apply {
                moveTo(xs, cy - s)
                lineTo(xs + s, cy)
                lineTo(xs, cy + s)
                lineTo(xs - s, cy)
                close()
            }
            if (dragging) {
                p.color = 0x40ffc21a
                c.drawCircle(xs, cy, s * 1.7f, p)
            }
            p.color = YELLOW
            c.drawPath(d, p)
            p.style = Paint.Style.STROKE
            p.strokeWidth = dp(1.2f).toFloat()
            p.color = 0xff3a2a00.toInt()
            c.drawPath(d, p)
        }
    }

    companion object {
        // palette
        const val RED = 0xffd0161a.toInt()
        const val RED_DARK = 0xff6e0a0c.toInt()
        const val RED_GLOW = 0xffff3b30.toInt()
        const val STEEL = 0xff2a2d31.toInt()
        const val STEEL_LIGHT = 0xff4a4f55.toInt()
        const val STEEL_EDGE = 0xff7b828a.toInt()
        const val TEXT = 0xffeceae4.toInt()
        const val TEXT_DIM = 0xff9da3a8.toInt()
        const val YELLOW = 0xffffc21a.toInt()

        private const val EMBERS = 46
        private val TABS = arrayOf("GAME", "CONTROLS", "GRAPHICS", "SYSTEM")
        private val UI_SCALES = intArrayOf(100, 110, 120, 130, 140, 150, 160, 170, 180, 190, 200)

        // The game build this app runs: RA3 Native - the retail / EA app 1.12, RA3 Native Steam - the Steam 1.13 (the
        // Steam folder also holds the old 1.12, which the Steam app ignores). File name, SHA-256 (runtime/game_build.h).
        private val GAME_FILES = if (BuildConfig.STEAM) arrayOf("ra3_1.13.game") else arrayOf("ra3_1.12.game")
        private val GAME_SHA256 = if (BuildConfig.STEAM) {
            arrayOf("e4016847423869b3d4e6a5ae4c74228f2083c65e34416104635602c5526b3eee") // 1.13, Steam
        } else {
            arrayOf("5d6540ca9d2ee431a99d8051f5cfe22f8240b42a3b52d0de094dda8d7d4508e8") // 1.12, retail / EA app
        }

        private val TIPS = arrayOf(
            "TWO-FINGER DRAG TURNS THE CAMERA  •  ITS SPEED IS IN THE LAUNCHER, CONTROLS",
            "THE BUTTONS ALONG THE TOP OF THE SCREEN ACT AS KEYBOARD KEYS AND MOUSE BUTTONS",
            "HUD SIZE, BUTTON SIZE AND OPACITY  •  LAUNCHER, CONTROLS",
            "VULKAN RENDERER AND THE PERFORMANCE OVERLAY  •  LAUNCHER, GRAPHICS",
            "THE FIRST START PREPARES THE SHADERS AND TAKES LONGER  •  LATER STARTS ARE FASTER",
            "WIDE SCREEN SHOWS MORE OF THE MAP  •  LAUNCHER, GRAPHICS",
            "GAMEPADS, MICE AND KEYBOARDS WORK TOO  •  GAMEPAD BUTTONS: LAUNCHER, CONTROLS"
        )

        fun newerVersion(a: String, b: String): Boolean {
            val x = a.split(Regex("[.-]"))
            val y = b.split(Regex("[.-]"))
            for (i in 0 until 3) {
                val p = try {
                    if (i < x.size) x[i].toInt() else 0
                } catch (_: NumberFormatException) {
                    return false
                }
                val q = try {
                    if (i < y.size) y[i].toInt() else 0
                } catch (_: NumberFormatException) {
                    return false
                }
                if (p != q) return p > q
            }
            return false
        }

        // ---- recommended settings: the GPU's name from a throw-away OpenGL ES context
        fun gpuName(): String {
            val d = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
            var r = ""
            try {
                val ver = IntArray(2)
                if (!EGL14.eglInitialize(d, ver, 0, ver, 1)) return ""
                val attr = intArrayOf(
                    EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                    EGL14.EGL_NONE
                )
                val cfgs = arrayOfNulls<EGLConfig>(1)
                val n = IntArray(1)
                if (!EGL14.eglChooseConfig(d, attr, 0, cfgs, 0, 1, n, 0) || n[0] < 1) return ""
                val c = EGL14.eglCreateContext(
                    d,
                    cfgs[0],
                    EGL14.EGL_NO_CONTEXT,
                    intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE),
                    0
                )
                val sf = EGL14.eglCreatePbufferSurface(
                    d,
                    cfgs[0],
                    intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE),
                    0
                )
                if (EGL14.eglMakeCurrent(d, sf, sf, c)) {
                    val g = GLES20.glGetString(GLES20.GL_RENDERER)
                    if (g != null) r = g
                }
                EGL14.eglMakeCurrent(d, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
                EGL14.eglDestroySurface(d, sf)
                EGL14.eglDestroyContext(d, c)
            } catch (_: Throwable) {
            } finally {
                EGL14.eglTerminate(d)
            }
            return r
        }

        private fun indexOf(values: IntArray, v: Int): Int {
            var i = 0
            for (k in values.indices) if (values[k] <= v) i = k
            return i
        }

        private fun childCI(dir: File?, name: String): File? {
            val l = dir?.listFiles() ?: return null
            return l.firstOrNull { it.name.equals(name, ignoreCase = true) }
        }

        // a mod folder can hold several versions (Mod_1.0.skudef, Mod_1.1.skudef): the newest one
        private fun cmpVersion(a: String, b: String): Int {
            val x = a.split(Regex("[^0-9]+"))
            val y = b.split(Regex("[^0-9]+"))
            for (i in 0 until max(x.size, y.size)) {
                val p = if (i < x.size && x[i].isNotEmpty()) {
                    (if (x[i].length > 12) x[i].substring(0, 12) else x[i]).toLong()
                } else {
                    -1L
                }
                val q = if (i < y.size && y[i].isNotEmpty()) {
                    (if (y[i].length > 12) y[i].substring(0, 12) else y[i]).toLong()
                } else {
                    -1L
                }
                if (p != q) return p.compareTo(q)
            }
            return a.compareTo(b, ignoreCase = true)
        }

        // the log is on by default in test builds (nightly) and off in releases (it costs CPU time and storage)
        // the Vulkan switch starts on for testers who picked Vulkan with the /sdcard/ra3_vulkan file
        private fun vulkanDefault(): Boolean = File("/sdcard/ra3_vulkan").exists()

        private fun logDefault(): Boolean =
            !Character.isDigit(if (BuildConfig.VERSION_NAME.isEmpty()) 'x' else BuildConfig.VERSION_NAME[0])

        private fun isGameFile(name: String): Boolean = GAME_FILES.any { name.equals(it, ignoreCase = true) }

        // the preferred game file directly in this folder
        private fun gameFileIn(dir: File): File? {
            val l = dir.listFiles() ?: return null
            for (g in GAME_FILES) {
                for (f in l) if (f.name.equals(g, ignoreCase = true)) return f
            }
            return null
        }

        private fun sha256(f: File): String = try {
            FileInputStream(f).use { input ->
                val md = MessageDigest.getInstance("SHA-256")
                val buf = ByteArray(1 shl 16)
                while (true) {
                    val k = input.read(buf)
                    if (k <= 0) break
                    md.update(buf, 0, k)
                }
                val sb = StringBuilder()
                for (x in md.digest()) sb.append(String.format(Locale.ROOT, "%02x", x.toInt() and 255))
                sb.toString()
            }
        } catch (_: Exception) {
            ""
        }

        // read the archive's header and file index, so it is already in memory when the game opens the archive
        private fun preloadIndex(f: File) {
            try {
                RandomAccessFile(f, "r").use { r ->
                    val h = ByteArray(16)
                    r.readFully(h)
                    val index = ((h[12].toInt() and 255) shl 24) or
                        ((h[13].toInt() and 255) shl 16) or
                        ((h[14].toInt() and 255) shl 8) or
                        (h[15].toInt() and 255) // big-endian
                    val n = min(max(index, 0).toLong(), min(r.length(), 8L shl 20)).toInt()
                    val buf = ByteArray(64 shl 10)
                    var done = 16
                    while (done < n) {
                        val k = r.read(buf, 0, min(buf.size, n - done))
                        if (k <= 0) break
                        done += k
                    }
                }
            } catch (_: Exception) {
            }
        }

        // a path from the game's configs (backslashes, any letter case) inside the game folder
        private fun resolve(root: File, rel: String): File? {
            var cur = root
            for (part in rel.replace('\\', '/').split("/")) {
                if (part.isEmpty()) continue
                val exact = File(cur, part)
                if (exact.exists()) {
                    cur = exact
                    continue
                }
                val l = cur.listFiles()
                val hit = l?.firstOrNull { it.name.equals(part, ignoreCase = true) } ?: return null
                cur = hit
            }
            return cur
        }

        private fun le(v: Int): ByteArray = byteArrayOf(
            v.toByte(),
            (v shr 8).toByte(),
            (v shr 16).toByte(),
            (v shr 24).toByte()
        )

        // the text's coverage, one byte a pixel
        private fun alphaOf(s: String, paint: Paint, w: Int, h: Int, baseline: Float): ByteArray {
            val b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
            val c = Canvas(b)
            val q = Paint(paint).apply {
                color = 0xffffffff.toInt()
                textAlign = Paint.Align.LEFT
            }
            c.drawText(s, 0f, baseline, q)
            val pix = IntArray(w * h)
            b.getPixels(pix, 0, w, 0, 0, w, h)
            b.recycle()
            val a = ByteArray(w * h)
            for (i in pix.indices) a[i] = (pix[i] ushr 24).toByte()
            return a
        }

        private fun readText(f: File): String {
            val sb = StringBuilder()
            try {
                BufferedReader(FileReader(f)).use { r ->
                    while (true) {
                        val l = r.readLine() ?: break
                        sb.append(l).append('\n')
                    }
                }
            } catch (_: Exception) {
            }
            return sb.toString()
        }

        internal fun blend(a: Int, b: Int, kIn: Float): Int {
            val k = max(0f, min(1f, kIn))
            val ar = (a shr 16) and 255
            val ag = (a shr 8) and 255
            val ab = a and 255
            val aa = a ushr 24
            val br = (b shr 16) and 255
            val bg = (b shr 8) and 255
            val bb = b and 255
            val ba = b ushr 24
            return (((aa + (ba - aa) * k).toInt() shl 24)
                or ((ar + (br - ar) * k).toInt() shl 16)
                or ((ag + (bg - ag) * k).toInt() shl 8)
                or (ab + (bb - ab) * k).toInt())
        }

        // "V0.2.0 · BUILD 1A2B3C4D" for releases, "NIGHTLY · BUILD 1A2B3C4D" for test builds
        private fun versionLabel(): String {
            val id = BuildConfig.BUILD_ID.substring(0, min(8, BuildConfig.BUILD_ID.length)).uppercase(Locale.ROOT)
            val v = BuildConfig.VERSION_NAME
            val head = if (Character.isDigit(if (v.isEmpty()) 'x' else v[0])) "V$v" else v.uppercase(Locale.ROOT)
            return "$head \u00b7 BUILD $id"
        }
    }
}
