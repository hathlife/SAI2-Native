#include "guest_fls.hpp"
#include "guest_sync.hpp"
#include "recomp_helpers.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

#if defined(__linux__) || defined(__ANDROID__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0 = 0, uint64_t a1 = 0,
                                     uint64_t a2 = 0, uint64_t a3 = 0);
extern uint32_t current_guest_tid() noexcept;

namespace recomp::os {

namespace {

inline void futex_wait_i32(int32_t* addr, int32_t expected) noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, nullptr, nullptr, 0);
#else
    (void)addr;
    (void)expected;
#endif
}

inline void futex_wake_i32(int32_t* addr, int count) noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
#else
    (void)addr;
    (void)count;
#endif
}

} // namespace

void hle_initialize_critical_section(RtlCriticalSection64* cs, uint32_t spin_count) noexcept {
    if (!cs) return;
    std::memset(cs, 0, sizeof(*cs));
    cs->LockCount = -1;
    cs->SpinCount = spin_count;
}

void hle_delete_critical_section(RtlCriticalSection64* cs) noexcept {
    if (!cs) return;
    std::memset(cs, 0, sizeof(*cs));
}

bool hle_try_enter_critical_section(RtlCriticalSection64* cs) noexcept {
    if (!cs) return false;
    const uint64_t tid = current_guest_tid();
    auto* count_atom = reinterpret_cast<std::atomic<int32_t>*>(&cs->LockCount);
    int32_t expected = -1;
    if (count_atom->compare_exchange_strong(expected, 0, std::memory_order_acquire)) {
        cs->OwningThread = tid;
        cs->RecursionCount = 1;
        return true;
    }
    if (cs->OwningThread == tid) {
        count_atom->fetch_add(1, std::memory_order_relaxed);
        cs->RecursionCount++;
        return true;
    }
    return false;
}

void hle_enter_critical_section(RtlCriticalSection64* cs) noexcept {
    if (!cs) return;
    const uint64_t tid = current_guest_tid();
    auto* count_atom = reinterpret_cast<std::atomic<int32_t>*>(&cs->LockCount);
    if (hle_try_enter_critical_section(cs)) return;
    for (;;) {
        int32_t cur = count_atom->load(std::memory_order_acquire);
        if (cur == -1) {
            if (count_atom->compare_exchange_weak(cur, 0, std::memory_order_acquire)) {
                cs->OwningThread = tid;
                cs->RecursionCount = 1;
                return;
            }
            continue;
        }
        futex_wait_i32(&cs->LockCount, cur);
    }
}

void hle_leave_critical_section(RtlCriticalSection64* cs) noexcept {
    if (!cs) return;
    if (--cs->RecursionCount > 0) {
        reinterpret_cast<std::atomic<int32_t>*>(&cs->LockCount)->fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    cs->OwningThread = 0;
    reinterpret_cast<std::atomic<int32_t>*>(&cs->LockCount)->store(-1, std::memory_order_release);
    futex_wake_i32(&cs->LockCount, 1);
}

void hle_initialize_srw_lock(SrwLock64* lock) noexcept {
    if (lock) lock->Ptr = 0;
}

void hle_acquire_srw_lock_exclusive(SrwLock64* lock) noexcept {
    if (!lock) return;
    auto* state = reinterpret_cast<std::atomic<int32_t>*>(&lock->Ptr);
    for (;;) {
        int32_t expected = 0;
        if (state->compare_exchange_weak(expected, -1, std::memory_order_acquire)) return;
        futex_wait_i32(reinterpret_cast<int32_t*>(&lock->Ptr), expected);
    }
}

void hle_release_srw_lock_exclusive(SrwLock64* lock) noexcept {
    if (!lock) return;
    reinterpret_cast<std::atomic<int32_t>*>(&lock->Ptr)->store(0, std::memory_order_release);
    futex_wake_i32(reinterpret_cast<int32_t*>(&lock->Ptr), INT32_MAX);
}

void hle_acquire_srw_lock_shared(SrwLock64* lock) noexcept {
    if (!lock) return;
    auto* state = reinterpret_cast<std::atomic<int32_t>*>(&lock->Ptr);
    for (;;) {
        int32_t cur = state->load(std::memory_order_acquire);
        if (cur >= 0) {
            if (state->compare_exchange_weak(cur, cur + 1, std::memory_order_acquire)) return;
            continue;
        }
        futex_wait_i32(reinterpret_cast<int32_t*>(&lock->Ptr), cur);
    }
}

void hle_release_srw_lock_shared(SrwLock64* lock) noexcept {
    if (!lock) return;
    auto* state = reinterpret_cast<std::atomic<int32_t>*>(&lock->Ptr);
    if (state->fetch_sub(1, std::memory_order_release) == 1) {
        futex_wake_i32(reinterpret_cast<int32_t*>(&lock->Ptr), 1);
    }
}

void FlsManager::run_thread_exit_callbacks(ThreadFlsState& state) {
    for (uint32_t i = 0; i < kMaxFlsSlots; ++i) {
        const uint64_t val = state.values[i];
        if (val == 0) continue;
        const uint64_t cb = get_callback(i);
        state.values[i] = 0;
        if (cb != 0) {
            call_guest_from_host(cb, val);
        }
    }
}

} // namespace recomp::os
