// SAI2 application port for the generic runtime boundary in
// runtime/include/application_runtime.hpp. During the migration this adapter
// forwards to the existing recomp::os::*sai2* Win32 HLE implementation; once
// that implementation moves under apps/sai2 this file is the only include site
// that needs to change.

#include "application_runtime.hpp"
#include "sai2_win32_iat_hle.hpp"
#include "stylus_slot_override.hpp"

namespace recomp::apps {
void register_app_overrides() noexcept;
void set_sai2_lpk_directory(const std::string& dir);
void set_sai2_profiles_directory(const std::string& dir);
const recomp::i18n::LpkApplyResult& get_last_lpk_result() noexcept;
std::string get_last_sai2_profile_summary();
bool is_sai2_text_tool_active(uint64_t image_base) noexcept;
recomp::input::CanvasGesturePolicy* get_sai2_canvas_gesture_policy() noexcept;
}

namespace recomp::os {

void register_application_hle() {
    register_sai2_win32_iat_hle();
}

Win32HleTelemetrySnapshot get_win32_hle_telemetry() {
    const auto source = get_sai2_win32_telemetry();
    Win32HleTelemetrySnapshot out{};
    out.total_api_calls = source.total_api_calls;
    out.kernel32_calls = source.kernel32_calls;
    out.user32_calls = source.user32_calls;
    out.gdi32_calls = source.gdi32_calls;
    out.other_dll_calls = source.other_dll_calls;
    out.windows_created = source.windows_created;
    out.dib_sections_created = source.dib_sections_created;
    out.messages_dispatched = source.messages_dispatched;
    out.threads_spawned = source.threads_spawned;
    out.primary_hwnd = source.primary_hwnd;
    out.last_api = source.last_api;
    out.last_window_title = source.last_window_title;
    out.last_message_box = source.last_message_box;
    out.recent_apis = source.recent_apis;
    return out;
}

void reset_win32_hle_telemetry() {
    reset_sai2_win32_telemetry();
}

void set_win32_hle_trace_file(const std::string& path) {
    set_sai2_boot_trace_file(path);
}

bool init_application_guest_thread_tls(uint64_t exe_image_va, uint64_t teb_va,
                                       uint64_t* out_tls_alloc_va) {
    return init_guest_thread_tls_from_pe(exe_image_va, teb_va, out_tls_alloc_va);
}

bool signal_application_completion_event(uint64_t event_handle) {
    return signal_sai2_completion_event(event_handle);
}

} // namespace recomp::os

namespace recomp::apps {

ApplicationInputPolicy get_application_input_policy() {
    const auto state = recomp::wintab::StylusSlotOverride::instance().snapshot();
    return ApplicationInputPolicy{!(state.enabled && state.applied)};
}

recomp::input::CanvasGesturePolicy* get_application_canvas_gesture_policy() noexcept {
    return get_sai2_canvas_gesture_policy();
}

void register_application_overrides() noexcept {
    register_app_overrides();
}

void set_application_lpk_directory(const std::string& dir) {
    set_sai2_lpk_directory(dir);
}

void set_application_profiles_directory(const std::string& dir) {
    set_sai2_profiles_directory(dir);
}

const recomp::i18n::LpkApplyResult& get_last_application_lpk_result() noexcept {
    return get_last_lpk_result();
}

std::string get_last_application_profile_summary() {
    return get_last_sai2_profile_summary();
}

bool is_application_text_tool_active(uint64_t image_base) noexcept {
    return is_sai2_text_tool_active(image_base);
}

bool is_application_host_menu_supported() noexcept {
    return recomp::os::is_sai2_host_menu_supported();
}

void configure_application_host_menu(bool enabled,
                                     const std::vector<recomp::host::HostMenuEntry>& entries) {
    recomp::os::configure_sai2_host_menu(enabled, entries);
}

void set_application_host_menu_action_callback(recomp::host::HostMenuActionCallback cb) noexcept {
    recomp::os::set_sai2_host_menu_action_callback(cb);
}

void set_application_delete_confirm_callback(recomp::host::HostDeleteConfirmCallback cb) {
    recomp::os::set_sai2_delete_confirm_callback(std::move(cb));
}

void notify_application_desktop_metrics_changed() noexcept {
    recomp::os::notify_sai2_desktop_metrics_changed();
}

bool is_application_fullscreen_chrome_hidden() noexcept {
    return recomp::os::is_sai2_fullscreen_chrome_hidden();
}

uint64_t get_application_fullscreen_chrome_hidden_enter_generation() noexcept {
    return recomp::os::get_sai2_fullscreen_chrome_hidden_enter_generation();
}

} // namespace recomp::apps
