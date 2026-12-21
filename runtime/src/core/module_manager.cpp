#include "crash_reporter.hpp"
#include "guest_path.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "module_manager.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#endif
#if defined(__ANDROID__)
#include <android/log.h>
#endif

extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);

namespace recomp::eh {

static std::mutex g_pdata_mu;
static std::vector<ModulePdata> g_pdata_modules;

void register_module_pdata(const ModulePdata& mod) {
    std::lock_guard<std::mutex> lk(g_pdata_mu);
    for (auto& m : g_pdata_modules) {
        if (m.base == mod.base) {
            m = mod;
            return;
        }
    }
    g_pdata_modules.push_back(mod);
}

void unregister_module_pdata(uintptr_t base) {
    std::lock_guard<std::mutex> lk(g_pdata_mu);
    g_pdata_modules.erase(
        std::remove_if(g_pdata_modules.begin(), g_pdata_modules.end(),
                       [base](const ModulePdata& m) { return m.base == base; }),
        g_pdata_modules.end());
}

const ModulePdata* find_module_by_pc(uint64_t pc) noexcept {
    std::lock_guard<std::mutex> lk(g_pdata_mu);
    for (const auto& m : g_pdata_modules) {
        if (pc >= m.base && pc < m.base + m.size_of_image) {
            return &m;
        }
    }
    return nullptr;
}

} // namespace recomp::eh

namespace recomp::ldr {

namespace {

std::string to_lower_ascii(const char* s) {
    std::string out;
    if (!s) return out;
    while (*s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*s++))));
    }
    return out;
}

uint16_t rd_u16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

uint32_t rd_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t rd_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

bool read_file_bytes(const char* path, std::vector<uint8_t>& out) {
    if (!path || !*path) return false;
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamsize sz = ifs.tellg();
    if (sz < 0x100) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

} // namespace

std::string ModuleManager::normalize_module_name(const char* raw_name) {
    if (!raw_name || !*raw_name) return {};
    std::string s = to_lower_ascii(raw_name);
    const size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) {
        s = s.substr(slash + 1);
    }
    if (!s.empty() && s.find('.') == std::string::npos) {
        s += ".dll";
    }
    return s;
}

std::string ModuleManager::route_canonical_name(const std::string& lower_name) {
    if (lower_name.rfind("api-ms-win-core-", 0) == 0 ||
        lower_name.rfind("ext-ms-win-kernel32-", 0) == 0 ||
        lower_name == "kernelbase.dll") {
        return "kernel32.dll";
    }
    if (lower_name == "sechost.dll" || lower_name.rfind("api-ms-win-security-", 0) == 0) {
        return "advapi32.dll";
    }
    if (lower_name.rfind("api-ms-win-crt-", 0) == 0) {
        return "ucrtbase.dll";
    }
    return lower_name;
}

uint64_t ModuleManager::register_hle_module(const char* dll_name, uint64_t pseudo_base) {
    const std::string key = route_canonical_name(normalize_module_name(dll_name));
    if (key.empty()) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    if (it != by_name_.end() && it->second && it->second->kind == ModKind::HleBuiltin) {
        return static_cast<uint64_t>(it->second->base);
    }
    auto mod = std::make_shared<LoadedModule>();
    mod->name_lower = key;
    mod->win_full_path = "C:\\Windows\\System32\\" + key;
    mod->kind = ModKind::HleBuiltin;
    if (pseudo_base != 0) {
        mod->base = static_cast<uintptr_t>(pseudo_base);
    } else {
        mod->base = static_cast<uintptr_t>(next_hle_pseudo_base_);
        next_hle_pseudo_base_ += 0x00100000ULL;
    }
    mod->size_of_image = 0x10000u;
    mod->ref_count = 1;
    mod->dll_main_called = true;
    owned_mods_[key] = mod;
    by_name_[key] = mod.get();
    return static_cast<uint64_t>(mod->base);
}

uint64_t ModuleManager::register_hle_export(const char* dll_name, const char* sym_name, HleThunkFn fn,
                                            uint16_t ordinal) {
    if (!dll_name || !fn) return 0;
    const std::string key = route_canonical_name(normalize_module_name(dll_name));
    register_hle_module(key.c_str());

    std::lock_guard<std::mutex> lk(mu_);
    if (sym_name && *sym_name) {
        const std::string skey = key + "!" + sym_name;
        auto it = hle_by_dll_sym_.find(skey);
        if (it != hle_by_dll_sym_.end()) {
            const size_t idx = static_cast<size_t>((it->second - kHleStubBase) / kHleStubStride);
            hle_stubs_[idx].fn = fn;
            if (ordinal != 0) {
                hle_stubs_[idx].ordinal = ordinal;
                hle_by_dll_ord_[key + "!#" + std::to_string(ordinal)] = it->second;
            }
            return it->second;
        }
    }
    const uint64_t stub_va = kHleStubBase + static_cast<uint64_t>(hle_stubs_.size()) * kHleStubStride;
    HleStubRecord rec{};
    rec.stub_va = stub_va;
    rec.dll_lower = key;
    rec.sym_name = sym_name ? sym_name : "";
    rec.ordinal = ordinal;
    rec.fn = fn;
    hle_stubs_.push_back(rec);
    if (!rec.sym_name.empty()) {
        hle_by_dll_sym_[key + "!" + rec.sym_name] = stub_va;
    }
    if (ordinal != 0) {
        hle_by_dll_ord_[key + "!#" + std::to_string(ordinal)] = stub_va;
    }
    return stub_va;
}

uint64_t ModuleManager::lookup_hle_stub_va(const std::string& dll_lower, const char* name_or_ord) const {
    if (!name_or_ord) return 0;
    const std::string key = route_canonical_name(dll_lower);
    const uintptr_t raw = reinterpret_cast<uintptr_t>(name_or_ord);
    std::lock_guard<std::mutex> lk(mu_);
    if ((raw >> 16) == 0) {
        auto it = hle_by_dll_ord_.find(key + "!#" + std::to_string(static_cast<uint32_t>(raw)));
        return (it != hle_by_dll_ord_.end()) ? it->second : 0ULL;
    }
    auto it = hle_by_dll_sym_.find(key + "!" + name_or_ord);
    return (it != hle_by_dll_sym_.end()) ? it->second : 0ULL;
}

bool ModuleManager::try_dispatch_hle(CPUContext* ctx, uint64_t target_va) const {
    if (target_va < kHleStubBase || ((target_va - kHleStubBase) % kHleStubStride) != 0) {
        return false;
    }
    HleThunkFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t idx = static_cast<size_t>((target_va - kHleStubBase) / kHleStubStride);
        if (idx >= hle_stubs_.size()) return false;
        fn = hle_stubs_[idx].fn;
    }
    if (!fn) return false;
    fn(ctx);
    // Simulate x86_64 RET: pop return RIP pushed by Guest CALL
    ctx->rip = recomp::mem_r<uint64_t>(ctx->gpr[4]);
    ctx->gpr[4] += 8ULL;
    return true;
}

void ModuleManager::register_recompiled_source(const char* dll_name, RegisteredRecompSource src) {
    const std::string key = route_canonical_name(normalize_module_name(dll_name));
    if (key.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    recomp_sources_[key] = std::move(src);
}

void ModuleManager::block_hijack_dll(const char* dll_name) {
    const std::string key = normalize_module_name(dll_name);
    if (key.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    blocked_hijack_[key] = true;
}

bool ModuleManager::is_hijack_blocked(const char* dll_name) const {
    const std::string key = normalize_module_name(dll_name);
    std::lock_guard<std::mutex> lk(mu_);
    return blocked_hijack_.find(key) != blocked_hijack_.end();
}

void ModuleManager::set_pre_boot_patch_hook(PreBootPatchFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    pre_boot_patch_hook_ = std::move(fn);
}

RecompFn ModuleManager::resolve_code_va(uint64_t guest_rip) const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    // Compact sorted array (<32 modules typically); binary search in <10ns.
    auto it = std::upper_bound(
        sorted_code_mods_.begin(), sorted_code_mods_.end(), guest_rip,
        [](uint64_t rip, const LoadedModule* m) { return rip < static_cast<uint64_t>(m->base); });
    if (it != sorted_code_mods_.begin()) {
        const LoadedModule* m = *(it - 1);
        if (guest_rip >= m->base && guest_rip < m->base + m->size_of_image) {
            return m->lookup_rva ? m->lookup_rva(static_cast<uint32_t>(guest_rip - m->base)) : nullptr;
        }
    }
    return nullptr;
}

void ModuleManager::register_module(LoadedModule* mod) {
    if (!mod) return;
    std::lock_guard<std::mutex> lk(mu_);
    by_name_[mod->name_lower] = mod;
    if (mod->kind == ModKind::RecompiledPe) {
        if (!mod->is_dll) main_exe_mod_ = mod;
        auto it = std::find(sorted_code_mods_.begin(), sorted_code_mods_.end(), mod);
        if (it == sorted_code_mods_.end()) {
            sorted_code_mods_.push_back(mod);
        }
        std::sort(sorted_code_mods_.begin(), sorted_code_mods_.end(),
                  [](const LoadedModule* a, const LoadedModule* b) { return a->base < b->base; });
        if (mod->pdata_rva != 0 && mod->pdata_size != 0) {
            recomp::eh::register_module_pdata(
                recomp::eh::ModulePdata{mod->base, mod->size_of_image, mod->pdata_rva, mod->pdata_size});
        }
        recomp::diag::register_crash_module(
            mod->base, mod->size_of_image, mod->pdata_rva, mod->pdata_size, mod->name_lower.c_str());
    }
}

void ModuleManager::unregister_module(const char* name) {
    if (!name || !*name) return;
    const std::string key = route_canonical_name(normalize_module_name(name));
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    if (it == by_name_.end()) return;
    LoadedModule* mod = it->second;
    by_name_.erase(it);
    sorted_code_mods_.erase(std::remove(sorted_code_mods_.begin(), sorted_code_mods_.end(), mod),
                            sorted_code_mods_.end());
    if (mod) {
        if (main_exe_mod_ == mod) main_exe_mod_ = nullptr;
        recomp::eh::unregister_module_pdata(mod->base);
        recomp::diag::unregister_crash_module(mod->base);
    }
}

LoadedModule* ModuleManager::find_by_base_locked(uintptr_t base) const {
    for (const auto& kv : by_name_) {
        if (kv.second && kv.second->base == base) {
            return kv.second;
        }
    }
    return nullptr;
}

uint64_t ModuleManager::get_proc_address(uint64_t hmodule, const char* name_or_ord) {
    ModKind kind = ModKind::RecompiledPe;
    std::string dll_lower;
    uintptr_t mod_base = 0;
    uint32_t exp_rva = 0, exp_size = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        LoadedModule* mod = find_by_base_locked(static_cast<uintptr_t>(hmodule));
        if (!mod) return 0;
        kind = mod->kind;
        dll_lower = mod->name_lower;
        mod_base = mod->base;
        exp_rva = mod->export_rva;
        exp_size = mod->export_size;
    }

    if (kind == ModKind::HleBuiltin) {
        return lookup_hle_stub_va(dll_lower, name_or_ord);
    }
    if (exp_rva == 0 || mod_base == 0 || !name_or_ord) return 0;

    const auto* base = reinterpret_cast<const uint8_t*>(mod_base);
    const uint8_t* exp = base + exp_rva;
    const uint32_t ord_base = rd_u32(exp + 16);
    const uint32_t num_funcs = rd_u32(exp + 20);
    const uint32_t num_names = rd_u32(exp + 24);
    const uint32_t addr_rva = rd_u32(exp + 28);
    const uint32_t name_rva = rd_u32(exp + 32);
    const uint32_t ord_rva = rd_u32(exp + 36);
    const auto* addr_tbl = reinterpret_cast<const uint32_t*>(base + addr_rva);
    const auto* name_tbl = reinterpret_cast<const uint32_t*>(base + name_rva);
    const auto* ord_tbl = reinterpret_cast<const uint16_t*>(base + ord_rva);

    uint32_t func_rva = 0;
    const uintptr_t raw_arg = reinterpret_cast<uintptr_t>(name_or_ord);
    if ((raw_arg >> 16) == 0) {
        const uint32_t ord = static_cast<uint32_t>(raw_arg);
        if (ord < ord_base) return 0;
        const uint32_t idx = ord - ord_base;
        if (idx >= num_funcs) return 0;
        func_rva = addr_tbl[idx];
    } else {
        for (uint32_t i = 0; i < num_names; ++i) {
            const char* sym = reinterpret_cast<const char*>(base + name_tbl[i]);
            if (std::strcmp(sym, name_or_ord) == 0) {
                const uint16_t ord_idx = ord_tbl[i];
                if (ord_idx < num_funcs) {
                    func_rva = addr_tbl[ord_idx];
                }
                break;
            }
        }
    }
    if (func_rva == 0) return 0;

    // Detect PE Export Forwarder string (e.g. "NTDLL.RtlEnterCriticalSection" or "MOD_B.#6")
    if (func_rva >= exp_rva && func_rva < exp_rva + exp_size) {
        const std::string fwd(reinterpret_cast<const char*>(base + func_rva));
        const size_t dot = fwd.find('.');
        if (dot == std::string::npos) return 0;
        const std::string target_dll = fwd.substr(0, dot) + ".dll";
        const std::string target_sym = fwd.substr(dot + 1);
        const uint64_t target_hmod = load_library_a(target_dll.c_str());
        if (target_hmod == 0) return 0;
        if (!target_sym.empty() && target_sym[0] == '#') {
            const uintptr_t ord = static_cast<uintptr_t>(std::strtoul(target_sym.c_str() + 1, nullptr, 10));
            return get_proc_address(target_hmod, reinterpret_cast<const char*>(ord));
        }
        return get_proc_address(target_hmod, target_sym.c_str());
    }
    return static_cast<uint64_t>(mod_base) + func_rva;
}

uint64_t ModuleManager::load_internal(const std::string& canonical_name, uint32_t flags,
                                      std::vector<std::shared_ptr<LoadedModule>>& pending_dllmains) {
    if (canonical_name.empty()) return 0;
    const bool data_only = (flags & kLoadLibraryAsDatafile) != 0;

    RegisteredRecompSource src{};
    bool has_source = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Blocked hijack DLLs (e.g. userenv.dll) ALWAYS return HleBuiltin and never load disk binaries.
        if (blocked_hijack_.find(canonical_name) != blocked_hijack_.end()) {
            auto hit = by_name_.find(canonical_name);
            if (hit != by_name_.end() && hit->second) {
                hit->second->ref_count++;
                return static_cast<uint64_t>(hit->second->base);
            }
            return 0;
        }
        auto it = by_name_.find(canonical_name);
        if (it != by_name_.end() && it->second) {
            // Cyclic-dependency safe: even if initializing==true, return the reserved base immediately!
            it->second->ref_count++;
            return static_cast<uint64_t>(it->second->base);
        }
        auto sit = recomp_sources_.find(canonical_name);
        if (sit != recomp_sources_.end()) {
            src = sit->second;
            has_source = true;
        }
    }

    if (!has_source) {
        return 0;
    }

    std::vector<uint8_t> raw;
    if (!read_file_bytes(src.pe_host_path.c_str(), raw)) {
        return 0;
    }
    if (raw[0] != 'M' || raw[1] != 'Z') return 0;
    const uint32_t pe_off = rd_u32(raw.data() + 0x3C);
    if (pe_off + 24 > raw.size() || std::memcmp(raw.data() + pe_off, "PE\0\0", 4) != 0) return 0;

    const uint16_t machine = rd_u16(raw.data() + pe_off + 4);
    const uint16_t num_sections = rd_u16(raw.data() + pe_off + 6);
    const uint16_t opt_size = rd_u16(raw.data() + pe_off + 20);
    const uint16_t chars = rd_u16(raw.data() + pe_off + 22);
    const size_t opt_off = pe_off + 24;
    if (machine != 0x8664u || opt_off + 112 > raw.size() || rd_u16(raw.data() + opt_off) != 0x20Bu) return 0;

    const uint32_t entry_rva = rd_u32(raw.data() + opt_off + 16);
    const uint64_t preferred_base = rd_u64(raw.data() + opt_off + 24);
    const uint32_t size_of_image = rd_u32(raw.data() + opt_off + 56);
    const uint32_t size_of_headers = rd_u32(raw.data() + opt_off + 60);
    const uint32_t num_dd = rd_u32(raw.data() + opt_off + 108);
    const size_t dd_off = opt_off + 112;

    auto read_dd = [&](uint32_t idx, uint32_t& rva, uint32_t& sz) {
        if (num_dd > idx && dd_off + (idx + 1) * 8 <= raw.size()) {
            rva = rd_u32(raw.data() + dd_off + idx * 8);
            sz = rd_u32(raw.data() + dd_off + idx * 8 + 4);
        }
    };
    uint32_t exp_rva = 0, exp_sz = 0;
    uint32_t imp_rva = 0, imp_sz = 0;
    uint32_t rsrc_rva = 0, rsrc_sz = 0;
    uint32_t pdata_rva = 0, pdata_sz = 0;
    uint32_t reloc_rva = 0, reloc_sz = 0;
    read_dd(0, exp_rva, exp_sz);
    read_dd(1, imp_rva, imp_sz);
    read_dd(2, rsrc_rva, rsrc_sz);
    read_dd(3, pdata_rva, pdata_sz);
    read_dd(5, reloc_rva, reloc_sz);

    // Resolve RecompModuleDesc (direct pointer or dlopen of librecomp_<stem>.so)
    const RecompModuleDesc* desc = src.desc;
    void* so_handle = nullptr;
#if defined(__linux__) || defined(__ANDROID__)
    if (!data_only && !desc && !src.host_so_path.empty()) {
        so_handle = dlopen(src.host_so_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (so_handle) {
            using GetDescFn = const RecompModuleDesc* (*)() noexcept;
            auto fn = reinterpret_cast<GetDescFn>(dlsym(so_handle, "recomp_get_module_desc"));
            if (fn) desc = fn();
        }
    }
#endif

    // Allocate low-39-bit Guest memory for PE image
    auto& vma = recomp::mem::GuestVmaManager::instance();
    const bool relocs_stripped = (chars & 0x0001u) != 0;
    const uint64_t desired = (preferred_base != 0 && ((preferred_base + size_of_image) >> kGuestVaBits) == 0)
                                 ? preferred_base
                                 : 0ULL;
    const uint64_t image_va = vma.virtual_alloc(
        desired, size_of_image, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
        recomp::mem::kPageReadWrite);
    if (image_va == 0) {
        return 0;
    }

    auto* img = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image_va));
    const size_t hdr_copy = std::min<size_t>(size_of_headers, std::min<size_t>(raw.size(), size_of_image));
    std::memcpy(img, raw.data(), hdr_copy);

    const size_t sec_off = opt_off + opt_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const size_t s = sec_off + static_cast<size_t>(i) * 40u;
        if (s + 40u > raw.size()) break;
        const uint32_t vaddr = rd_u32(raw.data() + s + 12);
        const uint32_t raw_size = rd_u32(raw.data() + s + 16);
        const uint32_t raw_ptr = rd_u32(raw.data() + s + 20);
        if (raw_size == 0 || raw_ptr >= raw.size() || vaddr >= size_of_image) continue;
        const size_t n = std::min<size_t>(raw_size, std::min<size_t>(raw.size() - raw_ptr, size_of_image - vaddr));
        std::memcpy(img + vaddr, raw.data() + raw_ptr, n);
    }

    // Apply PE32+ DIR64 base relocations when actual base differs from preferred_base
    if (!data_only && !relocs_stripped && image_va != preferred_base && reloc_rva != 0 && reloc_sz >= 8) {
        const int64_t delta = static_cast<int64_t>(image_va - preferred_base);
        size_t pos = reloc_rva;
        const size_t end = std::min<size_t>(reloc_rva + reloc_sz, size_of_image);
        while (pos + 8 <= end) {
            const uint32_t page_rva = rd_u32(img + pos);
            const uint32_t blk_size = rd_u32(img + pos + 4);
            if (blk_size < 8 || pos + blk_size > end) break;
            const size_t cnt = (blk_size - 8) / 2;
            for (size_t k = 0; k < cnt; ++k) {
                const uint16_t ent = rd_u16(img + pos + 8 + k * 2);
                if ((ent >> 12) == 10u /*IMAGE_REL_BASED_DIR64*/) {
                    const uint32_t off = page_rva + (ent & 0x0FFFu);
                    if (off + 8 <= size_of_image) {
                        uint64_t cur = rd_u64(img + off);
                        cur = static_cast<uint64_t>(static_cast<int64_t>(cur) + delta);
                        std::memcpy(img + off, &cur, 8);
                    }
                }
            }
            pos += blk_size;
        }
    }

    auto mod = std::make_shared<LoadedModule>();
    mod->name_lower = canonical_name;
    mod->win_full_path = src.win_logical_path.empty() ? ("C:\\Program Files\\SAI2\\" + canonical_name)
                                                      : src.win_logical_path;
    mod->kind = data_only ? ModKind::DataOnly : ModKind::RecompiledPe;
    mod->base = static_cast<uintptr_t>(image_va);
    mod->size_of_image = size_of_image;
    mod->entry_rva = entry_rva;
    mod->export_rva = exp_rva;
    mod->export_size = exp_sz;
    mod->pdata_rva = pdata_rva;
    mod->pdata_size = pdata_sz;
    mod->rsrc_rva = rsrc_rva;
    mod->rsrc_size = rsrc_sz;
    mod->is_dll = (chars & 0x2000u) != 0;
    mod->owns_vma = true;
    mod->relocs_stripped = relocs_stripped;
    mod->ref_count = 1;
    mod->initializing = !data_only;
    mod->host_so_handle = so_handle;
    if (!data_only && desc) {
        mod->lookup_rva = desc->lookup_rva;
        mod->mod_base_slot = desc->mod_base_slot;
        if (desc->mod_base_slot) {
            *desc->mod_base_slot = static_cast<uintptr_t>(image_va);
        }
    }

    // Phase 1: Register module BEFORE recursing into imports so cyclic A <-> B never deadlocks!
    PreBootPatchFn patch_hook;
    {
        std::lock_guard<std::mutex> lk(mu_);
        owned_mods_[canonical_name] = mod;
        by_name_[canonical_name] = mod.get();
        if (mod->kind == ModKind::RecompiledPe) {
            if (!mod->is_dll) main_exe_mod_ = mod.get();
            sorted_code_mods_.push_back(mod.get());
            std::sort(sorted_code_mods_.begin(), sorted_code_mods_.end(),
                      [](const LoadedModule* a, const LoadedModule* b) { return a->base < b->base; });
            if (pdata_rva != 0 && pdata_sz != 0) {
                recomp::eh::register_module_pdata(
                    recomp::eh::ModulePdata{mod->base, size_of_image, pdata_rva, pdata_sz});
            }
            recomp::diag::register_crash_module(
                mod->base, size_of_image, pdata_rva, pdata_sz, mod->name_lower.c_str());
        }
        patch_hook = pre_boot_patch_hook_;
    }

    if (data_only) {
        return image_va;
    }

    // Phase 2: Recursively resolve dependencies & patch IAT (by name, ordinal, or Forwarder)
    if (imp_rva != 0 && imp_sz >= 20) {
        size_t cur = imp_rva;
        while (cur + 20 <= size_of_image) {
            const uint32_t ilt_rva = rd_u32(img + cur + 0);
            const uint32_t name_rva = rd_u32(img + cur + 12);
            const uint32_t iat_rva = rd_u32(img + cur + 16);
            if (ilt_rva == 0 && name_rva == 0 && iat_rva == 0) break;
            const std::string dep_name = route_canonical_name(
                normalize_module_name(reinterpret_cast<const char*>(img + name_rva)));
            const uint64_t dep_hmod = load_internal(dep_name, 0, pending_dllmains);
            if (dep_hmod == 0) {
                std::fprintf(stderr, "[ldr] missing dependency '%s' required by '%s'\n",
                             dep_name.c_str(), canonical_name.c_str());
                return 0;
            }
            const uint32_t lookup_rva = ilt_rva ? ilt_rva : iat_rva;
            for (size_t idx = 0;; ++idx) {
                if (lookup_rva + idx * 8 + 8 > size_of_image || iat_rva + idx * 8 + 8 > size_of_image) break;
                const uint64_t thunk = rd_u64(img + lookup_rva + idx * 8);
                if (thunk == 0) break;
                mod->iat_total_count++;
                uint64_t resolved = 0;
                std::string missing_sym;
                if (thunk & (1ULL << 63)) {
                    const uintptr_t ord = static_cast<uintptr_t>(thunk & 0xFFFFULL);
                    resolved = get_proc_address(dep_hmod, reinterpret_cast<const char*>(ord));
                    if (resolved == 0) missing_sym = "#" + std::to_string(ord);
                } else {
                    const uint32_t hn_rva = static_cast<uint32_t>(thunk & 0x7FFFFFFFULL);
                    if (hn_rva + 2 < size_of_image) {
                        const char* sym = reinterpret_cast<const char*>(img + hn_rva + 2);
                        resolved = get_proc_address(dep_hmod, sym);
                        if (resolved == 0) missing_sym = sym;
                    }
                }
                if (resolved == 0) {
                    std::fprintf(stderr, "[ldr] unresolved import '%s!%s' in '%s'\n",
                                 dep_name.c_str(), missing_sym.c_str(), canonical_name.c_str());
#if defined(__ANDROID__)
                    __android_log_print(ANDROID_LOG_ERROR, "SAI2Native",
                                        "[ldr] unresolved import '%s!%s' in '%s'",
                                        dep_name.c_str(), missing_sym.c_str(), canonical_name.c_str());
#endif
                    return 0;
                }
                mod->iat_resolved_count++;
                std::memcpy(img + iat_rva + idx * 8, &resolved, 8);
            }
            cur += 20;
        }
    }

    if (patch_hook) {
        patch_hook(*mod, raw);
    }

    // Queue this module AFTER its dependencies -> reverse-topological DllMain order!
    if (mod->is_dll && mod->entry_rva != 0 && mod->lookup_rva != nullptr) {
        pending_dllmains.push_back(mod);
    } else {
        mod->initializing = false;
    }
    return image_va;
}

uint64_t ModuleManager::load_library_ex_a(const char* name, uint32_t flags) {
    const std::string key = route_canonical_name(normalize_module_name(name));
    if (key.empty()) return 0;
    std::vector<std::shared_ptr<LoadedModule>> pending;
    const uint64_t hmod = load_internal(key, flags, pending);
    if (hmod == 0) return 0;

    // Phase 3: Invoke DllMain(DLL_PROCESS_ATTACH) in reverse-topological order OUTSIDE all locks!
    for (auto& m : pending) {
        bool should_call = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!m->dll_main_called) {
                m->dll_main_called = true;
                m->initializing = false;
                should_call = true;
            }
        }
        if (should_call) {
            call_guest_from_host(static_cast<uint64_t>(m->base) + m->entry_rva,
                                 static_cast<uint64_t>(m->base), kDllProcessAttach, 0ULL, 0ULL);
        }
    }
    return hmod;
}

uint64_t ModuleManager::load_library_a(const char* name) {
    return load_library_ex_a(name, 0u);
}

uint64_t ModuleManager::load_library_ex_w(const char16_t* name, uint32_t flags) {
    const std::string utf8 = recomp::io::utf16_to_utf8(name);
    return load_library_ex_a(utf8.c_str(), flags);
}

uint64_t ModuleManager::get_module_handle_a(const char* name) const {
    if (!name || !*name) {
        std::lock_guard<std::mutex> lk(mu_);
        if (main_exe_mod_) return static_cast<uint64_t>(main_exe_mod_->base);
        auto it = by_name_.find("main.exe");
        return (it != by_name_.end() && it->second) ? static_cast<uint64_t>(it->second->base) : 0ULL;
    }
    const std::string key = route_canonical_name(normalize_module_name(name));
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    return (it != by_name_.end() && it->second) ? static_cast<uint64_t>(it->second->base) : 0ULL;
}

uint64_t ModuleManager::get_module_handle_w(const char16_t* name) const {
    if (!name || !*name) return get_module_handle_a(nullptr);
    const std::string utf8 = recomp::io::utf16_to_utf8(name);
    return get_module_handle_a(utf8.c_str());
}

uint64_t ModuleManager::load_datafile_from_host_path(const char* logical_name, const char* host_path) {
    RegisteredRecompSource src{};
    src.pe_host_path = host_path ? host_path : "";
    src.win_logical_path = logical_name ? logical_name : "";
    register_recompiled_source(logical_name, std::move(src));
    return load_library_ex_a(logical_name, kLoadLibraryAsDatafile);
}

bool ModuleManager::free_library(uint64_t hmodule) {
    std::shared_ptr<LoadedModule> to_unload;
    bool run_detach = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        LoadedModule* mod = find_by_base_locked(static_cast<uintptr_t>(hmodule));
        if (!mod) return false;
        if (mod->kind == ModKind::HleBuiltin) {
            if (mod->ref_count > 1) mod->ref_count--;
            return true;
        }
        mod->ref_count--;
        if (mod->ref_count > 0) return true;

        auto oit = owned_mods_.find(mod->name_lower);
        if (oit != owned_mods_.end()) {
            to_unload = oit->second;
            owned_mods_.erase(oit);
        }
        run_detach = (mod->kind == ModKind::RecompiledPe && mod->is_dll && mod->dll_main_called &&
                      mod->entry_rva != 0 && mod->lookup_rva != nullptr);
    }

    if (to_unload && run_detach) {
        call_guest_from_host(static_cast<uint64_t>(to_unload->base) + to_unload->entry_rva,
                             static_cast<uint64_t>(to_unload->base), kDllProcessDetach, 0ULL, 0ULL);
    }

    if (to_unload) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            by_name_.erase(to_unload->name_lower);
            if (main_exe_mod_ == to_unload.get()) main_exe_mod_ = nullptr;
            sorted_code_mods_.erase(
                std::remove(sorted_code_mods_.begin(), sorted_code_mods_.end(), to_unload.get()),
                sorted_code_mods_.end());
        }
        recomp::eh::unregister_module_pdata(to_unload->base);
        recomp::diag::unregister_crash_module(to_unload->base);
        if (to_unload->owns_vma && to_unload->base != 0) {
            recomp::mem::GuestVmaManager::instance().virtual_free(
                static_cast<uint64_t>(to_unload->base), 0, recomp::mem::kMemRelease);
        }
#if defined(__linux__) || defined(__ANDROID__)
        if (to_unload->host_so_handle) {
            dlclose(to_unload->host_so_handle);
        }
#endif
    }
    return true;
}

std::string ModuleManager::get_module_file_name(uint64_t hmodule) const {
    std::lock_guard<std::mutex> lk(mu_);
    LoadedModule* mod = hmodule ? find_by_base_locked(static_cast<uintptr_t>(hmodule)) : nullptr;
    if (!mod) {
        if (main_exe_mod_) {
            mod = main_exe_mod_;
        } else {
            auto it = by_name_.find("main.exe");
            if (it != by_name_.end()) mod = it->second;
        }
    }
    return mod ? mod->win_full_path : std::string();
}

bool ModuleManager::get_module_snapshot(const char* name, LoadedModule& out) const {
    const std::string key = route_canonical_name(normalize_module_name(name));
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    if (it == by_name_.end() || !it->second) return false;
    out = *it->second;
    return true;
}

// PE .rsrc 3-level directory walk (Type -> Name/ID -> Language) directly in low-39-bit memory.
bool ModuleManager::find_resource_data(uint64_t hmodule, uint32_t type_id, uint32_t name_id, uint16_t lang_id,
                                       uint64_t* out_data_va, uint32_t* out_size) const {
    uintptr_t base_va = 0;
    uint32_t rsrc_rva = 0, rsrc_sz = 0, img_sz = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        LoadedModule* mod = find_by_base_locked(static_cast<uintptr_t>(hmodule));
        if (!mod || mod->rsrc_rva == 0 || mod->rsrc_size < 16) return false;
        base_va = mod->base;
        rsrc_rva = mod->rsrc_rva;
        rsrc_sz = mod->rsrc_size;
        img_sz = mod->size_of_image;
    }
    const auto* img = reinterpret_cast<const uint8_t*>(base_va);
    const uint8_t* rsrc = img + rsrc_rva;

    auto find_entry = [&](uint32_t dir_off, uint32_t want_id, bool match_any, uint32_t& out_child_off,
                          bool& out_is_dir) -> bool {
        if (dir_off + 16 > rsrc_sz) return false;
        const uint16_t num_named = rd_u16(rsrc + dir_off + 12);
        const uint16_t num_ids = rd_u16(rsrc + dir_off + 14);
        const uint32_t start = dir_off + 16 + static_cast<uint32_t>(num_named) * 8u;
        for (uint16_t i = 0; i < num_ids; ++i) {
            const uint32_t eoff = start + static_cast<uint32_t>(i) * 8u;
            if (eoff + 8 > rsrc_sz) break;
            const uint32_t id = rd_u32(rsrc + eoff);
            const uint32_t val = rd_u32(rsrc + eoff + 4);
            if (match_any || id == want_id) {
                out_is_dir = (val & 0x80000000u) != 0;
                out_child_off = val & 0x7FFFFFFFu;
                return true;
            }
        }
        return false;
    };

    uint32_t off1 = 0, off2 = 0, off3 = 0;
    bool is_dir = false;
    if (!find_entry(0, type_id, false, off1, is_dir) || !is_dir) return false;
    if (!find_entry(off1, name_id, false, off2, is_dir) || !is_dir) return false;
    if (!find_entry(off2, lang_id, lang_id == 0, off3, is_dir)) {
        if (!find_entry(off2, 0, true, off3, is_dir)) return false;
    }
    if (is_dir || off3 + 16 > rsrc_sz) return false;
    const uint32_t data_rva = rd_u32(rsrc + off3);
    const uint32_t data_sz = rd_u32(rsrc + off3 + 4);
    if (data_rva + data_sz > img_sz) return false;
    if (out_data_va) *out_data_va = static_cast<uint64_t>(base_va) + data_rva;
    if (out_size) *out_size = data_sz;
    return true;
}

bool ModuleManager::load_string_w(uint64_t hmodule, uint32_t string_id, std::u16string& out_str) const {
    const uint32_t block_id = (string_id >> 4) + 1u;
    const uint32_t slot = string_id & 0x0Fu;
    uint64_t data_va = 0;
    uint32_t data_sz = 0;
    if (!find_resource_data(hmodule, 6u /*RT_STRING*/, block_id, 0u, &data_va, &data_sz)) {
        return false;
    }
    const auto* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(data_va));
    size_t pos = 0;
    for (uint32_t i = 0; i <= slot; ++i) {
        if (pos + 2 > data_sz) return false;
        const uint16_t len = rd_u16(p + pos);
        pos += 2;
        if (pos + static_cast<size_t>(len) * 2u > data_sz) return false;
        if (i == slot) {
            out_str.resize(len);
            if (len > 0) {
                std::memcpy(out_str.data(), p + pos, static_cast<size_t>(len) * 2u);
            }
            return true;
        }
        pos += static_cast<size_t>(len) * 2u;
    }
    return false;
}

void ModuleManager::reset_dynamic_modules_for_tests() {
    std::vector<std::shared_ptr<LoadedModule>> drop;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = owned_mods_.begin(); it != owned_mods_.end();) {
            if (it->second->kind != ModKind::HleBuiltin) {
                drop.push_back(it->second);
                by_name_.erase(it->first);
                sorted_code_mods_.erase(
                    std::remove(sorted_code_mods_.begin(), sorted_code_mods_.end(), it->second.get()),
                    sorted_code_mods_.end());
                it = owned_mods_.erase(it);
            } else {
                ++it;
            }
        }
        recomp_sources_.clear();
        main_exe_mod_ = nullptr;
        pre_boot_patch_hook_ = nullptr;
    }
    for (auto& m : drop) {
        recomp::eh::unregister_module_pdata(m->base);
        recomp::diag::unregister_crash_module(m->base);
        if (m->owns_vma && m->base != 0) {
            recomp::mem::GuestVmaManager::instance().virtual_free(
                static_cast<uint64_t>(m->base), 0, recomp::mem::kMemRelease);
        }
#if defined(__linux__) || defined(__ANDROID__)
        if (m->host_so_handle) dlclose(m->host_so_handle);
#endif
    }
}

} // namespace recomp::ldr
