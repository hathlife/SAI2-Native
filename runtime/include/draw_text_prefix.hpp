#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace recomp::gui {

struct DrawTextPrefixResult {
    std::u16string text;            // displayed UTF-16, without mnemonic '&'
    std::vector<uint8_t> underline; // per displayed UTF-16 code unit, 0 or 1
};

// Win32 DrawText prefix rules with the localized-menu behavior used by SAI:
// "&" is removed and underlines the nearest ASCII letter to its right, even
// when punctuation such as "(...)" lies between them. "&&" displays one
// literal ampersand and does not underline anything. DT_NOPREFIX leaves the
// input untouched and returns an empty underline mask.
inline DrawTextPrefixResult decode_draw_text_prefix(const char16_t* input, int32_t count,
                                                    bool interpret_prefix) {
    DrawTextPrefixResult result{};
    if (!input || count <= 0) return result;
    result.text.reserve(static_cast<size_t>(count));
    if (!interpret_prefix) {
        result.text.assign(input, input + count);
        return result;
    }
    result.underline.reserve(static_cast<size_t>(count));
    bool pending_mnemonic = false;
    for (int32_t i = 0; i < count; ++i) {
        const char16_t ch = input[i];
        if (ch == u'&') {
            if (i + 1 < count && input[i + 1] == u'&') {
                result.text.push_back(u'&');
                result.underline.push_back(0u);
                pending_mnemonic = false;
                ++i;
            } else {
                pending_mnemonic = true;
            }
            continue;
        }
        result.text.push_back(ch);
        const bool english_letter = (ch >= u'A' && ch <= u'Z') || (ch >= u'a' && ch <= u'z');
        const bool marked = pending_mnemonic && english_letter;
        result.underline.push_back(marked ? 1u : 0u);
        if (marked) pending_mnemonic = false;
    }
    return result;
}

} // namespace recomp::gui
