package com.recomp.host

import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent

/**
 * Naming mirror of the Windows virtual-key (WinUser.h VK_*) table plus Android
 * hardware-keyboard routing policy for SAI2-Native. Canonical C++ VK constants
 * live in runtime/include/win32_input_constants.hpp.
 */
internal object Win32VirtualKey {
    const val Back = 0x08
    const val Tab = 0x09
    const val Return = 0x0D
    const val Shift = 0x10
    const val Control = 0x11
    const val Menu = 0x12
    const val Pause = 0x13
    const val Capital = 0x14
    const val Escape = 0x1B
    const val Space = 0x20
    const val Prior = 0x21
    const val Next = 0x22
    const val End = 0x23
    const val Home = 0x24
    const val Left = 0x25
    const val Up = 0x26
    const val Right = 0x27
    const val Down = 0x28
    const val Insert = 0x2D
    const val Delete = 0x2E

    const val Key0 = 0x30
    const val KeyA = 0x41
    const val KeyC = 0x43
    const val KeyS = 0x53
    const val KeyV = 0x56
    const val KeyX = 0x58
    const val KeyY = 0x59
    const val KeyZ = 0x5A

    const val Numpad0 = 0x60
    const val Multiply = 0x6A
    const val Add = 0x6B
    const val Subtract = 0x6D
    const val Decimal = 0x6E
    const val Divide = 0x6F

    const val F1 = 0x70
    const val F2 = 0x71
    const val F3 = 0x72
    const val F4 = 0x73
    const val F5 = 0x74
    const val F6 = 0x75
    const val F7 = 0x76
    const val F8 = 0x77
    const val F9 = 0x78
    const val F10 = 0x79
    const val F11 = 0x7A
    const val F12 = 0x7B
    const val F24 = 0x87

    const val NumLock = 0x90
    const val Scroll = 0x91
    const val LShift = 0xA0
    const val RShift = 0xA1
    const val LControl = 0xA2
    const val RControl = 0xA3
    const val LMenu = 0xA4
    const val RMenu = 0xA5

    const val Oem1 = 0xBA      // ;:
    const val OemPlus = 0xBB   // =+
    const val OemComma = 0xBC  // ,<
    const val OemMinus = 0xBD  // -_
    const val OemPeriod = 0xBE // .>
    const val Oem2 = 0xBF      // /?
    const val Oem3 = 0xC0      // `~
    const val Oem4 = 0xDB      // [{
    const val Oem5 = 0xDC      // \|
    const val Oem6 = 0xDD      // ]}
    const val Oem7 = 0xDE      // '"

    // Bit layout shared with runtime/src/core/android_jni_bridge.cpp.
    const val MetaFlagShift = 0x01
    const val MetaFlagCtrl = 0x02
    const val MetaFlagAlt = 0x04
    const val MetaFlagCapsLock = 0x08
    const val MetaFlagNumLock = 0x10
    const val MetaFlagSync = 0x20

    data class MappedKey(
        val vk: Int,
        val specificVk: Int = 0,
        val extended: Boolean = false,
    )

    fun isHardwareKeyboardEvent(event: KeyEvent): Boolean {
        if (event.deviceId == KeyCharacterMap.VIRTUAL_KEYBOARD) return false
        if ((event.source and InputDevice.SOURCE_KEYBOARD) == 0) return false
        if (event.keyCode == KeyEvent.KEYCODE_BACK &&
            (event.source and (InputDevice.SOURCE_MOUSE or InputDevice.SOURCE_STYLUS)) != 0
        ) {
            return false
        }
        return true
    }

    fun encodeMetaFlags(metaState: Int, syncModifiers: Boolean): Int {
        var flags = 0
        if ((metaState and KeyEvent.META_SHIFT_ON) != 0) flags = flags or MetaFlagShift
        if ((metaState and KeyEvent.META_CTRL_ON) != 0) flags = flags or MetaFlagCtrl
        if ((metaState and KeyEvent.META_ALT_ON) != 0) flags = flags or MetaFlagAlt
        if ((metaState and KeyEvent.META_CAPS_LOCK_ON) != 0) flags = flags or MetaFlagCapsLock
        if ((metaState and KeyEvent.META_NUM_LOCK_ON) != 0) flags = flags or MetaFlagNumLock
        if (syncModifiers) flags = flags or MetaFlagSync
        return flags
    }

    fun mapAndroidKeyCode(keyCode: Int): MappedKey? {
        if (keyCode in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z) {
            return MappedKey(KeyA + (keyCode - KeyEvent.KEYCODE_A))
        }
        if (keyCode in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9) {
            return MappedKey(Key0 + (keyCode - KeyEvent.KEYCODE_0))
        }
        if (keyCode in KeyEvent.KEYCODE_NUMPAD_0..KeyEvent.KEYCODE_NUMPAD_9) {
            return MappedKey(Numpad0 + (keyCode - KeyEvent.KEYCODE_NUMPAD_0))
        }
        if (keyCode in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12) {
            return MappedKey(F1 + (keyCode - KeyEvent.KEYCODE_F1))
        }
        return when (keyCode) {
            KeyEvent.KEYCODE_DEL -> MappedKey(Back)
            KeyEvent.KEYCODE_TAB -> MappedKey(Tab)
            KeyEvent.KEYCODE_ENTER -> MappedKey(Return)
            KeyEvent.KEYCODE_NUMPAD_ENTER -> MappedKey(Return, extended = true)
            KeyEvent.KEYCODE_ESCAPE -> MappedKey(Escape)
            KeyEvent.KEYCODE_SPACE -> MappedKey(Space)
            KeyEvent.KEYCODE_SHIFT_LEFT -> MappedKey(Shift, specificVk = LShift)
            KeyEvent.KEYCODE_SHIFT_RIGHT -> MappedKey(Shift, specificVk = RShift)
            KeyEvent.KEYCODE_CTRL_LEFT -> MappedKey(Control, specificVk = LControl)
            KeyEvent.KEYCODE_CTRL_RIGHT -> MappedKey(Control, specificVk = RControl, extended = true)
            KeyEvent.KEYCODE_ALT_LEFT -> MappedKey(Menu, specificVk = LMenu)
            KeyEvent.KEYCODE_ALT_RIGHT -> MappedKey(Menu, specificVk = RMenu, extended = true)
            KeyEvent.KEYCODE_BREAK -> MappedKey(Pause)
            KeyEvent.KEYCODE_CAPS_LOCK -> MappedKey(Capital)
            KeyEvent.KEYCODE_NUM_LOCK -> MappedKey(NumLock, extended = true)
            KeyEvent.KEYCODE_SCROLL_LOCK -> MappedKey(Scroll)
            KeyEvent.KEYCODE_PAGE_UP -> MappedKey(Prior, extended = true)
            KeyEvent.KEYCODE_PAGE_DOWN -> MappedKey(Next, extended = true)
            KeyEvent.KEYCODE_MOVE_END -> MappedKey(End, extended = true)
            KeyEvent.KEYCODE_MOVE_HOME -> MappedKey(Home, extended = true)
            KeyEvent.KEYCODE_DPAD_LEFT -> MappedKey(Left, extended = true)
            KeyEvent.KEYCODE_DPAD_UP -> MappedKey(Up, extended = true)
            KeyEvent.KEYCODE_DPAD_RIGHT -> MappedKey(Right, extended = true)
            KeyEvent.KEYCODE_DPAD_DOWN -> MappedKey(Down, extended = true)
            KeyEvent.KEYCODE_INSERT -> MappedKey(Insert, extended = true)
            KeyEvent.KEYCODE_FORWARD_DEL -> MappedKey(Delete, extended = true)
            KeyEvent.KEYCODE_NUMPAD_MULTIPLY -> MappedKey(Multiply)
            KeyEvent.KEYCODE_NUMPAD_ADD -> MappedKey(Add)
            KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> MappedKey(Subtract)
            KeyEvent.KEYCODE_NUMPAD_DOT -> MappedKey(Decimal)
            KeyEvent.KEYCODE_NUMPAD_DIVIDE -> MappedKey(Divide, extended = true)
            KeyEvent.KEYCODE_NUMPAD_EQUALS -> MappedKey(OemPlus)
            KeyEvent.KEYCODE_NUMPAD_COMMA -> MappedKey(OemComma)
            KeyEvent.KEYCODE_SEMICOLON -> MappedKey(Oem1)
            KeyEvent.KEYCODE_EQUALS, KeyEvent.KEYCODE_PLUS -> MappedKey(OemPlus)
            KeyEvent.KEYCODE_COMMA -> MappedKey(OemComma)
            KeyEvent.KEYCODE_MINUS -> MappedKey(OemMinus)
            KeyEvent.KEYCODE_PERIOD -> MappedKey(OemPeriod)
            KeyEvent.KEYCODE_SLASH -> MappedKey(Oem2)
            KeyEvent.KEYCODE_GRAVE -> MappedKey(Oem3)
            KeyEvent.KEYCODE_LEFT_BRACKET -> MappedKey(Oem4)
            KeyEvent.KEYCODE_BACKSLASH -> MappedKey(Oem5)
            KeyEvent.KEYCODE_RIGHT_BRACKET -> MappedKey(Oem6)
            KeyEvent.KEYCODE_APOSTROPHE -> MappedKey(Oem7)
            else -> null
        }
    }

    /**
     * Decides whether a physical Bluetooth/USB key event must bypass Android's
     * ImeInputStage in SurfaceView.dispatchKeyEventPreIme().
     *
     * SAI2 explicitly detaches Win32 IME (ImmAssociateContext(hwnd, 0)) on the
     * canvas, dialogs, shortcut-capture (`keyc`), and numeric inputs, and only
     * attaches it on text edit boxes and active canvas Text-tool editing.
     *  - When guestImeEnabled == false: bypass IME for all mapped hardware keys
     *    so CJK IMEs never hijack single-key or chord canvas hotkeys.
     *  - When guestImeEnabled == true: let normal typing & IME switch chords
     *    (Ctrl/Shift/Alt+Space, Alt+Shift, standalone Shift/Ctrl/Alt) pass into
     *    Android IME, while still bypassing F1..F24 and Ctrl/Alt shortcut chords.
     */
    fun shouldBypassImeForHardwareKey(
        event: KeyEvent,
        guestImeEnabled: Boolean,
        guestImeComposing: Boolean,
    ): Boolean {
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return false
        }
        if (!isHardwareKeyboardEvent(event)) return false
        val mapped = mapAndroidKeyCode(event.keyCode) ?: return false

        if (!guestImeEnabled) {
            return true
        }

        if (mapped.vk in F1..F24) {
            return true
        }

        val meta = event.metaState
        val ctrl = (meta and KeyEvent.META_CTRL_ON) != 0
        val alt = (meta and KeyEvent.META_ALT_ON) != 0
        val shift = (meta and KeyEvent.META_SHIFT_ON) != 0

        // Preserve standalone modifiers and standard OS IME-switching chords
        // (Ctrl/Shift/Alt+Space, Alt+Shift) while a Win32 text field has IME attached.
        if (mapped.vk == Shift || mapped.vk == Control || mapped.vk == Menu) {
            return false
        }
        if (mapped.vk == Space && (ctrl || alt || shift)) {
            return false
        }

        val unicode = event.getUnicodeChar(meta)
        val altGrPrintable = ctrl && alt && unicode >= 0x20 &&
            (unicode and KeyCharacterMap.COMBINING_ACCENT) == 0
        if (altGrPrintable) {
            return false
        }

        if (ctrl) {
            if (!guestImeComposing) return true
            return when (mapped.vk) {
                KeyA, KeyC, KeyS, KeyV, KeyX, KeyY, KeyZ -> true
                else -> false
            }
        }
        if (alt && !guestImeComposing) {
            return true
        }
        return false
    }
}
