package com.recomp.host

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.util.Log
import android.widget.Button
import android.widget.LinearLayout
import org.ra3native.BuildConfig
import org.ra3native.R
import java.io.File

/**
 * Narrow Kotlin host-to-target-application boundary (mirroring C++
 * `runtime/include/application_runtime.hpp`).
 *
 * Generic Win32 desktop shell classes (`RecompGameActivity`, `SafDialogBridge`,
 * `LocaleShellController`, `HostChromeSettings`) depend only on this interface;
 * target-specific logic lives under `apps/<targetApp>/android/kotlin/` and is
 * bound declaratively via `apps/<targetApp>/manifest.json` and
 * `BuildConfig.TARGET_HOST_ADAPTER_CLASS`.
 */
interface RecompTargetHostAdapter {

    data class HostMenuSpec(
        val actionId: Int,
        val label: String,
        val submenuLabel: String = "",
        val checkable: Boolean = false,
        val checked: Boolean = false,
        val enabled: Boolean = true,
        val separatorBefore: Boolean = false,
    )

    data class TargetLoadResult(
        val summary: String,
        val startupPending: Boolean,
        val hostMenuSupported: Boolean,
    )

    data class TargetBootResult(
        val booted: Boolean,
        val statusMessage: String,
        val requiresFreshProcessRestart: Boolean = false,
        val restartMessage: String = "",
    )

    /** Callback facade exposed by the generic host Activity to the target adapter. */
    interface HostContext {
        val activity: Activity
        val hudContext: Context
        val safDialogBridge: SafDialogBridge
        val targetInstallDir: File
        val isLifecycleStopping: Boolean
        val isTargetBooted: Boolean
        val isMachineIdentityReady: Boolean
        val isTopToolbarVisible: Boolean

        fun dp(v: Int): Int
        fun makeHudButton(label: String, bgHex: String, onClick: () -> Unit): Button
        fun requestPresentFrame()
        fun refreshStatusStrip()
        fun syncNativeHostMenu()
        fun applyChromeAndSafeAreaInsets()
        fun triggerTargetBoot()
        fun relaunchInFreshProcess(message: String)
        fun requestAutoShowSoftKeyboard(reason: String)
    }

    val logTag: String
        get() = "RecompHost"

    /** Relative directories created under `<filesDir>/sandbox_c`. */
    fun sandboxSubdirectories(): List<String> = listOf(
        "Temp",
        "Windows/System32/spool/drivers/color",
    )

    /** Bundled APK assets root (e.g. target app ID) and install subdir under `sandbox_c`. */
    val bundledAssetRoot: String?
        get() = null

    val installSubdirectory: String?
        get() = null

    /** True for read-only bundled assets that should refresh on every launch. */
    fun shouldRefreshBundledAsset(assetPath: String, fileName: String): Boolean = false

    /** Packaged translation locales available for this target app. */
    fun packagedTranslationLocales(activity: Activity): Set<LocaleShellController.LocaleChoice> =
        LocaleShellController.ALL_SUPPORTED_LOCALES

    /** Fallback locale when a requested translation package is absent from assets. */
    fun fallbackLocaleForUnpackaged(
        requested: LocaleShellController.LocaleChoice,
    ): LocaleShellController.LocaleChoice = requested

    /** True when the target requires a stable machine identity seed before PE load. */
    val requiresMachineIdentity: Boolean
        get() = false

    /** Called once runtime initialization succeeds (before loading the target binary). */
    fun onRuntimeInitialized(host: HostContext) {}

    /** Loads the target PE/module from `installDir` (returns null if no target bundle exists). */
    fun loadTargetBinary(installDir: File): TargetLoadResult? = null

    /** Seeds target-owned generation counters immediately after `loadTargetBinary`. */
    fun syncInitialGenerations() {}

    /** Launches the loaded target entry point. */
    fun launchTargetEntry(filesDir: File): TargetBootResult? = null

    /** 0 = loaded/not started, 1 = running, 2 = clean user exit, 3 = failed/abnormal. */
    fun getGuestLifecycleState(): Int = 0

    /** Intent extra key passed when relaunching into a clean single-shot process. */
    val autoBootIntentExtraKey: String
        get() = "auto_boot_target"

    /** Localized restart label used during controlled locale-switch restarts. */
    fun restartStatusLabel(hudContext: Context): String

    /** Adds target-specific controls into the generic top HUD toolbar row. */
    fun addToolbarButtons(host: HostContext, row: LinearLayout) {}

    /** Updates target-owned toolbar button labels and enabled state. */
    fun updateToolbarButtons(host: HostContext) {}

    /** Appends target-specific entries into the injected native host menu. */
    fun buildTargetHostMenuEntries(host: HostContext): List<HostMenuSpec> = emptyList()

    /** Handles a target-owned host menu action ID; returns true if consumed. */
    fun handleTargetMenuAction(host: HostContext, actionId: Int): Boolean = false

    /** Polls target-specific UI signals on the host's periodic UI refresh tick. */
    fun onUiPollTick(
        host: HostContext,
        lifecycleState: Int,
        imeVisible: Boolean,
        externalKeyboard: Boolean,
    ) {}

    /** Observes canvas motion events for target-specific workspace heuristics. */
    fun onCanvasMotionEvent(
        actionMasked: Int,
        x: Float,
        y: Float,
        viewWidth: Int,
        viewHeight: Int,
        pointerCount: Int,
    ) {}

    /** True when the target's own menu bar is hidden (e.g. stage-2 fullscreen). */
    fun isPrimaryMenuBarHidden(targetBooted: Boolean): Boolean = false

    /** Triggers the target-specific command/key to exit menu-bar-hidden fullscreen. */
    fun triggerExitFullscreen(host: HostContext) {}

    /**
     * Optional target-specific UI section appended to the stylus mapping dialog.
     * Returns a save callback invoked only when generic stylus mapping saves.
     */
    fun attachStylusDialogSection(
        host: HostContext,
        content: LinearLayout,
    ): (() -> Boolean)? = null

    /** True while a target-owned SAF picker is active (prevents concurrent pickers). */
    fun isTargetDialogBusy(): Boolean = false

    /** Handles target-specific Activity result codes (e.g. license/certificate import). */
    fun handleActivityResult(
        activity: Activity,
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ): Boolean = false

    /** Releases target-owned UI handles (toasts, pending callbacks) during teardown. */
    fun onDestroy() {}
}

class DefaultTargetHostAdapter : RecompTargetHostAdapter {
    override fun restartStatusLabel(hudContext: Context): String =
        hudContext.getString(R.string.recomp_hud_title)
}

object RecompTargetHostAdapters {
    private const val TAG = "RecompHost"

    fun create(): RecompTargetHostAdapter {
        val className = BuildConfig.TARGET_HOST_ADAPTER_CLASS.trim()
        if (className.isEmpty()) return DefaultTargetHostAdapter()
        return try {
            val clazz = Class.forName(className)
            clazz.getDeclaredConstructor().newInstance() as RecompTargetHostAdapter
        } catch (t: Throwable) {
            Log.e(TAG, "Failed to instantiate target host adapter '$className'", t)
            DefaultTargetHostAdapter()
        }
    }
}
