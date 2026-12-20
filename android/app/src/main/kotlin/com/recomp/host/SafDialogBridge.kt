package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns

/**
 * Android SAF Open/Save bridge backing Win32 comdlg32 & minimal COM IFileDialog (WP2.6).
 *
 * Key desktop-file safeguards:
 *  1. Open dialog uses wildcard MIME (all types) so `.sai2` / `.sai` files are never greyed out by DocumentsUI.
 *  2. Save dialog uses unregistered `type = "application/x-unknown"` + `EXTRA_TITLE` to stop
 *     DocumentsUI from appending `.bin`, with a `DocumentsContract.renameDocument` fallback for
 *     OEM ROMs that still force `.bin`.
 *
 * Uses platform `Activity.startActivityForResult` in P0 (`android.useAndroidX=false`);
 * migrates to `ActivityResultContracts.StartActivityForResult` when AndroidX is enabled in WP2.5.
 */
class SafDialogBridge(private val activity: Activity) {

    companion object {
        const val REQ_OPEN_DOCUMENT = 0x5A11
        const val REQ_CREATE_DOCUMENT = 0x5A12
    }

    private var pendingCallback: ((String?) -> Unit)? = null
    private var pendingExpectedExt: String? = null

    fun launchOpenDialog(expectedExt: String?, onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            pendingCallback = onResult
            pendingExpectedExt = expectedExt
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*" // Prevents .sai2 from being greyed out
            }
            @Suppress("DEPRECATION")
            activity.startActivityForResult(intent, REQ_OPEN_DOCUMENT)
        }
    }

    fun launchSaveDialog(defaultName: String, expectedExt: String?, onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            pendingCallback = onResult
            pendingExpectedExt = expectedExt
            val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                // Unregistered MIME bypasses DocumentsUI's automatic .bin suffix rewriting
                type = "application/x-unknown"
                putExtra(Intent.EXTRA_TITLE, defaultName)
            }
            @Suppress("DEPRECATION")
            activity.startActivityForResult(intent, REQ_CREATE_DOCUMENT)
        }
    }

    fun handleActivityResult(requestCode: Int, resultCode: Int, data: Intent?): Boolean {
        if (requestCode != REQ_OPEN_DOCUMENT && requestCode != REQ_CREATE_DOCUMENT) {
            return false
        }
        var uri = if (resultCode == Activity.RESULT_OK) data?.data else null
        if (uri == null) {
            finish(null)
            return true
        }

        if (requestCode == REQ_OPEN_DOCUMENT) {
            val name = queryDisplayName(uri) ?: "untitled"
            val shadowPath = stageUriToShadowFile(uri, name)
            finish(shadowPath)
            return true
        }

        val expExt = pendingExpectedExt
        var displayName = queryDisplayName(uri) ?: "untitled${expExt.orEmpty()}"
        val sanitized = sanitizeSaveDisplayName(displayName, expExt)
        if (sanitized != displayName) {
            try {
                DocumentsContract.renameDocument(activity.contentResolver, uri, sanitized)?.let {
                    uri = it
                    displayName = sanitized
                }
            } catch (_: Exception) {
                // Keep original URI if the document provider rejects rename
            }
        }
        val shadowPath = registerEmptySaveShadow(uri, displayName)
        finish(shadowPath)
        return true
    }

    fun sanitizeSaveDisplayName(rawName: String, expectedExt: String?): String {
        val ext = expectedExt?.let { if (it.startsWith(".")) it else ".$it" }.orEmpty()
        if (ext.isNotEmpty() && rawName.endsWith("$ext.bin", ignoreCase = true)) {
            return rawName.removeSuffix(".bin")
        }
        if (ext.isEmpty() && rawName.endsWith(".sai2.bin", ignoreCase = true)) {
            return rawName.removeSuffix(".bin")
        }
        return rawName
    }

    fun flushShadowFileToUri(uriString: String, shadowHostPath: String): Boolean {
        return try {
            val uri = Uri.parse(uriString)
            val src = java.io.File(shadowHostPath)
            if (!src.isFile) return false
            activity.contentResolver.openOutputStream(uri, "wt")?.use { out ->
                src.inputStream().use { inp -> inp.copyTo(out) }
                out.flush()
            } ?: return false
            true
        } catch (_: Exception) {
            false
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

    private fun registerEmptySaveShadow(uri: Uri, displayName: String): String? {
        if (!RecompNativeBridge.loaded) return null
        val shadowHostPath = RecompNativeBridge.nativeSaveCanvasToSafLease(uri.toString(), displayName)
        if (shadowHostPath.isEmpty()) return null
        val flushed = flushShadowFileToUri(uri.toString(), shadowHostPath)
        return if (flushed) displayName else null
    }
}
