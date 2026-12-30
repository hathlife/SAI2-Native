// Complete Win32 IAT HLE Registration Layer for real sai2.exe (370/370 static imports across 14 DLLs
// + dynamic wintab32.dll / dwmapi.dll).
// Clean-room C++20 implementation mapping directly onto P1-P4 runtime subsystems (GuestVmaManager,
// mimalloc/low-39 heap, GuestHandleTable, futex CriticalSection, FLS, SEH/Unwind, WindowManager,
// GdiManager, FontRegistry, ImeBridge, WinTabManager, PrivateProfileStore, VirtualRegistry, SafLeaseTable).

#include "sai2_win32_iat_hle.hpp"

#include "saf_lease_table.hpp"
#include "cursor_manager.hpp"
#include "draw_text_prefix.hpp"
#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_fls.hpp"
#include "guest_heap.hpp"
#include "guest_io.hpp"
#include "guest_path.hpp"
#include "guest_sync.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "host_presentation_policy.hpp"
#include "ime_bridge.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "pe_runner.hpp"
#include "pointer_hle.hpp"
#include "private_profile_ini.hpp"
#include "sai2_owned_window_policy.hpp"
#include "sai2_sfl_layout.hpp"
#include "stylus_slot_override.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"
#include "win32_shell_constants.hpp"
#include "win32_status.hpp"
#include "win32_window_styles.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace {
struct Sai2TraceSink {
    std::mutex mu;
    std::FILE* fp = nullptr;
    uint32_t file_lines = 0;
    uint32_t logcat_lines = 0;
};
Sai2TraceSink& trace_sink() {
    static Sai2TraceSink s;
    return s;
}
void sai2_trace_write(bool warn, const char* fmt, ...) {
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;

    auto& s = trace_sink();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.fp && s.file_lines < 6000u) {
        std::fputs(buf, s.fp);
        if (buf[std::min<int>(n, static_cast<int>(sizeof(buf) - 1)) - 1] != '\n') {
            std::fputc('\n', s.fp);
        }
        ++s.file_lines;
        if (warn || (s.file_lines & 7u) == 0u) std::fflush(s.fp);
    }
#if defined(__ANDROID__)
    if (warn || s.logcat_lines < 60u) {
        ++s.logcat_lines;
        __android_log_print(warn ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "SAI2Boot", "%s", buf);
    }
#else
    if (warn) std::fprintf(stderr, "[SAI2Boot][WARN] %s", buf);
#endif
}
} // namespace

#define SAI2_LOGI(...) sai2_trace_write(false, __VA_ARGS__)
#define SAI2_LOGW(...) sai2_trace_write(true, __VA_ARGS__)

extern thread_local recomp::CPUContext* t_current_ctx;
extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
extern uint32_t current_guest_tid() noexcept;

namespace recomp::os {

namespace {

// ============================================================================
// Win64 Fastcall ABI Argument Accessors (at HLE thunk entry, [RSP] == ret RIP)
// ============================================================================
inline uint64_t a1(const CPUContext* c) noexcept { return c->gpr[1]; }
inline uint64_t a2(const CPUContext* c) noexcept { return c->gpr[2]; }
inline uint64_t a3(const CPUContext* c) noexcept { return c->gpr[8]; }
inline uint64_t a4(const CPUContext* c) noexcept { return c->gpr[9]; }
inline uint64_t a5(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x28ULL); }
inline uint64_t a6(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x30ULL); }
inline uint64_t a7(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x38ULL); }
inline uint64_t a8(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x40ULL); }
inline uint64_t a9(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x48ULL); }
[[maybe_unused]] inline uint64_t a10(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x50ULL); }
inline uint64_t a11(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x58ULL); }
inline uint64_t a12(const CPUContext* c) noexcept { return recomp::mem_r<uint64_t>(c->gpr[4] + 0x60ULL); }

template <typename T>
inline T* ptr_of(uint64_t va) noexcept {
    return reinterpret_cast<T*>(static_cast<uintptr_t>(va));
}

// ============================================================================
// Live Boot Telemetry & Trace Ring
// ============================================================================
struct TelemetryState {
    std::atomic<uint64_t> total_calls{0};
    std::atomic<uint64_t> k32_calls{0};
    std::atomic<uint64_t> u32_calls{0};
    std::atomic<uint64_t> gdi_calls{0};
    std::atomic<uint64_t> other_calls{0};
    std::atomic<uint64_t> windows_created{0};
    std::atomic<uint64_t> dibs_created{0};
    std::atomic<uint64_t> msgs_dispatched{0};
    std::atomic<uint64_t> threads_spawned{0};
    std::atomic<uint64_t> primary_hwnd{0};
    std::atomic<bool> primary_startup_maximize_pending{false};
    std::atomic<uint64_t> file_browser_hwnd{0};
    std::atomic<bool> file_browser_default_rect_applied{false};
    std::atomic<bool> trace_log{true};

    std::mutex mu;
    std::string last_api;
    std::string last_window_title;
    std::string last_msgbox;
    std::deque<std::string> recent;
};

TelemetryState& tel() {
    static TelemetryState s;
    return s;
}

void note_api(int bucket, const char* name) {
    auto& t = tel();
    const uint64_t n = t.total_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (bucket == 0) t.k32_calls.fetch_add(1, std::memory_order_relaxed);
    else if (bucket == 1) t.u32_calls.fetch_add(1, std::memory_order_relaxed);
    else if (bucket == 2) t.gdi_calls.fetch_add(1, std::memory_order_relaxed);
    else t.other_calls.fetch_add(1, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(t.mu);
        t.last_api = name;
        if (t.recent.empty() || t.recent.back() != name) {
            t.recent.push_back(name);
            if (t.recent.size() > 16) t.recent.pop_front();
        }
    }
    if (t.trace_log.load(std::memory_order_relaxed)) {
        const bool noisy = (std::strcmp(name, "kernel32!FlsGetValue") == 0 ||
                            std::strcmp(name, "kernel32!EnterCriticalSection") == 0 ||
                            std::strcmp(name, "kernel32!LeaveCriticalSection") == 0 ||
                            std::strcmp(name, "kernel32!GetLastError") == 0 ||
                            std::strcmp(name, "kernel32!SetLastError") == 0 ||
                            std::strcmp(name, "kernel32!HeapAlloc") == 0 ||
                            std::strcmp(name, "kernel32!HeapFree") == 0);
        if (!noisy && (n <= 20000 || (n % 2000) == 0)) {
            static std::atomic<uint32_t> s_logged{0};
            if (s_logged.fetch_add(1, std::memory_order_relaxed) < 5000u) {
                SAI2_LOGI("#%llu %s\n", static_cast<unsigned long long>(n), name);
            }
        }
    }
}

// ============================================================================
// UTF-16LE / Wildcard / Time / Low-39 Global Heap Helpers
// ============================================================================
size_t u16_len(const char16_t* s) noexcept {
    if (!s) return 0;
    size_t n = 0;
    while (s[n] != 0) ++n;
    return n;
}

uint32_t copy_u16_to_guest(char16_t* dst, uint32_t cap, const std::u16string& s) noexcept {
    if (!dst || cap == 0) return static_cast<uint32_t>(s.size());
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(s.size()), cap - 1u);
    if (n > 0) std::memcpy(dst, s.data(), n * sizeof(char16_t));
    dst[n] = 0;
    return n;
}

uint32_t copy_cstr_to_guest(char* dst, uint32_t cap, const std::string& s) noexcept {
    if (!dst || cap == 0) return static_cast<uint32_t>(s.size());
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(s.size()), cap - 1u);
    if (n > 0) std::memcpy(dst, s.data(), n);
    dst[n] = '\0';
    return n;
}

bool wildcard_match_ci(const char* pat, const char* str) noexcept {
    if (!pat || !str) return false;
    if (std::strcmp(pat, "*") == 0 || std::strcmp(pat, "*.*") == 0) return true;
    const char* p = pat;
    const char* s = str;
    const char* star = nullptr;
    const char* ss = str;
    while (*s) {
        if (*p == '?' || std::tolower(static_cast<unsigned char>(*p)) == std::tolower(static_cast<unsigned char>(*s))) {
            ++p;
            ++s;
        } else if (*p == '*') {
            star = p++;
            ss = s;
        } else if (star) {
            p = star + 1;
            s = ++ss;
        } else {
            return false;
        }
    }
    while (*p == '*') ++p;
    return *p == '\0';
}

// Low-39-bit GlobalAlloc/HeapSize tracking table
struct HeapAllocTracker {
    std::mutex mu;
    std::unordered_map<uint64_t, size_t> sizes;
    uint64_t next_heap_handle = 0x000000007E001000ULL;

    void record(uint64_t ptr, size_t sz) {
        if (!ptr) return;
        std::lock_guard<std::mutex> lk(mu);
        sizes[ptr] = sz;
    }
    size_t query(uint64_t ptr) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = sizes.find(ptr);
        return (it != sizes.end()) ? it->second : 0u;
    }
    void erase(uint64_t ptr) {
        if (!ptr) return;
        std::lock_guard<std::mutex> lk(mu);
        sizes.erase(ptr);
    }
};

HeapAllocTracker& heap_tracker() {
    static HeapAllocTracker t;
    return t;
}

constexpr uint64_t kDefaultProcessHeapHandle = 0x000000007E000000ULL;

// Win32 Sync Waitable Object table (Event / Mutex / Semaphore / Thread handles)
enum class SyncKind : uint8_t { Event, Mutex, Semaphore, Thread };

struct SyncObject {
    SyncKind kind = SyncKind::Event;
    std::mutex mu;
    std::condition_variable cv;
    bool manual_reset = false;
    bool signaled = false;
    int32_t count = 0;
    int32_t max_count = 1;
    uint32_t owner_tid = 0;
    int32_t recursion = 0;
    bool suspended = false;
    std::string name;
};

struct SyncHandleManager {
    std::mutex mu;
    uint64_t next_handle = 0x0000000050000100ULL;
    std::unordered_map<uint64_t, std::shared_ptr<SyncObject>> objs;
    std::unordered_map<std::string, uint64_t> by_name;

    uint64_t add(std::shared_ptr<SyncObject> o) {
        std::lock_guard<std::mutex> lk(mu);
        const uint64_t h = next_handle;
        next_handle += 4ULL;
        objs[h] = o;
        if (!o->name.empty()) by_name[o->name] = h;
        return h;
    }
    std::shared_ptr<SyncObject> find(uint64_t h) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = objs.find(h);
        return (it != objs.end()) ? it->second : nullptr;
    }
    bool close(uint64_t h) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = objs.find(h);
        if (it == objs.end()) return false;
        if (!it->second->name.empty()) by_name.erase(it->second->name);
        objs.erase(it);
        return true;
    }
};

SyncHandleManager& sync_mgr() {
    static SyncHandleManager m;
    return m;
}

bool try_acquire_sync_locked(SyncObject& o, uint32_t tid) {
    if (o.kind == SyncKind::Event || o.kind == SyncKind::Thread) {
        if (!o.signaled) return false;
        if (o.kind == SyncKind::Event && !o.manual_reset) o.signaled = false;
        return true;
    }
    if (o.kind == SyncKind::Mutex) {
        if (o.owner_tid == 0 || o.owner_tid == tid) {
            o.owner_tid = tid;
            o.recursion++;
            return true;
        }
        return false;
    }
    if (o.kind == SyncKind::Semaphore) {
        if (o.count > 0) {
            o.count--;
            return true;
        }
        return false;
    }
    return true;
}

uint32_t wait_sync_object(uint64_t handle, uint32_t timeout_ms) {
    auto o = sync_mgr().find(handle);
    if (!o) {
        return hle_WaitForSingleObject(handle, timeout_ms);
    }
    const uint32_t tid = current_guest_tid();
    std::unique_lock<std::mutex> lk(o->mu);
    if (try_acquire_sync_locked(*o, tid)) return 0u; // WAIT_OBJECT_0
    if (timeout_ms == 0) return 0x00000102u;         // WAIT_TIMEOUT
    if (timeout_ms == 0xFFFFFFFFu) {
        o->cv.wait(lk, [&]() { return try_acquire_sync_locked(*o, tid); });
        return 0u;
    }
    const bool ok = o->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                   [&]() { return try_acquire_sync_locked(*o, tid); });
    return ok ? 0u : 0x00000102u;
}

struct GuestThreadExitException {
    uint32_t exit_code = 0;
};

// Thread-local FLS state
thread_local ThreadFlsState t_fls_state{};

// Static low-39-bit buffers for GetCommandLineW/A and GetEnvironmentStringsW
struct ProcessStringsState {
    std::mutex mu;
    uint64_t cmdline_w_va = 0;
    uint64_t cmdline_a_va = 0;
    uint64_t env_w_va = 0;
    uint64_t unhandled_filter_va = 0;

    void ensure_initialized() {
        std::lock_guard<std::mutex> lk(mu);
        if (cmdline_w_va == 0) {
            const std::u16string cw = u"\"C:\\Program Files\\PaintTool SAI Ver.2\\sai2.exe\"";
            auto* pw = static_cast<char16_t*>(recomp::mem::hle_calloc(cw.size() + 2, sizeof(char16_t)));
            if (pw) {
                std::memcpy(pw, cw.data(), cw.size() * sizeof(char16_t));
                cmdline_w_va = reinterpret_cast<uintptr_t>(pw);
            }
        }
        if (cmdline_a_va == 0) {
            const std::string ca = "\"C:\\Program Files\\PaintTool SAI Ver.2\\sai2.exe\"";
            auto* pa = static_cast<char*>(recomp::mem::hle_calloc(ca.size() + 2, 1));
            if (pa) {
                std::memcpy(pa, ca.data(), ca.size());
                cmdline_a_va = reinterpret_cast<uintptr_t>(pa);
            }
        }
        if (env_w_va == 0) {
            const std::vector<std::u16string> vars = {
                u"USERPROFILE=C:\\Users\\sai2",
                u"APPDATA=C:\\Users\\sai2\\AppData\\Roaming",
                u"LOCALAPPDATA=C:\\Users\\sai2\\AppData\\Local",
                u"TEMP=C:\\Temp",
                u"TMP=C:\\Temp",
                u"WINDIR=C:\\Windows",
                u"SYSTEMROOT=C:\\Windows",
                u"HOMEDRIVE=C:",
                u"HOMEPATH=\\Users\\sai2",
                u"OS=Windows_NT",
                u"NUMBER_OF_PROCESSORS=8",
            };
            size_t total = 2;
            for (const auto& v : vars) total += v.size() + 1;
            auto* pe = static_cast<char16_t*>(recomp::mem::hle_calloc(total, sizeof(char16_t)));
            if (pe) {
                size_t pos = 0;
                for (const auto& v : vars) {
                    std::memcpy(pe + pos, v.data(), v.size() * sizeof(char16_t));
                    pos += v.size();
                    pe[pos++] = 0;
                }
                pe[pos++] = 0;
                env_w_va = reinterpret_cast<uintptr_t>(pe);
            }
        }
    }
};

ProcessStringsState& proc_strings() {
    static ProcessStringsState s;
    return s;
}

// ============================================================================
// FindFirstFileExW / FindNextFileW / FindClose State (Exact 592B WIN32_FIND_DATAW)
// ============================================================================
struct Win32FindDataW {
    uint32_t dwFileAttributes;
    uint32_t ftCreationTimeLow, ftCreationTimeHigh;
    uint32_t ftLastAccessTimeLow, ftLastAccessTimeHigh;
    uint32_t ftLastWriteTimeLow, ftLastWriteTimeHigh;
    uint32_t nFileSizeHigh;
    uint32_t nFileSizeLow;
    uint32_t dwReserved0;
    uint32_t dwReserved1;
    char16_t cFileName[260];
    char16_t cAlternateFileName[14];
};
static_assert(sizeof(Win32FindDataW) == 592);

struct FindSearchState {
    std::string host_dir;
    std::vector<std::string> names;
    size_t cursor = 0;
};

struct FindManager {
    std::mutex mu;
    uint64_t next_handle = 0x0000000054000100ULL;
    std::unordered_map<uint64_t, FindSearchState> searches;

    void fill_find_data(const std::string& host_dir, const std::string& name, Win32FindDataW* out) {
        std::memset(out, 0, sizeof(*out));
        out->dwFileAttributes = 0x80u; // FILE_ATTRIBUTE_NORMAL
#if defined(__linux__) || defined(__ANDROID__)
        const std::string full = host_dir + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) out->dwFileAttributes = 0x10u; // FILE_ATTRIBUTE_DIRECTORY
            const uint64_t sz = static_cast<uint64_t>(st.st_size);
            out->nFileSizeLow = static_cast<uint32_t>(sz & 0xFFFFFFFFULL);
            out->nFileSizeHigh = static_cast<uint32_t>(sz >> 32);
            const uint64_t ft = (static_cast<uint64_t>(st.st_mtime) + 11644473600ULL) * 10000000ULL;
            out->ftLastWriteTimeLow = static_cast<uint32_t>(ft & 0xFFFFFFFFULL);
            out->ftLastWriteTimeHigh = static_cast<uint32_t>(ft >> 32);
            out->ftCreationTimeLow = out->ftLastWriteTimeLow;
            out->ftCreationTimeHigh = out->ftLastWriteTimeHigh;
            out->ftLastAccessTimeLow = out->ftLastWriteTimeLow;
            out->ftLastAccessTimeHigh = out->ftLastWriteTimeHigh;
        }
#endif
        const std::u16string u16 = recomp::io::utf8_to_utf16(name);
        copy_u16_to_guest(out->cFileName, 260, u16);
    }
};

FindManager& find_mgr() {
    static FindManager m;
    return m;
}

// ============================================================================
// Lightweight User32 Auxiliary State (Props, Menus, Regions, Clipboard, Caret)
// ============================================================================
// Win64 ABI image of MENUITEMINFOW, MENUINFO and the clean-room menu model.
// SAI builds its top-level menus with CreateMenu/InsertMenuItemW and queries
// them back with GetMenuItemInfoW/GetMenuInfo to draw its own functional top
// bar. Keep the model in the HLE process rather than in a host UI toolkit.
struct MenuItemInfoW64 {
    uint32_t cbSize;
    uint32_t fMask;
    uint32_t fType;
    uint32_t fState;
    uint32_t wID;
    uint64_t hSubMenu;
    uint64_t hbmpChecked;
    uint64_t hbmpUnchecked;
    uint64_t dwItemData;
    uint64_t dwTypeData;
    uint32_t cch;
    uint64_t hbmpItem;
};

struct MenuInfoW64 {
    uint32_t cbSize;
    uint32_t fMask;
    uint32_t dwStyle;
    uint32_t cyMax;
    uint64_t hbrBack;
    uint32_t dwContextHelpID;
    uint64_t dwMenuData;
};

struct MenuItemState {
    uint32_t fType = 0; // MFT_STRING=0, MFT_SEPARATOR=0x800, ...
    uint32_t fState = 0; // MFS_DISABLED/GRAYED=0x3, MFS_CHECKED=0x8, ...
    uint32_t wID = 0;
    std::u16string text;
    uint64_t hSubMenu = 0;
    uint64_t hbmpChecked = 0;
    uint64_t hbmpUnchecked = 0;
    uint64_t dwItemData = 0;
    uint64_t hbmpItem = 0;
    bool host_injected = false;
};

struct MenuState {
    bool popup = false;
    bool host_owned = false;
    uint32_t style = 0;
    uint32_t cyMax = 0;
    uint64_t hbrBack = 0;
    uint32_t context_help_id = 0;
    uint64_t menu_data = 0;
    uint64_t host_menu_synced_generation = 0;
    std::vector<MenuItemState> items;
};

struct HostMenuConfigState {
    std::mutex mu;
    bool enabled = false;
    std::vector<recomp::host::HostMenuEntry> entries;
    std::atomic<uint64_t> generation{1};
    std::atomic<recomp::host::HostMenuActionCallback> callback{nullptr};
};

HostMenuConfigState& host_menu_state() {
    static HostMenuConfigState s;
    return s;
}

std::atomic<bool> g_desktop_metrics_resize_pending{false};

std::u16string sanitize_host_menu_label(const std::string& utf8) {
    const std::u16string raw = recomp::io::utf8_to_utf16(utf8);
    std::u16string out;
    out.reserve(raw.size() + 4u);
    for (char16_t ch : raw) {
        if (ch == u'&') out.push_back(u'&');
        out.push_back(ch);
    }
    return out;
}

void sync_sai2_other_host_menu(uint64_t hmenu, bool force_resync);
bool try_dispatch_host_menu_command(uint32_t msg, uint64_t wparam, int64_t lparam);
void apply_pending_primary_desktop_resize();

struct User32AuxState {
    std::mutex mu;
    uint64_t next_menu = 0x0000000030000100ULL;
    uint64_t next_rgn = 0x0000000031000100ULL;
    uint64_t next_clip_fmt = 0xC100ULL;
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>> hwnd_props;
    std::unordered_map<uint64_t, MenuState> menus;
    std::unordered_map<uint64_t, recomp::gui::GdiRegionRects> regions;
    std::unordered_map<uint32_t, uint64_t> clipboard;
    std::unordered_map<std::string, uint32_t> clip_formats;
    int32_t cursor_x = 640;
    int32_t cursor_y = 400;
};

User32AuxState& u32_aux() {
    static User32AuxState s;
    return s;
}

// ============================================================================
// Toolhelp32 Snapshot State
// ============================================================================
struct ToolhelpState {
    std::mutex mu;
    uint64_t next_h = 0x0000000058000100ULL;
    struct Snap {
        std::vector<std::pair<std::string, uint64_t>> mods;
        size_t idx = 0;
    };
    std::unordered_map<uint64_t, Snap> snaps;
};

ToolhelpState& th32_mgr() {
    static ToolhelpState s;
    return s;
}

// ============================================================================
// KERNEL32.dll Thunks (157/157 real sai2.exe imports)
// ============================================================================
void k32_GetProcessHeap(CPUContext* c) {
    note_api(0, "kernel32!GetProcessHeap");
    c->gpr[0] = kDefaultProcessHeapHandle;
}
void k32_HeapCreate(CPUContext* c) {
    note_api(0, "kernel32!HeapCreate");
    std::lock_guard<std::mutex> lk(heap_tracker().mu);
    const uint64_t h = heap_tracker().next_heap_handle;
    heap_tracker().next_heap_handle += 0x1000ULL;
    c->gpr[0] = h;
}
void k32_HeapSetInformation(CPUContext* c) {
    note_api(0, "kernel32!HeapSetInformation");
    c->gpr[0] = 1ULL;
}
void k32_HeapAlloc(CPUContext* c) {
    note_api(0, "kernel32!HeapAlloc");
    const uint32_t flags = static_cast<uint32_t>(a2(c));
    const size_t sz = std::max<size_t>(1u, static_cast<size_t>(a3(c)));
    void* p = (flags & 0x08u) ? recomp::mem::hle_calloc(1, sz) : recomp::mem::hle_malloc(sz);
    const uint64_t va = reinterpret_cast<uintptr_t>(p);
    heap_tracker().record(va, sz);
    c->gpr[0] = va;
}
void k32_HeapReAlloc(CPUContext* c) {
    note_api(0, "kernel32!HeapReAlloc");
    const uint32_t flags = static_cast<uint32_t>(a2(c));
    const uint64_t old_va = a3(c);
    const size_t new_sz = std::max<size_t>(1u, static_cast<size_t>(a4(c)));
    const size_t old_sz = heap_tracker().query(old_va);
    void* np = recomp::mem::hle_realloc(ptr_of<void>(old_va), new_sz);
    const uint64_t new_va = reinterpret_cast<uintptr_t>(np);
    if (np && (flags & 0x08u) && new_sz > old_sz) {
        std::memset(static_cast<uint8_t*>(np) + old_sz, 0, new_sz - old_sz);
    }
    if (old_va != new_va) heap_tracker().erase(old_va);
    heap_tracker().record(new_va, new_sz);
    c->gpr[0] = new_va;
}
void k32_HeapFree(CPUContext* c) {
    note_api(0, "kernel32!HeapFree");
    const uint64_t va = a3(c);
    heap_tracker().erase(va);
    recomp::mem::hle_free(ptr_of<void>(va));
    c->gpr[0] = 1ULL;
}
void k32_HeapSize(CPUContext* c) {
    note_api(0, "kernel32!HeapSize");
    c->gpr[0] = heap_tracker().query(a3(c));
}
void k32_GlobalAlloc(CPUContext* c) {
    note_api(0, "kernel32!GlobalAlloc");
    const uint32_t flags = static_cast<uint32_t>(a1(c));
    const size_t sz = std::max<size_t>(1u, static_cast<size_t>(a2(c)));
    void* p = (flags & 0x40u /*GMEM_ZEROINIT*/) ? recomp::mem::hle_calloc(1, sz) : recomp::mem::hle_malloc(sz);
    const uint64_t va = reinterpret_cast<uintptr_t>(p);
    heap_tracker().record(va, sz);
    c->gpr[0] = va;
}
void k32_GlobalFree(CPUContext* c) {
    note_api(0, "kernel32!GlobalFree");
    heap_tracker().erase(a1(c));
    recomp::mem::hle_free(ptr_of<void>(a1(c)));
    c->gpr[0] = 0ULL; // NULL indicates success!
}
void k32_GlobalLock(CPUContext* c) {
    note_api(0, "kernel32!GlobalLock");
    c->gpr[0] = a1(c);
}
void k32_GlobalUnlock(CPUContext* c) {
    note_api(0, "kernel32!GlobalUnlock");
    c->gpr[0] = 1ULL;
}
void k32_GlobalSize(CPUContext* c) {
    note_api(0, "kernel32!GlobalSize");
    c->gpr[0] = heap_tracker().query(a1(c));
}
void k32_LocalAlloc(CPUContext* c) {
    note_api(0, "kernel32!LocalAlloc");
    const uint32_t flags = static_cast<uint32_t>(a1(c));
    const size_t sz = std::max<size_t>(1u, static_cast<size_t>(a2(c)));
    void* p = (flags & 0x40u) ? recomp::mem::hle_calloc(1, sz) : recomp::mem::hle_malloc(sz);
    const uint64_t va = reinterpret_cast<uintptr_t>(p);
    heap_tracker().record(va, sz);
    c->gpr[0] = va;
}
void k32_LocalFree(CPUContext* c) {
    note_api(0, "kernel32!LocalFree");
    heap_tracker().erase(a1(c));
    recomp::mem::hle_free(ptr_of<void>(a1(c)));
    c->gpr[0] = 0ULL;
}
void k32_VirtualProtect(CPUContext* c) {
    note_api(0, "kernel32!VirtualProtect");
    uint32_t old_prot = 0;
    const bool ok = recomp::mem::GuestVmaManager::instance().virtual_protect(
        a1(c), static_cast<size_t>(a2(c)), static_cast<uint32_t>(a3(c)), &old_prot);
    if (a4(c)) *ptr_of<uint32_t>(a4(c)) = old_prot;
    c->gpr[0] = ok ? 1ULL : 0ULL;
}
void k32_VirtualQuery(CPUContext* c) {
    note_api(0, "kernel32!VirtualQuery");
    c->gpr[0] = recomp::mem::GuestVmaManager::instance().virtual_query(
        a1(c), ptr_of<recomp::mem::MemoryBasicInformation64>(a2(c)));
}
void k32_GlobalMemoryStatusEx(CPUContext* c) {
    note_api(0, "kernel32!GlobalMemoryStatusEx");
    struct MemStatusEx64 {
        uint32_t dwLength;
        uint32_t dwMemoryLoad;
        uint64_t ullTotalPhys;
        uint64_t ullAvailPhys;
        uint64_t ullTotalPageFile;
        uint64_t ullAvailPageFile;
        uint64_t ullTotalVirtual;
        uint64_t ullAvailVirtual;
        uint64_t ullAvailExtendedVirtual;
    };
    auto* ms = ptr_of<MemStatusEx64>(a1(c));
    if (!ms) { c->gpr[0] = 0; return; }
    ms->dwLength = sizeof(MemStatusEx64);
    ms->dwMemoryLoad = 35u;
    ms->ullTotalPhys = 12ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullAvailPhys = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullTotalPageFile = 16ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullAvailPageFile = 12ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullTotalVirtual = 512ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullAvailVirtual = 480ULL * 1024ULL * 1024ULL * 1024ULL;
    ms->ullAvailExtendedVirtual = 0;
    c->gpr[0] = 1ULL;
}

// Process / CommandLine / Startup / Env / Module
void k32_GetCommandLineW(CPUContext* c) {
    note_api(0, "kernel32!GetCommandLineW");
    proc_strings().ensure_initialized();
    c->gpr[0] = proc_strings().cmdline_w_va;
}
void k32_GetCommandLineA(CPUContext* c) {
    note_api(0, "kernel32!GetCommandLineA");
    proc_strings().ensure_initialized();
    c->gpr[0] = proc_strings().cmdline_a_va;
}
void k32_GetStartupInfoW(CPUContext* c) {
    note_api(0, "kernel32!GetStartupInfoW");
    auto* p = ptr_of<uint8_t>(a1(c));
    if (p) {
        std::memset(p, 0, 104u);
        uint32_t cb = 104u;
        uint16_t show = static_cast<uint16_t>(recomp::win32::kSwShowNormal);
        std::memcpy(p + 0, &cb, 4);
        std::memcpy(p + 64, &show, 2);
    }
    c->gpr[0] = 0ULL;
}
void k32_GetModuleFileNameW(CPUContext* c) {
    note_api(0, "kernel32!GetModuleFileNameW");
    const std::string path = recomp::ldr::ModuleManager::instance().get_module_file_name(a1(c));
    const std::u16string u16 = recomp::io::utf8_to_utf16(path.empty() ? "C:\\Program Files\\PaintTool SAI Ver.2\\sai2.exe" : path);
    c->gpr[0] = copy_u16_to_guest(ptr_of<char16_t>(a2(c)), static_cast<uint32_t>(a3(c)), u16);
}
void k32_GetModuleFileNameA(CPUContext* c) {
    note_api(0, "kernel32!GetModuleFileNameA");
    const std::string path = recomp::ldr::ModuleManager::instance().get_module_file_name(a1(c));
    c->gpr[0] = copy_cstr_to_guest(ptr_of<char>(a2(c)), static_cast<uint32_t>(a3(c)),
                                   path.empty() ? "C:\\Program Files\\PaintTool SAI Ver.2\\sai2.exe" : path);
}
void k32_GetEnvironmentStringsW(CPUContext* c) {
    note_api(0, "kernel32!GetEnvironmentStringsW");
    proc_strings().ensure_initialized();
    c->gpr[0] = proc_strings().env_w_va;
}
void k32_FreeEnvironmentStringsW(CPUContext* c) {
    note_api(0, "kernel32!FreeEnvironmentStringsW");
    c->gpr[0] = 1ULL;
}
void k32_GetEnvironmentVariableW(CPUContext* c) {
    note_api(0, "kernel32!GetEnvironmentVariableW");
    const std::string name = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c)));
    std::string up = name;
    for (char& ch : up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    std::string val;
    if (up == "USERPROFILE") val = "C:\\Users\\sai2";
    else if (up == "APPDATA") val = "C:\\Users\\sai2\\AppData\\Roaming";
    else if (up == "LOCALAPPDATA") val = "C:\\Users\\sai2\\AppData\\Local";
    else if (up == "TEMP" || up == "TMP") val = "C:\\Temp";
    else if (up == "WINDIR" || up == "SYSTEMROOT") val = "C:\\Windows";
    else if (up == "HOMEDRIVE") val = "C:";
    else if (up == "HOMEPATH") val = "\\Users\\sai2";
    else {
        hle_SetLastError(203u /*ERROR_ENVVAR_NOT_FOUND*/);
        c->gpr[0] = 0ULL;
        return;
    }
    const std::u16string u16 = recomp::io::utf8_to_utf16(val);
    const uint32_t cap = static_cast<uint32_t>(a3(c));
    if (!a2(c) || cap <= u16.size()) {
        c->gpr[0] = u16.size() + 1u;
        return;
    }
    c->gpr[0] = copy_u16_to_guest(ptr_of<char16_t>(a2(c)), cap, u16);
}
void k32_GetCurrentProcess(CPUContext* c) { note_api(0, "kernel32!GetCurrentProcess"); c->gpr[0] = ~0ULL; }
void k32_GetCurrentProcessId(CPUContext* c) {
    note_api(0, "kernel32!GetCurrentProcessId");
#if defined(__linux__) || defined(__ANDROID__)
    c->gpr[0] = static_cast<uint64_t>(getpid());
#else
    c->gpr[0] = 1234ULL;
#endif
}
void k32_GetCurrentThread(CPUContext* c) { note_api(0, "kernel32!GetCurrentThread"); c->gpr[0] = ~1ULL; }
void k32_GetCurrentThreadId(CPUContext* c) {
    note_api(0, "kernel32!GetCurrentThreadId");
    c->gpr[0] = current_guest_tid();
}
void k32_SetPriorityClass(CPUContext* c) { note_api(0, "kernel32!SetPriorityClass"); c->gpr[0] = 1ULL; }
void k32_SetThreadPriority(CPUContext* c) { note_api(0, "kernel32!SetThreadPriority"); c->gpr[0] = 1ULL; }
void k32_SetThreadAffinityMask(CPUContext* c) { note_api(0, "kernel32!SetThreadAffinityMask"); c->gpr[0] = a2(c) ? a2(c) : 0xFFULL; }
void k32_GetProcessAffinityMask(CPUContext* c) {
    note_api(0, "kernel32!GetProcessAffinityMask");
    c->gpr[0] = hle_GetProcessAffinityMask(ptr_of<uint64_t>(a2(c)), ptr_of<uint64_t>(a3(c))) ? 1ULL : 0ULL;
}
void k32_SetThreadIdealProcessor(CPUContext* c) { note_api(0, "kernel32!SetThreadIdealProcessor"); c->gpr[0] = 0ULL; }
void k32_SetThreadStackGuarantee(CPUContext* c) { note_api(0, "kernel32!SetThreadStackGuarantee"); c->gpr[0] = 1ULL; }
void k32_SwitchToThread(CPUContext* c) {
    note_api(0, "kernel32!SwitchToThread");
#if defined(__linux__) || defined(__ANDROID__)
    sched_yield();
#endif
    c->gpr[0] = 1ULL;
}
void k32_Sleep(CPUContext* c) {
    note_api(0, "kernel32!Sleep");
    const uint32_t ms = static_cast<uint32_t>(a1(c));
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ms, 500u)));
    else std::this_thread::yield();
    c->gpr[0] = 0ULL;
}
void k32_ExitProcess(CPUContext* c) {
    note_api(0, "kernel32!ExitProcess");
    const uint32_t code = static_cast<uint32_t>(a1(c));
    SAI2_LOGW("ExitProcess(code=%u)\n", code);
    {
        auto& s = trace_sink();
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.fp) std::fflush(s.fp);
    }
    throw recomp::ldr::GuestExitException{code};
}
void k32_TerminateProcess(CPUContext* c) {
    note_api(0, "kernel32!TerminateProcess");
    throw recomp::ldr::GuestExitException{static_cast<uint32_t>(a2(c))};
}
void k32_ExitThread(CPUContext* c) {
    note_api(0, "kernel32!ExitThread");
    throw GuestThreadExitException{static_cast<uint32_t>(a1(c))};
}
void k32_CreateThread(CPUContext* c) {
    note_api(0, "kernel32!CreateThread");
    const uint64_t start_rip = a3(c);
    const uint64_t param = a4(c);
    const uint32_t flags = static_cast<uint32_t>(a5(c));
    auto* out_tid = ptr_of<uint32_t>(a6(c));

    auto obj = std::make_shared<SyncObject>();
    obj->kind = SyncKind::Thread;
    obj->manual_reset = true;
    obj->signaled = false;
    obj->suspended = (flags & 0x04u /*CREATE_SUSPENDED*/) != 0;
    const uint64_t hthread = sync_mgr().add(obj);

    static std::atomic<uint32_t> g_child_tid_hint{2000u};
    const uint32_t child_tid = g_child_tid_hint.fetch_add(4u);
    if (out_tid) *out_tid = child_tid;
    tel().threads_spawned.fetch_add(1, std::memory_order_relaxed);

    const uint64_t exe_base = recomp::ldr::ModuleManager::instance().get_module_handle_a(nullptr);
    std::thread([obj, start_rip, param, exe_base]() {
        {
            std::unique_lock<std::mutex> lk(obj->mu);
            obj->cv.wait(lk, [&]() { return !obj->suspended; });
        }
        auto& vma = recomp::mem::GuestVmaManager::instance();
        constexpr size_t kStackSz = 2u * 1024u * 1024u;
        const uint64_t stack_base = vma.virtual_alloc(0, kStackSz, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                                      recomp::mem::kPageReadWrite);
        const uint64_t teb_va = vma.virtual_alloc(0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                                  recomp::mem::kPageReadWrite);
        uint64_t tls_va = 0;
        if (stack_base && teb_va) {
            const uint64_t stack_top = stack_base + kStackSz;
            recomp::mem_w<uint64_t>(teb_va + 0x08ULL, stack_top);
            recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
            recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);
            if (exe_base) init_guest_thread_tls_from_pe(exe_base, teb_va, &tls_va);

            CPUContext ctx{};
            ctx.gpr[4] = stack_top - 0x48ULL;
            ctx.gs_base = teb_va;
            t_current_ctx = &ctx;
            try {
                (void)call_guest_from_host(start_rip, param, 0, 0, 0);
            } catch (const GuestThreadExitException&) {
            } catch (const recomp::ldr::GuestExitException&) {
            } catch (...) {
            }
            FlsManager::instance().run_thread_exit_callbacks(t_fls_state);
            t_current_ctx = nullptr;
        }
        if (tls_va) vma.virtual_free(tls_va, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
        if (stack_base) vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        {
            std::lock_guard<std::mutex> lk(obj->mu);
            obj->signaled = true;
        }
        obj->cv.notify_all();
    }).detach();

    c->gpr[0] = hthread;
}
void k32_ResumeThread(CPUContext* c) {
    note_api(0, "kernel32!ResumeThread");
    auto obj = sync_mgr().find(a1(c));
    if (obj && obj->kind == SyncKind::Thread) {
        std::lock_guard<std::mutex> lk(obj->mu);
        const uint32_t prev = obj->suspended ? 1u : 0u;
        obj->suspended = false;
        obj->cv.notify_all();
        c->gpr[0] = prev;
        return;
    }
    c->gpr[0] = 0ULL;
}

// Toolhelp32
void k32_CreateToolhelp32Snapshot(CPUContext* c) {
    note_api(0, "kernel32!CreateToolhelp32Snapshot");
    auto& mgr = th32_mgr();
    std::lock_guard<std::mutex> lk(mgr.mu);
    const uint64_t h = mgr.next_h;
    mgr.next_h += 4ULL;
    ToolhelpState::Snap snap{};
    const uint64_t exe_b = recomp::ldr::ModuleManager::instance().get_module_handle_a(nullptr);
    if (exe_b) snap.mods.push_back({"sai2.exe", exe_b});
    snap.mods.push_back({"kernel32.dll", recomp::ldr::ModuleManager::instance().get_module_handle_a("kernel32.dll")});
    snap.mods.push_back({"user32.dll", recomp::ldr::ModuleManager::instance().get_module_handle_a("user32.dll")});
    snap.mods.push_back({"gdi32.dll", recomp::ldr::ModuleManager::instance().get_module_handle_a("gdi32.dll")});
    mgr.snaps[h] = std::move(snap);
    c->gpr[0] = h;
}
void fill_module_entry32w(void* dst, const std::string& name, uint64_t base) {
    // Win64 MODULEENTRY32W: dwSize(0)=1080, th32ModuleID(4), th32ProcessID(8), GlblcntUsage(12), ProccntUsage(16),
    // modBaseAddr(24), modBaseSize(32), hModule(40), szModule[256](48), szExePath[260](560)
    auto* p = static_cast<uint8_t*>(dst);
    const uint32_t sz = 1080u;
    std::memset(p, 0, sz);
    std::memcpy(p + 0, &sz, 4);
    std::memcpy(p + 24, &base, 8);
    const uint32_t msz = 0x10000u;
    std::memcpy(p + 32, &msz, 4);
    std::memcpy(p + 40, &base, 8);
    const std::u16string u_mod = recomp::io::utf8_to_utf16(name);
    const std::u16string u_exe = recomp::io::utf8_to_utf16("C:\\Program Files\\PaintTool SAI Ver.2\\" + name);
    copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 48), 256, u_mod);
    copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 560), 260, u_exe);
}
void k32_Module32FirstW(CPUContext* c) {
    note_api(0, "kernel32!Module32FirstW");
    auto& mgr = th32_mgr();
    std::lock_guard<std::mutex> lk(mgr.mu);
    auto it = mgr.snaps.find(a1(c));
    if (it == mgr.snaps.end() || it->second.mods.empty() || !a2(c)) { c->gpr[0] = 0; return; }
    it->second.idx = 0;
    fill_module_entry32w(ptr_of<void>(a2(c)), it->second.mods[0].first, it->second.mods[0].second);
    it->second.idx = 1;
    c->gpr[0] = 1ULL;
}
void k32_Module32NextW(CPUContext* c) {
    note_api(0, "kernel32!Module32NextW");
    auto& mgr = th32_mgr();
    std::lock_guard<std::mutex> lk(mgr.mu);
    auto it = mgr.snaps.find(a1(c));
    if (it == mgr.snaps.end() || it->second.idx >= it->second.mods.size() || !a2(c)) { c->gpr[0] = 0; return; }
    const auto& m = it->second.mods[it->second.idx++];
    fill_module_entry32w(ptr_of<void>(a2(c)), m.first, m.second);
    c->gpr[0] = 1ULL;
}

// SEH / Unwind / Debug / Pointer Encoding
void k32_RtlLookupFunctionEntry(CPUContext* c) {
    note_api(0, "kernel32!RtlLookupFunctionEntry");
    c->gpr[0] = reinterpret_cast<uintptr_t>(recomp::eh::rtl_lookup_function_entry(
        a1(c), ptr_of<uint64_t>(a2(c)), ptr_of<void>(a3(c))));
}
void k32_RtlVirtualUnwind(CPUContext* c) {
    note_api(0, "kernel32!RtlVirtualUnwind");
    c->gpr[0] = recomp::eh::rtl_virtual_unwind(
        static_cast<uint32_t>(a1(c)), a2(c), a3(c),
        ptr_of<const recomp::eh::RuntimeFunction>(a4(c)),
        ptr_of<recomp::eh::Context64>(a5(c)),
        ptr_of<uint64_t>(a6(c)),
        ptr_of<uint64_t>(a7(c)),
        ptr_of<void>(a8(c)));
}
void k32_RtlUnwindEx(CPUContext* c) {
    note_api(0, "kernel32!RtlUnwindEx");
    recomp::eh::hle_RtlUnwindEx(
        a1(c), a2(c), ptr_of<recomp::eh::ExceptionRecord64>(a3(c)),
        a4(c), ptr_of<recomp::eh::Context64>(a5(c)), ptr_of<void>(a6(c)));
    c->gpr[0] = 0ULL;
}
void k32_RtlCaptureContext(CPUContext* c) {
    note_api(0, "kernel32!RtlCaptureContext");
    if (a1(c)) recomp::eh::cpu_to_context64(c, ptr_of<recomp::eh::Context64>(a1(c)));
    c->gpr[0] = 0ULL;
}
void k32_RtlPcToFileHeader(CPUContext* c) {
    note_api(0, "kernel32!RtlPcToFileHeader");
    const auto* mod = recomp::eh::find_module_by_pc(a1(c));
    const uint64_t base = mod ? static_cast<uint64_t>(mod->base) : 0ULL;
    if (a2(c)) *ptr_of<uint64_t>(a2(c)) = base;
    c->gpr[0] = base;
}
void k32_RaiseException(CPUContext* c) {
    note_api(0, "kernel32!RaiseException");
    recomp::eh::hle_RaiseException(
        static_cast<uint32_t>(a1(c)), static_cast<uint32_t>(a2(c)),
        static_cast<uint32_t>(a3(c)), ptr_of<const uint64_t>(a4(c)));
    c->gpr[0] = 0ULL;
}
void k32_SetUnhandledExceptionFilter(CPUContext* c) {
    note_api(0, "kernel32!SetUnhandledExceptionFilter");
    const uint64_t prev = proc_strings().unhandled_filter_va;
    proc_strings().unhandled_filter_va = a1(c);
    c->gpr[0] = prev;
}
void k32_UnhandledExceptionFilter(CPUContext* c) {
    note_api(0, "kernel32!UnhandledExceptionFilter");
    c->gpr[0] = 0ULL; // EXCEPTION_CONTINUE_SEARCH
}
void k32_IsDebuggerPresent(CPUContext* c) { note_api(0, "kernel32!IsDebuggerPresent"); c->gpr[0] = 0ULL; }
void k32_DebugBreak(CPUContext* c) { note_api(0, "kernel32!DebugBreak"); SAI2_LOGW("DebugBreak invoked by guest\n"); c->gpr[0] = 0ULL; }
void k32_OutputDebugStringW(CPUContext* c) {
    note_api(0, "kernel32!OutputDebugStringW");
    const std::string s = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c)));
    SAI2_LOGI("OutputDebugStringW: %s\n", s.c_str());
    c->gpr[0] = 0ULL;
}
void k32_OutputDebugStringA(CPUContext* c) {
    note_api(0, "kernel32!OutputDebugStringA");
    const char* s = ptr_of<const char>(a1(c));
    if (s) SAI2_LOGI("OutputDebugStringA: %s\n", s);
    c->gpr[0] = 0ULL;
}
void k32_EncodePointer(CPUContext* c) { note_api(0, "kernel32!EncodePointer"); c->gpr[0] = hle_RtlEncodePointer(a1(c)); }
void k32_DecodePointer(CPUContext* c) { note_api(0, "kernel32!DecodePointer"); c->gpr[0] = hle_RtlDecodePointer(a1(c)); }

// CriticalSection / FLS / Waitable Sync Objects
void k32_InitializeCriticalSection(CPUContext* c) {
    note_api(0, "kernel32!InitializeCriticalSection");
    hle_initialize_critical_section(ptr_of<RtlCriticalSection64>(a1(c)), 0);
    c->gpr[0] = 0ULL;
}
void k32_InitializeCriticalSectionAndSpinCount(CPUContext* c) {
    note_api(0, "kernel32!InitializeCriticalSectionAndSpinCount");
    hle_initialize_critical_section(ptr_of<RtlCriticalSection64>(a1(c)), static_cast<uint32_t>(a2(c)));
    c->gpr[0] = 1ULL;
}
void k32_DeleteCriticalSection(CPUContext* c) {
    note_api(0, "kernel32!DeleteCriticalSection");
    hle_delete_critical_section(ptr_of<RtlCriticalSection64>(a1(c)));
    c->gpr[0] = 0ULL;
}
void k32_EnterCriticalSection(CPUContext* c) {
    note_api(0, "kernel32!EnterCriticalSection");
    hle_enter_critical_section(ptr_of<RtlCriticalSection64>(a1(c)));
    c->gpr[0] = 0ULL;
}
void k32_LeaveCriticalSection(CPUContext* c) {
    note_api(0, "kernel32!LeaveCriticalSection");
    hle_leave_critical_section(ptr_of<RtlCriticalSection64>(a1(c)));
    c->gpr[0] = 0ULL;
}
void k32_FlsAlloc(CPUContext* c) {
    note_api(0, "kernel32!FlsAlloc");
    c->gpr[0] = FlsManager::instance().alloc(a1(c));
}
void k32_FlsFree(CPUContext* c) {
    note_api(0, "kernel32!FlsFree");
    c->gpr[0] = FlsManager::instance().free(static_cast<uint32_t>(a1(c))) ? 1ULL : 0ULL;
}
void k32_FlsGetValue(CPUContext* c) {
    note_api(0, "kernel32!FlsGetValue");
    const uint32_t idx = static_cast<uint32_t>(a1(c));
    c->gpr[0] = (idx < kMaxFlsSlots) ? t_fls_state.values[idx] : 0ULL;
}
void k32_FlsSetValue(CPUContext* c) {
    note_api(0, "kernel32!FlsSetValue");
    const uint32_t idx = static_cast<uint32_t>(a1(c));
    if (idx < kMaxFlsSlots) {
        t_fls_state.values[idx] = a2(c);
        c->gpr[0] = 1ULL;
    } else {
        c->gpr[0] = 0ULL;
    }
}
void k32_CreateEventW(CPUContext* c) {
    note_api(0, "kernel32!CreateEventW");
    auto o = std::make_shared<SyncObject>();
    o->kind = SyncKind::Event;
    o->manual_reset = (a2(c) != 0);
    o->signaled = (a3(c) != 0);
    if (a4(c)) o->name = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a4(c)));
    hle_SetLastError(0u);
    c->gpr[0] = sync_mgr().add(std::move(o));
}
void k32_SetEvent(CPUContext* c) {
    note_api(0, "kernel32!SetEvent");
    auto o = sync_mgr().find(a1(c));
    if (!o) { c->gpr[0] = 0; return; }
    {
        std::lock_guard<std::mutex> lk(o->mu);
        o->signaled = true;
    }
    o->cv.notify_all();
    c->gpr[0] = 1ULL;
}
void k32_ResetEvent(CPUContext* c) {
    note_api(0, "kernel32!ResetEvent");
    auto o = sync_mgr().find(a1(c));
    if (!o) { c->gpr[0] = 0; return; }
    std::lock_guard<std::mutex> lk(o->mu);
    o->signaled = false;
    c->gpr[0] = 1ULL;
}
void k32_CreateMutexW(CPUContext* c) {
    note_api(0, "kernel32!CreateMutexW");
    auto o = std::make_shared<SyncObject>();
    o->kind = SyncKind::Mutex;
    if (a2(c) != 0) {
        o->owner_tid = current_guest_tid();
        o->recursion = 1;
    }
    if (a3(c)) o->name = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a3(c)));
    hle_SetLastError(0u);
    c->gpr[0] = sync_mgr().add(std::move(o));
}
void k32_ReleaseMutex(CPUContext* c) {
    note_api(0, "kernel32!ReleaseMutex");
    auto o = sync_mgr().find(a1(c));
    if (!o) { c->gpr[0] = 0; return; }
    {
        std::lock_guard<std::mutex> lk(o->mu);
        if (o->recursion > 0 && --o->recursion == 0) o->owner_tid = 0;
    }
    o->cv.notify_one();
    c->gpr[0] = 1ULL;
}
void k32_CreateSemaphoreW(CPUContext* c) {
    note_api(0, "kernel32!CreateSemaphoreW");
    auto o = std::make_shared<SyncObject>();
    o->kind = SyncKind::Semaphore;
    o->count = static_cast<int32_t>(a2(c));
    o->max_count = static_cast<int32_t>(a3(c));
    if (a4(c)) o->name = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a4(c)));
    hle_SetLastError(0u);
    c->gpr[0] = sync_mgr().add(std::move(o));
}
void k32_ReleaseSemaphore(CPUContext* c) {
    note_api(0, "kernel32!ReleaseSemaphore");
    auto o = sync_mgr().find(a1(c));
    if (!o) { c->gpr[0] = 0; return; }
    const int32_t rel = static_cast<int32_t>(a2(c));
    int32_t prev = 0;
    {
        std::lock_guard<std::mutex> lk(o->mu);
        prev = o->count;
        o->count = std::min(o->max_count, o->count + rel);
    }
    if (a3(c)) *ptr_of<int32_t>(a3(c)) = prev;
    o->cv.notify_all();
    c->gpr[0] = 1ULL;
}
void k32_CreateWaitableTimerW(CPUContext* c) {
    note_api(0, "kernel32!CreateWaitableTimerW");
    c->gpr[0] = hle_CreateWaitableTimerW(a2(c) != 0, ptr_of<const char16_t>(a3(c)));
}
void k32_SetWaitableTimer(CPUContext* c) {
    note_api(0, "kernel32!SetWaitableTimer");
    const int64_t due = a2(c) ? *ptr_of<const int64_t>(a2(c)) : 0;
    c->gpr[0] = hle_SetWaitableTimer(a1(c), due, static_cast<int32_t>(a3(c))) ? 1ULL : 0ULL;
}
void k32_WaitForSingleObject(CPUContext* c) {
    note_api(0, "kernel32!WaitForSingleObject");
    c->gpr[0] = wait_sync_object(a1(c), static_cast<uint32_t>(a2(c)));
}
void k32_WaitForMultipleObjects(CPUContext* c) {
    note_api(0, "kernel32!WaitForMultipleObjects");
    const uint32_t count = static_cast<uint32_t>(a1(c));
    const auto* handles = ptr_of<const uint64_t>(a2(c));
    const bool wait_all = (a3(c) != 0);
    const uint32_t timeout_ms = static_cast<uint32_t>(a4(c));
    if (!handles || count == 0) { c->gpr[0] = 0xFFFFFFFFULL; return; }
    if (wait_all) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t r = wait_sync_object(handles[i], timeout_ms);
            if (r != 0u) { c->gpr[0] = r; return; }
        }
        c->gpr[0] = 0ULL;
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms == 0xFFFFFFFFu ? 60000u : timeout_ms);
    for (;;) {
        for (uint32_t i = 0; i < count; ++i) {
            if (wait_sync_object(handles[i], 0u) == 0u) {
                c->gpr[0] = i;
                return;
            }
        }
        if (timeout_ms == 0u || std::chrono::steady_clock::now() >= deadline) {
            c->gpr[0] = 0x00000102ULL; // WAIT_TIMEOUT
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Time & System Info
void k32_GetTickCount(CPUContext* c) {
    note_api(0, "kernel32!GetTickCount");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    c->gpr[0] = static_cast<uint32_t>(ms);
}
void k32_GetSystemTimeAsFileTime(CPUContext* c) {
    note_api(0, "kernel32!GetSystemTimeAsFileTime");
    const auto now = std::chrono::system_clock::now();
    const uint64_t ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    const uint64_t ft = (ns / 100ULL) + 116444736000000000ULL;
    if (a1(c)) {
        auto* p = ptr_of<uint32_t>(a1(c));
        p[0] = static_cast<uint32_t>(ft & 0xFFFFFFFFULL);
        p[1] = static_cast<uint32_t>(ft >> 32);
    }
    c->gpr[0] = 0ULL;
}
void k32_FileTimeToLocalFileTime(CPUContext* c) {
    note_api(0, "kernel32!FileTimeToLocalFileTime");
    if (a1(c) && a2(c)) std::memcpy(ptr_of<void>(a2(c)), ptr_of<const void>(a1(c)), 8);
    c->gpr[0] = 1ULL;
}
void k32_FileTimeToSystemTime(CPUContext* c) {
    note_api(0, "kernel32!FileTimeToSystemTime");
    if (!a1(c) || !a2(c)) { c->gpr[0] = 0; return; }
    uint64_t ft = 0;
    std::memcpy(&ft, ptr_of<const void>(a1(c)), 8);
    const time_t sec = (ft >= 116444736000000000ULL) ? static_cast<time_t>((ft - 116444736000000000ULL) / 10000000ULL) : 0;
    struct tm t{};
#if defined(__linux__) || defined(__ANDROID__)
    gmtime_r(&sec, &t);
#else
    t = *std::gmtime(&sec);
#endif
    uint16_t st[8] = {
        static_cast<uint16_t>(t.tm_year + 1900), static_cast<uint16_t>(t.tm_mon + 1),
        static_cast<uint16_t>(t.tm_wday),        static_cast<uint16_t>(t.tm_mday),
        static_cast<uint16_t>(t.tm_hour),        static_cast<uint16_t>(t.tm_min),
        static_cast<uint16_t>(t.tm_sec),         static_cast<uint16_t>((ft / 10000ULL) % 1000ULL),
    };
    std::memcpy(ptr_of<void>(a2(c)), st, sizeof(st));
    c->gpr[0] = 1ULL;
}
void k32_SystemTimeToFileTime(CPUContext* c) {
    note_api(0, "kernel32!SystemTimeToFileTime");
    if (!a1(c) || !a2(c)) { c->gpr[0] = 0; return; }
    uint16_t st[8]{};
    std::memcpy(st, ptr_of<const void>(a1(c)), sizeof(st));
    struct tm t{};
    t.tm_year = static_cast<int>(st[0]) - 1900;
    t.tm_mon = static_cast<int>(st[1]) - 1;
    t.tm_mday = static_cast<int>(st[3]);
    t.tm_hour = static_cast<int>(st[4]);
    t.tm_min = static_cast<int>(st[5]);
    t.tm_sec = static_cast<int>(st[6]);
    const time_t sec = std::mktime(&t);
    const uint64_t ft = (static_cast<uint64_t>(sec > 0 ? sec : 0) + 11644473600ULL) * 10000000ULL +
                        static_cast<uint64_t>(st[7]) * 10000ULL;
    std::memcpy(ptr_of<void>(a2(c)), &ft, 8);
    c->gpr[0] = 1ULL;
}
void k32_GetLocalTime(CPUContext* c) {
    note_api(0, "kernel32!GetLocalTime");
    if (!a1(c)) return;
    const time_t now = std::time(nullptr);
    struct tm t{};
#if defined(__linux__) || defined(__ANDROID__)
    localtime_r(&now, &t);
#else
    t = *std::localtime(&now);
#endif
    uint16_t st[8] = {
        static_cast<uint16_t>(t.tm_year + 1900), static_cast<uint16_t>(t.tm_mon + 1),
        static_cast<uint16_t>(t.tm_wday),        static_cast<uint16_t>(t.tm_mday),
        static_cast<uint16_t>(t.tm_hour),        static_cast<uint16_t>(t.tm_min),
        static_cast<uint16_t>(t.tm_sec),         0u,
    };
    std::memcpy(ptr_of<void>(a1(c)), st, sizeof(st));
    c->gpr[0] = 0ULL;
}
void k32_CompareFileTime(CPUContext* c) {
    note_api(0, "kernel32!CompareFileTime");
    uint64_t f1 = 0, f2 = 0;
    if (a1(c)) std::memcpy(&f1, ptr_of<const void>(a1(c)), 8);
    if (a2(c)) std::memcpy(&f2, ptr_of<const void>(a2(c)), 8);
    c->gpr[0] = (f1 < f2) ? static_cast<uint64_t>(-1LL) : ((f1 > f2) ? 1ULL : 0ULL);
}
void k32_GetVersion(CPUContext* c) {
    note_api(0, "kernel32!GetVersion");
    c->gpr[0] = 0x4A65000AULL; // Windows 10.0 build 19045
}

// File I/O, Directories, Mapping, Wildcard Search, INI
void k32_CreateFileW(CPUContext* c) {
    note_api(0, "kernel32!CreateFileW");
    const char16_t* path = ptr_of<const char16_t>(a1(c));
    const uint64_t h = hle_CreateFileW(path, static_cast<uint32_t>(a2(c)),
                                       static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a5(c)),
                                       static_cast<uint32_t>(a6(c)));
    SAI2_LOGI("CreateFileW path='%s' access=0x%x disp=%u -> h=0x%llx\n",
              recomp::io::utf16_to_utf8(path).c_str(), static_cast<uint32_t>(a2(c)),
              static_cast<uint32_t>(a5(c)), static_cast<unsigned long long>(h));
    c->gpr[0] = h;
}
void k32_CreateFileA(CPUContext* c) {
    note_api(0, "kernel32!CreateFileA");
    const char* s = ptr_of<const char>(a1(c));
    const std::u16string u16 = recomp::io::utf8_to_utf16(s ? s : "");
    c->gpr[0] = hle_CreateFileW(u16.c_str(), static_cast<uint32_t>(a2(c)), static_cast<uint32_t>(a3(c)),
                                static_cast<uint32_t>(a5(c)), static_cast<uint32_t>(a6(c)));
}
void k32_ReadFile(CPUContext* c) {
    note_api(0, "kernel32!ReadFile");
    uint32_t got = 0;
    const uint64_t ov = a5(c);
    uint64_t ov_off = ~0ULL;
    if (ov) {
        // Win64 OVERLAPPED: union at +16 is { uint32 Offset, uint32 OffsetHigh }.
        // Overlapped reads address this offset instead of the shared file cursor.
        const auto* p = ptr_of<const uint8_t>(ov);
        ov_off = static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(p + 16)) |
                 (static_cast<uint64_t>(*reinterpret_cast<const uint32_t*>(p + 20)) << 32);
    }
    const bool ok = hle_ReadFile(a1(c), ptr_of<void>(a2(c)), static_cast<uint32_t>(a3(c)), &got,
                                  ov ? ov_off : UINT64_MAX);
    if (a4(c)) *ptr_of<uint32_t>(a4(c)) = got;
    c->gpr[0] = ok ? 1ULL : 0ULL;
    if (ov && ok) {
        auto* p = ptr_of<uint8_t>(ov);
        *reinterpret_cast<uint64_t*>(p + 0) = 0; // Internal = STATUS_SUCCESS
        *reinterpret_cast<uint64_t*>(p + 8) = got; // InternalHigh = bytes transferred
        const uint64_t event_handle = *reinterpret_cast<const uint64_t*>(p + 24);
        if (event_handle != 0) {
            if (auto event = sync_mgr().find(event_handle);
                event && event->kind == SyncKind::Event) {
                {
                    std::lock_guard<std::mutex> lk(event->mu);
                    event->signaled = true;
                }
                event->cv.notify_all();
            }
        }
    }
}
void k32_CloseHandle(CPUContext* c) {
    note_api(0, "kernel32!CloseHandle");
    const uint64_t h = a1(c);
    if (sync_mgr().close(h)) { c->gpr[0] = 1ULL; return; }
    {
        std::lock_guard<std::mutex> lk(th32_mgr().mu);
        if (th32_mgr().snaps.erase(h) > 0) { c->gpr[0] = 1ULL; return; }
    }
    c->gpr[0] = hle_CloseHandle(h) ? 1ULL : 0ULL;
}
void k32_SetFilePointer(CPUContext* c) {
    note_api(0, "kernel32!SetFilePointer");
    const int32_t lo = static_cast<int32_t>(a2(c));
    const int32_t hi = a3(c) ? *ptr_of<int32_t>(a3(c)) : (lo < 0 ? -1 : 0);
    const int64_t dist = a3(c) ? ((static_cast<int64_t>(hi) << 32) | static_cast<uint32_t>(lo)) : static_cast<int64_t>(lo);
    int64_t new_pos = 0;
    if (!hle_SetFilePointerEx(a1(c), dist, &new_pos, static_cast<uint32_t>(a4(c)))) {
        c->gpr[0] = 0xFFFFFFFFULL;
        return;
    }
    if (a3(c)) *ptr_of<int32_t>(a3(c)) = static_cast<int32_t>(new_pos >> 32);
    c->gpr[0] = static_cast<uint32_t>(new_pos & 0xFFFFFFFFULL);
}
void k32_SetFilePointerEx(CPUContext* c) {
    note_api(0, "kernel32!SetFilePointerEx");
    c->gpr[0] = hle_SetFilePointerEx(a1(c), static_cast<int64_t>(a2(c)), ptr_of<int64_t>(a3(c)),
                                     static_cast<uint32_t>(a4(c))) ? 1ULL : 0ULL;
}
void k32_GetFileSize(CPUContext* c) {
    note_api(0, "kernel32!GetFileSize");
    ByHandleFileInformation info{};
    if (!hle_GetFileInformationByHandle(a1(c), &info)) { c->gpr[0] = 0xFFFFFFFFULL; return; }
    if (a2(c)) *ptr_of<uint32_t>(a2(c)) = info.nFileSizeHigh;
    c->gpr[0] = info.nFileSizeLow;
}
void k32_GetFileSizeEx(CPUContext* c) {
    note_api(0, "kernel32!GetFileSizeEx");
    ByHandleFileInformation info{};
    if (!hle_GetFileInformationByHandle(a1(c), &info)) { c->gpr[0] = 0; return; }
    if (a2(c)) {
        const int64_t sz = (static_cast<int64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        *ptr_of<int64_t>(a2(c)) = sz;
    }
    c->gpr[0] = 1ULL;
}
void k32_SetEndOfFile(CPUContext* c) { note_api(0, "kernel32!SetEndOfFile"); c->gpr[0] = hle_SetEndOfFile(a1(c)) ? 1ULL : 0ULL; }
void k32_FlushFileBuffers(CPUContext* c) { note_api(0, "kernel32!FlushFileBuffers"); c->gpr[0] = hle_FlushFileBuffers(a1(c)) ? 1ULL : 0ULL; }
void k32_GetFileInformationByHandle(CPUContext* c) {
    note_api(0, "kernel32!GetFileInformationByHandle");
    c->gpr[0] = hle_GetFileInformationByHandle(a1(c), ptr_of<ByHandleFileInformation>(a2(c))) ? 1ULL : 0ULL;
}
void k32_GetFileTime(CPUContext* c) {
    note_api(0, "kernel32!GetFileTime");
    ByHandleFileInformation info{};
    if (!hle_GetFileInformationByHandle(a1(c), &info)) { c->gpr[0] = 0; return; }
    if (a2(c)) { auto* p = ptr_of<uint32_t>(a2(c)); p[0] = info.ftCreationTimeLow; p[1] = info.ftCreationTimeHigh; }
    if (a3(c)) { auto* p = ptr_of<uint32_t>(a3(c)); p[0] = info.ftLastAccessTimeLow; p[1] = info.ftLastAccessTimeHigh; }
    if (a4(c)) { auto* p = ptr_of<uint32_t>(a4(c)); p[0] = info.ftLastWriteTimeLow; p[1] = info.ftLastWriteTimeHigh; }
    c->gpr[0] = 1ULL;
}
void k32_SetFileTime(CPUContext* c) { note_api(0, "kernel32!SetFileTime"); c->gpr[0] = 1ULL; }
void k32_GetFileType(CPUContext* c) {
    note_api(0, "kernel32!GetFileType");
    const uint64_t h = a1(c);
    if (h == 1 || h == 2 || h == 3) { c->gpr[0] = 2ULL; /*FILE_TYPE_CHAR*/ return; }
    c->gpr[0] = recomp::io::GuestHandleTable::instance().lookup(h) ? 1ULL /*FILE_TYPE_DISK*/ : 0ULL;
}
void k32_GetFileAttributesW(CPUContext* c) {
    note_api(0, "kernel32!GetFileAttributesW");
    const std::string w = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c)));
    const std::string host = resolve_win_path_to_host(w, true);
#if defined(__linux__) || defined(__ANDROID__)
    struct stat st{};
    if (stat(host.c_str(), &st) != 0) {
        hle_SetLastError(kErrorFileNotFound);
        c->gpr[0] = 0xFFFFFFFFULL; // INVALID_FILE_ATTRIBUTES
        return;
    }
    c->gpr[0] = S_ISDIR(st.st_mode) ? 0x10ULL : 0x80ULL;
#else
    (void)host;
    c->gpr[0] = 0xFFFFFFFFULL;
#endif
}
void k32_CreateDirectoryW(CPUContext* c) {
    note_api(0, "kernel32!CreateDirectoryW");
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c))), false);
#if defined(__linux__) || defined(__ANDROID__)
    if (mkdir(host.c_str(), 0755) == 0) { c->gpr[0] = 1ULL; return; }
    hle_SetLastError(errno == EEXIST ? kErrorAlreadyExists : kErrorPathNotFound);
    c->gpr[0] = 0ULL;
#else
    (void)host;
    c->gpr[0] = 1ULL;
#endif
}
void k32_RemoveDirectoryW(CPUContext* c) {
    note_api(0, "kernel32!RemoveDirectoryW");
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c))), true);
#if defined(__linux__) || defined(__ANDROID__)
    c->gpr[0] = (rmdir(host.c_str()) == 0) ? 1ULL : 0ULL;
#else
    (void)host;
    c->gpr[0] = 1ULL;
#endif
}
void k32_DeleteFileW(CPUContext* c) {
    note_api(0, "kernel32!DeleteFileW");
    c->gpr[0] = hle_DeleteFileW(ptr_of<const char16_t>(a1(c))) ? 1ULL : 0ULL;
}
void k32_CopyFileW(CPUContext* c) {
    note_api(0, "kernel32!CopyFileW");
    const std::string src = resolve_win_path_to_host(recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c))), true);
    const std::string dst = resolve_win_path_to_host(recomp::io::utf16_to_utf8(ptr_of<char16_t>(a2(c))), false);
    std::FILE* fi = std::fopen(src.c_str(), "rb");
    if (!fi) { hle_SetLastError(kErrorFileNotFound); c->gpr[0] = 0; return; }
    std::FILE* fo = std::fopen(dst.c_str(), "wb");
    if (!fo) { std::fclose(fi); hle_SetLastError(kErrorAccessDenied); c->gpr[0] = 0; return; }
    uint8_t buf[16384];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), fi)) > 0) std::fwrite(buf, 1, n, fo);
    std::fclose(fo);
    std::fclose(fi);
    c->gpr[0] = 1ULL;
}
void k32_MoveFileExW(CPUContext* c) {
    note_api(0, "kernel32!MoveFileExW");
    c->gpr[0] = hle_MoveFileExW(ptr_of<const char16_t>(a1(c)), ptr_of<const char16_t>(a2(c)),
                                static_cast<uint32_t>(a3(c))) ? 1ULL : 0ULL;
}
void k32_DeviceIoControl(CPUContext* c) {
    note_api(0, "kernel32!DeviceIoControl");
    c->gpr[0] = hle_DeviceIoControl(a1(c), static_cast<uint32_t>(a2(c)), ptr_of<const void>(a3(c)),
                                    static_cast<uint32_t>(a4(c)), ptr_of<void>(a5(c)),
                                    static_cast<uint32_t>(a6(c)), ptr_of<uint32_t>(a7(c))) ? 1ULL : 0ULL;
}
void k32_CreateFileMappingW(CPUContext* c) {
    note_api(0, "kernel32!CreateFileMappingW");
    c->gpr[0] = hle_CreateFileMappingW(a1(c), static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a4(c)),
                                       static_cast<uint32_t>(a5(c)), ptr_of<const char16_t>(a6(c)));
}
void k32_MapViewOfFile(CPUContext* c) {
    note_api(0, "kernel32!MapViewOfFile");
    c->gpr[0] = hle_MapViewOfFile(a1(c), static_cast<uint32_t>(a2(c)), static_cast<uint32_t>(a3(c)),
                                  static_cast<uint32_t>(a4(c)), static_cast<size_t>(a5(c)));
}
void k32_UnmapViewOfFile(CPUContext* c) { note_api(0, "kernel32!UnmapViewOfFile"); c->gpr[0] = hle_UnmapViewOfFile(a1(c)) ? 1ULL : 0ULL; }
void k32_FlushViewOfFile(CPUContext* c) { note_api(0, "kernel32!FlushViewOfFile"); c->gpr[0] = hle_FlushViewOfFile(a1(c), static_cast<size_t>(a2(c))) ? 1ULL : 0ULL; }
void k32_FindFirstFileExW(CPUContext* c) {
    note_api(0, "kernel32!FindFirstFileExW");
    const std::string wpat = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c)));
    auto* out = ptr_of<Win32FindDataW>(a3(c));
    if (wpat.empty() || !out) { hle_SetLastError(kErrorFileNotFound); c->gpr[0] = recomp::io::kInvalidHandleValue; return; }
    std::string dir_part = wpat;
    std::string pat = "*";
    const size_t sep = wpat.find_last_of("\\/");
    if (sep != std::string::npos) {
        dir_part = wpat.substr(0, sep);
        pat = wpat.substr(sep + 1);
    } else {
        dir_part = "C:\\Program Files\\PaintTool SAI Ver.2";
        pat = wpat;
    }
    const std::string host_dir = resolve_win_path_to_host(dir_part, true);
    FindSearchState st{};
    st.host_dir = host_dir;
#if defined(__linux__) || defined(__ANDROID__)
    DIR* d = opendir(host_dir.c_str());
    if (!d) {
        SAI2_LOGI("FindFirstFileExW('%s') -> PATH_NOT_FOUND (dir='%s')\n", wpat.c_str(), host_dir.c_str());
        hle_SetLastError(3u /*ERROR_PATH_NOT_FOUND*/);
        c->gpr[0] = recomp::io::kInvalidHandleValue;
        return;
    }
    while (struct dirent* ent = readdir(d)) {
        if (wildcard_match_ci(pat.c_str(), ent->d_name)) st.names.emplace_back(ent->d_name);
    }
    closedir(d);
#endif
    if (st.names.empty()) {
        SAI2_LOGI("FindFirstFileExW('%s') -> FILE_NOT_FOUND (0 matches in '%s')\n", wpat.c_str(), host_dir.c_str());
        hle_SetLastError(kErrorFileNotFound);
        c->gpr[0] = recomp::io::kInvalidHandleValue;
        return;
    }
    std::sort(st.names.begin(), st.names.end());
    SAI2_LOGI("FindFirstFileExW('%s') -> %zu matches (first='%s')\n", wpat.c_str(), st.names.size(), st.names[0].c_str());
    find_mgr().fill_find_data(st.host_dir, st.names[0], out);
    st.cursor = 1;
    hle_SetLastError(0u);
    std::lock_guard<std::mutex> lk(find_mgr().mu);
    const uint64_t h = find_mgr().next_handle;
    find_mgr().next_handle += 4ULL;
    find_mgr().searches[h] = std::move(st);
    c->gpr[0] = h;
}
void k32_FindNextFileW(CPUContext* c) {
    note_api(0, "kernel32!FindNextFileW");
    auto* out = ptr_of<Win32FindDataW>(a2(c));
    std::lock_guard<std::mutex> lk(find_mgr().mu);
    auto it = find_mgr().searches.find(a1(c));
    if (it == find_mgr().searches.end() || it->second.cursor >= it->second.names.size() || !out) {
        hle_SetLastError(18u /*ERROR_NO_MORE_FILES*/);
        c->gpr[0] = 0ULL;
        return;
    }
    find_mgr().fill_find_data(it->second.host_dir, it->second.names[it->second.cursor++], out);
    c->gpr[0] = 1ULL;
}
void k32_FindClose(CPUContext* c) {
    note_api(0, "kernel32!FindClose");
    std::lock_guard<std::mutex> lk(find_mgr().mu);
    c->gpr[0] = (find_mgr().searches.erase(a1(c)) > 0) ? 1ULL : 0ULL;
}
void k32_GetLogicalDrives(CPUContext* c) { note_api(0, "kernel32!GetLogicalDrives"); c->gpr[0] = (1ULL << 2) | (1ULL << 18); /* C: & S: */ }
void k32_GetDriveTypeW(CPUContext* c) { note_api(0, "kernel32!GetDriveTypeW"); c->gpr[0] = 3ULL; /* DRIVE_FIXED */ }
void k32_GetDiskFreeSpaceExW(CPUContext* c) {
    note_api(0, "kernel32!GetDiskFreeSpaceExW");
    uint64_t avail = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    uint64_t total = 128ULL * 1024ULL * 1024ULL * 1024ULL;
#if defined(__linux__) || defined(__ANDROID__)
    struct statvfs sv{};
    if (statvfs(get_c_drive_root().c_str(), &sv) == 0) {
        avail = static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
        total = static_cast<uint64_t>(sv.f_blocks) * static_cast<uint64_t>(sv.f_frsize);
    }
#endif
    if (a2(c)) *ptr_of<uint64_t>(a2(c)) = avail;
    if (a3(c)) *ptr_of<uint64_t>(a3(c)) = total;
    if (a4(c)) *ptr_of<uint64_t>(a4(c)) = avail;
    c->gpr[0] = 1ULL;
}
void k32_GetPrivateProfileStringW(CPUContext* c) {
    note_api(0, "kernel32!GetPrivateProfileStringW");
    const auto* sec = ptr_of<const char16_t>(a1(c));
    const auto* key = ptr_of<const char16_t>(a2(c));
    const auto* def = ptr_of<const char16_t>(a3(c));
    auto* out = ptr_of<char16_t>(a4(c));
    const uint32_t sz = static_cast<uint32_t>(a5(c));
    const auto* file = ptr_of<const char16_t>(a6(c));
    const uint32_t n = PrivateProfileStore::instance().get_string_w(sec, key, def, out, sz, file);
    SAI2_LOGI("GetPrivateProfileStringW(file='%s', [%s].%s) -> '%s'\n",
              recomp::io::utf16_to_utf8(file).c_str(), recomp::io::utf16_to_utf8(sec).c_str(),
              recomp::io::utf16_to_utf8(key).c_str(), out ? recomp::io::utf16_to_utf8(out).c_str() : "");
    c->gpr[0] = n;
}
void k32_GetPrivateProfileIntW(CPUContext* c) {
    note_api(0, "kernel32!GetPrivateProfileIntW");
    const auto* sec = ptr_of<const char16_t>(a1(c));
    const auto* key = ptr_of<const char16_t>(a2(c));
    const int32_t def = static_cast<int32_t>(a3(c));
    const auto* file = ptr_of<const char16_t>(a4(c));
    const uint32_t val = PrivateProfileStore::instance().get_int_w(sec, key, def, file);
    SAI2_LOGI("GetPrivateProfileIntW(file='%s', [%s].%s, def=%d) -> %u\n",
              recomp::io::utf16_to_utf8(file).c_str(), recomp::io::utf16_to_utf8(sec).c_str(),
              recomp::io::utf16_to_utf8(key).c_str(), def, val);
    c->gpr[0] = val;
}
void k32_WritePrivateProfileStringW(CPUContext* c) {
    note_api(0, "kernel32!WritePrivateProfileStringW");
    c->gpr[0] = PrivateProfileStore::instance().write_string_w(
        ptr_of<const char16_t>(a1(c)), ptr_of<const char16_t>(a2(c)),
        ptr_of<const char16_t>(a3(c)), ptr_of<const char16_t>(a4(c))) ? 1ULL : 0ULL;
}

// Console / Locale / Codepage / String
void k32_SetStdHandle(CPUContext* c) { note_api(0, "kernel32!SetStdHandle"); c->gpr[0] = 1ULL; }
void k32_SetHandleCount(CPUContext* c) { note_api(0, "kernel32!SetHandleCount"); c->gpr[0] = a1(c); }
void k32_GetConsoleMode(CPUContext* c) { note_api(0, "kernel32!GetConsoleMode"); if (a2(c)) *ptr_of<uint32_t>(a2(c)) = 0; c->gpr[0] = 0ULL; }
void k32_GetConsoleCP(CPUContext* c) { note_api(0, "kernel32!GetConsoleCP"); c->gpr[0] = hle_GetACP(); }
void k32_WriteConsoleW(CPUContext* c) {
    note_api(0, "kernel32!WriteConsoleW");
    const uint32_t n = static_cast<uint32_t>(a3(c));
    if (a4(c)) *ptr_of<uint32_t>(a4(c)) = n;
    c->gpr[0] = 1ULL;
}
void k32_GetACP(CPUContext* c) { note_api(0, "kernel32!GetACP"); c->gpr[0] = hle_GetACP(); }
void k32_GetOEMCP(CPUContext* c) { note_api(0, "kernel32!GetOEMCP"); c->gpr[0] = hle_GetACP(); }
void k32_IsValidCodePage(CPUContext* c) { note_api(0, "kernel32!IsValidCodePage"); c->gpr[0] = 1ULL; }
void k32_GetCPInfo(CPUContext* c) {
    note_api(0, "kernel32!GetCPInfo");
    auto* p = ptr_of<uint8_t>(a2(c));
    if (!p) { c->gpr[0] = 0; return; }
    std::memset(p, 0, 20u);
    const uint32_t cp = (static_cast<uint32_t>(a1(c)) == 0) ? hle_GetACP() : static_cast<uint32_t>(a1(c));
    const uint32_t max_ch = (cp == kCp932 || cp == kCp936 || cp == kCp950) ? 2u : 1u;
    std::memcpy(p, &max_ch, 4);
    p[4] = '?';
    if (max_ch == 2u) { p[6] = 0x81u; p[7] = 0xFEu; }
    c->gpr[0] = 1ULL;
}
void k32_GetUserDefaultLCID(CPUContext* c) { note_api(0, "kernel32!GetUserDefaultLCID"); c->gpr[0] = hle_GetUserDefaultLCID(); }
void k32_IsValidLocale(CPUContext* c) { note_api(0, "kernel32!IsValidLocale"); c->gpr[0] = 1ULL; }
void k32_GetLocaleInfoW(CPUContext* c) {
    note_api(0, "kernel32!GetLocaleInfoW");
    const uint32_t lctype = static_cast<uint32_t>(a2(c)) & 0xFFFFu;
    auto* dst = ptr_of<char16_t>(a3(c));
    const int32_t cch = static_cast<int32_t>(a4(c));
    std::u16string val = u"";
    if (lctype == 0x1004u /*LOCALE_IDEFAULTANSICODEPAGE*/) val = recomp::io::utf8_to_utf16(std::to_string(hle_GetACP()));
    else if (lctype == 0x000Bu /*LOCALE_IDEFAULTCODEPAGE*/) val = recomp::io::utf8_to_utf16(std::to_string(hle_GetACP()));
    else if (lctype == 0x000Eu /*LOCALE_SDECIMAL*/) val = u".";
    else if (lctype == 0x000Fu /*LOCALE_STHOUSAND*/) val = u",";
    else if (lctype == 0x0059u /*LOCALE_SISO639LANGNAME*/) val = u"en";
    else val = u"US";
    if (cch == 0 || !dst) { c->gpr[0] = val.size() + 1u; return; }
    c->gpr[0] = copy_u16_to_guest(dst, static_cast<uint32_t>(cch), val) + 1u;
}
void k32_GetLocaleInfoA(CPUContext* c) {
    note_api(0, "kernel32!GetLocaleInfoA");
    const uint32_t lctype = static_cast<uint32_t>(a2(c)) & 0xFFFFu;
    auto* dst = ptr_of<char>(a3(c));
    const int32_t cch = static_cast<int32_t>(a4(c));
    std::string val = (lctype == 0x1004u || lctype == 0x000Bu) ? std::to_string(hle_GetACP())
                    : (lctype == 0x000Eu ? "." : (lctype == 0x000Fu ? "," : "US"));
    if (cch == 0 || !dst) { c->gpr[0] = val.size() + 1u; return; }
    c->gpr[0] = copy_cstr_to_guest(dst, static_cast<uint32_t>(cch), val) + 1u;
}
void k32_EnumSystemLocalesA(CPUContext* c) { note_api(0, "kernel32!EnumSystemLocalesA"); c->gpr[0] = 1ULL; }
void k32_LCMapStringW(CPUContext* c) {
    note_api(0, "kernel32!LCMapStringW");
    const uint32_t flags = static_cast<uint32_t>(a2(c));
    const auto* src = ptr_of<const char16_t>(a3(c));
    int32_t src_len = static_cast<int32_t>(a4(c));
    auto* dst = ptr_of<char16_t>(a5(c));
    const int32_t dst_len = static_cast<int32_t>(a6(c));
    if (!src) { c->gpr[0] = 0; return; }
    if (src_len < 0) src_len = static_cast<int32_t>(u16_len(src)) + 1;
    if (dst_len == 0 || !dst) { c->gpr[0] = static_cast<uint32_t>(src_len); return; }
    const int32_t n = std::min(src_len, dst_len);
    for (int32_t i = 0; i < n; ++i) {
        char16_t ch = src[i];
        if ((flags & 0x100u /*LCMAP_LOWERCASE*/) && ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch - u'A' + u'a');
        else if ((flags & 0x200u /*LCMAP_UPPERCASE*/) && ch >= u'a' && ch <= u'z') ch = static_cast<char16_t>(ch - u'a' + u'A');
        dst[i] = ch;
    }
    c->gpr[0] = static_cast<uint32_t>(n);
}
void k32_GetStringTypeW(CPUContext* c) {
    note_api(0, "kernel32!GetStringTypeW");
    const uint32_t info_type = static_cast<uint32_t>(a1(c));
    const auto* src = ptr_of<const char16_t>(a2(c));
    int32_t cnt = static_cast<int32_t>(a3(c));
    auto* out = ptr_of<uint16_t>(a4(c));
    if (!src || !out) { c->gpr[0] = 0; return; }
    if (cnt < 0) cnt = static_cast<int32_t>(u16_len(src)) + 1;
    for (int32_t i = 0; i < cnt; ++i) {
        uint16_t f = 0;
        const char16_t ch = src[i];
        if (info_type == 1u /*CT_CTYPE1*/) {
            if (ch >= u'A' && ch <= u'Z') f |= 0x0001u | 0x0100u;
            else if (ch >= u'a' && ch <= u'z') f |= 0x0002u | 0x0100u;
            else if (ch >= u'0' && ch <= u'9') f |= 0x0004u | 0x0080u;
            else if (ch == u' ' || ch == u'\t' || ch == u'\r' || ch == u'\n') f |= 0x0008u | (ch == u' ' || ch == u'\t' ? 0x0040u : 0u);
            else if (ch < 0x20u || ch == 0x7Fu) f |= 0x0020u;
            else if (ch < 0x80u) f |= 0x0010u;
            else f |= 0x0100u;
            if ((ch >= u'A' && ch <= u'F') || (ch >= u'a' && ch <= u'f')) f |= 0x0080u;
        }
        out[i] = f;
    }
    c->gpr[0] = 1ULL;
}
void k32_CompareStringW(CPUContext* c) {
    note_api(0, "kernel32!CompareStringW");
    const uint32_t flags = static_cast<uint32_t>(a2(c));
    const auto* s1 = ptr_of<const char16_t>(a3(c));
    int32_t n1 = static_cast<int32_t>(a4(c));
    const auto* s2 = ptr_of<const char16_t>(a5(c));
    int32_t n2 = static_cast<int32_t>(a6(c));
    if (!s1 || !s2) { c->gpr[0] = 0; return; }
    if (n1 < 0) n1 = static_cast<int32_t>(u16_len(s1));
    if (n2 < 0) n2 = static_cast<int32_t>(u16_len(s2));
    const bool nocase = (flags & 1u /*NORM_IGNORECASE*/) != 0;
    const int32_t mn = std::min(n1, n2);
    for (int32_t i = 0; i < mn; ++i) {
        char16_t c1 = s1[i], c2 = s2[i];
        if (nocase) {
            if (c1 >= u'A' && c1 <= u'Z') c1 = static_cast<char16_t>(c1 + 32);
            if (c2 >= u'A' && c2 <= u'Z') c2 = static_cast<char16_t>(c2 + 32);
        }
        if (c1 != c2) { c->gpr[0] = (c1 < c2) ? 1ULL : 3ULL; return; }
    }
    c->gpr[0] = (n1 < n2) ? 1ULL : ((n1 > n2) ? 3ULL : 2ULL); // CSTR_LESS_THAN=1, EQUAL=2, GREATER=3
}
void k32_lstrlenA(CPUContext* c) {
    note_api(0, "kernel32!lstrlenA");
    const char* s = ptr_of<const char>(a1(c));
    c->gpr[0] = s ? std::strlen(s) : 0ULL;
}
void k32_FormatMessageW(CPUContext* c) {
    note_api(0, "kernel32!FormatMessageW");
    const uint32_t flags = static_cast<uint32_t>(a1(c));
    const uint32_t msg_id = static_cast<uint32_t>(a3(c));
    const std::u16string s = recomp::io::utf8_to_utf16("Win32 status " + std::to_string(msg_id));
    if (flags & 0x100u /*FORMAT_MESSAGE_ALLOCATE_BUFFER*/) {
        auto* buf = static_cast<char16_t*>(recomp::mem::hle_calloc(s.size() + 2, sizeof(char16_t)));
        if (buf) {
            std::memcpy(buf, s.data(), s.size() * sizeof(char16_t));
            if (a5(c)) *ptr_of<uint64_t>(a5(c)) = reinterpret_cast<uintptr_t>(buf);
            c->gpr[0] = s.size();
            return;
        }
    } else if (a5(c) && a6(c) > 0) {
        c->gpr[0] = copy_u16_to_guest(ptr_of<char16_t>(a5(c)), static_cast<uint32_t>(a6(c)), s);
        return;
    }
    c->gpr[0] = 0ULL;
}

// ============================================================================
// USER32.dll Thunks (128/128 real sai2.exe imports)
// ============================================================================
void u32_RegisterClassExW(CPUContext* c) {
    note_api(1, "user32!RegisterClassExW");
    const auto* wc = ptr_of<const uint8_t>(a1(c));
    if (!wc) { c->gpr[0] = 0; return; }
    // Win64 WNDCLASSEXW: cbSize(0), style(4), lpfnWndProc(8), cbClsExtra(16), cbWndExtra(20),
    // hInstance(24), hIcon(32), hCursor(40), hbrBackground(48), lpszMenuName(56), lpszClassName(64)
    uint32_t style = 0;
    uint64_t wndproc = 0;
    uint64_t class_va = 0;
    std::memcpy(&style, wc + 4, 4);
    std::memcpy(&wndproc, wc + 8, 8);
    std::memcpy(&class_va, wc + 64, 8);
    std::u16string cname;
    if ((class_va >> 16) == 0) cname = recomp::io::utf8_to_utf16("#" + std::to_string(class_va));
    else cname = ptr_of<const char16_t>(class_va);
    const uint16_t atom = recomp::gui::WindowManager::instance().register_class_w(cname.c_str(), wndproc, style);
    SAI2_LOGI("RegisterClassExW('%s', wndproc=0x%llx) -> atom=0x%x\n",
              recomp::io::utf16_to_utf8(cname.c_str()).c_str(),
              static_cast<unsigned long long>(wndproc), atom);
    c->gpr[0] = atom;
}
static void sfl_sync_primary_caption_controls();
static void sync_primary_fullscreen_stage2_state();
struct FloatPanelDockSize {
    int32_t width = 0;
    int32_t height = 0;
};
static std::mutex g_window_policy_mu;
static std::unordered_map<uint64_t, bool> g_pending_default_center;
static std::unordered_map<uint64_t, FloatPanelDockSize> g_float_panel_dock_sizes;

static bool is_sfl_placeholder_frame_size(int32_t w, int32_t h) noexcept {
    // SAI2's SFL creates detached panel/dialog frames at 140x26 at 100% UI
    // scale and scales both dimensions proportionally at higher UI scales
    // (e.g., 280x52 at 200%, 210x39 at 150%).
    if (w < 140 || w > 560 || h < 26 || h > 104) return false;
    const int64_t diff = std::abs(static_cast<int64_t>(w) * 26 - static_cast<int64_t>(h) * 140);
    return diff <= 140;
}

void u32_CreateWindowExW(CPUContext* c) {
    note_api(1, "user32!CreateWindowExW");
    const uint32_t ex_style = static_cast<uint32_t>(a1(c));
    const uint64_t cls_va = a2(c);
    const auto* title_w = ptr_of<const char16_t>(a3(c));
    const uint32_t style = static_cast<uint32_t>(a4(c));
    int32_t x = static_cast<int32_t>(a5(c));
    int32_t y = static_cast<int32_t>(a6(c));
    int32_t w = static_cast<int32_t>(a7(c));
    int32_t h = static_cast<int32_t>(a8(c));
    const uint64_t parent = a9(c);
    const uint64_t hmenu = a10(c);
    const int64_t create_param = static_cast<int64_t>(a12(c));
    const bool sfl_default_position =
        x == recomp::gui::kCwUsedDefault || y == recomp::gui::kCwUsedDefault ||
        (x == 0 && y == 0);
    auto& wm = recomp::gui::WindowManager::instance();
    if (x == recomp::gui::kCwUsedDefault) x = 0;
    if (y == recomp::gui::kCwUsedDefault) y = 0;
    if (w == recomp::gui::kCwUsedDefault) w = wm.get_system_metrics(recomp::gui::kSmCxScreen);
    else if (w < 0) w = 0;
    if (h == recomp::gui::kCwUsedDefault) h = wm.get_system_metrics(recomp::gui::kSmCyScreen);
    else if (h < 0) h = 0;

    std::u16string cname;
    if ((cls_va >> 16) == 0) cname = recomp::io::utf8_to_utf16("#" + std::to_string(cls_va));
    else cname = ptr_of<const char16_t>(cls_va);

    const uint64_t hwnd = wm.create_window_ex_w(
        ex_style, cname.c_str(), title_w ? title_w : u"", style, x, y, w, h, parent, create_param, hmenu);
    const std::string t8 = recomp::io::utf16_to_utf8(title_w ? title_w : u"");
    if (hwnd) {
        if (parent != 0 &&
            parent == tel().primary_hwnd.load(std::memory_order_relaxed) &&
            cname == u"sflRootWindow" && (style & recomp::win32::kWsChild) == 0 &&
            sfl_default_position) {
            if (is_sfl_placeholder_frame_size(w, h)) {
                // Defer default centering until the first non-zero self-layout
                // resize; once moved or centered, never hijack (0,0) again.
                std::lock_guard<std::mutex> lk(g_window_policy_mu);
                g_pending_default_center[hwnd] = true;
            } else {
                const auto centered = recomp::host::sai2_centered_default_rect(
                    wm.get_system_metrics(recomp::gui::kSmCxScreen),
                    wm.get_system_metrics(recomp::gui::kSmCyScreen), w, h);
                if (centered.width > 0 && centered.height > 0) {
                    // SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE. Children created
                    // during WM_CREATE are parent-relative and move with the owner.
                    wm.set_window_pos(hwnd, centered.x, centered.y, centered.width, centered.height, 0x15u);
                }
            }
        }
        if (parent != 0 &&
            parent == tel().primary_hwnd.load(std::memory_order_relaxed) &&
            cname == u"sflRootWindow" && (style & recomp::win32::kWsChild) == 0) {
            // SAI's Filter/Adjustment function panes are owned modal roots.
            // Opening one retags the owner and docks' non-client state before
            // its controls exist. SAI repaints the new pane, but the old
            // cached surfaces remain visible as black/stair-stepped tiles
            // over the document until another pointer event. Queue a full
            // visible-window repaint as soon as the owned root exists.
            for (const auto& visible : wm.get_visible_windows_in_z_order()) {
                wm.invalidate_rect(visible.hwnd, nullptr);
            }
            sfl_sync_primary_caption_controls();
        }
        tel().windows_created.fetch_add(1, std::memory_order_relaxed);
        if (parent == 0 && !t8.empty() && tel().primary_hwnd.load() == 0) {
            tel().primary_hwnd.store(hwnd);
            tel().primary_startup_maximize_pending.store(true, std::memory_order_release);
            wm.set_host_primary_window(hwnd);
        }
        if (parent == tel().primary_hwnd.load(std::memory_order_relaxed) &&
            cname == u"sflRootWindow" && style == 0x820d81a8u && is_sfl_placeholder_frame_size(w, h)) {
            tel().file_browser_hwnd.store(hwnd, std::memory_order_release);
            tel().file_browser_default_rect_applied.store(false, std::memory_order_release);
        }
        if (!t8.empty()) {
            std::lock_guard<std::mutex> lk(tel().mu);
            tel().last_window_title = t8;
        }
        SAI2_LOGW("CreateWindowExW(class='%s', title='%s', %dx%d, style=0x%x, parent=0x%llx, hmenu=0x%llx) -> hwnd=0x%llx\n",
                  recomp::io::utf16_to_utf8(cname.c_str()).c_str(), t8.c_str(), w, h, style,
                  static_cast<unsigned long long>(parent), static_cast<unsigned long long>(hmenu),
                  static_cast<unsigned long long>(hwnd));
    } else {
        SAI2_LOGW("CreateWindowExW FAILED (class='%s', title='%s', %dx%d, style=0x%x, parent=0x%llx)\n",
                  recomp::io::utf16_to_utf8(cname.c_str()).c_str(), t8.c_str(), w, h, style,
                  static_cast<unsigned long long>(parent));
    }
    c->gpr[0] = hwnd;
}
void u32_DestroyWindow(CPUContext* c) {
    note_api(1, "user32!DestroyWindow");
    SAI2_LOGW("DestroyWindow(hwnd=0x%llx)\n", static_cast<unsigned long long>(a1(c)));
    const uint64_t hwnd = a1(c);
    auto& wm = recomp::gui::WindowManager::instance();
    const bool owned_ui_root =
        hwnd != 0 && hwnd != tel().primary_hwnd.load(std::memory_order_relaxed) &&
        wm.get_parent(hwnd) == tel().primary_hwnd.load(std::memory_order_relaxed) &&
        (static_cast<uint32_t>(wm.get_window_long_ptr_w(hwnd, recomp::gui::kGwlStyle)) &
         recomp::win32::kWsChild) == 0;
    const bool destroyed = wm.destroy_window(hwnd);
    c->gpr[0] = destroyed ? 1ULL : 0ULL;
    if (destroyed && owned_ui_root) {
        // Closing a modal Filter/Adjustment pane restores the owner/dock
        // non-client state. SAI repaints the former owner windows, but their
        // cached surfaces can still contain the modal-disabled frame; queue a
        // full repaint of every surviving visible window just as on opening.
        for (const auto& visible : wm.get_visible_windows_in_z_order()) {
            wm.invalidate_rect(visible.hwnd, nullptr);
        }
        sfl_sync_primary_caption_controls();
    }
    if (hwnd != 0) {
        std::lock_guard<std::mutex> lk(g_window_policy_mu);
        g_pending_default_center.erase(hwnd);
        g_float_panel_dock_sizes.erase(hwnd);
    }
    if (destroyed && hwnd != 0) {
        {
            std::lock_guard<std::mutex> lk(u32_aux().mu);
            u32_aux().hwnd_props.erase(hwnd);
        }
        if (hwnd == tel().primary_hwnd.load(std::memory_order_relaxed)) {
            sync_primary_fullscreen_stage2_state();
        }
    }
    if (hwnd != 0 && hwnd == tel().file_browser_hwnd.load(std::memory_order_relaxed)) {
        tel().file_browser_hwnd.store(0, std::memory_order_release);
        tel().file_browser_default_rect_applied.store(false, std::memory_order_release);
    }
}
// SFL keeps its own copy of the virtual frame style in SYSTEMAX-WININFO at a
// build-specific offset. The offset and bit masks come only from a matched,
// SHA-checked PE profile; every access is also bounded as guest memory.
static constexpr uint32_t kSflCaptionBits =
    recomp::win32::kWsThickFrame | 0x00009000u; // SFL-private caption flags

static bool sfl_read_virtual_style(uint64_t hwnd, uint32_t* out_style) {
    const auto layout = recomp::apps::get_sai2_sfl_window_info_layout();
    if (!out_style || !layout.supported) {
        return false;
    }
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto hit = u32_aux().hwnd_props.find(hwnd);
    if (hit == u32_aux().hwnd_props.end()) return false;
    auto pit = hit->second.find("SYSTEMAX-WININFO");
    const uint64_t win_info_bytes =
        static_cast<uint64_t>(layout.style_offset) + sizeof(uint32_t);
    if (pit == hit->second.end() || pit->second == 0 ||
        !recomp::is_valid_guest_range(pit->second, win_info_bytes)) return false;
    std::memcpy(out_style, ptr_of<const uint8_t>(pit->second) + layout.style_offset,
                sizeof(*out_style));
    return true;
}

static bool sfl_write_virtual_style(uint64_t hwnd, uint32_t style) {
    const auto layout = recomp::apps::get_sai2_sfl_window_info_layout();
    if (!layout.supported) return false;
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto hit = u32_aux().hwnd_props.find(hwnd);
    if (hit == u32_aux().hwnd_props.end()) return false;
    auto pit = hit->second.find("SYSTEMAX-WININFO");
    const uint64_t win_info_bytes =
        static_cast<uint64_t>(layout.style_offset) + sizeof(uint32_t);
    if (pit == hit->second.end() || pit->second == 0 ||
        !recomp::is_valid_guest_range(pit->second, win_info_bytes)) return false;
    std::memcpy(ptr_of<uint8_t>(pit->second) + layout.style_offset, &style, sizeof(style));
    return true;
}

struct FullscreenStage2Tracker {
    std::mutex mu;
    bool stage2_active = false;
    bool saw_menu_bar_chrome = false;
    std::atomic<uint64_t> enter_generation{0};
};

static FullscreenStage2Tracker& fullscreen_stage2_tracker() {
    static FullscreenStage2Tracker tr;
    return tr;
}

static bool sfl_read_fullscreen_state(uint64_t hwnd, uint32_t* out_flags, uint8_t* out_mode) {
    const auto layout = recomp::apps::get_sai2_sfl_window_info_layout();
    if (!out_flags || !out_mode || !layout.fullscreen_supported) {
        return false;
    }
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto hit = u32_aux().hwnd_props.find(hwnd);
    if (hit == u32_aux().hwnd_props.end()) return false;
    auto pit = hit->second.find("SYSTEMAX-WININFO");
    const uint64_t flags_end = static_cast<uint64_t>(layout.flags_offset) + sizeof(uint32_t);
    const uint64_t mode_end = static_cast<uint64_t>(layout.fullscreen_offset) + sizeof(uint8_t);
    const uint64_t needed_bytes = std::max(flags_end, mode_end);
    if (pit == hit->second.end() || pit->second == 0 ||
        !recomp::is_valid_guest_range(pit->second, needed_bytes)) {
        return false;
    }
    const uint8_t* base = ptr_of<const uint8_t>(pit->second);
    std::memcpy(out_flags, base + layout.flags_offset, sizeof(*out_flags));
    *out_mode = base[layout.fullscreen_offset];
    return true;
}

// Probes whether the primary window is currently in stage-2 fullscreen (title
// bar + menu bar hidden). Prefers the validated SFL WININFO+0xdc/+0xe2 profile
// read; when unavailable on an unprofiled build, falls back to Win32 client-rect
// geometry. Never holds u32_aux().mu while calling WindowManager.
static bool probe_primary_fullscreen_stage2(bool* out_authoritative, bool* out_has_menu_bar_chrome) {
    if (out_authoritative) *out_authoritative = false;
    if (out_has_menu_bar_chrome) *out_has_menu_bar_chrome = false;
    const uint64_t primary = tel().primary_hwnd.load(std::memory_order_acquire);
    if (primary == 0) return false;
    auto& wm = recomp::gui::WindowManager::instance();
    if (!wm.is_window_visible(primary)) return false;
    recomp::gui::WinRect outer{};
    recomp::gui::WinRect client{};
    if (!wm.get_window_rect(primary, &outer) || !wm.get_client_bounds(primary, &client)) {
        return false;
    }
    const bool has_area = (outer.right - outer.left) > 0 && (outer.bottom - outer.top) > 0;
    if (!has_area) return false;
    if (out_has_menu_bar_chrome) {
        *out_has_menu_bar_chrome = (client.top > 0);
    }
    uint32_t flags = 0;
    uint8_t fs_mode = 0;
    if (sfl_read_fullscreen_state(primary, &flags, &fs_mode)) {
        if (out_authoritative) *out_authoritative = true;
        return recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(
            flags, fs_mode, recomp::apps::get_sai2_sfl_window_info_layout());
    }
    return client.left == 0 && client.top == 0;
}

static void sync_primary_fullscreen_stage2_state() {
    bool authoritative = false;
    bool has_chrome = false;
    const bool raw_stage2 = probe_primary_fullscreen_stage2(&authoritative, &has_chrome);
    auto& tr = fullscreen_stage2_tracker();
    std::lock_guard<std::mutex> lk(tr.mu);
    if (has_chrome) {
        tr.saw_menu_bar_chrome = true;
    }
    // Under a validated profile, WININFO+0xdc/+0xe2 is authoritative even when
    // SAI2 cold-boots straight into persisted mode 2. Under the unprofiled Win32
    // fallback, require having observed non-zero menu-bar/titlebar chrome first
    // so early pre-chrome window setup never emits a spurious enter-stage-2 toast.
    const bool effective_stage2 = authoritative ? raw_stage2 : (tr.saw_menu_bar_chrome && raw_stage2);
    if (effective_stage2 && !tr.stage2_active) {
        const uint64_t next_gen = tr.enter_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        SAI2_LOGI("FullscreenStage2 entered (gen=%llu, authoritative=%d)\n",
                  static_cast<unsigned long long>(next_gen), authoritative ? 1 : 0);
    }
    tr.stage2_active = effective_stage2;
}

static void sfl_set_virtual_placement_style(uint64_t hwnd, uint32_t placement_bits) {
    const auto layout = recomp::apps::get_sai2_sfl_window_info_layout();
    if (!layout.supported) return;
    uint32_t current = 0;
    if (!sfl_read_virtual_style(hwnd, &current)) return;
    const bool primary = hwnd == tel().primary_hwnd.load(std::memory_order_relaxed);
    const bool restricted =
        !recomp::host::allows_primary_caption_actions(recomp::host::host_presentation_mode());
    const uint32_t next = recomp::apps::apply_sai2_sfl_virtual_style_policy(
        current, placement_bits, primary, restricted, layout);
    if (next != current) sfl_write_virtual_style(hwnd, next);
}

static void sfl_sync_primary_caption_controls() {
    const uint64_t primary = tel().primary_hwnd.load(std::memory_order_relaxed);
    if (primary == 0) return;
    auto& wm = recomp::gui::WindowManager::instance();
    const bool restricted =
        !recomp::host::allows_primary_caption_actions(recomp::host::host_presentation_mode());
    const auto sfl_layout = recomp::apps::get_sai2_sfl_window_info_layout();
    (void)sfl_layout;
    uint32_t before_os = static_cast<uint32_t>(wm.get_window_long_ptr_w(primary, -16));
    uint32_t virtual_policy = before_os;
    if (restricted) {
        // While a modal pane is active SAI paints the disabled owner from the
        // native GWL_STYLE rather than the virtual SFL caption bits. Removing
        // the two action-box style bits here keeps the fullscreen HUD's
        // close-only titlebar invariant even during disabled-state redraws.
        // Keep WS_MAXIMIZE intact in WININFO+0xc0: SFL's WM_NCCALCSIZE/WM_NCPAINT
        // gates min/max buttons solely on WS_MINIMIZEBOX|WS_MAXIMIZEBOX, while
        // SflSetFullScreenMode checks WS_MAXIMIZE in WININFO+0xc0 to decide
        // whether to reframe via SetWindowPos(0x3f) vs no-op ShowWindow.
        const uint32_t close_only =
            before_os & ~(recomp::win32::kWsMinimizeBox | recomp::win32::kWsMaximizeBox);
        if (close_only != before_os) {
            wm.set_window_long_ptr_w(primary, -16, static_cast<int64_t>(close_only));
            before_os = close_only;
            virtual_policy = close_only;
        }
    }
    // SAI's modal-operation refresh rewrites the owner's virtual frame style.
    // Reinstate the shell policy (the fullscreen HUD exposes only Close) after
    // every such owner transition, not only on primary ShowWindow/SysCommand.
    sfl_set_virtual_placement_style(primary, virtual_policy);
    wm.invalidate_nonclient_hit_cache(primary);
    // Defer the repaint itself. Synchronous WM_NCCALCSIZE/WM_NCPAINT messages
    // here re-enter SAI while it is still inside CreateWindowExW's modal setup;
    // that consumes its initial center calculation and leaves the pane at 0,0.
    // Style/memory edits are safe now; queue the frame paint for after unwind.
    wm.post_message_hwnd(primary, recomp::gui::kWmNcPaint, 1ULL, 0LL);
}

// Initial ShowWindow runs before SAI's event loop is ready to update its
// owner-drawn maximize glyph. A managed, cancellable timer lets startup settle
// and then posts the native minimize/restore pair together. Telemetry reset
// cancels a pending refresh, and the worker is always joined at shutdown.
class SflGlyphRefreshTimer {
public:
    void schedule(uint64_t hwnd) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            target_ = hwnd;
            generation_++;
            if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
        }
        cv_.notify_all();
    }
    void cancel() noexcept {
        {
            std::lock_guard<std::mutex> lock(mu_);
            target_ = 0;
            generation_++;
        }
        cv_.notify_all();
    }
    ~SflGlyphRefreshTimer() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            target_ = 0;
            generation_++;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
private:
    void run() {
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            cv_.wait(lock, [this] { return stopping_ || target_ != 0; });
            if (stopping_) return;
            const uint64_t hwnd = target_;
            const uint64_t generation = generation_;
            const bool changed = cv_.wait_for(lock, std::chrono::milliseconds(800), [&] {
                return stopping_ || generation_ != generation || target_ != hwnd;
            });
            if (stopping_) return;
            if (changed) continue;
            target_ = 0;
            lock.unlock();
            auto& wm = recomp::gui::WindowManager::instance();
            // FIFO on the Guest queue: no sleep between the paired commands,
            // and no detached thread can outlive a runtime reset.
            wm.post_message_hwnd(hwnd, recomp::gui::kWmSysCommand, recomp::win32::kScMinimize, 0LL);
            wm.post_message_hwnd(hwnd, recomp::gui::kWmSysCommand, recomp::win32::kScMaximize, 0LL);
            lock.lock();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    uint64_t target_ = 0;
    uint64_t generation_ = 0;
    bool stopping_ = false;
};

static SflGlyphRefreshTimer& sfl_glyph_refresh_timer() {
    static SflGlyphRefreshTimer timer;
    return timer;
}

void u32_ShowWindow(CPUContext* c) {
    note_api(1, "user32!ShowWindow");
    int32_t cmd = static_cast<int32_t>(a2(c));
    const bool sfl_primary = a1(c) == tel().primary_hwnd.load(std::memory_order_relaxed);
    bool notify_primary_maximize = false;
    if (sfl_primary) {
        const bool startup_show = tel().primary_startup_maximize_pending.exchange(
            false, std::memory_order_acq_rel);
        if (startup_show && (cmd == recomp::win32::kSwShowNormal ||
                             cmd == recomp::win32::kSwShowMaximized)) {
            cmd = recomp::win32::kSwShowMaximized;
            // Windowed shells keep SAI's restore glyph current. The default
            // fullscreen HUD removes those caption boxes instead.
            notify_primary_maximize = recomp::host::allows_primary_caption_actions(
                recomp::host::host_presentation_mode());
        }
    }
    SAI2_LOGW("ShowWindow(hwnd=0x%llx, cmd=%d)\n", static_cast<unsigned long long>(a1(c)), cmd);
    auto& wm = recomp::gui::WindowManager::instance();
    const uint32_t old_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(a1(c), -16));
    const bool owned_ui_root =
        !sfl_primary && a1(c) != 0 && (old_style & recomp::win32::kWsChild) == 0 &&
        wm.get_parent(a1(c)) == tel().primary_hwnd.load(std::memory_order_relaxed);
    const bool sfl_decorated_child = (old_style & recomp::win32::kWsChild) != 0 &&
                                     (old_style & kSflCaptionBits) == kSflCaptionBits;
    if (sfl_decorated_child || sfl_primary) {
        uint32_t predicted = old_style;
        if (cmd == recomp::win32::kSwShowMaximized) {
            predicted = (predicted | recomp::win32::kWsMaximize) & ~recomp::win32::kWsMinimize;
        } else if (cmd == recomp::win32::kSwShowMinimized || cmd == recomp::win32::kSwMinimize ||
                   cmd == recomp::win32::kSwShowMinNoActive ||
                   cmd == recomp::win32::kSwForceMinimize) {
            predicted = (predicted | recomp::win32::kWsMinimize) & ~recomp::win32::kWsMaximize;
        } else if (cmd == recomp::win32::kSwRestore || cmd == recomp::win32::kSwShowNormal) {
            predicted &= ~recomp::apps::get_sai2_sfl_window_info_layout().placement_mask;
        }
        // Publish the placement bit before ShowWindow sends WM_MOVE/WM_SIZE.
        // SFL's layout code reads this word while deciding whether the new
        // size is the document's normal (restored) rectangle.
        sfl_set_virtual_placement_style(a1(c), predicted);
    }
    c->gpr[0] = recomp::gui::WindowManager::instance().show_window(a1(c), cmd) ? 1ULL : 0ULL;
    if (sfl_decorated_child || sfl_primary) {
        sfl_set_virtual_placement_style(a1(c), static_cast<uint32_t>(wm.get_window_long_ptr_w(a1(c), -16)));
    }
    if (sfl_primary) {
        wm.invalidate_nonclient_hit_cache(a1(c));
        wm.request_nonclient_paint(a1(c), false);
        if (notify_primary_maximize) {
            sfl_glyph_refresh_timer().schedule(a1(c));
        }
        sync_primary_fullscreen_stage2_state();
    }
    if (owned_ui_root) sfl_sync_primary_caption_controls();
}
void u32_UpdateWindow(CPUContext* c) {
    note_api(1, "user32!UpdateWindow");
    const uint64_t hwnd = a1(c);
    if (hwnd != 0) {
        recomp::gui::WindowManager::instance().send_message(hwnd, recomp::gui::kWmPaint, 0ULL, 0LL);
    }
    c->gpr[0] = 1ULL;
}
void u32_RedrawWindow(CPUContext* c) {
    note_api(1, "user32!RedrawWindow");
    auto& wm = recomp::gui::WindowManager::instance();
    wm.redraw_window(a1(c), ptr_of<const recomp::gui::WinRect>(a2(c)), static_cast<uint32_t>(a4(c)));
    if (a1(c) != 0 && a1(c) == tel().primary_hwnd.load(std::memory_order_relaxed)) {
        sync_primary_fullscreen_stage2_state();
    }
    c->gpr[0] = 1ULL;
}
void u32_InvalidateRgn(CPUContext* c) {
    note_api(1, "user32!InvalidateRgn");
    recomp::gui::WindowManager::instance().invalidate_rect(a1(c), nullptr);
    c->gpr[0] = 1ULL;
}
void u32_MoveWindow(CPUContext* c) {
    note_api(1, "user32!MoveWindow");
    c->gpr[0] = recomp::gui::WindowManager::instance().move_window(
        a1(c), static_cast<int32_t>(a2(c)), static_cast<int32_t>(a3(c)),
        static_cast<int32_t>(a4(c)), static_cast<int32_t>(a5(c)), a6(c) != 0) ? 1ULL : 0ULL;
    if (a1(c) != 0 && a1(c) == tel().primary_hwnd.load(std::memory_order_relaxed)) {
        sync_primary_fullscreen_stage2_state();
    }
}
struct DeferredWindowPosEntry {
    uint64_t hwnd = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t cx = 0;
    int32_t cy = 0;
    uint32_t flags = 0;
};
static constexpr size_t kMaxActiveDeferBatches = 64;
static constexpr size_t kMaxDeferredEntriesPerBatch = 1024;
static std::mutex g_defer_pos_mu;
static uint64_t g_next_hdwp = 0x33000100ULL;
static std::unordered_map<uint64_t, std::vector<DeferredWindowPosEntry>> g_defer_batches;

void u32_SetWindowPos(CPUContext* c) {
    note_api(1, "user32!SetWindowPos");
    auto& wm = recomp::gui::WindowManager::instance();
    const uint64_t hwnd = a1(c);
    int32_t x = static_cast<int32_t>(a3(c));
    int32_t y = static_cast<int32_t>(a4(c));
    int32_t cx = static_cast<int32_t>(a5(c));
    int32_t cy = static_cast<int32_t>(a6(c));
    uint32_t flags = static_cast<uint32_t>(a7(c));
    if (hwnd == tel().file_browser_hwnd.load(std::memory_order_acquire) && flags == 0x16u &&
        !tel().file_browser_default_rect_applied.exchange(true, std::memory_order_acq_rel)) {
        const auto rect = recomp::host::sai2_file_browser_default_rect(
            wm.get_system_metrics(recomp::gui::kSmCxScreen),
            wm.get_system_metrics(recomp::gui::kSmCyScreen), cx, cy);
        if (rect.width > 0 && rect.height > 0) {
            x = rect.x;
            y = rect.y;
            cx = rect.width;
            cy = rect.height;
            flags &= ~0x0002u /*SWP_NOMOVE*/;
        }
    }
    if (hwnd != 0 && (flags & 0x0001u /*SWP_NOSIZE*/) == 0) {
        if (cx == 0 && cy == 0) {
            recomp::gui::WinRect before{};
            if (wm.get_window_rect(hwnd, &before)) {
                const int32_t before_w = before.right - before.left;
                const int32_t before_h = before.bottom - before.top;
                if (before_w > 0 && before_h > 0) {
                    std::lock_guard<std::mutex> lk(g_window_policy_mu);
                    g_float_panel_dock_sizes[hwnd] = FloatPanelDockSize{before_w, before_h};
                }
            }
        } else {
            std::lock_guard<std::mutex> lk(g_window_policy_mu);
            g_float_panel_dock_sizes.erase(hwnd);
        }
    }
    if (hwnd != 0 && (flags & 0x0002u /*SWP_NOMOVE*/) == 0 && (x != 0 || y != 0)) {
        std::lock_guard<std::mutex> lk(g_window_policy_mu);
        g_pending_default_center.erase(hwnd);
    }
    const uint32_t window_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(hwnd, -16));
    const bool owned_floating_root =
        hwnd != 0 && (window_style & recomp::win32::kWsChild) == 0 &&
        (window_style & recomp::win32::kWsClipChildren) != 0 &&
        wm.get_parent(hwnd) == tel().primary_hwnd.load(std::memory_order_relaxed);
    bool centered_floating_root = false;
    if (owned_floating_root && cx > 0 && cy > 0 && (flags & 0x0002u /*SWP_NOMOVE*/) != 0) {
        bool should_center = false;
        {
            std::lock_guard<std::mutex> lk(g_window_policy_mu);
            should_center = g_pending_default_center.erase(hwnd) > 0;
        }
        recomp::gui::WinRect current{};
        if (should_center && wm.get_window_rect_local(hwnd, &current) && current.left == 0 && current.top == 0) {
            const auto centered = recomp::host::sai2_centered_default_rect(
                wm.get_system_metrics(recomp::gui::kSmCxScreen),
                wm.get_system_metrics(recomp::gui::kSmCyScreen), cx, cy);
            if (centered.width > 0 && centered.height > 0) {
                x = centered.x;
                y = centered.y;
                flags &= ~0x0002u /*SWP_NOMOVE*/;
                centered_floating_root = true;
            }
        }
    }
    c->gpr[0] = wm.set_window_pos(hwnd, x, y, cx, cy, flags) ? 1ULL : 0ULL;
    if (hwnd != 0 && hwnd == tel().primary_hwnd.load(std::memory_order_relaxed) &&
        flags == 0x3fu /*NOSIZE|NOMOVE|NOZORDER|NOACTIVATE|FRAMECHANGED*/) {
        // SAI emits this exact owner-reframe call during modal enable/disable.
        // Do not touch caption state for ordinary layout/drag SetWindowPos:
        // splitter drags resize recursively and need their saved maximize
        // placement uninterrupted.
        sfl_sync_primary_caption_controls();
    }
    if (hwnd != 0 && hwnd == tel().primary_hwnd.load(std::memory_order_relaxed)) {
        sync_primary_fullscreen_stage2_state();
    }
    if (centered_floating_root) {
        for (const auto& visible : wm.get_visible_windows_in_z_order()) {
            wm.invalidate_rect(visible.hwnd, nullptr);
        }
    }
}
void u32_BeginDeferWindowPos(CPUContext* c) {
    note_api(1, "user32!BeginDeferWindowPos");
    std::lock_guard<std::mutex> lk(g_defer_pos_mu);
    while (g_defer_batches.size() >= kMaxActiveDeferBatches) {
        auto oldest = g_defer_batches.begin();
        for (auto it = g_defer_batches.begin(); it != g_defer_batches.end(); ++it) {
            if (it->first < oldest->first) oldest = it;
        }
        g_defer_batches.erase(oldest);
    }
    const uint64_t hdwp = g_next_hdwp;
    g_next_hdwp += 0x10ULL;
    g_defer_batches[hdwp].reserve(std::min<int32_t>(std::max<int32_t>(1, static_cast<int32_t>(a1(c))), 128));
    c->gpr[0] = hdwp;
}
void u32_DeferWindowPos(CPUContext* c) {
    note_api(1, "user32!DeferWindowPos");
    const uint64_t hdwp = a1(c);
    DeferredWindowPosEntry entry{};
    entry.hwnd = a2(c);
    entry.x = static_cast<int32_t>(a4(c));
    entry.y = static_cast<int32_t>(a5(c));
    entry.cx = static_cast<int32_t>(a6(c));
    entry.cy = static_cast<int32_t>(a7(c));
    entry.flags = static_cast<uint32_t>(a8(c));
    std::lock_guard<std::mutex> lk(g_defer_pos_mu);
    auto it = g_defer_batches.find(hdwp);
    if (it == g_defer_batches.end()) {
        c->gpr[0] = 0ULL;
        return;
    }
    if (entry.hwnd == 0) {
        c->gpr[0] = hdwp;
        return;
    }
    if (it->second.size() >= kMaxDeferredEntriesPerBatch) {
        g_defer_batches.erase(it);
        c->gpr[0] = 0ULL;
        return;
    }
    it->second.push_back(entry);
    c->gpr[0] = hdwp;
}
void u32_EndDeferWindowPos(CPUContext* c) {
    note_api(1, "user32!EndDeferWindowPos");
    const uint64_t hdwp = a1(c);
    std::vector<DeferredWindowPosEntry> batch;
    {
        std::lock_guard<std::mutex> lk(g_defer_pos_mu);
        auto it = g_defer_batches.find(hdwp);
        if (it == g_defer_batches.end()) {
            c->gpr[0] = 0ULL;
            return;
        }
        batch = std::move(it->second);
        g_defer_batches.erase(it);
    }
    auto& wm = recomp::gui::WindowManager::instance();
    std::vector<recomp::gui::WindowManager::DeferredWindowPosItem> items;
    items.reserve(batch.size());
    for (const auto& e : batch) {
        items.push_back({e.hwnd, e.x, e.y, e.cx, e.cy, e.flags});
    }
    wm.apply_deferred_window_pos(items);
    c->gpr[0] = 1ULL;
}
void u32_IsWindowVisible(CPUContext* c) {
    note_api(1, "user32!IsWindowVisible");
    c->gpr[0] = recomp::gui::WindowManager::instance().is_window_visible(a1(c)) ? 1ULL : 0ULL;
}
void u32_IsZoomed(CPUContext* c) {
    note_api(1, "user32!IsZoomed");
    const int64_t style = recomp::gui::WindowManager::instance().get_window_long_ptr_w(
        a1(c), recomp::gui::kGwlStyle);
    c->gpr[0] = (static_cast<uint32_t>(style) & recomp::win32::kWsMaximize) != 0 ? 1ULL : 0ULL;
}
void u32_IsIconic(CPUContext* c) {
    note_api(1, "user32!IsIconic");
    const int64_t style = recomp::gui::WindowManager::instance().get_window_long_ptr_w(
        a1(c), recomp::gui::kGwlStyle);
    c->gpr[0] = (static_cast<uint32_t>(style) & recomp::win32::kWsMinimize) != 0 ? 1ULL : 0ULL;
}
void u32_GetParent(CPUContext* c) {
    note_api(1, "user32!GetParent");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_parent(a1(c));
}
void u32_SetParent(CPUContext* c) {
    note_api(1, "user32!SetParent");
    const uint64_t hwnd = a1(c);
    const uint64_t new_parent = a2(c);
    auto& wm = recomp::gui::WindowManager::instance();
    const uint64_t old_parent_result = wm.set_parent(hwnd, new_parent);
    if (old_parent_result != new_parent) {
        FloatPanelDockSize saved_size{};
        bool has_saved_size = false;
        {
            std::lock_guard<std::mutex> lk(g_window_policy_mu);
            const auto saved = g_float_panel_dock_sizes.find(hwnd);
            if (saved != g_float_panel_dock_sizes.end()) {
                saved_size = saved->second;
                has_saved_size = true;
                g_float_panel_dock_sizes.erase(saved);
            }
        }
        bool resized_into_frame = false;
        if (has_saved_size && new_parent != 0 &&
            new_parent != tel().primary_hwnd.load(std::memory_order_relaxed)) {
            const auto root_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(new_parent, -16));
            recomp::gui::WinRect root{};
            wm.get_window_rect(new_parent, &root);
            const int32_t root_w = root.right - root.left;
            const int32_t root_h = root.bottom - root.top;
            // SAI's panel separation creates a 140x26 (DPI-scaled, e.g. 280x52
            // at 200%) sflRootWindow frame in WM_CREATE, shrinks the docked child
            // to zero and reparents it. Resize the new floating frame first so
            // the reparented child gets valid client bounds on its very first
            // WM_WINDOWPOSCHANGED.
            if ((root_style & recomp::win32::kWsChild) == 0 &&
                is_sfl_placeholder_frame_size(root_w, root_h) &&
                wm.get_parent(new_parent) == tel().primary_hwnd.load(std::memory_order_relaxed)) {
                const auto centered = recomp::host::sai2_centered_default_rect(
                    wm.get_system_metrics(recomp::gui::kSmCxScreen),
                    wm.get_system_metrics(recomp::gui::kSmCyScreen),
                    saved_size.width, saved_size.height);
                if (centered.width > 0 && centered.height > 0) {
                    {
                        std::lock_guard<std::mutex> lk(g_window_policy_mu);
                        g_pending_default_center.erase(new_parent);
                    }
                    wm.set_window_pos(new_parent, centered.x, centered.y,
                                      centered.width, centered.height, 0x14u);
                    recomp::gui::WinRect client{};
                    if (wm.get_client_rect(new_parent, &client)) {
                        const int32_t cw = client.right - client.left;
                        const int32_t ch = client.bottom - client.top;
                        if (cw > 0 && ch > 0) {
                            wm.set_window_pos(hwnd, 0, 0, cw, ch, 0x14u);
                            resized_into_frame = true;
                        }
                    }
                }
            }
        }
        if (!resized_into_frame) {
            // Native SetParent sends WM_WINDOWPOSCHANGED so the new parent can
            // lay out the reparented child.
            wm.set_window_pos(hwnd, 0, 0, 0, 0, 0x17u /*NOMOVE|NOSIZE|NOZORDER|NOACTIVATE*/);
        }
    }
    if (old_parent_result != new_parent) {
        // Reparenting a dock pane tears down the old dock layout. SAI's status
        // sync repaints the moved pane but leaves the document's old black
        // backing until the next pointer event. Invalidate all visible windows
        // now so the first idle paint restores the canvas immediately.
        for (const auto& visible : wm.get_visible_windows_in_z_order()) {
            wm.invalidate_rect(visible.hwnd, nullptr);
        }
    }
    c->gpr[0] = old_parent_result;
}
void u32_IsChild(CPUContext* c) {
    note_api(1, "user32!IsChild");
    c->gpr[0] = recomp::gui::WindowManager::instance().is_child(a1(c), a2(c)) ? 1ULL : 0ULL;
}
void u32_GetAncestor(CPUContext* c) {
    note_api(1, "user32!GetAncestor");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_ancestor(a1(c), static_cast<uint32_t>(a2(c)));
}
void u32_GetClassLongPtrW(CPUContext* c) {
    note_api(1, "user32!GetClassLongPtrW");
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().get_class_long_ptr_w(
        a1(c), static_cast<int32_t>(a2(c))));
}
void u32_EnumChildWindows(CPUContext* c) {
    note_api(1, "user32!EnumChildWindows");
    const uint64_t cb = a2(c);
    const uint64_t lp = a3(c);
    if (cb) {
        const auto kids = recomp::gui::WindowManager::instance().get_descendant_windows(a1(c));
        for (uint64_t ch : kids) {
            if (call_guest_from_host(cb, ch, lp, 0, 0) == 0) break;
        }
    }
    c->gpr[0] = 1ULL;
}
void u32_EnumThreadWindows(CPUContext* c) {
    note_api(1, "user32!EnumThreadWindows");
    const uint64_t cb = a2(c);
    const uint64_t lp = a3(c);
    if (cb) {
        const auto wins = recomp::gui::WindowManager::instance().get_thread_windows(static_cast<uint32_t>(a1(c)));
        for (uint64_t w : wins) {
            if (call_guest_from_host(cb, w, lp, 0, 0) == 0) break;
        }
    }
    c->gpr[0] = 1ULL;
}
void u32_GetClientRect(CPUContext* c) {
    note_api(1, "user32!GetClientRect");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_client_rect(a1(c), ptr_of<recomp::gui::WinRect>(a2(c))) ? 1ULL : 0ULL;
}
void u32_GetWindowRect(CPUContext* c) {
    note_api(1, "user32!GetWindowRect");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_window_rect(a1(c), ptr_of<recomp::gui::WinRect>(a2(c))) ? 1ULL : 0ULL;
}
void u32_AdjustWindowRectEx(CPUContext* c) { note_api(1, "user32!AdjustWindowRectEx"); c->gpr[0] = 1ULL; }
void u32_AdjustWindowRectExForDpi(CPUContext* c) {
    note_api(1, "user32!AdjustWindowRectExForDpi");
    // Window geometry is already expressed in physical guest pixels and
    // non-client insets are produced by SAI's WM_NCCALCSIZE path. Keep the
    // rect semantics of AdjustWindowRectEx here, but report success so SAI2's
    // per-monitor-DPI feature probe can proceed to GetDpiForMonitor.
    c->gpr[0] = 1ULL;
}
void u32_ClientToScreen(CPUContext* c) {
    note_api(1, "user32!ClientToScreen");
    auto* pt = ptr_of<int32_t>(a2(c));
    int32_t sx = 0, sy = 0;
    if (pt && recomp::gui::WindowManager::instance().client_to_screen_coords(
                  a1(c), pt[0], pt[1], &sx, &sy)) {
        pt[0] = sx;
        pt[1] = sy;
    }
    c->gpr[0] = 1ULL;
}
void u32_ScreenToClient(CPUContext* c) {
    note_api(1, "user32!ScreenToClient");
    auto* pt = ptr_of<int32_t>(a2(c));
    int32_t cx = 0, cy = 0;
    if (pt && recomp::gui::WindowManager::instance().screen_to_client_coords(
                  a1(c), pt[0], pt[1], &cx, &cy)) {
        pt[0] = cx;
        pt[1] = cy;
    }
    c->gpr[0] = 1ULL;
}
void u32_MapWindowPoints(CPUContext* c) {
    note_api(1, "user32!MapWindowPoints");
    auto& wm = recomp::gui::WindowManager::instance();
    int32_t from_x = 0, from_y = 0, to_x = 0, to_y = 0;
    // NULL/HWND_DESKTOP are screen coordinates. Non-null windows are mapped
    // from their client origin (including nested SFL panes' WM_NCCALCSIZE
    // inset), not from their outer GetWindowRect corner.
    if (a1(c)) wm.client_to_screen_coords(a1(c), 0, 0, &from_x, &from_y);
    if (a2(c)) wm.client_to_screen_coords(a2(c), 0, 0, &to_x, &to_y);
    const int32_t dx = from_x - to_x;
    const int32_t dy = from_y - to_y;
    auto* pts = ptr_of<int32_t>(a3(c));
    const uint32_t cnt = static_cast<uint32_t>(a4(c));
    if (pts) {
        for (uint32_t i = 0; i < cnt; ++i) {
            pts[i * 2] += dx;
            pts[i * 2 + 1] += dy;
        }
    }
    c->gpr[0] = (static_cast<uint64_t>(static_cast<uint16_t>(dy)) << 16) | static_cast<uint16_t>(dx);
}
void u32_GetWindowPlacement(CPUContext* c) {
    note_api(1, "user32!GetWindowPlacement");
    auto* p = ptr_of<uint8_t>(a2(c));
    if (p) {
        std::memset(p, 0, 44u);
        uint32_t len = 44u, show = 1u;
        recomp::gui::WinRect normal{};
        recomp::gui::WindowManager::instance().get_window_placement(a1(c), &show, &normal);
        std::memcpy(p + 0, &len, 4);
        std::memcpy(p + 8, &show, 4);
        std::memcpy(p + 28, &normal, 16);
    }
    c->gpr[0] = 1ULL;
}
void u32_SetWindowPlacement(CPUContext* c) { note_api(1, "user32!SetWindowPlacement"); c->gpr[0] = 1ULL; }
void u32_GetWindowLongPtrW(CPUContext* c) {
    note_api(1, "user32!GetWindowLongPtrW");
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().get_window_long_ptr_w(
        a1(c), static_cast<int32_t>(a2(c))));
}
void u32_SetWindowLongPtrW(CPUContext* c) {
    note_api(1, "user32!SetWindowLongPtrW");
    uint64_t effective = static_cast<uint64_t>(static_cast<int64_t>(a3(c)));
    bool sfl_decorated_child = false;
    bool sfl_primary = false;
    if (static_cast<int32_t>(a2(c)) == -16 /*GWL_STYLE*/) {
        const uint32_t old_style = static_cast<uint32_t>(
            recomp::gui::WindowManager::instance().get_window_long_ptr_w(a1(c), -16));
        sfl_decorated_child = (old_style & recomp::win32::kWsChild) != 0 &&
                              (old_style & kSflCaptionBits) == kSflCaptionBits;
        sfl_primary = a1(c) == tel().primary_hwnd.load(std::memory_order_relaxed);
    }
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().set_window_long_ptr_w(
        a1(c), static_cast<int32_t>(a2(c)), static_cast<int64_t>(effective)));
    if (sfl_decorated_child || sfl_primary) {
        // Keep WS_MAXIMIZE/WS_MINIMIZE coherent in both the OS style and
        // SFL's virtual style word used by layout/non-client rendering.
        // Caption visibility is intentionally left to SFL's native state:
        // maximizing a document enters its exclusive canvas view (no title bar).
        sfl_set_virtual_placement_style(a1(c), static_cast<uint32_t>(effective));
        if (sfl_primary) {
            auto& wm = recomp::gui::WindowManager::instance();
            wm.invalidate_nonclient_hit_cache(a1(c));
            wm.request_nonclient_paint(a1(c), false);
        }
    }
}
void u32_GetMessageW(CPUContext* c) {
    note_api(1, "user32!GetMessageW");
    static std::atomic<uint32_t> s_gm_logs{0};
    if (s_gm_logs.fetch_add(1, std::memory_order_relaxed) < 8u) {
        SAI2_LOGW("GetMessageW(filter_hwnd=0x%llx, min=0x%x, max=0x%x)\n",
                  static_cast<unsigned long long>(a2(c)), static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a4(c)));
    }
    auto* msg = ptr_of<recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = static_cast<uint64_t>(-1LL); return; }
    recomp::gui::WindowManager::instance().fetch_message(
        msg, a2(c), static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a4(c)), true, true);
    apply_pending_primary_desktop_resize();
    if (recomp::wintab::StylusSlotOverride::instance().apply_if_needed()) {
        const auto state = recomp::wintab::StylusSlotOverride::instance().snapshot();
        SAI2_LOGI("StylusSlotOverride supported=%d enabled=%d applied=%d backup=%d bid=%u ref=0x%x slots=[%u/%u,%u/%u,%u/%u]",
                  state.supported ? 1 : 0, state.enabled ? 1 : 0, state.applied ? 1 : 0,
                  state.has_backup ? 1 : 0,
                  state.eraser_bid, state.eraser_ref, state.current[0], state.current[1],
                  state.current[2], state.current[3], state.current[4], state.current[5]);
    }
    c->gpr[0] = (msg->message == recomp::gui::kWmQuit) ? 0ULL : 1ULL;
}
void u32_PeekMessageW(CPUContext* c) {
    note_api(1, "user32!PeekMessageW");
    auto* msg = ptr_of<recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = 0; return; }
    const bool remove_m = (a5(c) & 1u /*PM_REMOVE*/) != 0;
    const bool got = recomp::gui::WindowManager::instance().fetch_message(
        msg, a2(c), static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a4(c)), false, remove_m);
    apply_pending_primary_desktop_resize();
    c->gpr[0] = got ? 1ULL : 0ULL;
    if (got && recomp::wintab::StylusSlotOverride::instance().apply_if_needed()) {
        const auto state = recomp::wintab::StylusSlotOverride::instance().snapshot();
        SAI2_LOGI("StylusSlotOverride supported=%d enabled=%d applied=%d backup=%d bid=%u ref=0x%x slots=[%u/%u,%u/%u,%u/%u]",
                  state.supported ? 1 : 0, state.enabled ? 1 : 0, state.applied ? 1 : 0,
                  state.has_backup ? 1 : 0,
                  state.eraser_bid, state.eraser_ref, state.current[0], state.current[1],
                  state.current[2], state.current[3], state.current[4], state.current[5]);
    }
}
void u32_WaitMessage(CPUContext* c) {
    note_api(1, "user32!WaitMessage");
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    c->gpr[0] = 1ULL;
}
void u32_TranslateMessage(CPUContext* c) {
    note_api(1, "user32!TranslateMessage");
    const auto* msg = ptr_of<const recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = 0ULL; return; }
    c->gpr[0] = recomp::gui::WindowManager::instance().translate_message(*msg) ? 1ULL : 0ULL;
}
void u32_DispatchMessageW(CPUContext* c) {
    note_api(1, "user32!DispatchMessageW");
    const auto* msg = ptr_of<const recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = 0; return; }
    tel().msgs_dispatched.fetch_add(1, std::memory_order_relaxed);
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().dispatch_message(*msg));
}
void u32_SendMessageW(CPUContext* c) {
    note_api(1, "user32!SendMessageW");
    const uint64_t hwnd = a1(c);
    const uint32_t msg = static_cast<uint32_t>(a2(c));
    const uint64_t wp = a3(c);
    const int64_t lp = static_cast<int64_t>(a4(c));
    if (try_dispatch_host_menu_command(msg, wp, lp)) {
        c->gpr[0] = 0ULL;
        return;
    }
    const int64_t res = recomp::gui::WindowManager::instance().send_message(hwnd, msg, wp, lp);
    // call_guest_from_host shares t_current_ctx and may clobber volatile R8/R9
    // during Guest WndProc execution, so use the captured wp rather than a3(c).
    if (msg == recomp::gui::kWmInitMenuPopup && wp != 0) {
        sync_sai2_other_host_menu(wp, /*force_resync=*/true);
    }
    c->gpr[0] = static_cast<uint64_t>(res);
}
void u32_PostMessageW(CPUContext* c) {
    note_api(1, "user32!PostMessageW");
    const uint32_t msg = static_cast<uint32_t>(a2(c));
    if (try_dispatch_host_menu_command(msg, a3(c), static_cast<int64_t>(a4(c)))) {
        c->gpr[0] = 1ULL;
        return;
    }
    c->gpr[0] = recomp::gui::WindowManager::instance().post_message_hwnd(
        a1(c), msg, a3(c), static_cast<int64_t>(a4(c))) ? 1ULL : 0ULL;
}
void u32_PostThreadMessageW(CPUContext* c) {
    note_api(1, "user32!PostThreadMessageW");
    recomp::gui::WinMsg64 m{};
    m.message = static_cast<uint32_t>(a2(c));
    m.wParam = a3(c);
    m.lParam = static_cast<int64_t>(a4(c));
    recomp::gui::WindowManager::instance().post_message(static_cast<uint32_t>(a1(c)), m);
    c->gpr[0] = 1ULL;
}
void u32_PostQuitMessage(CPUContext* c) {
    note_api(1, "user32!PostQuitMessage");
    recomp::gui::WindowManager::instance().post_quit_message(static_cast<int32_t>(a1(c)));
    c->gpr[0] = 0ULL;
}
void u32_DefWindowProcW(CPUContext* c) {
    note_api(1, "user32!DefWindowProcW");
    auto& wm = recomp::gui::WindowManager::instance();
    const uint32_t msg = static_cast<uint32_t>(a2(c));
    const bool primary = a1(c) == tel().primary_hwnd.load(std::memory_order_relaxed);
    const uint32_t sc = static_cast<uint32_t>(a3(c)) & 0xFFF0u;
    if (primary && msg == recomp::gui::kWmSysCommand &&
        !recomp::host::allows_primary_caption_actions(recomp::host::host_presentation_mode()) &&
        (sc == recomp::win32::kScMinimize || sc == recomp::win32::kScRestore)) {
        // The fullscreen HUD does not expose desktop caption actions. Keep the
        // fixed presentation even if a keyboard or Guest shortcut asks for it.
        // SFL's WM_SYSCOMMAND handler clears WININFO+0xe2 before forwarding
        // SC_RESTORE, so refresh the fullscreen tracker before returning.
        sync_primary_fullscreen_stage2_state();
        c->gpr[0] = 0;
        return;
    }
    c->gpr[0] = static_cast<uint64_t>(wm.def_window_proc_w(
        a1(c), msg, a3(c), static_cast<int64_t>(a4(c))));
    if (msg == recomp::gui::kWmSysCommand && primary) {
        if (sc == recomp::win32::kScMinimize || sc == recomp::win32::kScMaximize ||
            sc == recomp::win32::kScRestore) {
            sfl_set_virtual_placement_style(
                a1(c), static_cast<uint32_t>(wm.get_window_long_ptr_w(a1(c), -16)));
            wm.invalidate_nonclient_hit_cache(a1(c));
            wm.request_nonclient_paint(a1(c), false);
            sync_primary_fullscreen_stage2_state();
        }
    }
}
void u32_GetMessageExtraInfo(CPUContext* c) { note_api(1, "user32!GetMessageExtraInfo"); c->gpr[0] = recomp::gui::hle_GetMessageExtraInfo(); }
void u32_GetPointerType(CPUContext* c) {
    note_api(1, "user32!GetPointerType");
    auto* out = ptr_of<uint32_t>(a2(c));
    uint32_t type = 0;
    const bool ok = out && recomp::input::PointerInputManager::instance().pointer_type(
                               static_cast<uint32_t>(a1(c)), type);
    if (ok) *out = type;
    c->gpr[0] = ok ? 1ULL : 0ULL;
}
void u32_GetPointerInfo(CPUContext* c) {
    note_api(1, "user32!GetPointerInfo");
    auto* out = ptr_of<recomp::input::PointerInfoData>(a2(c));
    recomp::input::PointerInfoData info{};
    const bool ok = out && recomp::input::PointerInputManager::instance().pointer_info(
                               static_cast<uint32_t>(a1(c)), info);
    if (ok) *out = info;
    c->gpr[0] = ok ? 1ULL : 0ULL;
}
void u32_GetPointerPenInfo(CPUContext* c) {
    note_api(1, "user32!GetPointerPenInfo");
    auto* out = ptr_of<recomp::input::PointerPenInfoData>(a2(c));
    recomp::input::PointerPenInfoData info{};
    const bool ok = out && recomp::input::PointerInputManager::instance().pen_info(
                               static_cast<uint32_t>(a1(c)), info);
    if (ok) *out = info;
    c->gpr[0] = ok ? 1ULL : 0ULL;
}
void u32_GetPointerInfoHistory(CPUContext* c) {
    note_api(1, "user32!GetPointerInfoHistory");
    auto& pm = recomp::input::PointerInputManager::instance();
    const uint32_t id = static_cast<uint32_t>(a1(c));
    auto* count = ptr_of<uint32_t>(a2(c));
    auto* out = ptr_of<recomp::input::PointerInfoData>(a3(c));
    const uint32_t available = pm.history_available(id);
    if (!count || available == 0) {
        c->gpr[0] = 0;
        return;
    }
    const uint32_t requested = *count;
    if (!out) {
        *count = available;
        c->gpr[0] = 1;
        return;
    }
    const uint32_t got = pm.pointer_info_history(id, std::min(requested, available), out);
    *count = got;
    c->gpr[0] = got > 0 ? 1ULL : 0ULL;
}
void u32_GetPointerPenInfoHistory(CPUContext* c) {
    note_api(1, "user32!GetPointerPenInfoHistory");
    auto& pm = recomp::input::PointerInputManager::instance();
    const uint32_t id = static_cast<uint32_t>(a1(c));
    auto* count = ptr_of<uint32_t>(a2(c));
    auto* out = ptr_of<recomp::input::PointerPenInfoData>(a3(c));
    const uint32_t available = pm.history_available(id);
    if (!count || available == 0) {
        c->gpr[0] = 0;
        return;
    }
    const uint32_t requested = *count;
    if (!out) {
        *count = available;
        c->gpr[0] = 1;
        return;
    }
    const uint32_t got = pm.pen_info_history(id, std::min(requested, available), out);
    *count = got;
    c->gpr[0] = got > 0 ? 1ULL : 0ULL;
}
void u32_GetPointerDeviceRects(CPUContext* c) {
    note_api(1, "user32!GetPointerDeviceRects");
    auto& wm = recomp::gui::WindowManager::instance();
    auto* device_rect = ptr_of<recomp::gui::WinRect>(a2(c));
    auto* display_rect = ptr_of<recomp::gui::WinRect>(a3(c));
    if (!device_rect || !display_rect) {
        c->gpr[0] = 0;
        return;
    }
    if (a1(c) != recomp::input::kFakePenDevice) {
        c->gpr[0] = 0;
        return;
    }
    const int32_t w = wm.get_system_metrics(recomp::gui::kSmCxScreen);
    const int32_t h = wm.get_system_metrics(recomp::gui::kSmCyScreen);
    *device_rect = recomp::gui::WinRect{0, 0, w, h};
    *display_rect = recomp::gui::WinRect{0, 0, w, h};
    c->gpr[0] = 1;
}
void u32_GetPointerDeviceProperties(CPUContext* c) {
    note_api(1, "user32!GetPointerDeviceProperties");
    auto* count = ptr_of<uint32_t>(a2(c));
    if (!count) {
        c->gpr[0] = 0;
        return;
    }
    // No optional raw-device properties are advertised; callers fall back to
    // the standard 0..1024 POINTER_PEN_INFO.pressure range.
    *count = 0;
    c->gpr[0] = 1;
}
void u32_GetRawPointerDeviceData(CPUContext* c) {
    note_api(1, "user32!GetRawPointerDeviceData");
    c->gpr[0] = 0;
}
void u32_BeginPaint(CPUContext* c) {
    note_api(1, "user32!BeginPaint");
    c->gpr[0] = recomp::gui::GdiManager::instance().begin_paint(a1(c), ptr_of<recomp::gui::PaintStruct64>(a2(c)));
}
void u32_EndPaint(CPUContext* c) {
    note_api(1, "user32!EndPaint");
    c->gpr[0] = recomp::gui::GdiManager::instance().end_paint(a1(c), ptr_of<const recomp::gui::PaintStruct64>(a2(c))) ? 1ULL : 0ULL;
}
void u32_GetDC(CPUContext* c) { note_api(1, "user32!GetDC"); c->gpr[0] = recomp::gui::GdiManager::instance().get_dc(a1(c)); }
void u32_GetWindowDC(CPUContext* c) { note_api(1, "user32!GetWindowDC"); c->gpr[0] = recomp::gui::GdiManager::instance().get_window_dc(a1(c)); }
void u32_ReleaseDC(CPUContext* c) { note_api(1, "user32!ReleaseDC"); c->gpr[0] = recomp::gui::GdiManager::instance().release_dc(a1(c), a2(c)) ? 1ULL : 0ULL; }
void u32_FillRect(CPUContext* c) {
    note_api(1, "user32!FillRect");
    if (!a2(c)) { c->gpr[0] = 0; return; }
    c->gpr[0] = recomp::gui::GdiManager::instance().fill_rect(a1(c), *ptr_of<const recomp::gui::WinRect>(a2(c)), a3(c)) ? 1ULL : 0ULL;
}
void u32_FrameRect(CPUContext* c) { note_api(1, "user32!FrameRect"); c->gpr[0] = 1ULL; }
void u32_DrawTextW(CPUContext* c) {
    note_api(1, "user32!DrawTextW");
    const auto* txt = ptr_of<const char16_t>(a2(c));
    int32_t cnt = static_cast<int32_t>(a3(c));
    auto* r = ptr_of<recomp::gui::WinRect>(a4(c));
    const uint32_t fmt = static_cast<uint32_t>(a5(c));
    if (!txt) { c->gpr[0] = 0; return; }
    if (cnt < 0) cnt = static_cast<int32_t>(u16_len(txt));
    // DrawText prefix processing. Localized menus such as "窗口(&W)" keep
    // the visible punctuation and underline the nearest ASCII letter.
    auto prefix = recomp::gui::decode_draw_text_prefix(
        txt, cnt, (fmt & 0x0800u /*DT_NOPREFIX*/) == 0u);
    txt = prefix.text.data();
    cnt = static_cast<int32_t>(prefix.text.size());
    const auto& underline_mask = prefix.underline;
    auto& gdi = recomp::gui::GdiManager::instance();
    int32_t full_cx = 0, cy = 16;
    gdi.get_text_extent_point32_w(a1(c), txt, cnt, &full_cx, &cy);
    if (!r) { c->gpr[0] = static_cast<uint32_t>(cy); return; }
    auto measure = [&](const char16_t* p, int32_t n) {
        int32_t w = 0, h = cy;
        gdi.get_text_extent_point32_w(a1(c), p, n, &w, &h);
        return w;
    };
    const bool single_line = (fmt & 0x0020u /*DT_SINGLELINE*/) != 0;
    const bool word_break = !single_line && (fmt & 0x0010u /*DT_WORDBREAK*/) != 0;
    const int32_t avail_w = std::max<int32_t>(1, r->right - r->left);
    std::vector<std::pair<size_t, size_t>> lines;
    size_t start = 0;
    while (start < static_cast<size_t>(cnt)) {
        size_t end = start;
        while (end < static_cast<size_t>(cnt) && txt[end] != u'\n' && txt[end] != u'\r') ++end;
        if (!word_break) {
            lines.emplace_back(start, end - start);
        } else {
            size_t pos = start;
            if (pos == end) lines.emplace_back(pos, 0);
            while (pos < end) {
                const int32_t remain = static_cast<int32_t>(end - pos);
                if (measure(txt + pos, remain) <= avail_w) {
                    lines.emplace_back(pos, remain);
                    break;
                }
                size_t lo = 1, hi = static_cast<size_t>(remain), best = 1;
                while (lo <= hi) {
                    const size_t mid = lo + (hi - lo) / 2;
                    if (measure(txt + pos, static_cast<int32_t>(mid)) <= avail_w) {
                        best = mid; lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                size_t brk = pos + best;
                // Prefer breaking after the preceding whole word, never inside it.
                if (brk < end && txt[brk] != u' ' && txt[brk] != u'\t') {
                    size_t back = brk;
                    while (back > pos && txt[back - 1] != u' ' && txt[back - 1] != u'\t') --back;
                    if (back > pos) brk = back;
                }
                size_t len = brk - pos;
                while (len > 0 && (txt[pos + len - 1] == u' ' || txt[pos + len - 1] == u'\t')) --len;
                lines.emplace_back(pos, len);
                pos = brk;
                while (pos < end && (txt[pos] == u' ' || txt[pos] == u'\t')) ++pos;
            }
        }
        if (end >= static_cast<size_t>(cnt)) break;
        start = end + 1;
        if (txt[end] == u'\r' && start < static_cast<size_t>(cnt) && txt[start] == u'\n') ++start;
        if (start >= static_cast<size_t>(cnt)) lines.emplace_back(start, 0);
    }
    if (lines.empty()) lines.emplace_back(0, 0);
    int32_t max_w = 0;
    for (const auto& ln : lines) max_w = std::max(max_w, measure(txt + ln.first, static_cast<int32_t>(ln.second)));
    const int32_t total_h = static_cast<int32_t>(lines.size()) * cy;
    const bool calc_rect = (fmt & 0x0400u /*DT_CALCRECT*/) != 0;
    if (calc_rect) {
        r->right = r->left + max_w;
        r->bottom = r->top + total_h;
    } else {
        const uint32_t halign = fmt & 0x0003u;
        const bool no_clip = (fmt & 0x0100u /*DT_NOCLIP*/) != 0;
        int32_t y = r->top;
        for (const auto& ln : lines) {
            if (!no_clip && y >= r->bottom) break; // match Win32 DrawTextW: draw partial lines, clip pixels to rect
            int32_t x = r->left;
            if (halign == 1u) x = r->left + (avail_w - measure(txt + ln.first, static_cast<int32_t>(ln.second))) / 2;
            else if (halign == 2u) x = r->right - measure(txt + ln.first, static_cast<int32_t>(ln.second));
            if (ln.second > 0) {
                const uint8_t* mask = underline_mask.size() == static_cast<size_t>(cnt)
                    ? underline_mask.data() + ln.first : nullptr;
                gdi.ext_text_out_w(a1(c), x, y, txt + ln.first, static_cast<int32_t>(ln.second), nullptr, mask);
            }
            y += cy;
        }
    }
    c->gpr[0] = static_cast<uint32_t>(total_h);
}
void u32_SetTimer(CPUContext* c) {
    note_api(1, "user32!SetTimer");
    c->gpr[0] = recomp::gui::WindowManager::instance().set_timer(a1(c), a2(c), static_cast<uint32_t>(a3(c)), a4(c));
}
void u32_KillTimer(CPUContext* c) {
    note_api(1, "user32!KillTimer");
    c->gpr[0] = recomp::gui::WindowManager::instance().kill_timer(a1(c), a2(c)) ? 1ULL : 0ULL;
}
void u32_SetFocus(CPUContext* c) { note_api(1, "user32!SetFocus"); c->gpr[0] = recomp::gui::WindowManager::instance().set_focus(a1(c)); }
void u32_GetFocus(CPUContext* c) { note_api(1, "user32!GetFocus"); c->gpr[0] = recomp::gui::WindowManager::instance().get_focus(); }
void u32_WindowFromPoint(CPUContext* c) {
    note_api(1, "user32!WindowFromPoint");
    const int32_t x = static_cast<int32_t>(static_cast<uint32_t>(a1(c)));
    const int32_t y = static_cast<int32_t>(static_cast<uint32_t>(a1(c) >> 32));
    c->gpr[0] = recomp::gui::WindowManager::instance().window_from_point(x, y);
}
void u32_ChildWindowFromPointEx(CPUContext* c) {
    note_api(1, "user32!ChildWindowFromPointEx");
    const int32_t lx = static_cast<int32_t>(static_cast<uint32_t>(a2(c)));
    const int32_t ly = static_cast<int32_t>(static_cast<uint32_t>(a2(c) >> 32));
    c->gpr[0] = recomp::gui::WindowManager::instance().child_window_from_point_ex(
        a1(c), lx, ly, static_cast<uint32_t>(a3(c)));
}
void u32_SetCapture(CPUContext* c) { note_api(1, "user32!SetCapture"); c->gpr[0] = recomp::gui::WindowManager::instance().set_capture(a1(c)); }
void u32_GetCapture(CPUContext* c) { note_api(1, "user32!GetCapture"); c->gpr[0] = recomp::gui::WindowManager::instance().get_capture(); }
void u32_ReleaseCapture(CPUContext* c) { note_api(1, "user32!ReleaseCapture"); c->gpr[0] = recomp::gui::WindowManager::instance().release_capture() ? 1ULL : 0ULL; }
void u32_GetDlgItem(CPUContext* c) {
    note_api(1, "user32!GetDlgItem");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_dlg_item(
        a1(c), static_cast<int32_t>(static_cast<uint32_t>(a2(c))));
}
void u32_GetDlgCtrlID(CPUContext* c) {
    note_api(1, "user32!GetDlgCtrlID");
    c->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
        recomp::gui::WindowManager::instance().get_dlg_ctrl_id(a1(c))));
}
void u32_EnableWindow(CPUContext* c) {
    note_api(1, "user32!EnableWindow");
    c->gpr[0] = recomp::gui::WindowManager::instance().enable_window(a1(c), a2(c) != 0) ? 1ULL : 0ULL;
}
void u32_IsWindowEnabled(CPUContext* c) {
    note_api(1, "user32!IsWindowEnabled");
    c->gpr[0] = recomp::gui::WindowManager::instance().is_window_enabled(a1(c)) ? 1ULL : 0ULL;
}
void u32_CreateCaret(CPUContext* c) {
    note_api(1, "user32!CreateCaret");
    recomp::input::ImeBridge::instance().on_create_caret(
        a1(c), static_cast<int32_t>(a3(c)), static_cast<int32_t>(a4(c)));
    c->gpr[0] = 1ULL;
}
void u32_DestroyCaret(CPUContext* c) {
    note_api(1, "user32!DestroyCaret");
    recomp::input::ImeBridge::instance().on_destroy_caret();
    c->gpr[0] = 1ULL;
}
void u32_ShowCaret(CPUContext* c) {
    note_api(1, "user32!ShowCaret");
    recomp::input::ImeBridge::instance().on_show_caret(a1(c));
    c->gpr[0] = 1ULL;
}
void u32_HideCaret(CPUContext* c) {
    note_api(1, "user32!HideCaret");
    recomp::input::ImeBridge::instance().on_hide_caret(a1(c));
    c->gpr[0] = 1ULL;
}
void u32_SetCaretPos(CPUContext* c) {
    note_api(1, "user32!SetCaretPos");
    recomp::input::ImeBridge::instance().set_caret_pos(
        0, static_cast<int32_t>(a1(c)), static_cast<int32_t>(a2(c)), -1);
    c->gpr[0] = 1ULL;
}
void u32_GetKeyState(CPUContext* c) {
    note_api(1, "user32!GetKeyState");
    c->gpr[0] = static_cast<uint16_t>(recomp::input::ImeBridge::instance().get_key_state(static_cast<uint32_t>(a1(c))));
}
void u32_GetAsyncKeyState(CPUContext* c) {
    note_api(1, "user32!GetAsyncKeyState");
    c->gpr[0] = static_cast<uint16_t>(
        recomp::input::ImeBridge::instance().get_async_key_state(static_cast<uint32_t>(a1(c))));
}
void u32_GetKeyboardState(CPUContext* c) {
    note_api(1, "user32!GetKeyboardState");
    auto* out = ptr_of<uint8_t>(a1(c));
    if (!out) { c->gpr[0] = 0ULL; return; }
    recomp::input::ImeBridge::instance().get_keyboard_state(out);
    c->gpr[0] = 1ULL;
}
void u32_GetCursorPos(CPUContext* c) {
    note_api(1, "user32!GetCursorPos");
    if (a1(c)) {
        auto* pt = ptr_of<int32_t>(a1(c));
        recomp::gui::WindowManager::instance().get_cursor_pos(&pt[0], &pt[1]);
    }
    c->gpr[0] = 1ULL;
}
void u32_GetSystemMetrics(CPUContext* c) {
    note_api(1, "user32!GetSystemMetrics");
    const int32_t idx = static_cast<int32_t>(a1(c));
    auto& wm = recomp::gui::WindowManager::instance();
    int32_t res = 0;
    switch (idx) {
    case 0: case 16: case 78: res = wm.get_system_metrics(0); break; // CXSCREEN / CXFULLSCREEN / CXVIRTUALSCREEN
    case 1: case 17: case 79: res = wm.get_system_metrics(1); break; // CYSCREEN / CYFULLSCREEN / CYVIRTUALSCREEN
    case 2: case 3: res = 17; break;                                 // CXVSCROLL / CYHSCROLL
    case 4: res = 28; break;                                         // CYCAPTION
    case 15: res = 20; break;                                        // CYMENU
    case 80: res = 1; break;                                         // CMONITORS
    case 43: res = 3; break;                                         // CMOUSEBUTTONS
    case 94: res = 0xC4; break;                                      // SM_DIGITIZER: ready, multi-input, integrated pen
    case 95: res = 10; break;                                        // SM_MAXIMUMTOUCHES
    default: res = wm.get_system_metrics(idx); break;
    }
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(res));
}
void u32_GetSysColor(CPUContext* c) {
    note_api(1, "user32!GetSysColor");
    const int32_t idx = static_cast<int32_t>(a1(c));
    // Standard clean Win10 light UI palette COLORREF (0x00BBGGRR)
    switch (idx) {
    case 5: c->gpr[0] = 0x00FFFFFFu; break;  // COLOR_WINDOW
    case 8: c->gpr[0] = 0x00000000u; break;  // COLOR_WINDOWTEXT
    case 15: c->gpr[0] = 0x00F0F0F0u; break; // COLOR_BTNFACE
    case 13: c->gpr[0] = 0x00D77800u; break; // COLOR_HIGHLIGHT
    case 14: c->gpr[0] = 0x00FFFFFFu; break; // COLOR_HIGHLIGHTTEXT
    case 16: c->gpr[0] = 0x00A0A0A0u; break; // COLOR_BTNSHADOW
    case 18: c->gpr[0] = 0x00000000u; break; // COLOR_BTNTEXT
    case 20: c->gpr[0] = 0x00FFFFFFu; break; // COLOR_BTNHIGHLIGHT
    default: c->gpr[0] = 0x00E8E8E8u; break;
    }
}
void u32_SystemParametersInfoW(CPUContext* c) {
    note_api(1, "user32!SystemParametersInfoW");
    const uint32_t action = static_cast<uint32_t>(a1(c));
    if (action == 48u /*SPI_GETWORKAREA*/ && a3(c)) {
        auto* r = ptr_of<recomp::gui::WinRect>(a3(c));
        r->left = 0; r->top = 0;
        r->right = recomp::gui::WindowManager::instance().get_system_metrics(0);
        r->bottom = recomp::gui::WindowManager::instance().get_system_metrics(1);
        c->gpr[0] = 1ULL;
        return;
    }
    if (action == 41u /*SPI_GETNONCLIENTMETRICS*/ && a3(c) && a2(c) >= 64) {
        auto* p = ptr_of<uint8_t>(a3(c));
        uint32_t sz = static_cast<uint32_t>(a2(c));
        std::memset(p, 0, sz);
        std::memcpy(p, &sz, 4);
        c->gpr[0] = 1ULL;
        return;
    }
    c->gpr[0] = 1ULL;
}
void u32_MonitorFromAny(CPUContext* c) { note_api(1, "user32!MonitorFrom*"); c->gpr[0] = 0x35000001ULL; }
void shcore_GetDpiForMonitor(CPUContext* c) {
    note_api(3, "shcore!GetDpiForMonitor");
    auto* dpi_x = ptr_of<uint32_t>(a3(c));
    auto* dpi_y = ptr_of<uint32_t>(a4(c));
    if (!dpi_x || !dpi_y) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); // E_INVALIDARG
        return;
    }
    const uint32_t dpi = recomp::gui::get_host_dpi();
    *dpi_x = dpi;
    *dpi_y = dpi;
    c->gpr[0] = 0ULL; // S_OK
}
void u32_GetMonitorInfoW(CPUContext* c) {
    note_api(1, "user32!GetMonitorInfoW");
    auto* p = ptr_of<uint8_t>(a2(c));
    if (!p) { c->gpr[0] = 0; return; }
    uint32_t cb = 40u;
    std::memcpy(&cb, p, 4);
    recomp::gui::WinRect r{0, 0, recomp::gui::WindowManager::instance().get_system_metrics(0),
                           recomp::gui::WindowManager::instance().get_system_metrics(1)};
    std::memcpy(p + 4, &r, 16);  // rcMonitor
    std::memcpy(p + 20, &r, 16); // rcWork
    uint32_t flags = 1u;         // MONITORINFOF_PRIMARY
    std::memcpy(p + 36, &flags, 4);
    if (cb >= 104u) copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 40), 32, u"\\\\.\\DISPLAY1");
    c->gpr[0] = 1ULL;
}
void u32_EnumDisplayDevicesW(CPUContext* c) {
    note_api(1, "user32!EnumDisplayDevicesW");
    const uint32_t dev_num = static_cast<uint32_t>(a2(c));
    auto* p = ptr_of<uint8_t>(a3(c));
    if (dev_num > 0 || !p) { c->gpr[0] = 0ULL; return; }
    uint32_t cb = 0;
    std::memcpy(&cb, p, 4);
    if (cb < 840u) { c->gpr[0] = 0ULL; return; }
    std::memset(p + 4, 0, 836u);
    const char16_t* device = ptr_of<const char16_t>(a1(c));
    const bool monitor_branch = device != nullptr && device[0] != 0;
    if (monitor_branch) {
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 4), 32, u"\\\\.\\DISPLAY1\\Monitor0");
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 68), 128, u"SAI2-Native Color Managed Monitor");
        uint32_t state = 0x03u; // attached/active monitor required by the WCS monitor branch.
        std::memcpy(p + 324, &state, 4);
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 328), 128, u"MONITOR\\SAI2NAT\\SAI2CM01");
    } else {
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 4), 32, u"\\\\.\\DISPLAY1");
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 68), 128, u"SAI2-Native Virtual Display");
        uint32_t state = 0x05u; // DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE
        std::memcpy(p + 324, &state, 4);
        copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 328), 128, u"DISPLAY\\SAI2NAT\\SAI2VIRT0");
    }
    c->gpr[0] = 1ULL;
}
void u32_GetWindowThreadProcessId(CPUContext* c) {
    note_api(1, "user32!GetWindowThreadProcessId");
    if (a2(c)) {
#if defined(__linux__) || defined(__ANDROID__)
        *ptr_of<uint32_t>(a2(c)) = static_cast<uint32_t>(getpid());
#else
        *ptr_of<uint32_t>(a2(c)) = 1234u;
#endif
    }
    const uint32_t tid = recomp::gui::WindowManager::instance().get_window_owner_tid(a1(c));
    c->gpr[0] = tid ? tid : current_guest_tid();
}
void u32_SetPropW(CPUContext* c) {
    note_api(1, "user32!SetPropW");
    const std::string k = ((a2(c) >> 16) == 0) ? ("#" + std::to_string(a2(c))) : recomp::io::utf16_to_utf8(ptr_of<char16_t>(a2(c)));
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    u32_aux().hwnd_props[a1(c)][k] = a3(c);
    c->gpr[0] = 1ULL;
}
void u32_GetPropW(CPUContext* c) {
    note_api(1, "user32!GetPropW");
    const std::string k = ((a2(c) >> 16) == 0) ? ("#" + std::to_string(a2(c))) : recomp::io::utf16_to_utf8(ptr_of<char16_t>(a2(c)));
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().hwnd_props.find(a1(c));
    if (it != u32_aux().hwnd_props.end()) {
        auto pit = it->second.find(k);
        if (pit != it->second.end()) { c->gpr[0] = pit->second; return; }
    }
    c->gpr[0] = 0ULL;
}
// MIIM_* / MFT_* / MFS_* / MF_* values from the public Win32 menu ABI.
constexpr uint32_t kMiimState = 0x00000001u;
constexpr uint32_t kMiimId = 0x00000002u;
constexpr uint32_t kMiimSubmenu = 0x00000004u;
constexpr uint32_t kMiimCheckMarks = 0x00000008u;
constexpr uint32_t kMiimType = 0x00000010u;
constexpr uint32_t kMiimData = 0x00000020u;
constexpr uint32_t kMiimString = 0x00000040u;
constexpr uint32_t kMiimBitmap = 0x00000080u;
constexpr uint32_t kMiimFType = 0x00000100u;
constexpr uint32_t kMftBitmap = 0x00000004u;
constexpr uint32_t kMftOwnerDraw = 0x00000100u;
constexpr uint32_t kMftSeparator = 0x00000800u;
constexpr uint32_t kMfsChecked = 0x00000008u;
constexpr uint32_t kMfsDisabled = 0x00000003u;
constexpr uint32_t kMfPopup = 0x00000010u;
constexpr uint32_t kMfSeparator = 0x00000800u;
constexpr uint32_t kMfByPosition = 0x00000400u;
constexpr uint32_t kMfGreyed = 0x00000001u;
constexpr uint32_t kMfDisabled = 0x00000002u;
constexpr uint32_t kMfChecked = 0x00000008u;
constexpr uint32_t kMimMaxHeight = 0x00000001u;
constexpr uint32_t kMimBackground = 0x00000002u;
constexpr uint32_t kMimHelpId = 0x00000004u;
constexpr uint32_t kMimMenuData = 0x00000008u;
constexpr uint32_t kMimStyle = 0x00000010u;
struct MenuItemRef {
    MenuState* owner = nullptr;
    size_t index = 0;
};

MenuItemRef find_menu_item_ref(MenuState& menu, uint32_t item, bool by_position, unsigned depth = 0) {
    if (depth >= 32u) return {}; // defensive limit for malformed/cyclic submenu handles
    if (by_position) {
        return item < menu.items.size() ? MenuItemRef{&menu, item} : MenuItemRef{};
    }
    for (size_t i = 0; i < menu.items.size(); ++i) {
        if (menu.items[i].wID == item) return MenuItemRef{&menu, i};
    }
    // MF_BYCOMMAND searches the menu and its descendant popup items.
    for (size_t i = 0; i < menu.items.size(); ++i) {
        const uint64_t sub = menu.items[i].hSubMenu;
        if (!sub) continue;
        auto sit = u32_aux().menus.find(sub);
        if (sit == u32_aux().menus.end()) continue;
        MenuItemRef found = find_menu_item_ref(sit->second, item, false, depth + 1u);
        if (found.owner) return found;
    }
    return {};
}

MenuItemState* find_menu_item(MenuState& menu, uint32_t item, bool by_position) {
    MenuItemRef ref = find_menu_item_ref(menu, item, by_position);
    return ref.owner ? &ref.owner->items[ref.index] : nullptr;
}

void copy_menu_text_out(MenuItemInfoW64& out, const std::u16string& text) {
    const uint32_t cap = out.cch;
    if (out.dwTypeData == 0) {
        out.cch = static_cast<uint32_t>(text.size()); // required chars, excluding NUL
        return;
    }
    if (cap == 0) return;
    auto* dst = ptr_of<char16_t>(out.dwTypeData);
    if (!dst) return;
    const size_t n = std::min(text.size(), static_cast<size_t>(cap) - 1u);
    if (n) std::memcpy(dst, text.data(), n * sizeof(char16_t));
    dst[n] = 0;
    out.cch = static_cast<uint32_t>(n);
}

void u32_CreateMenu(CPUContext* c) {
    note_api(1, "user32!CreateMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_menu;
    u32_aux().next_menu += 4ULL;
    u32_aux().menus[h] = MenuState{};
    c->gpr[0] = h;
}
void u32_GetSystemMenu(CPUContext* c) {
    note_api(1, "user32!GetSystemMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_menu;
    u32_aux().next_menu += 4ULL;
    u32_aux().menus[h] = MenuState{};
    c->gpr[0] = h;
}
void u32_CreatePopupMenu(CPUContext* c) {
    note_api(1, "user32!CreatePopupMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_menu;
    u32_aux().next_menu += 4ULL;
    MenuState menu{};
    menu.popup = true;
    u32_aux().menus[h] = std::move(menu);
    c->gpr[0] = h;
}
// Magic MENUITEMINFOW.hbmpItem sentinel used by SFL's sflMenuWindow to paint
// its native dark-theme [✓] checkbox column on checkable items.
constexpr uint64_t kSflMenuCheckboxBitmap = 3ULL;

void prune_host_menu_items_locked(MenuState& menu) {
    std::vector<uint64_t> stale_submenus;
    menu.items.erase(
        std::remove_if(menu.items.begin(), menu.items.end(),
                       [&](const MenuItemState& item) {
                           if (!item.host_injected) return false;
                           if (item.hSubMenu != 0) stale_submenus.push_back(item.hSubMenu);
                           return true;
                       }),
        menu.items.end());
    for (uint64_t sub : stale_submenus) {
        auto sit = u32_aux().menus.find(sub);
        if (sit != u32_aux().menus.end() && sit->second.host_owned) {
            u32_aux().menus.erase(sit);
        }
    }
}

void sync_sai2_other_host_menu(uint64_t hmenu, bool force_resync) {
    if (hmenu == 0) return;
    const auto layout = recomp::apps::get_sai2_sfl_menu_layout();
    bool enabled = false;
    std::vector<recomp::host::HostMenuEntry> entries;
    uint64_t gen = 0;
    {
        auto& hs = host_menu_state();
        std::lock_guard<std::mutex> lk(hs.mu);
        enabled = hs.enabled;
        entries = hs.entries;
        gen = hs.generation.load(std::memory_order_acquire);
    }

    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(hmenu);
    if (it == u32_aux().menus.end() || it->second.host_owned) return;

    const bool is_other_menu =
        layout.supported && layout.other_menu_id != 0 &&
        it->second.menu_data == static_cast<uint64_t>(layout.other_menu_id);
    if (!is_other_menu) {
        if (it->second.host_menu_synced_generation != 0) {
            prune_host_menu_items_locked(it->second);
            it->second.host_menu_synced_generation = 0;
        }
        return;
    }

    if (!force_resync &&
        (it->second.host_menu_synced_generation == 0 ||
         it->second.host_menu_synced_generation == gen)) {
        return;
    }

    prune_host_menu_items_locked(it->second);
    it->second.host_menu_synced_generation = gen;
    if (!enabled || entries.empty()) return;

    const bool has_native_items = !it->second.items.empty();
    const bool native_ends_with_sep =
        has_native_items && ((it->second.items.back().fType & kMftSeparator) != 0);

    // Build appended items and any depth-2 host submenus before appending to
    // u32_aux().menus.at(hmenu) so unordered_map rehashing on submenu emplace
    // can never invalidate a MenuState reference.
    std::vector<MenuItemState> appended;
    appended.reserve(entries.size() + 3u);
    auto append_sep_if_needed = [](std::vector<MenuItemState>& list) {
        if (list.empty()) return;
        if ((list.back().fType & kMftSeparator) != 0) return;
        MenuItemState sep{};
        sep.fType = kMftSeparator;
        sep.wID = recomp::apps::kSai2HostMenuSeparatorId;
        sep.host_injected = true;
        list.push_back(std::move(sep));
    };

    bool added_any = false;
    auto ensure_leading_sep = [&]() {
        if (!added_any && has_native_items && !native_ends_with_sep) {
            MenuItemState sep{};
            sep.fType = kMftSeparator;
            sep.wID = recomp::apps::kSai2HostMenuSeparatorId;
            sep.host_injected = true;
            appended.push_back(std::move(sep));
        }
        added_any = true;
    };

    std::unordered_map<std::string, uint64_t> submenu_handles;
    uint32_t next_submenu_wid = recomp::apps::kSai2HostMenuSubmenuBase;

    for (const auto& entry : entries) {
        const uint32_t cmd_id = recomp::apps::sai2_host_menu_command_for_action(entry.action_id);
        if (cmd_id == 0 || entry.label.empty()) continue;

        MenuItemState leaf{};
        leaf.fType = 0;
        leaf.fState = (entry.enabled ? 0u : kMfsDisabled) | (entry.checked ? kMfsChecked : 0u);
        leaf.wID = cmd_id;
        leaf.text = sanitize_host_menu_label(entry.label);
        leaf.hbmpItem = entry.checkable ? kSflMenuCheckboxBitmap : 0ULL;
        leaf.host_injected = true;

        if (entry.submenu_label.empty()) {
            ensure_leading_sep();
            if (entry.separator_before) append_sep_if_needed(appended);
            appended.push_back(std::move(leaf));
        } else {
            auto sm_it = submenu_handles.find(entry.submenu_label);
            uint64_t sub_h = 0;
            if (sm_it == submenu_handles.end()) {
                if (next_submenu_wid > recomp::apps::kSai2HostMenuSubmenuMax) continue;
                ensure_leading_sep();
                if (entry.separator_before) append_sep_if_needed(appended);
                sub_h = u32_aux().next_menu;
                u32_aux().next_menu += 4ULL;
                MenuState sub{};
                sub.popup = true;
                sub.host_owned = true;
                u32_aux().menus[sub_h] = std::move(sub);
                submenu_handles[entry.submenu_label] = sub_h;

                MenuItemState parent_item{};
                parent_item.fType = 0;
                parent_item.fState = 0;
                parent_item.wID = next_submenu_wid++;
                parent_item.hSubMenu = sub_h;
                parent_item.text = sanitize_host_menu_label(entry.submenu_label);
                parent_item.host_injected = true;
                appended.push_back(std::move(parent_item));
            } else {
                sub_h = sm_it->second;
                if (entry.separator_before) {
                    append_sep_if_needed(u32_aux().menus.at(sub_h).items);
                }
            }
            u32_aux().menus.at(sub_h).items.push_back(std::move(leaf));
        }
    }

    auto target_it = u32_aux().menus.find(hmenu);
    if (target_it != u32_aux().menus.end() && !appended.empty()) {
        auto& dst = target_it->second.items;
        dst.insert(dst.end(), std::make_move_iterator(appended.begin()),
                   std::make_move_iterator(appended.end()));
    }
}

bool try_dispatch_host_menu_command(uint32_t msg, uint64_t wparam, int64_t lparam) {
    if (msg != recomp::gui::kWmCommand || lparam != 0) return false;
    if ((wparam >> 32) != 0) return false;
    uint32_t action_id = 0;
    if (!recomp::apps::sai2_host_menu_action_from_command(
            static_cast<uint32_t>(wparam), &action_id)) {
        return false;
    }
    const auto cb = host_menu_state().callback.load(std::memory_order_acquire);
    SAI2_LOGI("HostMenuCommand: wid=0x%x action=%u cb=%d\n",
              static_cast<uint32_t>(wparam), action_id, cb ? 1 : 0);
    if (cb) cb(action_id);
    return true;
}

void apply_pending_primary_desktop_resize() {
    if (!g_desktop_metrics_resize_pending.load(std::memory_order_acquire)) return;
    thread_local bool in_resize = false;
    if (in_resize) return;
    const uint64_t primary = tel().primary_hwnd.load(std::memory_order_acquire);
    if (primary == 0) return;
    auto& wm = recomp::gui::WindowManager::instance();
    if (wm.get_window_owner_tid(primary) != current_guest_tid()) return;
    if (!wm.is_window_visible(primary) ||
        tel().primary_startup_maximize_pending.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_desktop_metrics_resize_pending.exchange(false, std::memory_order_acq_rel)) return;

    const uint32_t style = static_cast<uint32_t>(
        wm.get_window_long_ptr_w(primary, recomp::gui::kGwlStyle));
    if ((style & recomp::win32::kWsMinimize) != 0) return;
    const bool fullscreen_hud =
        !recomp::host::allows_primary_caption_actions(recomp::host::host_presentation_mode());
    if ((style & recomp::win32::kWsMaximize) == 0 && !fullscreen_hud) return;

    const int32_t desk_w = wm.get_system_metrics(recomp::gui::kSmCxScreen);
    const int32_t desk_h = wm.get_system_metrics(recomp::gui::kSmCyScreen);
    if (desk_w <= 0 || desk_h <= 0) return;

    in_resize = true;
    SAI2_LOGI("PrimaryDesktopResize: hwnd=0x%llx desktop=%dx%d\n",
              static_cast<unsigned long long>(primary), desk_w, desk_h);
    wm.move_window(primary, 0, 0, desk_w, desk_h, /*repaint=*/true);
    sfl_sync_primary_caption_controls();
    for (const auto& vis : wm.get_visible_windows_in_z_order()) {
        wm.invalidate_rect(vis.hwnd, nullptr);
    }
    wm.notify_compositor();
    in_resize = false;
}

void u32_DestroyMenu(CPUContext* c) {
    note_api(1, "user32!DestroyMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = a1(c);
    auto it = u32_aux().menus.find(h);
    if (it != u32_aux().menus.end()) {
        prune_host_menu_items_locked(it->second);
        u32_aux().menus.erase(it);
    }
    c->gpr[0] = 1ULL;
}
void u32_GetMenuItemCount(CPUContext* c) {
    note_api(1, "user32!GetMenuItemCount");
    const uint64_t hmenu = a1(c);
    sync_sai2_other_host_menu(hmenu, /*force_resync=*/false);
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(hmenu);
    c->gpr[0] = (it != u32_aux().menus.end()) ? static_cast<int32_t>(it->second.items.size()) : -1LL;
}

void insert_menu_item(uint64_t hmenu, uint32_t item, bool by_position, MenuItemState mi) {
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto& items = u32_aux().menus[hmenu].items;
    size_t pos = items.size();
    if (by_position) {
        pos = std::min<size_t>(item, items.size());
    } else {
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].wID == item) { pos = i; break; }
        }
    }
    items.insert(items.begin() + static_cast<std::ptrdiff_t>(pos), std::move(mi));
}

MenuItemState read_menu_item_info(CPUContext* c) {
    MenuItemState mi{};
    auto* src = ptr_of<uint8_t>(a4(c));
    if (!src) return mi;
    MenuItemInfoW64 info{};
    uint32_t cb = 0;
    std::memcpy(&cb, src, sizeof(cb));
    const size_t n = cb > 0 ? std::min<size_t>(sizeof(info), cb) : sizeof(info);
    std::memcpy(&info, src, n);
    if ((info.fMask & (kMiimFType | kMiimType)) != 0) mi.fType = info.fType;
    if ((info.fMask & kMiimState) != 0) mi.fState = info.fState;
    if ((info.fMask & kMiimId) != 0) mi.wID = info.wID;
    if ((info.fMask & kMiimSubmenu) != 0) mi.hSubMenu = info.hSubMenu;
    if ((info.fMask & kMiimCheckMarks) != 0) {
        mi.hbmpChecked = info.hbmpChecked;
        mi.hbmpUnchecked = info.hbmpUnchecked;
    }
    if ((info.fMask & kMiimData) != 0) mi.dwItemData = info.dwItemData;
    if ((info.fMask & kMiimBitmap) != 0) mi.hbmpItem = info.hbmpItem;
    if ((info.fMask & (kMiimString | kMiimType)) != 0 && info.dwTypeData != 0) {
        if ((mi.fType & (kMftBitmap | kMftOwnerDraw)) == 0 &&
            (mi.fType & kMftSeparator) == 0) {
            mi.text = ptr_of<char16_t>(info.dwTypeData);
        }
    }
    return mi;
}

void u32_InsertMenuItemW(CPUContext* c) {
    note_api(1, "user32!InsertMenuItemW");
    const uint64_t hmenu = a1(c);
    auto mi = read_menu_item_info(c);
    insert_menu_item(hmenu, static_cast<uint32_t>(a2(c)), a3(c) != 0, std::move(mi));
    c->gpr[0] = 1ULL;
}

void u32_InsertMenuW(CPUContext* c) {
    note_api(1, "user32!InsertMenuW");
    const uint64_t hmenu = a1(c);
    const uint32_t pos = static_cast<uint32_t>(a2(c));
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    const uint64_t new_item = a4(c);
    MenuItemState mi{};
    mi.fType = flags & (kMftBitmap | 0x00000020u /*MENUBARBREAK*/ | 0x00000040u /*MENUBREAK*/ |
                        kMftOwnerDraw | 0x00000200u /*RADIOCHECK*/ | kMftSeparator);
    if ((flags & kMfPopup) != 0) {
        mi.hSubMenu = new_item;
    } else if ((flags & kMfSeparator) == 0) {
        mi.wID = static_cast<uint32_t>(new_item);
    }
    if (a5(c) != 0) mi.text = ptr_of<char16_t>(a5(c));
    insert_menu_item(hmenu, pos, (flags & kMfByPosition) != 0, std::move(mi));
    c->gpr[0] = 1ULL;
}

void u32_DeleteMenu(CPUContext* c) {
    note_api(1, "user32!DeleteMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(a1(c));
    if (it == u32_aux().menus.end()) { c->gpr[0] = 0ULL; return; }
    MenuItemRef ref = find_menu_item_ref(it->second, static_cast<uint32_t>(a2(c)),
                                         (static_cast<uint32_t>(a3(c)) & kMfByPosition) != 0);
    if (!ref.owner) { c->gpr[0] = 0ULL; return; }
    auto& owner_items = ref.owner->items;
    owner_items.erase(owner_items.begin() + static_cast<std::ptrdiff_t>(ref.index));
    c->gpr[0] = 1ULL;
}

int32_t update_menu_item_state(uint64_t hmenu, uint32_t item, uint32_t flags,
                               uint32_t clear_mask, uint32_t set_mask) {
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(hmenu);
    if (it == u32_aux().menus.end()) return -1;
    MenuItemState* mi = find_menu_item(it->second, item, (flags & kMfByPosition) != 0);
    if (!mi) return -1;
    const int32_t old = static_cast<int32_t>(mi->fState);
    mi->fState = (mi->fState & ~clear_mask) | set_mask;
    return old;
}

void u32_EnableMenuItem(CPUContext* c) {
    note_api(1, "user32!EnableMenuItem");
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    const uint32_t new_state = (flags & (kMfGreyed | kMfDisabled)) != 0 ? kMfsDisabled : 0u;
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(
        update_menu_item_state(a1(c), static_cast<uint32_t>(a2(c)), flags, kMfsDisabled, new_state)));
}

void u32_CheckMenuItem(CPUContext* c) {
    note_api(1, "user32!CheckMenuItem");
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    const uint32_t set = (flags & kMfChecked) != 0 ? kMfsChecked : 0u;
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(
        update_menu_item_state(a1(c), static_cast<uint32_t>(a2(c)), flags, kMfsChecked, set)));
}

void u32_GetMenuItemInfoW(CPUContext* c) {
    note_api(1, "user32!GetMenuItemInfoW");
    auto* out_ptr = ptr_of<MenuItemInfoW64>(a4(c));
    if (!out_ptr) { c->gpr[0] = 0ULL; return; }
    const uint32_t cb = out_ptr->cbSize;
    if (cb < offsetof(MenuItemInfoW64, cch) + sizeof(uint32_t) || cb > sizeof(MenuItemInfoW64)) {
        c->gpr[0] = 0ULL;
        return;
    }
    MenuItemInfoW64 out{};
    std::memcpy(&out, out_ptr, cb);
    MenuItemState copy{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(u32_aux().mu);
        auto it = u32_aux().menus.find(a1(c));
        if (it != u32_aux().menus.end()) {
            MenuItemState* mi = find_menu_item(it->second, static_cast<uint32_t>(a2(c)), a3(c) != 0);
            if (mi) { copy = *mi; found = true; }
        }
    }
    if (!found) { c->gpr[0] = 0ULL; return; }
    const uint32_t mask = out.fMask;
    if ((mask & (kMiimFType | kMiimType)) != 0) out.fType = copy.fType;
    if ((mask & kMiimState) != 0) out.fState = copy.fState;
    if ((mask & kMiimId) != 0) out.wID = copy.wID;
    if ((mask & kMiimSubmenu) != 0) out.hSubMenu = copy.hSubMenu;
    if ((mask & kMiimCheckMarks) != 0) {
        out.hbmpChecked = copy.hbmpChecked;
        out.hbmpUnchecked = copy.hbmpUnchecked;
    }
    if ((mask & kMiimData) != 0) out.dwItemData = copy.dwItemData;
    if ((mask & kMiimBitmap) != 0) out.hbmpItem = copy.hbmpItem;
    if ((mask & (kMiimString | kMiimType)) != 0 &&
        (copy.fType & (kMftBitmap | kMftOwnerDraw | kMftSeparator)) == 0) {
        copy_menu_text_out(out, copy.text);
    }
    std::memcpy(out_ptr, &out, cb);
    c->gpr[0] = 1ULL;
}

void u32_SetMenuInfo(CPUContext* c) {
    note_api(1, "user32!SetMenuInfo");
    auto* src = ptr_of<const MenuInfoW64>(a2(c));
    if (!src) { c->gpr[0] = 0ULL; return; }
    const MenuInfoW64 in = *src;
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(a1(c));
    if (it == u32_aux().menus.end()) { c->gpr[0] = 0ULL; return; }
    if ((in.fMask & kMimStyle) != 0) it->second.style = in.dwStyle;
    if ((in.fMask & kMimMaxHeight) != 0) it->second.cyMax = in.cyMax;
    if ((in.fMask & kMimBackground) != 0) it->second.hbrBack = in.hbrBack;
    if ((in.fMask & kMimHelpId) != 0) it->second.context_help_id = in.dwContextHelpID;
    if ((in.fMask & kMimMenuData) != 0) it->second.menu_data = in.dwMenuData;
    c->gpr[0] = 1ULL;
}

void u32_GetMenuInfo(CPUContext* c) {
    note_api(1, "user32!GetMenuInfo");
    auto* out = ptr_of<MenuInfoW64>(a2(c));
    if (!out) { c->gpr[0] = 0ULL; return; }
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(a1(c));
    if (it == u32_aux().menus.end()) { c->gpr[0] = 0ULL; return; }
    const uint32_t old_mask = out->fMask;
    MenuInfoW64 result{};
    result.cbSize = sizeof(result);
    result.fMask = old_mask;
    result.dwStyle = it->second.style;
    result.cyMax = it->second.cyMax;
    result.hbrBack = it->second.hbrBack;
    result.dwContextHelpID = it->second.context_help_id;
    result.dwMenuData = it->second.menu_data;
    *out = result;
    c->gpr[0] = 1ULL;
}

void u32_GetMenu(CPUContext* c) {
    note_api(2, "user32!GetMenu");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_menu_handle(a1(c));
}

void u32_RegisterClipboardFormatW(CPUContext* c) {
    note_api(1, "user32!RegisterClipboardFormatW");
    const std::string n = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a1(c)));
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto& id = u32_aux().clip_formats[n];
    if (id == 0) id = static_cast<uint32_t>(u32_aux().next_clip_fmt++);
    c->gpr[0] = id;
}
void u32_EmptyClipboard(CPUContext* c) { note_api(1, "user32!EmptyClipboard"); std::lock_guard<std::mutex> lk(u32_aux().mu); u32_aux().clipboard.clear(); c->gpr[0] = 1ULL; }
void u32_SetClipboardData(CPUContext* c) {
    note_api(1, "user32!SetClipboardData");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    u32_aux().clipboard[static_cast<uint32_t>(a1(c))] = a2(c);
    c->gpr[0] = a2(c);
}
void u32_GetClipboardData(CPUContext* c) {
    note_api(1, "user32!GetClipboardData");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().clipboard.find(static_cast<uint32_t>(a1(c)));
    c->gpr[0] = (it != u32_aux().clipboard.end()) ? it->second : 0ULL;
}
void u32_IsClipboardFormatAvailable(CPUContext* c) {
    note_api(1, "user32!IsClipboardFormatAvailable");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    c->gpr[0] = (u32_aux().clipboard.find(static_cast<uint32_t>(a1(c))) != u32_aux().clipboard.end()) ? 1ULL : 0ULL;
}
void u32_GetKeyboardLayoutNameW(CPUContext* c) {
    note_api(1, "user32!GetKeyboardLayoutNameW");
    copy_u16_to_guest(ptr_of<char16_t>(a1(c)), 9, u"00000409");
    c->gpr[0] = 1ULL;
}
void u32_MessageBoxW(CPUContext* c) {
    note_api(1, "user32!MessageBoxW");
    const std::string text = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a2(c)));
    const std::string caption = recomp::io::utf16_to_utf8(ptr_of<char16_t>(a3(c)));
    SAI2_LOGW("MessageBoxW [%s]: %s\n", caption.c_str(), text.c_str());
    {
        std::lock_guard<std::mutex> lk(tel().mu);
        tel().last_msgbox = caption + ": " + text;
    }
    c->gpr[0] = 1ULL; // IDOK
}
void u32_LoadCursorOrIcon(CPUContext* c) { note_api(1, "user32!LoadCursor/IconW"); c->gpr[0] = 0x36000001ULL; }
bool is_sai2_brush_hide_cursor(uint32_t cursor_id) noexcept {
    // Dedicated brush-circle cursors whose outline is rendered directly into
    // the canvas DIB (sub_1401f3000..80, cb48 == 0x140200700):
    //   0x194 = small arrow + eraser, 0x195 = small arrow + S (selection pen),
    //   0x196 = small arrow + eraser + S (selection eraser),
    //   0x1b8 = 1x1 center dot ("brush circle without arrow").
    if ((cursor_id >= 0x194u && cursor_id <= 0x196u) || cursor_id == 0x1b8u) {
        return true;
    }
    // 0x190 (11x8 small precision arrow) is shared between brush-circle tools
    // (default g_14048a5ce == 0) and non-brush tools (lasso outside selection,
    // text tool on blank canvas, lasso fill, paint bucket, gradient, linework
    // curve/line, path plot/line). Hide it (and any stale toolbar IDC_ARROW
    // before async canvas WM_SETCURSOR catches up) only while a brush-circle
    // tool is active. 0x191..0x193 (+ / - / intersect) are selection-only and
    // must never be hidden.
    if (cursor_id == 0x190u || cursor_id == recomp::gui::CursorManager::kIdcArrow) {
        return recomp::apps::is_sai2_brush_circle_tool_active();
    }
    return false;
}

void u32_LoadCursorW(CPUContext* c) {
    note_api(1, "user32!LoadCursorW");
    const uint64_t hinstance = a1(c);
    const uint64_t name_or_id = a2(c);
    const uint32_t id = (name_or_id >> 16) == 0ULL
        ? static_cast<uint32_t>(name_or_id & 0xFFFFu)
        : recomp::gui::CursorManager::kIdcArrow;
    if ((name_or_id >> 16) == 0ULL) {
        recomp::gui::CursorManager::instance().load_cursor(hinstance, id);
    }
    recomp::input::ImeBridge::instance().on_load_cursor(id);
    c->gpr[0] = 0x36000000ULL | id;
}
void u32_SetCursor(CPUContext* c) {
    note_api(1, "user32!SetCursor");
    const uint64_t handle = a1(c);
    const uint32_t id = (handle & 0xFFFF0000ULL) == 0x36000000ULL
        ? static_cast<uint32_t>(handle & 0xFFFFu) : 0u;
    const uint32_t prev_id = recomp::gui::CursorManager::instance().set_active_cursor(id);
    recomp::input::ImeBridge::instance().on_set_cursor(id);
    c->gpr[0] = prev_id != 0u ? (0x36000000ULL | prev_id) : 0ULL;
}
void u32_GetWindowTextW(CPUContext* c) {
    note_api(1, "user32!GetWindowTextW");
    const uint64_t hwnd = a1(c);
    auto* dst = ptr_of<char16_t>(a2(c));
    const uint32_t cap = static_cast<uint32_t>(a3(c));
    if (!dst || cap == 0) { c->gpr[0] = 0ULL; return; }
    dst[0] = 0;
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().send_message(
        hwnd, recomp::gui::kWmGetText, static_cast<uint64_t>(cap), static_cast<int64_t>(a2(c))));
}
void u32_SetWindowTextW(CPUContext* c) {
    note_api(1, "user32!SetWindowTextW");
    const uint64_t hwnd = a1(c);
    const auto* txt = ptr_of<const char16_t>(a2(c));
    int64_t res = recomp::gui::WindowManager::instance().send_message(
        hwnd, recomp::gui::kWmSetText, 0ULL, static_cast<int64_t>(a2(c)));
    std::string t = recomp::io::utf16_to_utf8(txt);
    if (!t.empty()) {
        std::lock_guard<std::mutex> lk(tel().mu);
        tel().last_window_title = t;
    }
    c->gpr[0] = (res != 0) ? 1ULL : 0ULL;
}
void u32_ret_one(CPUContext* c) { note_api(1, "user32!stub_true"); c->gpr[0] = 1ULL; }
void u32_ret_zero(CPUContext* c) { note_api(1, "user32!stub_zero"); c->gpr[0] = 0ULL; }

// ============================================================================
// GDI32.dll Thunks (31/31 real sai2.exe imports)
// ============================================================================
void gdi_CreateCompatibleDC(CPUContext* c) { note_api(2, "gdi32!CreateCompatibleDC"); c->gpr[0] = recomp::gui::GdiManager::instance().create_compatible_dc(a1(c)); }
void gdi_DeleteDC(CPUContext* c) { note_api(2, "gdi32!DeleteDC"); c->gpr[0] = recomp::gui::GdiManager::instance().delete_dc(a1(c)) ? 1ULL : 0ULL; }
void gdi_CreateCompatibleBitmap(CPUContext* c) {
    note_api(2, "gdi32!CreateCompatibleBitmap");
    recomp::gui::BitmapInfoHeader bmi{};
    bmi.biSize = sizeof(bmi);
    bmi.biWidth = std::max(1, static_cast<int32_t>(a2(c)));
    bmi.biHeight = -std::max(1, static_cast<int32_t>(a3(c)));
    bmi.biPlanes = 1;
    bmi.biBitCount = 32;
    uint64_t bits = 0;
    c->gpr[0] = recomp::gui::GdiManager::instance().create_dib_section(bmi, &bits);
}
void gdi_CreateDIBSection(CPUContext* c) {
    note_api(2, "gdi32!CreateDIBSection");
    const auto* bmi = ptr_of<const recomp::gui::BitmapInfoHeader>(a2(c));
    if (!bmi) { c->gpr[0] = 0; return; }
    uint64_t bits = 0;
    const uint64_t hbmp = recomp::gui::GdiManager::instance().create_dib_section(*bmi, &bits);
    if (a4(c)) *ptr_of<uint64_t>(a4(c)) = bits;
    if (hbmp) tel().dibs_created.fetch_add(1, std::memory_order_relaxed);
    c->gpr[0] = hbmp;
}
void gdi_CreateDIBitmap(CPUContext* c) {
    note_api(2, "gdi32!CreateDIBitmap");
    const auto* bmi = ptr_of<const recomp::gui::BitmapInfoHeader>(a2(c));
    if (!bmi) { c->gpr[0] = 0; return; }
    uint64_t bits = 0;
    c->gpr[0] = recomp::gui::GdiManager::instance().create_dib_section(*bmi, &bits);
}
void gdi_SetDIBitsToDevice(CPUContext* c) {
    note_api(2, "gdi32!SetDIBitsToDevice");
    const auto* bits = ptr_of<const uint8_t>(a10(c));
    const auto* bmi = ptr_of<const recomp::gui::BitmapInfoHeader>(a11(c));
    static std::atomic<uint32_t> s_dib_logs{0};
    if (bmi && s_dib_logs.fetch_add(1, std::memory_order_relaxed) < 12u) {
        uint32_t px0 = 0;
        if (bits) std::memcpy(&px0, bits, 4);
        SAI2_LOGI("SetDIBitsToDevice(dst=(%d,%d) %ux%u src=(%d,%d) scan=%u/%u bmi=%dx%d@%ubpp px0=0x%08x)\n",
                  static_cast<int32_t>(a2(c)), static_cast<int32_t>(a3(c)),
                  static_cast<uint32_t>(a4(c)), static_cast<uint32_t>(a5(c)),
                  static_cast<int32_t>(a6(c)), static_cast<int32_t>(a7(c)),
                  static_cast<uint32_t>(a8(c)), static_cast<uint32_t>(a9(c)),
                  bmi->biWidth, bmi->biHeight, static_cast<unsigned>(bmi->biBitCount), px0);
    }
    c->gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(
        recomp::gui::GdiManager::instance().set_dibits_to_device(
            a1(c), static_cast<int32_t>(a2(c)), static_cast<int32_t>(a3(c)),
            static_cast<uint32_t>(a4(c)), static_cast<uint32_t>(a5(c)),
            static_cast<int32_t>(a6(c)), static_cast<int32_t>(a7(c)),
            static_cast<uint32_t>(a8(c)), static_cast<uint32_t>(a9(c)),
            bits, bmi)));
}
void gdi_BitBlt(CPUContext* c) {
    note_api(2, "gdi32!BitBlt");
    c->gpr[0] = recomp::gui::GdiManager::instance().bit_blt(
        a1(c), static_cast<int32_t>(a2(c)), static_cast<int32_t>(a3(c)),
        static_cast<int32_t>(a4(c)), static_cast<int32_t>(a5(c)),
        a6(c), static_cast<int32_t>(a7(c)), static_cast<int32_t>(a8(c)),
        static_cast<uint32_t>(a9(c))) ? 1ULL : 0ULL;
}
void gdi_CreateSolidBrush(CPUContext* c) { note_api(2, "gdi32!CreateSolidBrush"); c->gpr[0] = recomp::gui::GdiManager::instance().create_solid_brush(static_cast<uint32_t>(a1(c))); }
void gdi_GetStockObject(CPUContext* c) {
    note_api(2, "gdi32!GetStockObject");
    const int32_t obj = static_cast<int32_t>(a1(c));
    static std::mutex mu;
    static std::unordered_map<int32_t, uint64_t> cache;
    std::lock_guard<std::mutex> lk(mu);
    auto it = cache.find(obj);
    if (it != cache.end()) { c->gpr[0] = it->second; return; }
    uint64_t h = 0;
    if (obj == 0 /*WHITE_BRUSH*/) h = recomp::gui::GdiManager::instance().create_solid_brush(0x00FFFFFFu);
    else if (obj == 4 /*BLACK_BRUSH*/) h = recomp::gui::GdiManager::instance().create_solid_brush(0x00000000u);
    else if (obj == 13 || obj == 17 /*DEFAULT_GUI_FONT*/) h = recomp::gui::GdiManager::instance().create_font_w(14, 400, false, u"Segoe UI");
    else h = recomp::gui::GdiManager::instance().create_solid_brush(0x00F0F0F0u);
    cache[obj] = h;
    c->gpr[0] = h;
}
void gdi_SelectObject(CPUContext* c) { note_api(2, "gdi32!SelectObject"); c->gpr[0] = recomp::gui::GdiManager::instance().select_object(a1(c), a2(c)); }
void gdi_GetCurrentObject(CPUContext* c) { note_api(2, "gdi32!GetCurrentObject"); c->gpr[0] = 0ULL; }
void gdi_DeleteObject(CPUContext* c) {
    note_api(2, "gdi32!DeleteObject");
    bool was_region = false;
    {
        std::lock_guard<std::mutex> lk(u32_aux().mu);
        was_region = u32_aux().regions.erase(a1(c)) > 0;
    }
    c->gpr[0] = (was_region || recomp::gui::GdiManager::instance().delete_object(a1(c))) ? 1ULL : 0ULL;
}
void gdi_SetTextColor(CPUContext* c) { note_api(2, "gdi32!SetTextColor"); recomp::gui::GdiManager::instance().set_text_color(a1(c), static_cast<uint32_t>(a2(c))); c->gpr[0] = 0ULL; }
void gdi_SetBkColor(CPUContext* c) { note_api(2, "gdi32!SetBkColor"); recomp::gui::GdiManager::instance().set_bk_color(a1(c), static_cast<uint32_t>(a2(c))); c->gpr[0] = 0x00FFFFFFULL; }
void gdi_SetBkMode(CPUContext* c) { note_api(2, "gdi32!SetBkMode"); recomp::gui::GdiManager::instance().set_bk_mode(a1(c), static_cast<int32_t>(a2(c))); c->gpr[0] = 2ULL; }
void gdi_GetDeviceCaps(CPUContext* c) {
    note_api(2, "gdi32!GetDeviceCaps");
    const int32_t idx = static_cast<int32_t>(a2(c));
    switch (idx) {
    case 8: c->gpr[0] = recomp::gui::WindowManager::instance().get_system_metrics(0); break; // HORZRES
    case 10: c->gpr[0] = recomp::gui::WindowManager::instance().get_system_metrics(1); break; // VERTRES
    case 12: c->gpr[0] = 32ULL; break;                                                       // BITSPIXEL
    case 14: c->gpr[0] = 1ULL; break;                                                        // PLANES
    case 88: case 90: c->gpr[0] = recomp::gui::get_host_dpi(); break;                         // LOGPIXELSX / Y
    default: c->gpr[0] = 0ULL; break;
    }
}
void gdi_CreateFontIndirectW(CPUContext* c) {
    note_api(2, "gdi32!CreateFontIndirectW");
    const auto* lf = ptr_of<const uint8_t>(a1(c));
    if (!lf) { c->gpr[0] = 0; return; }
    int32_t height = 14, weight = 400;
    std::memcpy(&height, lf + 0, 4);
    std::memcpy(&weight, lf + 16, 4);
    const bool italic = (lf[20] != 0);
    const auto* face = reinterpret_cast<const char16_t*>(lf + 28);
    c->gpr[0] = recomp::gui::GdiManager::instance().create_font_w(height, weight, italic, face);
}
void gdi_EnumFontFamiliesExW(CPUContext* c) {
    note_api(2, "gdi32!EnumFontFamiliesExW");
    const auto* requested_lf = ptr_of<const uint8_t>(a2(c));
    const uint64_t callback = a3(c);
    const uint64_t callback_lparam = a4(c);
    if (!callback) { c->gpr[0] = 0; return; }
    int32_t requested_height = 16;
    std::string requested_family;
    if (requested_lf) {
        std::memcpy(&requested_height, requested_lf, sizeof(requested_height));
        const auto* requested_name = reinterpret_cast<const char16_t*>(requested_lf + 28);
        const auto requested_name16 = recomp::io::utf16_to_utf8(requested_name);
        requested_family = requested_name16;
    }
    auto lower_ascii = [](std::string value) {
        for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return value;
    };
    const std::string wanted = lower_ascii(requested_family);
    struct EnumFace {
        std::string family;
        std::string style;
        int32_t weight = 400;
        bool italic = false;
        bool mono = false;
        bool serif = false;
        uint8_t charset = 1u; // DEFAULT_CHARSET
    };
    auto charset_for_locale = [](const std::string& locale) -> uint8_t {
        std::string loc = locale;
        for (char& ch : loc) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (loc.rfind("zh-hans", 0) == 0 || loc.rfind("zh-cn", 0) == 0) return 134u; // GB2312_CHARSET
        if (loc.rfind("zh-hant", 0) == 0 || loc.rfind("zh-tw", 0) == 0 || loc.rfind("zh-hk", 0) == 0) return 136u;
        if (loc.rfind("ja", 0) == 0) return 128u; // SHIFTJIS_CHARSET
        if (loc.rfind("ko", 0) == 0) return 129u; // HANGEUL_CHARSET
        return 1u;
    };
    auto push_unique = [](std::vector<EnumFace>& result, const EnumFace& face) {
        const std::string key = face.family + "\x1f" + face.style + "\x1f" + std::to_string(face.weight);
        for (const auto& existing : result) {
            if (existing.family + "\x1f" + existing.style + "\x1f" + std::to_string(existing.weight) == key) return;
        }
        result.push_back(face);
    };
    std::vector<EnumFace> faces;
    // Windows-compatible family names implemented by FontRegistry's real
    // Android alias chains. Keeping these visible preserves existing SAI
    // settings (Tahoma default, Microsoft YaHei/Meiryo UI locale choices).
    auto& registry = recomp::gui::FontRegistry::instance();
    const char* active_locale = recomp::gui::default_bcp47_for_locale(registry.active_locale());
    struct AliasFace { const char* family; const char* locale; bool mono; };
    const AliasFace aliases[] = {
        {"Tahoma", active_locale, false}, {"Segoe UI", "en-US", false}, {"Arial", "en-US", false},
        {"Microsoft YaHei", "zh-Hans-CN", false}, {"SimSun", "zh-Hans-CN", false},
        {"SimHei", "zh-Hans-CN", false}, {"Microsoft JhengHei", "zh-Hant-TW", false},
        {"MingLiU", "zh-Hant-TW", false}, {"PMingLiU", "zh-Hant-TW", false},
        {"Meiryo UI", "ja-JP", false}, {"Meiryo", "ja-JP", false}, {"MS Gothic", "ja-JP", false},
        {"MS UI Gothic", "ja-JP", false}, {"Yu Gothic", "ja-JP", false},
        {"Consolas", "en-US", true}, {"Courier New", "en-US", true}, {"Lucida Console", "en-US", true},
    };
    for (const auto& alias : aliases) {
        EnumFace face{};
        face.family = alias.family;
        face.style = "Regular";
        face.mono = alias.mono;
        face.charset = charset_for_locale(alias.locale);
        push_unique(faces, face);
    }
    // Real Android families discovered through ASystemFontIterator and named
    // by their SFNT face. The font picker expects one logical entry per
    // family. Android exposes every Noto script fallback as a separate
    // family, so retain broad Latin/CJK families and the device's other
    // selectable typefaces instead of flooding the list with script fallbacks
    // (doing so also overflows SAI's fixed picker capacity).
    std::vector<EnumFace> actual;
    for (const auto& font : registry.snapshot_system_fonts()) {
        if (font.is_emoji || font.family_name.empty()) continue;
        const std::string family_lower = lower_ascii(font.family_name);
        const bool noto_script_fallback = family_lower.rfind("noto ", 0) == 0 &&
            family_lower.find("cjk") == std::string::npos && family_lower != "noto sans" &&
            family_lower != "noto serif" && family_lower.rfind("noto sans mono", 0) != 0;
        if (noto_script_fallback) continue;
        EnumFace face{};
        face.family = font.family_name;
        face.style = font.style_name.empty() ? "Regular" : font.style_name;
        face.weight = font.weight;
        face.italic = font.italic;
        face.mono = font.is_mono;
        face.serif = font.is_serif;
        face.charset = charset_for_locale(font.locale);
        actual.push_back(face);
    }
    auto style_rank = [&](const EnumFace& face) {
        return std::abs(face.weight - 400) + (face.italic ? 10000 : 0) +
               (lower_ascii(face.style) == "regular" ? 0 : 100);
    };
    std::stable_sort(actual.begin(), actual.end(), [&](const EnumFace& a, const EnumFace& b) {
        const std::string al = lower_ascii(a.family), bl = lower_ascii(b.family);
        if (al != bl) return al < bl;
        return style_rank(a) < style_rank(b);
    });
    std::vector<std::string> emitted_families;
    for (const auto& face : faces) emitted_families.push_back(lower_ascii(face.family));
    for (const auto& face : actual) {
        const std::string family_lower = lower_ascii(face.family);
        if (std::find(emitted_families.begin(), emitted_families.end(), family_lower) != emitted_families.end()) continue;
        emitted_families.push_back(family_lower);
        if (wanted.empty() || family_lower == wanted) push_unique(faces, face);
    }
    std::stable_sort(faces.begin(), faces.end(), [&](const EnumFace& a, const EnumFace& b) {
        const std::string al = lower_ascii(a.family), bl = lower_ascii(b.family);
        if (al != bl) return al < bl;
        if (a.weight != b.weight) return a.weight < b.weight;
        return lower_ascii(a.style) < lower_ascii(b.style);
    });
    uint8_t* elf = static_cast<uint8_t*>(recomp::mem::hle_calloc(1, 400));
    uint8_t* tm = static_cast<uint8_t*>(recomp::mem::hle_calloc(1, 160));
    if (!elf || !tm) {
        if (elf) recomp::mem::hle_free(elf);
        if (tm) recomp::mem::hle_free(tm);
        c->gpr[0] = 0;
        return;
    }
    auto write_wstring = [](uint8_t* dst, size_t capacity_chars, const std::string& text) {
        std::memset(dst, 0, capacity_chars * sizeof(char16_t));
        const std::u16string wide = recomp::io::utf8_to_utf16(text);
        const size_t n = std::min(wide.size(), capacity_chars - 1);
        std::memcpy(dst, wide.data(), n * sizeof(char16_t));
    };
    auto write_u16 = [](uint8_t* dst, size_t offset, uint16_t value) {
        std::memcpy(dst + offset, &value, sizeof(value));
    };
    auto write_u32 = [](uint8_t* dst, size_t offset, uint32_t value) {
        std::memcpy(dst + offset, &value, sizeof(value));
    };
    uint64_t enum_result = 1;
    for (const auto& face : faces) {
        if (!wanted.empty() && lower_ascii(face.family) != wanted) continue;
        std::memset(elf, 0, 400);
        std::memset(tm, 0, 160);
        const int32_t h = std::max(1, std::abs(requested_height));
        write_u32(elf, 0, static_cast<uint32_t>(requested_height));
        write_u32(elf, 16, static_cast<uint32_t>(face.weight));
        elf[20] = face.italic ? 1u : 0u;
        elf[23] = face.charset;
        elf[24] = 4u; // OUT_TT_PRECIS
        elf[26] = 5u; // CLEARTYPE_QUALITY
        elf[27] = static_cast<uint8_t>((face.mono ? 0x31u : (face.serif ? 0x12u : 0x22u)));
        write_wstring(elf + 28, 32, face.family);
        write_wstring(elf + 92, 64, face.style == "Regular" ? face.family : face.family + " " + face.style);
        write_wstring(elf + 220, 32, face.style);
        write_wstring(elf + 284, 32, face.charset == 128u ? "Japanese" :
                                         face.charset == 134u ? "Simplified Chinese" :
                                         face.charset == 136u ? "Traditional Chinese" : "Western");
        const uint32_t ascent = static_cast<uint32_t>(std::max(1, h * 4 / 5));
        const uint32_t descent = static_cast<uint32_t>(std::max(0, h - static_cast<int32_t>(ascent)));
        write_u32(tm, 0, static_cast<uint32_t>(h));
        write_u32(tm, 4, ascent);
        write_u32(tm, 8, descent);
        write_u32(tm, 20, static_cast<uint32_t>(std::max(1, h / 2)));
        write_u32(tm, 24, static_cast<uint32_t>(h));
        write_u32(tm, 28, static_cast<uint32_t>(face.weight));
        write_u32(tm, 36, 96u);
        write_u32(tm, 40, 96u);
        write_u16(tm, 44, 0x20u);
        write_u16(tm, 46, 0xFFFEu);
        write_u16(tm, 48, static_cast<uint16_t>(u'?'));
        write_u16(tm, 50, static_cast<uint16_t>(u' '));
        tm[52] = face.italic ? 1u : 0u;
        // Win32 TEXTMETRIC.tmPitchAndFamily inverts the fixed/variable pitch bit
        // relative to LOGFONT.lfPitchAndFamily: TMPF_FIXED_PITCH (0x01) means
        // variable-pitch (proportional). Always advertise vector + TrueType.
        const uint8_t tm_pitch = static_cast<uint8_t>((face.mono ? 0x00u : 0x01u) | 0x02u | 0x04u);
        tm[55] = static_cast<uint8_t>((elf[27] & 0xF0u) | tm_pitch);
        tm[56] = face.charset;
        write_u32(tm, 60, 0x00040000u); // NTM_TT_OPENTYPE
        write_u32(tm, 64, 1000u);
        write_u32(tm, 68, static_cast<uint32_t>(h));
        write_u32(tm, 72, static_cast<uint32_t>(std::max(1, h / 2)));
        enum_result = call_guest_from_host(callback, reinterpret_cast<uint64_t>(elf),
                                           reinterpret_cast<uint64_t>(tm), 4u /*TRUETYPE_FONTTYPE*/,
                                           callback_lparam);
        if (enum_result == 0) break;
    }
    recomp::mem::hle_free(elf);
    recomp::mem::hle_free(tm);
    c->gpr[0] = enum_result;
}
void gdi_GetFontData(CPUContext* c) {
    note_api(2, "gdi32!GetFontData");
    c->gpr[0] = recomp::gui::GdiManager::instance().get_font_data(
        a1(c), static_cast<uint32_t>(a2(c)), static_cast<uint32_t>(a3(c)),
        ptr_of<void>(a4(c)), static_cast<uint32_t>(a5(c)));
}
void gdi_GetTextMetricsW(CPUContext* c) {
    note_api(2, "gdi32!GetTextMetricsW");
    auto* tm = ptr_of<int32_t>(a2(c));
    if (!tm) { c->gpr[0] = 0; return; }
    std::memset(tm, 0, 60u);
    int32_t cx = 8, cy = 16;
    static const char16_t kSample[] = {u'A', 0};
    recomp::gui::GdiManager::instance().get_text_extent_point32_w(a1(c), kSample, 1, &cx, &cy);
    const int32_t h = std::max<int32_t>(1, cy);
    const int32_t descent = std::max<int32_t>(1, h / 5);
    const int32_t ascent = std::max<int32_t>(1, h - descent);
    const int32_t ave_w = std::max<int32_t>(1, cx);
    tm[0] = h;                          // tmHeight
    tm[1] = ascent;                     // tmAscent
    tm[2] = descent;                    // tmDescent
    tm[5] = ave_w;                      // tmAveCharWidth
    tm[6] = std::max<int32_t>(ave_w, h);// tmMaxCharWidth
    tm[7] = 400;                        // tmWeight
    c->gpr[0] = 1ULL;
}
void gdi_GetTextExtentPoint32W(CPUContext* c) {
    note_api(2, "gdi32!GetTextExtentPoint32W");
    int32_t cx = 0, cy = 0;
    const bool ok = recomp::gui::GdiManager::instance().get_text_extent_point32_w(
        a1(c), ptr_of<const char16_t>(a2(c)), static_cast<int32_t>(a3(c)), &cx, &cy);
    if (a4(c)) {
        auto* sz = ptr_of<int32_t>(a4(c));
        sz[0] = cx; sz[1] = cy;
    }
    c->gpr[0] = ok ? 1ULL : 0ULL;
}
void gdi_GetTextExtentExPointW(CPUContext* c) {
    note_api(2, "gdi32!GetTextExtentExPointW");
    const auto* txt = ptr_of<const char16_t>(a2(c));
    const int32_t cnt = static_cast<int32_t>(a3(c));
    const int32_t max_ext = static_cast<int32_t>(a4(c));
    auto* lpn_fit = ptr_of<int32_t>(a5(c));
    auto* alp_dx = ptr_of<int32_t>(a6(c));
    auto* out_sz = ptr_of<int32_t>(a7(c));
    int32_t cx = 0, cy = 16;
    recomp::gui::GdiManager::instance().get_text_extent_point32_w(a1(c), txt, cnt, &cx, &cy);
    int32_t fit = cnt;
    if (alp_dx && cnt > 0) {
        const int32_t step = std::max(1, cx / std::max(1, cnt));
        fit = 0;
        for (int32_t i = 0; i < cnt; ++i) {
            const int32_t cum = (i + 1) * step;
            alp_dx[i] = cum;
            if (max_ext <= 0 || cum <= max_ext) fit = i + 1;
        }
    }
    if (lpn_fit) *lpn_fit = fit;
    if (out_sz) { out_sz[0] = cx; out_sz[1] = cy; }
    c->gpr[0] = 1ULL;
}
void gdi_ExtTextOutW(CPUContext* c) {
    note_api(2, "gdi32!ExtTextOutW");
    c->gpr[0] = recomp::gui::GdiManager::instance().ext_text_out_w(
        a1(c), static_cast<int32_t>(a2(c)), static_cast<int32_t>(a3(c)),
        ptr_of<const char16_t>(a6(c)), static_cast<int32_t>(a7(c)), ptr_of<const int32_t>(a8(c))) ? 1ULL : 0ULL;
}
void gdi_GetICMProfileW(CPUContext* c) {
    note_api(2, "gdi32!GetICMProfileW");
    c->gpr[0] = recomp::gui::hle_GetICMProfileW(a1(c), ptr_of<uint32_t>(a2(c)), ptr_of<char16_t>(a3(c))) ? 1ULL : 0ULL;
}
void gdi_CreateRectRgn(CPUContext* c) {
    note_api(2, "gdi32!CreateRectRgn");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_rgn;
    u32_aux().next_rgn += 4ULL;
    u32_aux().regions[h] = recomp::gui::gdi_rect_region(recomp::gui::WinRect{
        static_cast<int32_t>(a1(c)), static_cast<int32_t>(a2(c)),
        static_cast<int32_t>(a3(c)), static_cast<int32_t>(a4(c))});
    c->gpr[0] = h;
}
void gdi_CreateRectRgnIndirect(CPUContext* c) {
    note_api(2, "gdi32!CreateRectRgnIndirect");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_rgn;
    u32_aux().next_rgn += 4ULL;
    const auto* src = ptr_of<const recomp::gui::WinRect>(a1(c));
    u32_aux().regions[h] = recomp::gui::gdi_rect_region(src ? *src : recomp::gui::WinRect{0, 0, 0, 0});
    c->gpr[0] = h;
}
void gdi_ExtCreateRegion(CPUContext* c) {
    note_api(2, "gdi32!ExtCreateRegion");
    const uint32_t byte_count = static_cast<uint32_t>(a2(c));
    const uint64_t data_va = a3(c);
    recomp::gui::GdiXformF xform{};
    const recomp::gui::GdiXformF* transform = nullptr;
    if (a1(c) != 0) {
    if (!recomp::is_valid_guest_range(a1(c), sizeof(xform))) {
            c->gpr[0] = 0;
            return;
        }
        std::memcpy(&xform, reinterpret_cast<const void*>(static_cast<uintptr_t>(a1(c))), sizeof(xform));
        transform = &xform;
    }
    recomp::gui::GdiRegionRects region;
    if (data_va == 0 || !recomp::is_valid_guest_range(data_va, byte_count) ||
        !recomp::gui::gdi_region_from_rgndata(
            reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(data_va)), byte_count,
            transform, &region)) {
        c->gpr[0] = 0;
        return;
    }
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_rgn;
    u32_aux().next_rgn += 4ULL;
    u32_aux().regions[h] = std::move(region);
    c->gpr[0] = h;
}
void gdi_CombineRgn(CPUContext* c) {
    note_api(2, "gdi32!CombineRgn");
    auto& aux = u32_aux();
    std::lock_guard<std::mutex> lk(aux.mu);
    auto dst = aux.regions.find(a1(c));
    auto src1 = aux.regions.find(a2(c));
    if (dst == aux.regions.end() || src1 == aux.regions.end()) {
        c->gpr[0] = recomp::gui::kRgnError;
        return;
    }
    const int32_t mode = static_cast<int32_t>(static_cast<uint32_t>(a4(c)));
    recomp::gui::GdiRegionRects result;
    if (mode == recomp::gui::kRgnCopy) {
        result = src1->second;
    } else {
        auto src2 = aux.regions.find(a3(c));
        if (mode < recomp::gui::kRgnAnd || mode > recomp::gui::kRgnDiff || src2 == aux.regions.end()) {
            c->gpr[0] = recomp::gui::kRgnError;
            return;
        }
        result = recomp::gui::gdi_combine_regions(src1->second, src2->second, mode);
    }
    dst->second = std::move(result);
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(recomp::gui::gdi_region_type(dst->second)));
}
void gdi_SelectClipRgn(CPUContext* c) {
    note_api(2, "gdi32!SelectClipRgn");
    auto& gdi = recomp::gui::GdiManager::instance();
    bool ok = false;
    if (a2(c) == 0) {
        ok = gdi.reset_clip_region(a1(c));
    } else {
        recomp::gui::GdiRegionRects region;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(u32_aux().mu);
            auto it = u32_aux().regions.find(a2(c));
            if (it != u32_aux().regions.end()) {
                found = true;
                region = it->second;
            }
        }
        ok = found && gdi.select_clip_region(a1(c), region, recomp::gui::kRgnCopy);
    }
    c->gpr[0] = ok ? static_cast<uint64_t>(static_cast<int64_t>(gdi.clip_region_type(a1(c))))
                   : static_cast<uint64_t>(static_cast<int64_t>(recomp::gui::kRgnError));
}
void gdi_ExtSelectClipRgn(CPUContext* c) {
    note_api(2, "gdi32!ExtSelectClipRgn");
    auto& gdi = recomp::gui::GdiManager::instance();
    const int32_t mode = static_cast<int32_t>(static_cast<uint32_t>(a3(c)));
    bool ok = false;
    if (a2(c) == 0) {
        if (mode == recomp::gui::kRgnCopy) ok = gdi.reset_clip_region(a1(c));
        else ok = gdi.clip_region_type(a1(c)) != recomp::gui::kRgnError;
    } else {
        recomp::gui::GdiRegionRects region;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(u32_aux().mu);
            auto it = u32_aux().regions.find(a2(c));
            if (it != u32_aux().regions.end()) {
                found = true;
                region = it->second;
            }
        }
        ok = found && gdi.select_clip_region(a1(c), region, mode);
    }
    c->gpr[0] = ok ? static_cast<uint64_t>(static_cast<int64_t>(gdi.clip_region_type(a1(c))))
                   : static_cast<uint64_t>(static_cast<int64_t>(recomp::gui::kRgnError));
}
void gdi_OffsetClipRgn(CPUContext* c) {
    note_api(2, "gdi32!OffsetClipRgn");
    auto& gdi = recomp::gui::GdiManager::instance();
    const bool ok = gdi.offset_clip_region(
        a1(c), static_cast<int32_t>(static_cast<uint32_t>(a2(c))),
        static_cast<int32_t>(static_cast<uint32_t>(a3(c))));
    c->gpr[0] = ok ? static_cast<uint64_t>(static_cast<int64_t>(gdi.clip_region_type(a1(c))))
                   : static_cast<uint64_t>(static_cast<int64_t>(recomp::gui::kRgnError));
}

// ============================================================================
// ADVAPI32 / SHELL32 / ole32 / IMM32 / SHLWAPI / COMCTL32 / mscms / RPCRT4 / wintab32 / dwmapi
// ============================================================================
void adv_RegOpenKeyExW(CPUContext* c) {
    note_api(3, "advapi32!RegOpenKeyExW");
    c->gpr[0] = VirtualRegistry::instance().open_key_w(a1(c), ptr_of<const char16_t>(a2(c)), ptr_of<uint64_t>(a5(c)));
}
void adv_RegCloseKey(CPUContext* c) { note_api(3, "advapi32!RegCloseKey"); c->gpr[0] = VirtualRegistry::instance().close_key(a1(c)); }
void adv_RegQueryValueExW(CPUContext* c) {
    note_api(3, "advapi32!RegQueryValueExW");
    c->gpr[0] = VirtualRegistry::instance().query_value_w(
        a1(c), ptr_of<const char16_t>(a2(c)), ptr_of<uint32_t>(a4(c)), ptr_of<void>(a5(c)), ptr_of<uint32_t>(a6(c)));
}
void adv_RegEnumValueW(CPUContext* c) {
    note_api(3, "advapi32!RegEnumValueW");
    c->gpr[0] = VirtualRegistry::instance().enum_value_w(
        a1(c), static_cast<uint32_t>(a2(c)), ptr_of<char16_t>(a3(c)), ptr_of<uint32_t>(a4(c)),
        ptr_of<uint32_t>(a6(c)), ptr_of<void>(a7(c)), ptr_of<uint32_t>(a8(c)));
}
void adv_OpenProcessToken(CPUContext* c) {
    note_api(3, "advapi32!OpenProcessToken");
    c->gpr[0] = hle_OpenProcessToken(a1(c), static_cast<uint32_t>(a2(c)), ptr_of<uint64_t>(a3(c))) ? 1ULL : 0ULL;
}
void adv_GetTokenInformation(CPUContext* c) {
    note_api(3, "advapi32!GetTokenInformation");
    c->gpr[0] = hle_GetTokenInformation(a1(c), static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)),
                                        static_cast<uint32_t>(a4(c)), ptr_of<uint32_t>(a5(c))) ? 1ULL : 0ULL;
}
void adv_AllocateAndInitializeSid(CPUContext* c) {
    note_api(3, "advapi32!AllocateAndInitializeSid");
    c->gpr[0] = hle_AllocateAndInitializeSid(static_cast<uint8_t>(a2(c)), static_cast<uint32_t>(a3(c)),
                                             static_cast<uint32_t>(a4(c)), ptr_of<uint64_t>(a11(c))) ? 1ULL : 0ULL;
}
void adv_EqualSid(CPUContext* c) { note_api(3, "advapi32!EqualSid"); c->gpr[0] = hle_EqualSid(a1(c), a2(c)) ? 1ULL : 0ULL; }
void adv_FreeSid(CPUContext* c) { note_api(3, "advapi32!FreeSid"); c->gpr[0] = hle_FreeSid(a1(c)); }

void sh32_SHGetSpecialFolderPathW(CPUContext* c) {
    note_api(3, "shell32!SHGetSpecialFolderPathW");
    auto* dst = ptr_of<char16_t>(a2(c));
    const int32_t csidl = static_cast<int32_t>(a3(c)) & 0xFF;
    std::u16string path = u"C:\\Users\\sai2\\Documents";
    if (csidl == 0x001A /*CSIDL_APPDATA*/) path = u"C:\\Users\\sai2\\AppData\\Roaming";
    else if (csidl == 0x001C /*CSIDL_LOCAL_APPDATA*/) path = u"C:\\Users\\sai2\\AppData\\Local";
    else if (csidl == 0x0026 /*CSIDL_PROGRAM_FILES*/) path = u"C:\\Program Files";
    else if (csidl == 0x0028 /*CSIDL_PROFILE*/) path = u"C:\\Users\\sai2";
    copy_u16_to_guest(dst, 260, path);
    c->gpr[0] = 1ULL;
}
void sh32_CommandLineToArgvW(CPUContext* c) {
    note_api(3, "shell32!CommandLineToArgvW");
    const std::u16string cmd = a1(c) ? std::u16string(ptr_of<const char16_t>(a1(c))) : u"sai2.exe";
    auto* block = static_cast<uint8_t*>(recomp::mem::hle_calloc(1, 16u + (cmd.size() + 2u) * sizeof(char16_t)));
    if (!block) { c->gpr[0] = 0; return; }
    const uint64_t str_va = reinterpret_cast<uintptr_t>(block + 16u);
    std::memcpy(block + 16u, cmd.data(), cmd.size() * sizeof(char16_t));
    std::memcpy(block, &str_va, 8);
    if (a2(c)) *ptr_of<int32_t>(a2(c)) = 1;
    c->gpr[0] = reinterpret_cast<uintptr_t>(block);
}
void sh32_ret_zero(CPUContext* c) { note_api(3, "shell32!stub_zero"); c->gpr[0] = 0ULL; }

void ole_ret_s_ok(CPUContext* c) { note_api(3, "ole32!S_OK"); c->gpr[0] = 0ULL; }
void ole_StringFromIID(CPUContext* c) {
    note_api(3, "ole32!StringFromIID");
    const std::u16string g = u"{00000000-0000-0000-0000-000000000000}";
    auto* p = static_cast<char16_t*>(recomp::dialog::hle_co_task_mem_alloc((g.size() + 1) * sizeof(char16_t)));
    if (p) {
        std::memcpy(p, g.data(), g.size() * sizeof(char16_t));
        p[g.size()] = 0;
        if (a2(c)) *ptr_of<uint64_t>(a2(c)) = reinterpret_cast<uintptr_t>(p);
        c->gpr[0] = 0ULL;
        return;
    }
    c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); // E_OUTOFMEMORY
}

void imm_ImmGetContext(CPUContext* c) {
    note_api(3, "imm32!ImmGetContext");
    c->gpr[0] = recomp::input::ImeBridge::instance().imm_get_context(a1(c));
}
void imm_ImmGetCompositionStringW(CPUContext* c) {
    note_api(3, "imm32!ImmGetCompositionStringW");
    recomp::input::ImeBridge::instance().note_imm_call(7);
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(recomp::input::ImeBridge::instance().imm_get_composition_string_w(
        static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)), static_cast<uint32_t>(a4(c)))));
}
void imm_ImmReleaseContext(CPUContext* c) {
    note_api(3, "imm32!ImmReleaseContext");
    recomp::input::ImeBridge::instance().note_imm_call(1);
    c->gpr[0] = 1ULL;
}
void imm_ImmAssociateContext(CPUContext* c) {
    note_api(3, "imm32!ImmAssociateContext");
    c->gpr[0] = recomp::input::ImeBridge::instance().imm_associate_context(a1(c), a2(c));
}
void imm_ImmAssociateContextEx(CPUContext* c) {
    note_api(3, "imm32!ImmAssociateContextEx");
    c->gpr[0] = recomp::input::ImeBridge::instance().imm_associate_context_ex(
        a1(c), a2(c), static_cast<uint32_t>(a3(c))) ? 1ULL : 0ULL;
}
void imm_ImmSetCompositionWindow(CPUContext* c) {
    note_api(3, "imm32!ImmSetCompositionWindow");
    recomp::input::ImeBridge::instance().note_imm_call(4);
    c->gpr[0] = 1ULL;
}
void imm_ImmSetCompositionFontW(CPUContext* c) {
    note_api(3, "imm32!ImmSetCompositionFontW");
    recomp::input::ImeBridge::instance().note_imm_call(5);
    c->gpr[0] = 1ULL;
}
void imm_ImmNotifyIME(CPUContext* c) {
    note_api(3, "imm32!ImmNotifyIME");
    c->gpr[0] = recomp::input::ImeBridge::instance().imm_notify_ime(
        a1(c), static_cast<uint32_t>(a2(c)), static_cast<uint32_t>(a3(c)),
        static_cast<uint32_t>(a4(c))) ? 1ULL : 0ULL;
}

void shlw_PathCanonicalizeW(CPUContext* c) {
    note_api(3, "shlwapi!PathCanonicalizeW");
    const auto* src = ptr_of<const char16_t>(a2(c));
    copy_u16_to_guest(ptr_of<char16_t>(a1(c)), 260, src ? std::u16string(src) : std::u16string());
    c->gpr[0] = 1ULL;
}
void shlw_PathIsRelativeW(CPUContext* c) {
    note_api(3, "shlwapi!PathIsRelativeW");
    const auto* s = ptr_of<const char16_t>(a1(c));
    const bool abs = s && ((s[0] == u'\\' || s[0] == u'/') || (s[0] != 0 && s[1] == u':'));
    c->gpr[0] = abs ? 0ULL : 1ULL;
}
// A path-aware IShellFolder/IEnumIDList for SAI's own Open browser. SAI walks
// real shell PIDLs and calls shell32!SHGetDataFromIDListW for each entry; a
// desktop-only placeholder leaves its path field, folder tree and file view blank.
namespace shell_hle {

constexpr uint16_t kPidlMagic = 0x5346u;
constexpr uint16_t kItemComponent = 1u;
constexpr uint16_t kItemDrive = 2u;
constexpr uint16_t kItemUsersFiles = 3u;

struct DeleteConfirmState {
    std::mutex mu;
    recomp::host::HostDeleteConfirmCallback cb;
};

DeleteConfirmState& delete_confirm_state() {
    static DeleteConfirmState s;
    return s;
}

struct PidlItemHeader {
    uint16_t cb;
    uint16_t magic;
    uint16_t kind;
    uint16_t name_chars; // including the NUL terminator
};
static_assert(sizeof(PidlItemHeader) == 8);

struct PidlComponent {
    uint16_t kind;
    std::u16string name;
};

struct FolderState {
    std::u16string path; // empty for the desktop; "C:\\" for a drive root
    uint32_t refs = 1;
    bool immortal = false; // cached desktop singleton
};

struct EnumState {
    std::vector<std::u16string> names;
    size_t cursor = 0;
    uint32_t refs = 1;
};

std::mutex& shell_mu() {
    static std::mutex mu;
    return mu;
}

std::unordered_map<uint64_t, FolderState>& folders() {
    static std::unordered_map<uint64_t, FolderState> f;
    return f;
}

std::unordered_map<uint64_t, EnumState>& enums() {
    static std::unordered_map<uint64_t, EnumState> e;
    return e;
}

std::u16string lower_u16(std::u16string s) {
    for (char16_t& ch : s) {
        if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch - u'A' + u'a');
    }
    return s;
}

bool stat_host_path(const std::u16string& win_path, std::string* out_host, struct stat* out_st) {
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(win_path.c_str()), true);
    struct stat st{};
    if (stat(host.c_str(), &st) != 0) return false;
    if (out_host) *out_host = host;
    if (out_st) *out_st = st;
    return true;
}

bool is_dir_host(const std::u16string& win_path, std::string* out_host = nullptr, struct stat* out_st = nullptr) {
    struct stat st{};
    if (!stat_host_path(win_path, out_host, &st)) return false;
    if (out_st) *out_st = st;
    return S_ISDIR(st.st_mode);
}

std::u16string join_path(const std::u16string& base, const std::u16string& leaf) {
    if (base.empty()) return leaf;
    if (leaf.empty()) return base;
    if (base.back() == u'\\') return base + leaf;
    return base + u"\\" + leaf;
}

bool is_protected_shell_root(const std::u16string& win_path, bool users_files = false) {
    std::u16string norm = win_path;
    for (char16_t& ch : norm) if (ch == u'/') ch = u'\\';
    while (norm.size() > 4u && (norm.rfind(u"\\\\?\\", 0) == 0u || norm.rfind(u"\\??\\", 0) == 0u)) {
        norm.erase(0, 4u);
    }
    while (!norm.empty() && norm.back() == u'\\') norm.pop_back();
    if (norm.empty()) return true;
    if (norm.size() == 2u && norm[1] == u':') return true;
    const std::u16string low = lower_u16(norm);
    if (users_files && low == u"c:\\users\\sai2") return true;
    if (low == u"s:\\saf") return true;
    return false;
}

bool is_valid_windows_filename(const std::u16string& name) {
    if (name.empty() || name == u"." || name == u"..") return false;
    if (name.back() == u' ' || name.back() == u'.') return false;
    for (char16_t ch : name) {
        if (ch < 0x20u) return false;
        switch (ch) {
        case u'\\': case u'/': case u':': case u'*':
        case u'?': case u'"': case u'<': case u'>': case u'|':
            return false;
        default:
            break;
        }
    }
    const size_t dot = name.find(u'.');
    std::u16string stem = lower_u16(dot == std::u16string::npos ? name : name.substr(0, dot));
    while (!stem.empty() && stem.back() == u' ') stem.pop_back();
    if (stem == u"con" || stem == u"prn" || stem == u"aux" || stem == u"nul") return false;
    if (stem.size() == 4u &&
        ((stem[0] == u'c' && stem[1] == u'o' && stem[2] == u'm') ||
         (stem[0] == u'l' && stem[1] == u'p' && stem[2] == u't')) &&
        stem[3] >= u'1' && stem[3] <= u'9') {
        return false;
    }
    return true;
}

std::u16string extract_win_leaf(const std::u16string& path) {
    std::u16string norm = path;
    while (!norm.empty() && (norm.back() == u'\\' || norm.back() == u'/')) norm.pop_back();
    const size_t sep = norm.find_last_of(u"\\/");
    return (sep == std::u16string::npos) ? norm : norm.substr(sep + 1);
}

uint32_t compute_sfgao(const std::u16string& target, const std::u16string& leaf,
                       bool users_files, const struct stat& st) {
    using namespace recomp::win32;
    const bool is_dir = S_ISDIR(st.st_mode);
    const bool protected_root = is_protected_shell_root(target, users_files);
    uint32_t bits = kSfgaoFileSystem;
    if (is_dir) {
        bits |= kSfgaoFolder | kSfgaoHasSubfolder | kSfgaoDropTarget;
    }
    if (!protected_root) {
        bits |= kSfgaoCanCopy | kSfgaoCanMove | kSfgaoCanRename | kSfgaoCanDelete;
    }
    if (!leaf.empty() && leaf.front() == u'.') {
        bits |= kSfgaoHidden;
    }
    return bits;
}

std::string resolve_parent_plus_leaf_host(const std::u16string& win_path) {
    const std::string utf8 = recomp::io::utf16_to_utf8(win_path.c_str());
    const size_t sep = utf8.find_last_of("\\/");
    if (sep != std::string::npos && sep + 1 < utf8.size()) {
        const std::string parent_host = resolve_win_path_to_host(utf8.substr(0, sep), true);
        return parent_host + "/" + utf8.substr(sep + 1);
    }
    return resolve_win_path_to_host(utf8, false);
}

bool is_same_or_descendant_host(const std::string& ancestor, const std::string& candidate) {
    if (ancestor.empty() || candidate.size() < ancestor.size()) return false;
    if (candidate.compare(0, ancestor.size(), ancestor) != 0) return false;
    return candidate.size() == ancestor.size() || candidate[ancestor.size()] == '/';
}

#if defined(__linux__) || defined(__ANDROID__)
bool delete_host_tree(const std::string& path, int depth = 0) {
    if (depth > 64 || path.empty() || path == "/") return false;
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path.c_str()) == 0;
    }
    DIR* dir = opendir(path.c_str());
    if (!dir) return false;
    bool all_ok = true;
    while (struct dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        if (!delete_host_tree(path + "/" + name, depth + 1)) {
            all_ok = false;
        }
    }
    closedir(dir);
    return all_ok && (rmdir(path.c_str()) == 0);
}

bool ensure_host_dir_recursive(const std::string& dir_path) {
    if (dir_path.empty()) return false;
    struct stat st{};
    if (stat(dir_path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    const size_t slash = dir_path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        if (!ensure_host_dir_recursive(dir_path.substr(0, slash))) return false;
    }
    return mkdir(dir_path.c_str(), 0755) == 0 || errno == EEXIST;
}

bool copy_host_file(const std::string& src, const std::string& dst) {
    const size_t slash = dst.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        if (!ensure_host_dir_recursive(dst.substr(0, slash))) return false;
    }
    std::FILE* fi = std::fopen(src.c_str(), "rb");
    if (!fi) return false;
    std::FILE* fo = std::fopen(dst.c_str(), "wb");
    if (!fo) {
        std::fclose(fi);
        return false;
    }
    uint8_t buf[16384];
    size_t n = 0;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof(buf), fi)) > 0) {
        if (std::fwrite(buf, 1, n, fo) != n) {
            ok = false;
            break;
        }
    }
    if (std::ferror(fi)) ok = false;
    std::fclose(fo);
    std::fclose(fi);
    return ok;
}

bool copy_host_tree(const std::string& src, const std::string& dst, int depth = 0) {
    if (depth > 64 || src.empty() || dst.empty()) return false;
    if (is_same_or_descendant_host(src, dst)) return false;
    struct stat st{};
    if (lstat(src.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) {
        return copy_host_file(src, dst);
    }
    if (!ensure_host_dir_recursive(dst)) return false;
    DIR* dir = opendir(src.c_str());
    if (!dir) return false;
    bool all_ok = true;
    while (struct dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        if (!copy_host_tree(src + "/" + name, dst + "/" + name, depth + 1)) {
            all_ok = false;
        }
    }
    closedir(dir);
    return all_ok;
}
#endif

std::u16string make_unique_collision_win_path(const std::u16string& desired_win, bool is_dir) {
    struct stat st{};
    if (!stat_host_path(desired_win, nullptr, &st)) return desired_win;
    const size_t sep = desired_win.find_last_of(u"\\/");
    const std::u16string parent = (sep == std::u16string::npos) ? std::u16string() : desired_win.substr(0, sep);
    const std::u16string leaf = (sep == std::u16string::npos) ? desired_win : desired_win.substr(sep + 1);
    std::u16string stem = leaf;
    std::u16string ext;
    if (!is_dir) {
        const size_t dot = leaf.find_last_of(u'.');
        if (dot != std::u16string::npos && dot > 0) {
            stem = leaf.substr(0, dot);
            ext = leaf.substr(dot);
        }
    }
    for (int n = 2; n < 10000; ++n) {
        const std::u16string suffix = u" (" + recomp::io::utf8_to_utf16(std::to_string(n)) + u")";
        const std::u16string cand = join_path(parent, stem + suffix + ext);
        if (!stat_host_path(cand, nullptr, &st)) return cand;
    }
    return desired_win;
}

std::vector<std::u16string> read_double_nul_u16_list(uint64_t va) {
    std::vector<std::u16string> out;
    if (!va) return out;
    const auto* p = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(va));
    constexpr size_t kMaxPaths = 4096u;
    constexpr size_t kMaxChars = 32768u;
    while (out.size() < kMaxPaths && *p != 0) {
        size_t len = 0;
        while (len < kMaxChars && p[len] != 0) ++len;
        if (len == 0 || len == kMaxChars) break;
        std::u16string item(p, len);
        for (char16_t& ch : item) if (ch == u'/') ch = u'\\';
        while (item.size() > 3u && item.back() == u'\\') item.pop_back();
        if (!item.empty()) out.push_back(std::move(item));
        p += len + 1u;
    }
    return out;
}

bool make_pidl(const std::vector<PidlComponent>& comps, uint64_t* out_va) {
    if (!out_va) return false;
    size_t bytes = 0;
    for (const auto& comp : comps) {
        // UTF-16 NUL included, DWORD aligned so the next SHITEMID is aligned.
        const size_t cb = (sizeof(PidlItemHeader) + (comp.name.size() + 1u) * sizeof(char16_t) + 3u) & ~size_t(3u);
        if (cb > 0xFFFFu) return false;
        bytes += cb;
    }
    bytes += sizeof(uint16_t); // terminal cb == 0
    auto* block = static_cast<uint8_t*>(recomp::mem::hle_calloc(1u, bytes));
    if (!block) return false;
    size_t pos = 0;
    for (const auto& comp : comps) {
        const size_t cb = (sizeof(PidlItemHeader) + (comp.name.size() + 1u) * sizeof(char16_t) + 3u) & ~size_t(3u);
        PidlItemHeader h{};
        h.cb = static_cast<uint16_t>(cb);
        h.magic = kPidlMagic;
        h.kind = comp.kind;
        h.name_chars = static_cast<uint16_t>(comp.name.size() + 1u);
        std::memcpy(block + pos, &h, sizeof(h));
        std::memcpy(block + pos + sizeof(h), comp.name.data(), comp.name.size() * sizeof(char16_t));
        pos += cb;
    }
    *out_va = reinterpret_cast<uintptr_t>(block);
    return true;
}

bool decode_pidl(uint64_t pidl_va, const std::u16string& base, std::u16string* out_path,
                 std::u16string* out_leaf = nullptr, bool* out_users_files = nullptr) {
    std::u16string cur = base;
    std::u16string leaf;
    bool users_files = false;
    if (!pidl_va) {
        if (out_path) *out_path = cur;
        if (out_leaf) *out_leaf = leaf;
        if (out_users_files) *out_users_files = false;
        return true;
    }
    const auto* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(pidl_va));
    for (;;) {
        uint16_t cb = 0;
        std::memcpy(&cb, p, sizeof(cb));
        if (cb == 0) break;
        if (cb < sizeof(PidlItemHeader) + sizeof(char16_t) || cb > 0xFFFFu) return false;
        PidlItemHeader h{};
        std::memcpy(&h, p, sizeof(h));
        if (h.magic != kPidlMagic || h.kind < kItemComponent ||
            h.kind > kItemUsersFiles || h.name_chars < 2u ||
            sizeof(h) + static_cast<size_t>(h.name_chars) * sizeof(char16_t) > h.cb) return false;
        std::u16string name(h.name_chars - 1u, u'\0');
        std::memcpy(name.data(), p + sizeof(h), name.size() * sizeof(char16_t));
        if (name.find(u'/') != std::u16string::npos || name.find(u'\\') != std::u16string::npos || name == u"." || name == u"..")
            return false;
        if (h.kind == kItemUsersFiles) {
            cur = u"C:\\Users\\sai2";
            leaf.clear();
            users_files = true;
        } else if (h.kind == kItemDrive) {
            if (name.size() < 2u || name[1] != u':') return false;
            cur = name.substr(0, 2) + u"\\";
            leaf.clear();
        } else {
            cur = join_path(cur, name);
            leaf = name;
        }
        p += h.cb;
    }
    if (out_path) *out_path = cur;
    if (out_leaf) *out_leaf = leaf;
    if (out_users_files) *out_users_files = users_files;
    return true;
}

bool folder_path(uint64_t obj, std::u16string* out) {
    std::lock_guard<std::mutex> lk(shell_mu());
    auto it = folders().find(obj);
    if (it == folders().end()) return false;
    if (out) *out = it->second.path;
    return true;
}

void split_absolute(const std::u16string& input, std::vector<PidlComponent>* comps) {
    std::vector<std::u16string> parts;
    std::u16string cur;
    for (char16_t ch : input) {
        if (ch == u'/' || ch == u'\\') {
            if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    std::vector<std::u16string> stack;
    for (auto& part : parts) {
        if (part == u".") continue;
        if (part == u"..") {
            if (stack.size() > 1u) stack.pop_back();
            continue;
        }
        if (stack.empty() && part.size() >= 2u && part[1] == u':') {
            if (part[0] >= u'a' && part[0] <= u'z') part[0] = static_cast<char16_t>(part[0] - u'a' + u'A');
        }
        stack.push_back(part);
    }
    for (size_t i = 0; i < stack.size(); ++i)
        comps->push_back(PidlComponent{i == 0 ? kItemDrive : kItemComponent, std::move(stack[i])});
}

void isf_QueryInterface(CPUContext* c) {
    if (a3(c)) *ptr_of<uint64_t>(a3(c)) = a1(c);
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        auto fit = folders().find(a1(c));
        if (fit != folders().end()) ++fit->second.refs;
        else {
            auto eit = enums().find(a1(c));
            if (eit != enums().end()) ++eit->second.refs;
        }
    }
    c->gpr[0] = 0ULL; // S_OK
}
void isf_AddRef(CPUContext* c) {
    uint32_t refs = 0;
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        auto fit = folders().find(a1(c));
        if (fit != folders().end()) refs = ++fit->second.refs;
        else {
            auto eit = enums().find(a1(c));
            if (eit != enums().end()) refs = ++eit->second.refs;
        }
    }
    c->gpr[0] = refs;
}
void isf_Release(CPUContext* c) {
    uint32_t refs = 0;
    bool release_object = false;
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        auto fit = folders().find(a1(c));
        if (fit != folders().end()) {
            if (fit->second.immortal) refs = 1;
            else if (--fit->second.refs == 0) { folders().erase(fit); release_object = true; }
            else refs = fit->second.refs;
        } else {
            auto eit = enums().find(a1(c));
            if (eit != enums().end()) {
                if (--eit->second.refs == 0) { enums().erase(eit); release_object = true; }
                else refs = eit->second.refs;
            }
        }
    }
    if (release_object) recomp::mem::hle_free(reinterpret_cast<void*>(static_cast<uintptr_t>(a1(c))));
    c->gpr[0] = refs;
}
void isf_NotImpl(CPUContext* c) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kENotImpl); }

} // namespace shell_hle

void isf_ParseDisplayName(CPUContext* c);
void isf_BindToObject(CPUContext* c);
void isf_EnumObjects(CPUContext* c);
void isf_GetAttributesOf(CPUContext* c);
void isf_GetDisplayNameOf(CPUContext* c);
void isf_SetNameOf(CPUContext* c);
void isf_EnumNext(CPUContext* c);
void isf_EnumNotImpl(CPUContext* c) { note_api(3, "IShellFolder::IEnumIDList_notimpl"); c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kENotImpl); }

uint64_t get_shell_folder_vtable() {
    static uint64_t vtbl = 0;
    std::lock_guard<std::mutex> lk(shell_hle::shell_mu());
    if (vtbl) return vtbl;
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto* v = static_cast<uint64_t*>(recomp::mem::hle_calloc(16, sizeof(uint64_t)));
    if (!v) return 0;
    for (int i = 0; i < 16; ++i) v[i] = mm.register_hle_export("shell32.dll", "__isf_NotImpl", &shell_hle::isf_NotImpl);
    v[0] = mm.register_hle_export("shell32.dll", "__isf_QI", &shell_hle::isf_QueryInterface);
    v[1] = mm.register_hle_export("shell32.dll", "__isf_AddRef", &shell_hle::isf_AddRef);
    v[2] = mm.register_hle_export("shell32.dll", "__isf_Release", &shell_hle::isf_Release);
    v[3] = mm.register_hle_export("shell32.dll", "__isf_ParseDisplayName", &isf_ParseDisplayName);
    v[4] = mm.register_hle_export("shell32.dll", "__isf_EnumObjects", &isf_EnumObjects);
    v[5] = mm.register_hle_export("shell32.dll", "__isf_BindToObject", &isf_BindToObject);
    v[9] = mm.register_hle_export("shell32.dll", "__isf_GetAttributesOf", &isf_GetAttributesOf);
    v[11] = mm.register_hle_export("shell32.dll", "__isf_GetDisplayNameOf", &isf_GetDisplayNameOf);
    v[12] = mm.register_hle_export("shell32.dll", "__isf_SetNameOf", &isf_SetNameOf);
    vtbl = reinterpret_cast<uintptr_t>(v);
    return vtbl;
}

uint64_t get_shell_enum_vtable() {
    static uint64_t vtbl = 0;
    std::lock_guard<std::mutex> lk(shell_hle::shell_mu());
    if (vtbl) return vtbl;
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto* v = static_cast<uint64_t*>(recomp::mem::hle_calloc(16, sizeof(uint64_t)));
    if (!v) return 0;
    for (int i = 0; i < 16; ++i) v[i] = mm.register_hle_export("shell32.dll", "__ienum_NotImpl", &isf_EnumNotImpl);
    v[0] = mm.register_hle_export("shell32.dll", "__ienum_QI", &shell_hle::isf_QueryInterface);
    v[1] = mm.register_hle_export("shell32.dll", "__ienum_AddRef", &shell_hle::isf_AddRef);
    v[2] = mm.register_hle_export("shell32.dll", "__ienum_Release", &shell_hle::isf_Release);
    v[3] = mm.register_hle_export("shell32.dll", "__ienum_Next", &isf_EnumNext);
    vtbl = reinterpret_cast<uintptr_t>(v);
    return vtbl;
}

uint64_t create_shell_folder(const std::u16string& path, bool immortal = false) {
    auto* obj = static_cast<uint64_t*>(recomp::mem::hle_calloc(2, sizeof(uint64_t)));
    if (!obj) return 0;
    obj[0] = get_shell_folder_vtable();
    if (!obj[0]) { recomp::mem::hle_free(obj); return 0; }
    std::lock_guard<std::mutex> lk(shell_hle::shell_mu());
    shell_hle::folders()[reinterpret_cast<uintptr_t>(obj)] = shell_hle::FolderState{path, 1u, immortal};
    return reinterpret_cast<uintptr_t>(obj);
}

uint64_t get_or_create_desktop_shell_folder() {
    static std::mutex mu;
    static uint64_t s_obj_va = 0;
    std::lock_guard<std::mutex> lk(mu);
    if (s_obj_va == 0) s_obj_va = create_shell_folder(u"", true);
    return s_obj_va;
}

void isf_ParseDisplayName(CPUContext* c) {
    note_api(3, "IShellFolder::ParseDisplayName");
    using namespace shell_hle;
    auto* ppidl = ptr_of<uint64_t>(a6(c));
    if (ppidl) *ppidl = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    const auto* raw_name = ptr_of<const char16_t>(a4(c));
    std::u16string input = raw_name ? std::u16string(raw_name) : std::u16string();
    for (char16_t& ch : input) if (ch == u'/') ch = u'\\';
    while (input.size() > 4u && input.rfind(u"\\\\?\\", 0) == 0u) input.erase(0, 4u);
    while (input.size() > 4u && input.rfind(u"\\??\\", 0) == 0u) input.erase(0, 4u);
    if (!ppidl) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEPointer); return; }
    std::vector<PidlComponent> comps;
    std::u16string target;
    const std::u16string guid = u"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}";
    if (base.empty()) {
        if (lower_u16(input).rfind(lower_u16(guid), 0) == 0u) {
            comps.push_back(PidlComponent{kItemUsersFiles, guid});
            target = u"C:\\Users\\sai2";
            std::u16string rest = input.substr(guid.size());
            while (!rest.empty() && rest.front() == u'\\') rest.erase(0, 1);
            if (!rest.empty()) {
                std::vector<PidlComponent> tail;
                split_absolute(u"C:\\" + rest, &tail);
                for (size_t i = 1; i < tail.size(); ++i) comps.push_back(std::move(tail[i]));
                target = join_path(target, rest);
            }
        } else if (input.size() >= 2u && input[1] == u':') {
            target = input;
            split_absolute(input, &comps);
        } else {
            c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
            return;
        }
    } else {
        std::u16string relative = input;
        if (relative.size() >= 2u && relative[1] == u':') {
            const std::u16string lower_base = lower_u16(base);
            const std::u16string lower_input = lower_u16(relative);
            if (lower_input.rfind(lower_base, 0) != 0u ||
                (lower_input.size() > lower_base.size() && lower_base.back() != u'\\' &&
                 lower_input[lower_base.size()] != u'\\')) {
                c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
                return;
            }
            relative = relative.substr(base.size());
        }
        while (!relative.empty() && relative.front() == u'\\') relative.erase(0, 1);
        target = join_path(base, relative);
        std::vector<PidlComponent> full;
        split_absolute(target, &full);
        std::vector<PidlComponent> base_parts;
        split_absolute(base, &base_parts);
        if (full.size() < base_parts.size() || base_parts.empty()) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
        comps.assign(full.begin() + static_cast<long>(base_parts.size()), full.end());
    }
    std::string target_host;
    struct stat target_st{};
    if (comps.empty() || !stat_host_path(target, &target_host, &target_st)) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrFileNotFound);
        return;
    }
    uint64_t pidl = 0;
    if (!make_pidl(comps, &pidl)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); return; }
    if (a5(c)) *ptr_of<uint32_t>(a5(c)) = static_cast<uint32_t>(input.size());
    if (a7(c)) {
        const bool is_users_files = !comps.empty() && comps.front().kind == kItemUsersFiles;
        const std::u16string leaf = extract_win_leaf(target);
        const uint32_t attributes = compute_sfgao(target, leaf, is_users_files, target_st);
        *ptr_of<uint32_t>(a7(c)) &= attributes;
    }
    *ppidl = pidl;
    c->gpr[0] = 0ULL;
}

void isf_BindToObject(CPUContext* c) {
    note_api(3, "IShellFolder::BindToObject");
    using namespace shell_hle;
    auto* ppv = ptr_of<uint64_t>(a5(c));
    if (!ppv) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEPointer); return; }
    *ppv = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    if (!a2(c)) {
        *ppv = a1(c);
        std::lock_guard<std::mutex> lk(shell_mu());
        auto fit = folders().find(a1(c));
        if (fit != folders().end()) ++fit->second.refs;
        c->gpr[0] = 0ULL;
        return;
    }
    std::u16string target;
    std::u16string leaf;
    if (!decode_pidl(a2(c), base, &target, &leaf)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    if (!is_dir_host(target)) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrFileNotFound);
        return;
    }
    const uint64_t obj = create_shell_folder(target);
    if (!obj) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); return; }
    *ppv = obj;
    c->gpr[0] = 0ULL;
}

void isf_EnumObjects(CPUContext* c) {
    note_api(3, "IShellFolder::EnumObjects");
    using namespace shell_hle;
    auto* ppenum = ptr_of<uint64_t>(a4(c));
    if (!ppenum) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEPointer); return; }
    *ppenum = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    std::vector<std::u16string> names;
    if (base.empty()) {
        if (flags & 0x20u) { names.push_back(u"C:"); names.push_back(u"S:"); }
    } else {
        std::string host;
        struct stat root_st{};
        if (!is_dir_host(base, &host, &root_st)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrPathNotFound); return; }
        DIR* dir = opendir(host.c_str());
        if (!dir) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrPathNotFound); return; }
        while (struct dirent* ent = readdir(dir)) {
            const std::string leaf = ent->d_name;
            if (leaf == "." || leaf == "..") continue;
            if (leaf[0] == '.' && !(flags & 0x80u)) continue;
            const std::string full = host + "/" + leaf;
            struct stat st{};
            if (stat(full.c_str(), &st) != 0) continue;
            const bool directory = S_ISDIR(st.st_mode);
            if (directory && !(flags & 0x20u)) continue;
            if (!directory && !(flags & 0x40u)) continue;
            names.push_back(recomp::io::utf8_to_utf16(leaf));
        }
        closedir(dir);
        std::sort(names.begin(), names.end(), [](const std::u16string& a, const std::u16string& b) {
            return lower_u16(a) < lower_u16(b);
        });
    }
    auto* obj = static_cast<uint64_t*>(recomp::mem::hle_calloc(2, sizeof(uint64_t)));
    if (!obj) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); return; }
    obj[0] = get_shell_enum_vtable();
    if (!obj[0]) { recomp::mem::hle_free(obj); c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); return; }
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        enums()[reinterpret_cast<uintptr_t>(obj)] = EnumState{names, 0};
    }
    *ppenum = reinterpret_cast<uintptr_t>(obj);
    c->gpr[0] = 0ULL;
}

void isf_EnumNext(CPUContext* c) {
    note_api(3, "IShellFolder::IEnumIDList::Next");
    using namespace shell_hle;
    const uint32_t celt = static_cast<uint32_t>(a2(c));
    auto* rgelt = ptr_of<uint64_t>(a3(c));
    auto* fetched = ptr_of<uint32_t>(a4(c));
    if (fetched) *fetched = 0;
    if (!rgelt && celt != 0) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEPointer); return; }
    uint32_t produced = 0;
    for (uint32_t i = 0; i < celt; ++i) rgelt[i] = 0;
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        auto it = enums().find(a1(c));
        if (it == enums().end()) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
        auto& state = it->second;
        for (uint32_t i = 0; i < celt && state.cursor < state.names.size(); ++i) {
            const std::u16string& leaf = state.names[state.cursor];
            const uint16_t kind = (leaf.size() == 2u && leaf[1] == u':') ? kItemDrive : kItemComponent;
            std::vector<PidlComponent> one{PidlComponent{kind, leaf}};
            uint64_t pidl = 0;
            if (!make_pidl(one, &pidl)) {
                if (fetched) *fetched = produced;
                c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory);
                return;
            }
            rgelt[i] = pidl;
            ++state.cursor;
            ++produced;
        }
    }
    if (fetched) *fetched = produced;
    c->gpr[0] = (produced == celt) ? 0ULL : 1ULL; // S_OK / S_FALSE
}

void isf_GetAttributesOf(CPUContext* c) {
    note_api(3, "IShellFolder::GetAttributesOf");
    using namespace shell_hle;
    const uint32_t cidl = static_cast<uint32_t>(a2(c));
    const auto* pidls = ptr_of<const uint64_t>(a3(c));
    auto* mask = ptr_of<uint32_t>(a4(c));
    if (!mask) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEPointer); return; }
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    uint32_t actual = cidl == 0 ? 0u : 0xFFFFFFFFu;
    for (uint32_t i = 0; i < cidl; ++i) {
        if (!pidls || !pidls[i]) { actual = 0; break; }
        std::u16string target;
        std::u16string leaf;
        bool users_files = false;
        if (!decode_pidl(pidls[i], base, &target, &leaf, &users_files)) { actual = 0; break; }
        struct stat st{};
        uint32_t bits = 0u;
        if (stat_host_path(target, nullptr, &st)) {
            bits = compute_sfgao(target, leaf, users_files, st);
        }
        actual &= bits;
    }
    *mask &= actual;
    c->gpr[0] = 0ULL;
}

void isf_SetNameOf(CPUContext* c) {
    note_api(3, "IShellFolder::SetNameOf");
    using namespace shell_hle;
    auto* ppidl_out = ptr_of<uint64_t>(a6(c));
    if (ppidl_out) *ppidl_out = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base) || base.empty()) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
        return;
    }
    std::u16string old_full, old_leaf;
    bool old_users = false;
    if (!a3(c) || !decode_pidl(a3(c), base, &old_full, &old_leaf, &old_users) ||
        old_leaf.empty() || is_protected_shell_root(old_full, old_users)) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
        return;
    }
    const auto* raw_name = ptr_of<const char16_t>(a4(c));
    if (!raw_name) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
        return;
    }
    const std::u16string new_name(raw_name);
    if (!is_valid_windows_filename(new_name)) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg);
        return;
    }
    std::string old_host;
    struct stat old_st{};
    if (!stat_host_path(old_full, &old_host, &old_st)) {
        c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrFileNotFound);
        return;
    }
    const std::u16string new_full = join_path(base, new_name);
    if (new_name != old_leaf) {
        const bool case_only = (lower_u16(new_name) == lower_u16(old_leaf));
        if (!case_only && stat_host_path(new_full, nullptr, nullptr)) {
            c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrAlreadyExists);
            return;
        }
#if defined(__linux__) || defined(__ANDROID__)
        const size_t slash = old_host.find_last_of('/');
        const std::string parent_host = (slash == std::string::npos)
            ? resolve_win_path_to_host(recomp::io::utf16_to_utf8(base.c_str()), true)
            : old_host.substr(0, slash);
        const std::string dst_host = parent_host + "/" + recomp::io::utf16_to_utf8(new_name.c_str());
        if (old_host != dst_host) {
            struct stat dst_st{};
            if (lstat(dst_host.c_str(), &dst_st) == 0 &&
                (dst_st.st_dev != old_st.st_dev || dst_st.st_ino != old_st.st_ino)) {
                c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrAlreadyExists);
                return;
            }
            if (rename(old_host.c_str(), dst_host.c_str()) != 0) {
                const recomp::win32::HRESULT hr =
                    (errno == EEXIST || errno == ENOTEMPTY) ? recomp::win32::kHrAlreadyExists
                  : (errno == ENOENT ? recomp::win32::kHrFileNotFound : recomp::win32::kEAccessDenied);
                c->gpr[0] = recomp::win32::hresult_to_guest_rax(hr);
                return;
            }
        }
#endif
    }
    if (ppidl_out) {
        std::vector<PidlComponent> one{PidlComponent{kItemComponent, new_name}};
        uint64_t new_pidl = 0;
        if (!make_pidl(one, &new_pidl)) {
            c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory);
            return;
        }
        *ppidl_out = new_pidl;
    }
    c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kSOk);
}

void isf_GetDisplayNameOf(CPUContext* c) {
    note_api(3, "IShellFolder::GetDisplayNameOf");
    using namespace shell_hle;
    auto* sr = ptr_of<uint8_t>(a4(c));
    if (!sr) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    std::memset(sr, 0, 272u);
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    std::u16string full, leaf;
    if (!decode_pidl(a2(c), base, &full, &leaf)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    std::u16string value =
        ((flags & recomp::win32::kShgdnForParsing) != 0u && (flags & recomp::win32::kShgdnInFolder) == 0u) ||
            leaf.empty()
        ? full : leaf;
    auto* dup = static_cast<char16_t*>(recomp::mem::hle_calloc(value.size() + 1u, sizeof(char16_t)));
    if (!dup) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory); return; }
    std::memcpy(dup, value.data(), value.size() * sizeof(char16_t));
    const uint32_t utype = 0u; // STRRET_WSTR
    const uint64_t pstr = reinterpret_cast<uintptr_t>(dup);
    std::memcpy(sr + 0, &utype, 4);
    std::memcpy(sr + 8, &pstr, 8);
    c->gpr[0] = 0ULL;
}

void sh32_SHGetDataFromIDListW(CPUContext* c) {
    note_api(3, "shell32!SHGetDataFromIDListW");
    using namespace shell_hle;
    const uint32_t format = static_cast<uint32_t>(a3(c));
    auto* out = ptr_of<Win32FindDataW>(a4(c));
    const uint32_t cb = static_cast<uint32_t>(a5(c));
    if (format != 1u || !out || cb < sizeof(Win32FindDataW)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    std::u16string target, leaf;
    if (!decode_pidl(a2(c), base, &target, &leaf)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(target.c_str()), true);
    struct stat st{};
    if (stat(host.c_str(), &st) != 0) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kHrFileNotFound); return; }
    const size_t slash = host.find_last_of('/');
    const std::string parent = slash == std::string::npos ? host : host.substr(0, slash);
    const std::string host_leaf = slash == std::string::npos ? host : host.substr(slash + 1);
    find_mgr().fill_find_data(parent, host_leaf, out);
    // For a drive-root PIDL the host directory basename is an internal
    // implementation detail; expose the Guest path/leaf instead.
    if (leaf.empty()) copy_u16_to_guest(out->cFileName, 260u, target);
    c->gpr[0] = 0ULL;
}

void sh32_SHGetPathFromIDListW(CPUContext* c) {
    note_api(3, "shell32!SHGetPathFromIDListW");
    using namespace shell_hle;
    auto* dst = ptr_of<char16_t>(a2(c));
    std::u16string path;
    if (!dst || !a1(c) || !decode_pidl(a1(c), u"", &path)) { c->gpr[0] = 0ULL; return; }
    copy_u16_to_guest(dst, 260, path);
    c->gpr[0] = 1ULL;
}

void sh32_SHGetDesktopFolder(CPUContext* c) {
    note_api(3, "shell32!SHGetDesktopFolder");
    if (!a1(c)) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    const uint64_t obj = get_or_create_desktop_shell_folder();
    *ptr_of<uint64_t>(a1(c)) = obj;
    c->gpr[0] = obj ? 0ULL : recomp::win32::hresult_to_guest_rax(recomp::win32::kEOutOfMemory);
}

void sh32_SHFileOperationW(CPUContext* c) {
    note_api(3, "shell32!SHFileOperationW");
    using namespace shell_hle;
    using namespace recomp::win32;
    struct ShFileOpStructW64 {
        uint64_t hwnd;
        uint32_t wFunc;
        uint32_t _pad0;
        uint64_t pFrom;
        uint64_t pTo;
        uint16_t fFlags;
        uint16_t _pad1;
        int32_t fAnyOperationsAborted;
        uint64_t hNameMappings;
        uint64_t lpszProgressTitle;
    };
    static_assert(sizeof(ShFileOpStructW64) == 0x38);
    auto* op = ptr_of<ShFileOpStructW64>(a1(c));
    if (!op) {
        c->gpr[0] = kErrorInvalidParameter;
        return;
    }
    op->fAnyOperationsAborted = 0;
    const auto from_paths = read_double_nul_u16_list(op->pFrom);
    if (from_paths.empty()) {
        c->gpr[0] = kErrorInvalidParameter;
        return;
    }
    const uint16_t flags = op->fFlags;

    if (op->wFunc == kFoDelete) {
        struct DeleteTarget {
            std::u16string win_path;
            std::string host_path;
            std::string display_name;
            bool is_dir = false;
        };
        std::vector<DeleteTarget> targets;
        targets.reserve(from_paths.size());
        std::vector<std::string> display_names;
        display_names.reserve(from_paths.size());
        bool any_dir = false;
        for (const auto& wp : from_paths) {
            if (is_protected_shell_root(wp, false)) {
                c->gpr[0] = kErrorAccessDenied;
                return;
            }
            std::string host;
            struct stat st{};
            if (!stat_host_path(wp, &host, &st)) {
                c->gpr[0] = kErrorFileNotFound;
                return;
            }
            if (host.empty() || host == "/") {
                c->gpr[0] = kErrorAccessDenied;
                return;
            }
            const bool is_dir = S_ISDIR(st.st_mode);
            if (is_dir) any_dir = true;
            const std::string leaf_utf8 = recomp::io::utf16_to_utf8(extract_win_leaf(wp).c_str());
            display_names.push_back(leaf_utf8.empty() ? recomp::io::utf16_to_utf8(wp.c_str()) : leaf_utf8);
            targets.push_back(DeleteTarget{wp, host, display_names.back(), is_dir});
        }
        if ((flags & kFofNoConfirmation) == 0u) {
            recomp::host::HostDeleteConfirmCallback cb;
            {
                std::lock_guard<std::mutex> lk(delete_confirm_state().mu);
                cb = delete_confirm_state().cb;
            }
            if (cb) {
                const bool permanent = (flags & kFofAllowUndo) == 0u;
                if (!cb(display_names, any_dir, permanent)) {
                    op->fAnyOperationsAborted = 1;
                    c->gpr[0] = kErrorCancelled;
                    return;
                }
            }
        }
#if defined(__linux__) || defined(__ANDROID__)
        for (const auto& t : targets) {
            if (!delete_host_tree(t.host_path)) {
                c->gpr[0] = (errno == ENOENT) ? kErrorFileNotFound : kErrorAccessDenied;
                return;
            }
        }
        c->gpr[0] = kErrorSuccess;
#else
        c->gpr[0] = kErrorAccessDenied;
#endif
        return;
    }

    const auto to_paths = read_double_nul_u16_list(op->pTo);
    if (to_paths.empty()) {
        c->gpr[0] = kErrorInvalidParameter;
        return;
    }

    if (op->wFunc == kFoRename) {
        if (from_paths.size() != 1u || is_protected_shell_root(from_paths[0], false)) {
            c->gpr[0] = kErrorInvalidParameter;
            return;
        }
        const uint32_t mv_flags = (flags & kFofNoConfirmation) ? kMoveFileReplaceExisting : 0u;
        const bool ok = hle_MoveFileExW(from_paths[0].c_str(), to_paths[0].c_str(), mv_flags);
        const uint32_t err = hle_GetLastError();
        c->gpr[0] = ok ? kErrorSuccess : (err != kErrorSuccess ? err : kErrorAccessDenied);
        return;
    }

    if (op->wFunc == kFoMove || op->wFunc == kFoCopy) {
        const bool multi_dest = (flags & kFofMultiDestFiles) != 0u;
        const bool rename_on_collision = (flags & kFofRenameOnCollision) != 0u;
        struct stat to0_st{};
        const bool to0_is_dir = !multi_dest && stat_host_path(to_paths[0], nullptr, &to0_st) && S_ISDIR(to0_st.st_mode);
        for (size_t i = 0; i < from_paths.size(); ++i) {
            const std::u16string& src_win = from_paths[i];
            if (is_protected_shell_root(src_win, false)) {
                c->gpr[0] = kErrorAccessDenied;
                return;
            }
            std::string src_host;
            struct stat src_st{};
            if (!stat_host_path(src_win, &src_host, &src_st)) {
                c->gpr[0] = kErrorFileNotFound;
                return;
            }
            const bool is_dir = S_ISDIR(src_st.st_mode);
            std::u16string dst_win;
            if (multi_dest) {
                if (i >= to_paths.size()) {
                    c->gpr[0] = kErrorInvalidParameter;
                    return;
                }
                dst_win = to_paths[i];
            } else if (to0_is_dir || from_paths.size() > 1u) {
                dst_win = join_path(to_paths[0], extract_win_leaf(src_win));
            } else {
                dst_win = to_paths[0];
            }
            if (rename_on_collision) {
                dst_win = make_unique_collision_win_path(dst_win, is_dir);
            }
            const std::string dst_host = resolve_parent_plus_leaf_host(dst_win);
            if (is_dir && is_same_or_descendant_host(src_host, dst_host)) {
                c->gpr[0] = kDeDestSubtree;
                return;
            }
            if (op->wFunc == kFoCopy && src_host == dst_host) {
                c->gpr[0] = kDeSameFile;
                return;
            }
#if defined(__linux__) || defined(__ANDROID__)
            if (op->wFunc == kFoCopy) {
                if (!copy_host_tree(src_host, dst_host)) {
                    c->gpr[0] = kErrorAccessDenied;
                    return;
                }
            } else {
                const size_t slash = dst_host.find_last_of('/');
                if (slash != std::string::npos && slash > 0) {
                    ensure_host_dir_recursive(dst_host.substr(0, slash));
                }
                if (src_host != dst_host) {
                    if (rename(src_host.c_str(), dst_host.c_str()) != 0) {
                        if (errno == EXDEV) {
                            if (!copy_host_tree(src_host, dst_host) || !delete_host_tree(src_host)) {
                                c->gpr[0] = kErrorAccessDenied;
                                return;
                            }
                        } else {
                            c->gpr[0] = (errno == ENOENT) ? kErrorFileNotFound : kErrorAccessDenied;
                            return;
                        }
                    }
                }
            }
            recomp::dialog::SafLeaseTable::instance().flush_if_leased(recomp::io::utf16_to_utf8(dst_win.c_str()));
#else
            c->gpr[0] = kErrorAccessDenied;
            return;
#endif
        }
        c->gpr[0] = kErrorSuccess;
        return;
    }

    c->gpr[0] = kErrorInvalidParameter; // Unsupported wFunc
}

void shlw_StrRetToBufW(CPUContext* c) {
    note_api(3, "shlwapi!StrRetToBufW");
    const auto* sr = ptr_of<const uint8_t>(a1(c));
    auto* dst = ptr_of<char16_t>(a3(c));
    const uint32_t cap = static_cast<uint32_t>(a4(c));
    if (!sr || !dst || cap == 0) { c->gpr[0] = recomp::win32::hresult_to_guest_rax(recomp::win32::kEInvalidArg); return; }
    uint32_t utype = 0;
    std::memcpy(&utype, sr, 4);
    std::u16string val;
    if (utype == 0u /*STRRET_WSTR*/) {
        uint64_t pva = 0;
        std::memcpy(&pva, sr + 8, 8);
        if (pva) {
            val = ptr_of<const char16_t>(pva);
            recomp::mem::hle_free(ptr_of<void>(pva));
        }
    } else if (utype == 2u /*STRRET_CSTR*/) {
        val = recomp::io::utf8_to_utf16(reinterpret_cast<const char*>(sr + 8));
    }
    copy_u16_to_guest(dst, cap, val);
    c->gpr[0] = 0ULL; // S_OK
}

void mscms_GetColorDirectoryW(CPUContext* c) {
    note_api(3, "mscms!GetColorDirectoryW");
    const std::u16string dir = u"C:\\Windows\\System32\\spool\\drivers\\color";
    auto* sz = ptr_of<uint32_t>(a3(c));
    const uint32_t need = static_cast<uint32_t>((dir.size() + 1u) * sizeof(char16_t));
    if (!a2(c) || !sz || *sz < need) {
        if (sz) *sz = need;
        hle_SetLastError(122u /*ERROR_INSUFFICIENT_BUFFER*/);
        c->gpr[0] = 0ULL;
        return;
    }
    copy_u16_to_guest(ptr_of<char16_t>(a2(c)), *sz / 2u, dir);
    *sz = need;
    c->gpr[0] = 1ULL;
}

void mscms_WcsGetUsePerUserProfiles(CPUContext* c) {
    note_api(3, "mscms!WcsGetUsePerUserProfiles");
    if (a3(c)) *ptr_of<int32_t>(a3(c)) = 0;
    c->gpr[0] = 1ULL;
}

void mscms_WcsGetDefaultColorProfile(CPUContext* c) {
    note_api(3, "mscms!WcsGetDefaultColorProfile");
    auto* dst = ptr_of<char16_t>(a7(c));
    // cbProfileName is a byte count (SAI passes 0x104 for a WCHAR[130]).
    const uint32_t cap_bytes = static_cast<uint32_t>(a6(c));
    const std::u16string name = recomp::io::utf8_to_utf16(recomp::gui::active_display_color_profile_file_name());
    const uint32_t needed = static_cast<uint32_t>(name.size() + 1u);
    if (!dst || cap_bytes / sizeof(char16_t) < needed) {
        hle_SetLastError(122u /*ERROR_INSUFFICIENT_BUFFER*/);
        c->gpr[0] = 0ULL;
        return;
    }
    copy_u16_to_guest(dst, cap_bytes / sizeof(char16_t), name);
    c->gpr[0] = 1ULL;
}

void rpc_UuidCreate(CPUContext* c) {
    note_api(3, "rpcrt4!UuidCreate");
    if (a1(c)) {
        uint8_t b[16]{};
        (void)hle_RtlGenRandom(b, 16u);
        b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);
        b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);
        std::memcpy(ptr_of<void>(a1(c)), b, 16u);
    }
    c->gpr[0] = 0ULL; // RPC_S_OK
}

void comctl_ImageList_GetIconSize(CPUContext* c) {
    note_api(3, "comctl32!ImageList_GetIconSize");
    if (a2(c)) *ptr_of<int32_t>(a2(c)) = 16;
    if (a3(c)) *ptr_of<int32_t>(a3(c)) = 16;
    c->gpr[0] = 1ULL;
}
void comctl_ImageList_DrawEx(CPUContext* c) { note_api(3, "comctl32!ImageList_DrawEx"); c->gpr[0] = 1ULL; }

// WinTab32.dll dynamic HLE exports
void wt_WTInfoW(CPUContext* c) {
    note_api(3, "wintab32!WTInfoW");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_info_w(
        static_cast<uint32_t>(a1(c)), static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)));
}
void wt_WTOpenW(CPUContext* c) {
    note_api(3, "wintab32!WTOpenW");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_open_w(
        a1(c), current_guest_tid(), ptr_of<const recomp::wintab::LogContextW>(a2(c)), a3(c) != 0);
}
void wt_WTClose(CPUContext* c) { note_api(3, "wintab32!WTClose"); c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_close(a1(c)) ? 1ULL : 0ULL; }
void wt_WTGetW(CPUContext* c) {
    note_api(3, "wintab32!WTGetW");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_get_w(
        a1(c), ptr_of<recomp::wintab::LogContextW>(a2(c))) ? 1ULL : 0ULL;
}
void wt_WTSetW(CPUContext* c) {
    note_api(3, "wintab32!WTSetW");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_set_w(
        a1(c), ptr_of<const recomp::wintab::LogContextW>(a2(c))) ? 1ULL : 0ULL;
}
void wt_WTPacket(CPUContext* c) {
    note_api(3, "wintab32!WTPacket");
    auto& wt = recomp::wintab::WinTabManager::instance();
    const uint64_t hctx = a1(c);
    const bool got = wt.wt_packet(hctx, static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)));
    c->gpr[0] = got ? 1ULL : 0ULL;
    uint32_t wake_serial = 0;
    if (got && wt.wt_claim_remaining_wake(hctx, wake_serial)) {
        if (const auto ctx = wt.context_by_handle(hctx)) {
            recomp::gui::WinMsg64 msg{};
            msg.hwnd = ctx->hwnd;
            msg.message = ctx->lc.lcMsgBase;
            msg.wParam = wake_serial;
            msg.lParam = static_cast<int64_t>(ctx->hctx);
            recomp::gui::WindowManager::instance().post_message(ctx->owner_tid, msg, 0ULL);
        }
    }
}
void wt_WTPacketsGet(CPUContext* c) {
    note_api(3, "wintab32!WTPacketsGet");
    auto& wt = recomp::wintab::WinTabManager::instance();
    const uint64_t hctx = a1(c);
    const int32_t got = wt.wt_packets_get(hctx, static_cast<int32_t>(a2(c)), ptr_of<void>(a3(c)));
    c->gpr[0] = static_cast<uint64_t>(std::max<int32_t>(0, got));
    uint32_t wake_serial = 0;
    if (got > 0 && wt.wt_claim_remaining_wake(hctx, wake_serial)) {
        if (const auto ctx = wt.context_by_handle(hctx)) {
            recomp::gui::WinMsg64 msg{};
            msg.hwnd = ctx->hwnd;
            msg.message = ctx->lc.lcMsgBase;
            msg.wParam = wake_serial;
            msg.lParam = static_cast<int64_t>(ctx->hctx);
            recomp::gui::WindowManager::instance().post_message(ctx->owner_tid, msg, 0ULL);
        }
    }
}
void wt_WTEnable(CPUContext* c) { note_api(3, "wintab32!WTEnable"); c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_enable(a1(c), a2(c) != 0) ? 1ULL : 0ULL; }
void wt_WTOverlap(CPUContext* c) { note_api(3, "wintab32!WTOverlap"); c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_overlap(a1(c), a2(c) != 0) ? 1ULL : 0ULL; }
void wt_WTQueueSizeSet(CPUContext* c) {
    note_api(3, "wintab32!WTQueueSizeSet");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_queue_size_set(a1(c), static_cast<int32_t>(a2(c))) ? 1ULL : 0ULL;
}
void wt_WTQueueSizeGet(CPUContext* c) {
    note_api(3, "wintab32!WTQueueSizeGet");
    c->gpr[0] = static_cast<uint64_t>(std::max<int32_t>(0, recomp::wintab::WinTabManager::instance().wt_queue_size_get(a1(c))));
}

// dwmapi.dll dynamic HLE exports
void dwm_IsCompositionEnabled(CPUContext* c) { note_api(3, "dwmapi!DwmIsCompositionEnabled"); c->gpr[0] = static_cast<uint32_t>(recomp::gui::hle_DwmIsCompositionEnabled(ptr_of<int32_t>(a1(c)))); }
void dwm_GetWindowAttribute(CPUContext* c) { note_api(3, "dwmapi!DwmGetWindowAttribute"); c->gpr[0] = static_cast<uint32_t>(recomp::gui::hle_DwmGetWindowAttribute(a1(c), static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)), static_cast<uint32_t>(a4(c)))); }
void dwm_SetWindowAttribute(CPUContext* c) { note_api(3, "dwmapi!DwmSetWindowAttribute"); c->gpr[0] = static_cast<uint32_t>(recomp::gui::hle_DwmSetWindowAttribute(a1(c), static_cast<uint32_t>(a2(c)), ptr_of<const void>(a3(c)), static_cast<uint32_t>(a4(c)))); }
void dwm_Flush(CPUContext* c) { note_api(3, "dwmapi!DwmFlush"); c->gpr[0] = static_cast<uint32_t>(recomp::gui::hle_DwmFlush()); }

std::once_flag g_sai2_iat_once;

} // namespace

void register_sai2_win32_iat_hle() {
    register_core_hle_modules_and_exports();
    recomp::gui::CursorManager::instance().set_canvas_hide_cursor_predicate(&is_sai2_brush_hide_cursor);
    std::call_once(g_sai2_iat_once, []() {
        auto& mm = recomp::ldr::ModuleManager::instance();
        auto reg = [&](const char* dll, const char* sym, recomp::ldr::HleThunkFn fn, uint16_t ord = 0) {
            mm.register_hle_export(dll, sym, fn, ord);
        };

        // ---- 1. KERNEL32.dll (all 157 imports of sai2.exe) ----
        reg("kernel32.dll", "GetProcessHeap", &k32_GetProcessHeap);
        reg("kernel32.dll", "HeapCreate", &k32_HeapCreate);
        reg("kernel32.dll", "HeapSetInformation", &k32_HeapSetInformation);
        reg("kernel32.dll", "HeapAlloc", &k32_HeapAlloc);
        reg("kernel32.dll", "HeapReAlloc", &k32_HeapReAlloc);
        reg("kernel32.dll", "HeapFree", &k32_HeapFree);
        reg("kernel32.dll", "HeapSize", &k32_HeapSize);
        reg("kernel32.dll", "GlobalAlloc", &k32_GlobalAlloc);
        reg("kernel32.dll", "GlobalFree", &k32_GlobalFree);
        reg("kernel32.dll", "GlobalLock", &k32_GlobalLock);
        reg("kernel32.dll", "GlobalUnlock", &k32_GlobalUnlock);
        reg("kernel32.dll", "GlobalSize", &k32_GlobalSize);
        reg("kernel32.dll", "LocalAlloc", &k32_LocalAlloc);
        reg("kernel32.dll", "LocalFree", &k32_LocalFree);
        reg("kernel32.dll", "VirtualProtect", &k32_VirtualProtect);
        reg("kernel32.dll", "VirtualQuery", &k32_VirtualQuery);
        reg("kernel32.dll", "GlobalMemoryStatusEx", &k32_GlobalMemoryStatusEx);

        reg("kernel32.dll", "GetCommandLineW", &k32_GetCommandLineW);
        reg("kernel32.dll", "GetCommandLineA", &k32_GetCommandLineA);
        reg("kernel32.dll", "GetStartupInfoW", &k32_GetStartupInfoW);
        reg("kernel32.dll", "GetModuleFileNameW", &k32_GetModuleFileNameW);
        reg("kernel32.dll", "GetModuleFileNameA", &k32_GetModuleFileNameA);
        reg("kernel32.dll", "GetEnvironmentStringsW", &k32_GetEnvironmentStringsW);
        reg("kernel32.dll", "FreeEnvironmentStringsW", &k32_FreeEnvironmentStringsW);
        reg("kernel32.dll", "GetEnvironmentVariableW", &k32_GetEnvironmentVariableW);
        reg("kernel32.dll", "GetCurrentProcess", &k32_GetCurrentProcess);
        reg("kernel32.dll", "GetCurrentProcessId", &k32_GetCurrentProcessId);
        reg("kernel32.dll", "GetCurrentThread", &k32_GetCurrentThread);
        reg("kernel32.dll", "GetCurrentThreadId", &k32_GetCurrentThreadId);
        reg("kernel32.dll", "SetPriorityClass", &k32_SetPriorityClass);
        reg("kernel32.dll", "SetThreadPriority", &k32_SetThreadPriority);
        reg("kernel32.dll", "SetThreadAffinityMask", &k32_SetThreadAffinityMask);
        reg("kernel32.dll", "GetProcessAffinityMask", &k32_GetProcessAffinityMask);
        reg("kernel32.dll", "SetThreadIdealProcessor", &k32_SetThreadIdealProcessor);
        reg("kernel32.dll", "SetThreadStackGuarantee", &k32_SetThreadStackGuarantee);
        reg("kernel32.dll", "SwitchToThread", &k32_SwitchToThread);
        reg("kernel32.dll", "Sleep", &k32_Sleep);
        reg("kernel32.dll", "ExitProcess", &k32_ExitProcess);
        reg("kernel32.dll", "TerminateProcess", &k32_TerminateProcess);
        reg("kernel32.dll", "ExitThread", &k32_ExitThread);
        reg("kernel32.dll", "CreateThread", &k32_CreateThread);
        reg("kernel32.dll", "ResumeThread", &k32_ResumeThread);
        reg("kernel32.dll", "CreateToolhelp32Snapshot", &k32_CreateToolhelp32Snapshot);
        reg("kernel32.dll", "Module32FirstW", &k32_Module32FirstW);
        reg("kernel32.dll", "Module32NextW", &k32_Module32NextW);

        reg("kernel32.dll", "RtlLookupFunctionEntry", &k32_RtlLookupFunctionEntry);
        reg("kernel32.dll", "RtlVirtualUnwind", &k32_RtlVirtualUnwind);
        reg("kernel32.dll", "RtlUnwindEx", &k32_RtlUnwindEx);
        reg("kernel32.dll", "RtlCaptureContext", &k32_RtlCaptureContext);
        reg("kernel32.dll", "RtlPcToFileHeader", &k32_RtlPcToFileHeader);
        reg("kernel32.dll", "RaiseException", &k32_RaiseException);
        reg("kernel32.dll", "SetUnhandledExceptionFilter", &k32_SetUnhandledExceptionFilter);
        reg("kernel32.dll", "UnhandledExceptionFilter", &k32_UnhandledExceptionFilter);
        reg("kernel32.dll", "IsDebuggerPresent", &k32_IsDebuggerPresent);
        reg("kernel32.dll", "DebugBreak", &k32_DebugBreak);
        reg("kernel32.dll", "OutputDebugStringW", &k32_OutputDebugStringW);
        reg("kernel32.dll", "OutputDebugStringA", &k32_OutputDebugStringA);
        reg("kernel32.dll", "EncodePointer", &k32_EncodePointer);
        reg("kernel32.dll", "DecodePointer", &k32_DecodePointer);

        reg("kernel32.dll", "InitializeCriticalSection", &k32_InitializeCriticalSection);
        reg("kernel32.dll", "InitializeCriticalSectionAndSpinCount", &k32_InitializeCriticalSectionAndSpinCount);
        reg("kernel32.dll", "DeleteCriticalSection", &k32_DeleteCriticalSection);
        reg("kernel32.dll", "EnterCriticalSection", &k32_EnterCriticalSection);
        reg("kernel32.dll", "LeaveCriticalSection", &k32_LeaveCriticalSection);
        reg("kernel32.dll", "FlsAlloc", &k32_FlsAlloc);
        reg("kernel32.dll", "FlsFree", &k32_FlsFree);
        reg("kernel32.dll", "FlsGetValue", &k32_FlsGetValue);
        reg("kernel32.dll", "FlsSetValue", &k32_FlsSetValue);
        reg("kernel32.dll", "CreateEventW", &k32_CreateEventW);
        reg("kernel32.dll", "SetEvent", &k32_SetEvent);
        reg("kernel32.dll", "ResetEvent", &k32_ResetEvent);
        reg("kernel32.dll", "CreateMutexW", &k32_CreateMutexW);
        reg("kernel32.dll", "ReleaseMutex", &k32_ReleaseMutex);
        reg("kernel32.dll", "CreateSemaphoreW", &k32_CreateSemaphoreW);
        reg("kernel32.dll", "ReleaseSemaphore", &k32_ReleaseSemaphore);
        reg("kernel32.dll", "CreateWaitableTimerW", &k32_CreateWaitableTimerW);
        reg("kernel32.dll", "SetWaitableTimer", &k32_SetWaitableTimer);
        reg("kernel32.dll", "WaitForSingleObject", &k32_WaitForSingleObject);
        reg("kernel32.dll", "WaitForMultipleObjects", &k32_WaitForMultipleObjects);

        reg("kernel32.dll", "GetTickCount", &k32_GetTickCount);
        reg("kernel32.dll", "GetSystemTimeAsFileTime", &k32_GetSystemTimeAsFileTime);
        reg("kernel32.dll", "FileTimeToLocalFileTime", &k32_FileTimeToLocalFileTime);
        reg("kernel32.dll", "FileTimeToSystemTime", &k32_FileTimeToSystemTime);
        reg("kernel32.dll", "SystemTimeToFileTime", &k32_SystemTimeToFileTime);
        reg("kernel32.dll", "GetLocalTime", &k32_GetLocalTime);
        reg("kernel32.dll", "CompareFileTime", &k32_CompareFileTime);
        reg("kernel32.dll", "GetVersion", &k32_GetVersion);

        reg("kernel32.dll", "CreateFileW", &k32_CreateFileW);
        reg("kernel32.dll", "CreateFileA", &k32_CreateFileA);
        reg("kernel32.dll", "ReadFile", &k32_ReadFile);
        reg("kernel32.dll", "CloseHandle", &k32_CloseHandle);
        reg("kernel32.dll", "SetFilePointer", &k32_SetFilePointer);
        reg("kernel32.dll", "SetFilePointerEx", &k32_SetFilePointerEx);
        reg("kernel32.dll", "GetFileSize", &k32_GetFileSize);
        reg("kernel32.dll", "GetFileSizeEx", &k32_GetFileSizeEx);
        reg("kernel32.dll", "SetEndOfFile", &k32_SetEndOfFile);
        reg("kernel32.dll", "FlushFileBuffers", &k32_FlushFileBuffers);
        reg("kernel32.dll", "GetFileInformationByHandle", &k32_GetFileInformationByHandle);
        reg("kernel32.dll", "GetFileTime", &k32_GetFileTime);
        reg("kernel32.dll", "SetFileTime", &k32_SetFileTime);
        reg("kernel32.dll", "GetFileType", &k32_GetFileType);
        reg("kernel32.dll", "GetFileAttributesW", &k32_GetFileAttributesW);
        reg("kernel32.dll", "CreateDirectoryW", &k32_CreateDirectoryW);
        reg("kernel32.dll", "RemoveDirectoryW", &k32_RemoveDirectoryW);
        reg("kernel32.dll", "DeleteFileW", &k32_DeleteFileW);
        reg("kernel32.dll", "CopyFileW", &k32_CopyFileW);
        reg("kernel32.dll", "MoveFileExW", &k32_MoveFileExW);
        reg("kernel32.dll", "DeviceIoControl", &k32_DeviceIoControl);
        reg("kernel32.dll", "CreateFileMappingW", &k32_CreateFileMappingW);
        reg("kernel32.dll", "MapViewOfFile", &k32_MapViewOfFile);
        reg("kernel32.dll", "UnmapViewOfFile", &k32_UnmapViewOfFile);
        reg("kernel32.dll", "FlushViewOfFile", &k32_FlushViewOfFile);
        reg("kernel32.dll", "FindFirstFileExW", &k32_FindFirstFileExW);
        reg("kernel32.dll", "FindNextFileW", &k32_FindNextFileW);
        reg("kernel32.dll", "FindClose", &k32_FindClose);
        reg("kernel32.dll", "GetLogicalDrives", &k32_GetLogicalDrives);
        reg("kernel32.dll", "GetDriveTypeW", &k32_GetDriveTypeW);
        reg("kernel32.dll", "GetDiskFreeSpaceExW", &k32_GetDiskFreeSpaceExW);
        reg("kernel32.dll", "GetPrivateProfileStringW", &k32_GetPrivateProfileStringW);
        reg("kernel32.dll", "GetPrivateProfileIntW", &k32_GetPrivateProfileIntW);
        reg("kernel32.dll", "WritePrivateProfileStringW", &k32_WritePrivateProfileStringW);

        reg("kernel32.dll", "SetStdHandle", &k32_SetStdHandle);
        reg("kernel32.dll", "SetHandleCount", &k32_SetHandleCount);
        reg("kernel32.dll", "GetConsoleMode", &k32_GetConsoleMode);
        reg("kernel32.dll", "GetConsoleCP", &k32_GetConsoleCP);
        reg("kernel32.dll", "WriteConsoleW", &k32_WriteConsoleW);
        reg("kernel32.dll", "GetACP", &k32_GetACP);
        reg("kernel32.dll", "GetOEMCP", &k32_GetOEMCP);
        reg("kernel32.dll", "IsValidCodePage", &k32_IsValidCodePage);
        reg("kernel32.dll", "GetCPInfo", &k32_GetCPInfo);
        reg("kernel32.dll", "GetUserDefaultLCID", &k32_GetUserDefaultLCID);
        reg("kernel32.dll", "IsValidLocale", &k32_IsValidLocale);
        reg("kernel32.dll", "GetLocaleInfoW", &k32_GetLocaleInfoW);
        reg("kernel32.dll", "GetLocaleInfoA", &k32_GetLocaleInfoA);
        reg("kernel32.dll", "EnumSystemLocalesA", &k32_EnumSystemLocalesA);
        reg("kernel32.dll", "LCMapStringW", &k32_LCMapStringW);
        reg("kernel32.dll", "GetStringTypeW", &k32_GetStringTypeW);
        reg("kernel32.dll", "CompareStringW", &k32_CompareStringW);
        reg("kernel32.dll", "lstrlenA", &k32_lstrlenA);
        reg("kernel32.dll", "FormatMessageW", &k32_FormatMessageW);

        // ---- 2. USER32.dll (all 128 imports of sai2.exe) ----
        mm.register_hle_module("user32.dll");
        reg("user32.dll", "RegisterClassExW", &u32_RegisterClassExW);
        reg("user32.dll", "CreateWindowExW", &u32_CreateWindowExW);
        reg("user32.dll", "DestroyWindow", &u32_DestroyWindow);
        reg("user32.dll", "ShowWindow", &u32_ShowWindow);
        reg("user32.dll", "UpdateWindow", &u32_UpdateWindow);
        reg("user32.dll", "RedrawWindow", &u32_RedrawWindow);
        reg("user32.dll", "InvalidateRgn", &u32_InvalidateRgn);
        reg("user32.dll", "ScrollWindowEx", &u32_ret_one);
        reg("user32.dll", "SetWindowRgn", &u32_ret_one);
        reg("user32.dll", "SetLayeredWindowAttributes", &u32_ret_one);
        reg("user32.dll", "MoveWindow", &u32_MoveWindow);
        reg("user32.dll", "SetWindowPos", &u32_SetWindowPos);
        reg("user32.dll", "BeginDeferWindowPos", &u32_BeginDeferWindowPos);
        reg("user32.dll", "DeferWindowPos", &u32_DeferWindowPos);
        reg("user32.dll", "EndDeferWindowPos", &u32_EndDeferWindowPos);
        reg("user32.dll", "GetClientRect", &u32_GetClientRect);
        reg("user32.dll", "GetWindowRect", &u32_GetWindowRect);
        reg("user32.dll", "AdjustWindowRectEx", &u32_AdjustWindowRectEx);
        reg("user32.dll", "AdjustWindowRectExForDpi", &u32_AdjustWindowRectExForDpi);
        reg("user32.dll", "ClientToScreen", &u32_ClientToScreen);
        reg("user32.dll", "ScreenToClient", &u32_ScreenToClient);
        reg("user32.dll", "MapWindowPoints", &u32_MapWindowPoints);
        reg("user32.dll", "GetWindowPlacement", &u32_GetWindowPlacement);
        reg("user32.dll", "SetWindowPlacement", &u32_SetWindowPlacement);
        reg("user32.dll", "IsWindowVisible", &u32_IsWindowVisible);
        reg("user32.dll", "IsIconic", &u32_IsIconic);
        reg("user32.dll", "IsZoomed", &u32_IsZoomed);
        reg("user32.dll", "EnableWindow", &u32_EnableWindow);
        reg("user32.dll", "IsWindowEnabled", &u32_IsWindowEnabled);
        reg("user32.dll", "GetParent", &u32_GetParent);
        reg("user32.dll", "SetParent", &u32_SetParent);
        reg("user32.dll", "IsChild", &u32_IsChild);
        reg("user32.dll", "GetAncestor", &u32_GetAncestor);
        reg("user32.dll", "GetDlgCtrlID", &u32_GetDlgCtrlID);
        reg("user32.dll", "GetDlgItem", &u32_GetDlgItem);
        reg("user32.dll", "GetNextDlgTabItem", &u32_ret_zero);
        reg("user32.dll", "GetWindowThreadProcessId", &u32_GetWindowThreadProcessId);
        reg("user32.dll", "GetWindowTextW", &u32_GetWindowTextW);
        reg("user32.dll", "SetWindowTextW", &u32_SetWindowTextW);
        reg("user32.dll", "GetWindowLongW", &u32_GetWindowLongPtrW);
        reg("user32.dll", "SetWindowLongW", &u32_SetWindowLongPtrW);
        reg("user32.dll", "GetWindowLongPtrW", &u32_GetWindowLongPtrW);
        reg("user32.dll", "SetWindowLongPtrW", &u32_SetWindowLongPtrW);
        reg("user32.dll", "GetClassLongPtrW", &u32_GetClassLongPtrW);
        reg("user32.dll", "GetPropW", &u32_GetPropW);
        reg("user32.dll", "SetPropW", &u32_SetPropW);
        reg("user32.dll", "EnumChildWindows", &u32_EnumChildWindows);
        reg("user32.dll", "EnumThreadWindows", &u32_EnumThreadWindows);

        reg("user32.dll", "GetMessageW", &u32_GetMessageW);
        reg("user32.dll", "PeekMessageW", &u32_PeekMessageW);
        reg("user32.dll", "WaitMessage", &u32_WaitMessage);
        reg("user32.dll", "TranslateMessage", &u32_TranslateMessage);
        reg("user32.dll", "DispatchMessageW", &u32_DispatchMessageW);
        reg("user32.dll", "SendMessageW", &u32_SendMessageW);
        reg("user32.dll", "PostMessageW", &u32_PostMessageW);
        reg("user32.dll", "PostThreadMessageW", &u32_PostThreadMessageW);
        reg("user32.dll", "PostQuitMessage", &u32_PostQuitMessage);
        reg("user32.dll", "ReplyMessage", &u32_ret_one);
        reg("user32.dll", "DefWindowProcW", &u32_DefWindowProcW);
        reg("user32.dll", "GetMessageExtraInfo", &u32_GetMessageExtraInfo);
        reg("user32.dll", "GetPointerType", &u32_GetPointerType);
        reg("user32.dll", "GetPointerInfo", &u32_GetPointerInfo);
        reg("user32.dll", "GetPointerPenInfo", &u32_GetPointerPenInfo);
        reg("user32.dll", "GetPointerInfoHistory", &u32_GetPointerInfoHistory);
        reg("user32.dll", "GetPointerPenInfoHistory", &u32_GetPointerPenInfoHistory);
        reg("user32.dll", "GetPointerDeviceRects", &u32_GetPointerDeviceRects);
        reg("user32.dll", "GetPointerDeviceProperties", &u32_GetPointerDeviceProperties);
        reg("user32.dll", "GetRawPointerDeviceData", &u32_GetRawPointerDeviceData);
        reg("user32.dll", "EnableMouseInPointer", &u32_ret_one);

        reg("user32.dll", "BeginPaint", &u32_BeginPaint);
        reg("user32.dll", "EndPaint", &u32_EndPaint);
        reg("user32.dll", "GetDC", &u32_GetDC);
    reg("user32.dll", "GetWindowDC", &u32_GetWindowDC);
        reg("user32.dll", "ReleaseDC", &u32_ReleaseDC);
        reg("user32.dll", "FillRect", &u32_FillRect);
        reg("user32.dll", "FrameRect", &u32_FrameRect);
        reg("user32.dll", "DrawTextW", &u32_DrawTextW);
        reg("user32.dll", "DrawIconEx", &u32_ret_one);

        reg("user32.dll", "SetTimer", &u32_SetTimer);
        reg("user32.dll", "KillTimer", &u32_KillTimer);
        reg("user32.dll", "SetFocus", &u32_SetFocus);
        reg("user32.dll", "GetFocus", &u32_GetFocus);
        reg("user32.dll", "SetActiveWindow", &u32_SetFocus);
        reg("user32.dll", "SetForegroundWindow", &u32_ret_one);
        reg("user32.dll", "SetCapture", &u32_SetCapture);
        reg("user32.dll", "GetCapture", &u32_GetCapture);
        reg("user32.dll", "ReleaseCapture", &u32_ReleaseCapture);
    reg("user32.dll", "CreateCaret", &u32_CreateCaret);
    reg("user32.dll", "DestroyCaret", &u32_DestroyCaret);
    reg("user32.dll", "ShowCaret", &u32_ShowCaret);
    reg("user32.dll", "HideCaret", &u32_HideCaret);
        reg("user32.dll", "SetCaretPos", &u32_SetCaretPos);

        reg("user32.dll", "GetKeyState", &u32_GetKeyState);
        reg("user32.dll", "GetAsyncKeyState", &u32_GetAsyncKeyState);
        reg("user32.dll", "GetKeyboardState", &u32_GetKeyboardState);
        reg("user32.dll", "GetCursorPos", &u32_GetCursorPos);
        reg("user32.dll", "SetCursor", &u32_SetCursor);
        reg("user32.dll", "ClipCursor", &u32_ret_one);
    reg("user32.dll", "WindowFromPoint", &u32_WindowFromPoint);
    reg("user32.dll", "ChildWindowFromPointEx", &u32_ChildWindowFromPointEx);
        reg("user32.dll", "LoadCursorW", &u32_LoadCursorW);
        reg("user32.dll", "LoadIconW", &u32_LoadCursorOrIcon);
        reg("user32.dll", "GetKeyboardLayoutNameW", &u32_GetKeyboardLayoutNameW);
        reg("user32.dll", "SendInput", &u32_ret_one);
        reg("user32.dll", "mouse_event", &u32_ret_zero);

        reg("user32.dll", "GetSystemMetrics", &u32_GetSystemMetrics);
        reg("user32.dll", "GetSysColor", &u32_GetSysColor);
        reg("user32.dll", "SystemParametersInfoW", &u32_SystemParametersInfoW);
        reg("user32.dll", "MonitorFromWindow", &u32_MonitorFromAny);
        reg("user32.dll", "MonitorFromRect", &u32_MonitorFromAny);
        reg("user32.dll", "MonitorFromPoint", &u32_MonitorFromAny);
        reg("user32.dll", "GetMonitorInfoW", &u32_GetMonitorInfoW);
        reg("user32.dll", "EnumDisplayDevicesW", &u32_EnumDisplayDevicesW);

        reg("user32.dll", "CreateMenu", &u32_CreateMenu);
        reg("user32.dll", "CreatePopupMenu", &u32_CreatePopupMenu);
        reg("user32.dll", "DestroyMenu", &u32_DestroyMenu);
        reg("user32.dll", "GetSystemMenu", &u32_GetSystemMenu);
        reg("user32.dll", "GetMenu", &u32_GetMenu);
        reg("user32.dll", "SetMenuInfo", &u32_SetMenuInfo);
        reg("user32.dll", "GetMenuInfo", &u32_GetMenuInfo);
        reg("user32.dll", "InsertMenuW", &u32_InsertMenuW);
        reg("user32.dll", "InsertMenuItemW", &u32_InsertMenuItemW);
        reg("user32.dll", "DeleteMenu", &u32_DeleteMenu);
        reg("user32.dll", "EnableMenuItem", &u32_EnableMenuItem);
        reg("user32.dll", "CheckMenuItem", &u32_CheckMenuItem);
        reg("user32.dll", "GetMenuItemCount", &u32_GetMenuItemCount);
        reg("user32.dll", "GetMenuItemInfoW", &u32_GetMenuItemInfoW);
        reg("user32.dll", "GetScrollPos", &u32_ret_zero);
        reg("user32.dll", "SetScrollPos", &u32_ret_zero);
        reg("user32.dll", "SetScrollRange", &u32_ret_one);
        reg("user32.dll", "SetScrollInfo", &u32_ret_zero);

        reg("user32.dll", "OpenClipboard", &u32_ret_one);
        reg("user32.dll", "CloseClipboard", &u32_ret_one);
        reg("user32.dll", "EmptyClipboard", &u32_EmptyClipboard);
        reg("user32.dll", "GetClipboardData", &u32_GetClipboardData);
        reg("user32.dll", "SetClipboardData", &u32_SetClipboardData);
        reg("user32.dll", "IsClipboardFormatAvailable", &u32_IsClipboardFormatAvailable);
        reg("user32.dll", "RegisterClipboardFormatW", &u32_RegisterClipboardFormatW);

        reg("user32.dll", "MessageBoxW", &u32_MessageBoxW);
        reg("user32.dll", "MessageBeep", &u32_ret_one);

        // ---- 3. GDI32.dll (all 31 imports of sai2.exe) ----
        mm.register_hle_module("gdi32.dll");
        reg("gdi32.dll", "CreateCompatibleDC", &gdi_CreateCompatibleDC);
        reg("gdi32.dll", "DeleteDC", &gdi_DeleteDC);
        reg("gdi32.dll", "CreateCompatibleBitmap", &gdi_CreateCompatibleBitmap);
        reg("gdi32.dll", "CreateDIBSection", &gdi_CreateDIBSection);
        reg("gdi32.dll", "CreateDIBitmap", &gdi_CreateDIBitmap);
        reg("gdi32.dll", "SetDIBitsToDevice", &gdi_SetDIBitsToDevice);
        reg("gdi32.dll", "BitBlt", &gdi_BitBlt);
        reg("gdi32.dll", "CreateSolidBrush", &gdi_CreateSolidBrush);
        reg("gdi32.dll", "GetStockObject", &gdi_GetStockObject);
        reg("gdi32.dll", "SelectObject", &gdi_SelectObject);
        reg("gdi32.dll", "GetCurrentObject", &gdi_GetCurrentObject);
        reg("gdi32.dll", "DeleteObject", &gdi_DeleteObject);
        reg("gdi32.dll", "SetTextColor", &gdi_SetTextColor);
        reg("gdi32.dll", "SetBkColor", &gdi_SetBkColor);
        reg("gdi32.dll", "SetBkMode", &gdi_SetBkMode);
        reg("gdi32.dll", "GetDeviceCaps", &gdi_GetDeviceCaps);
        reg("gdi32.dll", "CreateFontIndirectW", &gdi_CreateFontIndirectW);
        reg("gdi32.dll", "EnumFontFamiliesExW", &gdi_EnumFontFamiliesExW);
        reg("gdi32.dll", "GetFontData", &gdi_GetFontData);
        reg("gdi32.dll", "GetTextMetricsW", &gdi_GetTextMetricsW);
        reg("gdi32.dll", "GetTextExtentPoint32W", &gdi_GetTextExtentPoint32W);
        reg("gdi32.dll", "GetTextExtentExPointW", &gdi_GetTextExtentExPointW);
        reg("gdi32.dll", "ExtTextOutW", &gdi_ExtTextOutW);
        reg("gdi32.dll", "GetICMProfileW", &gdi_GetICMProfileW);
        reg("gdi32.dll", "CreateRectRgn", &gdi_CreateRectRgn);
        reg("gdi32.dll", "CreateRectRgnIndirect", &gdi_CreateRectRgnIndirect);
        reg("gdi32.dll", "ExtCreateRegion", &gdi_ExtCreateRegion);
        reg("gdi32.dll", "CombineRgn", &gdi_CombineRgn);
        reg("gdi32.dll", "SelectClipRgn", &gdi_SelectClipRgn);
        reg("gdi32.dll", "ExtSelectClipRgn", &gdi_ExtSelectClipRgn);
        reg("gdi32.dll", "OffsetClipRgn", &gdi_OffsetClipRgn);

        // ---- 4. ADVAPI32.dll (all 9 imports) ----
        reg("advapi32.dll", "RegOpenKeyExW", &adv_RegOpenKeyExW);
        reg("advapi32.dll", "RegCloseKey", &adv_RegCloseKey);
        reg("advapi32.dll", "RegQueryValueExW", &adv_RegQueryValueExW);
        reg("advapi32.dll", "RegEnumValueW", &adv_RegEnumValueW);
        reg("advapi32.dll", "OpenProcessToken", &adv_OpenProcessToken);
        reg("advapi32.dll", "GetTokenInformation", &adv_GetTokenInformation);
        reg("advapi32.dll", "AllocateAndInitializeSid", &adv_AllocateAndInitializeSid);
        reg("advapi32.dll", "EqualSid", &adv_EqualSid);
        reg("advapi32.dll", "FreeSid", &adv_FreeSid);

        // ---- 5. SHELL32.dll (all 12 imports) ----
        mm.register_hle_module("shell32.dll");
        reg("shell32.dll", "SHGetSpecialFolderPathW", &sh32_SHGetSpecialFolderPathW);
        reg("shell32.dll", "CommandLineToArgvW", &sh32_CommandLineToArgvW);
        reg("shell32.dll", "DragAcceptFiles", &sh32_ret_zero);
        reg("shell32.dll", "DragFinish", &sh32_ret_zero);
        reg("shell32.dll", "DragQueryFileW", &sh32_ret_zero);
        reg("shell32.dll", "SHGetFileInfoW", &sh32_ret_zero);
        reg("shell32.dll", "SHGetDataFromIDListW", &sh32_SHGetDataFromIDListW);
        reg("shell32.dll", "SHBrowseForFolderW", &sh32_ret_zero);
        reg("shell32.dll", "SHGetPathFromIDListW", &sh32_SHGetPathFromIDListW);
        reg("shell32.dll", "SHGetDesktopFolder", &sh32_SHGetDesktopFolder);
        reg("shell32.dll", "SHGetSettings", &sh32_ret_zero);
        reg("shell32.dll", "SHFileOperationW", &sh32_SHFileOperationW);

        // ---- 6. ole32.dll (all 13 imports; OleInitialize/CoCreateInstance/CoTaskMem* already registered) ----
        reg("ole32.dll", "OleUninitialize", &ole_ret_s_ok);
        reg("ole32.dll", "CoInitialize", &ole_ret_s_ok);
        reg("ole32.dll", "CoUninitialize", &ole_ret_s_ok);
        reg("ole32.dll", "RegisterDragDrop", &ole_ret_s_ok);
        reg("ole32.dll", "RevokeDragDrop", &ole_ret_s_ok);
        reg("ole32.dll", "DoDragDrop", &ole_ret_s_ok);
        reg("ole32.dll", "OleDuplicateData", &sh32_ret_zero);
        reg("ole32.dll", "ReleaseStgMedium", &ole_ret_s_ok);
        reg("ole32.dll", "StringFromIID", &ole_StringFromIID);

        // ---- 7. IMM32.dll (all 8 imports) ----
        mm.register_hle_module("imm32.dll");
        reg("imm32.dll", "ImmGetContext", &imm_ImmGetContext);
    reg("imm32.dll", "ImmReleaseContext", &imm_ImmReleaseContext);
    reg("imm32.dll", "ImmAssociateContext", &imm_ImmAssociateContext);
    reg("imm32.dll", "ImmAssociateContextEx", &imm_ImmAssociateContextEx);
    reg("imm32.dll", "ImmGetCompositionStringW", &imm_ImmGetCompositionStringW);
    reg("imm32.dll", "ImmSetCompositionWindow", &imm_ImmSetCompositionWindow);
    reg("imm32.dll", "ImmSetCompositionFontW", &imm_ImmSetCompositionFontW);
    reg("imm32.dll", "ImmNotifyIME", &imm_ImmNotifyIME);

        // ---- 8. COMCTL32.dll (2), SHLWAPI.dll (3), mscms.dll (1), RPCRT4.dll (1) ----
        mm.register_hle_module("comctl32.dll");
        reg("comctl32.dll", "ImageList_GetIconSize", &comctl_ImageList_GetIconSize);
        reg("comctl32.dll", "ImageList_DrawEx", &comctl_ImageList_DrawEx);

        mm.register_hle_module("shlwapi.dll");
        reg("shlwapi.dll", "PathCanonicalizeW", &shlw_PathCanonicalizeW);
        reg("shlwapi.dll", "PathIsRelativeW", &shlw_PathIsRelativeW);
        reg("shlwapi.dll", "StrRetToBufW", &shlw_StrRetToBufW);

        mm.register_hle_module("mscms.dll");
        reg("mscms.dll", "GetColorDirectoryW", &mscms_GetColorDirectoryW);
        reg("mscms.dll", "WcsGetUsePerUserProfiles", &mscms_WcsGetUsePerUserProfiles);
        reg("mscms.dll", "WcsGetDefaultColorProfile", &mscms_WcsGetDefaultColorProfile);

        mm.register_hle_module("rpcrt4.dll");
        reg("rpcrt4.dll", "UuidCreate", &rpc_UuidCreate);

        // ---- 9. Dynamic LoadLibraryW targets: wintab32.dll & dwmapi.dll ----
        mm.register_hle_module("wintab32.dll");
        reg("wintab32.dll", "WTInfoW", &wt_WTInfoW);
        reg("wintab32.dll", "WTOpenW", &wt_WTOpenW);
        reg("wintab32.dll", "WTClose", &wt_WTClose);
        reg("wintab32.dll", "WTGetW", &wt_WTGetW);
        reg("wintab32.dll", "WTSetW", &wt_WTSetW);
        reg("wintab32.dll", "WTPacket", &wt_WTPacket);
        reg("wintab32.dll", "WTPacketsGet", &wt_WTPacketsGet);
        reg("wintab32.dll", "WTEnable", &wt_WTEnable);
        reg("wintab32.dll", "WTOverlap", &wt_WTOverlap);
        reg("wintab32.dll", "WTQueueSizeSet", &wt_WTQueueSizeSet);
        reg("wintab32.dll", "WTQueueSizeGet", &wt_WTQueueSizeGet);

        mm.register_hle_module("dwmapi.dll");
        reg("dwmapi.dll", "DwmIsCompositionEnabled", &dwm_IsCompositionEnabled);
        reg("dwmapi.dll", "DwmGetWindowAttribute", &dwm_GetWindowAttribute);
        reg("dwmapi.dll", "DwmSetWindowAttribute", &dwm_SetWindowAttribute);
        reg("dwmapi.dll", "DwmFlush", &dwm_Flush);

        mm.register_hle_module("shcore.dll");
        reg("shcore.dll", "GetDpiForMonitor", &shcore_GetDpiForMonitor);
    });
}

bool init_guest_thread_tls_from_pe(uint64_t exe_image_va, uint64_t teb_va, uint64_t* out_tls_alloc_va) {
    if (out_tls_alloc_va) *out_tls_alloc_va = 0;
    if (!exe_image_va || !teb_va) return false;

    const uint32_t pe_off = recomp::mem_r<uint32_t>(exe_image_va + 0x3CULL);
    const uint64_t opt_off = exe_image_va + pe_off + 24ULL;
    const uint32_t num_dd = recomp::mem_r<uint32_t>(opt_off + 108ULL);
    if (num_dd <= 9u) return true; // No TLS directory needed

    const uint32_t tls_rva = recomp::mem_r<uint32_t>(opt_off + 112ULL + 9ULL * 8ULL);
    const uint32_t tls_sz = recomp::mem_r<uint32_t>(opt_off + 112ULL + 9ULL * 8ULL + 4ULL);
    if (tls_rva == 0 || tls_sz < 40u) return true;

    const uint64_t tls_dir = exe_image_va + tls_rva;
    const uint64_t raw_start = recomp::mem_r<uint64_t>(tls_dir + 0ULL);
    const uint64_t raw_end = recomp::mem_r<uint64_t>(tls_dir + 8ULL);
    const uint64_t idx_va = recomp::mem_r<uint64_t>(tls_dir + 16ULL);
    const uint32_t zfill = recomp::mem_r<uint32_t>(tls_dir + 32ULL);
    if (raw_end < raw_start) return false;

    const size_t raw_bytes = static_cast<size_t>(raw_end - raw_start);
    const size_t data_bytes = raw_bytes + static_cast<size_t>(zfill);
    const size_t alloc_bytes = 256u + ((data_bytes + 63u) & ~63ULL);

    const uint64_t blk = recomp::mem::GuestVmaManager::instance().virtual_alloc(
        0, std::max<size_t>(65536u, alloc_bytes), recomp::mem::kMemReserve | recomp::mem::kMemCommit,
        recomp::mem::kPageReadWrite);
    if (!blk) return false;

    const uint64_t tls_data_va = blk + 256ULL;
    if (raw_bytes > 0) {
        std::memcpy(ptr_of<void>(tls_data_va), ptr_of<const void>(raw_start), raw_bytes);
    }
    if (idx_va) {
        recomp::mem_w<uint32_t>(idx_va, 0u); // Module TLS index 0
    }
    // TEB+0x58 -> ThreadLocalStoragePointer (void** array); slot 0 -> tls_data_va
    recomp::mem_w<uint64_t>(blk + 0ULL, tls_data_va);
    recomp::mem_w<uint64_t>(teb_va + 0x58ULL, blk);
    if (out_tls_alloc_va) *out_tls_alloc_va = blk;
    return true;
}

bool signal_sai2_completion_event(uint64_t event_handle) {
    auto event = sync_mgr().find(event_handle);
    if (!event || event->kind != SyncKind::Event) return false;
    {
        std::lock_guard<std::mutex> lk(event->mu);
        event->signaled = true;
    }
    event->cv.notify_all();
    return true;
}

Sai2Win32TelemetrySnapshot get_sai2_win32_telemetry() {
    auto& t = tel();
    Sai2Win32TelemetrySnapshot out{};
    out.total_api_calls = t.total_calls.load(std::memory_order_relaxed);
    out.kernel32_calls = t.k32_calls.load(std::memory_order_relaxed);
    out.user32_calls = t.u32_calls.load(std::memory_order_relaxed);
    out.gdi32_calls = t.gdi_calls.load(std::memory_order_relaxed);
    out.other_dll_calls = t.other_calls.load(std::memory_order_relaxed);
    out.windows_created = t.windows_created.load(std::memory_order_relaxed);
    out.dib_sections_created = t.dibs_created.load(std::memory_order_relaxed);
    out.messages_dispatched = t.msgs_dispatched.load(std::memory_order_relaxed);
    out.threads_spawned = t.threads_spawned.load(std::memory_order_relaxed);
    out.primary_hwnd = t.primary_hwnd.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(t.mu);
        out.last_api = t.last_api;
        out.last_window_title = t.last_window_title;
        out.last_message_box = t.last_msgbox;
        for (size_t i = 0; i < t.recent.size(); ++i) {
            if (i) out.recent_apis += " -> ";
            out.recent_apis += t.recent[i];
        }
    }
    return out;
}

void reset_sai2_win32_telemetry() {
    auto& t = tel();
    recomp::input::PointerInputManager::instance().reset_state();
    {
        std::lock_guard<std::mutex> lk(g_window_policy_mu);
        g_float_panel_dock_sizes.clear();
        g_pending_default_center.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_defer_pos_mu);
        g_defer_batches.clear();
        g_next_hdwp = 0x33000100ULL;
    }
    {
        std::lock_guard<std::mutex> lk(u32_aux().mu);
        u32_aux().hwnd_props.clear();
    }
    {
        auto& tr = fullscreen_stage2_tracker();
        std::lock_guard<std::mutex> lk(tr.mu);
        tr.stage2_active = false;
        tr.saw_menu_bar_chrome = false;
        tr.enter_generation.store(0, std::memory_order_release);
    }
    sfl_glyph_refresh_timer().cancel();
    t.total_calls.store(0);
    t.k32_calls.store(0);
    t.u32_calls.store(0);
    t.gdi_calls.store(0);
    t.other_calls.store(0);
    t.windows_created.store(0);
    t.dibs_created.store(0);
    t.msgs_dispatched.store(0);
    t.threads_spawned.store(0);
    t.primary_hwnd.store(0);
    t.primary_startup_maximize_pending.store(false);
    g_desktop_metrics_resize_pending.store(false, std::memory_order_release);
    t.file_browser_hwnd.store(0);
    t.file_browser_default_rect_applied.store(false);
    std::lock_guard<std::mutex> lk(t.mu);
    t.last_api.clear();
    t.last_window_title.clear();
    t.last_msgbox.clear();
    t.recent.clear();
}

void set_sai2_win32_trace_logging(bool enabled) noexcept {
    tel().trace_log.store(enabled, std::memory_order_relaxed);
}

bool is_sai2_host_menu_supported() noexcept {
    const auto layout = recomp::apps::get_sai2_sfl_menu_layout();
    return layout.supported && layout.other_menu_id != 0;
}

void configure_sai2_host_menu(bool enabled,
                              const std::vector<recomp::host::HostMenuEntry>& entries) {
    auto& hs = host_menu_state();
    std::lock_guard<std::mutex> lk(hs.mu);
    hs.enabled = enabled;
    hs.entries = entries;
    hs.generation.fetch_add(1, std::memory_order_acq_rel);
}

void set_sai2_host_menu_action_callback(recomp::host::HostMenuActionCallback cb) noexcept {
    host_menu_state().callback.store(cb, std::memory_order_release);
}

void set_sai2_delete_confirm_callback(recomp::host::HostDeleteConfirmCallback cb) {
    auto& s = shell_hle::delete_confirm_state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.cb = std::move(cb);
}

void notify_sai2_desktop_metrics_changed() noexcept {
    g_desktop_metrics_resize_pending.store(true, std::memory_order_release);
    const uint64_t primary = tel().primary_hwnd.load(std::memory_order_acquire);
    if (primary != 0) {
        recomp::gui::WindowManager::instance().post_message_hwnd(
            primary, recomp::gui::kWmNull, 0ULL, 0LL);
    }
}

bool is_sai2_fullscreen_chrome_hidden() noexcept {
    return probe_primary_fullscreen_stage2(nullptr, nullptr);
}

uint64_t get_sai2_fullscreen_chrome_hidden_enter_generation() noexcept {
    return fullscreen_stage2_tracker().enter_generation.load(std::memory_order_acquire);
}

void set_sai2_boot_trace_file(const std::string& path) {
    auto& s = trace_sink();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.fp) {
        std::fclose(s.fp);
        s.fp = nullptr;
    }
    s.file_lines = 0;
    s.logcat_lines = 0;
    if (!path.empty()) {
        s.fp = std::fopen(path.c_str(), "wb");
    }
}

} // namespace recomp::os
