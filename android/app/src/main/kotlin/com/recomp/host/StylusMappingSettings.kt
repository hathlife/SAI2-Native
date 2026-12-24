package com.recomp.host

import android.content.Context

/**
 * User-selected interpretation of physical stylus controls.
 *
 * Values are the wire/JNI protocol shared with runtime/include/stylus_mapping.hpp.
 * The defaults preserve the device-reported WinTab / Windows Ink behavior.
 */
object StylusMappingSettings {
    const val ACTION_PASS_THROUGH = 0
    const val ACTION_DISABLED = 1
    const val ACTION_ERASER = 2
    const val ACTION_RIGHT_CLICK = 3
    const val ACTION_MIDDLE_CLICK = 4
    const val ACTION_KEYBOARD_SHORTCUT = 5

    const val MODIFIER_CTRL = 0x01
    const val MODIFIER_ALT = 0x02
    const val MODIFIER_SHIFT = 0x04
    const val MODIFIER_WIN = 0x08

    fun encodeChord(vk: Int, modifiers: Int): Int {
        return (modifiers shl 8) or (vk and 0xFF)
    }

    data class Config(
        val primary: Int = ACTION_PASS_THROUGH,
        val secondary: Int = ACTION_PASS_THROUGH,
        val eraserTip: Int = ACTION_PASS_THROUGH,
        val primaryChord: Int = 0,
        val secondaryChord: Int = 0,
    )

    private const val PREFS = "stylus_mapping"
    private const val KEY_PRIMARY = "primary"
    private const val KEY_SECONDARY = "secondary"
    private const val KEY_ERASER_TIP = "eraser_tip"
    private const val KEY_PRIMARY_CHORD = "primary_chord"
    private const val KEY_SECONDARY_CHORD = "secondary_chord"
    private const val LAST_ACTION = ACTION_MIDDLE_CLICK

    private fun sanitizeAction(value: Int, allowKeyboard: Boolean): Int =
        value.coerceIn(ACTION_PASS_THROUGH, if (allowKeyboard) ACTION_KEYBOARD_SHORTCUT else LAST_ACTION)

    private fun sanitizeChord(value: Int): Int = value and 0xFFFF

    fun load(context: Context): Config {
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val primaryChord = sanitizeChord(prefs.getInt(KEY_PRIMARY_CHORD, 0))
        val secondaryChord = sanitizeChord(prefs.getInt(KEY_SECONDARY_CHORD, 0))
        val primary = sanitizeAction(prefs.getInt(KEY_PRIMARY, ACTION_PASS_THROUGH), true)
        val secondary = sanitizeAction(prefs.getInt(KEY_SECONDARY, ACTION_PASS_THROUGH), true)
        return Config(
            primary = if (primary == ACTION_KEYBOARD_SHORTCUT && primaryChord == 0)
                ACTION_PASS_THROUGH else primary,
            secondary = if (secondary == ACTION_KEYBOARD_SHORTCUT && secondaryChord == 0)
                ACTION_PASS_THROUGH else secondary,
            eraserTip = sanitizeAction(prefs.getInt(KEY_ERASER_TIP, ACTION_PASS_THROUGH), false),
            primaryChord = primaryChord,
            secondaryChord = secondaryChord,
        )
    }

    fun save(context: Context, config: Config): Boolean {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putInt(KEY_PRIMARY, sanitizeAction(config.primary, true))
            .putInt(KEY_SECONDARY, sanitizeAction(config.secondary, true))
            .putInt(KEY_ERASER_TIP, sanitizeAction(config.eraserTip, false))
            .putInt(KEY_PRIMARY_CHORD, sanitizeChord(config.primaryChord))
            .putInt(KEY_SECONDARY_CHORD, sanitizeChord(config.secondaryChord))
            .commit()
    }
}
