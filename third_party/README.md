# Third-Party Native Dependencies

Third-party source submodules and prebuilt ARM64 Android static libraries live under this directory
and are integrated by the top-level `CMakeLists.txt`:

- `freetype/`: FreeType `VER-2-15-0` shallow submodule, commit `37515cf56ba3349656049edbed89ffc6f6466f2d`. Static pure-C WP2.3 dependency; system zlib, bzip2, PNG, HarfBuzz and Brotli integrations are disabled. The runtime uses it for real face/TTC metrics and antialiased glyph coverage bitmaps.
- `harfbuzz/`: HarfBuzz `15.2.0` shallow submodule, commit `ed51d202cfd0c29372d3ee056eb0dc715688a410`. Static shaping library with FreeType interop; subset, tests, utils, raster, vector and GPU helpers are disabled. `font_harfbuzz.cpp` uses both libraries for locale/fallback-aware glyph advances.

- `mimalloc/`: Microsoft mimalloc v2 for the Guest low-39-bit no-TBI managed heap (`mi_option_disallow_os_alloc=1`).
- `skia/`: Optional prebuilt Android `arm64-v8a` Skia CPU Raster static libraries (WP2.2).
- `gfx/`: Optional Phase-4 graphics translation libraries (`dxvk-native` / `angle` / `gl4es`), not required for SAI 2 GDI rendering.
