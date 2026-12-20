#include "ime_bridge.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

#ifdef RECOMP_HAS_AGDK
#include <android/input.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>
#endif

namespace recomp::gui {

// Official Windows pen/touch-derived mouse signature for GetMessageExtraInfo() (Appendix E.3.1 #3)
inline constexpr uint64_t kMiWpSignature = 0x00000000FF515700ULL;
thread_local uint64_t t_last_msg_extra_info = 0;

uint64_t hle_GetMessageExtraInfo() noexcept {
    return t_last_msg_extra_info;
}

} // namespace recomp::gui

namespace recomp::wintab {

namespace {

constexpr float kRadToDeg = 57.29577951308232f;

void convert_tilt_orientation(float tilt_rad, float orient_rad, bool is_eraser,
                              int32_t& out_azim, int32_t& out_alt) noexcept {
    float az_deg = std::fmod(orient_rad * kRadToDeg, 360.0f);
    if (az_deg < 0.0f) az_deg += 360.0f;
    out_azim = static_cast<int32_t>(std::lround(az_deg * 10.0f)) % 3600;
    const float tilt_deg = std::clamp(tilt_rad * kRadToDeg, 0.0f, 90.0f);
    const int32_t alt = static_cast<int32_t>(std::lround((90.0f - tilt_deg) * 10.0f));
    out_alt = is_eraser ? -alt : alt;
}

uint32_t pack_wintab_buttons(bool tip_down, uint32_t btn_mask) noexcept {
    uint32_t b = tip_down ? 0x01u : 0x00u;
    if (btn_mask & 0x01u) b |= 0x02u; // Stylus primary side button
    if (btn_mask & 0x02u) b |= 0x04u; // Stylus secondary side button
    return b;
}

int64_t pack_xy_lp(int32_t x, int32_t y) noexcept {
    const uint32_t lo = static_cast<uint16_t>(static_cast<int16_t>(x));
    const uint32_t hi = static_cast<uint16_t>(static_cast<int16_t>(y));
    return static_cast<int64_t>(lo | (hi << 16));
}

} // namespace

StylusInputRouter& StylusInputRouter::instance() {
    static StylusInputRouter inst;
    return inst;
}

void StylusInputRouter::set_surface_metrics(float surface_w, float surface_h, float dpi_scale) noexcept {
    surface_w_ = (surface_w > 1.0f) ? surface_w : 1.0f;
    surface_h_ = (surface_h > 1.0f) ? surface_h : 1.0f;
    dpi_scale_ = (dpi_scale > 0.1f) ? dpi_scale : 1.0f;
    WinTabManager::instance().set_logical_desktop(
        static_cast<int32_t>(surface_w_ / dpi_scale_),
        static_cast<int32_t>(surface_h_ / dpi_scale_));
}

void StylusInputRouter::reset_for_tests() noexcept {
    active_dev_id_ = -1;
    active_ptr_id_ = -1;
    stylus_down_ = false;
    stylus_in_proximity_ = false;
    last_stylus_ms_ = 0;
    next_serial_.store(1u, std::memory_order_relaxed);
}

bool StylusInputRouter::process_packet(const NormalizedMotionPacket& pkt) {
    // 1. Finger palm-rejection guard (Appendix E.3.1 #1: reject during proximity + 150ms post-hover)
    if (pkt.tool == InputToolType::Finger) {
        if (stylus_in_proximity_ || (pkt.time_ms >= last_stylus_ms_ && (pkt.time_ms - last_stylus_ms_) < 150ULL)) {
            return false; // Rejected palm touch
        }
        input::ImeBridge::instance().on_touch_event(
            pkt.action == InputAction::Down,
            pkt.action == InputAction::Up || pkt.action == InputAction::Cancel,
            pkt.phys_x, pkt.phys_y, 0.0f, 0.0f, static_cast<uint32_t>(pkt.time_ms));
        return true;
    }

    // 2. Physical mouse routed directly without touching WinTab
    if (pkt.tool == InputToolType::Mouse) {
        if (pkt.action == InputAction::Down) {
            input::ImeBridge::instance().on_physical_mouse_button(0, true, pkt.phys_x, pkt.phys_y,
                                                                  static_cast<uint32_t>(pkt.time_ms));
        } else if (pkt.action == InputAction::Up || pkt.action == InputAction::Cancel) {
            input::ImeBridge::instance().on_physical_mouse_button(0, false, pkt.phys_x, pkt.phys_y,
                                                                  static_cast<uint32_t>(pkt.time_ms));
        } else {
            input::ImeBridge::instance().on_physical_mouse_move(pkt.phys_x, pkt.phys_y,
                                                                static_cast<uint32_t>(pkt.time_ms));
        }
        return true;
    }

    // 3. Stylus / Eraser session isolation by (deviceId, pointerId)
    const bool is_eraser = (pkt.tool == InputToolType::Eraser);
    const bool is_down = (pkt.action == InputAction::Down);
    const bool is_up = (pkt.action == InputAction::Up || pkt.action == InputAction::Cancel);
    const bool is_hover = (pkt.action == InputAction::HoverEnter ||
                           pkt.action == InputAction::HoverMove ||
                           pkt.action == InputAction::HoverExit);

    if (is_down) {
        if (stylus_down_ && (pkt.device_id != active_dev_id_ || pkt.pointer_id != active_ptr_id_)) {
            return false; // Ignore secondary stylus while primary stroke is active
        }
        active_dev_id_ = pkt.device_id;
        active_ptr_id_ = pkt.pointer_id;
        stylus_down_ = true;
        stylus_in_proximity_ = true;
    } else if (stylus_down_ && (pkt.device_id != active_dev_id_ || pkt.pointer_id != active_ptr_id_)) {
        return false; // Strict session isolation
    }

    last_stylus_ms_ = pkt.time_ms;
    if (pkt.action == InputAction::HoverEnter || pkt.action == InputAction::HoverMove) {
        stylus_in_proximity_ = true;
    }
    if (pkt.action == InputAction::HoverExit) {
        stylus_in_proximity_ = false;
    }
    if (is_up) {
        stylus_down_ = false;
    }

    auto wt_ctx = WinTabManager::instance().active_context();
    const uint32_t status_flags =
        (pkt.action == InputAction::HoverExit ? 0u : kTpsProximity) | (is_eraser ? kTpsInvert : 0u);

    auto push_sample = [&](float rx, float ry, float press, float tilt, float orient, uint32_t t_ms,
                           bool tip_contact, bool is_edge) -> uint32_t {
        const uint32_t serial = next_serial_.fetch_add(1u, std::memory_order_relaxed);
        if (!wt_ctx) return serial;
        RawStylusSample s{};
        s.serial = serial;
        s.time_ms = t_ms;
        s.norm_x = rx / surface_w_;
        s.norm_y = ry / surface_h_;
        s.pressure = tip_contact ? std::clamp(press, 0.0f, 1.0f) : 0.0f;
        convert_tilt_orientation(tilt, orient, is_eraser, s.azimuth_10, s.altitude_10);
        s.buttons = pack_wintab_buttons(tip_contact, pkt.android_buttons);
        s.cursor_id = is_eraser ? 1u : 0u;
        s.status_flags = status_flags;
        s.is_state_edge = is_edge;
        wt_ctx->ring.try_push(s);
        wt_ctx->record_serial(s);
        return serial;
    };

    // 4. Expand ALL historical samples strictly into WinTab SPSC queue (NEVER emit mouse msgs for history!)
    uint32_t last_serial = 0;
    if (wt_ctx && pkt.history && pkt.history_count > 0 && !is_up) {
        for (size_t h = 0; h < pkt.history_count; ++h) {
            const auto& hp = pkt.history[h];
            last_serial = push_sample(hp.phys_x, hp.phys_y, hp.pressure, hp.tilt_rad, hp.orient_rad,
                                      hp.time_ms, stylus_down_, /*is_edge=*/false);
        }
    }

    // 5. Push final point of this event (DOWN/UP/CANCEL marked is_edge=true to bypass ring-full drop!)
    const bool cur_tip = stylus_down_ && !is_hover && !is_up;
    last_serial = push_sample(pkt.phys_x, pkt.phys_y, pkt.pressure, pkt.tilt_rad, pkt.orient_rad,
                              static_cast<uint32_t>(pkt.time_ms), cur_tip, (is_down || is_up));

    // 6. Coalesced WT_PACKET wake notification (1 wake message per batch)
    if (wt_ctx && (wt_ctx->lc.lcOptions & kCxoMessages)) {
        bool expected = false;
        if (wt_ctx->wt_msg_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            gui::WinMsg64 m{};
            m.hwnd = wt_ctx->hwnd;
            m.message = wt_ctx->lc.lcMsgBase;
            m.wParam = last_serial;
            m.lParam = static_cast<int64_t>(wt_ctx->hctx);
            m.time = static_cast<uint32_t>(pkt.time_ms);
            gui::WindowManager::instance().post_message(wt_ctx->owner_tid, m, 0ULL);
        }
    }

    // 7. CXO_SYSTEM gate + MI_WP_SIGNATURE-tagged final-point mouse message (Appendix E.3.1 #2 & #3)
    const bool allow_sys_mouse = (!wt_ctx) || ((wt_ctx->lc.lcOptions & kCxoSystem) != 0);
    if (allow_sys_mouse && pkt.action != InputAction::HoverExit) {
        auto& wm = gui::WindowManager::instance();
        const int32_t lx = static_cast<int32_t>(std::lround(pkt.phys_x / dpi_scale_));
        const int32_t ly = static_cast<int32_t>(std::lround(pkt.phys_y / dpi_scale_));
        const uint64_t target_hwnd = wm.hit_test_window(lx, ly);
        if (target_hwnd != 0) {
            gui::WinRect wr{};
            wm.get_window_rect(target_hwnd, &wr);
            const int64_t lp = pack_xy_lp(lx - wr.left, ly - wr.top);
            const uint64_t extra = gui::kMiWpSignature | static_cast<uint64_t>(pkt.pointer_id & 0xFF);
            const uint32_t msg = is_down ? gui::kWmLButtonDown
                                         : (is_up ? gui::kWmLButtonUp : gui::kWmMouseMove);
            wm.post_message_hwnd(target_hwnd, msg, is_down ? 1ULL : 0ULL, lp, extra);
        }
    }
    return true;
}

#ifdef RECOMP_HAS_AGDK
void init_agdk_stylus_axes(android_app* app) {
    android_app_set_motion_event_filter(app, [](const GameActivityMotionEvent* ev) -> bool {
        const int32_t src = ev->source;
        return (src & AINPUT_SOURCE_STYLUS) != 0 || (src & AINPUT_SOURCE_BLUETOOTH_STYLUS) != 0 ||
               (src & AINPUT_SOURCE_MOUSE) != 0 || (src & AINPUT_SOURCE_MOUSE_RELATIVE) != 0 ||
               (src & AINPUT_SOURCE_TOUCHSCREEN) != 0 || (src & AINPUT_SOURCE_TOUCHPAD) != 0;
    });
    constexpr int32_t kAxes[] = {
        AMOTION_EVENT_AXIS_X,           AMOTION_EVENT_AXIS_Y,           AMOTION_EVENT_AXIS_PRESSURE,
        AMOTION_EVENT_AXIS_TILT,        AMOTION_EVENT_AXIS_ORIENTATION, AMOTION_EVENT_AXIS_DISTANCE,
        AMOTION_EVENT_AXIS_TOUCH_MAJOR, AMOTION_EVENT_AXIS_VSCROLL,     AMOTION_EVENT_AXIS_HSCROLL,
    };
    for (int32_t axis : kAxes) {
        GameActivityPointerAxes_enableAxis(axis);
    }
}
#endif

} // namespace recomp::wintab
