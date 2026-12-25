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

// SAI2's SFL top-level menus tag each popup HMENU with a build-specific
// category ID via SetMenuInfo(MIM_MENUDATA). Only a matching, SHA-checked
// SAI2 profile may authorize host-menu injection into SFL's "Other" menu.
struct SflMenuLayout {
    bool supported = false;
    uint32_t other_menu_id = 0;
};

SflMenuLayout get_sai2_sfl_menu_layout() noexcept;
void set_sai2_sfl_menu_layout_for_tests(const SflMenuLayout& layout) noexcept;

// Dedicated Win32 menu command ID band for Android host-shell entries injected
// into SFL's "Other" menu. Disjoint from SAI2 built-ins (0x20000..0x20FFF) and
// sai2-plugin-framework commands (0x28000..0x280FF, 0x29001).
inline constexpr uint32_t kSai2HostMenuCmdBase = 0x28100u;
inline constexpr uint32_t kSai2HostMenuCmdMax = 0x281EFu;
inline constexpr uint32_t kSai2HostMenuSubmenuBase = 0x281F0u;
inline constexpr uint32_t kSai2HostMenuSubmenuMax = 0x281FDu;
inline constexpr uint32_t kSai2HostMenuSeparatorId = 0x281FEu;

inline constexpr bool is_sai2_host_menu_owned_id(uint32_t wid) noexcept {
    return wid >= kSai2HostMenuCmdBase && wid <= kSai2HostMenuSeparatorId;
}

inline constexpr bool is_sai2_host_menu_action_id(uint32_t wid) noexcept {
    return wid >= kSai2HostMenuCmdBase && wid <= kSai2HostMenuCmdMax;
}

inline constexpr uint32_t sai2_host_menu_command_for_action(uint32_t action_id) noexcept {
    constexpr uint32_t kMaxAction = kSai2HostMenuCmdMax - kSai2HostMenuCmdBase;
    return action_id <= kMaxAction ? (kSai2HostMenuCmdBase + action_id) : 0u;
}

inline constexpr bool sai2_host_menu_action_from_command(uint32_t wid, uint32_t* out_action) noexcept {
    if (!is_sai2_host_menu_action_id(wid)) return false;
    if (out_action) *out_action = wid - kSai2HostMenuCmdBase;
    return true;
}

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
