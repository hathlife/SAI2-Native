#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace recomp::gui {

enum class UiLocale : uint8_t {
    En = 0,
    Ja = 1,
    ZhCn = 2,
    ZhTw = 3,
};

struct SystemFontEntry {
    std::string file_path;
    std::string file_name;
    std::string locale;         // BCP-47 tag from AFont_getLocale (e.g. "zh-Hans", "zh-Hant", "ja")
    std::string family_name;    // real SFNT family from FreeType, exposed through EnumFontFamiliesExW
    std::string style_name;     // real SFNT style (e.g. Regular, Bold Italic)
    uint32_t collection_index = 0; // TTC subfont index from AFont_getCollectionIndex!
    int32_t weight = 400;
    bool italic = false;
    bool is_mono = false;
    bool is_serif = false;
    bool is_emoji = false;
};

struct VirtualRegFontEntry {
    std::string value_name; // e.g. "NotoSansCJK-Regular [ja] (TrueType)"
    std::string file_name;  // e.g. "NotoSansCJK-Regular.ttc"
    std::string host_path;
    uint32_t collection_index = 0;
};

struct TextGlyphAdvance {
    uint32_t codepoint = 0;
    int32_t advance_px = 0;
};

struct RasterizedGlyphLayer {
    int32_t left = 0;       // from the shaped pen origin
    int32_t top = 0;        // FreeType bitmap_top: pixels above baseline
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> coverage; // width * height, 8-bit coverage
};

struct RasterizedGlyph {
    uint32_t codepoint = 0;
    int32_t advance_px = 0;
    int32_t utf16_units = 1;
    std::vector<RasterizedGlyphLayer> layers; // combining marks share a cell
};

struct ResolvedFontChain {
    std::string requested_family;
    UiLocale locale = UiLocale::En;
    std::vector<SystemFontEntry> faces; // [primary, fallback1, fallback2, ...]
};

// Shared Font Discovery (NDK ASystemFontIterator), TTC Subfont Preservation,
// Virtual Registry HKLM\...\Fonts Sync, SFNT GetFontData, and Shared Text Measurement.
class FontRegistry {
public:
    static FontRegistry& instance() {
        static FontRegistry inst;
        return inst;
    }

    void set_active_locale(UiLocale loc) noexcept { active_locale_ = loc; }
    UiLocale active_locale() const noexcept { return active_locale_; }

    // Enumerates Android system fonts via NDK ASystemFontIterator (API 29+), preserving
    // AFont_getLocale and AFont_getCollectionIndex, and populates virtual HKLM\...\Fonts.
    size_t scan_system_fonts();

    // Resolve a Win32 font family name ("Tahoma", "Meiryo UI", "Microsoft YaHei", "Consolas", etc.)
    // into a locale-aware primary + CJK/Emoji fallback chain (Appendix B.2.4.1).
    ResolvedFontChain resolve_family(const std::string& win_family, int32_t weight = 400, bool italic = false) const;

    // Reads raw SFNT table bytes (or full font file when table_tag == 0) honoring TTC collection_index!
    // table_tag uses Win32 GDI little-endian 4CC order (e.g., 'daeh' for "head", 'pamc' for "cmap").
    uint32_t read_sfnt_table(const SystemFontEntry& face, uint32_t gdi_table_tag, uint32_t offset,
                             void* out_buf, uint32_t buf_size) const;

    // Shared measurement pipeline used by BOTH GetTextExtentPoint32W and ExtTextOutW(lpDx).
    bool measure_utf16(const std::string& win_family, int32_t height_px, int32_t weight, bool italic,
                       const char16_t* text, int32_t count, const int32_t* lp_dx,
                       int32_t* out_cx, int32_t* out_cy,
                       std::vector<TextGlyphAdvance>* out_advances = nullptr) const;

    // HarfBuzz-shaped, FreeType-rasterized glyph cells for ExtTextOutW. Each
    // entry represents one Unicode codepoint; combining marks/ligature layers
    // remain attached to their HarfBuzz cluster.
    bool rasterize_utf16(const std::string& win_family, int32_t height_px, int32_t weight, bool italic,
                         const char16_t* text, int32_t count, int32_t* out_cx, int32_t* out_cy,
                         std::vector<RasterizedGlyph>* out_glyphs,
                         int32_t* out_ascender_px = nullptr) const;

    size_t discovered_font_count() const;
    std::vector<SystemFontEntry> snapshot_system_fonts() const;
    std::vector<VirtualRegFontEntry> snapshot_virtual_registry_fonts() const;

    // Exposed for tests to inject synthetic font descriptors on non-Android hosts
    void register_synthetic_font_for_test(const SystemFontEntry& entry);

private:
    struct ResolveCacheKey {
        std::string family_lower;
        int32_t weight = 400;
        bool italic = false;
        bool operator==(const ResolveCacheKey& o) const noexcept {
            return weight == o.weight && italic == o.italic && family_lower == o.family_lower;
        }
    };
    struct ResolveCacheKeyHash {
        size_t operator()(const ResolveCacheKey& k) const noexcept {
            size_t h = std::hash<std::string>{}(k.family_lower);
            h ^= std::hash<int32_t>{}(k.weight) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= static_cast<size_t>(k.italic ? 1u : 0u) + 0x9e3779b9u + (h << 6) + (h >> 2);
            return h;
        }
    };

    const SystemFontEntry* find_best_face_locked(const std::string& locale_prefix, bool mono, bool emoji,
                                                 int32_t weight, bool italic) const;
    const SystemFontEntry* find_latin_sans_locked(int32_t weight, bool italic) const;

    mutable std::mutex mu_;
    UiLocale active_locale_ = UiLocale::En;
    bool scanned_ = false;
    std::vector<SystemFontEntry> fonts_;
    std::vector<VirtualRegFontEntry> virtual_reg_fonts_;
    mutable UiLocale cached_chain_locale_ = UiLocale::En;
    mutable std::unordered_map<ResolveCacheKey, ResolvedFontChain, ResolveCacheKeyHash> resolved_chain_cache_;
};

const char* default_bcp47_for_locale(UiLocale loc) noexcept;
uint32_t default_codepage_for_locale(UiLocale loc) noexcept;

} // namespace recomp::gui
