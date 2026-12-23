#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_path.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>

namespace recomp::gui {

GdiObject::~GdiObject() noexcept {
    // HBITMAP wrappers may still be in the Android compositor's shared_ptr
    // when Guest deletes the GDI handle. Only the last reference may return
    // the low-39-bit pixel storage to the Guest heap.
    if (guest_bits) {
        mem::hle_free(guest_bits);
        guest_bits = nullptr;
    }
}

void GdiObject::sync_guest_to_compositor() noexcept {
    if (top_down || !guest_bits || topdown_mirror.empty() || height <= 0 || stride_bytes <= 0) {
        guest_dirty = false;
        return;
    }
    const size_t row_bytes = static_cast<size_t>(stride_bytes);
    for (int32_t y = 0; y < height; ++y) {
        const uint8_t* src_row = guest_bits + static_cast<size_t>(height - 1 - y) * row_bytes;
        uint8_t* dst_row = topdown_mirror.data() + static_cast<size_t>(y) * row_bytes;
        std::memcpy(dst_row, src_row, row_bytes);
    }
    guest_dirty = false;
}

void GdiObject::sync_compositor_to_guest() noexcept {
    if (top_down || !guest_bits || topdown_mirror.empty() || height <= 0 || stride_bytes <= 0) {
        compositor_dirty = false;
        return;
    }
    const size_t row_bytes = static_cast<size_t>(stride_bytes);
    for (int32_t y = 0; y < height; ++y) {
        const uint8_t* src_row = topdown_mirror.data() + static_cast<size_t>(y) * row_bytes;
        uint8_t* dst_row = guest_bits + static_cast<size_t>(height - 1 - y) * row_bytes;
        std::memcpy(dst_row, src_row, row_bytes);
    }
    compositor_dirty = false;
}

namespace {

inline uint32_t apply_rop2(uint32_t dst_bgra, uint32_t pen_bgra, int32_t rop2) noexcept {
    switch (rop2) {
    case kR2XorPen:
        return (dst_bgra ^ (pen_bgra & 0x00FFFFFFu)) | 0xFF000000u;
    case kR2Not:
        return (~dst_bgra & 0x00FFFFFFu) | 0xFF000000u;
    case kR2CopyPen:
    default:
        return pen_bgra;
    }
}

struct ClipBox {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
    bool has_region = false;
    GdiRegionRects region;
};

inline ClipBox dc_clip_box(const GdiDc& dc) {
    ClipBox box{};
    box.left = dc.clip_left;
    box.top = dc.clip_top;
    box.right = dc.clip_right;
    box.bottom = dc.clip_bottom;
    if (dc.state.has_custom_clip) {
        box.has_region = true;
        box.region = dc.state.clip_region;
    }
    return box;
}

inline bool contains_pixel(const ClipBox& clip, int32_t x, int32_t y) noexcept {
    if (x < clip.left || x >= clip.right || y < clip.top || y >= clip.bottom) return false;
    if (!clip.has_region) return true;
    for (const auto& r : clip.region) {
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return true;
    }
    return false;
}

inline void put_pixel_topdown(GdiObject& bmp, int32_t x, int32_t y, uint32_t bgra, int32_t rop2,
                              const ClipBox& clip) noexcept {
    if (x < 0 || y < 0 || x >= bmp.width || y >= bmp.height || !contains_pixel(clip, x, y)) return;
    uint8_t* base = bmp.topdown_pixels();
    if (!base) return;
    auto* px = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(y) * static_cast<size_t>(bmp.stride_bytes)) + x;
    *px = apply_rop2(*px, bgra, rop2);
}

} // namespace

GdiRegionRects gdi_rect_region(WinRect rect) {
    if (rect.right < rect.left) std::swap(rect.left, rect.right);
    if (rect.bottom < rect.top) std::swap(rect.top, rect.bottom);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return {};
    return GdiRegionRects{rect};
}

int32_t gdi_region_type(const GdiRegionRects& region) noexcept {
    if (region.empty()) return kRgnNull;
    return region.size() == 1 ? kRgnSimple : kRgnComplex;
}

GdiRegionRects gdi_combine_regions(const GdiRegionRects& a, const GdiRegionRects& b, int32_t mode) {
    if (mode < kRgnAnd || mode > kRgnCopy) return {};
    if (mode == kRgnCopy) return a;
    std::vector<int32_t> xs;
    std::vector<int32_t> ys;
    xs.reserve((a.size() + b.size()) * 2u);
    ys.reserve((a.size() + b.size()) * 2u);
    for (const auto& r : a) {
        if (r.right <= r.left || r.bottom <= r.top) continue;
        xs.push_back(r.left); xs.push_back(r.right);
        ys.push_back(r.top); ys.push_back(r.bottom);
    }
    for (const auto& r : b) {
        if (r.right <= r.left || r.bottom <= r.top) continue;
        xs.push_back(r.left); xs.push_back(r.right);
        ys.push_back(r.top); ys.push_back(r.bottom);
    }
    if (xs.empty() || ys.empty()) return {};
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    auto covers_cell = [](const GdiRegionRects& region, int32_t l, int32_t t, int32_t r, int32_t b) {
        for (const auto& q : region) {
            if (q.left <= l && q.right >= r && q.top <= t && q.bottom >= b) return true;
        }
        return false;
    };
    GdiRegionRects out;
    auto append_run = [&](int32_t l, int32_t t, int32_t r, int32_t b) {
        // Merge with the previous scan band when the x-span is identical.
        for (auto& q : out) {
            if (q.left == l && q.right == r && q.bottom == t) {
                q.bottom = b;
                return;
            }
        }
        out.push_back(WinRect{l, t, r, b});
    };
    for (size_t j = 0; j + 1 < ys.size(); ++j) {
        int32_t run_start = -1;
        for (size_t i = 0; i + 1 < xs.size(); ++i) {
            const bool ina = covers_cell(a, xs[i], ys[j], xs[i + 1], ys[j + 1]);
            const bool inb = covers_cell(b, xs[i], ys[j], xs[i + 1], ys[j + 1]);
            bool on = false;
            switch (mode) {
            case kRgnAnd: on = ina && inb; break;
            case kRgnOr: on = ina || inb; break;
            case kRgnXor: on = ina != inb; break;
            case kRgnDiff: on = ina && !inb; break;
            default: break;
            }
            if (on && run_start < 0) run_start = static_cast<int32_t>(i);
            if (!on && run_start >= 0) {
                append_run(xs[static_cast<size_t>(run_start)], ys[j], xs[i], ys[j + 1]);
                run_start = -1;
            }
        }
        if (run_start >= 0) {
            append_run(xs[static_cast<size_t>(run_start)], ys[j], xs.back(), ys[j + 1]);
        }
    }
    return out;
}

GdiRegionRects gdi_offset_region(const GdiRegionRects& region, int32_t dx, int32_t dy) {
    GdiRegionRects out = region;
    for (auto& r : out) {
        r.left += dx; r.right += dx;
        r.top += dy; r.bottom += dy;
    }
    return out;
}

bool gdi_region_from_rgndata(const uint8_t* data, uint32_t byte_count,
                             const GdiXformF* transform, GdiRegionRects* out_region) {
    if (!data || !out_region || byte_count < 32u) return false;
    auto read_u32 = [&](size_t off) {
        uint32_t v = 0;
        std::memcpy(&v, data + off, sizeof(v));
        return v;
    };
    const uint32_t header_size = read_u32(0);
    const uint32_t region_type = read_u32(4);
    const uint32_t rect_count = read_u32(8);
    const uint32_t rect_bytes_in_data = read_u32(12);
    constexpr uint32_t kRdhRectangles = 1u;
    if (header_size < 32u || header_size > byte_count || region_type != kRdhRectangles ||
        rect_count > 65536u) return false;
    const uint64_t rect_bytes = static_cast<uint64_t>(rect_count) * 16u;
    if (rect_count != 0 && rect_bytes_in_data < rect_bytes) return false;
    if (rect_bytes_in_data > static_cast<uint64_t>(byte_count - header_size)) return false;
    if (rect_bytes > static_cast<uint64_t>(byte_count - header_size)) return false;
    if (transform) {
        const float values[6] = {transform->eM11, transform->eM12, transform->eM21,
                                 transform->eM22, transform->eDx, transform->eDy};
        for (float v : values) if (!std::isfinite(v)) return false;
    }
    GdiRegionRects result;
    for (uint32_t i = 0; i < rect_count; ++i) {
        int32_t src[4]{};
        std::memcpy(src, data + header_size + static_cast<size_t>(i) * 16u, 16u);
        // With no world transform the source rectangle itself is the region.
        // Initializing max from the left/top collapsed every rectangle to 0x0.
        double min_x = src[0], max_x = src[2], min_y = src[1], max_y = src[3];
        if (transform) {
            double xs[4], ys[4];
            const double corners[4][2] = {{static_cast<double>(src[0]), static_cast<double>(src[1])},
                                          {static_cast<double>(src[2]), static_cast<double>(src[1])},
                                          {static_cast<double>(src[2]), static_cast<double>(src[3])},
                                          {static_cast<double>(src[0]), static_cast<double>(src[3])}};
            for (int c = 0; c < 4; ++c) {
                const double x = corners[c][0], y = corners[c][1];
                xs[c] = x * transform->eM11 + y * transform->eM21 + transform->eDx;
                ys[c] = x * transform->eM12 + y * transform->eM22 + transform->eDy;
                if (!std::isfinite(xs[c]) || !std::isfinite(ys[c])) return false;
            }
            min_x = *std::min_element(xs, xs + 4);
            max_x = *std::max_element(xs, xs + 4);
            min_y = *std::min_element(ys, ys + 4);
            max_y = *std::max_element(ys, ys + 4);
        }
        if (min_x < -2147483648.0 || max_x > 2147483647.0 ||
            min_y < -2147483648.0 || max_y > 2147483647.0) return false;
        const WinRect transformed{static_cast<int32_t>(std::floor(min_x)),
                                  static_cast<int32_t>(std::floor(min_y)),
                                  static_cast<int32_t>(std::ceil(max_x)),
                                  static_cast<int32_t>(std::ceil(max_y))};
        // RGNDATA rectangles are already disjoint; normalize and union to
        // maintain the rectilinear region invariant.
        result = gdi_combine_regions(result, gdi_rect_region(transformed), kRgnOr);
    }
    *out_region = std::move(result);
    return true;
}

uint64_t GdiManager::create_compatible_dc(uint64_t /*ref_hdc*/) {
    std::lock_guard<std::mutex> lk(mu_);
    auto ensure_stock = [&](uint64_t h, GdiObjKind kind) {
        if (objs_.find(h) == objs_.end()) {
            auto o = std::make_shared<GdiObject>();
            o->handle = h;
            o->kind = kind;
            o->colorref = (kind == GdiObjKind::Brush) ? 0x00FFFFFFu : 0x00000000u;
            o->font_family_utf8 = "Tahoma";
            o->font_height_px = 14;
            o->font_weight = 400;
            objs_[h] = o;
        }
    };
    ensure_stock(0x35000001ULL, GdiObjKind::Font);
    ensure_stock(0x35000002ULL, GdiObjKind::Brush);
    ensure_stock(0x35000003ULL, GdiObjKind::Pen);
    ensure_stock(0x35000004ULL, GdiObjKind::Bitmap);
    auto dc = std::make_shared<GdiDc>();
    dc->hdc = alloc_handle_locked();
    dc->state.selected_font = 0x35000001ULL;
    dc->state.selected_brush = 0x35000002ULL;
    dc->state.selected_pen = 0x35000003ULL;
    dc->state.selected_bitmap = 0x35000004ULL;
    dcs_[dc->hdc] = dc;
    return dc->hdc;
}

std::shared_ptr<GdiObject> GdiManager::get_window_surface(uint64_t hwnd) {
    // One window DIB covers the entire outer window. Client DCs translate by
    // the WM_NCCALCSIZE inset; GetWindowDC paints the frame in the same DIB.
    int32_t w = 0, h = 0, client_left = 0, client_top = 0;
    uint64_t geometry_generation = 0;
    if (!WindowManager::instance().get_window_surface_info(
            hwnd, &w, &h, &client_left, &client_top, &geometry_generation)) {
        return nullptr;
    }
    if (w <= 0 || h <= 0) {
        // Empty windows never own a DIB. In particular SFL's 0x0 menu capture
        // helper must not paint or clear any surface while it owns capture.
        forget_window(hwnd);
        return nullptr;
    }

    uint64_t previous_handle = 0;
    std::shared_ptr<GdiObject> previous;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = hwnd_surfaces_.find(hwnd);
        if (it != hwnd_surfaces_.end()) {
            previous_handle = it->second;
            auto oit = objs_.find(previous_handle);
            if (oit != objs_.end() && oit->second) {
                if (oit->second->width == w && oit->second->height == h) {
                    oit->second->geometry_generation = geometry_generation;
                    return oit->second;
                }
                previous = oit->second;
            }
        }
    }
    BitmapInfoHeader bmi{};
    bmi.biSize = sizeof(bmi);
    bmi.biWidth = w;
    bmi.biHeight = -h; // Top-down 32bpp zero-copy BGRA8
    bmi.biPlanes = 1;
    bmi.biBitCount = 32;
    uint64_t bits_va = 0;
    const uint64_t hbmp = create_dib_section(bmi, &bits_va);
    if (hbmp == 0) return previous;
    std::shared_ptr<GdiObject> fresh;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto fit = objs_.find(hbmp);
        if (fit != objs_.end()) fresh = fit->second;
        if (fresh && fresh->topdown_pixels()) {
            fresh->client_left = std::clamp(client_left, 0, fresh->width);
            fresh->client_top = std::clamp(client_top, 0, fresh->height);
            fresh->geometry_generation = geometry_generation;
            // Initialize newly allocated surfaces to a neutral Win32 UI face
            // (COLOR_BTNFACE light gray) instead of solid black so partial
            // non-client repaints during resize never flash pitch-black blocks.
            uint8_t* dst_px = fresh->topdown_pixels();
            const size_t total_px = static_cast<size_t>(fresh->width) * static_cast<size_t>(fresh->height);
            auto* dst32 = reinterpret_cast<uint32_t*>(dst_px);
            std::fill_n(dst32, total_px, 0xFFF0F0F0u);
            fresh->has_pixels = false;
            if (previous && previous->topdown_pixels() && previous->has_pixels &&
                previous->width > 0 && previous->height > 0) {
                // Preserve visual continuity during a live resize with a
                // temporary snapshot, but never change the aspect ratio of
                // the old UI. Fit it uniformly (contain) into the new window
                // and center it over the neutral background above. The Guest
                // repaint replaces this preview with real content at the new
                // layout. Keep this nearest-neighbour preview cheap: sample
                // through a precomputed x index and copy whole uint32 pixels,
                // with the row index calculated only once per output row.
                const int32_t prev_w = previous->width;
                const int32_t prev_h = previous->height;
                int32_t scaled_w = 0, scaled_h = 0;
                if (static_cast<int64_t>(fresh->width) * prev_h <=
                    static_cast<int64_t>(fresh->height) * prev_w) {
                    // Width-limited: use the full width, letterbox vertically.
                    scaled_w = fresh->width;
                    scaled_h = static_cast<int32_t>(
                        (static_cast<int64_t>(prev_h) * fresh->width + prev_w / 2) / prev_w);
                } else {
                    // Height-limited: use the full height, pillarbox horizontally.
                    scaled_h = fresh->height;
                    scaled_w = static_cast<int32_t>(
                        (static_cast<int64_t>(prev_w) * fresh->height + prev_h / 2) / prev_h);
                }
                scaled_w = std::clamp(scaled_w, 1, fresh->width);
                scaled_h = std::clamp(scaled_h, 1, fresh->height);
                const int32_t off_x = (fresh->width - scaled_w) / 2;
                const int32_t off_y = (fresh->height - scaled_h) / 2;
                std::vector<int32_t> x_index(static_cast<size_t>(scaled_w));
                for (int32_t x = 0; x < scaled_w; ++x) {
                    x_index[static_cast<size_t>(x)] = static_cast<int32_t>(
                        (static_cast<int64_t>(x) * prev_w + scaled_w / 2) / scaled_w);
                }
                const uint32_t* src32 = reinterpret_cast<const uint32_t*>(previous->topdown_pixels());
                const size_t src_stride_px = static_cast<size_t>(previous->stride_bytes) / 4u;
                const size_t dst_stride_px = static_cast<size_t>(fresh->stride_bytes) / 4u;
                for (int32_t y = 0; y < scaled_h; ++y) {
                    const int32_t sy = static_cast<int32_t>(
                        (static_cast<int64_t>(y) * prev_h + scaled_h / 2) / scaled_h);
                    const uint32_t* src_row = src32 + static_cast<size_t>(sy) * src_stride_px;
                    uint32_t* dst_row = dst32 + static_cast<size_t>(off_y + y) * dst_stride_px + off_x;
                    for (int32_t x = 0; x < scaled_w; ++x) {
                        dst_row[x] = src_row[x_index[static_cast<size_t>(x)]];
                    }
                }
                fresh->has_pixels = true;
            }
        }
        // A second allocator may have installed a correctly sized surface
        // while we released mu_ to allocate. Keep that one and discard ours.
        auto current = hwnd_surfaces_.find(hwnd);
        if (current != hwnd_surfaces_.end() && current->second != previous_handle && current->second != hbmp) {
            auto cit = objs_.find(current->second);
            if (cit != objs_.end() && cit->second && cit->second->width == w && cit->second->height == h) {
                cit->second->geometry_generation = geometry_generation;
                auto discard = objs_.find(hbmp);
                if (discard != objs_.end()) objs_.erase(discard);
                return cit->second;
            }
        }
        if (current != hwnd_surfaces_.end() && current->second != previous_handle && current->second != hbmp) {
            retired_surfaces_.insert(current->second);
        }
        hwnd_surfaces_[hwnd] = hbmp;
        // Resizing replaces the cached surface. Drop the map's old reference;
        // a still-running compositor frame or window DC may still use it.
        if (previous_handle != 0 && previous_handle != hbmp) {
            retired_surfaces_.insert(previous_handle);
        }
        reclaim_retired_surfaces_locked();
    }
    return fresh;
}

std::shared_ptr<GdiObject> GdiManager::find_window_surface(uint64_t hwnd) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = hwnd_surfaces_.find(hwnd);
    if (it == hwnd_surfaces_.end()) return nullptr;
    auto oit = objs_.find(it->second);
    return (oit != objs_.end()) ? oit->second : nullptr;
}

uint64_t GdiManager::get_dc(uint64_t hwnd) {
    auto surf = get_window_surface(hwnd);
    std::lock_guard<std::mutex> lk(mu_);
    auto ensure_stock = [&](uint64_t h, GdiObjKind kind) {
        if (objs_.find(h) == objs_.end()) {
            auto o = std::make_shared<GdiObject>();
            o->handle = h;
            o->kind = kind;
            o->colorref = (kind == GdiObjKind::Brush) ? 0x00FFFFFFu : 0x00000000u;
            o->font_family_utf8 = "Tahoma";
            o->font_height_px = 14;
            o->font_weight = 400;
            objs_[h] = o;
        }
    };
    ensure_stock(0x35000001ULL, GdiObjKind::Font);
    ensure_stock(0x35000002ULL, GdiObjKind::Brush);
    ensure_stock(0x35000003ULL, GdiObjKind::Pen);
    ensure_stock(0x35000004ULL, GdiObjKind::Bitmap);
    auto dc = std::make_shared<GdiDc>();
    dc->hdc = alloc_handle_locked();
    dc->hwnd = hwnd;
    dc->state.selected_bitmap = surf ? surf->handle : 0x35000004ULL;
    dc->state.selected_font = 0x35000001ULL;
    dc->state.selected_brush = 0x35000002ULL;
    dc->state.selected_pen = 0x35000003ULL;
    WinRect client{};
    if (WindowManager::instance().get_client_bounds(hwnd, &client)) {
        dc->state.viewport_org_x = client.left;
        dc->state.viewport_org_y = client.top;
        dc->clip_left = client.left;
        dc->clip_top = client.top;
        dc->clip_right = client.right;
        dc->clip_bottom = client.bottom;
    }
    dcs_[dc->hdc] = dc;
    return dc->hdc;
}

uint64_t GdiManager::get_window_dc(uint64_t hwnd) {
    WinRect wr{};
    WindowManager::instance().get_window_rect(hwnd, &wr);
    const uint64_t hdc = get_dc(hwnd);
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it != dcs_.end() && it->second) {
        it->second->state.viewport_org_x = 0;
        it->second->state.viewport_org_y = 0;
        it->second->clip_left = 0;
        it->second->clip_top = 0;
        it->second->clip_right = wr.right - wr.left;
        it->second->clip_bottom = wr.bottom - wr.top;
    }
    return hdc;
}

void GdiManager::forget_window(uint64_t hwnd) {
    uint64_t hbmp = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = dcs_.begin(); it != dcs_.end();) {
            if (it->second && it->second->hwnd == hwnd) it = dcs_.erase(it);
            else ++it;
        }
        auto it = hwnd_surfaces_.find(hwnd);
        if (it != hwnd_surfaces_.end()) {
            hbmp = it->second;
            hwnd_surfaces_.erase(it);
            retired_surfaces_.insert(hbmp);
        }
        reclaim_retired_surfaces_locked();
    }
}

void GdiManager::reclaim_retired_surfaces_locked() {
    for (auto it = retired_surfaces_.begin(); it != retired_surfaces_.end();) {
        const uint64_t handle = *it;
        bool referenced = false;
        for (const auto& entry : dcs_) {
            const auto& dc = entry.second;
            if (!dc) continue;
            if (dc->state.selected_bitmap == handle) { referenced = true; break; }
            for (const auto& saved : dc->saved_states) {
                if (saved.selected_bitmap == handle) { referenced = true; break; }
            }
            if (referenced) break;
        }
        if (referenced) {
            ++it;
            continue;
        }
        objs_.erase(handle);
        it = retired_surfaces_.erase(it);
    }
}

bool GdiManager::release_dc(uint64_t /*hwnd*/, uint64_t hdc) {
    return delete_dc(hdc);
}

bool GdiManager::delete_dc(uint64_t hdc) {
    std::lock_guard<std::mutex> lk(mu_);
    const bool erased = dcs_.erase(hdc) > 0;
    reclaim_retired_surfaces_locked();
    return erased;
}

uint64_t GdiManager::begin_paint(uint64_t hwnd, PaintStruct64* out_ps) {
    const uint64_t hdc = get_dc(hwnd);
    const int64_t erased = hdc ? WindowManager::instance().send_message(hwnd, kWmEraseBkgnd, hdc, 0LL) : 0;
    if (out_ps) {
        std::memset(out_ps, 0, sizeof(*out_ps));
        out_ps->hdc = hdc;
        out_ps->fErase = (erased != 0) ? 0 : 1;
        WindowManager::instance().get_client_rect(hwnd, &out_ps->rcPaint);
    }
    return hdc;
}

bool GdiManager::end_paint(uint64_t hwnd, const PaintStruct64* ps) {
    if (ps && ps->hdc != 0) {
        release_dc(hwnd, ps->hdc);
    }
    WindowManager::instance().validate_rect(hwnd, ps ? &ps->rcPaint : nullptr);
    return true;
}

int32_t GdiManager::save_dc(uint64_t hdc) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return 0;
    it->second->saved_states.push_back(it->second->state);
    return static_cast<int32_t>(it->second->saved_states.size());
}

bool GdiManager::restore_dc(uint64_t hdc, int32_t saved_dc) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second || it->second->saved_states.empty()) return false;
    auto& stack = it->second->saved_states;
    size_t idx = 0;
    if (saved_dc < 0) {
        const size_t back = static_cast<size_t>(-saved_dc);
        if (back == 0 || back > stack.size()) return false;
        idx = stack.size() - back;
    } else if (saved_dc > 0) {
        idx = static_cast<size_t>(saved_dc - 1);
        if (idx >= stack.size()) return false;
    } else {
        return false;
    }
    it->second->state = stack[idx];
    stack.resize(idx);
    reclaim_retired_surfaces_locked();
    return true;
}

uint64_t GdiManager::create_solid_brush(uint32_t colorref) {
    std::lock_guard<std::mutex> lk(mu_);
    auto obj = std::make_shared<GdiObject>();
    obj->handle = alloc_handle_locked();
    obj->kind = GdiObjKind::Brush;
    obj->colorref = colorref;
    objs_[obj->handle] = obj;
    return obj->handle;
}

uint64_t GdiManager::create_pen(int32_t style, int32_t width, uint32_t colorref) {
    std::lock_guard<std::mutex> lk(mu_);
    auto obj = std::make_shared<GdiObject>();
    obj->handle = alloc_handle_locked();
    obj->kind = GdiObjKind::Pen;
    obj->pen_style = style;
    obj->pen_width = width > 0 ? width : 1;
    obj->colorref = colorref;
    objs_[obj->handle] = obj;
    return obj->handle;
}

uint64_t GdiManager::create_font_w(int32_t height_px, int32_t weight, bool italic, const char16_t* face_name) {
    std::lock_guard<std::mutex> lk(mu_);
    auto obj = std::make_shared<GdiObject>();
    obj->handle = alloc_handle_locked();
    obj->kind = GdiObjKind::Font;
    obj->font_height_px = (height_px < 0) ? -height_px : (height_px > 0 ? height_px : 16);
    obj->font_weight = weight > 0 ? weight : 400;
    obj->font_italic = italic;
    obj->font_family_utf8 = face_name ? io::utf16_to_utf8(face_name) : "Tahoma";
    objs_[obj->handle] = obj;
    return obj->handle;
}

uint64_t GdiManager::create_dib_section(const BitmapInfoHeader& bmi, uint64_t* out_ppv_bits) {
    if (bmi.biWidth <= 0 || bmi.biHeight == 0) return 0;
    const int32_t w = bmi.biWidth;
    const int32_t h = (bmi.biHeight < 0) ? -bmi.biHeight : bmi.biHeight;
    const bool top_down = (bmi.biHeight < 0);
    const int32_t stride = ((w * 4) + 3) & ~3; // 32bpp 4-byte aligned stride
    const size_t total_bytes = static_cast<size_t>(stride) * static_cast<size_t>(h);

    // B.2.2 Critical Invariant #1: pixels MUST come from low-39-bit no-TBI Guest heap!
    void* raw = mem::hle_calloc(1, total_bytes);
    if (!raw) return 0;
    const uint64_t va = reinterpret_cast<uintptr_t>(raw);
    if ((va >> kGuestVaBits) != 0) {
        mem::hle_free(raw);
        return 0;
    }

    auto obj = std::make_shared<GdiObject>();
    obj->kind = GdiObjKind::Bitmap;
    obj->width = w;
    obj->height = h;
    obj->top_down = top_down;
    obj->stride_bytes = stride;
    obj->guest_bits = static_cast<uint8_t*>(raw);
    if (!top_down) {
        // B.2.2 Critical Invariant #2: bottom-up DIB maintains top-down compositor mirror + dirty flags
        obj->topdown_mirror.assign(total_bytes, 0);
        obj->guest_dirty = true;
    }

    std::lock_guard<std::mutex> lk(mu_);
    obj->handle = alloc_handle_locked();
    objs_[obj->handle] = obj;
    if (out_ppv_bits) *out_ppv_bits = va;
    return obj->handle;
}

uint64_t GdiManager::select_object(uint64_t hdc, uint64_t hobj) {
    std::lock_guard<std::mutex> lk(mu_);
    auto dit = dcs_.find(hdc);
    auto oit = objs_.find(hobj);
    if (dit == dcs_.end() || !dit->second || oit == objs_.end() || !oit->second) return 0;
    auto& st = dit->second->state;
    uint64_t prev = 0;
    switch (oit->second->kind) {
    case GdiObjKind::Bitmap: prev = st.selected_bitmap; st.selected_bitmap = hobj; break;
    case GdiObjKind::Brush:  prev = st.selected_brush;  st.selected_brush = hobj;  break;
    case GdiObjKind::Pen:    prev = st.selected_pen;    st.selected_pen = hobj;    break;
    case GdiObjKind::Font:   prev = st.selected_font;   st.selected_font = hobj;   break;
    }
    if (oit->second->kind == GdiObjKind::Bitmap) reclaim_retired_surfaces_locked();
    return prev;
}

bool GdiManager::delete_object(uint64_t hobj) {
    if (hobj >= 0x35000001ULL && hobj <= 0x35000004ULL) return true;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = objs_.find(hobj);
    if (it == objs_.end()) return false;
    objs_.erase(it);
    return true;
}

void GdiManager::set_bk_color(uint64_t hdc, uint32_t colorref) {
    std::lock_guard<std::mutex> lk(mu_);
    if (auto it = dcs_.find(hdc); it != dcs_.end() && it->second) it->second->state.bk_color = colorref;
}
void GdiManager::set_text_color(uint64_t hdc, uint32_t colorref) {
    std::lock_guard<std::mutex> lk(mu_);
    if (auto it = dcs_.find(hdc); it != dcs_.end() && it->second) it->second->state.text_color = colorref;
}
void GdiManager::set_bk_mode(uint64_t hdc, int32_t mode) {
    std::lock_guard<std::mutex> lk(mu_);
    if (auto it = dcs_.find(hdc); it != dcs_.end() && it->second) it->second->state.bk_mode = mode;
}
void GdiManager::set_rop2(uint64_t hdc, int32_t rop2) {
    std::lock_guard<std::mutex> lk(mu_);
    if (auto it = dcs_.find(hdc); it != dcs_.end() && it->second) it->second->state.rop2 = rop2;
}
void GdiManager::set_viewport_org(uint64_t hdc, int32_t x, int32_t y) {
    std::lock_guard<std::mutex> lk(mu_);
    if (auto it = dcs_.find(hdc); it != dcs_.end() && it->second) {
        it->second->state.viewport_org_x = x;
        it->second->state.viewport_org_y = y;
    }
}

bool GdiManager::select_clip_region(uint64_t hdc, const GdiRegionRects& region, int32_t mode) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return false;
    if (mode < kRgnAnd || mode > kRgnCopy) return false;
    auto& dc = *it->second;
    const GdiRegionRects base = gdi_rect_region(
        WinRect{dc.clip_left, dc.clip_top, dc.clip_right, dc.clip_bottom});
    // SelectClipRgn/ExtSelectClipRgn take regions in the DC's device space.
    // A client DC starts at the client origin of the shared window surface,
    // so translate into the surface coordinates used by ClipBox.
    const int32_t origin_x = dc.hwnd != 0 ? dc.clip_left : 0;
    const int32_t origin_y = dc.hwnd != 0 ? dc.clip_top : 0;
    auto& state = dc.state;
    GdiRegionRects incoming;
    for (const auto& rect : region) {
        auto normalized = gdi_rect_region(
            WinRect{rect.left + origin_x, rect.top + origin_y,
                    rect.right + origin_x, rect.bottom + origin_y});
        incoming.insert(incoming.end(), normalized.begin(), normalized.end());
    }
    GdiRegionRects result;
    if (mode == kRgnCopy) {
        result = incoming;
    } else {
        const GdiRegionRects current = state.has_custom_clip ? state.clip_region : base;
        result = gdi_combine_regions(current, incoming, mode);
    }
    state.clip_region = gdi_combine_regions(result, base, kRgnAnd);
    state.has_custom_clip = true;
    return true;
}

bool GdiManager::reset_clip_region(uint64_t hdc) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return false;
    it->second->state.has_custom_clip = false;
    it->second->state.clip_region.clear();
    return true;
}

bool GdiManager::offset_clip_region(uint64_t hdc, int32_t dx, int32_t dy) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return false;
    auto& dc = *it->second;
    const GdiRegionRects base = gdi_rect_region(
        WinRect{dc.clip_left, dc.clip_top, dc.clip_right, dc.clip_bottom});
    if (!dc.state.has_custom_clip) {
        dc.state.clip_region = base;
        dc.state.has_custom_clip = true;
    }
    dc.state.clip_region = gdi_combine_regions(gdi_offset_region(dc.state.clip_region, dx, dy), base, kRgnAnd);
    return true;
}

int32_t GdiManager::clip_region_type(uint64_t hdc) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return kRgnError;
    if (!it->second->state.has_custom_clip) return kRgnSimple;
    return gdi_region_type(it->second->state.clip_region);
}

std::shared_ptr<GdiObject> GdiManager::resolve_dc_bitmap_locked(const GdiDc& dc) {
    auto it = objs_.find(dc.state.selected_bitmap);
    return (it != objs_.end() && it->second && it->second->kind == GdiObjKind::Bitmap) ? it->second : nullptr;
}

bool GdiManager::fill_rect(uint64_t hdc, const WinRect& rect, uint64_t hbrush) {
    std::lock_guard<std::mutex> lk(mu_);
    auto dit = dcs_.find(hdc);
    if (dit == dcs_.end() || !dit->second) return false;
    auto bmp = resolve_dc_bitmap_locked(*dit->second);
    if (!bmp) return false;
    if (!bmp->top_down && bmp->guest_dirty) bmp->sync_guest_to_compositor();

    uint32_t color = 0x00FFFFFFu;
    if (auto bit = objs_.find(hbrush); bit != objs_.end() && bit->second) color = bit->second->colorref;
    const uint32_t bgra = colorref_to_bgra(color);
    const int32_t ox = dit->second->state.viewport_org_x;
    const int32_t oy = dit->second->state.viewport_org_y;
    const ClipBox clip = dc_clip_box(*dit->second);
    const int32_t x0 = std::max<int32_t>({0, clip.left, rect.left + ox});
    const int32_t y0 = std::max<int32_t>({0, clip.top, rect.top + oy});
    const int32_t x1 = std::min<int32_t>({bmp->width, clip.right, rect.right + ox});
    const int32_t y1 = std::min<int32_t>({bmp->height, clip.bottom, rect.bottom + oy});
    for (int32_t y = y0; y < y1; ++y) {
        for (int32_t x = x0; x < x1; ++x) {
            put_pixel_topdown(*bmp, x, y, bgra, kR2CopyPen, clip);
        }
    }
    bmp->has_pixels = true;
    if (!bmp->top_down) bmp->sync_compositor_to_guest();
    return true;
}

bool GdiManager::rectangle(uint64_t hdc, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    if (right <= left || bottom <= top) return true;
    std::lock_guard<std::mutex> lk(mu_);
    auto dit = dcs_.find(hdc);
    if (dit == dcs_.end() || !dit->second) return false;
    auto bmp = resolve_dc_bitmap_locked(*dit->second);
    if (!bmp) return false;
    if (!bmp->top_down && bmp->guest_dirty) bmp->sync_guest_to_compositor();

    const auto& st = dit->second->state;
    const ClipBox clip = dc_clip_box(*dit->second);
    const int32_t l = left + st.viewport_org_x;
    const int32_t t = top + st.viewport_org_y;
    const int32_t r = right + st.viewport_org_x;   // Exclusive right edge (B.2.3)
    const int32_t b = bottom + st.viewport_org_y;  // Exclusive bottom edge (B.2.3)

    // Fill interior [l+1, r-1) x [t+1, b-1) if a solid brush is selected
    if (auto bit = objs_.find(st.selected_brush); bit != objs_.end() && bit->second) {
        const uint32_t fill_bgra = colorref_to_bgra(bit->second->colorref);
        for (int32_t y = t + 1; y < b - 1; ++y) {
            for (int32_t x = l + 1; x < r - 1; ++x) {
                put_pixel_topdown(*bmp, x, y, fill_bgra, st.rop2, clip);
            }
        }
    }
    // 1px non-antialiased GDI border along [l, r-1] and [t, b-1]
    uint32_t pen_color = 0x00000000u;
    if (auto pit = objs_.find(st.selected_pen); pit != objs_.end() && pit->second) {
        pen_color = pit->second->colorref;
    }
    const uint32_t pen_bgra = colorref_to_bgra(pen_color);
    for (int32_t x = l; x < r; ++x) {
        put_pixel_topdown(*bmp, x, t, pen_bgra, st.rop2, clip);
        if (b - 1 > t) put_pixel_topdown(*bmp, x, b - 1, pen_bgra, st.rop2, clip);
    }
    for (int32_t y = t + 1; y < b - 1; ++y) {
        put_pixel_topdown(*bmp, l, y, pen_bgra, st.rop2, clip);
        if (r - 1 > l) put_pixel_topdown(*bmp, r - 1, y, pen_bgra, st.rop2, clip);
    }
    bmp->has_pixels = true;
    if (!bmp->top_down) bmp->sync_compositor_to_guest();
    return true;
}

bool GdiManager::move_to_ex(uint64_t hdc, int32_t x, int32_t y) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return false;
    it->second->state.cursor_x = x;
    it->second->state.cursor_y = y;
    return true;
}

bool GdiManager::line_to(uint64_t hdc, int32_t x1, int32_t y1) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = dcs_.find(hdc);
    if (it == dcs_.end() || !it->second) return false;
    auto bmp = resolve_dc_bitmap_locked(*it->second);
    if (!bmp) return false;
    if (!bmp->top_down && bmp->guest_dirty) bmp->sync_guest_to_compositor();

    auto& st = it->second->state;
    const ClipBox clip = dc_clip_box(*it->second);
    int32_t x0 = st.cursor_x + st.viewport_org_x;
    int32_t y0 = st.cursor_y + st.viewport_org_y;
    const int32_t ex = x1 + st.viewport_org_x;
    const int32_t ey = y1 + st.viewport_org_y;
    uint32_t pen_color = 0;
    if (auto pit = objs_.find(st.selected_pen); pit != objs_.end() && pit->second) pen_color = pit->second->colorref;
    const uint32_t bgra = colorref_to_bgra(pen_color);

    // Bresenham integer line excluding last endpoint (exact Win32 LineTo semantics)
    const int32_t dx = std::abs(ex - x0), sx = (x0 < ex) ? 1 : -1;
    const int32_t dy = -std::abs(ey - y0), sy = (y0 < ey) ? 1 : -1;
    int32_t err = dx + dy;
    while (x0 != ex || y0 != ey) {
        put_pixel_topdown(*bmp, x0, y0, bgra, st.rop2, clip);
        const int32_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    st.cursor_x = x1;
    st.cursor_y = y1;
    bmp->has_pixels = true;
    if (!bmp->top_down) bmp->sync_compositor_to_guest();
    return true;
}

bool GdiManager::bit_blt(uint64_t dst_hdc, int32_t dx, int32_t dy, int32_t w, int32_t h,
                         uint64_t src_hdc, int32_t sx, int32_t sy, uint32_t rop) {
    if (w <= 0 || h <= 0) return true;
    std::lock_guard<std::mutex> lk(mu_);
    auto d_it = dcs_.find(dst_hdc);
    if (d_it == dcs_.end() || !d_it->second) return false;
    auto dst_bmp = resolve_dc_bitmap_locked(*d_it->second);
    if (!dst_bmp) return false;
    if (!dst_bmp->top_down && dst_bmp->guest_bits) dst_bmp->sync_guest_to_compositor();

    std::shared_ptr<GdiObject> src_bmp;
    if (src_hdc != 0) {
        if (auto s_it = dcs_.find(src_hdc); s_it != dcs_.end() && s_it->second) {
            src_bmp = resolve_dc_bitmap_locked(*s_it->second);
            if (src_bmp && !src_bmp->top_down && src_bmp->guest_bits) {
                src_bmp->sync_guest_to_compositor();
            }
        }
    }

    uint32_t pat_bgra = 0xFFFFFFFFu;
    if (auto bit = objs_.find(d_it->second->state.selected_brush); bit != objs_.end() && bit->second) {
        pat_bgra = colorref_to_bgra(bit->second->colorref);
    }

    const int32_t dst_ox = dx + d_it->second->state.viewport_org_x;
    const int32_t dst_oy = dy + d_it->second->state.viewport_org_y;
    const ClipBox clip = dc_clip_box(*d_it->second);
    uint8_t* dst_base = dst_bmp->topdown_pixels();
    const uint8_t* src_base = src_bmp ? src_bmp->topdown_pixels() : nullptr;

    for (int32_t row = 0; row < h; ++row) {
        const int32_t ty = dst_oy + row;
        if (ty < 0 || ty >= dst_bmp->height || ty < clip.top || ty >= clip.bottom) continue;
        auto* dst_row = reinterpret_cast<uint32_t*>(dst_base + static_cast<size_t>(ty) * dst_bmp->stride_bytes);
        const uint32_t* src_row = nullptr;
        if (src_base && (sy + row) >= 0 && (sy + row) < src_bmp->height) {
            src_row = reinterpret_cast<const uint32_t*>(
                src_base + static_cast<size_t>(sy + row) * src_bmp->stride_bytes);
        }
        for (int32_t col = 0; col < w; ++col) {
            const int32_t tx = dst_ox + col;
            if (tx < 0 || tx >= dst_bmp->width || !contains_pixel(clip, tx, ty)) continue;
            const uint32_t d = dst_row[tx];
            uint32_t s = 0;
            if (src_row && (sx + col) >= 0 && (sx + col) < src_bmp->width) {
                s = src_row[sx + col];
            }
            uint32_t out = d;
            switch (rop) {
            case kRopSrcCopy:   out = s; break;
            case kRopSrcInvert: out = (d ^ (s & 0x00FFFFFFu)) | 0xFF000000u; break;
            case kRopPatCopy:   out = pat_bgra; break;
            case kRopPatInvert: out = (d ^ (pat_bgra & 0x00FFFFFFu)) | 0xFF000000u; break;
            case kRopDstInvert: out = (~d & 0x00FFFFFFu) | 0xFF000000u; break;
            case kRopBlackness: out = 0xFF000000u; break;
            case kRopWhiteness: out = 0xFFFFFFFFu; break;
            default:            out = s; break;
            }
            dst_row[tx] = out;
        }
    }
    dst_bmp->has_pixels = true;
    if (!dst_bmp->top_down) dst_bmp->sync_compositor_to_guest();
    return true;
}

int32_t GdiManager::set_dibits_to_device(uint64_t dst_hdc, int32_t x_dst, int32_t y_dst, uint32_t w, uint32_t h,
                                         int32_t x_src, int32_t y_src, uint32_t start_scan, uint32_t scan_lines,
                                         const void* bits, const BitmapInfoHeader* bmi) {
    if (!bits || !bmi || w == 0 || h == 0) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto d_it = dcs_.find(dst_hdc);
    if (d_it == dcs_.end() || !d_it->second) return 0;
    auto dst_bmp = resolve_dc_bitmap_locked(*d_it->second);
    if (!dst_bmp) return 0;
    if (!dst_bmp->top_down && dst_bmp->guest_bits) dst_bmp->sync_guest_to_compositor();

    const int32_t sw = bmi->biWidth;
    const int32_t sh = (bmi->biHeight < 0) ? -bmi->biHeight : bmi->biHeight;
    const bool src_top_down = (bmi->biHeight < 0);
    const uint16_t bpp = bmi->biBitCount;
    if (sw <= 0 || sh <= 0 || (bpp != 32u && bpp != 24u)) return static_cast<int32_t>(scan_lines);

    const int32_t bytes_per_px = (bpp == 32u) ? 4 : 3;
    const size_t src_stride = (static_cast<size_t>(sw) * static_cast<size_t>(bytes_per_px) + 3u) & ~3u;
    const auto* sbase = static_cast<const uint8_t*>(bits);
    uint8_t* dbase = dst_bmp->topdown_pixels();
    if (!dbase) return 0;

    const int32_t avail_lines = (scan_lines > 0) ? static_cast<int32_t>(scan_lines) : sh;
    const int32_t ox = d_it->second->state.viewport_org_x;
    const int32_t oy = d_it->second->state.viewport_org_y;
    const ClipBox clip = dc_clip_box(*d_it->second);
    int32_t copied = 0;
    for (int32_t row = 0; row < static_cast<int32_t>(h); ++row) {
        const int32_t dy = y_dst + oy + row;
        if (dy < 0 || dy >= dst_bmp->height || dy < clip.top || dy >= clip.bottom) continue;
        // Win32 SetDIBitsToDevice: ySrc is ALWAYS in lower-left coordinates even for top-down
        // (biHeight < 0) DIBs! For top-down, top scanline of the requested rect is (sh - ySrc - h).
        const int32_t mem_row = src_top_down
            ? ((sh - y_src - static_cast<int32_t>(h)) + row - static_cast<int32_t>(start_scan))
            : (y_src + static_cast<int32_t>(h) - 1 - row - static_cast<int32_t>(start_scan));
        if (mem_row < 0 || mem_row >= avail_lines) continue;
        const uint8_t* srow = sbase + static_cast<size_t>(mem_row) * src_stride;
        auto* drow = reinterpret_cast<uint32_t*>(dbase + static_cast<size_t>(dy) * static_cast<size_t>(dst_bmp->stride_bytes));
        for (int32_t col = 0; col < static_cast<int32_t>(w); ++col) {
            const int32_t dx = x_dst + ox + col;
            const int32_t sx = x_src + col;
            if (dx < 0 || dx >= dst_bmp->width || !contains_pixel(clip, dx, dy) ||
                sx < 0 || sx >= sw) continue;
            const uint8_t* sp = srow + static_cast<size_t>(sx) * static_cast<size_t>(bytes_per_px);
            drow[dx] = 0xFF000000u | (static_cast<uint32_t>(sp[2]) << 16) |
                       (static_cast<uint32_t>(sp[1]) << 8) | static_cast<uint32_t>(sp[0]);
        }
        ++copied;
    }
    dst_bmp->has_pixels = true;
    if (!dst_bmp->top_down) dst_bmp->sync_compositor_to_guest();
    return copied > 0 ? copied : static_cast<int32_t>(scan_lines);
}

bool GdiManager::gdi_flush(uint64_t hbitmap) {
    std::lock_guard<std::mutex> lk(mu_);
    if (hbitmap != 0) {
        auto it = objs_.find(hbitmap);
        if (it == objs_.end() || !it->second) return false;
        if (it->second->compositor_dirty) it->second->sync_compositor_to_guest();
        else if (it->second->guest_dirty) it->second->sync_guest_to_compositor();
        return true;
    }
    for (auto& kv : objs_) {
        if (kv.second && kv.second->kind == GdiObjKind::Bitmap) {
            if (kv.second->compositor_dirty) kv.second->sync_compositor_to_guest();
        }
    }
    return true;
}

bool GdiManager::get_text_extent_point32_w(uint64_t hdc, const char16_t* text, int32_t count,
                                           int32_t* out_cx, int32_t* out_cy) {
    std::string family = "Tahoma";
    int32_t h = 16, w = 400;
    bool italic = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto dit = dcs_.find(hdc); dit != dcs_.end() && dit->second) {
            if (auto fit = objs_.find(dit->second->state.selected_font); fit != objs_.end() && fit->second) {
                family = fit->second->font_family_utf8;
                h = fit->second->font_height_px;
                w = fit->second->font_weight;
                italic = fit->second->font_italic;
            }
        }
    }
    return FontRegistry::instance().measure_utf16(family, h, w, italic, text, count, nullptr, out_cx, out_cy);
}

bool GdiManager::ext_text_out_w(uint64_t hdc, int32_t x, int32_t y, const char16_t* text, int32_t count,
                                const int32_t* lp_dx, const uint8_t* underline_mask) {
    std::string family = "Tahoma";
    int32_t h = 16, w = 400;
    bool italic = false;
    uint32_t text_color = 0;
    std::shared_ptr<GdiObject> bmp;
    int32_t ox = 0, oy = 0;
    ClipBox clip{};
    clip.left = clip.top = -0x3fffffff;
    clip.right = clip.bottom = 0x3fffffff;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto dit = dcs_.find(hdc);
        if (dit == dcs_.end() || !dit->second) return false;
        const auto& st = dit->second->state;
        text_color = st.text_color;
        ox = st.viewport_org_x;
        oy = st.viewport_org_y;
        clip = dc_clip_box(*dit->second);
        bmp = resolve_dc_bitmap_locked(*dit->second);
        if (auto fit = objs_.find(st.selected_font); fit != objs_.end() && fit->second) {
            family = fit->second->font_family_utf8;
            h = fit->second->font_height_px;
            w = fit->second->font_weight;
            italic = fit->second->font_italic;
        }
    }
    std::vector<TextGlyphAdvance> advances;
    std::vector<RasterizedGlyph> raster_glyphs;
    int32_t cx = 0, cy = 0;
    int32_t ascender_px = std::max<int32_t>(1, h - std::max<int32_t>(1, h / 8));
    const bool native_shaped = (lp_dx == nullptr) &&
        FontRegistry::instance().rasterize_utf16(family, h, w, italic, text, count, &cx, &cy,
                                                 &raster_glyphs, &ascender_px);
    if (!native_shaped) {
        if (!FontRegistry::instance().measure_utf16(family, h, w, italic, text, count, lp_dx, &cx, &cy,
                                                    &advances)) {
            return false;
        }
    }
    // Built-in crisp 5x7 ASCII bitmap font (0x20..0x7E) for clean-room CPU text rendering
    // (upgraded to FreeType/Skia glyph bitmaps when third_party/skia prebuilts are linked).
    static constexpr uint8_t kFont5x7[95][7] = {
        {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
        {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, // '!'
        {0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}, // '"'
        {0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00}, // '#'
        {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}, // '$'
        {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, // '%'
        {0x08,0x14,0x14,0x08,0x15,0x12,0x0D}, // '&'
        {0x04,0x04,0x00,0x00,0x00,0x00,0x00}, // '''
        {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, // '('
        {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, // ')'
        {0x00,0x04,0x15,0x0E,0x15,0x04,0x00}, // '*'
        {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}, // '+'
        {0x00,0x00,0x00,0x00,0x00,0x04,0x08}, // ','
        {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, // '-'
        {0x00,0x00,0x00,0x00,0x00,0x06,0x06}, // '.'
        {0x01,0x01,0x02,0x04,0x08,0x10,0x10}, // '/'
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // '0'
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // '1'
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, // '2'
        {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}, // '3'
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // '4'
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // '5'
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // '6'
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // '7'
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // '8'
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // '9'
        {0x00,0x06,0x06,0x00,0x06,0x06,0x00}, // ':'
        {0x00,0x06,0x06,0x00,0x06,0x04,0x08}, // ';'
        {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, // '<'
        {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, // '='
        {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, // '>'
        {0x0E,0x11,0x01,0x06,0x04,0x00,0x04}, // '?'
        {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E}, // '@'
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // 'A'
        {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // 'B'
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // 'C'
        {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, // 'D'
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // 'E'
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // 'F'
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, // 'G'
        {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // 'H'
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, // 'I'
        {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, // 'J'
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // 'K'
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // 'L'
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, // 'M'
        {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, // 'N'
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, // 'O'
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // 'P'
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, // 'Q'
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // 'R'
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // 'S'
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // 'T'
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, // 'U'
        {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // 'V'
        {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, // 'W'
        {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // 'X'
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, // 'Y'
        {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, // 'Z'
        {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}, // '['
        {0x10,0x10,0x08,0x04,0x02,0x01,0x01}, // '\'
        {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}, // ']'
        {0x04,0x0A,0x11,0x00,0x00,0x00,0x00}, // '^'
        {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}, // '_'
        {0x08,0x04,0x00,0x00,0x00,0x00,0x00}, // '`'
        {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}, // 'a'
        {0x10,0x10,0x1E,0x11,0x11,0x11,0x1E}, // 'b'
        {0x00,0x00,0x0E,0x10,0x10,0x11,0x0E}, // 'c'
        {0x01,0x01,0x0F,0x11,0x11,0x11,0x0F}, // 'd'
        {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E}, // 'e'
        {0x06,0x08,0x1E,0x08,0x08,0x08,0x08}, // 'f'
        {0x00,0x00,0x0F,0x11,0x0F,0x01,0x0E}, // 'g'
        {0x10,0x10,0x1E,0x11,0x11,0x11,0x11}, // 'h'
        {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E}, // 'i'
        {0x02,0x00,0x06,0x02,0x02,0x12,0x0C}, // 'j'
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, // 'k'
        {0x0C,0x04,0x04,0x04,0x04,0x04,0x0E}, // 'l'
        {0x00,0x00,0x1A,0x15,0x15,0x11,0x11}, // 'm'
        {0x00,0x00,0x1E,0x11,0x11,0x11,0x11}, // 'n'
        {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E}, // 'o'
        {0x00,0x00,0x1E,0x11,0x1E,0x10,0x10}, // 'p'
        {0x00,0x00,0x0F,0x11,0x0F,0x01,0x01}, // 'q'
        {0x00,0x00,0x16,0x19,0x10,0x10,0x10}, // 'r'
        {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E}, // 's'
        {0x08,0x08,0x1E,0x08,0x08,0x09,0x06}, // 't'
        {0x00,0x00,0x11,0x11,0x11,0x11,0x0F}, // 'u'
        {0x00,0x00,0x11,0x11,0x11,0x0A,0x04}, // 'v'
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0A}, // 'w'
        {0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}, // 'x'
        {0x00,0x00,0x11,0x11,0x0F,0x01,0x0E}, // 'y'
        {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F}, // 'z'
        {0x02,0x04,0x04,0x08,0x04,0x04,0x02}, // '{'
        {0x04,0x04,0x04,0x04,0x04,0x04,0x04}, // '|'
        {0x08,0x04,0x04,0x02,0x04,0x04,0x08}, // '}'
        {0x00,0x00,0x08,0x15,0x02,0x00,0x00}, // '~'
    };

    if (bmp && native_shaped && !raster_glyphs.empty()) {
        if (!bmp->top_down && bmp->guest_dirty) bmp->sync_guest_to_compositor();
        // Perceptual gamma LUT tuned for small UI glyphs: full sRGB 2.4 linear
        // blending thins dark strokes on light panels (especially at 11-13px
        // under 2x guest_scale). Using gamma 1.45 plus mild coverage contrast
        // for dark-on-light text preserves stem density without muddying gaps.
        struct TextBlendLut {
            std::array<float, 256> to_lin{};
            std::array<uint8_t, 4096> to_gam{};
            std::array<uint8_t, 256> alpha_dark_on_light{};
            TextBlendLut() {
                constexpr float kGamma = 1.45f;
                for (int i = 0; i < 256; ++i) {
                    const float c = static_cast<float>(i) / 255.0f;
                    to_lin[static_cast<size_t>(i)] = std::pow(c, kGamma);
                    // Gentle contrast boost on mid/high coverage so thin CJK
                    // stems remain legible while keeping low fringe soft.
                    const float boosted = (c <= 0.0f) ? 0.0f
                        : std::clamp(std::pow(c, 0.78f), 0.0f, 1.0f);
                    alpha_dark_on_light[static_cast<size_t>(i)] =
                        static_cast<uint8_t>(std::clamp(std::lround(boosted * 255.0f), 0L, 255L));
                }
                for (int i = 0; i < 4096; ++i) {
                    const float l = static_cast<float>(i) / 4095.0f;
                    const float s = std::pow(l, 1.0f / kGamma);
                    to_gam[static_cast<size_t>(i)] =
                        static_cast<uint8_t>(std::clamp(std::lround(s * 255.0f), 0L, 255L));
                }
            }
        };
        static const TextBlendLut kBlendLut{};

        const uint32_t target = colorref_to_bgra(text_color);
        const uint32_t sr_u8 = (target >> 16) & 0xFFu;
        const uint32_t sg_u8 = (target >> 8) & 0xFFu;
        const uint32_t sb_u8 = target & 0xFFu;
        const bool is_dark_text = (sr_u8 * 299u + sg_u8 * 587u + sb_u8 * 114u) < 128000u;
        const bool use_dark_boost = is_dark_text && (h <= 20);
        const float sr_lin = kBlendLut.to_lin[sr_u8];
        const float sg_lin = kBlendLut.to_lin[sg_u8];
        const float sb_lin = kBlendLut.to_lin[sb_u8];
        const int32_t baseline = y + oy + ascender_px;
        int32_t pen_x = x + ox;
        int32_t text_unit = 0;
        for (const auto& glyph : raster_glyphs) {
            for (const auto& layer : glyph.layers) {
                if (layer.width <= 0 || layer.height <= 0 || layer.coverage.empty()) continue;
                for (int32_t row = 0; row < layer.height; ++row) {
                    const int32_t py = baseline - layer.top + row;
                    if (py < 0 || py >= bmp->height) continue;
                    const uint8_t* coverage =
                        layer.coverage.data() + static_cast<size_t>(row) * static_cast<size_t>(layer.width);
                    for (int32_t col = 0; col < layer.width; ++col) {
                        const int32_t px = pen_x + layer.left + col;
                        const uint8_t raw_alpha = coverage[col];
                        if (raw_alpha == 0 || px < 0 || px >= bmp->width || !contains_pixel(clip, px, py)) continue;
                        uint8_t* base = bmp->topdown_pixels();
                        if (!base) continue;
                        auto* dst = reinterpret_cast<uint32_t*>(
                            base + static_cast<size_t>(py) * static_cast<size_t>(bmp->stride_bytes)) + px;
                        const uint8_t alpha = use_dark_boost ? kBlendLut.alpha_dark_on_light[raw_alpha] : raw_alpha;
                        if (alpha == 255) {
                            *dst = target;
                            continue;
                        }
                        const float a = static_cast<float>(alpha) / 255.0f;
                        const float inv = 1.0f - a;
                        const float dr_lin = kBlendLut.to_lin[(*dst >> 16) & 0xFFu];
                        const float dg_lin = kBlendLut.to_lin[(*dst >> 8) & 0xFFu];
                        const float db_lin = kBlendLut.to_lin[*dst & 0xFFu];
                        const int ri = std::clamp(static_cast<int>(std::lround((sr_lin * a + dr_lin * inv) * 4095.0f)), 0, 4095);
                        const int gi = std::clamp(static_cast<int>(std::lround((sg_lin * a + dg_lin * inv) * 4095.0f)), 0, 4095);
                        const int bi = std::clamp(static_cast<int>(std::lround((sb_lin * a + db_lin * inv) * 4095.0f)), 0, 4095);
                        const uint32_t rr = kBlendLut.to_gam[static_cast<size_t>(ri)];
                        const uint32_t gg = kBlendLut.to_gam[static_cast<size_t>(gi)];
                        const uint32_t bb = kBlendLut.to_gam[static_cast<size_t>(bi)];
                        *dst = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
                    }
                }
            }
            if (underline_mask && text_unit < count && underline_mask[text_unit] != 0) {
                const int32_t underline_y = baseline + std::max<int32_t>(1, h / 16);
                const int32_t underline_thickness = std::max<int32_t>(1, h / 16);
                const int32_t underline_width = std::max<int32_t>(1, glyph.advance_px - 1);
                for (int32_t row = 0; row < underline_thickness; ++row) {
                    const int32_t py = underline_y + row;
                    if (py < 0 || py >= bmp->height) continue;
                    for (int32_t col = 0; col < underline_width; ++col) {
                        const int32_t px = pen_x + col;
                        if (px < 0 || px >= bmp->width || !contains_pixel(clip, px, py)) continue;
                        uint8_t* base = bmp->topdown_pixels();
                        if (!base) continue;
                        auto* dst = reinterpret_cast<uint32_t*>(
                            base + static_cast<size_t>(py) * static_cast<size_t>(bmp->stride_bytes)) + px;
                        *dst = target;
                    }
                }
            }
            pen_x += glyph.advance_px;
            text_unit += glyph.utf16_units;
        }
        bmp->has_pixels = true;
        if (!bmp->top_down) bmp->sync_compositor_to_guest();
    } else if (bmp && !advances.empty()) {
        if (!bmp->top_down && bmp->guest_dirty) bmp->sync_guest_to_compositor();
        const uint32_t bgra = colorref_to_bgra(text_color);
        int32_t pen_x = x + ox;
        const int32_t base_y = y + oy + std::max<int32_t>(1, (cy - 10) / 2);
        const int32_t scale = std::clamp(cy / 10, 1, 3);
        int32_t text_unit = 0;
        for (const auto& ga : advances) {
            if (ga.codepoint >= 0x20u && ga.codepoint <= 0x7Eu) {
                const uint8_t* rows = kFont5x7[ga.codepoint - 0x20u];
                for (int r = 0; r < 7; ++r) {
                    const uint8_t bits = rows[r];
                    if (!bits) continue;
                    for (int c = 0; c < 5; ++c) {
                        if (bits & (0x10u >> c)) {
                            for (int sy = 0; sy < scale; ++sy) {
                                for (int sx = 0; sx < scale; ++sx) {
                                    put_pixel_topdown(*bmp, pen_x + c * scale + sx, base_y + r * scale + sy,
                                                      bgra, kR2CopyPen, clip);
                                }
                            }
                        }
                    }
                }
            } else if (ga.codepoint > 0x7Eu && ga.advance_px > 2) {
                const int32_t gw = std::max<int32_t>(4, ga.advance_px - 2);
                const int32_t gh = std::max<int32_t>(6, 7 * scale);
                for (int32_t px = pen_x + 1; px <= pen_x + gw; ++px) {
                    put_pixel_topdown(*bmp, px, base_y, bgra, kR2CopyPen, clip);
                    put_pixel_topdown(*bmp, px, base_y + gh, bgra, kR2CopyPen, clip);
                }
                for (int32_t py = base_y; py <= base_y + gh; ++py) {
                    put_pixel_topdown(*bmp, pen_x + 1, py, bgra, kR2CopyPen, clip);
                    put_pixel_topdown(*bmp, pen_x + gw, py, bgra, kR2CopyPen, clip);
                }
            }
            if (underline_mask && text_unit < count && underline_mask[text_unit] != 0) {
                const int32_t underline_y = base_y + 7 * scale + 1;
                const int32_t underline_width = std::max<int32_t>(1, ga.advance_px - 1);
                for (int32_t col = 0; col < underline_width; ++col) {
                    put_pixel_topdown(*bmp, pen_x + col, underline_y, bgra, kR2CopyPen, clip);
                }
            }
            pen_x += ga.advance_px;
            text_unit += ga.codepoint > 0xFFFFu ? 2 : 1;
        }
        bmp->has_pixels = true;
        if (!bmp->top_down) bmp->sync_compositor_to_guest();
    }
    return true;
}

uint32_t GdiManager::get_font_data(uint64_t hdc, uint32_t table_tag, uint32_t offset,
                                   void* out_buf, uint32_t buf_size) {
    std::string family = "Tahoma";
    int32_t weight = 400;
    bool italic = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto dit = dcs_.find(hdc); dit != dcs_.end() && dit->second) {
            if (auto fit = objs_.find(dit->second->state.selected_font); fit != objs_.end() && fit->second) {
                family = fit->second->font_family_utf8;
                weight = fit->second->font_weight;
                italic = fit->second->font_italic;
            }
        }
    }
    auto chain = FontRegistry::instance().resolve_family(family, weight, italic);
    if (chain.faces.empty()) return 0xFFFFFFFFu; // GDI_ERROR
    return FontRegistry::instance().read_sfnt_table(chain.faces[0], table_tag, offset, out_buf, buf_size);
}

std::shared_ptr<GdiObject> GdiManager::get_object(uint64_t hobj) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = objs_.find(hobj);
    return (it != objs_.end()) ? it->second : nullptr;
}

void GdiManager::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    objs_.clear();
    dcs_.clear();
    hwnd_surfaces_.clear();
    retired_surfaces_.clear();
}

bool gdi_skia_backend_available() noexcept {
#ifdef RECOMP_HAS_SKIA
    return true;
#else
    return false;
#endif
}

// ---------------- Android display ICC provisioning + GetICMProfileW ----------------
static constexpr char16_t kDefaultIcmProfilePath[] =
    u"C:\\Windows\\System32\\spool\\drivers\\color\\sRGB Color Space Profile.icm";

namespace {

struct ActiveDisplayColorProfile {
    std::mutex mu;
    std::string file_name = "sRGB Color Space Profile.icm";
    std::u16string win_path = kDefaultIcmProfilePath;
};

ActiveDisplayColorProfile& active_display_color_profile() {
    static ActiveDisplayColorProfile p;
    return p;
}

void icc_put_u16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void icc_put_u32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void icc_put_u32_at(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off + 0] = static_cast<uint8_t>(x >> 24);
    v[off + 1] = static_cast<uint8_t>(x >> 16);
    v[off + 2] = static_cast<uint8_t>(x >> 8);
    v[off + 3] = static_cast<uint8_t>(x);
}

void icc_put_s15f16(std::vector<uint8_t>& v, double x) {
    const double scaled = std::round(x * 65536.0);
    const int64_t q = std::clamp<int64_t>(static_cast<int64_t>(scaled), INT32_MIN, INT32_MAX);
    icc_put_u32(v, static_cast<uint32_t>(static_cast<int32_t>(q)));
}

void icc_pad4(std::vector<uint8_t>& v) {
    while ((v.size() & 3u) != 0) v.push_back(0);
}

struct IccMat3 {
    double m[3][3]{};
};

IccMat3 icc_mul(const IccMat3& a, const IccMat3& b) {
    IccMat3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}

std::array<double, 3> icc_mul_xyz(const IccMat3& a, const std::array<double, 3>& v) {
    return {a.m[0][0] * v[0] + a.m[0][1] * v[1] + a.m[0][2] * v[2],
            a.m[1][0] * v[0] + a.m[1][1] * v[1] + a.m[1][2] * v[2],
            a.m[2][0] * v[0] + a.m[2][1] * v[1] + a.m[2][2] * v[2]};
}

IccMat3 icc_inverse(const IccMat3& a) {
    const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
    const double c01 = a.m[1][2] * a.m[2][0] - a.m[1][0] * a.m[2][2];
    const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
    const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
    IccMat3 r{};
    if (std::abs(det) < 1e-18) return r;
    const double inv = 1.0 / det;
    r.m[0][0] = c00 * inv;
    r.m[0][1] = (a.m[0][2] * a.m[2][1] - a.m[0][1] * a.m[2][2]) * inv;
    r.m[0][2] = (a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1]) * inv;
    r.m[1][0] = c01 * inv;
    r.m[1][1] = (a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0]) * inv;
    r.m[1][2] = (a.m[0][2] * a.m[1][0] - a.m[0][0] * a.m[1][2]) * inv;
    r.m[2][0] = c02 * inv;
    r.m[2][1] = (a.m[0][1] * a.m[2][0] - a.m[0][0] * a.m[2][1]) * inv;
    r.m[2][2] = (a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0]) * inv;
    return r;
}

std::vector<uint8_t> icc_xyz_tag(double x, double y, double z) {
    std::vector<uint8_t> d;
    icc_put_u32(d, 0x58595A20u); // 'XYZ '
    icc_put_u32(d, 0);
    icc_put_s15f16(d, x);
    icc_put_s15f16(d, y);
    icc_put_s15f16(d, z);
    return d;
}

std::vector<uint8_t> icc_text_description_v2(const std::string& text) {
    std::vector<uint8_t> ascii(text.begin(), text.end());
    ascii.push_back(0);
    std::vector<uint8_t> d;
    icc_put_u32(d, 0x64657363u); // 'desc'
    icc_put_u32(d, 0);
    icc_put_u32(d, static_cast<uint32_t>(ascii.size()));
    d.insert(d.end(), ascii.begin(), ascii.end());
    // ICC v2 textDescriptionType packs the Unicode language code immediately
    // after the ASCII NUL. Padding here shifts every remaining field.
    icc_put_u32(d, 0); // Unicode language code
    icc_put_u32(d, 0); // Unicode count
    icc_put_u16(d, 0); // ScriptCode code
    d.push_back(0);    // ScriptCode count
    d.insert(d.end(), 67, 0);
    icc_pad4(d);
    return d;
}

std::vector<uint8_t> icc_copyright_v2(const std::string& text) {
    std::vector<uint8_t> d;
    icc_put_u32(d, 0x74657874u); // 'text'
    icc_put_u32(d, 0);
    d.insert(d.end(), text.begin(), text.end());
    d.push_back(0);
    icc_pad4(d);
    return d;
}

double icc_transfer_eotf(const DisplayRgbProfileParams& p, double x) {
    x = std::clamp(x, 0.0, 1.0);
    if (!p.parametric) return std::pow(x, p.gamma);
    if (x >= p.d) return std::pow(p.a * x + p.b, p.gamma) + p.e;
    return p.c * x + p.f;
}

std::vector<uint8_t> icc_curve_tag(const DisplayRgbProfileParams& p) {
    constexpr uint32_t kN = 1024;
    std::vector<uint8_t> d;
    d.reserve(12 + kN * 2);
    icc_put_u32(d, 0x63757276u); // 'curv'
    icc_put_u32(d, 0);
    icc_put_u32(d, kN);
    for (uint32_t i = 0; i < kN; ++i) {
        const double x = static_cast<double>(i) / static_cast<double>(kN - 1);
        const double y = std::clamp(icc_transfer_eotf(p, x), 0.0, 1.0);
        icc_put_u16(d, static_cast<uint16_t>(std::lround(y * 65535.0)));
    }
    icc_pad4(d);
    return d;
}

struct IccTagEntry {
    uint32_t sig;
    std::vector<uint8_t> data;
};

} // namespace

bool build_display_rgb_icc_v2(const DisplayRgbProfileParams& params, const std::string& description,
                              std::vector<uint8_t>& out_icc) {
    for (int i = 0; i < 6; ++i) if (!std::isfinite(params.primaries[i])) return false;
    for (int i = 0; i < 2; ++i) if (!std::isfinite(params.white_point[i])) return false;
    if (params.primaries[1] <= 0.0 || params.primaries[3] <= 0.0 || params.primaries[5] <= 0.0 ||
        params.white_point[1] <= 0.0 || !std::isfinite(params.gamma) || params.gamma <= 0.0) return false;
    if (params.parametric) {
        const double vals[] = {params.a, params.b, params.c, params.d, params.e, params.f};
        for (double v : vals) if (!std::isfinite(v)) return false;
    }

    IccMat3 primaries_d65{};
    for (int c = 0; c < 3; ++c) {
        const double x = params.primaries[c * 2];
        const double y = params.primaries[c * 2 + 1];
        const double z = 1.0 - x - y;
        primaries_d65.m[0][c] = x / y;
        primaries_d65.m[1][c] = 1.0;
        primaries_d65.m[2][c] = z / y;
    }
    const double wx = params.white_point[0];
    const double wy = params.white_point[1];
    const std::array<double, 3> src_white{wx / wy, 1.0, (1.0 - wx - wy) / wy};
    const auto scale = icc_mul_xyz(icc_inverse(primaries_d65), src_white);
    IccMat3 rgb_d65{};
    for (int i = 0; i < 3; ++i)
        for (int c = 0; c < 3; ++c) rgb_d65.m[i][c] = primaries_d65.m[i][c] * scale[c];

    // ICC v2 PCS uses D50. Bradford-adapt the D65 RGB->XYZ matrix.
    const std::array<double, 3> dst_white{63190.0 / 65536.0, 1.0, 54061.0 / 65536.0};
    const IccMat3 bradford{{{0.8951, 0.2664, -0.1614},
                            {-0.7502, 1.7135, 0.0367},
                            {0.0389, -0.0685, 1.0296}}};
    const auto cone_src = icc_mul_xyz(bradford, src_white);
    const auto cone_dst = icc_mul_xyz(bradford, dst_white);
    IccMat3 cone_scale{};
    for (int i = 0; i < 3; ++i) cone_scale.m[i][i] = cone_dst[i] / cone_src[i];
    const IccMat3 adapt = icc_mul(icc_mul(icc_inverse(bradford), cone_scale), bradford);
    const IccMat3 rgb_d50 = icc_mul(adapt, rgb_d65);

    std::vector<IccTagEntry> tags;
    tags.push_back({0x64657363u, icc_text_description_v2(description)});       // desc
    tags.push_back({0x63707274u, icc_copyright_v2("Public Domain")});          // cprt
    tags.push_back({0x77747074u, icc_xyz_tag(dst_white[0], 1.0, dst_white[2])}); // wtpt
    tags.push_back({0x7258595Au, icc_xyz_tag(rgb_d50.m[0][0], rgb_d50.m[1][0], rgb_d50.m[2][0])});
    tags.push_back({0x6758595Au, icc_xyz_tag(rgb_d50.m[0][1], rgb_d50.m[1][1], rgb_d50.m[2][1])});
    tags.push_back({0x6258595Au, icc_xyz_tag(rgb_d50.m[0][2], rgb_d50.m[1][2], rgb_d50.m[2][2])});
    const auto curve = icc_curve_tag(params);
    tags.push_back({0x72545243u, curve}); // rTRC
    tags.push_back({0x67545243u, curve}); // gTRC
    tags.push_back({0x62545243u, curve}); // bTRC
    std::sort(tags.begin(), tags.end(),
              [](const IccTagEntry& a, const IccTagEntry& b) { return a.sig < b.sig; });

    std::vector<uint8_t> icc(128, 0);
    icc_put_u32_at(icc, 4, 0x53414932u);   // preferred CMM 'SAI2'
    icc_put_u32_at(icc, 8, 0x02100000u);   // ICC v2.1
    icc_put_u32_at(icc, 12, 0x6D6E7472u);  // 'mntr'
    icc_put_u32_at(icc, 16, 0x52474220u);  // 'RGB '
    icc_put_u32_at(icc, 20, 0x58595A20u);  // 'XYZ '
    auto put16_at = [&](size_t off, uint16_t val) {
        icc[off] = static_cast<uint8_t>(val >> 8);
        icc[off + 1] = static_cast<uint8_t>(val);
    };
    put16_at(24, 2026);
    put16_at(26, 1);
    put16_at(28, 1);
    icc_put_u32_at(icc, 36, 0x61637370u);  // 'acsp'
    icc_put_u32_at(icc, 40, 0x4D534654u);  // 'MSFT'
    icc_put_u32_at(icc, 48, 0x53414932u);  // 'SAI2'
    icc_put_u32_at(icc, 64, 1u);           // relative colorimetric intent
    // PCS illuminant is directly s15Fixed16, not an integer to be shifted.
    icc_put_u32_at(icc, 68, 63190u);   // D50 X = 0.96420288
    icc_put_u32_at(icc, 72, 1u << 16); // D50 Y = 1.0
    icc_put_u32_at(icc, 76, 54061u);   // D50 Z = 0.82490540
    icc_put_u32_at(icc, 80, 0x52454350u);  // profile creator 'RECP'

    icc_put_u32(icc, static_cast<uint32_t>(tags.size()));
    const size_t table_off = icc.size();
    for (const auto& t : tags) {
        icc_put_u32(icc, t.sig);
        icc_put_u32(icc, 0); // patched below
        icc_put_u32(icc, static_cast<uint32_t>(t.data.size()));
    }
    for (size_t i = 0; i < tags.size(); ++i) {
        icc_pad4(icc);
        const size_t data_off = icc.size();
        icc_put_u32_at(icc, table_off + i * 12u + 4u, static_cast<uint32_t>(data_off));
        icc.insert(icc.end(), tags[i].data.begin(), tags[i].data.end());
    }
    icc_pad4(icc);
    icc_put_u32_at(icc, 0, static_cast<uint32_t>(icc.size()));
    out_icc = std::move(icc);
    return true;
}

bool install_display_rgb_color_profile(const DisplayRgbProfileParams& params, const std::string& host_color_dir,
                                       const std::string& file_name, const std::string& description,
                                       std::string* out_win_path) {
    if (host_color_dir.empty() || file_name.empty()) return false;
    std::vector<uint8_t> icc;
    if (!build_display_rgb_icc_v2(params, description, icc)) return false;
    std::string host_path = host_color_dir;
    if (host_path.back() != '/' && host_path.back() != '\\') host_path.push_back('/');
    host_path += file_name;
    std::ofstream out(host_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(icc.data()), static_cast<std::streamsize>(icc.size()));
    out.flush();
    if (!out.good()) return false;
    out.close();

    const std::string win_path = "C:\\Windows\\System32\\spool\\drivers\\color\\" + file_name;
    auto& active = active_display_color_profile();
    {
        std::lock_guard<std::mutex> lk(active.mu);
        active.file_name = file_name;
        active.win_path.assign(win_path.begin(), win_path.end());
    }
    if (out_win_path) *out_win_path = win_path;
    return true;
}

std::string active_display_color_profile_file_name() {
    auto& active = active_display_color_profile();
    std::lock_guard<std::mutex> lk(active.mu);
    return active.file_name;
}

std::u16string active_display_color_profile_win_path() {
    auto& active = active_display_color_profile();
    std::lock_guard<std::mutex> lk(active.mu);
    return active.win_path;
}

DisplayColorProfileState snapshot_active_display_color_profile() {
    auto& active = active_display_color_profile();
    std::lock_guard<std::mutex> lk(active.mu);
    return DisplayColorProfileState{active.file_name, active.win_path};
}

void restore_active_display_color_profile(const DisplayColorProfileState& state) {
    auto& active = active_display_color_profile();
    std::lock_guard<std::mutex> lk(active.mu);
    active.file_name = state.file_name;
    active.win_path = state.win_path;
}

bool hle_GetICMProfileW(uint64_t /*hdc*/, uint32_t* inout_chars, char16_t* out_path) {
    if (!inout_chars) return false;
    const std::u16string active_path = active_display_color_profile_win_path();
    const uint32_t needed = static_cast<uint32_t>(active_path.size() + 1u);
    if (!out_path || *inout_chars < needed) {
        *inout_chars = needed;
        return false;
    }
    std::memcpy(out_path, active_path.c_str(), needed * sizeof(char16_t));
    *inout_chars = needed;
    return true;
}

uint64_t hle_mscms_OpenColorProfileW(const void* /*profile_desc*/, uint32_t /*desired_access*/,
                                     uint32_t /*share_mode*/, uint32_t /*creation_mode*/) {
    return 0x0000000050000001ULL; // Low-39-bit synthetic HPROFILE handle
}

bool hle_mscms_CloseColorProfile(uint64_t hprofile) {
    return hprofile != 0;
}

bool hle_mscms_GetStandardColorSpaceProfileW(uint32_t /*id*/, char16_t* out_path, uint32_t* inout_bytes) {
    if (!inout_bytes) return false;
    const std::u16string active_path = active_display_color_profile_win_path();
    const uint32_t needed_bytes = static_cast<uint32_t>((active_path.size() + 1u) * sizeof(char16_t));
    if (!out_path || *inout_bytes < needed_bytes) {
        *inout_bytes = needed_bytes;
        return false;
    }
    std::memcpy(out_path, active_path.c_str(), needed_bytes);
    *inout_bytes = needed_bytes;
    return true;
}

} // namespace recomp::gui
