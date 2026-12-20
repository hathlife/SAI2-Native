#include "private_profile_ini.hpp"

#include "guest_path.hpp"
#include "ntdll_kernel_hle.hpp"
#include "saf_lease_table.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace recomp::os {

namespace {

enum class IniEncoding : uint8_t {
    Utf16LeBom,
    Utf8Bom,
    Utf8NoBom,
    AnsiActiveCp,
};

enum class LineKind : uint8_t {
    BlankOrComment,
    Section,
    KeyValue,
};

struct IniLine {
    LineKind kind = LineKind::BlankOrComment;
    std::u16string raw;          // Exact line text without trailing CR/LF
    std::u16string section_orig; // Original case for Section lines
    std::u16string section_low;  // Owning section lowercased
    std::u16string key_orig;     // Original case for KeyValue lines
    std::u16string key_low;      // Key lowercased
    std::u16string value;        // Raw value after `=` (trimmed of trailing spaces)
};

struct CachedIniFile {
    std::string host_path;
    std::string win_path;
    IniEncoding encoding = IniEncoding::Utf8NoBom;
    std::u16string line_ending = u"\r\n";
    int64_t mtime_ns = -1;
    uint64_t file_size = 0;
    bool loaded_from_disk = false;
    std::vector<IniLine> lines;
};

std::u16string to_lower_u16(const std::u16string& s) {
    std::u16string out;
    out.reserve(s.size());
    for (char16_t c : s) {
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c - u'A' + u'a');
        out.push_back(c);
    }
    return out;
}

std::u16string trim_ws_u16(const std::u16string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == u' ' || s[a] == u'\t')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == u' ' || s[b - 1] == u'\t')) --b;
    return s.substr(a, b - a);
}

std::u16string strip_paired_quotes(const std::u16string& s) {
    if (s.size() >= 2) {
        if ((s.front() == u'"' && s.back() == u'"') || (s.front() == u'\'' && s.back() == u'\'')) {
            return s.substr(1, s.size() - 2);
        }
    }
    return s;
}

bool is_valid_utf8(const uint8_t* data, size_t len) noexcept {
    size_t i = 0;
    while (i < len) {
        const uint8_t c = data[i];
        if (c < 0x80u) {
            ++i;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (i + 1 >= len || (data[i + 1] & 0xC0u) != 0x80u || (c & 0x1Eu) == 0) return false;
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2 >= len || (data[i + 1] & 0xC0u) != 0x80u || (data[i + 2] & 0xC0u) != 0x80u) return false;
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3 >= len || (data[i + 1] & 0xC0u) != 0x80u || (data[i + 2] & 0xC0u) != 0x80u ||
                (data[i + 3] & 0xC0u) != 0x80u)
                return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

bool get_file_stat(const std::string& path, int64_t& mtime_ns, uint64_t& size_out) noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return false;
    mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + static_cast<int64_t>(st.st_mtim.tv_nsec);
    size_out = static_cast<uint64_t>(st.st_size);
    return true;
#else
    (void)path;
    mtime_ns = 0;
    size_out = 0;
    return false;
#endif
}

std::u16string decode_bytes_to_u16(const std::vector<uint8_t>& raw, IniEncoding& out_enc) {
    if (raw.size() >= 2 && raw[0] == 0xFFu && raw[1] == 0xFEu) {
        out_enc = IniEncoding::Utf16LeBom;
        const size_t n = (raw.size() - 2) / 2;
        std::u16string out(n, 0);
        if (n > 0) std::memcpy(out.data(), raw.data() + 2, n * 2);
        return out;
    }
    if (raw.size() >= 3 && raw[0] == 0xEFu && raw[1] == 0xBBu && raw[2] == 0xBFu) {
        out_enc = IniEncoding::Utf8Bom;
        return recomp::io::utf8_to_utf16(
            std::string_view(reinterpret_cast<const char*>(raw.data() + 3), raw.size() - 3));
    }
    if (is_valid_utf8(raw.data(), raw.size())) {
        out_enc = IniEncoding::Utf8NoBom;
        return recomp::io::utf8_to_utf16(
            std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
    }
    out_enc = IniEncoding::AnsiActiveCp;
    const uint32_t cp = hle_GetACP();
    const int32_t need = hle_MultiByteToWideChar(
        cp, reinterpret_cast<const char*>(raw.data()), static_cast<int32_t>(raw.size()), nullptr, 0);
    if (need <= 0) return {};
    std::u16string out(static_cast<size_t>(need), 0);
    hle_MultiByteToWideChar(
        cp, reinterpret_cast<const char*>(raw.data()), static_cast<int32_t>(raw.size()), out.data(), need);
    return out;
}

std::vector<uint8_t> encode_u16_to_bytes(const std::u16string& text, IniEncoding enc) {
    std::vector<uint8_t> out;
    if (enc == IniEncoding::Utf16LeBom) {
        out.resize(2 + text.size() * 2);
        out[0] = 0xFFu;
        out[1] = 0xFEu;
        if (!text.empty()) std::memcpy(out.data() + 2, text.data(), text.size() * 2);
        return out;
    }
    if (enc == IniEncoding::Utf8Bom || enc == IniEncoding::Utf8NoBom) {
        const std::string u8 = recomp::io::utf16_to_utf8(text.c_str());
        if (enc == IniEncoding::Utf8Bom) {
            out.push_back(0xEFu);
            out.push_back(0xBBu);
            out.push_back(0xBFu);
        }
        out.insert(out.end(), u8.begin(), u8.end());
        return out;
    }
    const uint32_t cp = hle_GetACP();
    const int32_t need = hle_WideCharToMultiByte(
        cp, text.data(), static_cast<int32_t>(text.size()), nullptr, 0);
    if (need > 0) {
        out.resize(static_cast<size_t>(need));
        hle_WideCharToMultiByte(
            cp, text.data(), static_cast<int32_t>(text.size()), reinterpret_cast<char*>(out.data()), need);
    }
    return out;
}

void parse_lines(const std::u16string& text, CachedIniFile& doc) {
    doc.lines.clear();
    doc.line_ending = (text.find(u"\r\n") != std::u16string::npos || text.empty()) ? u"\r\n" : u"\n";

    std::u16string cur_sec_low;
    size_t pos = 0;
    while (pos <= text.size()) {
        if (pos == text.size()) break;
        size_t eol = text.find(u'\n', pos);
        size_t line_end = (eol == std::u16string::npos) ? text.size() : eol;
        if (line_end > pos && text[line_end - 1] == u'\r') {
            --line_end;
        }
        std::u16string raw = text.substr(pos, line_end - pos);
        pos = (eol == std::u16string::npos) ? text.size() : (eol + 1);

        IniLine ln{};
        ln.raw = raw;
        const std::u16string trimmed = trim_ws_u16(raw);
        if (trimmed.empty() || trimmed.front() == u';') {
            // Exact Win32 rule: ONLY leading ';' is a comment; '#' and inline ';' are NOT comments!
            ln.kind = LineKind::BlankOrComment;
            ln.section_low = cur_sec_low;
        } else if (trimmed.front() == u'[') {
            const size_t close = trimmed.find(u']');
            if (close != std::u16string::npos && close > 1) {
                ln.kind = LineKind::Section;
                ln.section_orig = trim_ws_u16(trimmed.substr(1, close - 1));
                ln.section_low = to_lower_u16(ln.section_orig);
                cur_sec_low = ln.section_low;
            } else {
                ln.kind = LineKind::BlankOrComment;
                ln.section_low = cur_sec_low;
            }
        } else {
            // Exact Win32 rule: ONLY '=' is key/value delimiter (never ':')!
            const size_t eq = raw.find(u'=');
            if (eq != std::u16string::npos) {
                ln.kind = LineKind::KeyValue;
                ln.section_low = cur_sec_low;
                ln.key_orig = trim_ws_u16(raw.substr(0, eq));
                ln.key_low = to_lower_u16(ln.key_orig);
                ln.value = trim_ws_u16(raw.substr(eq + 1));
            } else {
                ln.kind = LineKind::BlankOrComment;
                ln.section_low = cur_sec_low;
            }
        }
        doc.lines.push_back(std::move(ln));
    }
}

bool is_sai2_ini_file(const std::string& win_path) {
    std::string low = win_path;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const size_t slash = low.find_last_of("\\/");
    const std::string base = (slash == std::string::npos) ? low : low.substr(slash + 1);
    return base == "sai2.ini";
}

// §I.1.6 four-language sai2.ini [locale] interception (case-insensitive "locale" / "Locale")
bool try_intercept_sai2_locale(const std::string& win_path, const std::u16string& app_low,
                               const std::u16string& key_low, std::u16string& out_val) {
    if (!is_sai2_ini_file(win_path) || app_low != u"locale") return false;
    const std::string loc = get_active_locale();
    if (key_low == u"lang") {
        // Native ja uses built-in Japanese table; en / zh-cn / zh-tw all use built-in English table
        // (+ .lpk .rdata override for zh-cn / zh-tw).
        out_val = (loc == "ja") ? u"ja" : u"en";
        return true;
    }
    if (key_low == u"wlcid") {
        if (loc == "ja")
            out_val = u"1041";
        else if (loc == "zh-cn")
            out_val = u"2052";
        else if (loc == "zh-tw")
            out_val = u"1028";
        else
            out_val = u"1033";
        return true;
    }
    return false;
}

uint32_t copy_single_string_win32(const std::u16string& val, char16_t* out_buf, uint32_t out_chars) noexcept {
    if (!out_buf || out_chars == 0) return 0;
    const uint32_t max_copy = out_chars - 1u;
    const uint32_t n = static_cast<uint32_t>(std::min<size_t>(val.size(), max_copy));
    if (n > 0) std::memcpy(out_buf, val.data(), n * sizeof(char16_t));
    out_buf[n] = 0;
    return n;
}

uint32_t copy_double_nul_list_win32(const std::vector<std::u16string>& items, char16_t* out_buf,
                                    uint32_t out_chars) noexcept {
    if (!out_buf || out_chars == 0) return 0;
    if (out_chars == 1) {
        out_buf[0] = 0;
        return 0;
    }
    const uint32_t cap = out_chars - 2u; // Leave room for trailing "\0\0"
    uint32_t pos = 0;
    bool truncated = false;
    for (const auto& it : items) {
        if (pos >= cap) {
            truncated = true;
            break;
        }
        const uint32_t avail = cap - pos;
        if (it.size() + 1u > avail) {
            // Exact Win32 rule: truncate item and return nSize - 2
            const uint32_t take = avail;
            if (take > 0) std::memcpy(out_buf + pos, it.data(), take * sizeof(char16_t));
            pos += take;
            truncated = true;
            break;
        }
        if (!it.empty()) std::memcpy(out_buf + pos, it.data(), it.size() * sizeof(char16_t));
        pos += static_cast<uint32_t>(it.size());
        out_buf[pos++] = 0;
    }
    out_buf[pos] = 0;
    if (pos + 1 < out_chars) out_buf[pos + 1] = 0;
    if (truncated) return out_chars - 2u;
    return pos;
}

bool atomic_write_file(const CachedIniFile& doc) {
    std::u16string full;
    for (size_t i = 0; i < doc.lines.size(); ++i) {
        full += doc.lines[i].raw;
        full += doc.line_ending;
    }
    const std::vector<uint8_t> bytes = encode_u16_to_bytes(full, doc.encoding);

    // Ensure parent directory exists
    const size_t slash = doc.host_path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string cur;
        for (size_t i = 0; i < slash; ++i) {
            cur.push_back(doc.host_path[i]);
            if (doc.host_path[i] == '/' && cur.size() > 1) {
#if defined(__linux__) || defined(__ANDROID__)
                mkdir(cur.c_str(), 0755);
#endif
            }
        }
#if defined(__linux__) || defined(__ANDROID__)
        mkdir(doc.host_path.substr(0, slash).c_str(), 0755);
#endif
    }

    const std::string tmp_path = doc.host_path + ".sai2ini.tmp";
#if defined(__linux__) || defined(__ANDROID__)
    const int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t w = write(fd, bytes.data() + written, bytes.size() - written);
        if (w <= 0) {
            close(fd);
            unlink(tmp_path.c_str());
            return false;
        }
        written += static_cast<size_t>(w);
    }
    fsync(fd);
    close(fd);
    if (rename(tmp_path.c_str(), doc.host_path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        return false;
    }
#else
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ofs.close();
    std::remove(doc.host_path.c_str());
    std::rename(tmp_path.c_str(), doc.host_path.c_str());
#endif
    // Trigger SAF writeback if file lives in S:\saf\...
    return recomp::dialog::SafLeaseTable::instance().flush_if_leased(doc.win_path);
}

std::mutex g_ini_mu;
std::unordered_map<std::string, CachedIniFile> g_ini_cache;

CachedIniFile& load_or_refresh_locked(const std::string& win_path) {
    const std::string host_path = resolve_win_path_to_host(win_path, true);
    auto& entry = g_ini_cache[host_path];
    entry.host_path = host_path;
    entry.win_path = win_path;

    int64_t mtime_ns = -1;
    uint64_t fsz = 0;
    const bool exists = get_file_stat(host_path, mtime_ns, fsz);
    if (!exists) {
        if (entry.loaded_from_disk) {
            entry.lines.clear();
            entry.loaded_from_disk = false;
            entry.mtime_ns = -1;
            entry.file_size = 0;
        }
        return entry;
    }
    if (entry.loaded_from_disk && entry.mtime_ns == mtime_ns && entry.file_size == fsz) {
        return entry;
    }

    std::ifstream ifs(host_path, std::ios::binary | std::ios::ate);
    if (!ifs) return entry;
    const std::streamsize sz = ifs.tellg();
    std::vector<uint8_t> raw(static_cast<size_t>(std::max<std::streamsize>(0, sz)));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0) ifs.read(reinterpret_cast<char*>(raw.data()), sz);

    const std::u16string text = decode_bytes_to_u16(raw, entry.encoding);
    parse_lines(text, entry);
    entry.mtime_ns = mtime_ns;
    entry.file_size = fsz;
    entry.loaded_from_disk = true;
    return entry;
}

} // namespace

PrivateProfileStore& PrivateProfileStore::instance() {
    static PrivateProfileStore inst;
    return inst;
}

void PrivateProfileStore::clear_cache() {
    std::lock_guard<std::mutex> lk(g_ini_mu);
    g_ini_cache.clear();
}

uint32_t PrivateProfileStore::get_string_w(const char16_t* app_name, const char16_t* key_name,
                                           const char16_t* default_val, char16_t* out_buf,
                                           uint32_t out_chars, const char16_t* file_name) {
    if (!out_buf || out_chars == 0 || !file_name) return 0;
    const std::string win_path = recomp::io::utf16_to_utf8(file_name);

    // Check §I.1.6 sai2.ini [locale] interception before touching disk
    if (app_name && key_name) {
        std::u16string intercepted;
        if (try_intercept_sai2_locale(win_path, to_lower_u16(app_name), to_lower_u16(key_name), intercepted)) {
            return copy_single_string_win32(intercepted, out_buf, out_chars);
        }
    }

    std::lock_guard<std::mutex> lk(g_ini_mu);
    const CachedIniFile& doc = load_or_refresh_locked(win_path);

    // Case 1: app_name == NULL -> enumerate all unique section names (\0\0 terminated)
    if (!app_name) {
        std::vector<std::u16string> secs;
        std::unordered_set<std::string> seen;
        for (const auto& ln : doc.lines) {
            if (ln.kind == LineKind::Section) {
                const std::string k = recomp::io::utf16_to_utf8(ln.section_low.c_str());
                if (seen.insert(k).second) secs.push_back(ln.section_orig);
            }
        }
        return copy_double_nul_list_win32(secs, out_buf, out_chars);
    }

    const std::u16string app_low = to_lower_u16(app_name);

    // Case 2: key_name == NULL -> enumerate all unique key names in section (\0\0 terminated)
    if (!key_name) {
        std::vector<std::u16string> keys;
        std::unordered_set<std::string> seen;
        for (const auto& ln : doc.lines) {
            if (ln.kind == LineKind::KeyValue && ln.section_low == app_low) {
                const std::string k = recomp::io::utf16_to_utf8(ln.key_low.c_str());
                if (seen.insert(k).second) keys.push_back(ln.key_orig);
            }
        }
        return copy_double_nul_list_win32(keys, out_buf, out_chars);
    }

    // Case 3: exact key lookup (case-insensitive, first-match-wins on duplicate keys)
    const std::u16string key_low = to_lower_u16(key_name);
    for (const auto& ln : doc.lines) {
        if (ln.kind == LineKind::KeyValue && ln.section_low == app_low && ln.key_low == key_low) {
            return copy_single_string_win32(strip_paired_quotes(ln.value), out_buf, out_chars);
        }
    }

    // Default value (Win32 strips trailing spaces from lpDefault)
    std::u16string def = default_val ? std::u16string(default_val) : std::u16string();
    while (!def.empty() && def.back() == u' ') def.pop_back();
    return copy_single_string_win32(def, out_buf, out_chars);
}

uint32_t PrivateProfileStore::get_int_w(const char16_t* app_name, const char16_t* key_name,
                                        int32_t default_val, const char16_t* file_name) {
    char16_t buf[128]{};
    const uint32_t len = get_string_w(app_name, key_name, u"", buf, 128u, file_name);
    if (len == 0) return static_cast<uint32_t>(default_val);

    size_t i = 0;
    while (i < len && (buf[i] == u' ' || buf[i] == u'\t')) ++i;
    if (i >= len) return static_cast<uint32_t>(default_val);

    bool neg = false;
    if (buf[i] == u'-') {
        neg = true;
        ++i;
    } else if (buf[i] == u'+') {
        ++i;
    }
    uint32_t base = 10u;
    if (i + 1 < len && buf[i] == u'0' && (buf[i + 1] == u'x' || buf[i + 1] == u'X')) {
        base = 16u;
        i += 2;
    }
    bool any_digit = false;
    uint32_t acc = 0;
    while (i < len) {
        const char16_t c = buf[i];
        uint32_t d = 99u;
        if (c >= u'0' && c <= u'9')
            d = static_cast<uint32_t>(c - u'0');
        else if (base == 16u && c >= u'a' && c <= u'f')
            d = 10u + static_cast<uint32_t>(c - u'a');
        else if (base == 16u && c >= u'A' && c <= u'F')
            d = 10u + static_cast<uint32_t>(c - u'A');
        else
            break;
        any_digit = true;
        acc = acc * base + d;
        ++i;
    }
    if (!any_digit) return 0u; // Win32 returns 0 for non-numeric non-empty string
    return neg ? static_cast<uint32_t>(-static_cast<int32_t>(acc)) : acc;
}

bool PrivateProfileStore::write_string_w(const char16_t* app_name, const char16_t* key_name,
                                         const char16_t* value, const char16_t* file_name) {
    if (!file_name) return false;
    const std::string win_path = recomp::io::utf16_to_utf8(file_name);

    std::lock_guard<std::mutex> lk(g_ini_mu);
    // Win32 flush convention: (NULL, NULL, NULL, file) -> flush cache to disk
    if (!app_name && !key_name && !value) {
        const std::string host_path = resolve_win_path_to_host(win_path, true);
        auto it = g_ini_cache.find(host_path);
        if (it != g_ini_cache.end()) {
            const bool ok = atomic_write_file(it->second);
            get_file_stat(host_path, it->second.mtime_ns, it->second.file_size);
            return ok;
        }
        return true;
    }
    if (!app_name) return false;

    CachedIniFile& doc = load_or_refresh_locked(win_path);
    const std::u16string app_orig(app_name);
    const std::u16string app_low = to_lower_u16(app_orig);

    // Delete entire section when key_name == NULL
    if (!key_name) {
        std::vector<IniLine> kept;
        kept.reserve(doc.lines.size());
        bool skipping = false;
        for (auto& ln : doc.lines) {
            if (ln.kind == LineKind::Section) {
                skipping = (ln.section_low == app_low);
                if (!skipping) kept.push_back(std::move(ln));
            } else if (!skipping) {
                kept.push_back(std::move(ln));
            }
        }
        doc.lines = std::move(kept);
        const bool ok = atomic_write_file(doc);
        get_file_stat(doc.host_path, doc.mtime_ns, doc.file_size);
        doc.loaded_from_disk = ok;
        return ok;
    }

    const std::u16string key_orig(key_name);
    const std::u16string key_low = to_lower_u16(key_orig);

    // Delete key when value == NULL
    if (!value) {
        doc.lines.erase(
            std::remove_if(doc.lines.begin(), doc.lines.end(),
                           [&](const IniLine& ln) {
                               return ln.kind == LineKind::KeyValue && ln.section_low == app_low &&
                                      ln.key_low == key_low;
                           }),
            doc.lines.end());
        const bool ok = atomic_write_file(doc);
        get_file_stat(doc.host_path, doc.mtime_ns, doc.file_size);
        doc.loaded_from_disk = ok;
        return ok;
    }

    const std::u16string val_str(value);

    // Try in-place update of first matching key (preserves all untouched lines byte-for-byte!)
    for (auto& ln : doc.lines) {
        if (ln.kind == LineKind::KeyValue && ln.section_low == app_low && ln.key_low == key_low) {
            ln.value = val_str;
            ln.raw = ln.key_orig + u"=" + val_str;
            const bool ok = atomic_write_file(doc);
            get_file_stat(doc.host_path, doc.mtime_ns, doc.file_size);
            doc.loaded_from_disk = ok;
            return ok;
        }
    }

    // Otherwise insert at end of matching section (before next section header)
    size_t insert_at = doc.lines.size();
    bool found_sec = false;
    for (size_t i = 0; i < doc.lines.size(); ++i) {
        if (doc.lines[i].kind == LineKind::Section) {
            if (found_sec) {
                insert_at = i;
                break;
            }
            if (doc.lines[i].section_low == app_low) {
                found_sec = true;
            }
        }
    }

    if (!found_sec) {
        IniLine hdr{};
        hdr.kind = LineKind::Section;
        hdr.section_orig = app_orig;
        hdr.section_low = app_low;
        hdr.raw = u"[" + app_orig + u"]";
        doc.lines.push_back(std::move(hdr));
        insert_at = doc.lines.size();
    }

    IniLine kv{};
    kv.kind = LineKind::KeyValue;
    kv.section_low = app_low;
    kv.key_orig = key_orig;
    kv.key_low = key_low;
    kv.value = val_str;
    kv.raw = key_orig + u"=" + val_str;
    doc.lines.insert(doc.lines.begin() + static_cast<std::ptrdiff_t>(insert_at), std::move(kv));

    const bool ok = atomic_write_file(doc);
    get_file_stat(doc.host_path, doc.mtime_ns, doc.file_size);
    doc.loaded_from_disk = ok;
    return ok;
}

} // namespace recomp::os
