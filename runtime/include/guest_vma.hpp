#pragma once

#include "recomp_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace recomp::mem {

inline constexpr uint32_t kWinPageSize = 4096u;
inline constexpr uint32_t kWinAllocGranularity = 65536u;

inline constexpr uint32_t kMemCommit = 0x00001000u;
inline constexpr uint32_t kMemReserve = 0x00002000u;
inline constexpr uint32_t kMemDecommit = 0x00004000u;
inline constexpr uint32_t kMemRelease = 0x00008000u;

inline constexpr uint32_t kPageNoAccess = 0x01u;
inline constexpr uint32_t kPageReadOnly = 0x02u;
inline constexpr uint32_t kPageReadWrite = 0x04u;
inline constexpr uint32_t kPageExecuteRead = 0x20u;
inline constexpr uint32_t kPageExecuteReadWrite = 0x40u;

// Win64 MEMORY_BASIC_INFORMATION (48 bytes)
struct MemoryBasicInformation64 {
    uint64_t BaseAddress;
    uint64_t AllocationBase;
    uint32_t AllocationProtect;
    uint16_t PartitionId;
    uint16_t _pad0;
    uint64_t RegionSize;
    uint32_t State;
    uint32_t Protect;
    uint32_t Type;
    uint32_t _pad1;
};

static_assert(sizeof(MemoryBasicInformation64) == 48);

struct VmaRegion {
    uint64_t base = 0;
    size_t size = 0;
    uint32_t alloc_protect = kPageReadWrite;
    uint32_t protect = kPageReadWrite;
    uint32_t state = kMemReserve;
    std::vector<uint8_t> committed_bits; // 1 bit per 4 KiB Guest page
};

inline constexpr uint64_t kWinLow32AllocMin = 0x10000ULL;
inline constexpr uint64_t kWinLow32AllocMax = 0x80000000ULL;

// 64 KiB granularity VirtualAlloc/VirtualFree/VirtualQuery manager compatible with 16 KiB host pages.
class GuestVmaManager {
public:
    static GuestVmaManager& instance() {
        static GuestVmaManager inst;
        return inst;
    }

    static constexpr uint64_t align_up(uint64_t val, uint64_t gran) noexcept {
        return (val + gran - 1ULL) & ~(gran - 1ULL);
    }

    uint64_t virtual_alloc(uint64_t desired_addr, size_t size, uint32_t alloc_type, uint32_t protect);
    uint64_t virtual_alloc_low32(size_t size, uint32_t alloc_type, uint32_t protect);
    bool virtual_free(uint64_t addr, size_t size, uint32_t free_type);
    bool virtual_protect(uint64_t addr, size_t size, uint32_t new_protect, uint32_t* old_protect);
    size_t virtual_query(uint64_t addr, MemoryBasicInformation64* out_info) const;

private:
    uint64_t find_overlap_end_locked(uint64_t base, size_t len) const noexcept;
    uint64_t alloc_high39_locked(size_t aligned, int pprot) noexcept;
    uint64_t record_region_locked(uint64_t va, size_t aligned, uint32_t alloc_type, uint32_t protect);

    mutable std::mutex mu_;
    std::vector<VmaRegion> regions_;
    uint64_t next_low32_hint_ = 0x23000000ULL;
    uint64_t next_high39_hint_ = 0x200000000ULL;
};

} // namespace recomp::mem
