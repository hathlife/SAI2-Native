// SAI 2 application-specific optional overrides (kept out of the generic x64 runtime core).
// P0 registration hook; WP3.1/WP3.4 will populate .lpk pre-boot .rdata patching,
// sai2.ini [Locale] clean-room INI HLE routing, and SAF CLSID intercepts here.

#include "module_manager.hpp"

#include <cstdio>

namespace recomp::apps {

struct AppOverrideHooks {
    const char* app_id = "sai2";
    bool intercept_sai2_ini_locale = true;
    bool block_hijack_userenv_dll = true;
    bool enforce_saf_file_dialogs = true;
};

static AppOverrideHooks g_sai2_hooks{};

const AppOverrideHooks& get_active_app_overrides() noexcept {
    return g_sai2_hooks;
}

void register_app_overrides() noexcept {
    // P0 stub: verifies link-time wiring between apps/sai2/overrides.cpp and recomp_runtime_core.
    (void)recomp::ldr::ModuleManager::instance();
}

} // namespace recomp::apps
