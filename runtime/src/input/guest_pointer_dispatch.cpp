#include "guest_pointer_dispatch.hpp"
#include "application_runtime.hpp"
#include "canvas_gesture.hpp"
#include "ime_bridge.hpp"
#include "pointer_hle.hpp"

#include "user32_queue.hpp"
#include "win32_input_constants.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace recomp::input {
using namespace recomp::gui;
using namespace recomp::win32;
using namespace recomp::wintab;

namespace {
uint8_t keyboard_scancode(uint8_t vk, bool& extended) noexcept {
    extended = false;
    static constexpr uint8_t kLetterScancodes[26] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
    };
    if (vk >= 'A' && vk <= 'Z') return kLetterScancodes[vk - 'A'];
    if (vk == kVk0) return 0x0B;
    if (vk >= kVk1 && vk <= kVk9) return static_cast<uint8_t>(vk - kVk1 + 0x02);
    if (vk >= kVkF1 && vk <= kVkF10) return static_cast<uint8_t>(vk - kVkF1 + 0x3B);
    switch (vk) {
    case kVkBack: return 0x0E;
    case kVkTab: return 0x0F;
    case kVkReturn: return 0x1C;
    case kVkShift: return 0x2A;
    case kVkControl: return 0x1D;
    case kVkMenu: return 0x38;
    case kVkEscape: return 0x01;
    case kVkSpace: return 0x39;
    case kVkLeft: extended = true; return 0x4B;
    case kVkUp: extended = true; return 0x48;
    case kVkRight: extended = true; return 0x4D;
    case kVkDown: extended = true; return 0x50;
    case kVkInsert: extended = true; return 0x52;
    case kVkDelete: extended = true; return 0x53;
    case kVkLWin: extended = true; return 0x5B;
    case kVkOem1: return 0x27;
    case kVkOemPlus: return 0x0D;
    case kVkOemComma: return 0x33;
    case kVkOemMinus: return 0x0C;
    case kVkOemPeriod: return 0x34;
    case kVkOem2: return 0x35;
    case kVkOem3: return 0x29;
    case kVkOem4: return 0x1A;
    case kVkOem5: return 0x2B;
    case kVkOem6: return 0x1B;
    case kVkOem7: return 0x28;
    case kVkF11: return 0x57;
    case kVkF12: return 0x58;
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
            if ((mods & recomp::wintab::kStylusModifierCtrl) != 0) emit(kVkControl, true);
            if ((mods & recomp::wintab::kStylusModifierAlt) != 0) emit(kVkMenu, true);
            if ((mods & recomp::wintab::kStylusModifierShift) != 0) emit(kVkShift, true);
            if ((mods & recomp::wintab::kStylusModifierWin) != 0) emit(kVkLWin, true);
            emit(vk, true);
        } else {
            emit(vk, false);
            if ((mods & recomp::wintab::kStylusModifierWin) != 0) emit(kVkLWin, false);
            if ((mods & recomp::wintab::kStylusModifierShift) != 0) emit(kVkShift, false);
            if ((mods & recomp::wintab::kStylusModifierAlt) != 0) emit(kVkMenu, false);
            if ((mods & recomp::wintab::kStylusModifierCtrl) != 0) emit(kVkControl, false);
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
    const auto input_policy = recomp::apps::get_application_input_policy();
    const bool win_tab_only_eraser =
        win_tab_active && pkt.tool == InputToolType::Eraser &&
        input_policy.suppress_win_tab_eraser_pointer;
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

CanvasGesturePolicy* CanvasGestureRecognizer::active_policy() const noexcept {
    return policy_override_ ? policy_override_
                            : recomp::apps::get_application_canvas_gesture_policy();
}

uint64_t CanvasGestureRecognizer::canvas_hwnd() const noexcept {
    auto* policy = active_policy();
    return policy ? policy->surface_hwnd() : 0ULL;
}

void CanvasGestureRecognizer::reset_for_tests() noexcept {
    mode_ = Mode::Idle;
    primary_device_ = 0;
    primary_pointer_ = 0;
    buffered_count_ = 0;
    pan_active_ = false;
    pan_x_ = pan_y_ = 0;
    finger_a_id_ = finger_b_id_ = 0;
    anchor_x_ = anchor_y_ = last_x_ = last_y_ = 0.0f;
    last_distance_ = wheel_remainder_ = 0.0f;
    if (auto* policy = active_policy()) {
        policy->reset_for_tests();
    }
}

bool CanvasGestureRecognizer::is_canvas_point(int32_t gx, int32_t gy, bool allow_stale_nc_cache) {
    auto* policy = active_policy();
    return policy ? policy->is_gesture_surface_point(gx, gy, allow_stale_nc_cache) : false;
}

void CanvasGestureRecognizer::end_active_gesture() {
    if (auto* policy = active_policy()) {
        policy->on_gesture_end();
    }
    pan_active_ = false;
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
    finger_a_id_ = a.pointer_id;
    finger_b_id_ = b.pointer_id;
    anchor_x_ = last_x_ = (static_cast<float>(a.guest_x) + static_cast<float>(b.guest_x)) * 0.5f;
    anchor_y_ = last_y_ = (static_cast<float>(a.guest_y) + static_cast<float>(b.guest_y)) * 0.5f;
    last_distance_ = std::hypot(static_cast<float>(a.guest_x - b.guest_x),
                                static_cast<float>(a.guest_y - b.guest_y));
    wheel_remainder_ = 0.0f;
    pan_active_ = false;
    pan_x_ = static_cast<int32_t>(std::lround(anchor_x_));
    pan_y_ = static_cast<int32_t>(std::lround(anchor_y_));
    if (auto* policy = active_policy()) {
        const uint64_t hit = WindowManager::instance().hit_test_window(a.guest_x, a.guest_y);
        policy->on_gesture_begin(hit != 0 ? hit : policy->surface_hwnd(), pan_x_, pan_y_);
    }
}

void CanvasGestureRecognizer::update_gesture(const CanvasTouchContact* contacts, size_t count,
                                              uint64_t /*time_ms*/) {
    auto* policy = active_policy();
    const CanvasTouchContact* a = nullptr;
    const CanvasTouchContact* b = nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (contacts[i].pointer_id == finger_a_id_) a = &contacts[i];
        if (contacts[i].pointer_id == finger_b_id_) b = &contacts[i];
    }
    if (!a || !b || !policy) {
        end_active_gesture();
        mode_ = Mode::Drain;
        return;
    }
    const float x = (static_cast<float>(a->guest_x) + static_cast<float>(b->guest_x)) * 0.5f;
    const float y = (static_cast<float>(a->guest_y) + static_cast<float>(b->guest_y)) * 0.5f;
    const int32_t ix = static_cast<int32_t>(std::lround(x));
    const int32_t iy = static_cast<int32_t>(std::lround(y));

    // Accumulate pinch scale changes into discrete zoom notches at the centroid.
    const float distance = std::hypot(static_cast<float>(a->guest_x - b->guest_x),
                                      static_cast<float>(a->guest_y - b->guest_y));
    bool emitted_zoom = false;
    if (distance > 1.0f && last_distance_ > 1.0f) {
        constexpr double kZoomPerWheelNotch = 1.15;
        wheel_remainder_ += static_cast<float>(
            std::log(static_cast<double>(distance / last_distance_)) * 120.0 /
            std::log(kZoomPerWheelNotch));
        const int32_t notches = static_cast<int32_t>(wheel_remainder_ / 120.0f);
        if (notches != 0) {
            wheel_remainder_ -= static_cast<float>(notches * 120);
            if (policy->on_zoom_notches(notches, ix, iy)) {
                emitted_zoom = true;
                pan_active_ = false;
                anchor_x_ = x;
                anchor_y_ = y;
                pan_x_ = ix;
                pan_y_ = iy;
            }
        }
    }

    // Delegate panning beyond slop threshold on frames that did not emit a zoom notch.
    if (!emitted_zoom) {
        if (!pan_active_ && std::hypot(x - anchor_x_, y - anchor_y_) >= 6.0f) {
            if (policy->on_pan_begin(pan_x_, pan_y_)) {
                pan_active_ = true;
                last_x_ = anchor_x_;
                last_y_ = anchor_y_;
            }
        }
        if (pan_active_ && (ix != pan_x_ || iy != pan_y_)) {
            if (policy->on_pan_move(ix, iy)) {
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
    if (mode_ == Mode::Gesture) end_active_gesture();
    mode_ = Mode::Idle;
    buffered_count_ = 0;
    pan_active_ = false;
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
        if (mode_ == Mode::Gesture) end_active_gesture();
        mode_ = Mode::Idle;
        buffered_count_ = 0;
        pan_active_ = false;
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
                mode_ = Mode::Drain; // One contact outside the gesture surface: never draw or pan.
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
            end_active_gesture();
            mode_ = Mode::Drain;
            return true;
        }
        update_gesture(active.data(), n, time_ms);
        return true;
    }
    return true;
}

} // namespace recomp::input
