package com.recomp.host

import android.view.Surface

/**
 * JNI bridge to `librecomp_runtime_core.so` (`runtime/src/core/android_jni_bridge.cpp`).
 */
object RecompNativeBridge {
    @Volatile
    var loaded: Boolean = false
        private set

    init {
        try {
            System.loadLibrary("recomp_runtime_core")
            loaded = true
        } catch (_: UnsatisfiedLinkError) {
            loaded = false
        }
    }

    @JvmStatic
    external fun nativeInitRuntime(sandboxRoot: String, safRoot: String, localeTag: String): String

    @JvmStatic
    external fun nativeResizeCanvas(width: Int, height: Int, dpiScale: Float): Boolean

    @JvmStatic
    external fun nativePresentToSurface(surface: Surface): Boolean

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
        histX: FloatArray?,
        histY: FloatArray?,
        histP: FloatArray?,
        histT: LongArray?,
    ): Boolean

    @JvmStatic
    external fun nativeSetBrush(argbColor: Int, radiusPx: Float, eraser: Boolean)

    @JvmStatic
    external fun nativeClearCanvas()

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
    external fun nativeLoadRealSai2(peHostPath: String, soHostPath: String): String

    @JvmStatic
    external fun nativeLaunchRealSai2Entry(crashLogPath: String): String

    @JvmStatic
    external fun nativeOnKeyEvent(vk: Int, down: Boolean): Boolean
}
