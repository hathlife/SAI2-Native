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

// SAI creates its owned UI surfaces (FileViewer, Options, NewCanvas and the
// detached/floating toolbars) as sflRootWindow popups owned by the primary
// window. HLE previously mapped CreateWindow's default position to (0,0), so
// dialogs whose geometry SAI does not center itself landed behind the host
// HUD. Present every such window created at the default position at the center
// of the guest desktop. Explicit positions (for example a toolbar dropped at a
// chosen spot) are preserved, and windows remain independently movable.
inline constexpr DefaultWindowRect sai2_centered_default_rect(
    int32_t desktop_width, int32_t desktop_height,
    int32_t window_width, int32_t window_height) noexcept {
    if (desktop_width <= 0 || desktop_height <= 0 ||
        window_width <= 0 || window_height <= 0) {
        return {};
    }
    return DefaultWindowRect{(desktop_width - window_width) / 2,
                             (desktop_height - window_height) / 2,
                             window_width, window_height};
}

// SAI's canvas FileViewer first asks for an overly wide 754x261 minimum. On
// native Windows its default proportions are about 3:2. Preserve SAI's
// requested width, complete the missing vertical extent, and use the same
// centered placement as every other owned UI window. The caller applies this
// once to the first resize requests; later SAI resizes are left untouched.
inline constexpr DefaultWindowRect sai2_file_browser_default_rect(
    int32_t desktop_width, int32_t desktop_height,
    int32_t requested_width, int32_t requested_height) noexcept {
    if (desktop_width <= 0 || desktop_height <= 0 || requested_width <= 0) {
        return {};
    }
    const int32_t width = std::min(requested_width, desktop_width);
    const int32_t native_3_2_height = (width * 2 + 2) / 3;
    const int32_t height = std::min(std::max(requested_height, native_3_2_height), desktop_height);
    return sai2_centered_default_rect(desktop_width, desktop_height, width, height);
}

} // namespace recomp::host
