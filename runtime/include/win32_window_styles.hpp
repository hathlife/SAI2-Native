#pragma once

#include <cstdint>

namespace recomp::win32 {

using WindowStyle = uint32_t;
using WindowExStyle = uint32_t;

// Classic window styles (WinUser.h WS_*).
inline constexpr WindowStyle kWsOverlapped = 0x00000000u;
inline constexpr WindowStyle kWsPopup = 0x80000000u;
inline constexpr WindowStyle kWsChild = 0x40000000u;
inline constexpr WindowStyle kWsMinimize = 0x20000000u;
inline constexpr WindowStyle kWsVisible = 0x10000000u;
inline constexpr WindowStyle kWsDisabled = 0x08000000u;
inline constexpr WindowStyle kWsClipSiblings = 0x04000000u;
inline constexpr WindowStyle kWsClipChildren = 0x02000000u;
inline constexpr WindowStyle kWsMaximize = 0x01000000u;
inline constexpr WindowStyle kWsCaption = 0x00C00000u;
inline constexpr WindowStyle kWsBorder = 0x00800000u;
inline constexpr WindowStyle kWsDlgFrame = 0x00400000u;
inline constexpr WindowStyle kWsVScroll = 0x00200000u;
inline constexpr WindowStyle kWsHScroll = 0x00100000u;
inline constexpr WindowStyle kWsSysMenu = 0x00080000u;
inline constexpr WindowStyle kWsThickFrame = 0x00040000u;
inline constexpr WindowStyle kWsGroup = 0x00020000u;
inline constexpr WindowStyle kWsTabStop = 0x00010000u;
inline constexpr WindowStyle kWsMinimizeBox = 0x00020000u;
inline constexpr WindowStyle kWsMaximizeBox = 0x00010000u;
inline constexpr WindowStyle kWsOverlappedWindow = 0x00CF0000u;
inline constexpr WindowStyle kWsPopupWindow = 0x80880000u;

// Extended window styles (WinUser.h WS_EX_*).
inline constexpr WindowExStyle kWsExDlgModalFrame = 0x00000001u;
inline constexpr WindowExStyle kWsExNoParentNotify = 0x00000004u;
inline constexpr WindowExStyle kWsExTopMost = 0x00000008u;
inline constexpr WindowExStyle kWsExAcceptFiles = 0x00000010u;
inline constexpr WindowExStyle kWsExTransparent = 0x00000020u;
inline constexpr WindowExStyle kWsExMdiChild = 0x00000040u;
inline constexpr WindowExStyle kWsExToolWindow = 0x00000080u;
inline constexpr WindowExStyle kWsExWindowEdge = 0x00000100u;
inline constexpr WindowExStyle kWsExClientEdge = 0x00000200u;
inline constexpr WindowExStyle kWsExContextHelp = 0x00000400u;
inline constexpr WindowExStyle kWsExRight = 0x00001000u;
inline constexpr WindowExStyle kWsExRtlReading = 0x00002000u;
inline constexpr WindowExStyle kWsExLeftScrollBar = 0x00004000u;
inline constexpr WindowExStyle kWsExControlParent = 0x00010000u;
inline constexpr WindowExStyle kWsExStaticEdge = 0x00020000u;
inline constexpr WindowExStyle kWsExAppWindow = 0x00040000u;
inline constexpr WindowExStyle kWsExLayered = 0x00080000u;
inline constexpr WindowExStyle kWsExNoInheritLayout = 0x00100000u;
inline constexpr WindowExStyle kWsExNoRedirectionBitmap = 0x00200000u;
inline constexpr WindowExStyle kWsExLayoutRtl = 0x00400000u;
inline constexpr WindowExStyle kWsExComposited = 0x02000000u;
inline constexpr WindowExStyle kWsExNoActivate = 0x08000000u;
inline constexpr WindowExStyle kWsExOverlappedWindow =
    kWsExWindowEdge | kWsExClientEdge;
inline constexpr WindowExStyle kWsExPaletteWindow =
    kWsExWindowEdge | kWsExToolWindow | kWsExTopMost;

static_assert(kWsExDlgModalFrame == 0x00000001u);
static_assert(kWsExNoParentNotify == 0x00000004u);
static_assert(kWsExOverlappedWindow == 0x00000300u);
static_assert(kWsOverlappedWindow == 0x00CF0000u);
static_assert(kWsPopupWindow == 0x80880000u);
static_assert((kWsCaption & kWsBorder) != 0);

} // namespace recomp::win32
