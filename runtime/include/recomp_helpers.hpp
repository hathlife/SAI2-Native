#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace recomp {

inline constexpr uint32_t kGuestVaBits = 39;
inline constexpr uint64_t kGuestVaLimit = 1ULL << kGuestVaBits;
inline constexpr uint64_t kGuestVaMask = kGuestVaLimit - 1ULL;

inline constexpr bool is_valid_guest_ptr(uint64_t addr) noexcept {
    return addr != 0 && (addr >> kGuestVaBits) == 0;
}

inline constexpr bool is_valid_guest_range(uint64_t addr, size_t size) noexcept {
    if (size == 0) return is_valid_guest_ptr(addr);
    const uint64_t end = addr + static_cast<uint64_t>(size) - 1ULL;
    return addr != 0 && end >= addr && (end >> kGuestVaBits) == 0;
}

inline constexpr uint64_t kCF = 1ULL << 0;
inline constexpr uint64_t kPF = 1ULL << 2;
inline constexpr uint64_t kAF = 1ULL << 4;
inline constexpr uint64_t kZF = 1ULL << 6;
inline constexpr uint64_t kSF = 1ULL << 7;
inline constexpr uint64_t kDF = 1ULL << 10;
inline constexpr uint64_t kOF = 1ULL << 11;
inline constexpr uint64_t kAllArithFlags = kCF | kPF | kAF | kZF | kSF | kOF;

struct alignas(16) CPUContext {
    uint64_t gpr[16]{}; // RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15
    alignas(16) __uint128_t xmm[16]{};
    uint64_t rip = 0;
    uint64_t rflags = 0x202ULL;
    uint32_t mxcsr = 0x1F80u;
    uint32_t _pad0 = 0;
    uint64_t gs_base = 0; // Low-39-bit Guest TEB address
    uint64_t mm[8]{};     // MMX 64-bit registers mm0..mm7 (used by SAI 2 hand-written pixel kernels)
};

using RecompFn = void (*)(CPUContext* ctx);

// Dispatches an indirect Guest call/tail-jump target (HLE stub VA or recompiled PE function VA).
void dispatch_indirect(CPUContext* ctx, uint64_t target_va);

template <typename T>
[[gnu::always_inline]] inline T mem_r(uint64_t guest_va) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    T out{};
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_constant_p(guest_va) && guest_va < 0x1000ULL) {
        uint64_t opaque = guest_va;
        __asm__ volatile("" : "+r"(opaque));
        out = *reinterpret_cast<const volatile T*>(static_cast<uintptr_t>(opaque));
        return out;
    }
#endif
    std::memcpy(&out, reinterpret_cast<const void*>(static_cast<uintptr_t>(guest_va)), sizeof(T));
    return out;
}

template <typename T>
[[gnu::always_inline]] inline void mem_w(uint64_t guest_va, const T& val) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_constant_p(guest_va) && guest_va < 0x1000ULL) {
        uint64_t opaque = guest_va;
        __asm__ volatile("" : "+r"(opaque));
        *reinterpret_cast<volatile T*>(static_cast<uintptr_t>(opaque)) = val;
        return;
    }
#endif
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

[[gnu::always_inline]] inline uint8x16_t mem_r_xmm(uint64_t guest_va) noexcept {
    return vld1q_u8(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(guest_va)));
}

[[gnu::always_inline]] inline void mem_w_xmm(uint64_t guest_va, uint8x16_t v) noexcept {
    vst1q_u8(reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(guest_va)), v);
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

// Condition code predicates over local RFLAGS.
[[gnu::always_inline]] inline bool cc_e(uint64_t rf) noexcept { return (rf & kZF) != 0; }
[[gnu::always_inline]] inline bool cc_ne(uint64_t rf) noexcept { return (rf & kZF) == 0; }
[[gnu::always_inline]] inline bool cc_b(uint64_t rf) noexcept { return (rf & kCF) != 0; }
[[gnu::always_inline]] inline bool cc_ae(uint64_t rf) noexcept { return (rf & kCF) == 0; }
[[gnu::always_inline]] inline bool cc_be(uint64_t rf) noexcept { return (rf & (kCF | kZF)) != 0; }
[[gnu::always_inline]] inline bool cc_a(uint64_t rf) noexcept { return (rf & (kCF | kZF)) == 0; }
[[gnu::always_inline]] inline bool cc_s(uint64_t rf) noexcept { return (rf & kSF) != 0; }
[[gnu::always_inline]] inline bool cc_ns(uint64_t rf) noexcept { return (rf & kSF) == 0; }
[[gnu::always_inline]] inline bool cc_o(uint64_t rf) noexcept { return (rf & kOF) != 0; }
[[gnu::always_inline]] inline bool cc_no(uint64_t rf) noexcept { return (rf & kOF) == 0; }
[[gnu::always_inline]] inline bool cc_p(uint64_t rf) noexcept { return (rf & kPF) != 0; }
[[gnu::always_inline]] inline bool cc_np(uint64_t rf) noexcept { return (rf & kPF) == 0; }
[[gnu::always_inline]] inline bool cc_l(uint64_t rf) noexcept {
    return (((rf & kSF) != 0) != ((rf & kOF) != 0));
}
[[gnu::always_inline]] inline bool cc_ge(uint64_t rf) noexcept { return !cc_l(rf); }
[[gnu::always_inline]] inline bool cc_le(uint64_t rf) noexcept { return cc_e(rf) || cc_l(rf); }
[[gnu::always_inline]] inline bool cc_g(uint64_t rf) noexcept { return !cc_le(rf); }

// Local flag-aware arithmetic primitives; DCE'd to single ADD/SUB/CMP when `live` is sparse or 0.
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
[[gnu::always_inline]] inline U eval_adc_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    const U cin = static_cast<U>((rf & kCF) ? 1u : 0u);
    if (live == 0) {
        return static_cast<U>(a + b + cin);
    }
    using S = std::make_signed_t<U>;
    constexpr unsigned kBits = static_cast<unsigned>(sizeof(U) * 8u);
    U t1{};
    const bool c1 = __builtin_add_overflow(a, b, &t1);
    U res{};
    const bool c2 = __builtin_add_overflow(t1, cin, &res);
    const bool cf = c1 || c2;
    const bool of = (((~(a ^ b) & (a ^ res)) >> (kBits - 1u)) & 1u) != 0;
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

template <typename U>
[[gnu::always_inline]] inline U eval_sbb_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    const U bin = static_cast<U>((rf & kCF) ? 1u : 0u);
    if (live == 0) {
        return static_cast<U>(a - b - bin);
    }
    using S = std::make_signed_t<U>;
    constexpr unsigned kBits = static_cast<unsigned>(sizeof(U) * 8u);
    U t1{};
    const bool c1 = __builtin_sub_overflow(a, b, &t1);
    U res{};
    const bool c2 = __builtin_sub_overflow(t1, bin, &res);
    const bool cf = c1 || c2;
    const bool of = ((((a ^ b) & (a ^ res)) >> (kBits - 1u)) & 1u) != 0;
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
[[gnu::always_inline]] inline void eval_cmp_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    if (live == 0) return;
    if (live == kZF) {
        rf = (a == b) ? (rf | kZF) : (rf & ~kZF);
        return;
    }
    if (live == kCF) {
        rf = (a < b) ? (rf | kCF) : (rf & ~kCF);
        return;
    }
    if (live == (kCF | kZF)) {
        uint64_t f = 0;
        if (a < b) f |= kCF;
        if (a == b) f |= kZF;
        rf = (rf & ~(kCF | kZF)) | f;
        return;
    }
    (void)eval_sub_rf<U>(rf, a, b, live);
}

template <typename U>
[[gnu::always_inline]] inline U eval_inc_rf(uint64_t& rf, U a, uint64_t live) noexcept {
    return eval_add_rf<U>(rf, a, static_cast<U>(1u), live & ~kCF);
}

template <typename U>
[[gnu::always_inline]] inline U eval_dec_rf(uint64_t& rf, U a, uint64_t live) noexcept {
    return eval_sub_rf<U>(rf, a, static_cast<U>(1u), live & ~kCF);
}

template <typename U>
[[gnu::always_inline]] inline U eval_neg_rf(uint64_t& rf, U a, uint64_t live) noexcept {
    return eval_sub_rf<U>(rf, static_cast<U>(0u), a, live);
}

template <typename U>
[[gnu::always_inline]] inline void eval_logic_flags(uint64_t& rf, U res, uint64_t live) noexcept {
    if (live == 0) return;
    if (live == kZF) {
        rf = (res == 0) ? (rf | kZF) : (rf & ~kZF);
        return;
    }
    using S = std::make_signed_t<U>;
    uint64_t f = 0;
    if (res == 0) f |= kZF;
    if (static_cast<S>(res) < 0) f |= kSF;
    if (parity8(res)) f |= kPF;
    // CF=0, OF=0 on AND/OR/XOR/TEST
    rf = (rf & ~live) | (f & live) | 0x2ULL;
}

template <typename U>
[[gnu::always_inline]] inline U eval_and_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    const U res = static_cast<U>(a & b);
    eval_logic_flags<U>(rf, res, live);
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_or_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    const U res = static_cast<U>(a | b);
    eval_logic_flags<U>(rf, res, live);
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_xor_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    const U res = static_cast<U>(a ^ b);
    eval_logic_flags<U>(rf, res, live);
    return res;
}

template <typename U>
[[gnu::always_inline]] inline void eval_test_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    eval_logic_flags<U>(rf, static_cast<U>(a & b), live);
}

template <typename U>
[[gnu::always_inline]] inline U eval_shl_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kMask = (sizeof(U) == 8) ? 63u : 31u;
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    const uint32_t cnt = raw_cnt & kMask;
    if (cnt == 0) return a; // x86_64: masked count == 0 preserves ALL RFLAGS!
    const U res = (cnt < kBits) ? static_cast<U>(a << cnt) : static_cast<U>(0u);
    if (live != 0) {
        using S = std::make_signed_t<U>;
        const bool cf = (cnt <= kBits) && (((a >> (kBits - cnt)) & 1u) != 0);
        const bool of = (cnt == 1) && ((((res >> (kBits - 1u)) & 1u) ^ (cf ? 1u : 0u)) != 0);
        uint64_t f = 0;
        if (cf) f |= kCF;
        if (of) f |= kOF;
        if (res == 0) f |= kZF;
        if (static_cast<S>(res) < 0) f |= kSF;
        if (parity8(res)) f |= kPF;
        const uint64_t eff_live = (cnt == 1) ? live : (live & ~kOF);
        rf = (rf & ~eff_live) | (f & eff_live) | 0x2ULL;
    }
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_shr_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kMask = (sizeof(U) == 8) ? 63u : 31u;
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    const uint32_t cnt = raw_cnt & kMask;
    if (cnt == 0) return a;
    const U res = (cnt < kBits) ? static_cast<U>(a >> cnt) : static_cast<U>(0u);
    if (live != 0) {
        using S = std::make_signed_t<U>;
        const bool cf = (cnt <= kBits) && (((a >> (cnt - 1u)) & 1u) != 0);
        const bool of = (cnt == 1) && (((a >> (kBits - 1u)) & 1u) != 0);
        uint64_t f = 0;
        if (cf) f |= kCF;
        if (of) f |= kOF;
        if (res == 0) f |= kZF;
        if (static_cast<S>(res) < 0) f |= kSF;
        if (parity8(res)) f |= kPF;
        const uint64_t eff_live = (cnt == 1) ? live : (live & ~kOF);
        rf = (rf & ~eff_live) | (f & eff_live) | 0x2ULL;
    }
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_sar_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    using S = std::make_signed_t<U>;
    constexpr uint32_t kMask = (sizeof(U) == 8) ? 63u : 31u;
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    const uint32_t cnt = raw_cnt & kMask;
    if (cnt == 0) return a;
    const S sa = static_cast<S>(a);
    const U res = (cnt < kBits) ? static_cast<U>(sa >> cnt) : static_cast<U>(sa < 0 ? ~U{0} : U{0});
    if (live != 0) {
        const bool cf = (cnt <= kBits) ? (((sa >> (cnt - 1u)) & 1) != 0) : (sa < 0);
        uint64_t f = 0;
        if (cf) f |= kCF;
        if (res == 0) f |= kZF;
        if (static_cast<S>(res) < 0) f |= kSF;
        if (parity8(res)) f |= kPF;
        const uint64_t eff_live = (cnt == 1) ? live : (live & ~kOF);
        rf = (rf & ~eff_live) | (f & eff_live) | 0x2ULL;
    }
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_bsf_rf(uint64_t& rf, U dst, U src, uint64_t live) noexcept {
    if (src == 0) {
        if (live & kZF) rf |= kZF;
        return dst;
    }
    if (live & kZF) rf &= ~kZF;
    return static_cast<U>(__builtin_ctzll(static_cast<uint64_t>(src)));
}

template <typename U>
[[gnu::always_inline]] inline U eval_bsr_rf(uint64_t& rf, U dst, U src, uint64_t live) noexcept {
    if (src == 0) {
        if (live & kZF) rf |= kZF;
        return dst;
    }
    if (live & kZF) rf &= ~kZF;
    return static_cast<U>(63 - __builtin_clzll(static_cast<uint64_t>(src)));
}

[[gnu::always_inline]] inline void eval_mul64_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint64_t src,
                                                 uint64_t live) noexcept {
    const unsigned __int128 prod = static_cast<unsigned __int128>(rax) * static_cast<unsigned __int128>(src);
    rax = static_cast<uint64_t>(prod);
    rdx = static_cast<uint64_t>(prod >> 64);
    if (live & (kCF | kOF)) {
        if (rdx != 0)
            rf |= (kCF | kOF);
        else
            rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_mul32_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint32_t src,
                                                 uint64_t live) noexcept {
    const uint64_t prod = static_cast<uint64_t>(static_cast<uint32_t>(rax)) * static_cast<uint64_t>(src);
    rax = static_cast<uint32_t>(prod);
    rdx = static_cast<uint32_t>(prod >> 32);
    if (live & (kCF | kOF)) {
        if (rdx != 0)
            rf |= (kCF | kOF);
        else
            rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_imul64_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint64_t src,
                                                  uint64_t live) noexcept {
    const __int128 prod =
        static_cast<__int128>(static_cast<int64_t>(rax)) * static_cast<__int128>(static_cast<int64_t>(src));
    const uint64_t lo = static_cast<uint64_t>(prod);
    const uint64_t hi = static_cast<uint64_t>(static_cast<unsigned __int128>(prod) >> 64);
    rax = lo;
    rdx = hi;
    if (live & (kCF | kOF)) {
        if (static_cast<__int128>(static_cast<int64_t>(lo)) != prod)
            rf |= (kCF | kOF);
        else
            rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_imul32_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint32_t src,
                                                  uint64_t live) noexcept {
    const int64_t prod =
        static_cast<int64_t>(static_cast<int32_t>(rax)) * static_cast<int64_t>(static_cast<int32_t>(src));
    const uint32_t lo = static_cast<uint32_t>(prod);
    const uint32_t hi = static_cast<uint32_t>(static_cast<uint64_t>(prod) >> 32);
    rax = lo;
    rdx = hi;
    if (live & (kCF | kOF)) {
        if (static_cast<int64_t>(static_cast<int32_t>(lo)) != prod)
            rf |= (kCF | kOF);
        else
            rf &= ~(kCF | kOF);
    }
}

template <typename U>
[[gnu::always_inline]] inline U eval_imul_trunc_rf(uint64_t& rf, U a, U b, uint64_t live) noexcept {
    using S = std::make_signed_t<U>;
    const __int128 prod = static_cast<__int128>(static_cast<S>(a)) * static_cast<__int128>(static_cast<S>(b));
    const U res = static_cast<U>(prod);
    if (live & (kCF | kOF)) {
        if (static_cast<__int128>(static_cast<S>(res)) != prod)
            rf |= (kCF | kOF);
        else
            rf &= ~(kCF | kOF);
    }
    return res;
}

[[gnu::always_inline]] inline void eval_div64(uint64_t& rax, uint64_t& rdx, uint64_t divisor) noexcept {
    if (divisor == 0) [[unlikely]] std::abort();
    const unsigned __int128 num = (static_cast<unsigned __int128>(rdx) << 64) | rax;
    rax = static_cast<uint64_t>(num / divisor);
    rdx = static_cast<uint64_t>(num % divisor);
}

[[gnu::always_inline]] inline void eval_div32(uint64_t& rax, uint64_t& rdx, uint32_t divisor) noexcept {
    if (divisor == 0) [[unlikely]] std::abort();
    const uint64_t num =
        (static_cast<uint64_t>(static_cast<uint32_t>(rdx)) << 32) | static_cast<uint32_t>(rax);
    rax = static_cast<uint32_t>(num / divisor);
    rdx = static_cast<uint32_t>(num % divisor);
}

[[gnu::always_inline]] inline void eval_idiv64(uint64_t& rax, uint64_t& rdx, uint64_t divisor) noexcept {
    const int64_t d = static_cast<int64_t>(divisor);
    if (d == 0) [[unlikely]] std::abort();
    const __int128 num = static_cast<__int128>((static_cast<unsigned __int128>(rdx) << 64) | rax);
    rax = static_cast<uint64_t>(static_cast<int64_t>(num / d));
    rdx = static_cast<uint64_t>(static_cast<int64_t>(num % d));
}

[[gnu::always_inline]] inline void eval_idiv32(uint64_t& rax, uint64_t& rdx, uint32_t divisor) noexcept {
    const int32_t d = static_cast<int32_t>(divisor);
    if (d == 0) [[unlikely]] std::abort();
    const int64_t num = static_cast<int64_t>(
        (static_cast<uint64_t>(static_cast<uint32_t>(rdx)) << 32) | static_cast<uint32_t>(rax));
    rax = static_cast<uint32_t>(static_cast<int32_t>(num / d));
    rdx = static_cast<uint32_t>(static_cast<int32_t>(num % d));
}

[[gnu::always_inline]] inline void eval_div16(uint64_t& rax, uint64_t& rdx, uint16_t divisor) noexcept {
    if (divisor == 0) [[unlikely]] std::abort();
    const uint32_t num = (static_cast<uint32_t>(static_cast<uint16_t>(rdx)) << 16) | static_cast<uint16_t>(rax);
    wr16(rax, static_cast<uint16_t>(num / divisor));
    wr16(rdx, static_cast<uint16_t>(num % divisor));
}

[[gnu::always_inline]] inline void eval_idiv16(uint64_t& rax, uint64_t& rdx, uint16_t divisor) noexcept {
    const int16_t d = static_cast<int16_t>(divisor);
    if (d == 0) [[unlikely]] std::abort();
    const int32_t num = static_cast<int32_t>(
        (static_cast<uint32_t>(static_cast<uint16_t>(rdx)) << 16) | static_cast<uint16_t>(rax));
    wr16(rax, static_cast<uint16_t>(static_cast<int16_t>(num / d)));
    wr16(rdx, static_cast<uint16_t>(static_cast<int16_t>(num % d)));
}

[[gnu::always_inline]] inline void eval_div8(uint64_t& rax, uint8_t divisor) noexcept {
    if (divisor == 0) [[unlikely]] std::abort();
    const uint16_t num = static_cast<uint16_t>(rax);
    const uint16_t q = static_cast<uint16_t>(num / divisor);
    const uint16_t r = static_cast<uint16_t>(num % divisor);
    wr16(rax, static_cast<uint16_t>((q & 0xFFu) | ((r & 0xFFu) << 8)));
}

[[gnu::always_inline]] inline void eval_idiv8(uint64_t& rax, uint8_t divisor) noexcept {
    const int8_t d = static_cast<int8_t>(divisor);
    if (d == 0) [[unlikely]] std::abort();
    const int16_t num = static_cast<int16_t>(rax);
    const uint16_t q = static_cast<uint8_t>(static_cast<int8_t>(num / d));
    const uint16_t r = static_cast<uint8_t>(static_cast<int8_t>(num % d));
    wr16(rax, static_cast<uint16_t>(q | (r << 8)));
}

[[gnu::always_inline]] inline void eval_mul16_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint16_t src,
                                                 uint64_t live) noexcept {
    const uint32_t prod = static_cast<uint32_t>(static_cast<uint16_t>(rax)) * static_cast<uint32_t>(src);
    wr16(rax, static_cast<uint16_t>(prod));
    wr16(rdx, static_cast<uint16_t>(prod >> 16));
    if (live & (kCF | kOF)) {
        if ((prod >> 16) != 0) rf |= (kCF | kOF);
        else rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_mul8_rf(uint64_t& rf, uint64_t& rax, uint8_t src, uint64_t live) noexcept {
    const uint16_t prod = static_cast<uint16_t>(static_cast<uint8_t>(rax)) * static_cast<uint16_t>(src);
    wr16(rax, prod);
    if (live & (kCF | kOF)) {
        if ((prod >> 8) != 0) rf |= (kCF | kOF);
        else rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_imul16_rf(uint64_t& rf, uint64_t& rax, uint64_t& rdx, uint16_t src,
                                                  uint64_t live) noexcept {
    const int32_t prod = static_cast<int32_t>(static_cast<int16_t>(rax)) * static_cast<int32_t>(static_cast<int16_t>(src));
    const uint16_t lo = static_cast<uint16_t>(prod);
    wr16(rax, lo);
    wr16(rdx, static_cast<uint16_t>(static_cast<uint32_t>(prod) >> 16));
    if (live & (kCF | kOF)) {
        if (static_cast<int32_t>(static_cast<int16_t>(lo)) != prod) rf |= (kCF | kOF);
        else rf &= ~(kCF | kOF);
    }
}

[[gnu::always_inline]] inline void eval_imul8_rf(uint64_t& rf, uint64_t& rax, uint8_t src, uint64_t live) noexcept {
    const int16_t prod = static_cast<int16_t>(static_cast<int8_t>(rax)) * static_cast<int16_t>(static_cast<int8_t>(src));
    const uint8_t lo = static_cast<uint8_t>(prod);
    wr16(rax, static_cast<uint16_t>(prod));
    if (live & (kCF | kOF)) {
        if (static_cast<int16_t>(static_cast<int8_t>(lo)) != prod) rf |= (kCF | kOF);
        else rf &= ~(kCF | kOF);
    }
}

template <typename U>
[[gnu::always_inline]] inline U eval_rol_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    const uint32_t cnt = (raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) % kBits;
    if (cnt == 0) {
        if ((raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) != 0 && (live & kCF)) {
            if (a & 1u) rf |= kCF; else rf &= ~kCF;
        }
        return a;
    }
    const U res = static_cast<U>((a << cnt) | (a >> (kBits - cnt)));
    if (live & (kCF | kOF)) {
        const bool cf = (res & 1u) != 0;
        if (live & kCF) { if (cf) rf |= kCF; else rf &= ~kCF; }
        if (cnt == 1 && (live & kOF)) {
            const bool msb = ((res >> (kBits - 1u)) & 1u) != 0;
            if (msb ^ cf) rf |= kOF; else rf &= ~kOF;
        }
    }
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_ror_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    const uint32_t cnt = (raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) % kBits;
    if (cnt == 0) {
        if ((raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) != 0 && (live & kCF)) {
            if ((a >> (kBits - 1u)) & 1u) rf |= kCF; else rf &= ~kCF;
        }
        return a;
    }
    const U res = static_cast<U>((a >> cnt) | (a << (kBits - cnt)));
    if (live & (kCF | kOF)) {
        const bool msb = ((res >> (kBits - 1u)) & 1u) != 0;
        if (live & kCF) { if (msb) rf |= kCF; else rf &= ~kCF; }
        if (cnt == 1 && (live & kOF)) {
            const bool msb1 = ((res >> (kBits - 2u)) & 1u) != 0;
            if (msb ^ msb1) rf |= kOF; else rf &= ~kOF;
        }
    }
    return res;
}

template <typename U>
[[gnu::always_inline]] inline U eval_rcl_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    uint32_t cnt = (raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) % (kBits + 1u);
    uint64_t cf = (rf & kCF) ? 1ULL : 0ULL;
    U cur = a;
    for (uint32_t i = 0; i < cnt; ++i) {
        const uint64_t new_cf = (cur >> (kBits - 1u)) & 1u;
        cur = static_cast<U>((cur << 1u) | static_cast<U>(cf));
        cf = new_cf;
    }
    if (cnt > 0 && (live & (kCF | kOF))) {
        if (live & kCF) { if (cf) rf |= kCF; else rf &= ~kCF; }
        if (cnt == 1 && (live & kOF)) {
            const uint64_t msb = (cur >> (kBits - 1u)) & 1u;
            if (msb ^ cf) rf |= kOF; else rf &= ~kOF;
        }
    }
    return cur;
}

template <typename U>
[[gnu::always_inline]] inline U eval_rcr_rf(uint64_t& rf, U a, uint32_t raw_cnt, uint64_t live) noexcept {
    constexpr uint32_t kBits = static_cast<uint32_t>(sizeof(U) * 8u);
    uint32_t cnt = (raw_cnt & ((sizeof(U) == 8) ? 63u : 31u)) % (kBits + 1u);
    uint64_t cf = (rf & kCF) ? 1ULL : 0ULL;
    U cur = a;
    for (uint32_t i = 0; i < cnt; ++i) {
        const uint64_t new_cf = cur & 1u;
        cur = static_cast<U>((cur >> 1u) | (static_cast<U>(cf) << (kBits - 1u)));
        cf = new_cf;
    }
    if (cnt > 0 && (live & (kCF | kOF))) {
        if (live & kCF) { if (cf) rf |= kCF; else rf &= ~kCF; }
        if (cnt == 1 && (live & kOF)) {
            const uint64_t msb = (cur >> (kBits - 1u)) & 1u;
            const uint64_t msb1 = (cur >> (kBits - 2u)) & 1u;
            if (msb ^ msb1) rf |= kOF; else rf &= ~kOF;
        }
    }
    return cur;
}

template <typename U>
[[gnu::always_inline]] inline U eval_bswap(U v) noexcept {
    if constexpr (sizeof(U) == 8) return __builtin_bswap64(v);
    else if constexpr (sizeof(U) == 4) return __builtin_bswap32(v);
    else return static_cast<U>(__builtin_bswap16(static_cast<uint16_t>(v)));
}

template <typename U>
[[gnu::always_inline]] inline void eval_bt_reg_rf(uint64_t& rf, U val, uint64_t bit_idx) noexcept {
    constexpr uint32_t kMask = static_cast<uint32_t>(sizeof(U) * 8u - 1u);
    if ((val >> (bit_idx & kMask)) & 1u) rf |= kCF;
    else rf &= ~kCF;
}

template <typename U>
[[gnu::always_inline]] inline U eval_bts_reg_rf(uint64_t& rf, U val, uint64_t bit_idx) noexcept {
    constexpr uint32_t kMask = static_cast<uint32_t>(sizeof(U) * 8u - 1u);
    const uint32_t b = static_cast<uint32_t>(bit_idx & kMask);
    if ((val >> b) & 1u) rf |= kCF; else rf &= ~kCF;
    return static_cast<U>(val | (U{1} << b));
}

template <typename U>
[[gnu::always_inline]] inline U eval_btr_reg_rf(uint64_t& rf, U val, uint64_t bit_idx) noexcept {
    constexpr uint32_t kMask = static_cast<uint32_t>(sizeof(U) * 8u - 1u);
    const uint32_t b = static_cast<uint32_t>(bit_idx & kMask);
    if ((val >> b) & 1u) rf |= kCF; else rf &= ~kCF;
    return static_cast<U>(val & ~(U{1} << b));
}

template <typename U>
[[gnu::always_inline]] inline U eval_btc_reg_rf(uint64_t& rf, U val, uint64_t bit_idx) noexcept {
    constexpr uint32_t kMask = static_cast<uint32_t>(sizeof(U) * 8u - 1u);
    const uint32_t b = static_cast<uint32_t>(bit_idx & kMask);
    if ((val >> b) & 1u) rf |= kCF; else rf &= ~kCF;
    return static_cast<U>(val ^ (U{1} << b));
}

template <typename U>
[[gnu::always_inline]] inline void eval_bt_mem_rf(uint64_t& rf, uint64_t base_ea, int64_t bit_off, int op_kind) noexcept {
    // op_kind: 0=bt, 1=bts, 2=btr, 3=btc
    constexpr int64_t kBits = static_cast<int64_t>(sizeof(U) * 8u);
    const int64_t elem_off = (bit_off >= 0) ? (bit_off / kBits) : ((bit_off - (kBits - 1)) / kBits);
    const uint32_t bit = static_cast<uint32_t>(bit_off - elem_off * kBits);
    const uint64_t ea = static_cast<uint64_t>(static_cast<int64_t>(base_ea) + elem_off * static_cast<int64_t>(sizeof(U)));
    U v = recomp::mem_r<U>(ea);
    if ((v >> bit) & 1u) rf |= kCF; else rf &= ~kCF;
    if (op_kind == 1) recomp::mem_w<U>(ea, static_cast<U>(v | (U{1} << bit)));
    else if (op_kind == 2) recomp::mem_w<U>(ea, static_cast<U>(v & ~(U{1} << bit)));
    else if (op_kind == 3) recomp::mem_w<U>(ea, static_cast<U>(v ^ (U{1} << bit)));
}

[[gnu::always_inline]] inline void eval_cpuid(uint64_t& rax, uint64_t& rbx, uint64_t& rcx, uint64_t& rdx) noexcept {
    const uint32_t leaf = static_cast<uint32_t>(rax);
    if (leaf == 0u) {
        rax = 7u;
        rbx = 0x756E6547u; // "Genu"
        rdx = 0x49656E69u; // "ineI"
        rcx = 0x6C65746Eu; // "ntel"
    } else if (leaf == 1u) {
        rax = 0x000206A7u;
        rbx = 0x00100800u;
        // Report SSE3 + SSSE3 + CMPXCHG16B + SSE4.1 + SSE4.2 + POPCNT (NO AVX/FMA/OSXSAVE)
        rcx = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
        // Report FPU + TSC + CX8 + CMOV + MMX + FXSR + SSE + SSE2 + HTT
        rdx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26) | (1u << 28);
    } else if (leaf == 0x80000000u) {
        rax = 0x80000004u; rbx = 0; rcx = 0; rdx = 0;
    } else if (leaf == 0x80000001u) {
        rax = 0; rbx = 0; rcx = 1u; rdx = (1u << 29); // LM (x86-64)
    } else if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
        // SAI's machine fingerprint reads the x86 processor brand string.
        // Report a stable emulated CPU instead of zeroes (Wine/Windows expose
        // the full brand on real x86 hosts). Keep this consistent with leaf 1.
        static constexpr char kBrand[48] = "Intel(R) Core(TM) i5-2500 CPU @ 3.30GHz";
        const size_t base = static_cast<size_t>(leaf - 0x80000002u) * 16u;
        uint32_t words[4]{};
        std::memcpy(words, kBrand + base, sizeof(words));
        rax = words[0]; rbx = words[1]; rcx = words[2]; rdx = words[3];
    } else {
        rax = 0; rbx = 0; rcx = 0; rdx = 0;
    }
}

template <typename U>
[[gnu::always_inline]] inline void eval_rep_movs(uint64_t rf, uint64_t& rcx, uint64_t& rsi, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    while (rcx != 0) {
        recomp::mem_w<U>(rdi, recomp::mem_r<U>(rsi));
        rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
        rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
        rcx--;
    }
}

template <typename U>
[[gnu::always_inline]] inline void eval_single_movs(uint64_t rf, uint64_t& rsi, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    recomp::mem_w<U>(rdi, recomp::mem_r<U>(rsi));
    rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
    rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
}

template <typename U>
[[gnu::always_inline]] inline void eval_rep_stos(uint64_t rf, uint64_t& rcx, uint64_t rax, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    const U val = static_cast<U>(rax);
    while (rcx != 0) {
        recomp::mem_w<U>(rdi, val);
        rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
        rcx--;
    }
}

template <typename U>
[[gnu::always_inline]] inline void eval_single_stos(uint64_t rf, uint64_t rax, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    recomp::mem_w<U>(rdi, static_cast<U>(rax));
    rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
}

template <typename U>
[[gnu::always_inline]] inline void eval_rep_scas(uint64_t& rf, uint64_t& rcx, uint64_t rax, uint64_t& rdi,
                                                 bool repeat_while_eq) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    const U a = static_cast<U>(rax);
    while (rcx != 0) {
        const U b = recomp::mem_r<U>(rdi);
        rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
        rcx--;
        eval_cmp_rf<U>(rf, a, b, kAllArithFlags);
        const bool zf = (rf & kZF) != 0;
        if (repeat_while_eq ? !zf : zf) break;
    }
}

template <typename U>
[[gnu::always_inline]] inline void eval_single_scas(uint64_t& rf, uint64_t rax, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    const U b = recomp::mem_r<U>(rdi);
    rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
    eval_cmp_rf<U>(rf, static_cast<U>(rax), b, kAllArithFlags);
}

template <typename U>
[[gnu::always_inline]] inline void eval_rep_cmps(uint64_t& rf, uint64_t& rcx, uint64_t& rsi, uint64_t& rdi,
                                                 bool repeat_while_eq) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    while (rcx != 0) {
        const U a = recomp::mem_r<U>(rsi);
        const U b = recomp::mem_r<U>(rdi);
        rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
        rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
        rcx--;
        eval_cmp_rf<U>(rf, a, b, kAllArithFlags);
        const bool zf = (rf & kZF) != 0;
        if (repeat_while_eq ? !zf : zf) break;
    }
}

template <typename U>
[[gnu::always_inline]] inline void eval_single_cmps(uint64_t& rf, uint64_t& rsi, uint64_t& rdi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    const U a = recomp::mem_r<U>(rsi);
    const U b = recomp::mem_r<U>(rdi);
    rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
    rdi = static_cast<uint64_t>(static_cast<int64_t>(rdi) + step);
    eval_cmp_rf<U>(rf, a, b, kAllArithFlags);
}

template <typename U>
[[gnu::always_inline]] inline void eval_single_lods(uint64_t rf, uint64_t& rax, uint64_t& rsi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    const U v = recomp::mem_r<U>(rsi);
    rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
    if constexpr (sizeof(U) == 8) wr64(rax, v);
    else if constexpr (sizeof(U) == 4) wr32(rax, v);
    else if constexpr (sizeof(U) == 2) wr16(rax, v);
    else wr8l(rax, v);
}

template <typename U>
[[gnu::always_inline]] inline void eval_rep_lods(uint64_t rf, uint64_t& rcx, uint64_t& rax, uint64_t& rsi) noexcept {
    const int64_t step = (rf & kDF) ? -static_cast<int64_t>(sizeof(U)) : static_cast<int64_t>(sizeof(U));
    while (rcx != 0) {
        const U v = recomp::mem_r<U>(rsi);
        rsi = static_cast<uint64_t>(static_cast<int64_t>(rsi) + step);
        if constexpr (sizeof(U) == 8) wr64(rax, v);
        else if constexpr (sizeof(U) == 4) wr32(rax, v);
        else if constexpr (sizeof(U) == 2) wr16(rax, v);
        else wr8l(rax, v);
        rcx--;
    }
}

template <typename U>
[[gnu::always_inline]] inline U eval_xchg_mem(uint64_t ea, U val) noexcept {
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        return __atomic_exchange_n(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), val, __ATOMIC_SEQ_CST);
    }
    const U old = recomp::mem_r<U>(ea);
    recomp::mem_w<U>(ea, val);
    return old;
}

template <typename U>
[[gnu::always_inline]] inline U eval_lock_xadd_mem_rf(uint64_t& rf, uint64_t ea, U addend, uint64_t live) noexcept {
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        old = __atomic_fetch_add(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), addend, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        recomp::mem_w<U>(ea, static_cast<U>(old + addend));
    }
    (void)eval_add_rf<U>(rf, old, addend, live);
    return old;
}

template <typename U>
[[gnu::always_inline]] inline void eval_lock_inc_mem_rf(uint64_t& rf, uint64_t ea, uint64_t live) noexcept {
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        old = __atomic_fetch_add(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), U{1}, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        recomp::mem_w<U>(ea, static_cast<U>(old + U{1}));
    }
    (void)eval_inc_rf<U>(rf, old, live);
}

template <typename U>
[[gnu::always_inline]] inline void eval_lock_dec_mem_rf(uint64_t& rf, uint64_t ea, uint64_t live) noexcept {
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        old = __atomic_fetch_sub(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), U{1}, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        recomp::mem_w<U>(ea, static_cast<U>(old - U{1}));
    }
    (void)eval_dec_rf<U>(rf, old, live);
}

template <typename U>
[[gnu::always_inline]] inline void eval_lock_add_mem_rf(uint64_t& rf, uint64_t ea, U rhs, uint64_t live) noexcept {
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        old = __atomic_fetch_add(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), rhs, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        recomp::mem_w<U>(ea, static_cast<U>(old + rhs));
    }
    (void)eval_add_rf<U>(rf, old, rhs, live);
}

template <typename U>
[[gnu::always_inline]] inline void eval_lock_or_mem_rf(uint64_t& rf, uint64_t ea, U rhs, uint64_t live) noexcept {
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        old = __atomic_fetch_or(reinterpret_cast<U*>(static_cast<uintptr_t>(ea)), rhs, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        recomp::mem_w<U>(ea, static_cast<U>(old | rhs));
    }
    (void)eval_or_rf<U>(rf, old, rhs, live);
}

template <typename U>
[[gnu::always_inline]] inline void eval_lock_bt_mem_rf(uint64_t& rf, uint64_t base_ea, int64_t bit_off,
                                                       int op_kind) noexcept {
    constexpr int64_t kBits = static_cast<int64_t>(sizeof(U) * 8u);
    const int64_t elem_off = (bit_off >= 0) ? (bit_off / kBits) : ((bit_off - (kBits - 1)) / kBits);
    const uint32_t bit = static_cast<uint32_t>(bit_off - elem_off * kBits);
    const uint64_t ea =
        static_cast<uint64_t>(static_cast<int64_t>(base_ea) + elem_off * static_cast<int64_t>(sizeof(U)));
    const U mask = static_cast<U>(U{1} << bit);
    U old{};
    if ((ea & (sizeof(U) - 1u)) == 0u) {
        auto* p = reinterpret_cast<U*>(static_cast<uintptr_t>(ea));
        if (op_kind == 1) old = __atomic_fetch_or(p, mask, __ATOMIC_SEQ_CST);
        else if (op_kind == 2) old = __atomic_fetch_and(p, static_cast<U>(~mask), __ATOMIC_SEQ_CST);
        else if (op_kind == 3) old = __atomic_fetch_xor(p, mask, __ATOMIC_SEQ_CST);
        else old = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    } else {
        old = recomp::mem_r<U>(ea);
        if (op_kind == 1) recomp::mem_w<U>(ea, static_cast<U>(old | mask));
        else if (op_kind == 2) recomp::mem_w<U>(ea, static_cast<U>(old & ~mask));
        else if (op_kind == 3) recomp::mem_w<U>(ea, static_cast<U>(old ^ mask));
    }
    if ((old >> bit) & 1u) rf |= kCF; else rf &= ~kCF;
}

} // namespace local
} // namespace recomp
