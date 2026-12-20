#include "lpk_patcher.hpp"

#include "guest_vma.hpp"
#include "ntdll_kernel_hle.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace recomp::i18n {

namespace {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

void sha256_transform(uint32_t state[8], const uint8_t block[64]) noexcept {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

} // namespace

std::array<uint8_t, 32> sha256_bytes(const uint8_t* data, size_t len) noexcept {
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    size_t pos = 0;
    while (pos + 64 <= len) {
        sha256_transform(st, data + pos);
        pos += 64;
    }
    uint8_t tail[128]{};
    const size_t rem = len - pos;
    if (rem > 0 && data) std::memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;
    const size_t pad_blocks = (rem >= 56) ? 2u : 1u;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        tail[pad_blocks * 64 - 1 - i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu);
    }
    sha256_transform(st, tail);
    if (pad_blocks == 2u) sha256_transform(st, tail + 64);

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((st[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((st[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((st[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(st[i] & 0xFFu);
    }
    return out;
}

LpkApplyResult apply_lpk_rdata_patch(const recomp::ldr::LoadedModule& mod,
                                     const std::vector<uint8_t>& exe_bytes,
                                     const char* lpk_host_path) {
    LpkApplyResult res{};
    res.active_locale = recomp::os::get_active_locale();

    // Native en / ja use SAI 2's built-in .rdata tables — zero external patch!
    if (res.active_locale != "zh-cn" && res.active_locale != "zh-tw") {
        res.status = LpkApplyStatus::SkippedNativeLocale;
        return res;
    }
    if (!lpk_host_path || !*lpk_host_path) {
        res.status = LpkApplyStatus::FileNotFound;
        return res;
    }

    std::ifstream ifs(lpk_host_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        res.status = LpkApplyStatus::FileNotFound;
        return res;
    }
    const std::streamsize fsz = ifs.tellg();
    if (fsz < static_cast<std::streamsize>(sizeof(LpkHeader))) {
        res.status = LpkApplyStatus::InvalidFormat;
        return res;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(fsz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), fsz)) {
        res.status = LpkApplyStatus::InvalidFormat;
        return res;
    }

    LpkHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, "SLPK", 4) != 0 || hdr.version != kLpkVersion) {
        res.status = LpkApplyStatus::InvalidFormat;
        return res;
    }
    const size_t entries_bytes = static_cast<size_t>(hdr.entry_count) * sizeof(LpkEntry);
    const size_t expected_sz = sizeof(LpkHeader) + entries_bytes + hdr.pool_bytes;
    if (raw.size() < expected_sz || hdr.entry_count == 0 || hdr.pool_bytes == 0) {
        res.status = LpkApplyStatus::InvalidFormat;
        return res;
    }

    // Strict 32-byte target_exe SHA-256 verification BEFORE touching .rdata!
    const auto actual_sha = sha256_bytes(exe_bytes.data(), exe_bytes.size());
    if (std::memcmp(actual_sha.data(), hdr.target_exe_sha256, 32) != 0) {
        std::fprintf(stderr, "[lpk] target_exe SHA-256 mismatch for '%s' -> degrading safely to native en/ja\n",
                     lpk_host_path);
        res.status = LpkApplyStatus::Sha256MismatchFallback;
        return res;
    }

    // Allocate UTF-16LE string pool strictly inside low-39-bit no-TBI GuestVmaManager
    auto& vma = recomp::mem::GuestVmaManager::instance();
    const uint64_t pool_va = vma.virtual_alloc(
        0, hdr.pool_bytes, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (pool_va == 0 || ((pool_va + hdr.pool_bytes - 1ULL) >> recomp::kGuestVaBits) != 0) {
        if (pool_va) vma.virtual_free(pool_va, 0, recomp::mem::kMemRelease);
        res.status = LpkApplyStatus::AllocOrProtectFailed;
        return res;
    }
    const uint8_t* pool_src = raw.data() + sizeof(LpkHeader) + entries_bytes;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(pool_va)), pool_src, hdr.pool_bytes);
    // Lock string pool read-only
    vma.virtual_protect(pool_va, hdr.pool_bytes, recomp::mem::kPageReadOnly, nullptr);

    // Patch .rdata pointer table entries (temporarily RW, then immediately restored to PROT_READ!)
    const uint8_t* ent_src = raw.data() + sizeof(LpkHeader);
    uint32_t patched = 0;
#if defined(__linux__) || defined(__ANDROID__)
    const long pg = sysconf(_SC_PAGESIZE);
    const uint64_t page_sz = (pg > 0) ? static_cast<uint64_t>(pg) : 4096ULL;
#endif
    for (uint32_t i = 0; i < hdr.entry_count; ++i) {
        LpkEntry e{};
        std::memcpy(&e, ent_src + static_cast<size_t>(i) * sizeof(LpkEntry), sizeof(e));
        if (e.rva + 8u > mod.size_of_image || e.str_byte_offset + 2u > hdr.pool_bytes) continue;
        const uint64_t target_va = static_cast<uint64_t>(mod.base) + e.rva;
        const uint64_t str_va = pool_va + e.str_byte_offset;
#if defined(__linux__) || defined(__ANDROID__)
        const uint64_t p_lo = target_va & ~(page_sz - 1ULL);
        const uint64_t p_hi = (target_va + 8ULL + page_sz - 1ULL) & ~(page_sz - 1ULL);
        mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(p_lo)), static_cast<size_t>(p_hi - p_lo),
                 PROT_READ | PROT_WRITE);
#endif
        recomp::mem_w<uint64_t>(target_va, str_va);
#if defined(__linux__) || defined(__ANDROID__)
        mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(p_lo)), static_cast<size_t>(p_hi - p_lo),
                 PROT_READ);
#endif
        ++patched;
    }

    res.status = LpkApplyStatus::Applied;
    res.patched_entries = patched;
    res.pool_base_va = pool_va;
    res.pool_bytes = hdr.pool_bytes;
    return res;
}

void release_lpk_pool(uint64_t pool_base_va) {
    if (pool_base_va != 0) {
        recomp::mem::GuestVmaManager::instance().virtual_free(pool_base_va, 0, recomp::mem::kMemRelease);
    }
}

} // namespace recomp::i18n
