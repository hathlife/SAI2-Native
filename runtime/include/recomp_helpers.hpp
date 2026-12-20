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

} // namespace local
} // namespace recomp
