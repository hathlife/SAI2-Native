package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.provider.OpenableColumns
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.Locale

/**
 * Android SAF Open bridge for staging a user-selected document into the Guest filesystem.
 *
 * There is intentionally no Save/CreateDocument path here. The old NTV1 demo
 * writer flushed a raw BGRA snapshot to the chosen URI and could replace a real
 * `.sai2` project. Real SAI owns its own document serialization and save UI.
 *
 * Uses platform `Activity.startActivityForResult` in P0 (`android.useAndroidX=false`);
 * migrates to `ActivityResultContracts.StartActivityForResult` when AndroidX is enabled in WP2.5.
 */
class SafDialogBridge(private val activity: Activity) {

    companion object {
        const val REQ_OPEN_DOCUMENT = 0x5A11
        const val REQ_IMPORT_CERTIFICATE = 0x5A13
        private const val MAX_CERTIFICATE_BYTES = 1024 * 1024
        const val CERT_ERROR_CANCELLED = 0
        const val CERT_ERROR_INVALID_FILE = 1
        const val CERT_ERROR_UNREADABLE = 2
        const val CERT_ERROR_TOO_LARGE = 3
        const val CERT_ERROR_EMPTY = 4
        const val CERT_ERROR_STORAGE = 5
    }

    private var pendingCallback: ((String?) -> Unit)? = null
    private var pendingCertificateCallback: ((File?, Int?) -> Unit)? = null
    private var pendingCertificateDir: File? = null

    fun launchOpenDialog(onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            if (pendingCallback != null || pendingCertificateCallback != null) {
                onResult(null)
                return@runOnUiThread
            }
            pendingCallback = onResult
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*" // Prevents .sai2 from being greyed out
            }
            @Suppress("DEPRECATION")
            try {
                activity.startActivityForResult(intent, REQ_OPEN_DOCUMENT)
            } catch (_: Exception) {
                pendingCallback = null
                onResult(null)
            }
        }
    }

    /**
     * Pick a SYSTEMAX `.slc` certificate through SAF and copy its bytes into
     * SAI's private program directory (the Guest's C:\Program Files\PaintTool
     * SAI Ver.2), where librecomp_sai2.so scans `*.slc` during acquisition.
     * The certificate is loaded by SAI on its next boot; this never enables or
     * edits any licence state itself.
     */
    fun launchCertificateImportDialog(
        targetDir: File,
        onResult: (certificateFile: File?, error: Int?) -> Unit,
    ) {
        activity.runOnUiThread {
            if (pendingCallback != null || pendingCertificateCallback != null) {
                onResult(null, CERT_ERROR_STORAGE)
                return@runOnUiThread
            }
            pendingCertificateCallback = onResult
            pendingCertificateDir = targetDir
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                // Providers rarely map .slc to a registered MIME type.
                type = "*/*"
            }
            @Suppress("DEPRECATION")
            try {
                activity.startActivityForResult(intent, REQ_IMPORT_CERTIFICATE)
            } catch (_: Exception) {
                pendingCertificateCallback = null
                pendingCertificateDir = null
                onResult(null, CERT_ERROR_STORAGE)
            }
        }
    }

    fun handleActivityResult(requestCode: Int, resultCode: Int, data: Intent?): Boolean {
        if (requestCode == REQ_IMPORT_CERTIFICATE) {
            handleCertificateResult(resultCode, data)
            return true
        }
        if (requestCode != REQ_OPEN_DOCUMENT) return false
        val uri = if (resultCode == Activity.RESULT_OK) data?.data else null
        if (uri == null) {
            finish(null)
            return true
        }

        val name = queryDisplayName(uri) ?: "untitled"
        val shadowPath = stageUriToShadowFile(uri, name)
        finish(shadowPath)
        return true
    }

    private fun handleCertificateResult(resultCode: Int, data: Intent?) {
        val callback = pendingCertificateCallback
        val targetDir = pendingCertificateDir
        pendingCertificateCallback = null
        pendingCertificateDir = null
        if (resultCode != Activity.RESULT_OK || data?.data == null) {
            callback?.invoke(null, CERT_ERROR_CANCELLED)
            return
        }
        if (targetDir == null) {
            callback?.invoke(null, CERT_ERROR_STORAGE)
            return
        }
        val uri = data.data!!
        val displayName = queryDisplayName(uri) ?: uri.lastPathSegment?.substringAfterLast('/').orEmpty()
        val baseName = displayName.substringBeforeLast('.', missingDelimiterValue = "")
        val safeName = displayName.substringAfterLast('/').substringAfterLast('\\')
        if (safeName != displayName || baseName.isBlank() || safeName.length > 255 ||
            !displayName.endsWith(".slc", ignoreCase = true) ||
            displayName.any { it.code < 0x20 || it in "/\\" }
        ) {
            callback?.invoke(null, CERT_ERROR_INVALID_FILE)
            return
        }
        val fileName = baseName + ".slc"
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
            callback?.invoke(null, if (e.message == "too large") CERT_ERROR_TOO_LARGE else CERT_ERROR_UNREADABLE)
            return
        }
        if (bytes.isEmpty()) {
            callback?.invoke(null, CERT_ERROR_EMPTY)
            return
        }
        val temp = File(targetDir, ".sai2-cert-import.tmp")
        try {
            if (!targetDir.isDirectory && !targetDir.mkdirs()) throw IllegalStateException("mkdir failed")
            temp.outputStream().use { it.write(bytes) }
            val target = File(targetDir, fileName)
            if (!temp.renameTo(target)) {
                if (target.exists() && !target.delete()) throw IllegalStateException("replace failed")
                if (!temp.renameTo(target)) throw IllegalStateException("write failed")
            }
            // SAI scans %s\*.slc. Keep exactly the certificate the user just
            // selected so an older file with another name cannot shadow it.
            targetDir.listFiles()?.forEach { old ->
                if (old.isFile && old != target && old.name.lowercase(Locale.ROOT).endsWith(".slc")) old.delete()
            }
            callback?.invoke(target, null)
        } catch (e: Exception) {
            temp.delete()
            callback?.invoke(null, CERT_ERROR_STORAGE)
        }
    }

    private fun queryDisplayName(uri: Uri): String? =
        activity.contentResolver.query(
            uri,
            arrayOf(OpenableColumns.DISPLAY_NAME),
            null,
            null,
            null,
        )?.use { cursor ->
            if (cursor.moveToFirst()) cursor.getString(0) else null
        }

    private fun finish(shadowWinPath: String?) {
        val cb = pendingCallback
        pendingCallback = null
        cb?.invoke(shadowWinPath)
    }

    // End-to-end SAF staging backed by runtime/src/dialog/saf_lease_table.cpp via RecompNativeBridge
    private fun stageUriToShadowFile(uri: Uri, displayName: String): String? {
        if (!RecompNativeBridge.loaded) return null
        val bytes = try {
            activity.contentResolver.openInputStream(uri)?.use { it.readBytes() } ?: ByteArray(0)
        } catch (_: Exception) {
            return null
        }
        val winPath = RecompNativeBridge.nativeLoadCanvasFromSafBytes(uri.toString(), displayName, bytes)
        return winPath.ifEmpty { null }
    }

}
