package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.util.Log
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.Locale

/**
 * Android SAF Open/Save bridge for staging user-selected documents into the Guest filesystem.
 *
 * Custom/unregistered extensions (e.g. `.sai2`, `.psd`, `.clip`) follow the GrazySAI `e221359`
 * strategy:
 *  - Send an unregistered `application/x-<ext>` MIME type instead of `application/octet-stream`
 *    so DocumentsProvider keeps the extension from `EXTRA_TITLE` rather than appending `.bin`.
 *  - After picking the URI, check `FLAG_SUPPORTS_RENAME` and attempt
 *    `DocumentsContract.renameDocument` if the provider still altered the display name.
 *
 * Uses platform `Activity.startActivityForResult` in P0 (`android.useAndroidX=false`);
 * migrates to `ActivityResultContracts.StartActivityForResult` when AndroidX is enabled in WP2.5.
 */
class SafDialogBridge(private val activity: Activity) {

    companion object {
        private const val TAG = "SAI2-SAF"
        const val REQ_OPEN_DOCUMENT = 0x5A11
        const val REQ_SAVE_DOCUMENT = 0x5A12
        const val REQ_IMPORT_CERTIFICATE = 0x5A13
        private const val MAX_CERTIFICATE_BYTES = 1024 * 1024
        const val CERT_ERROR_CANCELLED = 0
        const val CERT_ERROR_INVALID_FILE = 1
        const val CERT_ERROR_UNREADABLE = 2
        const val CERT_ERROR_TOO_LARGE = 3
        const val CERT_ERROR_EMPTY = 4
        const val CERT_ERROR_STORAGE = 5

        /**
         * Map a normalized extension (with or without leading dot) to a SAF MIME type.
         * Unregistered `application/x-<ext>` avoids OEM DocumentsProvider `.bin` tampering
         * that occurs with `application/octet-stream` (see GrazySAI commit `e221359`).
         */
        fun mimeForExtension(rawExt: String): String {
            val ext = rawExt.trim().trimStart('.').lowercase(Locale.ROOT)
            return when (ext) {
                "png" -> "image/png"
                "jpg", "jpeg" -> "image/jpeg"
                "bmp" -> "image/bmp"
                "tif", "tiff" -> "image/tiff"
                "gif" -> "image/gif"
                "webp" -> "image/webp"
                "ora" -> "image/openraster"
                "zip" -> "application/zip"
                "sai2" -> "application/x-sai2"
                "sai" -> "application/x-sai"
                "clip" -> "application/x-clip"
                "psd" -> "application/x-psd"
                "psb" -> "application/x-psb"
                "tga" -> "application/x-tga"
                "" -> "application/octet-stream"
                else -> "application/x-$ext"
            }
        }
    }

    private var pendingCallback: ((String?) -> Unit)? = null
    private var pendingSaveWantedName: String? = null
    private var pendingSaveExt: String = ""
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
                addFlags(
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or
                        Intent.FLAG_GRANT_WRITE_URI_PERMISSION or
                        Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION,
                )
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

    fun launchSaveDialog(defaultName: String, defaultExt: String, onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            if (pendingCallback != null || pendingCertificateCallback != null) {
                onResult(null)
                return@runOnUiThread
            }
            val baseName = defaultName
                .substringAfterLast('/')
                .substringAfterLast('\\')
                .trim()
                .ifEmpty { "untitled" }
            val extFromParam = defaultExt.trim().trimStart('.').lowercase(Locale.ROOT)
            val dotIndex = baseName.lastIndexOf('.')
            val extFromName = if (dotIndex > 0) baseName.substring(dotIndex + 1).trim().lowercase(Locale.ROOT) else ""
            val normalizedExt = if (extFromParam.isNotEmpty()) ".$extFromParam"
            else if (extFromName.isNotEmpty()) ".$extFromName"
            else ""
            val wantedName = when {
                normalizedExt.isEmpty() -> baseName
                baseName.lowercase(Locale.ROOT).endsWith(normalizedExt) -> baseName
                extFromParam.isNotEmpty() && dotIndex > 0 -> baseName.substring(0, dotIndex) + normalizedExt
                else -> baseName + normalizedExt
            }

            pendingCallback = onResult
            pendingSaveWantedName = wantedName
            pendingSaveExt = normalizedExt

            val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = mimeForExtension(normalizedExt)
                putExtra(Intent.EXTRA_TITLE, wantedName)
            }
            @Suppress("DEPRECATION")
            try {
                activity.startActivityForResult(intent, REQ_SAVE_DOCUMENT)
            } catch (_: Exception) {
                pendingCallback = null
                pendingSaveWantedName = null
                pendingSaveExt = ""
                onResult(null)
            }
        }
    }

    /**
     * Pick a SYSTEMAX `.slc` certificate through SAF and copy its bytes into
     * SAI's private program directory (the Guest's C:\Program Files\PaintTool
     * SAI Ver.2), where librecomp_sai2.so scans `*.slc` during acquisition.
     * With no installed certificate the selected filename is used. When a
     * certificate already exists, its original path is kept and the old bytes
     * are backed up as `<name>.slc.bak` (outside the `*.slc` scan) before an
     * atomic replacement. The certificate is loaded by SAI on its next boot;
     * this never enables or edits any licence state itself.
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
            handleCertificateResult(requestCode, data, resultCode)
            return true
        }
        if (requestCode == REQ_SAVE_DOCUMENT) {
            handleSaveResult(resultCode, data)
            return true
        }
        if (requestCode != REQ_OPEN_DOCUMENT) return false
        val uri = if (resultCode == Activity.RESULT_OK) data?.data else null
        if (uri == null) {
            finish(null)
            return true
        }

        val name = queryDisplayName(uri) ?: "untitled"
        takePersistableReadWrite(uri, data?.flags ?: 0)
        val shadowPath = stageUriToShadowFile(uri, name)
        finish(shadowPath)
        return true
    }

    private fun takePersistableReadWrite(uri: Uri, intentFlags: Int) {
        val takeFlags = intentFlags and
            (Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
        if (takeFlags == 0) return
        try {
            activity.contentResolver.takePersistableUriPermission(uri, takeFlags)
        } catch (e: SecurityException) {
            Log.w(TAG, "SAF takePersistableUriPermission failed for $uri (flags=0x${takeFlags.toString(16)})", e)
        }
    }

    private fun handleSaveResult(resultCode: Int, data: Intent?) {
        val wanted = pendingSaveWantedName
        val expectedExt = pendingSaveExt
        pendingSaveWantedName = null
        pendingSaveExt = ""
        var uri = if (resultCode == Activity.RESULT_OK) data?.data else null
        if (uri == null) {
            finish(null)
            return
        }
        takePersistableReadWrite(uri, data?.flags ?: 0)
        // Preserve custom extensions when a DocumentsProvider alters the requested name
        // (matching GrazySAI commit e221359).
        if (!wanted.isNullOrEmpty()) {
            val actual = queryDisplayName(uri)
            if (actual != wanted) {
                if (!canRename(uri)) {
                    Log.w(TAG, "SAF provider does not support rename: $actual (wanted $wanted)")
                } else {
                    try {
                        val renamed = DocumentsContract.renameDocument(activity.contentResolver, uri, wanted)
                        if (renamed != null) {
                            uri = renamed
                            val after = queryDisplayName(uri)
                            if (after != wanted) {
                                Log.w(TAG, "SAF rename left name $after, wanted $wanted")
                            }
                        } else {
                            Log.w(TAG, "SAF rename returned null for $actual")
                        }
                    } catch (e: Exception) {
                        Log.w(TAG, "SAF rename failed for $actual", e)
                    }
                }
            }
        }
        val finalName = queryDisplayName(uri) ?: wanted ?: "untitled$expectedExt"
        val winPath = if (RecompNativeBridge.loaded) {
            RecompNativeBridge.nativeRegisterSaveSafLease(uri.toString(), finalName, expectedExt)
                .ifEmpty { null }
        } else {
            null
        }
        finish(winPath)
    }

    /** Check FLAG_SUPPORTS_RENAME; if flags are unavailable, fall back to trying rename. */
    private fun canRename(uri: Uri): Boolean {
        try {
            activity.contentResolver.query(
                uri,
                arrayOf(DocumentsContract.Document.COLUMN_FLAGS),
                null,
                null,
                null,
            )?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val idx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_FLAGS)
                    if (idx >= 0) {
                        return (cursor.getInt(idx) and DocumentsContract.Document.FLAG_SUPPORTS_RENAME) != 0
                    }
                }
            }
        } catch (_: RuntimeException) {
        }
        return true
    }

    fun writeBytesToUri(uriString: String, bytes: ByteArray): Boolean {
        return try {
            val uri = Uri.parse(uriString)
            val out = activity.contentResolver.openOutputStream(uri, "wt")
                ?: activity.contentResolver.openOutputStream(uri, "w")
                ?: return false
            out.use { stream ->
                stream.write(bytes)
                stream.flush()
            }
            true
        } catch (e: Exception) {
            Log.w(TAG, "SAF writeBytesToUri failed for $uriString", e)
            false
        }
    }

    private fun handleCertificateResult(requestCode: Int, data: Intent?, resultCode: Int) {
        @Suppress("UNUSED_VARIABLE")
        val unused = requestCode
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
        var destination: File? = null
        var replacementDone = false
        var primaryBackup: File? = null
        var installed: File? = null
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
        } catch (e: Exception) {
            if (replacementDone && destination != null) {
                val oldBackup = primaryBackup
                runCatching {
                    if (oldBackup != null && oldBackup.isFile) {
                        Files.move(
                            oldBackup.toPath(),
                            destination!!.toPath(),
                            StandardCopyOption.REPLACE_EXISTING,
                        )
                    } else {
                        Files.deleteIfExists(destination!!.toPath())
                    }
                }
            }
            temp.delete()
            callback?.invoke(null, CERT_ERROR_STORAGE)
            return
        }
        callback?.invoke(installed, null)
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
