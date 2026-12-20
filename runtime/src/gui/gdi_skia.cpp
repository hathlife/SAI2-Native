// GDI32 DIB/DC -> Skia CPU Raster bridge skeleton (WP2.2).
// Compiles cleanly in P0 without prebuilt third_party/skia archives.

#include "recomp_helpers.hpp"

#include <cstdint>

namespace recomp::gui {

struct GdiSurfaceMetrics {
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride_bytes = 0;
    uint64_t guest_pixels_va = 0;
};

bool gdi_skia_backend_available() noexcept {
#ifdef RECOMP_HAS_SKIA
    return true;
#else
    return false;
#endif
}

} // namespace recomp::gui
