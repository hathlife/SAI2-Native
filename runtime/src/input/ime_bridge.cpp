#include "ime_bridge.hpp"
#include "user32_queue.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace recomp::input {

namespace {

using namespace recomp::win32;

inline constexpr uint8_t source_bit(KeyInputSource src) noexcept {
    return static_cast<uint8_t>(1u << static_cast<uint8_t>(src));
}

inline bool is_modifier_generic_vk(uint32_t vk) noexcept {
    return vk == kVkShift || vk == kVkControl || vk == kVkMenu;
}

inline uint32_t generic_vk_for(uint32_t vk) noexcept {
    switch (vk) {
    case kVkLShift:
    case kVkRShift:
        return kVkShift;
    case kVkLControl:
    case kVkRControl:
        return kVkControl;
    case kVkLMenu:
    case kVkRMenu:
        return kVkMenu;
    default:
        return vk;
    }
}

inline void apply_key_state_transition(std::array<uint8_t, 256>& state, uint32_t vk, bool is_down,
                                       bool prev_down) noexcept {
    if (vk >= 256u) return;
    if (is_down) {
        state[vk] |= 0x80u;
        if (!prev_down) {
            state[vk] ^= 0x01u;
        }
    } else {
        state[vk] &= static_cast<uint8_t>(~0x80u);
    }
}

} // namespace

uint8_t ImeBridge::vk_to_xt_scancode(uint32_t vk, bool& extended) noexcept {
    extended = false;
    static constexpr uint8_t kLetterScancodes[26] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
    };
    if (vk >= kVkA && vk <= kVkZ) return kLetterScancodes[vk - kVkA];
    if (vk == kVk0) return 0x0B;
    if (vk >= kVk1 && vk <= kVk9) return static_cast<uint8_t>(vk - kVk1 + 0x02);
    if (vk >= kVkF1 && vk <= kVkF10) return static_cast<uint8_t>(vk - kVkF1 + 0x3B);
    if (vk >= kVkF13 && vk <= kVkF24) return static_cast<uint8_t>(vk - kVkF13 + 0x64);
    switch (vk) {
    case kVkBack: return 0x0E;
    case kVkTab: return 0x0F;
    case kVkReturn: return 0x1C;
    case kVkShift:
    case kVkLShift: return 0x2A;
    case kVkRShift: return 0x36;
    case kVkControl:
    case kVkLControl: return 0x1D;
    case kVkRControl: extended = true; return 0x1D;
    case kVkMenu:
    case kVkLMenu: return 0x38;
    case kVkRMenu: extended = true; return 0x38;
    case kVkPause: return 0x45;
    case kVkCapital: return 0x3A;
    case kVkEscape: return 0x01;
    case kVkSpace: return 0x39;
    case kVkPrior: extended = true; return 0x49;
    case kVkNext: extended = true; return 0x51;
    case kVkEnd: extended = true; return 0x4F;
    case kVkHome: extended = true; return 0x47;
    case kVkLeft: extended = true; return 0x4B;
    case kVkUp: extended = true; return 0x48;
    case kVkRight: extended = true; return 0x4D;
    case kVkDown: extended = true; return 0x50;
    case kVkInsert: extended = true; return 0x52;
    case kVkDelete: extended = true; return 0x53;
    case kVkLWin: extended = true; return 0x5B;
    case kVkRWin: extended = true; return 0x5C;
    case kVkApps: extended = true; return 0x5D;
    case kVkNumpad0: return 0x52;
    case kVkNumpad1: return 0x4F;
    case kVkNumpad2: return 0x50;
    case kVkNumpad3: return 0x51;
    case kVkNumpad4: return 0x4B;
    case kVkNumpad5: return 0x4C;
    case kVkNumpad6: return 0x4D;
    case kVkNumpad7: return 0x47;
    case kVkNumpad8: return 0x48;
    case kVkNumpad9: return 0x49;
    case kVkMultiply: return 0x37;
    case kVkAdd: return 0x4E;
    case kVkSubtract: return 0x4A;
    case kVkDecimal: return 0x53;
    case kVkDivide: extended = true; return 0x35;
    case kVkF11: return 0x57;
    case kVkF12: return 0x58;
    case kVkNumLock: extended = true; return 0x45;
    case kVkScroll: return 0x46;
    case kVkOem1: return 0x27;
    case kVkOemPlus: return 0x0D;
    case kVkOemComma: return 0x33;
    case kVkOemMinus: return 0x0C;
    case kVkOemPeriod: return 0x34;
    case kVkOem2: return 0x35;
    case kVkOem3: return 0x29;
    case kVkOem4: return 0x1A;
    case kVkOem5: return 0x2B;
    case kVkOem6: return 0x1B;
    case kVkOem7: return 0x28;
    case kVkOem102: return 0x56;
    default: return 0;
    }
}

int64_t ImeBridge::pack_key_lparam(uint16_t repeat, uint8_t scancode, bool extended, bool is_up,
                                   bool prev_down, bool alt_context) noexcept {
    uint32_t lp = static_cast<uint32_t>(repeat == 0 ? 1u : repeat);
    lp |= (static_cast<uint32_t>(scancode) << 16);
    if (extended) lp |= (1u << 24);
    if (alt_context) lp |= (1u << 29);
    if (prev_down) lp |= (1u << 30);
    if (is_up) lp |= (1u << 31);
    return static_cast<int64_t>(lp);
}

int64_t ImeBridge::pack_xy_lparam(int32_t x, int32_t y) noexcept {
    const uint32_t lo = static_cast<uint16_t>(static_cast<int16_t>(x));
    const uint32_t hi = static_cast<uint16_t>(static_cast<int16_t>(y));
    return static_cast<int64_t>(lo | (hi << 16));
}

uint64_t ImeBridge::make_himc(uint64_t hwnd) noexcept {
    return hwnd != 0 ? (0x38000000ULL | (hwnd & 0xFFFFULL)) : 0ULL;
}

uint32_t ImeBridge::canonicalize_modifier_vk(uint32_t vk, uint8_t& specific_vk) noexcept {
    switch (vk) {
    case kVkLShift:
    case kVkRShift:
        specific_vk = static_cast<uint8_t>(vk);
        return kVkShift;
    case kVkLControl:
    case kVkRControl:
        specific_vk = static_cast<uint8_t>(vk);
        return kVkControl;
    case kVkLMenu:
    case kVkRMenu:
        specific_vk = static_cast<uint8_t>(vk);
        return kVkMenu;
    default:
        return vk;
    }
}

bool ImeBridge::is_generic_vk_held_locked(uint32_t generic_vk) const noexcept {
    if (generic_vk >= 256u) return false;
    if (generic_vk == kVkShift) {
        return (source_down_mask_[kVkShift] | source_down_mask_[kVkLShift] |
                source_down_mask_[kVkRShift]) != 0;
    }
    if (generic_vk == kVkControl) {
        return (source_down_mask_[kVkControl] | source_down_mask_[kVkLControl] |
                source_down_mask_[kVkRControl]) != 0;
    }
    if (generic_vk == kVkMenu) {
        return (source_down_mask_[kVkMenu] | source_down_mask_[kVkLMenu] |
                source_down_mask_[kVkRMenu]) != 0;
    }
    return source_down_mask_[generic_vk] != 0;
}

void ImeBridge::cancel_composition_locked(bool bump_generation) {
    const bool had_comp = composing_ || !comp_utf16_.empty() || !result_utf16_.empty();
    composing_ = false;
    composing_atomic_.store(false, std::memory_order_release);
    comp_utf16_.clear();
    result_utf16_.clear();
    cursor_pos_ = 0;
    if (bump_generation && had_comp) {
        ++host_state_.ime_cancel_generation;
    }
}

void ImeBridge::refresh_focus_ime_state_locked(uint64_t focus_hwnd) {
    last_focus_hwnd_ = focus_hwnd;
    const bool enabled = (focus_hwnd != 0) && (imm_detached_hwnds_.find(focus_hwnd) == imm_detached_hwnds_.end());
    const bool was_enabled = focused_ime_enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (was_enabled && !enabled && composing_) {
        cancel_composition_locked(/*bump_generation=*/true);
    }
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
            composing_atomic_.store(false, std::memory_order_release);
            comp_flags = kGcsCompStr;
            send_end = true;
        } else {
            if (!composing_) {
                composing_ = true;
                composing_atomic_.store(true, std::memory_order_release);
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
        composing_atomic_.store(false, std::memory_order_release);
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
        composing_atomic_.store(false, std::memory_order_release);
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

    // WM_CHAR('\b') for VK_BACK is now synthesized uniformly by Win32
    // TranslateMessage() when the message loop does not consume the key.
    for (int32_t i = 0; i < before_len; ++i) {
        on_key_event(focus_hwnd, kVkBack, 0x0Eu, true, false);
        on_key_event(focus_hwnd, kVkBack, 0x0Eu, false, false);
    }
    for (int32_t i = 0; i < after_len; ++i) {
        on_key_event(focus_hwnd, kVkDelete, 0x53u, true, true);
        on_key_event(focus_hwnd, kVkDelete, 0x53u, false, true);
    }
}

uint64_t ImeBridge::imm_get_context(uint64_t hwnd) {
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.imm_get_context_calls;
    if (hwnd == 0 || imm_detached_hwnds_.find(hwnd) != imm_detached_hwnds_.end()) {
        return 0ULL;
    }
    return make_himc(hwnd);
}

uint64_t ImeBridge::imm_associate_context(uint64_t hwnd, uint64_t himc) {
    const uint64_t focus = gui::WindowManager::instance().get_focus();
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.imm_associate_context_calls;
    if (hwnd == 0) return 0ULL;
    const bool was_enabled = (imm_detached_hwnds_.find(hwnd) == imm_detached_hwnds_.end());
    const uint64_t prev = was_enabled ? make_himc(hwnd) : 0ULL;
    if (himc == 0) {
        imm_detached_hwnds_.insert(hwnd);
    } else {
        imm_detached_hwnds_.erase(hwnd);
    }
    refresh_focus_ime_state_locked(focus != 0 ? focus : last_focus_hwnd_);
    return prev;
}

bool ImeBridge::imm_associate_context_ex(uint64_t hwnd, uint64_t himc, uint32_t flags) {
    const uint64_t focus = gui::WindowManager::instance().get_focus();
    std::lock_guard<std::mutex> lk(mu_);
    ++host_state_.imm_associate_context_ex_calls;
    if (hwnd == 0) return false;
    if ((flags & kIaceDefault) != 0u || himc != 0) {
        imm_detached_hwnds_.erase(hwnd);
    } else {
        imm_detached_hwnds_.insert(hwnd);
    }
    refresh_focus_ime_state_locked(focus != 0 ? focus : last_focus_hwnd_);
    return true;
}

bool ImeBridge::imm_notify_ime(uint64_t /*himc*/, uint32_t action, uint32_t index, uint32_t /*value*/) {
    bool finish_now = false;
    uint64_t target = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++host_state_.imm_notify_ime_calls;
        if (action == kNiCompositionStr) {
            if (index == kCpsCancel) {
                // Always bump cancel generation on explicit CPS_CANCEL so Android's
                // IME discards any pending preedit even if native state already cleared.
                cancel_composition_locked(/*bump_generation=*/false);
                ++host_state_.ime_cancel_generation;
            } else if (index == kCpsComplete && composing_) {
                finish_now = true;
                target = last_focus_hwnd_;
            }
        }
    }
    if (finish_now) {
        on_finish_composing_text(target);
    }
    return true;
}

bool ImeBridge::is_hwnd_ime_enabled(uint64_t hwnd) const noexcept {
    if (hwnd == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    return imm_detached_hwnds_.find(hwnd) == imm_detached_hwnds_.end();
}

void ImeBridge::on_focus_changed(uint64_t new_focus_hwnd) {
    std::lock_guard<std::mutex> lk(mu_);
    refresh_focus_ime_state_locked(new_focus_hwnd);
}

void ImeBridge::forget_window(uint64_t hwnd) {
    if (hwnd == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    imm_detached_hwnds_.erase(hwnd);
    if (last_focus_hwnd_ == hwnd) {
        refresh_focus_ime_state_locked(0ULL);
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
    // the Kotlin Activity on its own UI thread (and suppressed when an external
    // physical keyboard is connected).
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

void ImeBridge::clear_result_utf16() {
    std::lock_guard<std::mutex> lk(mu_);
    result_utf16_.clear();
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
    on_sourced_key_event(KeyInputSource::Synthetic, focus_hwnd, vk, xt_scancode, is_down,
                         extended_key, repeat_count);
}

void ImeBridge::on_sourced_key_event(KeyInputSource source, uint64_t focus_hwnd, uint32_t vk,
                                     uint8_t xt_scancode, bool is_down, bool extended_key,
                                     uint16_t repeat_count) {
    if (vk == 0 || vk >= 256u) return;
    if (focus_hwnd == 0) focus_hwnd = gui::WindowManager::instance().get_focus();

    uint8_t specific_vk = 0;
    const uint32_t generic_vk = canonicalize_modifier_vk(vk, specific_vk);
    const uint32_t tracked_vk = specific_vk != 0 ? specific_vk : generic_vk;
    const uint8_t sbit = source_bit(source);

    bool auto_ext = false;
    if (xt_scancode == 0) {
        xt_scancode = vk_to_xt_scancode(tracked_vk, auto_ext);
        extended_key = extended_key || auto_ext;
    }

    bool prev_down = false;
    bool emit_message = true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prev_down = (async_key_state_[generic_vk] & 0x80u) != 0;
        if (is_down) {
            source_down_mask_[tracked_vk] |= sbit;
            if (specific_vk != 0) {
                const bool spec_prev = (async_key_state_[specific_vk] & 0x80u) != 0;
                apply_key_state_transition(async_key_state_, specific_vk, true, spec_prev);
                apply_key_state_transition(queue_key_state_, specific_vk, true, spec_prev);
            }
            apply_key_state_transition(async_key_state_, generic_vk, true, prev_down);
            apply_key_state_transition(queue_key_state_, generic_vk, true, prev_down);
        } else {
            source_down_mask_[tracked_vk] &= static_cast<uint8_t>(~sbit);
            if (specific_vk != 0 && source_down_mask_[specific_vk] == 0) {
                apply_key_state_transition(async_key_state_, specific_vk, false, true);
                apply_key_state_transition(queue_key_state_, specific_vk, false, true);
            }
            if (is_generic_vk_held_locked(generic_vk)) {
                emit_message = false;
            } else {
                apply_key_state_transition(async_key_state_, generic_vk, false, prev_down);
                apply_key_state_transition(queue_key_state_, generic_vk, false, prev_down);
            }
        }
    }

    if (emit_message && focus_hwnd != 0) {
        const uint32_t msg = is_down ? gui::kWmKeyDown : gui::kWmKeyUp;
        const int64_t lp = pack_key_lparam(repeat_count, xt_scancode, extended_key, !is_down, prev_down);
        gui::WindowManager::instance().post_key_message(
            focus_hwnd, msg, generic_vk, lp, /*sync_key_state_on_dequeue=*/false, specific_vk, 0u);
    }
}

bool ImeBridge::dispatch_hardware_single_key(uint64_t target_hwnd, uint32_t vk, uint8_t specific_vk,
                                             uint8_t xt_scancode, bool is_down, bool extended_key,
                                             uint16_t repeat_count, uint32_t unicode_char) {
    if (vk == 0 || vk >= 256u) return false;
    const uint32_t generic_vk = canonicalize_modifier_vk(vk, specific_vk);
    const uint32_t tracked_vk = specific_vk != 0 ? specific_vk : generic_vk;
    const uint8_t hw_bit = source_bit(KeyInputSource::Hardware);

    bool auto_ext = false;
    if (xt_scancode == 0) {
        xt_scancode = vk_to_xt_scancode(tracked_vk, auto_ext);
        extended_key = extended_key || auto_ext;
    }

    bool prev_down = false;
    bool emit_message = true;
    uint32_t msg = is_down ? gui::kWmKeyDown : gui::kWmKeyUp;
    bool alt_context = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool alt_was_down = (async_key_state_[kVkMenu] & 0x80u) != 0;
        const bool ctrl_down = (async_key_state_[kVkControl] & 0x80u) != 0;
        prev_down = (async_key_state_[generic_vk] & 0x80u) != 0;

        if (is_down) {
            source_down_mask_[tracked_vk] |= hw_bit;
            if (specific_vk != 0) {
                const bool spec_prev = (async_key_state_[specific_vk] & 0x80u) != 0;
                apply_key_state_transition(async_key_state_, specific_vk, true, spec_prev);
            }
            apply_key_state_transition(async_key_state_, generic_vk, true, prev_down);
        } else {
            source_down_mask_[tracked_vk] &= static_cast<uint8_t>(~hw_bit);
            if (specific_vk == 0 && is_modifier_generic_vk(generic_vk)) {
                // Generic modifier release clears both hardware L/R bits.
                if (generic_vk == kVkShift) {
                    source_down_mask_[kVkLShift] &= static_cast<uint8_t>(~hw_bit);
                    source_down_mask_[kVkRShift] &= static_cast<uint8_t>(~hw_bit);
                    if (source_down_mask_[kVkLShift] == 0) async_key_state_[kVkLShift] &= static_cast<uint8_t>(~0x80u);
                    if (source_down_mask_[kVkRShift] == 0) async_key_state_[kVkRShift] &= static_cast<uint8_t>(~0x80u);
                } else if (generic_vk == kVkControl) {
                    source_down_mask_[kVkLControl] &= static_cast<uint8_t>(~hw_bit);
                    source_down_mask_[kVkRControl] &= static_cast<uint8_t>(~hw_bit);
                    if (source_down_mask_[kVkLControl] == 0) async_key_state_[kVkLControl] &= static_cast<uint8_t>(~0x80u);
                    if (source_down_mask_[kVkRControl] == 0) async_key_state_[kVkRControl] &= static_cast<uint8_t>(~0x80u);
                } else if (generic_vk == kVkMenu) {
                    source_down_mask_[kVkLMenu] &= static_cast<uint8_t>(~hw_bit);
                    source_down_mask_[kVkRMenu] &= static_cast<uint8_t>(~hw_bit);
                    if (source_down_mask_[kVkLMenu] == 0) async_key_state_[kVkLMenu] &= static_cast<uint8_t>(~0x80u);
                    if (source_down_mask_[kVkRMenu] == 0) async_key_state_[kVkRMenu] &= static_cast<uint8_t>(~0x80u);
                }
            } else if (specific_vk != 0 && source_down_mask_[specific_vk] == 0) {
                apply_key_state_transition(async_key_state_, specific_vk, false, true);
            }
            if (is_generic_vk_held_locked(generic_vk)) {
                emit_message = false;
            } else {
                apply_key_state_transition(async_key_state_, generic_vk, false, prev_down);
            }
        }

        // Win32 WM_SYSKEYDOWN / WM_SYSKEYUP rules:
        //  - Alt pressed (without Ctrl), F10 pressed, or any key pressed while Alt
        //    is held without Ctrl uses WM_SYSKEYDOWN (0x0104).
        //  - Release while Alt is held without Ctrl (for non-Alt keys) or F10
        //    uses WM_SYSKEYUP (0x0105). Releasing Alt itself posts WM_KEYUP.
        if (is_down) {
            if (!ctrl_down && (generic_vk == kVkMenu || generic_vk == kVkF10 || alt_was_down)) {
                msg = gui::kWmSysKeyDown;
                alt_context = (generic_vk != kVkMenu) && alt_was_down;
            }
        } else {
            if (!ctrl_down && (generic_vk == kVkF10 || (alt_was_down && generic_vk != kVkMenu))) {
                msg = gui::kWmSysKeyUp;
                alt_context = (generic_vk != kVkMenu) && alt_was_down;
            }
        }
    }

    if (!emit_message) return true;

    const int64_t lp = pack_key_lparam(repeat_count, xt_scancode, extended_key, !is_down, prev_down, alt_context);
    if (target_hwnd != 0) {
        const bool posted = gui::WindowManager::instance().post_key_message(
            target_hwnd, msg, generic_vk, lp, /*sync_key_state_on_dequeue=*/true, specific_vk,
            is_down ? unicode_char : 0u);
        if (posted) return true;
    }

    // No live target window to dequeue the message: mirror into queue state directly.
    on_key_message_dequeued(msg, generic_vk, specific_vk, lp);
    return target_hwnd != 0;
}

bool ImeBridge::on_hardware_key_event(const HardwareKeyEvent& ev) {
    if (ev.vk == 0 || ev.vk >= 256u) return false;

    auto& wm = gui::WindowManager::instance();
    uint64_t target = ev.focus_hwnd != 0 ? ev.focus_hwnd : wm.get_focus();
    if (target == 0) {
        const auto vis = wm.get_visible_windows_in_z_order();
        if (!vis.empty()) target = vis.back().hwnd;
    }

    uint8_t specific_vk = ev.specific_vk;
    const uint32_t generic_vk = canonicalize_modifier_vk(ev.vk, specific_vk);

    // P2: Reconcile Hardware modifier drift against Android KeyEvent.metaState.
    // Handles modifiers held before gaining focus, or key-ups swallowed by OS
    // shortcuts (Alt+Tab, Ctrl+Space IME switch, Meta+*).
    if (ev.has_meta_sync) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ev.meta_caps_lock) {
                async_key_state_[kVkCapital] |= 0x01u;
                queue_key_state_[kVkCapital] |= 0x01u;
            } else {
                async_key_state_[kVkCapital] &= static_cast<uint8_t>(~0x01u);
                queue_key_state_[kVkCapital] &= static_cast<uint8_t>(~0x01u);
            }
            if (ev.meta_num_lock) {
                async_key_state_[kVkNumLock] |= 0x01u;
                queue_key_state_[kVkNumLock] |= 0x01u;
            } else {
                async_key_state_[kVkNumLock] &= static_cast<uint8_t>(~0x01u);
                queue_key_state_[kVkNumLock] &= static_cast<uint8_t>(~0x01u);
            }
        }
        if (!is_modifier_generic_vk(generic_vk)) {
            struct ModCheck {
                uint32_t gen_vk;
                uint8_t l_vk;
                uint8_t r_vk;
                bool meta_on;
            };
            const ModCheck mods[3] = {
                {kVkControl, static_cast<uint8_t>(kVkLControl), static_cast<uint8_t>(kVkRControl), ev.meta_ctrl},
                {kVkMenu, static_cast<uint8_t>(kVkLMenu), static_cast<uint8_t>(kVkRMenu), ev.meta_alt},
                {kVkShift, static_cast<uint8_t>(kVkLShift), static_cast<uint8_t>(kVkRShift), ev.meta_shift},
            };
            const uint8_t hw_bit = source_bit(KeyInputSource::Hardware);
            for (const auto& m : mods) {
                bool hw_held = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    hw_held = ((source_down_mask_[m.gen_vk] | source_down_mask_[m.l_vk] |
                                source_down_mask_[m.r_vk]) & hw_bit) != 0;
                }
                if (hw_held && !m.meta_on) {
                    dispatch_hardware_single_key(target, m.gen_vk, 0u, 0u, false, false, 1u, 0u);
                } else if (!hw_held && m.meta_on && ev.is_down) {
                    dispatch_hardware_single_key(target, m.gen_vk, m.l_vk, 0u, true, false, 1u, 0u);
                }
            }
        }
    }

    return dispatch_hardware_single_key(target, generic_vk, specific_vk, ev.xt_scancode,
                                        ev.is_down, ev.extended_key, ev.repeat_count, ev.unicode_char);
}

bool ImeBridge::release_all_hardware_keys(uint64_t focus_hwnd) {
    auto& wm = gui::WindowManager::instance();
    uint64_t target = focus_hwnd != 0 ? focus_hwnd : wm.get_focus();
    if (target == 0) {
        const auto vis = wm.get_visible_windows_in_z_order();
        if (!vis.empty()) target = vis.back().hwnd;
    }

    const uint8_t hw_bit = source_bit(KeyInputSource::Hardware);
    std::vector<uint32_t> held_non_mods;
    std::vector<uint32_t> held_mods;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (uint32_t vk = 1u; vk < 256u; ++vk) {
            if ((source_down_mask_[vk] & hw_bit) == 0) continue;
            const uint32_t gen = generic_vk_for(vk);
            if (is_modifier_generic_vk(gen)) {
                held_mods.push_back(vk);
            } else {
                held_non_mods.push_back(vk);
            }
        }
    }
    if (held_non_mods.empty() && held_mods.empty()) return false;

    // Release non-modifier keys first, then modifiers (matching natural Win32 chord release).
    for (uint32_t vk : held_non_mods) {
        dispatch_hardware_single_key(target, vk, 0u, 0u, false, false, 1u, 0u);
    }
    for (uint32_t vk : held_mods) {
        uint8_t spec = 0;
        const uint32_t gen = canonicalize_modifier_vk(vk, spec);
        dispatch_hardware_single_key(target, gen, spec, 0u, false, false, 1u, 0u);
    }
    return true;
}

void ImeBridge::on_key_message_dequeued(uint32_t message, uint32_t vk, uint8_t specific_vk,
                                        int64_t lparam) noexcept {
    if (vk == 0 || vk >= 256u) return;
    const bool is_down = (message == gui::kWmKeyDown || message == gui::kWmSysKeyDown);
    const bool is_up = (message == gui::kWmKeyUp || message == gui::kWmSysKeyUp);
    if (!is_down && !is_up) return;

    const bool prev_down = (lparam & (1LL << 30)) != 0;
    std::lock_guard<std::mutex> lk(mu_);
    apply_key_state_transition(queue_key_state_, vk, is_down, prev_down);
    if (specific_vk != 0) {
        apply_key_state_transition(queue_key_state_, specific_vk, is_down, prev_down);
    } else if (is_up) {
        if (vk == kVkShift) {
            queue_key_state_[kVkLShift] &= static_cast<uint8_t>(~0x80u);
            queue_key_state_[kVkRShift] &= static_cast<uint8_t>(~0x80u);
        } else if (vk == kVkControl) {
            queue_key_state_[kVkLControl] &= static_cast<uint8_t>(~0x80u);
            queue_key_state_[kVkRControl] &= static_cast<uint8_t>(~0x80u);
        } else if (vk == kVkMenu) {
            queue_key_state_[kVkLMenu] &= static_cast<uint8_t>(~0x80u);
            queue_key_state_[kVkRMenu] &= static_cast<uint8_t>(~0x80u);
        }
    }
}

int16_t ImeBridge::get_key_state(uint32_t vk) const noexcept {
    if (vk >= 256u) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    const uint8_t s = queue_key_state_[vk];
    int16_t res = 0;
    if (s & 0x80u) res = static_cast<int16_t>(res | static_cast<int16_t>(0x8000u));
    if (s & 0x01u) res = static_cast<int16_t>(res | 0x0001);
    return res;
}

int16_t ImeBridge::get_async_key_state(uint32_t vk) const noexcept {
    if (vk >= 256u) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    const uint8_t s = async_key_state_[vk];
    int16_t res = 0;
    if (s & 0x80u) res = static_cast<int16_t>(res | static_cast<int16_t>(0x8000u));
    if (s & 0x01u) res = static_cast<int16_t>(res | 0x0001);
    return res;
}

void ImeBridge::set_pointer_button_state(uint32_t vk, bool down) noexcept {
    if (vk >= 256u) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (down) {
        async_key_state_[vk] |= 0x80u;
        queue_key_state_[vk] |= 0x80u;
    } else {
        async_key_state_[vk] &= static_cast<uint8_t>(~0x80u);
        queue_key_state_[vk] &= static_cast<uint8_t>(~0x80u);
    }
}

void ImeBridge::get_keyboard_state(uint8_t out_256[256]) const noexcept {
    if (!out_256) return;
    std::lock_guard<std::mutex> lk(mu_);
    std::memcpy(out_256, queue_key_state_.data(), 256);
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
    composing_atomic_.store(false, std::memory_order_release);
    focused_ime_enabled_.store(false, std::memory_order_release);
    comp_utf16_.clear();
    result_utf16_.clear();
    cursor_pos_ = 0;
    last_focus_hwnd_ = 0;
    imm_detached_hwnds_.clear();
    host_state_ = ImeHostState{};
    caret_hwnd_ = 0;
    caret_width_ = 1;
    caret_height_ = 18;
    caret_x_ = 0;
    caret_y_ = 0;
    caret_has_pos_ = false;
    async_key_state_.fill(0);
    queue_key_state_.fill(0);
    source_down_mask_.fill(0);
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
