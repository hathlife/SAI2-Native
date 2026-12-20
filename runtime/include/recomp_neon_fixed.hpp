#pragma once

#include "recomp_helpers.hpp"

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

} // namespace recomp::simd
#endif
