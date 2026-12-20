// GDI / FreeType / HarfBuzz text shaping & CJK font fallback skeleton (WP2.2 / Appendix I.1.6).
// Coordinates with Android AFontMatcher + AFont_getCollectionIndex for en/ja/zh-cn/zh-tw TTC faces.

#include <cstdint>
#include <string_view>

namespace recomp::gui {

enum class UiLocale : uint8_t {
    En = 0,
    Ja = 1,
    ZhCn = 2,
    ZhTw = 3,
};

const char* default_bcp47_for_locale(UiLocale loc) noexcept {
    switch (loc) {
    case UiLocale::Ja:
        return "ja-JP";
    case UiLocale::ZhCn:
        return "zh-Hans-CN";
    case UiLocale::ZhTw:
        return "zh-Hant-TW";
    case UiLocale::En:
    default:
        return "en-US";
    }
}

uint32_t default_codepage_for_locale(UiLocale loc) noexcept {
    switch (loc) {
    case UiLocale::Ja:
        return 932u;
    case UiLocale::ZhCn:
        return 936u;
    case UiLocale::ZhTw:
        return 950u;
    case UiLocale::En:
    default:
        return 1252u;
    }
}

} // namespace recomp::gui
