#pragma once

// Narrow runtime-to-application boundary. The generic Win32/JNI plumbing uses
// these capabilities without including application-owned SAI2 headers.
// The selected application supplies the implementation under apps/<target>/.

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace recomp::i18n {
struct LpkApplyResult;
}
namespace recomp::input {
class CanvasGesturePolicy;
}

namespace recomp::os {

struct Win32HleTelemetrySnapshot {
    uint64_t total_api_calls = 0;
    uint64_t kernel32_calls = 0;
    uint64_t user32_calls = 0;
    uint64_t gdi32_calls = 0;
    uint64_t other_dll_calls = 0;
    uint64_t windows_created = 0;
    uint64_t dib_sections_created = 0;
    uint64_t messages_dispatched = 0;
    uint64_t threads_spawned = 0;
    uint64_t primary_hwnd = 0;
    std::string last_api;
    std::string last_window_title;
    std::string last_message_box;
    std::string recent_apis;
};

// Application-owned Win32 HLE registration and lifecycle.
void register_application_hle();
Win32HleTelemetrySnapshot get_win32_hle_telemetry();
void reset_win32_hle_telemetry();
void set_win32_hle_trace_file(const std::string& path);
bool init_application_guest_thread_tls(uint64_t exe_image_va, uint64_t teb_va,
                                       uint64_t* out_tls_alloc_va);

// ntdll/kernel32 shared I/O machinery calls through this boundary so it does
// not need to know which application's Win32 HLE owns the OVERLAPPED wait.
bool signal_application_completion_event(uint64_t event_handle);

} // namespace recomp::os

namespace recomp::host {

// Generic host-shell menu item description injected by an application's menu
// adapter when the active target supports host-shell menu integration.
struct HostMenuEntry {
    uint32_t action_id = 0;
    std::string label;
    std::string submenu_label;
    bool checkable = false;
    bool checked = false;
    bool enabled = true;
    bool separator_before = false;
};

using HostMenuActionCallback = void (*)(uint32_t action_id);

// Synchronous confirmation prompt invoked from a Guest thread (never on the
// Android UI thread) when SHFileOperationW(FO_DELETE) runs without
// FOF_NOCONFIRMATION. Returns true only when the user explicitly confirms.
using HostDeleteConfirmCallback =
    std::function<bool(const std::vector<std::string>& items, bool any_dir, bool permanent)>;

} // namespace recomp::host

namespace recomp::apps {

// Validated, image-base-resolved layout for the optional alternate-tool-slot
// override. This is the only stylus-slot contract known to the runtime.
struct StylusSlotLayout {
    bool supported = false;
    uint64_t slots_va = 0;
    uint64_t workspace_index_va = 0;
    uint64_t workspace_table_va = 0;
    uint64_t workspace_stride = 0;
    uint64_t workspace_tools_offset = 0;
    uint64_t workspace_count_offset = 0;
    uint64_t workspace_capacity = 0;
    uint64_t tool_inner_offset = 0;
    uint64_t tool_bid_offset = 0;
    uint64_t tool_name_offset = 0;
    uint64_t tool_name_capacity = 0;
    uint64_t ref_tag = 0;
    uint64_t max_raw_bid = 0;
    uint32_t slot_count = 0;
    uint32_t override_slot_mask = 0;
    std::array<char, 33> eraser_name{};
};

struct ApplicationInputPolicy {
    // When true, generic WinTab routing hides eraser WM_POINTER and delivers
    // only the WinTab packet. Applications can relax this after installing a
    // valid alternate-tool-slot override.
    bool suppress_win_tab_eraser_pointer = true;
};

ApplicationInputPolicy get_application_input_policy();
const StylusSlotLayout* get_application_stylus_slot_layout() noexcept;
recomp::input::CanvasGesturePolicy* get_application_canvas_gesture_policy() noexcept;

// Application-specific override/profile services used by the Android shell.
void register_application_overrides() noexcept;
void set_application_lpk_directory(const std::string& dir);
void set_application_profiles_directory(const std::string& dir);
const recomp::i18n::LpkApplyResult& get_last_application_lpk_result() noexcept;
std::string get_last_application_profile_summary();
bool is_application_text_tool_active(uint64_t image_base) noexcept;

// Optional host-shell menu integration and non-blocking desktop resize wakeup.
bool is_application_host_menu_supported() noexcept;
void configure_application_host_menu(bool enabled,
                                     const std::vector<recomp::host::HostMenuEntry>& entries);
void set_application_host_menu_action_callback(recomp::host::HostMenuActionCallback cb) noexcept;
void set_application_delete_confirm_callback(recomp::host::HostDeleteConfirmCallback cb);
void notify_application_desktop_metrics_changed() noexcept;

// Host-observable fullscreen stage-2 ("chrome/menu bar hidden") state and
// lock-free monotonic rising-edge generation counter (incremented each time
// the primary window enters the menu-bar-hidden fullscreen stage).
bool is_application_fullscreen_chrome_hidden() noexcept;
uint64_t get_application_fullscreen_chrome_hidden_enter_generation() noexcept;

} // namespace recomp::apps
