#pragma once

#include <cstdint>

namespace recomp::win32 {

// WM_SYSCOMMAND command values (WinUser.h SC_*) and the low-nibble mask used
// by DefWindowProc to separate the command from its message-specific data.
using SystemCommand = uint32_t;
inline constexpr SystemCommand kScSize = 0xF000u;
inline constexpr SystemCommand kScMove = 0xF010u;
inline constexpr SystemCommand kScMinimize = 0xF020u;
inline constexpr SystemCommand kScMaximize = 0xF030u;
inline constexpr SystemCommand kScNextWindow = 0xF040u;
inline constexpr SystemCommand kScPrevWindow = 0xF050u;
inline constexpr SystemCommand kScClose = 0xF060u;
inline constexpr SystemCommand kScPopupMenu = 0xF090u;
inline constexpr SystemCommand kScKeyboardMenu = 0xF100u;
inline constexpr SystemCommand kScRestore = 0xF120u;
inline constexpr SystemCommand kScHotKey = 0xF140u;
inline constexpr SystemCommand kScCommandMask = 0xFFF0u;

static_assert(kScMove == 0xF010u && kScMinimize == 0xF020u &&
              kScMaximize == 0xF030u && kScClose == 0xF060u);
static_assert(kScRestore == 0xF120u && kScCommandMask == 0xFFF0u);

// ShowWindow commands (WinUser.h SW_*). These are int parameters, not uints.
using ShowWindowCommand = int32_t;
inline constexpr ShowWindowCommand kSwHide = 0;
inline constexpr ShowWindowCommand kSwShowNormal = 1;
inline constexpr ShowWindowCommand kSwShowMinimized = 2;
inline constexpr ShowWindowCommand kSwShowMaximized = 3;
inline constexpr ShowWindowCommand kSwShowNoActive = 4;
inline constexpr ShowWindowCommand kSwShow = 5;
inline constexpr ShowWindowCommand kSwMinimize = 6;
inline constexpr ShowWindowCommand kSwShowMinNoActive = 7;
inline constexpr ShowWindowCommand kSwShowNA = 8;
inline constexpr ShowWindowCommand kSwRestore = 9;
inline constexpr ShowWindowCommand kSwShowDefault = 10;
inline constexpr ShowWindowCommand kSwForceMinimize = 11;

static_assert(kSwHide == 0 && kSwShowNormal == 1 && kSwShowMinimized == 2);
static_assert(kSwShowMaximized == 3 && kSwShowNoActive == 4 && kSwMinimize == 6);
static_assert(kSwRestore == 9 && kSwForceMinimize == 11);

// WM_SIZE wParam values (WinUser.h SIZE_*).
using SizeCommand = uint32_t;
inline constexpr SizeCommand kSizeRestored = 0u;
inline constexpr SizeCommand kSizeMinimized = 1u;
inline constexpr SizeCommand kSizeMaximized = 2u;
inline constexpr SizeCommand kSizeMaxShow = 3u;
inline constexpr SizeCommand kSizeMaxHide = 4u;

static_assert(kSizeRestored == 0u && kSizeMinimized == 1u &&
              kSizeMaximized == 2u && kSizeMaxHide == 4u);

// Get/SetClassLongPtr indices (WinUser.h GCL_* / GCLP_* are signed ints).
using ClassLongIndex = int32_t;
inline constexpr ClassLongIndex kGclStyle = -26;
inline constexpr ClassLongIndex kGclpWndProc = -24;
inline constexpr ClassLongIndex kGclpHCursor = -12;
inline constexpr ClassLongIndex kGclpHBrBackground = -10;
inline constexpr ClassLongIndex kGclpHIcon = -14;
inline constexpr ClassLongIndex kGclpHIconSm = -34;

static_assert(kGclStyle == -26 && kGclpWndProc == -24 &&
              kGclpHIcon == -14 && kGclpHIconSm == -34);
static_assert(kGclpHBrBackground == -10 && kGclpHCursor == -12);

} // namespace recomp::win32
