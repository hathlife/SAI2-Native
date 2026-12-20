#pragma once

#include <cstddef>

namespace recomp::mem {

// Low-39-bit, zero-TBI Guest heap allocator (backed by mimalloc v2 with mi_option_disallow_os_alloc=1
// when RECOMP_USE_MIMALLOC is enabled, or by a low-39-bit mmap arena in P0 stub builds).
bool init_guest_heap(size_t arena_bytes = 256u * 1024u * 1024u) noexcept;
void* hle_malloc(size_t bytes) noexcept;
void* hle_calloc(size_t count, size_t elem_size) noexcept;
void* hle_realloc(void* ptr, size_t bytes) noexcept;
void hle_free(void* ptr) noexcept;

} // namespace recomp::mem
