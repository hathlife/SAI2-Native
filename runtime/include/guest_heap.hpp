#pragma once

#include <cstddef>

namespace recomp::mem {

// Low-39-bit, zero-TBI Guest heap allocator. The arena uses an address-ordered
// coalescing free list so destroy/recreate cycles recycle memory.
// Default 1 GiB (0x180000000..0x1C0000000, safely below s_next_hint=0x200000000)
// so 1:1 high-DPI window DIBs (e.g. 3392x2174 = ~28 MiB each) do not exhaust
// the heap during maximize/resize or UI-scale switches; pages commit on demand.
bool init_guest_heap(size_t arena_bytes = 1024u * 1024u * 1024u) noexcept;
void* hle_malloc(size_t bytes) noexcept;
void* hle_calloc(size_t count, size_t elem_size) noexcept;
void* hle_realloc(void* ptr, size_t bytes) noexcept;
void hle_free(void* ptr) noexcept;

} // namespace recomp::mem
