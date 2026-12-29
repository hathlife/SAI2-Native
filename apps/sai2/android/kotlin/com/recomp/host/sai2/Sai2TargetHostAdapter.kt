package com.recomp.host.sai2

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.util.Log
import android.view.MotionEvent
import android.widget.Button
import android.widget.LinearLayout
import android.widget.Toast
import com.recomp.host.LocaleShellController
import com.recomp.host.RecompNativeBridge
import com.recomp.host.RecompTargetHostAdapter
import com.recomp.host.Win32VirtualKey
import org.ra3native.R
import java.io.File

/**
 * PaintTool SAI Ver.2 target application adapter for Android Route-B host.
 *
 * Isolates all SAI2-specific sandbox layout, bundled asset extraction,
 * single-shot PE loading/booting, `.slc` certificate management, Text-tool
 * canvas-tap IME heuristic, SFL fullscreen stage-2 (`mode 2`) Toast/F11 escape,
 * and alternate-tool-slot Eraser override POC from the generic `com.recomp.host`
 * desktop host shell.
 */
class Sai2TargetHostAdapter : RecompTargetHostAdapter {

    companion object {
        private const val TAG = "SAI2Native"
        private const val ACTION_CERTIFICATE = 8
        private const val ACTION_RESTART_SAI2 = 9
    }

    private val certificateManager = Sai2CertificateManager()

    private var bootButton: Button? = null
    private var certificateButton: Button? = null

    private var lastFullscreenStage2EnterGeneration: Long = 0L
    private var fullscreenHintToast: Toast? = null
    private var textToolGestureStarted: Boolean = false
    private var pendingTextCanvasRequest: Boolean = false

    override val logTag: String
        get() = TAG

    override fun sandboxSubdirectories(): List<String> = listOf(
        "Program Files/PaintTool SAI Ver.2",
        "Users/sai2/Documents",
        "Users/sai2/AppData/Roaming",
        "Users/sai2/AppData/Local",
        "Temp",
        "Windows/System32/spool/drivers/color",
    )

    override val bundledAssetRoot: String
        get() = "sai2"

    override val installSubdirectory: String
        get() = "Program Files/PaintTool SAI Ver.2"

    override fun shouldRefreshBundledAsset(assetPath: String, fileName: String): Boolean {
        // Profiles, locale packages and the bundled target PE are read-only
        // build inputs. Refresh them on every launch so a corrected profile/LPK
        // or a new bundled Alpha build actually updates an existing sandbox;
        // user-editable init assets keep the create-if-missing policy.
        return assetPath.contains("/profiles/") ||
            assetPath.contains("/i18n/") ||
            fileName.endsWith(".exe", ignoreCase = true)
    }

    override fun packagedTranslationLocales(activity: Activity): Set<LocaleShellController.LocaleChoice> {
        val locales = mutableSetOf(
            LocaleShellController.LocaleChoice.EN,
            LocaleShellController.LocaleChoice.JA,
        )
        val assetNames = try {
            activity.assets.list("sai2/i18n")?.toSet().orEmpty()
        } catch (_: Exception) {
            emptySet()
        }
        if ("sai2_zh_cn.lpk" in assetNames) locales += LocaleShellController.LocaleChoice.ZH_CN
        if ("sai2_zh_tw.lpk" in assetNames) locales += LocaleShellController.LocaleChoice.ZH_TW
        return locales
    }

    override fun fallbackLocaleForUnpackaged(
        requested: LocaleShellController.LocaleChoice,
    ): LocaleShellController.LocaleChoice {
        // Official Alpha builds ship native Japanese; use that coherent
        // fallback until a fingerprint-matched Chinese LPK is bundled.
        return if (requested == LocaleShellController.LocaleChoice.ZH_CN ||
            requested == LocaleShellController.LocaleChoice.ZH_TW
        ) {
            LocaleShellController.LocaleChoice.JA
        } else {
            requested
        }
    }

    override val requiresMachineIdentity: Boolean
        get() = true

    override val autoBootIntentExtraKey: String
        get() = "auto_boot_sai2"

    override fun restartStatusLabel(hudContext: Context): String =
        hudContext.getString(R.string.recomp_hud_restart_sai2)

    override fun onRuntimeInitialized(host: RecompTargetHostAdapter.HostContext) {
        val slotOverride = StylusSlotOverrideSettings.load(host.activity)
        RecompNativeBridge.nativeSetStylusSlotOverride(
            slotOverride.enabled,
            slotOverride.backup,
        )
    }

    override fun loadTargetBinary(installDir: File): RecompTargetHostAdapter.TargetLoadResult? {
        val sai2Pe = File(installDir, "sai2.exe")
        if (!sai2Pe.isFile) {
            Log.i(TAG, "Real SAI2 bundle not present (pe=false); interactive canvas ready")
            return null
        }
        // Use bare soname so Android linker64 resolves librecomp_sai2.so directly from APK
        // even when extractNativeLibs=false (default on AGP/API 29+).
        val summary = RecompNativeBridge.nativeLoadRealSai2(sai2Pe.absolutePath, "librecomp_sai2.so")
        Log.i(TAG, "Real SAI2 Load: $summary")
        val startupPending = summary.startsWith("sai2=LOADED") ||
            summary.startsWith("sai2=ALREADY_LOADED")
        return RecompTargetHostAdapter.TargetLoadResult(
            summary = summary,
            startupPending = startupPending,
            hostMenuSupported = RecompNativeBridge.nativeIsHostMenuSupported(),
        )
    }

    override fun syncInitialGenerations() {
        lastFullscreenStage2EnterGeneration =
            RecompNativeBridge.nativeGetFullscreenStage2EnterGeneration()
    }

    override fun launchTargetEntry(filesDir: File): RecompTargetHostAdapter.TargetBootResult {
        val crashLog = File(filesDir, "sai2_boot_crash.log").absolutePath
        val res = RecompNativeBridge.nativeLaunchRealSai2Entry(crashLog)
        Log.i(TAG, "Real SAI2 Boot: $res")
        if (res == "sai2=NOT_LOADED") {
            return RecompTargetHostAdapter.TargetBootResult(
                booted = false,
                statusMessage = res,
            )
        }
        if (res.startsWith("sai2=EXITED") || res.startsWith("sai2=RETURNED") ||
            res.startsWith("sai2=UNCAUGHT") || res.startsWith("sai2=STD_EX") ||
            res.startsWith("sai2=UNKNOWN")
        ) {
            // PE .data/.bss globals are single-shot per process; restart into a clean process and auto-boot!
            return RecompTargetHostAdapter.TargetBootResult(
                booted = false,
                statusMessage = res,
                requiresFreshProcessRestart = true,
                restartMessage = "Restarting SAI2 ($res)...",
            )
        }
        return RecompTargetHostAdapter.TargetBootResult(
            booted = true,
            statusMessage = res,
        )
    }

    override fun getGuestLifecycleState(): Int =
        if (RecompNativeBridge.loaded) RecompNativeBridge.nativeGetSai2LifecycleState() else 0

    override fun addToolbarButtons(
        host: RecompTargetHostAdapter.HostContext,
        row: LinearLayout,
    ) {
        val bootBtn = host.makeHudButton(
            host.hudContext.getString(R.string.recomp_hud_boot_sai2),
            "#B45309",
        ) {
            onBootButtonClicked(host)
        }
        bootButton = bootBtn
        row.addView(bootBtn)

        val certBtn = host.makeHudButton("", "#0E7490") {
            launchCertificateImport(host)
        }
        certificateButton = certBtn
        updateCertificateButtonLabel(host)
        row.addView(certBtn)
    }

    override fun updateToolbarButtons(host: RecompTargetHostAdapter.HostContext) {
        updateBootButton(host)
        updateCertificateButtonLabel(host)
    }

    override fun buildTargetHostMenuEntries(
        host: RecompTargetHostAdapter.HostContext,
    ): List<RecompTargetHostAdapter.HostMenuSpec> {
        val hasCert = certificateManager.hasInstalledCertificate(host.targetInstallDir)
        return listOf(
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = ACTION_CERTIFICATE,
                label = host.hudContext.getString(
                    if (hasCert) R.string.recomp_hud_replace_cert else R.string.recomp_hud_add_cert,
                ),
            ),
            RecompTargetHostAdapter.HostMenuSpec(
                actionId = ACTION_RESTART_SAI2,
                label = host.hudContext.getString(R.string.recomp_hud_restart_sai2),
            ),
        )
    }

    override fun handleTargetMenuAction(
        host: RecompTargetHostAdapter.HostContext,
        actionId: Int,
    ): Boolean = when (actionId) {
        ACTION_CERTIFICATE -> {
            launchCertificateImport(host)
            true
        }
        ACTION_RESTART_SAI2 -> {
            host.relaunchInFreshProcess(host.hudContext.getString(R.string.recomp_hud_restart_sai2))
            true
        }
        else -> false
    }

    override fun onUiPollTick(
        host: RecompTargetHostAdapter.HostContext,
        lifecycleState: Int,
        imeVisible: Boolean,
        externalKeyboard: Boolean,
    ) {
        val fsStage2Gen = RecompNativeBridge.nativeGetFullscreenStage2EnterGeneration()
        if (fsStage2Gen != lastFullscreenStage2EnterGeneration) {
            val prevFsGen = lastFullscreenStage2EnterGeneration
            lastFullscreenStage2EnterGeneration = fsStage2Gen
            if (fsStage2Gen > prevFsGen && lifecycleState == 1) {
                showFullscreenMode2ExitHintToast(host)
            }
        }

        val textToolActive = lifecycleState == 1 && RecompNativeBridge.nativeIsSai2TextToolActive()
        if (!textToolActive) {
            pendingTextCanvasRequest = false
            textToolGestureStarted = false
        } else if (pendingTextCanvasRequest) {
            pendingTextCanvasRequest = false
            if (!imeVisible && !externalKeyboard) {
                host.requestAutoShowSoftKeyboard("text-canvas-tap")
            }
        }
    }

    override fun onCanvasMotionEvent(
        actionMasked: Int,
        x: Float,
        y: Float,
        viewWidth: Int,
        viewHeight: Int,
        pointerCount: Int,
    ) {
        // SAI paints its custom text cursor without Win32 caret/IMM32 calls.
        // Its active tool pointer is therefore the additional signal: only a
        // tap that starts and ends in the document workspace while the Text
        // tool is active asks the host to show the virtual keyboard.
        when (actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val inDocumentWorkspace =
                    viewWidth > 0 && viewHeight > 0 &&
                        x > viewWidth * 0.14f && x < viewWidth * 0.84f &&
                        y > viewHeight * 0.10f
                // Do not lock the native runtime on every pen-down to inspect
                // the Guest's active tool. onUiPollTick() validates the live
                // text-tool state before consuming pendingTextCanvasRequest.
                textToolGestureStarted = inDocumentWorkspace && pointerCount == 1
            }
            MotionEvent.ACTION_UP -> {
                if (textToolGestureStarted) pendingTextCanvasRequest = true
                textToolGestureStarted = false
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                textToolGestureStarted = false
            }
            MotionEvent.ACTION_CANCEL -> {
                textToolGestureStarted = false
                pendingTextCanvasRequest = false
            }
        }
    }

    override fun isPrimaryMenuBarHidden(targetBooted: Boolean): Boolean =
        RecompNativeBridge.loaded && targetBooted && RecompNativeBridge.nativeIsPrimaryMenuBarHidden()

    override fun triggerExitFullscreen(host: RecompTargetHostAdapter.HostContext) {
        if (!RecompNativeBridge.loaded || !host.isTargetBooted) return
        // VK_F11 toggles SAI2's native Window -> FullScreen mode (0 -> 1 -> 2 -> 0),
        // letting touch-only tablets escape mode 2 where SFL's menu bar is hidden.
        RecompNativeBridge.nativeOnKeyEvent(Win32VirtualKey.F11, true)
        RecompNativeBridge.nativeOnKeyEvent(Win32VirtualKey.F11, false)
        host.requestPresentFrame()
    }

    override fun attachStylusDialogSection(
        host: RecompTargetHostAdapter.HostContext,
        content: LinearLayout,
    ): () -> Boolean = Sai2StylusSlotOverrideUi.attachToDialog(host, content)

    override fun isTargetDialogBusy(): Boolean = certificateManager.isDialogActive

    override fun handleActivityResult(
        activity: Activity,
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ): Boolean = certificateManager.handleActivityResult(activity, requestCode, resultCode, data)

    override fun onDestroy() {
        fullscreenHintToast?.cancel()
        fullscreenHintToast = null
        certificateManager.clearPending()
        bootButton = null
        certificateButton = null
    }

    private fun onBootButtonClicked(host: RecompTargetHostAdapter.HostContext) {
        if (!RecompNativeBridge.loaded || !host.isMachineIdentityReady) return
        if (getGuestLifecycleState() == 0) {
            host.triggerTargetBoot()
        } else {
            host.relaunchInFreshProcess("Restarting SAI2...")
        }
    }

    private fun updateBootButton(host: RecompTargetHostAdapter.HostContext) {
        val button = bootButton ?: return
        if (!RecompNativeBridge.loaded || !host.isMachineIdentityReady) {
            button.text = host.hudContext.getString(R.string.recomp_hud_boot_sai2)
            button.isEnabled = false
            return
        }
        val state = getGuestLifecycleState()
        // 0 = loaded/not started, 1 = running, 2 = clean user exit
        // (native SFL red close button or File -> Exit), 3 = failed/abnormal.
        val restart = state == 1 || state == 3
        button.text = host.hudContext.getString(
            if (restart) R.string.recomp_hud_restart_sai2 else R.string.recomp_hud_boot_sai2,
        )
        button.isEnabled = true
    }

    private fun updateCertificateButtonLabel(host: RecompTargetHostAdapter.HostContext) {
        val button = certificateButton ?: return
        val hasCert = certificateManager.hasInstalledCertificate(host.targetInstallDir)
        button.text = host.hudContext.getString(
            if (hasCert) R.string.recomp_hud_replace_cert else R.string.recomp_hud_add_cert,
        )
    }

    private fun launchCertificateImport(host: RecompTargetHostAdapter.HostContext) {
        val dir = host.targetInstallDir
        val replacing = certificateManager.hasInstalledCertificate(dir)
        certificateManager.launchImportDialog(
            activity = host.activity,
            safBridge = host.safDialogBridge,
            targetDir = dir,
        ) { certFile, error ->
            val message = if (certFile != null) {
                updateCertificateButtonLabel(host)
                host.syncNativeHostMenu()
                host.hudContext.getString(
                    if (replacing) R.string.recomp_toast_cert_replaced else R.string.recomp_toast_cert_added,
                    certFile.name,
                )
            } else {
                val reason = when (error) {
                    Sai2CertificateManager.CERT_ERROR_CANCELLED -> R.string.recomp_cert_err_cancelled
                    Sai2CertificateManager.CERT_ERROR_INVALID_FILE -> R.string.recomp_cert_err_invalid
                    Sai2CertificateManager.CERT_ERROR_UNREADABLE -> R.string.recomp_cert_err_read
                    Sai2CertificateManager.CERT_ERROR_TOO_LARGE -> R.string.recomp_cert_err_too_large
                    Sai2CertificateManager.CERT_ERROR_EMPTY -> R.string.recomp_cert_err_empty
                    else -> R.string.recomp_cert_err_storage
                }
                host.hudContext.getString(
                    if (replacing) R.string.recomp_toast_cert_replace_failed else R.string.recomp_toast_cert_failed,
                    host.hudContext.getString(reason),
                )
            }
            Toast.makeText(host.activity, message, Toast.LENGTH_LONG).show()
        }
    }

    private fun showFullscreenMode2ExitHintToast(host: RecompTargetHostAdapter.HostContext) {
        val activity = host.activity
        if (activity.isFinishing || activity.isDestroyed || host.isLifecycleStopping) return
        fullscreenHintToast?.cancel()
        val toast = Toast.makeText(
            activity,
            host.hudContext.getString(R.string.recomp_toast_fullscreen_mode2_hint),
            Toast.LENGTH_LONG,
        )
        fullscreenHintToast = toast
        toast.show()
    }
}
