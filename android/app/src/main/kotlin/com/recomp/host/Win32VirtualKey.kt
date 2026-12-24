package com.recomp.host

/**
 * Naming mirror of the Windows virtual-key (WinUser.h VK_*) subset used by the
 * Android key adapter. These are neither Android KeyEvent codes nor Vulkan
 * constants; canonical C++ values live in runtime/include/win32_input_constants.hpp.
 */
internal object Win32VirtualKey {
    const val Return = 0x0D
    const val Escape = 0x1B
    const val Space = 0x20
    const val Back = 0x08
    const val Tab = 0x09
}
