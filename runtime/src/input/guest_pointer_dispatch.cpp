#include "guest_pointer_dispatch.hpp"
#include "canvas_gesture.hpp"
#include "ime_bridge.hpp"
#include "pointer_hle.hpp"
#include "stylus_slot_override.hpp"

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

uint8_t keyboard_scancode(uint8_t vk, bool& extended) noexcept {
    extended = false;
    static constexpr uint8_t kLetterScancodes[26] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
    };
    if (vk >= 'A' && vk <= 'Z') return kLetterScancodes[vk - 'A'];
    if (vk == '0') return 0x0B;
    if (vk >= '1' && vk <= '9') return static_cast<uint8_t>(vk - '1' + 0x02);
    if (vk >= 0x70 && vk <= 0x79) return static_cast<uint8_t>(vk - 0x70 + 0x3B);
    switch (vk) {
    case 0x08: return 0x0E; // Backspace
    case 0x09: return 0x0F; // Tab
    case 0x0D: return 0x1C; // Enter
    case 0x10: return 0x2A; // Shift
    case 0x11: return 0x1D; // Ctrl
    case 0x12: return 0x38; // Alt
    case 0x1B: return 0x01; // Escape
    case 0x20: return 0x39; // Space
    case 0x25: extended = true; return 0x4B; // Left
    case 0x26: extended = true; return 0x48; // Up
    case 0x27: extended = true; return 0x4D; // Right
    case 0x28: extended = true; return 0x50; // Down
    case 0x2D: extended = true; return 0x52; // Insert
    case 0x2E: extended = true; return 0x53; // Delete
    case 0x5B: extended = true; return 0x5B; // Left Windows
    case 0xBA: return 0x27; // ;
    case 0xBB: return 0x0D; // =
    case 0xBC: return 0x33; // ,
    case 0xBD: return 0x0C; // -
    case 0xBE: return 0x34; // .
    case 0xBF: return 0x35; // /
    case 0xC0: return 0x29; // `
    case 0xDB: return 0x1A; // [
    case 0xDC: return 0x2B; // backslash
    case 0xDD: return 0x1B; // ]
    case 0xDE: return 0x28; // '
    case 0x7A: return 0x57; // F11
    case 0x7B: return 0x58; // F12
    default: return 0;
    }
}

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
    mapped_mouse_buttons_ = 0;
    mapped_mouse_hwnd_ = 0;
    mapped_mouse_x_ = 0;
    mapped_mouse_y_ = 0;
    mapped_keyboard_chords_.fill(0);
    mapped_keyboard_refs_.fill(0);
}

bool GuestPointerDispatcher::pen_mouse_messages_allowed() const noexcept {
    const auto ctx = WinTabManager::instance().active_context();
    return !ctx || ((ctx->lc.lcOptions & kCxoSystem) != 0);
}

GuestPointerDispatchResult GuestPointerDispatcher::dispatch_mapped_mouse(
    const NormalizedMotionPacket& pkt) {
    GuestPointerDispatchResult result{};
    auto& wm = WindowManager::instance();
    const uint32_t old_buttons = mapped_mouse_buttons_;
    const uint32_t wanted = pkt.mapped_mouse_buttons & 0x3u;
    if (old_buttons == 0 && wanted == 0) return result;

    const int32_t scale = std::max<int32_t>(1, guest_scale_);
    const int32_t gx = std::clamp(
        static_cast<int32_t>(std::lround(pkt.phys_x / static_cast<float>(scale))), 0,
        std::max<int32_t>(0, wm.get_system_metrics(kSmCxScreen) - 1));
    const int32_t gy = std::clamp(
        static_cast<int32_t>(std::lround(pkt.phys_y / static_cast<float>(scale))), 0,
        std::max<int32_t>(0, wm.get_system_metrics(kSmCyScreen) - 1));
    wm.set_cursor_pos(gx, gy);
    auto state_for = [](uint32_t buttons) -> uint64_t {
        uint64_t state = 0;
        if ((buttons & 0x1u) != 0) state |= kMkRButton;
        if ((buttons & 0x2u) != 0) state |= kMkMButton;
        return state;
    };
    auto button_down = [](uint32_t bit) -> uint32_t {
        return (bit & 0x1u) != 0 ? kWmRButtonDown : kWmMButtonDown;
    };
    auto button_up = [](uint32_t bit) -> uint32_t {
        return (bit & 0x1u) != 0 ? kWmRButtonUp : kWmMButtonUp;
    };
    auto post = [&](uint64_t hwnd, uint32_t message, uint64_t wparam) {
        if (hwnd == 0) return false;
        if (!wm.post_client_mouse_message(hwnd, message, wparam, gx, gy, 0ULL)) return false;
        result.consumed = true;
        result.posted = true;
        result.hwnd = hwnd;
        result.message = message;
        return true;
    };
    auto alive = [&](uint64_t hwnd) {
        WinRect rect{};
        return hwnd != 0 && wm.get_window_rect(hwnd, &rect);
    };

    // Release edges first, matching Win32 ordering when a chord is broken.
    bool pressed_edge = false;
    for (uint32_t bit = 0x1u; bit <= 0x2u; bit <<= 1) {
        const bool was_down = (old_buttons & bit) != 0;
        const bool is_down = (wanted & bit) != 0;
        if (was_down && !is_down) {
            if (alive(mapped_mouse_hwnd_)) {
                post(mapped_mouse_hwnd_, button_up(bit), 0ULL);
            }
            mapped_mouse_buttons_ &= ~bit;
        }
    }
    if (mapped_mouse_buttons_ == 0) mapped_mouse_hwnd_ = 0;

    for (uint32_t bit = 0x1u; bit <= 0x2u; bit <<= 1) {
        const bool is_down = (wanted & bit) != 0;
        if (!is_down || (mapped_mouse_buttons_ & bit) != 0) continue;
        const uint64_t target = wm.hit_test_window(gx, gy);
        if (target == 0) continue;
        if (mapped_mouse_hwnd_ == 0) {
            // Prime hover hit-testing like the ordinary mouse path does.
            post(target, kWmMouseMove, 0ULL);
            mapped_mouse_hwnd_ = target;
        }
        if (mapped_mouse_hwnd_ == target && alive(target) &&
            post(target, button_down(bit), state_for(wanted))) {
            mapped_mouse_buttons_ |= bit;
            mapped_mouse_x_ = gx;
            mapped_mouse_y_ = gy;
            pressed_edge = true;
        }
    }

    if (mapped_mouse_buttons_ != 0) {
        if (!pressed_edge && alive(mapped_mouse_hwnd_)) {
            post(mapped_mouse_hwnd_, kWmMouseMove, state_for(mapped_mouse_buttons_));
            mapped_mouse_x_ = gx;
            mapped_mouse_y_ = gy;
        } else if (!alive(mapped_mouse_hwnd_)) {
            mapped_mouse_buttons_ = 0;
            mapped_mouse_hwnd_ = 0;
        }
        result.consumed = true;
    } else {
        mapped_mouse_hwnd_ = 0;
    }
    if (old_buttons != 0 && wanted == 0) result.consumed = true;
    return result;
}

void GuestPointerDispatcher::dispatch_mapped_keyboard(
    const NormalizedMotionPacket& pkt) noexcept {
    std::array<uint16_t, 2> wanted{};
    if ((pkt.mapped_keyboard_mask & 0x1u) != 0) wanted[0] = pkt.mapped_primary_chord;
    if ((pkt.mapped_keyboard_mask & 0x2u) != 0) wanted[1] = pkt.mapped_secondary_chord;
    if (wanted[0] == mapped_keyboard_chords_[0] && wanted[1] == mapped_keyboard_chords_[1]) {
        return;
    }
    auto& wm = WindowManager::instance();
    uint64_t target = wm.get_focus();
    if (target == 0) {
        const auto visible = wm.get_visible_windows_in_z_order();
        if (!visible.empty()) target = visible.back().hwnd;
    }
    auto emit = [&](uint8_t vk, bool down) {
        if (vk == 0 || vk >= mapped_keyboard_refs_.size()) return;
        uint8_t& refs = mapped_keyboard_refs_[vk];
        if (down) {
            if (refs++ != 0) return;
        } else {
            if (refs == 0 || --refs != 0) return;
        }
        bool extended = false;
        const uint8_t scan = keyboard_scancode(vk, extended);
        recomp::input::ImeBridge::instance().on_key_event(target, vk, scan, down, extended);
    };
    auto apply_chord = [&](uint16_t chord, bool down) {
        const uint8_t vk = static_cast<uint8_t>(chord & 0xFFu);
        const uint8_t mods = static_cast<uint8_t>(chord >> 8);
        if (down) {
            if ((mods & recomp::wintab::kStylusModifierCtrl) != 0) emit(0x11, true);
            if ((mods & recomp::wintab::kStylusModifierAlt) != 0) emit(0x12, true);
            if ((mods & recomp::wintab::kStylusModifierShift) != 0) emit(0x10, true);
            if ((mods & recomp::wintab::kStylusModifierWin) != 0) emit(0x5B, true);
            emit(vk, true);
        } else {
            emit(vk, false);
            if ((mods & recomp::wintab::kStylusModifierWin) != 0) emit(0x5B, false);
            if ((mods & recomp::wintab::kStylusModifierShift) != 0) emit(0x10, false);
            if ((mods & recomp::wintab::kStylusModifierAlt) != 0) emit(0x12, false);
            if ((mods & recomp::wintab::kStylusModifierCtrl) != 0) emit(0x11, false);
        }
    };
    for (size_t i = 0; i < wanted.size(); ++i) {
        if (wanted[i] == mapped_keyboard_chords_[i]) continue;
        if (mapped_keyboard_chords_[i] != 0) apply_chord(mapped_keyboard_chords_[i], false);
        if (wanted[i] != 0) apply_chord(wanted[i], true);
        mapped_keyboard_chords_[i] = wanted[i];
    }
}

void GuestPointerDispatcher::release_mapped_keyboard() noexcept {
    if (mapped_keyboard_chords_[0] == 0 && mapped_keyboard_chords_[1] == 0) return;
    NormalizedMotionPacket none{};
    none.mapped_keyboard_mask = 0;
    dispatch_mapped_keyboard(none);
    mapped_keyboard_chords_.fill(0);
    mapped_keyboard_refs_.fill(0);
}

void GuestPointerDispatcher::cancel_active_pointer() noexcept {
    auto& wm = WindowManager::instance();
    if (mapped_mouse_buttons_ != 0 && mapped_mouse_hwnd_ != 0) {
        WinRect rect{};
        if (wm.get_window_rect(mapped_mouse_hwnd_, &rect)) {
            int32_t lx = mapped_mouse_x_;
            int32_t ly = mapped_mouse_y_;
            if (wm.screen_to_client_coords(mapped_mouse_hwnd_, mapped_mouse_x_, mapped_mouse_y_,
                                           &lx, &ly)) {
                if ((mapped_mouse_buttons_ & 0x1u) != 0) {
                    wm.post_message_hwnd(mapped_mouse_hwnd_, kWmRButtonUp, 0ULL,
                                         pack_xy_lparam(lx, ly));
                }
                if ((mapped_mouse_buttons_ & 0x2u) != 0) {
                    wm.post_message_hwnd(mapped_mouse_hwnd_, kWmMButtonUp, 0ULL,
                                         pack_xy_lparam(lx, ly));
                }
            }
        }
    }
    mapped_mouse_buttons_ = 0;
    mapped_mouse_hwnd_ = 0;
    mapped_mouse_x_ = 0;
    mapped_mouse_y_ = 0;
    release_mapped_keyboard();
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
    // SAI retains both a WinTab context and normal pen WM_POINTER updates in
    // WinTab mode. Without the alternate-slot POC, keep the earlier mitigation
    // that hides eraser WM_POINTER so inverted cannot enter RectSelect and
    // grant a rectangle drag. With the POC active, inverted must flow through
    // WM_POINTER again: it now resolves to Eraser and this is the channel that
    // delivers the actual erasing stroke.
    const bool win_tab_active = WinTabManager::instance().active_context() != nullptr;
    const auto slot_state = recomp::wintab::StylusSlotOverride::instance().snapshot();
    const bool slot_override_active = slot_state.enabled && slot_state.applied;
    const bool win_tab_only_eraser =
        win_tab_active && pkt.tool == InputToolType::Eraser && !slot_override_active;
    if (pen_tool && !win_tab_only_eraser) {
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
    if (win_tab_only_eraser) return result;
    if (pen_tool && !pen_mouse_messages_allowed()) return result;
    // Pen/eraser pressure and tilt travel through the WinTab ring. The mouse
    // messages synthesized here carry ordinary (zero) extra info: SAI's SFL
    // modal loops explicitly discard mouse messages tagged MI_WP_SIGNATURE
    // while expecting WM_POINTER, which this HLE does not synthesize. Menus,
    // buttons and dialogs must therefore receive normal mouse semantics.
    constexpr uint64_t extra = 0ULL;

    auto post = [&](uint64_t hwnd, uint32_t message, uint64_t wparam) {
        if (hwnd == 0) return false;
        const bool is_client_mouse =
            message == kWmMouseMove || message == kWmLButtonDown || message == kWmLButtonUp ||
            message == kWmLButtonDblClk || message == kWmRButtonDown || message == kWmRButtonUp ||
            message == kWmMButtonDown || message == kWmMButtonUp;
        if (is_client_mouse) {
            if (!wm.post_client_mouse_message(hwnd, message, wparam, gx, gy, extra)) return false;
        } else {
            int32_t lx = gx, ly = gy;
            if (!wm.screen_to_client_coords(hwnd, gx, gy, &lx, &ly)) return false;
            if (!wm.post_message_hwnd(hwnd, message, wparam, pack_xy_lparam(lx, ly), extra)) return false;
        }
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

CanvasGestureRecognizer& CanvasGestureRecognizer::instance() {
    static CanvasGestureRecognizer inst;
    return inst;
}

void CanvasGestureRecognizer::reset_for_tests() noexcept {
    mode_ = Mode::Idle;
    canvas_hwnd_ = 0;
    primary_device_ = 0;
    primary_pointer_ = 0;
    buffered_count_ = 0;
    middle_down_ = false;
    pan_hwnd_ = 0;
    pan_x_ = pan_y_ = 0;
    finger_a_id_ = finger_b_id_ = 0;
    anchor_x_ = anchor_y_ = last_x_ = last_y_ = 0.0f;
    last_distance_ = wheel_remainder_ = 0.0f;
}

uint64_t CanvasGestureRecognizer::resolve_canvas_hwnd() {
    auto& wm = WindowManager::instance();
    if (canvas_hwnd_ != 0) {
        WinRect existing{};
        if (wm.get_window_rect(canvas_hwnd_, &existing)) return canvas_hwnd_;
        canvas_hwnd_ = 0;
    }
    const auto visible = wm.get_visible_windows_in_z_order();
    uint64_t main_hwnd = 0;
    int64_t best_area = 0;
    for (const auto& v : visible) {
        const int64_t area = static_cast<int64_t>(std::max(0, v.w)) * std::max(0, v.h);
        if (area > best_area) {
            best_area = area;
            main_hwnd = v.hwnd;
        }
    }
    if (main_hwnd == 0) return 0;

    // Pass 1: exact match for a sole full-size leaf child (SAI's classic layout).
    uint64_t fallback_leaf = 0;
    int64_t fallback_area = 0;
    for (const auto& v : visible) {
        if (v.hwnd == main_hwnd || v.w < 400 || v.h < 250) continue;
        if (wm.get_parent(v.hwnd) != main_hwnd) continue;
        const auto children = wm.get_child_windows(v.hwnd);
        if (children.empty()) continue;
        WinRect pane{};
        if (!wm.get_window_rect(v.hwnd, &pane)) continue;
        if (children.size() == 1u) {
            WinRect leaf{};
            if (wm.get_window_rect(children[0], &leaf) &&
                pane.left == leaf.left && pane.top == leaf.top &&
                pane.right == leaf.right && pane.bottom == leaf.bottom) {
                canvas_hwnd_ = children[0];
                return canvas_hwnd_;
            }
        }
        // Pass 2 candidate: largest leaf child covering most of the pane
        // (tolerates sibling scrollbars/rulers or small frame insets).
        for (uint64_t child : children) {
            WinRect leaf{};
            if (!wm.get_window_rect(child, &leaf)) continue;
            const int32_t lw = std::max(0, leaf.right - leaf.left);
            const int32_t lh = std::max(0, leaf.bottom - leaf.top);
            const int64_t larea = static_cast<int64_t>(lw) * lh;
            const int64_t parea = static_cast<int64_t>(std::max(1, v.w)) * std::max(1, v.h);
            if (lw >= 320 && lh >= 200 && larea * 4 >= parea * 3 && larea > fallback_area) {
                fallback_area = larea;
                fallback_leaf = child;
            }
        }
    }
    if (fallback_leaf != 0) {
        canvas_hwnd_ = fallback_leaf;
        return canvas_hwnd_;
    }
    return 0;
}

bool CanvasGestureRecognizer::is_canvas_point(int32_t gx, int32_t gy, bool allow_stale_nc_cache) {
    auto& wm = WindowManager::instance();
    const uint64_t canvas = resolve_canvas_hwnd();
    if (canvas == 0) return false;
    WinRect r{};
    if (!wm.get_window_rect(canvas, &r)) return false;
    if (gx < r.left || gx >= r.right || gy < r.top || gy >= r.bottom) return false;
    const uint64_t hit = wm.hit_test_window(gx, gy);
    if (hit == 0) return false;
    // Never interpret a dirty, absent, or incomplete non-client hit map as
    // HTCLIENT for two-finger gesture capture: SFL scrollbars are custom
    // hit-tested regions that can appear after a page switch without a window
    // resize, so gesture capture must fail open until Guest rebuilds the map.
    // Pointer-icon hiding passes allow_stale_nc_cache = true to reuse the
    // last-known map across transient InvalidateRect calls on pen down.
    if (!allow_stale_nc_cache && !wm.nonclient_hit_cache_ready(hit)) return false;
    // A fresh non-client hit (scrollbar, border, caption) also stays on the
    // native NC tracking path.
    if (wm.nonclient_hit_test_cached(hit, gx, gy) != 1 /*HTCLIENT*/) return false;
    if (hit == canvas) return true;
    // SAI2 nests the active document view inside the full-size canvas host
    // child. Accept canvas-sized descendants of the host while still rejecting
    // thin scrollbars/rulers and floating dialogs.
    bool is_descendant = false;
    uint64_t cur = hit;
    for (int depth = 0; depth < 8; ++depth) {
        cur = wm.get_parent(cur);
        if (cur == 0) break;
        if (cur == canvas) {
            is_descendant = true;
            break;
        }
    }
    if (is_descendant) {
        WinRect hr{};
        if (wm.get_window_rect(hit, &hr)) {
            const int32_t hw = std::max(0, hr.right - hr.left);
            const int32_t hh = std::max(0, hr.bottom - hr.top);
            const int32_t cw = std::max(1, r.right - r.left);
            const int32_t ch = std::max(1, r.bottom - r.top);
            const int64_t harea = static_cast<int64_t>(hw) * hh;
            const int64_t carea = static_cast<int64_t>(cw) * ch;
            return hw >= 320 && hh >= 200 && harea * 4 >= carea;
        }
    }
    return false;
}

bool CanvasGestureRecognizer::post_mouse(uint32_t message, uint64_t wparam, int32_t gx,
                                         int32_t gy) const {
    if (pan_hwnd_ == 0) return false;
    int32_t lx = gx, ly = gy;
    auto& wm = WindowManager::instance();
    if (!wm.screen_to_client_coords(pan_hwnd_, gx, gy, &lx, &ly)) return false;
    return wm.post_message_hwnd(pan_hwnd_, message, wparam, pack_xy_lparam(lx, ly), 0ULL);
}

void CanvasGestureRecognizer::release_injected_buttons() {
    if (middle_down_) {
        constexpr uint32_t kVkSpace = 0x20u;
        auto& wm = WindowManager::instance();
        post_mouse(kWmLButtonUp, 0ULL, pan_x_, pan_y_);
        ImeBridge::instance().set_pointer_button_state(kVkSpace, false);
        if (pan_hwnd_ != 0) {
            wm.post_message_hwnd(pan_hwnd_, kWmKeyUp, kVkSpace,
                                 static_cast<int64_t>(0xC0390001u), 0ULL);
        }
        middle_down_ = false;
    }
}

bool CanvasGestureRecognizer::promote_pending(bool ending, const CanvasTouchContact& end_contact,
                                               uint64_t time_ms) {
    if (buffered_count_ == 0) return false;
    auto& dispatcher = GuestPointerDispatcher::instance();
    for (size_t i = 0; i < buffered_count_; ++i) {
        const auto& sample = buffered_[i];
        NormalizedMotionPacket pkt{};
        pkt.tool = InputToolType::Finger;
        pkt.action = i == 0 ? InputAction::Down : InputAction::Move;
        pkt.device_id = sample.contact.device_id;
        pkt.pointer_id = sample.contact.pointer_id;
        pkt.phys_x = sample.contact.phys_x;
        pkt.phys_y = sample.contact.phys_y;
        pkt.pressure = 1.0f;
        pkt.time_ms = sample.time_ms;
        dispatcher.dispatch(pkt);
    }
    if (ending) {
        NormalizedMotionPacket pkt{};
        pkt.tool = InputToolType::Finger;
        pkt.action = InputAction::Up;
        pkt.device_id = end_contact.device_id;
        pkt.pointer_id = end_contact.pointer_id;
        pkt.phys_x = end_contact.phys_x;
        pkt.phys_y = end_contact.phys_y;
        pkt.pressure = 0.0f;
        pkt.time_ms = time_ms;
        dispatcher.dispatch(pkt);
    }
    buffered_count_ = 0;
    return true;
}

void CanvasGestureRecognizer::begin_gesture(const CanvasTouchContact& a,
                                             const CanvasTouchContact& b) {
    mode_ = Mode::Gesture;
    buffered_count_ = 0;
    pan_device_ = a.device_id;
    const uint64_t hit = WindowManager::instance().hit_test_window(a.guest_x, a.guest_y);
    pan_hwnd_ = hit != 0 ? hit : canvas_hwnd_;
    finger_a_id_ = a.pointer_id;
    finger_b_id_ = b.pointer_id;
    anchor_x_ = last_x_ = (static_cast<float>(a.guest_x) + static_cast<float>(b.guest_x)) * 0.5f;
    anchor_y_ = last_y_ = (static_cast<float>(a.guest_y) + static_cast<float>(b.guest_y)) * 0.5f;
    last_distance_ = std::hypot(static_cast<float>(a.guest_x - b.guest_x),
                                static_cast<float>(a.guest_y - b.guest_y));
    wheel_remainder_ = 0.0f;
    middle_down_ = false;
    pan_x_ = static_cast<int32_t>(std::lround(anchor_x_));
    pan_y_ = static_cast<int32_t>(std::lround(anchor_y_));
}

void CanvasGestureRecognizer::update_gesture(const CanvasTouchContact* contacts, size_t count,
                                              uint64_t /*time_ms*/) {
    const CanvasTouchContact* a = nullptr;
    const CanvasTouchContact* b = nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (contacts[i].pointer_id == finger_a_id_) a = &contacts[i];
        if (contacts[i].pointer_id == finger_b_id_) b = &contacts[i];
    }
    if (!a || !b) {
        release_injected_buttons();
        mode_ = Mode::Drain;
        return;
    }
    const float x = (static_cast<float>(a->guest_x) + static_cast<float>(b->guest_x)) * 0.5f;
    const float y = (static_cast<float>(a->guest_y) + static_cast<float>(b->guest_y)) * 0.5f;
    const int32_t ix = static_cast<int32_t>(std::lround(x));
    const int32_t iy = static_cast<int32_t>(std::lround(y));
    auto& wm = WindowManager::instance();

    // Pinch is accumulated in Windows wheel notches and delivered at the
    // centroid, so SAI keeps the same canvas point under the fingers.
    const float distance = std::hypot(static_cast<float>(a->guest_x - b->guest_x),
                                      static_cast<float>(a->guest_y - b->guest_y));
    bool emitted_wheel = false;
    if (distance > 1.0f && last_distance_ > 1.0f) {
        constexpr double kZoomPerWheelNotch = 1.15;
        wheel_remainder_ += static_cast<float>(
            std::log(static_cast<double>(distance / last_distance_)) * 120.0 /
            std::log(kZoomPerWheelNotch));
        const int32_t notches = static_cast<int32_t>(wheel_remainder_ / 120.0f);
        if (notches != 0) {
            emitted_wheel = true;
            // Release any active pan drag before wheel zoom so SAI2 does
            // not ignore or mis-handle WM_MOUSEWHEEL during a pan drag.
            release_injected_buttons();
            wm.set_cursor_pos(ix, iy);
            wheel_remainder_ -= static_cast<float>(notches * 120);
            const int32_t delta = std::clamp(notches * 120, -1200, 1200);
            const uint64_t wparam = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
            if (wm.get_focus() != pan_hwnd_) wm.request_focus_async(pan_hwnd_);
            wm.post_message_hwnd(pan_hwnd_, kWmMouseWheel, wparam,
                                 pack_xy_lparam(ix, iy), 0ULL);
            anchor_x_ = x;
            anchor_y_ = y;
            pan_x_ = ix;
            pan_y_ = iy;
        }
    }

    // Panning uses SAI's default Space + Left-button drag (middle-button drag
    // is not bound to pan on the target SAI2 setup). Keep cursor position
    // aligned with the message coordinates and avoid starting a pan on the
    // exact frame a pinch notch fires.
    if (!emitted_wheel) {
        constexpr uint32_t kVkSpace = 0x20u;
        constexpr int64_t kSpaceKeyDownLParam = 0x00390001LL;
        if (!middle_down_ && std::hypot(x - anchor_x_, y - anchor_y_) >= 6.0f) {
            if (wm.get_focus() != pan_hwnd_) wm.request_focus_async(pan_hwnd_);
            ImeBridge::instance().set_pointer_button_state(kVkSpace, true);
            wm.post_message_hwnd(pan_hwnd_, kWmKeyDown, kVkSpace, kSpaceKeyDownLParam, 0ULL);
            wm.set_cursor_pos(pan_x_, pan_y_);
            post_mouse(kWmMouseMove, 0ULL, pan_x_, pan_y_);
            if (post_mouse(kWmLButtonDown, kMkLButton, pan_x_, pan_y_)) {
                middle_down_ = true;
                last_x_ = anchor_x_;
                last_y_ = anchor_y_;
            } else {
                ImeBridge::instance().set_pointer_button_state(kVkSpace, false);
                wm.post_message_hwnd(pan_hwnd_, kWmKeyUp, kVkSpace,
                                     static_cast<int64_t>(0xC0390001u), 0ULL);
            }
        }
        if (middle_down_ && (ix != pan_x_ || iy != pan_y_)) {
            wm.set_cursor_pos(ix, iy);
            if (post_mouse(kWmMouseMove, kMkLButton, ix, iy)) {
                pan_x_ = ix;
                pan_y_ = iy;
                last_x_ = x;
                last_y_ = y;
            }
        }
    }
    last_distance_ = distance;
    last_x_ = x;
    last_y_ = y;
}

void CanvasGestureRecognizer::cancel_for_pen() {
    if (mode_ == Mode::Gesture) release_injected_buttons();
    mode_ = Mode::Idle;
    buffered_count_ = 0;
    middle_down_ = false;
}

bool CanvasGestureRecognizer::dispatch_frame(int32_t action_masked, int32_t changed_pointer_id,
                                              uint64_t time_ms,
                                              const CanvasTouchContact* contacts, size_t count) {
    // Android MotionEvent constants: DOWN=0, UP=1, MOVE=2, CANCEL=3,
    // POINTER_DOWN=5, POINTER_UP=6.
    const bool lifted = action_masked == 1 || action_masked == 6;
    std::array<CanvasTouchContact, kMaxContacts> active{};
    size_t n = 0;
    if (contacts) {
        for (size_t i = 0; i < count && n < active.size(); ++i) {
            if (lifted && contacts[i].pointer_id == changed_pointer_id) continue;
            active[n++] = contacts[i];
        }
    }
    if (action_masked == 3 || (n == 0 && mode_ != Mode::Pending)) {
        const bool owned = mode_ != Mode::Idle;
        if (mode_ == Mode::Gesture) release_injected_buttons();
        mode_ = Mode::Idle;
        buffered_count_ = 0;
        middle_down_ = false;
        return owned;
    }
    if (mode_ == Mode::Idle) {
        if (!contacts || action_masked != 0 || count != 1 ||
            contacts[0].pointer_id != changed_pointer_id ||
            !is_canvas_point(contacts[0].guest_x, contacts[0].guest_y)) {
            return false;
        }
        mode_ = Mode::Pending;
        primary_device_ = contacts[0].device_id;
        primary_pointer_ = contacts[0].pointer_id;
        buffered_[0] = Sample{contacts[0], time_ms};
        buffered_count_ = 1;
        return true;
    }
    if (mode_ == Mode::Drain) return true;

    auto find_primary = [&]() -> const CanvasTouchContact* {
        for (size_t i = 0; i < count; ++i) {
            if (contacts[i].pointer_id == primary_pointer_ &&
                contacts[i].device_id == primary_device_) return &contacts[i];
        }
        return nullptr;
    };
    if (mode_ == Mode::Pending) {
        const CanvasTouchContact* primary = find_primary();
        if (!primary) {
            mode_ = Mode::Drain;
            buffered_count_ = 0;
            return true;
        }
        if (lifted && changed_pointer_id == primary_pointer_) {
            if (n == 0) {
                promote_pending(true, *primary, time_ms);
                mode_ = Mode::Idle;
            } else {
                mode_ = Mode::Drain;
                buffered_count_ = 0;
            }
            return true;
        }
        const CanvasTouchContact* second = nullptr;
        for (size_t i = 0; i < n; ++i) {
            if (active[i].pointer_id != primary_pointer_ ||
                active[i].device_id != primary_device_) {
                second = &active[i];
                break;
            }
        }
        if (second) {
            if (is_canvas_point(second->guest_x, second->guest_y)) {
                begin_gesture(*primary, *second);
            } else {
                mode_ = Mode::Drain; // One contact outside the canvas: never draw or pan.
                buffered_count_ = 0;
            }
            return true;
        }
        if (buffered_count_ < kMaxBuffered) {
            buffered_[buffered_count_++] = Sample{*primary, time_ms};
        }
        const auto& down = buffered_[0].contact;
        const float distance = std::hypot(static_cast<float>(primary->guest_x - down.guest_x),
                                          static_cast<float>(primary->guest_y - down.guest_y));
        if (distance >= 12.0f || buffered_count_ == kMaxBuffered) {
            promote_pending(false, *primary, time_ms);
            mode_ = Mode::Idle;
        }
        return true;
    }
    if (mode_ == Mode::Gesture) {
        if (n < 2) {
            release_injected_buttons();
            mode_ = Mode::Drain;
            return true;
        }
        update_gesture(active.data(), n, time_ms);
        return true;
    }
    return true;
}

} // namespace recomp::input
