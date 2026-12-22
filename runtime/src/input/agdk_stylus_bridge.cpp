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

thread_local uint64_t t_last_msg_extra_info = 0;
thread_local uint32_t t_current_queued_message_time = 0;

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
    last_stylus_eraser_ = false;
    last_stylus_x_ = 0.0f;
    last_stylus_y_ = 0.0f;
    last_stylus_pressure_ = 0.0f;
    last_stylus_tilt_ = 0.0f;
    last_stylus_orient_ = 0.0f;
    last_stylus_ms_ = 0;
    next_serial_.store(1u, std::memory_order_relaxed);
}

bool StylusInputRouter::process_packet(const NormalizedMotionPacket& pkt) {
    auto wt_ctx = WinTabManager::instance().active_context();

    auto notify_wake = [&](uint32_t serial, uint64_t time_ms) {
        if (!wt_ctx || !(wt_ctx->lc.lcOptions & kCxoMessages)) return;
        bool expected = false;
        if (wt_ctx->wt_msg_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            gui::WinMsg64 m{};
            m.hwnd = wt_ctx->hwnd;
            m.message = wt_ctx->lc.lcMsgBase;
            m.wParam = serial;
            m.lParam = static_cast<int64_t>(wt_ctx->hctx);
            m.time = static_cast<uint32_t>(time_ms);
            gui::WindowManager::instance().post_message(wt_ctx->owner_tid, m, 0ULL);
        }
    };

    // Android may report a system ACTION_CANCEL (or FLAG_CANCELED) using the
    // index of a finger/palm rather than the stylus pointer. Always finish the
    // active pen transaction before handling it as a palm/cancel event.
    const bool is_global_cancel = pkt.action == InputAction::Cancel;
    auto emit_stored_up = [&](uint64_t time_ms) -> uint32_t {
        const uint32_t serial = next_serial_.fetch_add(1u, std::memory_order_relaxed);
        if (!wt_ctx) return serial;
        RawStylusSample s{};
        s.serial = serial;
        s.time_ms = static_cast<uint32_t>(time_ms);
        s.norm_x = last_stylus_x_ / surface_w_;
        s.norm_y = last_stylus_y_ / surface_h_;
        s.pressure = 0.0f;
        convert_tilt_orientation(last_stylus_tilt_, last_stylus_orient_, last_stylus_eraser_,
                                 s.azimuth_10, s.altitude_10);
        s.buttons = 0u;
        s.cursor_id = last_stylus_eraser_ ? 1u : 0u;
        s.status_flags = kTpsProximity | (last_stylus_eraser_ ? kTpsInvert : 0u);
        s.is_state_edge = true;
        wt_ctx->ring.try_push(s);
        wt_ctx->record_serial(s);
        return serial;
    };

    if (is_global_cancel) {
        const bool had_active_stroke = stylus_down_;
        uint32_t serial = 0;
        if (had_active_stroke) {
            serial = emit_stored_up(pkt.time_ms);
            stylus_down_ = false;
        }
        active_dev_id_ = -1;
        active_ptr_id_ = -1;
        stylus_in_proximity_ = false;
        last_stylus_ms_ = pkt.time_ms;
        if (had_active_stroke) notify_wake(serial, pkt.time_ms);
        // Return true so the dispatcher also cancels any mouse transaction and
        // releases a capture left behind by the interrupted gesture.
        return true;
    }

    // 1. Finger palm-rejection guard (Appendix E.3.1 #1: reject during proximity + 150ms post-hover)
    if (pkt.tool == InputToolType::Finger) {
        // Never reject the terminal event of a finger that may already own a
        // synthetic mouse stroke. If pen proximity starts mid-touch, the UP or
        // CANCEL must reach GuestPointerDispatcher to release that button and
        // clear the two-finger gesture; Moves remain filtered by proximity.
        if (pkt.action == InputAction::Up || pkt.action == InputAction::Cancel) return true;
        if (stylus_in_proximity_ || (pkt.time_ms >= last_stylus_ms_ && (pkt.time_ms - last_stylus_ms_) < 150ULL)) {
            return false; // Rejected palm touch
        }
        return true;
    }

    // 2. Physical mouse bypasses WinTab. Producing Guest mouse messages is
    // exclusively GuestPointerDispatcher's job (after this filter accepts).
    if (pkt.tool == InputToolType::Mouse) {
        return true;
    }

    // 3. Stylus / Eraser session isolation by (deviceId, pointerId)
    const bool is_eraser = (pkt.tool == InputToolType::Eraser);
    const bool is_down = (pkt.action == InputAction::Down);
    const bool is_up = (pkt.action == InputAction::Up);
    const bool is_hover = (pkt.action == InputAction::HoverEnter ||
                           pkt.action == InputAction::HoverMove ||
                           pkt.action == InputAction::HoverExit);

    if (is_down) {
        if (stylus_down_) {
            // A new tip-down always starts a fresh transaction. Close the old
            // pointer with a guaranteed lift packet even if Android lost its UP
            // or reused/changed the pointer id.
            const uint32_t serial = emit_stored_up(pkt.time_ms);
            notify_wake(serial, pkt.time_ms);
            stylus_down_ = false;
        }
        active_dev_id_ = pkt.device_id;
        active_ptr_id_ = pkt.pointer_id;
        stylus_down_ = true;
        stylus_in_proximity_ = true;
    } else if (stylus_down_ && (pkt.device_id != active_dev_id_ || pkt.pointer_id != active_ptr_id_)) {
        return false; // Strict session isolation
    }

    last_stylus_ms_ = pkt.time_ms;
    if (pkt.action == InputAction::HoverEnter || pkt.action == InputAction::HoverMove ||
        (pkt.action == InputAction::Move && !stylus_down_)) {
        // Some OEM stylus drivers report proximity motion as plain MOVE.
        stylus_in_proximity_ = true;
    }
    if (pkt.action == InputAction::HoverExit) {
        stylus_in_proximity_ = false;
    }
    const bool hover_exit_closes_stroke = pkt.action == InputAction::HoverExit && stylus_down_;
    if (is_up || hover_exit_closes_stroke) {
        stylus_down_ = false;
    }

    const uint32_t status_flags =
        (pkt.action == InputAction::HoverExit ? 0u : kTpsProximity) | (is_eraser ? kTpsInvert : 0u);

    auto push_sample = [&](float rx, float ry, float press, float tilt, float orient, uint32_t t_ms,
                           bool tip_contact, bool is_edge) -> uint32_t {
        const uint32_t serial = next_serial_.fetch_add(1u, std::memory_order_relaxed);
        last_stylus_eraser_ = is_eraser;
        last_stylus_x_ = rx;
        last_stylus_y_ = ry;
        last_stylus_pressure_ = press;
        last_stylus_tilt_ = tilt;
        last_stylus_orient_ = orient;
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
    const bool closes_stroke = is_up || hover_exit_closes_stroke;
    const bool cur_tip = stylus_down_ && !is_hover && !closes_stroke;
    last_serial = push_sample(pkt.phys_x, pkt.phys_y, pkt.pressure, pkt.tilt_rad, pkt.orient_rad,
                              static_cast<uint32_t>(pkt.time_ms), cur_tip, (is_down || closes_stroke));

    // 6. Coalesced WT_PACKET wake notification (1 wake message per batch)
    notify_wake(last_serial, pkt.time_ms);

    // 7. No Win32 mouse synthesis here. The JNI boundary calls the single
    // GuestPointerDispatcher after this function accepts the packet. That
    // keeps the final point, history samples and physical mouse on one path.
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
