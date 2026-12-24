#pragma once

// Narrow runtime-to-application boundary. The generic Win32/JNI plumbing uses
// these capabilities without including application-owned SAI2 headers.
// The selected application supplies the implementation under apps/<target>/.

#include <array>
#include <cstdint>
#include <string>

namespace recomp::i18n {
struct LpkApplyResult;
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

// SAI2's SFL stores a private virtual style word inside the heap object
// returned by GetPropW(hwnd, L"SYSTEMAX-WININFO"). The field layout is
// build-specific and must only be enabled by a matching, SHA-checked profile.
struct SflWindowInfoLayout {
    bool supported = false;
    uint32_t style_offset = 0;
    uint32_t caption_box_mask = 0;
    uint32_t placement_mask = 0;
};

ApplicationInputPolicy get_application_input_policy();
const StylusSlotLayout* get_application_stylus_slot_layout() noexcept;
SflWindowInfoLayout get_application_sfl_window_info_layout() noexcept;

// Application-specific override/profile services used by the Android shell.
void register_application_overrides() noexcept;
void set_application_lpk_directory(const std::string& dir);
void set_application_profiles_directory(const std::string& dir);
const recomp::i18n::LpkApplyResult& get_last_application_lpk_result() noexcept;
std::string get_last_application_profile_summary();
bool is_application_text_tool_active(uint64_t image_base) noexcept;

} // namespace recomp::apps
