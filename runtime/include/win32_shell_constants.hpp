#pragma once

#include <cstdint>

namespace recomp::win32 {

// IShellFolder::GetAttributesOf / ParseDisplayName attribute bits (ShObjIdl_core.h SFGAO_*).
using SfgaoFlags = uint32_t;
inline constexpr SfgaoFlags kSfgaoCanCopy = 0x00000001u;
inline constexpr SfgaoFlags kSfgaoCanMove = 0x00000002u;
inline constexpr SfgaoFlags kSfgaoCanRename = 0x00000010u;
inline constexpr SfgaoFlags kSfgaoCanDelete = 0x00000020u;
inline constexpr SfgaoFlags kSfgaoDropTarget = 0x00000100u;
inline constexpr SfgaoFlags kSfgaoHidden = 0x00080000u;
inline constexpr SfgaoFlags kSfgaoFolder = 0x20000000u;
inline constexpr SfgaoFlags kSfgaoFileSystem = 0x40000000u;
inline constexpr SfgaoFlags kSfgaoHasSubfolder = 0x80000000u;

static_assert(kSfgaoCanCopy == 0x00000001u && kSfgaoCanMove == 0x00000002u);
static_assert(kSfgaoCanRename == 0x00000010u && kSfgaoCanDelete == 0x00000020u);
static_assert(kSfgaoDropTarget == 0x00000100u && kSfgaoHidden == 0x00080000u);
static_assert(kSfgaoFolder == 0x20000000u && kSfgaoFileSystem == 0x40000000u &&
              kSfgaoHasSubfolder == 0x80000000u);

// IShellFolder::GetDisplayNameOf / SetNameOf flags (ShObjIdl_core.h SHGDN_*).
using ShgdnFlags = uint32_t;
inline constexpr ShgdnFlags kShgdnNormal = 0x0000u;
inline constexpr ShgdnFlags kShgdnInFolder = 0x0001u;
inline constexpr ShgdnFlags kShgdnForParsing = 0x8000u;

static_assert(kShgdnNormal == 0x0000u && kShgdnInFolder == 0x0001u &&
              kShgdnForParsing == 0x8000u);

// SHFileOperationW wFunc operation codes (shellapi.h FO_*).
using ShellFileOp = uint32_t;
inline constexpr ShellFileOp kFoMove = 1u;
inline constexpr ShellFileOp kFoCopy = 2u;
inline constexpr ShellFileOp kFoDelete = 3u;
inline constexpr ShellFileOp kFoRename = 4u;

static_assert(kFoMove == 1u && kFoCopy == 2u && kFoDelete == 3u && kFoRename == 4u);

// SHFileOperationW fFlags bits (shellapi.h FOF_*).
using ShellFileOpFlags = uint16_t;
inline constexpr ShellFileOpFlags kFofMultiDestFiles = 0x0001u;
inline constexpr ShellFileOpFlags kFofRenameOnCollision = 0x0008u;
inline constexpr ShellFileOpFlags kFofNoConfirmation = 0x0010u;
inline constexpr ShellFileOpFlags kFofAllowUndo = 0x0040u;

static_assert(kFofMultiDestFiles == 0x0001u && kFofRenameOnCollision == 0x0008u);
static_assert(kFofNoConfirmation == 0x0010u && kFofAllowUndo == 0x0040u);

} // namespace recomp::win32
