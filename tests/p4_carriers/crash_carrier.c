/* WP4.5 Fault-Injection x64 PE Carrier (compiled with LLVM-MinGW UCRT).
 * Produces a 3-level Win64 .pdata call chain ending in a deterministic null-pointer
 * store (`mov dword ptr [rax], 0xdeadbeef`) so Android 16 ARM64 hardware SIGSEGV
 * + sigaltstack Dual-Stack Crash Report + tools/symbolize_crash.py can verify
 * single-instruction exact RVA & x64 disassembly round-trip.
 */

#include <stdint.h>

__declspec(dllexport) __attribute__((noinline))
uint64_t trigger_null_write(uint64_t seed) {
    volatile uint64_t anchor = seed ^ 0x1122334455667788ULL;
    /* Deterministic faulting instruction with zero compiler UB elision */
    __asm__ volatile(
        "xor %%eax, %%eax\n\t"
        "movl $0xdeadbeef, (%%rax)\n\t"
        :
        : "r"(anchor)
        : "rax", "memory"
    );
    return anchor;
}

__declspec(dllexport) __attribute__((noinline))
uint64_t caller_stage2(uint64_t x) {
    volatile uint64_t local_guard = x + 0x200ULL;
    return trigger_null_write(local_guard) + 1ULL;
}

__declspec(dllexport) __attribute__((noinline))
uint64_t caller_stage1(uint64_t x) {
    volatile uint64_t local_guard = x * 3ULL + 7ULL;
    return caller_stage2(local_guard) + 2ULL;
}

int __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reason;
    (void)reserved;
    return 1;
}
