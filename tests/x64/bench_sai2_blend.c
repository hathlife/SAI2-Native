#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>

// Minimal P0/P1 kernel32 imports (zero CRT dependency; runnable natively on Windows x64 and in CLI runtime).
extern void* __attribute__((dllimport)) VirtualAlloc(void*, size_t, uint32_t, uint32_t);
extern int32_t __attribute__((dllimport)) VirtualFree(void*, size_t, uint32_t);
extern int32_t __attribute__((dllimport)) QueryPerformanceCounter(int64_t*);
extern int32_t __attribute__((dllimport)) QueryPerformanceFrequency(int64_t*);
extern void* __attribute__((dllimport)) GetStdHandle(uint32_t);
extern int32_t __attribute__((dllimport)) WriteFile(void*, const void*, uint32_t, uint32_t*, void*);
extern void __attribute__((dllimport, noreturn)) ExitProcess(uint32_t);

#define MEM_COMMIT_RESERVE 0x00003000u
#define MEM_RELEASE_FLAG 0x00008000u
#define PAGE_READWRITE_FLAG 0x00000004u
#define STD_OUTPUT_HANDLE_U ((uint32_t)-11)

// 4K canvas blend: 2048 x 2048 BGRA8 (16 MiB/layer) x 64 iters = 268.4 MPixels
#define CANVAS_PIXELS (2048u * 2048u)
#define CANVAS_BYTES (CANVAS_PIXELS * 4u)
#define BENCH_ITERS 64u

// .rdata constant shuffle mask: broadcasts per-pixel 16-bit Alpha across all 4 channels.
// Every byte satisfies (b & 0x70) == 0 to verify Lifter's pshufb_clean_mask -> single TBL peephole.
static const __attribute__((aligned(16)))
uint8_t kBcastAlpha16[16] = {6, 7, 6, 7, 6, 7, 6, 7, 14, 15, 14, 15, 14, 15, 14, 15};

static __attribute__((noinline)) void blend_sai2_q15_sse(uint8_t* __restrict dst, const uint8_t* __restrict src,
                                                         size_t pixel_count, uint16_t opacity_factor) {
    const __m128i v_zero = _mm_setzero_si128();
    const __m128i v_shuf = _mm_load_si128((const __m128i*)kBcastAlpha16);
    const __m128i v_opacity = _mm_set1_epi16((int16_t)opacity_factor);
    const size_t n_bytes = pixel_count * 4u;
    for (size_t off = 0; off < n_bytes; off += 16u) {
        __m128i s8 = _mm_loadu_si128((const __m128i*)(src + off));
        __m128i d8 = _mm_loadu_si128((const __m128i*)(dst + off));
        __m128i s_lo = _mm_unpacklo_epi8(s8, v_zero);
        __m128i s_hi = _mm_unpackhi_epi8(s8, v_zero);
        __m128i d_lo = _mm_unpacklo_epi8(d8, v_zero);
        __m128i d_hi = _mm_unpackhi_epi8(d8, v_zero);
        __m128i a_lo = _mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(s_lo, v_shuf), v_opacity), 1);
        __m128i a_hi = _mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(s_hi, v_shuf), v_opacity), 1);
        __m128i out_lo = _mm_add_epi16(d_lo, _mm_mulhrs_epi16(_mm_sub_epi16(s_lo, d_lo), a_lo));
        __m128i out_hi = _mm_add_epi16(d_hi, _mm_mulhrs_epi16(_mm_sub_epi16(s_hi, d_hi), a_hi));
        _mm_storeu_si128((__m128i*)(dst + off), _mm_packus_epi16(out_lo, out_hi));
    }
}

static void write_str(void* h_out, const char* s) {
    uint32_t len = 0, written = 0;
    while (s[len])
        ++len;
    WriteFile(h_out, s, len, &written, NULL);
}

static void write_u64_dec(void* h_out, uint64_t v) {
    char buf[24];
    int p = 23;
    buf[p] = '\0';
    if (v == 0) {
        buf[--p] = '0';
    } else {
        while (v > 0) {
            buf[--p] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    write_str(h_out, buf + p);
}

static void write_u64_hex(void* h_out, uint64_t v) {
    static const char kHex[16] = "0123456789ABCDEF";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        buf[2 + i] = kHex[(v >> (60 - i * 4)) & 0xFu];
    }
    buf[18] = '\0';
    write_str(h_out, buf);
}

static void fill_deterministic_pixels(uint32_t* p, size_t count, uint32_t seed) {
    uint32_t x = seed;
    for (size_t i = 0; i < count; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = x;
    }
}

static uint64_t fnv1a_pixels(const uint64_t* words, size_t count) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < count; ++i) {
        h ^= words[i];
        h *= 0x00000100000001B3ULL;
    }
    return h;
}

void __attribute__((noreturn)) bench_entry(void) {
    void* h_out = GetStdHandle(STD_OUTPUT_HANDLE_U);
    uint8_t* src = (uint8_t*)VirtualAlloc(NULL, CANVAS_BYTES, MEM_COMMIT_RESERVE, PAGE_READWRITE_FLAG);
    uint8_t* dst = (uint8_t*)VirtualAlloc(NULL, CANVAS_BYTES, MEM_COMMIT_RESERVE, PAGE_READWRITE_FLAG);
    if (!src || !dst) {
        write_str(h_out, "[BENCH] VirtualAlloc failed\n");
        ExitProcess(1);
    }
    fill_deterministic_pixels((uint32_t*)src, CANVAS_PIXELS, 0x13579BDFu);
    fill_deterministic_pixels((uint32_t*)dst, CANVAS_PIXELS, 0x2468ACE0u);

    blend_sai2_q15_sse(dst, src, CANVAS_PIXELS, 193u);
    int64_t freq = 1, t0 = 0, t1 = 0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    for (uint32_t it = 0; it < BENCH_ITERS; ++it) {
        uint16_t op_factor = (uint16_t)(129u + (it & 127u));
        blend_sai2_q15_sse(dst, src, CANVAS_PIXELS, op_factor);
        __asm__ volatile("" : : "r"(dst) : "memory");
    }
    QueryPerformanceCounter(&t1);

    const uint64_t dt_ticks = (uint64_t)(t1 - t0);
    const uint64_t dt_us = (dt_ticks * 1000000ULL) / (uint64_t)(freq ? freq : 1);
    const uint64_t total_px = (uint64_t)CANVAS_PIXELS * BENCH_ITERS;
    const uint64_t mpix_per_s = dt_us ? (total_px / dt_us) : 0ULL;
    const uint64_t mb_per_s = dt_us ? ((total_px * 12ULL) / dt_us) : 0ULL;
    const uint64_t hash = fnv1a_pixels((const uint64_t*)dst, CANVAS_BYTES / 8u);

    write_str(h_out, "[SAI2-16bit-Blend] elapsed_ms=");
    write_u64_dec(h_out, dt_us / 1000ULL);
    write_str(h_out, " throughput=");
    write_u64_dec(h_out, mpix_per_s);
    write_str(h_out, " MPixels/s bw=");
    write_u64_dec(h_out, mb_per_s);
    write_str(h_out, " MB/s hash=");
    write_u64_hex(h_out, hash);
    write_str(h_out, "\n");

    VirtualFree(src, 0, MEM_RELEASE_FLAG);
    VirtualFree(dst, 0, MEM_RELEASE_FLAG);
    ExitProcess(0);
}
