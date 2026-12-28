#pragma once

#include "win32_input_constants.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_set>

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

// IMM32 ImmAssociateContextEx flags
inline constexpr uint32_t kIaceDefault = 0x0010u;

// IMM32 ImmNotifyIME actions & indices
inline constexpr uint32_t kNiCompositionStr = 0x0015u;
inline constexpr uint32_t kCpsComplete = 0x0001u;
inline constexpr uint32_t kCpsCancel = 0x0004u;

// Input source tags for per-VK reference tracking so stylus shortcut chords,
// two-finger canvas pan (Space), and physical Bluetooth/USB keyboards never
// clobber each other's held state.
enum class KeyInputSource : uint8_t {
    Hardware = 0,
    Stylus = 1,
    Gesture = 2,
    Synthetic = 3,
};

// Host hardware key event passed from Android Bluetooth/USB keyboards.
struct HardwareKeyEvent {
    uint64_t focus_hwnd = 0;
    uint32_t vk = 0;            // Generic Win32 VK (VK_SHIFT/CONTROL/MENU/A-Z/OEM/...)
    uint8_t specific_vk = 0;    // Optional VK_LSHIFT/RSHIFT/LCONTROL/RCONTROL/LMENU/RMENU
    uint8_t xt_scancode = 0;    // 0 -> auto-resolve via ImeBridge::vk_to_xt_scancode
    bool is_down = false;
    bool extended_key = false;
    uint16_t repeat_count = 1;
    uint32_t unicode_char = 0;  // Host-resolved Unicode scalar for TranslateMessage
    bool has_meta_sync = false; // Reconcile Hardware Ctrl/Shift/Alt/Caps/Num against meta_*
    bool meta_shift = false;
    bool meta_ctrl = false;
    bool meta_alt = false;
    bool meta_caps_lock = false;
    bool meta_num_lock = false;
};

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
    uint64_t ime_cancel_generation = 0;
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

// Thread-safe IME shadow composition state machine + per-HWND IMM association +
// split async/queue-synced 256B keyboard state + mouse/touch router (WP2.4 / B.3).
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

    // ---- Win32 IMM32 per-HWND association & two-phase query protocol (B.3.2) ----
    // Per Win32 default, newly created HWNDs have the default HIMC attached until
    // the app detaches it with ImmAssociateContext(hwnd, 0). SAI2 detaches IME on
    // canvas/dialogs/keyc/numeric boxes and re-attaches via ImmAssociateContextEx
    // (IACE_DEFAULT) only on text edits and active canvas Text tool editing.
    uint64_t imm_get_context(uint64_t hwnd);
    uint64_t imm_associate_context(uint64_t hwnd, uint64_t himc);
    bool imm_associate_context_ex(uint64_t hwnd, uint64_t himc, uint32_t flags);
    bool imm_notify_ime(uint64_t himc, uint32_t action, uint32_t index, uint32_t value);
    bool is_hwnd_ime_enabled(uint64_t hwnd) const noexcept;
    // Lock-free snapshots safe to query from Android dispatchKeyEventPreIme().
    bool is_focused_ime_enabled() const noexcept {
        return focused_ime_enabled_.load(std::memory_order_acquire);
    }
    bool is_composing() const noexcept {
        return composing_atomic_.load(std::memory_order_acquire);
    }
    void on_focus_changed(uint64_t new_focus_hwnd);
    void forget_window(uint64_t hwnd);

    // When buf_len_bytes == 0, returns exact byte count EXCLUDING trailing NUL.
    int32_t imm_get_composition_string_w(uint32_t index, void* out_buf, uint32_t buf_len_bytes) const;
    std::u16string take_result_utf16();
    void clear_result_utf16();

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
    static uint8_t vk_to_xt_scancode(uint32_t vk, bool& extended) noexcept;
    static int64_t pack_key_lparam(uint16_t repeat, uint8_t scancode, bool extended, bool is_up,
                                   bool prev_down, bool alt_context = false) noexcept;

    // Legacy immediate key helper (updates both async and queue state immediately
    // for standalone tests / IME backspace synthesis).
    void on_key_event(uint64_t focus_hwnd, uint32_t vk, uint8_t xt_scancode, bool is_down,
                      bool extended_key = false, uint16_t repeat_count = 1);
    // Source-tagged key helper (Stylus side-button chords / two-finger Space pan).
    // Uses per-source held masks so releasing a stylus/gesture key never clears
    // a key that the physical keyboard is still holding down.
    void on_sourced_key_event(KeyInputSource source, uint64_t focus_hwnd, uint32_t vk,
                              uint8_t xt_scancode, bool is_down, bool extended_key = false,
                              uint16_t repeat_count = 1);
    // Physical Bluetooth/USB keyboard entry point:
    //  - Reconciles held Hardware modifiers against Android metaState.
    //  - Canonicalizes L/R modifiers while preserving VK_L*/R* state.
    //  - Emits WM_SYSKEYDOWN/UP (0x104/0x105) + lParam bit 29 for Alt chords / F10.
    //  - Updates async_key_state_ immediately and advances queue_key_state_ on
    //    Guest message dequeue (preventing fast-tap GetKeyState races).
    //  - Carries host unicode_char for deferred Win32 TranslateMessage().
    bool on_hardware_key_event(const HardwareKeyEvent& ev);
    // Releases every key still held by KeyInputSource::Hardware (on focus loss / pause).
    bool release_all_hardware_keys(uint64_t focus_hwnd = 0);
    // Called on the Guest thread when WindowManager::fetch_message dequeues a
    // queue-synced key message.
    void on_key_message_dequeued(uint32_t message, uint32_t vk, uint8_t specific_vk,
                                 int64_t lparam) noexcept;

    // Queue-synchronized Win32 GetKeyState (updated as Guest dequeues messages).
    int16_t get_key_state(uint32_t vk) const noexcept;
    // Live physical/host Win32 GetAsyncKeyState.
    int16_t get_async_key_state(uint32_t vk) const noexcept;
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
    static int64_t pack_xy_lparam(int32_t x, int32_t y) noexcept;
    static uint64_t make_himc(uint64_t hwnd) noexcept;
    static uint32_t canonicalize_modifier_vk(uint32_t vk, uint8_t& specific_vk) noexcept;
    bool is_generic_vk_held_locked(uint32_t generic_vk) const noexcept;
    void refresh_focus_ime_state_locked(uint64_t focus_hwnd);
    void cancel_composition_locked(bool bump_generation);
    bool dispatch_hardware_single_key(uint64_t target_hwnd, uint32_t vk, uint8_t specific_vk,
                                      uint8_t xt_scancode, bool is_down, bool extended_key,
                                      uint16_t repeat_count, uint32_t unicode_char);

    mutable std::mutex mu_;
    bool composing_ = false;
    std::atomic<bool> composing_atomic_{false};
    std::atomic<bool> focused_ime_enabled_{false};
    std::u16string comp_utf16_;
    std::u16string result_utf16_;
    int32_t cursor_pos_ = 0;
    uint64_t last_focus_hwnd_ = 0;
    std::unordered_set<uint64_t> imm_detached_hwnds_;

    std::array<uint8_t, 256> async_key_state_{};
    std::array<uint8_t, 256> queue_key_state_{};
    std::array<uint8_t, 256> source_down_mask_{};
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
