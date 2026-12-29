package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.util.Log
import java.util.Locale

/**
 * Android SAF Open/Save bridge for staging user-selected documents into the Guest filesystem.
 *
 * Custom/unregistered extensions (e.g. `.psd`, `.clip`, `.ora`) preserve their requested suffix:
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
        private const val TAG = "Recomp-SAF"
        const val REQ_OPEN_DOCUMENT = 0x5A11
        const val REQ_SAVE_DOCUMENT = 0x5A12

        /**
         * Map a normalized extension (with or without leading dot) to a SAF MIME type.
         * Unregistered `application/x-<ext>` avoids OEM DocumentsProvider `.bin` tampering
         * that occurs with `application/octet-stream`.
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
                "" -> "application/octet-stream"
                else -> "application/x-$ext"
            }
        }
    }

    private var pendingCallback: ((String?) -> Unit)? = null
    private var pendingSaveWantedName: String? = null
    private var pendingSaveExt: String = ""

    /** True while an Open or Save SAF picker is awaiting its result. */
    val isDialogActive: Boolean
        get() = pendingCallback != null

    /** Optional guard for target-owned pickers to avoid concurrent SAF dialogs. */
    var externalDialogBusyCheck: (() -> Boolean)? = null

    fun launchOpenDialog(onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            if (pendingCallback != null || externalDialogBusyCheck?.invoke() == true) {
                onResult(null)
                return@runOnUiThread
            }
            pendingCallback = onResult
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*" // Prevents unregistered desktop extensions from being greyed out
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
            if (pendingCallback != null || externalDialogBusyCheck?.invoke() == true) {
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

    fun handleActivityResult(requestCode: Int, resultCode: Int, data: Intent?): Boolean {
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
        // Preserve custom extensions when a DocumentsProvider alters the requested name.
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

    fun queryDisplayName(uri: Uri): String? =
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
