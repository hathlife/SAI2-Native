#pragma once

#include "application_runtime.hpp"

#include <cstdint>

namespace recomp::apps {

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
