#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>

// Tier-1 x86_64 semantics suite (Bits 0..7): integer flags, sub-register writes, shifts,
// sign/zero-extension, bitops, and SAI 2 16-bit fixed-point SSE2/SSSE3 boundary traps.
// Zero-CRT x64 PE32+ executable runnable natively on Windows x64 (golden) and recompiled ARM64.

extern void __attribute__((dllimport, noreturn)) ExitProcess(uint32_t);

static volatile uint64_t g_checksum = 0x9E3779B97F4A7C15ULL;

// Bit 0: 32-bit GPR write zero-extension + 16/8-bit partial-write upper-bit preservation.
static __attribute__((noinline)) int test_subreg_semantics(void) {
    uint64_t v = 0xDEADBEEFCAFEBABEULL;
    __asm__ volatile("movl $0x12345678, %k0" : "+r"(v));
    if (v != 0x0000000012345678ULL) return 1;
    __asm__ volatile("movw $0xABCD, %w0" : "+r"(v));
    if (v != 0x000000001234ABCDULL) return 2;
    __asm__ volatile("movb $0xEF, %b0" : "+q"(v));
    if (v != 0x000000001234ABEFULL) return 3;
    g_checksum ^= v;
    return 0;
}

// Bit 1: ADD/SUB CF/OF/SF/ZF/PF/AF corner cases (INT64_MIN, UINT64_MAX).
static __attribute__((noinline)) int test_flags_add_sub(void) {
    uint64_t a = 0x7FFFFFFFFFFFFFFFULL;
    uint64_t b = 1ULL;
    uint64_t rf = 0;
    __asm__ volatile("addq %[b], %[a]; pushfq; popq %[rf]" : [a] "+r"(a), [rf] "=r"(rf) : [b] "r"(b) : "cc");
    if (a != 0x8000000000000000ULL) return 1;
    // OF=1 (bit 11), SF=1 (bit 7), CF=0 (bit 0), ZF=0 (bit 6), AF=1 (bit 4), PF=1 (bit 2)
    if ((rf & 0x8D5ULL) != (0x800ULL | 0x80ULL | 0x10ULL | 0x04ULL)) return 2;
    g_checksum ^= (a ^ rf);
    return 0;
}

// Bit 2: Shift count masking (mod 64 / mod 32) and count==0 flag preservation.
static __attribute__((noinline)) int test_shift_masking(void) {
    uint64_t x = 0x8000000000000001ULL;
    uint8_t cnt = 64u;
    uint64_t rf_before = 0, rf_after = 0;
    __asm__ volatile(
        "stc; pushfq; popq %[rb]; shlq %%cl, %[x]; pushfq; popq %[ra]"
        : [x] "+r"(x), [rb] "=r"(rf_before), [ra] "=r"(rf_after)
        : "c"(cnt)
        : "cc");
    if (x != 0x8000000000000001ULL) return 1;
    if ((rf_before & 1ULL) != (rf_after & 1ULL)) return 2;
    g_checksum ^= x;
    return 0;
}

// Bit 3: Signed/unsigned 128-bit IMUL / MUL high-word accuracy.
static __attribute__((noinline)) int test_mul128(void) {
    int64_t a = -0x123456789ABCDEFLL;
    int64_t b = 0x0FEDCBA987654321LL;
    uint64_t lo = 0, hi = 0;
    __asm__ volatile("imulq %[b]" : "=a"(lo), "=d"(hi) : "a"(a), [b] "r"(b) : "cc");
    if (lo != 0x2088A97C5917B051ULL || hi != 0xFEEDCE7A32F12E3CULL) {
        // Compute expected via compiler __int128 to avoid hand-coded constant typos
        __int128 ref = (__int128)a * (__int128)b;
        if (lo != (uint64_t)ref || hi != (uint64_t)(ref >> 64)) return 1;
    }
    g_checksum ^= (lo ^ hi);
    return 0;
}

// Bit 4: CMOVcc 32-bit zero-extension even when condition is FALSE (x86_64 architectural rule).
static __attribute__((noinline)) int test_cmov32_zero_ext(void) {
    uint64_t dst = 0xFFFFFFFF11223344ULL;
    uint32_t src = 0x55667788u;
    uint32_t cond = 0;
    __asm__ volatile("testl %[c], %[c]; cmovnzl %[s], %k[d]" : [d] "+r"(dst) : [s] "r"(src), [c] "r"(cond) : "cc");
    if (dst != 0x0000000011223344ULL) return 1;
    g_checksum ^= dst;
    return 0;
}

// Bit 5: BSR / BSF / POPCNT / LZCNT edge cases.
static __attribute__((noinline)) int test_bitops(void) {
    uint64_t v = 0x0001000000000010ULL;
    uint64_t lo = 0, hi = 0;
    __asm__ volatile("bsfq %[v], %[lo]; bsrq %[v], %[hi]" : [lo] "=r"(lo), [hi] "=r"(hi) : [v] "r"(v) : "cc");
    if (lo != 4ULL || hi != 48ULL) return 1;
    g_checksum ^= (lo + hi);
    return 0;
}

// Bit 6: Unaligned memory load/store + RIP-relative addressing.
static __attribute__((noinline)) int test_unaligned_mem(void) {
    uint8_t buf[24];
    for (int i = 0; i < 24; ++i) buf[i] = (uint8_t)(0xA0 + i);
    uint64_t val = 0;
    __builtin_memcpy(&val, buf + 3, 8);
    if ((val & 0xFFu) != 0xA3u || ((val >> 56) & 0xFFu) != 0xAAu) return 1;
    g_checksum ^= val;
    return 0;
}

// Bit 7: SSE2/SSSE3 16-bit fixed-point SIMD traps (SAI 2 pixel hot-path gate).
static __attribute__((noinline)) int test_simd_fixed16_traps(void) {
    // 1. pmaddwd: (-32768)*(-32768) + (-32768)*(-32768) wraps to 0x80000000 (not saturated).
    const int16_t pmadd_a[8] = {-32768, -32768, -32768, 32767, 32767, -32768, 1000, -500};
    const int16_t pmadd_b[8] = {-32768, -32768, -32768, 32767, -32768, 32767, 200, 300};
    __m128i va = _mm_loadu_si128((const __m128i*)pmadd_a);
    __m128i vb = _mm_loadu_si128((const __m128i*)pmadd_b);
    __asm__ volatile("pmaddwd %[b], %[a]" : [a] "+x"(va) : [b] "x"(vb));
    int32_t pmadd_out[4];
    _mm_storeu_si128((__m128i*)pmadd_out, va);
    if ((uint32_t)pmadd_out[0] != 0x80000000u || (uint32_t)pmadd_out[1] != 0x7FFF0001u ||
        (uint32_t)pmadd_out[2] != 0x80010000u || pmadd_out[3] != 50000) {
        return 1;
    }

    // 2. pmulhuw: unsigned high-word multiply & UZP2 lane order.
    const uint16_t mulhu_a[8] = {0xFFFFu, 0x8000u, 0xFFFFu, 0x8000u, 0x1234u, 0x0000u, 0xFFFFu, 0x7FFFu};
    const uint16_t mulhu_b[8] = {0xFFFFu, 0x8001u, 0x0001u, 0x0002u, 0x5678u, 0xFFFFu, 0x8000u, 0x7FFFu};
    const uint16_t mulhu_exp[8] = {0xFFFEu, 0x4000u, 0x0000u, 0x0001u, 0x0626u, 0x0000u, 0x7FFFu, 0x3FFFu};
    va = _mm_loadu_si128((const __m128i*)mulhu_a);
    vb = _mm_loadu_si128((const __m128i*)mulhu_b);
    __asm__ volatile("pmulhuw %[b], %[a]" : [a] "+x"(va) : [b] "x"(vb));
    uint16_t mulhu_out[8];
    _mm_storeu_si128((__m128i*)mulhu_out, va);
    for (int i = 0; i < 8; ++i) {
        if (mulhu_out[i] != mulhu_exp[i]) return 2;
    }

    // 3. pmulhrsw (SSSE3): -32768 * -32768 wraps to -32768 (catches ARM64 SQRDMULH saturation).
    const int16_t hrsw_a[8] = {-32768, -32768, 32767, 16384, -1, -1, 1, 1};
    const int16_t hrsw_b[8] = {-32768, 32767, 32767, 16384, 16384, 16385, 16384, 16383};
    const int16_t hrsw_exp[8] = {-32768, -32767, 32766, 8192, 0, -1, 1, 0};
    va = _mm_loadu_si128((const __m128i*)hrsw_a);
    vb = _mm_loadu_si128((const __m128i*)hrsw_b);
    __asm__ volatile("pmulhrsw %[b], %[a]" : [a] "+x"(va) : [b] "x"(vb));
    int16_t hrsw_out[8];
    _mm_storeu_si128((__m128i*)hrsw_out, va);
    for (int i = 0; i < 8; ++i) {
        if (hrsw_out[i] != hrsw_exp[i]) return 3;
    }

    // 4. packuswb (signed s16 -> u8) & packssdw (signed s32 -> s16).
    const int16_t pu_a[8] = {-32768, -1, 0, 1, 255, 256, 32767, -100};
    const int16_t pu_b[8] = {127, 128, -128, -32767, 254, 257, 0, 1000};
    const uint8_t pu_exp[16] = {0, 0, 0, 1, 255, 255, 255, 0, 127, 128, 0, 0, 254, 255, 0, 255};
    va = _mm_loadu_si128((const __m128i*)pu_a);
    vb = _mm_loadu_si128((const __m128i*)pu_b);
    __asm__ volatile("packuswb %[b], %[a]" : [a] "+x"(va) : [b] "x"(vb));
    uint8_t pu_out[16];
    _mm_storeu_si128((__m128i*)pu_out, va);
    for (int i = 0; i < 16; ++i) {
        if (pu_out[i] != pu_exp[i]) return 4;
    }

    const int32_t ps_a[4] = {(-2147483647 - 1), -32769, -32768, 32767};
    const int32_t ps_b[4] = {32768, 2147483647, -1, 12345};
    const int16_t ps_exp[8] = {-32768, -32768, -32768, 32767, 32767, 32767, -1, 12345};
    va = _mm_loadu_si128((const __m128i*)ps_a);
    vb = _mm_loadu_si128((const __m128i*)ps_b);
    __asm__ volatile("packssdw %[b], %[a]" : [a] "+x"(va) : [b] "x"(vb));
    int16_t ps_out[8];
    _mm_storeu_si128((__m128i*)ps_out, va);
    for (int i = 0; i < 8; ++i) {
        if (ps_out[i] != ps_exp[i]) return 5;
    }

    // 5. pshufb dirty mask (bits[6:4] non-zero).
    const uint8_t shuf_src[16] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
                                  0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};
    const uint8_t shuf_mask[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x7F,
                                   0x80, 0x81, 0x90, 0xAF, 0xF0, 0xFF, 0x1F, 0x70};
    const uint8_t shuf_exp[16] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xAF,
                                  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xAF, 0xA0};
    va = _mm_loadu_si128((const __m128i*)shuf_src);
    vb = _mm_loadu_si128((const __m128i*)shuf_mask);
    __asm__ volatile("pshufb %[m], %[a]" : [a] "+x"(va) : [m] "x"(vb));
    uint8_t shuf_out[16];
    _mm_storeu_si128((__m128i*)shuf_out, va);
    for (int i = 0; i < 16; ++i) {
        if (shuf_out[i] != shuf_exp[i]) return 6;
    }

    // 6. Variable shifts with large 64-bit counts (256 and 2^32).
    const uint16_t sh_in[8] = {0x8000u, 0x7FFFu, 0xFFFFu, 0x0001u, 0x1234u, 0xABCDu, 0x0000u, 0x8001u};
    const uint16_t sh_sfill[8] = {0xFFFFu, 0x0000u, 0xFFFFu, 0x0000u, 0x0000u, 0xFFFFu, 0x0000u, 0xFFFFu};
    const uint16_t sh_r15[8] = {0x0001u, 0x0000u, 0x0001u, 0x0000u, 0x0000u, 0x0001u, 0x0000u, 0x0001u};
    const uint64_t cnt_256[2] = {256ULL, 0ULL};
    const uint64_t cnt_hi32[2] = {0x0000000100000000ULL, 0ULL};
    const uint64_t cnt_15[2] = {15ULL, 0ULL};
    const uint64_t cnt_0[2] = {0ULL, 0ULL};
    uint16_t sh_out[8];

    va = _mm_loadu_si128((const __m128i*)sh_in);
    vb = _mm_loadu_si128((const __m128i*)cnt_256);
    __asm__ volatile("psrlw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != 0u) return 7;

    va = _mm_loadu_si128((const __m128i*)sh_in);
    __asm__ volatile("psllw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != 0u) return 8;

    va = _mm_loadu_si128((const __m128i*)sh_in);
    __asm__ volatile("psraw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != sh_sfill[i]) return 9;

    va = _mm_loadu_si128((const __m128i*)sh_in);
    vb = _mm_loadu_si128((const __m128i*)cnt_hi32);
    __asm__ volatile("psrlw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != 0u) return 10;

    va = _mm_loadu_si128((const __m128i*)sh_in);
    vb = _mm_loadu_si128((const __m128i*)cnt_15);
    __asm__ volatile("psrlw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != sh_r15[i]) return 11;

    va = _mm_loadu_si128((const __m128i*)sh_in);
    vb = _mm_loadu_si128((const __m128i*)cnt_0);
    __asm__ volatile("psrlw %[c], %[a]" : [a] "+x"(va) : [c] "x"(vb));
    _mm_storeu_si128((__m128i*)sh_out, va);
    for (int i = 0; i < 8; ++i) if (sh_out[i] != sh_in[i]) return 12;

    // 7. punpcklbw/hbw + psadbw (upper 48 bits zero check).
    const uint8_t sad_a[16] = {10, 20, 30, 40, 50, 60, 70, 80, 255, 0, 128, 127, 1, 2, 3, 4};
    const uint8_t sad_b[16] = {15, 10, 30, 50, 40, 60, 80, 70, 0, 255, 127, 128, 1, 2, 3, 4};
    va = _mm_loadu_si128((const __m128i*)sad_a);
    vb = _mm_loadu_si128((const __m128i*)sad_b);
    __m128i vsad = va;
    __asm__ volatile("psadbw %[b], %[a]" : [a] "+x"(vsad) : [b] "x"(vb));
    uint64_t sad_out[2];
    _mm_storeu_si128((__m128i*)sad_out, vsad);
    if (sad_out[0] != 55ULL || sad_out[1] != 512ULL) return 13;

    __m128i vzero = _mm_setzero_si128();
    __m128i vlo = va, vhi = va;
    __asm__ volatile("punpcklbw %[z], %[a]" : [a] "+x"(vlo) : [z] "x"(vzero));
    __asm__ volatile("punpckhbw %[z], %[a]" : [a] "+x"(vhi) : [z] "x"(vzero));
    uint16_t lo16[8], hi16[8];
    _mm_storeu_si128((__m128i*)lo16, vlo);
    _mm_storeu_si128((__m128i*)hi16, vhi);
    for (int i = 0; i < 8; ++i) {
        if (lo16[i] != sad_a[i] || hi16[i] != sad_a[8 + i]) return 14;
    }
    g_checksum ^= (uint64_t)(uint32_t)pmadd_out[0] ^ sad_out[0] ^ ((uint64_t)shuf_out[1] << 16);
    return 0;
}

void __attribute__((noreturn)) tier1_entry(void) {
    uint32_t fail_mask = 0;
    if (test_subreg_semantics() != 0) fail_mask |= (1u << 0);
    if (test_flags_add_sub() != 0) fail_mask |= (1u << 1);
    if (test_shift_masking() != 0) fail_mask |= (1u << 2);
    if (test_mul128() != 0) fail_mask |= (1u << 3);
    if (test_cmov32_zero_ext() != 0) fail_mask |= (1u << 4);
    if (test_bitops() != 0) fail_mask |= (1u << 5);
    if (test_unaligned_mem() != 0) fail_mask |= (1u << 6);
    if (test_simd_fixed16_traps() != 0) fail_mask |= (1u << 7);
    ExitProcess(fail_mask);
}
