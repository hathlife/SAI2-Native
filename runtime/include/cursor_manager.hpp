#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace recomp::gui {

// Decoded Win32 cursor pixel kind (1bpp monochrome AND/XOR mask semantics).
enum class CursorPixel : uint8_t {
    Transparent = 0, // AND=1, XOR=0
    Black = 1,       // AND=0, XOR=0
    White = 2,       // AND=0, XOR=1
    Invert = 3,      // AND=1, XOR=1 (XOR invert in Win32)
};

// Host hardware PointerIcon presentation mode for the active Win32 cursor
// when the stylus hovers or drags over the canvas surface.
enum class PointerIconKind : int32_t {
    SystemDefault = 0, // Standard system PointerIcon.TYPE_* (e.g. TYPE_ARROW)
    HideNull = 1,      // Suppress OS cursor (PointerIcon.TYPE_NULL)
    CustomBitmap = 2,  // Decoded PE RT_CURSOR bitmap via PointerIcon.create()
};

struct CursorVariant {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t nominal_size = 0;
    int16_t hot_x = 0;
    int16_t hot_y = 0;
    bool is_argb = false;
    std::vector<uint8_t> mono_pixels;  // width * height top-down CursorPixel values
    std::vector<uint32_t> argb_pixels; // width * height top-down RGBA8888 (when is_argb)
};

struct PointerIconState {
    uint32_t generation = 0;
    uint32_t cursor_id = 0;
    PointerIconKind kind = PointerIconKind::SystemDefault;
    int32_t android_system_type = 1000; // PointerIcon.TYPE_ARROW
};

struct PointerIconBitmap {
    int32_t width = 0;
    int32_t height = 0;
    int32_t hot_x = 0;
    int32_t hot_y = 0;
    std::vector<int32_t> argb_pixels; // Android Color.argb (0xAARRGGBB) top-down
};

// Generic Win32 PE cursor resource decoder and lock-free PointerIcon state bridge.
//
// Decodes multi-DPI RT_GROUP_CURSOR (12) / RT_CURSOR (1) bitmaps directly from
// mapped PE images via ModuleManager and exports high-contrast ARGB bitmaps
// (converting 1bpp XOR strokes into crisp black+white outlined shapes) for
// Android's hardware PointerIcon layer. App-specific policies (such as hiding
// brush-circle cursors on the canvas) are injected via set_canvas_hide_cursor_predicate.
class CursorManager {
public:
    static constexpr uint32_t kIdcArrow = 0x7F00u;
    static constexpr uint32_t kIdcIbeam = 0x7F01u;
    static constexpr uint32_t kIdcWait = 0x7F02u;
    static constexpr uint32_t kIdcCross = 0x7F03u;
    static constexpr uint32_t kIdcSizeNwSe = 0x7F82u;
    static constexpr uint32_t kIdcSizeNeSw = 0x7F83u;
    static constexpr uint32_t kIdcSizeWe = 0x7F84u;
    static constexpr uint32_t kIdcSizeNs = 0x7F85u;
    static constexpr uint32_t kIdcSizeAll = 0x7F86u;
    static constexpr uint32_t kIdcNo = 0x7F88u;
    static constexpr uint32_t kIdcHand = 0x7F89u;
    static constexpr uint32_t kIdcAppStarting = 0x7F8Au;

    using CanvasHideCursorPredicate = bool (*)(uint32_t cursor_id) noexcept;
    using CursorChangedCallback = void (*)();

    static CursorManager& instance();

    // App-owned policy hook: returns true for Win32 cursor IDs that should stay
    // hidden (PointerIcon.TYPE_NULL) on the canvas (e.g. brush cursors whose
    // outline is already rendered into the canvas DIB).
    void set_canvas_hide_cursor_predicate(CanvasHideCursorPredicate pred) noexcept;

    // Host notification invoked (outside internal locks) whenever SetCursor
    // changes the active cursor ID so the host view can refresh PointerIcon
    // immediately even when the stylus is stationary (e.g. keyboard shortcuts).
    void set_cursor_changed_callback(CursorChangedCallback cb) noexcept;

    // LoadCursorW backend: decodes PE RT_GROUP_CURSOR when hinstance != 0, or
    // validates standard Win32 IDC_* IDs when hinstance == 0.
    bool load_cursor(uint64_t hinstance, uint32_t res_id);

    // SetCursor backend: sets active Win32 cursor ID (0 hides cursor per Win32),
    // publishes lock-free PointerIconState, and returns previous active cursor ID.
    uint32_t set_active_cursor(uint32_t cursor_id);

    uint32_t active_cursor_id() const noexcept {
        return static_cast<uint32_t>(packed_state_.load(std::memory_order_acquire) & 0xFFFFu);
    }

    uint32_t cursor_generation() const noexcept {
        return static_cast<uint32_t>(packed_state_.load(std::memory_order_acquire) >> 32);
    }

    // Tear-free, lock-free snapshot of the active cursor classification for the
    // canvas PointerIcon hot path (safe on Android UI thread / onResolvePointerIcon).
    PointerIconState query_canvas_pointer_state() const noexcept;

    // Export the closest DPI variant of a loaded PE cursor to Android ARGB_8888
    // pixels + clamped hotspot for PointerIcon.create(Bitmap, hotX, hotY).
    bool export_pointer_icon_argb(uint32_t cursor_id, int32_t target_px,
                                  PointerIconBitmap& out) const;

    // Pure helpers (also exercised directly by unit tests).
    static int32_t standard_cursor_to_android_type(uint32_t cursor_id) noexcept;
    static bool decode_rt_cursor_blob(const uint8_t* data, size_t size, CursorVariant& out);
    static bool render_variant_to_argb_icon(const CursorVariant& variant, PointerIconBitmap& out);

    void register_decoded_variant_for_tests(uint32_t res_id, CursorVariant variant);
    void reset_for_tests();

private:
    CursorManager() = default;

    struct CursorGroup {
        std::vector<std::shared_ptr<const CursorVariant>> variants; // sorted by width ascending
    };

    static uint64_t pack_state(uint32_t generation, uint32_t cursor_id, bool has_pe_group,
                               int32_t android_type) noexcept;
    void publish_state_locked(bool bump_generation) noexcept;
    std::shared_ptr<const CursorVariant> select_variant_locked(uint32_t cursor_id,
                                                               int32_t target_px) const;

    mutable std::mutex mu_;
    std::unordered_map<uint32_t, CursorGroup> groups_;
    std::atomic<CanvasHideCursorPredicate> canvas_hide_pred_{nullptr};
    CursorChangedCallback cursor_changed_cb_ = nullptr;

    uint32_t active_cursor_id_ = kIdcArrow;
    uint32_t generation_ = 0;
    // Last non-hidden PE custom cursor active on the canvas; used to bridge
    // transient toolbar IDC_ARROW -> canvas transitions without flashing the
    // OS default arrow before async WM_SETCURSOR arrives.
    std::atomic<uint32_t> last_custom_cursor_id_{0};
    // Packed atomic snapshot: [0..15]=cursor_id, [16]=has_pe_group, [20..31]=android_type, [32..63]=generation
    std::atomic<uint64_t> packed_state_{
        (static_cast<uint64_t>(1000u) << 20) | static_cast<uint64_t>(kIdcArrow)};
};

} // namespace recomp::gui
