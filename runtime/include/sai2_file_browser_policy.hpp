#pragma once

#include <algorithm>
#include <cstdint>

namespace recomp::host {

struct DefaultWindowRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
};

// SAI's canvas FileViewer asks to grow its freshly created owned frame to a
// wide, 261-pixel-high minimum. On native Windows its first real layout is
// about 3:2, matching the titlebar/thumbnail/file-list proportions. Preserve
// SAI's requested width, complete the missing vertical extent, and center the
// resulting default rectangle on the guest desktop. Resizes performed by SAI
// after this first clamp are left alone.
inline constexpr DefaultWindowRect sai2_file_browser_default_rect(
    int32_t desktop_width, int32_t desktop_height,
    int32_t requested_width, int32_t requested_height) noexcept {
    if (desktop_width <= 0 || desktop_height <= 0 || requested_width <= 0) {
        return {};
    }
    const int32_t width = std::min(requested_width, desktop_width);
    const int32_t native_3_2_height = (width * 2 + 2) / 3;
    const int32_t height = std::min(std::max(requested_height, native_3_2_height), desktop_height);
    return DefaultWindowRect{(desktop_width - width) / 2, (desktop_height - height) / 2,
                             width, height};
}

} // namespace recomp::host
