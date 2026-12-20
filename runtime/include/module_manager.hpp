#pragma once

#include "recomp_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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

enum class ModKind : uint8_t { HleBuiltin, RecompiledPe, DataOnly };

struct LoadedModule {
    std::string name_lower;
    ModKind kind = ModKind::RecompiledPe;
    uintptr_t base = 0; // Low-39-bit 64 KiB aligned base (also HMODULE)
    uint32_t size_of_image = 0;
    uint32_t entry_rva = 0;
    uint32_t export_rva = 0;
    uint32_t export_size = 0;
    uint32_t pdata_rva = 0;
    uint32_t pdata_size = 0;
    int32_t ref_count = 1;
    bool dll_main_called = false;
    void* host_so_handle = nullptr;
    RecompFn (*lookup_rva)(uint32_t) noexcept = nullptr;
};

class ModuleManager {
public:
    static ModuleManager& instance() {
        static ModuleManager inst;
        return inst;
    }

    RecompFn resolve_code_va(uint64_t guest_rip) const noexcept {
        for (const auto* m : sorted_code_mods_) {
            if (guest_rip >= m->base && guest_rip < m->base + m->size_of_image) {
                return m->lookup_rva ? m->lookup_rva(static_cast<uint32_t>(guest_rip - m->base)) : nullptr;
            }
        }
        return nullptr;
    }

    uint64_t get_proc_address(uint64_t hmodule, const char* name_or_ord) {
        LoadedModule* mod = find_by_base(hmodule);
        if (!mod) return 0;
        if (mod->kind == ModKind::HleBuiltin) {
            return lookup_hle_stub_va(mod->name_lower, name_or_ord);
        }
        if (mod->export_rva == 0) return 0;
        const auto* base = reinterpret_cast<const uint8_t*>(mod->base);
        const uint8_t* exp = base + mod->export_rva;
        const uint32_t ord_base = *reinterpret_cast<const uint32_t*>(exp + 16);
        const uint32_t num_funcs = *reinterpret_cast<const uint32_t*>(exp + 20);
        const uint32_t num_names = *reinterpret_cast<const uint32_t*>(exp + 24);
        const auto* addr_tbl = reinterpret_cast<const uint32_t*>(base + *reinterpret_cast<const uint32_t*>(exp + 28));
        const auto* name_tbl = reinterpret_cast<const uint32_t*>(base + *reinterpret_cast<const uint32_t*>(exp + 32));
        const auto* ord_tbl = reinterpret_cast<const uint16_t*>(base + *reinterpret_cast<const uint32_t*>(exp + 36));
        uint32_t func_rva = 0;
        const uintptr_t raw_arg = reinterpret_cast<uintptr_t>(name_or_ord);
        if ((raw_arg >> 16) == 0) {
            const uint32_t idx = static_cast<uint32_t>(raw_arg) - ord_base;
            if (idx >= num_funcs) return 0;
            func_rva = addr_tbl[idx];
        } else {
            for (uint32_t i = 0; i < num_names; ++i) {
                const char* sym = reinterpret_cast<const char*>(base + name_tbl[i]);
                if (std::strcmp(sym, name_or_ord) == 0) {
                    func_rva = addr_tbl[ord_tbl[i]];
                    break;
                }
            }
        }
        if (func_rva == 0) return 0;
        // Detect Export Forwarder (e.g. "NTDLL.RtlEnterCriticalSection")
        if (func_rva >= mod->export_rva && func_rva < mod->export_rva + mod->export_size) {
            std::string fwd(reinterpret_cast<const char*>(base + func_rva));
            const size_t dot = fwd.find('.');
            if (dot == std::string::npos) return 0;
            const std::string target_dll = fwd.substr(0, dot) + ".dll";
            const std::string target_sym = fwd.substr(dot + 1);
            const uint64_t target_hmod = load_library_a(target_dll.c_str());
            if (!target_hmod) return 0;
            if (!target_sym.empty() && target_sym[0] == '#') {
                const uintptr_t ord = static_cast<uintptr_t>(std::strtoul(target_sym.c_str() + 1, nullptr, 10));
                return get_proc_address(target_hmod, reinterpret_cast<const char*>(ord));
            }
            return get_proc_address(target_hmod, target_sym.c_str());
        }
        return mod->base + func_rva;
    }

    uint64_t load_library_a(const char* name);
    void register_module(LoadedModule* mod);
    void unregister_module(const char* name);

private:
    LoadedModule* find_by_base(uintptr_t base);
    uint64_t lookup_hle_stub_va(const std::string& dll, const char* sym);

    std::mutex mu_;
    std::unordered_map<std::string, LoadedModule*> by_name_;
    std::vector<LoadedModule*> sorted_code_mods_;
};

} // namespace recomp::ldr
