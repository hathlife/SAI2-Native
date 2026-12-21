#include "guest_pointer_dispatch.hpp"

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
    hover_hwnd_ = 0;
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

    const bool pen_tool = pkt.tool == InputToolType::Stylus || pkt.tool == InputToolType::Eraser;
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

    if (pkt.action == InputAction::Down) {
        if (pressed_button_ != 0) return result; // one captured pointer per Guest input stream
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
        }
        return result;
    }

    if (pkt.action == InputAction::Move) {
        if (pressed_button_ != 0 && pressed_hwnd_ != 0 && window_alive(pressed_hwnd_)) {
            post(pressed_hwnd_, kWmMouseMove, button_state(pressed_button_));
        } else {
            pressed_button_ = 0;
            pressed_hwnd_ = 0;
            hover_to(wm.hit_test_window(gx, gy));
        }
        return result;
    }

    if (pkt.action == InputAction::Up || pkt.action == InputAction::Cancel) {
        if (pressed_button_ != 0 && pressed_hwnd_ != 0 && window_alive(pressed_hwnd_)) {
            post(pressed_hwnd_, button_up_msg(pressed_button_), 0ULL);
        }
        pressed_button_ = 0;
        pressed_hwnd_ = 0;
        if (pkt.action == InputAction::Cancel) leave_hover();
        return result;
    }

    if (pkt.action == InputAction::HoverEnter || pkt.action == InputAction::HoverMove) {
        if (pressed_button_ == 0) hover_to(wm.hit_test_window(gx, gy));
        return result;
    }
    if (pkt.action == InputAction::HoverExit) {
        leave_hover();
        return result;
    }
    result.consumed = false;
    return result;
}

} // namespace recomp::input
