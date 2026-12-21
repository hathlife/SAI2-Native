#pragma once

#include <cstddef>

namespace recomp::mem {

// Low-39-bit, zero-TBI Guest heap allocator. The arena uses an address-ordered
// coalescing free list so destroy/recreate cycles recycle memory.
bool init_guest_heap(size_t arena_bytes = 256u * 1024u * 1024u) noexcept;
void* hle_malloc(size_t bytes) noexcept;
void* hle_calloc(size_t count, size_t elem_size) noexcept;
void* hle_realloc(void* ptr, size_t bytes) noexcept;
void hle_free(void* ptr) noexcept;

} // namespace recomp::mem
