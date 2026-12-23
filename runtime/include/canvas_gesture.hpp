#pragma once

#include <cstddef>
#include <cstdint>

namespace recomp::input {

// One Android finger sample, already restricted to TOOL_TYPE_FINGER by the
// JNI bridge. Coordinates retain both Android physical pixels (to promote a
// single finger into the existing GuestPointerDispatcher path) and guest
// pixels (for canvas hit testing and gesture math).
struct CanvasTouchContact {
    int32_t device_id = 0;
    int32_t pointer_id = 0;
    float phys_x = 0.0f;
    float phys_y = 0.0f;
    int32_t guest_x = 0;
    int32_t guest_y = 0;
};

// Canvas-only disambiguation for touch input.
//
// SAI gives its canvas a dedicated child HWND. The colored focus rectangle is
// that HWND's live rectangle. A first finger on the canvas is held until its
// first meaningful move (or tap release), so a second finger can cancel it
// before any WM_LBUTTONDOWN reaches SAI. Once two fingers are confirmed, the
// recognizer owns all finger input until every contact lifts and translates
// the gesture into SAI's native middle-drag pan / wheel zoom actions.
class CanvasGestureRecognizer {
public:
    static CanvasGestureRecognizer& instance();

    // Returns true when this frame is owned by the recognizer and must not be
    // sent through the legacy per-pointer JNI path.
    bool dispatch_frame(int32_t action_masked, int32_t changed_pointer_id, uint64_t time_ms,
                        const CanvasTouchContact* contacts, size_t count);

    // Pen/eraser activity cancels a recognized touch gesture (and releases any
    // injected middle button). Pending single-finger touches are discarded.
    void cancel_for_pen();

    // Read-only observability and deterministic unit-test reset.
    bool is_canvas_point(int32_t gx, int32_t gy, bool allow_stale_nc_cache = false);
    bool gesture_active() const noexcept { return mode_ == Mode::Gesture; }
    bool pending_active() const noexcept { return mode_ == Mode::Pending; }
    uint64_t canvas_hwnd() const noexcept { return canvas_hwnd_; }
    void reset_for_tests() noexcept;

private:
    enum class Mode { Idle, Pending, Gesture, Drain };
    struct Sample {
        CanvasTouchContact contact{};
        uint64_t time_ms = 0;
    };
    static constexpr size_t kMaxBuffered = 64;
    static constexpr size_t kMaxContacts = 16;

    CanvasGestureRecognizer() = default;
    uint64_t resolve_canvas_hwnd();
    bool post_mouse(uint32_t message, uint64_t wparam, int32_t gx, int32_t gy) const;
    void release_injected_buttons();
    bool promote_pending(bool ending, const CanvasTouchContact& end_contact, uint64_t time_ms);
    void begin_gesture(const CanvasTouchContact& a, const CanvasTouchContact& b);
    void update_gesture(const CanvasTouchContact* contacts, size_t count, uint64_t time_ms);

    Mode mode_ = Mode::Idle;
    uint64_t canvas_hwnd_ = 0;
    int32_t primary_device_ = 0;
    int32_t primary_pointer_ = 0;
    Sample buffered_[kMaxBuffered]{};
    size_t buffered_count_ = 0;

    int32_t pan_device_ = 0;
    uint64_t pan_hwnd_ = 0;
    int32_t pan_x_ = 0;
    int32_t pan_y_ = 0;
    bool middle_down_ = false;

    int32_t finger_a_id_ = 0;
    int32_t finger_b_id_ = 0;
    float anchor_x_ = 0.0f;
    float anchor_y_ = 0.0f;
    float last_x_ = 0.0f;
    float last_y_ = 0.0f;
    float last_distance_ = 0.0f;
    float wheel_remainder_ = 0.0f;
};

} // namespace recomp::input
