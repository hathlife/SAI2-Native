# Skia + FreeType + HarfBuzz Prebuilt Integration Point

Populated in WP2.2 with Android `arm64-v8a` static libraries built for CPU Raster rendering:

- `libskia.a` (CPU raster surface, BGRA8/RGBA8 blit, path/clipping, image codecs)
- `libfreetype.a` & `libharfbuzz.a` (combined with Android NDK `AFontMatcher` / `AFont_getCollectionIndex` for `en`/`ja`/`zh-cn`/`zh-tw` CJK font fallback)

Until prebuilt archives are placed here, `runtime/src/gui/gdi_skia.cpp` and
`runtime/src/gui/font_harfbuzz.cpp` compile in P0 stub mode (`RECOMP_HAS_SKIA` undefined).
