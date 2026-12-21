#include "guest_heap.hpp"
#include "guest_vma.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace recomp::mem {

namespace {

#if defined(__linux__) || defined(__ANDROID__)
int win_protect_to_posix(uint32_t prot) noexcept {
    switch (prot & 0xFFu) {
    case kPageNoAccess:
        return PROT_NONE;
    case kPageReadOnly:
        return PROT_READ;
    case kPageReadWrite:
        return PROT_READ | PROT_WRITE;
    case kPageExecuteRead:
        return PROT_READ | PROT_EXEC;
    case kPageExecuteReadWrite:
        return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:
        return PROT_READ | PROT_WRITE;
    }
}
#endif

// Low-39-bit arena. The front grows as a bump allocator; freed blocks enter an
// address-ordered coalescing free list and are reused by hle_malloc.
std::mutex g_heap_mu;
uint8_t* g_arena_base = nullptr;
size_t g_arena_size = 0;
size_t g_arena_cursor = 0;

struct alignas(16) AllocHeader {
    size_t size;          // requested payload bytes
    size_t magic;
    size_t block_size;    // complete block, including this header
    AllocHeader* next_free;
    size_t reserved;
};

constexpr size_t kAllocMagic = 0x5245434F4D504850ULL;
constexpr size_t kFreeMagic = 0x5245434F4D504652ULL;
static_assert(sizeof(AllocHeader) % 16 == 0);
AllocHeader* g_free_head = nullptr;

void insert_free_locked(AllocHeader* block) {
    AllocHeader** link = &g_free_head;
    while (*link && reinterpret_cast<uintptr_t>(*link) < reinterpret_cast<uintptr_t>(block))
        link = &(*link)->next_free;
    block->next_free = *link;
    *link = block;
}

void unlink_free_locked(AllocHeader* block) {
    AllocHeader** link = &g_free_head;
    while (*link && *link != block) link = &(*link)->next_free;
    if (*link == block) *link = block->next_free;
}

void release_block_locked(AllocHeader* block) {
    block->magic = kFreeMagic;
    block->size = 0;
    AllocHeader** link = &g_free_head;
    AllocHeader* previous = nullptr;
    while (*link && reinterpret_cast<uintptr_t>(*link) < reinterpret_cast<uintptr_t>(block)) {
        previous = *link;
        link = &(*link)->next_free;
    }
    block->next_free = *link;
    *link = block;
    AllocHeader* merged = block;
    AllocHeader* next = merged->next_free;
    if (next && reinterpret_cast<uintptr_t>(merged) + merged->block_size == reinterpret_cast<uintptr_t>(next)) {
        merged->block_size += next->block_size;
        merged->next_free = next->next_free;
    }
    if (previous && reinterpret_cast<uintptr_t>(previous) + previous->block_size == reinterpret_cast<uintptr_t>(merged)) {
        previous->block_size += merged->block_size;
        previous->next_free = merged->next_free;
        merged = previous;
    }
    // Reclaim a free run touching the bump frontier. Otherwise a large block
    // followed by a smaller tail can spuriously fail an allocation even though
    // their sum fits in the arena.
    if (reinterpret_cast<uintptr_t>(merged) + merged->block_size ==
        reinterpret_cast<uintptr_t>(g_arena_base) + g_arena_cursor) {
        unlink_free_locked(merged);
        g_arena_cursor -= merged->block_size;
        merged->block_size = 0;
        merged->magic = 0;
    }
}

AllocHeader* allocate_block_locked(size_t bytes) {
    const size_t payload = (bytes + 15u) & ~size_t(15u);
    const size_t total = sizeof(AllocHeader) + payload;
    AllocHeader* best = nullptr;
    for (AllocHeader* candidate = g_free_head; candidate; candidate = candidate->next_free) {
        if (candidate->block_size >= total && (!best || candidate->block_size < best->block_size)) {
            best = candidate;
        }
    }
    if (best) {
        AllocHeader** link = &g_free_head;
        while (*link != best) link = &(*link)->next_free;
        *link = best->next_free;
        const size_t available = best->block_size;
        best->magic = kAllocMagic;
        best->size = bytes;
        best->next_free = nullptr;
        if (available >= total + sizeof(AllocHeader) + 16u) {
            auto* remainder = reinterpret_cast<AllocHeader*>(
                reinterpret_cast<uint8_t*>(best) + total);
            remainder->size = 0;
            remainder->magic = kFreeMagic;
            remainder->block_size = available - total;
            remainder->next_free = nullptr;
            remainder->reserved = 0;
            insert_free_locked(remainder);
            best->block_size = total;
        }
        return best;
    }
    if (g_arena_cursor > g_arena_size || total > g_arena_size - g_arena_cursor) return nullptr;
    auto* hdr = reinterpret_cast<AllocHeader*>(g_arena_base + g_arena_cursor);
    g_arena_cursor += total;
    hdr->size = bytes;
    hdr->magic = kAllocMagic;
    hdr->block_size = total;
    hdr->next_free = nullptr;
    hdr->reserved = 0;
    return hdr;
}

AllocHeader* allocated_header_locked(void* ptr) {
    if (!ptr || !g_arena_base) return nullptr;
    const uintptr_t address = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_arena_base);
    if (address < base + sizeof(AllocHeader) || address >= base + g_arena_cursor ||
        ((address - base - sizeof(AllocHeader)) & 15u) != 0) return nullptr;
    auto* hdr = reinterpret_cast<AllocHeader*>(static_cast<uint8_t*>(ptr) - sizeof(AllocHeader));
    return hdr->magic == kAllocMagic ? hdr : nullptr;
}

} // namespace

uint64_t GuestVmaManager::virtual_alloc(uint64_t desired_addr, size_t size, uint32_t alloc_type, uint32_t protect) {
    if (size == 0) return 0;
    const size_t aligned = static_cast<size_t>(align_up(size, kWinAllocGranularity));
#if defined(__linux__) || defined(__ANDROID__)
    const int pprot = (alloc_type & kMemCommit) ? win_protect_to_posix(protect) : PROT_NONE;
    std::lock_guard<std::mutex> lk(mu_);

    auto overlaps_existing = [&](uint64_t base, size_t len) noexcept -> bool {
        const uint64_t end = base + len;
        for (const auto& r : regions_) {
            if (base < r.base + r.size && r.base < end) return true;
        }
        return false;
    };

    auto try_map_at = [&](uint64_t hint_va) noexcept -> uint64_t {
        void* p = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(hint_va)), aligned, pprot,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return 0;
        const uint64_t va = reinterpret_cast<uint64_t>(p);
        if (((va + aligned - 1ULL) >> kGuestVaBits) != 0) {
            munmap(p, aligned);
            return 0;
        }
        return va;
    };

    auto set_commit_range = [](VmaRegion& r, uint64_t lo, uint64_t hi, bool committed) noexcept {
        if (hi <= lo || r.committed_bits.empty()) return;
        const size_t total_pages = r.size >> 12;
        const size_t p0 = static_cast<size_t>((lo - r.base) >> 12);
        const size_t p1 = std::min<size_t>(total_pages, static_cast<size_t>((hi - r.base + 4095ULL) >> 12));
        for (size_t p = p0; p < p1; ++p) {
            if (committed) r.committed_bits[p >> 3] |= static_cast<uint8_t>(1u << (p & 7u));
            else r.committed_bits[p >> 3] &= static_cast<uint8_t>(~(1u << (p & 7u)));
        }
    };

    uint64_t va = 0;
    if (desired_addr != 0 && (alloc_type & kMemCommit) != 0 && (alloc_type & kMemReserve) == 0) {
        // Demand-commit subrange inside an already-reserved VMA (used by SAI 2's SEH page allocator).
        for (auto& r : regions_) {
            if (desired_addr >= r.base && desired_addr < r.base + r.size) {
                const long pg = sysconf(_SC_PAGESIZE);
                const uint64_t page_sz = (pg > 0) ? static_cast<uint64_t>(pg) : 4096ULL;
                const uint64_t p_lo = desired_addr & ~(page_sz - 1ULL);
                const uint64_t p_hi = std::min<uint64_t>(r.base + r.size, align_up(desired_addr + size, page_sz));
                if (p_hi > p_lo &&
                    mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(p_lo)),
                             static_cast<size_t>(p_hi - p_lo), win_protect_to_posix(protect)) == 0) {
                    r.state |= kMemCommit;
                    r.protect = protect;
                    set_commit_range(r, p_lo, p_hi, true);
                    return desired_addr & ~0xFFFULL;
                }
                return 0;
            }
        }
    }
    if (desired_addr != 0) {
        va = try_map_at(desired_addr & ~0xFFFFULL);
    }
    if (va == 0) {
        // Step deterministically across low-39-bit VA space [0x200000000, 0x7000000000)
        // avoiding any already-tracked VMA regions (PE images, Guest heap, previous VirtualAllocs).
        static uint64_t s_next_hint = 0x200000000ULL;
        const uint64_t step = aligned;
        for (int attempt = 0; attempt < 1024; ++attempt) {
            uint64_t cand = align_up(s_next_hint, kWinAllocGranularity);
            if (cand + aligned >= 0x7000000000ULL) {
                cand = 0x200000000ULL;
            }
            s_next_hint = cand + step;
            if (overlaps_existing(cand, aligned)) continue;
            va = try_map_at(cand);
            if (va != 0) break;
        }
    }
    if (va == 0) return 0;
    const size_t num_pages = aligned >> 12;
    VmaRegion reg{va, aligned, protect, protect, alloc_type,
                  std::vector<uint8_t>((num_pages + 7u) >> 3, (alloc_type & kMemCommit) ? 0xFFu : 0x00u)};
    regions_.push_back(std::move(reg));
    return va;
#else
    (void)desired_addr;
    (void)alloc_type;
    (void)protect;
    return 0;
#endif
}

bool GuestVmaManager::virtual_free(uint64_t addr, size_t size, uint32_t free_type) {
    if ((free_type & kMemRelease) == 0) {
#if defined(__linux__) || defined(__ANDROID__)
        if ((free_type & kMemDecommit) != 0 && size > 0) {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& r : regions_) {
                if (addr >= r.base && addr < r.base + r.size) {
                    const long pg = sysconf(_SC_PAGESIZE);
                    const uint64_t page_sz = (pg > 0) ? static_cast<uint64_t>(pg) : 4096ULL;
                    // Only decommit whole host pages strictly contained in [addr, addr + size)
                    // so 4 KiB Guest decommits on 16 KiB host kernels never revoke adjacent live pages.
                    const uint64_t p_lo = align_up(addr, page_sz);
                    const uint64_t p_hi = std::min<uint64_t>(r.base + r.size, (addr + size) & ~(page_sz - 1ULL));
                    if (p_hi > p_lo) {
                        void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(p_lo));
                        const size_t len = static_cast<size_t>(p_hi - p_lo);
                        mprotect(ptr, len, PROT_NONE);
                        madvise(ptr, len, MADV_DONTNEED);
                        if (!r.committed_bits.empty()) {
                            const size_t total_pages = r.size >> 12;
                            const size_t pg0 = static_cast<size_t>((p_lo - r.base) >> 12);
                            const size_t pg1 = std::min<size_t>(total_pages, static_cast<size_t>((p_hi - r.base) >> 12));
                            for (size_t p = pg0; p < pg1; ++p) {
                                r.committed_bits[p >> 3] &= static_cast<uint8_t>(~(1u << (p & 7u)));
                            }
                        }
                    }
                    break;
                }
            }
        }
#else
        (void)size;
#endif
        return true;
    }
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = regions_.begin(); it != regions_.end(); ++it) {
        if (it->base == addr) {
#if defined(__linux__) || defined(__ANDROID__)
            munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(it->base)), it->size);
#endif
            regions_.erase(it);
            return true;
        }
    }
    return false;
}

bool GuestVmaManager::virtual_protect(uint64_t addr, size_t size, uint32_t new_protect, uint32_t* old_protect) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& r : regions_) {
        if (addr >= r.base && addr < r.base + r.size) {
            if (old_protect) *old_protect = r.protect;
#if defined(__linux__) || defined(__ANDROID__)
            const long pg = sysconf(_SC_PAGESIZE);
            const uint64_t page_sz = (pg > 0) ? static_cast<uint64_t>(pg) : 4096ULL;
            const uint64_t p_lo = addr & ~(page_sz - 1ULL);
            const uint64_t p_hi = align_up(addr + size, page_sz);
            if (mprotect(reinterpret_cast<void*>(static_cast<uintptr_t>(p_lo)),
                         static_cast<size_t>(p_hi - p_lo), win_protect_to_posix(new_protect)) != 0) {
                return false;
            }
#else
            (void)size;
#endif
            r.protect = new_protect;
            return true;
        }
    }
    return false;
}

size_t GuestVmaManager::virtual_query(uint64_t addr, MemoryBasicInformation64* out_info) const {
    if (!out_info) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& r : regions_) {
        if (addr >= r.base && addr < r.base + r.size) {
            std::memset(out_info, 0, sizeof(*out_info));
            const uint64_t base_4k = addr & ~0xFFFULL;
            out_info->BaseAddress = base_4k;
            out_info->AllocationBase = r.base;
            out_info->AllocationProtect = r.alloc_protect;
            out_info->Type = 0x20000u; // MEM_PRIVATE
            if (!r.committed_bits.empty()) {
                const size_t total_pages = r.size >> 12;
                const size_t start_pg = static_cast<size_t>((base_4k - r.base) >> 12);
                const bool is_comm = (start_pg < total_pages) &&
                                     ((r.committed_bits[start_pg >> 3] & (1u << (start_pg & 7u))) != 0);
                size_t end_pg = start_pg + 1;
                while (end_pg < total_pages) {
                    const bool c = ((r.committed_bits[end_pg >> 3] & (1u << (end_pg & 7u))) != 0);
                    if (c != is_comm) break;
                    ++end_pg;
                }
                out_info->RegionSize = static_cast<uint64_t>(end_pg - start_pg) * 4096ULL;
                out_info->State = is_comm ? kMemCommit : kMemReserve;
                out_info->Protect = is_comm ? r.protect : 0u;
            } else {
                out_info->RegionSize = (r.base + r.size) - base_4k;
                out_info->State = r.state;
                out_info->Protect = r.protect;
            }
            return sizeof(*out_info);
        }
    }
    return 0;
}

bool init_guest_heap(size_t arena_bytes) noexcept {
    std::lock_guard<std::mutex> lk(g_heap_mu);
    if (g_arena_base != nullptr) return true;
    const uint64_t va = GuestVmaManager::instance().virtual_alloc(
        0x180000000ULL, arena_bytes, kMemReserve | kMemCommit, kPageReadWrite);
    if (va == 0) return false;
    g_arena_base = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
    g_arena_size = static_cast<size_t>(GuestVmaManager::align_up(arena_bytes, kWinAllocGranularity));
    g_arena_cursor = 0;
    g_free_head = nullptr;
    return true;
}

void* hle_malloc(size_t bytes) noexcept {
    if (bytes == 0) bytes = 16;
    if (bytes > static_cast<size_t>(-1) - sizeof(AllocHeader) - 15u) return nullptr;
    if (!init_guest_heap()) return nullptr;
    std::lock_guard<std::mutex> lk(g_heap_mu);
    AllocHeader* hdr = allocate_block_locked(bytes);
    return hdr ? static_cast<void*>(hdr + 1) : nullptr;
}

void* hle_calloc(size_t count, size_t elem_size) noexcept {
    if (elem_size != 0 && count > static_cast<size_t>(-1) / elem_size) return nullptr;
    const size_t total = count * elem_size;
    void* p = hle_malloc(total);
    if (p) std::memset(p, 0, total == 0 ? 16u : total);
    return p;
}

void* hle_realloc(void* ptr, size_t bytes) noexcept {
    if (!ptr) return hle_malloc(bytes);
    if (bytes == 0) bytes = 16;
    if (bytes > static_cast<size_t>(-1) - sizeof(AllocHeader) - 15u) return nullptr;
    std::lock_guard<std::mutex> lk(g_heap_mu);
    AllocHeader* hdr = allocated_header_locked(ptr);
    if (!hdr) return nullptr;
    if (bytes <= hdr->block_size - sizeof(AllocHeader)) {
        hdr->size = bytes;
        return ptr;
    }
    AllocHeader* grown = allocate_block_locked(bytes);
    if (!grown) return nullptr;
    void* result = static_cast<void*>(grown + 1);
    std::memcpy(result, ptr, std::min(hdr->size, bytes));
    release_block_locked(hdr);
    return result;
}

void hle_free(void* ptr) noexcept {
    if (!ptr) return;
    std::lock_guard<std::mutex> lk(g_heap_mu);
    if (AllocHeader* hdr = allocated_header_locked(ptr)) release_block_locked(hdr);
}

} // namespace recomp::mem
