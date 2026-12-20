#include "font_registry.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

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
    std::lock_guard<std::mutex> lk(mu_);
    fonts_.clear();
    virtual_reg_fonts_.clear();

#if defined(__ANDROID__) && __ANDROID_API__ >= 29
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
#endif
    scanned_ = true;
    return fonts_.size();
}

void FontRegistry::register_synthetic_font_for_test(const SystemFontEntry& entry) {
    std::lock_guard<std::mutex> lk(mu_);
    fonts_.push_back(entry);
    std::string reg_key = entry.file_name;
    if (!entry.locale.empty()) reg_key += " [" + entry.locale + "]";
    reg_key += " (TrueType)";
    virtual_reg_fonts_.push_back(VirtualRegFontEntry{reg_key, entry.file_name, entry.file_path, entry.collection_index});
}

size_t FontRegistry::discovered_font_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return fonts_.size();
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

    const std::string fam = to_lower_ascii(win_family);
    const SystemFontEntry* latin = find_latin_sans_locked(weight, italic);
    const SystemFontEntry* zh_hans = find_best_face_locked("zh-hans", false, false, weight, italic);
    const SystemFontEntry* zh_hant = find_best_face_locked("zh-hant", false, false, weight, italic);
    const SystemFontEntry* ja = find_best_face_locked("ja", false, false, weight, italic);
    const SystemFontEntry* emoji = find_best_face_locked("", false, true, 400, false);
    const SystemFontEntry* mono = find_best_face_locked("", true, false, weight, italic);

    const std::string active_cjk_prefix = locale_prefix_for(active_locale_);
    const SystemFontEntry* active_cjk =
        (active_cjk_prefix == "ja") ? ja : (active_cjk_prefix == "zh-hant" ? zh_hant : zh_hans);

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

bool FontRegistry::measure_utf16(const std::string& /*win_family*/, int32_t height_px, int32_t /*weight*/,
                                 bool /*italic*/, const char16_t* text, int32_t count, const int32_t* lp_dx,
                                 int32_t* out_cx, int32_t* out_cy,
                                 std::vector<TextGlyphAdvance>* out_advances) const {
    const int32_t h = (height_px > 0) ? height_px : 16;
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

} // namespace recomp::gui
