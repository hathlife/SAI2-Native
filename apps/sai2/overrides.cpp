// SAI 2 application-specific optional overrides (kept out of the generic x64 runtime core).
// WP3.1/WP3.4: wires userenv.dll hijack blocking, pre-boot .lpk .rdata patching,
// sai2.ini [Locale] clean-room INI routing, and SAF CLSID locks.

#include "lpk_patcher.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"

#include <string>

namespace recomp::apps {

struct AppOverrideHooks {
    const char* app_id = "sai2";
    bool intercept_sai2_ini_locale = true;
    bool block_hijack_userenv_dll = true;
    bool enforce_saf_file_dialogs = true;
};

static AppOverrideHooks g_sai2_hooks{};
static std::string g_lpk_dir;
static recomp::i18n::LpkApplyResult g_last_lpk_result{};

const AppOverrideHooks& get_active_app_overrides() noexcept {
    return g_sai2_hooks;
}

void set_sai2_lpk_directory(const std::string& dir) {
    g_lpk_dir = dir;
}

const recomp::i18n::LpkApplyResult& get_last_lpk_result() noexcept {
    return g_last_lpk_result;
}

void register_app_overrides() noexcept {
    recomp::os::register_core_hle_modules_and_exports();
    auto& mm = recomp::ldr::ModuleManager::instance();
    if (g_sai2_hooks.block_hijack_userenv_dll) {
        mm.block_hijack_dll("userenv.dll");
    }
    mm.set_pre_boot_patch_hook(
        [](const recomp::ldr::LoadedModule& mod, const std::vector<uint8_t>& raw_pe) {
            if (mod.is_dll || g_lpk_dir.empty()) return;
            const std::string loc = recomp::os::get_active_locale();
            std::string lpk_path;
            if (loc == "zh-cn") {
                lpk_path = g_lpk_dir + "/sai2_zh_cn.lpk";
            } else if (loc == "zh-tw") {
                lpk_path = g_lpk_dir + "/sai2_zh_tw.lpk";
            }
            g_last_lpk_result = recomp::i18n::apply_lpk_rdata_patch(
                mod, raw_pe, lpk_path.empty() ? nullptr : lpk_path.c_str());
        });
}

} // namespace recomp::apps
