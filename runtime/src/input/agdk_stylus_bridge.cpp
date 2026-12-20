#include "user32_queue.hpp"
#include "wintab_hle.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#ifdef RECOMP_HAS_AGDK
#include <android/input.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>
#endif

namespace recomp::gui {

// Windows pen/touch-derived mouse message signature returned by GetMessageExtraInfo()
// so SAI 2 deduplicates stylus-originated WM_MOUSEMOVE/LBUTTON against WinTab packets.
inline constexpr uint64_t kMiWpSignature = 0x00000000FF515700ULL;
thread_local uint64_t t_last_msg_extra_info = 0;

uint64_t hle_GetMessageExtraInfo() noexcept {
    return t_last_msg_extra_info;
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

class AgdkStylusBridge {
public:
    static AgdkStylusBridge& instance() {
        static AgdkStylusBridge inst;
        return inst;
    }

    void set_surface_metrics(float surface_w, float surface_h, float dpi_scale) noexcept {
        surface_w_ = (surface_w > 1.0f) ? surface_w : 1.0f;
        surface_h_ = (surface_h > 1.0f) ? surface_h : 1.0f;
        dpi_scale_ = (dpi_scale > 0.1f) ? dpi_scale : 1.0f;
        wintab::WinTabManager::instance().set_logical_desktop(
            static_cast<int32_t>(surface_w_ / dpi_scale_),
            static_cast<int32_t>(surface_h_ / dpi_scale_));
    }

    void drain_agdk_input_buffer(android_app* app) {
        android_input_buffer* ibuf = android_app_swap_input_buffers(app);
        if (!ibuf) return;
        for (uint64_t i = 0; i < ibuf->motionEventsCount; ++i) {
            process_motion_event(&ibuf->motionEvents[i]);
        }
        android_app_clear_motion_events(ibuf);
    }

private:
    static constexpr float kRadToDeg = 57.29577951308232f;

    static void convert_tilt_orientation(float tilt_rad, float orient_rad, bool is_eraser,
                                         int32_t& out_azim, int32_t& out_alt) noexcept {
        float az_deg = std::fmod(orient_rad * kRadToDeg, 360.0f);
        if (az_deg < 0.0f) az_deg += 360.0f;
        out_azim = static_cast<int32_t>(std::lround(az_deg * 10.0f)) % 3600;
        const float tilt_deg = std::clamp(tilt_rad * kRadToDeg, 0.0f, 90.0f);
        const int32_t alt = static_cast<int32_t>(std::lround((90.0f - tilt_deg) * 10.0f));
        out_alt = is_eraser ? -alt : alt;
    }

    static uint32_t pack_wintab_buttons(bool tip_down, int32_t android_btn_state) noexcept {
        uint32_t b = tip_down ? 0x01u : 0x00u;
        if (android_btn_state & AMOTION_EVENT_BUTTON_STYLUS_PRIMARY) b |= 0x02u;
        if (android_btn_state & AMOTION_EVENT_BUTTON_STYLUS_SECONDARY) b |= 0x04u;
        return b;
    }

    void process_motion_event(const GameActivityMotionEvent* ev) {
        if (!ev || ev->pointerCount <= 0) return;
        const int32_t action = ev->action & AMOTION_EVENT_ACTION_MASK;
        const int32_t act_idx =
            (ev->action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
        int32_t stylus_idx = -1;
        for (int32_t p = 0; p < ev->pointerCount; ++p) {
            const int32_t tt = ev->pointers[p].toolType;
            if (tt == AMOTION_EVENT_TOOL_TYPE_STYLUS || tt == AMOTION_EVENT_TOOL_TYPE_ERASER) {
                stylus_idx = p;
                break;
            }
        }
        if (stylus_idx >= 0) {
            handle_stylus_event(ev, stylus_idx, action, act_idx);
            return;
        }
        const int32_t p0_tool = ev->pointers[0].toolType;
        if (p0_tool == AMOTION_EVENT_TOOL_TYPE_MOUSE) {
            handle_physical_mouse_event(ev, action);
        } else if (p0_tool == AMOTION_EVENT_TOOL_TYPE_FINGER) {
            const uint64_t now_ms = static_cast<uint64_t>(ev->eventTime / 1000000LL);
            if (stylus_in_proximity_ || (now_ms - last_stylus_ms_ < 150ULL)) {
                return;
            }
            handle_finger_gesture_or_ui_tap(ev, action);
        }
    }

    void handle_stylus_event(const GameActivityMotionEvent* ev, int32_t p_idx, int32_t action, int32_t act_idx) {
        const GameActivityPointerAxes& ptr = ev->pointers[p_idx];
        const bool is_eraser = (ptr.toolType == AMOTION_EVENT_TOOL_TYPE_ERASER);
        const uint64_t now_ms = static_cast<uint64_t>(ev->eventTime / 1000000LL);
        last_stylus_ms_ = now_ms;
        const bool is_canceled = (action == AMOTION_EVENT_ACTION_CANCEL) || ((ev->flags & 0x20) != 0);
        const bool is_down =
            (action == AMOTION_EVENT_ACTION_DOWN) || (action == AMOTION_EVENT_ACTION_POINTER_DOWN && p_idx == act_idx);
        const bool is_up = (action == AMOTION_EVENT_ACTION_UP) ||
                           (action == AMOTION_EVENT_ACTION_POINTER_UP && p_idx == act_idx) || is_canceled;
        const bool is_hover = (action == AMOTION_EVENT_ACTION_HOVER_MOVE ||
                               action == AMOTION_EVENT_ACTION_HOVER_ENTER ||
                               action == AMOTION_EVENT_ACTION_HOVER_EXIT);

        if (is_down) {
            active_dev_id_ = ev->deviceId;
            active_ptr_id_ = ptr.id;
            stylus_down_ = true;
            stylus_in_proximity_ = true;
        } else if (stylus_down_ && (ev->deviceId != active_dev_id_ || ptr.id != active_ptr_id_)) {
            return;
        }
        if (action == AMOTION_EVENT_ACTION_HOVER_ENTER) stylus_in_proximity_ = true;
        if (action == AMOTION_EVENT_ACTION_HOVER_EXIT) stylus_in_proximity_ = false;
        if (is_up) stylus_down_ = false;

        auto wt_ctx = wintab::WinTabManager::instance().active_context();
        const uint32_t status_flags = (action == AMOTION_EVENT_ACTION_HOVER_EXIT ? 0u : wintab::kTpsProximity) |
                                      (is_eraser ? wintab::kTpsInvert : 0u);
        auto push_sample = [&](float raw_x, float raw_y, float press, float tilt, float orient, uint32_t t_ms,
                               bool tip_contact, bool is_edge) -> uint32_t {
            const uint32_t serial = next_serial_.fetch_add(1u, std::memory_order_relaxed);
            if (!wt_ctx) return serial;
            wintab::RawStylusSample s{};
            s.serial = serial;
            s.time_ms = t_ms;
            s.norm_x = raw_x / surface_w_;
            s.norm_y = raw_y / surface_h_;
            s.pressure = tip_contact ? std::clamp(press, 0.0f, 1.0f) : 0.0f;
            convert_tilt_orientation(tilt, orient, is_eraser, s.azimuth_10, s.altitude_10);
            s.buttons = pack_wintab_buttons(tip_contact, ev->buttonState);
            s.cursor_id = is_eraser ? 1u : 0u;
            s.status_flags = status_flags;
            s.is_state_edge = is_edge;
            wt_ctx->ring.try_push(s);
            return serial;
        };

        uint32_t last_serial = 0;
        if (wt_ctx && ev->historySize > 0 && !is_up) {
            for (int32_t h = 0; h < ev->historySize; ++h) {
                const float hx = GameActivityMotionEvent_getHistoricalAxisValue(ev, AMOTION_EVENT_AXIS_X, p_idx, h);
                const float hy = GameActivityMotionEvent_getHistoricalAxisValue(ev, AMOTION_EVENT_AXIS_Y, p_idx, h);
                const float hp =
                    GameActivityMotionEvent_getHistoricalAxisValue(ev, AMOTION_EVENT_AXIS_PRESSURE, p_idx, h);
                const float ht = GameActivityMotionEvent_getHistoricalAxisValue(ev, AMOTION_EVENT_AXIS_TILT, p_idx, h);
                const float ho =
                    GameActivityMotionEvent_getHistoricalAxisValue(ev, AMOTION_EVENT_AXIS_ORIENTATION, p_idx, h);
                const uint32_t h_ms = static_cast<uint32_t>(ev->historicalEventTimes[h] / 1000000LL);
                last_serial = push_sample(hx, hy, hp, ht, ho, h_ms, stylus_down_, false);
            }
        }
        const float cur_x = GameActivityPointerAxes_getAxisValue(&ptr, AMOTION_EVENT_AXIS_X);
        const float cur_y = GameActivityPointerAxes_getAxisValue(&ptr, AMOTION_EVENT_AXIS_Y);
        const float cur_p = GameActivityPointerAxes_getAxisValue(&ptr, AMOTION_EVENT_AXIS_PRESSURE);
        const float cur_t = GameActivityPointerAxes_getAxisValue(&ptr, AMOTION_EVENT_AXIS_TILT);
        const float cur_o = GameActivityPointerAxes_getAxisValue(&ptr, AMOTION_EVENT_AXIS_ORIENTATION);
        const bool cur_tip = stylus_down_ && !is_hover && !is_up;
        last_serial =
            push_sample(cur_x, cur_y, cur_p, cur_t, cur_o, static_cast<uint32_t>(now_ms), cur_tip, (is_down || is_up));

        if (wt_ctx && (wt_ctx->lc.lcOptions & wintab::kCxoMessages)) {
            bool expected = false;
            if (wt_ctx->wt_msg_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                WinMsg64 m{};
                m.hwnd = wt_ctx->hwnd;
                m.message = wt_ctx->lc.lcMsgBase;
                m.wParam = last_serial;
                m.lParam = static_cast<int64_t>(wt_ctx->hctx);
                m.time = static_cast<uint32_t>(now_ms);
                WindowManager::instance().post_message(wt_ctx->owner_tid, m);
            }
        }

        const bool allow_sys_mouse = (!wt_ctx) || ((wt_ctx->lc.lcOptions & wintab::kCxoSystem) != 0);
        if (allow_sys_mouse) {
            const int32_t lx = static_cast<int32_t>(cur_x / dpi_scale_);
            const int32_t ly = static_cast<int32_t>(cur_y / dpi_scale_);
            const uint64_t extra = kMiWpSignature | static_cast<uint64_t>(ptr.id & 0xFF);
            post_signed_mouse_event(action, is_down, is_up, lx, ly, now_ms, extra);
        }
    }

    void handle_physical_mouse_event(const GameActivityMotionEvent* /*ev*/, int32_t /*action*/) {}
    void handle_finger_gesture_or_ui_tap(const GameActivityMotionEvent* /*ev*/, int32_t /*action*/) {}
    void post_signed_mouse_event(int32_t /*action*/, bool /*is_down*/, bool /*is_up*/, int32_t /*lx*/, int32_t /*ly*/,
                                 uint64_t /*time_ms*/, uint64_t extra_info) {
        t_last_msg_extra_info = extra_info;
    }

    float surface_w_ = 1920.0f;
    float surface_h_ = 1080.0f;
    float dpi_scale_ = 1.0f;
    int32_t active_dev_id_ = -1;
    int32_t active_ptr_id_ = -1;
    bool stylus_down_ = false;
    bool stylus_in_proximity_ = false;
    uint64_t last_stylus_ms_ = 0;
    std::atomic<uint32_t> next_serial_{1u};
};
#endif

} // namespace recomp::gui
