#pragma once

#include "wintab_hle.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace recomp::input {

// After an NC button-down the Guest may call SetCapture (SFL's owner-drawn
// title/menu button tracker does). Captured moves and releases are delivered
// as client mouse messages, including when the captured window is the one
// that received the original WM_NCLBUTTONDOWN.
inline constexpr bool nc_mouse_uses_client_delivery(uint64_t capture_hwnd, bool nc_client_mode) noexcept {
    return capture_hwnd != 0 || nc_client_mode;
}

// SAI's iconic top-level window is a narrow title strip (160x24). Its
// WM_NCHITTEST reports HTCAPTION for the whole strip, so recover the three
// standard caption button zones from the right edge. Returns 0 outside them.
inline constexpr int iconic_main_caption_hit(int x, int y, int width, int height) noexcept {
    if (x < 0 || y < 0 || y >= height || width < 24) return 0;
    if (x >= width - 60 && x < width - 44) return 8;  // HTMINBUTTON
    if (x >= width - 41 && x < width - 25) return 9;  // HTMAXBUTTON (restore)
    if (x >= width - 22 && x < width - 6) return 20;  // HTCLOSE
    return 0;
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
    bool has_mapped_mouse_pressed() const noexcept { return mapped_mouse_buttons_ != 0; }
    bool finger_gesture_active() const noexcept { return finger_gesture_; }
    // Emergency closure for a cancelled or superseded host pointer gesture.
    // Posts the missing capture-relative button-up and releases any stale
    // User32 capture so a lost Android UP/CANCEL cannot lock the UI.
    void cancel_active_pointer() noexcept;

    // pkt.phys_x/phys_y are Android surface pixels. Guest coordinates are
    // round(phys / guest_scale); message lParam is relative to the target
    // window's client origin, including nested child-window offsets.
    GuestPointerDispatchResult dispatch(const recomp::wintab::NormalizedMotionPacket& pkt);
    // Dispatches only host-mapped side-button actions (RightClick/MiddleClick).
    // Kept independent from the physical pen/finger left-button transaction so
    // both can coexist without one replacing the other's pressed state.
    GuestPointerDispatchResult dispatch_mapped_mouse(
        const recomp::wintab::NormalizedMotionPacket& pkt);
    // Press/release host keyboard chords for side buttons mapped to shortcuts.
    // Keys are reference-counted so a shared modifier survives two held
    // side buttons and Cancel/HoverExit releases the complete chord.
    void dispatch_mapped_keyboard(const recomp::wintab::NormalizedMotionPacket& pkt) noexcept;

private:
    GuestPointerDispatcher() = default;
    GuestPointerDispatcher(const GuestPointerDispatcher&) = delete;
    GuestPointerDispatcher& operator=(const GuestPointerDispatcher&) = delete;

    int32_t guest_scale_ = 1;
    uint32_t pressed_button_ = 0; // 0 none, 1 left, 2 right, 3 middle
    uint64_t pressed_hwnd_ = 0;
    int32_t pressed_x_ = 0;
    int32_t pressed_y_ = 0;
    uint64_t hover_hwnd_ = 0;
    struct FingerKey {
        int32_t device_id = 0;
        int32_t pointer_id = 0;
    };
    std::array<FingerKey, 16> active_fingers_{};
    size_t active_finger_count_ = 0;
    bool finger_gesture_ = false;
    bool pressed_is_finger_ = false;
    FingerKey pressed_finger_{};
    bool has_last_left_down_ = false;
    uint64_t last_left_down_hwnd_ = 0;
    uint32_t last_left_down_ms_ = 0;
    int32_t last_left_down_x_ = 0;
    int32_t last_left_down_y_ = 0;
    uint32_t mapped_mouse_buttons_ = 0; // bit0 right, bit1 middle
    uint64_t mapped_mouse_hwnd_ = 0;
    int32_t mapped_mouse_x_ = 0;
    int32_t mapped_mouse_y_ = 0;
    std::array<uint16_t, 2> mapped_keyboard_chords_{};
    std::array<uint8_t, 256> mapped_keyboard_refs_{};
    void release_mapped_keyboard() noexcept;
};

} // namespace recomp::input
