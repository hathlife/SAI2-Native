// WP3.4 verification suite covering ALL 7 Appendix I.4 acceptance criteria:
//  Bit 0: Multi-module LoadLibraryW/A (cyclic A<->B, DllMain once, Export Forwarders, Ordinals #2/#6,
//         cross-DLL .pdata unwind registration, FreeLibrary detach, Wine version.dll Forwarder, userenv block)
//  Bit 1: SAF open .sai2 (shadow staging S:\saf\<id>\artwork.sai2, GetOpenFileNameW + invalidate_rect, st_ino)
//  Bit 2: SAF save .sai2 (strip .sai2.bin tampering, close flush, MoveFileExW atomic replace, failure rollback)
//  Bit 3: Low-39-bit COM IFileDialog / IShellItem (zero TBI on obj/vtbl/ppsz, locked over Wine ole32)
//  Bit 4: All 9 SAI 2 startup hard gates (GetSystemInfo 4K/64K, Win10, ADVAPI32 Token/SID, SMBIOS RSMB
//         double-NUL, OleInitialize, ntdll exports, User Shell Folders + userenv, OLEAUT32 #2/#6 + Fonts)
//  Bit 5: ntdll/KernelCore Android Native semantics (open-handle NtSetInformationFile rename Replace=0/1 +
//         continued IO + SAF flush, writable CreateFileMappingW ftruncate64 pre-expand zero SIGBUS,
//         clean-room line-preserving INI HLE, WaitableTimer, DeviceIoControl)
//  Bit 6: Four-language switching (en/ja/zh-cn/zh-tw: sai2.ini [locale] override, 5 codepages,
//         .lpk SHA-256 match live recompiled ARM64 .rdata pointer override + SHA-256 mismatch safe fallback)

#include "application_runtime.hpp"
#include "font_registry.hpp"
#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "lpk_patcher.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "private_profile_ini.hpp"
#include "recomp_helpers.hpp"
#include "saf_lease_table.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"
#include "win32_window_styles.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

extern thread_local recomp::CPUContext* t_current_ctx;
extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);

using namespace recomp::dialog;
using namespace recomp::gui;
using namespace recomp::i18n;
using namespace recomp::ldr;
using namespace recomp::os;

namespace {

std::string g_asset_dir;

struct ScopedGuestStack {
    uint64_t stack_base = 0;
    uint64_t teb_va = 0;
    recomp::CPUContext ctx{};

    ScopedGuestStack() {
        auto& vma = recomp::mem::GuestVmaManager::instance();
        stack_base = vma.virtual_alloc(0, 256u * 1024u, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                       recomp::mem::kPageReadWrite);
        teb_va = vma.virtual_alloc(0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                   recomp::mem::kPageReadWrite);
        const uint64_t top = stack_base + 256u * 1024u;
        recomp::mem_w<uint64_t>(teb_va + 0x08ULL, top);
        recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
        recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);
        ctx.gpr[4] = top - 0x48ULL;
        ctx.gs_base = teb_va;
        t_current_ctx = &ctx;
    }

    ~ScopedGuestStack() {
        t_current_ctx = nullptr;
        auto& vma = recomp::mem::GuestVmaManager::instance();
        if (stack_base) vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
    }
};

// ============================================================================
// Gate 1: Multi-module LoadLibraryW/A (cyclic A<->B, Forwarders, Ordinals, Wine version.dll)
// ============================================================================
bool test_gate1_multimodule_and_wine_version() {
    auto& mm = ModuleManager::instance();
    mm.reset_dynamic_modules_for_tests();
    ScopedGuestStack guest_env;

    // 1. Verify userenv.dll hijack blocking (always HleBuiltin, never loads disk hijack binary)
    if (!mm.is_hijack_blocked("userenv.dll")) {
        std::fprintf(stderr, "[P3-G1] FAIL: userenv.dll not hijack-blocked\n");
        return false;
    }
    const uint64_t h_userenv = mm.load_library_a("C:\\Program Files\\SAI2\\userenv.dll");
    const uint64_t p_prof = mm.get_proc_address(h_userenv, "GetProfilesDirectoryW");
    if (h_userenv == 0 || p_prof == 0 || (h_userenv >> 39) != 0) {
        std::fprintf(stderr, "[P3-G1] FAIL: userenv.dll HLE resolution failed\n");
        return false;
    }

    // 2. Verify kernelbase.dll / api-ms-win-core-* unified routing to KernelCore
    const uint64_t h_k32 = mm.load_library_a("kernel32.dll");
    const uint64_t h_kbase = mm.load_library_a("kernelbase.dll");
    const uint64_t h_apiset = mm.load_library_a("api-ms-win-core-file-l1-2-0.dll");
    if (h_k32 == 0 || h_k32 != h_kbase || h_k32 != h_apiset) {
        std::fprintf(stderr, "[P3-G1] FAIL: kernelbase/api-set routing mismatch\n");
        return false;
    }

    // 3. Load real lifted cyclic DLL pair (mod_a.dll <-> mod_b.dll) + real Wine 12.0-rc3 version.dll!
    if (g_asset_dir.empty()) {
        std::fprintf(stderr, "[P3-G1] FAIL: asset dir not provided\n");
        return false;
    }

    mm.register_recompiled_source(
        "mod_a.dll", RegisteredRecompSource{g_asset_dir + "/mod_a.dll", "C:\\Program Files\\SAI2\\mod_a.dll",
                                            nullptr, g_asset_dir + "/librecomp_mod_a.so"});
    mm.register_recompiled_source(
        "mod_b.dll", RegisteredRecompSource{g_asset_dir + "/mod_b.dll", "C:\\Program Files\\SAI2\\mod_b.dll",
                                            nullptr, g_asset_dir + "/librecomp_mod_b.so"});
    mm.register_recompiled_source(
        "version.dll", RegisteredRecompSource{g_asset_dir + "/version.dll", "C:\\Windows\\System32\\version.dll",
                                              nullptr, g_asset_dir + "/librecomp_wine_version.so"});

    const uint64_t hA = mm.load_library_a("mod_a.dll");
    const uint64_t hB = mm.get_module_handle_a("mod_b.dll");
    if (hA == 0 || hB == 0 || (hA >> 39) != 0 || (hB >> 39) != 0) {
        std::fprintf(stderr, "[P3-G1] FAIL: cyclic mod_a/mod_b load failed (hA=0x%llx hB=0x%llx)\n",
                     static_cast<unsigned long long>(hA), static_cast<unsigned long long>(hB));
        return false;
    }

    // Verify DllMain fired STRICTLY ONCE per module despite cyclic A <-> B!
    const uint64_t fn_att_a = mm.get_proc_address(hA, "a_get_attach_count");
    const uint64_t fn_att_b = mm.get_proc_address(hB, "b_get_attach_count");
    const uint64_t att_a = call_guest_from_host(fn_att_a, 0, 0, 0, 0);
    const uint64_t att_b = call_guest_from_host(fn_att_b, 0, 0, 0, 0);
    if (att_a != 1ULL || att_b != 1ULL) {
        std::fprintf(stderr, "[P3-G1] FAIL: DllMain attach count wrong (a=%llu b=%llu)\n",
                     static_cast<unsigned long long>(att_a), static_cast<unsigned long long>(att_b));
        return false;
    }

    // Cross-DLL cyclic call: a_call_b_sum(20, 5) -> b_add(20, 5) [-> a_ping_base(20)+5 = 125] + b_attach(1) = 126
    const uint64_t fn_sum = mm.get_proc_address(hA, "a_call_b_sum");
    const uint64_t sum_res = call_guest_from_host(fn_sum, 20, 5, 0, 0);
    if (sum_res != 126ULL) {
        std::fprintf(stderr, "[P3-G1] FAIL: cyclic cross-DLL call expected 126, got %llu\n",
                     static_cast<unsigned long long>(sum_res));
        return false;
    }

    // Export Forwarder by name (mod_a!fwd_add -> mod_b!b_add): 10 + 100 + 7 = 117
    const uint64_t fn_fwd = mm.get_proc_address(hA, "fwd_add");
    const uint64_t fwd_res = call_guest_from_host(fn_fwd, 10, 7, 0, 0);
    if (fwd_res != 117ULL) {
        std::fprintf(stderr, "[P3-G1] FAIL: Export Forwarder expected 117, got %llu\n",
                     static_cast<unsigned long long>(fwd_res));
        return false;
    }

    // Export by Ordinal (#2 -> v*7) & Export Forwarder by Ordinal (mod_a!fwd_ord6 -> mod_b!#6 -> v^0x5A5A)
    const uint64_t fn_ord2 = mm.get_proc_address(hB, reinterpret_cast<const char*>(static_cast<uintptr_t>(2)));
    const uint64_t fn_fwd_ord6 = mm.get_proc_address(hA, "fwd_ord6");
    if (call_guest_from_host(fn_ord2, 6, 0, 0, 0) != 42ULL ||
        call_guest_from_host(fn_fwd_ord6, 0x0F0F, 0, 0, 0) != (0x0F0FULL ^ 0x5A5AULL)) {
        std::fprintf(stderr, "[P3-G1] FAIL: ordinal / forwarder-ordinal call mismatch\n");
        return false;
    }

    // Cross-DLL .pdata registration verification (both mod_a and mod_b discoverable by RtlLookupFunctionEntry!)
    const auto* pm_a = recomp::eh::find_module_by_pc(fn_sum);
    const auto* pm_b = recomp::eh::find_module_by_pc(fn_fwd);
    if (!pm_a || !pm_b || pm_a->base == pm_b->base || pm_a->pdata_size == 0 || pm_b->pdata_size == 0) {
        std::fprintf(stderr, "[P3-G1] FAIL: cross-DLL .pdata registration missing\n");
        return false;
    }

    // Load real controlled-LLVM Wine 12.0-rc3 version.dll & verify Export Forwarder -> kernel32.VerLanguageNameW!
    const uint64_t hVer = mm.load_library_a("version.dll");
    if (hVer == 0 || (hVer >> 39) != 0) {
        std::fprintf(stderr, "[P3-G1] FAIL: real Wine version.dll load failed\n");
        return false;
    }
    const uint64_t p_ver_lang = mm.get_proc_address(hVer, "VerLanguageNameW");
    if (p_ver_lang == 0) {
        std::fprintf(stderr, "[P3-G1] FAIL: Wine version.dll Forwarder VerLanguageNameW unresolved\n");
        return false;
    }
    // Invoke forwarded HLE stub directly through dispatch_indirect!
    auto* lang_buf = static_cast<char16_t*>(recomp::mem::hle_calloc(64, sizeof(char16_t)));
    guest_env.ctx.gpr[4] -= 8ULL;
    recomp::mem_w<uint64_t>(guest_env.ctx.gpr[4], 0xBEE8ULL);
    guest_env.ctx.gpr[1] = 0x0409ULL;
    guest_env.ctx.gpr[2] = reinterpret_cast<uintptr_t>(lang_buf);
    guest_env.ctx.gpr[8] = 64ULL;
    recomp::dispatch_indirect(&guest_env.ctx, p_ver_lang);
    const std::string lang_str = recomp::io::utf16_to_utf8(lang_buf);
    recomp::mem::hle_free(lang_buf);
    if (lang_str.find("English") == std::string::npos) {
        std::fprintf(stderr, "[P3-G1] FAIL: Wine VerLanguageNameW forwarder returned '%s'\n", lang_str.c_str());
        return false;
    }

    // FreeLibrary ref-count & clean unload
    const uint64_t hA2 = mm.load_library_a("mod_a.dll");
    if (hA2 != hA || !mm.free_library(hA2) || mm.get_module_handle_a("mod_a.dll") != hA) {
        std::fprintf(stderr, "[P3-G1] FAIL: FreeLibrary ref-count mismatch\n");
        return false;
    }
    mm.free_library(hVer);
    mm.reset_dynamic_modules_for_tests();
    std::printf("[P3-G1] cyclic=ok dllmain=(1,1) fwd=117 ord2=42 wine_ver_fwd='%s' pdata=2 ok=true\n",
                lang_str.c_str());
    return true;
}

// ============================================================================
// Gate 2 & Gate 3: SAF Open/Save .sai2, .bin Sanitization, Atomic Replace & Rollback
// ============================================================================
bool test_gate2_and_gate3_saf_open_save(bool& out_g2, bool& out_g3) {
    out_g2 = false;
    out_g3 = false;

    auto& saf = SafLeaseTable::instance();
    saf.reset_for_tests();
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.register_class_w(u"SafOwner", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SafOwner", u"SAI2", recomp::win32::kWsVisible, 0, 0, 800, 600, 0);
    wm.validate_rect(hwnd, nullptr);

    // ---- Gate 2: SAF Open .sai2 (shadow staging + GetOpenFileNameW + st_ino + repaint) ----
    const std::string sai2_magic = "SAI-CANVAS-TYPE0\x01\x02\x03\x04LAYERS=4";
    const auto open_lease = saf.stage_open_bytes(
        "content://com.android.externalstorage.documents/document/primary%3Aartwork.sai2",
        "artwork.sai2", reinterpret_cast<const uint8_t*>(sai2_magic.data()), sai2_magic.size());

    saf.set_dialog_prompt_callback(
        [&](bool is_save, const std::string& /*def_name*/, const std::string& /*def_ext*/, std::string& out_win) {
            if (!is_save) {
                out_win = open_lease.shadow_win_path;
                return true;
            }
            return false;
        });

    auto* path_buf = static_cast<char16_t*>(recomp::mem::hle_calloc(260, sizeof(char16_t)));
    OpenFileNameW64 ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFile = reinterpret_cast<uintptr_t>(path_buf);
    ofn.nMaxFile = 260;
    if (hle_GetOpenFileNameW(&ofn) != 1 || ofn.nFileOffset == 0 || ofn.nFileExtension == 0) {
        std::fprintf(stderr, "[P3-G2] FAIL: GetOpenFileNameW failed\n");
        return false;
    }

    // Verify WM_PAINT invalidated on hwndOwner so canvas never stays black after dialog!
    WinMsg64 paint_msg{};
    const bool got_paint = wm.fetch_message(&paint_msg, hwnd, kWmPaint, kWmPaint, false, true);

    const uint64_t hf = hle_CreateFileW(path_buf, kGenericRead, 0, kOpenExisting);
    std::string read_back(sai2_magic.size(), '\0');
    uint32_t nread = 0;
    ByHandleFileInformation fi{};
    const bool r_ok = (hf != recomp::io::kInvalidHandleValue) &&
                      hle_ReadFile(hf, read_back.data(), static_cast<uint32_t>(read_back.size()), &nread) &&
                      hle_GetFileInformationByHandle(hf, &fi);
    hle_CloseHandle(hf);
    const uint64_t file_ino = (static_cast<uint64_t>(fi.nFileIndexHigh) << 32) | fi.nFileIndexLow;
    if (!got_paint || !r_ok || nread != sai2_magic.size() || read_back != sai2_magic || file_ino == 0) {
        std::fprintf(stderr, "[P3-G2] FAIL: open readback/paint/ino check failed\n");
        return false;
    }
    out_g2 = true;
    std::printf("[P3-G2] saf_open='%s' bytes=%u ino=0x%llx repaint=true ok=true\n",
                open_lease.shadow_win_path.c_str(), nread, static_cast<unsigned long long>(file_ino));

    // ---- Gate 3: SAF Save .sai2 (strip .bin, direct flush, MoveFileExW atomic replace, rollback) ----
    if (SafLeaseTable::sanitize_save_display_name("test_art.sai2.bin", ".sai2") != "test_art.sai2") {
        std::fprintf(stderr, "[P3-G3] FAIL: .sai2.bin suffix sanitization failed\n");
        return false;
    }

    std::vector<uint8_t> flushed_payload;
    std::string flushed_name;
    bool fail_next_flush = false;
    saf.set_flush_callback([&](const SafLeaseEntry& e, const std::vector<uint8_t>& bytes) -> bool {
        if (fail_next_flush) return false;
        flushed_name = e.display_name;
        flushed_payload = bytes;
        return true;
    });

    const auto save_lease = saf.register_save_lease(
        "content://com.android.externalstorage.documents/document/primary%3Atest_art.sai2",
        "test_art.sai2.bin", ".sai2");
    if (save_lease.display_name != "test_art.sai2") {
        std::fprintf(stderr, "[P3-G3] FAIL: save lease kept tampered name '%s'\n", save_lease.display_name.c_str());
        return false;
    }

    saf.set_dialog_prompt_callback(
        [&](bool is_save, const std::string& /*def_name*/, const std::string& /*def_ext*/, std::string& out_win) {
            if (is_save) {
                out_win = save_lease.shadow_win_path;
                return true;
            }
            return false;
        });
    std::memset(path_buf, 0, 260 * sizeof(char16_t));
    if (hle_GetSaveFileNameW(&ofn) != 1) return false;

    // 1. Direct write + CloseHandle flush
    const std::string v1 = "SAI2-V1-STROKE";
    uint64_t hw = hle_CreateFileW(path_buf, kGenericWrite, 0, kCreateAlways);
    uint32_t nw = 0;
    hle_WriteFile(hw, v1.data(), static_cast<uint32_t>(v1.size()), &nw);
    hle_FlushFileBuffers(hw);
    if (!hle_CloseHandle(hw) || flushed_name != "test_art.sai2" ||
        std::string(flushed_payload.begin(), flushed_payload.end()) != v1) {
        std::fprintf(stderr, "[P3-G3] FAIL: direct CloseHandle SAF flush failed\n");
        return false;
    }

    // 2. SAI 2 atomic save: write .tmp -> FlushFileBuffers -> MoveFileExW(REPLACE_EXISTING)
    const std::u16string tmp_win = std::u16string(path_buf) + u".tmp";
    const std::string v2 = "SAI2-V2-ATOMIC-CTRL-S-UPDATED";
    uint64_t htmp = hle_CreateFileW(tmp_win.c_str(), kGenericWrite, 0, kCreateAlways);
    hle_WriteFile(htmp, v2.data(), static_cast<uint32_t>(v2.size()), &nw);
    hle_FlushFileBuffers(htmp);
    hle_CloseHandle(htmp);
    if (!hle_MoveFileExW(tmp_win.c_str(), path_buf, kMoveFileReplaceExisting) ||
        std::string(flushed_payload.begin(), flushed_payload.end()) != v2) {
        std::fprintf(stderr, "[P3-G3] FAIL: MoveFileExW atomic SAF flush failed\n");
        return false;
    }

    // 3. Failure rollback & recovery + zero lease leak
    fail_next_flush = true;
    if (saf.flush_if_leased(save_lease.shadow_win_path)) {
        std::fprintf(stderr, "[P3-G3] FAIL: expected flush failure on writeback error\n");
        return false;
    }
    fail_next_flush = false;
    if (!saf.flush_all_dirty()) return false;

    SafLeaseEntry final_ent{};
    saf.find_by_path(save_lease.shadow_win_path, final_ent);
    saf.release_lease(open_lease.lease_id);
    saf.release_lease(save_lease.lease_id);
    recomp::mem::hle_free(path_buf);
    if (final_ent.flush_count < 3 || saf.active_lease_count() != 0) {
        std::fprintf(stderr, "[P3-G3] FAIL: flush_count=%llu active=%zu\n",
                     static_cast<unsigned long long>(final_ent.flush_count), saf.active_lease_count());
        return false;
    }
    out_g3 = true;
    std::printf("[P3-G3] saf_save='%s' flushes=%llu atomic_replace=ok rollback=ok leases_leaked=0 ok=true\n",
                final_ent.display_name.c_str(), static_cast<unsigned long long>(final_ent.flush_count));
    return true;
}

// ============================================================================
// Gate 4: COM IFileDialog / IShellItem Low-39-Bit Zero-TBI + Locked Over Wine ole32
// ============================================================================
bool test_gate4_com_file_dialog_low39() {
    auto& saf = SafLeaseTable::instance();
    saf.set_dialog_prompt_callback(
        [](bool /*is_save*/, const std::string& def_name, const std::string& def_ext, std::string& out_win) {
            out_win = "S:\\saf\\99\\" + SafLeaseTable::sanitize_save_display_name(def_name, def_ext);
            return true;
        });

    // Verify HKCR\CLSID lock points to SAF Native HLE
    uint64_t hk = 0;
    char16_t reg_val[64]{};
    uint32_t cb = sizeof(reg_val);
    if (VirtualRegistry::instance().open_key_w(
            kHkeyClassesRoot, u"CLSID\\{DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}\\InprocServer32", &hk) != 0 ||
        VirtualRegistry::instance().query_value_w(hk, u"", nullptr, reg_val, &cb) != 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: HKCR CLSID SAF lock missing\n");
        return false;
    }
    VirtualRegistry::instance().close_key(hk);
    uint64_t ink_clsid_key = 0;
    if (VirtualRegistry::instance().open_key_w(
            kHkeyClassesRoot, u"CLSID\\{E26B366D-F998-43CE-836F-CB6D904432B0}", &ink_clsid_key) != 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: RealTimeStylus CLSID key missing (Windows API fallback)\n");
        return false;
    }
    VirtualRegistry::instance().close_key(ink_clsid_key);
    uint64_t missing_clsid_key = 0;
    if (VirtualRegistry::instance().open_key_w(
            kHkeyClassesRoot, u"CLSID\\{00000000-0000-0000-0000-000000000000}", &missing_clsid_key) == 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: unrelated CLSID unexpectedly opened\n");
        VirtualRegistry::instance().close_key(missing_clsid_key);
        return false;
    }

    uint64_t fd_va = 0;
    if (hle_co_create_file_dialog(kClsidFileSaveDialog, &fd_va) != 0 || fd_va == 0 || (fd_va >> 39) != 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: CoCreateInstance(FileSaveDialog) failed or >39-bit\n");
        return false;
    }
    const uint64_t fd_vtbl = recomp::mem_r<uint64_t>(fd_va);
    if (fd_vtbl == 0 || (fd_vtbl >> 39) != 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: IFileDialog vtbl not low-39-bit\n");
        return false;
    }

    invoke_file_dialog_set_default_ext(fd_va, u"sai2");
    invoke_file_dialog_set_file_name(fd_va, u"com_canvas.sai2.bin");
    if (invoke_file_dialog_show(fd_va, 0) != 0) return false;

    uint64_t si_va = 0;
    if (invoke_file_dialog_get_result(fd_va, &si_va) != 0 || si_va == 0 || (si_va >> 39) != 0) return false;
    const uint64_t si_vtbl = recomp::mem_r<uint64_t>(si_va);
    if (si_vtbl == 0 || (si_vtbl >> 39) != 0) return false;

    uint64_t ppsz_va = 0;
    if (invoke_shell_item_get_display_name(si_va, 0x80058000u, &ppsz_va) != 0 || ppsz_va == 0 || (ppsz_va >> 39) != 0) {
        std::fprintf(stderr, "[P3-G4] FAIL: IShellItem::GetDisplayName pointer >39-bit or null\n");
        return false;
    }
    const std::string display = recomp::io::utf16_to_utf8(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ppsz_va)));
    hle_co_task_mem_free(reinterpret_cast<void*>(static_cast<uintptr_t>(ppsz_va)));
    invoke_com_release(si_va);
    invoke_com_release(fd_va);

    if (display != "S:\\saf\\99\\com_canvas.sai2") {
        std::fprintf(stderr, "[P3-G4] FAIL: COM path mismatch '%s'\n", display.c_str());
        return false;
    }
    std::printf("[P3-G4] fd=0x%llx vtbl=0x%llx ppsz=0x%llx low39=true path='%s' ok=true\n",
                static_cast<unsigned long long>(fd_va), static_cast<unsigned long long>(fd_vtbl),
                static_cast<unsigned long long>(ppsz_va), display.c_str());
    return true;
}

// ============================================================================
// Gate 5: All 9 SAI 2 Startup Hard Gates
// ============================================================================
bool test_gate5_sai2_9_hard_gates() {
    auto& mm = ModuleManager::instance();

    // #1: GetSystemInfo -> strictly 4096 / 65536
    SystemInfo64 si{};
    hle_GetSystemInfo(&si);
    if (si.dwPageSize != 4096u || si.dwAllocationGranularity != 65536u || si.dwActiveProcessorMask == 0) {
        std::fprintf(stderr, "[P3-G5] FAIL #1: GetSystemInfo invalid\n");
        return false;
    }

    // #3: GetVersionExW -> Windows 10 (0x0A00)
    recomp::wintab::OsVersionInfoW64 osv{};
    osv.dwOSVersionInfoSize = sizeof(osv);
    if (!recomp::wintab::hle_GetVersionExW(&osv) || osv.dwMajorVersion != 10u) {
        std::fprintf(stderr, "[P3-G5] FAIL #3: GetVersionExW not Win10\n");
        return false;
    }

    // #4: ADVAPI32 Token/SID chain
    uint64_t tok = 0, sid1 = 0, sid2 = 0;
    uint32_t ret_len = 0, elev = 0;
    uint8_t groups[32]{};
    if (!hle_OpenProcessToken(~0ULL, 0x0008u, &tok) ||
        !hle_GetTokenInformation(tok, 18u, &elev, sizeof(elev), &ret_len) ||
        !hle_GetTokenInformation(tok, 2u, groups, sizeof(groups), &ret_len) ||
        !hle_AllocateAndInitializeSid(2, 32u, 544u, &sid1) ||
        !hle_AllocateAndInitializeSid(2, 32u, 544u, &sid2) ||
        (sid1 >> 39) != 0 || !hle_EqualSid(sid1, sid2)) {
        std::fprintf(stderr, "[P3-G5] FAIL #4: ADVAPI32 Token/SID gate failed\n");
        return false;
    }
    hle_FreeSid(sid1);
    hle_FreeSid(sid2);

    // #5: SMBIOS 'RSMB' strict double-NUL bounds verification (mirrors SAI 2 FUN_1402e9c30)
    const uint32_t sm_sz = hle_GetSystemFirmwareTable(0x52534D42u, 0, nullptr, 0);
    std::vector<uint8_t> sm(sm_sz, 0);
    if (sm_sz < 40 || hle_GetSystemFirmwareTable(0x52534D42u, 0, sm.data(), sm_sz) != sm_sz) {
        std::fprintf(stderr, "[P3-G5] FAIL #5: SMBIOS fetch failed\n");
        return false;
    }
    size_t pos = 8;
    bool seen_t1 = false, seen_t2 = false, seen_t127 = false;
    while (pos + 4 <= sm.size()) {
        const uint8_t typ = sm[pos];
        const uint8_t len = sm[pos + 1];
        if (len < 4 || pos + len + 2 > sm.size()) {
            std::fprintf(stderr, "[P3-G5] FAIL #5: SMBIOS truncated structure\n");
            return false;
        }
        if (typ == 1) seen_t1 = true;
        if (typ == 2) seen_t2 = true;
        if (typ == 127) {
            seen_t127 = true;
            break;
        }
        // Scan strictly for "\0\0" terminator
        size_t s = pos + len;
        bool found_double_nul = false;
        while (s + 1 < sm.size()) {
            if (sm[s] == 0 && sm[s + 1] == 0) {
                found_double_nul = true;
                pos = s + 2;
                break;
            }
            ++s;
        }
        if (!found_double_nul) {
            std::fprintf(stderr, "[P3-G5] FAIL #5: SMBIOS missing \\0\\0 terminator\n");
            return false;
        }
    }
    if (!seen_t1 || !seen_t2 || !seen_t127) {
        std::fprintf(stderr, "[P3-G5] FAIL #5: SMBIOS missing Type 1/2/127\n");
        return false;
    }

    // #6 & #7: ole32!OleInitialize + ntdll!NtSetInformationFile + RtlNtStatusToDosError
    const uint64_t h_ole = mm.get_module_handle_a("ole32.dll");
    const uint64_t h_nt = mm.get_module_handle_a("ntdll.dll");
    if (!mm.get_proc_address(h_ole, "OleInitialize") ||
        !mm.get_proc_address(h_nt, "NtSetInformationFile") ||
        !mm.get_proc_address(h_nt, "RtlNtStatusToDosError")) {
        std::fprintf(stderr, "[P3-G5] FAIL #6/#7: ole32/ntdll gate exports missing\n");
        return false;
    }

    // #8: User Shell Folders + userenv!GetProfilesDirectoryW
    uint64_t hk_sf = 0;
    char16_t prof_dir[64]{};
    uint32_t prof_chars = 64u;
    if (VirtualRegistry::instance().open_key_w(
            kHkeyCurrentUser, u"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
            &hk_sf) != 0 ||
        !hle_GetProfilesDirectoryW(prof_dir, &prof_chars)) {
        std::fprintf(stderr, "[P3-G5] FAIL #8: Shell Folders / userenv gate failed\n");
        return false;
    }
    VirtualRegistry::instance().close_key(hk_sf);

    // #9: OLEAUT32 #2/#6 + HKLM\...\Fonts populated from ASystemFontIterator
    const uint64_t h_oa = mm.get_module_handle_a("oleaut32.dll");
    if (!mm.get_proc_address(h_oa, reinterpret_cast<const char*>(static_cast<uintptr_t>(2))) ||
        !mm.get_proc_address(h_oa, reinterpret_cast<const char*>(static_cast<uintptr_t>(6)))) {
        std::fprintf(stderr, "[P3-G5] FAIL #9: OLEAUT32 #2/#6 missing\n");
        return false;
    }
    const size_t nfonts = FontRegistry::instance().scan_system_fonts();
    VirtualRegistry::instance().sync_fonts_from_font_registry();
    uint64_t hk_fonts = 0;
    uint32_t enum_cnt = 0;
    if (VirtualRegistry::instance().open_key_w(
            kHkeyLocalMachine, u"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", &hk_fonts) == 0) {
        char16_t vn[128]{};
        char16_t vd[128]{};
        for (uint32_t i = 0; i < 1000; ++i) {
            uint32_t nc = 128, cb = sizeof(vd);
            if (VirtualRegistry::instance().enum_value_w(hk_fonts, i, vn, &nc, nullptr, vd, &cb) != 0) break;
            ++enum_cnt;
        }
        VirtualRegistry::instance().close_key(hk_fonts);
    }
    if (nfonts == 0 || enum_cnt == 0) {
        std::fprintf(stderr, "[P3-G5] FAIL #9: HKLM\\...\\Fonts empty (nfonts=%zu enum=%u)\n", nfonts, enum_cnt);
        return false;
    }
    std::printf("[P3-G5] all_9_sai2_hard_gates=PASS smbios_bytes=%u reg_fonts=%u ok=true\n", sm_sz, enum_cnt);
    return true;
}

// ============================================================================
// Gate 6: ntdll / KernelCore Android Native Semantics & Clean-Room Line-Preserving INI
// ============================================================================
std::string query_storage_descriptor_serial() {
    const uint8_t query[8]{};
    std::vector<uint8_t> desc(512, 0);
    uint32_t returned = 0;
    if (!hle_DeviceIoControl(0, kIoctlStorageQueryProperty, query, sizeof(query),
                             desc.data(), static_cast<uint32_t>(desc.size()), &returned) ||
        returned < 28) {
        return {};
    }
    uint32_t serial_off = 0;
    std::memcpy(&serial_off, desc.data() + 24, sizeof(serial_off));
    if (serial_off >= returned) return {};
    return std::string(reinterpret_cast<const char*>(desc.data() + serial_off));
}

bool test_machine_identity_v2_seed() {
    // Validation is strict: missing, short and non-hex values must not set a seed.
    if (hle_SetAndroidIdMachineSeed("") || hle_SetAndroidIdMachineSeed("0123456789abcde") ||
        hle_SetAndroidIdMachineSeed("0123456789abcdeg")) {
        return false;
    }
    const std::string legacy_serial = query_storage_descriptor_serial();
    if (!hle_SetAndroidIdMachineSeed("0123456789abcdef")) return false;
    const std::string first = query_storage_descriptor_serial();
    if (first.size() != 64 || first == legacy_serial) return false;
    // Uppercase input canonicalizes to the same process-wide identity.
    if (!hle_SetAndroidIdMachineSeed("0123456789ABCDEF")) return false;
    if (query_storage_descriptor_serial() != first) return false;
    // A different value must not change the identity after SAI2 state may exist.
    if (hle_SetAndroidIdMachineSeed("fedcba9876543210")) return false;
    if (query_storage_descriptor_serial() != first) return false;
    return true;
}

bool test_gate6_ntdll_kernel_and_cleanroom_ini() {
    if (!test_machine_identity_v2_seed()) return false;
    auto& saf = SafLeaseTable::instance();
    std::vector<uint8_t> renamed_saf_bytes;
    saf.set_flush_callback([&](const SafLeaseEntry& /*e*/, const std::vector<uint8_t>& b) {
        renamed_saf_bytes = b;
        return true;
    });
    const auto saf_target = saf.register_save_lease("content://doc/his", "history.sai2", ".sai2");

    // 1. Open-handle NtSetInformationFile(FileRenameInformation) ReplaceIfExists=0/1 + continued IO + SAF flush!
    const uint64_t h_blk = hle_CreateFileW(u"C:\\his\\existing.dat", kGenericRead | kGenericWrite, 0, kCreateAlways);
    const char blk_data[] = "EXISTING";
    uint32_t nw = 0;
    hle_WriteFile(h_blk, blk_data, 8, &nw);
    hle_CloseHandle(h_blk);

    const uint64_t h_open = hle_CreateFileW(u"C:\\his\\open_src.dat", kGenericRead | kGenericWrite, 0, kCreateAlways);
    const char part1[] = "HISDATA-PART1:";
    hle_WriteFile(h_open, part1, 14, &nw);

    auto make_rename_buf = [](uint8_t replace, const std::u16string& target_no_nul) {
        const uint32_t name_bytes = static_cast<uint32_t>(target_no_nul.size() * sizeof(char16_t));
        std::vector<uint8_t> buf(offsetof(FileRenameInformation64, file_name) + name_bytes, 0);
        auto* ri = reinterpret_cast<FileRenameInformation64*>(buf.data());
        ri->replace_if_exists = replace;
        ri->root_directory = 0;
        ri->file_name_length = name_bytes; // Deliberately NO trailing NUL to test exact byte slicing!
        std::memcpy(ri->file_name, target_no_nul.data(), name_bytes);
        return buf;
    };

    // ReplaceIfExists = 0 against existing file -> STATUS_OBJECT_NAME_COLLISION -> DOS 183
    IoStatusBlock64 iosb{};
    auto rb_collide = make_rename_buf(0, u"\\??\\C:\\his\\existing.dat");
    const uint32_t st_col = hle_NtSetInformationFile(
        h_open, &iosb, rb_collide.data(), static_cast<uint32_t>(rb_collide.size()), kFileRenameInformation);
    if (st_col != kStatusObjectNameCollision || hle_RtlNtStatusToDosError(st_col) != kErrorAlreadyExists) {
        std::fprintf(stderr, "[P3-G6] FAIL: ReplaceIfExists=0 status=0x%x\n", st_col);
        hle_CloseHandle(h_open);
        return false;
    }

    // ReplaceIfExists = 1 onto SAF shadow path -> succeeds, triggers SAF flush, open handle stays writable!
    const std::u16string saf_nt = u"\\??\\" + recomp::io::utf8_to_utf16(saf_target.shadow_win_path);
    auto rb_ok = make_rename_buf(1, saf_nt);
    const uint32_t st_ok = hle_NtSetInformationFile(
        h_open, &iosb, rb_ok.data(), static_cast<uint32_t>(rb_ok.size()), kFileRenameInformation);
    if (st_ok != kStatusSuccess || std::string(renamed_saf_bytes.begin(), renamed_saf_bytes.end()) != part1) {
        std::fprintf(stderr, "[P3-G6] FAIL: ReplaceIfExists=1 SAF rename failed (st=0x%x)\n", st_ok);
        hle_CloseHandle(h_open);
        return false;
    }
    // Continue writing on the ALREADY-OPEN handle after rename, then close -> SAF flushes updated content!
    const char part2[] = "PART2-OK";
    hle_WriteFile(h_open, part2, 8, &nw);
    hle_CloseHandle(h_open);
    if (std::string(renamed_saf_bytes.begin(), renamed_saf_bytes.end()) != "HISDATA-PART1:PART2-OK") {
        std::fprintf(stderr, "[P3-G6] FAIL: post-rename write on open handle did not flush\n");
        return false;
    }
    saf.release_lease(saf_target.lease_id);

    // 2. Writable CreateFileMappingW on brand-new 0-byte file (0x400B bytes like SAI 2 _info.dat -> zero SIGBUS!)
    const uint64_t h_inf = hle_CreateFileW(u"C:\\his\\_info.dat", kGenericRead | kGenericWrite, 0, kCreateAlways);
    const uint64_t h_map = hle_CreateFileMappingW(h_inf, recomp::mem::kPageReadWrite, 0, 0x400Bu, nullptr);
    const uint64_t view_va = hle_MapViewOfFile(h_map, kFileMapWrite | kFileMapRead, 0, 0, 0x400Bu);
    if (view_va == 0 || (view_va >> 39) != 0) {
        std::fprintf(stderr, "[P3-G6] FAIL: MapViewOfFile failed or >39-bit\n");
        return false;
    }
    // Write near tail page (0x4000) — would SIGBUS without ftruncate64 pre-expansion!
    recomp::mem_w<uint64_t>(view_va + 0x4000ULL, 0x5A12400B11223344ULL);
    hle_FlushViewOfFile(view_va, 0x400Bu);
    hle_UnmapViewOfFile(view_va);
    hle_CloseHandle(h_map);
    hle_CloseHandle(h_inf);

    // Verify persisted value at offset 0x4000
    const uint64_t h_inf2 = hle_CreateFileW(u"C:\\his\\_info.dat", kGenericRead, 0, kOpenExisting);
    int64_t new_pos = 0;
    uint64_t read_tail = 0;
    uint32_t nr = 0;
    hle_SetFilePointerEx(h_inf2, 0x4000, &new_pos, 0);
    hle_ReadFile(h_inf2, &read_tail, 8, &nr);
    hle_CloseHandle(h_inf2);
    if (read_tail != 0x5A12400B11223344ULL) {
        std::fprintf(stderr, "[P3-G6] FAIL: FileMapping writeback mismatch (0x%llx)\n",
                     static_cast<unsigned long long>(read_tail));
        return false;
    }

    // Overlapped ReadFile uses OVERLAPPED.Offset, not the shared file cursor.
    // SAI's async .sai2 reader issues non-sequential chunks (262144-byte reads
    // at arbitrary offsets); pread64 must leave the cursor untouched.
    std::vector<uint8_t> overlap_pattern(1024);
    for (size_t i = 0; i < overlap_pattern.size(); ++i) {
        overlap_pattern[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    uint32_t overlap_written = 0;
    const uint64_t h_ov_write = hle_CreateFileW(
        u"C:\\his\\overlap_read.dat", kGenericRead | kGenericWrite, 0, kCreateAlways);
    hle_WriteFile(h_ov_write, overlap_pattern.data(),
                  static_cast<uint32_t>(overlap_pattern.size()), &overlap_written);
    hle_CloseHandle(h_ov_write);
    const uint64_t h_ov_read = hle_CreateFileW(
        u"C:\\his\\overlap_read.dat", kGenericRead, 0, kOpenExisting);
    int64_t overlap_cursor = 0;
    hle_SetFilePointerEx(h_ov_read, 5, &overlap_cursor, 0);
    uint8_t overlap_hi[4]{};
    uint8_t overlap_lo[4]{};
    uint32_t overlap_hi_n = 0;
    uint32_t overlap_lo_n = 0;
    const bool overlap_hi_ok = hle_ReadFile(h_ov_read, overlap_hi, 4, &overlap_hi_n, 260);
    int64_t overlap_cursor_after_hi = -1;
    hle_SetFilePointerEx(h_ov_read, 0, &overlap_cursor_after_hi, 1);
    const bool overlap_lo_ok = hle_ReadFile(h_ov_read, overlap_lo, 4, &overlap_lo_n);
    int64_t overlap_cursor_after_lo = -1;
    hle_SetFilePointerEx(h_ov_read, 0, &overlap_cursor_after_lo, 1);
    hle_CloseHandle(h_ov_read);
    const bool overlap_ok = overlap_written == overlap_pattern.size() && overlap_hi_ok &&
                            overlap_lo_ok && overlap_hi_n == 4 && overlap_lo_n == 4 &&
                            std::memcmp(overlap_hi, overlap_pattern.data() + 260, 4) == 0 &&
                            std::memcmp(overlap_lo, overlap_pattern.data() + 5, 4) == 0 &&
                            overlap_cursor_after_hi == 5 && overlap_cursor_after_lo == 9;
    const uint64_t h_ov_rw = hle_CreateFileW(
        u"C:\\his\\overlap_read.dat", kGenericRead | kGenericWrite, 0, kOpenExisting);
    int64_t overlap_write_cursor = 0;
    hle_SetFilePointerEx(h_ov_rw, 7, &overlap_write_cursor, 0);
    const uint8_t overlap_payload[4] = {0xA5, 0x5A, 0xC3, 0x3C};
    uint32_t overlap_written_now = 0;
    const bool overlap_write_ok = h_ov_rw != 0 &&
        hle_WriteFile(h_ov_rw, overlap_payload, 4, &overlap_written_now, 300);
    int64_t overlap_write_cursor_after = -1;
    hle_SetFilePointerEx(h_ov_rw, 0, &overlap_write_cursor_after, 1);
    uint8_t overlap_playback[4]{};
    uint32_t overlap_playback_n = 0;
    const bool overlap_playback_ok = hle_ReadFile(
        h_ov_rw, overlap_playback, 4, &overlap_playback_n, 300);
    hle_CloseHandle(h_ov_rw);
    const bool overlap_write_result = overlap_write_ok && overlap_written_now == 4 &&
        overlap_write_cursor_after == 7 && overlap_playback_ok && overlap_playback_n == 4 &&
        std::memcmp(overlap_payload, overlap_playback, 4) == 0;
    if (!overlap_ok || !overlap_write_result) {
        std::fprintf(stderr,
                     "[P3-OVERLAP] FAIL: written=%u hi_ok=%d hi_n=%u lo_ok=%d lo_n=%u "
                     "cursor=%lld hi=%02x%02x%02x%02x lo=%02x%02x%02x%02x\n",
                     overlap_written, overlap_hi_ok ? 1 : 0, overlap_hi_n,
                     overlap_lo_ok ? 1 : 0, overlap_lo_n,
                     static_cast<long long>(overlap_cursor_after_hi),
                     overlap_hi[0], overlap_hi[1], overlap_hi[2], overlap_hi[3],
                     overlap_lo[0], overlap_lo[1], overlap_lo[2], overlap_lo[3]);
        return false;
    }
    std::printf("[P3-OVERLAP] explicit_offset_read=%s explicit_offset_write=%s cursor_preserved=true ok=true\n",
                overlap_ok ? "true" : "false", overlap_write_result ? "true" : "false");

    // 3. Clean-room line-preserving INI HLE
    auto& ini = PrivateProfileStore::instance();
    ini.clear_cache();
    const std::string skin_host = resolve_win_path_to_host("C:\\his\\skin.ini", false);
    {
        // Write UTF-16LE BOM fixture with leading ';', '#RRGGBB', inline ';', ':', quotes, duplicates
        const std::u16string fixture =
            u"; SAI2 Skin Comment\r\n"
            u"\r\n"
            u"[Skin]\r\n"
            u"BgColor=#1E2A38 ; keep-inline\r\n"
            u"ColonVal=http://sai2:8080\r\n"
            u"Quoted=\"Hello World\"\r\n"
            u"Dup=first\r\n"
            u"Dup=second\r\n"
            u"HexNum=0x100\r\n"
            u"NegNum=-42\r\n";
        std::ofstream ofs(skin_host, std::ios::binary | std::ios::trunc);
        const uint8_t bom[2] = {0xFF, 0xFE};
        ofs.write(reinterpret_cast<const char*>(bom), 2);
        ofs.write(reinterpret_cast<const char*>(fixture.data()), static_cast<std::streamsize>(fixture.size() * 2));
    }
    char16_t buf[128]{};
    ini.get_string_w(u"skin", u"bgcolor", u"", buf, 128, u"C:\\his\\skin.ini");
    if (recomp::io::utf16_to_utf8(buf) != "#1E2A38 ; keep-inline") {
        std::fprintf(stderr, "[P3-G6] FAIL: INI '#' or inline ';' truncated: '%s'\n",
                     recomp::io::utf16_to_utf8(buf).c_str());
        return false;
    }
    ini.get_string_w(u"SKIN", u"dup", u"", buf, 128, u"C:\\his\\skin.ini");
    if (recomp::io::utf16_to_utf8(buf) != "first") return false;
    ini.get_string_w(u"Skin", u"Quoted", u"", buf, 128, u"C:\\his\\skin.ini");
    if (recomp::io::utf16_to_utf8(buf) != "Hello World") return false;
    if (ini.get_int_w(u"Skin", u"HexNum", 0, u"C:\\his\\skin.ini") != 256u ||
        static_cast<int32_t>(ini.get_int_w(u"Skin", u"NegNum", 0, u"C:\\his\\skin.ini")) != -42) {
        return false;
    }
    // Enumerate keys with double-NUL & truncation check
    char16_t klist[16]{};
    const uint32_t kret = ini.get_string_w(u"Skin", nullptr, u"", klist, 16, u"C:\\his\\skin.ini");
    if (kret != 14u || klist[14] != 0 || klist[15] != 0) {
        std::fprintf(stderr, "[P3-G6] FAIL: INI double-NUL truncation expected 14, got %u\n", kret);
        return false;
    }
    // In-place write must preserve UTF-16LE BOM, untouched comments, and blank lines byte-for-byte!
    ini.write_string_w(u"Skin", u"BgColor", u"#223344", u"C:\\his\\skin.ini");
    {
        std::ifstream ifs(skin_host, std::ios::binary | std::ios::ate);
        std::vector<uint8_t> out(static_cast<size_t>(ifs.tellg()));
        ifs.seekg(0);
        ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        if (out.size() < 20 || out[0] != 0xFF || out[1] != 0xFE) {
            std::fprintf(stderr, "[P3-G6] FAIL: INI lost UTF-16LE BOM on writeback\n");
            return false;
        }
        std::u16string txt((out.size() - 2) / 2, 0);
        std::memcpy(txt.data(), out.data() + 2, txt.size() * 2);
        const std::string u8 = recomp::io::utf16_to_utf8(txt.c_str());
        if (u8.find("; SAI2 Skin Comment\r\n\r\n[Skin]\r\nBgColor=#223344\r\nColonVal=http://sai2:8080\r\n") ==
            std::string::npos) {
            std::fprintf(stderr, "[P3-G6] FAIL: INI did not preserve untouched lines byte-for-byte\n");
            return false;
        }
    }

    // 4. WaitableTimer + DeviceIoControl
    const uint64_t h_tmr = hle_CreateWaitableTimerW(false);
    hle_SetWaitableTimer(h_tmr, -30000LL /*3ms*/, 0);
    if (hle_WaitForSingleObject(h_tmr, 500u) != 0u) return false;
    hle_CloseHandle(h_tmr);

    if (hle_DeviceIoControl(0, kFsctlGetReparsePoint, nullptr, 0, nullptr, 0, nullptr) ||
        hle_GetLastError() != kErrorNotAReparsePoint) {
        return false;
    }

    std::printf("[P3-G6] open_rename=ok filemap_0x400B_zero_sigbus=ok ini_line_preserve_utf16le=ok timer=ok ok=true\n");
    return true;
}

// ============================================================================
// Gate 7: Four-Language Switching (en/ja/zh-cn/zh-tw) + 5 Codepages + Live Recompiled .lpk .rdata Patch
// ============================================================================
bool test_gate7_four_locales_and_lpk_rdata() {
    auto& ini = PrivateProfileStore::instance();
    char16_t buf[64]{};

    // 1. Verify sai2.ini [locale] interception + GetACP/GetUserDefaultLCID across all 4 locales
    struct LocCase {
        const char* tag;
        const char* expect_lang;
        uint32_t expect_wlcid;
        uint32_t expect_acp;
    };
    const LocCase cases[4] = {
        {"en", "en", 1033u, 1252u},
        {"ja", "ja", 1041u, 932u},
        {"zh-cn", "en", 2052u, 936u},
        {"zh-tw", "en", 1028u, 950u},
    };
    for (const auto& c : cases) {
        set_active_locale(c.tag);
        ini.get_string_w(u"locale", u"lang", u"fallback", buf, 64, u"C:\\Program Files\\SAI2\\sai2.ini");
        const uint32_t wlcid = ini.get_int_w(u"Locale", u"wlcid", 0, u"C:\\Program Files\\SAI2\\sai2.ini");
        if (recomp::io::utf16_to_utf8(buf) != c.expect_lang || wlcid != c.expect_wlcid ||
            hle_GetACP() != c.expect_acp || hle_GetUserDefaultLCID() != c.expect_wlcid) {
            std::fprintf(stderr, "[P3-G7] FAIL: locale '%s' mismatch (lang=%s wlcid=%u acp=%u)\n",
                         c.tag, recomp::io::utf16_to_utf8(buf).c_str(), wlcid, hle_GetACP());
            return false;
        }
    }

    // 2. Verify all 5 codepage codecs (UTF-8, CP1252, CP932, CP936, CP950) round-trip without Bionic wchar_t
    auto verify_cp_roundtrip = [](uint32_t cp, const std::u16string& s) -> bool {
        char mb[64]{};
        char16_t back[64]{};
        const int32_t nmb = hle_WideCharToMultiByte(cp, s.data(), static_cast<int32_t>(s.size()), mb, 64);
        if (nmb <= 0) return false;
        const int32_t nw = hle_MultiByteToWideChar(cp, mb, nmb, back, 64);
        return nw == static_cast<int32_t>(s.size()) && std::memcmp(back, s.data(), s.size() * 2) == 0;
    };
    if (!verify_cp_roundtrip(kCpUtf8, u"SAI2 日本語 简体 繁體") ||
        !verify_cp_roundtrip(kCp1252, u"Price: \u20AC100") ||
        !verify_cp_roundtrip(kCp932, u"\u65E5\u672C\u8A9E\u30EC\u30A4\u30E4\u30FC") || // 日本語レイヤー
        !verify_cp_roundtrip(kCp936, u"\u7B80\u4F53\u56FE\u5C42") ||                   // 简体图层
        !verify_cp_roundtrip(kCp950, u"\u7E41\u9AD4\u5716\u5C64")) {                   // 繁體圖層
        std::fprintf(stderr, "[P3-G7] FAIL: 5-codepage round-trip failed\n");
        return false;
    }

    // 3. Real recompiled ARM64 lpk_probe.dll: verify .rdata scalar pointer is NOT folded by Lifter!
    auto& mm = ModuleManager::instance();
    mm.reset_dynamic_modules_for_tests();
    ScopedGuestStack guest_env;

    auto run_lpk_locale = [&](const char* loc, const std::string& lpk_file, LpkApplyStatus& out_st,
                              uint64_t& out_pool_va) -> uint32_t {
        mm.reset_dynamic_modules_for_tests();
        set_active_locale(loc);
        LpkApplyResult last_res{};
        mm.set_pre_boot_patch_hook([&](const LoadedModule& mod, const std::vector<uint8_t>& raw) {
            last_res = apply_lpk_rdata_patch(mod, raw, lpk_file.empty() ? nullptr : lpk_file.c_str());
        });
        mm.register_recompiled_source(
            "lpk_probe.dll", RegisteredRecompSource{g_asset_dir + "/lpk_probe.dll", "C:\\SAI2\\lpk_probe.dll",
                                                    nullptr, g_asset_dir + "/librecomp_lpk_probe.so"});
        const uint64_t h = mm.load_library_a("lpk_probe.dll");
        out_st = last_res.status;
        out_pool_va = last_res.pool_base_va;
        if (h == 0) return 0;
        const uint64_t fn = mm.get_proc_address(h, "lpk_read_first_two_u16");
        const uint32_t packed = static_cast<uint32_t>(call_guest_from_host(fn, 0ULL, 0ULL, 0ULL, 0ULL));
        mm.reset_dynamic_modules_for_tests();
        if (last_res.pool_base_va != 0) release_lpk_pool(last_res.pool_base_va);
        return packed;
    };

    LpkApplyStatus st_en{}, st_cn{}, st_tw{}, st_bad{};
    uint64_t p_en = 0, p_cn = 0, p_tw = 0, p_bad = 0;

    // Native en -> "La" (0x004C | (0x0061 << 16))
    const uint32_t v_en = run_lpk_locale("en", "", st_en, p_en);
    // zh-cn with matching SHA-256 .lpk -> "图层" (0x56FE | (0x5C42 << 16))
    const uint32_t v_cn = run_lpk_locale("zh-cn", g_asset_dir + "/lpk_probe_zh_cn.lpk", st_cn, p_cn);
    // zh-tw with matching SHA-256 .lpk -> "圖層" (0x5716 | (0x5C64 << 16))
    const uint32_t v_tw = run_lpk_locale("zh-tw", g_asset_dir + "/lpk_probe_zh_tw.lpk", st_tw, p_tw);
    // Corrupted SHA-256 .lpk -> Sha256MismatchFallback & untouched native "La"!
    const uint32_t v_bad = run_lpk_locale("zh-cn", g_asset_dir + "/lpk_probe_badsha.lpk", st_bad, p_bad);

    constexpr uint32_t kExpEn = 0x004Cu | (0x0061u << 16);
    constexpr uint32_t kExpCn = 0x56FEu | (0x5C42u << 16);
    constexpr uint32_t kExpTw = 0x5716u | (0x5C64u << 16);

    if (st_en != LpkApplyStatus::SkippedNativeLocale || v_en != kExpEn ||
        st_cn != LpkApplyStatus::Applied || (p_cn >> 39) != 0 || v_cn != kExpCn ||
        st_tw != LpkApplyStatus::Applied || (p_tw >> 39) != 0 || v_tw != kExpTw ||
        st_bad != LpkApplyStatus::Sha256MismatchFallback || v_bad != kExpEn) {
        std::fprintf(stderr, "[P3-G7] FAIL: lpk live patch mismatch (en=0x%x cn=0x%x tw=0x%x bad=0x%x)\n",
                     v_en, v_cn, v_tw, v_bad);
        return false;
    }

    set_active_locale("en");
    std::printf("[P3-G7] locales=4 codepages=5 lpk_cn=0x%08x lpk_tw=0x%08x badsha_fallback=0x%08x pool_low39=true ok=true\n",
                v_cn, v_tw, v_bad);
    return true;
}

// ============================================================================
// Gate 8: Low-32-bit VirtualAlloc(NULL, ...) & Pure MEM_COMMIT Aliasing Safety
// ============================================================================
bool test_gate8_virtual_alloc_low32_and_commit_safety() {
    using namespace recomp::mem;

    auto& mm = ModuleManager::instance();
    const uint64_t va_stub = mm.lookup_hle_stub_va("kernel32.dll", "VirtualAlloc");
    const uint64_t vf_stub = mm.lookup_hle_stub_va("kernel32.dll", "VirtualFree");
    if (va_stub == 0 || vf_stub == 0) {
        std::fprintf(stderr, "[P3-G8] FAIL: kernel32 VirtualAlloc/VirtualFree HLE stubs missing\n");
        return false;
    }

    ScopedGuestStack guest_env;
    auto call_virtual_alloc = [&](uint64_t desired, size_t sz, uint32_t type, uint32_t prot) -> uint64_t {
        return call_guest_from_host(va_stub, desired, static_cast<uint64_t>(sz), type, prot);
    };
    auto call_virtual_free = [&](uint64_t addr, size_t sz, uint32_t free_type) -> bool {
        return call_guest_from_host(vf_stub, addr, static_cast<uint64_t>(sz), free_type, 0ULL) != 0ULL;
    };
    auto in_low32 = [](uint64_t addr, size_t len) -> bool {
        return addr >= kWinLow32AllocMin && addr < kWinLow32AllocMax && len <= kWinLow32AllocMax - addr;
    };

    // 1. VirtualAlloc(NULL, ...) via kernel32 thunk stays in positive signed-32-bit range.
    constexpr size_t kBlk = 65536u;
    const uint64_t va1 = call_virtual_alloc(0ULL, kBlk, kMemReserve | kMemCommit, kPageReadWrite);
    if (!in_low32(va1, kBlk)) {
        std::fprintf(stderr, "[P3-G8] FAIL: VirtualAlloc(NULL) returned 0x%llx outside low32\n",
                     static_cast<unsigned long long>(va1));
        if (va1) call_virtual_free(va1, 0, kMemRelease);
        return false;
    }
    recomp::mem_w<uint64_t>(va1, 0xDEADBEEFCAFEBABEULL);

    // 2. Pure MEM_COMMIT (without MEM_RESERVE) with NULL base must allocate a distinct region
    //    and never alias or release an already-live VMA.
    const uint64_t va2 = call_virtual_alloc(0ULL, kBlk, kMemCommit, kPageReadWrite);
    if (!in_low32(va2, kBlk) || va2 == va1 || (va2 < va1 + kBlk && va1 < va2 + kBlk)) {
        std::fprintf(stderr, "[P3-G8] FAIL: pure MEM_COMMIT returned invalid/aliased 0x%llx vs 0x%llx\n",
                     static_cast<unsigned long long>(va2), static_cast<unsigned long long>(va1));
        if (va2 && va2 != va1) call_virtual_free(va2, 0, kMemRelease);
        call_virtual_free(va1, 0, kMemRelease);
        return false;
    }
    recomp::mem_w<uint64_t>(va2, 0xA5A5A5A55A5A5A5AULL);
    if (recomp::mem_r<uint64_t>(va1) != 0xDEADBEEFCAFEBABEULL) {
        std::fprintf(stderr, "[P3-G8] FAIL: pure MEM_COMMIT corrupted live VMA 0x%llx\n",
                     static_cast<unsigned long long>(va1));
        call_virtual_free(va2, 0, kMemRelease);
        call_virtual_free(va1, 0, kMemRelease);
        return false;
    }

    // 3. Reserve-only VirtualAlloc(NULL, ...) followed by demand-commit subrange (desired != 0, MEM_COMMIT).
    const uint64_t va_res = call_virtual_alloc(0ULL, 2u * kBlk, kMemReserve, kPageReadWrite);
    MemoryBasicInformation64 mbi{};
    if (!in_low32(va_res, 2u * kBlk) ||
        GuestVmaManager::instance().virtual_query(va_res, &mbi) == 0 || mbi.State != kMemReserve) {
        std::fprintf(stderr, "[P3-G8] FAIL: reserve-only low32 allocation failed (va=0x%llx state=0x%x)\n",
                     static_cast<unsigned long long>(va_res), mbi.State);
        if (va_res) call_virtual_free(va_res, 0, kMemRelease);
        call_virtual_free(va2, 0, kMemRelease);
        call_virtual_free(va1, 0, kMemRelease);
        return false;
    }
    const uint64_t va_sub = call_virtual_alloc(va_res + kBlk, 4096u, kMemCommit, kPageReadWrite);
    if (va_sub != va_res + kBlk ||
        GuestVmaManager::instance().virtual_query(va_sub, &mbi) == 0 || mbi.State != kMemCommit) {
        std::fprintf(stderr, "[P3-G8] FAIL: demand-commit on low32 reserved region failed (sub=0x%llx)\n",
                     static_cast<unsigned long long>(va_sub));
        call_virtual_free(va_res, 0, kMemRelease);
        call_virtual_free(va2, 0, kMemRelease);
        call_virtual_free(va1, 0, kMemRelease);
        return false;
    }
    recomp::mem_w<uint64_t>(va_sub, 0x13579BDF2468ACE0ULL);
    const bool sub_rw_ok = (recomp::mem_r<uint64_t>(va_sub) == 0x13579BDF2468ACE0ULL);
    call_virtual_free(va_res, 0, kMemRelease);
    call_virtual_free(va2, 0, kMemRelease);
    call_virtual_free(va1, 0, kMemRelease);
    if (!sub_rw_ok) return false;

    // 4. Isolated GuestVmaManager: occupy the initial low32 hint directly, then verify
    //    virtual_alloc_low32(..., kMemCommit, ...) skips it without aliasing or freeing it,
    //    and verify zero/overflow rejection plus >2 GiB high-39-bit fallback.
    GuestVmaManager local_vma;
    if (local_vma.virtual_alloc_low32(0u, kMemReserve | kMemCommit, kPageReadWrite) != 0ULL ||
        local_vma.virtual_alloc_low32(std::numeric_limits<size_t>::max(), kMemReserve | kMemCommit, kPageReadWrite) != 0ULL) {
        std::fprintf(stderr, "[P3-G8] FAIL: zero or overflow size should return 0\n");
        return false;
    }
    const uint64_t pinned = local_vma.virtual_alloc(0x23000000ULL, kBlk, kMemReserve | kMemCommit, kPageReadWrite);
    if (pinned == 0) {
        std::fprintf(stderr, "[P3-G8] FAIL: local_vma pinned alloc failed\n");
        return false;
    }
    recomp::mem_w<uint64_t>(pinned, 0x1122334455667788ULL);
    const uint64_t fresh = local_vma.virtual_alloc_low32(kBlk, kMemCommit, kPageReadWrite);
    const bool no_alias = in_low32(fresh, kBlk) && !(fresh < pinned + kBlk && pinned < fresh + kBlk);
    if (!no_alias) {
        std::fprintf(stderr, "[P3-G8] FAIL: local_vma low32 pure MEM_COMMIT aliased pinned 0x%llx (got 0x%llx)\n",
                     static_cast<unsigned long long>(pinned), static_cast<unsigned long long>(fresh));
        if (fresh && fresh != pinned) local_vma.virtual_free(fresh, 0, kMemRelease);
        local_vma.virtual_free(pinned, 0, kMemRelease);
        return false;
    }
    recomp::mem_w<uint64_t>(fresh, 0x99AABBCCDDEEFF00ULL);
    MemoryBasicInformation64 pinned_mbi{};
    const bool pinned_intact = (local_vma.virtual_query(pinned, &pinned_mbi) != 0) &&
                               (pinned_mbi.State == kMemCommit) &&
                               (recomp::mem_r<uint64_t>(pinned) == 0x1122334455667788ULL);

    // Large reserve-only allocation (>= 2 GiB) cannot fit in [0x10000, 0x80000000), must fall back to low-39-bit space.
    constexpr size_t kLargeReserve = 0x80000000ULL;
    const uint64_t large_va = local_vma.virtual_alloc_low32(kLargeReserve, kMemReserve, kPageReadWrite);
    const bool large_ok = (large_va >= 0x200000000ULL) &&
                          (((large_va + kLargeReserve - 1ULL) >> recomp::kGuestVaBits) == 0ULL);
    if (large_va) local_vma.virtual_free(large_va, 0, kMemRelease);
    local_vma.virtual_free(fresh, 0, kMemRelease);
    local_vma.virtual_free(pinned, 0, kMemRelease);

    if (!pinned_intact || !large_ok) {
        std::fprintf(stderr, "[P3-G8] FAIL: pinned_intact=%d large_ok=%d (large_va=0x%llx)\n",
                     pinned_intact ? 1 : 0, large_ok ? 1 : 0, static_cast<unsigned long long>(large_va));
        return false;
    }
    std::printf("[P3-G8] low32_va1=0x%llx pure_commit_va2=0x%llx pinned_skip=ok large_fallback=0x%llx ok=true\n",
                static_cast<unsigned long long>(va1),
                static_cast<unsigned long long>(va2),
                static_cast<unsigned long long>(large_va));
    return true;
}

bool test_gate9_sai2_text_tool_semantic_binding(const std::string& base_tmp) {
    using recomp::mem::GuestVmaManager;
    using recomp::mem::kMemCommit;
    using recomp::mem::kMemRelease;
    using recomp::mem::kMemReserve;
    using recomp::mem::kPageReadWrite;

    namespace fs = std::filesystem;
    const fs::path work_dir = fs::path(base_tmp) / "sai2_text_semantic";
    const fs::path profiles_dir = work_dir / "profiles";
    std::error_code ec;
    fs::remove_all(work_dir, ec);
    fs::create_directories(profiles_dir, ec);

    // Minimal PE32+ executable (is_dll=false, ts=0x6b28887b, SizeOfImage=0x10000).
    constexpr uint32_t kTs = 0x6b28887bu;
    constexpr uint32_t kSoi = 0x10000u;
    std::vector<uint8_t> raw_pe(0x400u, 0);
    raw_pe[0] = 'M';
    raw_pe[1] = 'Z';
    const uint32_t e_lfanew = 0x80u;
    std::memcpy(raw_pe.data() + 0x3C, &e_lfanew, 4);
    std::memcpy(raw_pe.data() + e_lfanew, "PE\0\0", 4);
    const uint16_t machine = 0x8664u;
    const uint16_t opt_size = 0xF0u;
    const uint16_t chars = 0x0022u; // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    std::memcpy(raw_pe.data() + e_lfanew + 4, &machine, 2);
    std::memcpy(raw_pe.data() + e_lfanew + 8, &kTs, 4);
    std::memcpy(raw_pe.data() + e_lfanew + 20, &opt_size, 2);
    std::memcpy(raw_pe.data() + e_lfanew + 22, &chars, 2);
    const size_t opt_off = e_lfanew + 24;
    const uint16_t magic = 0x020Bu; // PE32+
    const uint32_t sec_align = 0x1000u;
    const uint32_t file_align = 0x200u;
    const uint32_t size_of_headers = 0x200u;
    const uint64_t image_base_hdr = 0x140000000ULL;
    std::memcpy(raw_pe.data() + opt_off + 0, &magic, 2);
    std::memcpy(raw_pe.data() + opt_off + 24, &image_base_hdr, 8);
    std::memcpy(raw_pe.data() + opt_off + 32, &sec_align, 4);
    std::memcpy(raw_pe.data() + opt_off + 36, &file_align, 4);
    std::memcpy(raw_pe.data() + opt_off + 56, &kSoi, 4);
    std::memcpy(raw_pe.data() + opt_off + 60, &size_of_headers, 4);

    const fs::path pe_path = work_dir / "sai2_sem_probe.exe";
    {
        std::ofstream ofs(pe_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(raw_pe.data()), static_cast<std::streamsize>(raw_pe.size()));
    }

    // Allocate a low-39-bit guest region for simulated workspace/builtin tool objects.
    auto& vma = GuestVmaManager::instance();
    const uint64_t heap_va = vma.virtual_alloc(0, 0x10000u, kMemReserve | kMemCommit, kPageReadWrite);
    if (heap_va == 0) return false;
    std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(heap_va)), 0, 0x10000u);

    // Layout inside heap_va:
    //   +0x0000: workspace object
    //   +0x0200: workspace tools pointer array (2 entries: pencil, eraser)
    //   +0x1000..+0x1400: wrappers (builtin marquee, builtin newtext, ws pencil, ws eraser)
    //   +0x2000..+0x2800: inners   (builtin marquee, builtin newtext, ws pencil, ws eraser)
    const uint64_t ws_obj_va = heap_va + 0x0000u;
    const uint64_t ws_tools_va = heap_va + 0x0200u;
    const uint64_t w_marquee = heap_va + 0x1000u;
    const uint64_t w_newtext = heap_va + 0x1100u;
    const uint64_t w_pencil = heap_va + 0x1200u;
    const uint64_t w_eraser = heap_va + 0x1300u;
    const uint64_t i_marquee = heap_va + 0x2000u;
    const uint64_t i_newtext = heap_va + 0x2200u; // deliberately != stale text_tool_vma
    const uint64_t i_pencil = heap_va + 0x2400u;  // deliberately collides with stale text_tool_vma
    const uint64_t i_eraser = heap_va + 0x2600u;

    auto init_tool = [](uint64_t wrapper, uint64_t inner, uint32_t bid, uint32_t type, const char* name) {
        recomp::mem_w<uint64_t>(wrapper + 0x30u, inner);
        recomp::mem_w<uint32_t>(wrapper + 0x3cu, bid);
        recomp::mem_w<uint32_t>(inner + 0x1cu, type);
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(inner + 0xa8u)), name, std::strlen(name) + 1u);
    };
    init_tool(w_marquee, i_marquee, 0u, 1u, "marquee");
    init_tool(w_newtext, i_newtext, 4u, 5u, "newtext");
    init_tool(w_pencil, i_pencil, 1u, 13u, "pencil");
    init_tool(w_eraser, i_eraser, 6u, 15u, "eraser");

    recomp::mem_w<uint64_t>(ws_tools_va + 0u, w_pencil);
    recomp::mem_w<uint64_t>(ws_tools_va + 8u, w_eraser);
    recomp::mem_w<uint64_t>(ws_obj_va + 0x28u, ws_tools_va);
    recomp::mem_w<uint32_t>(ws_obj_va + 0x30u, 2u);

    // Write a profile where text_tool_vma intentionally points to i_pencil (stale/colliding VMA!).
    constexpr uint64_t kActiveToolRva = 0x2000u;
    constexpr uint64_t kWsIndexRva = 0x2200u;
    constexpr uint64_t kWsTableRva = 0x3000u;
    constexpr uint64_t kBuiltinTableRva = 0x4000u;
    {
        char json_buf[2048];
        std::snprintf(
            json_buf, sizeof(json_buf),
            "{\n"
            "  \"schema_version\": 2,\n"
            "  \"app_id\": \"sai2\",\n"
            "  \"pe_timestamp\": \"0x6b28887b\",\n"
            "  \"size_of_image\": \"0x10000\",\n"
            "  \"active_tool_ptr_rva\": \"0x2000\",\n"
            "  \"text_tool_vma\": \"0x%llx\",\n"
            "  \"text_tool_semantic_supported\": \"1\",\n"
            "  \"text_tool_builtin_table_rva\": \"0x4000\",\n"
            "  \"text_tool_builtin_count\": \"10\",\n"
            "  \"text_tool_type_offset\": \"0x1c\",\n"
            "  \"text_tool_type_id\": \"5\",\n"
            "  \"text_tool_name\": \"newtext\",\n"
            "  \"tool_slot_override_supported\": \"1\",\n"
            "  \"tool_slot_eraser_name\": \"eraser\",\n"
            "  \"tool_slot_slots_rva\": \"0x2100\",\n"
            "  \"tool_slot_workspace_index_rva\": \"0x2200\",\n"
            "  \"tool_slot_workspace_table_rva\": \"0x3000\",\n"
            "  \"tool_slot_workspace_stride\": \"0x80\",\n"
            "  \"tool_slot_workspace_tools_offset\": \"0x28\",\n"
            "  \"tool_slot_workspace_count_offset\": \"0x30\",\n"
            "  \"tool_slot_workspace_capacity\": \"16\",\n"
            "  \"tool_slot_inner_offset\": \"0x30\",\n"
            "  \"tool_slot_bid_offset\": \"0x3c\",\n"
            "  \"tool_slot_name_offset\": \"0xa8\",\n"
            "  \"tool_slot_name_capacity\": \"16\",\n"
            "  \"tool_slot_ref_tag\": \"0x90000000\",\n"
            "  \"tool_slot_max_bid\": \"0x0fffffff\",\n"
            "  \"tool_slot_count\": \"3\",\n"
            "  \"tool_slot_override_mask\": \"0x6\"\n"
            "}\n",
            static_cast<unsigned long long>(i_pencil));
        std::ofstream ofs(profiles_dir / "sai2_6b28887b.json");
        ofs << json_buf;
    }

    auto& mm = ModuleManager::instance();
    mm.reset_dynamic_modules_for_tests();
    recomp::apps::set_application_profiles_directory(profiles_dir.string());
    recomp::apps::register_application_overrides();
    mm.register_recompiled_source(
        "sai2_sem_probe.exe",
        RegisteredRecompSource{pe_path.string(), "C:\\SAI2\\sai2_sem_probe.exe", nullptr, ""});
    const uint64_t mod_base = mm.load_library_a("sai2_sem_probe.exe");
    if (mod_base == 0) {
        vma.virtual_free(heap_va, 0, kMemRelease);
        std::fprintf(stderr, "[P3-G9] FAIL: load synthetic exe failed\n");
        return false;
    }

    // Populate workspace table + built-in tool pointer table inside mapped image.
    recomp::mem_w<uint32_t>(mod_base + kWsIndexRva, 0u);
    recomp::mem_w<uint64_t>(mod_base + kWsTableRva, ws_obj_va);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 0u * 8u, w_marquee);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 4u * 8u, w_newtext);

    const std::string summary = recomp::apps::get_last_application_profile_summary();
    // 1. Shifted heap VMA for newtext -> semantic binding must return true.
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_newtext);
    const bool ok_newtext = recomp::apps::is_application_text_tool_active(mod_base);
    // 2. Built-in marquee -> false.
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_marquee);
    const bool ok_marquee = !recomp::apps::is_application_text_tool_active(mod_base);
    // 3. Workspace eraser -> false.
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_eraser);
    const bool ok_eraser = !recomp::apps::is_application_text_tool_active(mod_base);
    // 4. Workspace pencil colliding with stale text_tool_vma -> built-in/workspace binding rejects.
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_pencil);
    const bool ok_stale_collision = !recomp::apps::is_application_text_tool_active(mod_base);
    // 5. Built-in table alone rejects a non-workspace tool colliding with stale text_tool_vma
    //    even if the workspace table is uninitialized (zeroed) or corrupt (wrapping high VA).
    recomp::mem_w<uint64_t>(mod_base + kWsTableRva, 0xFFFFFFFFFFFFFFF0ULL);
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_pencil);
    const bool ok_builtin_alone_reject = !recomp::apps::is_application_text_tool_active(mod_base);
    // 6. Workspace fallback alone rejects a colliding workspace brush before built-ins initialize,
    //    and safely ignores NULL / wrapping high wrapper pointers without faulting.
    recomp::mem_w<uint64_t>(mod_base + kWsTableRva, ws_obj_va);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 0u * 8u, 0xFFFFFFFFFFFFFFF0ULL);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 4u * 8u, 0ULL);
    recomp::mem_w<uint64_t>(ws_tools_va + 0u, 0xFFFFFFFFFFFFFFF0ULL);
    recomp::mem_w<uint64_t>(ws_tools_va + 8u, w_pencil);
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_pencil);
    const bool ok_ws_fallback_and_wrap = !recomp::apps::is_application_text_tool_active(mod_base);
    // 7. Semantic mismatch checks: wrong type with "newtext" name or type=5 with wrong name -> false.
    recomp::mem_w<uint64_t>(ws_tools_va + 0u, w_pencil);
    recomp::mem_w<uint64_t>(ws_tools_va + 8u, w_eraser);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 0u * 8u, w_marquee);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 4u * 8u, w_newtext);
    recomp::mem_w<uint32_t>(i_newtext + 0x1cu, 13u); // wrong type, right name
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_newtext);
    const bool ok_wrong_type = !recomp::apps::is_application_text_tool_active(mod_base);
    recomp::mem_w<uint32_t>(i_newtext + 0x1cu, 5u);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(i_newtext + 0xa8u)), "nottext", 8u);
    const bool ok_wrong_name = !recomp::apps::is_application_text_tool_active(mod_base);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(i_newtext + 0xa8u)), "newtext", 8u);
    // 8. Before either table is initialized, fall back to text_tool_vma.
    recomp::mem_w<uint64_t>(mod_base + kWsTableRva, 0ULL);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 0u * 8u, 0ULL);
    recomp::mem_w<uint64_t>(mod_base + kBuiltinTableRva + 4u * 8u, 0ULL);
    recomp::mem_w<uint64_t>(mod_base + kActiveToolRva, i_pencil);
    const bool ok_fallback = recomp::apps::is_application_text_tool_active(mod_base);

    // 9. Semantic-only profile (no text_tool_vma) loads cleanly with text=semantic.
    auto reload_profile = [&](const std::string& json_text) -> uint64_t {
        mm.reset_dynamic_modules_for_tests();
        std::ofstream ofs(profiles_dir / "sai2_6b28887b.json", std::ios::trunc);
        ofs << json_text;
        ofs.close();
        recomp::apps::set_application_profiles_directory(profiles_dir.string());
        recomp::apps::register_application_overrides();
        mm.register_recompiled_source(
            "sai2_sem_probe.exe",
            RegisteredRecompSource{pe_path.string(), "C:\\SAI2\\sai2_sem_probe.exe", nullptr, ""});
        return mm.load_library_a("sai2_sem_probe.exe");
    };
    const uint64_t mod_sem_only = reload_profile(
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"app_id\": \"sai2\",\n"
        "  \"pe_timestamp\": \"0x6b28887b\",\n"
        "  \"size_of_image\": \"0x10000\",\n"
        "  \"active_tool_ptr_rva\": \"0x2000\",\n"
        "  \"text_tool_semantic_supported\": \"1\",\n"
        "  \"text_tool_builtin_table_rva\": \"0x4000\",\n"
        "  \"text_tool_builtin_count\": \"10\",\n"
        "  \"text_tool_type_offset\": \"0x1c\",\n"
        "  \"text_tool_type_id\": \"5\",\n"
        "  \"text_tool_name\": \"newtext\",\n"
        "  \"text_tool_inner_offset\": \"0x30\",\n"
        "  \"text_tool_name_offset\": \"0xa8\",\n"
        "  \"text_tool_name_capacity\": \"16\"\n"
        "}\n");
    bool ok_sem_only = false;
    std::string sem_only_summary;
    if (mod_sem_only != 0) {
        sem_only_summary = recomp::apps::get_last_application_profile_summary();
        recomp::mem_w<uint64_t>(mod_sem_only + kBuiltinTableRva + 4u * 8u, w_newtext);
        recomp::mem_w<uint64_t>(mod_sem_only + kActiveToolRva, i_newtext);
        const bool is_txt = recomp::apps::is_application_text_tool_active(mod_sem_only);
        recomp::mem_w<uint64_t>(mod_sem_only + kActiveToolRva, i_pencil);
        const bool not_txt = !recomp::apps::is_application_text_tool_active(mod_sem_only);
        ok_sem_only = (sem_only_summary.find("text=semantic ") != std::string::npos) &&
                      is_txt && not_txt;
    }

    // 10. Invalid semantic config WITH valid text_tool_vma degrades to vma_only(semantic_invalid).
    char deg_buf[1024];
    std::snprintf(
        deg_buf, sizeof(deg_buf),
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"app_id\": \"sai2\",\n"
        "  \"pe_timestamp\": \"0x6b28887b\",\n"
        "  \"size_of_image\": \"0x10000\",\n"
        "  \"active_tool_ptr_rva\": \"0x2000\",\n"
        "  \"text_tool_vma\": \"0x%llx\",\n"
        "  \"text_tool_semantic_supported\": \"1\",\n"
        "  \"text_tool_builtin_table_rva\": \"0x4000\",\n"
        "  \"text_tool_builtin_count\": \"0\",\n"
        "  \"text_tool_type_offset\": \"0x1c\",\n"
        "  \"text_tool_type_id\": \"5\",\n"
        "  \"text_tool_name\": \"newtext\"\n"
        "}\n",
        static_cast<unsigned long long>(i_newtext));
    const uint64_t mod_degraded = reload_profile(deg_buf);
    bool ok_degraded = false;
    std::string deg_summary;
    if (mod_degraded != 0) {
        deg_summary = recomp::apps::get_last_application_profile_summary();
        recomp::mem_w<uint64_t>(mod_degraded + kActiveToolRva, i_newtext);
        ok_degraded = (deg_summary.find("text=vma_only(semantic_invalid)") != std::string::npos) &&
                      recomp::apps::is_application_text_tool_active(mod_degraded);
    }

    // 11. Invalid semantic config WITHOUT text_tool_vma fails closed atomically:
    //     profile stays disabled(text_tool_semantic_invalid) AND stylus_slot_layout must NOT leak!
    const uint64_t mod_atomic_reject = reload_profile(
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"app_id\": \"sai2\",\n"
        "  \"pe_timestamp\": \"0x6b28887b\",\n"
        "  \"size_of_image\": \"0x10000\",\n"
        "  \"active_tool_ptr_rva\": \"0x2000\",\n"
        "  \"text_tool_semantic_supported\": \"1\",\n"
        "  \"text_tool_builtin_table_rva\": \"0x4000\",\n"
        "  \"text_tool_builtin_count\": \"0\",\n"
        "  \"text_tool_type_offset\": \"0x1c\",\n"
        "  \"text_tool_type_id\": \"5\",\n"
        "  \"text_tool_name\": \"newtext\",\n"
        "  \"tool_slot_override_supported\": \"1\",\n"
        "  \"tool_slot_eraser_name\": \"eraser\",\n"
        "  \"tool_slot_slots_rva\": \"0x2100\",\n"
        "  \"tool_slot_workspace_index_rva\": \"0x2200\",\n"
        "  \"tool_slot_workspace_table_rva\": \"0x3000\",\n"
        "  \"tool_slot_workspace_stride\": \"0x80\",\n"
        "  \"tool_slot_workspace_tools_offset\": \"0x28\",\n"
        "  \"tool_slot_workspace_count_offset\": \"0x30\",\n"
        "  \"tool_slot_workspace_capacity\": \"16\",\n"
        "  \"tool_slot_inner_offset\": \"0x30\",\n"
        "  \"tool_slot_bid_offset\": \"0x3c\",\n"
        "  \"tool_slot_name_offset\": \"0xa8\",\n"
        "  \"tool_slot_name_capacity\": \"16\",\n"
        "  \"tool_slot_ref_tag\": \"0x90000000\",\n"
        "  \"tool_slot_max_bid\": \"0x0fffffff\",\n"
        "  \"tool_slot_count\": \"3\",\n"
        "  \"tool_slot_override_mask\": \"0x6\"\n"
        "}\n");
    bool ok_atomic_reject = false;
    std::string rej_summary;
    if (mod_atomic_reject != 0) {
        rej_summary = recomp::apps::get_last_application_profile_summary();
        recomp::mem_w<uint64_t>(mod_atomic_reject + kActiveToolRva, i_newtext);
        ok_atomic_reject =
            (rej_summary == "disabled(text_tool_semantic_invalid)") &&
            (recomp::apps::get_application_stylus_slot_layout() == nullptr) &&
            !recomp::apps::is_application_text_tool_active(mod_atomic_reject);
    }

    mm.reset_dynamic_modules_for_tests();
    recomp::apps::set_application_profiles_directory("");
    vma.virtual_free(heap_va, 0, kMemRelease);
    fs::remove_all(work_dir, ec);

    const bool ok_summary = summary.find("text=semantic+vma") != std::string::npos;
    if (!ok_summary || !ok_newtext || !ok_marquee || !ok_eraser || !ok_stale_collision ||
        !ok_builtin_alone_reject || !ok_ws_fallback_and_wrap || !ok_wrong_type || !ok_wrong_name ||
        !ok_fallback || !ok_sem_only || !ok_degraded || !ok_atomic_reject) {
        std::fprintf(
            stderr,
            "[P3-G9] FAIL: summary='%s' newtext=%d marquee=%d eraser=%d stale_reject=%d "
            "builtin_only=%d ws_wrap=%d wrong_type=%d wrong_name=%d fallback=%d "
            "sem_only=%d('%s') degraded=%d('%s') atomic_reject=%d('%s')\n",
            summary.c_str(), ok_newtext ? 1 : 0, ok_marquee ? 1 : 0, ok_eraser ? 1 : 0,
            ok_stale_collision ? 1 : 0, ok_builtin_alone_reject ? 1 : 0,
            ok_ws_fallback_and_wrap ? 1 : 0, ok_wrong_type ? 1 : 0, ok_wrong_name ? 1 : 0,
            ok_fallback ? 1 : 0, ok_sem_only ? 1 : 0, sem_only_summary.c_str(),
            ok_degraded ? 1 : 0, deg_summary.c_str(), ok_atomic_reject ? 1 : 0,
            rej_summary.c_str());
        return false;
    }
    std::printf("[P3-G9] text_semantic=ok shifted_vma=true stale_collision_rejected=true wrap_safe=true atomic_reject=true fallback=true\n");
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2) g_asset_dir = argv[1];
    recomp::mem::init_guest_heap();
    recomp::os::register_core_hle_modules_and_exports();

    const std::string base_tmp = g_asset_dir.empty() ? "/tmp/sai2_p3_sandbox" : (g_asset_dir + "/sandbox");
    configure_sandbox_roots(base_tmp + "/c", base_tmp + "/saf");

    uint32_t fail_mask = 0;
    if (!test_gate1_multimodule_and_wine_version()) fail_mask |= (1u << 0);
    bool g2 = false, g3 = false;
    test_gate2_and_gate3_saf_open_save(g2, g3);
    if (!g2) fail_mask |= (1u << 1);
    if (!g3) fail_mask |= (1u << 2);
    if (!test_gate4_com_file_dialog_low39()) fail_mask |= (1u << 3);
    if (!test_gate5_sai2_9_hard_gates()) fail_mask |= (1u << 4);
    if (!test_gate6_ntdll_kernel_and_cleanroom_ini()) fail_mask |= (1u << 5);
    if (!test_gate7_four_locales_and_lpk_rdata()) fail_mask |= (1u << 6);
    if (!test_gate8_virtual_alloc_low32_and_commit_safety()) fail_mask |= (1u << 7);
    if (!test_gate9_sai2_text_tool_semantic_binding(base_tmp)) fail_mask |= (1u << 8);

    std::printf("[P3-SUITE] fail_mask=0x%x (g1_mod=%s g2_open=%s g3_save=%s g4_com=%s g5_gates=%s g6_os_ini=%s g7_i18n_lpk=%s g8_vma_low32=%s g9_text_sem=%s)\n",
                fail_mask,
                (fail_mask & (1u << 0)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 1)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 2)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 3)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 4)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 5)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 6)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 7)) ? "FAIL" : "PASS",
                (fail_mask & (1u << 8)) ? "FAIL" : "PASS");
    return static_cast<int>(fail_mask);
}
