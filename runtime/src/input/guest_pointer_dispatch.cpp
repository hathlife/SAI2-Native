#include "guest_pointer_dispatch.hpp"
#include "pointer_hle.hpp"

#include "user32_queue.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace recomp::input {
using namespace recomp::gui;
using namespace recomp::wintab;

namespace {
constexpr uint64_t kMkLButton = 0x0001u;
constexpr uint64_t kMkRButton = 0x0002u;
constexpr uint64_t kMkMButton = 0x0010u;

int64_t pack_xy_lparam(int32_t x, int32_t y) noexcept {
    return static_cast<int64_t>((static_cast<uint32_t>(y & 0xFFFF) << 16) |
                                static_cast<uint32_t>(x & 0xFFFF));
}
} // namespace

GuestPointerDispatcher& GuestPointerDispatcher::instance() {
    static GuestPointerDispatcher inst;
    return inst;
}

void GuestPointerDispatcher::set_guest_scale(int32_t guest_scale) noexcept {
    guest_scale_ = std::max<int32_t>(1, guest_scale);
}

void GuestPointerDispatcher::reset_for_tests() noexcept {
    guest_scale_ = 1;
    pressed_button_ = 0;
    pressed_hwnd_ = 0;
    pressed_x_ = 0;
    pressed_y_ = 0;
    hover_hwnd_ = 0;
    active_finger_count_ = 0;
    finger_gesture_ = false;
    pressed_is_finger_ = false;
    pressed_finger_ = {};
    has_last_left_down_ = false;
    last_left_down_hwnd_ = 0;
    last_left_down_ms_ = 0;
    last_left_down_x_ = 0;
    last_left_down_y_ = 0;
}

bool GuestPointerDispatcher::pen_mouse_messages_allowed() const noexcept {
    const auto ctx = WinTabManager::instance().active_context();
    return !ctx || ((ctx->lc.lcOptions & kCxoSystem) != 0);
}

void GuestPointerDispatcher::cancel_active_pointer() noexcept {
    auto& wm = WindowManager::instance();
    if (pressed_button_ != 0 && pressed_hwnd_ != 0) {
        WinRect rect{};
        if (wm.get_window_rect(pressed_hwnd_, &rect)) {
            int32_t lx = pressed_x_;
            int32_t ly = pressed_y_;
            if (wm.screen_to_client_coords(pressed_hwnd_, pressed_x_, pressed_y_, &lx, &ly)) {
                const uint32_t up = pressed_button_ == 2 ? kWmRButtonUp
                                  : (pressed_button_ == 3 ? kWmMButtonUp : kWmLButtonUp);
                wm.post_message_hwnd(pressed_hwnd_, up, 0ULL, pack_xy_lparam(lx, ly));
            }
        }
    }
    pressed_button_ = 0;
    pressed_hwnd_ = 0;
    pressed_x_ = 0;
    pressed_y_ = 0;
    pressed_is_finger_ = false;
    pressed_finger_ = {};
    has_last_left_down_ = false;
    // Android ACTION_CANCEL / FLAG_CANCELED can end the host gesture without
    // its pointer-up ever being dispatched. Queue CAPTURECHANGED instead of
    // synchronously re-entering Guest while the JNI runtime lock is held.
    if (wm.get_capture() != 0) wm.release_capture_async();
}

GuestPointerDispatchResult GuestPointerDispatcher::dispatch(const NormalizedMotionPacket& pkt) {
    GuestPointerDispatchResult result{};
    auto& wm = WindowManager::instance();
    const int32_t scale = std::max<int32_t>(1, guest_scale_);
    const int32_t desktop_w = wm.get_system_metrics(kSmCxScreen);
    const int32_t desktop_h = wm.get_system_metrics(kSmCyScreen);
    const int32_t gx = std::clamp(static_cast<int32_t>(std::lround(pkt.phys_x / static_cast<float>(scale))),
                                  0, std::max(0, desktop_w - 1));
    const int32_t gy = std::clamp(static_cast<int32_t>(std::lround(pkt.phys_y / static_cast<float>(scale))),
                                  0, std::max(0, desktop_h - 1));
    wm.set_cursor_pos(gx, gy);
    result.consumed = true;

    if (pkt.action == InputAction::Cancel ||
        (pkt.action == InputAction::HoverExit && pressed_button_ != 0)) {
        if (pkt.action == InputAction::Cancel || PointerInputManager::instance().has_active_contact()) {
            PointerInputManager::instance().cancel_active(pkt.time_ms, gx, gy);
        }
        cancel_active_pointer();
        if (pkt.action == InputAction::Cancel) {
            active_finger_count_ = 0;
            finger_gesture_ = false;
        }
        hover_hwnd_ = 0;
        return result;
    }

    const bool pen_tool = pkt.tool == InputToolType::Stylus || pkt.tool == InputToolType::Eraser;
    // Publish every pen sample through Windows Ink. Windows itself also
    // raises WM_POINTER alongside WinTab; SAI consumes whichever API its
    // driver option selected. This keeps WinTab available for high-precision
    // strokes while Windows Ink works out of the box without switching APIs.
    if (pen_tool) {
        // A pen entering proximity owns the input stream immediately. Cancel
        // any finger-emulated mouse stroke before publishing the hover/DOWN
        // point, otherwise SAI extends the held palm stroke toward the pen.
        if (active_finger_count_ != 0) {
            if (pressed_button_ != 0 && pressed_is_finger_) cancel_active_pointer();
            finger_gesture_ = true;
            if (pkt.action == InputAction::HoverExit) {
                // Some firmware swallows finger UP/CANCEL while the built-in
                // pen is hovering. Do not keep a stale gesture across sessions.
                active_finger_count_ = 0;
                finger_gesture_ = false;
            }
        }
        const auto pointer = PointerInputManager::instance().dispatch(pkt, gx, gy, scale);
        if (pointer.posted && result.message == 0) {
            result.posted = true;
            result.hwnd = pointer.hwnd;
            result.message = pointer.message;
        }
        if (PointerInputManager::instance().guest_pointer_api_used()) {
            // SAI is actively handling WM_POINTER (Use Windows API mode).
            // Do not also inject an untagged legacy mouse stream for the same
            // pen: two asynchronous coordinate consumers make SAI's stabilizer
            // intermittently overshoot sideways at speed changes. WinTab mode
            // never queries GetPointerPenInfo and keeps its mouse fallback.
            if (pressed_button_ != 0 && !pressed_is_finger_) cancel_active_pointer();
            return result;
        }
    }
    if (pen_tool && !pen_mouse_messages_allowed()) return result;
    // Pen/eraser pressure and tilt travel through the WinTab ring. The mouse
    // messages synthesized here carry ordinary (zero) extra info: SAI's SFL
    // modal loops explicitly discard mouse messages tagged MI_WP_SIGNATURE
    // while expecting WM_POINTER, which this HLE does not synthesize. Menus,
    // buttons and dialogs must therefore receive normal mouse semantics.
    constexpr uint64_t extra = 0ULL;

    auto post = [&](uint64_t hwnd, uint32_t message, uint64_t wparam) {
        if (hwnd == 0) return false;
        int32_t lx = gx, ly = gy;
        if (!wm.screen_to_client_coords(hwnd, gx, gy, &lx, &ly)) return false;
        if (!wm.post_message_hwnd(hwnd, message, wparam, pack_xy_lparam(lx, ly), extra)) return false;
        result.posted = true;
        result.hwnd = hwnd;
        result.message = message;
        return true;
    };
    auto leave_hover = [&]() {
        if (hover_hwnd_ != 0) post(hover_hwnd_, kWmMouseLeave, 0ULL);
        hover_hwnd_ = 0;
    };
    auto hover_to = [&](uint64_t target) {
        if (hover_hwnd_ != target) leave_hover();
        hover_hwnd_ = target;
        if (target != 0) post(target, kWmMouseMove, 0ULL);
    };
    auto button_state = [](uint32_t button) -> uint64_t {
        if (button == 1) return kMkLButton;
        if (button == 2) return kMkRButton;
        if (button == 3) return kMkMButton;
        return 0u;
    };
    auto button_down_msg = [](uint32_t button) -> uint32_t {
        if (button == 2) return kWmRButtonDown;
        if (button == 3) return kWmMButtonDown;
        return kWmLButtonDown;
    };
    auto button_up_msg = [](uint32_t button) -> uint32_t {
        if (button == 2) return kWmRButtonUp;
        if (button == 3) return kWmMButtonUp;
        return kWmLButtonUp;
    };
    auto window_alive = [&](uint64_t hwnd) {
        WinRect rect{};
        return wm.get_window_rect(hwnd, &rect);
    };

    if (pkt.tool == InputToolType::Finger) {
        const FingerKey key{pkt.device_id, pkt.pointer_id};
        auto same_key = [](const FingerKey& a, const FingerKey& b) {
            return a.device_id == b.device_id && a.pointer_id == b.pointer_id;
        };
        auto find_finger = [&]() -> size_t {
            for (size_t i = 0; i < active_finger_count_; ++i) {
                if (same_key(active_fingers_[i], key)) return i;
            }
            return active_finger_count_;
        };
        if (pkt.action == InputAction::Down) {
            if (find_finger() < active_finger_count_) return result; // duplicate DOWN
            if (active_finger_count_ >= active_fingers_.size()) {
                finger_gesture_ = true;
                if (pressed_button_ != 0 && pressed_is_finger_) cancel_active_pointer();
                return result;
            }
            active_fingers_[active_finger_count_++] = key;
            if (active_finger_count_ >= 2) {
                // Finger two starts a palm/multi-touch gesture. Roll back the
                // first finger's live emulated stroke instead of chaining it
                // into a second stroke or letting it reach a later pen hover.
                finger_gesture_ = true;
                if (pressed_button_ != 0 && pressed_is_finger_) cancel_active_pointer();
                return result;
            }
            if (finger_gesture_) return result;
            if (pressed_button_ != 0) return result; // never cross an active pen/pointer stroke
            const uint32_t buttons = pkt.android_buttons;
            const uint32_t button = (buttons & 0x2u) != 0 ? 2u : ((buttons & 0x4u) != 0 ? 3u : 1u);
            const uint64_t target = wm.hit_test_window(gx, gy);
            if (target == 0) return result;
            hover_hwnd_ = 0;
            post(target, kWmMouseMove, 0ULL);
            uint32_t down_msg = button_down_msg(button);
            if (button == 1) {
                const bool is_dbl = has_last_left_down_ && target == last_left_down_hwnd_ &&
                    pkt.time_ms >= last_left_down_ms_ &&
                    (pkt.time_ms - last_left_down_ms_) <= 500u &&
                    std::abs(gx - last_left_down_x_) <= 4 &&
                    std::abs(gy - last_left_down_y_) <= 4;
                if (is_dbl) {
                    down_msg = kWmLButtonDblClk;
                    has_last_left_down_ = false;
                } else {
                    has_last_left_down_ = true;
                    last_left_down_hwnd_ = target;
                    last_left_down_ms_ = static_cast<uint32_t>(pkt.time_ms);
                    last_left_down_x_ = gx;
                    last_left_down_y_ = gy;
                }
            }
            if (post(target, down_msg, button_state(button))) {
                pressed_button_ = button;
                pressed_hwnd_ = target;
                pressed_x_ = gx;
                pressed_y_ = gy;
                pressed_is_finger_ = true;
                pressed_finger_ = key;
            }
            return result;
        }
        if (pkt.action == InputAction::Move) {
            // A Move for a finger that was never accepted (new palm contact
            // during pen proximity) must not synthesize or resurrect a stroke.
            if (find_finger() >= active_finger_count_) return result;
            if (finger_gesture_ || active_finger_count_ >= 2) return result;
            if (pressed_button_ != 0 && pressed_is_finger_ &&
                same_key(pressed_finger_, key) && window_alive(pressed_hwnd_)) {
                post(pressed_hwnd_, kWmMouseMove, button_state(pressed_button_));
                pressed_x_ = gx;
                pressed_y_ = gy;
            }
            return result; // no hover/button stroke from suppressed palm movement
        }
        if (pkt.action == InputAction::Up) {
            const size_t index = find_finger();
            if (index >= active_finger_count_) return result; // stray UP cannot release a pen
            for (size_t i = index + 1; i < active_finger_count_; ++i) {
                active_fingers_[i - 1] = active_fingers_[i];
            }
            --active_finger_count_;
            if (finger_gesture_) {
                if (active_finger_count_ == 0) finger_gesture_ = false;
                return result;
            }
            if (pressed_button_ != 0 && pressed_is_finger_ && same_key(pressed_finger_, key)) {
                if (window_alive(pressed_hwnd_)) {
                    post(pressed_hwnd_, button_up_msg(pressed_button_), 0ULL);
                }
                pressed_button_ = 0;
                pressed_hwnd_ = 0;
                pressed_x_ = 0;
                pressed_y_ = 0;
                pressed_is_finger_ = false;
                pressed_finger_ = {};
            }
            return result;
        }
        return result;
    }

    if (pkt.action == InputAction::Down) {
        // A fresh DOWN from any source supersedes an unclosed prior gesture.
        // Queue its button-up and release stale capture before hit-testing the
        // new press, so one cancelled pen event cannot lock all later input.
        // Only recover a transaction owned by this dispatcher. SAI sets
        // capture on a menu helper while a top-bar dropdown is open; an
        // unrelated fresh tap must be routed to that menu, not treated as a
        // stuck pointer and have its capture cleared (which closes the menu).
        if (pressed_button_ != 0) cancel_active_pointer();
        const uint32_t buttons = pkt.android_buttons;
        const uint32_t button = (buttons & 0x2u) != 0 ? 2u : ((buttons & 0x4u) != 0 ? 3u : 1u);
        const uint64_t target = wm.hit_test_window(gx, gy);
        if (target == 0) return result;
        hover_hwnd_ = 0;
        // A move immediately precedes the button transition, matching normal
        // Win32 message order and priming hover/pressed hit-test state.
        post(target, kWmMouseMove, 0ULL);
        uint32_t down_msg = button_down_msg(button);
        if (button == 1) {
            const bool is_dbl = has_last_left_down_ && target == last_left_down_hwnd_ &&
                pkt.time_ms >= last_left_down_ms_ &&
                (pkt.time_ms - last_left_down_ms_) <= 500u &&
                std::abs(gx - last_left_down_x_) <= 4 && std::abs(gy - last_left_down_y_) <= 4;
            if (is_dbl) {
                down_msg = kWmLButtonDblClk;
                has_last_left_down_ = false;
            } else {
                has_last_left_down_ = true;
                last_left_down_hwnd_ = target;
                last_left_down_ms_ = static_cast<uint32_t>(pkt.time_ms);
                last_left_down_x_ = gx;
                last_left_down_y_ = gy;
            }
        }
        if (post(target, down_msg, button_state(button))) {
            pressed_button_ = button;
            pressed_hwnd_ = target;
            pressed_x_ = gx;
            pressed_y_ = gy;
            pressed_is_finger_ = false;
            pressed_finger_ = {};
        }
        return result;
    }

    if (pkt.action == InputAction::Move) {
        if (pressed_button_ != 0 && pressed_hwnd_ != 0 && window_alive(pressed_hwnd_)) {
            post(pressed_hwnd_, kWmMouseMove, button_state(pressed_button_));
            pressed_x_ = gx;
            pressed_y_ = gy;
        } else {
            pressed_button_ = 0;
            pressed_hwnd_ = 0;
            hover_to(wm.hit_test_window(gx, gy));
        }
        return result;
    }

    if (pkt.action == InputAction::Up) {
        if (pressed_button_ != 0 && pressed_hwnd_ != 0 && window_alive(pressed_hwnd_)) {
            post(pressed_hwnd_, button_up_msg(pressed_button_), 0ULL);
        }
        pressed_button_ = 0;
        pressed_hwnd_ = 0;
        pressed_x_ = 0;
        pressed_y_ = 0;
        // A normal UP must leave capture untouched until the Guest processes
        // the queued button-up. Clearing it eagerly makes SAI's custom
        // controls observe GetCapture()!=hwnd and drop the click. Only the
        // abnormal cancel/supersede paths force release_capture_async().
        return result;
    }

    if (pkt.action == InputAction::HoverEnter || pkt.action == InputAction::HoverMove) {
        if (pressed_button_ == 0) hover_to(wm.hit_test_window(gx, gy));
        return result;
    }
    if (pkt.action == InputAction::HoverExit) {
        if (pressed_button_ != 0) cancel_active_pointer();
        leave_hover();
        return result;
    }
    result.consumed = false;
    return result;
}

} // namespace recomp::input
