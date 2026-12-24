#pragma once

#include "win32_input_constants.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace recomp::input {

// Compatibility names for existing IME callers. Canonical Win32 virtual-key
// values live in runtime/include/win32_input_constants.hpp.
using recomp::win32::kVkBack;
using recomp::win32::kVkReturn;
using recomp::win32::kVkShift;
using recomp::win32::kVkControl;
using recomp::win32::kVkMenu;
using recomp::win32::kVkCapital;
using recomp::win32::kVkDelete;

// IMM32 GCS_* composition flags
inline constexpr uint32_t kGcsCompStr = 0x0008u;
inline constexpr uint32_t kGcsCompAttr = 0x0010u;
inline constexpr uint32_t kGcsCursorPos = 0x0080u;
inline constexpr uint32_t kGcsResultStr = 0x0800u;

// Touch interaction mode (B.3.3 dual mode)
enum class TouchMode : uint8_t {
    DirectTouch = 0,
    VirtualTouchpad = 1,
};

struct CaretAnchorPx {
    float left_px = 0.0f;
    float top_px = 0.0f;
    float bottom_px = 0.0f;
};

struct CaretRenderState {
    uint64_t hwnd = 0;
    int32_t logical_x = 0;
    int32_t logical_y = 0;
    int32_t width = 1;
    int32_t height = 18;
    bool visible = false;
    bool has_pos = false;
};

using CaretAnchorCallback = std::function<void(const CaretAnchorPx&)>;

struct ImeHostState {
    uint64_t create_caret_calls = 0;
    uint64_t show_caret_calls = 0;
    uint64_t hide_caret_calls = 0;
    uint64_t destroy_caret_calls = 0;
    uint64_t set_caret_pos_calls = 0;
    uint64_t soft_keyboard_generation = 0;
    uint64_t caret_anchor_generation = 0;
    uint64_t imm_get_context_calls = 0;
    uint64_t imm_release_context_calls = 0;
    uint64_t imm_associate_context_calls = 0;
    uint64_t imm_associate_context_ex_calls = 0;
    uint64_t imm_set_composition_window_calls = 0;
    uint64_t imm_set_composition_font_calls = 0;
    uint64_t imm_notify_ime_calls = 0;
    uint64_t imm_get_composition_string_calls = 0;
    uint64_t load_cursor_calls = 0;
    uint64_t set_cursor_calls = 0;
    uint64_t cursor_generation = 0;
    uint32_t last_loaded_cursor = 0;
    uint32_t active_cursor_id = 0;
    CaretAnchorPx caret_anchor{};
    bool caret_visible = false;
};

// Thread-safe IME shadow composition state machine + 256B keyboard state + mouse/touch router (WP2.4 / B.3).
class ImeBridge {
public:
    static ImeBridge& instance() {
        static ImeBridge inst;
        return inst;
    }

    // ---- Android InputConnection callbacks (B.3.1 exact table) ----
    void on_set_composing_text(uint64_t focus_hwnd, const std::u16string& text, int32_t cursor_pos);
    void on_commit_text(uint64_t focus_hwnd, const std::u16string& text);
    void on_finish_composing_text(uint64_t focus_hwnd);
    void on_delete_surrounding_text(uint64_t focus_hwnd, int32_t before_len, int32_t after_len);

    // ---- Win32 IMM32 two-phase query protocol (B.3.2) ----
    // When buf_len_bytes == 0, returns exact byte count EXCLUDING trailing NUL.
    int32_t imm_get_composition_string_w(uint32_t index, void* out_buf, uint32_t buf_len_bytes) const;
    std::u16string take_result_utf16();

    // ---- Caret anchor -> Android CursorAnchorInfo (B.3.2 #3) ----
    void set_caret_anchor_callback(CaretAnchorCallback cb);
    void set_caret_pos(uint64_t hwnd, int32_t logical_x, int32_t logical_y, int32_t logical_h = 18);
    // Win32 caret lifecycle is the host-visible signal that SAI is entering text editing.
    void on_create_caret(uint64_t hwnd, int32_t width, int32_t height);
    void on_show_caret(uint64_t hwnd);
    void on_hide_caret(uint64_t hwnd);
    void on_destroy_caret();
    void note_imm_call(uint32_t which);
    void on_load_cursor(uint32_t cursor_id);
    void on_set_cursor(uint32_t cursor_id);
    ImeHostState host_state() const;
    CaretRenderState caret_render_state() const;

    // ---- 256-byte keyboard state & XT scancode lParam synthesis (B.3.3) ----
    void on_key_event(uint64_t focus_hwnd, uint32_t vk, uint8_t xt_scancode, bool is_down,
                      bool extended_key = false, uint16_t repeat_count = 1);
    int16_t get_key_state(uint32_t vk) const noexcept;
    // Mouse buttons share the GetKeyState high-bit state. Host pointer input
    // must update it so SFL menu/tracker code sees a held button during drags.
    void set_pointer_button_state(uint32_t vk, bool down) noexcept;
    void get_keyboard_state(uint8_t out_256[256]) const noexcept;

    // ---- Legacy standalone mouse/touch fixtures (WP2.4).
    // Not used by the interactive JNI path: GuestPointerDispatcher is its
    // single Host->Guest mouse-message owner.
    void set_touch_mode(TouchMode mode) noexcept { touch_mode_.store(mode, std::memory_order_release); }
    TouchMode touch_mode() const noexcept { return touch_mode_.load(std::memory_order_acquire); }

    void on_physical_mouse_move(float phys_x, float phys_y, uint32_t time_ms);
    void on_physical_mouse_button(int32_t button_id, bool is_down, float phys_x, float phys_y, uint32_t time_ms);
    void on_physical_mouse_wheel(float vscroll, float hscroll, float phys_x, float phys_y, uint32_t time_ms);
    void on_touch_event(bool is_down, bool is_up, float phys_x, float phys_y, float delta_x, float delta_y,
                        uint32_t time_ms);

    void reset_for_tests();

private:
    static int64_t pack_key_lparam(uint16_t repeat, uint8_t scancode, bool extended, bool is_up, bool prev_down) noexcept;
    static int64_t pack_xy_lparam(int32_t x, int32_t y) noexcept;

    mutable std::mutex mu_;
    bool composing_ = false;
    std::u16string comp_utf16_;
    std::u16string result_utf16_;
    int32_t cursor_pos_ = 0;

    std::array<uint8_t, 256> key_state_{};
    CaretAnchorCallback caret_cb_;

    std::atomic<TouchMode> touch_mode_{TouchMode::DirectTouch};
    float virt_cursor_x_ = 0.0f;
    float virt_cursor_y_ = 0.0f;
    uint32_t last_lbtn_down_ms_ = 0;
    int32_t last_lbtn_x_ = -9999;
    int32_t last_lbtn_y_ = -9999;

    ImeHostState host_state_{};
    uint64_t caret_hwnd_ = 0;
    int32_t caret_width_ = 1;
    int32_t caret_height_ = 18;
    int32_t caret_x_ = 0;
    int32_t caret_y_ = 0;
    bool caret_has_pos_ = false;
};

void on_ime_commit_utf16(uint32_t target_tid, uint64_t hwnd, const char16_t* text, size_t len);

} // namespace recomp::input
