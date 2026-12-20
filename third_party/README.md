# Third-Party Native Dependencies

Third-party source submodules and prebuilt ARM64 Android static libraries live under this directory
and are integrated conditionally by the top-level `CMakeLists.txt`:

- `mimalloc/`: Microsoft mimalloc v2 for the Guest low-39-bit no-TBI managed heap (`mi_option_disallow_os_alloc=1`).
- `skia/`: Prebuilt Android `arm64-v8a` Skia CPU Raster + FreeType + HarfBuzz static libraries (WP2.2).
- `gfx/`: Optional Phase-4 graphics translation libraries (`dxvk-native` / `angle` / `gl4es`), not required for SAI 2 GDI rendering.
