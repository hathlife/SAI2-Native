#pragma once

#include "guest_io.hpp"
#include "recomp_helpers.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace recomp::os {

// Win32 / NTSTATUS constants
inline constexpr uint32_t kStatusSuccess = 0x00000000u;
inline constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
inline constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
inline constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
inline constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034u;
inline constexpr uint32_t kStatusObjectNameCollision = 0xC0000035u;
inline constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
inline constexpr uint32_t kStatusNotSupported = 0xC00000BBu;

inline constexpr uint32_t kErrorSuccess = 0u;
inline constexpr uint32_t kErrorFileNotFound = 2u;
inline constexpr uint32_t kErrorPathNotFound = 3u;
inline constexpr uint32_t kErrorAccessDenied = 5u;
inline constexpr uint32_t kErrorInvalidHandle = 6u;
inline constexpr uint32_t kErrorNotSupported = 50u;
inline constexpr uint32_t kErrorInvalidParameter = 87u;
inline constexpr uint32_t kErrorAlreadyExists = 183u;
inline constexpr uint32_t kErrorMoreData = 234u;
inline constexpr uint32_t kErrorMrMidNotFound = 317u;
inline constexpr uint32_t kErrorCancelled = 1223u;
inline constexpr uint32_t kErrorNotAReparsePoint = 4390u;

inline constexpr uint32_t kFileBasicInformation = 4u;
inline constexpr uint32_t kFileRenameInformation = 10u;
inline constexpr uint32_t kFileDispositionInformation = 13u;
inline constexpr uint32_t kFilePositionInformation = 14u;
inline constexpr uint32_t kFileAllocationInformation = 19u;
inline constexpr uint32_t kFileEndOfFileInformation = 20u;
inline constexpr uint32_t kFileDispositionInformationEx = 64u;

inline constexpr uint32_t kFsctlGetReparsePoint = 0x000900A8u;
inline constexpr uint32_t kIoctlStorageQueryProperty = 0x002D1400u;

inline constexpr uint32_t kGenericRead = 0x80000000u;
inline constexpr uint32_t kGenericWrite = 0x40000000u;
inline constexpr uint32_t kCreateNew = 1u;
inline constexpr uint32_t kCreateAlways = 2u;
inline constexpr uint32_t kOpenExisting = 3u;
inline constexpr uint32_t kOpenAlways = 4u;
inline constexpr uint32_t kTruncateExisting = 5u;

inline constexpr uint32_t kMoveFileReplaceExisting = 0x00000001u;
inline constexpr uint32_t kMoveFileWriteThrough = 0x00000008u;
inline constexpr uint32_t kFileMapWrite = 0x0002u;
inline constexpr uint32_t kFileMapRead = 0x0004u;

inline constexpr uint32_t kCpUtf8 = 65001u;
inline constexpr uint32_t kCp1252 = 1252u;
inline constexpr uint32_t kCp932 = 932u;
inline constexpr uint32_t kCp936 = 936u;
inline constexpr uint32_t kCp950 = 950u;

// Exact Win64 IO_STATUS_BLOCK (16 bytes)
struct IoStatusBlock64 {
    uint32_t status;      // +0x00
    uint32_t _pad0;       // +0x04
    uint64_t information; // +0x08
};
static_assert(sizeof(IoStatusBlock64) == 16);

// Exact Win64 FILE_RENAME_INFORMATION header (20 bytes before variable FileName[1])
struct FileRenameInformation64 {
    uint8_t replace_if_exists; // +0x00
    uint8_t _pad0[7];          // +0x01
    uint64_t root_directory;   // +0x08
    uint32_t file_name_length; // +0x10 (bytes, NOT guaranteed NUL-terminated!)
    char16_t file_name[1];     // +0x14
};
static_assert(offsetof(FileRenameInformation64, root_directory) == 0x08);
static_assert(offsetof(FileRenameInformation64, file_name_length) == 0x10);
static_assert(offsetof(FileRenameInformation64, file_name) == 0x14);

// Exact Win64 SYSTEM_INFO (48 bytes)
struct SystemInfo64 {
    uint16_t wProcessorArchitecture; // +0x00 (9 = AMD64)
    uint16_t wReserved;              // +0x02
    uint32_t dwPageSize;             // +0x04 (ALWAYS 4096)
    uint64_t lpMinimumApplicationAddress;
    uint64_t lpMaximumApplicationAddress;
    uint64_t dwActiveProcessorMask;
    uint32_t dwNumberOfProcessors;
    uint32_t dwProcessorType;
    uint32_t dwAllocationGranularity; // (ALWAYS 65536)
    uint16_t wProcessorLevel;
    uint16_t wProcessorRevision;
};
static_assert(sizeof(SystemInfo64) == 48);

// Exact Win64 BY_HANDLE_FILE_INFORMATION (52 bytes)
struct ByHandleFileInformation {
    uint32_t dwFileAttributes;
    uint32_t ftCreationTimeLow, ftCreationTimeHigh;
    uint32_t ftLastAccessTimeLow, ftLastAccessTimeHigh;
    uint32_t ftLastWriteTimeLow, ftLastWriteTimeHigh;
    uint32_t dwVolumeSerialNumber;
    uint32_t nFileSizeHigh;
    uint32_t nFileSizeLow;
    uint32_t nNumberOfLinks;
    uint32_t nFileIndexHigh;
    uint32_t nFileIndexLow;
};
static_assert(sizeof(ByHandleFileInformation) == 52);

// ============================================================================
// Active Locale & 5-Codepage Engine (UTF-8 / CP1252 / CP932 / CP936 / CP950)
// ============================================================================
void set_active_locale(const std::string& locale_tag); // "en", "ja", "zh-cn", "zh-tw"
std::string get_active_locale();
uint32_t hle_GetACP() noexcept;
uint32_t hle_GetUserDefaultLCID() noexcept;

// MultiByteToWideChar / WideCharToMultiByte without Bionic 32-bit wchar_t delegation
int32_t hle_MultiByteToWideChar(uint32_t code_page, const char* src, int32_t src_bytes,
                                char16_t* dst, int32_t dst_chars);
int32_t hle_WideCharToMultiByte(uint32_t code_page, const char16_t* src, int32_t src_chars,
                                char* dst, int32_t dst_bytes);

// ============================================================================
// Sandbox Virtual Path Layer (C:\... <-> filesDir, S:\saf\... <-> safShadowRoot)
// ============================================================================
void configure_sandbox_roots(std::string c_drive_root, std::string saf_shadow_root);
std::string resolve_win_path_to_host(const std::string& win_path, bool resolve_existing_case = true);
std::string get_c_drive_root();

// ============================================================================
// Thread LastError (synced to Guest TEB+0x68)
// ============================================================================
uint32_t hle_GetLastError() noexcept;
void hle_SetLastError(uint32_t err) noexcept;

// ============================================================================
// ntdll.dll HLE
// ============================================================================
uint32_t hle_RtlNtStatusToDosError(uint32_t status) noexcept;
uint32_t hle_NtSetInformationFile(uint64_t handle, IoStatusBlock64* iosb, const void* file_info,
                                  uint32_t length, uint32_t info_class);
uint64_t hle_RtlEncodePointer(uint64_t ptr) noexcept;
uint64_t hle_RtlDecodePointer(uint64_t ptr) noexcept;
bool hle_RtlGenRandom(void* buf, uint32_t len) noexcept;
int32_t hle_wine_dbg_get_channel_flags(void* /*channel*/) noexcept;
int32_t hle_wine_dbg_output(const char* str) noexcept;

// ============================================================================
// kernel32.dll / kernelbase.dll Unified KernelCore HLE
// ============================================================================
void hle_GetSystemInfo(SystemInfo64* out_info) noexcept;
uint32_t hle_GetSystemFirmwareTable(uint32_t provider_sig, uint32_t table_id, void* out_buf, uint32_t buf_size);
bool hle_GetProcessAffinityMask(uint64_t* out_proc_mask, uint64_t* out_sys_mask) noexcept;

uint64_t hle_CreateFileW(const char16_t* path, uint32_t access, uint32_t share_mode,
                         uint32_t creation_disp, uint32_t flags_and_attrs = 0);
bool hle_ReadFile(uint64_t handle, void* buf, uint32_t bytes_to_read, uint32_t* out_read,
                  uint64_t overlapped_offset = UINT64_MAX);
bool hle_WriteFile(uint64_t handle, const void* buf, uint32_t bytes_to_write, uint32_t* out_written,
                   uint64_t overlapped_offset = UINT64_MAX);
bool hle_SetFilePointerEx(uint64_t handle, int64_t dist, int64_t* out_new_pos, uint32_t move_method);
bool hle_SetEndOfFile(uint64_t handle);
bool hle_FlushFileBuffers(uint64_t handle);
bool hle_CloseHandle(uint64_t handle);
bool hle_MoveFileExW(const char16_t* existing_path, const char16_t* new_path, uint32_t flags);
bool hle_DeleteFileW(const char16_t* path);
bool hle_GetFileInformationByHandle(uint64_t handle, ByHandleFileInformation* out_info);
bool hle_DeviceIoControl(uint64_t handle, uint32_t ioctl_code, const void* in_buf, uint32_t in_sz,
                         void* out_buf, uint32_t out_sz, uint32_t* out_returned);
// Machine identity v2: the Android host supplies Settings.Secure.ANDROID_ID
// once per process before SAI2 boots. It replaces all volatile build props in
// the synthetic storage serial consumed by SAI2 for its System ID.
bool hle_SetAndroidIdMachineSeed(const std::string& android_id);

// File Mapping (writable files pre-expanded via ftruncate64 before low-39-bit mmap -> zero SIGBUS!)
uint64_t hle_CreateFileMappingW(uint64_t file_handle, uint32_t protect, uint32_t max_size_hi,
                                uint32_t max_size_lo, const char16_t* name);
uint64_t hle_MapViewOfFile(uint64_t mapping_handle, uint32_t desired_access, uint32_t offset_hi,
                           uint32_t offset_lo, size_t bytes_to_map);
bool hle_UnmapViewOfFile(uint64_t base_addr);
bool hle_FlushViewOfFile(uint64_t base_addr, size_t bytes);

// Waitable Timer + Unified WaitObject (CLOCK_MONOTONIC)
uint64_t hle_CreateWaitableTimerW(bool manual_reset, const char16_t* name = nullptr);
bool hle_SetWaitableTimer(uint64_t timer_handle, int64_t due_time_100ns, int32_t period_ms);
uint32_t hle_WaitForSingleObject(uint64_t handle, uint32_t timeout_ms);

// ============================================================================
// advapi32.dll / sechost.dll Virtual Registry & Token/SID + userenv.dll + SAI2 Startup Gates
// ============================================================================
inline constexpr uint64_t kHkeyClassesRoot = 0x80000000ULL;
inline constexpr uint64_t kHkeyCurrentUser = 0x80000001ULL;
inline constexpr uint64_t kHkeyLocalMachine = 0x80000002ULL;
inline constexpr uint32_t kRegSz = 1u;
inline constexpr uint32_t kRegExpandSz = 2u;
inline constexpr uint32_t kRegDword = 4u;

class VirtualRegistry {
public:
    static VirtualRegistry& instance();

    void ensure_default_seeds();
    void sync_fonts_from_font_registry();

    uint32_t open_key_w(uint64_t root_hkey, const char16_t* subkey, uint64_t* out_hkey);
    uint32_t close_key(uint64_t hkey);
    uint32_t set_value_w(uint64_t hkey, const char16_t* value_name, uint32_t type,
                         const void* data, uint32_t cb_data);
    uint32_t query_value_w(uint64_t hkey, const char16_t* value_name, uint32_t* out_type,
                           void* out_data, uint32_t* inout_cb);
    uint32_t enum_value_w(uint64_t hkey, uint32_t index, char16_t* out_name, uint32_t* inout_name_chars,
                          uint32_t* out_type, void* out_data, uint32_t* inout_cb);

private:
    VirtualRegistry() = default;
    void seed_locked();
};

// Token / SID stubs (SAI 2 startup hard gate #4)
bool hle_OpenProcessToken(uint64_t proc_handle, uint32_t desired_access, uint64_t* out_token);
bool hle_GetTokenInformation(uint64_t token, uint32_t info_class, void* out_buf, uint32_t buf_len,
                             uint32_t* out_ret_len);
bool hle_AllocateAndInitializeSid(uint8_t sub_auth_count, uint32_t sa0, uint32_t sa1, uint64_t* out_sid_va);
bool hle_EqualSid(uint64_t sid1_va, uint64_t sid2_va) noexcept;
uint64_t hle_FreeSid(uint64_t sid_va) noexcept;

// userenv.dll minimal HLE (hijack-blocked)
bool hle_GetProfilesDirectoryW(char16_t* out_buf, uint32_t* inout_chars);

// Register all core HLE modules & exports in ModuleManager (idempotent).
void register_core_hle_modules_and_exports();

} // namespace recomp::os
