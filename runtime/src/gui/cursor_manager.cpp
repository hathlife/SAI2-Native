#include "cursor_manager.hpp"

#include "module_manager.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace recomp::gui {

namespace {

inline uint16_t rd_u16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t rd_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int32_t rd_i32(const uint8_t* p) noexcept {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

constexpr int32_t kAndroidTypeArrow = 1000;
constexpr int32_t kAndroidTypeHand = 1002;
constexpr int32_t kAndroidTypeWait = 1004;
constexpr int32_t kAndroidTypeCrosshair = 1007;
constexpr int32_t kAndroidTypeText = 1008;
constexpr int32_t kAndroidTypeNoDrop = 1012;
constexpr int32_t kAndroidTypeAllScroll = 1013;
constexpr int32_t kAndroidTypeHorizontalDoubleArrow = 1014;
constexpr int32_t kAndroidTypeVerticalDoubleArrow = 1015;
constexpr int32_t kAndroidTypeTopRightDiagonalDoubleArrow = 1016;
constexpr int32_t kAndroidTypeTopLeftDiagonalDoubleArrow = 1017;

} // namespace

CursorManager& CursorManager::instance() {
    static CursorManager inst;
    return inst;
}

int32_t CursorManager::standard_cursor_to_android_type(uint32_t cursor_id) noexcept {
    switch (cursor_id) {
    case kIdcArrow: return kAndroidTypeArrow;
    case kIdcIbeam: return kAndroidTypeText;
    case kIdcWait: return kAndroidTypeWait;
    case kIdcCross: return kAndroidTypeCrosshair;
    case kIdcSizeNwSe: return kAndroidTypeTopLeftDiagonalDoubleArrow;
    case kIdcSizeNeSw: return kAndroidTypeTopRightDiagonalDoubleArrow;
    case kIdcSizeWe: return kAndroidTypeHorizontalDoubleArrow;
    case kIdcSizeNs: return kAndroidTypeVerticalDoubleArrow;
    case kIdcSizeAll: return kAndroidTypeAllScroll;
    case kIdcNo: return kAndroidTypeNoDrop;
    case kIdcHand: return kAndroidTypeHand;
    case kIdcAppStarting: return kAndroidTypeWait;
    default: return kAndroidTypeArrow;
    }
}

uint64_t CursorManager::pack_state(uint32_t generation, uint32_t cursor_id, bool has_pe_group,
                                   int32_t android_type) noexcept {
    const uint64_t cid = static_cast<uint64_t>(cursor_id & 0xFFFFu);
    const uint64_t has_grp = has_pe_group ? 1ULL : 0ULL;
    const uint64_t at = static_cast<uint64_t>(static_cast<uint32_t>(android_type) & 0xFFFu);
    const uint64_t gen = static_cast<uint64_t>(generation);
    return cid | (has_grp << 16) | (at << 20) | (gen << 32);
}

void CursorManager::publish_state_locked(bool bump_generation) noexcept {
    if (bump_generation) {
        ++generation_;
    }
    const bool has_pe_group =
        active_cursor_id_ != 0u && groups_.find(active_cursor_id_) != groups_.end();
    if (has_pe_group) {
        const auto pred = canvas_hide_pred_.load(std::memory_order_acquire);
        if (pred == nullptr || !pred(active_cursor_id_)) {
            last_custom_cursor_id_.store(active_cursor_id_, std::memory_order_release);
        }
    }
    const int32_t android_type = standard_cursor_to_android_type(active_cursor_id_);
    packed_state_.store(pack_state(generation_, active_cursor_id_, has_pe_group, android_type),
                        std::memory_order_release);
}

void CursorManager::set_canvas_hide_cursor_predicate(CanvasHideCursorPredicate pred) noexcept {
    canvas_hide_pred_.store(pred, std::memory_order_release);
}

void CursorManager::set_cursor_changed_callback(CursorChangedCallback cb) noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    cursor_changed_cb_ = cb;
}

bool CursorManager::decode_rt_cursor_blob(const uint8_t* data, size_t size, CursorVariant& out) {
    // RT_CURSOR format:
    //   +0x00: uint16_t hot_x
    //   +0x02: uint16_t hot_y
    //   +0x04: BITMAPINFOHEADER (40+ bytes; biHeight = 2 * cursor_height for XOR + AND masks)
    if (!data || size < 44u) return false;
    const uint16_t hot_x = rd_u16(data + 0);
    const uint16_t hot_y = rd_u16(data + 2);
    const uint8_t* dib = data + 4;
    const size_t dib_size = size - 4u;

    const uint32_t header_sz = rd_u32(dib + 0);
    if (header_sz < 40u || header_sz > dib_size) return false;

    const int32_t w = rd_i32(dib + 4);
    const int32_t h_raw = rd_i32(dib + 8);
    const uint16_t planes = rd_u16(dib + 12);
    const uint16_t bpp = rd_u16(dib + 14);
    const uint32_t compression = rd_u32(dib + 16);
    const uint32_t clr_used = rd_u32(dib + 32);

    if (planes != 1u || compression != 0u || w <= 0 || w > 256) return false;
    const bool top_down = (h_raw < 0);
    const int32_t h_abs = top_down ? -h_raw : h_raw;
    const int32_t h = h_abs / 2;
    if (h <= 0 || h > 256 || (h_abs & 1) != 0) return false;

    out = CursorVariant{};
    out.width = static_cast<uint16_t>(w);
    out.height = static_cast<uint16_t>(h);
    out.nominal_size = static_cast<uint16_t>(w);
    out.hot_x = static_cast<int16_t>(std::min<int32_t>(hot_x, w - 1));
    out.hot_y = static_cast<int16_t>(std::min<int32_t>(hot_y, h - 1));

    const size_t and_stride = static_cast<size_t>(((w + 31) / 32) * 4);
    const size_t and_bytes = and_stride * static_cast<size_t>(h);

    if (bpp == 1u) {
        const uint32_t palette_entries = clr_used ? std::min<uint32_t>(clr_used, 256u) : 2u;
        const size_t xor_off = static_cast<size_t>(header_sz) + static_cast<size_t>(palette_entries) * 4u;
        const size_t xor_stride = and_stride;
        const size_t xor_bytes = xor_stride * static_cast<size_t>(h);
        const size_t and_off = xor_off + xor_bytes;
        if (and_off + and_bytes > dib_size) return false;

        // Check palette entry polarity (almost all Win32 cursors map 0=black, 1=white).
        bool invert_xor_polarity = false;
        if (palette_entries >= 2u && header_sz + 8u <= dib_size) {
            const uint32_t c0 = rd_u32(dib + header_sz) & 0x00FFFFFFu;
            const uint32_t c1 = rd_u32(dib + header_sz + 4u) & 0x00FFFFFFu;
            if (c0 > c1) invert_xor_polarity = true;
        }

        out.is_argb = false;
        out.mono_pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h),
                               static_cast<uint8_t>(CursorPixel::Transparent));
        for (int32_t y = 0; y < h; ++y) {
            const int32_t src_y = top_down ? y : (h - 1 - y);
            const uint8_t* xrow = dib + xor_off + static_cast<size_t>(src_y) * xor_stride;
            const uint8_t* arow = dib + and_off + static_cast<size_t>(src_y) * and_stride;
            uint8_t* drow = out.mono_pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            for (int32_t x = 0; x < w; ++x) {
                const uint8_t mask = static_cast<uint8_t>(0x80u >> (x & 7));
                const bool and_bit = (arow[x >> 3] & mask) != 0;
                bool xor_bit = (xrow[x >> 3] & mask) != 0;
                if (invert_xor_polarity) xor_bit = !xor_bit;
                CursorPixel px = CursorPixel::Transparent;
                if (!and_bit && !xor_bit) px = CursorPixel::Black;
                else if (!and_bit && xor_bit) px = CursorPixel::White;
                else if (and_bit && xor_bit) px = CursorPixel::Invert;
                drow[x] = static_cast<uint8_t>(px);
            }
        }
        return true;
    }

    if (bpp == 32u) {
        const size_t xor_off = static_cast<size_t>(header_sz) + static_cast<size_t>(clr_used) * 4u;
        const size_t xor_stride = static_cast<size_t>(w) * 4u;
        const size_t xor_bytes = xor_stride * static_cast<size_t>(h);
        const size_t and_off = xor_off + xor_bytes;
        if (xor_off + xor_bytes > dib_size) return false;
        const bool has_and = (and_off + and_bytes <= dib_size);

        bool any_nonzero_alpha = false;
        for (size_t i = 3; i < xor_bytes; i += 4) {
            if (dib[xor_off + i] != 0) {
                any_nonzero_alpha = true;
                break;
            }
        }

        out.is_argb = true;
        out.argb_pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (int32_t y = 0; y < h; ++y) {
            const int32_t src_y = top_down ? y : (h - 1 - y);
            const uint8_t* xrow = dib + xor_off + static_cast<size_t>(src_y) * xor_stride;
            const uint8_t* arow = has_and ? (dib + and_off + static_cast<size_t>(src_y) * and_stride) : nullptr;
            uint32_t* drow = out.argb_pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            for (int32_t x = 0; x < w; ++x) {
                const uint8_t b = xrow[x * 4 + 0];
                const uint8_t g = xrow[x * 4 + 1];
                const uint8_t r = xrow[x * 4 + 2];
                uint8_t a = xrow[x * 4 + 3];
                if (!any_nonzero_alpha && arow) {
                    const uint8_t mask = static_cast<uint8_t>(0x80u >> (x & 7));
                    a = (arow[x >> 3] & mask) ? 0u : 255u;
                }
                drow[x] = static_cast<uint32_t>(r) |
                          (static_cast<uint32_t>(g) << 8) |
                          (static_cast<uint32_t>(b) << 16) |
                          (static_cast<uint32_t>(a) << 24);
            }
        }
        return true;
    }

    return false;
}

bool CursorManager::render_variant_to_argb_icon(const CursorVariant& variant, PointerIconBitmap& out) {
    if (variant.width == 0 || variant.height == 0) return false;
    const int32_t w = static_cast<int32_t>(variant.width);
    const int32_t h = static_cast<int32_t>(variant.height);
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);

    if (variant.is_argb) {
        if (variant.argb_pixels.size() < total) return false;
        out.width = w;
        out.height = h;
        out.hot_x = std::clamp<int32_t>(variant.hot_x, 0, w - 1);
        out.hot_y = std::clamp<int32_t>(variant.hot_y, 0, h - 1);
        out.argb_pixels.resize(total);
        for (size_t i = 0; i < total; ++i) {
            const uint32_t rgba = variant.argb_pixels[i];
            const uint32_t r = rgba & 0xFFu;
            const uint32_t g = (rgba >> 8) & 0xFFu;
            const uint32_t b = (rgba >> 16) & 0xFFu;
            const uint32_t a = (rgba >> 24) & 0xFFu;
            out.argb_pixels[i] = static_cast<int32_t>((a << 24) | (r << 16) | (g << 8) | b);
        }
        return true;
    }

    if (variant.mono_pixels.size() < total) return false;
    bool has_invert = false;
    bool has_white = false;
    for (uint8_t px_u8 : variant.mono_pixels) {
        const auto px = static_cast<CursorPixel>(px_u8);
        if (px == CursorPixel::Invert) has_invert = true;
        else if (px == CursorPixel::White) has_white = true;
    }

    // Android PointerIcon.create() supports static ARGB bitmaps rather than
    // pixel-level XOR inversion. For monochrome cursors containing XOR pixels
    // (e.g. marquee/lasso crosshairs and text I-beams), pad by 1px and outline
    // XOR strokes (plus black strokes when no native white outline exists) with
    // a crisp 1px white halo so the cursor stays legible on white, black, and
    // mid-gray canvases alike.
    const int32_t pad = has_invert ? 1 : 0;
    const int32_t ow = w + pad * 2;
    const int32_t oh = h + pad * 2;
    out.width = ow;
    out.height = oh;
    out.hot_x = std::clamp<int32_t>(static_cast<int32_t>(variant.hot_x) + pad, 0, ow - 1);
    out.hot_y = std::clamp<int32_t>(static_cast<int32_t>(variant.hot_y) + pad, 0, oh - 1);
    out.argb_pixels.assign(static_cast<size_t>(ow) * static_cast<size_t>(oh), 0);

    constexpr int32_t kArgbBlack = static_cast<int32_t>(0xFF000000u);
    constexpr int32_t kArgbWhite = static_cast<int32_t>(0xFFFFFFFFu);

    if (has_invert) {
        const bool outline_black_too = !has_white;
        for (int32_t y = 0; y < h; ++y) {
            for (int32_t x = 0; x < w; ++x) {
                const auto px = static_cast<CursorPixel>(
                    variant.mono_pixels[static_cast<size_t>(y) * static_cast<size_t>(w) +
                                        static_cast<size_t>(x)]);
                if (px != CursorPixel::Invert && !(outline_black_too && px == CursorPixel::Black)) {
                    continue;
                }
                const int32_t ox = x + pad;
                const int32_t oy = y + pad;
                for (int32_t dy = -1; dy <= 1; ++dy) {
                    for (int32_t dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int32_t nx = ox + dx;
                        const int32_t ny = oy + dy;
                        if (nx >= 0 && nx < ow && ny >= 0 && ny < oh) {
                            out.argb_pixels[static_cast<size_t>(ny) * static_cast<size_t>(ow) +
                                            static_cast<size_t>(nx)] = kArgbWhite;
                        }
                    }
                }
            }
        }
    }

    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            const auto px = static_cast<CursorPixel>(
                variant.mono_pixels[static_cast<size_t>(y) * static_cast<size_t>(w) +
                                    static_cast<size_t>(x)]);
            if (px == CursorPixel::Transparent) continue;
            const size_t idx =
                static_cast<size_t>(y + pad) * static_cast<size_t>(ow) + static_cast<size_t>(x + pad);
            out.argb_pixels[idx] = (px == CursorPixel::White) ? kArgbWhite : kArgbBlack;
        }
    }
    return true;
}

bool CursorManager::load_cursor(uint64_t hinstance, uint32_t res_id) {
    if (res_id == 0u) return false;
    if (hinstance == 0ULL) {
        return res_id >= kIdcArrow && res_id <= kIdcAppStarting;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (groups_.find(res_id) != groups_.end()) {
            return true;
        }
    }

    // Walk RT_GROUP_CURSOR (12) -> RT_CURSOR (1) outside mu_ so ModuleManager lock
    // never nests under CursorManager::mu_.
    auto& mm = recomp::ldr::ModuleManager::instance();
    uint64_t grp_va = 0;
    uint32_t grp_sz = 0;
    if (!mm.find_resource_data(hinstance, 12u /*RT_GROUP_CURSOR*/, res_id, 0u, &grp_va, &grp_sz) ||
        grp_va == 0 || grp_sz < 6u) {
        return false;
    }

    const auto* grp = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(grp_va));
    const uint16_t res_type = rd_u16(grp + 2);
    const uint16_t count = rd_u16(grp + 4);
    if (res_type != 2u /*RES_CURSOR*/ || count == 0u) return false;

    CursorGroup decoded{};
    const uint16_t capped = std::min<uint16_t>(count, 16u);
    for (uint16_t i = 0; i < capped; ++i) {
        const size_t eoff = 6u + static_cast<size_t>(i) * 14u;
        if (eoff + 14u > grp_sz) break;
        const uint16_t child_id = rd_u16(grp + eoff + 12u);
        uint64_t cur_va = 0;
        uint32_t cur_sz = 0;
        if (!mm.find_resource_data(hinstance, 1u /*RT_CURSOR*/, child_id, 0u, &cur_va, &cur_sz) ||
            cur_va == 0 || cur_sz < 44u) {
            continue;
        }
        auto variant = std::make_shared<CursorVariant>();
        if (decode_rt_cursor_blob(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(cur_va)),
                                  cur_sz, *variant)) {
            decoded.variants.push_back(std::move(variant));
        }
    }
    if (decoded.variants.empty()) return false;

    std::sort(decoded.variants.begin(), decoded.variants.end(),
              [](const std::shared_ptr<const CursorVariant>& a,
                 const std::shared_ptr<const CursorVariant>& b) {
                  return a->width < b->width;
              });

    std::lock_guard<std::mutex> lk(mu_);
    groups_[res_id] = std::move(decoded);
    if (active_cursor_id_ == res_id) {
        publish_state_locked(/*bump_generation=*/true);
    }
    return true;
}

uint32_t CursorManager::set_active_cursor(uint32_t cursor_id) {
    uint32_t prev = 0;
    CursorChangedCallback cb = nullptr;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prev = active_cursor_id_;
        if (active_cursor_id_ != cursor_id) {
            active_cursor_id_ = cursor_id;
            publish_state_locked(/*bump_generation=*/true);
            cb = cursor_changed_cb_;
            changed = true;
        }
    }
    if (changed && cb != nullptr) {
        cb();
    }
    return prev;
}

PointerIconState CursorManager::query_canvas_pointer_state() const noexcept {
    const uint64_t raw = packed_state_.load(std::memory_order_acquire);
    PointerIconState st{};
    st.cursor_id = static_cast<uint32_t>(raw & 0xFFFFu);
    const bool has_pe_group = ((raw >> 16) & 1u) != 0u;
    const int32_t std_android_type = static_cast<int32_t>((raw >> 20) & 0xFFFu);
    st.generation = static_cast<uint32_t>(raw >> 32);

    // Evaluate the app-owned hide predicate dynamically on the lock-free hot
    // path so shared Win32 cursor IDs (e.g. a small arrow reused by both brush
    // tools and non-brush tools) flip immediately between HideNull and
    // CustomBitmap even when the guest does not invoke SetCursor with a new ID.
    const auto pred = canvas_hide_pred_.load(std::memory_order_acquire);
    if (st.cursor_id == 0u || (pred != nullptr && pred(st.cursor_id))) {
        st.kind = PointerIconKind::HideNull;
        st.android_system_type = 0; // PointerIcon.TYPE_NULL
    } else if (has_pe_group) {
        st.kind = PointerIconKind::CustomBitmap;
        st.android_system_type = std_android_type;
    } else if (st.cursor_id == kIdcArrow && pred != nullptr) {
        // When moving rapidly from a toolbar/panel (IDC_ARROW) onto the canvas,
        // the async deferred-pointer -> Guest WM_SETCURSOR roundtrip may not
        // have published the canvas tool cursor yet. Hold the last visible PE
        // tool cursor (or HideNull if none has been shown yet) instead of
        // flashing the OS default arrow over the canvas.
        const uint32_t last_custom = last_custom_cursor_id_.load(std::memory_order_acquire);
        if (last_custom != 0u && !pred(last_custom)) {
            st.cursor_id = last_custom;
            st.kind = PointerIconKind::CustomBitmap;
            st.android_system_type = std_android_type;
        } else {
            st.kind = PointerIconKind::HideNull;
            st.android_system_type = 0;
        }
    } else {
        st.kind = PointerIconKind::SystemDefault;
        st.android_system_type = std_android_type;
    }
    return st;
}

std::shared_ptr<const CursorVariant> CursorManager::select_variant_locked(uint32_t cursor_id,
                                                                          int32_t target_px) const {
    auto it = groups_.find(cursor_id);
    if (it == groups_.end() || it->second.variants.empty()) {
        return nullptr;
    }
    const auto& variants = it->second.variants;
    auto variant_size = [](const CursorVariant& v) noexcept -> int32_t {
        return static_cast<int32_t>(v.nominal_size != 0 ? v.nominal_size : v.width);
    };
    std::shared_ptr<const CursorVariant> best = variants.front();
    int32_t best_size = variant_size(*best);
    int32_t best_diff = std::abs(best_size - target_px);
    for (const auto& v : variants) {
        const int32_t sz = variant_size(*v);
        const int32_t diff = std::abs(sz - target_px);
        if (diff < best_diff || (diff == best_diff && sz > best_size)) {
            best = v;
            best_size = sz;
            best_diff = diff;
        }
    }
    return best;
}

bool CursorManager::export_pointer_icon_argb(uint32_t cursor_id, int32_t target_px,
                                             PointerIconBitmap& out) const {
    std::shared_ptr<const CursorVariant> variant;
    {
        std::lock_guard<std::mutex> lk(mu_);
        variant = select_variant_locked(cursor_id, std::max<int32_t>(16, target_px));
    }
    if (!variant) return false;
    return render_variant_to_argb_icon(*variant, out);
}

void CursorManager::register_decoded_variant_for_tests(uint32_t res_id, CursorVariant variant) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& g = groups_[res_id];
    g.variants.push_back(std::make_shared<CursorVariant>(std::move(variant)));
    std::sort(g.variants.begin(), g.variants.end(),
              [](const std::shared_ptr<const CursorVariant>& a,
                 const std::shared_ptr<const CursorVariant>& b) {
                  return a->width < b->width;
              });
    if (active_cursor_id_ == res_id) {
        publish_state_locked(/*bump_generation=*/true);
    }
}

void CursorManager::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    groups_.clear();
    canvas_hide_pred_.store(nullptr, std::memory_order_release);
    cursor_changed_cb_ = nullptr;
    active_cursor_id_ = kIdcArrow;
    generation_ = 0;
    last_custom_cursor_id_.store(0u, std::memory_order_release);
    packed_state_.store(pack_state(0u, kIdcArrow, false, kAndroidTypeArrow),
                        std::memory_order_release);
}

} // namespace recomp::gui
