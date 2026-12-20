#pragma once

#include "recomp_helpers.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace recomp::ldr {

// Exported descriptor required by every offline-recompiled librecomp_<name>.so.
struct RecompModuleDesc {
    uint32_t abi_version;
    RecompFn (*lookup_rva)(uint32_t rva) noexcept;
    uintptr_t* mod_base_slot;
};

using HleThunkFn = void (*)(CPUContext* ctx);

enum class ModKind : uint8_t { HleBuiltin, RecompiledPe, DataOnly };

inline constexpr uint32_t kLoadLibraryAsDatafile = 0x00000002u;
inline constexpr uint32_t kDllProcessDetach = 0u;
inline constexpr uint32_t kDllProcessAttach = 1u;

// Low-39-bit synthetic VA range for unified HLE thunks
inline constexpr uint64_t kHleStubBase = 0x000000007F010000ULL;
inline constexpr uint64_t kHleStubStride = 16ULL;

struct LoadedModule {
    std::string name_lower;
    std::string win_full_path;
    ModKind kind = ModKind::RecompiledPe;
    uintptr_t base = 0; // Low-39-bit 64 KiB aligned base (also HMODULE)
    uint32_t size_of_image = 0;
    uint32_t entry_rva = 0;
    uint32_t export_rva = 0;
    uint32_t export_size = 0;
    uint32_t pdata_rva = 0;
    uint32_t pdata_size = 0;
    uint32_t rsrc_rva = 0;
    uint32_t rsrc_size = 0;
    bool is_dll = false;
    bool owns_vma = false;
    bool relocs_stripped = false;
    uint32_t iat_resolved_count = 0;
    uint32_t iat_total_count = 0;
    int32_t ref_count = 1;
    bool dll_main_called = false;
    bool initializing = false;
    void* host_so_handle = nullptr;
    RecompFn (*lookup_rva)(uint32_t) noexcept = nullptr;
    uintptr_t* mod_base_slot = nullptr;
};

struct RegisteredRecompSource {
    std::string pe_host_path;
    std::string win_logical_path;
    const RecompModuleDesc* desc = nullptr;
    std::string host_so_path; // Optional dlopen path if desc == nullptr
};

class ModuleManager {
public:
    static ModuleManager& instance() {
        static ModuleManager inst;
        return inst;
    }

    // Normalize DLL/EXE name: strip directory prefix, lowercase, append .dll if no extension.
    static std::string normalize_module_name(const char* raw_name);

    // Apply API-set, kernelbase->kernel32, sechost->advapi32 routing.
    static std::string route_canonical_name(const std::string& lower_name);

    // Register a builtin HLE module (e.g. "kernel32.dll", "ntdll.dll", "userenv.dll") with pseudo HMODULE.
    uint64_t register_hle_module(const char* dll_name, uint64_t pseudo_base = 0);

    // Register an HLE export (by name and/or ordinal != 0); returns synthetic low-39-bit stub VA.
    uint64_t register_hle_export(const char* dll_name, const char* sym_name, HleThunkFn fn, uint16_t ordinal = 0);

    // Lookup HLE stub VA by DLL name and symbol name or ordinal ((uintptr_t)name_or_ord <= 0xFFFF).
    uint64_t lookup_hle_stub_va(const std::string& dll_lower, const char* name_or_ord) const;

    // Dispatch a synthetic HLE stub VA; returns true if handled (simulating Win64 RET).
    bool try_dispatch_hle(CPUContext* ctx, uint64_t target_va) const;

    // Register an offline-recompiled PE + RecompModuleDesc (or .so path) for LoadLibraryW/A discovery.
    void register_recompiled_source(const char* dll_name, RegisteredRecompSource src);

    // Mark a DLL name as blocked from disk hijack loading (always resolves to HleBuiltin, e.g. userenv.dll).
    void block_hijack_dll(const char* dll_name);
    bool is_hijack_blocked(const char* dll_name) const;

    // Fast lock-free-friendly code VA lookup across all loaded RecompiledPe modules.
    RecompFn resolve_code_va(uint64_t guest_rip) const noexcept;

    // Resolve export by name or ordinal, transparently following PE Export Forwarders ("DLL.Sym" / "DLL.#Ord").
    uint64_t get_proc_address(uint64_t hmodule, const char* name_or_ord);

    // Load module with cyclic-dependency safety, DIR64 relocations, .pdata registration,
    // cross-module IAT patching, and reverse-topological DllMain invocation outside locks.
    uint64_t load_library_a(const char* name);
    uint64_t load_library_ex_a(const char* name, uint32_t flags);
    uint64_t load_library_ex_w(const char16_t* name, uint32_t flags);
    uint64_t get_module_handle_a(const char* name) const;
    uint64_t get_module_handle_w(const char16_t* name) const;
    bool free_library(uint64_t hmodule);

    // Load a PE32+ file directly as DataOnly (LOAD_LIBRARY_AS_DATAFILE) from a host path.
    uint64_t load_datafile_from_host_path(const char* logical_name, const char* host_path);

    // Direct registration helpers (used by standalone PE runner / unit tests).
    void register_module(LoadedModule* mod);
    void unregister_module(const char* name);
    std::string get_module_file_name(uint64_t hmodule) const;
    bool get_module_snapshot(const char* name, LoadedModule& out) const;

    // PE .rsrc resource access directly on low-39-bit mapped PE images (RecompiledPe or DataOnly).
    bool find_resource_data(uint64_t hmodule, uint32_t type_id, uint32_t name_id, uint16_t lang_id,
                            uint64_t* out_data_va, uint32_t* out_size) const;
    bool load_string_w(uint64_t hmodule, uint32_t string_id, std::u16string& out_str) const;

    // Optional pre-boot hook invoked after PE mapping/reloc and BEFORE DllMain/entry (e.g. .lpk .rdata patch).
    using PreBootPatchFn = std::function<void(const LoadedModule&, const std::vector<uint8_t>&)>;
    void set_pre_boot_patch_hook(PreBootPatchFn fn);

    void reset_dynamic_modules_for_tests();

private:
    ModuleManager() = default;

    LoadedModule* find_by_base_locked(uintptr_t base) const;
    uint64_t load_internal(const std::string& canonical_name, uint32_t flags,
                           std::vector<std::shared_ptr<LoadedModule>>& pending_dllmains);

    struct HleStubRecord {
        uint64_t stub_va = 0;
        std::string dll_lower;
        std::string sym_name;
        uint16_t ordinal = 0;
        HleThunkFn fn = nullptr;
    };

    mutable std::mutex mu_;
    uint64_t next_hle_pseudo_base_ = 0x0000000070000000ULL;
    std::vector<HleStubRecord> hle_stubs_;
    std::unordered_map<std::string, uint64_t> hle_by_dll_sym_; // "dll!sym" -> stub_va
    std::unordered_map<std::string, uint64_t> hle_by_dll_ord_; // "dll!#ord" -> stub_va
    std::unordered_map<std::string, bool> blocked_hijack_;
    std::unordered_map<std::string, RegisteredRecompSource> recomp_sources_;

    std::unordered_map<std::string, std::shared_ptr<LoadedModule>> owned_mods_;
    std::unordered_map<std::string, LoadedModule*> by_name_;
    LoadedModule* main_exe_mod_ = nullptr;
    std::vector<LoadedModule*> sorted_code_mods_;
    PreBootPatchFn pre_boot_patch_hook_;
};

} // namespace recomp::ldr
