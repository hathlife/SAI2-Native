#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "recomp_helpers.hpp"

#include <cstdint>
#include <cstring>
#include <string>

namespace recomp::dialog {

extern bool blocking_invoke_android_saf(bool is_save, const std::string& default_name, const std::string& default_ext,
                                        std::string& out_win_path);
extern uint64_t get_shell_item_vtbl_va() noexcept;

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
};

static int32_t run_common_file_dialog(OpenFileNameW64* ofn, bool is_save) {
    if (!ofn || !ofn->lpstrFile || ofn->nMaxFile == 0) return 0;
    const std::string def_name =
        io::utf16_to_utf8(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ofn->lpstrFile)));
    const std::string def_ext =
        ofn->lpstrDefExt
            ? ("." + io::utf16_to_utf8(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ofn->lpstrDefExt))))
            : "";
    std::string chosen_win_path;
    if (!blocking_invoke_android_saf(is_save, def_name, def_ext, chosen_win_path)) {
        return 0;
    }
    const std::u16string wpath = io::utf8_to_utf16(chosen_win_path);
    if (wpath.size() + 1 > ofn->nMaxFile) return 0;
    auto* dst = reinterpret_cast<char16_t*>(static_cast<uintptr_t>(ofn->lpstrFile));
    std::memcpy(dst, wpath.data(), wpath.size() * sizeof(char16_t));
    dst[wpath.size()] = 0;

    const size_t slash = wpath.find_last_of(u"\\/");
    const size_t dot = wpath.find_last_of(u'.');
    ofn->nFileOffset = static_cast<uint16_t>(slash == std::u16string::npos ? 0 : slash + 1);
    ofn->nFileExtension =
        static_cast<uint16_t>((dot != std::u16string::npos && dot > ofn->nFileOffset) ? dot + 1 : 0);
    return 1;
}

int32_t hle_GetOpenFileNameW(OpenFileNameW64* ofn) {
    return run_common_file_dialog(ofn, false);
}

int32_t hle_GetSaveFileNameW(OpenFileNameW64* ofn) {
    return run_common_file_dialog(ofn, true);
}

struct GuestShellItem {
    uint64_t vtbl_ptr;
    int32_t ref_count;
    char win_path[1024];
};

struct GuestFileDialog {
    uint64_t vtbl_ptr;
    int32_t ref_count;
    bool is_save;
    char default_name[260];
    char default_ext[32];
    GuestShellItem* result_item;
};

int32_t com_ShellItem_GetDisplayName(GuestShellItem* self, uint32_t /*sigdn*/, uint64_t* out_ppsz) {
    if (!self || !out_ppsz) return static_cast<int32_t>(0x80070057u);
    const std::u16string w = io::utf8_to_utf16(self->win_path);
    const size_t bytes = (w.size() + 1) * sizeof(char16_t);
    auto* buf = static_cast<char16_t*>(mem::hle_malloc(bytes));
    if (!buf) return static_cast<int32_t>(0x8007000Eu);
    std::memcpy(buf, w.data(), w.size() * sizeof(char16_t));
    buf[w.size()] = 0;
    *out_ppsz = reinterpret_cast<uintptr_t>(buf);
    return 0;
}

int32_t com_FileDialog_Show(GuestFileDialog* self, uint64_t /*hwnd_owner*/) {
    if (!self) return static_cast<int32_t>(0x80070057u);
    std::string chosen;
    if (!blocking_invoke_android_saf(self->is_save, self->default_name, self->default_ext, chosen)) {
        return static_cast<int32_t>(0x800704C7u);
    }
    auto* item = static_cast<GuestShellItem*>(mem::hle_calloc(1, sizeof(GuestShellItem)));
    if (!item) return static_cast<int32_t>(0x8007000Eu);
    item->vtbl_ptr = get_shell_item_vtbl_va();
    item->ref_count = 1;
    std::strncpy(item->win_path, chosen.c_str(), sizeof(item->win_path) - 1);
    self->result_item = item;
    return 0;
}

int32_t com_FileDialog_GetResult(GuestFileDialog* self, uint64_t* out_ppsi) {
    if (!self || !out_ppsi || !self->result_item) return static_cast<int32_t>(0x80004005u);
    self->result_item->ref_count++;
    *out_ppsi = reinterpret_cast<uintptr_t>(self->result_item);
    return 0;
}

} // namespace recomp::dialog
