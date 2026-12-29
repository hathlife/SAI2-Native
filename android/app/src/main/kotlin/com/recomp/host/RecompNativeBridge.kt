package com.recomp.host

import android.view.Surface

/**
 * JNI bridge to `librecomp_runtime_core.so` (`runtime/src/core/android_jni_bridge.cpp`).
 */
object RecompNativeBridge {
    // Host chrome capability advertised to native input/placement handling.
    // The immersive HUD is the default; a separate maintenance/windowed
    // Activity may select NativeWindowed before launching SAI2.
    const val HOST_PRESENTATION_ANDROID_FULLSCREEN_HUD = 0
    const val HOST_PRESENTATION_NATIVE_WINDOWED = 1

    const val CURSOR_KIND_SYSTEM_DEFAULT = 0
    const val CURSOR_KIND_HIDE_NULL = 1
    const val CURSOR_KIND_CUSTOM_BITMAP = 2

    @Volatile
    var loaded: Boolean = false
        private set

    // Registered by RecompGameActivity. Called from the Guest boot thread when
    // SAI's real comdlg32 GetOpenFileNameW needs Android DocumentsUI; the
    // result is returned through nativeCompleteHostDialogRequest on the UI thread.
    @Volatile
    var hostDialogHandler: ((Long, Boolean, String, String) -> Unit)? = null

    // Called from the Guest thread when SHFileOperationW(FO_DELETE) requests a
    // native confirmation prompt (Plan A). Completed via nativeCompleteHostDeleteConfirm.
    @Volatile
    var hostDeleteConfirmHandler: ((Long, Array<String>, Boolean, Boolean) -> Unit)? = null

    @Volatile
    var safFlushHandler: ((String, ByteArray) -> Boolean)? = null

    // Called from the Guest UI thread when an injected host menu item is clicked.
    // Implementations must post UI work asynchronously and never block the Guest thread.
    @Volatile
    var hostMenuActionHandler: ((Int) -> Unit)? = null

    // Called from the Guest UI thread when Win32 SetCursor changes the active cursor ID.
    // Implementations must post UI work asynchronously and never block the Guest thread.
    @Volatile
    var hostCursorChangedHandler: (() -> Unit)? = null

    @JvmStatic
    fun onHostMenuAction(actionId: Int) {
        val handler = hostMenuActionHandler ?: return
        try {
            handler(actionId)
        } catch (_: Throwable) {
            // Never propagate Kotlin exceptions back across JNI into Guest WndProc.
        }
    }

    @JvmStatic
    fun onHostCursorChanged() {
        val handler = hostCursorChangedHandler ?: return
        try {
            handler()
        } catch (_: Throwable) {
            // Never propagate Kotlin exceptions back across JNI into Guest WndProc.
        }
    }

    @JvmStatic
    fun onHostDialogRequest(requestId: Long, isSave: Boolean, defaultName: String, defaultExt: String) {
        val handler = hostDialogHandler
        if (handler == null) {
            nativeCompleteHostDialogRequest(requestId, "")
            return
        }
        try {
            handler(requestId, isSave, defaultName, defaultExt)
        } catch (_: Throwable) {
            nativeCompleteHostDialogRequest(requestId, "")
        }
    }

    @JvmStatic
    fun onHostDeleteConfirmRequest(requestId: Long, items: Array<String>, anyDir: Boolean, permanent: Boolean) {
        val handler = hostDeleteConfirmHandler
        if (handler == null) {
            nativeCompleteHostDeleteConfirm(requestId, false)
            return
        }
        try {
            handler(requestId, items, anyDir, permanent)
        } catch (_: Throwable) {
            nativeCompleteHostDeleteConfirm(requestId, false)
        }
    }

    @JvmStatic
    fun onSafFlushRequest(uri: String, bytes: ByteArray): Boolean {
        val handler = safFlushHandler ?: return false
        return try {
            handler(uri, bytes)
        } catch (_: Throwable) {
            false
        }
    }

    init {
        try {
            System.loadLibrary("recomp_runtime_core")
            loaded = true
        } catch (_: UnsatisfiedLinkError) {
            loaded = false
        }
    }

    @JvmStatic
    external fun nativeInitRuntime(
        sandboxRoot: String,
        safRoot: String,
        localeTag: String,
        androidId: String,
    ): String

    @JvmStatic
    external fun nativeResizeCanvas(width: Int, height: Int, dpiScale: Float): Boolean

    @JvmStatic
    external fun nativePresentToSurface(surface: Surface): Boolean

    @JvmStatic
    external fun nativeConfigureDisplayColorProfile(
        wideGamut: Boolean,
        primaries: FloatArray,
        whitePoint: FloatArray,
        transfer: DoubleArray,
    ): String

    @JvmStatic
    external fun nativeOnTouchFrame(
        deviceId: Int,
        pointerIds: IntArray,
        xs: FloatArray,
        ys: FloatArray,
        actionMasked: Int,
        changedPointerId: Int,
        timeMs: Long,
    ): Boolean

    @JvmStatic
    external fun nativeIsCanvasPoint(x: Float, y: Float): Boolean

    /**
     * Lock-free packed active canvas cursor state:
     * bits 0..15 = cursorId, 16..19 = CURSOR_KIND_*, 20..31 = Android PointerIcon.TYPE_*, 32..63 = generation.
     */
    @JvmStatic
    external fun nativeGetCanvasCursorState(): Long

    /**
     * Exports a decoded PE cursor variant as ARGB_8888 pixels (`Color.argb`) and writes
     * `[width, height, hotX, hotY]` into `outMeta` (length >= 4). Returns null on miss.
     */
    @JvmStatic
    external fun nativeExportCursorBitmap(cursorId: Int, targetPx: Int, outMeta: IntArray): IntArray?

    @JvmStatic
    external fun nativeOnPointerEvent(
        deviceId: Int,
        pointerId: Int,
        toolType: Int,
        actionKind: Int,
        x: Float,
        y: Float,
        pressure: Float,
        tilt: Float,
        orient: Float,
        buttons: Int,
        timeMs: Long,
        historyCount: Int,
        histX: FloatArray?,
        histY: FloatArray?,
        histP: FloatArray?,
        histT: LongArray?,
    ): Boolean

    @JvmStatic
    external fun nativeOnImeEvent(
        kind: Int,
        text: String,
        cursorPos: Int,
        delBefore: Int,
        delAfter: Int,
    ): String

    @JvmStatic
    external fun nativeSetLocale(localeTag: String): String

    @JvmStatic
    external fun nativeSetHostPresentationMode(mode: Int)

    @JvmStatic
    external fun nativeGetHostPresentationMode(): Int

    @JvmStatic
    external fun nativeIsHostMenuSupported(): Boolean

    @JvmStatic
    external fun nativeIsPrimaryMenuBarHidden(): Boolean

    @JvmStatic
    external fun nativeGetFullscreenStage2EnterGeneration(): Long

    @JvmStatic
    external fun nativeConfigureHostMenu(
        enabled: Boolean,
        actionIds: IntArray,
        labels: Array<String>,
        submenuLabels: Array<String>,
        checkables: BooleanArray,
        checkeds: BooleanArray,
        enableds: BooleanArray,
        separatorBefores: BooleanArray,
    )

    @JvmStatic
    external fun nativeFlushSafLeases(): Boolean

    @JvmStatic
    external fun nativeGetTelemetryLine(): String

    @JvmStatic
    external fun nativeRunSelfDiagnostics(): String

    // Quarantined NTV1 demo-only writer; refused after real sai2.exe boot starts.
    @JvmStatic
    external fun nativeSaveCanvasToSafLease(uri: String, displayName: String): String

    @JvmStatic
    external fun nativeLoadCanvasFromSafBytes(uri: String, displayName: String, bytes: ByteArray): String

    @JvmStatic
    external fun nativeRegisterSaveSafLease(uri: String, displayName: String, expectedExt: String): String

    @JvmStatic
    external fun nativeCompleteHostDialogRequest(requestId: Long, chosenWinPath: String)

    @JvmStatic
    external fun nativeCompleteHostDeleteConfirm(requestId: Long, confirmed: Boolean)

    @JvmStatic
    external fun nativeLoadRealSai2(peHostPath: String, soHostPath: String): String

    @JvmStatic
    external fun nativeLaunchRealSai2Entry(crashLogPath: String): String

    /** 0=loaded/not started, 1=running, 2=clean user exit, 3=abnormal exit. */
    @JvmStatic
    external fun nativeGetSai2LifecycleState(): Int

    @JvmStatic
    external fun nativeGetSoftKeyboardRequestGeneration(): Long

    /** Fills left/top/bottom SurfaceView pixels; returns caret-anchor generation (0 if unavailable). */
    @JvmStatic
    external fun nativeGetCaretAnchorInfo(values: FloatArray): Long

    @JvmStatic
    external fun nativeGetImeHostDiagnostics(): String

    /** Reverse-engineered SAI selected-tool state: true only for the Text tool. */
    @JvmStatic
    external fun nativeIsSai2TextToolActive(): Boolean

    @JvmStatic
    external fun nativeOnKeyEvent(vk: Int, down: Boolean): Boolean

    @JvmStatic
    external fun nativeOnHardwareKeyEvent(
        vk: Int,
        specificVk: Int,
        scanCode: Int,
        down: Boolean,
        extended: Boolean,
        repeatCount: Int,
        metaFlags: Int,
        unicodeChar: Int,
    ): Boolean

    @JvmStatic
    external fun nativeReleaseAllHardwareKeys(): Boolean

    @JvmStatic
    external fun nativeIsGuestImeEnabled(): Boolean

    @JvmStatic
    external fun nativeIsGuestImeComposing(): Boolean

    @JvmStatic
    external fun nativeGetImeCancelGeneration(): Long

    @JvmStatic
    external fun nativeOnMouseWheel(vScroll: Float, hScroll: Float, x: Float, y: Float): Boolean

    /** Values use StylusMappingSettings.ACTION_* and encodeChord(); applies from the next pen contact. */
    @JvmStatic
    external fun nativeSetStylusMapping(
        primary: Int,
        secondary: Int,
        eraserTip: Int,
        primaryChord: Int,
        secondaryChord: Int,
    ): Boolean

    @JvmStatic
    external fun nativeGetStylusMapping(): IntArray

    /**
     * POC: [nativeSetStylusSlotOverride] returns 19 ints:
     * [enabled, applied, hasBackup, restorePending, eraserBid, eraserRef,
     *  backup cur/prv x3, current cur/prv x3, supported].
     */
    @JvmStatic
    external fun nativeSetStylusSlotOverride(enabled: Boolean, backup: IntArray?): IntArray

    @JvmStatic
    external fun nativeGetStylusSlotOverrideState(): IntArray
}
