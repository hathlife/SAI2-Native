#pragma once

#include "guest_heap.hpp"
#include "recomp_helpers.hpp"
#include "user32_queue.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace recomp::gui {

// Win32 GDI ROP3 codes
inline constexpr uint32_t kRopSrcCopy = 0x00CC0020u;
inline constexpr uint32_t kRopSrcInvert = 0x00660046u;
inline constexpr uint32_t kRopPatCopy = 0x00F00021u;
inline constexpr uint32_t kRopPatInvert = 0x005A0049u;
inline constexpr uint32_t kRopDstInvert = 0x00550009u;
inline constexpr uint32_t kRopBlackness = 0x00000042u;
inline constexpr uint32_t kRopWhiteness = 0x00FF0062u;

// Win32 ROP2 codes
inline constexpr int32_t kR2CopyPen = 13;
inline constexpr int32_t kR2XorPen = 7;
inline constexpr int32_t kR2Not = 6;

// Win32 BkMode
inline constexpr int32_t kBkTransparent = 1;
inline constexpr int32_t kBkOpaque = 2;

// Win32 region combine modes / return codes.
inline constexpr int32_t kRgnAnd = 1;
inline constexpr int32_t kRgnOr = 2;
inline constexpr int32_t kRgnXor = 3;
inline constexpr int32_t kRgnDiff = 4;
inline constexpr int32_t kRgnCopy = 5;
inline constexpr int32_t kRgnError = 0;
inline constexpr int32_t kRgnNull = 1;
inline constexpr int32_t kRgnSimple = 2;
inline constexpr int32_t kRgnComplex = 3;

using GdiRegionRects = std::vector<WinRect>;

// Exact Win32 BITMAPINFOHEADER (40 bytes)
struct BitmapInfoHeader {
    uint32_t biSize;
    int32_t biWidth;
    int32_t biHeight; // < 0 top-down (zero-copy BGRA8), > 0 bottom-up (row-flip sync)
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    int32_t biXPelsPerMeter;
    int32_t biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
};
static_assert(sizeof(BitmapInfoHeader) == 40);

// Exact Win32 PAINTSTRUCT (72 bytes on x64)
struct PaintStruct64 {
    uint64_t hdc;
    int32_t fErase;
    WinRect rcPaint;
    int32_t fRestore;
    int32_t fIncUpdate;
    uint8_t rgbReserved[32];
    uint32_t _pad0;
};
static_assert(sizeof(PaintStruct64) == 72);

enum class GdiObjKind : uint8_t { Bitmap, Brush, Pen, Font };

struct GdiObject {
    ~GdiObject() noexcept;
    uint64_t handle = 0;
    GdiObjKind kind = GdiObjKind::Bitmap;

    // Brush / Pen properties (Win32 COLORREF = 0x00BBGGRR)
    uint32_t colorref = 0;
    int32_t pen_width = 1;
    int32_t pen_style = 0;

    // Font properties
    std::string font_family_utf8;
    int32_t font_height_px = 16;
    int32_t font_weight = 400;
    bool font_italic = false;

    // DIBSection / Bitmap properties (guest_bits MUST satisfy (va >> 39) == 0!)
    int32_t width = 0;
    int32_t height = 0; // Always positive magnitude
    bool top_down = true;
    int32_t stride_bytes = 0;
    uint8_t* guest_bits = nullptr;     // Low-39-bit no-TBI Guest-visible pixel buffer
    std::vector<uint8_t> topdown_mirror; // Used ONLY when !top_down (biHeight > 0)
    bool guest_dirty = false;
    bool compositor_dirty = false;
    bool has_pixels = false;
    bool has_client_pixels = false;
    bool has_nc_pixels = false;
    bool client_paint_completed = false;
    bool has_full_paint = false;
    int32_t client_left = 0;
    int32_t client_top = 0;
    // Geometry version of a window surface. When the outer size changes, the
    // old surface no longer matches the new window bounds and must not be
    // composited. The replacement starts clean (has_pixels = false) until the
    // Guest repaints the new geometry.
    uint64_t geometry_generation = 0;

    uint8_t* topdown_pixels() noexcept {
        return top_down ? guest_bits : (topdown_mirror.empty() ? nullptr : topdown_mirror.data());
    }
    const uint8_t* topdown_pixels() const noexcept {
        return top_down ? guest_bits : (topdown_mirror.empty() ? nullptr : topdown_mirror.data());
    }
    void sync_guest_to_compositor() noexcept;
    void sync_compositor_to_guest() noexcept;
};

struct GdiDcState {
    uint64_t selected_bitmap = 0;
    uint64_t selected_brush = 0;
    uint64_t selected_pen = 0;
    uint64_t selected_font = 0;
    uint32_t bk_color = 0x00FFFFFFu;
    uint32_t text_color = 0x00000000u;
    int32_t bk_mode = kBkOpaque;
    int32_t rop2 = kR2CopyPen;
    int32_t viewport_org_x = 0;
    int32_t viewport_org_y = 0;
    int32_t cursor_x = 0;
    int32_t cursor_y = 0;
    // Saved by SaveDC and restored by RestoreDC along with the other state.
    // Coordinates are surface coordinates; SelectClipRgn converts the
    // caller's device coordinates into this space.
    bool has_custom_clip = false;
    GdiRegionRects clip_region;
};

struct GdiDc {
    uint64_t hdc = 0;
    uint64_t hwnd = 0; // Non-zero for window DCs, 0 for memory DCs
    GdiDcState state{};
    std::vector<GdiDcState> saved_states;
    // Device-space origin of this DC inside the shared window surface
    // (client.left/top for client DCs, 0/0 for GetWindowDC and memory DCs).
    // Kept separate from clip_left/clip_top so BeginPaint partial-rect clipping
    // never shifts SelectClipRgn's device-coordinate origin.
    int32_t device_org_x = 0;
    int32_t device_org_y = 0;
    // Surface-space clip bounds. Client DCs exclude the non-client frame;
    // GetWindowDC covers the whole window surface. Memory DCs stay unbounded.
    int32_t clip_left = -0x3fffffff;
    int32_t clip_top = -0x3fffffff;
    int32_t clip_right = 0x3fffffff;
    int32_t clip_bottom = 0x3fffffff;
    // True for GetWindowDC when the window has a non-empty client area:
    // WM_NCPAINT draws frames/scrollbars without publishing an unpainted client.
    bool nonclient_only_dc = false;
    // Tracks whether a drawing primitive wrote pixels through this DC.
    bool drew_pixels = false;
};

// Rectilinear region helpers (normalized, disjoint rectangle lists).
GdiRegionRects gdi_rect_region(WinRect rect);
GdiRegionRects gdi_combine_regions(const GdiRegionRects& a, const GdiRegionRects& b, int32_t mode);
GdiRegionRects gdi_offset_region(const GdiRegionRects& region, int32_t dx, int32_t dy);
int32_t gdi_region_type(const GdiRegionRects& region) noexcept;
// XFORM values use the Win32 logical-to-device convention. Parses RGNDATA
// (RGNDATAHEADER + RECT[]) and returns an empty region for invalid input.
struct GdiXformF {
    float eM11 = 1.0f, eM12 = 0.0f, eM21 = 0.0f, eM22 = 1.0f, eDx = 0.0f, eDy = 0.0f;
};
bool gdi_region_from_rgndata(const uint8_t* data, uint32_t byte_count,
                             const GdiXformF* transform, GdiRegionRects* out_region);

// Convert Win32 COLORREF (0x00BBGGRR) -> BGRA8 little-endian uint32_t (0xFFRRGGBB in mem: B, G, R, A)
inline constexpr uint32_t colorref_to_bgra(uint32_t colorref) noexcept {
    const uint32_t r = (colorref >> 0) & 0xFFu;
    const uint32_t g = (colorref >> 8) & 0xFFu;
    const uint32_t b = (colorref >> 16) & 0xFFu;
    return (0xFFu << 24) | (r << 16) | (g << 8) | b;
}

class GdiManager {
public:
    static GdiManager& instance() {
        static GdiManager inst;
        return inst;
    }

    uint64_t create_compatible_dc(uint64_t ref_hdc = 0);
    uint64_t get_dc(uint64_t hwnd);
    uint64_t get_window_dc(uint64_t hwnd);
    bool release_dc(uint64_t hwnd, uint64_t hdc);
    bool delete_dc(uint64_t hdc);

    uint64_t begin_paint(uint64_t hwnd, PaintStruct64* out_ps);
    bool end_paint(uint64_t hwnd, const PaintStruct64* ps);

    int32_t save_dc(uint64_t hdc);
    bool restore_dc(uint64_t hdc, int32_t saved_dc);

    uint64_t create_solid_brush(uint32_t colorref);
    uint64_t create_pen(int32_t style, int32_t width, uint32_t colorref);
    uint64_t create_font_w(int32_t height_px, int32_t weight, bool italic, const char16_t* face_name);
    uint64_t create_dib_section(const BitmapInfoHeader& bmi, uint64_t* out_ppv_bits, bool zero_init = true);

    uint64_t select_object(uint64_t hdc, uint64_t hobj);
    bool delete_object(uint64_t hobj);

    void set_bk_color(uint64_t hdc, uint32_t colorref);
    void set_text_color(uint64_t hdc, uint32_t colorref);
    void set_bk_mode(uint64_t hdc, int32_t mode);
    void set_rop2(uint64_t hdc, int32_t rop2);
    void set_viewport_org(uint64_t hdc, int32_t x, int32_t y);
    bool select_clip_region(uint64_t hdc, const GdiRegionRects& region, int32_t mode);
    bool reset_clip_region(uint64_t hdc);
    bool offset_clip_region(uint64_t hdc, int32_t dx, int32_t dy);
    int32_t clip_region_type(uint64_t hdc) const;

    bool fill_rect(uint64_t hdc, const WinRect& rect, uint64_t hbrush);
    bool rectangle(uint64_t hdc, int32_t left, int32_t top, int32_t right, int32_t bottom);
    bool move_to_ex(uint64_t hdc, int32_t x, int32_t y);
    bool line_to(uint64_t hdc, int32_t x, int32_t y);
    bool bit_blt(uint64_t dst_hdc, int32_t dx, int32_t dy, int32_t w, int32_t h,
                 uint64_t src_hdc, int32_t sx, int32_t sy, uint32_t rop);
    int32_t set_dibits_to_device(uint64_t dst_hdc, int32_t x_dst, int32_t y_dst, uint32_t w, uint32_t h,
                                 int32_t x_src, int32_t y_src, uint32_t start_scan, uint32_t scan_lines,
                                 const void* bits, const BitmapInfoHeader* bmi);
    bool gdi_flush(uint64_t hbitmap = 0);

    // Text metrics + SFNT raw table reader (delegates to FontRegistry)
    bool get_text_extent_point32_w(uint64_t hdc, const char16_t* text, int32_t count, int32_t* out_cx, int32_t* out_cy);
    bool ext_text_out_w(uint64_t hdc, int32_t x, int32_t y, const char16_t* text, int32_t count,
                        const int32_t* lp_dx, const uint8_t* underline_mask = nullptr);
    uint32_t get_font_data(uint64_t hdc, uint32_t table_tag, uint32_t offset, void* out_buf, uint32_t buf_size);

    // Accessor for tests & compositor inspection
    std::shared_ptr<GdiObject> get_object(uint64_t hobj) const;
    std::shared_ptr<GdiObject> get_window_surface(uint64_t hwnd);
    std::shared_ptr<GdiObject> find_window_surface(uint64_t hwnd) const;
    // Last fully painted read-only surface for compositor fallback during resize.
    std::shared_ptr<GdiObject> find_committed_window_surface(uint64_t hwnd) const;
    void forget_window(uint64_t hwnd);

    void reset_for_tests();

private:
    std::shared_ptr<GdiObject> resolve_dc_bitmap_locked(const GdiDc& dc);
    void reclaim_retired_surfaces_locked();
    uint64_t alloc_handle_locked() noexcept {
        const uint64_t h = next_handle_;
        next_handle_ += 4ULL;
        return h;
    }

    mutable std::mutex mu_;
    uint64_t next_handle_ = 0x0000000020000100ULL;
    std::unordered_map<uint64_t, std::shared_ptr<GdiDc>> dcs_;
    std::unordered_map<uint64_t, std::shared_ptr<GdiObject>> objs_;
    std::unordered_map<uint64_t, uint64_t> hwnd_surfaces_; // hwnd -> HBITMAP
    std::unordered_map<uint64_t, std::shared_ptr<GdiObject>> hwnd_committed_surfaces_;
    std::unordered_set<uint64_t> retired_surfaces_;        // old managed surface, waiting for DC refs to drop
};

// Android display RGB parameters used to synthesize the monitor ICC profile.
struct DisplayRgbProfileParams {
    float primaries[6]{};   // Rx,Ry,Gx,Gy,Bx,By
    float white_point[2]{}; // Wx,Wy
    double gamma = 2.2;
    double a = 1.0;
    double b = 0.0;
    double c = 0.0;
    double d = 0.0;
    double e = 0.0;
    double f = 0.0;
    bool parametric = false;
};

// Builds a compact monitor-class ICC v2 RGB matrix/TRC profile from Android
// ColorSpace.Rgb parameters (Bradford-adapted to the D50 PCS).
bool build_display_rgb_icc_v2(const DisplayRgbProfileParams& params, const std::string& description,
                              std::vector<uint8_t>& out_icc);

// Generates the ICC into host_color_dir and makes it the active display profile
// reported by gdi32!GetICMProfileW and WCS. Returns the virtual Windows path.
bool install_display_rgb_color_profile(const DisplayRgbProfileParams& params, const std::string& host_color_dir,
                                       const std::string& file_name, const std::string& description,
                                       std::string* out_win_path = nullptr);

// Active display profile accessors consumed by mscms/WCS HLE.
std::string active_display_color_profile_file_name();
std::u16string active_display_color_profile_win_path();
struct DisplayColorProfileState {
    std::string file_name;
    std::u16string win_path;
};
DisplayColorProfileState snapshot_active_display_color_profile();
void restore_active_display_color_profile(const DisplayColorProfileState& state);

// Lightweight GDI32!GetICMProfileW + mscms.dll stubs (WP2.2: SAI 2 color profile path queries)
bool hle_GetICMProfileW(uint64_t hdc, uint32_t* inout_chars, char16_t* out_path);
uint64_t hle_mscms_OpenColorProfileW(const void* profile_desc, uint32_t desired_access,
                                     uint32_t share_mode, uint32_t creation_mode);
bool hle_mscms_CloseColorProfile(uint64_t hprofile);
bool hle_mscms_GetStandardColorSpaceProfileW(uint32_t id, char16_t* out_path, uint32_t* inout_bytes);

} // namespace recomp::gui
