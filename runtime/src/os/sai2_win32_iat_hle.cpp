// Complete Win32 IAT HLE Registration Layer for real sai2.exe (370/370 static imports across 14 DLLs
// + dynamic wintab32.dll / dwmapi.dll).
// Clean-room C++20 implementation mapping directly onto P1-P4 runtime subsystems (GuestVmaManager,
// mimalloc/low-39 heap, GuestHandleTable, futex CriticalSection, FLS, SEH/Unwind, WindowManager,
// GdiManager, FontRegistry, ImeBridge, WinTabManager, PrivateProfileStore, VirtualRegistry, SafLeaseTable).

#include "sai2_win32_iat_hle.hpp"

#include "saf_lease_table.hpp"
#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_fls.hpp"
#include "guest_heap.hpp"
#include "guest_io.hpp"
#include "guest_path.hpp"
#include "guest_sync.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "ime_bridge.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "pe_runner.hpp"
#include "private_profile_ini.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"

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

std::atomic<bool> g_sysid_fill_value{false};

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
};

struct MenuState {
    bool popup = false;
    uint32_t style = 0;
    uint32_t cyMax = 0;
    uint64_t hbrBack = 0;
    uint32_t context_help_id = 0;
    uint64_t menu_data = 0;
    std::vector<MenuItemState> items;
};

struct User32AuxState {
    std::mutex mu;
    uint64_t next_menu = 0x0000000030000100ULL;
    uint64_t next_rgn = 0x0000000031000100ULL;
    uint64_t next_clip_fmt = 0xC100ULL;
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>> hwnd_props;
    std::unordered_map<uint64_t, MenuState> menus;
    std::unordered_map<uint64_t, recomp::gui::WinRect> regions;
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
        uint16_t show = 1u; // SW_SHOWNORMAL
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
    const bool ok = hle_ReadFile(a1(c), ptr_of<void>(a2(c)), static_cast<uint32_t>(a3(c)), &got);
    if (a4(c)) *ptr_of<uint32_t>(a4(c)) = got;
    c->gpr[0] = ok ? 1ULL : 0ULL;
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
extern std::atomic<uint64_t> g_host_main_hwnd;
extern std::atomic<uint64_t> g_host_menu_root;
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
    if (x == static_cast<int32_t>(0x80000000u)) x = 0;
    if (y == static_cast<int32_t>(0x80000000u)) y = 0;
    const bool zero_size_menu_capture = parent != 0 && style == 0x40000020u && w == 0 && h == 0;
    if (!zero_size_menu_capture && (w <= 0 || w == static_cast<int32_t>(0x80000000u)))
        w = recomp::gui::WindowManager::instance().get_system_metrics(0);
    if (!zero_size_menu_capture && (h <= 0 || h == static_cast<int32_t>(0x80000000u)))
        h = recomp::gui::WindowManager::instance().get_system_metrics(1);

    std::u16string cname;
    if ((cls_va >> 16) == 0) cname = recomp::io::utf8_to_utf16("#" + std::to_string(cls_va));
    else cname = ptr_of<const char16_t>(cls_va);

    const uint64_t hwnd = recomp::gui::WindowManager::instance().create_window_ex_w(
        ex_style, cname.c_str(), title_w ? title_w : u"", style, x, y, w, h, parent, create_param, hmenu);
    const std::string t8 = recomp::io::utf16_to_utf8(title_w ? title_w : u"");
    if (hwnd) {
        if (parent == 0 && w >= 640 && t8.find("PaintTool SAI") != std::string::npos) {
            g_host_main_hwnd.store(hwnd, std::memory_order_release);
        }
        tel().windows_created.fetch_add(1, std::memory_order_relaxed);
        if (parent == 0 && tel().primary_hwnd.load() == 0) {
            tel().primary_hwnd.store(hwnd);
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
    c->gpr[0] = recomp::gui::WindowManager::instance().destroy_window(hwnd) ? 1ULL : 0ULL;
    uint64_t expected = hwnd;
    g_host_main_hwnd.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
}
void u32_ShowWindow(CPUContext* c) {
    note_api(1, "user32!ShowWindow");
    SAI2_LOGW("ShowWindow(hwnd=0x%llx, cmd=%d)\n", static_cast<unsigned long long>(a1(c)), static_cast<int32_t>(a2(c)));
    c->gpr[0] = recomp::gui::WindowManager::instance().show_window(a1(c), static_cast<int32_t>(a2(c))) ? 1ULL : 0ULL;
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
    wm.invalidate_rect(a1(c), ptr_of<const recomp::gui::WinRect>(a2(c)));
    if ((static_cast<uint32_t>(a4(c)) & 0x0400u /*RDW_FRAME*/) != 0) {
        wm.request_nonclient_paint(a1(c), false);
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
}
void u32_SetWindowPos(CPUContext* c) {
    note_api(1, "user32!SetWindowPos");
    c->gpr[0] = recomp::gui::WindowManager::instance().set_window_pos(
        a1(c), static_cast<int32_t>(a3(c)), static_cast<int32_t>(a4(c)),
        static_cast<int32_t>(a5(c)), static_cast<int32_t>(a6(c)), static_cast<uint32_t>(a7(c))) ? 1ULL : 0ULL;
}
void u32_BeginDeferWindowPos(CPUContext* c) { note_api(1, "user32!BeginDeferWindowPos"); c->gpr[0] = 0x33000100ULL; }
void u32_DeferWindowPos(CPUContext* c) {
    note_api(1, "user32!DeferWindowPos");
    recomp::gui::WindowManager::instance().set_window_pos(
        a2(c), static_cast<int32_t>(a4(c)), static_cast<int32_t>(a5(c)),
        static_cast<int32_t>(a6(c)), static_cast<int32_t>(a7(c)), static_cast<uint32_t>(a8(c)));
    c->gpr[0] = a1(c);
}
void u32_EndDeferWindowPos(CPUContext* c) { note_api(1, "user32!EndDeferWindowPos"); c->gpr[0] = 1ULL; }
void u32_IsWindowVisible(CPUContext* c) {
    note_api(1, "user32!IsWindowVisible");
    c->gpr[0] = recomp::gui::WindowManager::instance().is_window_visible(a1(c)) ? 1ULL : 0ULL;
}
void u32_GetParent(CPUContext* c) {
    note_api(1, "user32!GetParent");
    c->gpr[0] = recomp::gui::WindowManager::instance().get_parent(a1(c));
}
void u32_SetParent(CPUContext* c) {
    note_api(1, "user32!SetParent");
    c->gpr[0] = recomp::gui::WindowManager::instance().set_parent(a1(c), a2(c));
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
        const auto kids = recomp::gui::WindowManager::instance().get_child_windows(a1(c));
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
    recomp::gui::WinRect rf{0, 0, 0, 0}, rt{0, 0, 0, 0};
    if (a1(c)) recomp::gui::WindowManager::instance().get_window_rect(a1(c), &rf);
    if (a2(c)) recomp::gui::WindowManager::instance().get_window_rect(a2(c), &rt);
    const int32_t dx = rf.left - rt.left;
    const int32_t dy = rf.top - rt.top;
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
        std::memcpy(p + 0, &len, 4);
        std::memcpy(p + 8, &show, 4);
        recomp::gui::WinRect r{0, 0, recomp::gui::WindowManager::instance().get_system_metrics(0),
                               recomp::gui::WindowManager::instance().get_system_metrics(1)};
        recomp::gui::WindowManager::instance().get_window_rect(a1(c), &r);
        std::memcpy(p + 28, &r, 16);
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
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().set_window_long_ptr_w(
        a1(c), static_cast<int32_t>(a2(c)), static_cast<int64_t>(a3(c))));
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
    c->gpr[0] = (msg->message == recomp::gui::kWmQuit) ? 0ULL : 1ULL;
}
void u32_PeekMessageW(CPUContext* c) {
    note_api(1, "user32!PeekMessageW");
    auto* msg = ptr_of<recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = 0; return; }
    const bool remove_m = (a5(c) & 1u /*PM_REMOVE*/) != 0;
    c->gpr[0] = recomp::gui::WindowManager::instance().fetch_message(
        msg, a2(c), static_cast<uint32_t>(a3(c)), static_cast<uint32_t>(a4(c)), false, remove_m) ? 1ULL : 0ULL;
}
void u32_WaitMessage(CPUContext* c) {
    note_api(1, "user32!WaitMessage");
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    c->gpr[0] = 1ULL;
}
void u32_TranslateMessage(CPUContext* c) { note_api(1, "user32!TranslateMessage"); c->gpr[0] = 0ULL; }
void u32_DispatchMessageW(CPUContext* c) {
    note_api(1, "user32!DispatchMessageW");
    const auto* msg = ptr_of<const recomp::gui::WinMsg64>(a1(c));
    if (!msg) { c->gpr[0] = 0; return; }
    tel().msgs_dispatched.fetch_add(1, std::memory_order_relaxed);
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().dispatch_message(*msg));
}
void u32_SendMessageW(CPUContext* c) {
    note_api(1, "user32!SendMessageW");
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().send_message(
        a1(c), static_cast<uint32_t>(a2(c)), a3(c), static_cast<int64_t>(a4(c))));
}
void u32_PostMessageW(CPUContext* c) {
    note_api(1, "user32!PostMessageW");
    c->gpr[0] = recomp::gui::WindowManager::instance().post_message_hwnd(
        a1(c), static_cast<uint32_t>(a2(c)), a3(c), static_cast<int64_t>(a4(c))) ? 1ULL : 0ULL;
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
    c->gpr[0] = static_cast<uint64_t>(recomp::gui::WindowManager::instance().def_window_proc_w(
        a1(c), static_cast<uint32_t>(a2(c)), a3(c), static_cast<int64_t>(a4(c))));
}
void u32_GetMessageExtraInfo(CPUContext* c) { note_api(1, "user32!GetMessageExtraInfo"); c->gpr[0] = recomp::gui::hle_GetMessageExtraInfo(); }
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
            if (!no_clip && y + cy > r->bottom) break; // clip to caller's drawing rect
            int32_t x = r->left;
            if (halign == 1u) x = r->left + (avail_w - measure(txt + ln.first, static_cast<int32_t>(ln.second))) / 2;
            else if (halign == 2u) x = r->right - measure(txt + ln.first, static_cast<int32_t>(ln.second));
            if (ln.second > 0) gdi.ext_text_out_w(a1(c), x, y, txt + ln.first, static_cast<int32_t>(ln.second), nullptr);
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
    auto& wm = recomp::gui::WindowManager::instance();
    const int32_t lx = static_cast<int32_t>(static_cast<uint32_t>(a2(c)));
    const int32_t ly = static_cast<int32_t>(static_cast<uint32_t>(a2(c) >> 32));
    int32_t sx = lx, sy = ly;
    if (a1(c) != 0) wm.client_to_screen_coords(a1(c), lx, ly, &sx, &sy);
    const uint64_t hit = wm.window_from_point(sx, sy);
    c->gpr[0] = (hit != 0 && (a1(c) == 0 || hit == a1(c) || wm.is_child(a1(c), hit))) ? hit : 0ULL;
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
void u32_SetCaretPos(CPUContext* c) {
    note_api(1, "user32!SetCaretPos");
    recomp::input::ImeBridge::instance().set_caret_pos(
        recomp::gui::WindowManager::instance().get_focus(), static_cast<int32_t>(a1(c)), static_cast<int32_t>(a2(c)));
    c->gpr[0] = 1ULL;
}
void u32_GetKeyState(CPUContext* c) {
    note_api(1, "user32!GetKeyState");
    c->gpr[0] = static_cast<uint16_t>(recomp::input::ImeBridge::instance().get_key_state(static_cast<uint32_t>(a1(c))));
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
    copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 4), 32, u"\\\\.\\DISPLAY1");
    copy_u16_to_guest(reinterpret_cast<char16_t*>(p + 68), 128, u"SAI2-Native Virtual Display");
    uint32_t state = 0x05u; // DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE
    std::memcpy(p + 324, &state, 4);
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
std::atomic<uint64_t> g_host_main_hwnd{0};
std::atomic<uint64_t> g_host_menu_root{0};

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
    uint64_t expected = 0;
    g_host_menu_root.compare_exchange_strong(expected, h, std::memory_order_acq_rel);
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
void u32_DestroyMenu(CPUContext* c) {
    note_api(1, "user32!DestroyMenu");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = a1(c);
    u32_aux().menus.erase(h);
    uint64_t expected = h;
    g_host_menu_root.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
    c->gpr[0] = 1ULL;
}
void u32_GetMenuItemCount(CPUContext* c) {
    note_api(1, "user32!GetMenuItemCount");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    auto it = u32_aux().menus.find(a1(c));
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

// POC host non-client menu bar. SAI builds its HMENU tree but never queries or
// sets it on a window; a native Windows non-client area would paint it.
struct HostMenuHitRect {
    int32_t x = 0, y = 0, w = 0, h = 0;
    int32_t index = -1;
};
struct HostMenuUiState {
    int32_t open_root = -1;
    int32_t hover_root = -1;
    int32_t hover_popup = -1;
    std::vector<HostMenuHitRect> root_rects;
    std::vector<HostMenuHitRect> popup_rects;
};
std::mutex g_host_menu_ui_mu;
HostMenuUiState g_host_menu_ui;
constexpr int32_t kHostMenuBarH = kSai2HostMenuBarLogicalHeight;
constexpr int32_t kHostMenuRowH = 22;
constexpr int32_t kHostMenuItemPadX = 10;

std::u16string host_menu_label(const std::u16string& raw) {
    std::u16string out;
    bool escaped_amp = false;
    for (char16_t ch : raw) {
        if (ch == u'\t' || ch == 0) break;
        if (ch == u'&') {
            if (escaped_amp) out.push_back(u'&');
            escaped_amp = !escaped_amp;
            continue;
        }
        escaped_amp = false;
        out.push_back(ch);
    }
    return out;
}

bool host_menu_render_impl(uint8_t* rgba, int32_t fb_width, int32_t fb_height,
                           int32_t fb_stride_bytes, int32_t guest_scale) {
    const uint64_t root_handle = g_host_menu_root.load(std::memory_order_acquire);
    if (!root_handle || !rgba || fb_width <= 0 || fb_height <= 0 || guest_scale <= 0) return false;
    MenuState root;
    {
        std::lock_guard<std::mutex> lk(u32_aux().mu);
        auto it = u32_aux().menus.find(root_handle);
        if (it == u32_aux().menus.end() || it->second.items.empty()) return false;
        root = it->second;
    }
    const int32_t logical_w = std::max(1, fb_width / guest_scale);
    const int32_t logical_h = std::max(1, fb_height / guest_scale);
    struct Scratch {
        int32_t w = 0, h = 0;
        uint64_t hdc = 0, hbmp = 0, font = 0;
    };
    static Scratch scratch;
    auto& gdi = recomp::gui::GdiManager::instance();
    if (scratch.w != logical_w || scratch.h != logical_h) {
        if (scratch.hdc) gdi.delete_dc(scratch.hdc);
        if (scratch.hbmp) gdi.delete_object(scratch.hbmp);
        if (scratch.font) gdi.delete_object(scratch.font);
        scratch = {};
        recomp::gui::BitmapInfoHeader bmi{};
        bmi.biSize = sizeof(bmi);
        bmi.biWidth = logical_w;
        bmi.biHeight = -logical_h;
        bmi.biPlanes = 1;
        bmi.biBitCount = 32;
        uint64_t bits = 0;
        scratch.hbmp = gdi.create_dib_section(bmi, &bits);
        scratch.hdc = gdi.create_compatible_dc(0);
        if (!scratch.hbmp || !scratch.hdc) return false;
        gdi.select_object(scratch.hdc, scratch.hbmp);
        scratch.font = gdi.create_font_w(14, 400, false, u"Tahoma");
        if (scratch.font) gdi.select_object(scratch.hdc, scratch.font);
        gdi.set_bk_mode(scratch.hdc, recomp::gui::kBkTransparent);
        scratch.w = logical_w;
        scratch.h = logical_h;
    }
    auto bmp = gdi.get_object(scratch.hbmp);
    if (!bmp || !bmp->topdown_pixels()) return false;
    uint8_t* pixels = bmp->topdown_pixels();
    auto fill = [&](int32_t x, int32_t y, int32_t w, int32_t h, uint32_t bgra) {
        x = std::max(0, x); y = std::max(0, y);
        w = std::min(w, logical_w - x); h = std::min(h, logical_h - y);
        for (int32_t yy = y; yy < y + h; ++yy) {
            auto* row = reinterpret_cast<uint32_t*>(pixels + static_cast<size_t>(yy) * bmp->stride_bytes);
            for (int32_t xx = x; xx < x + w; ++xx) row[xx] = bgra;
        }
    };
    auto label_width = [&](const std::u16string& label) -> int32_t {
        int32_t cx = 0, cy = 0;
        if (!gdi.get_text_extent_point32_w(scratch.hdc, label.data(), static_cast<int32_t>(label.size()), &cx, &cy)) {
            cx = static_cast<int32_t>(label.size()) * 7;
        }
        return std::max(12, cx);
    };
    auto draw_label = [&](int32_t x, int32_t y, const std::u16string& label, bool selected, bool disabled) {
        gdi.set_text_color(scratch.hdc, selected ? 0x00FFFFFFu : (disabled ? 0x00808080u : 0x00202020u));
        gdi.ext_text_out_w(scratch.hdc, x, y + 4, label.data(), static_cast<int32_t>(label.size()), nullptr);
    };
    fill(0, 0, logical_w, kHostMenuBarH, 0xFFF0F0F0u);
    fill(0, kHostMenuBarH - 1, logical_w, 1, 0xFFA0A0A0u);
    HostMenuUiState next_ui;
    int32_t hover_root = -1, hover_popup = -1;
    {
        std::lock_guard<std::mutex> lk(g_host_menu_ui_mu);
        next_ui.open_root = g_host_menu_ui.open_root;
        hover_root = g_host_menu_ui.hover_root;
        hover_popup = g_host_menu_ui.hover_popup;
    }
    int32_t cursor_x = 4;
    for (size_t i = 0; i < root.items.size(); ++i) {
        const auto& item = root.items[i];
        if ((item.fType & kMftSeparator) != 0) continue;
        const std::u16string label = host_menu_label(item.text);
        if (label.empty()) continue;
        const int32_t item_w = label_width(label) + kHostMenuItemPadX * 2;
        HostMenuHitRect rc{cursor_x, 0, item_w, kHostMenuBarH, static_cast<int32_t>(i)};
        next_ui.root_rects.push_back(rc);
        const bool selected = next_ui.open_root == static_cast<int32_t>(i) ||
                              (next_ui.open_root < 0 && hover_root == static_cast<int32_t>(i));
        if (selected) fill(rc.x, 0, rc.w, kHostMenuBarH - 1, 0xFFE5E5E5u);
    draw_label(cursor_x + kHostMenuItemPadX, 0, label, false, (item.fState & kMfsDisabled) != 0u);
        cursor_x += item_w;
        if (cursor_x + 36 >= logical_w) break;
    }
    int32_t popup_h = 0, popup_x = 0, popup_w = 0;
    if (next_ui.open_root >= 0 && next_ui.open_root < static_cast<int32_t>(root.items.size())) {
        const uint64_t popup_handle = root.items[next_ui.open_root].hSubMenu;
        if (popup_handle) {
            MenuState popup;
            {
                std::lock_guard<std::mutex> lk(u32_aux().mu);
                auto it = u32_aux().menus.find(popup_handle);
                if (it != u32_aux().menus.end()) popup = it->second;
            }
            if (!popup.items.empty()) {
                int32_t max_w = 160;
                for (const auto& item : popup.items) {
                    if ((item.fType & kMftSeparator) != 0) continue;
                    const std::u16string label = host_menu_label(item.text);
                    const int32_t extra = item.hSubMenu ? 20 : 0;
                    max_w = std::max(max_w, label_width(label) + kHostMenuItemPadX * 2 + 12 + extra + 8);
                }
                popup_w = std::min(max_w, logical_w - 4);
                popup_h = static_cast<int32_t>(popup.items.size()) * kHostMenuRowH + 4;
                popup_x = 4;
                for (const auto& rr : next_ui.root_rects) {
                    if (rr.index == next_ui.open_root) {
                        popup_x = std::clamp(rr.x, 2, std::max(2, logical_w - popup_w - 2));
                        break;
                    }
                }
                if (kHostMenuBarH + popup_h > logical_h) popup_h = std::max(0, logical_h - kHostMenuBarH);
                if (popup_h > 0) {
                    fill(popup_x - 1, kHostMenuBarH - 1, popup_w + 2, popup_h + 2, 0xFF9A9A9Au);
                    fill(popup_x, kHostMenuBarH, popup_w, popup_h, 0xFFF8F8F8u);
                    int32_t py = kHostMenuBarH + 2;
                    for (size_t i = 0; i < popup.items.size(); ++i) {
                        const auto& item = popup.items[i];
                        HostMenuHitRect row{popup_x, py, popup_w, kHostMenuRowH, static_cast<int32_t>(i)};
                        if ((item.fType & kMftSeparator) != 0) {
                            fill(popup_x + 8, py + kHostMenuRowH / 2, popup_w - 16, 1, 0xFFB0B0B0u);
                        } else {
                            next_ui.popup_rects.push_back(row);
                            const bool hov = hover_popup == static_cast<int32_t>(i);
                            if (hov) fill(row.x + 1, row.y, row.w - 2, row.h, 0xFF2F7FD8u);
                            std::u16string label = host_menu_label(item.text);
                            if (item.hSubMenu) label += u" >";
            draw_label(row.x + kHostMenuItemPadX, row.y, label, hov, (item.fState & kMfsDisabled) != 0u);
                        }
                        py += kHostMenuRowH;
                        if (py >= logical_h) break;
                    }
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_host_menu_ui_mu);
        g_host_menu_ui.root_rects = next_ui.root_rects;
        g_host_menu_ui.popup_rects = next_ui.popup_rects;
    }
    auto blit = [&](int32_t rx, int32_t ry, int32_t rw, int32_t rh) {
        const int32_t px0 = std::max(0, rx);
        const int32_t py0 = std::max(0, ry);
        const int32_t px1 = std::min(logical_w, rx + rw);
        const int32_t py1 = std::min(logical_h, ry + rh);
        for (int32_t sy = py0; sy < py1; ++sy) {
            for (int32_t sx = px0; sx < px1; ++sx) {
                const auto* src = reinterpret_cast<const uint8_t*>(pixels + static_cast<size_t>(sy) * bmp->stride_bytes) + sx * 4;
                for (int32_t dy = 0; dy < guest_scale; ++dy) {
                    const int32_t oy = sy * guest_scale + dy;
                    if (oy < 0 || oy >= fb_height) continue;
                    uint8_t* out = rgba + static_cast<size_t>(oy) * fb_stride_bytes;
                    for (int32_t dx = 0; dx < guest_scale; ++dx) {
                        const int32_t ox = sx * guest_scale + dx;
                        if (ox < 0 || ox >= fb_width) continue;
                        out[ox * 4 + 0] = src[2];
                        out[ox * 4 + 1] = src[1];
                        out[ox * 4 + 2] = src[0];
                        out[ox * 4 + 3] = 255u;
                    }
                }
            }
        }
    };
    blit(0, 0, logical_w, kHostMenuBarH);
    if (popup_h > 0) blit(popup_x - 1, kHostMenuBarH - 1, popup_w + 2, popup_h + 2);
    return true;
}

bool host_menu_notify_popup_init(int32_t root_index) {
    if (root_index < 0) return false;
    const uint64_t hwnd = g_host_main_hwnd.load(std::memory_order_acquire);
    const uint64_t root_handle = g_host_menu_root.load(std::memory_order_acquire);
    if (!hwnd || !root_handle) return false;
    uint64_t popup_handle = 0;
    {
        std::lock_guard<std::mutex> lk(u32_aux().mu);
        auto it = u32_aux().menus.find(root_handle);
        if (it != u32_aux().menus.end() && root_index < static_cast<int32_t>(it->second.items.size())) {
            popup_handle = it->second.items[root_index].hSubMenu;
        }
    }
    if (!popup_handle) return true;
    // A real Win32 menu sends these synchronously before painting a popup. SAI
    // uses them to call EnableMenuItem and grey out File/Open and Save As when
    // no real certificate is installed. Without them our Host-drawn POC showed
    // those commands as enabled and posted commands Windows would never send.
    auto& wm = recomp::gui::WindowManager::instance();
    // Android UI-thread callers hold rt().mu while Guest may be blocked waiting
    // for that same UI thread to start SAF. Never wait unbounded here: if Guest
    // cannot answer promptly, leave the popup closed rather than ANR/deadlock.
    int64_t ignored = 0;
    if (!wm.try_send_message(hwnd, 0x0116u /*WM_INITMENU*/, root_handle, 0, &ignored, 100u))
        return false;
    if (!wm.try_send_message(hwnd, 0x0117u /*WM_INITMENUPOPUP*/, popup_handle,
                             static_cast<int64_t>(static_cast<uint32_t>(root_index) & 0xFFFFu),
                             &ignored, 100u))
        return false;
    return true;
}

bool host_menu_pointer_impl(int32_t gx, int32_t gy, int32_t action_kind, int32_t /*buttons*/) {
    std::lock_guard<std::mutex> lk(g_host_menu_ui_mu);
    auto& ui = g_host_menu_ui;
    if (ui.root_rects.empty()) return false;
    auto hit = [&](const std::vector<HostMenuHitRect>& rects) -> int32_t {
        for (const auto& r : rects) {
            if (gx >= r.x && gy >= r.y && gx < r.x + r.w && gy < r.y + r.h) return r.index;
        }
        return -1;
    };
    const int32_t hit_root = hit(ui.root_rects);
    const int32_t hit_popup = hit(ui.popup_rects);
    const bool in_bar = gy >= 0 && gy < kHostMenuBarH && gx >= 0;
    const bool move = (action_kind == 1 || action_kind == 5);
    const bool down = (action_kind == 0);
    const bool up = (action_kind == 2);
    const bool cancel = (action_kind == 3);
    bool changed = false;
    if (cancel) {
        changed = ui.open_root >= 0 || ui.hover_root >= 0 || ui.hover_popup >= 0;
        ui.open_root = ui.hover_root = ui.hover_popup = -1;
        return changed || in_bar;
    }
    if (move) {
        if (ui.open_root >= 0) {
            if (hit_root >= 0 && hit_root != ui.open_root) {
                ui.open_root = ui.hover_root = hit_root;
                ui.hover_popup = -1;
                ui.popup_rects.clear();
                if (!host_menu_notify_popup_init(ui.open_root)) {
                    ui.open_root = ui.hover_root = ui.hover_popup = -1;
                    ui.popup_rects.clear();
                }
                return true;
            }
            if (ui.hover_popup != hit_popup) { ui.hover_popup = hit_popup; changed = true; }
            if (ui.hover_root != hit_root) { ui.hover_root = hit_root; }
        } else if (ui.hover_root != hit_root) {
            ui.hover_root = hit_root;
            changed = true;
        }
        return changed || hit_root >= 0 || hit_popup >= 0 || in_bar;
    }
    if (down) {
        if (hit_root >= 0) {
            ui.open_root = (ui.open_root == hit_root) ? -1 : hit_root;
            ui.hover_root = hit_root;
            ui.hover_popup = -1;
            ui.popup_rects.clear();
            if (ui.open_root >= 0 && !host_menu_notify_popup_init(ui.open_root)) {
                ui.open_root = ui.hover_root = ui.hover_popup = -1;
                ui.popup_rects.clear();
            }
            return true;
        }
        if (in_bar) {
            if (ui.open_root >= 0) {
                ui.open_root = ui.hover_root = ui.hover_popup = -1;
                ui.popup_rects.clear();
            }
            return true;
        }
        if (ui.open_root >= 0) {
            if (hit_popup < 0) { ui.open_root = ui.hover_root = ui.hover_popup = -1; ui.popup_rects.clear(); }
            return true;
        }
        return false;
    }
    if (up && ui.open_root >= 0) {
        if (hit_popup >= 0) {
            const uint64_t root_handle = g_host_menu_root.load(std::memory_order_acquire);
            uint32_t command_id = 0, state = 0;
            uint64_t submenu = 0;
            {
                std::lock_guard<std::mutex> mlk(u32_aux().mu);
                auto rit = u32_aux().menus.find(root_handle);
                if (rit != u32_aux().menus.end() && ui.open_root < static_cast<int32_t>(rit->second.items.size())) {
                    auto mit = u32_aux().menus.find(rit->second.items[ui.open_root].hSubMenu);
                    if (mit != u32_aux().menus.end() && hit_popup < static_cast<int32_t>(mit->second.items.size())) {
                        const auto& mi = mit->second.items[hit_popup];
                        command_id = mi.wID; submenu = mi.hSubMenu; state = mi.fState;
                    }
                }
            }
            if (submenu == 0 && command_id != 0 && (state & kMfsDisabled) == 0u) {
                ui.open_root = ui.hover_root = ui.hover_popup = -1;
                ui.popup_rects.clear();
                const uint64_t hwnd = g_host_main_hwnd.load(std::memory_order_acquire);
                if (hwnd) recomp::gui::WindowManager::instance().post_message_hwnd(hwnd, 0x0111u /*WM_COMMAND*/, command_id, 0LL);
                // Target-image command ID (stable across UI languages); the
                // SetWindowText bridge independently validates that image.
                if (command_id == 131557u) {
                    g_sysid_fill_value.store(true, std::memory_order_release);
                }
            }
        }
        if (ui.open_root >= 0 && hit_popup < 0 && hit_root < 0) {
            ui.open_root = ui.hover_root = ui.hover_popup = -1;
            ui.popup_rects.clear();
        }
        return true;
    }
    if (up && in_bar) return true;
    return false;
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
// The recompiled Alpha.2026.12.06 image keeps its hardware code in a private
// global. This bridge is only safe for that exact, non-relocated image; any
// other build/version is left to its own formatter rather than reading junk.
bool sai2_read_verified_hardware_code(uint32_t* out) noexcept {
    if (!out) return false;
    recomp::ldr::LoadedModule mod{};
    if (!recomp::ldr::ModuleManager::instance().get_module_snapshot("sai2.exe", mod)) return false;
    if (mod.base != 0x140000000ULL || mod.size_of_image != 0x534000u) return false;
    static constexpr uint8_t kWriterSignature[] = {
        0x44,0x89,0x1d,0x6f,0x40,0x1c,0x00,0x33,0xc0,0x48,0x81,0xc4,
        0x40,0x02,0x00,0x00,0x5b,0xc3,0x83,0xc8,0xff,0x48,0x81,0xc4};
    const uint64_t sig_va = mod.base + 0x002E9CB2ULL;
    for (size_t i = 0; i < sizeof(kWriterSignature); ++i) {
        if (recomp::mem_r<uint8_t>(sig_va + i) != kWriterSignature[i]) return false;
    }
    const uint32_t code = recomp::mem_r<uint32_t>(mod.base + 0x004ADD28ULL);
    if (code == 0u) return false;
    *out = code;
    return true;
}
void u32_SetWindowTextW(CPUContext* c) {
    note_api(1, "user32!SetWindowTextW");
    const uint64_t hwnd = a1(c);
    const auto* txt = ptr_of<const char16_t>(a2(c));
    int64_t res = recomp::gui::WindowManager::instance().send_message(
        hwnd, recomp::gui::kWmSetText, 0ULL, static_cast<int64_t>(a2(c)));
    std::string t = recomp::io::utf16_to_utf8(txt);
    if (t.empty() && g_sysid_fill_value.exchange(false)) {
        // SAI's dialog creates the value control empty and intends to format
        // its computed SHA-256 hardware code into it. The internal formatter
        // remains empty in this recompiled build, so populate the real control
        // from SAI's already-computed 32-bit hardware code via WM_SETTEXT.
        uint32_t hw_code = 0;
        if (sai2_read_verified_hardware_code(&hw_code)) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "%08X", hw_code);
            auto* wide = static_cast<char16_t*>(recomp::mem::hle_calloc(16u, sizeof(char16_t)));
            if (wide) {
                for (size_t i = 0; i < 8u; ++i) wide[i] = static_cast<char16_t>(hex[i]);
                res = recomp::gui::WindowManager::instance().send_message(
                    hwnd, recomp::gui::kWmSetText, 0ULL,
                    static_cast<int64_t>(reinterpret_cast<uintptr_t>(wide)));
                recomp::mem::hle_free(wide);
                t = hex;
            }
        }
    }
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
void gdi_DeleteObject(CPUContext* c) { note_api(2, "gdi32!DeleteObject"); c->gpr[0] = recomp::gui::GdiManager::instance().delete_object(a1(c)) ? 1ULL : 0ULL; }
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
    case 88: case 90: c->gpr[0] = 96ULL; break;                                              // LOGPIXELSX / Y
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
void gdi_EnumFontFamiliesExW(CPUContext* c) { note_api(2, "gdi32!EnumFontFamiliesExW"); c->gpr[0] = 1ULL; }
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
    tm[0] = 16; // tmHeight
    tm[1] = 13; // tmAscent
    tm[2] = 3;  // tmDescent
    tm[5] = 8;  // tmAveCharWidth
    tm[6] = 16; // tmMaxCharWidth
    tm[7] = 400; // tmWeight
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
    u32_aux().regions[h] = recomp::gui::WinRect{
        static_cast<int32_t>(a1(c)), static_cast<int32_t>(a2(c)),
        static_cast<int32_t>(a3(c)), static_cast<int32_t>(a4(c))};
    c->gpr[0] = h;
}
void gdi_CreateRectRgnIndirect(CPUContext* c) {
    note_api(2, "gdi32!CreateRectRgnIndirect");
    std::lock_guard<std::mutex> lk(u32_aux().mu);
    const uint64_t h = u32_aux().next_rgn;
    u32_aux().next_rgn += 4ULL;
    u32_aux().regions[h] = a1(c) ? *ptr_of<const recomp::gui::WinRect>(a1(c)) : recomp::gui::WinRect{0, 0, 0, 0};
    c->gpr[0] = h;
}
void gdi_ExtCreateRegion(CPUContext* c) { note_api(2, "gdi32!ExtCreateRegion"); gdi_CreateRectRgn(c); }
void gdi_RegionOp(CPUContext* c) { note_api(2, "gdi32!RegionOp"); c->gpr[0] = 2ULL; /* SIMPLEREGION */ }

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
    c->gpr[0] = 0x8007000EULL; // E_OUTOFMEMORY
}

void imm_ImmGetContext(CPUContext* c) { note_api(3, "imm32!ImmGetContext"); c->gpr[0] = a1(c) ? (0x38000000ULL | (a1(c) & 0xFFFFULL)) : 0ULL; }
void imm_ImmGetCompositionStringW(CPUContext* c) {
    note_api(3, "imm32!ImmGetCompositionStringW");
    c->gpr[0] = static_cast<uint64_t>(static_cast<int64_t>(recomp::input::ImeBridge::instance().imm_get_composition_string_w(
        static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)), static_cast<uint32_t>(a4(c)))));
}
void imm_ret_one(CPUContext* c) { note_api(3, "imm32!stub_true"); c->gpr[0] = 1ULL; }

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
constexpr uint32_t kSfgaoFolder = 0x20000000u;
constexpr uint32_t kSfgaoFileSystem = 0x40000000u;
constexpr uint32_t kSfgaoHasSubfolder = 0x80000000u;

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
void isf_NotImpl(CPUContext* c) { c->gpr[0] = 0x80004001ULL; }

} // namespace shell_hle

void isf_ParseDisplayName(CPUContext* c);
void isf_BindToObject(CPUContext* c);
void isf_EnumObjects(CPUContext* c);
void isf_GetAttributesOf(CPUContext* c);
void isf_GetDisplayNameOf(CPUContext* c);
void isf_EnumNext(CPUContext* c);
void isf_EnumNotImpl(CPUContext* c) { note_api(3, "IShellFolder::IEnumIDList_notimpl"); c->gpr[0] = 0x80004001ULL; }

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
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
    const auto* raw_name = ptr_of<const char16_t>(a4(c));
    std::u16string input = raw_name ? std::u16string(raw_name) : std::u16string();
    for (char16_t& ch : input) if (ch == u'/') ch = u'\\';
    while (input.size() > 4u && input.rfind(u"\\\\?\\", 0) == 0u) input.erase(0, 4u);
    while (input.size() > 4u && input.rfind(u"\\??\\", 0) == 0u) input.erase(0, 4u);
    if (!ppidl) { c->gpr[0] = 0x80004003ULL; return; }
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
            c->gpr[0] = 0x80070057ULL;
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
                c->gpr[0] = 0x80070057ULL;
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
        if (full.size() < base_parts.size() || base_parts.empty()) { c->gpr[0] = 0x80070057ULL; return; }
        comps.assign(full.begin() + static_cast<long>(base_parts.size()), full.end());
    }
    std::string target_host;
    struct stat target_st{};
    if (comps.empty() || !stat_host_path(target, &target_host, &target_st)) {
        c->gpr[0] = 0x80070002ULL;
        return;
    }
    uint64_t pidl = 0;
    if (!make_pidl(comps, &pidl)) { c->gpr[0] = 0x8007000EULL; return; }
    if (a5(c)) *ptr_of<uint32_t>(a5(c)) = static_cast<uint32_t>(input.size());
    if (a7(c)) {
        uint32_t attributes = kSfgaoFileSystem;
        if (S_ISDIR(target_st.st_mode)) attributes |= kSfgaoFolder;
        *ptr_of<uint32_t>(a7(c)) &= attributes;
    }
    *ppidl = pidl;
    c->gpr[0] = 0ULL;
}

void isf_BindToObject(CPUContext* c) {
    note_api(3, "IShellFolder::BindToObject");
    using namespace shell_hle;
    auto* ppv = ptr_of<uint64_t>(a5(c));
    if (!ppv) { c->gpr[0] = 0x80004003ULL; return; }
    *ppv = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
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
    if (!decode_pidl(a2(c), base, &target, &leaf)) { c->gpr[0] = 0x80070057ULL; return; }
    if (!is_dir_host(target)) {
        c->gpr[0] = 0x80070002ULL;
        return;
    }
    const uint64_t obj = create_shell_folder(target);
    if (!obj) { c->gpr[0] = 0x8007000EULL; return; }
    *ppv = obj;
    c->gpr[0] = 0ULL;
}

void isf_EnumObjects(CPUContext* c) {
    note_api(3, "IShellFolder::EnumObjects");
    using namespace shell_hle;
    auto* ppenum = ptr_of<uint64_t>(a4(c));
    if (!ppenum) { c->gpr[0] = 0x80004003ULL; return; }
    *ppenum = 0;
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    std::vector<std::u16string> names;
    if (base.empty()) {
        if (flags & 0x20u) { names.push_back(u"C:"); names.push_back(u"S:"); }
    } else {
        std::string host;
        struct stat root_st{};
        if (!is_dir_host(base, &host, &root_st)) { c->gpr[0] = 0x80070003ULL; return; }
        DIR* dir = opendir(host.c_str());
        if (!dir) { c->gpr[0] = 0x80070003ULL; return; }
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
    if (!obj) { c->gpr[0] = 0x8007000EULL; return; }
    obj[0] = get_shell_enum_vtable();
    if (!obj[0]) { recomp::mem::hle_free(obj); c->gpr[0] = 0x8007000EULL; return; }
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
    if (!rgelt && celt != 0) { c->gpr[0] = 0x80004003ULL; return; }
    uint32_t produced = 0;
    for (uint32_t i = 0; i < celt; ++i) rgelt[i] = 0;
    {
        std::lock_guard<std::mutex> lk(shell_mu());
        auto it = enums().find(a1(c));
        if (it == enums().end()) { c->gpr[0] = 0x80070057ULL; return; }
        auto& state = it->second;
        for (uint32_t i = 0; i < celt && state.cursor < state.names.size(); ++i) {
            const std::u16string& leaf = state.names[state.cursor];
            const uint16_t kind = (leaf.size() == 2u && leaf[1] == u':') ? kItemDrive : kItemComponent;
            std::vector<PidlComponent> one{PidlComponent{kind, leaf}};
            uint64_t pidl = 0;
            if (!make_pidl(one, &pidl)) {
                if (fetched) *fetched = produced;
                c->gpr[0] = 0x8007000EULL;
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
    if (!mask) { c->gpr[0] = 0x80004003ULL; return; }
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
    uint32_t actual = cidl == 0 ? 0u : 0xFFFFFFFFu;
    for (uint32_t i = 0; i < cidl; ++i) {
        if (!pidls || !pidls[i]) { actual = 0; break; }
        std::u16string target;
        if (!decode_pidl(pidls[i], base, &target, nullptr)) { actual = 0; break; }
        std::string host;
        struct stat st{};
        const bool ok = is_dir_host(target, &host, &st);
        (void)ok; // false for ordinary files; st still describes them
        uint32_t bits = kSfgaoFileSystem;
        if (stat(host.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                bits |= kSfgaoFolder;
                // HASSUBFOLDER is advisory; reporting it for directories lets
                // SAI request expansion without an extra synchronous probe.
                bits |= kSfgaoHasSubfolder;
            }
        } else {
            bits = 0;
        }
        actual &= bits;
    }
    *mask &= actual;
    c->gpr[0] = 0ULL;
}

void isf_GetDisplayNameOf(CPUContext* c) {
    note_api(3, "IShellFolder::GetDisplayNameOf");
    using namespace shell_hle;
    auto* sr = ptr_of<uint8_t>(a4(c));
    if (!sr) { c->gpr[0] = 0x80070057ULL; return; }
    std::memset(sr, 0, 272u);
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
    std::u16string full, leaf;
    if (!decode_pidl(a2(c), base, &full, &leaf)) { c->gpr[0] = 0x80070057ULL; return; }
    const uint32_t flags = static_cast<uint32_t>(a3(c));
    std::u16string value = ((flags & 0x8000u) != 0u && (flags & 1u) == 0u) || leaf.empty() ? full : leaf;
    auto* dup = static_cast<char16_t*>(recomp::mem::hle_calloc(value.size() + 1u, sizeof(char16_t)));
    if (!dup) { c->gpr[0] = 0x8007000EULL; return; }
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
    if (format != 1u || !out || cb < sizeof(Win32FindDataW)) { c->gpr[0] = 0x80070057ULL; return; }
    std::u16string base;
    if (!folder_path(a1(c), &base)) { c->gpr[0] = 0x80070057ULL; return; }
    std::u16string target, leaf;
    if (!decode_pidl(a2(c), base, &target, &leaf)) { c->gpr[0] = 0x80070057ULL; return; }
    const std::string host = resolve_win_path_to_host(recomp::io::utf16_to_utf8(target.c_str()), true);
    struct stat st{};
    if (stat(host.c_str(), &st) != 0) { c->gpr[0] = 0x80070002ULL; return; }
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
    if (!a1(c)) { c->gpr[0] = 0x80070057ULL; return; }
    const uint64_t obj = get_or_create_desktop_shell_folder();
    *ptr_of<uint64_t>(a1(c)) = obj;
    c->gpr[0] = obj ? 0ULL : 0x8007000EULL;
}

void shlw_StrRetToBufW(CPUContext* c) {
    note_api(3, "shlwapi!StrRetToBufW");
    const auto* sr = ptr_of<const uint8_t>(a1(c));
    auto* dst = ptr_of<char16_t>(a3(c));
    const uint32_t cap = static_cast<uint32_t>(a4(c));
    if (!sr || !dst || cap == 0) { c->gpr[0] = 0x80070057ULL; return; }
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
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_packet(
        a1(c), static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c))) ? 1ULL : 0ULL;
}
void wt_WTPacketsGet(CPUContext* c) {
    note_api(3, "wintab32!WTPacketsGet");
    c->gpr[0] = recomp::wintab::WinTabManager::instance().wt_packets_get(
        a1(c), static_cast<uint32_t>(a2(c)), ptr_of<void>(a3(c)));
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

bool sai2_host_menu_render(uint8_t* rgba, int32_t fb_width, int32_t fb_height,
                           int32_t fb_stride_bytes, int32_t guest_scale) {
    return host_menu_render_impl(rgba, fb_width, fb_height, fb_stride_bytes, guest_scale);
}

bool sai2_host_menu_pointer(int32_t gx, int32_t gy, int32_t action_kind, int32_t buttons) {
    return host_menu_pointer_impl(gx, gy, action_kind, buttons);
}

void register_sai2_win32_iat_hle() {
    register_core_hle_modules_and_exports();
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
        reg("user32.dll", "ClientToScreen", &u32_ClientToScreen);
        reg("user32.dll", "ScreenToClient", &u32_ScreenToClient);
        reg("user32.dll", "MapWindowPoints", &u32_MapWindowPoints);
        reg("user32.dll", "GetWindowPlacement", &u32_GetWindowPlacement);
        reg("user32.dll", "SetWindowPlacement", &u32_SetWindowPlacement);
        reg("user32.dll", "IsWindowVisible", &u32_IsWindowVisible);
        reg("user32.dll", "IsIconic", &u32_ret_zero);
        reg("user32.dll", "IsZoomed", &u32_ret_zero);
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
        reg("user32.dll", "CreateCaret", &u32_ret_one);
        reg("user32.dll", "DestroyCaret", &u32_ret_one);
        reg("user32.dll", "ShowCaret", &u32_ret_one);
        reg("user32.dll", "HideCaret", &u32_ret_one);
        reg("user32.dll", "SetCaretPos", &u32_SetCaretPos);

        reg("user32.dll", "GetKeyState", &u32_GetKeyState);
        reg("user32.dll", "GetAsyncKeyState", &u32_GetKeyState);
        reg("user32.dll", "GetCursorPos", &u32_GetCursorPos);
        reg("user32.dll", "SetCursor", &u32_LoadCursorOrIcon);
        reg("user32.dll", "ClipCursor", &u32_ret_one);
    reg("user32.dll", "WindowFromPoint", &u32_WindowFromPoint);
    reg("user32.dll", "ChildWindowFromPointEx", &u32_ChildWindowFromPointEx);
        reg("user32.dll", "LoadCursorW", &u32_LoadCursorOrIcon);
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
        reg("gdi32.dll", "CombineRgn", &gdi_RegionOp);
        reg("gdi32.dll", "SelectClipRgn", &gdi_RegionOp);
        reg("gdi32.dll", "ExtSelectClipRgn", &gdi_RegionOp);
        reg("gdi32.dll", "OffsetClipRgn", &gdi_RegionOp);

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
        reg("shell32.dll", "SHFileOperationW", &sh32_ret_zero);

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
        reg("imm32.dll", "ImmReleaseContext", &imm_ret_one);
        reg("imm32.dll", "ImmAssociateContext", &imm_ImmGetContext);
        reg("imm32.dll", "ImmAssociateContextEx", &imm_ret_one);
        reg("imm32.dll", "ImmGetCompositionStringW", &imm_ImmGetCompositionStringW);
        reg("imm32.dll", "ImmSetCompositionWindow", &imm_ret_one);
        reg("imm32.dll", "ImmSetCompositionFontW", &imm_ret_one);
        reg("imm32.dll", "ImmNotifyIME", &imm_ret_one);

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
    g_host_main_hwnd.store(0, std::memory_order_release);
    g_sysid_fill_value.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(t.mu);
    t.last_api.clear();
    t.last_window_title.clear();
    t.last_msgbox.clear();
    t.recent.clear();
}

void set_sai2_win32_trace_logging(bool enabled) noexcept {
    tel().trace_log.store(enabled, std::memory_order_relaxed);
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
