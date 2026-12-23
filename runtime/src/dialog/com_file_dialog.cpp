// Unified Win32 comdlg32 + low-39-bit Win64 COM IFileDialog / IShellItem backend (WP3.3).

#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "module_manager.hpp"
#include "recomp_helpers.hpp"
#include "saf_lease_table.hpp"
#include "user32_queue.hpp"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace recomp::dialog {

namespace {

inline constexpr int32_t kSOk = 0;
inline constexpr int32_t kEFail = static_cast<int32_t>(0x80004005u);
inline constexpr int32_t kEInvalidArg = static_cast<int32_t>(0x80070057u);
inline constexpr int32_t kEOutOfMemory = static_cast<int32_t>(0x8007000Eu);
inline constexpr int32_t kErrorCancelledHr = static_cast<int32_t>(0x800704C7u);

enum class ComObjKind : uint32_t {
    FileDialog = 1,
    ShellItem = 2,
};

struct GuestShellItem {
    uint64_t vtbl_ptr; // +0x00 (low-39-bit vtable array)
    ComObjKind kind;   // +0x08
    int32_t ref_count; // +0x0C
    char win_path[1024];
};

struct GuestFileDialog {
    uint64_t vtbl_ptr; // +0x00 (low-39-bit vtable array)
    ComObjKind kind;   // +0x08
    int32_t ref_count; // +0x0C
    bool is_save;
    char default_name[260];
    char default_ext[32];
    GuestShellItem* result_item;
};

// Low-39-bit COM vtable slot arrays (allocated lazily inside GuestHeapManager)
std::once_flag g_vtbl_once;
uint64_t g_file_dialog_vtbl_va = 0;
uint64_t g_shell_item_vtbl_va = 0;

void thunk_com_qi(CPUContext* ctx) {
    // IUnknown::QueryInterface(this=rcx, riid=rdx, ppv=r8)
    const uint64_t self_va = ctx->gpr[1];
    const uint64_t ppv_va = ctx->gpr[8];
    if (!self_va || !ppv_va) {
        ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(kEInvalidArg));
        return;
    }
    auto* hdr = reinterpret_cast<GuestShellItem*>(static_cast<uintptr_t>(self_va));
    hdr->ref_count++;
    recomp::mem_w<uint64_t>(ppv_va, self_va);
    ctx->gpr[0] = 0ULL; // S_OK
}

void thunk_com_addref(CPUContext* ctx) {
    auto* hdr = reinterpret_cast<GuestShellItem*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = hdr ? static_cast<uint64_t>(++hdr->ref_count) : 0ULL;
}

void thunk_com_release(CPUContext* ctx) {
    ctx->gpr[0] = invoke_com_release(ctx->gpr[1]);
}

void thunk_com_noop_ok(CPUContext* ctx) {
    ctx->gpr[0] = 0ULL; // S_OK
}

void thunk_fd_show(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
        invoke_file_dialog_show(ctx->gpr[1], ctx->gpr[2])));
}

void thunk_fd_set_file_name(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(invoke_file_dialog_set_file_name(
        ctx->gpr[1], reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[2])))));
}

void thunk_fd_get_result(CPUContext* ctx) {
    uint64_t item_va = 0;
    const int32_t hr = invoke_file_dialog_get_result(ctx->gpr[1], &item_va);
    if (hr == kSOk && ctx->gpr[2] != 0) {
        recomp::mem_w<uint64_t>(ctx->gpr[2], item_va);
    }
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(hr));
}

void thunk_fd_set_def_ext(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(invoke_file_dialog_set_default_ext(
        ctx->gpr[1], reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[2])))));
}

void thunk_si_get_display_name(CPUContext* ctx) {
    uint64_t ppsz_va = 0;
    const int32_t hr = invoke_shell_item_get_display_name(
        ctx->gpr[1], static_cast<uint32_t>(ctx->gpr[2]), &ppsz_va);
    if (hr == kSOk && ctx->gpr[8] != 0) {
        recomp::mem_w<uint64_t>(ctx->gpr[8], ppsz_va);
    }
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(hr));
}

void init_com_vtables() {
    std::call_once(g_vtbl_once, []() {
        auto& mm = recomp::ldr::ModuleManager::instance();
        const uint64_t s_qi = mm.register_hle_export("recomp_saf_com.dll", "IUnknown_QueryInterface", &thunk_com_qi);
        const uint64_t s_ar = mm.register_hle_export("recomp_saf_com.dll", "IUnknown_AddRef", &thunk_com_addref);
        const uint64_t s_rl = mm.register_hle_export("recomp_saf_com.dll", "IUnknown_Release", &thunk_com_release);
        const uint64_t s_ok = mm.register_hle_export("recomp_saf_com.dll", "IFileDialog_NoopOk", &thunk_com_noop_ok);
        const uint64_t s_show = mm.register_hle_export("recomp_saf_com.dll", "IFileDialog_Show", &thunk_fd_show);
        const uint64_t s_setfn =
            mm.register_hle_export("recomp_saf_com.dll", "IFileDialog_SetFileName", &thunk_fd_set_file_name);
        const uint64_t s_getres =
            mm.register_hle_export("recomp_saf_com.dll", "IFileDialog_GetResult", &thunk_fd_get_result);
        const uint64_t s_setext =
            mm.register_hle_export("recomp_saf_com.dll", "IFileDialog_SetDefaultExtension", &thunk_fd_set_def_ext);
        const uint64_t s_disp =
            mm.register_hle_export("recomp_saf_com.dll", "IShellItem_GetDisplayName", &thunk_si_get_display_name);

        // Allocate vtable arrays strictly in low-39-bit no-TBI Guest heap
        auto* fd_vtbl = static_cast<uint64_t*>(recomp::mem::hle_calloc(27, sizeof(uint64_t)));
        if (fd_vtbl) {
            for (int i = 0; i < 27; ++i) fd_vtbl[i] = s_ok;
            fd_vtbl[0] = s_qi;
            fd_vtbl[1] = s_ar;
            fd_vtbl[2] = s_rl;
            fd_vtbl[3] = s_show;   // IModalWindow::Show
            fd_vtbl[15] = s_setfn; // IFileDialog::SetFileName
            fd_vtbl[20] = s_getres;// IFileDialog::GetResult
            fd_vtbl[22] = s_setext;// IFileDialog::SetDefaultExtension
            g_file_dialog_vtbl_va = reinterpret_cast<uintptr_t>(fd_vtbl);
        }

        auto* si_vtbl = static_cast<uint64_t*>(recomp::mem::hle_calloc(8, sizeof(uint64_t)));
        if (si_vtbl) {
            for (int i = 0; i < 8; ++i) si_vtbl[i] = s_ok;
            si_vtbl[0] = s_qi;
            si_vtbl[1] = s_ar;
            si_vtbl[2] = s_rl;
            si_vtbl[5] = s_disp; // IShellItem::GetDisplayName
            g_shell_item_vtbl_va = reinterpret_cast<uintptr_t>(si_vtbl);
        }
    });
}

std::string extract_filter_ext(uint64_t lpstr_filter, uint32_t filter_index) {
    if (!lpstr_filter) return {};
    const auto* p = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(lpstr_filter));
    const uint32_t target = filter_index == 0u ? 1u : filter_index;
    for (uint32_t idx = 1u; ; ++idx) {
        if (*p == 0) break; // double-NUL end
        while (*p != 0) ++p; // skip display label
        ++p;
        if (*p == 0) break; // malformed pair
        const char16_t* pat_start = p;
        while (*p != 0) ++p;
        if (idx == target) {
            std::string pat = io::utf16_to_utf8(pat_start);
            const size_t semi = pat.find(';');
            if (semi != std::string::npos) pat.resize(semi);
            const size_t dot = pat.find_last_of('.');
            if (dot != std::string::npos && dot + 1 < pat.size()) {
                std::string ext = pat.substr(dot + 1);
                if (ext != "*" && ext.find_first_of("*?\\/") == std::string::npos) {
                    return "." + ext;
                }
            }
            return {};
        }
        ++p;
    }
    return {};
}

int32_t run_common_file_dialog(OpenFileNameW64* ofn, bool is_save) {
    if (!ofn || !ofn->lpstrFile || ofn->nMaxFile == 0) return 0;
    const std::string def_name =
        io::utf16_to_utf8(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ofn->lpstrFile)));
    std::string def_ext;
    if (ofn->lpstrDefExt) {
        const std::string raw =
            io::utf16_to_utf8(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ofn->lpstrDefExt)));
        if (!raw.empty()) def_ext = (raw[0] == '.') ? raw : ("." + raw);
    }
    if (def_ext.empty()) {
        def_ext = extract_filter_ext(ofn->lpstrFilter, ofn->nFilterIndex);
    }
    std::string chosen_win_path;
    const bool ok = SafLeaseTable::instance().invoke_dialog_prompt(is_save, def_name, def_ext, chosen_win_path);
    // Invalidate owner window on return from modal SAF dialog so canvas never stays black (Appendix I.3.1)!
    if (ofn->hwndOwner != 0) {
        recomp::gui::WindowManager::instance().invalidate_rect(ofn->hwndOwner, nullptr);
    }
    if (!ok) return 0;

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

} // namespace

bool guid_equal(const WinGuid& a, const WinGuid& b) noexcept {
    return std::memcmp(&a, &b, sizeof(WinGuid)) == 0;
}

uint64_t get_file_dialog_vtbl_va() noexcept {
    init_com_vtables();
    return g_file_dialog_vtbl_va;
}

uint64_t get_shell_item_vtbl_va() noexcept {
    init_com_vtables();
    return g_shell_item_vtbl_va;
}

void* hle_co_task_mem_alloc(size_t bytes) noexcept {
    return recomp::mem::hle_malloc(bytes);
}

void hle_co_task_mem_free(void* ptr) noexcept {
    recomp::mem::hle_free(ptr);
}

int32_t hle_co_create_file_dialog(const WinGuid& clsid, uint64_t* out_ppv) {
    if (!out_ppv) return kEInvalidArg;
    const bool is_open = guid_equal(clsid, kClsidFileOpenDialog);
    const bool is_save = guid_equal(clsid, kClsidFileSaveDialog);
    if (!is_open && !is_save) {
        return static_cast<int32_t>(0x80040154u); // REGDB_E_CLASSNOTREG
    }
    init_com_vtables();
    auto* fd = static_cast<GuestFileDialog*>(recomp::mem::hle_calloc(1, sizeof(GuestFileDialog)));
    if (!fd) return kEOutOfMemory;
    fd->vtbl_ptr = g_file_dialog_vtbl_va;
    fd->kind = ComObjKind::FileDialog;
    fd->ref_count = 1;
    fd->is_save = is_save;
    *out_ppv = reinterpret_cast<uintptr_t>(fd);
    return kSOk;
}

int32_t invoke_file_dialog_set_default_ext(uint64_t obj_va, const char16_t* ext) {
    auto* self = reinterpret_cast<GuestFileDialog*>(static_cast<uintptr_t>(obj_va));
    if (!self || self->kind != ComObjKind::FileDialog) return kEInvalidArg;
    const std::string u8 = ext ? io::utf16_to_utf8(ext) : "";
    std::strncpy(self->default_ext, u8.c_str(), sizeof(self->default_ext) - 1);
    self->default_ext[sizeof(self->default_ext) - 1] = '\0';
    return kSOk;
}

int32_t invoke_file_dialog_set_file_name(uint64_t obj_va, const char16_t* name) {
    auto* self = reinterpret_cast<GuestFileDialog*>(static_cast<uintptr_t>(obj_va));
    if (!self || self->kind != ComObjKind::FileDialog) return kEInvalidArg;
    const std::string u8 = name ? io::utf16_to_utf8(name) : "";
    std::strncpy(self->default_name, u8.c_str(), sizeof(self->default_name) - 1);
    self->default_name[sizeof(self->default_name) - 1] = '\0';
    return kSOk;
}

int32_t invoke_file_dialog_show(uint64_t obj_va, uint64_t hwnd_owner) {
    auto* self = reinterpret_cast<GuestFileDialog*>(static_cast<uintptr_t>(obj_va));
    if (!self || self->kind != ComObjKind::FileDialog) return kEInvalidArg;
    std::string chosen;
    const bool ok = SafLeaseTable::instance().invoke_dialog_prompt(
        self->is_save, self->default_name, self->default_ext, chosen);
    if (hwnd_owner != 0) {
        recomp::gui::WindowManager::instance().invalidate_rect(hwnd_owner, nullptr);
    }
    if (!ok) return kErrorCancelledHr;

    auto* item = static_cast<GuestShellItem*>(recomp::mem::hle_calloc(1, sizeof(GuestShellItem)));
    if (!item) return kEOutOfMemory;
    item->vtbl_ptr = get_shell_item_vtbl_va();
    item->kind = ComObjKind::ShellItem;
    item->ref_count = 1;
    std::strncpy(item->win_path, chosen.c_str(), sizeof(item->win_path) - 1);
    self->result_item = item;
    return kSOk;
}

int32_t invoke_file_dialog_get_result(uint64_t obj_va, uint64_t* out_shell_item_va) {
    auto* self = reinterpret_cast<GuestFileDialog*>(static_cast<uintptr_t>(obj_va));
    if (!self || self->kind != ComObjKind::FileDialog || !out_shell_item_va || !self->result_item) {
        return kEFail;
    }
    self->result_item->ref_count++;
    *out_shell_item_va = reinterpret_cast<uintptr_t>(self->result_item);
    return kSOk;
}

int32_t invoke_shell_item_get_display_name(uint64_t item_va, uint32_t /*sigdn*/, uint64_t* out_ppsz_va) {
    auto* self = reinterpret_cast<GuestShellItem*>(static_cast<uintptr_t>(item_va));
    if (!self || self->kind != ComObjKind::ShellItem || !out_ppsz_va) return kEInvalidArg;
    const std::u16string w = io::utf8_to_utf16(self->win_path);
    const size_t bytes = (w.size() + 1) * sizeof(char16_t);
    auto* buf = static_cast<char16_t*>(hle_co_task_mem_alloc(bytes));
    if (!buf) return kEOutOfMemory;
    std::memcpy(buf, w.data(), w.size() * sizeof(char16_t));
    buf[w.size()] = 0;
    *out_ppsz_va = reinterpret_cast<uintptr_t>(buf);
    return kSOk;
}

uint32_t invoke_com_release(uint64_t obj_va) {
    if (obj_va == 0) return 0;
    auto* hdr = reinterpret_cast<GuestShellItem*>(static_cast<uintptr_t>(obj_va));
    const int32_t next = --hdr->ref_count;
    if (next <= 0) {
        if (hdr->kind == ComObjKind::FileDialog) {
            auto* fd = reinterpret_cast<GuestFileDialog*>(hdr);
            if (fd->result_item) {
                invoke_com_release(reinterpret_cast<uintptr_t>(fd->result_item));
                fd->result_item = nullptr;
            }
        }
        recomp::mem::hle_free(hdr);
        return 0;
    }
    return static_cast<uint32_t>(next);
}

int32_t hle_GetOpenFileNameW(OpenFileNameW64* ofn) {
    return run_common_file_dialog(ofn, false);
}

int32_t hle_GetSaveFileNameW(OpenFileNameW64* ofn) {
    return run_common_file_dialog(ofn, true);
}

} // namespace recomp::dialog
