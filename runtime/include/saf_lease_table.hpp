#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace recomp::dialog {

struct SafLeaseEntry {
    uint64_t lease_id = 0;
    bool is_save = false;
    std::string content_uri;
    std::string display_name;
    std::string shadow_host_path;
    std::string shadow_win_path;
    uint64_t flush_count = 0;
    bool dirty = false;
};

// Host/JNI callback invoked when a shadow file must be written back to its Android content:// URI.
// Returns true on successful writeback, false to trigger rollback / error status.
using SafUriFlushCallback = std::function<bool(const SafLeaseEntry& entry, const std::vector<uint8_t>& bytes)>;

// Host/JNI callback invoked when Guest calls GetOpenFileNameW / GetSaveFileNameW / IFileDialog::Show.
using SafDialogPromptCallback =
    std::function<bool(bool is_save, const std::string& default_name, const std::string& default_ext,
                       std::string& out_win_path)>;

class SafLeaseTable {
public:
    static SafLeaseTable& instance();

    void set_shadow_root(std::string host_shadow_root);
    std::string shadow_root() const;

    void set_flush_callback(SafUriFlushCallback cb);
    void set_dialog_prompt_callback(SafDialogPromptCallback cb);

    // Stage an opened document's bytes into S:\saf\<lease_id>\<display_name> and record lease.
    SafLeaseEntry stage_open_bytes(const std::string& content_uri, const std::string& display_name,
                                   const uint8_t* data, size_t size);

    // Register an empty save shadow target S:\saf\<lease_id>\<display_name> (strips erroneous .bin suffix!).
    SafLeaseEntry register_save_lease(const std::string& content_uri, const std::string& display_name,
                                      const std::string& expected_ext = "");

    // Lookup by normalized Win32 path (case-insensitive) OR host shadow path.
    bool find_by_path(const std::string& win_or_host_path, SafLeaseEntry& out) const;

    // Flush shadow file bytes back to content:// URI (via flush callback).
    // Returns true if path is NOT a SAF lease (no-op) OR if flush succeeded; false on flush failure!
    bool flush_if_leased(const std::string& win_or_host_path);

    // Flush all dirty leases (invoked before controlled locale-switch restart / ExitProcess).
    bool flush_all_dirty();

    // Release lease and delete shadow file.
    bool release_lease(uint64_t lease_id);

    size_t active_lease_count() const;

    // Sanitize Save As display name against Android OEM ROM ".sai2.bin" suffix tampering.
    static std::string sanitize_save_display_name(const std::string& raw_name, const std::string& expected_ext);

    bool invoke_dialog_prompt(bool is_save, const std::string& default_name, const std::string& default_ext,
                              std::string& out_win_path) const;

    void reset_for_tests();

private:
    SafLeaseTable() = default;
    static std::string norm_key(const std::string& s);

    mutable std::mutex mu_;
    std::atomic<uint64_t> next_id_{1ULL};
    std::string shadow_root_ = "/tmp/sai2_saf";
    SafUriFlushCallback flush_cb_;
    SafDialogPromptCallback prompt_cb_;
    std::unordered_map<uint64_t, SafLeaseEntry> by_id_;
    std::unordered_map<std::string, uint64_t> by_win_key_;
    std::unordered_map<std::string, uint64_t> by_host_path_;
};

// Low-39-bit COM IFileDialog / IShellItem & comdlg32 HLE entry points (WP3.3)
struct WinGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};
static_assert(sizeof(WinGuid) == 16);

// {DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}
inline constexpr WinGuid kClsidFileOpenDialog = {
    0xDC1C5A9Cu, 0xE88Au, 0x4DDEu, {0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7}};
// {C0B4E2F3-BA21-4773-8DBA-335EC946EB8B}
inline constexpr WinGuid kClsidFileSaveDialog = {
    0xC0B4E2F3u, 0xBA21u, 0x4773u, {0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B}};

bool guid_equal(const WinGuid& a, const WinGuid& b) noexcept;

// Allocates low-39-bit GuestFileDialog with real low-39-bit Win64 COM vtable slots; returns HRESULT.
int32_t hle_co_create_file_dialog(const WinGuid& clsid, uint64_t* out_ppv);
void* hle_co_task_mem_alloc(size_t bytes) noexcept;
void hle_co_task_mem_free(void* ptr) noexcept;

// Direct host-callable helpers mirroring Win64 COM vtable slots (for C++ tests & HLE thunks)
uint64_t get_file_dialog_vtbl_va() noexcept;
uint64_t get_shell_item_vtbl_va() noexcept;
int32_t invoke_file_dialog_set_default_ext(uint64_t obj_va, const char16_t* ext);
int32_t invoke_file_dialog_set_file_name(uint64_t obj_va, const char16_t* name);
int32_t invoke_file_dialog_show(uint64_t obj_va, uint64_t hwnd_owner);
int32_t invoke_file_dialog_get_result(uint64_t obj_va, uint64_t* out_shell_item_va);
int32_t invoke_shell_item_get_display_name(uint64_t item_va, uint32_t sigdn, uint64_t* out_ppsz_va);
uint32_t invoke_com_release(uint64_t obj_va);

struct OpenFileNameW64 {
    uint32_t lStructSize;       // +0x00
    uint32_t _pad0;             // +0x04
    uint64_t hwndOwner;         // +0x08
    uint64_t hInstance;         // +0x10
    uint64_t lpstrFilter;       // +0x18
    uint64_t lpstrCustomFilter; // +0x20
    uint32_t nMaxCustFilter;    // +0x28
    uint32_t nFilterIndex;      // +0x2C
    uint64_t lpstrFile;         // +0x30
    uint32_t nMaxFile;          // +0x38
    uint32_t _pad1;             // +0x3C
    uint64_t lpstrFileTitle;    // +0x40
    uint32_t nMaxFileTitle;     // +0x48
    uint32_t _pad2;             // +0x4C
    uint64_t lpstrInitialDir;   // +0x50
    uint64_t lpstrTitle;        // +0x58
    uint32_t Flags;             // +0x60
    uint16_t nFileOffset;       // +0x64
    uint16_t nFileExtension;    // +0x66
    uint64_t lpstrDefExt;       // +0x68
    uint64_t lCustData;         // +0x70
    uint64_t lpfnHook;          // +0x78 (OFNHOOKPROC / LPOFNHOOKPROC)
    uint64_t lpTemplateName;    // +0x80
    uint64_t pvReserved;        // +0x88
    uint32_t dwReserved;        // +0x90
    uint32_t FlagsEx;           // +0x94
};
static_assert(sizeof(OpenFileNameW64) == 152);

int32_t hle_GetOpenFileNameW(OpenFileNameW64* ofn);
int32_t hle_GetSaveFileNameW(OpenFileNameW64* ofn);

} // namespace recomp::dialog
