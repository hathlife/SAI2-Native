#include "font_registry.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_SYNTHESIS_H
#include <hb.h>
#include <hb-ft.h>
#endif

#if defined(__ANDROID__) && __ANDROID_API__ >= 29
#include <android/font.h>
#include <android/system_fonts.h>
#endif

namespace recomp::gui {

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string basename_of(const std::string& p) {
    const size_t slash = p.find_last_of("/\\");
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}

bool contains_icase(const std::string& hay, const char* needle) {
    return to_lower_ascii(hay).find(to_lower_ascii(needle)) != std::string::npos;
}

inline uint16_t read_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline bool is_wide_cjk_or_emoji(uint32_t cp) noexcept {
    return (cp >= 0x2E80u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) || (cp >= 0xFF01u && cp <= 0xFF60u) ||
           (cp >= 0x1F300u && cp <= 0x1FAFFu) || (cp >= 0x20000u && cp <= 0x2FFFFu);
}

std::string locale_prefix_for(UiLocale loc) {
    switch (loc) {
    case UiLocale::Ja: return "ja";
    case UiLocale::ZhCn: return "zh-hans";
    case UiLocale::ZhTw: return "zh-hant";
    case UiLocale::En:
    default: return "zh-hans"; // Default CJK fallback for English UI
    }
}

#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
struct Utf32Unit {
    uint32_t cp = 0;
    int32_t advance_px = 0;
    int32_t utf16_units = 1;
    std::vector<RasterizedGlyphLayer> layers;
};

struct FaceCacheKey {
    std::string file_path;
    uint32_t collection_index = 0;
    int32_t height_px = 16;
    int32_t effective_weight = 400;
    bool operator==(const FaceCacheKey& o) const noexcept {
        return collection_index == o.collection_index &&
               height_px == o.height_px &&
               effective_weight == o.effective_weight &&
               file_path == o.file_path;
    }
};

struct FaceCacheKeyHash {
    size_t operator()(const FaceCacheKey& k) const noexcept {
        size_t h = std::hash<std::string>{}(k.file_path);
        h ^= std::hash<uint32_t>{}(k.collection_index) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<int32_t>{}(k.height_px) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<int32_t>{}(k.effective_weight) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

struct CachedFace {
    uint64_t face_id = 0;
    FT_Face face = nullptr;
    hb_font_t* hb_font = nullptr;
    bool synthetic_bold = false;
    bool load_failed = false;

    CachedFace() = default;
    CachedFace(const CachedFace&) = delete;
    CachedFace& operator=(const CachedFace&) = delete;
    CachedFace(CachedFace&& o) noexcept
        : face_id(o.face_id), face(o.face), hb_font(o.hb_font),
          synthetic_bold(o.synthetic_bold), load_failed(o.load_failed) {
        o.face = nullptr;
        o.hb_font = nullptr;
    }
    CachedFace& operator=(CachedFace&& o) noexcept {
        if (this != &o) {
            if (hb_font) hb_font_destroy(hb_font);
            if (face) FT_Done_Face(face);
            face_id = o.face_id;
            face = o.face;
            hb_font = o.hb_font;
            synthetic_bold = o.synthetic_bold;
            load_failed = o.load_failed;
            o.face = nullptr;
            o.hb_font = nullptr;
        }
        return *this;
    }
    ~CachedFace() {
        if (hb_font) hb_font_destroy(hb_font);
        if (face) FT_Done_Face(face);
    }
};

struct GlyphCacheKey {
    uint64_t face_id = 0;
    uint32_t glyph_id = 0;
    bool operator==(const GlyphCacheKey& o) const noexcept {
        return face_id == o.face_id && glyph_id == o.glyph_id;
    }
};

struct GlyphCacheKeyHash {
    size_t operator()(const GlyphCacheKey& k) const noexcept {
        size_t h = std::hash<uint64_t>{}(k.face_id);
        h ^= std::hash<uint32_t>{}(k.glyph_id) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

struct CachedGlyphBitmap {
    int32_t bitmap_left = 0;
    int32_t bitmap_top = 0;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> coverage;
    bool has_bitmap = false;
};

struct MeasureCacheKey {
    std::string family_lower;
    int32_t height_px = 16;
    int32_t weight = 400;
    bool italic = false;
    uint8_t locale = 0;
    std::u16string text;
    bool operator==(const MeasureCacheKey& o) const noexcept {
        return height_px == o.height_px && weight == o.weight && italic == o.italic &&
               locale == o.locale && family_lower == o.family_lower && text == o.text;
    }
};

struct MeasureCacheKeyHash {
    size_t operator()(const MeasureCacheKey& k) const noexcept {
        size_t h = std::hash<std::string>{}(k.family_lower);
        h ^= std::hash<std::u16string>{}(k.text) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<int32_t>{}(k.height_px) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<int32_t>{}(k.weight) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= static_cast<size_t>((k.locale << 1) | (k.italic ? 1u : 0u));
        return h;
    }
};

class FreeTypeFontCache {
public:
    static FreeTypeFontCache& instance() {
        static FreeTypeFontCache inst;
        return inst;
    }

    std::mutex mu;
    FT_Library library = nullptr;
    hb_buffer_t* hb_buf = nullptr;
    uint64_t next_face_id = 1;
    std::unordered_map<FaceCacheKey, CachedFace, FaceCacheKeyHash> faces;
    std::unordered_map<GlyphCacheKey, CachedGlyphBitmap, GlyphCacheKeyHash> glyphs;
    std::unordered_map<MeasureCacheKey, int32_t, MeasureCacheKeyHash> measure_cache;

    bool ensure_init_locked() {
        if (!library) {
            if (FT_Init_FreeType(&library) != 0 || !library) {
                library = nullptr;
                return false;
            }
        }
        if (!hb_buf) {
            hb_buf = hb_buffer_create();
            if (!hb_buf || !hb_buffer_allocation_successful(hb_buf)) {
                if (hb_buf) {
                    hb_buffer_destroy(hb_buf);
                    hb_buf = nullptr;
                }
                return false;
            }
        }
        return true;
    }

    void invalidate_all() {
        std::lock_guard<std::mutex> lk(mu);
        measure_cache.clear();
        glyphs.clear();
        faces.clear();
    }

    CachedFace* get_or_open_face_locked(const SystemFontEntry& entry, int32_t height_px, int32_t requested_weight) {
        if (entry.file_path.empty()) return nullptr;
        const int32_t effective_weight = (requested_weight >= 600) ? requested_weight : 400;
        FaceCacheKey key{entry.file_path, entry.collection_index, height_px, effective_weight};
        auto it = faces.find(key);
        if (it != faces.end()) {
            return it->second.load_failed ? nullptr : &it->second;
        }
        if (faces.size() >= 96u) {
            faces.clear();
            glyphs.clear();
        }
        CachedFace cf{};
        cf.face_id = next_face_id++;
        FT_Face face = nullptr;
        if (FT_New_Face(library, entry.file_path.c_str(),
                        static_cast<FT_Long>(entry.collection_index), &face) != 0 || !face) {
            cf.load_failed = true;
            faces.emplace(std::move(key), std::move(cf));
            return nullptr;
        }
        bool variable_weight_applied = false;
        if (requested_weight >= 600 && (face->face_flags & FT_FACE_FLAG_MULTIPLE_MASTERS) != 0) {
            FT_MM_Var* variation = nullptr;
            if (FT_Get_MM_Var(face, &variation) == 0 && variation) {
                std::vector<FT_Fixed> coords(static_cast<size_t>(variation->num_axis));
                bool has_weight_axis = false;
                for (FT_UInt a = 0; a < variation->num_axis; ++a) {
                    const FT_Var_Axis& axis = variation->axis[a];
                    coords[static_cast<size_t>(a)] = axis.def;
                    if (axis.tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
                        const FT_Fixed lo = axis.minimum;
                        const FT_Fixed hi = axis.maximum;
                        if (hi >= static_cast<FT_Fixed>(600) * 65536 && hi > axis.def) {
                            coords[static_cast<size_t>(a)] = std::clamp<FT_Fixed>(
                                static_cast<FT_Fixed>(requested_weight) * 65536, lo, hi);
                            has_weight_axis = true;
                        }
                    }
                }
                if (has_weight_axis &&
                    FT_Set_Var_Design_Coordinates(face, variation->num_axis, coords.data()) == 0) {
                    variable_weight_applied = true;
                }
                FT_Done_MM_Var(library, variation);
            }
        }
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(height_px)) != 0) {
            FT_Done_Face(face);
            cf.load_failed = true;
            faces.emplace(std::move(key), std::move(cf));
            return nullptr;
        }
        hb_font_t* hb_font = hb_ft_font_create_referenced(face);
        if (!hb_font) {
            FT_Done_Face(face);
            cf.load_failed = true;
            faces.emplace(std::move(key), std::move(cf));
            return nullptr;
        }
        const bool face_is_bold = (face->style_flags & FT_STYLE_FLAG_BOLD) != 0;
        cf.face = face;
        cf.hb_font = hb_font;
        cf.synthetic_bold = requested_weight >= 600 && !variable_weight_applied && !face_is_bold;
        auto [inserted, _] = faces.emplace(std::move(key), std::move(cf));
        return &inserted->second;
    }

    const CachedGlyphBitmap* get_or_rasterize_glyph_locked(CachedFace& owned, uint32_t glyph_id, int32_t height_px) {
        GlyphCacheKey gkey{owned.face_id, glyph_id};
        auto git = glyphs.find(gkey);
        if (git != glyphs.end()) {
            return &git->second;
        }
        if (glyphs.size() >= 4096u) {
            glyphs.clear();
        }
        CachedGlyphBitmap out{};
        FT_Int32 load_flags = (height_px <= 24)
            ? (FT_LOAD_DEFAULT | FT_LOAD_TARGET_NORMAL | FT_LOAD_FORCE_AUTOHINT)
            : (FT_LOAD_DEFAULT | FT_LOAD_TARGET_NORMAL);
        if (!owned.synthetic_bold) load_flags |= FT_LOAD_RENDER;
        if (FT_Load_Glyph(owned.face, glyph_id, load_flags) == 0) {
            const FT_GlyphSlot slot = owned.face->glyph;
            bool ok = true;
            if (owned.synthetic_bold) {
                FT_GlyphSlot_Embolden(slot);
                ok = (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) == 0);
            }
            if (ok) {
                const FT_Bitmap& bitmap = slot->bitmap;
                if (bitmap.width > 0 && bitmap.rows > 0 && bitmap.buffer &&
                    bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                    out.bitmap_left = slot->bitmap_left;
                    out.bitmap_top = slot->bitmap_top;
                    out.width = static_cast<int32_t>(bitmap.width);
                    out.height = static_cast<int32_t>(bitmap.rows);
                    out.coverage.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height));
                    const int32_t pitch = bitmap.pitch;
                    for (int32_t row = 0; row < out.height; ++row) {
                        const uint8_t* src = pitch >= 0
                            ? bitmap.buffer + row * pitch
                            : bitmap.buffer + (out.height - 1 - row) * (-pitch);
                        std::memcpy(out.coverage.data() +
                                        static_cast<size_t>(row) * static_cast<size_t>(out.width),
                                    src, static_cast<size_t>(out.width));
                    }
                    out.has_bitmap = true;
                }
            }
        }
        auto [inserted, _] = glyphs.emplace(gkey, std::move(out));
        return &inserted->second;
    }

    ~FreeTypeFontCache() {
        glyphs.clear();
        faces.clear();
        if (hb_buf) {
            hb_buffer_destroy(hb_buf);
            hb_buf = nullptr;
        }
        if (library) {
            FT_Done_FreeType(library);
            library = nullptr;
        }
    }
};

// Shape the UTF-16 input with HarfBuzz over persistent cached FreeType faces.
// The face fallback order is the FontRegistry locale chain; a codepoint is
// assigned to the first face whose cmap actually contains it. The output
// remains one advance per input codepoint so ExtTextOutW(lpDx) and measurement
// share the exact same cell sequence.
bool shape_with_freetype(const std::vector<SystemFontEntry>& chain, int32_t height_px, int32_t requested_weight,
                         const char16_t* text, int32_t count, std::vector<TextGlyphAdvance>* out_advances,
                         int32_t* out_cx, std::vector<RasterizedGlyph>* out_glyphs = nullptr,
                         int32_t* out_ascender_px = nullptr) {
    if (chain.empty() || !text || count <= 0) return false;

    auto& cache = FreeTypeFontCache::instance();
    std::lock_guard<std::mutex> lk(cache.mu);
    if (!cache.ensure_init_locked()) return false;

    std::vector<CachedFace*> faces;
    const size_t max_faces = std::min<size_t>(chain.size(), 16u);
    faces.reserve(max_faces);
    for (size_t i = 0; i < max_faces; ++i) {
        CachedFace* cf = cache.get_or_open_face_locked(chain[i], height_px, requested_weight);
        if (cf) faces.push_back(cf);
    }
    if (faces.empty()) return false;

    std::vector<Utf32Unit> units;
    units.reserve(static_cast<size_t>(std::max(0, count)));
    for (int32_t i = 0; i < count;) {
        const int32_t start = i;
        uint32_t cp = text[i++];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i < count &&
            static_cast<uint32_t>(text[i]) >= 0xDC00u && static_cast<uint32_t>(text[i]) <= 0xDFFFu) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(text[i]) - 0xDC00u));
            ++i;
        }
        Utf32Unit unit{};
        unit.cp = cp;
        unit.utf16_units = i - start;
        units.push_back(std::move(unit));
    }
    if (units.empty()) return false;

    // Assign each codepoint to a real face. Variation selectors, ZWJ and
    // combining marks stay on the preceding base so emoji sequences and
    // combining glyphs are not split across fallback faces.
    std::vector<size_t> face_for(units.size(), 0);
    for (size_t u = 0; u < units.size(); ++u) {
        const uint32_t cp = units[u].cp;
        const bool extend_previous =
            (u > 0) && (cp == 0x200Du || (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
                        (cp >= 0x0300u && cp <= 0x036Fu) || (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
                        (cp >= 0x20D0u && cp <= 0x20FFu));
        if (extend_previous) {
            face_for[u] = face_for[u - 1];
            continue;
        }
        size_t selected = 0;
        for (size_t f = 0; f < faces.size(); ++f) {
            if (FT_Get_Char_Index(faces[f]->face, cp) != 0) {
                selected = f;
                break;
            }
        }
        face_for[u] = selected;
    }

    hb_buffer_t* buffer = cache.hb_buf;
    std::vector<hb_codepoint_t> run_cps;
    std::vector<int64_t> fixed_advances;
    std::vector<int32_t> cluster_origin;

    for (size_t run_begin = 0; run_begin < units.size();) {
        const size_t face_index = face_for[run_begin];
        size_t run_end = run_begin + 1;
        while (run_end < units.size() && face_for[run_end] == face_index) ++run_end;
        const size_t run_len = run_end - run_begin;
        CachedFace& owned = *faces[face_index];

        hb_buffer_clear_contents(buffer);
        hb_buffer_set_direction(buffer, HB_DIRECTION_LTR);
        run_cps.resize(run_len);
        for (size_t i = 0; i < run_len; ++i) run_cps[i] = units[run_begin + i].cp;
        hb_buffer_add_utf32(buffer, run_cps.data(), static_cast<int>(run_len), 0,
                            static_cast<int>(run_len));
        hb_buffer_guess_segment_properties(buffer);
        hb_shape(owned.hb_font, buffer, nullptr, 0);
        unsigned int glyph_count = 0;
        const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer, &glyph_count);
        unsigned int info_count = 0;
        const hb_glyph_info_t* glyph_infos = hb_buffer_get_glyph_infos(buffer, &info_count);
        fixed_advances.assign(run_len, 0);
        for (unsigned int g = 0; g < glyph_count && g < info_count; ++g) {
            const uint32_t cluster = glyph_infos[g].cluster;
            if (cluster < run_len) {
                fixed_advances[cluster] += positions[g].x_advance;
            }
        }
        cluster_origin.resize(run_len);
        int32_t accumulating_width = 0;
        for (size_t i = 0; i < run_len; ++i) {
            cluster_origin[i] = accumulating_width;
            const int32_t advance = static_cast<int32_t>(std::llround(fixed_advances[i] / 64.0));
            units[run_begin + i].advance_px = advance;
            accumulating_width += advance;
        }
        if (out_glyphs) {
            int64_t pen_fixed = 0;
            for (unsigned int g = 0; g < glyph_count && g < info_count; ++g) {
                const uint32_t cluster = glyph_infos[g].cluster;
                if (cluster < run_len) {
                    const CachedGlyphBitmap* cached =
                        cache.get_or_rasterize_glyph_locked(owned, glyph_infos[g].codepoint, height_px);
                    if (cached && cached->has_bitmap) {
                        RasterizedGlyphLayer layer{};
                        const int32_t glyph_origin = static_cast<int32_t>(
                            std::llround((pen_fixed + positions[g].x_offset) / 64.0));
                        layer.left = glyph_origin - cluster_origin[cluster] + cached->bitmap_left;
                        layer.top = cached->bitmap_top;
                        layer.width = cached->width;
                        layer.height = cached->height;
                        layer.coverage = cached->coverage;
                        units[run_begin + cluster].layers.push_back(std::move(layer));
                    }
                }
                pen_fixed += positions[g].x_advance;
            }
        }
        run_begin = run_end;
    }

    int32_t total = 0;
    if (out_advances) out_advances->clear();
    for (const auto& u : units) {
        total += u.advance_px;
        if (out_advances) out_advances->push_back(TextGlyphAdvance{u.cp, u.advance_px});
    }
    if (out_cx) *out_cx = total;
    if (out_ascender_px) {
        const int32_t fallback_asc = std::max<int32_t>(1, height_px - std::max<int32_t>(1, height_px / 8));
        const int32_t ft_asc = static_cast<int32_t>(
            std::llround(faces[0]->face->size->metrics.ascender / 64.0));
        const int32_t max_asc_bound = std::max<int32_t>(1, std::min(fallback_asc, height_px - 1));
        int32_t asc = (ft_asc > 0) ? std::min(ft_asc, max_asc_bound) : max_asc_bound;

        // Ensure mixed Latin/CJK glyphs (especially CJK punctuation like "。"
        // and descenders like g/y) do not get clipped at the bottom edge of a
        // height_px-tall GDI control clip rect.
        int32_t max_above = 0;
        int32_t max_below = 0;
        for (const auto& u : units) {
            for (const auto& layer : u.layers) {
                if (layer.height <= 0) continue;
                max_above = std::max(max_above, layer.top);
                max_below = std::max(max_below, layer.height - layer.top);
            }
        }
        if (max_below > 0 && asc + max_below > height_px) {
            const int32_t fit_bottom = height_px - max_below;
            asc = std::max<int32_t>(1, std::min(asc, fit_bottom));
            if (asc < max_above && max_above <= max_asc_bound) {
                // If pulling up fully would clip the top, compromise symmetrically.
                const int32_t overflow = (max_above + max_below) - height_px;
                asc = std::clamp(max_above - overflow / 2, 1, max_asc_bound);
            }
        }
        *out_ascender_px = asc;
    }
    if (out_glyphs) {
        out_glyphs->clear();
        out_glyphs->reserve(units.size());
        for (auto& unit : units) {
            RasterizedGlyph glyph{};
            glyph.codepoint = unit.cp;
            glyph.advance_px = unit.advance_px;
            glyph.utf16_units = unit.utf16_units;
            glyph.layers = std::move(unit.layers);
            out_glyphs->push_back(std::move(glyph));
        }
    }
    return true;
}
#endif

} // namespace

const char* default_bcp47_for_locale(UiLocale loc) noexcept {
    switch (loc) {
    case UiLocale::Ja: return "ja-JP";
    case UiLocale::ZhCn: return "zh-Hans-CN";
    case UiLocale::ZhTw: return "zh-Hant-TW";
    case UiLocale::En:
    default: return "en-US";
    }
}

uint32_t default_codepage_for_locale(UiLocale loc) noexcept {
    switch (loc) {
    case UiLocale::Ja: return 932u;
    case UiLocale::ZhCn: return 936u;
    case UiLocale::ZhTw: return 950u;
    case UiLocale::En:
    default: return 1252u;
    }
}

size_t FontRegistry::scan_system_fonts() {
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    FreeTypeFontCache::instance().invalidate_all();
#endif
    std::lock_guard<std::mutex> lk(mu_);
    fonts_.clear();
    virtual_reg_fonts_.clear();
    resolved_chain_cache_.clear();

#if defined(__ANDROID__) && __ANDROID_API__ >= 29
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    FT_Library name_library = nullptr;
    if (FT_Init_FreeType(&name_library) != 0) name_library = nullptr;
#endif
    ASystemFontIterator* iter = ASystemFontIterator_open();
    if (iter) {
        while (AFont* font = ASystemFontIterator_next(iter)) {
            const char* raw_path = AFont_getFontFilePath(font);
            if (raw_path && *raw_path) {
                SystemFontEntry e{};
                e.file_path = raw_path;
                e.file_name = basename_of(e.file_path);
                const char* loc = AFont_getLocale(font);
                e.locale = loc ? loc : "";
                e.collection_index = static_cast<uint32_t>(AFont_getCollectionIndex(font));
                e.weight = static_cast<int32_t>(AFont_getWeight(font));
                e.italic = AFont_isItalic(font);
                e.is_mono = contains_icase(e.file_name, "mono");
                e.is_serif = contains_icase(e.file_name, "serif");
                e.is_emoji = contains_icase(e.file_name, "emoji");
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
                if (name_library) {
                    FT_Face named_face = nullptr;
                    if (FT_New_Face(name_library, e.file_path.c_str(),
                                    static_cast<FT_Long>(e.collection_index), &named_face) == 0 &&
                        named_face) {
                        if (named_face->family_name) e.family_name = named_face->family_name;
                        if (named_face->style_name) e.style_name = named_face->style_name;
                        e.is_mono = e.is_mono || (named_face->face_flags & FT_FACE_FLAG_FIXED_WIDTH) != 0;
                        FT_Done_Face(named_face);
                    }
                }
#endif
                if (e.family_name.empty()) {
                    // Keep synthetic/non-FreeType entries enumerable.
                    e.family_name = e.file_name;
                    const size_t dot = e.family_name.find_last_of('.');
                    if (dot != std::string::npos) e.family_name.resize(dot);
                }
                if (e.style_name.empty()) e.style_name = e.italic ? "Italic" : "Regular";
                fonts_.push_back(e);

                // Synchronize into virtual HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts (B.2.4.1 #3)
                std::string reg_key = e.file_name;
                if (!e.locale.empty()) {
                    reg_key += " [" + e.locale + "]";
                }
                if (e.collection_index > 0) {
                    reg_key += " #" + std::to_string(e.collection_index);
                }
                reg_key += " (TrueType)";
                virtual_reg_fonts_.push_back(VirtualRegFontEntry{
                    std::move(reg_key), e.file_name, e.file_path, e.collection_index});
            }
            AFont_close(font);
        }
        ASystemFontIterator_close(iter);
    }
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    if (name_library) FT_Done_FreeType(name_library);
#endif
#endif
    scanned_ = true;
    return fonts_.size();
}

void FontRegistry::register_synthetic_font_for_test(const SystemFontEntry& entry) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        fonts_.push_back(entry);
        resolved_chain_cache_.clear();
        std::string reg_key = entry.file_name;
        if (!entry.locale.empty()) reg_key += " [" + entry.locale + "]";
        reg_key += " (TrueType)";
        virtual_reg_fonts_.push_back(VirtualRegFontEntry{reg_key, entry.file_name, entry.file_path, entry.collection_index});
    }
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    FreeTypeFontCache::instance().invalidate_all();
#endif
}

size_t FontRegistry::discovered_font_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return fonts_.size();
}

std::vector<SystemFontEntry> FontRegistry::snapshot_system_fonts() const {
    std::lock_guard<std::mutex> lk(mu_);
    return fonts_;
}

std::vector<VirtualRegFontEntry> FontRegistry::snapshot_virtual_registry_fonts() const {
    std::lock_guard<std::mutex> lk(mu_);
    return virtual_reg_fonts_;
}

const SystemFontEntry* FontRegistry::find_best_face_locked(const std::string& locale_prefix, bool mono, bool emoji,
                                                           int32_t weight, bool italic) const {
    const SystemFontEntry* best = nullptr;
    int best_score = -100000;
    const std::string lp_lower = to_lower_ascii(locale_prefix);

    for (const auto& f : fonts_) {
        if (emoji && !f.is_emoji) continue;
        if (!emoji && f.is_emoji) continue;
        if (mono && !f.is_mono) continue;

        int score = 0;
        const std::string fl = to_lower_ascii(f.locale);
        if (!lp_lower.empty()) {
            if (fl.rfind(lp_lower, 0) == 0) {
                score += 1000;
            } else if (fl.find(lp_lower) != std::string::npos) {
                score += 700;
            } else {
                continue;
            }
        }
        if (!f.is_serif) score += 80;
        if (f.italic == italic) score += 50;
        score -= std::abs(f.weight - weight) / 10;
        if (score > best_score) {
            best_score = score;
            best = &f;
        }
    }
    return best;
}

const SystemFontEntry* FontRegistry::find_latin_sans_locked(int32_t weight, bool italic) const {
    const SystemFontEntry* best = nullptr;
    int best_score = -100000;
    for (const auto& f : fonts_) {
        if (f.is_emoji || f.is_mono || f.is_serif) continue;
        int score = 0;
        if (contains_icase(f.file_name, "roboto")) score += 500;
        if (f.locale.empty() || to_lower_ascii(f.locale).rfind("en", 0) == 0) score += 200;
        if (f.italic == italic) score += 50;
        score -= std::abs(f.weight - weight) / 10;
        if (score > best_score) {
            best_score = score;
            best = &f;
        }
    }
    if (!best && !fonts_.empty()) best = &fonts_[0];
    return best;
}

ResolvedFontChain FontRegistry::resolve_family(const std::string& win_family, int32_t weight, bool italic) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (cached_chain_locale_ != active_locale_) {
        resolved_chain_cache_.clear();
        cached_chain_locale_ = active_locale_;
    }
    const std::string fam = to_lower_ascii(win_family);
    const ResolveCacheKey cache_key{fam, weight, italic};
    if (auto cit = resolved_chain_cache_.find(cache_key); cit != resolved_chain_cache_.end()) {
        ResolvedFontChain cached = cit->second;
        cached.requested_family = win_family;
        return cached;
    }

    ResolvedFontChain chain{};
    chain.requested_family = win_family;
    chain.locale = active_locale_;

    auto push_unique = [&](const SystemFontEntry* f) {
        if (!f) return;
        for (const auto& ex : chain.faces) {
            if (ex.file_path == f->file_path && ex.collection_index == f->collection_index) return;
        }
        chain.faces.push_back(*f);
    };
    const SystemFontEntry* latin = find_latin_sans_locked(weight, italic);
    const SystemFontEntry* zh_hans = find_best_face_locked("zh-hans", false, false, weight, italic);
    const SystemFontEntry* zh_hant = find_best_face_locked("zh-hant", false, false, weight, italic);
    const SystemFontEntry* ja = find_best_face_locked("ja", false, false, weight, italic);
    const SystemFontEntry* emoji = find_best_face_locked("", false, true, 400, false);
    const SystemFontEntry* mono = find_best_face_locked("", true, false, weight, italic);

    const std::string active_cjk_prefix = locale_prefix_for(active_locale_);
    const SystemFontEntry* active_cjk =
        (active_cjk_prefix == "ja") ? ja : (active_cjk_prefix == "zh-hant" ? zh_hant : zh_hans);

    // Enumerated Android families must resolve back to the face the user
    // picked, not to the generic locale fallback used for unknown Windows
    // aliases. Prefer the closest real SFNT style of that exact family.
    const SystemFontEntry* exact_family = nullptr;
    int32_t exact_score = -100000;
    for (const auto& f : fonts_) {
        if (f.is_emoji || to_lower_ascii(f.family_name) != fam) continue;
        int32_t score = 10000 - std::abs(f.weight - weight) / 10;
        if (f.italic == italic) score += 100;
        if (score > exact_score) {
            exact_score = score;
            exact_family = &f;
        }
    }
    if (exact_family) {
        push_unique(exact_family);
        if (!exact_family->is_mono) push_unique(latin);
        push_unique(active_cjk);
        push_unique(emoji);
        if (resolved_chain_cache_.size() >= 256u) resolved_chain_cache_.clear();
        resolved_chain_cache_.emplace(cache_key, chain);
        return chain;
    }

    // Exact Appendix B.2.4.1 alias & locale-aware fallback rules
    if (fam == "meiryo ui" || fam == "meiryo" || fam == "ms ui gothic" || fam == "ms gothic" || fam == "yu gothic") {
        push_unique(ja);
        push_unique(latin);
        push_unique(emoji);
    } else if (fam == "microsoft yahei" || fam == "simhei" || fam == "simsun" || fam == "nsimsun") {
        push_unique(zh_hans);
        push_unique(latin);
        push_unique(emoji);
    } else if (fam == "microsoft jhenghei" || fam == "pmingliu" || fam == "mingliu") {
        push_unique(zh_hant);
        push_unique(latin);
        push_unique(emoji);
    } else if (fam == "consolas" || fam == "courier new" || fam == "fixedsys" || fam == "lucida console") {
        push_unique(mono ? mono : latin);
        push_unique(active_cjk);
        push_unique(emoji);
    } else if (fam == "tahoma") {
        if (active_locale_ == UiLocale::ZhCn) {
            push_unique(zh_hans);
            push_unique(latin);
        } else if (active_locale_ == UiLocale::ZhTw) {
            push_unique(zh_hant);
            push_unique(latin);
        } else if (active_locale_ == UiLocale::Ja) {
            push_unique(ja);
            push_unique(latin);
        } else {
            push_unique(latin);
            push_unique(zh_hans);
        }
        push_unique(emoji);
    } else {
        // Segoe UI / Arial / MS Shell Dlg 2 / generic
        push_unique(latin);
        push_unique(active_cjk);
        push_unique(emoji);
    }

    if (chain.faces.empty() && !fonts_.empty()) {
        chain.faces.push_back(fonts_[0]);
    }
    if (resolved_chain_cache_.size() >= 256u) resolved_chain_cache_.clear();
    resolved_chain_cache_.emplace(cache_key, chain);
    return chain;
}

uint32_t FontRegistry::read_sfnt_table(const SystemFontEntry& face, uint32_t gdi_table_tag, uint32_t offset,
                                       void* out_buf, uint32_t buf_size) const {
    if (face.file_path.empty()) return 0xFFFFFFFFu;
    std::FILE* fp = std::fopen(face.file_path.c_str(), "rb");
    if (!fp) return 0xFFFFFFFFu;

    std::fseek(fp, 0, SEEK_END);
    const long fsize_raw = std::ftell(fp);
    if (fsize_raw <= 0) {
        std::fclose(fp);
        return 0xFFFFFFFFu;
    }
    const size_t fsize = static_cast<size_t>(fsize_raw);
    std::fseek(fp, 0, SEEK_SET);
    std::vector<uint8_t> data(fsize);
    if (std::fread(data.data(), 1, fsize, fp) != fsize) {
        std::fclose(fp);
        return 0xFFFFFFFFu;
    }
    std::fclose(fp);

    // Table tag 0 => return full font file slice
    if (gdi_table_tag == 0u) {
        if (offset >= fsize) return 0u;
        const size_t avail = fsize - offset;
        if (!out_buf || buf_size == 0u) return static_cast<uint32_t>(avail);
        const size_t to_copy = std::min<size_t>(avail, buf_size);
        std::memcpy(out_buf, data.data() + offset, to_copy);
        return static_cast<uint32_t>(to_copy);
    }

    // Resolve TTC collection_index subfont offset if file begins with "ttcf"
    size_t sfnt_off = 0;
    if (fsize >= 16 && std::memcmp(data.data(), "ttcf", 4) == 0) {
        const uint32_t num_fonts = read_be32(data.data() + 8);
        if (num_fonts == 0) return 0xFFFFFFFFu;
        const uint32_t idx = std::min<uint32_t>(face.collection_index, num_fonts - 1u);
        if (12u + static_cast<size_t>(idx) * 4u + 4u > fsize) return 0xFFFFFFFFu;
        sfnt_off = read_be32(data.data() + 12u + static_cast<size_t>(idx) * 4u);
    }
    if (sfnt_off + 12u > fsize) return 0xFFFFFFFFu;

    const uint16_t num_tables = read_be16(data.data() + sfnt_off + 4u);
    const uint8_t want_tag[4] = {
        static_cast<uint8_t>((gdi_table_tag >> 0) & 0xFFu),
        static_cast<uint8_t>((gdi_table_tag >> 8) & 0xFFu),
        static_cast<uint8_t>((gdi_table_tag >> 16) & 0xFFu),
        static_cast<uint8_t>((gdi_table_tag >> 24) & 0xFFu),
    };

    for (uint16_t i = 0; i < num_tables; ++i) {
        const size_t rec = sfnt_off + 12u + static_cast<size_t>(i) * 16u;
        if (rec + 16u > fsize) break;
        if (std::memcmp(data.data() + rec, want_tag, 4) == 0) {
            const uint32_t tbl_off = read_be32(data.data() + rec + 8u);
            const uint32_t tbl_len = read_be32(data.data() + rec + 12u);
            if (static_cast<size_t>(tbl_off) + tbl_len > fsize) return 0xFFFFFFFFu;
            if (offset >= tbl_len) return 0u;
            const size_t avail = tbl_len - offset;
            if (!out_buf || buf_size == 0u) return static_cast<uint32_t>(avail);
            const size_t to_copy = std::min<size_t>(avail, buf_size);
            std::memcpy(out_buf, data.data() + tbl_off + offset, to_copy);
            return static_cast<uint32_t>(to_copy);
        }
    }
    return 0xFFFFFFFFu;
}

bool FontRegistry::measure_utf16(const std::string& win_family, int32_t height_px, int32_t weight,
                                 bool italic, const char16_t* text, int32_t count, const int32_t* lp_dx,
                                 int32_t* out_cx, int32_t* out_cy,
                                 std::vector<TextGlyphAdvance>* out_advances) const {
    const int32_t h = (height_px > 0) ? height_px : 16;
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    if (!lp_dx && text && count > 0) {
        const bool cacheable = (!out_advances && count <= 128);
        MeasureCacheKey mkey{};
        if (cacheable) {
            mkey.family_lower = to_lower_ascii(win_family);
            mkey.height_px = h;
            mkey.weight = weight;
            mkey.italic = italic;
            mkey.locale = static_cast<uint8_t>(active_locale());
            mkey.text.assign(text, static_cast<size_t>(count));
            auto& cache = FreeTypeFontCache::instance();
            std::lock_guard<std::mutex> lk(cache.mu);
            if (auto mit = cache.measure_cache.find(mkey); mit != cache.measure_cache.end()) {
                if (out_cx) *out_cx = mit->second;
                if (out_cy) *out_cy = h;
                return true;
            }
        }
        const ResolvedFontChain chain = resolve_family(win_family, weight, italic);
        int32_t shaped_width = 0;
        if (shape_with_freetype(chain.faces, h, weight, text, count, out_advances, &shaped_width)) {
            if (cacheable) {
                auto& cache = FreeTypeFontCache::instance();
                std::lock_guard<std::mutex> lk(cache.mu);
                if (cache.measure_cache.size() >= 2048u) cache.measure_cache.clear();
                cache.measure_cache.emplace(std::move(mkey), shaped_width);
            }
            if (out_cx) *out_cx = shaped_width;
            if (out_cy) *out_cy = h;
            return true;
        }
    }
#endif
    const int32_t ascii_adv = std::max<int32_t>(4, (h * 9 + 8) / 16);
    const int32_t wide_adv = h;

    int32_t total_w = 0;
    if (out_advances) out_advances->clear();

    if (text && count > 0) {
        int32_t i = 0;
        while (i < count) {
            uint32_t cp = text[i];
            int32_t units = 1;
            if (cp >= 0xD800u && cp <= 0xDBFFu && (i + 1) < count &&
                text[i + 1] >= 0xDC00u && text[i + 1] <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(text[i + 1]) - 0xDC00u));
                units = 2;
            }
            int32_t adv = 0;
            if (lp_dx) {
                for (int32_t u = 0; u < units; ++u) adv += lp_dx[i + u];
            } else {
                adv = is_wide_cjk_or_emoji(cp) ? wide_adv : ascii_adv;
            }
            total_w += adv;
            if (out_advances) out_advances->push_back(TextGlyphAdvance{cp, adv});
            i += units;
        }
    }

    if (out_cx) *out_cx = total_w;
    if (out_cy) *out_cy = h;
    return true;
}

bool FontRegistry::rasterize_utf16(const std::string& win_family, int32_t height_px, int32_t weight,
                                   bool italic, const char16_t* text, int32_t count, int32_t* out_cx,
                                   int32_t* out_cy, std::vector<RasterizedGlyph>* out_glyphs,
                                   int32_t* out_ascender_px) const {
    if (!out_glyphs) return false;
    out_glyphs->clear();
    const int32_t h = (height_px > 0) ? height_px : 16;
    if (out_ascender_px) *out_ascender_px = std::max<int32_t>(1, h - std::max<int32_t>(1, h / 8));
#if defined(RECOMP_HAS_FREETYPE) && defined(RECOMP_HAS_HARFBUZZ)
    if (text && count > 0) {
        const ResolvedFontChain chain = resolve_family(win_family, weight, italic);
        int32_t shaped_width = 0;
        if (shape_with_freetype(chain.faces, h, weight, text, count, nullptr, &shaped_width, out_glyphs,
                                out_ascender_px)) {
            if (out_cx) *out_cx = shaped_width;
            if (out_cy) *out_cy = h;
            return true;
        }
    }
#else
    (void)win_family;
    (void)weight;
    (void)italic;
    (void)text;
    (void)count;
    (void)out_cx;
    (void)out_cy;
#endif
    return false;
}

} // namespace recomp::gui
