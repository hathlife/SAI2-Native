package com.recomp.host

import android.app.Activity
import android.content.Context
import android.content.res.Configuration
import java.util.Locale

/**
 * WP2.5 multi-language shell controller (`system` / `en` / `ja` / `zh-cn` / `zh-tw`).
 *
 * Manages:
 *  1. Engine-synced `hudContext` built via `createConfigurationContext` so all host HUD/shell
 *     strings reflect the active locale without mutating Activity's window-bound context.
 *  2. Controlled restart state machine (`IDLE -> CLOSING_GUEST -> FLUSHING_SAF -> RESTARTING`)
 *     because SAI 2 caches `.rdata` UI text pointers and `HFONT` handles at boot and requires a
 *     graceful `WM_CLOSE` -> unsaved-canvas prompt -> `ExitProcess` + SAF flush before restarting.
 */
class LocaleShellController(private val activity: Activity) {

    enum class LocaleChoice(val tag: String) {
        SYSTEM("system"),
        EN("en"),
        JA("ja"),
        ZH_CN("zh-cn"),
        ZH_TW("zh-tw");

        companion object {
            fun fromTag(raw: String?): LocaleChoice =
                entries.firstOrNull { it.tag.equals(raw, ignoreCase = true) } ?: SYSTEM
        }
    }

    enum class RestartState {
        IDLE,
        CLOSING_GUEST,
        FLUSHING_SAF,
        RESTARTING,
    }

    interface GuestLifecycleHook {
        fun postGuestWmClose()
        fun flushPendingSafLeases(): Boolean
        fun onRestartReady(nextChoice: LocaleChoice)
    }

    companion object {
        private const val PREFS_NAME = "recomp_shell_prefs"
        private const val KEY_LOCALE = "ui_locale"
    }

    var lifecycleHook: GuestLifecycleHook? = null

    var restartState: RestartState = RestartState.IDLE
        private set

    private var pendingChoice: LocaleChoice? = null

    val savedChoice: LocaleChoice
        get() {
            val raw = activity.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getString(KEY_LOCALE, LocaleChoice.SYSTEM.tag)
            return LocaleChoice.fromTag(raw)
        }

    /**
     * The host must not advertise a locale that the bundled LPK set cannot
     * provide: the guest only has native en/ja tables and deliberately skips
     * missing or SHA-mismatched SLPK files. Without this guard a zh-CN HUD
     * would run beside English/Japanese SAI menus.
     */
    private val packagedTranslationLocales: Set<LocaleChoice> by lazy {
        val locales = mutableSetOf(LocaleChoice.EN, LocaleChoice.JA)
        val assetNames = try {
            activity.assets.list("sai2/i18n")?.toSet().orEmpty()
        } catch (_: Exception) {
            emptySet()
        }
        if ("sai2_zh_cn.lpk" in assetNames) locales += LocaleChoice.ZH_CN
        if ("sai2_zh_tw.lpk" in assetNames) locales += LocaleChoice.ZH_TW
        locales
    }

    /** Packaged locales exposed to UI selectors (toolbar cycler & injected menu). */
    fun availableLocales(): List<LocaleChoice> = listOf(
        LocaleChoice.EN,
        LocaleChoice.JA,
        LocaleChoice.ZH_CN,
        LocaleChoice.ZH_TW,
    ).filter { it in packagedTranslationLocales }

    fun nativeDisplayName(choice: LocaleChoice): String = when (choice) {
        LocaleChoice.EN -> "English"
        LocaleChoice.JA -> "日本語"
        LocaleChoice.ZH_CN -> "简体中文"
        LocaleChoice.ZH_TW -> "繁體中文"
        LocaleChoice.SYSTEM -> "System"
    }

    fun resolveEffectiveLocale(choice: LocaleChoice = savedChoice): LocaleChoice {
        val requested = if (choice != LocaleChoice.SYSTEM) {
            choice
        } else {
            val sys = Locale.getDefault()
            when (sys.language.lowercase(Locale.US)) {
                "ja" -> LocaleChoice.JA
                "zh" -> {
                    val script = sys.script.lowercase(Locale.US)
                    val country = sys.country.uppercase(Locale.US)
                    if (script == "hant" || country == "TW" || country == "HK" || country == "MO") {
                        LocaleChoice.ZH_TW
                    } else {
                        LocaleChoice.ZH_CN
                    }
                }
                else -> LocaleChoice.EN
            }
        }
        // Official Alpha builds ship native Japanese; use that coherent
        // fallback until a fingerprint-matched Chinese LPK is bundled.
        if (requested in setOf(LocaleChoice.ZH_CN, LocaleChoice.ZH_TW) &&
            requested !in packagedTranslationLocales
        ) return LocaleChoice.JA
        return requested
    }

    /**
     * Creates an isolated configuration context for reading localized shell UI strings.
     * Keep Activity `context` only for window-bound builders such as `AlertDialog.Builder`.
     */
    fun createHudContext(choice: LocaleChoice = savedChoice): Context {
        val eff = resolveEffectiveLocale(choice)
        val loc = when (eff) {
            LocaleChoice.EN -> Locale.US
            LocaleChoice.JA -> Locale.JAPAN
            LocaleChoice.ZH_CN -> Locale.SIMPLIFIED_CHINESE
            LocaleChoice.ZH_TW -> Locale.TRADITIONAL_CHINESE
            LocaleChoice.SYSTEM -> Locale.getDefault()
        }
        val cfg = Configuration(activity.resources.configuration)
        cfg.setLocale(loc)
        return activity.createConfigurationContext(cfg)
    }

    fun requestLocaleSwitch(nextChoice: LocaleChoice): Boolean {
        if (restartState != RestartState.IDLE) return false
        if (nextChoice == savedChoice) return false
        pendingChoice = nextChoice
        restartState = RestartState.CLOSING_GUEST
        lifecycleHook?.postGuestWmClose()
        return true
    }

    fun cancelPendingSwitch() {
        if (restartState == RestartState.CLOSING_GUEST) {
            pendingChoice = null
            restartState = RestartState.IDLE
        }
    }

    fun onGuestExitProcessReached() {
        if (restartState != RestartState.CLOSING_GUEST) return
        val next = pendingChoice ?: return
        restartState = RestartState.FLUSHING_SAF
        lifecycleHook?.flushPendingSafLeases()
        activity.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_LOCALE, next.tag)
            .commit()
        restartState = RestartState.RESTARTING
        lifecycleHook?.onRestartReady(next)
    }
}
