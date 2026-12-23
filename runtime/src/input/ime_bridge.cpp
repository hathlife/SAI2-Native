#include "ime_bridge.hpp"
#include "user32_queue.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace recomp::input {

int64_t ImeBridge::pack_key_lparam(uint16_t repeat, uint8_t scancode, bool extended, bool is_up,
                                   bool prev_down) noexcept {
    uint32_t lp = static_cast<uint32_t>(repeat == 0 ? 1u : repeat);
    lp |= (static_cast<uint32_t>(scancode) << 16);
    if (extended) lp |= (1u << 24);
    if (prev_down) lp |= (1u << 30);
    if (is_up) lp |= (1u << 31);
    return static_cast<int64_t>(lp);
}

int64_t ImeBridge::pack_xy_lparam(int32_t x, int32_t y) noexcept {
    const uint32_t lo = static_cast<uint16_t>(static_cast<int16_t>(x));
    const uint32_t hi = static_cast<uint16_t>(static_cast<int16_t>(y));
    return static_cast<int64_t>(lo | (hi << 16));
}

void ImeBridge::on_set_composing_text(uint64_t focus_hwnd, const std::u16string& text, int32_t cursor_pos) {
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();
    if (focus_hwnd == 0) return;

    bool send_start = false;
    bool send_end = false;
    uint32_t comp_flags = kGcsCompStr | kGcsCursorPos | kGcsCompAttr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (text.empty()) {
            if (!composing_) return;
            comp_utf16_.clear();
            cursor_pos_ = 0;
            composing_ = false;
            comp_flags = kGcsCompStr;
            send_end = true;
        } else {
            if (!composing_) {
                composing_ = true;
                send_start = true;
            }
            comp_utf16_ = text;
            cursor_pos_ = (cursor_pos >= 0) ? cursor_pos : static_cast<int32_t>(text.size());
        }
    }

    auto& wm = gui::WindowManager::instance();
    if (send_start) {
        wm.post_message_hwnd(focus_hwnd, gui::kWmImeStartComposition, 0ULL, 0LL);
    }
    wm.post_message_hwnd(focus_hwnd, gui::kWmImeComposition, 0ULL, static_cast<int64_t>(comp_flags));
    if (send_end) {
        wm.post_message_hwnd(focus_hwnd, gui::kWmImeEndComposition, 0ULL, 0LL);
    }
}

void ImeBridge::on_commit_text(uint64_t focus_hwnd, const std::u16string& text) {
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();
    if (focus_hwnd == 0 || text.empty()) return;

    bool was_composing = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        was_composing = composing_;
        composing_ = false;
        comp_utf16_.clear();
        cursor_pos_ = 0;
        if (was_composing) {
            result_utf16_ = text;
        }
    }

    auto& wm = gui::WindowManager::instance();
    if (was_composing) {
        wm.post_message_hwnd(focus_hwnd, gui::kWmImeComposition, 0ULL, static_cast<int64_t>(kGcsResultStr));
        wm.post_message_hwnd(focus_hwnd, gui::kWmImeEndComposition, 0ULL, 0LL);
    } else {
        for (char16_t ch : text) {
            wm.post_message_hwnd(focus_hwnd, gui::kWmChar, static_cast<uint64_t>(ch), 1LL);
        }
    }
}

void ImeBridge::on_finish_composing_text(uint64_t focus_hwnd) {
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();
    if (focus_hwnd == 0) return;

    std::u16string pending;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!composing_) return;
        pending = std::move(comp_utf16_);
        comp_utf16_.clear();
        composing_ = false;
        cursor_pos_ = 0;
        result_utf16_ = pending;
    }

    auto& wm = gui::WindowManager::instance();
    if (!pending.empty()) {
        wm.post_message_hwnd(focus_hwnd, gui::kWmImeComposition, 0ULL, static_cast<int64_t>(kGcsResultStr));
    }
    wm.post_message_hwnd(focus_hwnd, gui::kWmImeEndComposition, 0ULL, 0LL);
}

void ImeBridge::on_delete_surrounding_text(uint64_t focus_hwnd, int32_t before_len, int32_t after_len) {
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();
    if (focus_hwnd == 0) return;

    auto& wm = gui::WindowManager::instance();
    for (int32_t i = 0; i < before_len; ++i) {
        on_key_event(focus_hwnd, kVkBack, 0x0Eu, true, false);
        // Emit WM_CHAR('\b') between KEYDOWN and KEYUP to match Win32
        // TranslateMessage: SFL text boxes consume WM_CHAR(0x08) for backspace.
        wm.post_message_hwnd(focus_hwnd, gui::kWmChar, static_cast<uint64_t>(kVkBack),
                             pack_key_lparam(1, 0x0Eu, false, false, false));
        on_key_event(focus_hwnd, kVkBack, 0x0Eu, false, false);
    }
    for (int32_t i = 0; i < after_len; ++i) {
        on_key_event(focus_hwnd, kVkDelete, 0x53u, true, true);
        on_key_event(focus_hwnd, kVkDelete, 0x53u, false, true);
    }
}

void ImeBridge::on_create_caret(uint64_t hwnd, int32_t width, int32_t height) {
    if (hwnd == 0) hwnd = gui::WindowManager::instance().get_focus();
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.create_caret_calls;
    host_state_.caret_visible = false;
    caret_hwnd_ = hwnd;
    caret_width_ = std::clamp(width <= 0 ? 1 : width, 1, 16);
    caret_height_ = std::clamp(height, 1, 256);
    caret_x_ = 0;
    caret_y_ = 0;
    caret_has_pos_ = false;
    // Entering text editing creates (or recreates) the Win32 caret. This is a
    // host-side signal only; Android's InputMethodManager is driven later by
    // the Kotlin Activity on its own UI thread.
    ++host_state_.soft_keyboard_generation;
}

void ImeBridge::on_show_caret(uint64_t hwnd) {
    if (hwnd == 0) hwnd = gui::WindowManager::instance().get_focus();
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.show_caret_calls;
    const bool was_visible = host_state_.caret_visible;
    host_state_.caret_visible = true;
    if (hwnd != 0) caret_hwnd_ = hwnd;
    if (!was_visible) ++host_state_.soft_keyboard_generation;
}

void ImeBridge::on_hide_caret(uint64_t /*hwnd*/) {
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.hide_caret_calls;
    host_state_.caret_visible = false;
}

void ImeBridge::on_destroy_caret() {
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.destroy_caret_calls;
    host_state_.caret_visible = false;
    caret_hwnd_ = 0;
    caret_width_ = 1;
    caret_x_ = 0;
    caret_y_ = 0;
    caret_has_pos_ = false;
    // Do not leave Android's CursorAnchorInfo pinned to a destroyed control.
    host_state_.caret_anchor = CaretAnchorPx{};
    ++host_state_.caret_anchor_generation;
}

ImeHostState ImeBridge::host_state() const {
    std::lock_guard<std::mutex> lk(mu_);
    return host_state_;
}

CaretRenderState ImeBridge::caret_render_state() const {
    std::lock_guard<std::mutex> lk(mu_);
    CaretRenderState out{};
    out.hwnd = caret_hwnd_;
    out.logical_x = caret_x_;
    out.logical_y = caret_y_;
    out.width = caret_width_;
    out.height = caret_height_;
    out.visible = host_state_.caret_visible;
    out.has_pos = caret_has_pos_;
    return out;
}

void ImeBridge::note_imm_call(uint32_t which) {
    std::lock_guard<std::mutex> lk(mu_);
    switch (which) {
    case 0: ++host_state_.imm_get_context_calls; break;
    case 1: ++host_state_.imm_release_context_calls; break;
    case 2: ++host_state_.imm_associate_context_calls; break;
    case 3: ++host_state_.imm_associate_context_ex_calls; break;
    case 4: ++host_state_.imm_set_composition_window_calls; break;
    case 5: ++host_state_.imm_set_composition_font_calls; break;
    case 6: ++host_state_.imm_notify_ime_calls; break;
    case 7: ++host_state_.imm_get_composition_string_calls; break;
    default: break;
    }
}

void ImeBridge::on_load_cursor(uint32_t cursor_id) {
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.load_cursor_calls;
    host_state_.last_loaded_cursor = cursor_id;
}

void ImeBridge::on_set_cursor(uint32_t cursor_id) {
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.set_cursor_calls;
    if (host_state_.active_cursor_id != cursor_id) {
        host_state_.active_cursor_id = cursor_id;
        ++host_state_.cursor_generation;
    }
}

int32_t ImeBridge::imm_get_composition_string_w(uint32_t index, void* out_buf, uint32_t buf_len_bytes) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (index == kGcsCursorPos) {
        return cursor_pos_;
    }
    if (index == kGcsCompAttr) {
        const uint32_t len = static_cast<uint32_t>(comp_utf16_.size());
        if (!out_buf || buf_len_bytes == 0u) return static_cast<int32_t>(len);
        const uint32_t n = std::min(len, buf_len_bytes);
        std::memset(out_buf, 0x00 /*ATTR_INPUT*/, n);
        return static_cast<int32_t>(n);
    }
    const std::u16string* src = nullptr;
    if (index == kGcsCompStr) src = &comp_utf16_;
    else if (index == kGcsResultStr) src = &result_utf16_;
    else return 0;

    // B.3.2 Critical Invariant #2: Win32 byte length EXCLUDES trailing NUL terminator!
    const uint32_t byte_len = static_cast<uint32_t>(src->size() * sizeof(char16_t));
    if (!out_buf || buf_len_bytes == 0u) {
        return static_cast<int32_t>(byte_len);
    }
    const uint32_t to_copy = std::min(byte_len, buf_len_bytes);
    if (to_copy > 0) {
        std::memcpy(out_buf, src->data(), to_copy);
    }
    return static_cast<int32_t>(to_copy);
}

std::u16string ImeBridge::take_result_utf16() {
    std::lock_guard<std::mutex> lk(mu_);
    std::u16string out = std::move(result_utf16_);
    result_utf16_.clear();
    return out;
}

void ImeBridge::set_caret_anchor_callback(CaretAnchorCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    caret_cb_ = std::move(cb);
}

void ImeBridge::set_caret_pos(uint64_t hwnd, int32_t logical_x, int32_t logical_y, int32_t logical_h) {
    if (hwnd == 0) hwnd = gui::WindowManager::instance().get_focus();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (hwnd == 0) hwnd = caret_hwnd_;
        if (logical_h <= 0) logical_h = caret_height_;
    }
    if (hwnd == 0) return;
    gui::WinRect win_rc{};
    gui::WindowManager::instance().get_window_rect(hwnd, &win_rc);
    const float dpi = gui::WindowManager::instance().dpi_scale();
    CaretAnchorPx anchor{};
    anchor.left_px = static_cast<float>(win_rc.left + logical_x) * dpi;
    anchor.top_px = static_cast<float>(win_rc.top + logical_y) * dpi;
    anchor.bottom_px = static_cast<float>(win_rc.top + logical_y + logical_h) * dpi;

    CaretAnchorCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++host_state_.set_caret_pos_calls;
        caret_hwnd_ = hwnd;
        caret_x_ = logical_x;
        caret_y_ = logical_y;
        caret_height_ = std::clamp(logical_h, 1, 256);
        caret_has_pos_ = true;
        host_state_.caret_anchor = anchor;
        ++host_state_.caret_anchor_generation;
        cb = caret_cb_;
    }
    if (cb) cb(anchor);
}

void ImeBridge::on_key_event(uint64_t focus_hwnd, uint32_t vk, uint8_t xt_scancode, bool is_down,
                             bool extended_key, uint16_t repeat_count) {
    if (vk >= 256u) return;
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();

    bool prev_down = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prev_down = (key_state_[vk] & 0x80u) != 0;
        if (is_down) {
            key_state_[vk] |= 0x80u;
            if (!prev_down) {
                key_state_[vk] ^= 0x01u; // Toggle bit 0 (CapsLock/NumLock/key toggle)
            }
        } else {
            key_state_[vk] &= static_cast<uint8_t>(~0x80u);
        }
    }

    if (focus_hwnd != 0) {
        const uint32_t msg = is_down ? gui::kWmKeyDown : gui::kWmKeyUp;
        const int64_t lp = pack_key_lparam(repeat_count, xt_scancode, extended_key, !is_down, prev_down);
        gui::WindowManager::instance().post_message_hwnd(focus_hwnd, msg, vk, lp);
    }
}

int16_t ImeBridge::get_key_state(uint32_t vk) const noexcept {
    if (vk >= 256u) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    const uint8_t s = key_state_[vk];
    int16_t res = 0;
    if (s & 0x80u) res = static_cast<int16_t>(res | static_cast<int16_t>(0x8000u));
    if (s & 0x01u) res = static_cast<int16_t>(res | 0x0001);
    return res;
}

void ImeBridge::set_pointer_button_state(uint32_t vk, bool down) noexcept {
    if (vk >= 256u) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (down) key_state_[vk] |= 0x80u;
    else key_state_[vk] &= static_cast<uint8_t>(~0x80u);
}

void ImeBridge::get_keyboard_state(uint8_t out_256[256]) const noexcept {
    if (!out_256) return;
    std::lock_guard<std::mutex> lk(mu_);
    std::memcpy(out_256, key_state_.data(), 256);
}

void ImeBridge::on_physical_mouse_move(float phys_x, float phys_y, uint32_t /*time_ms*/) {
    auto& wm = gui::WindowManager::instance();
    const float dpi = wm.dpi_scale();
    const int32_t lx = static_cast<int32_t>(std::lround(phys_x / dpi));
    const int32_t ly = static_cast<int32_t>(std::lround(phys_y / dpi));
    const uint64_t hwnd = wm.hit_test_window(lx, ly);
    if (hwnd == 0) return;
    gui::WinRect wr{};
    wm.get_window_rect(hwnd, &wr);
    wm.post_message_hwnd(hwnd, gui::kWmMouseMove, 0ULL, pack_xy_lparam(lx - wr.left, ly - wr.top));
}

void ImeBridge::on_physical_mouse_button(int32_t button_id, bool is_down, float phys_x, float phys_y,
                                         uint32_t time_ms) {
    auto& wm = gui::WindowManager::instance();
    const float dpi = wm.dpi_scale();
    const int32_t lx = static_cast<int32_t>(std::lround(phys_x / dpi));
    const int32_t ly = static_cast<int32_t>(std::lround(phys_y / dpi));
    const uint64_t hwnd = wm.hit_test_window(lx, ly);
    if (hwnd == 0) return;
    gui::WinRect wr{};
    wm.get_window_rect(hwnd, &wr);
    const int64_t lp = pack_xy_lparam(lx - wr.left, ly - wr.top);

    uint32_t msg = gui::kWmLButtonDown;
    if (button_id == 0) {
        if (is_down) {
            std::lock_guard<std::mutex> lk(mu_);
            const bool is_dbl = (time_ms >= last_lbtn_down_ms_) && ((time_ms - last_lbtn_down_ms_) <= 500u) &&
                                (std::abs(lx - last_lbtn_x_) <= 4) && (std::abs(ly - last_lbtn_y_) <= 4);
            last_lbtn_down_ms_ = is_dbl ? 0u : time_ms;
            last_lbtn_x_ = lx;
            last_lbtn_y_ = ly;
            msg = is_dbl ? gui::kWmLButtonDblClk : gui::kWmLButtonDown;
        } else {
            msg = gui::kWmLButtonUp;
        }
    } else if (button_id == 1) {
        msg = is_down ? gui::kWmRButtonDown : gui::kWmRButtonUp;
    } else {
        msg = is_down ? gui::kWmMButtonDown : gui::kWmMButtonUp;
    }
    wm.post_message_hwnd(hwnd, msg, 0ULL, lp);
}

void ImeBridge::on_physical_mouse_wheel(float vscroll, float hscroll, float phys_x, float phys_y,
                                        uint32_t /*time_ms*/) {
    auto& wm = gui::WindowManager::instance();
    const float dpi = wm.dpi_scale();
    const int32_t lx = static_cast<int32_t>(std::lround(phys_x / dpi));
    const int32_t ly = static_cast<int32_t>(std::lround(phys_y / dpi));
    const uint64_t hwnd = wm.hit_test_window(lx, ly);
    if (hwnd == 0) return;
    const int64_t lp = pack_xy_lparam(lx, ly);
    if (std::fabs(vscroll) > 1e-4f) {
        const int16_t delta = static_cast<int16_t>(std::lround(vscroll * 120.0f));
        const uint64_t wp = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
        wm.post_message_hwnd(hwnd, gui::kWmMouseWheel, wp, lp);
    }
    if (std::fabs(hscroll) > 1e-4f) {
        const int16_t delta = static_cast<int16_t>(std::lround(hscroll * 120.0f));
        const uint64_t wp = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
        wm.post_message_hwnd(hwnd, gui::kWmMouseHWheel, wp, lp);
    }
}

void ImeBridge::on_touch_event(bool is_down, bool is_up, float phys_x, float phys_y, float delta_x, float delta_y,
                               uint32_t time_ms) {
    if (touch_mode_.load(std::memory_order_acquire) == TouchMode::DirectTouch) {
        if (is_down) on_physical_mouse_button(0, true, phys_x, phys_y, time_ms);
        else if (is_up) on_physical_mouse_button(0, false, phys_x, phys_y, time_ms);
        else on_physical_mouse_move(phys_x, phys_y, time_ms);
        return;
    }

    // Virtual touchpad mode: relative displacement moves virtual cursor
    auto& wm = gui::WindowManager::instance();
    const float max_x = static_cast<float>(wm.get_system_metrics(gui::kSmCxScreen)) * wm.dpi_scale();
    const float max_y = static_cast<float>(wm.get_system_metrics(gui::kSmCyScreen)) * wm.dpi_scale();
    float vx = 0.0f, vy = 0.0f;
    {
        std::lock_guard<std::mutex> lk(mu_);
        virt_cursor_x_ = std::clamp(virt_cursor_x_ + delta_x, 0.0f, std::max(1.0f, max_x - 1.0f));
        virt_cursor_y_ = std::clamp(virt_cursor_y_ + delta_y, 0.0f, std::max(1.0f, max_y - 1.0f));
        vx = virt_cursor_x_;
        vy = virt_cursor_y_;
    }
    on_physical_mouse_move(vx, vy, time_ms);
}

void ImeBridge::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    composing_ = false;
    comp_utf16_.clear();
    result_utf16_.clear();
    cursor_pos_ = 0;
    host_state_ = ImeHostState{};
    caret_hwnd_ = 0;
    caret_width_ = 1;
    caret_height_ = 18;
    caret_x_ = 0;
    caret_y_ = 0;
    caret_has_pos_ = false;
    key_state_.fill(0);
    caret_cb_ = nullptr;
    touch_mode_.store(TouchMode::DirectTouch, std::memory_order_release);
    virt_cursor_x_ = 0.0f;
    virt_cursor_y_ = 0.0f;
    last_lbtn_down_ms_ = 0;
}

void on_ime_commit_utf16(uint32_t /*target_tid*/, uint64_t hwnd, const char16_t* text, size_t len) {
    if (!text || len == 0) return;
    ImeBridge::instance().on_commit_text(hwnd, std::u16string(text, len));
}

} // namespace recomp::input
