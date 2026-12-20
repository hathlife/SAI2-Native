#pragma once

#include <cstddef>
#include <cstdint>

namespace sai2::x64 {

// Core P0 architectural invariants (plan §2.4 C-02 / C-04, §3.3, Appendix I.1.4/I.1.5).
inline constexpr uint32_t kGuestVaBits = 39;
inline constexpr uint64_t kGuestVaLimit = 1ULL << kGuestVaBits; // 512 GiB low-39-bit no-TBI space
inline constexpr uint64_t kGuestVaMask = kGuestVaLimit - 1ULL;

inline constexpr uint32_t kWinPageSize = 4096u;
inline constexpr uint32_t kWinAllocGranularity = 65536u;
inline constexpr size_t kHostThreadStackBytes = 4u * 1024u * 1024u; // 4 MiB host stack

inline constexpr bool is_valid_guest_ptr(uint64_t addr) noexcept {
    return addr != 0 && (addr >> kGuestVaBits) == 0;
}

inline constexpr bool is_valid_guest_range(uint64_t addr, size_t size) noexcept {
    if (size == 0) {
        return is_valid_guest_ptr(addr);
    }
    const uint64_t end = addr + static_cast<uint64_t>(size) - 1ULL;
    return addr != 0 && end >= addr && (end >> kGuestVaBits) == 0;
}

// Minimal Win64 CPU state skeleton shared by P0/P1 runtime & lifter prototypes.
struct alignas(16) XmmReg {
    uint64_t lo;
    uint64_t hi;
};

struct alignas(16) CPUContext {
    uint64_t gpr[16]; // RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15
    XmmReg xmm[16];
    uint64_t rip;
    uint64_t rflags;
    uint64_t gs_base; // Guest TEB pointer (low 39-bit)
};

using RecompiledFn = void (*)(CPUContext* ctx);

// Module descriptor exported by each librecomp_<name>.so (Appendix I.1.1 / J.2.1).
struct RecompModuleDesc {
    const char* module_name;
    uint64_t preferred_image_base;
    uint32_t image_size;
    uint32_t entry_rva;
    RecompiledFn (*lookup_rva)(uint32_t rva);
};

} // namespace sai2::x64
