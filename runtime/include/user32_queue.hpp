#pragma once

#include "recomp_helpers.hpp"
#include "win32_window_commands.hpp"
#include "win32_status.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0 = 0, uint64_t a1 = 0,
                                     uint64_t a2 = 0, uint64_t a3 = 0);
extern uint32_t current_guest_tid() noexcept;

namespace recomp::gui {

// Physical host display DPI advertised through Win32 DPI APIs. Kept outside
// WindowManager so its binary layout stays stable across incremental builds.
void set_host_dpi(uint32_t dpi) noexcept;
uint32_t get_host_dpi() noexcept;

// Core Win32 WM_* message constants
inline constexpr uint32_t kWmNull = 0x0000u;
inline constexpr uint32_t kWmUser = 0x0400u;
inline constexpr uint32_t kWmApp = 0x8000u;
inline constexpr uint32_t kWmCreate = 0x0001u;
inline constexpr uint32_t kWmDestroy = 0x0002u;
inline constexpr uint32_t kWmMove = 0x0003u;
inline constexpr uint32_t kWmSize = 0x0005u;
inline constexpr uint32_t kWmSetFocus = 0x0007u;
inline constexpr uint32_t kWmKillFocus = 0x0008u;
inline constexpr uint32_t kWmEnable = 0x000Au;
inline constexpr uint32_t kWmSetText = 0x000Cu;
inline constexpr uint32_t kWmGetText = 0x000Du;
inline constexpr uint32_t kWmGetTextLength = 0x000Eu;
inline constexpr uint32_t kWmPaint = 0x000Fu;
inline constexpr uint32_t kWmClose = 0x0010u;
inline constexpr uint32_t kWmQuit = 0x0012u;
inline constexpr uint32_t kWmEraseBkgnd = 0x0014u;
inline constexpr uint32_t kWmShowWindow = 0x0018u;
inline constexpr uint32_t kWmCancelMode = 0x001Fu;
inline constexpr uint32_t kWmSetCursor = 0x0020u;
inline constexpr uint32_t kWmWindowPosChanging = 0x0046u;
inline constexpr uint32_t kWmWindowPosChanged = 0x0047u;
inline constexpr uint32_t kWmNcCreate = 0x0081u;
inline constexpr uint32_t kWmNcDestroy = 0x0082u;
inline constexpr uint32_t kWmNcCalcSize = 0x0083u;
inline constexpr uint32_t kWmNcHitTest = 0x0084u;
inline constexpr uint32_t kWmNcPaint = 0x0085u;
inline constexpr uint32_t kWmNcActivate = 0x0086u;
inline constexpr uint32_t kWmKeyDown = 0x0100u;
inline constexpr uint32_t kWmKeyUp = 0x0101u;
inline constexpr uint32_t kWmChar = 0x0102u;
inline constexpr uint32_t kWmSysKeyDown = 0x0104u;
inline constexpr uint32_t kWmSysKeyUp = 0x0105u;
inline constexpr uint32_t kWmSysChar = 0x0106u;
inline constexpr uint32_t kWmImeStartComposition = 0x010Du;
inline constexpr uint32_t kWmImeEndComposition = 0x010Eu;
inline constexpr uint32_t kWmImeComposition = 0x010Fu;
inline constexpr uint32_t kWmCommand = 0x0111u;
inline constexpr uint32_t kWmSysCommand = 0x0112u;
inline constexpr uint32_t kWmTimer = 0x0113u;
inline constexpr uint32_t kWmInitMenu = 0x0116u;
inline constexpr uint32_t kWmInitMenuPopup = 0x0117u;
inline constexpr uint32_t kWmMouseMove = 0x0200u;
inline constexpr uint32_t kWmLButtonDown = 0x0201u;
inline constexpr uint32_t kWmLButtonUp = 0x0202u;
inline constexpr uint32_t kWmLButtonDblClk = 0x0203u;
inline constexpr uint32_t kWmRButtonDown = 0x0204u;
inline constexpr uint32_t kWmRButtonUp = 0x0205u;
inline constexpr uint32_t kWmRButtonDblClk = 0x0206u;
inline constexpr uint32_t kWmMButtonDown = 0x0207u;
inline constexpr uint32_t kWmMButtonUp = 0x0208u;
inline constexpr uint32_t kWmMButtonDblClk = 0x0209u;
inline constexpr uint32_t kWmMouseWheel = 0x020Au;
inline constexpr uint32_t kWmMouseHWheel = 0x020Eu;
inline constexpr uint32_t kWmParentNotify = 0x0210u;
inline constexpr uint32_t kWmCaptureChanged = 0x0215u;
inline constexpr uint32_t kWmImeChar = 0x0286u;
inline constexpr uint32_t kWmMouseLeave = 0x02A3u;
inline constexpr uint32_t kWmNcMouseMove = 0x00A0u;
inline constexpr uint32_t kWmNcLButtonDown = 0x00A1u;
inline constexpr uint32_t kWmNcLButtonUp = 0x00A2u;
inline constexpr uint32_t kWmNcLButtonDblClk = 0x00A3u;
inline constexpr uint32_t kWmNcRButtonDown = 0x00A4u;
inline constexpr uint32_t kWmNcRButtonUp = 0x00A5u;
inline constexpr uint32_t kWmNcRButtonDblClk = 0x00A6u;
inline constexpr uint32_t kWmNcMButtonDown = 0x00A7u;
inline constexpr uint32_t kWmNcMButtonUp = 0x00A8u;
inline constexpr uint32_t kWmNcMButtonDblClk = 0x00A9u;
inline constexpr uint32_t kWmNcMouseLeave = 0x02A2u;
inline constexpr uint32_t kWmPointerUpdate = 0x0245u;
inline constexpr uint32_t kWmPointerDown = 0x0246u;
inline constexpr uint32_t kWmPointerUp = 0x0247u;
inline constexpr uint32_t kWmPointerEnter = 0x0249u;
inline constexpr uint32_t kWmPointerLeave = 0x024Au;
inline constexpr uint32_t kWmPointerActivate = 0x024Bu;
inline constexpr uint32_t kWmPointerCaptureChanged = 0x024Cu;
inline constexpr uint32_t kWmTouchHitTesting = 0x024Du;
inline constexpr uint32_t kWmPointerWheel = 0x024Eu;
inline constexpr uint32_t kWmPointerHWheel = 0x024Fu;
inline constexpr uint32_t kWmDpiChanged = 0x02E0u;

static_assert(kWmEnable == 0x000Au && kWmShowWindow == 0x0018u && kWmSetCursor == 0x0020u);
static_assert(kWmSysKeyDown == 0x0104u && kWmSysKeyUp == 0x0105u && kWmSysChar == 0x0106u &&
              kWmImeChar == 0x0286u);
static_assert(kWmWindowPosChanging == 0x0046u && kWmWindowPosChanged == 0x0047u);
static_assert(kWmCommand == 0x0111u && kWmInitMenu == 0x0116u && kWmInitMenuPopup == 0x0117u);
static_assert(kWmParentNotify == 0x0210u && kWmCaptureChanged == 0x0215u);
static_assert(kWmPointerUpdate == 0x0245u && kWmPointerUp == 0x0247u &&
              kWmPointerEnter == 0x0249u && kWmPointerHWheel == 0x024Fu);
static_assert(kWmApp == 0x8000u && kWmUser == 0x0400u);

// Get/SetWindowLongPtr indices
inline constexpr int32_t kGwlpWndProc = -4;
inline constexpr int32_t kGwlpHInstance = -6;
inline constexpr int32_t kGwlpHwndParent = -8;
inline constexpr int32_t kGwlpId = -12;
inline constexpr int32_t kGwlpUserData = -21;
inline constexpr int32_t kGwlStyle = -16;
inline constexpr int32_t kGwlExStyle = -20;

// System metrics
inline constexpr int32_t kSmCxScreen = 0;
inline constexpr int32_t kSmCyScreen = 1;

// CreateWindowExW size defaults: only the explicit sentinel is replaced by
// desktop dimensions. An explicit 0x0 (or smaller) remains a real empty
// window, as SFL's menu capture helper and tooltip windows depend on it.
inline constexpr int32_t kCwUsedDefault = static_cast<int32_t>(0x80000000u);

// ChildWindowFromPointEx flags
inline constexpr uint32_t kCwpAll = 0x0000u;
inline constexpr uint32_t kCwpSkipInvisible = 0x0001u;
inline constexpr uint32_t kCwpSkipDisabled = 0x0002u;
inline constexpr uint32_t kCwpSkipTransparent = 0x0004u;

// Bound a top-level caption drag in logical desktop pixels. Wide windows keep
// at least a 96px horizontal grip; narrow windows stay fully on-screen. The
// explicit lo/hi guards keep std::clamp valid for any window/desktop size.
inline void clamp_top_level_caption_position(int32_t width, int32_t height,
                                             int32_t desktop_w, int32_t desktop_h,
                                             int32_t& x, int32_t& y) noexcept {
    const int32_t w = std::max<int32_t>(0, width);
    const int32_t h = std::max<int32_t>(0, height);
    const int32_t keep_x = std::min(w, 96);
    const int32_t keep_y = std::min(h, 32);
    const int32_t min_x = -(w - keep_x);
    const int32_t max_x = std::max(min_x, desktop_w - keep_x);
    const int32_t max_y = std::max(0, desktop_h - keep_y);
    x = std::clamp(x, min_x, max_x);
    y = std::clamp(y, 0, max_y);
}

// Synthetic HLE WndProc sentinel VA (low-39-bit reserved range for built-in HLE procs)
inline constexpr uint64_t kHleDefWindowProcRip = 0x000000007F000010ULL;

// Exact Win64 RECT (16 bytes)
struct WinRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};
static_assert(sizeof(WinRect) == 16);

// Exact Win64 MSG layout (48 bytes)
struct WinMsg64 {
    uint64_t hwnd;    // +0x00
    uint32_t message; // +0x08
    uint32_t _pad0;   // +0x0C
    uint64_t wParam;  // +0x10
    int64_t lParam;   // +0x18
    uint32_t time;    // +0x20
    int32_t pt_x;     // +0x24
    int32_t pt_y;     // +0x28
    uint32_t _pad1;   // +0x2C
};
static_assert(sizeof(WinMsg64) == 48);

struct QueuedWinMsg {
    WinMsg64 msg{};
    uint64_t extra_info = 0; // GetMessageExtraInfo() value for this retrieval
    uint32_t pointer_generation = 0; // Exact generation for WM_POINTER* snapshot lookup
    bool recompute_client_lparam = false; // Recompute client lParam from msg.pt on dequeue
    bool sync_key_state_on_dequeue = false; // Advance queue-synced GetKeyState on fetch_message(remove)
    uint8_t specific_vk = 0; // VK_L*/R* companion key for generic VK_SHIFT/CONTROL/MENU
    uint32_t translated_char = 0; // Host-resolved Unicode scalar for TranslateMessage
};

struct SentMessagePacket {
    uint64_t hwnd = 0;
    uint32_t msg = 0;
    uint64_t wparam = 0;
    int64_t lparam = 0;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool completed = false;
    int64_t result = 0;
};

struct WindowClassEntry {
    std::u16string class_name_lower;
    uint64_t wndproc_rip = kHleDefWindowProcRip;
    uint32_t style = 0;
    uint64_t hbr_background = 0;
    uint64_t hcursor = 0;
};

struct WindowTimer {
    uint64_t hwnd = 0;
    uint64_t timer_id = 0;
    uint32_t owner_tid = 0;
    uint32_t interval_ms = 16;
    uint64_t timer_proc_rip = 0;
    std::chrono::steady_clock::time_point next_fire;
};

struct WindowObject {
    uint64_t hwnd = 0;
    uint32_t owner_tid = 0;
    uint64_t wndproc_rip = kHleDefWindowProcRip;
    uint64_t parent_hwnd = 0;
    std::vector<uint64_t> children;
    std::u16string class_name;
    std::u16string title;
    bool host_primary = false;
    uint32_t style = 0;
    uint32_t ex_style = 0;
    int64_t user_data = 0;
    uint64_t hinstance = 0x140000000ULL;
    int64_t menu_or_id = 0;
    uint64_t hmenu = 0; // Win32 HMENU attached by CreateWindowExW (provisional menu POC)
    std::vector<uint8_t> extra_bytes;
    bool visible = false;
    bool enabled = true;
    bool destroyed = false;
    bool needs_paint = false;
    WinRect dirty_rect{0, 0, 0, 0};
    // Backing-surface shape version: advanced only when the outer dimensions
    // change so an old-size DIB cannot be composited at the new bounds.
    // Visibility/style/client-origin changes that keep the same outer size
    // reuse the same pixels and are handled by invalidation + WM_PAINT; they
    // must not bump this just to request a repaint.
    uint64_t geometry_generation = 1;
    int32_t x = 0, y = 0, w = 0, h = 0;
    // Per-window placement state for ShowWindow's SW_MAXIMIZE / SW_MINIMIZE / SW_RESTORE.
    bool minimized = false;
    bool maximized = false;
    int32_t restore_x = 0, restore_y = 0, restore_w = 0, restore_h = 0;
    // Client rectangle in window-local (outer window) coordinates. Maintained
    // by SAI's own WM_NCCALCSIZE handler; GetClientRect returns 0..size.
    WinRect client_rect{0, 0, 0, 0};
    std::vector<uint8_t> nc_hit_map;
    int32_t nc_cell = 4;
    int32_t nc_cols = 0;
    int32_t nc_rows = 0;
    bool nc_hit_dirty = true;
};

struct ThreadMessageQueue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<SentMessagePacket>> sent_queue;
    std::deque<QueuedWinMsg> posted_queue;
    bool quit_posted = false;
    int32_t quit_code = 0;
    // Fairness state so continuous high-rate WM_MOUSEMOVE streams (e.g., 120Hz
    // touch splitter drag) cannot starve Level 4 synthesized WM_PAINT messages.
    std::chrono::steady_clock::time_point last_paint_drain{};
    bool draining_paints = false;
    uint32_t paint_drain_count = 0;

    void wake() { cv.notify_all(); }
};

// Implemented in agdk_stylus_bridge.cpp / user32_wm.cpp
extern thread_local uint64_t t_last_msg_extra_info;
// Exact snapshot generation for the queued WM_POINTER* message currently being
// dispatched. Kept separate from WinMsg64.time so Win32 MSG.time stays accurate.
extern thread_local uint32_t t_current_pointer_generation;
extern uint64_t hle_GetMessageExtraInfo() noexcept;

// Native C++ handler hook (optional override for unit tests and HLE built-in window classes)
using NativeWndProcFn = int64_t (*)(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);

class WindowManager {
public:
    static WindowManager& instance() {
        static WindowManager inst;
        return inst;
    }

    // Event-driven wakeup callback (Route B: wakes host compositor ONLY on dirty/input; 0% idle CPU)
    void set_present_wakeup_callback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lk(mu_);
        present_wakeup_cb_ = std::move(cb);
    }

    void set_desktop_metrics(int32_t logical_w, int32_t logical_h, float dpi_scale) noexcept {
        desktop_w_.store(logical_w > 0 ? logical_w : 1920, std::memory_order_relaxed);
        desktop_h_.store(logical_h > 0 ? logical_h : 1080, std::memory_order_relaxed);
        dpi_scale_.store(dpi_scale > 0.1f ? dpi_scale : 1.0f, std::memory_order_relaxed);
    }
    int32_t get_system_metrics(int32_t index) const noexcept {
        switch (index) {
        case kSmCxScreen: return desktop_w_.load(std::memory_order_relaxed);
        case kSmCyScreen: return desktop_h_.load(std::memory_order_relaxed);
        default: return 0;
        }
    }

    uint32_t get_dpi() const noexcept {
        return static_cast<uint32_t>(96.0f * dpi_scale_.load(std::memory_order_relaxed) + 0.5f);
    }

    float dpi_scale() const noexcept { return dpi_scale_.load(std::memory_order_relaxed); }

    // Register a host-side C++ WndProc under a synthetic low-39-bit RIP for tests / built-in classes.
    uint64_t register_native_wndproc(NativeWndProcFn fn);

    uint16_t register_class_w(const char16_t* class_name, uint64_t wndproc_rip, uint32_t style = 0);
    uint64_t create_window_ex_w(uint32_t ex_style, const char16_t* class_name, const char16_t* title,
                                uint32_t style, int32_t x, int32_t y, int32_t w, int32_t h,
                                uint64_t parent_hwnd, int64_t create_param = 0, uint64_t hmenu = 0);
    bool destroy_window(uint64_t hwnd);
    bool show_window(uint64_t hwnd, int32_t cmd_show);
    bool invalidate_rect(uint64_t hwnd, const WinRect* rect);
    // Invalidate the sampled WM_NCHITTEST grid after a Guest-thread placement
    // transition that changes custom frame controls.
    void invalidate_nonclient_hit_cache(uint64_t hwnd);
    bool validate_rect(uint64_t hwnd, const WinRect* rect);
    bool get_paint_rect(uint64_t hwnd, WinRect* out_rect) const;
    bool get_client_rect(uint64_t hwnd, WinRect* out_rect) const;
    bool get_client_bounds(uint64_t hwnd, WinRect* out_rect) const;
    // Atomically read the outer dimensions, client origin and geometry version
    // used to tag a window surface at allocation time.
    bool get_window_surface_info(uint64_t hwnd, int32_t* out_w, int32_t* out_h,
                                 int32_t* out_client_left, int32_t* out_client_top,
                                 uint64_t* out_generation) const;
    // Screen-coordinate rectangle (Win32 GetWindowRect semantics for both
    // top-level and WS_CHILD windows).
    bool get_window_rect(uint64_t hwnd, WinRect* out_rect) const;
    // WINDOWPLACEMENT normal rectangle in screen coordinates and show state.
    bool get_window_placement(uint64_t hwnd, uint32_t* show_cmd, WinRect* normal_rect) const;
    // Outer rectangle in the coordinate space accepted by MoveWindow /
    // SetWindowPos: screen coordinates for top-level windows, parent-client
    // coordinates for WS_CHILD windows.
    bool get_window_rect_local(uint64_t hwnd, WinRect* out_rect) const;
    void refresh_nonclient_metrics(uint64_t hwnd, bool mark_dirty = true);
    void rebuild_nonclient_hit_cache(uint64_t hwnd);
    // True only when the cached map belongs to the current window/state.
    // A dirty or incomplete cache must not be used to classify touch input.
    bool nonclient_hit_cache_ready(uint64_t hwnd) const;
    void request_nonclient_paint(uint64_t hwnd, bool activate = false);
    int nonclient_hit_test_cached(uint64_t hwnd, int32_t screen_x, int32_t screen_y) const;
    bool screen_to_client_coords(uint64_t hwnd, int32_t sx, int32_t sy, int32_t* out_x, int32_t* out_y) const;
    bool client_to_screen_coords(uint64_t hwnd, int32_t cx, int32_t cy, int32_t* out_x, int32_t* out_y) const;
    struct DeferredWindowPosItem {
        uint64_t hwnd = 0;
        int32_t x = 0;
        int32_t y = 0;
        int32_t cx = 0;
        int32_t cy = 0;
        uint32_t flags = 0;
    };
    bool move_window(uint64_t hwnd, int32_t x, int32_t y, int32_t w, int32_t h, bool repaint);
    bool set_window_pos(uint64_t hwnd, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags,
                        bool notify_compositor = true);
    // Atomically apply a DeferWindowPos batch under one lock before dispatching
    // notifications so the compositor never sees a half-moved layout.
    bool apply_deferred_window_pos(const std::vector<DeferredWindowPosItem>& batch);
    bool redraw_window(uint64_t hwnd, const WinRect* rect, uint32_t flags);
    void notify_compositor() { notify_compositor_unlocked(); }
    // Coalesce compositor wakeups while a batch of WM_PAINT messages is drained
    // on the current Guest thread so intermediate child frames are not presented.
    void begin_present_batch();
    void end_present_batch();
    void set_paint_batch_active(bool active);
    // UI-thread-safe position update: changes only geometry and queues WM_MOVE
    // for the owning Guest thread (never executes Guest WndProc synchronously).
    bool move_window_async(uint64_t hwnd, int32_t x, int32_t y);
    uint64_t get_parent(uint64_t hwnd) const;
    uint64_t get_ancestor(uint64_t hwnd, uint32_t flags) const;
    uint64_t set_parent(uint64_t hwnd, uint64_t new_parent);
    bool is_child(uint64_t parent, uint64_t child) const;
    void set_host_primary_window(uint64_t hwnd);
    bool is_host_primary_window(uint64_t hwnd) const;
    bool is_window_visible(uint64_t hwnd) const;
    int64_t get_class_long_ptr_w(uint64_t hwnd, int32_t index) const;
    bool set_window_text_w(uint64_t hwnd, const char16_t* text);
    std::u16string get_window_text_w(uint64_t hwnd) const;
    uint64_t get_menu_handle(uint64_t hwnd) const;
    // Direct children only (order of creation).
    std::vector<uint64_t> get_child_windows(uint64_t parent) const;
    bool has_child_windows(uint64_t parent) const;
    // Recursive pre-order descendants (Win32 EnumChildWindows semantics).
    // When parent == 0, enumerates top-level non-destroyed windows.
    std::vector<uint64_t> get_descendant_windows(uint64_t parent) const;
    std::vector<uint64_t> get_thread_windows(uint32_t tid) const;

    struct VisibleWindowSnap {
        uint64_t hwnd = 0;
        int32_t screen_x = 0;
        int32_t screen_y = 0;
        int32_t w = 0;
        int32_t h = 0;
        bool enabled = true;
        // Visible client rectangle in Guest screen coordinates. WS_CHILD
        // windows are clipped by every ancestor's client area.
        int32_t clip_x = 0;
        int32_t clip_y = 0;
        int32_t clip_w = 0;
        int32_t clip_h = 0;
        uint64_t geometry_generation = 0;
    };
    std::vector<VisibleWindowSnap> get_visible_windows_in_z_order() const;
    void set_cursor_pos(int32_t x, int32_t y) noexcept {
        cursor_x_.store(x, std::memory_order_relaxed);
        cursor_y_.store(y, std::memory_order_relaxed);
    }
    void get_cursor_pos(int32_t* out_x, int32_t* out_y) const noexcept {
        if (out_x) *out_x = cursor_x_.load(std::memory_order_relaxed);
        if (out_y) *out_y = cursor_y_.load(std::memory_order_relaxed);
    }

    int64_t set_window_long_ptr_w(uint64_t hwnd, int32_t index, int64_t new_val);
    int64_t get_window_long_ptr_w(uint64_t hwnd, int32_t index) const;
    int64_t call_window_proc_w(uint64_t prev_proc_rip, uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);
    int64_t def_window_proc_w(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);

    uint64_t set_timer(uint64_t hwnd, uint64_t timer_id, uint32_t elapse_ms, uint64_t timer_proc_rip = 0);
    bool kill_timer(uint64_t hwnd, uint64_t timer_id);

    uint64_t set_focus(uint64_t hwnd);
    // Cross-thread/UI-thread safe focus update: publishes the new focus
    // immediately and queues WM_KILLFOCUS/WM_SETFOCUS without blocking the caller.
    uint64_t request_focus_async(uint64_t hwnd);
    uint64_t get_focus() const noexcept { return focus_hwnd_.load(std::memory_order_acquire); }
    uint64_t set_capture(uint64_t hwnd);
    bool release_capture();
    // Non-blocking recovery variant for host input callers: clear capture and
    // queue WM_CAPTURECHANGED instead of synchronously re-entering Guest code.
    bool release_capture_async() {
        const uint64_t previous = capture_hwnd_.exchange(0ULL, std::memory_order_acq_rel);
        last_setcursor_hwnd_.store(0ULL, std::memory_order_release);
        last_setcursor_hit_code_.store(0u, std::memory_order_release);
        if (previous != 0) post_message_hwnd(previous, kWmCaptureChanged, 0ULL, 0LL);
        return true;
    }
    uint64_t get_capture() const noexcept { return capture_hwnd_.load(std::memory_order_acquire); }
    bool enable_window(uint64_t hwnd, bool enable);
    bool is_window_enabled(uint64_t hwnd) const;
    uint64_t get_dlg_item(uint64_t parent_hwnd, int32_t control_id) const;
    int32_t get_dlg_ctrl_id(uint64_t hwnd) const;
    uint64_t hit_test_window(int32_t logical_x, int32_t logical_y) const;
    uint64_t window_from_point(int32_t logical_x, int32_t logical_y) const;
    uint64_t child_window_from_point_ex(uint64_t parent_hwnd, int32_t client_x, int32_t client_y,
                                        uint32_t flags) const;
    uint32_t get_window_owner_tid(uint64_t hwnd) const;

    void post_quit_message(int32_t exit_code);

    std::shared_ptr<ThreadMessageQueue> get_or_create_queue(uint32_t tid) {
        std::lock_guard<std::mutex> lk(mu_);
        auto& q = queues_[tid];
        if (!q) q = std::make_shared<ThreadMessageQueue>();
        return q;
    }

    // Priority 1: drain all cross-thread SendMessageW packets without holding locks across Guest calls.
    void drain_sent_messages(ThreadMessageQueue& q) {
        for (;;) {
            std::shared_ptr<SentMessagePacket> pkt;
            {
                std::lock_guard<std::mutex> lk(q.mu);
                if (q.sent_queue.empty()) break;
                pkt = std::move(q.sent_queue.front());
                q.sent_queue.pop_front();
            }
            const int64_t res = dispatch_to_wndproc_unlocked(pkt->hwnd, pkt->msg, pkt->wparam, pkt->lparam);
            {
                std::lock_guard<std::mutex> dlk(pkt->done_mu);
                pkt->result = res;
                pkt->completed = true;
            }
            pkt->done_cv.notify_one();
        }
    }

    // Arbitrary-depth same-thread reentrant + cross-thread deadlock-free SendMessageW.
    int64_t send_message(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
        uint32_t target_tid = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it == windows_.end()) return 0;
            target_tid = it->second->owner_tid;
        }
        const uint32_t my_tid = current_guest_tid();
        if (target_tid == my_tid) {
            return dispatch_to_wndproc_unlocked(hwnd, msg, wp, lp);
        }
        auto target_q = get_or_create_queue(target_tid);
        auto my_q = get_or_create_queue(my_tid);
        auto pkt = std::make_shared<SentMessagePacket>();
        pkt->hwnd = hwnd;
        pkt->msg = msg;
        pkt->wparam = wp;
        pkt->lparam = lp;
        {
            std::lock_guard<std::mutex> lk(target_q->mu);
            target_q->sent_queue.push_back(pkt);
        }
        target_q->wake();
        for (;;) {
            drain_sent_messages(*my_q);
            std::unique_lock<std::mutex> dlk(pkt->done_mu);
            if (pkt->completed) return pkt->result;
            pkt->done_cv.wait_for(dlk, std::chrono::milliseconds(1));
        }
    }

    // Bounded variant for the Android UI thread, which must never wait forever
    // for a Guest thread blocked in a modal picker. Returns false on timeout;
    // the queued packet stays harmless and completion is ignored.
    bool try_send_message(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp,
                          int64_t* out_result, uint32_t timeout_ms) {
        uint32_t target_tid = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it == windows_.end()) return false;
            target_tid = it->second->owner_tid;
        }
        const uint32_t my_tid = current_guest_tid();
        if (target_tid == my_tid) {
            const int64_t result = dispatch_to_wndproc_unlocked(hwnd, msg, wp, lp);
            if (out_result) *out_result = result;
            return true;
        }
        auto target_q = get_or_create_queue(target_tid);
        auto my_q = get_or_create_queue(my_tid);
        auto pkt = std::make_shared<SentMessagePacket>();
        pkt->hwnd = hwnd;
        pkt->msg = msg;
        pkt->wparam = wp;
        pkt->lparam = lp;
        {
            std::lock_guard<std::mutex> lk(target_q->mu);
            target_q->sent_queue.push_back(pkt);
        }
        target_q->wake();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            drain_sent_messages(*my_q);
            std::unique_lock<std::mutex> dlk(pkt->done_mu);
            if (pkt->completed) {
                if (out_result) *out_result = pkt->result;
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) return false;
            pkt->done_cv.wait_for(dlk, std::chrono::milliseconds(1));
        }
    }

    // Asynchronous post with tail coalescing for high-rate motion/move/wheel
    // messages and extra-info propagation. Never coalesces WM_POINTERUPDATE so
    // stylus stroke packets retain full pressure/tilt fidelity.
    void post_message(uint32_t target_tid, const WinMsg64& msg, uint64_t extra_info = 0,
                      uint32_t pointer_generation = 0, bool recompute_client_lparam = false) {
        auto q = get_or_create_queue(target_tid);
        {
            std::lock_guard<std::mutex> lk(q->mu);
            bool coalesced = false;
            if (!q->posted_queue.empty()) {
                auto& back = q->posted_queue.back();
                if ((msg.message == kWmMouseMove || msg.message == kWmNcMouseMove) &&
                    back.msg.message == msg.message &&
                    back.msg.hwnd == msg.hwnd &&
                    back.msg.wParam == msg.wParam &&
                    back.extra_info == extra_info) {
                    back.msg = msg;
                    back.pointer_generation = pointer_generation;
                    back.recompute_client_lparam = recompute_client_lparam;
                    coalesced = true;
                } else if (msg.message == kWmMove && msg.hwnd != 0) {
                    // Coalesce consecutive WM_MOVE updates for the same window,
                    // scanning past unrelated windows' messages without crossing
                    // any other message targeted at this same hwnd.
                    int scanned = 0;
                    for (auto rit = q->posted_queue.rbegin();
                         rit != q->posted_queue.rend() && scanned < 16; ++rit, ++scanned) {
                        if (rit->msg.hwnd != msg.hwnd) continue;
                        if (rit->msg.message == kWmMove && rit->msg.wParam == msg.wParam &&
                            rit->extra_info == extra_info) {
                            rit->msg = msg;
                            rit->pointer_generation = pointer_generation;
                            rit->recompute_client_lparam = recompute_client_lparam;
                            coalesced = true;
                        }
                        break;
                    }
                } else if ((msg.message == kWmMouseWheel || msg.message == kWmMouseHWheel) &&
                           back.msg.message == msg.message &&
                           back.msg.hwnd == msg.hwnd &&
                           (back.msg.wParam & 0xFFFFULL) == (msg.wParam & 0xFFFFULL) &&
                           back.extra_info == extra_info) {
                    const int32_t prev_delta =
                        static_cast<int16_t>((back.msg.wParam >> 16) & 0xFFFFULL);
                    const int32_t add_delta =
                        static_cast<int16_t>((msg.wParam >> 16) & 0xFFFFULL);
                    const bool same_dir =
                        (prev_delta > 0 && add_delta > 0) || (prev_delta < 0 && add_delta < 0);
                    const int32_t sum = prev_delta + add_delta;
                    if (same_dir && sum >= -32768 && sum <= 32767) {
                        const uint64_t merged_wp =
                            (static_cast<uint64_t>(static_cast<uint16_t>(static_cast<int16_t>(sum))) << 16) |
                            (msg.wParam & 0xFFFFULL);
                        back.msg = msg;
                        back.msg.wParam = merged_wp;
                        back.pointer_generation = pointer_generation;
                        back.recompute_client_lparam = recompute_client_lparam;
                        coalesced = true;
                    }
                }
            }
            if (!coalesced) {
                q->posted_queue.push_back(QueuedWinMsg{msg, extra_info, pointer_generation, recompute_client_lparam});
            }
        }
        q->wake();
    }

    void post_message_front(uint32_t target_tid, const WinMsg64& msg, uint64_t extra_info = 0) {
        auto q = get_or_create_queue(target_tid);
        {
            std::lock_guard<std::mutex> lk(q->mu);
            q->posted_queue.push_front(QueuedWinMsg{msg, extra_info, 0u, false, false, 0u, 0u});
        }
        q->wake();
    }

    bool post_message_hwnd(uint64_t hwnd, uint32_t message, uint64_t wp, int64_t lp, uint64_t extra_info = 0) {
        const uint32_t tid = get_window_owner_tid(hwnd);
        if (tid == 0) return false;
        WinMsg64 m{};
        m.hwnd = hwnd;
        m.message = message;
        m.wParam = wp;
        m.lParam = lp;
        post_message(tid, m, extra_info);
        return true;
    }

    bool post_key_message(uint64_t hwnd, uint32_t message, uint64_t wp, int64_t lp,
                          bool sync_key_state_on_dequeue, uint8_t specific_vk = 0,
                          uint32_t translated_char = 0) {
        const uint32_t tid = get_window_owner_tid(hwnd);
        if (tid == 0) return false;
        WinMsg64 m{};
        m.hwnd = hwnd;
        m.message = message;
        m.wParam = wp;
        m.lParam = lp;
        auto q = get_or_create_queue(tid);
        {
            std::lock_guard<std::mutex> lk(q->mu);
            q->posted_queue.push_back(QueuedWinMsg{
                m, 0ULL, 0u, false, sync_key_state_on_dequeue, specific_vk, translated_char});
        }
        q->wake();
        return true;
    }

    // Post a client-space mouse message carrying screen coordinates in MSG.pt.
    // Client lParam is recomputed from the target's live window origin on
    // dequeue so moving splitters never accumulate stale cross-thread offsets.
    bool post_client_mouse_message(uint64_t hwnd, uint32_t message, uint64_t wp,
                                   int32_t screen_x, int32_t screen_y, uint64_t extra_info = 0) {
        const uint32_t tid = get_window_owner_tid(hwnd);
        if (tid == 0) return false;
        int32_t lx = screen_x, ly = screen_y;
        if (!screen_to_client_coords(hwnd, screen_x, screen_y, &lx, &ly)) return false;
        WinMsg64 m{};
        m.hwnd = hwnd;
        m.message = message;
        m.wParam = wp;
        m.lParam = static_cast<int64_t>(
            (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF));
        m.pt_x = screen_x;
        m.pt_y = screen_y;
        post_message(tid, m, extra_info, 0u, /*recompute_client_lparam=*/true);
        return true;
    }

    // 4-level priority message pump (GetMessageW / PeekMessageW)
    bool fetch_message(WinMsg64* out_msg, uint64_t filter_hwnd, uint32_t min_msg, uint32_t max_msg,
                       bool blocking, bool remove_msg) {
        const uint32_t tid = current_guest_tid();
        auto q = get_or_create_queue(tid);
        const bool unfiltered = (filter_hwnd == 0 && min_msg == 0 && max_msg == 0);
        for (;;) {
            // Level 1: cross-thread synchronous SentMessage packets
            drain_sent_messages(*q);
            bool found_posted = false;
            bool recompute_client = false;
            bool try_fair_paint = false;
            {
                std::lock_guard<std::mutex> lk(q->mu);
                // Level 2: asynchronously posted & input messages
                for (auto it = q->posted_queue.begin(); it != q->posted_queue.end(); ++it) {
                    if (matches_filter(it->msg, filter_hwnd, min_msg, max_msg)) {
                        // Prevent continuous high-rate WM_MOUSEMOVE / WM_NCMOUSEMOVE /
                        // WM_MOVE streams from starving Level 4 WM_PAINT during
                        // interactive splitter, scrollbar, or caption drags.
                        // Never defer button down/up, key events, or WM_QUIT.
                        if (unfiltered && is_fair_paint_yield_msg(it->msg.message)) {
                            const auto now = std::chrono::steady_clock::now();
                            if (q->paint_drain_count >= 64u) {
                                q->draining_paints = false;
                                q->paint_drain_count = 0;
                                q->last_paint_drain = now;
                            } else if (q->draining_paints ||
                                       q->last_paint_drain.time_since_epoch().count() == 0 ||
                                       (now - q->last_paint_drain) >= std::chrono::milliseconds(16)) {
                                try_fair_paint = true;
                                break;
                            }
                        }
                        *out_msg = it->msg;
                        recompute_client = it->recompute_client_lparam;
                        if (remove_msg) {
                            t_last_msg_extra_info = it->extra_info;
                            t_current_pointer_generation = it->pointer_generation;
                            sync_pointer_button_key_state(it->msg.message);
                            if (it->sync_key_state_on_dequeue) {
                                sync_dequeued_key_state(it->msg.message,
                                                        static_cast<uint32_t>(it->msg.wParam),
                                                        it->specific_vk, it->msg.lParam);
                            }
                            if (it->msg.message == kWmKeyDown || it->msg.message == kWmSysKeyDown) {
                                note_dequeued_key_meta(it->msg.hwnd, it->msg.message,
                                                       static_cast<uint32_t>(it->msg.wParam),
                                                       it->msg.lParam, it->translated_char);
                            } else {
                                note_dequeued_key_meta(0ULL, 0u, 0u, 0LL, 0u);
                            }
                            if (!is_fair_paint_yield_msg(it->msg.message)) {
                                q->draining_paints = false;
                                q->paint_drain_count = 0;
                            }
                            q->posted_queue.erase(it);
                        }
                        found_posted = true;
                        break;
                    }
                }
                if (!found_posted && !try_fair_paint) {
                    // Level 3: WM_QUIT once posted_queue is drained
                    if (q->quit_posted) {
                        std::memset(out_msg, 0, sizeof(*out_msg));
                        out_msg->message = kWmQuit;
                        out_msg->wParam = static_cast<uint64_t>(q->quit_code);
                        if (remove_msg) {
                            t_last_msg_extra_info = 0;
                            t_current_pointer_generation = 0;
                            q->quit_posted = false;
                        }
                        return true;
                    }
                }
            }
            if (try_fair_paint) {
                if (try_synthesize_paint_or_timer(tid, 0, kWmPaint, kWmPaint, remove_msg, out_msg)) {
                    if (remove_msg) {
                        {
                            std::lock_guard<std::mutex> lk(q->mu);
                            q->draining_paints = true;
                            ++q->paint_drain_count;
                        }
                        set_paint_batch_active(true);
                        t_last_msg_extra_info = 0;
                        t_current_pointer_generation = 0;
                    }
                    return true;
                }
                {
                    std::lock_guard<std::mutex> lk(q->mu);
                    q->draining_paints = false;
                    q->paint_drain_count = 0;
                    q->last_paint_drain = std::chrono::steady_clock::now();
                }
                if (remove_msg) set_paint_batch_active(false);
                continue;
            }
            if (found_posted) {
                if (remove_msg && !is_fair_paint_yield_msg(out_msg->message)) {
                    set_paint_batch_active(false);
                }
                if (recompute_client && out_msg->hwnd != 0) {
                    int32_t lx = 0, ly = 0;
                    if (screen_to_client_coords(out_msg->hwnd, out_msg->pt_x, out_msg->pt_y, &lx, &ly)) {
                        out_msg->lParam = static_cast<int64_t>(
                            (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF));
                    }
                }
                return true;
            }
            // Level 4: synthesized WM_PAINT and monotonic WM_TIMER
            if (try_synthesize_paint_or_timer(tid, filter_hwnd, min_msg, max_msg, remove_msg, out_msg)) {
                if (remove_msg) {
                    if (out_msg->message == kWmPaint) {
                        set_paint_batch_active(true);
                    } else {
                        set_paint_batch_active(false);
                    }
                    t_last_msg_extra_info = 0;
                    t_current_pointer_generation = 0;
                }
                return true;
            }
            if (unfiltered) {
                std::lock_guard<std::mutex> lk(q->mu);
                if (q->draining_paints) {
                    q->draining_paints = false;
                    q->paint_drain_count = 0;
                    q->last_paint_drain = std::chrono::steady_clock::now();
                }
            }
            if (remove_msg && unfiltered) set_paint_batch_active(false);
            if (!blocking) return false;
            std::unique_lock<std::mutex> lk(q->mu);
            if (q->sent_queue.empty() && q->posted_queue.empty() && !q->quit_posted) {
                q->cv.wait_for(lk, std::chrono::milliseconds(8));
            }
        }
    }

    // Win32 TranslateMessage: converts WM_KEYDOWN/WM_SYSKEYDOWN into WM_CHAR /
    // WM_SYSCHAR only when the application message loop did not consume the key
    // as a hotkey before calling TranslateMessage.
    bool translate_message(const WinMsg64& msg);

    int64_t dispatch_message(const WinMsg64& msg) {
        if (msg.hwnd == 0) return 0;
        // Rebuild stale non-client hit regions on the Guest thread, before the
        // next message is dispatched to that window. InvalidateRect only marks
        // dirty: Android input must never synchronously call Guest WndProc.
        if (!nonclient_hit_cache_ready(msg.hwnd)) rebuild_nonclient_hit_cache(msg.hwnd);
        maybe_dispatch_set_cursor(msg);
        sync_pointer_button_key_state(msg.message);
        return dispatch_to_wndproc_unlocked(msg.hwnd, msg.message, msg.wParam, msg.lParam);
    }

    int64_t dispatch_to_wndproc_unlocked(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp);

    void reset_for_tests();

private:
    void maybe_dispatch_set_cursor(const WinMsg64& msg);
    static bool is_fair_paint_yield_msg(uint32_t msg) noexcept {
        return msg == kWmMouseMove || msg == kWmNcMouseMove || msg == kWmMove;
    }
    static bool matches_filter(const WinMsg64& m, uint64_t f_hwnd, uint32_t lo, uint32_t hi) noexcept {
        if (f_hwnd != 0 && m.hwnd != f_hwnd) return false;
        if ((lo != 0 || hi != 0) && (m.message < lo || m.message > hi)) return false;
        return true;
    }
    // Win32 GetKeyState reflects button and key transitions when the owning
    // Guest thread consumes the message, never when the host posts it.
    static void sync_pointer_button_key_state(uint32_t message) noexcept;
    static void sync_dequeued_key_state(uint32_t message, uint32_t vk, uint8_t specific_vk,
                                        int64_t lparam) noexcept;
    static void note_dequeued_key_meta(uint64_t hwnd, uint32_t message, uint32_t vk, int64_t lparam,
                                       uint32_t translated_char) noexcept;

    bool try_synthesize_paint_or_timer(uint32_t tid, uint64_t f_hwnd, uint32_t lo, uint32_t hi,
                                       bool remove_msg, WinMsg64* out);
    bool is_window_visible_locked(uint64_t hwnd) const;
    void collect_visible_descendants_locked(uint64_t root, bool mark_dirty, std::vector<uint64_t>& out);
    int32_t maximized_frame_overhang_limit_locked(int32_t desk_w, int32_t desk_h,
                                                  int32_t observed_frame_x = 0) const noexcept;
    void notify_compositor_unlocked();

    mutable std::mutex mu_;
    uint64_t next_hwnd_ = 0x0000000000010010ULL;
    uint16_t next_atom_ = 0xC001u;
    uint64_t next_native_proc_rip_ = 0x000000007F001000ULL;
    uint64_t next_timer_id_ = 1ULL;
    std::atomic<int32_t> desktop_w_{1920};
    std::atomic<int32_t> desktop_h_{1080};
    std::atomic<float> dpi_scale_{1.0f};
    std::atomic<uint64_t> focus_hwnd_{0};
    std::atomic<uint64_t> capture_hwnd_{0};
    std::atomic<uint64_t> last_setcursor_hwnd_{0};
    std::atomic<uint16_t> last_setcursor_hit_code_{0};
    std::atomic<int32_t> cursor_x_{400};
    std::atomic<int32_t> cursor_y_{300};
    std::unordered_map<std::u16string, WindowClassEntry> classes_;
    std::unordered_map<uint64_t, std::shared_ptr<WindowObject>> windows_;
    std::vector<uint64_t> z_order_; // back = topmost
    std::vector<WindowTimer> timers_;
    std::unordered_map<uint64_t, NativeWndProcFn> native_procs_;
    std::unordered_map<uint32_t, std::shared_ptr<ThreadMessageQueue>> queues_;
    std::function<void()> present_wakeup_cb_;
};

// Lightweight dwmapi.dll HLE stubs (WP2.1: desktop composition queries never crash or return bogus handles)
inline int32_t hle_DwmIsCompositionEnabled(int32_t* out_enabled) noexcept {
    if (!out_enabled) return recomp::win32::kEInvalidArg;
    *out_enabled = 1; // Win10+ DWM composition is always enabled
    return recomp::win32::kSOk;
}

inline int32_t hle_DwmGetWindowAttribute(uint64_t hwnd, uint32_t attr, void* out_buf, uint32_t cb) noexcept {
    if (!out_buf || cb == 0) return recomp::win32::kEInvalidArg;
    if (attr == 9u /*DWMWA_EXTENDED_FRAME_BOUNDS*/ && cb >= sizeof(WinRect)) {
        WinRect r{};
        if (WindowManager::instance().get_window_rect(hwnd, &r)) {
            std::memcpy(out_buf, &r, sizeof(r));
            return recomp::win32::kSOk;
        }
    }
    std::memset(out_buf, 0, cb);
    return recomp::win32::kSOk;
}

inline int32_t hle_DwmSetWindowAttribute(uint64_t /*hwnd*/, uint32_t /*attr*/, const void* /*buf*/,
                                         uint32_t /*cb*/) noexcept {
    return recomp::win32::kSOk;
}

inline int32_t hle_DwmFlush() noexcept { return recomp::win32::kSOk; }

} // namespace recomp::gui
