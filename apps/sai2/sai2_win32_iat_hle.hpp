#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace recomp::os {

struct Sai2Win32TelemetrySnapshot {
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

// Registers 100% (370/370) of the Win32 IAT imports across all 14 DLLs required by real sai2.exe,
// plus dynamic-load modules (wintab32.dll, dwmapi.dll). Idempotent.
void register_sai2_win32_iat_hle();

// Returns live telemetry of Win32 HLE calls made by the real recompiled sai2.exe image.
Sai2Win32TelemetrySnapshot get_sai2_win32_telemetry();

// Resets live call counters before a fresh sai2.exe boot attempt.
void reset_sai2_win32_telemetry();

// Completes an OVERLAPPED I/O event owned by the kernel32 HLE sync manager.
bool signal_sai2_completion_event(uint64_t event_handle);

// Populates a Guest thread's TEB+0x58 (ThreadLocalStoragePointer) from the loaded main EXE's PE32+
// .tls directory (Data Directory #9) and initializes *_tls_index = 0.
bool init_guest_thread_tls_from_pe(uint64_t exe_image_va, uint64_t teb_va, uint64_t* out_tls_alloc_va);

// Optional Win32 message-box notification callback (used by Android shell / logcat).
void set_sai2_win32_trace_logging(bool enabled) noexcept;

// Optional file path for full lossless SAI2Boot trace output (avoids Android logd throttling).
void set_sai2_boot_trace_file(const std::string& path);

} // namespace recomp::os
