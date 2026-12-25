package com.recomp.host

/**
 * Naming mirror of the Windows virtual-key (WinUser.h VK_*) subset used by the
 * Android key adapter. These are neither Android KeyEvent codes nor Vulkan
 * constants; canonical C++ values live in runtime/include/win32_input_constants.hpp.
 */
internal object Win32VirtualKey {
    const val Back = 0x08
    const val Tab = 0x09
    const val Return = 0x0D
    const val Escape = 0x1B
    const val Space = 0x20
    const val Delete = 0x2E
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
}
