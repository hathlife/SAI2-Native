# mimalloc (v2) Integration Point

Populated in WP1.2 as a pinned Git submodule or FetchContent checkout of `microsoft/mimalloc` (v2.x).

## Required Runtime Invariants

- Force `mi_option_set(mi_option_disallow_os_alloc, 1)` during Guest heap initialization.
- Feed mimalloc exclusively with low-39-bit, zero-TBI OS arenas reserved via `guest_vma.hpp`
  (`mmap` verified with `(va >> 39) == 0`) so Guest pointers returned by `HeapAlloc` / `malloc` /
  `CoTaskMemAlloc` never carry Android MTE/TBI top-byte tags.
- `CMakeLists.txt` automatically links `mimalloc-static` and defines `RECOMP_USE_MIMALLOC=1`
  when `third_party/mimalloc/CMakeLists.txt` is present.
