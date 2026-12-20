#include "guest_unwind.hpp"
#include "module_manager.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_map>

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

static std::string to_lower_ascii(const char* s) {
    std::string out;
    if (!s) return out;
    while (*s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*s++))));
    }
    return out;
}

void ModuleManager::register_module(LoadedModule* mod) {
    if (!mod) return;
    std::lock_guard<std::mutex> lk(mu_);
    by_name_[mod->name_lower] = mod;
    if (mod->kind == ModKind::RecompiledPe) {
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
    }
}

void ModuleManager::unregister_module(const char* name) {
    if (!name || !*name) return;
    const std::string key = to_lower_ascii(name);
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    if (it == by_name_.end()) return;
    LoadedModule* mod = it->second;
    by_name_.erase(it);
    sorted_code_mods_.erase(std::remove(sorted_code_mods_.begin(), sorted_code_mods_.end(), mod),
                            sorted_code_mods_.end());
    if (mod) {
        recomp::eh::unregister_module_pdata(mod->base);
    }
}

uint64_t ModuleManager::load_library_a(const char* name) {
    if (!name || !*name) return 0;
    const std::string key = to_lower_ascii(name);
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_name_.find(key);
    if (it != by_name_.end() && it->second) {
        it->second->ref_count++;
        return static_cast<uint64_t>(it->second->base);
    }
    return 0;
}

LoadedModule* ModuleManager::find_by_base(uintptr_t base) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : by_name_) {
        if (kv.second && kv.second->base == base) {
            return kv.second;
        }
    }
    return nullptr;
}

uint64_t ModuleManager::lookup_hle_stub_va(const std::string& /*dll*/, const char* /*sym*/) {
    return 0;
}

} // namespace recomp::ldr
