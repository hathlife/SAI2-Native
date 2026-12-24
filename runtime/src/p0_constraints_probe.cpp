// WP0.2 constraints probe: verifies Android ARM64 host page size, low-39-bit no-TBI mmap arena,
// and 4 MiB pthread host stack configuration before entering P1 SEH/unwind work.

#include "guest_vma.hpp"
#include "recomp_helpers.hpp"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

using namespace recomp;
using namespace recomp::mem;

inline constexpr size_t kHostThreadStackBytes = 4u * 1024u * 1024u;

struct StackProbeResult {
    bool ok = false;
    size_t configured_stack_bytes = 0;
    uint64_t touched_depth_bytes = 0;
};

__attribute__((noinline)) uint64_t probe_stack_depth(int depth, uintptr_t start_sp) {
    volatile uint8_t frame[4096];
    frame[0] = static_cast<uint8_t>(depth & 0xFF);
    frame[sizeof(frame) - 1] = static_cast<uint8_t>((depth * 7) & 0xFF);
    if (depth <= 1) {
        const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(frame);
        return (start_sp > cur_sp) ? static_cast<uint64_t>(start_sp - cur_sp)
                                   : static_cast<uint64_t>(cur_sp - start_sp);
    }
    return probe_stack_depth(depth - 1, start_sp) + (frame[0] ^ frame[0]);
}

void* stack_worker(void* arg) {
    auto* res = static_cast<StackProbeResult*>(arg);
    volatile uint8_t anchor = 0;
    const uintptr_t start_sp = reinterpret_cast<uintptr_t>(&anchor);
    // Walk ~512 KiB of host stack frames to confirm > default mobile stack safety margin.
    res->touched_depth_bytes = probe_stack_depth(128, start_sp);
    res->ok = res->touched_depth_bytes >= (256u * 1024u);
    return nullptr;
}

} // namespace

int main() {
    const long host_page_raw = sysconf(_SC_PAGESIZE);
    const uint64_t host_page = (host_page_raw > 0) ? static_cast<uint64_t>(host_page_raw) : 4096ULL;
    const uint64_t host_granularity =
        (host_page > kWinAllocGranularity) ? host_page : static_cast<uint64_t>(kWinAllocGranularity);

    // 1. Reserve a 64 MiB low-39-bit no-TBI Guest arena.
    constexpr size_t kArenaBytes = 64u * 1024u * 1024u;
    void* hint = reinterpret_cast<void*>(0x100000000ULL);
    void* arena = mmap(hint, kArenaBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) {
        std::fprintf(stderr, "[P0-PROBE] FAIL mmap arena: errno=%d (%s)\n", errno, std::strerror(errno));
        return 1;
    }

    const uint64_t arena_va = reinterpret_cast<uint64_t>(arena);
    const bool va_ok = is_valid_guest_range(arena_va, kArenaBytes);
    std::memset(arena, 0x5A, 4096);
    munmap(arena, kArenaBytes);

    // 2. Verify 4 MiB host worker thread stack configuration (plan C-04).
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    const int rc_set = pthread_attr_setstacksize(&attr, kHostThreadStackBytes);
    StackProbeResult sres{};
    pthread_attr_getstacksize(&attr, &sres.configured_stack_bytes);

    pthread_t tid{};
    const int rc_create = pthread_create(&tid, &attr, stack_worker, &sres);
    pthread_attr_destroy(&attr);
    if (rc_create == 0) {
        pthread_join(tid, nullptr);
    }

    const bool stack_ok = (rc_set == 0 && rc_create == 0 && sres.ok &&
                           sres.configured_stack_bytes >= kHostThreadStackBytes);

    std::printf(
        "[P0-PROBE] host_page=%" PRIu64 " host_granularity=%" PRIu64
        " win_page=%u win_granularity=%u\n",
        host_page, host_granularity, kWinPageSize, kWinAllocGranularity);
    std::printf(
        "[P0-PROBE] arena_va=0x%016" PRIx64 " arena_bytes=%zu low39_ok=%s\n",
        arena_va, kArenaBytes, va_ok ? "true" : "false");
    std::printf(
        "[P0-PROBE] host_stack_cfg=%zu touched_bytes=%" PRIu64 " stack_ok=%s\n",
        sres.configured_stack_bytes, sres.touched_depth_bytes, stack_ok ? "true" : "false");

    return (va_ok && stack_ok) ? 0 : 2;
}
