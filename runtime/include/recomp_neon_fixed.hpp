#pragma once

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

// ============================================================================
// 2. Fixed-point Multiply & Multiply-Add (pmaddwd / pmulhuw / pmulhw / pmullw / pmulhrsw)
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
// 3. Saturating Packs (packuswb / packssdw / packsswb / packusdw)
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
// 4. Byte Shuffle & SAD (pshufb / psadbw)
// ============================================================================
[[gnu::always_inline]] inline uint8x16_t pshufb(uint8x16_t a, uint8x16_t mask) noexcept {
    uint8x16_t idx = vandq_u8(mask, vdupq_n_u8(0x8Fu));
    return vqtbl1q_u8(a, idx);
}

[[gnu::always_inline]] inline uint8x16_t pshufb_clean_mask(uint8x16_t a, uint8x16_t clean_mask) noexcept {
    return vqtbl1q_u8(a, clean_mask);
}

[[gnu::always_inline]] inline uint8x16_t psadbw(uint8x16_t a, uint8x16_t b) noexcept {
    uint8x16_t diff = vabdq_u8(a, b);
    uint16x8_t sum16 = vpaddlq_u8(diff);
    uint32x4_t sum32 = vpaddlq_u16(sum16);
    uint64x2_t sum64 = vpaddlq_u32(sum32);
    return vreinterpretq_u8_u64(sum64);
}

// ============================================================================
// 5. Shifts & Saturating Arithmetic / Averages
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
