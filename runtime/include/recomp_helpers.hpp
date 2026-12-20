#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace recomp {

inline constexpr uint32_t kGuestVaBits = 39;
inline constexpr uint64_t kGuestVaLimit = 1ULL << kGuestVaBits;
inline constexpr uint64_t kGuestVaMask = kGuestVaLimit - 1ULL;

inline constexpr uint64_t kCF = 1ULL << 0;
inline constexpr uint64_t kPF = 1ULL << 2;
inline constexpr uint64_t kAF = 1ULL << 4;
inline constexpr uint64_t kZF = 1ULL << 6;
inline constexpr uint64_t kSF = 1ULL << 7;
inline constexpr uint64_t kDF = 1ULL << 10;
inline constexpr uint64_t kOF = 1ULL << 11;

struct alignas(16) CPUContext {
    uint64_t gpr[16]{}; // RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15
    alignas(16) __uint128_t xmm[16]{};
    uint64_t rip = 0;
    uint64_t rflags = 0x202ULL;
    uint32_t mxcsr = 0x1F80u;
    uint32_t _pad0 = 0;
    uint64_t gs_base = 0; // Low-39-bit Guest TEB address
};

using RecompFn = void (*)(CPUContext* ctx);

template <typename T>
[[gnu::always_inline]] inline T mem_r(uint64_t guest_va) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    T out{};
    std::memcpy(&out, reinterpret_cast<const void*>(static_cast<uintptr_t>(guest_va)), sizeof(T));
    return out;
}

template <typename T>
[[gnu::always_inline]] inline void mem_w(uint64_t guest_va, const T& val) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(guest_va)), &val, sizeof(T));
}

template <typename U>
[[gnu::always_inline]] inline bool parity8(U v) noexcept {
    uint32_t x = static_cast<uint8_t>(v);
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return (x & 1u) == 0u;
}

#if defined(__aarch64__) || defined(__ARM_NEON)
[[gnu::always_inline]] inline uint8x16_t rd_xmm(const CPUContext* ctx, uint32_t idx) noexcept {
    return vld1q_u8(reinterpret_cast<const uint8_t*>(&ctx->xmm[idx]));
}

[[gnu::always_inline]] inline void wr_xmm(CPUContext* ctx, uint32_t idx, uint8x16_t v) noexcept {
    vst1q_u8(reinterpret_cast<uint8_t*>(&ctx->xmm[idx]), v);
}
#endif

namespace local {

// Sub-register reads/writes on promoted local uint64_t registers (single ARM64 zero-ext / BFI).
[[gnu::always_inline]] inline uint64_t rd64(uint64_t r) noexcept { return r; }
[[gnu::always_inline]] inline uint32_t rd32(uint64_t r) noexcept { return static_cast<uint32_t>(r); }
[[gnu::always_inline]] inline uint16_t rd16(uint64_t r) noexcept { return static_cast<uint16_t>(r); }
[[gnu::always_inline]] inline uint8_t rd8l(uint64_t r) noexcept { return static_cast<uint8_t>(r); }
[[gnu::always_inline]] inline uint8_t rd8h(uint64_t r) noexcept { return static_cast<uint8_t>(r >> 8); }

[[gnu::always_inline]] inline void wr64(uint64_t& r, uint64_t v) noexcept { r = v; }
[[gnu::always_inline]] inline void wr32(uint64_t& r, uint32_t v) noexcept { r = static_cast<uint64_t>(v); }
[[gnu::always_inline]] inline void wr16(uint64_t& r, uint16_t v) noexcept { r = (r & ~0xFFFFULL) | v; }
[[gnu::always_inline]] inline void wr8l(uint64_t& r, uint8_t v) noexcept { r = (r & ~0xFFULL) | v; }
[[gnu::always_inline]] inline void wr8h(uint64_t& r, uint8_t v) noexcept {
    r = (r & ~0xFF00ULL) | (static_cast<uint64_t>(v) << 8);
}

// Local flag-aware arithmetic primitives; DCE'd to single ADD/SUB when `live == 0`.
template <typename U>
[[gnu::always_inline]] inline U eval_add_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    if (live == 0) {
        return static_cast<U>(a + b);
    }
    using S = std::make_signed_t<U>;
    U res{};
    const bool cf = __builtin_add_overflow(a, b, &res);
    S sres{};
    const bool of = __builtin_add_overflow(static_cast<S>(a), static_cast<S>(b), &sres);
    uint64_t f = 0;
    if (cf) f |= kCF;
    if (of) f |= kOF;
    if (res == 0) f |= kZF;
    if (static_cast<S>(res) < 0) f |= kSF;
    if (((a ^ b ^ res) & 0x10u) != 0) f |= kAF;
    if (parity8(res)) f |= kPF;
    rf = (rf & ~live) | (f & live) | 0x2ULL;
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_sub_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    if (live == 0) {
        return static_cast<U>(a - b);
    }
    using S = std::make_signed_t<U>;
    U res{};
    const bool cf = __builtin_sub_overflow(a, b, &res);
    S sres{};
    const bool of = __builtin_sub_overflow(static_cast<S>(a), static_cast<S>(b), &sres);
    uint64_t f = 0;
    if (cf) f |= kCF;
    if (of) f |= kOF;
    if (res == 0) f |= kZF;
    if (static_cast<S>(res) < 0) f |= kSF;
    if (((a ^ b ^ res) & 0x10u) != 0) f |= kAF;
    if (parity8(res)) f |= kPF;
    rf = (rf & ~live) | (f & live) | 0x2ULL;
    return res;
}

} // namespace local
} // namespace recomp
