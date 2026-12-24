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

// Application-supplied policy for identifying the interactive gesture surface
// and translating generic two-finger pan/zoom gestures into application-owned
// Win32 input sequences.
class CanvasGesturePolicy {
public:
    virtual ~CanvasGesturePolicy() = default;

    // Returns true when (gx, gy) lies inside the application's gesture surface.
    virtual bool is_gesture_surface_point(int32_t gx, int32_t gy,
                                          bool allow_stale_nc_cache) = 0;

    // Last resolved gesture surface HWND (for observability / fallback target).
    virtual uint64_t surface_hwnd() const noexcept = 0;

    // Called when a two-finger gesture begins at (anchor_x, anchor_y) on target_hwnd.
    virtual void on_gesture_begin(uint64_t target_hwnd, int32_t anchor_x, int32_t anchor_y) = 0;

    // Called when pinch distance crosses one or more zoom notches at (gx, gy).
    // Returns true if the zoom step was emitted.
    virtual bool on_zoom_notches(int32_t notches, int32_t gx, int32_t gy) = 0;

    // Called to start, move, and finish a pan drag in guest screen coordinates.
    virtual bool on_pan_begin(int32_t gx, int32_t gy) = 0;
    virtual bool on_pan_move(int32_t gx, int32_t gy) = 0;
    virtual void on_gesture_end() = 0;

    // Deterministic reset for unit tests.
    virtual void reset_for_tests() noexcept {}
};

// Generic touch-gesture disambiguation state machine.
//
// A first finger on the application-defined gesture surface is held until its
// first meaningful move (or tap release), so a second finger can cancel it
// before any WM_LBUTTONDOWN reaches the guest. Once two fingers are confirmed,
// the recognizer owns all finger input until every contact lifts and delegates
// pan/zoom translation to the active CanvasGesturePolicy.
class CanvasGestureRecognizer {
public:
    static CanvasGestureRecognizer& instance();

    // Returns true when this frame is owned by the recognizer and must not be
    // sent through the legacy per-pointer JNI path.
    bool dispatch_frame(int32_t action_masked, int32_t changed_pointer_id, uint64_t time_ms,
                        const CanvasTouchContact* contacts, size_t count);

    // Pen/eraser activity cancels a recognized touch gesture (and releases any
    // injected buttons/keys via the policy). Pending single-finger touches are discarded.
    void cancel_for_pen();

    // Read-only observability and deterministic unit-test controls.
    bool is_canvas_point(int32_t gx, int32_t gy, bool allow_stale_nc_cache = false);
    bool gesture_active() const noexcept { return mode_ == Mode::Gesture; }
    bool pending_active() const noexcept { return mode_ == Mode::Pending; }
    uint64_t canvas_hwnd() const noexcept;
    void set_policy_override(CanvasGesturePolicy* policy) noexcept { policy_override_ = policy; }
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
    CanvasGesturePolicy* active_policy() const noexcept;
    void end_active_gesture();
    bool promote_pending(bool ending, const CanvasTouchContact& end_contact, uint64_t time_ms);
    void begin_gesture(const CanvasTouchContact& a, const CanvasTouchContact& b);
    void update_gesture(const CanvasTouchContact* contacts, size_t count, uint64_t time_ms);

    CanvasGesturePolicy* policy_override_ = nullptr;
    Mode mode_ = Mode::Idle;
    int32_t primary_device_ = 0;
    int32_t primary_pointer_ = 0;
    Sample buffered_[kMaxBuffered]{};
    size_t buffered_count_ = 0;

    int32_t pan_x_ = 0;
    int32_t pan_y_ = 0;
    bool pan_active_ = false;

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
