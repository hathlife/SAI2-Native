#pragma once

#include <atomic>
#include <cstdint>

namespace recomp::os {

// Exact Win64 RTL_CRITICAL_SECTION (40 bytes) operated in-place with Linux futex.
struct RtlCriticalSection64 {
    uint64_t DebugInfo;      // +0x00
    int32_t LockCount;       // +0x08 (-1 = unlocked)
    int32_t RecursionCount;  // +0x0C
    uint64_t OwningThread;   // +0x10 (Guest TID)
    uint64_t LockSemaphore;  // +0x18 (futex waiter count / handle)
    uint64_t SpinCount;      // +0x20
};

static_assert(sizeof(RtlCriticalSection64) == 40);

// Exact Win64 SRWLOCK (8 bytes) operated in-place with futex.
struct SrwLock64 {
    uint64_t Ptr;
};

static_assert(sizeof(SrwLock64) == 8);

void hle_initialize_critical_section(RtlCriticalSection64* cs, uint32_t spin_count = 0) noexcept;
void hle_delete_critical_section(RtlCriticalSection64* cs) noexcept;
void hle_enter_critical_section(RtlCriticalSection64* cs) noexcept;
bool hle_try_enter_critical_section(RtlCriticalSection64* cs) noexcept;
void hle_leave_critical_section(RtlCriticalSection64* cs) noexcept;

void hle_initialize_srw_lock(SrwLock64* lock) noexcept;
void hle_acquire_srw_lock_exclusive(SrwLock64* lock) noexcept;
void hle_release_srw_lock_exclusive(SrwLock64* lock) noexcept;
void hle_acquire_srw_lock_shared(SrwLock64* lock) noexcept;
void hle_release_srw_lock_shared(SrwLock64* lock) noexcept;

} // namespace recomp::os
