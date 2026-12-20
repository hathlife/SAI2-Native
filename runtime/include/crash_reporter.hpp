#pragma once

#include "guest_unwind.hpp"

#include <cstdint>

namespace recomp::diag {

// ============================================================================
// WP4.5: Dual-Stack Crash Reporter (sigaltstack + Host ARM64 + Guest x64)
// Appendix J.3.2
//
// Async-signal-safe: uses zero heap allocations and zero mutexes during crash
// capture, writing both Tombstone-compatible Host ARM64 frames (for
// llvm-symbolizer.exe DWARF #line lookup) and up to 32 Guest x64 frames
// (unwound via .pdata/.xdata UNWIND_INFO from t_current_ctx).
// ============================================================================

// Configure optional crash log output file path (also reads RECOMP_CRASH_LOG_PATH env var).
void set_crash_log_path(const char* path) noexcept;

// Lock-free-readable module table registration (called by ModuleManager on load/unload).
void register_crash_module(uintptr_t base, uint32_t size_of_image, uint32_t pdata_rva,
                           uint32_t pdata_size, const char* module_name) noexcept;
void unregister_crash_module(uintptr_t base) noexcept;

// Dump dual-stack crash report from a signal handler (called on sigaltstack).
// Returns total bytes formatted.
size_t dump_dual_stack_crash_report(int sig, const void* siginfo_ptr, const void* ucontext_ptr) noexcept;

// Explicit diagnostic snapshot (for unit tests verifying formatter without crashing the process).
size_t capture_dual_stack_snapshot_to_file(const char* out_path, uint64_t synthetic_fault_addr = 0) noexcept;

} // namespace recomp::diag
