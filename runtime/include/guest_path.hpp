#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace recomp::io {

// Minimal UTF-16LE <-> UTF-8 conversion helpers for Win32 W-API HLE boundaries.
inline std::string utf16_to_utf8(const char16_t* ws) {
    std::string out;
    if (!ws) return out;
    for (size_t i = 0; ws[i] != 0; ++i) {
        uint32_t cp = ws[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && ws[i + 1] >= 0xDC00u && ws[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(ws[i + 1]) - 0xDC00u));
            ++i;
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

inline std::u16string utf8_to_utf16(std::string_view s) {
    std::u16string out;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = static_cast<uint8_t>(s[i++]);
        if (cp < 0x80u) {
            out.push_back(static_cast<char16_t>(cp));
        } else if ((cp & 0xE0u) == 0xC0u && i < s.size()) {
            cp = ((cp & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i++]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
        } else if ((cp & 0xF0u) == 0xE0u && i + 1 < s.size()) {
            cp = ((cp & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i]) & 0x3Fu) << 6) |
                 (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
            i += 2;
            out.push_back(static_cast<char16_t>(cp));
        } else if ((cp & 0xF8u) == 0xF0u && i + 2 < s.size()) {
            cp = ((cp & 0x07u) << 18) | ((static_cast<uint8_t>(s[i]) & 0x3Fu) << 12) |
                 ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) | (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
            i += 3;
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
        } else {
            out.push_back(u'?');
        }
    }
    return out;
}

// Virtual Windows drive -> Android sandbox root mapping (case-insensitive resolution in WP1.2).
struct SandboxPathConfig {
    std::string c_drive_root;
    std::string saf_shadow_root;
};

inline std::string normalize_win_separators(std::string_view win_path) {
    if (win_path.rfind("\\\\?\\", 0) == 0) {
        win_path.remove_prefix(4);
    }
    std::string res(win_path);
    for (char& ch : res) {
        if (ch == '\\') ch = '/';
    }
    return res;
}

} // namespace recomp::io
