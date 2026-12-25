#include "ntdll_kernel_hle.hpp"

#include "application_runtime.hpp"
#include "font_registry.hpp"
#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "guest_vma.hpp"
#include "module_manager.hpp"
#include "private_profile_ini.hpp"
#include "saf_lease_table.hpp"
#include "wintab_hle.hpp"
#include "win32_status.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <sys/system_properties.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;

namespace recomp::os {

namespace {

// ============================================================================
// LastError & Active Locale & Sandbox Root State
// ============================================================================
thread_local uint32_t t_last_error = 0;

std::mutex g_os_cfg_mu;
std::string g_active_locale = "en";
std::string g_c_drive_root = "/tmp/sai2_c";
std::string g_saf_shadow_root = "/tmp/sai2_saf";
std::mutex g_machine_seed_mu;
std::string g_android_id_machine_seed;

std::once_flag g_ptr_cookie_once;
uint64_t g_ptr_cookie = 0x5A12C001DEADBEEFULL;

uint64_t get_pointer_cookie() noexcept {
    std::call_once(g_ptr_cookie_once, []() {
        uint64_t rnd = 0;
        if (hle_RtlGenRandom(&rnd, sizeof(rnd)) && rnd != 0) {
            g_ptr_cookie = rnd;
        }
    });
    return g_ptr_cookie;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

std::u16string to_lower_u16(const char16_t* s) {
    std::u16string out;
    if (!s) return out;
    while (*s) {
        char16_t c = *s++;
        if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c - u'A' + u'a');
        out.push_back(c);
    }
    return out;
}

// ============================================================================
// Compact Self-Contained 5-Codepage Engine (UTF-8 / CP1252 / CP932 / CP936 / CP950)
// Zero delegation to Android Bionic 32-bit wchar_t!
// ============================================================================
constexpr char16_t kCp1252Ext[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

struct DbcsPair {
    uint16_t mb;
    char16_t u16;
};

// Representative CJK multi-byte pairs verifying exact CP932 (Shift-JIS), CP936 (GBK), CP950 (Big5)
// codecs for menus, layer names, and ANSI INI round-trips without Bionic wchar_t.
constexpr DbcsPair kCp932Pairs[] = {
    {0x8140, 0x3000}, {0x82A0, 0x3042}, {0x82A2, 0x3044}, {0x82A4, 0x3046}, // 　 あ い う
    {0x838C, 0x30EC}, {0x8343, 0x30A4}, {0x8384, 0x30E4}, {0x815B, 0x30FC}, // レ イ ヤ ー
    {0x93FA, 0x65E5}, {0x967B, 0x672C}, {0x8CEA, 0x8A9E},                   // 日本語
    {0x954D, 0x7B46}, {0x88B3, 0x5727}, {0x89E6, 0x89E6}, {0x9770, 0x753B}, // 筆圧 画
};

constexpr DbcsPair kCp936Pairs[] = {
    {0xA1A1, 0x3000}, {0xD6D0, 0x4E2D}, {0xCEC4, 0x6587},                   // 中 文
    {0xBCF2, 0x7B80}, {0xCCE5, 0x4F53}, {0xCDBC, 0x56FE}, {0xB2E3, 0x5C42}, // 简体 图层
    {0xBBB0, 0x753B}, {0xB2BC, 0x5E03}, {0xB1CA, 0x7B14}, {0xCBA2, 0x5237}, // 画布 笔刷
    {0xBCFE, 0x4EF6},                                                       // 件
};

constexpr DbcsPair kCp950Pairs[] = {
    {0xA140, 0x3000}, {0xA4A4, 0x4E2D}, {0xA4E5, 0x6587}, {0xC163, 0x7E41}, // 中 文 繁
    {0xC5E9, 0x9AD4}, {0xB9CF, 0x5716}, {0xBC68, 0x5C64}, {0xB565, 0x756B}, // 體 圖 層 畫
    {0xA5AC, 0x5E03}, {0xB5A7, 0x7B46}, {0xA8EA, 0x5237}, {0xC0C9, 0x6A94}, // 布 筆 刷 檔
    {0xAE78, 0x6848},                                                       // 案
};

bool lookup_dbcs_to_u16(uint32_t cp, uint16_t mb, char16_t& out) noexcept {
    const DbcsPair* tbl = nullptr;
    size_t n = 0;
    if (cp == kCp932) {
        tbl = kCp932Pairs;
        n = sizeof(kCp932Pairs) / sizeof(kCp932Pairs[0]);
    } else if (cp == kCp936) {
        tbl = kCp936Pairs;
        n = sizeof(kCp936Pairs) / sizeof(kCp936Pairs[0]);
    } else if (cp == kCp950) {
        tbl = kCp950Pairs;
        n = sizeof(kCp950Pairs) / sizeof(kCp950Pairs[0]);
    } else {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (tbl[i].mb == mb) {
            out = tbl[i].u16;
            return true;
        }
    }
    return false;
}

bool lookup_u16_to_dbcs(uint32_t cp, char16_t u16, uint16_t& out) noexcept {
    const DbcsPair* tbl = nullptr;
    size_t n = 0;
    if (cp == kCp932) {
        tbl = kCp932Pairs;
        n = sizeof(kCp932Pairs) / sizeof(kCp932Pairs[0]);
    } else if (cp == kCp936) {
        tbl = kCp936Pairs;
        n = sizeof(kCp936Pairs) / sizeof(kCp936Pairs[0]);
    } else if (cp == kCp950) {
        tbl = kCp950Pairs;
        n = sizeof(kCp950Pairs) / sizeof(kCp950Pairs[0]);
    } else {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (tbl[i].u16 == u16) {
            out = tbl[i].mb;
            return true;
        }
    }
    return false;
}

bool is_dbcs_lead(uint32_t cp, uint8_t b) noexcept {
    if (cp == kCp932) return (b >= 0x81u && b <= 0x9Fu) || (b >= 0xE0u && b <= 0xFCu);
    if (cp == kCp936) return (b >= 0x81u && b <= 0xFEu);
    if (cp == kCp950) return (b >= 0x81u && b <= 0xFEu);
    return false;
}

// ============================================================================
// FileMapping & WaitableTimer Backing Stores
// ============================================================================
struct FileMappingRecord {
    int fd = -1;
    bool owns_fd = false;
    bool writable = false;
    uint64_t max_size = 0;
    std::string host_path;
};

struct MappedViewRecord {
    uint64_t base_va = 0;
    size_t length = 0;
};

struct WaitableTimerRecord {
    bool manual_reset = false;
    bool signaled = false;
    std::chrono::steady_clock::time_point due{};
    int32_t period_ms = 0;
};

std::mutex g_map_mu;
std::unordered_map<uint64_t, FileMappingRecord> g_mappings;
std::unordered_map<uint64_t, MappedViewRecord> g_views;
std::unordered_map<uint64_t, WaitableTimerRecord> g_timers;

void ensure_dir_recursive(const std::string& dir) {
#if defined(__linux__) || defined(__ANDROID__)
    if (dir.empty()) return;
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    mkdir(dir.c_str(), 0755);
#else
    (void)dir;
#endif
}

std::string find_case_insensitive_child(const std::string& dir, const std::string& name) {
#if defined(__linux__) || defined(__ANDROID__)
    std::string direct = dir + "/" + name;
    struct stat st{};
    if (lstat(direct.c_str(), &st) == 0) return direct;
    DIR* d = opendir(dir.c_str());
    if (!d) return direct;
    const std::string want = to_lower_ascii(name);
    while (struct dirent* ent = readdir(d)) {
        if (to_lower_ascii(ent->d_name) == want) {
            std::string found = dir + "/" + ent->d_name;
            closedir(d);
            return found;
        }
    }
    closedir(d);
    return direct;
#else
    return dir + "/" + name;
#endif
}

} // namespace

bool hle_SetAndroidIdMachineSeed(const std::string& android_id) {
    // ANDROID_ID is a 64-bit value represented as 16 hexadecimal digits.
    // Fail closed rather than silently deriving an identity from build props.
    if (android_id.size() != 16) return false;
    for (const char c : android_id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    const std::string canonical = to_lower_ascii(android_id);
    std::lock_guard<std::mutex> lk(g_machine_seed_mu);
    if (!g_android_id_machine_seed.empty()) {
        // Identity is process-wide immutable. A recreated Activity passes the
        // same value; switching seeds mid-process would change System ID while
        // SAI2 holds state derived from the first seed.
        return g_android_id_machine_seed == canonical;
    }
    g_android_id_machine_seed = canonical;
    return true;
}

// ============================================================================
// Active Locale & 5-Codepage Implementation
// ============================================================================
void set_active_locale(const std::string& locale_tag) {
    const std::string low = to_lower_ascii(locale_tag);
    std::string norm = "en";
    recomp::gui::UiLocale ui = recomp::gui::UiLocale::En;
    if (low == "ja" || low == "ja-jp") {
        norm = "ja";
        ui = recomp::gui::UiLocale::Ja;
    } else if (low == "zh-cn" || low == "zh-hans") {
        norm = "zh-cn";
        ui = recomp::gui::UiLocale::ZhCn;
    } else if (low == "zh-tw" || low == "zh-hk" || low == "zh-hant") {
        norm = "zh-tw";
        ui = recomp::gui::UiLocale::ZhTw;
    }
    {
        std::lock_guard<std::mutex> lk(g_os_cfg_mu);
        g_active_locale = norm;
    }
    recomp::gui::FontRegistry::instance().set_active_locale(ui);
}

std::string get_active_locale() {
    std::lock_guard<std::mutex> lk(g_os_cfg_mu);
    return g_active_locale;
}

uint32_t hle_GetACP() noexcept {
    const std::string loc = get_active_locale();
    if (loc == "ja") return kCp932;
    if (loc == "zh-cn") return kCp936;
    if (loc == "zh-tw") return kCp950;
    return kCp1252;
}

uint32_t hle_GetUserDefaultLCID() noexcept {
    const std::string loc = get_active_locale();
    if (loc == "ja") return 0x0411u;
    if (loc == "zh-cn") return 0x0804u;
    if (loc == "zh-tw") return 0x0404u;
    return 0x0409u;
}

int32_t hle_MultiByteToWideChar(uint32_t code_page, const char* src, int32_t src_bytes,
                                char16_t* dst, int32_t dst_chars) {
    if (!src) return 0;
    if (code_page == 0u /*CP_ACP*/) code_page = hle_GetACP();
    const size_t len = (src_bytes < 0) ? (std::strlen(src) + 1u) : static_cast<size_t>(src_bytes);
    std::u16string out;
    if (code_page == kCpUtf8) {
        out = recomp::io::utf8_to_utf16(std::string_view(src, len));
    } else if (code_page == kCp1252) {
        out.reserve(len);
        for (size_t i = 0; i < len; ++i) {
            const uint8_t b = static_cast<uint8_t>(src[i]);
            if (b >= 0x80u && b <= 0x9Fu)
                out.push_back(kCp1252Ext[b - 0x80u]);
            else
                out.push_back(static_cast<char16_t>(b));
        }
    } else {
        out.reserve(len);
        for (size_t i = 0; i < len; ++i) {
            const uint8_t b = static_cast<uint8_t>(src[i]);
            if (b < 0x80u) {
                out.push_back(static_cast<char16_t>(b));
            } else if (code_page == kCp932 && b >= 0xA1u && b <= 0xDFu) {
                // Shift-JIS halfwidth katakana (FF61..FF9F)
                out.push_back(static_cast<char16_t>(0xFF61u + (b - 0xA1u)));
            } else if (is_dbcs_lead(code_page, b) && i + 1 < len) {
                const uint16_t mb = static_cast<uint16_t>((static_cast<uint16_t>(b) << 8) |
                                                          static_cast<uint8_t>(src[i + 1]));
                char16_t u16 = u'?';
                if (lookup_dbcs_to_u16(code_page, mb, u16)) {
                    out.push_back(u16);
                } else {
                    out.push_back(u'?');
                }
                ++i;
            } else {
                out.push_back(u'?');
            }
        }
    }
    if (!dst || dst_chars == 0) return static_cast<int32_t>(out.size());
    if (static_cast<int32_t>(out.size()) > dst_chars) {
        hle_SetLastError(122u /*ERROR_INSUFFICIENT_BUFFER*/);
        return 0;
    }
    if (!out.empty()) std::memcpy(dst, out.data(), out.size() * sizeof(char16_t));
    return static_cast<int32_t>(out.size());
}

int32_t hle_WideCharToMultiByte(uint32_t code_page, const char16_t* src, int32_t src_chars,
                                char* dst, int32_t dst_bytes) {
    if (!src) return 0;
    if (code_page == 0u /*CP_ACP*/) code_page = hle_GetACP();
    size_t len = 0;
    if (src_chars < 0) {
        while (src[len] != 0) ++len;
        ++len; // include NUL
    } else {
        len = static_cast<size_t>(src_chars);
    }

    std::string out;
    if (code_page == kCpUtf8) {
        std::u16string tmp(src, len);
        // Handle embedded NUL cleanly
        for (size_t i = 0; i < len; ++i) {
            if (tmp[i] == 0) {
                out.push_back('\0');
            } else {
                char16_t seg[3] = {tmp[i], 0, 0};
                if (tmp[i] >= 0xD800u && tmp[i] <= 0xDBFFu && i + 1 < len) {
                    seg[1] = tmp[++i];
                }
                out += recomp::io::utf16_to_utf8(seg);
            }
        }
    } else if (code_page == kCp1252) {
        out.reserve(len);
        for (size_t i = 0; i < len; ++i) {
            const char16_t c = src[i];
            if (c < 0x80u || (c >= 0xA0u && c <= 0xFFu)) {
                out.push_back(static_cast<char>(c));
            } else {
                char mapped = '?';
                for (int k = 0; k < 32; ++k) {
                    if (kCp1252Ext[k] == c) {
                        mapped = static_cast<char>(0x80u + k);
                        break;
                    }
                }
                out.push_back(mapped);
            }
        }
    } else {
        out.reserve(len * 2);
        for (size_t i = 0; i < len; ++i) {
            const char16_t c = src[i];
            if (c < 0x80u) {
                out.push_back(static_cast<char>(c));
            } else if (code_page == kCp932 && c >= 0xFF61u && c <= 0xFF9Fu) {
                out.push_back(static_cast<char>(0xA1u + (c - 0xFF61u)));
            } else {
                uint16_t mb = 0;
                if (lookup_u16_to_dbcs(code_page, c, mb)) {
                    out.push_back(static_cast<char>(mb >> 8));
                    out.push_back(static_cast<char>(mb & 0xFFu));
                } else {
                    out.push_back('?');
                }
            }
        }
    }
    if (!dst || dst_bytes == 0) return static_cast<int32_t>(out.size());
    if (static_cast<int32_t>(out.size()) > dst_bytes) {
        hle_SetLastError(122u);
        return 0;
    }
    if (!out.empty()) std::memcpy(dst, out.data(), out.size());
    return static_cast<int32_t>(out.size());
}

// ============================================================================
// Sandbox Virtual Path Layer
// ============================================================================
void configure_sandbox_roots(std::string c_drive_root, std::string saf_shadow_root) {
    {
        std::lock_guard<std::mutex> lk(g_os_cfg_mu);
        g_c_drive_root = std::move(c_drive_root);
        g_saf_shadow_root = std::move(saf_shadow_root);
    }
    ensure_dir_recursive(g_c_drive_root);
    ensure_dir_recursive(g_saf_shadow_root);
    recomp::dialog::SafLeaseTable::instance().set_shadow_root(g_saf_shadow_root);
}

std::string get_c_drive_root() {
    std::lock_guard<std::mutex> lk(g_os_cfg_mu);
    return g_c_drive_root;
}

std::string resolve_win_path_to_host(const std::string& win_path, bool resolve_existing_case) {
    std::string p = win_path;
    if (p.rfind("\\??\\", 0) == 0 || p.rfind("\\\\?\\", 0) == 0) {
        p = p.substr(4);
    }
    for (char& c : p) {
        if (c == '\\') c = '/';
    }

    std::string base_root;
    std::string rel;
    {
        std::lock_guard<std::mutex> lk(g_os_cfg_mu);
        if (p.size() >= 2 && (p[0] == 'S' || p[0] == 's') && p[1] == ':') {
            base_root = g_saf_shadow_root;
            rel = p.substr(2);
            if (rel.rfind("/saf/", 0) == 0 || rel.rfind("/SAF/", 0) == 0) {
                rel = rel.substr(5);
            } else if (!rel.empty() && rel[0] == '/') {
                rel = rel.substr(1);
            }
        } else if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
            base_root = g_c_drive_root;
            rel = p.substr(2);
            if (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
        } else if (!p.empty() && p[0] == '/') {
            // Already a POSIX host path
            return p;
        } else {
            base_root = g_c_drive_root;
            rel = p;
        }
    }

    if (!resolve_existing_case) {
        return rel.empty() ? base_root : (base_root + "/" + rel);
    }

    std::string cur = base_root;
    size_t pos = 0;
    while (pos < rel.size()) {
        size_t next = rel.find('/', pos);
        std::string seg = (next == std::string::npos) ? rel.substr(pos) : rel.substr(pos, next - pos);
        pos = (next == std::string::npos) ? rel.size() : (next + 1);
        if (seg.empty() || seg == ".") continue;
        cur = find_case_insensitive_child(cur, seg);
    }
    return cur;
}

// ============================================================================
// Thread LastError (synced to Guest TEB+0x68)
// ============================================================================
uint32_t hle_GetLastError() noexcept {
    return t_last_error;
}

void hle_SetLastError(uint32_t err) noexcept {
    t_last_error = err;
    if (t_current_ctx && t_current_ctx->gs_base != 0) {
        recomp::mem_w<uint32_t>(t_current_ctx->gs_base + 0x68ULL, err);
    }
}

// ============================================================================
// ntdll.dll HLE
// ============================================================================
uint32_t hle_RtlNtStatusToDosError(uint32_t status) noexcept {
    switch (status) {
    case kStatusSuccess: return kErrorSuccess;
    case kStatusInvalidHandle: return kErrorInvalidHandle;
    case kStatusInvalidParameter: return kErrorInvalidParameter;
    case kStatusAccessDenied: return kErrorAccessDenied;
    case kStatusObjectNameNotFound: return kErrorFileNotFound;
    case kStatusObjectPathNotFound: return kErrorPathNotFound;
    case kStatusObjectNameCollision: return kErrorAlreadyExists;
    case kStatusNotSupported: return kErrorNotSupported;
    default: return kErrorMrMidNotFound;
    }
}

uint32_t hle_NtSetInformationFile(uint64_t handle, IoStatusBlock64* iosb, const void* file_info,
                                  uint32_t length, uint32_t info_class) {
    auto entry = recomp::io::GuestHandleTable::instance().lookup(handle);
    auto finish = [&](uint32_t st, uint64_t info = 0) -> uint32_t {
        if (iosb) {
            iosb->status = st;
            iosb->information = info;
        }
        return st;
    };
    if (!entry || entry->posix_fd < 0 || !file_info) {
        return finish(kStatusInvalidHandle);
    }

    if (info_class == kFileRenameInformation) {
        if (length < offsetof(FileRenameInformation64, file_name)) {
            return finish(kStatusInvalidParameter);
        }
        const auto* ri = static_cast<const FileRenameInformation64*>(file_info);
        if (ri->file_name_length == 0 ||
            offsetof(FileRenameInformation64, file_name) + ri->file_name_length > length) {
            return finish(kStatusInvalidParameter);
        }
        // Note: FileName is NOT guaranteed NUL-terminated; slice strictly by FileNameLength bytes!
        const size_t chars = ri->file_name_length / sizeof(char16_t);
        std::u16string target_u16(ri->file_name, chars);
        while (!target_u16.empty() && target_u16.back() == 0) target_u16.pop_back();
        std::string target_win = recomp::io::utf16_to_utf8(target_u16.c_str());

        // Resolve destination using GuestHandleTable cached host_path (NEVER readlink("/proc/self/fd/..."))
        std::string new_host;
        std::string new_win = target_win;
        if (target_win.rfind("\\??\\", 0) == 0 || target_win.find(':') != std::string::npos ||
            (!target_win.empty() && (target_win[0] == '\\' || target_win[0] == '/'))) {
            if (target_win.rfind("\\??\\", 0) == 0) new_win = target_win.substr(4);
            new_host = resolve_win_path_to_host(target_win, false);
        } else {
            // Relative rename in same directory as old_host_path
            const size_t slash = entry->host_path.find_last_of('/');
            const std::string dir = (slash == std::string::npos) ? "." : entry->host_path.substr(0, slash);
            new_host = dir + "/" + target_win;
            const size_t wslash = entry->guest_path.find_last_of("\\/");
            new_win = (wslash == std::string::npos) ? target_win
                                                    : (entry->guest_path.substr(0, wslash + 1) + target_win);
        }

#if defined(__linux__) || defined(__ANDROID__)
        const size_t pslash = new_host.find_last_of('/');
        if (pslash != std::string::npos) ensure_dir_recursive(new_host.substr(0, pslash));

        int rc = -1;
        if (ri->replace_if_exists != 0) {
            // POSIX rename() atomically replaces target while keeping open posix_fd valid on same inode!
            rc = rename(entry->host_path.c_str(), new_host.c_str());
        } else {
#if defined(__NR_renameat2)
            constexpr unsigned int kRenameNoReplace = 1u;
            rc = static_cast<int>(syscall(__NR_renameat2, AT_FDCWD, entry->host_path.c_str(),
                                          AT_FDCWD, new_host.c_str(), kRenameNoReplace));
            if (rc != 0 && (errno == ENOSYS || errno == EINVAL)) {
                struct stat st{};
                if (lstat(new_host.c_str(), &st) == 0) {
                    errno = EEXIST;
                    rc = -1;
                } else {
                    rc = rename(entry->host_path.c_str(), new_host.c_str());
                }
            }
#else
            struct stat st{};
            if (lstat(new_host.c_str(), &st) == 0) {
                errno = EEXIST;
                rc = -1;
            } else {
                rc = rename(entry->host_path.c_str(), new_host.c_str());
            }
#endif
        }
        if (rc != 0) {
            if (errno == EEXIST) return finish(kStatusObjectNameCollision);
            if (errno == ENOENT) return finish(kStatusObjectNameNotFound);
            return finish(kStatusAccessDenied);
        }
#endif
        entry->host_path = new_host;
        entry->guest_path = new_win;

        // If renamed target lands on a SAF shadow lease (S:\saf\...), flush immediately to content:// URI!
        if (!recomp::dialog::SafLeaseTable::instance().flush_if_leased(new_win)) {
            return finish(kStatusAccessDenied);
        }
        return finish(kStatusSuccess, 0);
    }

    if (info_class == kFileDispositionInformation || info_class == kFileDispositionInformationEx) {
        if (length < 1) return finish(kStatusInvalidParameter);
        entry->delete_on_close = (*static_cast<const uint8_t*>(file_info) & 1u) != 0;
        return finish(kStatusSuccess);
    }

    if (info_class == kFilePositionInformation && length >= 8) {
        int64_t pos = 0;
        std::memcpy(&pos, file_info, 8);
#if defined(__linux__) || defined(__ANDROID__)
        if (lseek64(entry->posix_fd, pos, SEEK_SET) < 0) return finish(kStatusInvalidParameter);
#endif
        return finish(kStatusSuccess);
    }

    if ((info_class == kFileEndOfFileInformation || info_class == kFileAllocationInformation) && length >= 8) {
        int64_t sz = 0;
        std::memcpy(&sz, file_info, 8);
#if defined(__linux__) || defined(__ANDROID__)
        if (ftruncate64(entry->posix_fd, sz) != 0) return finish(kStatusAccessDenied);
#endif
        return finish(kStatusSuccess);
    }

    if (info_class == kFileBasicInformation && length >= 40) {
#if defined(__linux__) || defined(__ANDROID__)
        int64_t ft_access = 0, ft_write = 0;
        std::memcpy(&ft_access, static_cast<const uint8_t*>(file_info) + 8, 8);
        std::memcpy(&ft_write, static_cast<const uint8_t*>(file_info) + 16, 8);
        constexpr int64_t kWinEpochDiffSec = 11644473600LL;
        auto ft_to_ts = [&](int64_t ft) -> struct timespec {
            struct timespec ts{};
            if (ft <= 0) {
                ts.tv_nsec = UTIME_OMIT;
                return ts;
            }
            const int64_t total_ns = (ft - kWinEpochDiffSec * 10000000LL) * 100LL;
            ts.tv_sec = static_cast<time_t>(total_ns / 1000000000LL);
            ts.tv_nsec = static_cast<long>(total_ns % 1000000000LL);
            if (ts.tv_nsec < 0) {
                ts.tv_sec -= 1;
                ts.tv_nsec += 1000000000L;
            }
            return ts;
        };
        struct timespec times[2] = {ft_to_ts(ft_access), ft_to_ts(ft_write)};
        futimens(entry->posix_fd, times);
#endif
        return finish(kStatusSuccess);
    }

    return finish(kStatusNotSupported);
}

uint64_t hle_RtlEncodePointer(uint64_t ptr) noexcept {
    return ptr ^ get_pointer_cookie();
}

uint64_t hle_RtlDecodePointer(uint64_t ptr) noexcept {
    return ptr ^ get_pointer_cookie();
}

bool hle_RtlGenRandom(void* buf, uint32_t len) noexcept {
    if (!buf || len == 0) return true;
#if defined(__linux__) || defined(__ANDROID__)
    auto* p = static_cast<uint8_t*>(buf);
    size_t rem = len;
    while (rem > 0) {
        const ssize_t r = getrandom(p, rem, 0);
        if (r > 0) {
            p += r;
            rem -= static_cast<size_t>(r);
        } else if (errno != EINTR) {
            return false;
        }
    }
    return true;
#else
    std::memset(buf, 0x5A, len);
    return true;
#endif
}

int32_t hle_wine_dbg_get_channel_flags(void* /*channel*/) noexcept {
    return 0; // Silent by default (matching -DWINE_NO_DEBUG_MSGS)
}

int32_t hle_wine_dbg_output(const char* str) noexcept {
    if (!str) return 0;
#if defined(__ANDROID__)
    __android_log_write(ANDROID_LOG_DEBUG, "SAI2WineDbg", str);
#endif
    return static_cast<int32_t>(std::strlen(str));
}

// ============================================================================
// kernel32.dll / kernelbase.dll Unified KernelCore HLE
// ============================================================================
void hle_GetSystemInfo(SystemInfo64* out_info) noexcept {
    if (!out_info) return;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->wProcessorArchitecture = 9u; // PROCESSOR_ARCHITECTURE_AMD64
    // HARD INVARIANT (SAI 2 gate #1): ALWAYS report 4 KiB page / 64 KiB granularity even on 16 KiB hosts!
    out_info->dwPageSize = 4096u;
    out_info->dwAllocationGranularity = 65536u;
    out_info->lpMinimumApplicationAddress = 0x0000000000010000ULL;
    out_info->lpMaximumApplicationAddress = 0x0000007FFFFEFFFFULL;
    uint32_t ncpu = 4u;
#if defined(__linux__) || defined(__ANDROID__)
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online > 0) ncpu = static_cast<uint32_t>(std::min<long>(online, 64));
#endif
    out_info->dwNumberOfProcessors = ncpu;
    out_info->dwActiveProcessorMask = (ncpu >= 64) ? ~0ULL : ((1ULL << ncpu) - 1ULL);
    out_info->dwProcessorType = 8664u;
    out_info->wProcessorLevel = 6u;
    out_info->wProcessorRevision = 0x3A09u;
}

uint32_t hle_GetSystemFirmwareTable(uint32_t provider_sig, uint32_t /*table_id*/, void* out_buf,
                                    uint32_t buf_size) {
    // 'RSMB' = 0x52534D42
    if (provider_sig != 0x52534D42u) {
        hle_SetLastError(kErrorNotSupported);
        return 0;
    }
    std::string manuf = "AndroidHost";
    std::string model = "ARM64Tablet";
#if defined(__ANDROID__)
    char prop[PROP_VALUE_MAX]{};
    if (__system_property_get("ro.product.manufacturer", prop) > 0 && prop[0]) manuf = prop;
    if (__system_property_get("ro.product.model", prop) > 0 && prop[0]) model = prop;
#endif
    const std::string serial = "SAI2-" + model + "-0001";
    const std::string board = model + "-BOARD";

    // Build RawSMBIOSData: 8-byte header + Type 1 (System Info) + Type 2 (Baseboard) + Type 127 (End)
    // CRITICAL INVARIANT: every string section strictly terminates with "\0\0"!
    std::vector<uint8_t> smbios;
    auto push_str = [&](const std::string& s) {
        smbios.insert(smbios.end(), s.begin(), s.end());
        smbios.push_back(0);
    };

    // Reserve 8-byte RawSMBIOSData header
    smbios.resize(8, 0);

    // Type 1: System Information (27 bytes formatted)
    const size_t t1_start = smbios.size();
    smbios.resize(t1_start + 27, 0);
    smbios[t1_start + 0] = 1;  // Type 1
    smbios[t1_start + 1] = 27; // Length
    smbios[t1_start + 2] = 0x01;
    smbios[t1_start + 3] = 0x00; // Handle 0x0001
    smbios[t1_start + 4] = 1;    // Manufacturer string #1
    smbios[t1_start + 5] = 2;    // Product Name string #2
    smbios[t1_start + 6] = 3;    // Version string #3
    smbios[t1_start + 7] = 4;    // Serial Number string #4
    for (int i = 0; i < 16; ++i) smbios[t1_start + 8 + i] = static_cast<uint8_t>(0xA1u + i); // Deterministic UUID
    push_str(manuf);
    push_str(model);
    push_str("1.0");
    push_str(serial);
    smbios.push_back(0); // Second NUL -> strict "\0\0" terminator!

    // Type 2: Baseboard Information (15 bytes formatted)
    const size_t t2_start = smbios.size();
    smbios.resize(t2_start + 15, 0);
    smbios[t2_start + 0] = 2;  // Type 2
    smbios[t2_start + 1] = 15; // Length
    smbios[t2_start + 2] = 0x02;
    smbios[t2_start + 3] = 0x00;
    smbios[t2_start + 4] = 1; // Manufacturer #1
    smbios[t2_start + 5] = 2; // Product #2
    smbios[t2_start + 6] = 3; // Version #3
    smbios[t2_start + 7] = 4; // Serial #4
    push_str(manuf);
    push_str(board);
    push_str("1.0");
    push_str(serial);
    smbios.push_back(0); // Second NUL -> strict "\0\0" terminator!

    // Type 127: End-of-Table (4 bytes formatted + "\0\0")
    smbios.push_back(127);
    smbios.push_back(4);
    smbios.push_back(0x7F);
    smbios.push_back(0x00);
    smbios.push_back(0);
    smbios.push_back(0);

    // Fill RawSMBIOSData header
    const uint32_t table_len = static_cast<uint32_t>(smbios.size() - 8);
    smbios[0] = 0; // Used20CallingMethod
    smbios[1] = 3; // SMBIOSMajorVersion
    smbios[2] = 0; // SMBIOSMinorVersion
    smbios[3] = 0; // DmiRevision
    std::memcpy(smbios.data() + 4, &table_len, 4);

    if (out_buf && buf_size >= smbios.size()) {
        std::memcpy(out_buf, smbios.data(), smbios.size());
    }
    return static_cast<uint32_t>(smbios.size());
}

bool hle_GetProcessAffinityMask(uint64_t* out_proc_mask, uint64_t* out_sys_mask) noexcept {
    SystemInfo64 si{};
    hle_GetSystemInfo(&si);
    if (out_proc_mask) *out_proc_mask = si.dwActiveProcessorMask;
    if (out_sys_mask) *out_sys_mask = si.dwActiveProcessorMask;
    return true;
}

uint64_t hle_CreateFileW(const char16_t* path, uint32_t access, uint32_t /*share_mode*/,
                         uint32_t creation_disp, uint32_t /*flags_and_attrs*/) {
    if (!path || !*path) {
        hle_SetLastError(kErrorInvalidParameter);
        return recomp::io::kInvalidHandleValue;
    }
    const std::string win_path = recomp::io::utf16_to_utf8(path);
    // SAI's System ID probe opens the system volume as a raw device and then
    // asks for its storage descriptor. Android cannot open a Windows volume,
    // so give the Guest a synthetic read-only volume handle backed by the
    // sandbox root; DeviceIoControl answers its storage queries below.
    const std::string raw_volume = to_lower_ascii(win_path);
    if (raw_volume == "\\\\.\\c:" || raw_volume == "\\\\.\\c:\\" ||
        raw_volume == "\\\\.\\physicaldrive0") {
#if defined(__linux__) || defined(__ANDROID__)
        const int vfd = open(get_c_drive_root().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (vfd < 0) {
            hle_SetLastError(kErrorAccessDenied);
            return recomp::io::kInvalidHandleValue;
        }
        auto vent = std::make_shared<recomp::io::GuestHandleEntry>();
        vent->kind = recomp::io::HandleKind::File;
        vent->posix_fd = vfd;
        vent->host_path = get_c_drive_root();
        vent->guest_path = win_path;
        hle_SetLastError(kErrorSuccess);
        return recomp::io::GuestHandleTable::instance().allocate(std::move(vent));
#else
        hle_SetLastError(kErrorNotSupported);
        return recomp::io::kInvalidHandleValue;
#endif
    }
    const std::string host_path = resolve_win_path_to_host(win_path, true);
#if defined(__linux__) || defined(__ANDROID__)
    int oflags = 0;
    const bool want_r = (access & kGenericRead) != 0;
    const bool want_w = (access & kGenericWrite) != 0;
    if (want_r && want_w)
        oflags = O_RDWR;
    else if (want_w)
        oflags = O_WRONLY;
    else
        oflags = O_RDONLY;

    switch (creation_disp) {
    case kCreateNew: oflags |= O_CREAT | O_EXCL; break;
    case kCreateAlways: oflags |= O_CREAT | O_TRUNC; break;
    case kOpenExisting: break;
    case kOpenAlways: oflags |= O_CREAT; break;
    case kTruncateExisting: oflags |= O_TRUNC; break;
    default: break;
    }

    if (oflags & O_CREAT) {
        const size_t slash = host_path.find_last_of('/');
        if (slash != std::string::npos) ensure_dir_recursive(host_path.substr(0, slash));
    }

    const int fd = open(host_path.c_str(), oflags, 0644);
    if (fd < 0) {
        hle_SetLastError(errno == ENOENT ? kErrorFileNotFound
                                         : (errno == EEXIST ? kErrorAlreadyExists : kErrorAccessDenied));
        return recomp::io::kInvalidHandleValue;
    }
    auto ent = std::make_shared<recomp::io::GuestHandleEntry>();
    ent->kind = recomp::io::HandleKind::File;
    ent->posix_fd = fd;
    ent->host_path = host_path;
    ent->guest_path = win_path;
    ent->writable = want_w || (oflags & O_TRUNC) != 0;
    hle_SetLastError(kErrorSuccess);
    return recomp::io::GuestHandleTable::instance().allocate(std::move(ent));
#else
    (void)access;
    (void)creation_disp;
    return recomp::io::kInvalidHandleValue;
#endif
}

bool hle_ReadFile(uint64_t handle, void* buf, uint32_t bytes_to_read, uint32_t* out_read,
                  uint64_t overlapped_offset) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0 || !buf) {
        hle_SetLastError(kErrorInvalidHandle);
        return false;
    }
#if defined(__linux__) || defined(__ANDROID__)
    const ssize_t r = (overlapped_offset != UINT64_MAX)
        ? pread64(ent->posix_fd, buf, bytes_to_read, static_cast<off64_t>(overlapped_offset))
        : read(ent->posix_fd, buf, bytes_to_read);
    if (r < 0) {
        hle_SetLastError(kErrorAccessDenied);
        return false;
    }
    if (out_read) *out_read = static_cast<uint32_t>(r);
    return true;
#else
    (void)bytes_to_read;
    (void)out_read;
    return false;
#endif
}

bool hle_WriteFile(uint64_t handle, const void* buf, uint32_t bytes_to_write, uint32_t* out_written,
                   uint64_t overlapped_offset) {
    if (handle == 0x101ULL || handle == 0x102ULL) {
        FILE* f = (handle == 0x102ULL) ? stderr : stdout;
        const size_t w = (buf && bytes_to_write > 0) ? std::fwrite(buf, 1, bytes_to_write, f) : 0;
        std::fflush(f);
        if (out_written) *out_written = static_cast<uint32_t>(w);
        return true;
    }
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0 || !buf) {
        hle_SetLastError(kErrorInvalidHandle);
        return false;
    }
#if defined(__linux__) || defined(__ANDROID__)
    const ssize_t w = (overlapped_offset != UINT64_MAX)
        ? pwrite64(ent->posix_fd, buf, bytes_to_write, static_cast<off64_t>(overlapped_offset))
        : write(ent->posix_fd, buf, bytes_to_write);
    if (w < 0) {
        hle_SetLastError(kErrorAccessDenied);
        return false;
    }
    if (out_written) *out_written = static_cast<uint32_t>(w);
    return true;
#else
    return false;
#endif
}

bool hle_SetFilePointerEx(uint64_t handle, int64_t dist, int64_t* out_new_pos, uint32_t move_method) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0) return false;
#if defined(__linux__) || defined(__ANDROID__)
    const int whence = (move_method == 1u) ? SEEK_CUR : ((move_method == 2u) ? SEEK_END : SEEK_SET);
    const off64_t pos = lseek64(ent->posix_fd, dist, whence);
    if (pos < 0) return false;
    if (out_new_pos) *out_new_pos = static_cast<int64_t>(pos);
    return true;
#else
    (void)dist;
    (void)out_new_pos;
    (void)move_method;
    return false;
#endif
}

bool hle_SetEndOfFile(uint64_t handle) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0) return false;
#if defined(__linux__) || defined(__ANDROID__)
    const off64_t cur = lseek64(ent->posix_fd, 0, SEEK_CUR);
    if (cur < 0) return false;
    return ftruncate64(ent->posix_fd, cur) == 0;
#else
    return false;
#endif
}

bool hle_FlushFileBuffers(uint64_t handle) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0) return false;
#if defined(__linux__) || defined(__ANDROID__)
    return fsync(ent->posix_fd) == 0;
#else
    return false;
#endif
}

bool hle_CloseHandle(uint64_t handle) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent) return false;
    recomp::io::GuestHandleTable::instance().close(handle);

    if (ent->kind == recomp::io::HandleKind::FileMapping) {
        std::lock_guard<std::mutex> lk(g_map_mu);
        auto it = g_mappings.find(handle);
        if (it != g_mappings.end()) {
#if defined(__linux__) || defined(__ANDROID__)
            if (it->second.owns_fd && it->second.fd >= 0) close(it->second.fd);
#endif
            g_mappings.erase(it);
        }
        return true;
    }
    if (ent->kind == recomp::io::HandleKind::Event) {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_timers.erase(handle);
        return true;
    }

    bool flushed_ok = true;
#if defined(__linux__) || defined(__ANDROID__)
    if (ent->posix_fd >= 0) {
        close(ent->posix_fd);
    }
    if (ent->delete_on_close && !ent->host_path.empty()) {
        unlink(ent->host_path.c_str());
    } else if (ent->writable && !ent->guest_path.empty()) {
        flushed_ok = recomp::dialog::SafLeaseTable::instance().flush_if_leased(ent->guest_path);
    }
#endif
    return flushed_ok;
}

bool hle_MoveFileExW(const char16_t* existing_path, const char16_t* new_path, uint32_t flags) {
    if (!existing_path || !new_path) return false;
    const std::string src_win = recomp::io::utf16_to_utf8(existing_path);
    const std::string dst_win = recomp::io::utf16_to_utf8(new_path);
    const std::string src_host = resolve_win_path_to_host(src_win, true);
    std::string dst_host;
    {
        const size_t wsep = dst_win.find_last_of("\\/");
        if (wsep != std::string::npos && wsep + 1 < dst_win.size()) {
            const std::string parent_host = resolve_win_path_to_host(dst_win.substr(0, wsep), true);
            dst_host = parent_host + "/" + dst_win.substr(wsep + 1);
        } else {
            dst_host = resolve_win_path_to_host(dst_win, false);
        }
    }
#if defined(__linux__) || defined(__ANDROID__)
    const size_t slash = dst_host.find_last_of('/');
    if (slash != std::string::npos) ensure_dir_recursive(dst_host.substr(0, slash));
    struct stat src_st{};
    if (lstat(src_host.c_str(), &src_st) != 0) {
        hle_SetLastError(kErrorFileNotFound);
        return false;
    }
    const bool case_only_same_file = [&]() {
        const size_t s_sep = src_host.find_last_of('/');
        const size_t d_sep = dst_host.find_last_of('/');
        if (s_sep == std::string::npos || d_sep == std::string::npos) return false;
        if (src_host.substr(0, s_sep) != dst_host.substr(0, d_sep)) return false;
        const std::string sl = src_host.substr(s_sep + 1);
        const std::string dl = dst_host.substr(d_sep + 1);
        if (sl.size() != dl.size()) return false;
        for (size_t i = 0; i < sl.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(sl[i])) !=
                std::tolower(static_cast<unsigned char>(dl[i]))) {
                return false;
            }
        }
        return true;
    }();
    if (!case_only_same_file && (flags & kMoveFileReplaceExisting) == 0) {
        const std::string existing_dst = resolve_win_path_to_host(dst_win, true);
        struct stat st{};
        if (lstat(existing_dst.c_str(), &st) == 0) {
            hle_SetLastError(kErrorAlreadyExists);
            return false;
        }
    }
    if (src_host != dst_host && rename(src_host.c_str(), dst_host.c_str()) != 0) {
        hle_SetLastError(errno == ENOENT ? kErrorFileNotFound : kErrorAccessDenied);
        return false;
    }
    // Atomic replace onto S:\saf\... immediately triggers SAF URI writeback!
    if (!recomp::dialog::SafLeaseTable::instance().flush_if_leased(dst_win)) {
        hle_SetLastError(kErrorAccessDenied);
        return false;
    }
    return true;
#else
    (void)flags;
    return false;
#endif
}

bool hle_DeleteFileW(const char16_t* path) {
    if (!path) return false;
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(path), true);
#if defined(__linux__) || defined(__ANDROID__)
    if (unlink(host.c_str()) != 0) {
        hle_SetLastError(kErrorFileNotFound);
        return false;
    }
    return true;
#else
    return false;
#endif
}

bool hle_GetFileInformationByHandle(uint64_t handle, ByHandleFileInformation* out_info) {
    auto ent = recomp::io::GuestHandleTable::instance().lookup(handle);
    if (!ent || ent->posix_fd < 0 || !out_info) return false;
#if defined(__linux__) || defined(__ANDROID__)
    struct stat st{};
    if (fstat(ent->posix_fd, &st) != 0) return false;
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->dwFileAttributes = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    out_info->dwVolumeSerialNumber = static_cast<uint32_t>(st.st_dev);
    const uint64_t fsz = static_cast<uint64_t>(st.st_size);
    out_info->nFileSizeHigh = static_cast<uint32_t>(fsz >> 32);
    out_info->nFileSizeLow = static_cast<uint32_t>(fsz & 0xFFFFFFFFu);
    out_info->nNumberOfLinks = static_cast<uint32_t>(st.st_nlink);
    // CRITICAL: split 64-bit st_ino into nFileIndexHigh:nFileIndexLow (used by SAI 2 for file identity!)
    const uint64_t ino = static_cast<uint64_t>(st.st_ino);
    out_info->nFileIndexHigh = static_cast<uint32_t>(ino >> 32);
    out_info->nFileIndexLow = static_cast<uint32_t>(ino & 0xFFFFFFFFu);
    return true;
#else
    return false;
#endif
}

bool hle_DeviceIoControl(uint64_t /*handle*/, uint32_t ioctl_code, const void* in_buf, uint32_t in_sz,
                         void* out_buf, uint32_t out_sz, uint32_t* out_returned) {
    if (out_returned) *out_returned = 0;
    if (ioctl_code == kFsctlGetReparsePoint) {
        hle_SetLastError(kErrorNotAReparsePoint);
        return false;
    }
    // IOCTL_STORAGE_QUERY_PROPERTY(StorageDeviceProperty, PropertyStandardQuery).
    // The real SAI startup path opens \\.\C: and consumes this descriptor's
    // serial number when deriving its 32-bit hardware code / System ID.
    if (ioctl_code == 0x002D1400u) {
        uint32_t property_id = 0xFFFFFFFFu;
        uint32_t query_type = 0xFFFFFFFFu;
        if (in_buf && in_sz >= 8u) {
            std::memcpy(&property_id, in_buf, sizeof(property_id));
            std::memcpy(&query_type, static_cast<const uint8_t*>(in_buf) + 4u, sizeof(query_type));
        }
        if (!in_buf || in_sz < 8u || property_id != 0u /*StorageDeviceProperty*/ ||
            query_type != 0u /*PropertyStandardQuery*/) {
            hle_SetLastError(kErrorNotSupported);
            return false;
        }
        auto put32 = [](std::vector<uint8_t>& b, size_t off, uint32_t v) {
            std::memcpy(b.data() + off, &v, sizeof(v));
        };
        std::string vendor = "ANDROID";
        std::string product = "SAI2 Virtual Storage";
        std::string revision = "1.0";
        std::string android_id;
        {
            std::lock_guard<std::mutex> lk(g_machine_seed_mu);
            android_id = g_android_id_machine_seed;
        }
        std::string hardware_seed;
        if (!android_id.empty()) {
            // v2 is deliberately namespaced so it can never collide with the
            // old build-property based System ID. Keep this derivation frozen:
            // changing it invalidates every already-issued SAI2 certificate.
            hardware_seed = "SAI2-ANDROID-ID-V2|" + android_id;
        } else {
#if defined(__ANDROID__)
            hle_SetLastError(kErrorNotSupported);
            return false;
#else
            // Host-only test runtimes keep the legacy deterministic seed.
            hardware_seed = "SAI2-ANDROID";
#endif
        }
        uint64_t fnv = 1469598103934665603ULL;
        uint64_t fnv_tail = 1099511628211ULL;
        for (unsigned char ch : hardware_seed) { fnv ^= ch; fnv *= 1099511628211ULL; }
        for (auto it = hardware_seed.rbegin(); it != hardware_seed.rend(); ++it) {
            fnv_tail ^= static_cast<unsigned char>(*it);
            fnv_tail *= 1099511628211ULL;
        }
        char plain_serial[40];
        std::snprintf(plain_serial, sizeof(plain_serial), "%016llX%016llX",
                      static_cast<unsigned long long>(fnv),
                      static_cast<unsigned long long>(fnv_tail));
        // The raw descriptor stores a hex string, but SAI hex-decodes pairs
        // and swaps each adjacent pair to recover an ASCII hardware string.
        // Encode 32 printable characters that way (64 descriptor hex digits);
        // a short or arbitrary binary payload trims to empty and yields no ID.
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string serial;
        serial.reserve(64);
        for (size_t i = 0; i < 16; ++i) {
            const unsigned char a = static_cast<unsigned char>(plain_serial[i * 2]);
            const unsigned char b = static_cast<unsigned char>(plain_serial[i * 2 + 1]);
            for (unsigned char byte : {b, a}) {
                serial.push_back(kHex[byte >> 4]);
                serial.push_back(kHex[byte & 0x0F]);
            }
        }
        std::vector<uint8_t> desc(40u, 0);
        auto append = [&](const std::string& s) -> uint32_t {
            const uint32_t at = static_cast<uint32_t>(desc.size());
            desc.insert(desc.end(), s.begin(), s.end());
            desc.push_back(0);
            return at;
        };
        const uint32_t off_vendor = append(vendor);
        const uint32_t off_product = append(product);
        const uint32_t off_revision = append(revision);
        const uint32_t off_serial = append(serial);
        put32(desc, 0u, 0x00000028u); // STORAGE_DEVICE_DESCRIPTOR.Version (Win10)
        // Size is the total returned STORAGE_DEVICE_DESCRIPTOR including strings.
        desc[8] = 0x07;               // FILE_DEVICE_DISK
        desc[9] = 0;                  // DeviceTypeModifier
        desc[10] = 0;                 // RemovableMedia
        desc[11] = 0;                 // CommandQueueing
        put32(desc, 12u, off_vendor);
        put32(desc, 16u, off_product);
        put32(desc, 20u, off_revision);
        put32(desc, 24u, off_serial);
        put32(desc, 28u, 15u);        // BusTypeFileBackedVirtual
        put32(desc, 32u, 0u);         // RawPropertiesLength
        const uint32_t need = static_cast<uint32_t>(desc.size());
        put32(desc, 4u, need);        // STORAGE_DEVICE_DESCRIPTOR.Size
        if (!out_buf || out_sz < 8u) {
            if (out_returned) *out_returned = need;
            hle_SetLastError(122u /*ERROR_INSUFFICIENT_BUFFER*/);
            return false;
        }
        // A valid 8-byte STORAGE_DESCRIPTOR_HEADER probe succeeds with exactly
        // those bytes written. Larger-but-still-short buffers receive the same
        // header and a successful return with returned length 8.
        std::memcpy(out_buf, desc.data(), 8u);
        if (out_sz < need) {
            if (out_returned) *out_returned = 8u;
            hle_SetLastError(kErrorSuccess);
            return true;
        }
        std::memcpy(out_buf, desc.data(), need);
        if (out_returned) *out_returned = need;
        hle_SetLastError(kErrorSuccess);
        return true;
    }
    hle_SetLastError(kErrorNotSupported);
    return false;
}

uint64_t hle_CreateFileMappingW(uint64_t file_handle, uint32_t protect, uint32_t max_size_hi,
                                uint32_t max_size_lo, const char16_t* /*name*/) {
#if defined(__linux__) || defined(__ANDROID__)
    const bool writable = ((protect & 0xFFu) == recomp::mem::kPageReadWrite ||
                           (protect & 0xFFu) == recomp::mem::kPageExecuteReadWrite);
    uint64_t max_sz = (static_cast<uint64_t>(max_size_hi) << 32) | max_size_lo;

    FileMappingRecord rec{};
    rec.writable = writable;

    if (file_handle == recomp::io::kInvalidHandleValue) {
        // Anonymous shared memory backed by unlinked tmpfile / memfd
        if (max_sz == 0) max_sz = 4096ULL;
        const std::string tmp = get_c_drive_root() + "/.sai2_shm_XXXXXX";
        std::vector<char> tmpl(tmp.begin(), tmp.end());
        tmpl.push_back('\0');
        ensure_dir_recursive(get_c_drive_root());
        const int fd = mkstemp(tmpl.data());
        if (fd < 0) return 0;
        unlink(tmpl.data());
        if (ftruncate64(fd, static_cast<off64_t>(max_sz)) != 0) {
            close(fd);
            return 0;
        }
        rec.fd = fd;
        rec.owns_fd = true;
        rec.max_size = max_sz;
    } else {
        auto fent = recomp::io::GuestHandleTable::instance().lookup(file_handle);
        if (!fent || fent->posix_fd < 0) return 0;
        struct stat st{};
        if (fstat(fent->posix_fd, &st) != 0) return 0;
        const uint64_t cur_sz = static_cast<uint64_t>(st.st_size);
        if (max_sz == 0) max_sz = cur_sz;
        // CRITICAL SIGBUS PREVENTION (Appendix I.1.5 #2): pre-expand writable file via ftruncate64!
        if (writable && max_sz > cur_sz) {
            if (ftruncate64(fent->posix_fd, static_cast<off64_t>(max_sz)) != 0) {
                hle_SetLastError(kErrorAccessDenied);
                return 0;
            }
        }
        rec.fd = dup(fent->posix_fd);
        rec.owns_fd = true;
        rec.max_size = max_sz;
        rec.host_path = fent->host_path;
    }

    auto ment = std::make_shared<recomp::io::GuestHandleEntry>();
    ment->kind = recomp::io::HandleKind::FileMapping;
    const uint64_t hmap = recomp::io::GuestHandleTable::instance().allocate(std::move(ment));
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_mappings[hmap] = std::move(rec);
    }
    hle_SetLastError(0u);
    return hmap;
#else
    (void)file_handle;
    (void)protect;
    (void)max_size_hi;
    (void)max_size_lo;
    return 0;
#endif
}

uint64_t hle_MapViewOfFile(uint64_t mapping_handle, uint32_t desired_access, uint32_t offset_hi,
                           uint32_t offset_lo, size_t bytes_to_map) {
#if defined(__linux__) || defined(__ANDROID__)
    FileMappingRecord rec{};
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        auto it = g_mappings.find(mapping_handle);
        if (it == g_mappings.end()) return 0;
        rec = it->second;
    }
    const uint64_t offset = (static_cast<uint64_t>(offset_hi) << 32) | offset_lo;
    const size_t len = bytes_to_map ? bytes_to_map
                                    : static_cast<size_t>(rec.max_size > offset ? (rec.max_size - offset) : 4096ULL);
    const bool want_w = ((desired_access & kFileMapWrite) != 0) && rec.writable;
    const int prot = want_w ? (PROT_READ | PROT_WRITE) : PROT_READ;

    // Reserve a guaranteed low-39-bit no-TBI VA slot first, then overlay file mapping with MAP_FIXED!
    const uint64_t slot_va = recomp::mem::GuestVmaManager::instance().virtual_alloc(
        0, len, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (slot_va == 0) return 0;

    void* mapped = mmap(reinterpret_cast<void*>(static_cast<uintptr_t>(slot_va)), len, prot,
                        MAP_SHARED | MAP_FIXED, rec.fd, static_cast<off_t>(offset));
    if (mapped == MAP_FAILED) {
        recomp::mem::GuestVmaManager::instance().virtual_free(slot_va, 0, recomp::mem::kMemRelease);
        return 0;
    }
    const uint64_t va = reinterpret_cast<uint64_t>(mapped);
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        g_views[va] = MappedViewRecord{va, len};
    }
    return va;
#else
    (void)mapping_handle;
    (void)desired_access;
    (void)offset_hi;
    (void)offset_lo;
    (void)bytes_to_map;
    return 0;
#endif
}

bool hle_FlushViewOfFile(uint64_t base_addr, size_t bytes) {
#if defined(__linux__) || defined(__ANDROID__)
    size_t len = bytes;
    if (len == 0) {
        std::lock_guard<std::mutex> lk(g_map_mu);
        auto it = g_views.find(base_addr);
        if (it != g_views.end()) len = it->second.length;
    }
    if (len == 0) return false;
    return msync(reinterpret_cast<void*>(static_cast<uintptr_t>(base_addr)), len, MS_SYNC) == 0;
#else
    (void)base_addr;
    (void)bytes;
    return false;
#endif
}

bool hle_UnmapViewOfFile(uint64_t base_addr) {
    {
        std::lock_guard<std::mutex> lk(g_map_mu);
        auto it = g_views.find(base_addr);
        if (it == g_views.end()) return false;
        g_views.erase(it);
    }
    return recomp::mem::GuestVmaManager::instance().virtual_free(base_addr, 0, recomp::mem::kMemRelease);
}

uint64_t hle_CreateWaitableTimerW(bool manual_reset, const char16_t* /*name*/) {
    auto ent = std::make_shared<recomp::io::GuestHandleEntry>();
    ent->kind = recomp::io::HandleKind::Event;
    const uint64_t h = recomp::io::GuestHandleTable::instance().allocate(std::move(ent));
    std::lock_guard<std::mutex> lk(g_map_mu);
    g_timers[h] = WaitableTimerRecord{manual_reset, false, std::chrono::steady_clock::now(), 0};
    return h;
}

bool hle_SetWaitableTimer(uint64_t timer_handle, int64_t due_time_100ns, int32_t period_ms) {
    std::lock_guard<std::mutex> lk(g_map_mu);
    auto it = g_timers.find(timer_handle);
    if (it == g_timers.end()) return false;
    const int64_t rel_us = (due_time_100ns < 0) ? ((-due_time_100ns) / 10LL) : 0LL;
    it->second.due = std::chrono::steady_clock::now() + std::chrono::microseconds(rel_us);
    it->second.period_ms = period_ms;
    it->second.signaled = (rel_us == 0);
    return true;
}

uint32_t hle_WaitForSingleObject(uint64_t handle, uint32_t timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        std::chrono::steady_clock::time_point target{};
        {
            std::lock_guard<std::mutex> lk(g_map_mu);
            auto it = g_timers.find(handle);
            if (it == g_timers.end()) return 0xFFFFFFFFu;
            const auto now = std::chrono::steady_clock::now();
            if (it->second.signaled || now >= it->second.due) {
                if (!it->second.manual_reset) {
                    if (it->second.period_ms > 0) {
                        it->second.due = now + std::chrono::milliseconds(it->second.period_ms);
                        it->second.signaled = false;
                    } else {
                        it->second.signaled = false;
                    }
                }
                return 0u; // WAIT_OBJECT_0
            }
            target = it->second.due;
        }
        const auto now = std::chrono::steady_clock::now();
        if (timeout_ms != 0xFFFFFFFFu && now >= deadline) return 0x00000102u; // WAIT_TIMEOUT
        const auto sleep_until = (timeout_ms == 0xFFFFFFFFu) ? target : std::min(target, deadline);
        const auto wait_us = std::chrono::duration_cast<std::chrono::microseconds>(sleep_until - now).count();
        if (wait_us > 0) {
#if defined(__linux__) || defined(__ANDROID__)
            struct timespec req{};
            req.tv_sec = static_cast<time_t>(wait_us / 1000000LL);
            req.tv_nsec = static_cast<long>((wait_us % 1000000LL) * 1000LL);
            nanosleep(&req, nullptr);
#endif
        }
    }
}

// ============================================================================
// advapi32.dll / sechost.dll Virtual Registry & Token/SID & userenv.dll
// ============================================================================
namespace {

struct RegValue {
    std::u16string orig_name;
    uint32_t type = kRegSz;
    std::vector<uint8_t> data;
};

struct RegKeyNode {
    std::u16string path_low;
    std::unordered_map<std::string, RegValue> values; // key = utf8(lower(name))
};

std::mutex g_reg_mu;
bool g_reg_seeded = false;
uint64_t g_next_hkey = 0x0000000050000100ULL;
std::unordered_map<std::string, RegKeyNode> g_reg_tree;
std::unordered_map<uint64_t, std::string> g_open_hkeys;

std::string root_prefix(uint64_t root) {
    // Win64 registry pseudo-handles are sign-extended LONGs, e.g.
    // HKEY_LOCAL_MACHINE arrives as 0xFFFFFFFF80000002. Compare the low
    // 32 bits so both the SDK constants and actual Guest register values work.
    const uint32_t root32 = static_cast<uint32_t>(root);
    if (root32 == static_cast<uint32_t>(kHkeyClassesRoot)) return "hkcr\\";
    if (root32 == static_cast<uint32_t>(kHkeyCurrentUser)) return "hkcu\\";
    if (root32 == static_cast<uint32_t>(kHkeyLocalMachine)) return "hklm\\";
    auto it = g_open_hkeys.find(root);
    if (it != g_open_hkeys.end()) return it->second + "\\";
    return {};
}

void set_sz_locked(const std::string& key_path_low, const std::u16string& val_name,
                   const std::u16string& str_val, uint32_t type = kRegSz) {
    auto& node = g_reg_tree[key_path_low];
    node.path_low = recomp::io::utf8_to_utf16(key_path_low);
    RegValue rv{};
    rv.orig_name = val_name;
    rv.type = type;
    rv.data.resize((str_val.size() + 1) * sizeof(char16_t), 0);
    if (!str_val.empty()) std::memcpy(rv.data.data(), str_val.data(), str_val.size() * sizeof(char16_t));
    node.values[recomp::io::utf16_to_utf8(to_lower_u16(val_name.c_str()).c_str())] = std::move(rv);
}

} // namespace

VirtualRegistry& VirtualRegistry::instance() {
    static VirtualRegistry inst;
    return inst;
}

void VirtualRegistry::seed_locked() {
    if (g_reg_seeded) return;
    g_reg_seeded = true;
    // 1. User Shell Folders (SAI 2 + Wine shell32 prerequisite)
    set_sz_locked("hkcu\\software\\microsoft\\windows\\currentversion\\explorer\\user shell folders",
                  u"Personal", u"C:\\Users\\android\\Documents", kRegExpandSz);
    set_sz_locked("hkcu\\software\\microsoft\\windows\\currentversion\\explorer\\shell folders",
                  u"Personal", u"C:\\Users\\android\\Documents", kRegSz);
    // SAI probes the installed Windows edition during startup (and uses that
    // machine description while deriving its System ID). These reads used to
    // fail because sign-extended pseudo-handles missed root_prefix().
    const char* winver = "hklm\\software\\microsoft\\windows nt\\currentversion";
    set_sz_locked(winver, u"ProductName", u"Windows 10 Pro", kRegSz);
    set_sz_locked(winver, u"EditionID", u"Professional", kRegSz);
    set_sz_locked(winver, u"CSDVersion", u"", kRegSz);
    set_sz_locked(winver, u"CurrentBuildNumber", u"19045", kRegSz);
    set_sz_locked(winver, u"ReleaseID", u"2009", kRegSz);
    set_sz_locked(winver, u"CurrentVersion", u"6.3", kRegSz);
    // 2. Lock FileOpenDialog / FileSaveDialog CLSIDs to SAF Native HLE (never hijacked by Wine ole32!)
    set_sz_locked("hkcr\\clsid\\{dc1c5a9c-e88a-4dde-a5a1-60f82a20aef7}", u"", u"SAF Native FileOpenDialog");
    set_sz_locked("hkcr\\clsid\\{dc1c5a9c-e88a-4dde-a5a1-60f82a20aef7}\\inprocserver32", u"",
                  u"recomp_saf_hle.dll");
    set_sz_locked("hkcr\\clsid\\{c0b4e2f3-ba21-4773-8dba-335ec946eb8b}", u"", u"SAF Native FileSaveDialog");
    set_sz_locked("hkcr\\clsid\\{c0b4e2f3-ba21-4773-8dba-335ec946eb8b}\\inprocserver32", u"",
                  u"recomp_saf_hle.dll");
    // SAI2 uses the presence of the RealTimeStylus COM registration as its
    // Windows Ink availability probe. On Win8+ it does not instantiate this
    // legacy object, but a missing key still forces the saved Windows API
    // selection back to WinTab during configuration load.
    set_sz_locked("hkcr\\clsid\\{e26b366d-f998-43ce-836f-cb6d904432b0}", u"",
                  u"RealTimeStylus Class");
    // 3. Ensure Fonts key exists even before scan_system_fonts()
    g_reg_tree["hklm\\software\\microsoft\\windows nt\\currentversion\\fonts"].path_low =
        u"hklm\\software\\microsoft\\windows nt\\currentversion\\fonts";
}

void VirtualRegistry::ensure_default_seeds() {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    seed_locked();
}

void VirtualRegistry::sync_fonts_from_font_registry() {
    const auto entries = recomp::gui::FontRegistry::instance().snapshot_virtual_registry_fonts();
    std::lock_guard<std::mutex> lk(g_reg_mu);
    seed_locked();
    const std::string k = "hklm\\software\\microsoft\\windows nt\\currentversion\\fonts";
    for (const auto& f : entries) {
        set_sz_locked(k, recomp::io::utf8_to_utf16(f.value_name), recomp::io::utf8_to_utf16(f.file_name));
    }
}

uint32_t VirtualRegistry::open_key_w(uint64_t root_hkey, const char16_t* subkey, uint64_t* out_hkey) {
    if (!out_hkey) return kErrorInvalidParameter;
    std::lock_guard<std::mutex> lk(g_reg_mu);
    seed_locked();
    std::string full = root_prefix(root_hkey);
    if (full.empty()) return kErrorInvalidHandle;
    if (subkey && *subkey) {
        full += to_lower_ascii(recomp::io::utf16_to_utf8(subkey));
    } else if (!full.empty() && full.back() == '\\') {
        full.pop_back();
    }
    if (g_reg_tree.find(full) == g_reg_tree.end()) {
        return kErrorFileNotFound;
    }
    const uint64_t h = g_next_hkey;
    g_next_hkey += 4;
    g_open_hkeys[h] = full;
    *out_hkey = h;
    return kErrorSuccess;
}

uint32_t VirtualRegistry::close_key(uint64_t hkey) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    return g_open_hkeys.erase(hkey) > 0 ? kErrorSuccess : kErrorInvalidHandle;
}

uint32_t VirtualRegistry::set_value_w(uint64_t hkey, const char16_t* value_name, uint32_t type,
                                      const void* data, uint32_t cb_data) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    auto it = g_open_hkeys.find(hkey);
    if (it == g_open_hkeys.end()) return kErrorInvalidHandle;
    auto& node = g_reg_tree[it->second];
    const std::u16string orig = value_name ? std::u16string(value_name) : std::u16string();
    const std::string vkey = recomp::io::utf16_to_utf8(to_lower_u16(orig.c_str()).c_str());
    RegValue rv{};
    rv.orig_name = orig;
    rv.type = type;
    if (data && cb_data > 0) {
        rv.data.resize(cb_data);
        std::memcpy(rv.data.data(), data, cb_data);
    }
    node.values[vkey] = std::move(rv);
    return kErrorSuccess;
}

uint32_t VirtualRegistry::query_value_w(uint64_t hkey, const char16_t* value_name, uint32_t* out_type,
                                        void* out_data, uint32_t* inout_cb) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    auto it = g_open_hkeys.find(hkey);
    if (it == g_open_hkeys.end()) return kErrorInvalidHandle;
    auto tit = g_reg_tree.find(it->second);
    if (tit == g_reg_tree.end()) return kErrorFileNotFound;
    const std::string vkey = value_name ? recomp::io::utf16_to_utf8(to_lower_u16(value_name).c_str()) : "";
    auto vit = tit->second.values.find(vkey);
    if (vit == tit->second.values.end()) return kErrorFileNotFound;
    const auto& rv = vit->second;
    if (out_type) *out_type = rv.type;
    const uint32_t need = static_cast<uint32_t>(rv.data.size());
    if (!out_data) {
        if (inout_cb) *inout_cb = need;
        return kErrorSuccess;
    }
    if (!inout_cb || *inout_cb < need) {
        if (inout_cb) *inout_cb = need;
        return kErrorMoreData;
    }
    if (need > 0) std::memcpy(out_data, rv.data.data(), need);
    *inout_cb = need;
    return kErrorSuccess;
}

uint32_t VirtualRegistry::enum_value_w(uint64_t hkey, uint32_t index, char16_t* out_name,
                                       uint32_t* inout_name_chars, uint32_t* out_type,
                                       void* out_data, uint32_t* inout_cb) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    auto it = g_open_hkeys.find(hkey);
    if (it == g_open_hkeys.end()) return kErrorInvalidHandle;
    auto tit = g_reg_tree.find(it->second);
    if (tit == g_reg_tree.end()) return 259u /*ERROR_NO_MORE_ITEMS*/;
    if (index >= tit->second.values.size()) return 259u;
    auto vit = tit->second.values.begin();
    std::advance(vit, index);
    const auto& rv = vit->second;
    if (out_type) *out_type = rv.type;
    if (out_name && inout_name_chars) {
        const uint32_t need = static_cast<uint32_t>(rv.orig_name.size());
        if (*inout_name_chars <= need) {
            *inout_name_chars = need;
            return kErrorMoreData;
        }
        if (need > 0) std::memcpy(out_name, rv.orig_name.data(), need * sizeof(char16_t));
        out_name[need] = 0;
        *inout_name_chars = need;
    }
    if (out_data && inout_cb) {
        const uint32_t need = static_cast<uint32_t>(rv.data.size());
        if (*inout_cb < need) {
            *inout_cb = need;
            return kErrorMoreData;
        }
        if (need > 0) std::memcpy(out_data, rv.data.data(), need);
        *inout_cb = need;
    } else if (inout_cb) {
        *inout_cb = static_cast<uint32_t>(rv.data.size());
    }
    return kErrorSuccess;
}

// Token / SID stubs (SAI 2 startup hard gate #4: low-39-bit SID layout)
struct FakeSid {
    uint8_t revision;
    uint8_t sub_auth_count;
    uint8_t authority[6];
    uint32_t sub_auth[4];
};

bool hle_OpenProcessToken(uint64_t /*proc_handle*/, uint32_t /*desired_access*/, uint64_t* out_token) {
    if (!out_token) return false;
    *out_token = 0x0000000000000770ULL;
    return true;
}

bool hle_GetTokenInformation(uint64_t token, uint32_t info_class, void* out_buf, uint32_t buf_len,
                             uint32_t* out_ret_len) {
    if (token == 0 || !out_ret_len) return false;
    if (info_class == 18u /*TokenElevationType*/) {
        *out_ret_len = 4u;
        if (!out_buf || buf_len < 4u) {
            hle_SetLastError(122u);
            return false;
        }
        const uint32_t elev = 1u; // TokenElevationTypeDefault
        std::memcpy(out_buf, &elev, 4);
        return true;
    }
    if (info_class == 19u /*TokenLinkedToken*/) {
        *out_ret_len = 8u;
        if (!out_buf || buf_len < 8u) {
            hle_SetLastError(122u);
            return false;
        }
        const uint64_t linked = token;
        std::memcpy(out_buf, &linked, 8);
        return true;
    }
    if (info_class == 2u /*TokenGroups*/) {
        *out_ret_len = 24u;
        if (!out_buf || buf_len < 24u) {
            hle_SetLastError(122u);
            return false;
        }
        std::memset(out_buf, 0, 24u); // GroupCount = 0 (standard non-elevated user)
        return true;
    }
    *out_ret_len = 4u;
    if (out_buf && buf_len >= 4u) std::memset(out_buf, 0, 4u);
    return true;
}

bool hle_AllocateAndInitializeSid(uint8_t sub_auth_count, uint32_t sa0, uint32_t sa1, uint64_t* out_sid_va) {
    if (!out_sid_va || sub_auth_count > 4) return false;
    auto* sid = static_cast<FakeSid*>(recomp::mem::hle_calloc(1, sizeof(FakeSid)));
    if (!sid) return false;
    sid->revision = 1u;
    sid->sub_auth_count = sub_auth_count;
    sid->authority[5] = 5u; // SECURITY_NT_AUTHORITY
    sid->sub_auth[0] = sa0;
    sid->sub_auth[1] = sa1;
    *out_sid_va = reinterpret_cast<uintptr_t>(sid);
    return true;
}

bool hle_EqualSid(uint64_t sid1_va, uint64_t sid2_va) noexcept {
    if (sid1_va == 0 || sid2_va == 0) return false;
    const auto* a = reinterpret_cast<const FakeSid*>(static_cast<uintptr_t>(sid1_va));
    const auto* b = reinterpret_cast<const FakeSid*>(static_cast<uintptr_t>(sid2_va));
    if (a->revision != b->revision || a->sub_auth_count != b->sub_auth_count) return false;
    for (uint8_t i = 0; i < a->sub_auth_count && i < 4; ++i) {
        if (a->sub_auth[i] != b->sub_auth[i]) return false;
    }
    return true;
}

uint64_t hle_FreeSid(uint64_t sid_va) noexcept {
    if (sid_va != 0) recomp::mem::hle_free(reinterpret_cast<void*>(static_cast<uintptr_t>(sid_va)));
    return 0ULL;
}

bool hle_GetProfilesDirectoryW(char16_t* out_buf, uint32_t* inout_chars) {
    static constexpr char16_t kDir[] = u"C:\\Users";
    constexpr uint32_t kNeed = static_cast<uint32_t>(sizeof(kDir) / sizeof(char16_t));
    if (!inout_chars) return false;
    if (!out_buf || *inout_chars < kNeed) {
        *inout_chars = kNeed;
        hle_SetLastError(122u);
        return false;
    }
    std::memcpy(out_buf, kDir, sizeof(kDir));
    *inout_chars = kNeed;
    return true;
}

// ============================================================================
// Unified Win64 ABI Thunks & HLE Module Registration
// ============================================================================
namespace {

uint64_t monotonic_ns() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#else
    return 0ULL;
#endif
}

void thunk_VirtualAlloc(CPUContext* ctx) {
    const uint64_t desired = ctx->gpr[1];
    const size_t size = static_cast<size_t>(ctx->gpr[2]);
    const uint32_t type = static_cast<uint32_t>(ctx->gpr[8]);
    const uint32_t protect = static_cast<uint32_t>(ctx->gpr[9]);
    auto& vma = recomp::mem::GuestVmaManager::instance();
    ctx->gpr[0] = (desired == 0)
                      ? vma.virtual_alloc_low32(size, type, protect)
                      : vma.virtual_alloc(desired, size, type, protect);
}

void thunk_VirtualFree(CPUContext* ctx) {
    ctx->gpr[0] = recomp::mem::GuestVmaManager::instance().virtual_free(
                      ctx->gpr[1], static_cast<size_t>(ctx->gpr[2]), static_cast<uint32_t>(ctx->gpr[8]))
                      ? 1ULL
                      : 0ULL;
}

void thunk_QueryPerformanceFrequency(CPUContext* ctx) {
    if (ctx->gpr[1] != 0) recomp::mem_w<int64_t>(ctx->gpr[1], 1000000000LL);
    ctx->gpr[0] = 1ULL;
}

void thunk_QueryPerformanceCounter(CPUContext* ctx) {
    if (ctx->gpr[1] != 0) recomp::mem_w<int64_t>(ctx->gpr[1], static_cast<int64_t>(monotonic_ns()));
    ctx->gpr[0] = 1ULL;
}

void thunk_GetStdHandle(CPUContext* ctx) {
    const uint32_t w = static_cast<uint32_t>(ctx->gpr[1]);
    ctx->gpr[0] = (w == static_cast<uint32_t>(-11)) ? 0x101ULL
                                                    : ((w == static_cast<uint32_t>(-12)) ? 0x102ULL : 0ULL);
}

void thunk_WriteFile(CPUContext* ctx) {
    uint32_t written = 0;
    const uint64_t ov = recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x28ULL);
    uint64_t ov_off = UINT64_MAX;
    if (ov != 0) {
        // Win64 OVERLAPPED union at +16: { uint32 Offset, uint32 OffsetHigh }.
        ov_off = static_cast<uint64_t>(recomp::mem_r<uint32_t>(ov + 16)) |
                 (static_cast<uint64_t>(recomp::mem_r<uint32_t>(ov + 20)) << 32);
    }
    const bool ok = hle_WriteFile(ctx->gpr[1], reinterpret_cast<const void*>(static_cast<uintptr_t>(ctx->gpr[2])),
                                  static_cast<uint32_t>(ctx->gpr[8]), &written, ov_off);
    if (ctx->gpr[9] != 0) recomp::mem_w<uint32_t>(ctx->gpr[9], written);
    if (ov != 0 && ok) {
        recomp::mem_w<uint64_t>(ov, 0); // Internal = STATUS_SUCCESS
        recomp::mem_w<uint64_t>(ov + 8, written); // InternalHigh = bytes transferred
        const uint64_t event_handle = recomp::mem_r<uint64_t>(ov + 24);
        if (event_handle != 0) signal_application_completion_event(event_handle);
    }
    ctx->gpr[0] = ok ? 1ULL : 0ULL;
}

void thunk_GetVersionExW(CPUContext* ctx) {
    auto* info = reinterpret_cast<recomp::wintab::OsVersionInfoW64*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = recomp::wintab::hle_GetVersionExW(info) ? 1ULL : 0ULL;
}

void thunk_GetSystemInfo(CPUContext* ctx) {
    hle_GetSystemInfo(reinterpret_cast<SystemInfo64*>(static_cast<uintptr_t>(ctx->gpr[1])));
}

void thunk_GetSystemFirmwareTable(CPUContext* ctx) {
    ctx->gpr[0] = hle_GetSystemFirmwareTable(
        static_cast<uint32_t>(ctx->gpr[1]), static_cast<uint32_t>(ctx->gpr[2]),
        reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->gpr[8])), static_cast<uint32_t>(ctx->gpr[9]));
}

void thunk_GetLastError(CPUContext* ctx) { ctx->gpr[0] = hle_GetLastError(); }
void thunk_SetLastError(CPUContext* ctx) { hle_SetLastError(static_cast<uint32_t>(ctx->gpr[1])); }

void thunk_LoadLibraryA(CPUContext* ctx) {
    const auto* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const uint64_t h = recomp::ldr::ModuleManager::instance().load_library_a(name);
#if defined(__ANDROID__)
    __android_log_print(h ? ANDROID_LOG_INFO : ANDROID_LOG_WARN, "SAI2Boot", "LoadLibraryA('%s') -> 0x%llx",
                        name ? name : "<null>", static_cast<unsigned long long>(h));
#endif
    ctx->gpr[0] = h;
}

void thunk_LoadLibraryW(CPUContext* ctx) {
    const auto* name = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const uint64_t h = recomp::ldr::ModuleManager::instance().load_library_ex_w(name, 0u);
#if defined(__ANDROID__)
    __android_log_print(h ? ANDROID_LOG_INFO : ANDROID_LOG_WARN, "SAI2Boot", "LoadLibraryW('%s') -> 0x%llx",
                        recomp::io::utf16_to_utf8(name).c_str(), static_cast<unsigned long long>(h));
#endif
    ctx->gpr[0] = h;
}

void thunk_GetModuleHandleA(CPUContext* ctx) {
    const auto* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = recomp::ldr::ModuleManager::instance().get_module_handle_a(name);
}

void thunk_GetModuleHandleW(CPUContext* ctx) {
    const auto* name = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = recomp::ldr::ModuleManager::instance().get_module_handle_w(name);
}

void thunk_GetProcAddress(CPUContext* ctx) {
    const auto* sym = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[2]));
    const uint64_t va = recomp::ldr::ModuleManager::instance().get_proc_address(ctx->gpr[1], sym);
#if defined(__ANDROID__)
    const bool is_ord = (reinterpret_cast<uintptr_t>(sym) < 0x10000u);
    __android_log_print(va ? ANDROID_LOG_INFO : ANDROID_LOG_WARN, "SAI2Boot",
                        "GetProcAddress(h=0x%llx, '%s') -> 0x%llx",
                        static_cast<unsigned long long>(ctx->gpr[1]),
                        is_ord ? "#ord" : (sym ? sym : "<null>"),
                        static_cast<unsigned long long>(va));
#endif
    ctx->gpr[0] = va;
}

void thunk_IsWow64Process(CPUContext* ctx) {
    auto* out = reinterpret_cast<int32_t*>(static_cast<uintptr_t>(ctx->gpr[2]));
    if (out) *out = 0;
    ctx->gpr[0] = 1ULL;
}

void thunk_FreeLibrary(CPUContext* ctx) {
    ctx->gpr[0] = recomp::ldr::ModuleManager::instance().free_library(ctx->gpr[1]) ? 1ULL : 0ULL;
}

void thunk_NtSetInformationFile(CPUContext* ctx) {
    // 5th Win64 argument lies at [RSP + 0x28]
    const uint32_t info_class = recomp::mem_r<uint32_t>(ctx->gpr[4] + 0x28ULL);
    ctx->gpr[0] = hle_NtSetInformationFile(
        ctx->gpr[1], reinterpret_cast<IoStatusBlock64*>(static_cast<uintptr_t>(ctx->gpr[2])),
        reinterpret_cast<const void*>(static_cast<uintptr_t>(ctx->gpr[8])), static_cast<uint32_t>(ctx->gpr[9]),
        info_class);
}

void thunk_RtlNtStatusToDosError(CPUContext* ctx) {
    ctx->gpr[0] = hle_RtlNtStatusToDosError(static_cast<uint32_t>(ctx->gpr[1]));
}

void thunk_wine_dbg_get_channel_flags(CPUContext* ctx) { ctx->gpr[0] = 0ULL; }
void thunk_wine_dbg_output(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(hle_wine_dbg_output(
        reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]))));
}

void thunk_SysAllocString(CPUContext* ctx) {
    const auto* ws = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[1]));
    if (!ws) {
        ctx->gpr[0] = 0ULL;
        return;
    }
    size_t len = 0;
    while (ws[len] != 0) ++len;
    const uint32_t byte_len = static_cast<uint32_t>(len * sizeof(char16_t));
    // BSTR layout: [uint32_t byte_len][-4 .. -1], [UTF-16LE chars + NUL][0 .. byte_len+1] in low-39-bit heap!
    auto* raw = static_cast<uint8_t*>(recomp::mem::hle_calloc(1, 4u + byte_len + 2u));
    if (!raw) {
        ctx->gpr[0] = 0ULL;
        return;
    }
    std::memcpy(raw, &byte_len, 4);
    if (byte_len > 0) std::memcpy(raw + 4, ws, byte_len);
    ctx->gpr[0] = reinterpret_cast<uintptr_t>(raw + 4);
}

void thunk_SysFreeString(CPUContext* ctx) {
    if (ctx->gpr[1] != 0) {
        auto* p = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(ctx->gpr[1])) - 4;
        recomp::mem::hle_free(p);
    }
    ctx->gpr[0] = 0ULL;
}

void thunk_OleInitialize(CPUContext* ctx) { ctx->gpr[0] = 0ULL; /* S_OK */ }
void thunk_CoCreateInstance(CPUContext* ctx) {
    const auto* clsid = reinterpret_cast<const recomp::dialog::WinGuid*>(static_cast<uintptr_t>(ctx->gpr[1]));
    auto* out_ppv = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x28ULL)));
    if (clsid && out_ppv &&
        (recomp::dialog::guid_equal(*clsid, recomp::dialog::kClsidFileOpenDialog) ||
         recomp::dialog::guid_equal(*clsid, recomp::dialog::kClsidFileSaveDialog))) {
        ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
            recomp::dialog::hle_co_create_file_dialog(*clsid, out_ppv)));
        return;
    }
    ctx->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kRegdbEClassNotReg);
}

void thunk_CoTaskMemAlloc(CPUContext* ctx) {
    ctx->gpr[0] = reinterpret_cast<uintptr_t>(recomp::dialog::hle_co_task_mem_alloc(static_cast<size_t>(ctx->gpr[1])));
}

void thunk_CoTaskMemFree(CPUContext* ctx) {
    recomp::dialog::hle_co_task_mem_free(reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->gpr[1])));
}

void thunk_GetProfilesDirectoryW(CPUContext* ctx) {
    ctx->gpr[0] = hle_GetProfilesDirectoryW(
                      reinterpret_cast<char16_t*>(static_cast<uintptr_t>(ctx->gpr[1])),
                      reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ctx->gpr[2])))
                      ? 1ULL
                      : 0ULL;
}

void thunk_GetOpenFileNameW(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(recomp::dialog::hle_GetOpenFileNameW(
        reinterpret_cast<recomp::dialog::OpenFileNameW64*>(static_cast<uintptr_t>(ctx->gpr[1]))));
}

void thunk_GetSaveFileNameW(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint64_t>(recomp::dialog::hle_GetSaveFileNameW(
        reinterpret_cast<recomp::dialog::OpenFileNameW64*>(static_cast<uintptr_t>(ctx->gpr[1]))));
}

void thunk_VerLanguageNameW(CPUContext* ctx) {
    const auto* dst = reinterpret_cast<char16_t*>(static_cast<uintptr_t>(ctx->gpr[2]));
    const uint32_t cap = static_cast<uint32_t>(ctx->gpr[8]);
    static constexpr char16_t kName[] = u"English (United States)";
    constexpr uint32_t kLen = static_cast<uint32_t>(sizeof(kName) / sizeof(char16_t)) - 1u;
    if (dst && cap > 0) {
        const uint32_t n = std::min(kLen, cap - 1u);
        auto* out = const_cast<char16_t*>(dst);
        std::memcpy(out, kName, n * sizeof(char16_t));
        out[n] = 0;
        ctx->gpr[0] = n;
    } else {
        ctx->gpr[0] = 0;
    }
}

void thunk_VerLanguageNameA(CPUContext* ctx) {
    auto* dst = reinterpret_cast<char*>(static_cast<uintptr_t>(ctx->gpr[2]));
    const uint32_t cap = static_cast<uint32_t>(ctx->gpr[8]);
    static constexpr char kName[] = "English (United States)";
    constexpr uint32_t kLen = static_cast<uint32_t>(sizeof(kName) - 1u);
    if (dst && cap > 0) {
        const uint32_t n = std::min(kLen, cap - 1u);
        std::memcpy(dst, kName, n);
        dst[n] = '\0';
        ctx->gpr[0] = n;
    } else {
        ctx->gpr[0] = 0;
    }
}

void thunk_HeapAlloc(CPUContext* ctx) {
    const uint32_t flags = static_cast<uint32_t>(ctx->gpr[2]);
    const size_t sz = static_cast<size_t>(ctx->gpr[8]);
    void* p = (flags & 0x08u /*HEAP_ZERO_MEMORY*/) ? recomp::mem::hle_calloc(1, sz) : recomp::mem::hle_malloc(sz);
    ctx->gpr[0] = reinterpret_cast<uintptr_t>(p);
}

void thunk_HeapFree(CPUContext* ctx) {
    recomp::mem::hle_free(reinterpret_cast<void*>(static_cast<uintptr_t>(ctx->gpr[8])));
    ctx->gpr[0] = 1ULL;
}

void thunk_MultiByteToWideChar(CPUContext* ctx) {
    const uint32_t cp = static_cast<uint32_t>(ctx->gpr[1]);
    const auto* src = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[8]));
    const int32_t src_bytes = static_cast<int32_t>(ctx->gpr[9]);
    const auto* dst = reinterpret_cast<char16_t*>(static_cast<uintptr_t>(recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x28ULL)));
    const int32_t dst_chars = static_cast<int32_t>(recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x30ULL));
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
        hle_MultiByteToWideChar(cp, src, src_bytes, const_cast<char16_t*>(dst), dst_chars)));
}

void thunk_WideCharToMultiByte(CPUContext* ctx) {
    const uint32_t cp = static_cast<uint32_t>(ctx->gpr[1]);
    const auto* src = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(ctx->gpr[8]));
    const int32_t src_chars = static_cast<int32_t>(ctx->gpr[9]);
    auto* dst = reinterpret_cast<char*>(static_cast<uintptr_t>(recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x28ULL)));
    const int32_t dst_bytes = static_cast<int32_t>(recomp::mem_r<uint64_t>(ctx->gpr[4] + 0x30ULL));
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
        hle_WideCharToMultiByte(cp, src, src_chars, dst, dst_bytes)));
}

void thunk_ucrt_strlen(CPUContext* ctx) {
    const auto* s = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = s ? std::strlen(s) : 0ULL;
}

void thunk_ucrt_strcpy(CPUContext* ctx) {
    auto* dst = reinterpret_cast<char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const auto* src = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[2]));
    if (dst && src) std::strcpy(dst, src);
    ctx->gpr[0] = ctx->gpr[1];
}

void thunk_ucrt_strrchr(CPUContext* ctx) {
    const auto* s = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const int ch = static_cast<int>(static_cast<uint8_t>(ctx->gpr[2]));
    ctx->gpr[0] = s ? reinterpret_cast<uintptr_t>(std::strrchr(s, ch)) : 0ULL;
}

void thunk_lstrcmpiA(CPUContext* ctx) {
    const auto* a = reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const auto* b = reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(ctx->gpr[2]));
    if (!a || !b) {
        ctx->gpr[0] = 0;
        return;
    }
    while (*a && *b) {
        const int ca = std::tolower(*a++);
        const int cb = std::tolower(*b++);
        if (ca != cb) {
            ctx->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(ca - cb));
            return;
        }
    }
    ctx->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(std::tolower(*a) - std::tolower(*b)));
}

void thunk_ret_zero(CPUContext* ctx) { ctx->gpr[0] = 0ULL; }

std::once_flag g_core_hle_once;

} // namespace

void register_core_hle_modules_and_exports() {
    std::call_once(g_core_hle_once, []() {
        auto& mm = recomp::ldr::ModuleManager::instance();
        VirtualRegistry::instance().ensure_default_seeds();

        // Block untrusted local userenv.dll hijack DLLs (Appendix I.1.6)
        mm.block_hijack_dll("userenv.dll");

        // ntdll.dll
        mm.register_hle_module("ntdll.dll");
        mm.register_hle_export("ntdll.dll", "NtSetInformationFile", &thunk_NtSetInformationFile);
        mm.register_hle_export("ntdll.dll", "RtlNtStatusToDosError", &thunk_RtlNtStatusToDosError);
        mm.register_hle_export("ntdll.dll", "__wine_dbg_get_channel_flags", &thunk_wine_dbg_get_channel_flags);
        mm.register_hle_export("ntdll.dll", "__wine_dbg_output", &thunk_wine_dbg_output);

        // kernel32.dll (also serves kernelbase.dll and api-ms-win-core-*)
        mm.register_hle_module("kernel32.dll");
        mm.register_hle_export("kernel32.dll", "VirtualAlloc", &thunk_VirtualAlloc);
        mm.register_hle_export("kernel32.dll", "VirtualFree", &thunk_VirtualFree);
        mm.register_hle_export("kernel32.dll", "QueryPerformanceFrequency", &thunk_QueryPerformanceFrequency);
        mm.register_hle_export("kernel32.dll", "QueryPerformanceCounter", &thunk_QueryPerformanceCounter);
        mm.register_hle_export("kernel32.dll", "GetStdHandle", &thunk_GetStdHandle);
        mm.register_hle_export("kernel32.dll", "WriteFile", &thunk_WriteFile);
        mm.register_hle_export("kernel32.dll", "GetVersionExW", &thunk_GetVersionExW);
        mm.register_hle_export("kernel32.dll", "GetSystemInfo", &thunk_GetSystemInfo);
        mm.register_hle_export("kernel32.dll", "GetSystemFirmwareTable", &thunk_GetSystemFirmwareTable);
        mm.register_hle_export("kernel32.dll", "GetLastError", &thunk_GetLastError);
        mm.register_hle_export("kernel32.dll", "SetLastError", &thunk_SetLastError);
        mm.register_hle_export("kernel32.dll", "LoadLibraryA", &thunk_LoadLibraryA);
        mm.register_hle_export("kernel32.dll", "LoadLibraryW", &thunk_LoadLibraryW);
        mm.register_hle_export("kernel32.dll", "GetModuleHandleA", &thunk_GetModuleHandleA);
        mm.register_hle_export("kernel32.dll", "GetModuleHandleW", &thunk_GetModuleHandleW);
        mm.register_hle_export("kernel32.dll", "GetProcAddress", &thunk_GetProcAddress);
        mm.register_hle_export("kernel32.dll", "FreeLibrary", &thunk_FreeLibrary);
        mm.register_hle_export("kernel32.dll", "IsWow64Process", &thunk_IsWow64Process);
        mm.register_hle_export("kernel32.dll", "VerLanguageNameA", &thunk_VerLanguageNameA);
        mm.register_hle_export("kernel32.dll", "VerLanguageNameW", &thunk_VerLanguageNameW);
        mm.register_hle_export("kernel32.dll", "HeapAlloc", &thunk_HeapAlloc);
        mm.register_hle_export("kernel32.dll", "HeapFree", &thunk_HeapFree);
        mm.register_hle_export("kernel32.dll", "MultiByteToWideChar", &thunk_MultiByteToWideChar);
        mm.register_hle_export("kernel32.dll", "WideCharToMultiByte", &thunk_WideCharToMultiByte);
        mm.register_hle_export("kernel32.dll", "lstrcmpiA", &thunk_lstrcmpiA);
        mm.register_hle_export("kernel32.dll", "DeleteFileA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "MoveFileA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "GetFileAttributesA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "GetTempFileNameA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "OpenFile", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "_lclose", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "LZOpenFileA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "LZCopy", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "LZClose", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "GetFileVersionInfoA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "GetFileVersionInfoW", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "VerQueryValueA", &thunk_ret_zero);
        mm.register_hle_export("kernel32.dll", "VerQueryValueW", &thunk_ret_zero);

        // ucrtbase.dll (minimal bootstrap HLE exports for Wine pure-PE DLLs before full Wine ucrtbase)
        mm.register_hle_module("ucrtbase.dll");
        mm.register_hle_export("ucrtbase.dll", "strlen", &thunk_ucrt_strlen);
        mm.register_hle_export("ucrtbase.dll", "strcpy", &thunk_ucrt_strcpy);
        mm.register_hle_export("ucrtbase.dll", "strrchr", &thunk_ucrt_strrchr);
        mm.register_hle_export("ucrtbase.dll", "__stdio_common_vsprintf", &thunk_ret_zero);

        // advapi32.dll (also serves sechost.dll)
        mm.register_hle_module("advapi32.dll");

        // userenv.dll (hijack-blocked minimal HLE)
        mm.register_hle_module("userenv.dll");
        mm.register_hle_export("userenv.dll", "GetProfilesDirectoryW", &thunk_GetProfilesDirectoryW);

        // comdlg32.dll (Android SAF HLE)
        mm.register_hle_module("comdlg32.dll");
        mm.register_hle_export("comdlg32.dll", "GetOpenFileNameW", &thunk_GetOpenFileNameW);
        mm.register_hle_export("comdlg32.dll", "GetSaveFileNameW", &thunk_GetSaveFileNameW);

        // ole32.dll (SAF CLSID_FileOpen/SaveDialog locked over Wine ole32)
        mm.register_hle_module("ole32.dll");
        mm.register_hle_export("ole32.dll", "OleInitialize", &thunk_OleInitialize);
        mm.register_hle_export("ole32.dll", "CoCreateInstance", &thunk_CoCreateInstance);
        mm.register_hle_export("ole32.dll", "CoTaskMemAlloc", &thunk_CoTaskMemAlloc);
        mm.register_hle_export("ole32.dll", "CoTaskMemFree", &thunk_CoTaskMemFree);

        // oleaut32.dll (ordinal #2 SysAllocString, #6 SysFreeString fallback)
        mm.register_hle_module("oleaut32.dll");
        mm.register_hle_export("oleaut32.dll", "SysAllocString", &thunk_SysAllocString, 2u);
        mm.register_hle_export("oleaut32.dll", "SysFreeString", &thunk_SysFreeString, 6u);
    });
}

} // namespace recomp::os
