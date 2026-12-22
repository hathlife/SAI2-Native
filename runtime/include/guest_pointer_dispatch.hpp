#pragma once

#include "wintab_hle.hpp"

#include <cstdint>

namespace recomp::input {

// After an NC button-down the Guest may call SetCapture (SFL's owner-drawn
// title/menu button tracker does). Captured moves and releases are delivered
// as client mouse messages, including when the captured window is the one
// that received the original WM_NCLBUTTONDOWN.
inline constexpr bool nc_mouse_uses_client_delivery(uint64_t capture_hwnd, bool nc_client_mode) noexcept {
    return capture_hwnd != 0 || nc_client_mode;
}

struct GuestPointerDispatchResult {
    bool consumed = false;
    bool posted = false;
    uint64_t hwnd = 0;
    uint32_t message = 0;
};

// Sole Host -> Guest mouse-message dispatcher for an interactive SAI2 run.
// StylusInputRouter first performs palm/session filtering and fills WinTab's
// SPSC queue. Only this class maps the accepted final packet to Win32 mouse
// messages, so a pen sample cannot produce a second untagged coordinate set.
class GuestPointerDispatcher {
public:
    static GuestPointerDispatcher& instance();

    void set_guest_scale(int32_t guest_scale) noexcept;
    void reset_for_tests() noexcept;
    bool pen_mouse_messages_allowed() const noexcept;
    bool has_pressed_pointer() const noexcept { return pressed_button_ != 0; }

    // pkt.phys_x/phys_y are Android surface pixels. Guest coordinates are
    // round(phys / guest_scale); message lParam is relative to the target
    // window's client origin, including nested child-window offsets.
    GuestPointerDispatchResult dispatch(const recomp::wintab::NormalizedMotionPacket& pkt);

private:
    GuestPointerDispatcher() = default;
    GuestPointerDispatcher(const GuestPointerDispatcher&) = delete;
    GuestPointerDispatcher& operator=(const GuestPointerDispatcher&) = delete;

    int32_t guest_scale_ = 1;
    uint32_t pressed_button_ = 0; // 0 none, 1 left, 2 right, 3 middle
    uint64_t pressed_hwnd_ = 0;
    uint64_t hover_hwnd_ = 0;
    bool has_last_left_down_ = false;
    uint64_t last_left_down_hwnd_ = 0;
    uint32_t last_left_down_ms_ = 0;
    int32_t last_left_down_x_ = 0;
    int32_t last_left_down_y_ = 0;
};

} // namespace recomp::input
