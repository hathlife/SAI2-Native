package com.recomp.host

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.provider.OpenableColumns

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
    }

    private var pendingCallback: ((String?) -> Unit)? = null

    fun launchOpenDialog(onResult: (String?) -> Unit) {
        activity.runOnUiThread {
            pendingCallback = onResult
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*" // Prevents .sai2 from being greyed out
            }
            @Suppress("DEPRECATION")
            activity.startActivityForResult(intent, REQ_OPEN_DOCUMENT)
        }
    }

    fun handleActivityResult(requestCode: Int, resultCode: Int, data: Intent?): Boolean {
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
