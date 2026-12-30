#include "cursor_manager.hpp"
#include "guest_heap.hpp"
#include "gdi_cpu.hpp"
#include "ime_bridge.hpp"
#include "pointer_hle.hpp"
#include "user32_queue.hpp"
#include "win32_input_constants.hpp"
#include "win32_window_commands.hpp"
#include "win32_window_styles.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace recomp::gui {

using namespace recomp::win32;

namespace {

std::atomic<uint32_t> g_host_dpi{96};

std::u16string to_lower_u16(const char16_t* s) {
    std::u16string out;
    if (!s) return out;
    while (*s) {
        char16_t ch = *s++;
        if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch - u'A' + u'a');
        out.push_back(ch);
    }
    return out;
}

} // namespace

void set_host_dpi(uint32_t dpi) noexcept {
    g_host_dpi.store(dpi >= 96u ? dpi : 96u, std::memory_order_relaxed);
}

uint32_t get_host_dpi() noexcept {
    return g_host_dpi.load(std::memory_order_relaxed);
}

uint64_t WindowManager::register_native_wndproc(NativeWndProcFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    const uint64_t rip = next_native_proc_rip_;
    next_native_proc_rip_ += 16ULL;
    native_procs_[rip] = fn;
    return rip;
}

uint16_t WindowManager::register_class_w(const char16_t* class_name, uint64_t wndproc_rip, uint32_t style) {
    if (!class_name || !*class_name) return 0;
    const std::u16string key = to_lower_u16(class_name);
    std::lock_guard<std::mutex> lk(mu_);
    const uint16_t atom = next_atom_++;
    WindowClassEntry e{};
    e.class_name_lower = key;
    e.wndproc_rip = wndproc_rip ? wndproc_rip : kHleDefWindowProcRip;
    e.style = style;
    classes_[key] = e;
    std::u16string atom_key = u"#";
    const std::string dec = std::to_string(atom);
    for (char ch : dec) atom_key.push_back(static_cast<char16_t>(ch));
    classes_[atom_key] = std::move(e);
    return atom;
}

uint64_t WindowManager::create_window_ex_w(uint32_t ex_style, const char16_t* class_name, const char16_t* title,
                                           uint32_t style, int32_t x, int32_t y, int32_t w, int32_t h,
                                           uint64_t parent_hwnd, int64_t create_param, uint64_t hmenu) {
    const std::u16string key = to_lower_u16(class_name);
    const int32_t actual_x = (x == kCwUsedDefault) ? 0 : x;
    const int32_t actual_y = (y == kCwUsedDefault) ? 0 : y;
    const int32_t actual_w = (w == kCwUsedDefault)
        ? desktop_w_.load(std::memory_order_relaxed) : std::max<int32_t>(0, w);
    const int32_t actual_h = (h == kCwUsedDefault)
        ? desktop_h_.load(std::memory_order_relaxed) : std::max<int32_t>(0, h);
    uint64_t hwnd = 0;
    uint64_t wndproc_rip = kHleDefWindowProcRip;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto cit = classes_.find(key);
        if (cit != classes_.end()) {
            wndproc_rip = cit->second.wndproc_rip;
        }
        auto obj = std::make_shared<WindowObject>();
        hwnd = next_hwnd_;
        next_hwnd_ += 4ULL;
        obj->hwnd = hwnd;
        obj->owner_tid = current_guest_tid();
        obj->wndproc_rip = wndproc_rip;
        obj->parent_hwnd = parent_hwnd;
        obj->hmenu = hmenu;
        obj->menu_or_id = static_cast<int64_t>(hmenu);
        obj->class_name = key;
        obj->title = title ? std::u16string(title) : std::u16string();
        obj->style = style;
        obj->ex_style = ex_style;
        obj->x = actual_x;
        obj->y = actual_y;
        obj->w = actual_w;
        obj->h = actual_h;
        obj->restore_x = actual_x;
        obj->restore_y = actual_y;
        obj->restore_w = actual_w;
        obj->restore_h = actual_h;
        obj->client_rect = WinRect{0, 0, obj->w, obj->h};
        obj->visible = (style & recomp::win32::kWsVisible) != 0;
        obj->enabled = (style & recomp::win32::kWsDisabled) == 0;
        const bool has_area = obj->w > 0 && obj->h > 0;
        obj->needs_paint = obj->visible && has_area;
        if (obj->visible && has_area) {
            obj->dirty_rect = WinRect{0, 0, obj->w, obj->h};
        }
        windows_[hwnd] = obj;
        z_order_.push_back(hwnd);
        // In Win32 only a WS_CHILD window is inserted into its Parent's child
        // list. For an owned popup/top-level, hwndParent stores the owner;
        // treating it as a child duplicates it in the z-order compositor and
        // makes EnumChildWindows descend into independent owned windows.
        if (parent_hwnd != 0 && (style & recomp::win32::kWsChild) != 0) {
            auto pit = windows_.find(parent_hwnd);
            if (pit != windows_.end() && pit->second) {
                auto& siblings = pit->second->children;
                if (std::find(siblings.begin(), siblings.end(), hwnd) == siblings.end()) siblings.push_back(hwnd);
            }
        }
        if (focus_hwnd_.load(std::memory_order_relaxed) == 0 && parent_hwnd == 0) {
            focus_hwnd_.store(hwnd, std::memory_order_release);
        }
    }

    // Win64 CREATESTRUCTW (80 bytes) passed as lParam to WM_NCCREATE and WM_CREATE.
    struct CreateStructW64 {
        uint64_t lpCreateParams; // +0x00
        uint64_t hInstance;      // +0x08
        uint64_t hMenu;          // +0x10
        uint64_t hwndParent;     // +0x18
        int32_t cy;              // +0x20
        int32_t cx;              // +0x24
        int32_t y;               // +0x28
        int32_t x;               // +0x2C
        int32_t style;           // +0x30
        uint32_t _pad0;          // +0x34
        uint64_t lpszName;       // +0x38
        uint64_t lpszClass;      // +0x40
        uint32_t dwExStyle;      // +0x48
        uint32_t _pad1;          // +0x4C
    };
    static_assert(sizeof(CreateStructW64) == 80);

    auto* cs = static_cast<CreateStructW64*>(recomp::mem::hle_calloc(1, sizeof(CreateStructW64)));
    char16_t* name_copy = nullptr;
    char16_t* cls_copy = nullptr;
    int64_t cs_lparam = create_param;
    if (cs) {
        if (title) {
            size_t len = 0;
            while (title[len] != 0) ++len;
            name_copy = static_cast<char16_t*>(recomp::mem::hle_calloc(len + 1u, sizeof(char16_t)));
            if (name_copy && len > 0) std::memcpy(name_copy, title, len * sizeof(char16_t));
        }
        if (class_name) {
            size_t len = 0;
            while (class_name[len] != 0) ++len;
            cls_copy = static_cast<char16_t*>(recomp::mem::hle_calloc(len + 1u, sizeof(char16_t)));
            if (cls_copy && len > 0) std::memcpy(cls_copy, class_name, len * sizeof(char16_t));
        }
        cs->lpCreateParams = static_cast<uint64_t>(create_param);
        cs->hInstance = 0x140000000ULL;
        cs->hMenu = hmenu;
        cs->hwndParent = parent_hwnd;
        cs->cy = actual_h;
        cs->cx = actual_w;
        cs->y = actual_y;
        cs->x = actual_x;
        cs->style = static_cast<int32_t>(style);
        cs->lpszName = reinterpret_cast<uintptr_t>(name_copy);
        cs->lpszClass = reinterpret_cast<uintptr_t>(cls_copy);
        cs->dwExStyle = ex_style;
        cs_lparam = static_cast<int64_t>(reinterpret_cast<uintptr_t>(cs));
    }

    auto free_cs = [&]() {
        if (name_copy) recomp::mem::hle_free(name_copy);
        if (cls_copy) recomp::mem::hle_free(cls_copy);
        if (cs) recomp::mem::hle_free(cs);
    };

    // Lock-separation invariant (B.1.2): synchronously dispatch WM_NCCREATE and WM_CREATE
    // AFTER releasing mu_ so WndProc can arbitrarily re-enter CreateWindowExW / SetWindowLongPtrW!
    const int64_t nc_res = call_window_proc_w(wndproc_rip, hwnd, kWmNcCreate, 0ULL, cs_lparam);
    if (nc_res == 0) {
        free_cs();
        destroy_window(hwnd);
        return 0;
    }
    // Real Windows performs WM_NCCALCSIZE after WM_NCCREATE and before
    // WM_CREATE. SAI uses GetClientRect during WM_CREATE to lay out children,
    // so publishing the SFL inset only after WM_CREATE would shift Windows
    // away from their painted/interactive positions.
    refresh_nonclient_metrics(hwnd);
    const int64_t cr_res = call_window_proc_w(wndproc_rip, hwnd, kWmCreate, 0ULL, cs_lparam);
    free_cs();
    if (cr_res == -1) {
        destroy_window(hwnd);
        return 0;
    }
    // Real Windows sends initial WM_SIZE / WM_MOVE during CreateWindowExW after
    // WM_CREATE so container windows (such as sflMenuWindow popups that are
    // later positioned with SWP_NOSIZE) lay out and show their children.
    if (wndproc_rip != 0 && wndproc_rip != kHleDefWindowProcRip &&
        (actual_w > 0 || actual_h > 0)) {
        WinRect client{};
        get_client_bounds(hwnd, &client);
        const int32_t client_w = std::max<int32_t>(0, client.right - client.left);
        const int32_t client_h = std::max<int32_t>(0, client.bottom - client.top);
        const int64_t size_lp = static_cast<int64_t>(
            (static_cast<uint32_t>(client_h & 0xFFFF) << 16) |
            static_cast<uint32_t>(client_w & 0xFFFF));
        call_window_proc_w(wndproc_rip, hwnd, kWmSize, kSizeRestored, size_lp);
    }
    // Real Windows notifies the parent after a child has been created. SFL uses
    // WM_PARENTNOTIFY to register dynamically created document/view windows and
    // to make their canvas visible. WS_EX_NOPARENTNOTIFY suppresses it.
    if (parent_hwnd != 0 && (style & recomp::win32::kWsChild) != 0 &&
        (style & recomp::win32::kWsPopup) == 0 &&
        (ex_style & recomp::win32::kWsExNoParentNotify) == 0) {
        uint64_t parent_proc = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto pit = windows_.find(parent_hwnd);
            if (pit != windows_.end() && pit->second) parent_proc = pit->second->wndproc_rip;
        }
        if (parent_proc != 0) {
            const uint64_t wp = kWmCreate | ((hmenu & 0xFFFFu) << 16);
            call_window_proc_w(parent_proc, parent_hwnd, kWmParentNotify, wp,
                               static_cast<int64_t>(hwnd));
        }
    }
    if (is_window_visible(hwnd) && actual_w > 0 && actual_h > 0) {
        request_nonclient_paint(hwnd, true);
        notify_compositor_unlocked();
    }
    return hwnd;
}

uint64_t WindowManager::get_menu_handle(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    return (it != windows_.end() && it->second) ? it->second->hmenu : 0ULL;
}

bool WindowManager::destroy_window(uint64_t hwnd) {
    std::vector<uint64_t> kids;
    std::vector<uint64_t> owned;
    uint64_t proc = 0;
    uint64_t parent_hwnd = 0;
    uint64_t child_id = 0;
    uint32_t style = 0;
    uint32_t ex_style = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        it->second->destroyed = true;
        kids = it->second->children;
        // Win32 destroys windows owned by the one being destroyed as well as
        // WS_CHILD children. Owned popups are deliberately not in children,
        // so collect them separately; otherwise an owned popup submenu leaks
        // after its owning menu is torn down and stays painted over the app.
        // Walk z_order_ from topmost down for deterministic teardown order.
        for (auto zit = z_order_.rbegin(); zit != z_order_.rend(); ++zit) {
            const uint64_t oh = *zit;
            if (oh == hwnd) continue;
            auto oit = windows_.find(oh);
            if (oit == windows_.end() || !oit->second) continue;
            const auto& candidate = oit->second;
            if (!candidate->destroyed && candidate->parent_hwnd == hwnd &&
                (candidate->style & recomp::win32::kWsChild) == 0) {
                owned.push_back(oh);
            }
        }
        proc = it->second->wndproc_rip;
        parent_hwnd = it->second->parent_hwnd;
        child_id = it->second->hmenu;
        style = it->second->style;
        ex_style = it->second->ex_style;
    }

    // Windows sends WM_PARENTNOTIFY before a child is hidden/destroyed too.
    // SFL relies on the matching WM_DESTROY notification to detach per-view
    // paint state; skipping it leaves the parent painting a freed document.
    if (parent_hwnd != 0 && (style & recomp::win32::kWsChild) != 0 &&
        (style & recomp::win32::kWsPopup) == 0 &&
        (ex_style & recomp::win32::kWsExNoParentNotify) == 0) {
        uint64_t parent_proc = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto pit = windows_.find(parent_hwnd);
            if (pit != windows_.end() && pit->second) parent_proc = pit->second->wndproc_rip;
        }
        if (parent_proc != 0) {
            const uint64_t wp = kWmDestroy | ((child_id & 0xFFFFu) << 16);
            call_window_proc_w(parent_proc, parent_hwnd, kWmParentNotify, wp,
                               static_cast<int64_t>(hwnd));
        }
    }

    // Win32 order: WM_DESTROY for the parent first, then recursively destroy
    // its children, and only then WM_NCDESTROY for the parent. SAI releases
    // dialog controls in these handlers; sending both parent notifications
    // after all children (or before them) tears down the wrong state and
    // corrupts later Options dialogs.
    if (proc != 0) call_window_proc_w(proc, hwnd, kWmDestroy, 0ULL, 0LL);
    for (uint64_t child : kids) destroy_window(child);
    for (uint64_t popup : owned) destroy_window(popup);
    if (proc != 0) call_window_proc_w(proc, hwnd, kWmNcDestroy, 0ULL, 0LL);
    // Window DCs and the cached window surface die with the HWND on Windows.
    // Leaving them in hwnd_surfaces_ leaks multi-megapixel DIBs on every
    // Options opening until later allocations/reuse corrupt painted panes.
    GdiManager::instance().forget_window(hwnd);
    recomp::input::ImeBridge::instance().forget_window(hwnd);

    bool cleared_focus = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it != windows_.end()) {
            const uint64_t parent = it->second->parent_hwnd;
            if (parent != 0) {
                auto pit = windows_.find(parent);
                if (pit != windows_.end() && pit->second) {
                    auto& ch = pit->second->children;
                    ch.erase(std::remove(ch.begin(), ch.end(), hwnd), ch.end());
                }
            }
            windows_.erase(it);
        }
        z_order_.erase(std::remove(z_order_.begin(), z_order_.end(), hwnd), z_order_.end());
        timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                     [hwnd](const WindowTimer& t) { return t.hwnd == hwnd; }),
                      timers_.end());
        uint64_t expected = hwnd;
        cleared_focus = focus_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
        expected = hwnd;
        capture_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
        expected = hwnd;
        if (last_setcursor_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel)) {
            last_setcursor_hit_code_.store(0u, std::memory_order_release);
        }
    }
    if (cleared_focus) {
        recomp::input::ImeBridge::instance().on_focus_changed(0ULL);
    }
    return true;
}

bool WindowManager::show_window(uint64_t hwnd, int32_t cmd_show) {
    bool was_visible = false;
    bool now_visible = false;
    bool relocate = false;
    int32_t target_x = 0, target_y = 0, target_w = 0, target_h = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        auto& win = *it->second;
        was_visible = it->second->visible;
        now_visible = (cmd_show != kSwHide);
        it->second->visible = now_visible;
        if (now_visible) it->second->style |= recomp::win32::kWsVisible;
        else it->second->style &= ~recomp::win32::kWsVisible;
        // SW_SHOWMAXIMIZED / SW_MAXIMIZE and SW_RESTORE change placement, not
        // just visibility. SAI's caption buttons call ShowWindow(SW_SHOWMAXIMIZED)
        // for a document child; maximize it inside its parent's client area.
        const bool want_max = (cmd_show == kSwShowMaximized);
        const bool want_min = (cmd_show == kSwShowMinimized || cmd_show == kSwMinimize ||
                               cmd_show == kSwShowMinNoActive || cmd_show == kSwForceMinimize);
        // SW_SHOW / SW_SHOWNA reveal a window without changing its placement.
        // Only explicit normal/restore commands cancel maximize/minimize.
        const bool normal_show = (cmd_show == kSwShowNormal || cmd_show == kSwShowNoActive);
        const bool want_restore = (cmd_show == kSwRestore) ||
                                  (normal_show && (win.maximized || win.minimized));
        if (want_max && !win.maximized) {
            if (!win.minimized) {
                win.restore_x = win.x;
                win.restore_y = win.y;
                win.restore_w = win.w;
                win.restore_h = win.h;
            }
            win.maximized = true;
            win.minimized = false;
            win.style |= recomp::win32::kWsMaximize;
            win.style &= ~recomp::win32::kWsMinimize;
            target_x = 0;
            target_y = 0;
            target_w = desktop_w_.load(std::memory_order_relaxed);
            target_h = desktop_h_.load(std::memory_order_relaxed);
            if ((win.style & recomp::win32::kWsChild) == 0 && win.parent_hwnd == 0) {
                // A native maximized resizable window extends its invisible
                // resize frame beyond the monitor, leaving the visible client
                // edge-to-edge. SFL paints its frame inside GetWindowRect, so
                // place that saved horizontal inset outside the screen. Child
                // documents keep filling exactly their parent's client area.
                const int32_t max_frame_px = maximized_frame_overhang_limit_locked(target_w, target_h);
                const int32_t frame_x = std::clamp<int32_t>(win.client_rect.left, 0, max_frame_px);
                if (frame_x > 0) {
                    target_x = -frame_x;
                    target_w += frame_x * 2;
                }
            } else if ((win.style & recomp::win32::kWsChild) != 0 && win.parent_hwnd != 0) {
                auto pit = windows_.find(win.parent_hwnd);
                if (pit != windows_.end() && pit->second) {
                    const auto& pc = pit->second->client_rect;
                    target_w = std::max<int32_t>(0, pc.right - pc.left);
                    target_h = std::max<int32_t>(0, pc.bottom - pc.top);
                }
            }
            relocate = target_x != win.x || target_y != win.y ||
                       target_w != win.w || target_h != win.h;
        } else if (want_min && !win.minimized) {
            if (!win.maximized) {
                win.restore_x = win.x;
                win.restore_y = win.y;
                win.restore_w = win.w;
                win.restore_h = win.h;
            }
            win.minimized = true;
            win.maximized = false;
            win.style |= recomp::win32::kWsMinimize;
            win.style &= ~recomp::win32::kWsMaximize;
            target_x = win.restore_x;
            target_y = win.restore_y;
            target_w = std::min<int32_t>(win.restore_w, 160);
            target_h = std::min<int32_t>(win.restore_h, 24);
            relocate = target_x != win.x || target_y != win.y ||
                       target_w != win.w || target_h != win.h;
        } else if (want_restore && (win.maximized || win.minimized)) {
            win.maximized = false;
            win.minimized = false;
            win.style &= ~(recomp::win32::kWsMaximize | recomp::win32::kWsMinimize) /*WS_MAXIMIZE|WS_MINIMIZE*/;
            target_x = win.restore_x;
            target_y = win.restore_y;
            target_w = win.restore_w;
            target_h = win.restore_h;
            relocate = target_x != win.x || target_y != win.y ||
                       target_w != win.w || target_h != win.h;
        }
        if (now_visible) {
            const bool has_area = it->second->w > 0 && it->second->h > 0;
            it->second->needs_paint = has_area;
            it->second->dirty_rect = WinRect{0, 0, it->second->w, it->second->h};
            if (it->second->parent_hwnd == 0) {
                z_order_.erase(std::remove(z_order_.begin(), z_order_.end(), hwnd), z_order_.end());
                z_order_.push_back(hwnd);
            }
            std::vector<uint64_t> dirty_descendants;
            collect_visible_descendants_locked(hwnd, /*mark_dirty=*/true, dirty_descendants);
        }
    }
    if (was_visible != now_visible) {
        send_message(hwnd, kWmShowWindow, now_visible ? 1ULL : 0ULL, 0LL);
    }
    if (relocate) {
        move_window(hwnd, target_x, target_y, target_w, target_h, true);
    }
    if (now_visible && is_window_visible(hwnd)) {
        WinRect outer{};
        if (get_window_rect_local(hwnd, &outer) && outer.right > outer.left && outer.bottom > outer.top) {
            std::vector<uint64_t> visible_descendants;
            if (!was_visible) {
                std::lock_guard<std::mutex> lk(mu_);
                collect_visible_descendants_locked(hwnd, /*mark_dirty=*/true, visible_descendants);
            }
            begin_present_batch();
            request_nonclient_paint(hwnd, true);
            for (uint64_t ch : visible_descendants) {
                request_nonclient_paint(ch, false);
            }
            notify_compositor_unlocked();
            end_present_batch();
        }
    }
    return was_visible;
}

bool WindowManager::enable_window(uint64_t hwnd, bool enable) {
    bool previously_enabled = false;
    bool changed = false;
    uint64_t cancelled_capture = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        previously_enabled = it->second->enabled;
        changed = previously_enabled != enable;
        it->second->enabled = enable;
        if (enable) it->second->style &= ~recomp::win32::kWsDisabled; // WS_DISABLED
        else it->second->style |= recomp::win32::kWsDisabled;
        if (changed) {
            it->second->needs_paint = true;
            it->second->dirty_rect = WinRect{0, 0, it->second->w, it->second->h};
            if (!enable) {
                const uint64_t captured = capture_hwnd_.load(std::memory_order_acquire);
                uint64_t current = captured;
                for (unsigned depth = 0; captured != 0 && current != 0 && depth < 32u; ++depth) {
                    if (current == hwnd) {
                        uint64_t expected = captured;
                        if (capture_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel))
                            cancelled_capture = captured;
                        break;
                    }
                    auto cit = windows_.find(current);
                    if (cit == windows_.end() || !cit->second ||
                        (cit->second->style & recomp::win32::kWsChild) == 0) break;
                    current = cit->second->parent_hwnd;
                }
            }
        }
    }
    if (changed) {
        // EnableWindow reports whether the window was previously *disabled*.
        // Disabling a parent notifies only that HWND; child input is suppressed
        // implicitly by the WS_CHILD ancestry check in hit testing.
        send_message(hwnd, kWmEnable, enable ? 1ULL : 0ULL, 0LL);
        if (cancelled_capture != 0) send_message(cancelled_capture, kWmCaptureChanged, 0ULL, 0LL);
        notify_compositor_unlocked();
    }
    return !previously_enabled;
}

bool WindowManager::is_window_enabled(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t current = hwnd;
    for (unsigned depth = 0; current != 0 && depth < 32u; ++depth) {
        auto it = windows_.find(current);
        if (it == windows_.end() || !it->second || it->second->destroyed || !it->second->enabled) return false;
        if ((it->second->style & recomp::win32::kWsChild) == 0) return true;
        current = it->second->parent_hwnd;
    }
    return current == 0;
}

bool WindowManager::invalidate_rect(uint64_t hwnd, const WinRect* rect) {
    uint32_t owner_tid = 0;
    bool visible = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        auto& w = *it->second;
        if (w.w <= 0 || w.h <= 0) return true;
        const WinRect add = rect ? *rect : WinRect{0, 0, w.w, w.h};
        const bool has_dirty = (w.dirty_rect.right > w.dirty_rect.left &&
                                w.dirty_rect.bottom > w.dirty_rect.top);
        if (!has_dirty) {
            w.dirty_rect = add;
        } else {
            w.dirty_rect.left = std::min(w.dirty_rect.left, add.left);
            w.dirty_rect.top = std::min(w.dirty_rect.top, add.top);
            w.dirty_rect.right = std::max(w.dirty_rect.right, add.right);
            w.dirty_rect.bottom = std::max(w.dirty_rect.bottom, add.bottom);
        }
        w.needs_paint = true;
        // SFL draws custom scrollbars/hit regions whose shape depends on the
        // active page. A full-window invalidation or any rect touching the
        // non-client margin can change WM_NCHITTEST even when the window size
        // is unchanged. Skip dirtying pure all-HTCLIENT controls that have no
        // non-client margin at all (WM_NCCALCSIZE still dirties on margin changes).
        const bool has_nc_margin =
            w.client_rect.left > 0 || w.client_rect.top > 0 ||
            w.client_rect.right < w.w || w.client_rect.bottom < w.h;
        if (has_nc_margin) {
            const bool touches_nc_margin = !rect ||
                add.left < w.client_rect.left || add.top < w.client_rect.top ||
                add.right > w.client_rect.right || add.bottom > w.client_rect.bottom;
            if (touches_nc_margin) w.nc_hit_dirty = true;
        }
        visible = is_window_visible_locked(hwnd);
        owner_tid = w.owner_tid;
    }
    if (visible) {
        if (owner_tid != 0) {
            get_or_create_queue(owner_tid)->wake();
        }
        notify_compositor_unlocked();
    }
    return true;
}

bool WindowManager::validate_rect(uint64_t hwnd, const WinRect* /*rect*/) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    it->second->needs_paint = false;
    it->second->dirty_rect = WinRect{0, 0, 0, 0};
    return true;
}

bool WindowManager::get_paint_rect(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    const auto& w = *it->second;
    const int32_t cw = std::max<int32_t>(0, w.client_rect.right - w.client_rect.left);
    const int32_t ch = std::max<int32_t>(0, w.client_rect.bottom - w.client_rect.top);
    if (w.dirty_rect.right > w.dirty_rect.left && w.dirty_rect.bottom > w.dirty_rect.top) {
        const int32_t l = std::clamp(w.dirty_rect.left, 0, cw);
        const int32_t t = std::clamp(w.dirty_rect.top, 0, ch);
        const int32_t r = std::clamp(w.dirty_rect.right, 0, cw);
        const int32_t b = std::clamp(w.dirty_rect.bottom, 0, ch);
        if (r > l && b > t) {
            *out_rect = WinRect{l, t, r, b};
            return true;
        }
    }
    *out_rect = WinRect{0, 0, cw, ch};
    return true;
}

bool WindowManager::get_client_rect(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    out_rect->left = 0;
    out_rect->top = 0;
    out_rect->right = std::max<int32_t>(0, it->second->client_rect.right - it->second->client_rect.left);
    out_rect->bottom = std::max<int32_t>(0, it->second->client_rect.bottom - it->second->client_rect.top);
    return true;
}

bool WindowManager::get_client_bounds(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    *out_rect = it->second->client_rect;
    return true;
}

bool WindowManager::get_window_surface_info(uint64_t hwnd, int32_t* out_w, int32_t* out_h,
                                            int32_t* out_client_left, int32_t* out_client_top,
                                            uint64_t* out_generation) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    const auto& w = *it->second;
    if (out_w) *out_w = w.w;
    if (out_h) *out_h = w.h;
    if (out_client_left) *out_client_left = w.client_rect.left;
    if (out_client_top) *out_client_top = w.client_rect.top;
    if (out_generation) *out_generation = w.geometry_generation;
    return true;
}

bool WindowManager::get_window_rect(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    const auto& w = *it->second;
    int32_t ox = w.x;
    int32_t oy = w.y;
    uint64_t cur = ((w.style & recomp::win32::kWsChild) != 0) ? w.parent_hwnd : 0ULL;
    for (int depth = 0; cur != 0 && depth < 32; ++depth) {
        auto pit = windows_.find(cur);
        if (pit == windows_.end() || !pit->second) break;
        ox += pit->second->x + pit->second->client_rect.left;
        oy += pit->second->y + pit->second->client_rect.top;
        cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
    }
    out_rect->left = ox;
    out_rect->top = oy;
    out_rect->right = ox + w.w;
    out_rect->bottom = oy + w.h;
    return true;
}

bool WindowManager::get_window_rect_local(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    const auto& w = *it->second;
    out_rect->left = w.x;
    out_rect->top = w.y;
    out_rect->right = w.x + w.w;
    out_rect->bottom = w.y + w.h;
    return true;
}

bool WindowManager::get_window_placement(uint64_t hwnd, uint32_t* show_cmd, WinRect* normal_rect) const {
    if (!show_cmd || !normal_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    const auto& w = *it->second;
    *show_cmd = static_cast<uint32_t>(
        w.maximized ? kSwShowMaximized : (w.minimized ? kSwShowMinimized : kSwShowNormal));
    // rcNormalPosition is in screen coordinates. Stored placement is in the
    // parent's client space for child windows, so add the client origins of
    // the ancestor chain (the same coordinate transform as GetWindowRect).
    int32_t ox = w.restore_x;
    int32_t oy = w.restore_y;
    uint64_t cur = ((w.style & recomp::win32::kWsChild) != 0) ? w.parent_hwnd : 0ULL;
    for (int depth = 0; cur != 0 && depth < 32; ++depth) {
        auto pit = windows_.find(cur);
        if (pit == windows_.end() || !pit->second) break;
        ox += pit->second->x + pit->second->client_rect.left;
        oy += pit->second->y + pit->second->client_rect.top;
        cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
    }
    normal_rect->left = ox;
    normal_rect->top = oy;
    normal_rect->right = ox + w.restore_w;
    normal_rect->bottom = oy + w.restore_h;
    return true;
}

void WindowManager::refresh_nonclient_metrics(uint64_t hwnd, bool mark_dirty) {
    WinRect outer{};
    WinRect old_client{};
    if (!get_window_rect(hwnd, &outer) || !get_client_bounds(hwnd, &old_client)) return;
    // Win64 NCCALCSIZE_PARAMS: RECT rgrc[3] followed by PWINDOWPOS lppos.
    // SAI's SFL handler reads and rewrites rgrc[0] in place, so the structure
    // must live in Guest-accessible memory.
    struct NcCalcSizeParams64 {
        WinRect rgrc[3];
        uint64_t lppos;
    };
    static_assert(sizeof(NcCalcSizeParams64) == 56);
    auto* params = static_cast<NcCalcSizeParams64*>(
        recomp::mem::hle_calloc(1, sizeof(NcCalcSizeParams64)));
    if (!params) return;
    params->rgrc[0] = outer;
    params->rgrc[1] = outer;
    params->rgrc[2] = WinRect{outer.left + old_client.left, outer.top + old_client.top,
                              outer.left + old_client.right, outer.top + old_client.bottom};
    params->lppos = 0;
    send_message(hwnd, kWmNcCalcSize, 1ULL, static_cast<int64_t>(reinterpret_cast<uintptr_t>(params)));
    const WinRect desired = params->rgrc[0];
    recomp::mem::hle_free(params);
    const int32_t w = outer.right - outer.left;
    const int32_t h = outer.bottom - outer.top;
    if (w <= 0 || h <= 0) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it != windows_.end() && it->second) {
                auto& win = *it->second;
                win.client_rect = WinRect{0, 0, 0, 0};
                win.nc_hit_map.clear();
                win.nc_cols = 0;
                win.nc_rows = 0;
                win.nc_hit_dirty = false;
                win.needs_paint = false;
                win.dirty_rect = WinRect{0, 0, 0, 0};
            }
        }
        GdiManager::instance().forget_window(hwnd);
        return;
    }
    WinRect client{desired.left - outer.left, desired.top - outer.top,
                   desired.right - outer.left, desired.bottom - outer.top};
    // Reject a default/empty result or an invalid inset. The authored SFL
    // handler returns a non-empty sub-rectangle for its skinned windows.
    if (client.right <= client.left || client.bottom <= client.top ||
        client.left < 0 || client.top < 0 || client.right > w || client.bottom > h) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return;
        auto& win = *it->second;
        win.client_rect = client;
        win.nc_hit_dirty = true;
        if (mark_dirty && win.visible && win.w > 0 && win.h > 0) {
            win.needs_paint = true;
            win.dirty_rect = WinRect{0, 0, win.w, win.h};
        }
    }
}

namespace {

bool nc_hit_cache_ready_locked(const WindowObject& w) noexcept {
    if (w.nc_hit_dirty) return false;
    // An empty, zero-dimensional map is the intentional all-HTCLIENT cache.
    if (w.nc_hit_map.empty()) return w.nc_cols == 0 && w.nc_rows == 0;
    return w.nc_cols > 0 && w.nc_rows > 0 &&
           w.nc_hit_map.size() == static_cast<size_t>(w.nc_cols) * static_cast<size_t>(w.nc_rows);
}

} // namespace

void WindowManager::invalidate_nonclient_hit_cache(uint64_t hwnd) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it != windows_.end() && it->second) it->second->nc_hit_dirty = true;
}

bool WindowManager::nonclient_hit_cache_ready(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    return nc_hit_cache_ready_locked(*it->second);
}

void WindowManager::rebuild_nonclient_hit_cache(uint64_t hwnd) {
    // Compute effective visibility, screen origin, size, and client rect in a
    // single O(depth) parent-chain walk under mu_, avoiding a full Z-order
    // snapshot allocation across all windows.
    int32_t screen_x = 0;
    int32_t screen_y = 0;
    int32_t win_w = 0;
    int32_t win_h = 0;
    WinRect client{};
    constexpr int32_t cell = 4;
    int32_t cols = 0;
    int32_t rows = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return;
        auto& w = *it->second;
        win_w = w.w;
        win_h = w.h;
        cols = (win_w + cell - 1) / cell;
        rows = (win_h + cell - 1) / cell;
        if (w.destroyed || !w.visible || cols <= 0 || rows <= 0 || cols > 2048 || rows > 2048) {
            w.nc_hit_map.clear();
            w.nc_cols = 0;
            w.nc_rows = 0;
            w.nc_hit_dirty = true;
            return;
        }
        screen_x = w.x;
        screen_y = w.y;
        if ((w.style & recomp::win32::kWsChild) != 0) {
            uint64_t cur = w.parent_hwnd;
            for (int depth = 0; cur != 0 && depth < 32; ++depth) {
                auto pit = windows_.find(cur);
                if (pit == windows_.end() || !pit->second || pit->second->destroyed || !pit->second->visible) {
                    w.nc_hit_map.clear();
                    w.nc_cols = 0;
                    w.nc_rows = 0;
                    w.nc_hit_dirty = true;
                    return;
                }
                screen_x += pit->second->x + pit->second->client_rect.left;
                screen_y += pit->second->y + pit->second->client_rect.top;
                cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
            }
        }
        client = w.client_rect;
        if (client.left == 0 && client.top == 0 && client.right == win_w && client.bottom == win_h) {
            w.nc_hit_map.clear();
            w.nc_cols = 0;
            w.nc_rows = 0;
            w.nc_hit_dirty = false;
            return;
        }
    }

    // Two-level coarse-to-fine sampling on the 4px grid. Coarse tiles share
    // corner samples at stride kCoarseStep (16px); uniform non-client tiles
    // fill without interior WM_NCHITTEST calls, while any tile with disagreeing
    // corners or overlapping client_rect subdivides to exact 4px resolution.
    constexpr uint8_t kUnsampled = 0xFFu;
    constexpr int32_t kCoarseStep = 4;
    std::vector<uint8_t> map(static_cast<size_t>(cols) * static_cast<size_t>(rows), kUnsampled);

    auto cell_x = [&](int32_t col) noexcept -> int32_t {
        return std::min(win_w - 1, col * cell + cell / 2);
    };
    auto cell_y = [&](int32_t row) noexcept -> int32_t {
        return std::min(win_h - 1, row * cell + cell / 2);
    };
    auto sample_cell = [&](int32_t row, int32_t col) -> uint8_t {
        uint8_t& slot = map[static_cast<size_t>(row) * static_cast<size_t>(cols) + static_cast<size_t>(col)];
        if (slot != kUnsampled) return slot;
        const int32_t lx = cell_x(col);
        const int32_t ly = cell_y(row);
        if (lx >= client.left && lx < client.right && ly >= client.top && ly < client.bottom) {
            slot = 1u; // HTCLIENT
            return slot;
        }
        const int32_t sx = screen_x + lx;
        const int32_t sy = screen_y + ly;
        const int64_t lp = static_cast<int64_t>(
            (static_cast<uint32_t>(sy & 0xFFFF) << 16) | static_cast<uint32_t>(sx & 0xFFFF));
        const int64_t code = send_message(hwnd, kWmNcHitTest, 0ULL, lp);
        slot = (code >= 0 && code < 255) ? static_cast<uint8_t>(code) : 1u;
        return slot;
    };

    for (int32_t r0 = 0; r0 < rows; r0 += kCoarseStep) {
        const int32_t r1 = std::min(rows - 1, r0 + kCoarseStep);
        const int32_t ly0 = cell_y(r0);
        const int32_t ly1 = cell_y(r1);
        for (int32_t c0 = 0; c0 < cols; c0 += kCoarseStep) {
            const int32_t c1 = std::min(cols - 1, c0 + kCoarseStep);
            const int32_t lx0 = cell_x(c0);
            const int32_t lx1 = cell_x(c1);

            // Fast-fill tiles strictly inside client_rect with HTCLIENT.
            if (lx0 >= client.left && lx1 < client.right && ly0 >= client.top && ly1 < client.bottom) {
                for (int32_t r = r0; r <= r1; ++r) {
                    std::memset(&map[static_cast<size_t>(r) * static_cast<size_t>(cols) + static_cast<size_t>(c0)],
                                1u, static_cast<size_t>(c1 - c0 + 1));
                }
                continue;
            }

            // Tiles strictly outside client_rect can use 4-corner agreement,
            // falling back to 1D row endpoint agreement before full 4px fill.
            const bool disjoint_from_client =
                (lx1 < client.left || lx0 >= client.right || ly1 < client.top || ly0 >= client.bottom);
            if (disjoint_from_client && (r1 > r0 || c1 > c0)) {
                const uint8_t v00 = sample_cell(r0, c0);
                const uint8_t v01 = sample_cell(r0, c1);
                const uint8_t v10 = sample_cell(r1, c0);
                const uint8_t v11 = sample_cell(r1, c1);
                if (v00 == v01 && v00 == v10 && v00 == v11) {
                    for (int32_t r = r0; r <= r1; ++r) {
                        std::memset(&map[static_cast<size_t>(r) * static_cast<size_t>(cols) + static_cast<size_t>(c0)],
                                    v00, static_cast<size_t>(c1 - c0 + 1));
                    }
                    continue;
                }
                // 1D row fallback: catches horizontal bands (e.g. 4px top resize
                // edge above HTCAPTION) at 1/4 the cost of full 2D subdivision.
                for (int32_t r = r0; r <= r1; ++r) {
                    const uint8_t vl = sample_cell(r, c0);
                    const uint8_t vr = sample_cell(r, c1);
                    if (vl == vr && c1 > c0 + 1) {
                        std::memset(&map[static_cast<size_t>(r) * static_cast<size_t>(cols) + static_cast<size_t>(c0)],
                                    vl, static_cast<size_t>(c1 - c0 + 1));
                    } else {
                        for (int32_t c = c0 + 1; c < c1; ++c) {
                            sample_cell(r, c);
                        }
                    }
                }
                continue;
            }

            // Straddling tiles: fill client interior with HTCLIENT and apply
            // 1D row agreement on rows that lie completely outside client_rect.
            for (int32_t r = r0; r <= r1; ++r) {
                const int32_t ly = cell_y(r);
                const bool row_outside_y = (ly < client.top || ly >= client.bottom);
                if (row_outside_y && c1 > c0 + 1) {
                    const uint8_t vl = sample_cell(r, c0);
                    const uint8_t vr = sample_cell(r, c1);
                    if (vl == vr) {
                        std::memset(&map[static_cast<size_t>(r) * static_cast<size_t>(cols) + static_cast<size_t>(c0)],
                                    vl, static_cast<size_t>(c1 - c0 + 1));
                        continue;
                    }
                }
                for (int32_t c = c0; c <= c1; ++c) {
                    sample_cell(r, c);
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->w != win_w || it->second->h != win_h) return;
        it->second->nc_hit_map = std::move(map);
        it->second->nc_cell = cell;
        it->second->nc_cols = cols;
        it->second->nc_rows = rows;
        it->second->nc_hit_dirty = false;
    }
}

int WindowManager::nonclient_hit_test_cached(uint64_t hwnd, int32_t screen_x, int32_t screen_y) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 1;
    const auto& w = *it->second;
    if (w.nc_hit_map.empty() || w.nc_cols <= 0 || w.nc_rows <= 0) return 1;
    int32_t ox = w.x;
    int32_t oy = w.y;
    int32_t sx = screen_x, sy = screen_y;
    if ((w.style & recomp::win32::kWsChild) != 0) {
        // Convert the point to this window's outer-local frame by using its
        // screen origin from the same coordinate walk as snapshots.
        uint64_t cur = w.parent_hwnd;
        for (int depth = 0; cur != 0 && depth < 32; ++depth) {
            auto pit = windows_.find(cur);
            if (pit == windows_.end() || !pit->second) break;
            ox += pit->second->x + pit->second->client_rect.left;
            oy += pit->second->y + pit->second->client_rect.top;
            cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
        }
    }
    const int32_t lx = sx - ox;
    const int32_t ly = sy - oy;
    if (lx < 0 || ly < 0 || lx >= w.w || ly >= w.h) return 1;
    const int32_t col = lx / w.nc_cell;
    const int32_t row = ly / w.nc_cell;
    if (col < 0 || row < 0 || col >= w.nc_cols || row >= w.nc_rows) return 1;
    return w.nc_hit_map[static_cast<size_t>(row) * w.nc_cols + col];
}

void WindowManager::request_nonclient_paint(uint64_t hwnd, bool activate) {
    bool dirty = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return;
        if (it->second->w <= 0 || it->second->h <= 0) {
            it->second->nc_hit_map.clear();
            it->second->nc_cols = 0;
            it->second->nc_rows = 0;
            it->second->nc_hit_dirty = false;
            return;
        }
        if (!is_window_visible_locked(hwnd)) return;
        dirty = !nc_hit_cache_ready_locked(*it->second);
    }
    if (dirty) rebuild_nonclient_hit_cache(hwnd);
    if (activate) send_message(hwnd, kWmNcActivate, 1ULL, 0LL);
    send_message(hwnd, kWmNcPaint, 1ULL, 0LL);
}

bool WindowManager::move_window(uint64_t hwnd, int32_t x, int32_t y, int32_t w, int32_t h, bool repaint) {
    uint64_t proc = 0;
    bool size_changed = false;
    bool pos_changed = false;
    uint64_t size_state = 0;
    int32_t nx = 0, ny = 0;
    const int32_t requested_w = std::max<int32_t>(0, w);
    const int32_t requested_h = std::max<int32_t>(0, h);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        auto& win = *it->second;
        int32_t cl_w = requested_w;
        int32_t cl_h = requested_h;
        if (win.maximized && (win.style & recomp::win32::kWsChild) == 0 && win.parent_hwnd == 0) {
            const int32_t desk_w = desktop_w_.load(std::memory_order_relaxed);
            const int32_t desk_h = desktop_h_.load(std::memory_order_relaxed);
            if (desk_w > 0 && desk_h > 0) {
                const int32_t max_frame_px = maximized_frame_overhang_limit_locked(desk_w, desk_h);
                const int32_t frame_x = std::clamp<int32_t>(win.client_rect.left, 0, max_frame_px);
                cl_w = desk_w + frame_x * 2;
                cl_h = desk_h;
                x = -frame_x;
                y = 0;
            }
        }
        pos_changed = (win.x != x || win.y != y);
        size_changed = (win.w != cl_w || win.h != cl_h);
        if (size_changed) ++win.geometry_generation;
        win.x = x;
        win.y = y;
        win.w = cl_w;
        win.h = cl_h;
        if (!win.maximized && !win.minimized) {
            win.restore_x = win.x;
            win.restore_y = win.y;
            win.restore_w = win.w;
            win.restore_h = win.h;
        }
        size_state = win.maximized ? kSizeMaximized :
                     (win.minimized ? kSizeMinimized : kSizeRestored);
        nx = win.x;
        ny = win.y;
        proc = win.wndproc_rip;
        if (repaint && win.visible && win.w > 0 && win.h > 0) {
            win.needs_paint = true;
            win.dirty_rect = WinRect{0, 0, win.w, win.h};
        }
    }
    if (size_changed) {
        refresh_nonclient_metrics(hwnd, repaint);
        bool snap_fullscreen_origin = false;
        int32_t snap_w = 0;
        int32_t snap_h = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it != windows_.end() && it->second) {
                auto& win = *it->second;
                if (win.maximized && (win.style & recomp::win32::kWsChild) == 0 && win.parent_hwnd == 0 &&
                    win.client_rect.left == 0 && win.x < 0) {
                    const int32_t desk_w = desktop_w_.load(std::memory_order_relaxed);
                    const int32_t desk_h = desktop_h_.load(std::memory_order_relaxed);
                    if (desk_w > 0 && desk_h > 0) {
                        win.x = 0;
                        win.y = 0;
                        win.w = desk_w;
                        win.h = desk_h;
                        ++win.geometry_generation;
                        nx = 0;
                        ny = 0;
                        snap_w = desk_w;
                        snap_h = desk_h;
                        snap_fullscreen_origin = true;
                    }
                }
            }
        }
        if (snap_fullscreen_origin && snap_w > 0 && snap_h > 0) {
            refresh_nonclient_metrics(hwnd, repaint);
        }
    }
    if (pos_changed && proc != 0) {
        // WM_MOVE carries the upper-left corner of the CLIENT area, not the
        // outer window frame. For child windows both values stay relative to
        // the parent client origin, matching MoveWindow's coordinate space.
        WinRect client{};
        get_client_bounds(hwnd, &client);
        const int32_t move_x = nx + client.left;
        const int32_t move_y = ny + client.top;
        const int64_t lp = static_cast<int64_t>((static_cast<uint32_t>(move_y & 0xFFFF) << 16) |
                                                static_cast<uint32_t>(move_x & 0xFFFF));
        call_window_proc_w(proc, hwnd, kWmMove, 0ULL, lp);
    }
    if (size_changed && proc != 0) {
        // WM_SIZE reports the CLIENT area size, not the outer frame size.
        // SFL dialogs lay out their bottom button row directly from lParam.
        WinRect client{};
        get_client_bounds(hwnd, &client);
        const int32_t client_w = std::max<int32_t>(0, client.right - client.left);
        const int32_t client_h = std::max<int32_t>(0, client.bottom - client.top);
        const int64_t lp = static_cast<int64_t>((static_cast<uint32_t>(client_h & 0xFFFF) << 16) |
                                                static_cast<uint32_t>(client_w & 0xFFFF));
        call_window_proc_w(proc, hwnd, kWmSize, size_state, lp);
    }
    if (repaint && size_changed) request_nonclient_paint(hwnd, false);
    if (repaint && !size_changed) notify_compositor_unlocked();
    return true;
}

namespace {
struct WindowPos64 {
    uint64_t hwnd;
    uint64_t hwnd_insert_after;
    int32_t x, y, cx, cy;
    uint32_t flags;
    uint32_t reserved;
};
static_assert(sizeof(WindowPos64) == 40);
} // namespace

bool WindowManager::set_window_pos(uint64_t hwnd, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags,
                                   bool notify_compositor) {
    constexpr uint32_t kSwpNoSize = 0x0001u;
    constexpr uint32_t kSwpNoMove = 0x0002u;
    constexpr uint32_t kSwpNoZOrder = 0x0004u;
    constexpr uint32_t kSwpNoRedraw = 0x0008u;
    constexpr uint32_t kSwpFrameChanged = 0x0020u;
    constexpr uint32_t kSwpShowWindow = 0x0040u;
    constexpr uint32_t kSwpHideWindow = 0x0080u;
    constexpr uint32_t kSwpNoSendChanging = 0x0400u;
    uint64_t pre_proc = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        pre_proc = it->second->wndproc_rip;
    }
    bool changing_modified = false;
    if (pre_proc != 0 && (flags & kSwpNoSendChanging) == 0) {
        // Real Win32 sends WM_WINDOWPOSCHANGING before applying SetWindowPos.
        // SFL uses this hook on maximized top-level windows to switch between
        // normal border-overhang bounds and exact monitor bounds in fullscreen.
        auto* changing = static_cast<WindowPos64*>(recomp::mem::hle_calloc(1, sizeof(WindowPos64)));
        if (changing) {
            changing->hwnd = hwnd;
            changing->x = x;
            changing->y = y;
            changing->cx = cx;
            changing->cy = cy;
            changing->flags = flags;
            send_message(hwnd, kWmWindowPosChanging, 0ULL,
                         static_cast<int64_t>(reinterpret_cast<uintptr_t>(changing)));
            if (changing->x != x || changing->y != y || changing->cx != cx ||
                changing->cy != cy || changing->flags != flags) {
                changing_modified = true;
            }
            x = changing->x;
            y = changing->y;
            cx = changing->cx;
            cy = changing->cy;
            flags = changing->flags;
            recomp::mem::hle_free(changing);
        }
    }
    uint64_t proc = 0;
    bool size_changed = false;
    bool pos_changed = false;
    bool vis_changed = false;
    bool became_vis = false;
    int32_t nx = 0, ny = 0;
    WinRect old_client{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        auto& win = *it->second;
        old_client = win.client_rect;
        const bool was_vis = win.visible;
        const bool is_max_toplevel = win.maximized &&
            (win.style & recomp::win32::kWsChild) == 0 && win.parent_hwnd == 0;
        if (changing_modified && is_max_toplevel) {
            // Keep maximized top-level vertical bounds aligned with show_window/move_window
            // (y = 0, h = desk_h). SFL's WM_WINDOWPOSCHANGING on mode 0 proposes a negative
            // top frame overhang (y = -frame_y, cy = desk_h + frame_y - 1) which shifts the
            // titlebar text and close button into the top viewport edge.
            const int32_t desk_w = desktop_w_.load(std::memory_order_relaxed);
            const int32_t desk_h = desktop_h_.load(std::memory_order_relaxed);
            const int32_t max_overhang = maximized_frame_overhang_limit_locked(
                desk_w, desk_h, win.client_rect.left);
            if (desk_h > 0 && (flags & kSwpNoMove) == 0 && y < 0 && y >= -max_overhang) {
                y = 0;
                if ((flags & kSwpNoSize) == 0 && cy > desk_h) {
                    cy = desk_h;
                }
            }
        }
        if ((flags & kSwpNoMove) == 0) {
            pos_changed = (win.x != x || win.y != y);
            win.x = x;
            win.y = y;
        }
        if ((flags & kSwpNoSize) == 0) {
            int32_t cl_w = std::max<int32_t>(0, cx);
            int32_t cl_h = std::max<int32_t>(0, cy);
            if (!changing_modified && is_max_toplevel) {
                const int32_t desk_w = desktop_w_.load(std::memory_order_relaxed);
                const int32_t desk_h = desktop_h_.load(std::memory_order_relaxed);
                if (desk_w > 0 && desk_h > 0) {
                    const int32_t max_frame_px = maximized_frame_overhang_limit_locked(desk_w, desk_h);
                    const int32_t frame_x = std::clamp<int32_t>(win.client_rect.left, 0, max_frame_px);
                    cl_w = desk_w + frame_x * 2;
                    cl_h = desk_h;
                    if ((flags & kSwpNoMove) == 0) {
                        x = -frame_x;
                        y = 0;
                        pos_changed = (win.x != x || win.y != y);
                        win.x = x;
                        win.y = y;
                    }
                }
            }
            size_changed = (win.w != cl_w || win.h != cl_h);
            if (size_changed) ++win.geometry_generation;
            win.w = cl_w;
            win.h = cl_h;
        }
        if (flags & kSwpShowWindow) {
            win.visible = true;
            win.style |= recomp::win32::kWsVisible;
        }
        if (flags & kSwpHideWindow) {
            win.visible = false;
            win.style &= ~recomp::win32::kWsVisible;
        }
        vis_changed = (win.visible != was_vis);
        became_vis = (!was_vis && win.visible);
        if (!win.maximized && !win.minimized) {
            win.restore_x = win.x;
            win.restore_y = win.y;
            win.restore_w = win.w;
            win.restore_h = win.h;
        }
        nx = win.x;
        ny = win.y;
        proc = win.wndproc_rip;
        if ((flags & kSwpNoRedraw) == 0 && win.visible && win.w > 0 && win.h > 0 &&
            (size_changed || (flags & kSwpShowWindow))) {
            win.needs_paint = true;
            win.dirty_rect = WinRect{0, 0, win.w, win.h};
        }
        if ((flags & kSwpNoRedraw) == 0 && became_vis) {
            std::vector<uint64_t> dirty_descendants;
            collect_visible_descendants_locked(hwnd, /*mark_dirty=*/true, dirty_descendants);
        }
    }
    const bool suppress_redraw = (flags & kSwpNoRedraw) != 0;
    const bool refresh_frame = size_changed || ((flags & kSwpFrameChanged) != 0);
    bool client_size_changed = false;
    bool client_pos_changed = false;
    if (refresh_frame) {
        refresh_nonclient_metrics(hwnd, !suppress_redraw);
        WinRect new_client{};
        if (get_client_bounds(hwnd, &new_client)) {
            const int32_t old_cw = std::max<int32_t>(0, old_client.right - old_client.left);
            const int32_t old_ch = std::max<int32_t>(0, old_client.bottom - old_client.top);
            const int32_t new_cw = std::max<int32_t>(0, new_client.right - new_client.left);
            const int32_t new_ch = std::max<int32_t>(0, new_client.bottom - new_client.top);
            client_size_changed = (old_cw != new_cw || old_ch != new_ch);
            client_pos_changed = (old_client.left != new_client.left || old_client.top != new_client.top);
        }
    }
    const bool send_pos_changed = pos_changed || size_changed || vis_changed ||
                                  client_pos_changed || client_size_changed ||
                                  ((flags & kSwpFrameChanged) != 0) || ((flags & kSwpNoZOrder) == 0) ||
                                  ((flags & 0x17u) == 0x17u);
    if (proc != 0 && send_pos_changed) {
        // Win32 delivers WM_WINDOWPOSCHANGED; DefWindowProcW derives WM_MOVE
        // and WM_SIZE from WINDOWPOS.flags when the WndProc forwards it.
        // Clearing SWP_NOSIZE/SWP_NOMOVE when WM_NCCALCSIZE changed the client
        // rect ensures fullscreen toggles (e.g. hiding title/menu bar with an
        // unchanged outer monitor rect) still notify the window via WM_SIZE.
        auto* pos = static_cast<WindowPos64*>(recomp::mem::hle_calloc(1, sizeof(WindowPos64)));
        if (pos) {
            pos->hwnd = hwnd;
            pos->x = nx;
            pos->y = ny;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = windows_.find(hwnd);
                if (it != windows_.end() && it->second) {
                    pos->cx = it->second->w;
                    pos->cy = it->second->h;
                }
            }
            uint32_t out_flags = flags;
            if (pos_changed || client_pos_changed) out_flags &= ~kSwpNoMove;
            else out_flags |= kSwpNoMove;
            if (size_changed || client_size_changed) out_flags &= ~kSwpNoSize;
            else out_flags |= kSwpNoSize;
            pos->flags = out_flags;
            send_message(hwnd, kWmWindowPosChanged, 0ULL,
                         static_cast<int64_t>(reinterpret_cast<uintptr_t>(pos)));
            recomp::mem::hle_free(pos);
        }
    }
    const bool effective_vis = is_window_visible(hwnd);
    const bool do_nc = !suppress_redraw && effective_vis &&
                       (refresh_frame || pos_changed || (flags & kSwpShowWindow) != 0);
    const bool do_notify = !suppress_redraw && notify_compositor && !size_changed &&
                           (effective_vis || vis_changed);
    if (do_nc || do_notify) {
        std::vector<uint64_t> visible_descendants;
        if (do_nc && became_vis) {
            std::lock_guard<std::mutex> lk(mu_);
            collect_visible_descendants_locked(hwnd, /*mark_dirty=*/true, visible_descendants);
        }
        begin_present_batch();
        if (do_nc) {
            request_nonclient_paint(hwnd, false);
            for (uint64_t ch : visible_descendants) {
                request_nonclient_paint(ch, false);
            }
        }
        if (do_notify) {
            notify_compositor_unlocked();
        }
        end_present_batch();
    }
    return true;
}

bool WindowManager::apply_deferred_window_pos(const std::vector<DeferredWindowPosItem>& batch) {
    if (batch.empty()) return true;
    constexpr uint32_t kSwpNoSize = 0x0001u;
    constexpr uint32_t kSwpNoMove = 0x0002u;
    constexpr uint32_t kSwpNoZOrder = 0x0004u;
    constexpr uint32_t kSwpNoRedraw = 0x0008u;
    constexpr uint32_t kSwpFrameChanged = 0x0020u;
    constexpr uint32_t kSwpShowWindow = 0x0040u;
    constexpr uint32_t kSwpHideWindow = 0x0080u;
    struct AppliedEntry {
        uint64_t hwnd = 0;
        uint64_t proc = 0;
        int32_t x = 0, y = 0, cx = 0, cy = 0;
        uint32_t out_flags = 0;
        uint32_t orig_flags = 0;
        bool pos_changed = false;
        bool size_changed = false;
        bool vis_changed = false;
        bool became_vis = false;
        bool now_vis = false;
        bool suppress_redraw = false;
        bool refresh_frame = false;
        bool send_pos_changed = false;
    };
    std::vector<AppliedEntry> applied;
    applied.reserve(batch.size());
    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const int32_t desk_w = desktop_w_.load(std::memory_order_relaxed);
        const int32_t desk_h = desktop_h_.load(std::memory_order_relaxed);
        for (const auto& item : batch) {
            auto it = windows_.find(item.hwnd);
            if (it == windows_.end() || !it->second) continue;
            auto& win = *it->second;
            AppliedEntry ae{};
            ae.hwnd = item.hwnd;
            ae.orig_flags = item.flags;
            const bool was_vis = win.visible;
            int32_t x = item.x;
            int32_t y = item.y;
            if ((item.flags & kSwpNoMove) == 0) {
                ae.pos_changed = (win.x != x || win.y != y);
                win.x = x;
                win.y = y;
            }
            if ((item.flags & kSwpNoSize) == 0) {
                int32_t cl_w = std::max<int32_t>(0, item.cx);
                int32_t cl_h = std::max<int32_t>(0, item.cy);
                if (win.maximized && (win.style & recomp::win32::kWsChild) == 0 && win.parent_hwnd == 0) {
                    if (desk_w > 0 && desk_h > 0) {
                        const int32_t max_frame_px = maximized_frame_overhang_limit_locked(desk_w, desk_h);
                        const int32_t frame_x = std::clamp<int32_t>(win.client_rect.left, 0, max_frame_px);
                        cl_w = desk_w + frame_x * 2;
                        cl_h = desk_h;
                        if ((item.flags & kSwpNoMove) == 0) {
                            x = -frame_x;
                            y = 0;
                            ae.pos_changed = (win.x != x || win.y != y);
                            win.x = x;
                            win.y = y;
                        }
                    }
                }
                ae.size_changed = (win.w != cl_w || win.h != cl_h);
                if (ae.size_changed) ++win.geometry_generation;
                win.w = cl_w;
                win.h = cl_h;
            }
            if (item.flags & kSwpShowWindow) {
                win.visible = true;
                win.style |= recomp::win32::kWsVisible;
            }
            if (item.flags & kSwpHideWindow) {
                win.visible = false;
                win.style &= ~recomp::win32::kWsVisible;
            }
            ae.vis_changed = (win.visible != was_vis);
            ae.became_vis = (!was_vis && win.visible);
            if (!win.maximized && !win.minimized) {
                win.restore_x = win.x;
                win.restore_y = win.y;
                win.restore_w = win.w;
                win.restore_h = win.h;
            }
            ae.x = win.x;
            ae.y = win.y;
            ae.cx = win.w;
            ae.cy = win.h;
            ae.now_vis = win.visible;
            ae.suppress_redraw = (item.flags & kSwpNoRedraw) != 0;
            ae.proc = win.wndproc_rip;
            if (!ae.suppress_redraw && win.visible && win.w > 0 && win.h > 0 &&
                (ae.size_changed || (item.flags & kSwpShowWindow))) {
                win.needs_paint = true;
                win.dirty_rect = WinRect{0, 0, win.w, win.h};
            }
            if (!ae.suppress_redraw && ae.became_vis) {
                std::vector<uint64_t> dirty_descendants;
                collect_visible_descendants_locked(ae.hwnd, /*mark_dirty=*/true, dirty_descendants);
            }
            ae.refresh_frame = ae.size_changed || ((item.flags & kSwpFrameChanged) != 0);
            ae.send_pos_changed = ae.pos_changed || ae.size_changed || ae.vis_changed ||
                                  ((item.flags & kSwpFrameChanged) != 0) || ((item.flags & kSwpNoZOrder) == 0) ||
                                  ((item.flags & 0x17u) == 0x17u);
            ae.out_flags = item.flags;
            if (!ae.pos_changed) ae.out_flags |= kSwpNoMove;
            if (!ae.size_changed) ae.out_flags |= kSwpNoSize;
            if (!ae.suppress_redraw && !ae.size_changed && (ae.pos_changed || ae.vis_changed) &&
                (ae.now_vis || ae.vis_changed)) {
                should_notify = true;
            }
            applied.push_back(ae);
        }
    }
    for (const auto& ae : applied) {
        if (ae.refresh_frame) refresh_nonclient_metrics(ae.hwnd, !ae.suppress_redraw);
    }
    for (const auto& ae : applied) {
        if (ae.proc != 0 && ae.send_pos_changed) {
            auto* pos = static_cast<WindowPos64*>(recomp::mem::hle_calloc(1, sizeof(WindowPos64)));
            if (pos) {
                pos->hwnd = ae.hwnd;
                pos->x = ae.x;
                pos->y = ae.y;
                pos->cx = ae.cx;
                pos->cy = ae.cy;
                pos->flags = ae.out_flags;
                send_message(ae.hwnd, kWmWindowPosChanged, 0ULL,
                             static_cast<int64_t>(reinterpret_cast<uintptr_t>(pos)));
                recomp::mem::hle_free(pos);
            }
        }
    }
    begin_present_batch();
    for (const auto& ae : applied) {
        if (!ae.suppress_redraw && is_window_visible(ae.hwnd) &&
            (ae.refresh_frame || ae.pos_changed || (ae.orig_flags & kSwpShowWindow) != 0)) {
            std::vector<uint64_t> visible_descendants;
            if (ae.became_vis) {
                std::lock_guard<std::mutex> lk(mu_);
                collect_visible_descendants_locked(ae.hwnd, /*mark_dirty=*/true, visible_descendants);
            }
            request_nonclient_paint(ae.hwnd, false);
            for (uint64_t ch : visible_descendants) {
                request_nonclient_paint(ch, false);
            }
        }
    }
    if (should_notify) notify_compositor_unlocked();
    end_present_batch();
    return true;
}

bool WindowManager::redraw_window(uint64_t hwnd, const WinRect* rect, uint32_t flags) {
    if (hwnd == 0) return true;
    constexpr uint32_t kRdwInvalidate = 0x0001u;
    constexpr uint32_t kRdwValidate = 0x0008u;
    constexpr uint32_t kRdwNoChildren = 0x0040u;
    constexpr uint32_t kRdwAllChildren = 0x0080u;
    constexpr uint32_t kRdwUpdateNow = 0x0100u;
    constexpr uint32_t kRdwEraseNow = 0x0200u;
    constexpr uint32_t kRdwFrame = 0x0400u;
    const bool include_children = (flags & kRdwAllChildren) != 0 && (flags & kRdwNoChildren) == 0;
    const bool do_invalidate = (flags & kRdwInvalidate) != 0 ||
        (flags & (kRdwValidate | kRdwUpdateNow | kRdwEraseNow | kRdwFrame)) == 0;
    const bool do_frame = (flags & kRdwFrame) != 0;
    const bool do_update_now = (flags & kRdwUpdateNow) != 0;
    const bool root_visible = is_window_visible(hwnd);
    std::vector<uint64_t> visible_descendants;
    if (root_visible && include_children && (do_invalidate || do_frame)) {
        std::lock_guard<std::mutex> lk(mu_);
        collect_visible_descendants_locked(hwnd, /*mark_dirty=*/false, visible_descendants);
    }
    begin_present_batch();
    if (do_invalidate) {
        invalidate_rect(hwnd, rect);
        for (uint64_t ch : visible_descendants) invalidate_rect(ch, nullptr);
    } else if ((flags & kRdwValidate) != 0) {
        validate_rect(hwnd, rect);
    }
    if (root_visible && (do_frame || do_update_now)) {
        bool painted_any = false;
        if (do_frame) {
            request_nonclient_paint(hwnd, false);
            for (uint64_t ch : visible_descendants) request_nonclient_paint(ch, false);
            painted_any = true;
        }
        if (do_update_now) {
            std::vector<uint64_t> to_paint;
            {
                std::lock_guard<std::mutex> lk(mu_);
                std::function<void(uint64_t, int)> collect_dirty = [&](uint64_t h, int depth) {
                    if (depth > 64) return;
                    auto it = windows_.find(h);
                    if (it == windows_.end() || !it->second || it->second->destroyed || !it->second->visible) return;
                    const auto& w = *it->second;
                    if (w.needs_paint && w.w > 0 && w.h > 0) to_paint.push_back(h);
                    if (include_children) {
                        for (uint64_t ch : w.children) collect_dirty(ch, depth + 1);
                    }
                };
                collect_dirty(hwnd, 0);
            }
            for (uint64_t h : to_paint) {
                send_message(h, kWmPaint, 0ULL, 0LL);
            }
            if (!to_paint.empty()) painted_any = true;
        }
        if (painted_any) notify_compositor_unlocked();
    }
    end_present_batch();
    return true;
}

bool WindowManager::move_window_async(uint64_t hwnd, int32_t x, int32_t y) {
    bool visible = false;
    int32_t move_x = x;
    int32_t move_y = y;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        if (it->second->x == x && it->second->y == y) return true;
        it->second->x = x;
        it->second->y = y;
        if (!it->second->maximized && !it->second->minimized) {
            it->second->restore_x = x;
            it->second->restore_y = y;
        }
        move_x = x + it->second->client_rect.left;
        move_y = y + it->second->client_rect.top;
        if (it->second->visible && it->second->w > 0 && it->second->h > 0) {
            it->second->needs_paint = true;
            it->second->dirty_rect = WinRect{0, 0, it->second->w, it->second->h};
        }
        visible = it->second->visible;
    }
    const int64_t lp = static_cast<int64_t>((static_cast<uint32_t>(move_y & 0xFFFF) << 16) |
                                             static_cast<uint32_t>(move_x & 0xFFFF));
    post_message_hwnd(hwnd, kWmMove, 0ULL, lp);
    if (visible) notify_compositor_unlocked();
    return true;
}

uint64_t WindowManager::get_parent(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    return it->second->parent_hwnd;
}

uint64_t WindowManager::get_ancestor(uint64_t hwnd, uint32_t flags) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    if (flags == 1u /*GA_PARENT*/) {
        return it->second->parent_hwnd;
    }
    if (flags == 2u /*GA_ROOT*/) {
        uint64_t cur = hwnd;
        for (int depth = 0; depth < 64; ++depth) {
            auto cit = windows_.find(cur);
            if (cit == windows_.end() || !cit->second) break;
            if ((cit->second->style & recomp::win32::kWsChild) == 0 || cit->second->parent_hwnd == 0) {
                return cur;
            }
            cur = cit->second->parent_hwnd;
        }
        return cur;
    }
    if (flags == 3u /*GA_ROOTOWNER*/) {
        uint64_t cur = hwnd;
        for (int depth = 0; depth < 64; ++depth) {
            auto cit = windows_.find(cur);
            if (cit == windows_.end() || !cit->second || cit->second->parent_hwnd == 0) break;
            cur = cit->second->parent_hwnd;
        }
        return cur;
    }
    return 0;
}

uint64_t WindowManager::set_parent(uint64_t hwnd, uint64_t new_parent) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    const uint64_t old_parent = it->second->parent_hwnd;
    if (old_parent == new_parent) return old_parent;
    if (old_parent != 0) {
        auto op = windows_.find(old_parent);
        if (op != windows_.end() && op->second) {
            auto& ch = op->second->children;
            ch.erase(std::remove(ch.begin(), ch.end(), hwnd), ch.end());
        }
    }
    it->second->parent_hwnd = new_parent;
    if (new_parent != 0 && (it->second->style & recomp::win32::kWsChild) != 0) {
        auto np = windows_.find(new_parent);
        if (np != windows_.end() && np->second) {
            auto& ch = np->second->children;
            if (std::find(ch.begin(), ch.end(), hwnd) == ch.end()) {
                ch.push_back(hwnd);
            }
        }
    }
    return old_parent;
}

bool WindowManager::is_child(uint64_t parent, uint64_t child) const {
    if (!parent || !child || parent == child) return false;
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t cur = child;
    for (int depth = 0; depth < 64; ++depth) {
        auto it = windows_.find(cur);
        if (it == windows_.end() || !it->second) return false;
        if (it->second->parent_hwnd == parent) return true;
        if (it->second->parent_hwnd == 0) return false;
        cur = it->second->parent_hwnd;
    }
    return false;
}

bool WindowManager::is_window_visible_locked(uint64_t hwnd) const {
    uint64_t cur = hwnd;
    for (int depth = 0; depth < 64; ++depth) {
        auto it = windows_.find(cur);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        if (!it->second->visible) return false;
        if ((it->second->style & recomp::win32::kWsChild) == 0 || it->second->parent_hwnd == 0) {
            return true;
        }
        cur = it->second->parent_hwnd;
    }
    return true;
}

void WindowManager::collect_visible_descendants_locked(uint64_t root, bool mark_dirty,
                                                       std::vector<uint64_t>& out) {
    std::function<void(uint64_t, int)> walk = [&](uint64_t h, int depth) {
        if (depth > 64) return;
        auto wit = windows_.find(h);
        if (wit == windows_.end() || !wit->second || wit->second->destroyed || !wit->second->visible) return;
        for (uint64_t ch : wit->second->children) {
            auto cit = windows_.find(ch);
            if (cit == windows_.end() || !cit->second || cit->second->destroyed || !cit->second->visible) {
                continue;
            }
            if (cit->second->w > 0 && cit->second->h > 0) {
                if (mark_dirty) {
                    cit->second->needs_paint = true;
                    cit->second->dirty_rect = WinRect{0, 0, cit->second->w, cit->second->h};
                }
                out.push_back(ch);
            }
            walk(ch, depth + 1);
        }
    };
    walk(root, 0);
}

int32_t WindowManager::maximized_frame_overhang_limit_locked(int32_t desk_w, int32_t desk_h,
                                                             int32_t observed_frame_x) const noexcept {
    // At 96 DPI (100% scale), 16px gives comfortable headroom over Win32/SFL's
    // 6-8px resize border. Scale linearly with the active DPI/scale factor and
    // also honor larger observed horizontal frame insets (e.g. manual SAI2 UI
    // scaling up to 400-500% on high-DPI tablets), capped safely to a small
    // fraction of desktop dimensions so genuine off-screen moves stay intact.
    const float host_scale = static_cast<float>(get_host_dpi()) / 96.0f;
    const float scale = std::max<float>({1.0f, dpi_scale_.load(std::memory_order_relaxed), host_scale});
    const int32_t dpi_limit = static_cast<int32_t>(std::ceil(16.0f * scale));
    const int32_t min_dim = (desk_w > 0 && desk_h > 0) ? std::min(desk_w, desk_h) : std::max(desk_w, desk_h);
    const int32_t geom_cap = (min_dim > 0) ? std::clamp<int32_t>(min_dim / 8, 16, 128) : 128;
    const int32_t effective = std::max<int32_t>(dpi_limit, std::max<int32_t>(0, observed_frame_x));
    return std::clamp<int32_t>(effective, 16, geom_cap);
}

bool WindowManager::is_window_visible(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    return is_window_visible_locked(hwnd);
}

void WindowManager::set_host_primary_window(uint64_t hwnd) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it != windows_.end() && it->second) it->second->host_primary = true;
}

bool WindowManager::is_host_primary_window(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    return it != windows_.end() && it->second && it->second->host_primary;
}

int64_t WindowManager::get_class_long_ptr_w(uint64_t hwnd, int32_t index) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    auto cit = classes_.find(it->second->class_name);
    if (cit == classes_.end()) return 0;
    switch (index) {
    case kGclStyle: return static_cast<int64_t>(cit->second.style);
    case kGclpWndProc: return static_cast<int64_t>(cit->second.wndproc_rip);
    case kGclpHCursor: return static_cast<int64_t>(cit->second.hcursor ? cit->second.hcursor : 0x36000001ULL);
    case kGclpHBrBackground: return static_cast<int64_t>(cit->second.hbr_background);
    case kGclpHIcon: return 0x36000001LL;
    case kGclpHIconSm: return 0x36000001LL;
    default: return 0;
    }
}

bool WindowManager::set_window_text_w(uint64_t hwnd, const char16_t* text) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    it->second->title = text ? std::u16string(text) : std::u16string();
    return true;
}

std::u16string WindowManager::get_window_text_w(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return u"";
    return it->second->title;
}

std::vector<uint64_t> WindowManager::get_child_windows(uint64_t parent) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(parent);
    if (it == windows_.end() || !it->second) return {};
    return it->second->children;
}

bool WindowManager::has_child_windows(uint64_t parent) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(parent);
    if (it == windows_.end() || !it->second || it->second->destroyed) return false;
    for (uint64_t ch : it->second->children) {
        auto cit = windows_.find(ch);
        if (cit != windows_.end() && cit->second && !cit->second->destroyed) return true;
    }
    return false;
}

std::vector<uint64_t> WindowManager::get_descendant_windows(uint64_t parent) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<uint64_t> out;
    if (parent == 0) {
        for (uint64_t h : z_order_) {
            auto it = windows_.find(h);
            if (it != windows_.end() && it->second && !it->second->destroyed &&
                (it->second->style & recomp::win32::kWsChild) == 0) {
                out.push_back(h);
            }
        }
        return out;
    }
    std::function<void(uint64_t, int)> walk = [&](uint64_t h, int depth) {
        if (depth > 64) return;
        auto it = windows_.find(h);
        if (it == windows_.end() || !it->second || it->second->destroyed) return;
        for (uint64_t ch : it->second->children) {
            auto cit = windows_.find(ch);
            if (cit == windows_.end() || !cit->second || cit->second->destroyed) continue;
            out.push_back(ch);
            walk(ch, depth + 1);
        }
    };
    walk(parent, 0);
    return out;
}

std::vector<uint64_t> WindowManager::get_thread_windows(uint32_t tid) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<uint64_t> out;
    for (uint64_t h : z_order_) {
        auto it = windows_.find(h);
        if (it != windows_.end() && it->second && !it->second->destroyed &&
            it->second->owner_tid == tid &&
            (it->second->style & recomp::win32::kWsChild) == 0) {
            out.push_back(h);
        }
    }
    return out;
}

std::vector<WindowManager::VisibleWindowSnap> WindowManager::get_visible_windows_in_z_order() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<VisibleWindowSnap> out;
    std::function<void(uint64_t, int32_t, int32_t, int, bool, const WinRect*)> emit_tree =
        [&](uint64_t h, int32_t parent_client_sx, int32_t parent_client_sy, int depth, bool parent_enabled,
            const WinRect* parent_clip) {
            if (depth > 32) return;
            auto it = windows_.find(h);
            if (it == windows_.end() || !it->second || !it->second->visible) return;
            const auto& w = *it->second;
            if (w.w <= 0 || w.h <= 0) return;
            const bool is_child_win = ((w.style & recomp::win32::kWsChild) != 0) && (w.parent_hwnd != 0);
            // WS_CHILD x/y are relative to the parent's client origin, not its
            // outer frame/title bar.
            const int32_t sx = is_child_win ? (parent_client_sx + w.x) : w.x;
            const int32_t sy = is_child_win ? (parent_client_sy + w.y) : w.y;
            const bool effectively_enabled = w.enabled && (!is_child_win || parent_enabled);
            int32_t clip_left = sx;
            int32_t clip_top = sy;
            int32_t clip_right = sx + w.w;
            int32_t clip_bottom = sy + w.h;
            if (is_child_win && parent_clip) {
                clip_left = std::max(clip_left, parent_clip->left);
                clip_top = std::max(clip_top, parent_clip->top);
                clip_right = std::max(clip_left, std::min(clip_right, parent_clip->right));
                clip_bottom = std::max(clip_top, std::min(clip_bottom, parent_clip->bottom));
            }
            out.push_back(VisibleWindowSnap{h, sx, sy, w.w, w.h, effectively_enabled,
                                            clip_left, clip_top, clip_right - clip_left, clip_bottom - clip_top,
                                            w.geometry_generation});
            const int32_t client_left = sx + w.client_rect.left;
            const int32_t client_top = sy + w.client_rect.top;
            const int32_t client_right = sx + w.client_rect.right;
            const int32_t client_bottom = sy + w.client_rect.bottom;
            const WinRect visible_clip{
                std::max(client_left, clip_left), std::max(client_top, clip_top),
                std::min(client_right, clip_right), std::min(client_bottom, clip_bottom)};
            for (uint64_t ch : w.children) {
                emit_tree(ch, client_left, client_top, depth + 1, effectively_enabled, &visible_clip);
            }
        };
    for (uint64_t h : z_order_) {
        auto it = windows_.find(h);
        if (it == windows_.end() || !it->second || !it->second->visible) continue;
        const bool is_child_win = ((it->second->style & recomp::win32::kWsChild) != 0) && (it->second->parent_hwnd != 0);
        if (is_child_win) continue; // Children are emitted right after their parent
        emit_tree(h, 0, 0, 0, true, nullptr);
    }
    return out;
}

bool WindowManager::screen_to_client_coords(uint64_t hwnd, int32_t sx, int32_t sy, int32_t* out_x, int32_t* out_y) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    int32_t ox = it->second->x + it->second->client_rect.left;
    int32_t oy = it->second->y + it->second->client_rect.top;
    uint64_t cur = ((it->second->style & recomp::win32::kWsChild) != 0) ? it->second->parent_hwnd : 0ULL;
    for (int depth = 0; cur != 0 && depth < 32; ++depth) {
        auto pit = windows_.find(cur);
        if (pit == windows_.end() || !pit->second) break;
        ox += pit->second->x + pit->second->client_rect.left;
        oy += pit->second->y + pit->second->client_rect.top;
        cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
    }
    if (out_x) *out_x = sx - ox;
    if (out_y) *out_y = sy - oy;
    return true;
}

bool WindowManager::client_to_screen_coords(uint64_t hwnd, int32_t cx, int32_t cy,
                                            int32_t* out_x, int32_t* out_y) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    int32_t ox = it->second->x + it->second->client_rect.left;
    int32_t oy = it->second->y + it->second->client_rect.top;
    uint64_t cur = ((it->second->style & recomp::win32::kWsChild) != 0) ? it->second->parent_hwnd : 0ULL;
    for (int depth = 0; cur != 0 && depth < 32; ++depth) {
        auto pit = windows_.find(cur);
        if (pit == windows_.end() || !pit->second) break;
        ox += pit->second->x + pit->second->client_rect.left;
        oy += pit->second->y + pit->second->client_rect.top;
        cur = ((pit->second->style & recomp::win32::kWsChild) != 0) ? pit->second->parent_hwnd : 0ULL;
    }
    if (out_x) *out_x = cx + ox;
    if (out_y) *out_y = cy + oy;
    return true;
}

int64_t WindowManager::set_window_long_ptr_w(uint64_t hwnd, int32_t index, int64_t new_val) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    auto& w = *it->second;
    int64_t prev = 0;
    if (index >= 0 && index <= 248) {
        const size_t off = static_cast<size_t>(index);
        if (w.extra_bytes.size() < off + sizeof(int64_t)) {
            w.extra_bytes.resize(off + sizeof(int64_t), 0u);
        }
        std::memcpy(&prev, w.extra_bytes.data() + off, sizeof(int64_t));
        std::memcpy(w.extra_bytes.data() + off, &new_val, sizeof(int64_t));
        return prev;
    }
    switch (index) {
    case kGwlpWndProc:
        prev = static_cast<int64_t>(w.wndproc_rip);
        w.wndproc_rip = static_cast<uint64_t>(new_val);
        break;
    case kGwlpHInstance:
        prev = static_cast<int64_t>(w.hinstance);
        w.hinstance = static_cast<uint64_t>(new_val);
        break;
    case kGwlpHwndParent:
        prev = static_cast<int64_t>(w.parent_hwnd);
        w.parent_hwnd = static_cast<uint64_t>(new_val);
        break;
    case kGwlpId:
        prev = w.menu_or_id;
        w.menu_or_id = new_val;
        w.hmenu = static_cast<uint64_t>(new_val);
        break;
    case kGwlpUserData:
        prev = w.user_data;
        w.user_data = new_val;
        break;
    case kGwlStyle: {
        prev = static_cast<int64_t>(w.style);
        const bool was_vis = w.visible;
        w.style = static_cast<uint32_t>(new_val);
        // Keep visibility and placement state in sync when the Guest clears or
        // sets style bits directly (SFL does this for documents and popups).
        w.visible = (w.style & recomp::win32::kWsVisible) != 0;
        w.maximized = (w.style & recomp::win32::kWsMaximize) != 0;
        w.minimized = (w.style & recomp::win32::kWsMinimize) != 0;
        if (!was_vis && w.visible && w.w > 0 && w.h > 0) {
            w.needs_paint = true;
            w.dirty_rect = WinRect{0, 0, w.w, w.h};
        }
        break;
    }
    case kGwlExStyle:
        prev = static_cast<int64_t>(w.ex_style);
        w.ex_style = static_cast<uint32_t>(new_val);
        break;
    default:
        break;
    }
    return prev;
}

int64_t WindowManager::get_window_long_ptr_w(uint64_t hwnd, int32_t index) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    const auto& w = *it->second;
    if (index >= 0 && index <= 248) {
        const size_t off = static_cast<size_t>(index);
        if (w.extra_bytes.size() < off + sizeof(int64_t)) return 0;
        int64_t val = 0;
        std::memcpy(&val, w.extra_bytes.data() + off, sizeof(int64_t));
        return val;
    }
    switch (index) {
    case kGwlpWndProc: return static_cast<int64_t>(w.wndproc_rip);
    case kGwlpHInstance: return static_cast<int64_t>(w.hinstance);
    case kGwlpHwndParent: return static_cast<int64_t>(w.parent_hwnd);
    case kGwlpId: return w.menu_or_id;
    case kGwlpUserData: return w.user_data;
    case kGwlStyle: return static_cast<int64_t>(w.style);
    case kGwlExStyle: return static_cast<int64_t>(w.ex_style);
    default: return 0;
    }
}

int64_t WindowManager::call_window_proc_w(uint64_t proc_rip, uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (proc_rip == 0 || proc_rip == kHleDefWindowProcRip) {
        return def_window_proc_w(hwnd, msg, wp, lp);
    }
    NativeWndProcFn native_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = native_procs_.find(proc_rip);
        if (it != native_procs_.end()) {
            native_fn = it->second;
        }
    }
    if (native_fn) {
        return native_fn(hwnd, msg, wp, lp);
    }
    return static_cast<int64_t>(call_guest_from_host(proc_rip, hwnd, msg, wp, static_cast<uint64_t>(lp)));
}

int64_t WindowManager::def_window_proc_w(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    switch (msg) {
    case kWmNcCreate:
        return 1; // TRUE: allow window creation
    case kWmCreate:
        return 0;
    case kWmSetText: {
        const auto* txt = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(lp));
        return set_window_text_w(hwnd, txt) ? 1 : 0;
    }
    case kWmGetText: {
        auto* dst = reinterpret_cast<char16_t*>(static_cast<uintptr_t>(lp));
        const size_t cap = static_cast<size_t>(wp);
        if (!dst || cap == 0) return 0;
        const std::u16string wt = get_window_text_w(hwnd);
        const size_t n = std::min(wt.size(), cap - 1u);
        if (n > 0) std::memcpy(dst, wt.data(), n * sizeof(char16_t));
        dst[n] = 0;
        return static_cast<int64_t>(n);
    }
    case kWmGetTextLength:
        return static_cast<int64_t>(get_window_text_w(hwnd).size());
    case kWmClose:
        destroy_window(hwnd);
        return 0;
    case kWmCancelMode:
        if (capture_hwnd_.load(std::memory_order_acquire) == hwnd) release_capture();
        return 0;
    case kWmSetCursor: {
        // Win32 DefWindowProcW bubbles WM_SETCURSOR up to the parent window
        // first for child controls, then selects the resize or default arrow
        // cursor based on the hit-test code in LOWORD(lParam).
        uint64_t parent_hwnd = 0;
        uint32_t style = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it != windows_.end() && it->second) {
                parent_hwnd = it->second->parent_hwnd;
                style = it->second->style;
            }
        }
        if ((style & kWsChild) != 0 && parent_hwnd != 0 && parent_hwnd != hwnd) {
            if (send_message(parent_hwnd, kWmSetCursor, wp, lp) != 0) {
                return 1;
            }
        }
        const uint16_t hit_code = static_cast<uint16_t>(lp & 0xFFFFLL);
        uint32_t cursor_id = CursorManager::kIdcArrow;
        switch (hit_code) {
        case 10u: // HTLEFT
        case 11u: // HTRIGHT
            cursor_id = CursorManager::kIdcSizeWe;
            break;
        case 12u: // HTTOP
        case 15u: // HTBOTTOM
            cursor_id = CursorManager::kIdcSizeNs;
            break;
        case 13u: // HTTOPLEFT
        case 17u: // HTBOTTOMRIGHT
            cursor_id = CursorManager::kIdcSizeNwSe;
            break;
        case 14u: // HTTOPRIGHT
        case 16u: // HTBOTTOMLEFT
            cursor_id = CursorManager::kIdcSizeNeSw;
            break;
        default:
            cursor_id = CursorManager::kIdcArrow;
            break;
        }
        CursorManager::instance().set_active_cursor(cursor_id);
        recomp::input::ImeBridge::instance().on_set_cursor(cursor_id);
        return 1;
    }
    case kWmSysCommand: {
        const uint32_t sc = static_cast<uint32_t>(wp) & kScCommandMask;
        if (sc == kScClose) return send_message(hwnd, kWmClose, 0ULL, 0LL);
        if (sc == kScMinimize) {
            show_window(hwnd, kSwMinimize);
            return 0;
        }
        if (sc == kScMaximize) {
            show_window(hwnd, kSwShowMaximized);
            return 0;
        }
        if (sc == kScRestore) {
            show_window(hwnd, kSwRestore);
            return 0;
        }
        return 0;
    }
    case kWmPaint:
        validate_rect(hwnd, nullptr);
        return 0;
    case kWmWindowPosChanged: {
        const auto* pos = reinterpret_cast<const WindowPos64*>(static_cast<uintptr_t>(lp));
        if (!pos) return 0;
        uint64_t proc = 0;
        uint64_t size_state = 0;
        int32_t wx = pos->x;
        int32_t wy = pos->y;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = windows_.find(hwnd);
            if (it == windows_.end() || !it->second) return 0;
            proc = it->second->wndproc_rip;
            size_state = it->second->maximized ? kSizeMaximized :
                         (it->second->minimized ? kSizeMinimized : kSizeRestored);
            wx = it->second->x;
            wy = it->second->y;
        }
        if (proc != 0 && (pos->flags & 0x0002u /*SWP_NOMOVE*/) == 0) {
            WinRect client{};
            get_client_bounds(hwnd, &client);
            const int32_t move_x = wx + client.left;
            const int32_t move_y = wy + client.top;
            const int64_t move_lp = static_cast<int64_t>((static_cast<uint32_t>(move_y & 0xFFFF) << 16) |
                                                         static_cast<uint32_t>(move_x & 0xFFFF));
            call_window_proc_w(proc, hwnd, kWmMove, 0ULL, move_lp);
        }
        if (proc != 0 && (pos->flags & 0x0001u /*SWP_NOSIZE*/) == 0) {
            WinRect client{};
            get_client_bounds(hwnd, &client);
            const int32_t client_w = std::max<int32_t>(0, client.right - client.left);
            const int32_t client_h = std::max<int32_t>(0, client.bottom - client.top);
            const int64_t size_lp = static_cast<int64_t>((static_cast<uint32_t>(client_h & 0xFFFF) << 16) |
                                                         static_cast<uint32_t>(client_w & 0xFFFF));
            call_window_proc_w(proc, hwnd, kWmSize, size_state, size_lp);
        }
        return 0;
    }
    case kWmPointerDown:
    case kWmPointerUpdate:
    case kWmPointerUp: {
        // Windows Ink fallback promotion: once Guest consumes GetPointerPenInfo,
        // GuestPointerDispatcher stops emitting legacy mouse messages for pens.
        // Controls that do not handle WM_POINTER* (menus, dialogs, buttons,
        // tool panes) forward the message to DefWindowProcW, which promotes the
        // primary pointer to ordinary mouse semantics (extra_info = 0).
        auto& pm = recomp::input::PointerInputManager::instance();
        if (!pm.guest_pointer_api_used()) return 0;
        const uint32_t pointer_id = static_cast<uint32_t>(wp & 0xFFFFu);
        recomp::input::PointerPenInfoData pen{};
        if (!pm.peek_pen_info(pointer_id, pen)) return 0;
        const uint32_t flags = pen.pointerInfo.pointerFlags;
        if ((flags & recomp::input::kPointerFlagPrimary) == 0u) return 0;
        const int32_t sx = static_cast<int16_t>(static_cast<uint16_t>(lp & 0xFFFF));
        const int32_t sy = static_cast<int16_t>(static_cast<uint16_t>((lp >> 16) & 0xFFFF));
        int32_t lx = sx;
        int32_t ly = sy;
        if (!screen_to_client_coords(hwnd, sx, sy, &lx, &ly)) return 0;
        const int64_t client_lp = static_cast<int64_t>(
            (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF));
        const uint64_t saved_extra = t_last_msg_extra_info;
        const uint32_t saved_gen = t_current_pointer_generation;
        t_last_msg_extra_info = 0;
        t_current_pointer_generation = 0;
        auto send_promoted = [&](uint32_t m, uint64_t w) {
            sync_pointer_button_key_state(m);
            send_message(hwnd, m, w, client_lp);
        };
        if (msg == kWmPointerDown) {
            set_cursor_pos(sx, sy);
            send_promoted(kWmMouseMove, 0ULL);
            send_promoted(kWmLButtonDown, kMkLButton);
        } else if (msg == kWmPointerUpdate) {
            set_cursor_pos(sx, sy);
            const uint64_t mk = (flags & recomp::input::kPointerFlagInContact) != 0u
                                    ? kMkLButton
                                    : 0ULL;
            send_promoted(kWmMouseMove, mk);
        } else {
            set_cursor_pos(sx, sy);
            send_promoted(kWmLButtonUp, 0ULL);
        }
        t_last_msg_extra_info = saved_extra;
        t_current_pointer_generation = saved_gen;
        return 0;
    }
    case kWmNcHitTest:
        return 1; // HTCLIENT
    case kWmImeComposition:
        // Win32 DefWindowProcW emits WM_IME_CHAR (0x0286) for each UTF-16 code
        // unit in GCS_RESULTSTR, and DefWindowProcW(WM_IME_CHAR) then converts
        // it into WM_CHAR. SAI2's canvas (0x1402014c0) and SFL Edit (0x1402cf3b0)
        // read ImmGetCompositionStringW(GCS_RESULTSTR) themselves and explicitly
        // return 0 on WM_IME_CHAR to suppress duplicate WM_CHAR insertion, while
        // classic Win32 windows forward WM_IME_CHAR to DefWindowProcW -> WM_CHAR.
        if ((static_cast<uint32_t>(lp) & recomp::input::kGcsResultStr) != 0) {
            const std::u16string committed = recomp::input::ImeBridge::instance().take_result_utf16();
            for (char16_t ch : committed) {
                send_message(hwnd, kWmImeChar, static_cast<uint64_t>(ch), 1LL);
            }
        }
        return 0;
    case kWmImeChar:
        send_message(hwnd, kWmChar, wp, lp);
        return 0;
    case kWmImeEndComposition:
        recomp::input::ImeBridge::instance().clear_result_utf16();
        return 0;
    default:
        (void)wp;
        return 0;
    }
}

int64_t WindowManager::dispatch_to_wndproc_unlocked(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    uint64_t proc_rip = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return 0;
        proc_rip = it->second->wndproc_rip;
    }
    const int64_t result = call_window_proc_w(proc_rip, hwnd, msg, wp, lp);
    return result;
}

void WindowManager::maybe_dispatch_set_cursor(const WinMsg64& msg) {
    // Win32 sends WM_SETCURSOR synchronously on the owning thread right before
    // mouse/hover input is dispatched whenever no window holds mouse capture.
    if (msg.hwnd == 0 || get_capture() != 0) return;

    uint16_t hit_code = 0;
    uint16_t mouse_msg = 0;
    bool is_continuous_motion = false;
    switch (msg.message) {
    case kWmMouseMove:
        hit_code = 1u; // HTCLIENT
        mouse_msg = static_cast<uint16_t>(msg.message & 0xFFFFu);
        is_continuous_motion = true;
        break;
    case kWmLButtonDown:
    case kWmRButtonDown:
    case kWmMButtonDown:
    case kWmLButtonDblClk:
    case kWmRButtonDblClk:
    case kWmMButtonDblClk:
        hit_code = 1u; // HTCLIENT
        mouse_msg = static_cast<uint16_t>(msg.message & 0xFFFFu);
        break;
    case kWmNcMouseMove:
        hit_code = static_cast<uint16_t>(msg.wParam & 0xFFFFu);
        mouse_msg = static_cast<uint16_t>(msg.message & 0xFFFFu);
        is_continuous_motion = true;
        break;
    case kWmNcLButtonDown:
    case kWmNcRButtonDown:
    case kWmNcMButtonDown:
        hit_code = static_cast<uint16_t>(msg.wParam & 0xFFFFu);
        mouse_msg = static_cast<uint16_t>(msg.message & 0xFFFFu);
        break;
    case kWmPointerEnter:
        hit_code = 1u; // HTCLIENT
        mouse_msg = static_cast<uint16_t>(kWmMouseMove);
        break;
    case kWmPointerDown:
        hit_code = 1u; // HTCLIENT
        mouse_msg = static_cast<uint16_t>(kWmLButtonDown);
        break;
    case kWmPointerUpdate: {
        // Only emit WM_SETCURSOR for hover updates; mid-stroke contact samples
        // should not trigger redundant cursor negotiation on every pen packet.
        recomp::input::PointerPenInfoData pen{};
        const uint32_t pointer_id = static_cast<uint32_t>(msg.wParam & 0xFFFFu);
        if (recomp::input::PointerInputManager::instance().peek_pen_info(pointer_id, pen) &&
            (pen.pointerInfo.pointerFlags & recomp::input::kPointerFlagInContact) != 0u) {
            return;
        }
        hit_code = 1u; // HTCLIENT
        mouse_msg = static_cast<uint16_t>(kWmMouseMove);
        is_continuous_motion = true;
        break;
    }
    default:
        return;
    }
    // Coalesce high-rate (133-200 Hz) hover motion within the same window and
    // hit-test region; guest apps that update their cursor on hover already
    // call SetCursor/WM_SETCURSOR explicitly, while HWND/hit-code transitions,
    // pointer entry, button-down, and capture release always re-negotiate.
    if (is_continuous_motion &&
        last_setcursor_hwnd_.load(std::memory_order_acquire) == msg.hwnd &&
        last_setcursor_hit_code_.load(std::memory_order_acquire) == hit_code) {
        return;
    }
    last_setcursor_hwnd_.store(msg.hwnd, std::memory_order_release);
    last_setcursor_hit_code_.store(hit_code, std::memory_order_release);
    const int64_t lp = static_cast<int64_t>(
        (static_cast<uint32_t>(mouse_msg) << 16) | static_cast<uint32_t>(hit_code));
    dispatch_to_wndproc_unlocked(msg.hwnd, kWmSetCursor, msg.hwnd, lp);
}

void WindowManager::sync_pointer_button_key_state(uint32_t msg) noexcept {
    uint32_t vk = 0;
    bool down = false;
    switch (msg) {
    case kWmLButtonDown:
    case kWmLButtonDblClk:
    case kWmNcLButtonDown:
    case kWmNcLButtonDblClk:
        vk = kVkLButton;
        down = true;
        break;
    case kWmLButtonUp:
    case kWmNcLButtonUp:
        vk = kVkLButton;
        break;
    case kWmRButtonDown:
    case kWmRButtonDblClk:
    case kWmNcRButtonDown:
    case kWmNcRButtonDblClk:
        vk = kVkRButton;
        down = true;
        break;
    case kWmRButtonUp:
    case kWmNcRButtonUp:
        vk = kVkRButton;
        break;
    case kWmMButtonDown:
    case kWmMButtonDblClk:
    case kWmNcMButtonDown:
    case kWmNcMButtonDblClk:
        vk = kVkMButton;
        down = true;
        break;
    case kWmMButtonUp:
    case kWmNcMButtonUp:
        vk = kVkMButton;
        break;
    default:
        return;
    }
    recomp::input::ImeBridge::instance().set_pointer_button_state(vk, down);
}

namespace {

struct LastDequeuedKeyMeta {
    uint64_t hwnd = 0;
    uint32_t message = 0;
    uint32_t vk = 0;
    int64_t lparam = 0;
    uint32_t translated_char = 0;
    bool valid = false;
};

thread_local LastDequeuedKeyMeta t_last_key_meta{};

uint32_t fallback_ascii_for_vk(uint32_t vk, bool shift, bool caps) noexcept {
    if (vk >= kVkA && vk <= kVkZ) {
        const bool upper = shift ^ caps;
        return static_cast<uint32_t>(upper ? vk : (vk - kVkA + 'a'));
    }
    if (vk >= kVk0 && vk <= kVk9) {
        static constexpr char kShiftedDigits[10] = {')', '!', '@', '#', '$', '%', '^', '&', '*', '('};
        return static_cast<uint32_t>(shift ? kShiftedDigits[vk - kVk0] : static_cast<char>(vk));
    }
    if (vk >= kVkNumpad0 && vk <= kVkNumpad9) {
        return static_cast<uint32_t>('0' + (vk - kVkNumpad0));
    }
    switch (vk) {
    case kVkMultiply: return '*';
    case kVkAdd: return '+';
    case kVkSubtract: return '-';
    case kVkDecimal: return '.';
    case kVkDivide: return '/';
    case kVkOem1: return shift ? ':' : ';';
    case kVkOemPlus: return shift ? '+' : '=';
    case kVkOemComma: return shift ? '<' : ',';
    case kVkOemMinus: return shift ? '_' : '-';
    case kVkOemPeriod: return shift ? '>' : '.';
    case kVkOem2: return shift ? '?' : '/';
    case kVkOem3: return shift ? '~' : '`';
    case kVkOem4: return shift ? '{' : '[';
    case kVkOem5: return shift ? '|' : '\\';
    case kVkOem6: return shift ? '}' : ']';
    case kVkOem7: return shift ? '"' : '\'';
    default: return 0u;
    }
}

} // namespace

void WindowManager::sync_dequeued_key_state(uint32_t message, uint32_t vk, uint8_t specific_vk,
                                            int64_t lparam) noexcept {
    recomp::input::ImeBridge::instance().on_key_message_dequeued(message, vk, specific_vk, lparam);
}

void WindowManager::note_dequeued_key_meta(uint64_t hwnd, uint32_t message, uint32_t vk,
                                           int64_t lparam, uint32_t translated_char) noexcept {
    if (message == kWmKeyDown || message == kWmSysKeyDown) {
        t_last_key_meta = LastDequeuedKeyMeta{hwnd, message, vk, lparam, translated_char, true};
    } else {
        t_last_key_meta.valid = false;
    }
}

bool WindowManager::translate_message(const WinMsg64& msg) {
    if (msg.message != kWmKeyDown && msg.message != kWmKeyUp &&
        msg.message != kWmSysKeyDown && msg.message != kWmSysKeyUp) {
        return false;
    }
    // Win32 TranslateMessage returns TRUE for all key messages, but only
    // generates WM_CHAR / WM_SYSCHAR on key-down transitions.
    if (msg.message == kWmKeyUp || msg.message == kWmSysKeyUp) {
        return true;
    }
    const uint32_t vk = static_cast<uint32_t>(msg.wParam);
    if (msg.hwnd == 0 || vk == 0 || vk >= kVkProcessKey) {
        return true;
    }

    uint32_t host_char = 0;
    if (t_last_key_meta.valid && t_last_key_meta.hwnd == msg.hwnd &&
        t_last_key_meta.message == msg.message && t_last_key_meta.vk == vk &&
        t_last_key_meta.lparam == msg.lParam) {
        host_char = t_last_key_meta.translated_char;
        t_last_key_meta.valid = false;
    }

    auto& ime = recomp::input::ImeBridge::instance();
    const bool ctrl = (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) != 0;
    const bool alt = (ime.get_key_state(kVkMenu) & static_cast<int16_t>(0x8000)) != 0;
    const bool shift = (ime.get_key_state(kVkShift) & static_cast<int16_t>(0x8000)) != 0;
    const bool caps = (ime.get_key_state(kVkCapital) & 0x0001) != 0;

    uint32_t out_msg = (msg.message == kWmSysKeyDown) ? kWmSysChar : kWmChar;
    uint32_t ch = 0;

    if (msg.message == kWmSysKeyDown) {
        if (host_char >= 0x20u) {
            ch = host_char;
        } else if (vk == kVkSpace) {
            ch = 0x20u;
        } else {
            ch = fallback_ascii_for_vk(vk, shift, caps);
        }
    } else if (ctrl && alt) {
        // AltGr printable character on international keyboard layouts.
        if (host_char >= 0x20u) {
            ch = host_char;
        }
    } else if (ctrl) {
        // Standard Win32 Ctrl+<letter> ASCII control characters (0x01..0x1A).
        // SFL Edit (0x1402cf3b0) handles Ctrl+A/C/V/X/Z/H via WM_CHAR 0x01..0x1A.
        if (vk >= kVkA && vk <= kVkZ) {
            ch = (vk - kVkA) + 1u;
        } else if (vk == kVkOem4) {
            ch = 0x1Bu;
        } else if (vk == kVkOem5) {
            ch = 0x1Cu;
        } else if (vk == kVkOem6) {
            ch = 0x1Du;
        } else if (vk == kVkReturn) {
            ch = 0x0Au;
        }
    } else {
        switch (vk) {
        case kVkBack: ch = 0x08u; break;
        case kVkTab: ch = 0x09u; break;
        case kVkReturn: ch = 0x0Du; break;
        case kVkEscape: ch = 0x1Bu; break;
        case kVkSpace: ch = 0x20u; break;
        default:
            if (host_char >= 0x20u) {
                ch = host_char;
            } else {
                ch = fallback_ascii_for_vk(vk, shift, caps);
            }
            break;
        }
    }

    if (ch == 0 || ch > 0x10FFFFu) {
        return true;
    }

    const uint32_t tid = get_window_owner_tid(msg.hwnd);
    if (tid == 0) return true;

    // Push to queue front so WM_CHAR arrives before any already-buffered WM_KEYUP,
    // matching Win32 TranslateMessage ordering.
    if (ch <= 0xFFFFu) {
        WinMsg64 cm{};
        cm.hwnd = msg.hwnd;
        cm.message = out_msg;
        cm.wParam = static_cast<uint64_t>(ch);
        cm.lParam = msg.lParam;
        post_message_front(tid, cm, 0ULL);
    } else {
        const uint32_t cp = ch - 0x10000u;
        const char16_t hi = static_cast<char16_t>(0xD800u + (cp >> 10));
        const char16_t lo = static_cast<char16_t>(0xDC00u + (cp & 0x3FFu));
        WinMsg64 cm_lo{};
        cm_lo.hwnd = msg.hwnd;
        cm_lo.message = out_msg;
        cm_lo.wParam = static_cast<uint64_t>(lo);
        cm_lo.lParam = msg.lParam;
        WinMsg64 cm_hi = cm_lo;
        cm_hi.wParam = static_cast<uint64_t>(hi);
        post_message_front(tid, cm_lo, 0ULL);
        post_message_front(tid, cm_hi, 0ULL);
    }
    return true;
}

uint64_t WindowManager::set_timer(uint64_t hwnd, uint64_t timer_id, uint32_t elapse_ms, uint64_t timer_proc_rip) {
    const uint32_t tid = current_guest_tid();
    const uint32_t clamped_ms = elapse_ms < 1u ? 1u : elapse_ms;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(mu_);
    const uint64_t id = (timer_id != 0) ? timer_id : (next_timer_id_++);
    for (auto& t : timers_) {
        if (t.hwnd == hwnd && t.timer_id == id) {
            t.interval_ms = clamped_ms;
            t.timer_proc_rip = timer_proc_rip;
            t.next_fire = now + std::chrono::milliseconds(clamped_ms);
            return id;
        }
    }
    timers_.push_back(WindowTimer{hwnd, id, tid, clamped_ms, timer_proc_rip,
                                  now + std::chrono::milliseconds(clamped_ms)});
    return id;
}

bool WindowManager::kill_timer(uint64_t hwnd, uint64_t timer_id) {
    std::lock_guard<std::mutex> lk(mu_);
    const size_t before = timers_.size();
    timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                 [hwnd, timer_id](const WindowTimer& t) {
                                     return t.hwnd == hwnd && t.timer_id == timer_id;
                                 }),
                  timers_.end());
    return timers_.size() != before;
}

uint64_t WindowManager::set_focus(uint64_t hwnd) {
    const uint64_t prev = focus_hwnd_.exchange(hwnd, std::memory_order_acq_rel);
    recomp::input::ImeBridge::instance().on_focus_changed(hwnd);
    if (prev != hwnd) {
        if (prev != 0) send_message(prev, kWmKillFocus, hwnd, 0);
        if (hwnd != 0) send_message(hwnd, kWmSetFocus, prev, 0);
    }
    return prev;
}

uint64_t WindowManager::request_focus_async(uint64_t hwnd) {
    const uint64_t prev = focus_hwnd_.exchange(hwnd, std::memory_order_acq_rel);
    recomp::input::ImeBridge::instance().on_focus_changed(hwnd);
    if (prev != hwnd) {
        // Never use send_message here: Android UI/input threads may hold locks
        // that the Guest thread needs while it waits for a host action (SAF).
        if (prev != 0) post_message_hwnd(prev, kWmKillFocus, hwnd, 0);
        if (hwnd != 0) post_message_hwnd(hwnd, kWmSetFocus, prev, 0);
    }
    return prev;
}

uint64_t WindowManager::set_capture(uint64_t hwnd) {
    const uint64_t previous = capture_hwnd_.exchange(hwnd, std::memory_order_acq_rel);
    if (previous != 0 && previous != hwnd) {
        // Win32 notifies the window losing capture synchronously; SAI's custom
        // controls use this to finish their pressed gesture state.
        send_message(previous, kWmCaptureChanged, 0ULL,
                     static_cast<int64_t>(hwnd));
    }
    return previous;
}

bool WindowManager::release_capture() {
    const uint64_t previous = capture_hwnd_.exchange(0ULL, std::memory_order_acq_rel);
    last_setcursor_hwnd_.store(0ULL, std::memory_order_release);
    last_setcursor_hit_code_.store(0u, std::memory_order_release);
    if (previous != 0) {
        send_message(previous, kWmCaptureChanged, 0ULL, 0LL);
    }
    return true;
}

uint64_t WindowManager::hit_test_window(int32_t logical_x, int32_t logical_y) const {
    const uint64_t cap = capture_hwnd_.load(std::memory_order_acquire);
    if (cap != 0) return cap;
    const auto vis = get_visible_windows_in_z_order();
    // Snapshots are in back-to-front paint order (ancestors before children).
    // The last enabled rectangle containing the point is therefore the topmost
    // hit, including when an earlier sibling owns a deeper child under it.
    uint64_t hit = 0;
    for (const auto& it : vis) {
        if (!it.enabled || it.clip_w <= 0 || it.clip_h <= 0) continue;
        if (logical_x >= it.clip_x && logical_x < it.clip_x + it.clip_w &&
            logical_y >= it.clip_y && logical_y < it.clip_y + it.clip_h) {
            hit = it.hwnd;
        }
    }
    if (hit != 0) return hit;
    const uint64_t focused = focus_hwnd_.load(std::memory_order_acquire);
    return (focused != 0 && is_window_enabled(focused)) ? focused : 0ULL;
}

uint64_t WindowManager::window_from_point(int32_t logical_x, int32_t logical_y) const {
    const auto vis = get_visible_windows_in_z_order();
    uint64_t hit = 0;
    for (const auto& it : vis) {
        // WindowFromPoint reports visible disabled windows too.
        if (it.clip_w <= 0 || it.clip_h <= 0) continue;
        if (logical_x >= it.clip_x && logical_x < it.clip_x + it.clip_w &&
            logical_y >= it.clip_y && logical_y < it.clip_y + it.clip_h) {
            hit = it.hwnd;
        }
    }
    return hit;
}

uint64_t WindowManager::child_window_from_point_ex(uint64_t parent_hwnd, int32_t client_x, int32_t client_y,
                                                   uint32_t flags) const {
    if (!parent_hwnd) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto pit = windows_.find(parent_hwnd);
    if (pit == windows_.end() || !pit->second || pit->second->destroyed) return 0;
    const auto& parent = *pit->second;
    const int32_t parent_cw = parent.client_rect.right - parent.client_rect.left;
    const int32_t parent_ch = parent.client_rect.bottom - parent.client_rect.top;
    if (client_x < 0 || client_y < 0 || client_x >= parent_cw || client_y >= parent_ch) return 0;

    auto effectively_visible = [&](const WindowObject& child) {
        if (!child.visible) return false;
        uint64_t cur = child.parent_hwnd;
        for (int depth = 0; cur != 0 && depth < 32; ++depth) {
            auto it = windows_.find(cur);
            if (it == windows_.end() || !it->second || !it->second->visible) return false;
            if ((it->second->style & recomp::win32::kWsChild) == 0) break;
            cur = it->second->parent_hwnd;
        }
        return true;
    };
    auto effectively_enabled = [&](const WindowObject& child) {
        if (!child.enabled) return false;
        uint64_t cur = child.parent_hwnd;
        for (int depth = 0; cur != 0 && depth < 32; ++depth) {
            auto it = windows_.find(cur);
            if (it == windows_.end() || !it->second) return false;
            if (!it->second->enabled) return false;
            if ((it->second->style & recomp::win32::kWsChild) == 0) break;
            cur = it->second->parent_hwnd;
        }
        return true;
    };

    // Direct children only, topmost first: SAI places the active pane child
    // last in the parent's child list.
    for (auto rit = parent.children.rbegin(); rit != parent.children.rend(); ++rit) {
        auto cit = windows_.find(*rit);
        if (cit == windows_.end() || !cit->second || cit->second->destroyed) continue;
        const auto& child = *cit->second;
        if ((flags & kCwpSkipInvisible) != 0 && !effectively_visible(child)) continue;
        if ((flags & kCwpSkipDisabled) != 0 && !effectively_enabled(child)) continue;
        if ((flags & kCwpSkipTransparent) != 0 && (child.ex_style & recomp::win32::kWsExTransparent) != 0) continue;
        if (child.w <= 0 || child.h <= 0) continue;
        if (client_x >= child.x && client_x < child.x + child.w &&
            client_y >= child.y && client_y < child.y + child.h) {
            return child.hwnd;
        }
    }
    // Win32 only returns NULL when the point lies outside the parent client
    // area. A point in exposed client space (or one whose only child candidates
    // were skipped by uFlags) resolves to the parent window itself.
    return parent_hwnd;
}

uint64_t WindowManager::get_dlg_item(uint64_t parent_hwnd, int32_t control_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(parent_hwnd);
    if (it == windows_.end() || !it->second) return 0ULL;
    const uint32_t wanted = static_cast<uint32_t>(control_id);
    for (uint64_t child_hwnd : it->second->children) {
        auto cit = windows_.find(child_hwnd);
        if (cit == windows_.end() || !cit->second || cit->second->destroyed) continue;
        // For a child control the CreateWindowExW hMenu argument is its
        // dialog control ID rather than a menu handle.
        if (static_cast<uint32_t>(cit->second->menu_or_id) == wanted) return child_hwnd;
    }
    return 0ULL;
}

int32_t WindowManager::get_dlg_ctrl_id(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second || it->second->destroyed || it->second->parent_hwnd == 0) return 0;
    return static_cast<int32_t>(static_cast<uint32_t>(it->second->menu_or_id));
}

uint32_t WindowManager::get_window_owner_tid(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    return (it != windows_.end() && it->second) ? it->second->owner_tid : 0u;
}

void WindowManager::post_quit_message(int32_t exit_code) {
    auto q = get_or_create_queue(current_guest_tid());
    {
        std::lock_guard<std::mutex> lk(q->mu);
        q->quit_posted = true;
        q->quit_code = exit_code;
    }
    q->wake();
}

bool WindowManager::try_synthesize_paint_or_timer(uint32_t tid, uint64_t f_hwnd, uint32_t lo, uint32_t hi,
                                                  bool remove_msg, WinMsg64* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(mu_);
    // Priority 4a: synthesized WM_PAINT
    for (auto& kv : windows_) {
        auto& w = kv.second;
        if (!w || w->owner_tid != tid || !w->visible || !w->needs_paint) continue;
        if (w->w <= 0 || w->h <= 0) continue;
        WinMsg64 synth{};
        synth.hwnd = w->hwnd;
        synth.message = kWmPaint;
        if (matches_filter(synth, f_hwnd, lo, hi)) {
            // Only consume on PM_REMOVE / GetMessageW; PM_NOREMOVE must not
            // silently drop a window's pending WM_PAINT before it is dispatched.
            if (remove_msg) w->needs_paint = false;
            *out = synth;
            return true;
        }
    }
    // Priority 4b: monotonic due WM_TIMER (lowest priority)
    const auto now = std::chrono::steady_clock::now();
    for (auto& t : timers_) {
        if (t.owner_tid != tid || now < t.next_fire) continue;
        WinMsg64 synth{};
        synth.hwnd = t.hwnd;
        synth.message = kWmTimer;
        synth.wParam = t.timer_id;
        synth.lParam = static_cast<int64_t>(t.timer_proc_rip);
        if (matches_filter(synth, f_hwnd, lo, hi)) {
            if (remove_msg) {
                t.next_fire = now + std::chrono::milliseconds(t.interval_ms);
            }
            *out = synth;
            return true;
        }
    }
    return false;
}

namespace {
thread_local uint32_t t_present_batch_depth = 0;
thread_local bool t_paint_batch_active = false;
thread_local bool t_present_batch_dirty = false;
} // namespace

void WindowManager::begin_present_batch() {
    ++t_present_batch_depth;
}

void WindowManager::end_present_batch() {
    if (t_present_batch_depth == 0) return;
    --t_present_batch_depth;
    if (t_present_batch_depth == 0 && !t_paint_batch_active && t_present_batch_dirty) {
        t_present_batch_dirty = false;
        notify_compositor_unlocked();
    }
}

void WindowManager::set_paint_batch_active(bool active) {
    const bool was_active = t_paint_batch_active;
    t_paint_batch_active = active;
    if (was_active && !active && t_present_batch_depth == 0 && t_present_batch_dirty) {
        t_present_batch_dirty = false;
        notify_compositor_unlocked();
    }
}

void WindowManager::notify_compositor_unlocked() {
    if (t_present_batch_depth > 0 || t_paint_batch_active) {
        t_present_batch_dirty = true;
        return;
    }
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = present_wakeup_cb_;
    }
    if (cb) cb();
}

void WindowManager::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    classes_.clear();
    windows_.clear();
    z_order_.clear();
    timers_.clear();
    native_procs_.clear();
    queues_.clear();
    focus_hwnd_.store(0ULL, std::memory_order_release);
    capture_hwnd_.store(0ULL, std::memory_order_release);
    last_setcursor_hwnd_.store(0ULL, std::memory_order_release);
    last_setcursor_hit_code_.store(0u, std::memory_order_release);
    dpi_scale_.store(1.0f, std::memory_order_relaxed);
    set_host_dpi(96u);
    present_wakeup_cb_ = nullptr;
    t_present_batch_depth = 0;
    t_paint_batch_active = false;
    t_present_batch_dirty = false;
    t_last_key_meta = LastDequeuedKeyMeta{};
    recomp::input::ImeBridge::instance().on_focus_changed(0ULL);
    CursorManager::instance().reset_for_tests();
}

} // namespace recomp::gui
