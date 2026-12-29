package com.recomp.host.sai2

import android.content.Context

/**
 * POC ownership for the in-memory SAI alternate-tool-slot override.
 *
 * SAI's own settings2.ssd is never edited by this app. The preference keeps
 * the original curbid/prvbid values so the override can be reversed on a
 * later launch even if SAI itself persisted the overridden slots on exit.
 */
object StylusSlotOverrideSettings {
    data class State(
        val enabled: Boolean = false,
        val backup: IntArray? = null,
    )

    private const val PREFS = "stylus_slot_override"
    private const val KEY_ENABLED = "enabled"
    private const val KEY_BACKUP = "backup"

    fun load(context: Context): State {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val raw = prefs.getString(KEY_BACKUP, null)
        val values = raw?.split(',')?.mapNotNull { it.toIntOrNull() }
        val backup = if (values != null && values.size == 6) values.toIntArray() else null
        return State(enabled = prefs.getBoolean(KEY_ENABLED, false), backup = backup)
    }

    fun save(context: Context, state: State): Boolean {
        val editor = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean(KEY_ENABLED, state.enabled)
        val backup = state.backup
        if (backup != null && backup.size == 6) {
            editor.putString(KEY_BACKUP, backup.joinToString(","))
        } else {
            editor.remove(KEY_BACKUP)
        }
        return editor.commit()
    }
}
