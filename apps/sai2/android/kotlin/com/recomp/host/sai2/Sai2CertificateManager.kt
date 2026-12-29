package com.recomp.host.sai2

import android.app.Activity
import android.content.Intent
import com.recomp.host.SafDialogBridge
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.Locale

/**
 * SAI2-specific SYSTEMAX `.slc` certificate manager.
 *
 * Picks a `.slc` certificate through Android SAF and atomically installs or
 * replaces it in SAI2's private program directory (Guest
 * `C:\Program Files\PaintTool SAI Ver.2`), backing up any existing certificate
 * as `<name>.slc.bak` outside SAI2's `*.slc` scan. Never mutates or synthesizes
 * licence state itself.
 */
class Sai2CertificateManager {

    companion object {
        const val REQ_IMPORT_CERTIFICATE = 0x5A13
        private const val MAX_CERTIFICATE_BYTES = 1024 * 1024

        const val CERT_ERROR_CANCELLED = 0
        const val CERT_ERROR_INVALID_FILE = 1
        const val CERT_ERROR_UNREADABLE = 2
        const val CERT_ERROR_TOO_LARGE = 3
        const val CERT_ERROR_EMPTY = 4
        const val CERT_ERROR_STORAGE = 5
    }

    private var pendingCallback: ((File?, Int?) -> Unit)? = null
    private var pendingTargetDir: File? = null
    private var pendingSafBridge: SafDialogBridge? = null

    val isDialogActive: Boolean
        get() = pendingCallback != null

    fun hasInstalledCertificate(installDir: File): Boolean =
        installDir.listFiles()?.any {
            it.isFile && it.name.endsWith(".slc", ignoreCase = true)
        } == true

    fun launchImportDialog(
        activity: Activity,
        safBridge: SafDialogBridge,
        targetDir: File,
        onResult: (certificateFile: File?, error: Int?) -> Unit,
    ) {
        activity.runOnUiThread {
            if (pendingCallback != null || safBridge.isDialogActive) {
                onResult(null, CERT_ERROR_STORAGE)
                return@runOnUiThread
            }
            pendingCallback = onResult
            pendingTargetDir = targetDir
            pendingSafBridge = safBridge
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                // Providers rarely map .slc to a registered MIME type.
                type = "*/*"
            }
            @Suppress("DEPRECATION")
            try {
                activity.startActivityForResult(intent, REQ_IMPORT_CERTIFICATE)
            } catch (_: Exception) {
                pendingCallback = null
                pendingTargetDir = null
                pendingSafBridge = null
                onResult(null, CERT_ERROR_STORAGE)
            }
        }
    }

    fun handleActivityResult(
        activity: Activity,
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ): Boolean {
        if (requestCode != REQ_IMPORT_CERTIFICATE) return false
        val callback = pendingCallback
        val targetDir = pendingTargetDir
        val safBridge = pendingSafBridge
        pendingCallback = null
        pendingTargetDir = null
        pendingSafBridge = null

        if (resultCode != Activity.RESULT_OK || data?.data == null) {
            callback?.invoke(null, CERT_ERROR_CANCELLED)
            return true
        }
        if (targetDir == null) {
            callback?.invoke(null, CERT_ERROR_STORAGE)
            return true
        }

        val uri = data.data!!
        val displayName = safBridge?.queryDisplayName(uri)
            ?: uri.lastPathSegment?.substringAfterLast('/').orEmpty()
        val baseName = displayName.substringBeforeLast('.', missingDelimiterValue = "")
        val safeName = displayName.substringAfterLast('/').substringAfterLast('\\')
        if (safeName != displayName || baseName.isBlank() || safeName.length > 255 ||
            !displayName.endsWith(".slc", ignoreCase = true) ||
            displayName.any { it.code < 0x20 || it in "/\\" }
        ) {
            callback?.invoke(null, CERT_ERROR_INVALID_FILE)
            return true
        }

        val fileName = "$baseName.slc"
        val bytes = try {
            val input = activity.contentResolver.openInputStream(uri)
                ?: throw IllegalStateException("open failed")
            input.use { stream ->
                val out = ByteArrayOutputStream()
                val buffer = ByteArray(8192)
                while (true) {
                    val n = stream.read(buffer)
                    if (n < 0) break
                    if (out.size() + n > MAX_CERTIFICATE_BYTES) throw IllegalStateException("too large")
                    out.write(buffer, 0, n)
                }
                out.toByteArray()
            }
        } catch (e: Exception) {
            callback?.invoke(
                null,
                if (e.message == "too large") CERT_ERROR_TOO_LARGE else CERT_ERROR_UNREADABLE,
            )
            return true
        }

        if (bytes.isEmpty()) {
            callback?.invoke(null, CERT_ERROR_EMPTY)
            return true
        }

        val temp = File(targetDir, ".sai2-cert-import.tmp")
        var destination: File? = null
        var replacementDone = false
        var primaryBackup: File? = null
        val installed: File
        try {
            if (!targetDir.isDirectory && !targetDir.mkdirs()) throw IllegalStateException("mkdir failed")
            FileOutputStream(temp).use { out ->
                out.write(bytes)
                out.fd.sync()
            }
            val existing = targetDir.listFiles()
                ?.filter { it.isFile && it.name.lowercase(Locale.ROOT).endsWith(".slc") }
                ?.sortedBy { it.name.lowercase(Locale.ROOT) }
                .orEmpty()
            // Keep one stable slot for an installed certificate. The SAF URI
            // remains read-only: new bytes replace the app-private original.
            val target = existing.firstOrNull() ?: File(targetDir, fileName)
            destination = target
            for (old in existing) {
                val backup = File(targetDir, old.name + ".bak")
                Files.copy(old.toPath(), backup.toPath(), StandardCopyOption.REPLACE_EXISTING)
                if (old == target) primaryBackup = backup
            }
            try {
                Files.move(
                    temp.toPath(),
                    target.toPath(),
                    StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(temp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
            replacementDone = true
            // A second legacy certificate with another name must not shadow
            // the replacement. Backups use .bak and are outside *.slc scans.
            for (old in existing) {
                if (old != target) runCatching { Files.deleteIfExists(old.toPath()) }
            }
            installed = target
        } catch (_: Exception) {
            if (replacementDone && destination != null) {
                val oldBackup = primaryBackup
                runCatching {
                    if (oldBackup != null && oldBackup.isFile) {
                        Files.move(
                            oldBackup.toPath(),
                            destination.toPath(),
                            StandardCopyOption.REPLACE_EXISTING,
                        )
                    } else {
                        Files.deleteIfExists(destination.toPath())
                    }
                }
            }
            temp.delete()
            callback?.invoke(null, CERT_ERROR_STORAGE)
            return true
        }

        callback?.invoke(installed, null)
        return true
    }

    fun clearPending() {
        pendingCallback = null
        pendingTargetDir = null
        pendingSafBridge = null
    }
}
