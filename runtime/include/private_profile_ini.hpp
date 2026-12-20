#pragma once

#include <cstdint>
#include <string>

namespace recomp::os {

// Clean-room line-preserving Win32 PrivateProfile INI HLE (Appendix I.1.5 #3).
// - Zero third-party INI libraries, zero Wine source copied (clean LGPL boundary).
// - Preserves untouched sections, keys, `;` comments, blank lines, and original encoding byte-for-byte.
// - Exact Win32 lexing: `=` only delimiter, leading `;` only comment (`#RRGGBB` and inline `;` intact),
//   case-insensitive section/key matching, paired outer quote stripping, first-match-wins on duplicates.
// - Full `\0\0` section/key enumeration, exact truncation lengths, atomic temp+fsync+rename writeback,
//   SAF lease flush integration, and built-in `sai2.ini` `[locale]` interception for en/ja/zh-cn/zh-tw.
class PrivateProfileStore {
public:
    static PrivateProfileStore& instance();

    uint32_t get_string_w(const char16_t* app_name, const char16_t* key_name, const char16_t* default_val,
                          char16_t* out_buf, uint32_t out_chars, const char16_t* file_name);

    uint32_t get_int_w(const char16_t* app_name, const char16_t* key_name, int32_t default_val,
                       const char16_t* file_name);

    bool write_string_w(const char16_t* app_name, const char16_t* key_name, const char16_t* value,
                        const char16_t* file_name);

    void clear_cache();
};

} // namespace recomp::os
