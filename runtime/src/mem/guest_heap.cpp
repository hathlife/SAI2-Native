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

// P0 low-39-bit bump/free-list fallback arena (replaced by mimalloc v2 with
// mi_option_disallow_os_alloc=1 once third_party/mimalloc is populated in WP1.2).
std::mutex g_heap_mu;
uint8_t* g_arena_base = nullptr;
size_t g_arena_size = 0;
size_t g_arena_cursor = 0;

struct AllocHeader {
    size_t size;
    size_t magic;
};

constexpr size_t kAllocMagic = 0x5245434F4D504850ULL;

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

    uint64_t va = 0;
    if (desired_addr != 0) {
        va = try_map_at(desired_addr & ~0xFFFFULL);
    }
    if (va == 0) {
        // Step deterministically across low-39-bit VA space [0x200000000, 0x7000000000)
        // avoiding any already-tracked VMA regions (PE images, Guest heap, previous VirtualAllocs).
        static uint64_t s_next_hint = 0x200000000ULL;
        const uint64_t step = std::max<uint64_t>(aligned, 0x04000000ULL);
        for (int attempt = 0; attempt < 256; ++attempt) {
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
    regions_.push_back(VmaRegion{va, aligned, protect, protect, alloc_type});
    return va;
#else
    (void)desired_addr;
    (void)alloc_type;
    (void)protect;
    return 0;
#endif
}

bool GuestVmaManager::virtual_free(uint64_t addr, size_t /*size*/, uint32_t free_type) {
    if ((free_type & kMemRelease) == 0) return true;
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
            out_info->BaseAddress = addr & ~0xFFFULL;
            out_info->AllocationBase = r.base;
            out_info->AllocationProtect = r.alloc_protect;
            out_info->RegionSize = (r.base + r.size) - out_info->BaseAddress;
            out_info->State = r.state;
            out_info->Protect = r.protect;
            out_info->Type = 0x20000u; // MEM_PRIVATE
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
    return true;
}

void* hle_malloc(size_t bytes) noexcept {
    if (bytes == 0) bytes = 16;
    if (!g_arena_base && !init_guest_heap()) return nullptr;
    std::lock_guard<std::mutex> lk(g_heap_mu);
    const size_t total = (sizeof(AllocHeader) + bytes + 15u) & ~15u;
    if (g_arena_cursor + total > g_arena_size) return nullptr;
    auto* hdr = reinterpret_cast<AllocHeader*>(g_arena_base + g_arena_cursor);
    hdr->size = bytes;
    hdr->magic = kAllocMagic;
    g_arena_cursor += total;
    return reinterpret_cast<uint8_t*>(hdr) + sizeof(AllocHeader);
}

void* hle_calloc(size_t count, size_t elem_size) noexcept {
    const size_t total = count * elem_size;
    void* p = hle_malloc(total);
    if (p) std::memset(p, 0, total);
    return p;
}

void* hle_realloc(void* ptr, size_t bytes) noexcept {
    if (!ptr) return hle_malloc(bytes);
    auto* hdr = reinterpret_cast<AllocHeader*>(static_cast<uint8_t*>(ptr) - sizeof(AllocHeader));
    if (hdr->magic != kAllocMagic) return nullptr;
    void* next = hle_malloc(bytes);
    if (!next) return nullptr;
    std::memcpy(next, ptr, std::min(hdr->size, bytes));
    return next;
}

void hle_free(void* /*ptr*/) noexcept {
    // P0 bump arena placeholder; WP1.2 replaces allocator internals with mimalloc v2.
}

} // namespace recomp::mem
