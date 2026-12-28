#pragma once

#include <cstdint>

namespace recomp::win32 {

// Win32 mouse-key state bits carried in WPARAM/GetKeyState docs (WinUser.h
// MK_*). These are unrelated to Vulkan enumerants.
using MouseKeyState = uint32_t;
inline constexpr MouseKeyState kMkLButton = 0x0001u;
inline constexpr MouseKeyState kMkRButton = 0x0002u;
inline constexpr MouseKeyState kMkShift = 0x0004u;
inline constexpr MouseKeyState kMkControl = 0x0008u;
inline constexpr MouseKeyState kMkMButton = 0x0010u;
inline constexpr MouseKeyState kMkXButton1 = 0x0020u;
inline constexpr MouseKeyState kMkXButton2 = 0x0040u;

static_assert(kMkLButton == 0x0001u && kMkRButton == 0x0002u);
static_assert(kMkShift == 0x0004u && kMkControl == 0x0008u);
static_assert(kMkMButton == 0x0010u && kMkXButton1 == 0x0020u &&
              kMkXButton2 == 0x0040u);

// Windows virtual-key codes (WinUser.h VK_*), used by the Win32 HLE input
// path. They are NOT Vulkan API constants: Vulkan enumerants are Vk/VK_ values
// owned by the GPU backends and must never be translated through this header.
using VirtualKey = uint32_t;
inline constexpr VirtualKey kVkLButton = 0x01u;
inline constexpr VirtualKey kVkRButton = 0x02u;
inline constexpr VirtualKey kVkCancel = 0x03u;
inline constexpr VirtualKey kVkMButton = 0x04u;
inline constexpr VirtualKey kVkBack = 0x08u;
inline constexpr VirtualKey kVkTab = 0x09u;
inline constexpr VirtualKey kVkReturn = 0x0Du;
inline constexpr VirtualKey kVkShift = 0x10u;
inline constexpr VirtualKey kVkControl = 0x11u;
inline constexpr VirtualKey kVkMenu = 0x12u;
inline constexpr VirtualKey kVkPause = 0x13u;
inline constexpr VirtualKey kVkCapital = 0x14u;
inline constexpr VirtualKey kVkEscape = 0x1Bu;
inline constexpr VirtualKey kVkSpace = 0x20u;
inline constexpr VirtualKey kVkPrior = 0x21u;
inline constexpr VirtualKey kVkNext = 0x22u;
inline constexpr VirtualKey kVkEnd = 0x23u;
inline constexpr VirtualKey kVkHome = 0x24u;
inline constexpr VirtualKey kVkLeft = 0x25u;
inline constexpr VirtualKey kVkUp = 0x26u;
inline constexpr VirtualKey kVkRight = 0x27u;
inline constexpr VirtualKey kVkDown = 0x28u;
inline constexpr VirtualKey kVkInsert = 0x2Du;
inline constexpr VirtualKey kVkDelete = 0x2Eu;
inline constexpr VirtualKey kVk0 = 0x30u;
inline constexpr VirtualKey kVk1 = 0x31u;
inline constexpr VirtualKey kVk2 = 0x32u;
inline constexpr VirtualKey kVk3 = 0x33u;
inline constexpr VirtualKey kVk4 = 0x34u;
inline constexpr VirtualKey kVk5 = 0x35u;
inline constexpr VirtualKey kVk6 = 0x36u;
inline constexpr VirtualKey kVk7 = 0x37u;
inline constexpr VirtualKey kVk8 = 0x38u;
inline constexpr VirtualKey kVk9 = 0x39u;
inline constexpr VirtualKey kVkA = 0x41u;
inline constexpr VirtualKey kVkB = 0x42u;
inline constexpr VirtualKey kVkC = 0x43u;
inline constexpr VirtualKey kVkD = 0x44u;
inline constexpr VirtualKey kVkE = 0x45u;
inline constexpr VirtualKey kVkF = 0x46u;
inline constexpr VirtualKey kVkG = 0x47u;
inline constexpr VirtualKey kVkH = 0x48u;
inline constexpr VirtualKey kVkI = 0x49u;
inline constexpr VirtualKey kVkJ = 0x4Au;
inline constexpr VirtualKey kVkK = 0x4Bu;
inline constexpr VirtualKey kVkL = 0x4Cu;
inline constexpr VirtualKey kVkM = 0x4Du;
inline constexpr VirtualKey kVkN = 0x4Eu;
inline constexpr VirtualKey kVkO = 0x4Fu;
inline constexpr VirtualKey kVkP = 0x50u;
inline constexpr VirtualKey kVkQ = 0x51u;
inline constexpr VirtualKey kVkR = 0x52u;
inline constexpr VirtualKey kVkS = 0x53u;
inline constexpr VirtualKey kVkT = 0x54u;
inline constexpr VirtualKey kVkU = 0x55u;
inline constexpr VirtualKey kVkV = 0x56u;
inline constexpr VirtualKey kVkW = 0x57u;
inline constexpr VirtualKey kVkX = 0x58u;
inline constexpr VirtualKey kVkY = 0x59u;
inline constexpr VirtualKey kVkZ = 0x5Au;
inline constexpr VirtualKey kVkLWin = 0x5Bu;
inline constexpr VirtualKey kVkRWin = 0x5Cu;
inline constexpr VirtualKey kVkApps = 0x5Du;
inline constexpr VirtualKey kVkNumpad0 = 0x60u;
inline constexpr VirtualKey kVkNumpad1 = 0x61u;
inline constexpr VirtualKey kVkNumpad2 = 0x62u;
inline constexpr VirtualKey kVkNumpad3 = 0x63u;
inline constexpr VirtualKey kVkNumpad4 = 0x64u;
inline constexpr VirtualKey kVkNumpad5 = 0x65u;
inline constexpr VirtualKey kVkNumpad6 = 0x66u;
inline constexpr VirtualKey kVkNumpad7 = 0x67u;
inline constexpr VirtualKey kVkNumpad8 = 0x68u;
inline constexpr VirtualKey kVkNumpad9 = 0x69u;
inline constexpr VirtualKey kVkMultiply = 0x6Au;
inline constexpr VirtualKey kVkAdd = 0x6Bu;
inline constexpr VirtualKey kVkSeparator = 0x6Cu;
inline constexpr VirtualKey kVkSubtract = 0x6Du;
inline constexpr VirtualKey kVkDecimal = 0x6Eu;
inline constexpr VirtualKey kVkDivide = 0x6Fu;
inline constexpr VirtualKey kVkF1 = 0x70u;
inline constexpr VirtualKey kVkF2 = 0x71u;
inline constexpr VirtualKey kVkF3 = 0x72u;
inline constexpr VirtualKey kVkF4 = 0x73u;
inline constexpr VirtualKey kVkF5 = 0x74u;
inline constexpr VirtualKey kVkF6 = 0x75u;
inline constexpr VirtualKey kVkF7 = 0x76u;
inline constexpr VirtualKey kVkF8 = 0x77u;
inline constexpr VirtualKey kVkF9 = 0x78u;
inline constexpr VirtualKey kVkF10 = 0x79u;
inline constexpr VirtualKey kVkF11 = 0x7Au;
inline constexpr VirtualKey kVkF12 = 0x7Bu;
inline constexpr VirtualKey kVkF13 = 0x7Cu;
inline constexpr VirtualKey kVkF14 = 0x7Du;
inline constexpr VirtualKey kVkF15 = 0x7Eu;
inline constexpr VirtualKey kVkF16 = 0x7Fu;
inline constexpr VirtualKey kVkF17 = 0x80u;
inline constexpr VirtualKey kVkF18 = 0x81u;
inline constexpr VirtualKey kVkF19 = 0x82u;
inline constexpr VirtualKey kVkF20 = 0x83u;
inline constexpr VirtualKey kVkF21 = 0x84u;
inline constexpr VirtualKey kVkF22 = 0x85u;
inline constexpr VirtualKey kVkF23 = 0x86u;
inline constexpr VirtualKey kVkF24 = 0x87u;
inline constexpr VirtualKey kVkNumLock = 0x90u;
inline constexpr VirtualKey kVkScroll = 0x91u;
inline constexpr VirtualKey kVkLShift = 0xA0u;
inline constexpr VirtualKey kVkRShift = 0xA1u;
inline constexpr VirtualKey kVkLControl = 0xA2u;
inline constexpr VirtualKey kVkRControl = 0xA3u;
inline constexpr VirtualKey kVkLMenu = 0xA4u;
inline constexpr VirtualKey kVkRMenu = 0xA5u;
inline constexpr VirtualKey kVkOem1 = 0xBAu;
inline constexpr VirtualKey kVkOemPlus = 0xBBu;
inline constexpr VirtualKey kVkOemComma = 0xBCu;
inline constexpr VirtualKey kVkOemMinus = 0xBDu;
inline constexpr VirtualKey kVkOemPeriod = 0xBEu;
inline constexpr VirtualKey kVkOem2 = 0xBFu;
inline constexpr VirtualKey kVkOem3 = 0xC0u;
inline constexpr VirtualKey kVkOem4 = 0xDBu;
inline constexpr VirtualKey kVkOem5 = 0xDCu;
inline constexpr VirtualKey kVkOem6 = 0xDDu;
inline constexpr VirtualKey kVkOem7 = 0xDEu;
inline constexpr VirtualKey kVkOem102 = 0xE2u;
inline constexpr VirtualKey kVkProcessKey = 0xE5u;

static_assert(kVkLButton == 0x01u && kVkReturn == 0x0Du && kVkShift == 0x10u);
static_assert(kVkControl == 0x11u && kVkMenu == 0x12u && kVkEscape == 0x1Bu);
static_assert(kVkSpace == 0x20u && kVkInsert == 0x2Du && kVkDelete == 0x2Eu);
static_assert(kVk0 == 0x30u && kVkA == 0x41u && kVkZ == 0x5Au && kVkLWin == 0x5Bu);
static_assert(kVkF1 == 0x70u && kVkF10 == 0x79u && kVkF12 == 0x7Bu && kVkF24 == 0x87u);
static_assert(kVkNumLock == 0x90u && kVkLShift == 0xA0u && kVkRMenu == 0xA5u);
static_assert(kVkOem1 == 0xBAu && kVkOemPlus == 0xBBu && kVkOem7 == 0xDEu &&
              kVkOem102 == 0xE2u && kVkProcessKey == 0xE5u);

} // namespace recomp::win32
