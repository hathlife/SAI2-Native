#pragma once

#include "module_manager.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace recomp::i18n {

inline constexpr uint32_t kLpkVersion = 1u;

#pragma pack(push, 1)
struct LpkHeader {
    char magic[4];                // "SLPK"
    uint32_t version;             // 1
    char locale_tag[8];           // "zh-cn\0\0\0" or "zh-tw\0\0\0"
    uint8_t target_exe_sha256[32];
    uint32_t entry_count;
    uint32_t pool_bytes;
};

struct LpkEntry {
    uint32_t rva;
    uint32_t str_byte_offset;
};
#pragma pack(pop)

static_assert(sizeof(LpkHeader) == 56);
static_assert(sizeof(LpkEntry) == 8);

enum class LpkApplyStatus : uint8_t {
    SkippedNativeLocale = 0, // active_locale is "en" or "ja" (uses built-in tables)
    Applied = 1,
    FileNotFound = 2,
    InvalidFormat = 3,
    Sha256MismatchFallback = 4, // Safe degrade: 0 bytes written to .rdata!
    AllocOrProtectFailed = 5,
};

struct LpkApplyResult {
    LpkApplyStatus status = LpkApplyStatus::SkippedNativeLocale;
    uint32_t patched_entries = 0;
    uint64_t pool_base_va = 0;
    size_t pool_bytes = 0;
    std::string active_locale;
};

// Self-contained FIPS-180-4 SHA-256 over memory buffer.
std::array<uint8_t, 32> sha256_bytes(const uint8_t* data, size_t len) noexcept;

// Pre-boot conditional .rdata pointer-table patcher (Appendix I.1.6):
// - Skips immediately when active_locale is "en" or "ja".
// - Verifies 32-byte target_exe_sha256 BEFORE touching a single byte of .rdata.
// - Allocates UTF-16LE string pool in low-39-bit no-TBI GuestVmaManager, writes pointers
//   into temporarily RW .rdata pages, then restores PROT_READ on both .rdata and the pool.
LpkApplyResult apply_lpk_rdata_patch(const recomp::ldr::LoadedModule& mod,
                                     const std::vector<uint8_t>& exe_bytes,
                                     const char* lpk_host_path);

// Free previously allocated .lpk string pool (for controlled locale restart / test cleanup).
void release_lpk_pool(uint64_t pool_base_va);

} // namespace recomp::i18n
