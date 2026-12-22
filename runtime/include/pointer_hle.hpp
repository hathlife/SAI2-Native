#pragma once

#include "user32_queue.hpp"
#include "wintab_hle.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace recomp::input {

// Windows Ink transports pen data through WM_POINTER messages. These layouts
// match the x64 Windows SDK (POINTER_INFO=96 bytes, POINTER_PEN_INFO=120).
enum : uint32_t {
    kPtPen = 3,
    kPointerChangeNone = 0,
    kPointerChangeFirstDown = 1,
    kPointerChangeFirstUp = 2,
};
enum : uint32_t {
    kPointerFlagNew = 0x00000001u,
    kPointerFlagInRange = 0x00000002u,
    kPointerFlagInContact = 0x00000004u,
    kPointerFlagFirstButton = 0x00000010u,
    kPointerFlagPrimary = 0x00002000u,
    kPointerFlagConfidence = 0x00004000u,
    kPointerFlagCanceled = 0x00008000u,
    kPointerFlagDown = 0x00010000u,
    kPointerFlagUpdate = 0x00020000u,
    kPointerFlagUp = 0x00040000u,
};
enum : uint32_t {
    kPenFlagBarrel = 0x00000001u,
    kPenFlagInverted = 0x00000002u,
    kPenFlagEraser = 0x00000004u,
    kPenMaskPressure = 0x00000001u,
    kPenMaskRotation = 0x00000002u,
    kPenMaskTiltX = 0x00000004u,
    kPenMaskTiltY = 0x00000008u,
};
inline constexpr uint32_t kWmPointerEnter = 0x0249u;
inline constexpr uint32_t kWmPointerLeave = 0x024Au;
inline constexpr uint32_t kMiWpSignature = 0xFF515700u;
inline constexpr uint32_t kPointerPressureMax = 1024u;
inline constexpr uint64_t kFakePenDevice = 0x50454E0000000001ULL;

struct PointerPixelPoint {
    int32_t x = 0;
    int32_t y = 0;
};
struct PointerInfoData {
    uint32_t pointerType = 0;
    uint32_t pointerId = 0;
    uint32_t frameId = 0;
    uint32_t pointerFlags = 0;
    uint64_t sourceDevice = 0;
    uint64_t hwndTarget = 0;
    PointerPixelPoint ptPixelLocation{};
    PointerPixelPoint ptHimetricLocation{};
    PointerPixelPoint ptPixelLocationRaw{};
    PointerPixelPoint ptHimetricLocationRaw{};
    uint32_t dwTime = 0;
    uint32_t historyCount = 0;
    int32_t inputData = 0;
    uint32_t dwKeyStates = 0;
    uint64_t performanceCount = 0;
    uint32_t buttonChangeType = 0;
    uint32_t pad_ = 0;
};
static_assert(offsetof(PointerInfoData, hwndTarget) == 24);
static_assert(offsetof(PointerInfoData, dwTime) == 64);
static_assert(offsetof(PointerInfoData, performanceCount) == 80);
static_assert(offsetof(PointerInfoData, buttonChangeType) == 88);
static_assert(sizeof(PointerInfoData) == 96);

struct PointerPenInfoData {
    PointerInfoData pointerInfo{};
    uint32_t penFlags = 0;
    uint32_t penMask = 0;
    uint32_t pressure = 0;
    uint32_t rotation = 0;
    int32_t tiltX = 0;
    int32_t tiltY = 0;
};
static_assert(offsetof(PointerPenInfoData, penFlags) == 96);
static_assert(offsetof(PointerPenInfoData, pressure) == 104);
static_assert(offsetof(PointerPenInfoData, tiltY) == 116);
static_assert(sizeof(PointerPenInfoData) == 120);

struct PointerDispatchResult {
    bool posted = false;
    uint64_t hwnd = 0;
    uint32_t message = 0;
};

// Host -> Guest Windows Ink bridge. SAI's "Use Windows API" pen mode listens
// for WM_POINTER* and queries the current sample with GetPointerPenInfo.
// Snapshots are retained per queued message so asynchronous Guest processing
// observes the same pressure/contact state that produced that message.
class PointerInputManager {
public:
    static PointerInputManager& instance() {
        static PointerInputManager inst;
        return inst;
    }

    void reset_for_tests() noexcept { reset_state(); }

    void reset_state() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        snapshots_.fill(PointerSnapshot{});
        next_generation_ = 1;
        latest_generation_ = 0;
        guest_pointer_api_used_.store(false, std::memory_order_release);
        next_frame_ = 1;
        contact_active_ = false;
        contact_eraser_ = false;
        contact_id_ = 0;
        contact_hwnd_ = 0;
        contact_x_ = 0;
        contact_y_ = 0;
        contact_time_ = 0;
        in_range_ = false;
        range_hwnd_ = 0;
        range_id_ = 0;
    }

    PointerDispatchResult dispatch(const recomp::wintab::NormalizedMotionPacket& pkt,
                                   int32_t guest_x, int32_t guest_y, int32_t guest_scale) {
        using recomp::wintab::InputAction;
        using recomp::wintab::InputToolType;
        PointerDispatchResult result{};
        if (pkt.tool != InputToolType::Stylus && pkt.tool != InputToolType::Eraser) return result;

        std::lock_guard<std::mutex> lk(mu_);
        auto& wm = recomp::gui::WindowManager::instance();
        const int32_t sc = std::max<int32_t>(1, guest_scale);
        const int32_t width = std::max<int32_t>(1, wm.get_system_metrics(recomp::gui::kSmCxScreen));
        const int32_t height = std::max<int32_t>(1, wm.get_system_metrics(recomp::gui::kSmCyScreen));
        uint32_t pointer_id = static_cast<uint32_t>(pkt.pointer_id) & 0xFFFFu;
        if (pointer_id == 0) pointer_id = 1u;

        if (pkt.action == InputAction::Cancel) {
            return cancel_active_locked(pkt.time_ms, guest_x, guest_y);
        }

        if (pkt.action == InputAction::Down) {
            // A fresh tip-down always supersedes an unclosed contact.
            if (contact_active_) cancel_active_locked(pkt.time_ms, guest_x, guest_y);
            const uint64_t target = wm.window_from_point(guest_x, guest_y);
            if (target == 0) return result;
            if (!in_range_ || range_hwnd_ != target) {
                // Real pens enter digitizer range before contact. Android's
                // direct-touch injection may omit those hover events; supply
                // the missing WM_POINTERENTER so SAI arms its ink handler.
                const uint32_t enter_flags = kPointerFlagNew | kPointerFlagInRange |
                                             kPointerFlagPrimary | kPointerFlagConfidence;
                result = post_sample_locked(pkt, target, pointer_id, guest_x, guest_y, guest_x,
                                            guest_y, pkt.time_ms, 0.0f, false, false, enter_flags,
                                            kPointerChangeNone);
            }
            contact_active_ = true;
            contact_eraser_ = pkt.tool == InputToolType::Eraser;
            contact_id_ = pointer_id;
            contact_hwnd_ = target;
            contact_x_ = guest_x;
            contact_y_ = guest_y;
            contact_time_ = pkt.time_ms;
            const uint32_t flags = kPointerFlagNew | kPointerFlagInRange | kPointerFlagInContact |
                                   kPointerFlagFirstButton | kPointerFlagPrimary |
                                   kPointerFlagConfidence | kPointerFlagDown;
            result = post_sample_locked(pkt, target, pointer_id, guest_x, guest_y, guest_x, guest_y,
            pkt.time_ms, pkt.pressure, true, true, flags,
                                        kPointerChangeFirstDown);
            if (result.posted) in_range_ = false;
            return result;
        }

        if (pkt.action == InputAction::Move &&
            (pkt.tool == InputToolType::Stylus || pkt.tool == InputToolType::Eraser) &&
            !contact_active_) {
            // Proximity/hover updates without a tip contact.
            const uint64_t target = wm.window_from_point(guest_x, guest_y);
            if (target == 0) return result;
            if (!in_range_ || range_hwnd_ != target) {
                const uint32_t flags = kPointerFlagNew | kPointerFlagInRange |
                                       kPointerFlagPrimary | kPointerFlagConfidence;
                result = post_sample_locked(pkt, target, pointer_id, guest_x, guest_y, guest_x,
                                            guest_y, pkt.time_ms, 0.0f, false, false, flags,
                                            kPointerChangeNone);
                if (result.posted) {
                    in_range_ = true;
                    range_hwnd_ = target;
                    range_id_ = pointer_id;
                }
                return result;
            }
            const uint32_t flags = kPointerFlagInRange | kPointerFlagPrimary |
                                   kPointerFlagConfidence | kPointerFlagUpdate;
            return post_sample_locked(pkt, target, pointer_id, guest_x, guest_y, guest_x, guest_y,
                                      pkt.time_ms, 0.0f, false, false, flags, kPointerChangeNone);
        }

        if (pkt.action == InputAction::Up) {
            if (!contact_active_ || pointer_id != contact_id_) return result;
            const uint64_t target = contact_hwnd_;
            const uint32_t flags = kPointerFlagInRange | kPointerFlagPrimary |
                                   kPointerFlagConfidence | kPointerFlagUp;
            result = post_sample_locked(pkt, target, pointer_id, contact_x_, contact_y_, guest_x,
                                        guest_y, pkt.time_ms, 0.0f, false, false, flags,
                                        kPointerChangeFirstUp);
            contact_active_ = false;
            contact_id_ = 0;
            return result;
        }

        if (pkt.action == InputAction::HoverEnter || pkt.action == InputAction::HoverMove) {
            if (contact_active_) return result;
            const uint64_t target = wm.window_from_point(guest_x, guest_y);
            if (target == 0) return result;
            const bool entering = !in_range_ || range_hwnd_ != target;
            uint32_t flags = kPointerFlagInRange | kPointerFlagPrimary | kPointerFlagConfidence |
                             (entering ? kPointerFlagNew : kPointerFlagUpdate);
            result = post_sample_locked(pkt, target, pointer_id, guest_x, guest_y, guest_x, guest_y,
                                        pkt.time_ms, 0.0f, false, false, flags, kPointerChangeNone);
            if (result.posted) {
                in_range_ = true;
                range_hwnd_ = target;
                range_id_ = pointer_id;
            }
            return result;
        }

        if (pkt.action == InputAction::HoverExit) {
            if (contact_active_) {
                result = cancel_active_locked(pkt.time_ms, guest_x, guest_y);
            }
            if (in_range_ && range_hwnd_ != 0) {
                PointerInfoData info{};
                info.pointerType = kPtPen;
                info.pointerId = range_id_ != 0 ? range_id_ : pointer_id;
                info.frameId = next_frame_++;
                info.pointerFlags = kPointerFlagInRange;
                info.sourceDevice = kFakePenDevice;
                info.hwndTarget = range_hwnd_;
                info.ptPixelLocation = {guest_x, guest_y};
                info.ptPixelLocationRaw = info.ptPixelLocation;
                info.ptHimetricLocation = info.ptPixelLocation;
                info.ptHimetricLocationRaw = info.ptPixelLocation;
                info.dwTime = static_cast<uint32_t>(pkt.time_ms);
                info.historyCount = 1;
                PointerPenInfoData pen{};
                pen.pointerInfo = info;
                result = post_snapshot_locked(range_hwnd_, info.pointerId, kWmPointerLeave,
                                              pkt.time_ms, pen);
                in_range_ = false;
                range_hwnd_ = 0;
                range_id_ = 0;
            }
            return result;
        }

        if (pkt.action == InputAction::Move) {
            if (!contact_active_ || pointer_id != contact_id_) return result;
            // Match the verified GrazySAI Android path: one WM_POINTERUPDATE
            // for the final sample of each MotionEvent. Replaying Android's
            // hidden historical batch as independent pointer frames fed SAI's
            // stabilizer extra ownership transitions and caused intermittent
            // tangent curls. WinTab keeps its separate history expansion.
            const uint32_t flags = kPointerFlagInRange | kPointerFlagInContact |
                                   kPointerFlagFirstButton | kPointerFlagPrimary |
                                   kPointerFlagConfidence | kPointerFlagUpdate;
            result = post_sample_locked(pkt, contact_hwnd_, pointer_id, contact_x_, contact_y_,
                                        guest_x, guest_y, pkt.time_ms, pkt.pressure, true, true,
                                        flags, kPointerChangeNone);
            contact_x_ = guest_x;
            contact_y_ = guest_y;
            contact_time_ = pkt.time_ms;
            return result;
        }
        return result;
    }

    PointerDispatchResult cancel_active(uint64_t time_ms, int32_t guest_x, int32_t guest_y) {
        std::lock_guard<std::mutex> lk(mu_);
        return cancel_active_locked(time_ms, guest_x, guest_y);
    }

    bool has_active_contact() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return contact_active_;
    }

    bool pointer_type(uint32_t pointer_id, uint32_t& out) const {
        PointerPenInfoData pen{};
        if (!snapshot_for(pointer_id, pen)) return false;
        out = pen.pointerInfo.pointerType;
        return true;
    }

    bool pointer_info(uint32_t pointer_id, PointerInfoData& out) const {
        PointerPenInfoData pen{};
        if (!snapshot_for(pointer_id, pen)) return false;
        out = pen.pointerInfo;
        return true;
    }

    bool pen_info(uint32_t pointer_id, PointerPenInfoData& out) const {
        guest_pointer_api_used_.store(true, std::memory_order_release);
        return snapshot_for(pointer_id, out);
    }

    // Internal lookup for DefWindowProcW promotion without flipping
    // guest_pointer_api_used_ (otherwise unhandled WM_POINTER* in WinTab mode
    // would falsely disable the legacy mouse stream).
    bool peek_pen_info(uint32_t pointer_id, PointerPenInfoData& out) const {
        return snapshot_for(pointer_id, out);
    }

    bool guest_pointer_api_used() const noexcept {
        return guest_pointer_api_used_.load(std::memory_order_acquire);
    }

    // The Windows Ink channel publishes one final sample per MotionEvent, as
    // the verified GrazySAI path does. Its history therefore has one entry.
    uint32_t pen_info_history(uint32_t pointer_id, uint32_t count,
                              PointerPenInfoData* out) const {
        PointerPenInfoData pen{};
        if (count == 0 || !snapshot_for(pointer_id, pen)) return 0;
        out[0] = pen;
        return 1;
    }
    uint32_t pointer_info_history(uint32_t pointer_id, uint32_t count,
                                  PointerInfoData* out) const {
        PointerPenInfoData pen{};
        if (count == 0 || !snapshot_for(pointer_id, pen)) return 0;
        out[0] = pen.pointerInfo;
        return 1;
    }
    uint32_t history_available(uint32_t pointer_id) const {
        PointerPenInfoData pen{};
        return snapshot_for(pointer_id, pen) ? pen.pointerInfo.historyCount : 0;
    }

private:
    struct PointerSnapshot {
        uint32_t generation = 0;
        PointerPenInfoData pen{};
    };

    static constexpr uint32_t kSnapshotSlots = 4096;
    uint32_t next_frame_ = 1;
    uint32_t next_generation_ = 1;
    uint32_t latest_generation_ = 0;
    mutable std::mutex mu_;
    std::array<PointerSnapshot, kSnapshotSlots> snapshots_{};
    mutable std::atomic<bool> guest_pointer_api_used_{false};
    bool contact_active_ = false;
    bool contact_eraser_ = false;
    uint32_t contact_id_ = 0;
    uint64_t contact_hwnd_ = 0;
    int32_t contact_x_ = 0;
    int32_t contact_y_ = 0;
    uint64_t contact_time_ = 0;
    bool in_range_ = false;
    uint64_t range_hwnd_ = 0;
    uint32_t range_id_ = 0;

    bool snapshot_for(uint32_t pointer_id, PointerPenInfoData& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        // Exact match: fetch_message stored the queued message's snapshot
        // generation in TLS independently of WinMsg64.time.
        const uint32_t generation_key = recomp::gui::t_current_pointer_generation;
        if (generation_key != 0) {
            const auto& s = snapshots_[generation_key & (kSnapshotSlots - 1u)];
            if (s.generation == generation_key && s.pen.pointerInfo.pointerId == pointer_id) {
                out = s.pen;
                return true;
            }
        }
        // Calls made outside a pointer message fall back to the latest live
        // snapshot for this pointer.
        for (uint32_t back = 0; back < kSnapshotSlots && back < latest_generation_; ++back) {
            const uint32_t generation = latest_generation_ - back;
            const auto& s = snapshots_[generation & (kSnapshotSlots - 1u)];
            if (s.generation == generation && s.pen.pointerInfo.pointerId == pointer_id) {
                out = s.pen;
                return true;
            }
        }
        return false;
    }

    PointerPenInfoData build_pen_locked(const recomp::wintab::NormalizedMotionPacket& pkt,
                                        uint32_t pointer_id, uint32_t frame_id, uint64_t target,
                                        int32_t gx, int32_t gy, uint64_t time_ms, float pressure,
                                        bool contact, bool tip_button, uint32_t flags,
                                        uint32_t change) const {
        PointerPenInfoData pen{};
        auto& info = pen.pointerInfo;
        info.pointerType = kPtPen;
        info.pointerId = pointer_id;
        info.frameId = frame_id;
        info.pointerFlags = flags;
        info.sourceDevice = kFakePenDevice;
        info.hwndTarget = target;
        info.ptPixelLocation = {gx, gy};
        info.ptHimetricLocation = info.ptPixelLocation;
        info.ptPixelLocationRaw = info.ptPixelLocation;
        info.ptHimetricLocationRaw = info.ptPixelLocation;
        info.dwTime = static_cast<uint32_t>(time_ms);
        info.historyCount = 1;
        info.inputData = 0;
        info.performanceCount = time_ms * 1000ULL;
        info.buttonChangeType = change;

        const bool eraser = pkt.tool == recomp::wintab::InputToolType::Eraser;
        pen.penFlags = eraser ? (kPenFlagInverted | kPenFlagEraser) : 0u;
        if (pkt.android_buttons != 0) pen.penFlags |= kPenFlagBarrel;
        pen.penMask = kPenMaskPressure | kPenMaskRotation | kPenMaskTiltX | kPenMaskTiltY;
        if (tip_button && contact) {
            const float normalized = std::clamp(std::isfinite(pressure) ? pressure : 0.0f, 0.0f, 1.0f);
            // Some pens report an initial contact pressure of exactly zero.
            // Keep it a valid minimum-pressure sample instead of dropping DOWN.
            pen.pressure = std::max<uint32_t>(
                1u, static_cast<uint32_t>(std::lround(normalized * kPointerPressureMax)));
        } else {
            pen.pressure = 0;
        }
        const double orientation = static_cast<double>(pkt.orient_rad);
        const double tilt_deg = std::clamp(static_cast<double>(pkt.tilt_rad) * 57.29577951308232, 0.0,
                                           90.0);
        pen.tiltX = static_cast<int32_t>(std::lround(tilt_deg * std::cos(orientation)));
        pen.tiltY = static_cast<int32_t>(std::lround(tilt_deg * std::sin(orientation)));
        double rot = std::fmod(orientation * 57.29577951308232, 360.0);
        if (rot < 0.0) rot += 360.0;
        pen.rotation = static_cast<uint32_t>(std::lround(rot)) % 360u;
        return pen;
    }

    PointerDispatchResult post_sample_locked(
        const recomp::wintab::NormalizedMotionPacket& pkt, uint64_t target, uint32_t pointer_id,
        int32_t old_x, int32_t old_y, int32_t new_x, int32_t new_y, uint64_t time_ms,
        float pressure, bool contact, bool tip_button, uint32_t flags, uint32_t change) {
        (void)old_x;
        (void)old_y;
        const uint32_t frame = next_frame_++;
        PointerPenInfoData pen = build_pen_locked(pkt, pointer_id, frame, target, new_x, new_y,
                                                  time_ms, pressure, contact, tip_button, flags,
                                                  change);
        uint32_t message = (flags & kPointerFlagNew) ? kWmPointerEnter
                                                     : recomp::gui::kWmPointerUpdate;
        if (flags & kPointerFlagDown) message = recomp::gui::kWmPointerDown;
        else if (flags & kPointerFlagUp) message = recomp::gui::kWmPointerUp;
        return post_snapshot_locked(target, pointer_id, message, time_ms, pen);
    }

    PointerDispatchResult post_snapshot_locked(uint64_t target, uint32_t pointer_id,
                                               uint32_t message, uint64_t time_ms,
                                               const PointerPenInfoData& pen) {
        PointerDispatchResult result{};
        if (target == 0 || message == 0) return result;
        auto& wm = recomp::gui::WindowManager::instance();
        const uint32_t tid = wm.get_window_owner_tid(target);
        if (tid == 0) return result;
        uint32_t generation = next_generation_++;
        if (generation == 0) generation = next_generation_++;
        const uint32_t slot = generation & (kSnapshotSlots - 1u);
        snapshots_[slot] = PointerSnapshot{generation, pen};
        latest_generation_ = generation;
        recomp::gui::WinMsg64 msg{};
        msg.hwnd = target;
        msg.message = message;
        msg.wParam = pointer_id;
        msg.lParam = static_cast<int64_t>(
            (static_cast<uint32_t>(pen.pointerInfo.ptPixelLocation.y & 0xFFFF) << 16) |
            static_cast<uint32_t>(pen.pointerInfo.ptPixelLocation.x & 0xFFFF));
        msg.time = static_cast<uint32_t>(time_ms);
        wm.post_message(tid, msg, static_cast<uint64_t>(kMiWpSignature) | (generation & 0xFFu),
                        generation);
        result.posted = true;
        result.hwnd = target;
        result.message = message;
        return result;
    }

    PointerDispatchResult cancel_active_locked(uint64_t time_ms, int32_t guest_x, int32_t guest_y) {
        PointerDispatchResult result{};
        if (!contact_active_) return result;
        const uint32_t flags = kPointerFlagInRange | kPointerFlagPrimary |
                               kPointerFlagConfidence | kPointerFlagUp | kPointerFlagCanceled;
        recomp::wintab::NormalizedMotionPacket pkt{};
        pkt.tool = contact_eraser_ ? recomp::wintab::InputToolType::Eraser
                                   : recomp::wintab::InputToolType::Stylus;
        pkt.time_ms = time_ms;
        const uint32_t pointer_id = contact_id_;
        const uint64_t target = contact_hwnd_;
        // Extend beyond the last physical point for cancellation if needed.
        (void)guest_x;
        (void)guest_y;
        result = post_sample_locked(pkt, target, pointer_id, contact_x_, contact_y_, contact_x_,
                                    contact_y_, time_ms, 0.0f, false, false, flags,
                                    kPointerChangeFirstUp);
        contact_active_ = false;
        contact_id_ = 0;
        return result;
    }
};

} // namespace recomp::input
