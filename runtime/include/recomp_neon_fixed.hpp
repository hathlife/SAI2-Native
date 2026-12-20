#pragma once

#include "recomp_helpers.hpp"

#include <cmath>
#include <cstdint>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>

namespace recomp::simd {

// ============================================================================
// 1. Unpack & Interleave (punpcklbw / punpckhbw / punpcklwd / hwd / ldq / hdq)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t punpcklbw(uint8x16_t a, uint8x16_t b) noexcept {
    return vzip1q_u8(a, b);
}
[[gnu::always_inline]] inline uint8x16_t punpckhbw(uint8x16_t a, uint8x16_t b) noexcept {
    return vzip2q_u8(a, b);
}
[[gnu::always_inline]] inline uint8x16_t punpcklwd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vzip1q_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t punpckhwd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vzip2q_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t punpckldq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vzip1q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t punpckhdq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vzip2q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t punpcklqdq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vzip1q_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t punpckhqdq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vzip2q_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}

// Peephole specialization when RHS is statically known zero -> single UXTL / UXTL2.
[[gnu::always_inline]] inline uint8x16_t punpcklbw_zero(uint8x16_t a) noexcept {
    return vreinterpretq_u8_u16(vmovl_u8(vget_low_u8(a)));
}
[[gnu::always_inline]] inline uint8x16_t punpckhbw_zero(uint8x16_t a) noexcept {
    return vreinterpretq_u8_u16(vmovl_high_u8(a));
}

// SSE4.1 sign/zero widening extensions
[[gnu::always_inline]] inline uint8x16_t pmovzxbw(uint8x16_t a) noexcept { return punpcklbw_zero(a); }
[[gnu::always_inline]] inline uint8x16_t pmovsxbw(uint8x16_t a) noexcept {
    return vreinterpretq_u8_s16(vmovl_s8(vget_low_s8(vreinterpretq_s8_u8(a))));
}
[[gnu::always_inline]] inline uint8x16_t pmovzxwd(uint8x16_t a) noexcept {
    return vreinterpretq_u8_u32(vmovl_u16(vget_low_u16(vreinterpretq_u16_u8(a))));
}
[[gnu::always_inline]] inline uint8x16_t pmovsxwd(uint8x16_t a) noexcept {
    return vreinterpretq_u8_s32(vmovl_s16(vget_low_s16(vreinterpretq_s16_u8(a))));
}
[[gnu::always_inline]] inline uint8x16_t pmovzxdq(uint8x16_t a) noexcept {
    return vreinterpretq_u8_u64(vmovl_u32(vget_low_u32(vreinterpretq_u32_u8(a))));
}
[[gnu::always_inline]] inline uint8x16_t pmovsxdq(uint8x16_t a) noexcept {
    return vreinterpretq_u8_s64(vmovl_s32(vget_low_s32(vreinterpretq_s32_u8(a))));
}

// ============================================================================
// 2. Bitwise, Lane Add/Sub, & Comparisons
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t pxor(uint8x16_t a, uint8x16_t b) noexcept { return veorq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t pand(uint8x16_t a, uint8x16_t b) noexcept { return vandq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t pandn(uint8x16_t a, uint8x16_t b) noexcept { return vbicq_u8(b, a); }
[[gnu::always_inline]] inline uint8x16_t por(uint8x16_t a, uint8x16_t b) noexcept { return vorrq_u8(a, b); }

[[gnu::always_inline]] inline uint8x16_t paddb(uint8x16_t a, uint8x16_t b) noexcept { return vaddq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t paddw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t paddd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vaddq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t paddq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vaddq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}

[[gnu::always_inline]] inline uint8x16_t psubb(uint8x16_t a, uint8x16_t b) noexcept { return vsubq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t psubw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vsubq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t psubd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vsubq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t psubq(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vsubq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}

[[gnu::always_inline]] inline uint8x16_t pcmpeqb(uint8x16_t a, uint8x16_t b) noexcept { return vceqq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t pcmpeqw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vceqq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pcmpeqd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vceqq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pcmpgtb(uint8x16_t a, uint8x16_t b) noexcept {
    return vcgtq_s8(vreinterpretq_s8_u8(a), vreinterpretq_s8_u8(b));
}
[[gnu::always_inline]] inline uint8x16_t pcmpgtw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vcgtq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pcmpgtd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u32(vcgtq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}

// ============================================================================
// 3. Fixed-point Multiply & Multiply-Add (pmaddwd / pmulhuw / pmulhw / pmullw / pmulhrsw)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t pmaddwd(uint8x16_t a, uint8x16_t b) noexcept {
    int16x8_t sa = vreinterpretq_s16_u8(a);
    int16x8_t sb = vreinterpretq_s16_u8(b);
    int32x4_t lo = vmull_s16(vget_low_s16(sa), vget_low_s16(sb));
    int32x4_t hi = vmull_high_s16(sa, sb);
    return vreinterpretq_u8_s32(vpaddq_s32(lo, hi));
}

[[gnu::always_inline]] inline uint8x16_t pmulhuw(uint8x16_t a, uint8x16_t b) noexcept {
    uint16x8_t ua = vreinterpretq_u16_u8(a);
    uint16x8_t ub = vreinterpretq_u16_u8(b);
    uint32x4_t lo = vmull_u16(vget_low_u16(ua), vget_low_u16(ub));
    uint32x4_t hi = vmull_high_u16(ua, ub);
    return vreinterpretq_u8_u16(vuzp2q_u16(vreinterpretq_u16_u32(lo), vreinterpretq_u16_u32(hi)));
}

[[gnu::always_inline]] inline uint8x16_t pmulhw(uint8x16_t a, uint8x16_t b) noexcept {
    int16x8_t sa = vreinterpretq_s16_u8(a);
    int16x8_t sb = vreinterpretq_s16_u8(b);
    int32x4_t lo = vmull_s16(vget_low_s16(sa), vget_low_s16(sb));
    int32x4_t hi = vmull_high_s16(sa, sb);
    return vreinterpretq_u8_s16(vuzp2q_s16(vreinterpretq_s16_s32(lo), vreinterpretq_s16_s32(hi)));
}

[[gnu::always_inline]] inline uint8x16_t pmullw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vmulq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}

// Default: bit-exact SSSE3 pmulhrsw (wraps -32768*-32768 -> -32768).
// With RECOMP_FAST_PMULHRSW (SAI 2 non-negative Q15 domain): single SQRDMULH.
[[gnu::always_inline]] inline uint8x16_t pmulhrsw(uint8x16_t a, uint8x16_t b) noexcept {
    int16x8_t sa = vreinterpretq_s16_u8(a);
    int16x8_t sb = vreinterpretq_s16_u8(b);
#ifdef RECOMP_FAST_PMULHRSW
    return vreinterpretq_u8_s16(vqrdmulhq_s16(sa, sb));
#else
    int32x4_t lo = vmull_s16(vget_low_s16(sa), vget_low_s16(sb));
    int32x4_t hi = vmull_high_s16(sa, sb);
    int16x4_t rlo = vrshrn_n_s32(lo, 15);
    return vreinterpretq_u8_s16(vrshrn_high_n_s32(rlo, hi, 15));
#endif
}

// ============================================================================
// 4. Saturating Packs (packuswb / packssdw / packsswb / packusdw)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t packuswb(uint8x16_t a, uint8x16_t b) noexcept {
    uint8x8_t lo = vqmovun_s16(vreinterpretq_s16_u8(a));
    return vqmovun_high_s16(lo, vreinterpretq_s16_u8(b));
}

[[gnu::always_inline]] inline uint8x16_t packssdw(uint8x16_t a, uint8x16_t b) noexcept {
    int16x4_t lo = vqmovn_s32(vreinterpretq_s32_u8(a));
    return vreinterpretq_u8_s16(vqmovn_high_s32(lo, vreinterpretq_s32_u8(b)));
}

[[gnu::always_inline]] inline uint8x16_t packsswb(uint8x16_t a, uint8x16_t b) noexcept {
    int8x8_t lo = vqmovn_s16(vreinterpretq_s16_u8(a));
    return vreinterpretq_u8_s8(vqmovn_high_s16(lo, vreinterpretq_s16_u8(b)));
}

[[gnu::always_inline]] inline uint8x16_t packusdw(uint8x16_t a, uint8x16_t b) noexcept {
    uint16x4_t lo = vqmovun_s32(vreinterpretq_s32_u8(a));
    return vreinterpretq_u8_u16(vqmovun_high_s32(lo, vreinterpretq_s32_u8(b)));
}

// ============================================================================
// 5. Shuffles, Permutes & SAD (pshufb / pshuflw / pshufhw / pshufd / psadbw)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t pshufb(uint8x16_t a, uint8x16_t mask) noexcept {
    uint8x16_t idx = vandq_u8(mask, vdupq_n_u8(0x8Fu));
    return vqtbl1q_u8(a, idx);
}

[[gnu::always_inline]] inline uint8x16_t pshufb_clean_mask(uint8x16_t a, uint8x16_t clean_mask) noexcept {
    return vqtbl1q_u8(a, clean_mask);
}

[[gnu::always_inline]] inline uint8x16_t pshufb_rev32(uint8x16_t a) noexcept {
    return vrev32q_u8(a);
}

template <uint8_t Imm>
[[gnu::always_inline]] inline uint8x16_t pshuflw(uint8x16_t a) noexcept {
    uint16x8_t w = vreinterpretq_u16_u8(a);
    constexpr int i0 = (Imm >> 0) & 3;
    constexpr int i1 = (Imm >> 2) & 3;
    constexpr int i2 = (Imm >> 4) & 3;
    constexpr int i3 = (Imm >> 6) & 3;
    return vreinterpretq_u8_u16(__builtin_shufflevector(w, w, i0, i1, i2, i3, 4, 5, 6, 7));
}

template <uint8_t Imm>
[[gnu::always_inline]] inline uint8x16_t pshufhw(uint8x16_t a) noexcept {
    uint16x8_t w = vreinterpretq_u16_u8(a);
    constexpr int i4 = 4 + ((Imm >> 0) & 3);
    constexpr int i5 = 4 + ((Imm >> 2) & 3);
    constexpr int i6 = 4 + ((Imm >> 4) & 3);
    constexpr int i7 = 4 + ((Imm >> 6) & 3);
    return vreinterpretq_u8_u16(__builtin_shufflevector(w, w, 0, 1, 2, 3, i4, i5, i6, i7));
}

template <uint8_t Imm>
[[gnu::always_inline]] inline uint8x16_t pshufd(uint8x16_t a) noexcept {
    uint32x4_t d = vreinterpretq_u32_u8(a);
    constexpr int i0 = (Imm >> 0) & 3;
    constexpr int i1 = (Imm >> 2) & 3;
    constexpr int i2 = (Imm >> 4) & 3;
    constexpr int i3 = (Imm >> 6) & 3;
    return vreinterpretq_u8_u32(__builtin_shufflevector(d, d, i0, i1, i2, i3));
}

[[gnu::always_inline]] inline uint8x16_t psadbw(uint8x16_t a, uint8x16_t b) noexcept {
    uint8x16_t diff = vabdq_u8(a, b);
    uint16x8_t sum16 = vpaddlq_u8(diff);
    uint32x4_t sum32 = vpaddlq_u16(sum16);
    uint64x2_t sum64 = vpaddlq_u32(sum32);
    return vreinterpretq_u8_u64(sum64);
}

// ============================================================================
// 6. Scalar/Lane Moves, Extracts, Masks, and PTEST
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t movd_from_u32(uint32_t v) noexcept {
    return vreinterpretq_u8_u32(vsetq_lane_u32(v, vdupq_n_u32(0), 0));
}
[[gnu::always_inline]] inline uint32_t movd_to_u32(uint8x16_t a) noexcept {
    return vgetq_lane_u32(vreinterpretq_u32_u8(a), 0);
}
[[gnu::always_inline]] inline uint8x16_t movq_from_u64(uint64_t v) noexcept {
    return vreinterpretq_u8_u64(vsetq_lane_u64(v, vdupq_n_u64(0), 0));
}
[[gnu::always_inline]] inline uint64_t movq_to_u64(uint8x16_t a) noexcept {
    return vgetq_lane_u64(vreinterpretq_u64_u8(a), 0);
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint32_t pextrb(uint8x16_t a) noexcept {
    return static_cast<uint32_t>(vgetq_lane_u8(a, static_cast<int>(Imm & 15u)));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint32_t pextrw(uint8x16_t a) noexcept {
    return static_cast<uint32_t>(vgetq_lane_u16(vreinterpretq_u16_u8(a), static_cast<int>(Imm & 7u)));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint32_t pextrd(uint8x16_t a) noexcept {
    return vgetq_lane_u32(vreinterpretq_u32_u8(a), static_cast<int>(Imm & 3u));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint64_t pextrq(uint8x16_t a) noexcept {
    return vgetq_lane_u64(vreinterpretq_u64_u8(a), static_cast<int>(Imm & 1u));
}

[[gnu::always_inline]] inline uint32_t pmovmskb(uint8x16_t a) noexcept {
    static constexpr uint8_t kBitWeights[16] = {
        0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u,
        0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u,
    };
    uint8x16_t sign_mask = vreinterpretq_u8_s8(vshrq_n_s8(vreinterpretq_s8_u8(a), 7));
    uint8x16_t weighted = vandq_u8(sign_mask, vld1q_u8(kBitWeights));
    const uint32_t lo = static_cast<uint32_t>(vaddv_u8(vget_low_u8(weighted)));
    const uint32_t hi = static_cast<uint32_t>(vaddv_u8(vget_high_u8(weighted)));
    return lo | (hi << 8);
}

[[gnu::always_inline]] inline void eval_ptest_rf(uint64_t& rf, uint8x16_t a, uint8x16_t b,
                                                 uint64_t live) noexcept {
    if (live == 0) return;
    uint64_t f = 0;
    if (live & kZF) {
        if (vmaxvq_u32(vreinterpretq_u32_u8(vandq_u8(a, b))) == 0u) f |= kZF;
    }
    if (live & kCF) {
        if (vmaxvq_u32(vreinterpretq_u32_u8(vbicq_u8(b, a))) == 0u) f |= kCF;
    }
    rf = (rf & ~live) | (f & live) | 0x2ULL;
}

// ============================================================================
// 7. Shifts & Saturating Arithmetic / Averages
// ============================================================================
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psrlw_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 16)
        return vdupq_n_u8(0);
    else
        return vreinterpretq_u8_u16(vshrq_n_u16(vreinterpretq_u16_u8(a), Imm));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psraw_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 15)
        return vreinterpretq_u8_s16(vshrq_n_s16(vreinterpretq_s16_u8(a), 15));
    else
        return vreinterpretq_u8_s16(vshrq_n_s16(vreinterpretq_s16_u8(a), Imm));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psllw_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 16)
        return vdupq_n_u8(0);
    else
        return vreinterpretq_u8_u16(vshlq_n_u16(vreinterpretq_u16_u8(a), Imm));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psrld_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 32)
        return vdupq_n_u8(0);
    else
        return vreinterpretq_u8_u32(vshrq_n_u32(vreinterpretq_u32_u8(a), Imm));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psrad_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 31)
        return vreinterpretq_u8_s32(vshrq_n_s32(vreinterpretq_s32_u8(a), 31));
    else
        return vreinterpretq_u8_s32(vshrq_n_s32(vreinterpretq_s32_u8(a), Imm));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t pslld_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 32)
        return vdupq_n_u8(0);
    else
        return vreinterpretq_u8_u32(vshlq_n_u32(vreinterpretq_u32_u8(a), Imm));
}

[[gnu::always_inline]] inline uint8x16_t psrlw_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 16ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u16(vshlq_u16(vreinterpretq_u16_u8(a), vdupq_n_s16(-static_cast<int16_t>(cnt))));
}

[[gnu::always_inline]] inline uint8x16_t psraw_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 15ULL) return vreinterpretq_u8_s16(vshrq_n_s16(vreinterpretq_s16_u8(a), 15));
    return vreinterpretq_u8_s16(vshlq_s16(vreinterpretq_s16_u8(a), vdupq_n_s16(-static_cast<int16_t>(cnt))));
}

[[gnu::always_inline]] inline uint8x16_t psllw_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 16ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u16(vshlq_u16(vreinterpretq_u16_u8(a), vdupq_n_s16(static_cast<int16_t>(cnt))));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psrldq_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 16)
        return vdupq_n_u8(0);
    else
        return vextq_u8(a, vdupq_n_u8(0), Imm);
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t pslldq_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0)
        return a;
    else if constexpr (Imm >= 16)
        return vdupq_n_u8(0);
    else
        return vextq_u8(vdupq_n_u8(0), a, 16 - Imm);
}

[[gnu::always_inline]] inline uint8x16_t paddusw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vqaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t psubusw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vqsubq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t paddsw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s16(vqaddq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t psubsw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s16(vqsubq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pavgb(uint8x16_t a, uint8x16_t b) noexcept {
    return vrhaddq_u8(a, b);
}
[[gnu::always_inline]] inline uint8x16_t pavgw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u16(vrhaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
}

// ============================================================================
// 8. Extended Integer SIMD (Min/Max, 64-bit Shifts, Insert, Blend, Horizontal)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t pminsw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s16(vminq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pmaxsw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s16(vmaxq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t pminub(uint8x16_t a, uint8x16_t b) noexcept { return vminq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t pmaxub(uint8x16_t a, uint8x16_t b) noexcept { return vmaxq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t paddusb(uint8x16_t a, uint8x16_t b) noexcept { return vqaddq_u8(a, b); }
[[gnu::always_inline]] inline uint8x16_t psubusb(uint8x16_t a, uint8x16_t b) noexcept { return vqsubq_u8(a, b); }

[[gnu::always_inline]] inline uint8x16_t pmuludq(uint8x16_t a, uint8x16_t b) noexcept {
    uint32x4_t ua = vreinterpretq_u32_u8(a), ub = vreinterpretq_u32_u8(b);
    uint64_t r0 = static_cast<uint64_t>(vgetq_lane_u32(ua, 0)) * static_cast<uint64_t>(vgetq_lane_u32(ub, 0));
    uint64_t r1 = static_cast<uint64_t>(vgetq_lane_u32(ua, 2)) * static_cast<uint64_t>(vgetq_lane_u32(ub, 2));
    uint64x2_t res = vsetq_lane_u64(r1, vdupq_n_u64(r0), 1);
    return vreinterpretq_u8_u64(res);
}

[[gnu::always_inline]] inline uint8x16_t phaddw(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s16(vpaddq_s16(vreinterpretq_s16_u8(a), vreinterpretq_s16_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t phaddd(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_s32(vpaddq_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
}
[[gnu::always_inline]] inline uint8x16_t psignd(uint8x16_t a, uint8x16_t b) noexcept {
    int32x4_t sa = vreinterpretq_s32_u8(a), sb = vreinterpretq_s32_u8(b);
    uint32x4_t neg_m = vcltzq_s32(sb);
    uint32x4_t zero_m = vceqzq_s32(sb);
    int32x4_t res = vbslq_s32(neg_m, vnegq_s32(sa), sa);
    res = vbslq_s32(zero_m, vdupq_n_s32(0), res);
    return vreinterpretq_u8_s32(res);
}
[[gnu::always_inline]] inline uint8x16_t pmovzxbd(uint8x16_t a) noexcept {
    uint16x8_t w = vmovl_u8(vget_low_u8(a));
    return vreinterpretq_u8_u32(vmovl_u16(vget_low_u16(w)));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psrlq_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0) return a;
    else if constexpr (Imm >= 64) return vdupq_n_u8(0);
    else return vreinterpretq_u8_u64(vshrq_n_u64(vreinterpretq_u64_u8(a), Imm));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t psllq_imm(uint8x16_t a) noexcept {
    if constexpr (Imm == 0) return a;
    else if constexpr (Imm >= 64) return vdupq_n_u8(0);
    else return vreinterpretq_u8_u64(vshlq_n_u64(vreinterpretq_u64_u8(a), Imm));
}
[[gnu::always_inline]] inline uint8x16_t psrld_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 32ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u32(vshlq_u32(vreinterpretq_u32_u8(a), vdupq_n_s32(-static_cast<int32_t>(cnt))));
}
[[gnu::always_inline]] inline uint8x16_t psrad_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 31ULL) return vreinterpretq_u8_s32(vshrq_n_s32(vreinterpretq_s32_u8(a), 31));
    return vreinterpretq_u8_s32(vshlq_s32(vreinterpretq_s32_u8(a), vdupq_n_s32(-static_cast<int32_t>(cnt))));
}
[[gnu::always_inline]] inline uint8x16_t pslld_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 32ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u32(vshlq_u32(vreinterpretq_u32_u8(a), vdupq_n_s32(static_cast<int32_t>(cnt))));
}
[[gnu::always_inline]] inline uint8x16_t psrlq_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 64ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u64(vshlq_u64(vreinterpretq_u64_u8(a), vdupq_n_s64(-static_cast<int64_t>(cnt))));
}
[[gnu::always_inline]] inline uint8x16_t psllq_var(uint8x16_t a, uint8x16_t cnt_xmm) noexcept {
    uint64_t cnt = vgetq_lane_u64(vreinterpretq_u64_u8(cnt_xmm), 0);
    if (cnt >= 64ULL) return vdupq_n_u8(0);
    return vreinterpretq_u8_u64(vshlq_u64(vreinterpretq_u64_u8(a), vdupq_n_s64(static_cast<int64_t>(cnt))));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t pinsrw(uint8x16_t a, uint32_t val) noexcept {
    return vreinterpretq_u8_u16(vsetq_lane_u16(static_cast<uint16_t>(val), vreinterpretq_u16_u8(a), static_cast<int>(Imm & 7u)));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t pinsrd(uint8x16_t a, uint32_t val) noexcept {
    return vreinterpretq_u8_u32(vsetq_lane_u32(val, vreinterpretq_u32_u8(a), static_cast<int>(Imm & 3u)));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t pblendw(uint8x16_t a, uint8x16_t b) noexcept {
    alignas(16) uint16_t sa[8], sb[8], out[8];
    vst1q_u16(sa, vreinterpretq_u16_u8(a));
    vst1q_u16(sb, vreinterpretq_u16_u8(b));
    for (int i = 0; i < 8; ++i) out[i] = ((Imm >> i) & 1u) ? sb[i] : sa[i];
    return vreinterpretq_u8_u16(vld1q_u16(out));
}

// ============================================================================
// 9. SSE / SSE2 Scalar & Packed Floating-Point (ss / sd / ps / pd) & Converts
// ============================================================================
[[gnu::always_inline]] inline double lane0_f64(uint8x16_t a) noexcept {
    return vgetq_lane_f64(vreinterpretq_f64_u8(a), 0);
}
[[gnu::always_inline]] inline uint8x16_t set_lane0_f64(uint8x16_t a, double v) noexcept {
    return vreinterpretq_u8_f64(vsetq_lane_f64(v, vreinterpretq_f64_u8(a), 0));
}
[[gnu::always_inline]] inline float lane0_f32(uint8x16_t a) noexcept {
    return vgetq_lane_f32(vreinterpretq_f32_u8(a), 0);
}
[[gnu::always_inline]] inline uint8x16_t set_lane0_f32(uint8x16_t a, float v) noexcept {
    return vreinterpretq_u8_f32(vsetq_lane_f32(v, vreinterpretq_f32_u8(a), 0));
}

[[gnu::always_inline]] inline uint8x16_t addsd(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f64(a, lane0_f64(a) + lane0_f64(b)); }
[[gnu::always_inline]] inline uint8x16_t subsd(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f64(a, lane0_f64(a) - lane0_f64(b)); }
[[gnu::always_inline]] inline uint8x16_t mulsd(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f64(a, lane0_f64(a) * lane0_f64(b)); }
[[gnu::always_inline]] inline uint8x16_t divsd(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f64(a, lane0_f64(a) / lane0_f64(b)); }
[[gnu::always_inline]] inline uint8x16_t sqrtsd(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f64(a, std::sqrt(lane0_f64(b))); }
[[gnu::always_inline]] inline uint8x16_t minsd(uint8x16_t a, uint8x16_t b) noexcept {
    const double x = lane0_f64(a), y = lane0_f64(b);
    return set_lane0_f64(a, (x < y) ? x : y);
}
[[gnu::always_inline]] inline uint8x16_t maxsd(uint8x16_t a, uint8x16_t b) noexcept {
    const double x = lane0_f64(a), y = lane0_f64(b);
    return set_lane0_f64(a, (x > y) ? x : y);
}

[[gnu::always_inline]] inline uint8x16_t addss(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f32(a, lane0_f32(a) + lane0_f32(b)); }
[[gnu::always_inline]] inline uint8x16_t subss(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f32(a, lane0_f32(a) - lane0_f32(b)); }
[[gnu::always_inline]] inline uint8x16_t mulss(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f32(a, lane0_f32(a) * lane0_f32(b)); }
[[gnu::always_inline]] inline uint8x16_t divss(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f32(a, lane0_f32(a) / lane0_f32(b)); }
[[gnu::always_inline]] inline uint8x16_t sqrtss(uint8x16_t a, uint8x16_t b) noexcept { return set_lane0_f32(a, std::sqrt(lane0_f32(b))); }
[[gnu::always_inline]] inline uint8x16_t minss(uint8x16_t a, uint8x16_t b) noexcept {
    const float x = lane0_f32(a), y = lane0_f32(b);
    return set_lane0_f32(a, (x < y) ? x : y);
}
[[gnu::always_inline]] inline uint8x16_t maxss(uint8x16_t a, uint8x16_t b) noexcept {
    const float x = lane0_f32(a), y = lane0_f32(b);
    return set_lane0_f32(a, (x > y) ? x : y);
}

[[gnu::always_inline]] inline void eval_comisd_rf(uint64_t& rf, uint8x16_t a, uint8x16_t b, uint64_t live) noexcept {
    if (live == 0) return;
    const double x = lane0_f64(a), y = lane0_f64(b);
    uint64_t f = 0;
    if (std::isnan(x) || std::isnan(y)) f = kZF | kPF | kCF;
    else if (x == y) f = kZF;
    else if (x < y) f = kCF;
    rf = (rf & ~kAllArithFlags) | f | 0x2ULL;
}
[[gnu::always_inline]] inline void eval_comiss_rf(uint64_t& rf, uint8x16_t a, uint8x16_t b, uint64_t live) noexcept {
    if (live == 0) return;
    const float x = lane0_f32(a), y = lane0_f32(b);
    uint64_t f = 0;
    if (std::isnan(x) || std::isnan(y)) f = kZF | kPF | kCF;
    else if (x == y) f = kZF;
    else if (x < y) f = kCF;
    rf = (rf & ~kAllArithFlags) | f | 0x2ULL;
}

template <uint32_t Pred>
[[gnu::always_inline]] inline bool fp_cmp_pred(double x, double y) noexcept {
    if constexpr (Pred == 0) return x == y;
    else if constexpr (Pred == 1) return x < y;
    else if constexpr (Pred == 2) return x <= y;
    else if constexpr (Pred == 3) return std::isnan(x) || std::isnan(y);
    else if constexpr (Pred == 4) return !(x == y);
    else if constexpr (Pred == 5) return !(x < y);
    else if constexpr (Pred == 6) return !(x <= y);
    else return !std::isnan(x) && !std::isnan(y);
}
template <uint32_t Pred>
[[gnu::always_inline]] inline uint8x16_t cmpsd_imm(uint8x16_t a, uint8x16_t b) noexcept {
    const uint64_t mask = fp_cmp_pred<Pred & 7u>(lane0_f64(a), lane0_f64(b)) ? ~0ULL : 0ULL;
    return vreinterpretq_u8_u64(vsetq_lane_u64(mask, vreinterpretq_u64_u8(a), 0));
}
template <uint32_t Pred>
[[gnu::always_inline]] inline uint8x16_t cmppd_imm(uint8x16_t a, uint8x16_t b) noexcept {
    float64x2_t fa = vreinterpretq_f64_u8(a), fb = vreinterpretq_f64_u8(b);
    const uint64_t m0 = fp_cmp_pred<Pred & 7u>(vgetq_lane_f64(fa, 0), vgetq_lane_f64(fb, 0)) ? ~0ULL : 0ULL;
    const uint64_t m1 = fp_cmp_pred<Pred & 7u>(vgetq_lane_f64(fa, 1), vgetq_lane_f64(fb, 1)) ? ~0ULL : 0ULL;
    return vreinterpretq_u8_u64(vsetq_lane_u64(m1, vdupq_n_u64(m0), 1));
}
template <uint32_t Pred>
[[gnu::always_inline]] inline uint8x16_t cmpps_imm(uint8x16_t a, uint8x16_t b) noexcept {
    alignas(16) float fa[4], fb[4];
    alignas(16) uint32_t out[4];
    vst1q_f32(fa, vreinterpretq_f32_u8(a));
    vst1q_f32(fb, vreinterpretq_f32_u8(b));
    for (int i = 0; i < 4; ++i) out[i] = fp_cmp_pred<Pred & 7u>(fa[i], fb[i]) ? ~0u : 0u;
    return vreinterpretq_u8_u32(vld1q_u32(out));
}

[[gnu::always_inline]] inline uint8x16_t addps(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f32(vaddq_f32(vreinterpretq_f32_u8(a), vreinterpretq_f32_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t subps(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f32(vsubq_f32(vreinterpretq_f32_u8(a), vreinterpretq_f32_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t mulps(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f32(vmulq_f32(vreinterpretq_f32_u8(a), vreinterpretq_f32_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t divps(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f32(vdivq_f32(vreinterpretq_f32_u8(a), vreinterpretq_f32_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t sqrtps(uint8x16_t a) noexcept { return vreinterpretq_u8_f32(vsqrtq_f32(vreinterpretq_f32_u8(a))); }
[[gnu::always_inline]] inline uint8x16_t rcpps(uint8x16_t a) noexcept { return vreinterpretq_u8_f32(vdivq_f32(vdupq_n_f32(1.0f), vreinterpretq_f32_u8(a))); }
[[gnu::always_inline]] inline uint8x16_t rsqrtps(uint8x16_t a) noexcept { return vreinterpretq_u8_f32(vdivq_f32(vdupq_n_f32(1.0f), vsqrtq_f32(vreinterpretq_f32_u8(a)))); }
[[gnu::always_inline]] inline uint8x16_t haddps(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f32(vpaddq_f32(vreinterpretq_f32_u8(a), vreinterpretq_f32_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t minps(uint8x16_t a, uint8x16_t b) noexcept {
    float32x4_t fa = vreinterpretq_f32_u8(a), fb = vreinterpretq_f32_u8(b);
    return vreinterpretq_u8_f32(vbslq_f32(vcltq_f32(fa, fb), fa, fb));
}
[[gnu::always_inline]] inline uint8x16_t maxps(uint8x16_t a, uint8x16_t b) noexcept {
    float32x4_t fa = vreinterpretq_f32_u8(a), fb = vreinterpretq_f32_u8(b);
    return vreinterpretq_u8_f32(vbslq_f32(vcgtq_f32(fa, fb), fa, fb));
}

[[gnu::always_inline]] inline uint8x16_t addpd(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f64(vaddq_f64(vreinterpretq_f64_u8(a), vreinterpretq_f64_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t subpd(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f64(vsubq_f64(vreinterpretq_f64_u8(a), vreinterpretq_f64_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t mulpd(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f64(vmulq_f64(vreinterpretq_f64_u8(a), vreinterpretq_f64_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t divpd(uint8x16_t a, uint8x16_t b) noexcept { return vreinterpretq_u8_f64(vdivq_f64(vreinterpretq_f64_u8(a), vreinterpretq_f64_u8(b))); }
[[gnu::always_inline]] inline uint8x16_t minpd(uint8x16_t a, uint8x16_t b) noexcept {
    float64x2_t fa = vreinterpretq_f64_u8(a), fb = vreinterpretq_f64_u8(b);
    return vreinterpretq_u8_f64(vbslq_f64(vcltq_f64(fa, fb), fa, fb));
}
[[gnu::always_inline]] inline uint8x16_t maxpd(uint8x16_t a, uint8x16_t b) noexcept {
    float64x2_t fa = vreinterpretq_f64_u8(a), fb = vreinterpretq_f64_u8(b);
    return vreinterpretq_u8_f64(vbslq_f64(vcgtq_f64(fa, fb), fa, fb));
}

template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t shufps(uint8x16_t a, uint8x16_t b) noexcept {
    uint32x4_t ua = vreinterpretq_u32_u8(a), ub = vreinterpretq_u32_u8(b);
    alignas(16) uint32_t out[4] = {
        vgetq_lane_u32(ua, static_cast<int>(Imm & 3u)),
        vgetq_lane_u32(ua, static_cast<int>((Imm >> 2) & 3u)),
        vgetq_lane_u32(ub, static_cast<int>((Imm >> 4) & 3u)),
        vgetq_lane_u32(ub, static_cast<int>((Imm >> 6) & 3u)),
    };
    return vreinterpretq_u8_u32(vld1q_u32(out));
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint8x16_t shufpd(uint8x16_t a, uint8x16_t b) noexcept {
    uint64x2_t ua = vreinterpretq_u64_u8(a), ub = vreinterpretq_u64_u8(b);
    const uint64_t lo = vgetq_lane_u64(ua, static_cast<int>(Imm & 1u));
    const uint64_t hi = vgetq_lane_u64(ub, static_cast<int>((Imm >> 1) & 1u));
    return vreinterpretq_u8_u64(vsetq_lane_u64(hi, vdupq_n_u64(lo), 1));
}
[[gnu::always_inline]] inline uint8x16_t movlhps(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vsetq_lane_u64(vgetq_lane_u64(vreinterpretq_u64_u8(b), 0), vreinterpretq_u64_u8(a), 1));
}
[[gnu::always_inline]] inline uint8x16_t movhlps(uint8x16_t a, uint8x16_t b) noexcept {
    return vreinterpretq_u8_u64(vsetq_lane_u64(vgetq_lane_u64(vreinterpretq_u64_u8(b), 1), vreinterpretq_u64_u8(a), 0));
}
[[gnu::always_inline]] inline uint32_t movmskps(uint8x16_t a) noexcept {
    uint32x4_t u = vreinterpretq_u32_u8(a);
    return ((vgetq_lane_u32(u, 0) >> 31) << 0) | ((vgetq_lane_u32(u, 1) >> 31) << 1) |
           ((vgetq_lane_u32(u, 2) >> 31) << 2) | ((vgetq_lane_u32(u, 3) >> 31) << 3);
}
[[gnu::always_inline]] inline uint32_t movmskpd(uint8x16_t a) noexcept {
    uint64x2_t u = vreinterpretq_u64_u8(a);
    return static_cast<uint32_t>(((vgetq_lane_u64(u, 0) >> 63) << 0) | ((vgetq_lane_u64(u, 1) >> 63) << 1));
}

// Conversions
[[gnu::always_inline]] inline uint8x16_t cvtdq2pd(uint8x16_t a) noexcept {
    int32x2_t lo = vget_low_s32(vreinterpretq_s32_u8(a));
    return vreinterpretq_u8_f64(vcvtq_f64_s64(vmovl_s32(lo)));
}
[[gnu::always_inline]] inline uint8x16_t cvtps2pd(uint8x16_t a) noexcept {
    return vreinterpretq_u8_f64(vcvt_f64_f32(vget_low_f32(vreinterpretq_f32_u8(a))));
}
[[gnu::always_inline]] inline uint8x16_t cvtdq2ps(uint8x16_t a) noexcept {
    return vreinterpretq_u8_f32(vcvtq_f32_s32(vreinterpretq_s32_u8(a)));
}
[[gnu::always_inline]] inline uint8x16_t cvtpd2ps(uint8x16_t a) noexcept {
    float32x2_t lo = vcvt_f32_f64(vreinterpretq_f64_u8(a));
    return vreinterpretq_u8_f32(vcombine_f32(lo, vdup_n_f32(0.0f)));
}
[[gnu::always_inline]] inline uint8x16_t cvtsd2ss(uint8x16_t a, uint8x16_t b) noexcept {
    return set_lane0_f32(a, static_cast<float>(lane0_f64(b)));
}
[[gnu::always_inline]] inline uint8x16_t cvtss2sd(uint8x16_t a, uint8x16_t b) noexcept {
    return set_lane0_f64(a, static_cast<double>(lane0_f32(b)));
}
[[gnu::always_inline]] inline uint8x16_t cvtsi2sd(uint8x16_t a, int64_t v) noexcept {
    return set_lane0_f64(a, static_cast<double>(v));
}
[[gnu::always_inline]] inline uint8x16_t cvtsi2ss(uint8x16_t a, int64_t v) noexcept {
    return set_lane0_f32(a, static_cast<float>(v));
}
template <typename S>
[[gnu::always_inline]] inline S cvttsd2si(uint8x16_t a) noexcept { return static_cast<S>(lane0_f64(a)); }
template <typename S>
[[gnu::always_inline]] inline S cvtsd2si(uint8x16_t a) noexcept { return static_cast<S>(std::nearbyint(lane0_f64(a))); }
template <typename S>
[[gnu::always_inline]] inline S cvttss2si(uint8x16_t a) noexcept { return static_cast<S>(lane0_f32(a)); }
template <typename S>
[[gnu::always_inline]] inline S cvtss2si(uint8x16_t a) noexcept { return static_cast<S>(std::nearbyint(lane0_f32(a))); }
[[gnu::always_inline]] inline uint8x16_t cvtps2dq(uint8x16_t a) noexcept {
    return vreinterpretq_u8_s32(vcvtnq_s32_f32(vreinterpretq_f32_u8(a)));
}
[[gnu::always_inline]] inline uint8x16_t cvttps2dq(uint8x16_t a) noexcept {
    return vreinterpretq_u8_s32(vcvtq_s32_f32(vreinterpretq_f32_u8(a)));
}
[[gnu::always_inline]] inline uint8x16_t cvtpd2dq(uint8x16_t a) noexcept {
    int32x2_t lo = vmovn_s64(vcvtnq_s64_f64(vreinterpretq_f64_u8(a)));
    return vreinterpretq_u8_s32(vcombine_s32(lo, vdup_n_s32(0)));
}
[[gnu::always_inline]] inline uint8x16_t cvttpd2dq(uint8x16_t a) noexcept {
    int32x2_t lo = vmovn_s64(vcvtq_s64_f64(vreinterpretq_f64_u8(a)));
    return vreinterpretq_u8_s32(vcombine_s32(lo, vdup_n_s32(0)));
}

// ============================================================================
// 10. 64-bit MMX Width-Specific Helpers (SAI 2 hand-written MMX+SSE2 kernels)
// ============================================================================
[[gnu::always_inline]] inline uint64_t mm_packssdw(uint64_t a, uint64_t b) noexcept {
    int32x4_t ab = vcombine_s32(vreinterpret_s32_u64(vcreate_u64(a)), vreinterpret_s32_u64(vcreate_u64(b)));
    return vget_lane_u64(vreinterpret_u64_s16(vqmovn_s32(ab)), 0);
}
[[gnu::always_inline]] inline uint64_t mm_packuswb(uint64_t a, uint64_t b) noexcept {
    int16x8_t ab = vcombine_s16(vreinterpret_s16_u64(vcreate_u64(a)), vreinterpret_s16_u64(vcreate_u64(b)));
    return vget_lane_u64(vreinterpret_u64_u8(vqmovun_s16(ab)), 0);
}
[[gnu::always_inline]] inline uint64_t mm_punpckhwd(uint64_t a, uint64_t b) noexcept {
    uint16x4_t ua = vreinterpret_u16_u64(vcreate_u64(a));
    uint16x4_t ub = vreinterpret_u16_u64(vcreate_u64(b));
    return vget_lane_u64(vreinterpret_u64_u16(vzip2_u16(ua, ub)), 0);
}
[[gnu::always_inline]] inline uint32_t mm_pmovmskb(uint64_t a) noexcept {
    return pmovmskb(movq_from_u64(a)) & 0xFFu;
}
template <uint32_t Imm>
[[gnu::always_inline]] inline uint64_t mm_pshufw(uint64_t a) noexcept {
    return movq_to_u64(pshuflw<Imm>(movq_from_u64(a)));
}

} // namespace recomp::simd
#endif
