package com.recomp.host

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.ColorSpace
import android.graphics.Rect
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.util.Log
import android.view.Choreographer
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.Surface
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast
import org.ra3native.R
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * WP2.5 / P4 End-to-End Interactive Route-B Win32 desktop host Activity shell.
 *
 * Key desktop behaviors wired directly to `librecomp_runtime_core.so`:
 *  1. Event-driven `ANativeWindow` presentation from low-39-bit GDI top-down DIB (0% idle CPU spin).
 *  2. Custom `Win32InputConnection` (`fullEditor = false`, disabling GameTextInput) -> native `ImeBridge`.
 *  3. Edge-gesture exclusion for stylus strokes (`systemGestureExclusionRects`, API 29+).
 *  4. Mouse right-click / stylus secondary button suppression against Android `KEYCODE_BACK`.
 *  5. Batched historical `MotionEvent` forwarding -> native `StylusInputRouter` + WinTab 1.4 SPSC ring.
 *  6. Live `hudContext` (`createConfigurationContext`) localized toolbar (`en`/`ja`/`zh-cn`/`zh-tw`)
 *     + real SAF Open/Save round-trip + live on-device hardware diagnostics dialog.
 *
 * Target-application specifics (sandbox layout, PE load/boot, licensing, menu
 * extensions, and app-specific workspace heuristics) are isolated behind
 * `RecompTargetHostAdapter` under `apps/<targetApp>/android/kotlin/`.
 */
open class RecompGameActivity : Activity(), SurfaceHolder.Callback {

    private val targetAdapter: RecompTargetHostAdapter = RecompTargetHostAdapters.create()

    private val logTag: String
        get() = targetAdapter.logTag

    private val targetHostContext: RecompTargetHostAdapter.HostContext =
        object : RecompTargetHostAdapter.HostContext {
            override val activity: Activity
                get() = this@RecompGameActivity
            override val hudContext: Context
                get() = this@RecompGameActivity.hudContext
            override val safDialogBridge: SafDialogBridge
                get() = this@RecompGameActivity.safDialogBridge
            override val targetInstallDir: File
                get() = this@RecompGameActivity.targetInstallDir
            override val isLifecycleStopping: Boolean
                get() = lifecycleStopping
            override val isTargetBooted: Boolean
                get() = targetBooted
            override val isMachineIdentityReady: Boolean
                get() = machineIdentityReady
            override val isTopToolbarVisible: Boolean
                get() = topToolbarView?.visibility == View.VISIBLE

            override fun dp(v: Int): Int = this@RecompGameActivity.dp(v)

            override fun makeHudButton(label: String, bgHex: String, onClick: () -> Unit): Button =
                this@RecompGameActivity.makeHudButton(label, bgHex, onClick)

            override fun requestPresentFrame() = this@RecompGameActivity.requestPresentFrame()

            override fun refreshStatusStrip() = this@RecompGameActivity.refreshStatusStrip()

            override fun syncNativeHostMenu() = this@RecompGameActivity.syncNativeHostMenu()

            override fun applyChromeAndSafeAreaInsets() =
                this@RecompGameActivity.applyChromeAndSafeAreaInsets()

            override fun triggerTargetBoot() = this@RecompGameActivity.triggerTargetBoot()

            override fun relaunchInFreshProcess(message: String) =
                this@RecompGameActivity.relaunchInFreshProcess(message)

            override fun requestAutoShowSoftKeyboard(reason: String) =
                this@RecompGameActivity.requestAutoShowSoftKeyboard(reason)
        }

    lateinit var safDialogBridge: SafDialogBridge
        private set

    lateinit var localeController: LocaleShellController
        private set

    lateinit var hudContext: Context
        private set

    private var hostSurfaceView: SurfaceView? = null
    private var canvasCursorOverlayView: ImageView? = null
    private var topToolbarView: View? = null
    private var hideBarBtn: Button? = null
    private var surfaceContainer: FrameLayout? = null
    private var statusTextView: TextView? = null
    private var localeBtn: Button? = null
    private var activeInputConnection: Win32InputConnection? = null
    private var hostMenuSupported: Boolean = false
    private var useInjectedMenuMode: Boolean = false
    private var startupPending: Boolean = false
    private var cleanExitHandled: Boolean = false
    private var exitProcessOnDestroy: Boolean = false
    private var latestRawInsets = DisplaySafeAreaPolicy.RawDisplayInsets()
    private var restoreToolbarDialog: AlertDialog? = null
    private var deleteConfirmDialog: AlertDialog? = null
    private val mainUiHandler = android.os.Handler(android.os.Looper.getMainLooper())
    private val presentScheduled = AtomicBoolean(false)
    private val surfaceReady = AtomicBoolean(false)
    @Volatile
    private var lifecycleStopping = false
    private val nullPointerIcon: PointerIcon by lazy(LazyThreadSafetyMode.NONE) {
        PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL)
    }
    // Software presentation runs on its own vsync-driven render thread.
    // Surface access is serialized with surfaceDestroyed/onDestroy through
    // renderSurfaceLock so the native buffer is never used after invalidation.
    private val renderSurfaceLock = Any()
    @Volatile
    private var renderSurface: Surface? = null
    private val renderThread = android.os.HandlerThread(
        "recomp-render-present",
        android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY,
    ).apply { start() }
    private val renderHandler = android.os.Handler(renderThread.looper)
    @Volatile
    private var renderChoreographer: Choreographer? = null

    private var latestImeText: String = ""
    private var lastSoftKeyboardRequestGeneration: Long = 0L
    private var lastCaretAnchorGeneration: Long = 0L
    private var lastImeCancelGeneration: Long = 0L
    private var lastImeHostDiagnostics: String = ""
    private var lastImeVisible: Boolean = false
    private val caretAnchorPx = FloatArray(3)
    private val preImeBypassedKeyCodes = HashSet<Int>()
    private data class CachedCustomCursor(
        val bitmap: Bitmap,
        val hotX: Float,
        val hotY: Float,
    )
    private var stylusOverCanvas: Boolean = false
    private var stylusStrokeOnCanvas: Boolean = false
    private var activeCanvasOverlaySource: Boolean = false
    private var canvasOverlayProximityActive: Boolean = false
    private var lastCanvasPointerX: Float = Float.NaN
    private var lastCanvasPointerY: Float = Float.NaN
    private var lastCanvasHoverX: Float = Float.NaN
    private var lastCanvasHoverY: Float = Float.NaN
    private var lastCanvasHoverTimeMs: Long = Long.MIN_VALUE
    private var lastResolvedCursorState: Long = Long.MIN_VALUE
    // Hardware PointerIcon kept strictly on fast integer system types
    // (TYPE_NULL for both brush tools and custom-bitmap tools, or a system
    // resize icon) so Android 16's PointerChoreographer never blocks pen-down
    // on TYPE_CUSTOM Binder Bitmap uploads after HOVER_EXIT resets the icon.
    private var activeCanvasHardwarePointerIcon: PointerIcon? = null
    private var activeCanvasOverlayCursor: CachedCustomCursor? = null
    private var displayedOverlayCursor: CachedCustomCursor? = null
    private var lastDisplayedCanvasIcon: PointerIcon? = null
    private var appliedSurfacePointerIcon: PointerIcon? = null
    private val customCursorCache = HashMap<Long, CachedCustomCursor>()
    private val systemPointerIconCache = HashMap<Int, PointerIcon>()
    private val cursorExportMeta = IntArray(4)
    private val surfaceWindowLoc = IntArray(2)
    private val hideCanvasCursorOverlayRunnable = Runnable {
        canvasOverlayProximityActive = false
        hideCanvasCursorOverlayImmediately()
    }
    private val canvasPointerRefreshPending = AtomicBoolean(false)
    private val refreshCanvasPointerIconRunnable = Runnable {
        canvasPointerRefreshPending.set(false)
        if (lifecycleStopping) return@Runnable
        syncActiveCanvasCursorState()
        if (stylusOverCanvas) {
            pushStationarySurfacePointerIcon(activeCanvasHardwarePointerIcon ?: nullPointerIcon)
            updateCanvasCursorOverlayVisual()
        } else {
            lastDisplayedCanvasIcon = null
            applySurfacePointerIcon(null)
            hideCanvasCursorOverlayImmediately()
        }
    }
    private val delayedCanvasPointerRefreshRunnable = Runnable {
        if (lifecycleStopping || !stylusOverCanvas) return@Runnable
        syncActiveCanvasCursorState()
        pushStationarySurfacePointerIcon(activeCanvasHardwarePointerIcon ?: nullPointerIcon)
        updateCanvasCursorOverlayVisual()
    }
    private class DeferredPointerEvent {
        var deviceId: Int = 0
        var pointerId: Int = 0
        var tool: Int = 0
        var action: Int = 0
        var rawAction: Int = 0
        var x: Float = 0f
        var y: Float = 0f
        var pressure: Float = 0f
        var tilt: Float = 0f
        var orient: Float = 0f
        var buttons: Int = 0
        var eventTime: Long = 0L
        var historyCount: Int = 0
        var historyX: FloatArray = FloatArray(0)
        var historyY: FloatArray = FloatArray(0)
        var historyP: FloatArray = FloatArray(0)
        var historyT: LongArray = LongArray(0)

        fun ensureHistory(count: Int) {
            if (historyX.size < count) {
                historyX = FloatArray(count)
                historyY = FloatArray(count)
                historyP = FloatArray(count)
                historyT = LongArray(count)
            }
        }
    }
    private val deferredPointerLock = Any()
    private val deferredPointerEvents = ArrayDeque<DeferredPointerEvent>()
    private val deferredPointerPool = ArrayDeque<DeferredPointerEvent>()
    private val deferredPointerThread = android.os.HandlerThread(
        "recomp-stylus-input",
        android.os.Process.THREAD_PRIORITY_DEFAULT,
    ).apply { start() }
    private val deferredPointerHandler = android.os.Handler(deferredPointerThread.looper)
    private var deferredPointerDrainScheduled = false
    private val deferredPointerKickHandler =
        android.os.Handler(android.os.Looper.getMainLooper())
    private var deferredPointerKickPending = false
    private val deferredPointerKick = Runnable {
        deferredPointerKickPending = false
        var start = false
        synchronized(deferredPointerLock) {
            if (!deferredPointerDrainScheduled && deferredPointerEvents.isNotEmpty()) {
                deferredPointerDrainScheduled = true
                start = true
            }
        }
        if (start) deferredPointerHandler.post(deferredPointerDrain)
    }
    // Called both after enqueue (so HOVER_EXIT/CANCEL and devices without a
    // resolve-pointer callback can never strand UP) and from
    // onResolvePointerIcon(). The kick only posts to the main-looper tail;
    // resolve, when it happens, is still part of the current event callback.
    private fun scheduleDeferredPointerDrain() {
        val hasPending = synchronized(deferredPointerLock) { deferredPointerEvents.isNotEmpty() }
        if (!hasPending || deferredPointerKickPending) return
        deferredPointerKickPending = true
        if (!deferredPointerKickHandler.post(deferredPointerKick)) {
            deferredPointerKickPending = false
        }
    }
    // Finger/native touch and mouse native calls run on the UI thread. Before
    // one of those executes, finish all already-enqueued stylus packets so the
    // Guest sees native input in Android delivery order (important for palm
    // rejection during stylus proximity). Bounded wait avoids an ANR if the
    // worker is wedged/destroyed.
    private fun drainDeferredPointersBeforeSyncPath() {
        var startWorker = false
        synchronized(deferredPointerLock) {
            if (!deferredPointerDrainScheduled && deferredPointerEvents.isNotEmpty()) {
                deferredPointerDrainScheduled = true
                startWorker = true
            }
        }
        if (startWorker && !deferredPointerHandler.post(deferredPointerDrain)) {
            synchronized(deferredPointerLock) { deferredPointerDrainScheduled = false }
            return
        }
        val lock = deferredPointerLock as java.lang.Object
        synchronized(deferredPointerLock) {
            val deadline = android.os.SystemClock.uptimeMillis() + 100L
            while (deferredPointerDrainScheduled || deferredPointerEvents.isNotEmpty()) {
                val remaining = deadline - android.os.SystemClock.uptimeMillis()
                if (remaining <= 0L) break
                lock.wait(remaining)
            }
        }
    }
    private val deferredPointerDrain = Runnable {
        while (true) {
            var next: DeferredPointerEvent? = null
            synchronized(deferredPointerLock) {
                next = deferredPointerEvents.removeFirstOrNull()
                if (next == null) {
                    deferredPointerDrainScheduled = false
                    (deferredPointerLock as java.lang.Object).notifyAll()
                }
            }
            val p = next ?: return@Runnable
            val count = p.historyCount
            val rawAction = p.rawAction
            val dirty = RecompNativeBridge.nativeOnPointerEvent(
                p.deviceId,
                p.pointerId,
                p.tool,
                p.action,
                p.x,
                p.y,
                p.pressure,
                p.tilt,
                p.orient,
                p.buttons,
                p.eventTime,
                count,
                if (count > 0) p.historyX else null,
                if (count > 0) p.historyY else null,
                if (count > 0) p.historyP else null,
                if (count > 0) p.historyT else null,
            )
            synchronized(deferredPointerLock) { deferredPointerPool.addLast(p) }
            if (dirty) {
                runOnUiThread {
                    if (lifecycleStopping) return@runOnUiThread
                    requestPresentFrame()
                    if (rawAction == MotionEvent.ACTION_UP ||
                        rawAction == MotionEvent.ACTION_CANCEL
                    ) {
                        schedulePointerStatusStripRefresh()
                    }
                }
            }
        }
    }
    private val pointerStatusRefreshHandler =
        android.os.Handler(android.os.Looper.getMainLooper())
    private var pointerStatusRefreshPending = false
    private var pointerStatusRefreshLastUptime = 0L
    private val pointerStatusRefreshRunnable = Runnable {
        pointerStatusRefreshPending = false
        pointerStatusRefreshLastUptime = android.os.SystemClock.uptimeMillis()
        refreshStatusStrip()
    }
    private var targetBooted: Boolean = false
    @Volatile
    private var machineIdentityReady: Boolean = false
    private lateinit var targetInstallDir: File
    private val pendingHostDialogRequestId = AtomicLong(0L)
    private val pendingDeleteConfirmRequestId = AtomicLong(0L)

    private val renderFrameCallback = Choreographer.FrameCallback {
        presentScheduled.set(false)
        if (surfaceReady.get()) {
            onEventDrivenPresent()
        }
    }

    private fun readMachineIdentityAndroidId(): String? {
        val raw = Settings.Secure.getString(contentResolver, Settings.Secure.ANDROID_ID)?.trim()
        val valid = raw != null && raw.length == 16 &&
            raw.all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }
        if (!valid) {
            // Never log the identifier itself, and never fall back to build
            // fingerprint props (a security patch would change the System ID).
            Log.e(logTag, "Machine identity v2: ANDROID_ID missing or not 16 hex digits")
            return null
        }
        return raw!!.lowercase(java.util.Locale.ROOT)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // A system soft keyboard must never shrink the Guest desktop. Floating
        // keyboards overlay naturally; docked keyboards overlay from the bottom.
        window.setSoftInputMode(
            WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING or
                WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN,
        )
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            // Keep setDecorFitsSystemWindows(false) on API 30..36 when targetSdk < 35
            // so edge-to-edge layout and rounded-corner / cutout WindowInsets flow consistently.
            @Suppress("DEPRECATION")
            window.setDecorFitsSystemWindows(false)
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            }
        } else {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        useInjectedMenuMode = HostChromeSettings.load(this).useInjectedMenuMode
        safDialogBridge = SafDialogBridge(this).apply {
            externalDialogBusyCheck = { targetAdapter.isTargetDialogBusy() }
        }
        RecompNativeBridge.safFlushHandler = { uri, bytes ->
            safDialogBridge.writeBytesToUri(uri, bytes)
        }
        RecompNativeBridge.hostMenuActionHandler = { actionId ->
            runOnUiThread { handleHostMenuAction(actionId) }
        }
        RecompNativeBridge.hostCursorChangedHandler = {
            if (!lifecycleStopping && canvasPointerRefreshPending.compareAndSet(false, true)) {
                mainUiHandler.post(refreshCanvasPointerIconRunnable)
            }
        }
        RecompNativeBridge.hostDialogHandler = { requestId, isSave, defaultName, defaultExt ->
            if (!RecompNativeBridge.loaded) {
                RecompNativeBridge.nativeCompleteHostDialogRequest(requestId, "")
            } else if (!pendingHostDialogRequestId.compareAndSet(0L, requestId)) {
                // One document picker request is already active; never
                // overwrite its id or block this second Guest waiter.
                RecompNativeBridge.nativeCompleteHostDialogRequest(requestId, "")
            } else if (isSave) {
                safDialogBridge.launchSaveDialog(defaultName, defaultExt) { winPath ->
                    pendingHostDialogRequestId.compareAndSet(requestId, 0L)
                    RecompNativeBridge.nativeCompleteHostDialogRequest(requestId, winPath ?: "")
                }
            } else {
                safDialogBridge.launchOpenDialog { winPath ->
                    // Empty string = user cancelled; non-empty = staged S:\saf path.
                    pendingHostDialogRequestId.compareAndSet(requestId, 0L)
                    RecompNativeBridge.nativeCompleteHostDialogRequest(requestId, winPath ?: "")
                }
            }
        }
        RecompNativeBridge.hostDeleteConfirmHandler = { requestId, items, anyDir, permanent ->
            if (!RecompNativeBridge.loaded || lifecycleStopping) {
                RecompNativeBridge.nativeCompleteHostDeleteConfirm(requestId, false)
            } else if (!pendingDeleteConfirmRequestId.compareAndSet(0L, requestId)) {
                RecompNativeBridge.nativeCompleteHostDeleteConfirm(requestId, false)
            } else {
                runOnUiThread {
                    showHostDeleteConfirmDialog(requestId, items, anyDir, permanent)
                }
            }
        }
        localeController = LocaleShellController(
            activity = this,
            packagedLocalesProvider = { targetAdapter.packagedTranslationLocales(this) },
            missingTranslationFallback = { targetAdapter.fallbackLocaleForUnpackaged(it) },
        )
        hudContext = localeController.createHudContext()

        val effLocale = localeController.resolveEffectiveLocale().tag
        val sandboxRootFile = File(filesDir, "sandbox_c").apply { mkdirs() }
        val sandboxRoot = sandboxRootFile.absolutePath
        val safRoot = File(filesDir, "saf_shadow").apply { mkdirs() }.absolutePath
        ensureWindowsSandboxDirs(sandboxRootFile)
        val installSubdir = targetAdapter.installSubdirectory
        targetInstallDir = if (!installSubdir.isNullOrEmpty()) {
            File(sandboxRootFile, installSubdir).apply { mkdirs() }
        } else {
            sandboxRootFile
        }
        val bundledRoot = targetAdapter.bundledAssetRoot
        if (!bundledRoot.isNullOrEmpty()) {
            extractBundledAssetsIfPresent(bundledRoot, targetInstallDir)
        }

        val machineSeed = if (RecompNativeBridge.loaded) {
            readMachineIdentityAndroidId() ?: if (targetAdapter.requiresMachineIdentity) null else ""
        } else {
            null
        }
        if (RecompNativeBridge.loaded && machineSeed != null) {
            val initSummary = RecompNativeBridge.nativeInitRuntime(sandboxRoot, safRoot, effLocale, machineSeed)
            Log.i(logTag, "Init: $initSummary")
            machineIdentityReady = initSummary.startsWith("runtime=ok")
            if (machineIdentityReady) {
                val stylusMapping = StylusMappingSettings.load(this)
                if (!RecompNativeBridge.nativeSetStylusMapping(
                        stylusMapping.primary,
                        stylusMapping.secondary,
                        stylusMapping.eraserTip,
                        stylusMapping.primaryChord,
                        stylusMapping.secondaryChord,
                    )
                ) {
                    Log.w(logTag, "Could not install saved stylus mapping")
                }
                targetAdapter.onRuntimeInitialized(targetHostContext)
                configureDisplayColorProfile()
                val loadResult = targetAdapter.loadTargetBinary(targetInstallDir)
                if (loadResult != null) {
                    hostMenuSupported = loadResult.hostMenuSupported
                    startupPending = loadResult.startupPending
                    lastSoftKeyboardRequestGeneration =
                        RecompNativeBridge.nativeGetSoftKeyboardRequestGeneration()
                    lastImeCancelGeneration =
                        RecompNativeBridge.nativeGetImeCancelGeneration()
                    targetAdapter.syncInitialGenerations()
                }
            } else {
                Log.e(logTag, "Machine identity v2 setup failed; target load skipped to avoid an unstable System ID")
            }
        } else if (RecompNativeBridge.loaded) {
            Log.e(logTag, "Machine identity v2 unavailable; target load skipped")
        }

        localeController.lifecycleHook = object : LocaleShellController.GuestLifecycleHook {
            override fun postGuestWmClose() {
                // Interactive shell reaches clean Guest exit & SAF flush immediately before recreating
                localeController.onGuestExitProcessReached()
            }

            override fun flushPendingSafLeases(): Boolean =
                if (RecompNativeBridge.loaded) RecompNativeBridge.nativeFlushSafLeases() else true

            override fun onRestartReady(nextChoice: LocaleShellController.LocaleChoice) {
                if (RecompNativeBridge.loaded) {
                    RecompNativeBridge.nativeSetLocale(localeController.resolveEffectiveLocale(nextChoice).tag)
                }
                if (targetBooted) {
                    relaunchInFreshProcess(targetAdapter.restartStatusLabel(hudContext))
                } else {
                    recreate()
                }
            }
        }

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#202227"))
        }

        val sv = object : SurfaceView(this) {
            override fun onCheckIsTextEditor(): Boolean = true

            override fun dispatchKeyEventPreIme(event: KeyEvent): Boolean {
                if (targetBooted && RecompNativeBridge.loaded &&
                    (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP)
                ) {
                    if (event.action == KeyEvent.ACTION_UP &&
                        preImeBypassedKeyCodes.remove(event.keyCode)
                    ) {
                        if (forwardKeyEventToNative(event)) {
                            requestPresentFrame()
                            return true
                        }
                    }
                    val bypass = Win32VirtualKey.shouldBypassImeForHardwareKey(
                        event = event,
                        guestImeEnabled = RecompNativeBridge.nativeIsGuestImeEnabled(),
                        guestImeComposing = RecompNativeBridge.nativeIsGuestImeComposing(),
                    )
                    if (bypass) {
                        if (event.action == KeyEvent.ACTION_DOWN) {
                            preImeBypassedKeyCodes.add(event.keyCode)
                        }
                        if (forwardKeyEventToNative(event)) {
                            requestPresentFrame()
                            return true
                        }
                    }
                }
                return super.dispatchKeyEventPreIme(event)
            }

            override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
                outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN
                outAttrs.inputType = EditorInfo.TYPE_CLASS_TEXT
                val ic = Win32InputConnection(this)
                ic.listener = object : Win32InputConnection.NativeImeListener {
                    override fun onSetComposingText(text: String, cursorPos: Int) {
                        if (RecompNativeBridge.loaded) {
                            latestImeText = RecompNativeBridge.nativeOnImeEvent(0, text, cursorPos, 0, 0)
                            refreshStatusStrip()
                        }
                    }

                    override fun onCommitText(text: String) {
                        if (RecompNativeBridge.loaded) {
                            latestImeText = RecompNativeBridge.nativeOnImeEvent(1, text, 0, 0, 0)
                            refreshStatusStrip()
                        }
                    }

                    override fun onFinishComposing() {
                        if (RecompNativeBridge.loaded) {
                            latestImeText = RecompNativeBridge.nativeOnImeEvent(2, "", 0, 0, 0)
                            refreshStatusStrip()
                        }
                    }

                    override fun onDeleteSurrounding(beforeLength: Int, afterLength: Int) {
                        if (RecompNativeBridge.loaded) {
                            latestImeText = RecompNativeBridge.nativeOnImeEvent(3, "", 0, beforeLength, afterLength)
                            refreshStatusStrip()
                        }
                    }

                    override fun onHardwareKeyEvent(event: KeyEvent) {
                        if (!RecompNativeBridge.loaded) return
                        if (event.action == KeyEvent.ACTION_DOWN &&
                            event.keyCode == KeyEvent.KEYCODE_DEL &&
                            !Win32VirtualKey.isHardwareKeyboardEvent(event)
                        ) {
                            latestImeText = RecompNativeBridge.nativeOnImeEvent(3, "", 0, 1, 0)
                            refreshStatusStrip()
                            return
                        }
                        if (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) {
                            if (forwardKeyEventToNative(event)) {
                                requestPresentFrame()
                            }
                        }
                    }
                }
                activeInputConnection = ic
                return ic
            }

            override fun onTouchEvent(event: MotionEvent): Boolean {
                return handleCanvasMotionEvent(event)
            }

            override fun onResolvePointerIcon(event: MotionEvent, pointerIndex: Int): PointerIcon? {
                // handleCanvasMotionEvent has already resolved canvas membership
                // before ViewRootImpl asks for the icon. Always return a fast
                // integer system PointerIcon (TYPE_NULL for brush and custom
                // PE overlay cursors) with zero native calls or Bitmap IPC:
                // a drawing-tablet HOVER_EXIT resets the native icon right
                // before DOWN, so TYPE_CUSTOM Binder Bitmap uploads can cross
                // a 144Hz vsync and expose the default arrow for a frame.
                if (stylusOverCanvas) {
                    val icon = activeCanvasHardwarePointerIcon ?: nullPointerIcon
                    lastDisplayedCanvasIcon = icon
                    scheduleDeferredPointerDrain()
                    return icon
                }
                lastDisplayedCanvasIcon = null
                val resolved = super.onResolvePointerIcon(event, pointerIndex)
                scheduleDeferredPointerDrain()
                return resolved
            }
        }
        sv.isFocusable = true
        sv.isFocusableInTouchMode = true
        sv.holder.addCallback(this)
        sv.addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ ->
            applyEdgeGestureExclusion(v)
        }
        hostSurfaceView = sv
        // Hardware-layered sibling overlay that renders decoded PE custom tool
        // cursors for external drawing tablets on top of hostSurfaceView while
        // the OS pointer stays on PointerIcon.TYPE_NULL. Input- and pointer-
        // resolution-transparent so all events pass straight to hostSurfaceView.
        val cursorOverlay = object : ImageView(this) {
            override fun dispatchTouchEvent(event: MotionEvent): Boolean = false
            override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean = false
            override fun onResolvePointerIcon(event: MotionEvent, pointerIndex: Int): PointerIcon? = null
        }.apply {
            visibility = View.INVISIBLE
            isFocusable = false
            isClickable = false
            importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
            scaleType = ImageView.ScaleType.FIT_XY
            setLayerType(View.LAYER_TYPE_HARDWARE, null)
        }
        canvasCursorOverlayView = cursorOverlay
        val topBar = buildTopToolbar()
        topToolbarView = topBar
        val container = FrameLayout(this).apply {
            setBackgroundColor(Color.parseColor("#FF1B1E24"))
            addView(
                sv,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                ),
            )
            addView(
                cursorOverlay,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.TOP or Gravity.START,
                ),
            )
        }
        surfaceContainer = container
        root.addView(topBar)
        root.addView(
            container,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                0,
                1f,
            ),
        )
        root.addView(buildBottomStatusStrip())
        setContentView(root)
        val activeDisplay = currentDisplay()
        latestRawInsets = DisplaySafeAreaPolicy.extractFromWindowInsets(
            window.decorView.rootWindowInsets,
            activeDisplay,
        )
        window.decorView.setOnApplyWindowInsetsListener { v, insets ->
            latestRawInsets = DisplaySafeAreaPolicy.extractFromWindowInsets(insets, currentDisplay())
            applyChromeAndSafeAreaInsets()
            v.onApplyWindowInsets(insets)
        }
        applyImmersiveSystemBars()
        syncNativeHostMenu()
        applyChromeAndSafeAreaInsets()
        window.decorView.requestApplyInsets()
        sv.requestFocus()
        refreshStatusStrip()

        targetAdapter.updateToolbarButtons(targetHostContext)
        scheduleBootTelemetryPoll()
        scheduleImeUiPoll()
        // Enter the recompiled desktop target immediately after the presentation
        // surface has been attached; no intent extra is required.
        root.postDelayed({ triggerTargetBoot() }, 100L)
    }

    private fun currentDisplay(): android.view.Display? =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            this.display
        } else {
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay
        }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            applyImmersiveSystemBars()
            latestRawInsets = DisplaySafeAreaPolicy.extractFromWindowInsets(
                window.decorView.rootWindowInsets,
                currentDisplay(),
            )
            applyChromeAndSafeAreaInsets()
        } else {
            mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
            canvasOverlayProximityActive = false
            hideCanvasCursorOverlayImmediately()
            releaseHeldHardwareKeys()
        }
    }

    override fun onPause() {
        mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
        canvasOverlayProximityActive = false
        hideCanvasCursorOverlayImmediately()
        releaseHeldHardwareKeys()
        super.onPause()
    }

    private fun releaseHeldHardwareKeys() {
        preImeBypassedKeyCodes.clear()
        if (targetBooted && RecompNativeBridge.loaded) {
            if (RecompNativeBridge.nativeReleaseAllHardwareKeys()) {
                requestPresentFrame()
            }
        }
    }

    private fun forwardKeyEventToNative(event: KeyEvent): Boolean {
        if (!RecompNativeBridge.loaded) return false
        val mapped = Win32VirtualKey.mapAndroidKeyCode(event.keyCode) ?: return false
        val isDown = event.action == KeyEvent.ACTION_DOWN
        val isHardware = Win32VirtualKey.isHardwareKeyboardEvent(event)
        val metaFlags = Win32VirtualKey.encodeMetaFlags(event.metaState, syncModifiers = isHardware)
        val rawUnicode = if (isDown) event.getUnicodeChar(event.metaState) else 0
        val unicodeChar = if (rawUnicode >= 0x20 &&
            (rawUnicode and android.view.KeyCharacterMap.COMBINING_ACCENT) == 0
        ) {
            rawUnicode
        } else {
            0
        }
        val repeat = (event.repeatCount + 1).coerceIn(1, 65535)
        val handled = RecompNativeBridge.nativeOnHardwareKeyEvent(
            mapped.vk,
            mapped.specificVk,
            0,
            isDown,
            mapped.extended,
            repeat,
            metaFlags,
            unicodeChar,
        )
        if (handled && stylusOverCanvas && !lifecycleStopping) {
            // Re-check canvas cursor policy after the guest processes a hotkey
            // (covers tool switches that reuse the same Win32 cursor ID while
            // the stylus hovers stationary over the canvas).
            mainUiHandler.removeCallbacks(delayedCanvasPointerRefreshRunnable)
            mainUiHandler.postDelayed(delayedCanvasPointerRefreshRunnable, 40L)
        }
        return handled
    }

    private fun applyImmersiveSystemBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.insetsController?.let { controller ->
                controller.hide(WindowInsets.Type.systemBars())
                controller.systemBarsBehavior =
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility =
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_FULLSCREEN or
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        }
    }

    private fun ensureWindowsSandboxDirs(cRoot: File) {
        targetAdapter.sandboxSubdirectories().forEach { File(cRoot, it).mkdirs() }
    }

    /**
     * Bind Android display color management to the Windows monitor-profile contract.
     *
     * sRGB is the default. Wide-gamut P3 is opt-in (SharedPreferences "display_color.wide_gamut"
     * or launch extra "wide_color_gamut") and only taken when the display advertises a real
     * ColorSpace.Rgb with ICC parametric transfer parameters. The Java-side window color mode
     * and the native Surface data space are switched as one unit to prevent double color mapping.
     */
    private fun configureDisplayColorProfile() {
        if (!RecompNativeBridge.loaded) return
        val display = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            this.display
        } else {
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay
        }
        val requestedWide = getSharedPreferences("display_color", MODE_PRIVATE)
            .getBoolean("wide_gamut", false) ||
            intent?.getBooleanExtra("wide_color_gamut", false) == true
        val detectedWide = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q &&
            display?.isWideColorGamut == true
        val preferredWide = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            display?.preferredWideGamutColorSpace as? ColorSpace.Rgb
        } else {
            null
        }
        // The native Surface transport currently maps wide output exclusively
        // to ADATASPACE_DISPLAY_P3. Do not pair an arbitrary wide-gamut ICC
        // (DCI-P3, Adobe RGB, OEM RGB) with the P3 Surface data space.
        val displayP3 = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ColorSpace.get(ColorSpace.Named.DISPLAY_P3)
        } else {
            null
        }
        var useWide = requestedWide && detectedWide && preferredWide != null &&
            preferredWide == displayP3 && preferredWide.transferParameters != null
        var rgb = if (useWide) preferredWide!! else ColorSpace.get(ColorSpace.Named.SRGB) as ColorSpace.Rgb
        var transfer = rgb.transferParameters
        if (transfer == null) {
            useWide = false
            rgb = ColorSpace.get(ColorSpace.Named.SRGB) as ColorSpace.Rgb
            transfer = rgb.transferParameters
        }
        if (transfer == null) {
            Log.w(logTag, "Display color profile: no ICC parametric transfer parameters available")
            return
        }
        val params = doubleArrayOf(transfer.g, transfer.a, transfer.b, transfer.c, transfer.d, transfer.e, transfer.f)
        var installed = RecompNativeBridge.nativeConfigureDisplayColorProfile(
            useWide,
            rgb.primaries,
            rgb.whitePoint,
            params,
        )
        if (installed.isEmpty() && useWide) {
            Log.w(logTag, "Display color profile: P3 install failed, falling back to sRGB")
            useWide = false
            rgb = ColorSpace.get(ColorSpace.Named.SRGB) as ColorSpace.Rgb
            transfer = rgb.transferParameters ?: return
            installed = RecompNativeBridge.nativeConfigureDisplayColorProfile(
                false,
                rgb.primaries,
                rgb.whitePoint,
                doubleArrayOf(transfer.g, transfer.a, transfer.b, transfer.c, transfer.d, transfer.e, transfer.f),
            )
        }
        if (installed.isNotEmpty()) {
            window.colorMode = if (useWide) {
                ActivityInfo.COLOR_MODE_WIDE_COLOR_GAMUT
            } else {
                ActivityInfo.COLOR_MODE_DEFAULT
            }
        }
        Log.i(
            logTag,
            "Display color profile: requestedWide=$requestedWide detectedWide=$detectedWide " +
                "activeWide=$useWide space=${rgb.name} windowColorMode=${window.colorMode} path=$installed",
        )
    }

    private fun extractBundledAssetsIfPresent(assetPath: String, destDir: File) {
        val entries = try {
            assets.list(assetPath)
        } catch (_: Exception) {
            null
        } ?: return
        if (entries.isEmpty()) return
        destDir.mkdirs()
        for (name in entries) {
            val childAsset = "$assetPath/$name"
            val sub = try {
                assets.list(childAsset)
            } catch (_: Exception) {
                null
            }
            if (sub != null && sub.isNotEmpty()) {
                extractBundledAssetsIfPresent(childAsset, File(destDir, name))
            } else {
                val outFile = File(destDir, name)
                val refreshBundledInput = targetAdapter.shouldRefreshBundledAsset(childAsset, name)
                if (!outFile.isFile || outFile.length() == 0L || refreshBundledInput) {
                    try {
                        assets.open(childAsset).use { inp ->
                            outFile.outputStream().use { out -> inp.copyTo(out) }
                        }
                    } catch (e: Exception) {
                        Log.w(logTag, "Skip asset $childAsset: ${e.message}")
                    }
                }
            }
        }
    }

    private fun triggerTargetBoot() {
        if (!RecompNativeBridge.loaded || !machineIdentityReady) {
            startupPending = false
            applyChromeAndSafeAreaInsets()
            return
        }
        val result = targetAdapter.launchTargetEntry(filesDir)
        if (result == null) {
            startupPending = false
            applyChromeAndSafeAreaInsets()
            return
        }
        if (result.requiresFreshProcessRestart) {
            relaunchInFreshProcess(result.restartMessage)
            return
        }
        if (!result.booted) {
            startupPending = false
            applyChromeAndSafeAreaInsets()
            return
        }
        targetBooted = true
        startupPending = false
        targetAdapter.updateToolbarButtons(targetHostContext)
        syncNativeHostMenu()
        applyChromeAndSafeAreaInsets()
        if (topToolbarView?.visibility == View.VISIBLE) {
            Toast.makeText(this, result.statusMessage, Toast.LENGTH_SHORT).show()
            refreshStatusStrip()
        }
    }

    private fun relaunchInFreshProcess(message: String) {
        if (RecompNativeBridge.loaded) {
            RecompNativeBridge.nativeFlushSafLeases()
        }
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
        // Static guest globals and native boot state are single-shot per
        // process. Start a fresh Activity before retiring this process so the
        // replacement process automatically enters the target's main window.
        val relaunch = Intent(this, this::class.java).apply {
            putExtra(targetAdapter.autoBootIntentExtraKey, true)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK)
        }
        startActivity(relaunch)
        finish()
        Runtime.getRuntime().exit(0)
    }

    private fun scheduleBootTelemetryPoll() {
        val sv = hostSurfaceView ?: return
        sv.postDelayed({
            if (!isFinishing && !isDestroyed) {
                var state = 0
                if (RecompNativeBridge.loaded) {
                    state = targetAdapter.getGuestLifecycleState()
                    if (state != 0) startupPending = false
                    targetBooted = state == 1 || state == 3
                }
                if (HostChromeSettings.shouldExitToLauncherOnCleanExit(
                        useInjectedMenuMode = useInjectedMenuMode,
                        hostMenuSupported = hostMenuSupported,
                        lifecycleState = state,
                        localeSwitchInProgress =
                            localeController.restartState != LocaleShellController.RestartState.IDLE,
                        cleanExitHandled = cleanExitHandled,
                    )
                ) {
                    handleInjectedModeCleanExit()
                    return@postDelayed
                }
                applyChromeAndSafeAreaInsets()
                targetAdapter.updateToolbarButtons(targetHostContext)
                requestPresentFrame()
                if (statusTextView?.visibility == View.VISIBLE) {
                    refreshStatusStrip()
                }
                scheduleBootTelemetryPoll()
            }
        }, 500L)
    }

    private fun handleInjectedModeCleanExit() {
        cleanExitHandled = true
        lifecycleStopping = true
        Log.i(logTag, "CleanExitToLauncher: flushing SAF leases and closing (isTaskRoot=$isTaskRoot)")
        if (RecompNativeBridge.loaded) {
            RecompNativeBridge.nativeFlushSafLeases()
        }
        val rootTask = isTaskRoot
        exitProcessOnDestroy = rootTask
        if (rootTask) {
            finishAndRemoveTask()
            // Safety net in case Android defers onDestroy while backgrounded;
            // ensures single-shot static PE globals never leak into next launch.
            mainUiHandler.postDelayed({ Runtime.getRuntime().exit(0) }, 400L)
        } else {
            finish()
        }
    }

    private fun hasExternalHardwareKeyboard(): Boolean {
        val cfg = resources.configuration
        return cfg.keyboard != Configuration.KEYBOARD_NOKEYS &&
            cfg.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO
    }

    private fun isSoftwareKeyboardVisible(): Boolean {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return window.decorView.rootWindowInsets?.isVisible(WindowInsets.Type.ime()) == true
        }
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        return imm?.isAcceptingText == true
    }

    private fun showSoftwareKeyboard() {
        val sv = hostSurfaceView ?: return
        sv.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.restartInput(sv)
        imm.showSoftInput(sv, InputMethodManager.SHOW_IMPLICIT)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            sv.windowInsetsController?.show(WindowInsets.Type.ime())
        }
    }

    private fun hideSoftwareKeyboard() {
        val sv = hostSurfaceView ?: return
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        imm?.hideSoftInputFromWindow(sv.windowToken, 0)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            sv.windowInsetsController?.hide(WindowInsets.Type.ime())
        }
    }

    private fun restartInputConnection() {
        val sv = hostSurfaceView ?: return
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.restartInput(sv)
    }

    private fun requestAutoShowSoftKeyboard(reason: String) {
        Log.i(logTag, "AutoShowIme $reason")
        showSoftwareKeyboard()
    }

    private fun toggleSoftwareKeyboard() {
        if (!RecompNativeBridge.loaded || targetAdapter.getGuestLifecycleState() != 1) return
        if (isSoftwareKeyboardVisible()) hideSoftwareKeyboard() else showSoftwareKeyboard()
    }

    /**
     * Win32 caret activation is generated by the guest's text-editing controls.
     * All native queries are lock-light reads; Android IME calls stay on UI.
     */
    private fun refreshImeUi() {
        if (!RecompNativeBridge.loaded) return
        val diagnostics = RecompNativeBridge.nativeGetImeHostDiagnostics()
        if (diagnostics != lastImeHostDiagnostics) {
            lastImeHostDiagnostics = diagnostics
            Log.i(logTag, "ImeHost: $diagnostics")
        }

        val lifecycle = targetAdapter.getGuestLifecycleState()
        val cancelGen = RecompNativeBridge.nativeGetImeCancelGeneration()
        if (cancelGen != lastImeCancelGeneration) {
            val prevCancel = lastImeCancelGeneration
            lastImeCancelGeneration = cancelGen
            if (cancelGen > prevCancel && lifecycle == 1) {
                Log.i(logTag, "RestartInput on Guest IME cancel generation=$cancelGen")
                restartInputConnection()
            }
        }
        val gen = RecompNativeBridge.nativeGetSoftKeyboardRequestGeneration()
        val imeVisible = isSoftwareKeyboardVisible()
        val externalKeyboard = hasExternalHardwareKeyboard()
        if (gen > lastSoftKeyboardRequestGeneration) {
            lastSoftKeyboardRequestGeneration = gen
            val cfg = resources.configuration
            Log.i(
                logTag,
                "SoftKeyboard request gen=$gen lifecycle=$lifecycle visible=$imeVisible " +
                    "externalKeyboard=$externalKeyboard " +
                    "cfgKeyboard=${cfg.keyboard} hardKeyboardHidden=${cfg.hardKeyboardHidden}",
            )
            // When an external Bluetooth/USB keyboard is attached, avoid forcing
            // the virtual keyboard open or restarting InputConnection on every
            // caret creation (e.g. shortcut capture or numeric fields).
            // Users can still toggle the soft keyboard manually via the toolbar.
            if (lifecycle == 1 && !imeVisible && !externalKeyboard) {
                requestAutoShowSoftKeyboard("generation=$gen")
            }
        } else if (gen < lastSoftKeyboardRequestGeneration) {
            lastSoftKeyboardRequestGeneration = gen
        }
        targetAdapter.onUiPollTick(targetHostContext, lifecycle, imeVisible, externalKeyboard)
        if (lifecycle != 1 && imeVisible) {
            hideSoftwareKeyboard()
        }
        if (imeVisible && !lastImeVisible) {
            // The system may ignore CursorAnchorInfo updates before the IME
            // attaches; replay the latest caret anchor once it becomes visible.
            lastCaretAnchorGeneration = 0L
        }
        lastImeVisible = imeVisible
        val anchorGeneration = RecompNativeBridge.nativeGetCaretAnchorInfo(caretAnchorPx)
        if (anchorGeneration > 0 && anchorGeneration != lastCaretAnchorGeneration) {
            lastCaretAnchorGeneration = anchorGeneration
            activeInputConnection?.updateCaretAnchor(caretAnchorPx[0], caretAnchorPx[1], caretAnchorPx[2])
        }
    }

    private fun scheduleImeUiPoll() {
        val sv = hostSurfaceView ?: return
        sv.postDelayed({
            if (!isFinishing && !isDestroyed) {
                refreshImeUi()
                scheduleImeUiPoll()
            }
        }, 60L)
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt().coerceAtLeast(1)

    private fun makeHudButton(label: String, bgHex: String, onClick: () -> Unit): Button {
        return Button(this).apply {
            text = label
            isAllCaps = false
            textSize = 12f
            setTextColor(Color.WHITE)
            setPadding(dp(10), dp(4), dp(10), dp(4))
            minHeight = dp(34)
            minimumHeight = dp(34)
            minWidth = 0
            minimumWidth = 0
            background = GradientDrawable().apply {
                setColor(Color.parseColor(bgHex))
                cornerRadius = dp(6).toFloat()
            }
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            lp.setMargins(dp(4), 0, dp(4), 0)
            layoutParams = lp
            setOnClickListener { onClick() }
        }
    }

    private fun buildTopToolbar(): View {
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(10), dp(6), dp(10), dp(6))
        }

        val title = TextView(this).apply {
            text = hudContext.getString(R.string.recomp_hud_title)
            setTextColor(Color.WHITE)
            textSize = 13f
            setPadding(dp(4), 0, dp(10), 0)
        }
        row.addView(title)

        // Manual fallback when automatic caret-driven request is unavailable
        // (e.g. a third-party IME was dismissed by the user).
        row.addView(
            makeHudButton(hudContext.getString(R.string.recomp_hud_ime), "#3B404C") {
                toggleSoftwareKeyboard()
            },
        )

        row.addView(
            makeHudButton(hudContext.getString(R.string.recomp_hud_stylus), "#6D28D9") {
                showStylusMappingDialog()
            },
        )

        val locBtn = makeHudButton(
            hudContext.getString(R.string.recomp_hud_locale, localeController.resolveEffectiveLocale().tag.uppercase()),
            "#4338CA",
        ) {
            cycleNextLocale()
        }
        localeBtn = locBtn
        row.addView(locBtn)

        row.addView(
            makeHudButton(hudContext.getString(R.string.recomp_hud_diag), "#0F766E") {
                showLiveDiagnosticsDialog()
            },
        )

        targetAdapter.addToolbarButtons(targetHostContext, row)

        val hideBtn = makeHudButton(hudContext.getString(R.string.recomp_hud_hide_bar), "#374151") {
            setInjectedMenuMode(true)
        }
        hideBarBtn = hideBtn
        row.addView(hideBtn)

        val scroll = HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            setBackgroundColor(Color.parseColor("#FF1B1E24"))
            addView(row)
        }
        return scroll.apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        }
    }

    private fun setInjectedMenuMode(enabled: Boolean) {
        if (enabled && !hostMenuSupported) return
        useInjectedMenuMode = enabled
        HostChromeSettings.save(this, HostChromeSettings.Config(useInjectedMenuMode = enabled))
        syncNativeHostMenu()
        applyChromeAndSafeAreaInsets()
        if (!enabled) {
            refreshStatusStrip()
        }
    }

    private fun localeActionIdFor(choice: LocaleShellController.LocaleChoice): Int = when (choice) {
        LocaleShellController.LocaleChoice.EN -> HostChromeSettings.ACTION_LOCALE_EN
        LocaleShellController.LocaleChoice.JA -> HostChromeSettings.ACTION_LOCALE_JA
        LocaleShellController.LocaleChoice.ZH_CN -> HostChromeSettings.ACTION_LOCALE_ZH_CN
        LocaleShellController.LocaleChoice.ZH_TW -> HostChromeSettings.ACTION_LOCALE_ZH_TW
        LocaleShellController.LocaleChoice.SYSTEM -> HostChromeSettings.ACTION_LOCALE_EN
    }

    private fun syncNativeHostMenu() {
        if (!RecompNativeBridge.loaded || !hostMenuSupported) return
        if (!useInjectedMenuMode) {
            RecompNativeBridge.nativeConfigureHostMenu(
                false,
                IntArray(0),
                emptyArray(),
                emptyArray(),
                BooleanArray(0),
                BooleanArray(0),
                BooleanArray(0),
                BooleanArray(0),
            )
            return
        }

        val entries = ArrayList<RecompTargetHostAdapter.HostMenuSpec>()
        entries.add(
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = HostChromeSettings.ACTION_TOGGLE_IME,
                label = hudContext.getString(R.string.recomp_menu_ime),
            ),
        )
        entries.add(
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = HostChromeSettings.ACTION_STYLUS_MAPPING,
                label = hudContext.getString(R.string.recomp_stylus_title),
            ),
        )
        val langSubmenu = hudContext.getString(R.string.recomp_menu_language)
        val activeLocale = localeController.resolveEffectiveLocale()
        for (choice in localeController.availableLocales()) {
            entries.add(
                RecompTargetHostAdapter.HostMenuSpec(
                    actionId = localeActionIdFor(choice),
                    label = localeController.nativeDisplayName(choice),
                    submenuLabel = langSubmenu,
                    checkable = true,
                    checked = (choice == activeLocale),
                ),
            )
        }
        entries.add(
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = HostChromeSettings.ACTION_DIAGNOSTICS,
                label = hudContext.getString(R.string.recomp_menu_diag),
            ),
        )
        entries.addAll(targetAdapter.buildTargetHostMenuEntries(targetHostContext))
        entries.add(
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = HostChromeSettings.ACTION_TOGGLE_TOP_TOOLBAR,
                label = hudContext.getString(R.string.recomp_menu_show_top_toolbar),
                checkable = true,
                checked = !useInjectedMenuMode,
                separatorBefore = true,
            ),
        )

        val n = entries.size
        RecompNativeBridge.nativeConfigureHostMenu(
            true,
            IntArray(n) { entries[it].actionId },
            Array(n) { entries[it].label },
            Array(n) { entries[it].submenuLabel },
            BooleanArray(n) { entries[it].checkable },
            BooleanArray(n) { entries[it].checked },
            BooleanArray(n) { entries[it].enabled },
            BooleanArray(n) { entries[it].separatorBefore },
        )
    }

    private fun applyChromeAndSafeAreaInsets() {
        val lifecycle = if (RecompNativeBridge.loaded) {
            targetAdapter.getGuestLifecycleState()
        } else {
            0
        }
        val showChrome = HostChromeSettings.shouldShowChrome(
            useInjectedMenuMode = useInjectedMenuMode,
            hostMenuSupported = hostMenuSupported,
            machineIdentityReady = machineIdentityReady,
            lifecycleState = lifecycle,
            startupPending = startupPending,
        )
        val targetVis = if (showChrome) View.VISIBLE else View.GONE
        topToolbarView?.let { if (it.visibility != targetVis) it.visibility = targetVis }
        statusTextView?.let { if (it.visibility != targetVis) it.visibility = targetVis }
        hideBarBtn?.let { btn ->
            val btnVis = if (hostMenuSupported) View.VISIBLE else View.GONE
            if (btn.visibility != btnVis) btn.visibility = btnVis
            btn.isEnabled = hostMenuSupported
        }

        val pad = DisplaySafeAreaPolicy.compute(
            raw = latestRawInsets,
            topBarVisible = showChrome,
            bottomBarVisible = showChrome,
        )
        topToolbarView?.let { v ->
            if (v.paddingLeft != pad.topBarLeft || v.paddingTop != pad.topBarTop ||
                v.paddingRight != pad.topBarRight || v.paddingBottom != 0
            ) {
                v.setPadding(pad.topBarLeft, pad.topBarTop, pad.topBarRight, 0)
            }
        }
        statusTextView?.let { v ->
            val l = dp(12) + pad.bottomBarLeft
            val t = dp(5)
            val r = dp(12) + pad.bottomBarRight
            val b = dp(5) + pad.bottomBarBottom
            if (v.paddingLeft != l || v.paddingTop != t || v.paddingRight != r || v.paddingBottom != b) {
                v.setPadding(l, t, r, b)
            }
        }
        surfaceContainer?.let { v ->
            if (v.paddingLeft != pad.surfaceLeft || v.paddingTop != pad.surfaceTop ||
                v.paddingRight != pad.surfaceRight || v.paddingBottom != pad.surfaceBottom
            ) {
                Log.i(
                    logTag,
                    "SafeAreaInsets: showChrome=$showChrome raw=$latestRawInsets " +
                        "surfacePad=(${pad.surfaceLeft},${pad.surfaceTop},${pad.surfaceRight},${pad.surfaceBottom})",
                )
                v.setPadding(pad.surfaceLeft, pad.surfaceTop, pad.surfaceRight, pad.surfaceBottom)
            }
        }
    }

    private fun handleHostMenuAction(actionId: Int) {
        if (isFinishing || isDestroyed) return
        when (actionId) {
            HostChromeSettings.ACTION_TOGGLE_IME -> toggleSoftwareKeyboard()
            HostChromeSettings.ACTION_STYLUS_MAPPING -> showStylusMappingDialog()
            HostChromeSettings.ACTION_LOCALE_EN -> switchLocaleIfChanged(LocaleShellController.LocaleChoice.EN)
            HostChromeSettings.ACTION_LOCALE_JA -> switchLocaleIfChanged(LocaleShellController.LocaleChoice.JA)
            HostChromeSettings.ACTION_LOCALE_ZH_CN -> switchLocaleIfChanged(LocaleShellController.LocaleChoice.ZH_CN)
            HostChromeSettings.ACTION_LOCALE_ZH_TW -> switchLocaleIfChanged(LocaleShellController.LocaleChoice.ZH_TW)
            HostChromeSettings.ACTION_DIAGNOSTICS -> showLiveDiagnosticsDialog()
            HostChromeSettings.ACTION_TOGGLE_TOP_TOOLBAR -> setInjectedMenuMode(!useInjectedMenuMode)
            else -> targetAdapter.handleTargetMenuAction(targetHostContext, actionId)
        }
    }

    private fun switchLocaleIfChanged(choice: LocaleShellController.LocaleChoice) {
        if (choice == localeController.resolveEffectiveLocale()) return
        localeController.requestLocaleSwitch(choice)
    }

    private fun isPrimaryMenuBarHidden(): Boolean =
        targetAdapter.isPrimaryMenuBarHidden(targetBooted)

    private fun triggerExitFullscreenKey() {
        targetAdapter.triggerExitFullscreen(targetHostContext)
    }

    private fun showHostDeleteConfirmDialog(
        requestId: Long,
        items: Array<String>,
        anyDir: Boolean,
        @Suppress("UNUSED_PARAMETER") permanent: Boolean,
    ) {
        val completed = AtomicBoolean(false)
        fun finishConfirm(confirmed: Boolean) {
            if (completed.compareAndSet(false, true)) {
                pendingDeleteConfirmRequestId.compareAndSet(requestId, 0L)
                if (RecompNativeBridge.loaded) {
                    RecompNativeBridge.nativeCompleteHostDeleteConfirm(requestId, confirmed)
                }
            }
        }
        if (isFinishing || isDestroyed || lifecycleStopping) {
            finishConfirm(false)
            return
        }

        val cleaned = items.map { it.trim() }.filter { it.isNotEmpty() }
        val message = when {
            cleaned.size <= 1 -> {
                val targetName = cleaned.firstOrNull() ?: ""
                hudContext.getString(
                    if (anyDir) {
                        R.string.recomp_delete_confirm_single_folder
                    } else {
                        R.string.recomp_delete_confirm_single_file
                    },
                    targetName,
                )
            }
            else -> {
                val maxPreview = 5
                val preview = buildString {
                    for (idx in 0 until minOf(cleaned.size, maxPreview)) {
                        if (idx > 0) append('\n')
                        append("• ")
                        append(cleaned[idx])
                    }
                    if (cleaned.size > maxPreview) {
                        append("\n…")
                    }
                }
                hudContext.getString(
                    R.string.recomp_delete_confirm_multiple,
                    cleaned.size,
                    preview,
                )
            }
        }

        deleteConfirmDialog?.dismiss()
        deleteConfirmDialog = null
        try {
            deleteConfirmDialog = AlertDialog.Builder(this)
                .setTitle(hudContext.getString(R.string.recomp_delete_confirm_title))
                .setMessage(message)
                .setPositiveButton(hudContext.getString(R.string.recomp_delete_confirm_button)) { _, _ ->
                    finishConfirm(true)
                }
                .setNegativeButton(hudContext.getString(R.string.recomp_dialog_cancel)) { _, _ ->
                    finishConfirm(false)
                }
                .setOnCancelListener {
                    finishConfirm(false)
                }
                .setOnDismissListener {
                    deleteConfirmDialog = null
                    finishConfirm(false)
                }
                .show()
        } catch (t: Throwable) {
            Log.w(logTag, "Failed to present delete confirmation dialog", t)
            deleteConfirmDialog = null
            finishConfirm(false)
        }
    }

    private fun showRestoreToolbarDialog() {
        if (isFinishing || isDestroyed) return
        if (restoreToolbarDialog?.isShowing == true) return
        val toolbarHidden = topToolbarView?.visibility != View.VISIBLE
        val menuBarHidden = isPrimaryMenuBarHidden()
        if (!toolbarHidden && !menuBarHidden) return

        val builder = AlertDialog.Builder(this)
            .setTitle(
                hudContext.getString(
                    if (menuBarHidden && !toolbarHidden) {
                        R.string.recomp_fullscreen_escape_title
                    } else {
                        R.string.recomp_restore_toolbar_title
                    },
                ),
            )
            .setMessage(
                hudContext.getString(
                    if (menuBarHidden && !toolbarHidden) {
                        R.string.recomp_fullscreen_escape_message
                    } else {
                        R.string.recomp_restore_toolbar_message
                    },
                ),
            )
            .setNegativeButton(hudContext.getString(R.string.recomp_dialog_cancel), null)
            .setOnDismissListener { restoreToolbarDialog = null }

        if (toolbarHidden) {
            builder.setPositiveButton(hudContext.getString(R.string.recomp_menu_show_top_toolbar)) { _, _ ->
                setInjectedMenuMode(false)
            }
            if (menuBarHidden) {
                builder.setNeutralButton(hudContext.getString(R.string.recomp_exit_fullscreen_button)) { _, _ ->
                    triggerExitFullscreenKey()
                }
            }
        } else if (menuBarHidden) {
            builder.setPositiveButton(hudContext.getString(R.string.recomp_exit_fullscreen_button)) { _, _ ->
                triggerExitFullscreenKey()
            }
        }
        restoreToolbarDialog = builder.show()
    }

    private fun buildBottomStatusStrip(): View {
        val tv = TextView(this).apply {
            setBackgroundColor(Color.parseColor("#FF1B1E24"))
            setTextColor(Color.parseColor("#E5E7EB"))
            textSize = 11f
            setPadding(dp(12), dp(5), dp(12), dp(5))
            maxLines = 1
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        }
        statusTextView = tv
        return tv
    }

    private fun cycleNextLocale() {
        val order = localeController.availableLocales()
        if (order.size <= 1) return
        val cur = localeController.resolveEffectiveLocale()
        val idx = order.indexOf(cur)
        val next = order[(if (idx >= 0) idx + 1 else 0) % order.size]
        localeController.requestLocaleSwitch(next)
    }

    private fun showLiveDiagnosticsDialog() {
        val report = if (RecompNativeBridge.loaded) {
            RecompNativeBridge.nativeRunSelfDiagnostics()
        } else {
            "Native runtime core not loaded."
        }
        AlertDialog.Builder(this)
            .setTitle(hudContext.getString(R.string.recomp_diag_title))
            .setMessage(report)
            .setPositiveButton(hudContext.getString(R.string.recomp_dialog_ok), null)
            .show()
    }

    private fun showStylusMappingDialog() {
        val current = StylusMappingSettings.load(this)
        data class Choice(val action: Int, val chord: Int, val label: String)

        val actionLabels = listOf(
            hudContext.getString(R.string.recomp_stylus_action_default),
            hudContext.getString(R.string.recomp_stylus_action_disabled),
            hudContext.getString(R.string.recomp_stylus_action_eraser),
            hudContext.getString(R.string.recomp_stylus_action_right_click),
            hudContext.getString(R.string.recomp_stylus_action_middle_click),
        )
        val baseChoices = actionLabels.mapIndexed { action, label ->
            Choice(action, 0, label)
        }
        val keyboardChoices = ArrayList<Choice>()
        fun shortcut(label: String, vk: Int, modifiers: Int = 0) {
            keyboardChoices.add(
                Choice(
                    StylusMappingSettings.ACTION_KEYBOARD_SHORTCUT,
                    StylusMappingSettings.encodeChord(vk, modifiers),
                    label,
                ),
            )
        }
        val ctrl = StylusMappingSettings.MODIFIER_CTRL
        val shift = StylusMappingSettings.MODIFIER_SHIFT
        shortcut("Ctrl+Z", 'Z'.code, ctrl)
        shortcut("Ctrl+Y", 'Y'.code, ctrl)
        shortcut("Ctrl+Shift+Z", 'Z'.code, ctrl or shift)
        shortcut("Ctrl+X", 'X'.code, ctrl)
        shortcut("Ctrl+C", 'C'.code, ctrl)
        shortcut("Ctrl+V", 'V'.code, ctrl)
        shortcut("Ctrl+A", 'A'.code, ctrl)
        shortcut("Ctrl+D", 'D'.code, ctrl)
        shortcut("Ctrl+S", 'S'.code, ctrl)
        shortcut("Ctrl+Shift+S", 'S'.code, ctrl or shift)
        shortcut("Alt", 0, StylusMappingSettings.MODIFIER_ALT)
        shortcut("Ctrl", 0, ctrl)
        shortcut("Shift", 0, shift)
        shortcut("Space", 0x20)
        shortcut("Enter", 0x0D)
        shortcut("Esc", 0x1B)
        shortcut("Tab", 0x09)
        shortcut("Backspace", 0x08)
        shortcut("Delete", 0x2E)
        shortcut("←", 0x25)
        shortcut("↑", 0x26)
        shortcut("→", 0x27)
        shortcut("↓", 0x28)
        shortcut("[", 0xDB)
        shortcut("]", 0xDD)
        shortcut("-", 0xBD)
        shortcut("=", 0xBB)
        shortcut(";", 0xBA)
        shortcut("'", 0xDE)
        shortcut(",", 0xBC)
        shortcut(".", 0xBE)
        shortcut("/", 0xBF)
        shortcut("\\", 0xDC)
        shortcut("`", 0xC0)
        for (ch in 'A'..'Z') shortcut(ch.toString(), ch.code)
        for (ch in '0'..'9') shortcut(ch.toString(), ch.code)
        for (i in 1..12) shortcut("F$i", 0x70 + i - 1)
        val primaryChoices = baseChoices + keyboardChoices
        val eraserChoices = baseChoices
        val titles = arrayOf(
            hudContext.getString(R.string.recomp_stylus_primary),
            hudContext.getString(R.string.recomp_stylus_secondary),
            hudContext.getString(R.string.recomp_stylus_eraser_tip),
        )
        val choiceLists = listOf(primaryChoices, primaryChoices, eraserChoices)
        val initialActions = intArrayOf(current.primary, current.secondary, current.eraserTip)
        val initialChords = intArrayOf(current.primaryChord, current.secondaryChord, 0)
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(8), dp(22), dp(4))
        }
        val selectors = ArrayList<Spinner>(titles.size)
        for (i in titles.indices) {
            val choices = choiceLists[i]
            content.addView(TextView(this).apply {
                text = titles[i]
                textSize = 15f
                setPadding(0, dp(10), 0, dp(2))
            })
            val spinner = Spinner(this).apply {
                adapter = ArrayAdapter(
                    this@RecompGameActivity,
                    android.R.layout.simple_spinner_item,
                    choices.map { it.label },
                )
                    .apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
                val matched = choices.indexOfFirst {
                    it.action == initialActions[i] &&
                        (it.action != StylusMappingSettings.ACTION_KEYBOARD_SHORTCUT ||
                            it.chord == initialChords[i])
                }
                setSelection(if (matched >= 0) matched else 0)
            }
            selectors.add(spinner)
            content.addView(spinner)
        }
        val saveTargetSection = targetAdapter.attachStylusDialogSection(targetHostContext, content)
        AlertDialog.Builder(this)
            .setTitle(hudContext.getString(R.string.recomp_stylus_title))
            .setView(content)
            .setNegativeButton(hudContext.getString(R.string.recomp_dialog_cancel), null)
            .setPositiveButton(hudContext.getString(R.string.recomp_dialog_ok)) { _, _ ->
                val primaryChoice = primaryChoices[selectors[0].selectedItemPosition]
                val secondaryChoice = primaryChoices[selectors[1].selectedItemPosition]
                val eraserChoice = eraserChoices[selectors[2].selectedItemPosition]
                val config = StylusMappingSettings.Config(
                    primary = primaryChoice.action,
                    secondary = secondaryChoice.action,
                    eraserTip = eraserChoice.action,
                    primaryChord = primaryChoice.chord,
                    secondaryChord = secondaryChoice.chord,
                )
                val applied = RecompNativeBridge.loaded &&
                    RecompNativeBridge.nativeSetStylusMapping(
                        config.primary, config.secondary, config.eraserTip,
                        config.primaryChord, config.secondaryChord,
                    )
                val mappingSaved = applied && StylusMappingSettings.save(this, config)
                val targetSaved = if (mappingSaved) {
                    saveTargetSection?.invoke() ?: true
                } else {
                    false
                }
                val saved = mappingSaved && targetSaved
                Toast.makeText(
                    this,
                    hudContext.getString(
                        if (saved) R.string.recomp_stylus_saved else R.string.recomp_stylus_failed,
                    ),
                    Toast.LENGTH_SHORT,
                ).show()
            }
            .show()
    }

    private fun refreshStatusStrip() {
        runOnUiThread {
            val tv = statusTextView ?: return@runOnUiThread
            val base = if (RecompNativeBridge.loaded) {
                RecompNativeBridge.nativeGetTelemetryLine()
            } else {
                "runtime=unloaded"
            }
            val imePart = if (latestImeText.isNotEmpty()) " | IME=$latestImeText" else ""
            tv.text = "$base$imePart"
        }
    }

    private fun mapToolType(androidTool: Int): Int = when (androidTool) {
        MotionEvent.TOOL_TYPE_STYLUS -> 1
        MotionEvent.TOOL_TYPE_ERASER -> 2
        MotionEvent.TOOL_TYPE_MOUSE -> 3
        else -> 0
    }

    private fun mapAction(masked: Int): Int = when (masked) {
        MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> 0
        MotionEvent.ACTION_MOVE -> 1
        MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> 2
        MotionEvent.ACTION_CANCEL -> 3
        MotionEvent.ACTION_HOVER_ENTER -> 4
        MotionEvent.ACTION_HOVER_MOVE -> 5
        MotionEvent.ACTION_HOVER_EXIT -> 6
        else -> 1
    }

    private fun resolveSystemPointerIcon(androidIconType: Int): PointerIcon {
        return systemPointerIconCache.getOrPut(androidIconType) {
            PointerIcon.getSystemIcon(this, androidIconType)
        }
    }

    private fun resolveCustomCursor(cursorId: Int): CachedCustomCursor? {
        if (!RecompNativeBridge.loaded || cursorId <= 0) return null
        val targetPx = kotlin.math.round(32f * resources.displayMetrics.density).toInt().coerceIn(32, 64)
        val cacheKey = (targetPx.toLong() shl 16) or (cursorId and 0xFFFF).toLong()
        customCursorCache[cacheKey]?.let { return it }
        val pixels = RecompNativeBridge.nativeExportCursorBitmap(cursorId, targetPx, cursorExportMeta)
            ?: return null
        val w = cursorExportMeta[0]
        val h = cursorExportMeta[1]
        if (w <= 0 || h <= 0 || pixels.size < w * h) return null
        val hotX = cursorExportMeta[2].coerceIn(0, w - 1).toFloat()
        val hotY = cursorExportMeta[3].coerceIn(0, h - 1).toFloat()
        val bmp = Bitmap.createBitmap(pixels, w, h, Bitmap.Config.ARGB_8888).apply {
            density = Bitmap.DENSITY_NONE
        }
        val entry = CachedCustomCursor(bmp, hotX, hotY)
        customCursorCache[cacheKey] = entry
        return entry
    }

    private fun syncActiveCanvasCursorState() {
        if (!RecompNativeBridge.loaded) {
            activeCanvasHardwarePointerIcon = nullPointerIcon
            activeCanvasOverlayCursor = null
            return
        }
        val packed = RecompNativeBridge.nativeGetCanvasCursorState()
        if (packed == lastResolvedCursorState && activeCanvasHardwarePointerIcon != null) {
            return
        }
        lastResolvedCursorState = packed
        val cursorId = (packed and 0xFFFFL).toInt()
        val kind = ((packed ushr 16) and 0xFL).toInt()
        val systemType = ((packed ushr 20) and 0xFFFL).toInt()
        when (kind) {
            RecompNativeBridge.CURSOR_KIND_HIDE_NULL -> {
                activeCanvasHardwarePointerIcon = nullPointerIcon
                activeCanvasOverlayCursor = null
            }
            RecompNativeBridge.CURSOR_KIND_CUSTOM_BITMAP -> {
                // Keep the OS pointer on TYPE_NULL (fast 4-byte int) and draw
                // the decoded PE cursor bitmap in the GPU-layered overlay so
                // pen-down never blocks on Android TYPE_CUSTOM Binder uploads.
                activeCanvasHardwarePointerIcon = nullPointerIcon
                activeCanvasOverlayCursor = resolveCustomCursor(cursorId)
            }
            else -> {
                activeCanvasHardwarePointerIcon = resolveSystemPointerIcon(
                    if (systemType > 0) systemType else PointerIcon.TYPE_ARROW,
                )
                activeCanvasOverlayCursor = null
            }
        }
    }

    private fun hideCanvasCursorOverlayImmediately() {
        val overlay = canvasCursorOverlayView ?: return
        if (overlay.visibility != View.INVISIBLE) {
            overlay.visibility = View.INVISIBLE
        }
    }

    private fun updateCanvasCursorOverlayVisual() {
        val overlay = canvasCursorOverlayView ?: return
        val cursor = activeCanvasOverlayCursor
        if (!stylusOverCanvas || !activeCanvasOverlaySource || !canvasOverlayProximityActive ||
            cursor == null || lastCanvasPointerX.isNaN() || lastCanvasPointerY.isNaN()
        ) {
            if (overlay.visibility != View.INVISIBLE) {
                overlay.visibility = View.INVISIBLE
            }
            return
        }
        if (displayedOverlayCursor !== cursor) {
            displayedOverlayCursor = cursor
            overlay.setImageBitmap(cursor.bitmap)
            val lp = overlay.layoutParams
            if (lp != null && (lp.width != cursor.bitmap.width || lp.height != cursor.bitmap.height)) {
                lp.width = cursor.bitmap.width
                lp.height = cursor.bitmap.height
                overlay.layoutParams = lp
            }
        }
        overlay.translationX = lastCanvasPointerX - cursor.hotX
        overlay.translationY = lastCanvasPointerY - cursor.hotY
        if (overlay.visibility != View.VISIBLE) {
            overlay.visibility = View.VISIBLE
        }
    }

    private fun applySurfacePointerIcon(icon: PointerIcon?) {
        if (appliedSurfacePointerIcon === icon) return
        appliedSurfacePointerIcon = icon
        hostSurfaceView?.pointerIcon = icon
    }

    // Push a PointerIcon update only when stationary async refreshes observe an
    // icon transition that onResolvePointerIcon has not already presented.
    // Motion events (HOVER_EXIT / DOWN / MOVE) never call setPointerIcon() so
    // they cannot trigger redundant Binder/SurfaceFlinger updates ahead of
    // ViewRootImpl's own onResolvePointerIcon().
    private fun pushStationarySurfacePointerIcon(icon: PointerIcon) {
        if (lastDisplayedCanvasIcon === icon) return
        lastDisplayedCanvasIcon = icon
        appliedSurfacePointerIcon = icon
        hostSurfaceView?.pointerIcon = icon
    }

    private fun shouldUseCanvasPointer(
        tool: Int,
        actionMasked: Int,
        flags: Int,
        x: Float,
        y: Float,
        eventTime: Long,
    ): Boolean {
        if (tool != 1 && tool != 2) return false
        if ((flags and MotionEvent.FLAG_CANCELED) != 0) return false
        if (actionMasked == MotionEvent.ACTION_CANCEL) return false
        if (stylusStrokeOnCanvas && (
                actionMasked == MotionEvent.ACTION_MOVE ||
                    actionMasked == MotionEvent.ACTION_UP ||
                    actionMasked == MotionEvent.ACTION_POINTER_UP
                )
        ) {
            return true
        }
        // Keep the HOVER_EXIT -> ACTION_DOWN pen-down transition completely free
        // of JNI hit-testing when the stylus was just hovering over the canvas at
        // the same spot, while still verifying coordinates if the pen jumped
        // away and tapped back down onto a toolbar.
        if (stylusOverCanvas && !lastCanvasHoverX.isNaN()) {
            val nearLastHover =
                kotlin.math.abs(x - lastCanvasHoverX) <= 64f &&
                    kotlin.math.abs(y - lastCanvasHoverY) <= 64f
            if (actionMasked == MotionEvent.ACTION_HOVER_EXIT && nearLastHover) {
                return true
            }
            if (actionMasked == MotionEvent.ACTION_DOWN &&
                nearLastHover &&
                (eventTime - lastCanvasHoverTimeMs) in 0L..250L
            ) {
                return true
            }
        }
        // Android fires ACTION_HOVER_EXIT right before ACTION_DOWN when a
        // hovering drawing-tablet pen touches down. Keeping the canvas pointer
        // active while the exit coordinate is inside the canvas prevents the
        // system arrow from flashing on pen down/up, while moving onto UI
        // panels or toolbars immediately restores Android's native pointer.
        return RecompNativeBridge.loaded && RecompNativeBridge.nativeIsCanvasPoint(x, y)
    }

    private fun updateStylusCanvasPointerState(overCanvas: Boolean, actionMasked: Int) {
        stylusOverCanvas = overCanvas
        if (!overCanvas) {
            lastDisplayedCanvasIcon = null
            activeCanvasOverlaySource = false
            canvasOverlayProximityActive = false
            mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
            hideCanvasCursorOverlayImmediately()
            applySurfacePointerIcon(null)
            return
        }
        // Only refresh the cached cursor state on hover entry/move while the
        // pen is in mid-air; keep HOVER_EXIT / DOWN / MOVE / UP completely free
        // of JNI cursor queries, Bitmap allocation, and View.setPointerIcon().
        if (actionMasked == MotionEvent.ACTION_HOVER_ENTER ||
            actionMasked == MotionEvent.ACTION_HOVER_MOVE
        ) {
            syncActiveCanvasCursorState()
        }
    }

    private fun handleCanvasMotionEvent(ev: MotionEvent): Boolean {
        if (!RecompNativeBridge.loaded) return false
        val idx = ev.actionIndex.coerceIn(0, (ev.pointerCount - 1).coerceAtLeast(0))
        val ptrId = ev.getPointerId(idx)
        val tool = mapToolType(ev.getToolType(idx))
        if (tool != 0) {
            val ex = ev.getX(idx)
            val ey = ev.getY(idx)
            val act = ev.actionMasked
            val overCanvas = shouldUseCanvasPointer(
                tool,
                act,
                ev.flags,
                ex,
                ey,
                ev.eventTime,
            )
            updateStylusCanvasPointerState(overCanvas, act)
            if (tool == 1 || tool == 2) {
                val canceled = (ev.flags and MotionEvent.FLAG_CANCELED) != 0
                // External drawing tablets expose SOURCE_MOUSE alongside
                // SOURCE_STYLUS (e.g. 0x6002); built-in active styluses do not
                // and stay unchanged with no overlay cursor.
                val isExternalTabletStylus = ev.isFromSource(InputDevice.SOURCE_MOUSE)
                if (overCanvas && !canceled && act != MotionEvent.ACTION_CANCEL) {
                    lastCanvasPointerX = ex
                    lastCanvasPointerY = ey
                    if (act == MotionEvent.ACTION_HOVER_ENTER ||
                        act == MotionEvent.ACTION_HOVER_MOVE ||
                        act == MotionEvent.ACTION_HOVER_EXIT
                    ) {
                        lastCanvasHoverX = ex
                        lastCanvasHoverY = ey
                        lastCanvasHoverTimeMs = ev.eventTime
                    }
                    if (isExternalTabletStylus) {
                        activeCanvasOverlaySource = true
                        if (act == MotionEvent.ACTION_HOVER_EXIT) {
                            // Hold the overlay briefly across HOVER_EXIT -> DOWN
                            // (~0.3ms apart) so pen-down never blinks, while a
                            // genuine lift out of proximity hides after 40ms.
                            mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
                            mainUiHandler.postDelayed(hideCanvasCursorOverlayRunnable, 40L)
                            updateCanvasCursorOverlayVisual()
                        } else {
                            mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
                            canvasOverlayProximityActive = true
                            updateCanvasCursorOverlayVisual()
                        }
                    } else {
                        activeCanvasOverlaySource = false
                        canvasOverlayProximityActive = false
                        mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
                        hideCanvasCursorOverlayImmediately()
                    }
                } else {
                    lastCanvasHoverTimeMs = Long.MIN_VALUE
                    activeCanvasOverlaySource = false
                    canvasOverlayProximityActive = false
                    mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
                    hideCanvasCursorOverlayImmediately()
                }
                when {
                    canceled || act == MotionEvent.ACTION_CANCEL ||
                        act == MotionEvent.ACTION_UP -> stylusStrokeOnCanvas = false
                    act == MotionEvent.ACTION_DOWN -> stylusStrokeOnCanvas = overCanvas
                }
            } else {
                stylusStrokeOnCanvas = false
                lastCanvasHoverTimeMs = Long.MIN_VALUE
                activeCanvasOverlaySource = false
                canvasOverlayProximityActive = false
                mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
                hideCanvasCursorOverlayImmediately()
            }
        }
        targetAdapter.onCanvasMotionEvent(
            actionMasked = ev.actionMasked,
            x = ev.getX(idx),
            y = ev.getY(idx),
            viewWidth = hostSurfaceView?.width ?: 0,
            viewHeight = hostSurfaceView?.height ?: 0,
            pointerCount = ev.pointerCount,
        )
        // FLAG_CANCELED marks a gesture that Android aborted even when the
        // action itself is still reported as MOVE/UP. Route it through the
        // same terminal path for both touch frames and stylus events.
        val canceled = (ev.flags and MotionEvent.FLAG_CANCELED) != 0
        if (tool == 0) {
            // Canvas gestures need every active finger on every frame. The
            // legacy JNI event below carries only actionIndex, which is enough
            // for drawing and taps but cannot express a pinch.
            val ids = IntArray(ev.pointerCount)
            val xs = FloatArray(ev.pointerCount)
            val ys = FloatArray(ev.pointerCount)
            var count = 0
            for (p in 0 until ev.pointerCount) {
                if (ev.getToolType(p) != MotionEvent.TOOL_TYPE_FINGER) continue
                ids[count] = ev.getPointerId(p)
                xs[count] = ev.getX(p)
                ys[count] = ev.getY(p)
                count++
            }
            val frameAction = if (canceled) MotionEvent.ACTION_CANCEL else ev.actionMasked
            if (count > 0) drainDeferredPointersBeforeSyncPath()
            if (count > 0 && RecompNativeBridge.nativeOnTouchFrame(
                    ev.deviceId,
                    ids.copyOf(count),
                    xs.copyOf(count),
                    ys.copyOf(count),
                    frameAction,
                    ptrId,
                    ev.eventTime,
                )
            ) {
                requestPresentFrame()
                schedulePointerStatusStripRefresh()
                return true
            }
        }
        val action = if (canceled) 3 else mapAction(ev.actionMasked)
        val tilt = ev.getAxisValue(MotionEvent.AXIS_TILT, idx)
        val orient = ev.getAxisValue(MotionEvent.AXIS_ORIENTATION, idx)
        val buttons =
            (if ((ev.buttonState and MotionEvent.BUTTON_STYLUS_PRIMARY) != 0) 1 else 0) or
                (if ((ev.buttonState and MotionEvent.BUTTON_STYLUS_SECONDARY) != 0) 2 else 0)

        val hCount = if (action == 1) ev.historySize else 0
        if (tool == 1 || tool == 2) {
            // ViewRootImpl calls onResolvePointerIcon() only after onTouchEvent
            // returns. Deliver pen/eraser data to the Guest from a FIFO main-
            // looper queue so native pointer dispatch cannot delay the icon
            // reset after a drawing-tablet HOVER_EXIT. The event state and
            // coalesced sample arrays are owned by a reusable packet.
            var p: DeferredPointerEvent? = null
            synchronized(deferredPointerLock) {
                p = deferredPointerPool.removeLastOrNull()
            }
            val packet = p ?: DeferredPointerEvent()
            packet.deviceId = ev.deviceId
            packet.pointerId = ptrId
            packet.tool = tool
            packet.action = action
            packet.rawAction = ev.actionMasked
            packet.x = ev.getX(idx)
            packet.y = ev.getY(idx)
            packet.pressure = ev.getPressure(idx)
            packet.tilt = tilt
            packet.orient = orient
            packet.buttons = buttons
            packet.eventTime = ev.eventTime
            packet.historyCount = hCount
            if (hCount > 0) {
                packet.ensureHistory(hCount)
                for (h in 0 until hCount) {
                    packet.historyX[h] = ev.getHistoricalX(idx, h)
                    packet.historyY[h] = ev.getHistoricalY(idx, h)
                    packet.historyP[h] = ev.getHistoricalPressure(idx, h)
                    packet.historyT[h] = ev.getHistoricalEventTime(h)
                }
            }
            synchronized(deferredPointerLock) {
                deferredPointerEvents.addLast(packet)
            }
            scheduleDeferredPointerDrain()
            return true
        }

        var hx: FloatArray? = null
        var hy: FloatArray? = null
        var hp: FloatArray? = null
        var ht: LongArray? = null
        if (hCount > 0) {
            hx = FloatArray(hCount)
            hy = FloatArray(hCount)
            hp = FloatArray(hCount)
            ht = LongArray(hCount)
            for (h in 0 until hCount) {
                hx[h] = ev.getHistoricalX(idx, h)
                hy[h] = ev.getHistoricalY(idx, h)
                hp[h] = ev.getHistoricalPressure(idx, h)
                ht[h] = ev.getHistoricalEventTime(h)
            }
        }

        drainDeferredPointersBeforeSyncPath()
        val dirty = RecompNativeBridge.nativeOnPointerEvent(
            ev.deviceId,
            ptrId,
            tool,
            action,
            ev.getX(idx),
            ev.getY(idx),
            ev.getPressure(idx),
            tilt,
            orient,
            buttons,
            ev.eventTime,
            hCount,
            hx,
            hy,
            hp,
            ht,
        )
        if (dirty) {
            requestPresentFrame()
            if (ev.actionMasked == MotionEvent.ACTION_UP ||
                ev.actionMasked == MotionEvent.ACTION_CANCEL
            ) {
                schedulePointerStatusStripRefresh()
            }
        }
        return true
    }

    // Never query native telemetry / mutate TextView synchronously from a
    // pointer callback. Coalesce updates and run them after the input frame.
    private fun schedulePointerStatusStripRefresh() {
        if (lifecycleStopping) return
        val now = android.os.SystemClock.uptimeMillis()
        if (pointerStatusRefreshPending) return
        val due = pointerStatusRefreshLastUptime + 250L
        val delay = (due - now).coerceAtLeast(0L)
        pointerStatusRefreshPending = true
        pointerStatusRefreshHandler.postDelayed(pointerStatusRefreshRunnable, delay)
    }

    /**
     * Event-driven frame wakeup (called by Guest EndPaint / dirty-region notify).
     * Guarantees 0% idle render CPU when the desktop canvas is static.
     */
    fun requestPresentFrame() {
        if (lifecycleStopping || !surfaceReady.get()) return
        if (presentScheduled.compareAndSet(false, true)) {
            val posted = renderHandler.post {
                if (!surfaceReady.get()) {
                    presentScheduled.set(false)
                    return@post
                }
                val choreographer = renderChoreographer
                    ?: Choreographer.getInstance().also { renderChoreographer = it }
                choreographer.postFrameCallback(renderFrameCallback)
            }
            if (!posted) presentScheduled.set(false)
        }
    }

    protected open fun onEventDrivenPresent() {
        if (!RecompNativeBridge.loaded) return
        synchronized(renderSurfaceLock) {
            if (!surfaceReady.get()) return
            val surface = renderSurface ?: return
            if (!surface.isValid) return
            RecompNativeBridge.nativePresentToSurface(surface)
        }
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
        val frame = holder.surfaceFrame
        synchronized(renderSurfaceLock) {
            renderSurface = holder.surface
            if (frame.width() > 0 && frame.height() > 0 && RecompNativeBridge.loaded) {
                RecompNativeBridge.nativeResizeCanvas(frame.width(), frame.height(), resources.displayMetrics.density)
            }
            surfaceReady.set(true)
        }
        requestPresentFrame()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        synchronized(renderSurfaceLock) {
            renderSurface = holder.surface
            if (width > 0 && height > 0 && RecompNativeBridge.loaded) {
                RecompNativeBridge.nativeResizeCanvas(width, height, resources.displayMetrics.density)
            }
            surfaceReady.set(true)
        }
        requestPresentFrame()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        // Wait for an in-flight nativePresentToSurface(surface) to finish
        // before returning to SurfaceFlinger, which may then release it.
        synchronized(renderSurfaceLock) {
            surfaceReady.set(false)
            renderSurface = null
        }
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
        // Escape hatch when the Kotlin top toolbar is hidden OR the guest's
        // fullscreen mode hid its primary menu bar (touch-only tablets have no F11).
        if (event.keyCode == KeyEvent.KEYCODE_BACK &&
            (topToolbarView?.visibility != View.VISIBLE || isPrimaryMenuBarHidden()) &&
            targetBooted &&
            !isFinishing
        ) {
            if (event.action == KeyEvent.ACTION_UP && !event.isCanceled) {
                showRestoreToolbarDialog()
            }
            return true
        }
        if (targetBooted && RecompNativeBridge.loaded) {
            @Suppress("DEPRECATION")
            if (event.action == KeyEvent.ACTION_MULTIPLE &&
                event.keyCode == KeyEvent.KEYCODE_UNKNOWN &&
                !event.characters.isNullOrEmpty()
            ) {
                latestImeText = RecompNativeBridge.nativeOnImeEvent(1, event.characters, 0, 0, 0)
                refreshStatusStrip()
                requestPresentFrame()
                return true
            }
            if (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) {
                if (event.action == KeyEvent.ACTION_UP) {
                    preImeBypassedKeyCodes.remove(event.keyCode)
                }
                if (forwardKeyEventToNative(event)) {
                    requestPresentFrame()
                    return true
                }
            }
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        val sv = hostSurfaceView
        if (sv != null && (
            (ev.source and InputDevice.SOURCE_STYLUS) != 0 ||
                (ev.source and InputDevice.SOURCE_MOUSE) != 0 ||
                (ev.source and InputDevice.SOURCE_CLASS_POINTER) != 0
            )
        ) {
            // Activity-level generic motion coordinates are relative to the
            // DecorView, while native pointer/wheel input expects the same
            // hostSurfaceView-local coordinates as onTouchEvent.
            val loc = surfaceWindowLoc
            sv.getLocationInWindow(loc)
            val localX = ev.x - loc[0]
            val localY = ev.y - loc[1]
            val inside = localX >= 0f && localY >= 0f &&
                localX < sv.width && localY < sv.height
            when (ev.actionMasked) {
                MotionEvent.ACTION_SCROLL -> {
                    if (!inside) return super.dispatchGenericMotionEvent(ev)
                    val vScroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                    val hScroll = ev.getAxisValue(MotionEvent.AXIS_HSCROLL)
                    onMouseWheel(vScroll, hScroll, localX, localY, ev.eventTime)
                    return true
                }
                MotionEvent.ACTION_HOVER_ENTER,
                MotionEvent.ACTION_HOVER_MOVE,
                MotionEvent.ACTION_HOVER_EXIT -> {
                    if (!inside) {
                        updateStylusCanvasPointerState(false, ev.actionMasked)
                        lastCanvasHoverTimeMs = Long.MIN_VALUE
                        return super.dispatchGenericMotionEvent(ev)
                    }
                    val local = MotionEvent.obtain(ev)
                    try {
                        local.offsetLocation(-loc[0].toFloat(), -loc[1].toFloat())
                        handleCanvasMotionEvent(local)
                    } finally {
                        local.recycle()
                    }
                    onMouseHover(localX, localY, ev.eventTime)
                    return true
                }
            }
        }
        return super.dispatchGenericMotionEvent(ev)
    }

    protected open fun onMouseWheel(vScroll: Float, hScroll: Float, x: Float, y: Float, timeMs: Long) {
        if (!RecompNativeBridge.loaded) return
        if (RecompNativeBridge.nativeOnMouseWheel(vScroll, hScroll, x, y)) {
            requestPresentFrame()
        }
    }
    protected open fun onMouseHover(x: Float, y: Float, timeMs: Long) {}

    @Deprecated("Platform Activity result hook until WP2.5 AndroidX ActivityResultContracts migration")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (safDialogBridge.handleActivityResult(requestCode, resultCode, data)) {
            return
        }
        if (targetAdapter.handleActivityResult(this, requestCode, resultCode, data)) {
            return
        }
        super.onActivityResult(requestCode, resultCode, data)
    }

    override fun onDestroy() {
        lifecycleStopping = true
        mainUiHandler.removeCallbacks(refreshCanvasPointerIconRunnable)
        mainUiHandler.removeCallbacks(delayedCanvasPointerRefreshRunnable)
        mainUiHandler.removeCallbacks(hideCanvasCursorOverlayRunnable)
        canvasPointerRefreshPending.set(false)
        deferredPointerKickHandler.removeCallbacks(deferredPointerKick)
        deferredPointerKickPending = false
        synchronized(renderSurfaceLock) {
            surfaceReady.set(false)
            renderSurface = null
        }
        renderThread.quitSafely()
        pointerStatusRefreshHandler.removeCallbacks(pointerStatusRefreshRunnable)
        pointerStatusRefreshPending = false
        synchronized(deferredPointerLock) { deferredPointerEvents.clear() }
        deferredPointerThread.quitSafely()
        // Drop the Activity-bound lambda and release any Guest Open request that
        // was waiting on its picker, so the runtime never holds a dead Activity.
        RecompNativeBridge.hostDialogHandler = null
        RecompNativeBridge.hostDeleteConfirmHandler = null
        RecompNativeBridge.safFlushHandler = null
        RecompNativeBridge.hostMenuActionHandler = null
        RecompNativeBridge.hostCursorChangedHandler = null
        customCursorCache.clear()
        systemPointerIconCache.clear()
        displayedOverlayCursor = null
        activeCanvasOverlayCursor = null
        canvasCursorOverlayView = null
        restoreToolbarDialog?.dismiss()
        restoreToolbarDialog = null
        deleteConfirmDialog?.dismiss()
        deleteConfirmDialog = null
        targetAdapter.onDestroy()
        val pending = pendingHostDialogRequestId.getAndSet(0L)
        if (pending != 0L) {
            RecompNativeBridge.nativeCompleteHostDialogRequest(pending, "")
        }
        val pendingDelete = pendingDeleteConfirmRequestId.getAndSet(0L)
        if (pendingDelete != 0L) {
            RecompNativeBridge.nativeCompleteHostDeleteConfirm(pendingDelete, false)
        }
        super.onDestroy()
        if (exitProcessOnDestroy) {
            Runtime.getRuntime().exit(0)
        }
    }
}
