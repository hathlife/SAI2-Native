#pragma once

#include <cstdint>

namespace recomp::win32 {

// Windows SDK HRESULT is signed: success codes are >= 0, failures < 0.
using HRESULT = int32_t;

inline constexpr HRESULT kSOk = 0;
inline constexpr HRESULT kSFalse = 1;
inline constexpr HRESULT kENotImpl = static_cast<HRESULT>(0x80004001u);
inline constexpr HRESULT kENoInterface = static_cast<HRESULT>(0x80004002u);
inline constexpr HRESULT kEPointer = static_cast<HRESULT>(0x80004003u);
inline constexpr HRESULT kEAbort = static_cast<HRESULT>(0x80004004u);
inline constexpr HRESULT kEFail = static_cast<HRESULT>(0x80004005u);
inline constexpr HRESULT kEUnexpected = static_cast<HRESULT>(0x8000FFFFu);
inline constexpr HRESULT kEAccessDenied = static_cast<HRESULT>(0x80070005u);
inline constexpr HRESULT kEHandle = static_cast<HRESULT>(0x80070006u);
inline constexpr HRESULT kEOutOfMemory = static_cast<HRESULT>(0x8007000Eu);
inline constexpr HRESULT kEInvalidArg = static_cast<HRESULT>(0x80070057u);
inline constexpr HRESULT kRegdbEClassNotReg = static_cast<HRESULT>(0x80040154u);

// Mirrors HRESULT_FROM_WIN32: leave successful zero unchanged, otherwise map
// a 16-bit Win32 error into FACILITY_WIN32 with the failure severity bit.
inline constexpr HRESULT hresult_from_win32(uint32_t error) noexcept {
    if (error == 0) return kSOk;
    return error <= 0xFFFFu
        ? static_cast<HRESULT>(0x80070000u | error)
        : static_cast<HRESULT>(error);
}

inline constexpr HRESULT kHrFileNotFound = hresult_from_win32(2u);     // ERROR_FILE_NOT_FOUND
inline constexpr HRESULT kHrPathNotFound = hresult_from_win32(3u);     // ERROR_PATH_NOT_FOUND
inline constexpr HRESULT kHrAlreadyExists = hresult_from_win32(183u);  // ERROR_ALREADY_EXISTS
inline constexpr HRESULT kHrCancelled = hresult_from_win32(1223u);     // ERROR_CANCELLED

// Legacy SHFileOperation error codes (shellapi.h DE_*), returned in the same
// nonzero error space as Win32 ERROR_* values.
using ShellFileOpError = uint32_t;
inline constexpr ShellFileOpError kDeSameFile = 0x71u;    // DE_SAMEFILE
inline constexpr ShellFileOpError kDeDestSubtree = 0x7Eu; // DE_DESTSUBTREE

// x64 guest ABI carries an HRESULT in EAX; clear upper RAX bits explicitly
// instead of accidentally sign-extending a negative int32_t into uint64_t.
inline constexpr uint64_t hresult_to_guest_rax(HRESULT hr) noexcept {
    return static_cast<uint32_t>(hr);
}

static_assert(sizeof(HRESULT) == 4);
static_assert(kSOk == 0 && kSFalse > 0 && kEFail < 0 && kEInvalidArg < 0);
static_assert(static_cast<uint32_t>(kEInvalidArg) == 0x80070057u);
static_assert(hresult_from_win32(0u) == kSOk);
static_assert(hresult_from_win32(2u) == kHrFileNotFound);
static_assert(static_cast<uint32_t>(kHrAlreadyExists) == 0x800700B7u);
static_assert(static_cast<uint32_t>(kHrCancelled) == 0x800704C7u);
static_assert(kDeSameFile == 0x71u && kDeDestSubtree == 0x7Eu);
static_assert(hresult_to_guest_rax(kEInvalidArg) == 0x0000000080070057ULL);

} // namespace recomp::win32
