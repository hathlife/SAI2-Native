// SAI2-specific canvas gesture policy:
//   - Identifies SAI2's SFL canvas HWND and nested document-view descendants
//     while failing open when SFL's non-client hit map is dirty (scrollbars).
//   - Translates generic two-finger pan into SAI2's Space + Left-button drag
//     and pinch zoom into unmodified WM_MOUSEWHEEL notches at the centroid.

#include "canvas_gesture.hpp"
#include "ime_bridge.hpp"
#include "user32_queue.hpp"
#include "win32_window_styles.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace recomp::apps {
namespace {

constexpr uint64_t kMkLButton = 0x0001ULL;
constexpr uint32_t kVkSpace = 0x20u;
constexpr uint8_t kSpaceScanCode = 0x39u;

int64_t pack_xy_lparam(int32_t x, int32_t y) noexcept {
    return static_cast<int64_t>(
        (static_cast<uint32_t>(y & 0xFFFF) << 16) | static_cast<uint32_t>(x & 0xFFFF));
}

class Sai2CanvasGesturePolicy final : public recomp::input::CanvasGesturePolicy {
public:
    bool is_gesture_surface_point(int32_t gx, int32_t gy, bool allow_stale_nc_cache) override {
        auto& wm = recomp::gui::WindowManager::instance();
        const uint64_t canvas = resolve_canvas_hwnd();
        if (canvas == 0) return false;
        recomp::gui::WinRect r{};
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
        // A fresh non-client hit (scrollbar, border, caption) stays on the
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
            recomp::gui::WinRect hr{};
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

    uint64_t surface_hwnd() const noexcept override {
        return canvas_hwnd_.load(std::memory_order_acquire);
    }

    void on_gesture_begin(uint64_t target_hwnd, int32_t anchor_x, int32_t anchor_y) override {
        pan_hwnd_ = target_hwnd != 0 ? target_hwnd : canvas_hwnd_.load(std::memory_order_acquire);
        pan_x_ = anchor_x;
        pan_y_ = anchor_y;
        pan_down_ = false;
    }

    bool on_zoom_notches(int32_t notches, int32_t gx, int32_t gy) override {
        if (notches == 0 || pan_hwnd_ == 0) return false;
        auto& wm = recomp::gui::WindowManager::instance();
        // Release any active pan drag before wheel zoom so SAI2 does not ignore
        // or mis-handle WM_MOUSEWHEEL during a Space + Left-button pan drag.
        on_gesture_end();
        wm.set_cursor_pos(gx, gy);
        const int32_t delta = std::clamp(notches * 120, -1200, 1200);
        const uint64_t wparam = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
        if (wm.get_focus() != pan_hwnd_) wm.request_focus_async(pan_hwnd_);
        wm.post_message_hwnd(pan_hwnd_, recomp::gui::kWmMouseWheel, wparam,
                             pack_xy_lparam(gx, gy), 0ULL);
        pan_x_ = gx;
        pan_y_ = gy;
        return true;
    }

    bool on_pan_begin(int32_t gx, int32_t gy) override {
        if (pan_hwnd_ == 0) return false;
        auto& wm = recomp::gui::WindowManager::instance();
        if (wm.get_focus() != pan_hwnd_) wm.request_focus_async(pan_hwnd_);
        // Panning uses SAI's default Space + Left-button drag. Route Space
        // through KeyInputSource::Gesture so two-finger pan never clobbers a
        // physical keyboard Spacebar hold.
        recomp::input::ImeBridge::instance().on_sourced_key_event(
            recomp::input::KeyInputSource::Gesture, pan_hwnd_, kVkSpace, kSpaceScanCode, true, false);
        wm.set_cursor_pos(gx, gy);
        post_mouse(recomp::gui::kWmMouseMove, 0ULL, gx, gy);
        if (post_mouse(recomp::gui::kWmLButtonDown, kMkLButton, gx, gy)) {
            pan_down_ = true;
            pan_x_ = gx;
            pan_y_ = gy;
            return true;
        }
        recomp::input::ImeBridge::instance().on_sourced_key_event(
            recomp::input::KeyInputSource::Gesture, pan_hwnd_, kVkSpace, kSpaceScanCode, false, false);
        return false;
    }

    bool on_pan_move(int32_t gx, int32_t gy) override {
        if (!pan_down_ || pan_hwnd_ == 0) return false;
        auto& wm = recomp::gui::WindowManager::instance();
        wm.set_cursor_pos(gx, gy);
        if (post_mouse(recomp::gui::kWmMouseMove, kMkLButton, gx, gy)) {
            pan_x_ = gx;
            pan_y_ = gy;
            return true;
        }
        return false;
    }

    void on_gesture_end() override {
        if (!pan_down_) return;
        post_mouse(recomp::gui::kWmLButtonUp, 0ULL, pan_x_, pan_y_);
        recomp::input::ImeBridge::instance().on_sourced_key_event(
            recomp::input::KeyInputSource::Gesture, pan_hwnd_, kVkSpace, kSpaceScanCode, false, false);
        pan_down_ = false;
    }

    void reset_for_tests() noexcept override {
        canvas_hwnd_.store(0ULL, std::memory_order_release);
        pan_hwnd_ = 0;
        pan_x_ = 0;
        pan_y_ = 0;
        pan_down_ = false;
    }

private:
    uint64_t resolve_canvas_hwnd() {
        auto& wm = recomp::gui::WindowManager::instance();
        const uint64_t cached = canvas_hwnd_.load(std::memory_order_acquire);
        if (cached != 0) {
            recomp::gui::WinRect existing{};
            if (wm.get_window_rect(cached, &existing)) return cached;
            canvas_hwnd_.store(0ULL, std::memory_order_release);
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
            recomp::gui::WinRect pane{};
            if (!wm.get_window_rect(v.hwnd, &pane)) continue;
            if (children.size() == 1u) {
                recomp::gui::WinRect leaf{};
                if (wm.get_window_rect(children[0], &leaf) &&
                    pane.left == leaf.left && pane.top == leaf.top &&
                    pane.right == leaf.right && pane.bottom == leaf.bottom) {
                    canvas_hwnd_.store(children[0], std::memory_order_release);
                    return children[0];
                }
            }
            // Pass 2 candidate: largest leaf child covering most of the pane
            // (tolerates sibling scrollbars/rulers or small frame insets).
            for (uint64_t child : children) {
                recomp::gui::WinRect leaf{};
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
            canvas_hwnd_.store(fallback_leaf, std::memory_order_release);
            return fallback_leaf;
        }
        return 0;
    }

    bool post_mouse(uint32_t message, uint64_t wparam, int32_t gx, int32_t gy) const {
        if (pan_hwnd_ == 0) return false;
        int32_t lx = gx, ly = gy;
        auto& wm = recomp::gui::WindowManager::instance();
        if (!wm.screen_to_client_coords(pan_hwnd_, gx, gy, &lx, &ly)) return false;
        return wm.post_message_hwnd(pan_hwnd_, message, wparam, pack_xy_lparam(lx, ly), 0ULL);
    }

    std::atomic<uint64_t> canvas_hwnd_{0};
    uint64_t pan_hwnd_ = 0;
    int32_t pan_x_ = 0;
    int32_t pan_y_ = 0;
    bool pan_down_ = false;
};

} // namespace

recomp::input::CanvasGesturePolicy* get_sai2_canvas_gesture_policy() noexcept {
    static Sai2CanvasGesturePolicy policy;
    return &policy;
}

} // namespace recomp::apps
