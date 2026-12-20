#include "ime_bridge.hpp"
#include "user32_queue.hpp"

#include <algorithm>
#include <cstring>

namespace recomp::gui {

namespace {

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
    WindowClassEntry e{};
    e.class_name_lower = key;
    e.wndproc_rip = wndproc_rip ? wndproc_rip : kHleDefWindowProcRip;
    e.style = style;
    classes_[key] = std::move(e);
    return next_atom_++;
}

uint64_t WindowManager::create_window_ex_w(uint32_t ex_style, const char16_t* class_name, const char16_t* title,
                                           uint32_t style, int32_t x, int32_t y, int32_t w, int32_t h,
                                           uint64_t parent_hwnd, int64_t create_param) {
    const std::u16string key = to_lower_u16(class_name);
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
        obj->class_name = key;
        obj->title = title ? std::u16string(title) : std::u16string();
        obj->style = style;
        obj->ex_style = ex_style;
        obj->x = x;
        obj->y = y;
        obj->w = w > 0 ? w : 640;
        obj->h = h > 0 ? h : 480;
        obj->visible = (style & 0x10000000u /*WS_VISIBLE*/) != 0;
        obj->needs_paint = obj->visible;
        if (obj->visible) {
            obj->dirty_rect = WinRect{0, 0, obj->w, obj->h};
        }
        windows_[hwnd] = obj;
        z_order_.push_back(hwnd);
        if (parent_hwnd != 0) {
            auto pit = windows_.find(parent_hwnd);
            if (pit != windows_.end() && pit->second) {
                pit->second->children.push_back(hwnd);
            }
        }
        if (focus_hwnd_.load(std::memory_order_relaxed) == 0 && parent_hwnd == 0) {
            focus_hwnd_.store(hwnd, std::memory_order_release);
        }
    }

    // Lock-separation invariant (B.1.2): synchronously dispatch WM_NCCREATE and WM_CREATE
    // AFTER releasing mu_ so WndProc can arbitrarily re-enter CreateWindowExW / SetWindowLongPtrW!
    const int64_t nc_res = call_window_proc_w(wndproc_rip, hwnd, kWmNcCreate, 0ULL, create_param);
    if (nc_res == 0) {
        destroy_window(hwnd);
        return 0;
    }
    const int64_t cr_res = call_window_proc_w(wndproc_rip, hwnd, kWmCreate, 0ULL, create_param);
    if (cr_res == -1) {
        destroy_window(hwnd);
        return 0;
    }
    if ((style & 0x10000000u) != 0) {
        notify_compositor_unlocked();
    }
    return hwnd;
}

bool WindowManager::destroy_window(uint64_t hwnd) {
    std::vector<uint64_t> kids;
    uint64_t proc = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second || it->second->destroyed) return false;
        it->second->destroyed = true;
        kids = it->second->children;
        proc = it->second->wndproc_rip;
    }

    // Destroy children first, outside the lock
    for (uint64_t child : kids) {
        destroy_window(child);
    }

    if (proc != 0) {
        call_window_proc_w(proc, hwnd, kWmDestroy, 0ULL, 0LL);
        call_window_proc_w(proc, hwnd, kWmNcDestroy, 0ULL, 0LL);
    }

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
        focus_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
        expected = hwnd;
        capture_hwnd_.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
    }
    return true;
}

bool WindowManager::show_window(uint64_t hwnd, int32_t cmd_show) {
    bool was_visible = false;
    bool now_visible = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        was_visible = it->second->visible;
        now_visible = (cmd_show != 0);
        it->second->visible = now_visible;
        if (now_visible) {
            it->second->needs_paint = true;
            it->second->dirty_rect = WinRect{0, 0, it->second->w, it->second->h};
            z_order_.erase(std::remove(z_order_.begin(), z_order_.end(), hwnd), z_order_.end());
            z_order_.push_back(hwnd);
        }
    }
    if (now_visible) notify_compositor_unlocked();
    return was_visible;
}

bool WindowManager::invalidate_rect(uint64_t hwnd, const WinRect* rect) {
    uint32_t owner_tid = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = windows_.find(hwnd);
        if (it == windows_.end() || !it->second) return false;
        auto& w = *it->second;
        const WinRect add = rect ? *rect : WinRect{0, 0, w.w, w.h};
        if (!w.needs_paint) {
            w.dirty_rect = add;
            w.needs_paint = true;
        } else {
            w.dirty_rect.left = std::min(w.dirty_rect.left, add.left);
            w.dirty_rect.top = std::min(w.dirty_rect.top, add.top);
            w.dirty_rect.right = std::max(w.dirty_rect.right, add.right);
            w.dirty_rect.bottom = std::max(w.dirty_rect.bottom, add.bottom);
        }
        owner_tid = w.owner_tid;
    }
    if (owner_tid != 0) {
        get_or_create_queue(owner_tid)->wake();
    }
    notify_compositor_unlocked();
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

bool WindowManager::get_client_rect(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    out_rect->left = 0;
    out_rect->top = 0;
    out_rect->right = it->second->w;
    out_rect->bottom = it->second->h;
    return true;
}

bool WindowManager::get_window_rect(uint64_t hwnd, WinRect* out_rect) const {
    if (!out_rect) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return false;
    out_rect->left = it->second->x;
    out_rect->top = it->second->y;
    out_rect->right = it->second->x + it->second->w;
    out_rect->bottom = it->second->y + it->second->h;
    return true;
}

int64_t WindowManager::set_window_long_ptr_w(uint64_t hwnd, int32_t index, int64_t new_val) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = windows_.find(hwnd);
    if (it == windows_.end() || !it->second) return 0;
    auto& w = *it->second;
    int64_t prev = 0;
    switch (index) {
    case kGwlpWndProc:
        prev = static_cast<int64_t>(w.wndproc_rip);
        w.wndproc_rip = static_cast<uint64_t>(new_val);
        break;
    case kGwlpUserData:
        prev = w.user_data;
        w.user_data = new_val;
        break;
    case kGwlStyle:
        prev = static_cast<int64_t>(w.style);
        w.style = static_cast<uint32_t>(new_val);
        break;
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
    switch (index) {
    case kGwlpWndProc: return static_cast<int64_t>(w.wndproc_rip);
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
    case kWmClose:
        destroy_window(hwnd);
        return 0;
    case kWmPaint:
        validate_rect(hwnd, nullptr);
        return 0;
    case kWmNcHitTest:
        return 1; // HTCLIENT
    case kWmImeComposition:
        // B.3.2 Critical loop #1: classic Win32 apps forward WM_IME_COMPOSITION to DefWindowProcW,
        // expecting DefWindowProcW to emit WM_CHAR for each UTF-16 code unit in GCS_RESULTSTR.
        if ((static_cast<uint32_t>(lp) & recomp::input::kGcsResultStr) != 0) {
            const std::u16string committed = recomp::input::ImeBridge::instance().take_result_utf16();
            for (char16_t ch : committed) {
                send_message(hwnd, kWmChar, static_cast<uint64_t>(ch), 1LL);
            }
        }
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
    return call_window_proc_w(proc_rip, hwnd, msg, wp, lp);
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
    if (prev != hwnd) {
        if (prev != 0) send_message(prev, kWmKillFocus, hwnd, 0);
        if (hwnd != 0) send_message(hwnd, kWmSetFocus, prev, 0);
    }
    return prev;
}

uint64_t WindowManager::set_capture(uint64_t hwnd) {
    return capture_hwnd_.exchange(hwnd, std::memory_order_acq_rel);
}

bool WindowManager::release_capture() {
    capture_hwnd_.store(0ULL, std::memory_order_release);
    return true;
}

uint64_t WindowManager::hit_test_window(int32_t logical_x, int32_t logical_y) const {
    const uint64_t cap = capture_hwnd_.load(std::memory_order_acquire);
    if (cap != 0) return cap;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = z_order_.rbegin(); it != z_order_.rend(); ++it) {
        auto wit = windows_.find(*it);
        if (wit == windows_.end() || !wit->second || !wit->second->visible) continue;
        const auto& w = *wit->second;
        if (logical_x >= w.x && logical_x < w.x + w.w && logical_y >= w.y && logical_y < w.y + w.h) {
            return w.hwnd;
        }
    }
    return focus_hwnd_.load(std::memory_order_acquire);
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
                                                  WinMsg64* out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(mu_);
    // Priority 4a: synthesized WM_PAINT
    for (auto& kv : windows_) {
        auto& w = kv.second;
        if (!w || w->owner_tid != tid || !w->visible || !w->needs_paint) continue;
        WinMsg64 synth{};
        synth.hwnd = w->hwnd;
        synth.message = kWmPaint;
        if (matches_filter(synth, f_hwnd, lo, hi)) {
            w->needs_paint = false;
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
            t.next_fire = now + std::chrono::milliseconds(t.interval_ms);
            *out = synth;
            return true;
        }
    }
    return false;
}

void WindowManager::notify_compositor_unlocked() {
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
    present_wakeup_cb_ = nullptr;
}

} // namespace recomp::gui
