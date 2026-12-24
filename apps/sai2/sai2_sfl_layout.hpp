#pragma once

#include <cstdint>

namespace recomp::apps {

// SAI2's SFL stores a private virtual style word inside the heap object
// returned by GetPropW(hwnd, L"SYSTEMAX-WININFO"). The field layout is
// app-private and may only be enabled by a matching, SHA-checked SAI2 profile.
struct SflWindowInfoLayout {
    bool supported = false;
    uint32_t style_offset = 0;
    uint32_t caption_box_mask = 0;
    uint32_t placement_mask = 0;
};

SflWindowInfoLayout get_sai2_sfl_window_info_layout() noexcept;

// Apply the fullscreen-HUD caption policy to SFL's validated virtual style
// word. This mirrors what SFL's SetWindowLongPtr wrapper stores at WININFO+0xc0:
// only the placement and min/max-box bits are borrowed from placement_bits;
// unrelated virtual-style bits stay owned by SFL. An unsupported build is a
// hard no-op (the private layout must never be touched speculatively).
inline uint32_t apply_sai2_sfl_virtual_style_policy(
    uint32_t current, uint32_t placement_bits, bool primary,
    bool restrict_caption_actions, const SflWindowInfoLayout& layout) noexcept {
    if (!layout.supported) return current;
    uint32_t keep_bits = layout.placement_mask;
    if (primary) {
        keep_bits |= layout.caption_box_mask;
        if (restrict_caption_actions) {
            placement_bits &= ~layout.caption_box_mask;
        }
    }
    return (current & ~keep_bits) | (placement_bits & keep_bits);
}

} // namespace recomp::apps
