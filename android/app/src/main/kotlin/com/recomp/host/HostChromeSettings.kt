package com.recomp.host

import android.content.Context

/**
 * Persistence and pure state-transition rules for optional SFL "Other" menu
 * injection vs. the traditional Kotlin top toolbar fallback.
 */
object HostChromeSettings {
    const val ACTION_TOGGLE_IME = 1
    const val ACTION_STYLUS_MAPPING = 2
    const val ACTION_LOCALE_EN = 3
    const val ACTION_LOCALE_JA = 4
    const val ACTION_LOCALE_ZH_CN = 5
    const val ACTION_LOCALE_ZH_TW = 6
    const val ACTION_DIAGNOSTICS = 7
    const val ACTION_CERTIFICATE = 8
    const val ACTION_RESTART_SAI2 = 9
    const val ACTION_TOGGLE_TOP_TOOLBAR = 10

    private const val PREFS_NAME = "recomp_shell_prefs"
    private const val KEY_USE_INJECTED_MENU_MODE = "use_injected_menu_mode"

    data class Config(
        val useInjectedMenuMode: Boolean = false,
    )

    fun load(context: Context): Config {
        val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        return Config(
            useInjectedMenuMode = prefs.getBoolean(KEY_USE_INJECTED_MENU_MODE, false),
        )
    }

    fun save(context: Context, config: Config): Boolean {
        return context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(KEY_USE_INJECTED_MENU_MODE, config.useInjectedMenuMode)
            .commit()
    }

    /**
     * Decides whether the Kotlin top toolbar and bottom status strip must be
     * visible. Injected full-workspace mode hides them only when the active PE
     * profile authorizes SFL menu injection, machine identity is ready, and
     * SAI2 is booting (startupPending), running (1), or performing a clean
     * user exit (2). Any abnormal exit (3), unsupported build, or missing
     * runtime automatically falls back to showing the Kotlin toolbar.
     */
    fun shouldShowChrome(
        useInjectedMenuMode: Boolean,
        hostMenuSupported: Boolean,
        machineIdentityReady: Boolean,
        lifecycleState: Int,
        startupPending: Boolean,
    ): Boolean {
        if (!useInjectedMenuMode || !hostMenuSupported || !machineIdentityReady) {
            return true
        }
        return when (lifecycleState) {
            1, 2 -> false
            0 -> !startupPending
            else -> true
        }
    }

    /**
     * Decides whether a clean SAI2 exit (File -> Exit or SFL red close button,
     * lifecycle == 2) should flush SAF leases and exit directly to Launcher.
     * Traditional Kotlin toolbar mode keeps the shell open with "Boot SAI2".
     * Abnormal exits (3) never exit silently so diagnostics remain reachable.
     */
    fun shouldExitToLauncherOnCleanExit(
        useInjectedMenuMode: Boolean,
        hostMenuSupported: Boolean,
        lifecycleState: Int,
        localeSwitchInProgress: Boolean,
        cleanExitHandled: Boolean,
    ): Boolean {
        return useInjectedMenuMode &&
            hostMenuSupported &&
            lifecycleState == 2 &&
            !localeSwitchInProgress &&
            !cleanExitHandled
    }
}
