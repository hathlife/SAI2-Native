// WP4.5: Async-signal-safe Dual-Stack Crash Reporter (Appendix J.3.2).
// Captures:
//   1. Signal metadata & ARM64 PC/SP/LR from ucontext_t (on 64 KiB sigaltstack).
//   2. Host ARM64 backtrace (#00 pc <offset> <so_path> (<sym>+0x<off>)) via dladdr + _Unwind_Backtrace.
//   3. Guest x64 register snapshot (RAX..R15, RIP, RFLAGS) + up to 32 Guest x64 stack frames
//      unwound via PE32+ .pdata/.xdata without acquiring any mutex.

#include "crash_reporter.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstring>

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#include <fcntl.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;

namespace recomp::diag {

namespace {

inline constexpr size_t kMaxCrashModules = 64;
inline constexpr size_t kMaxHostFrames = 32;
inline constexpr size_t kMaxGuestFrames = 32;

struct CrashModuleEntry {
    std::atomic<uint32_t> active{0};
    uintptr_t base = 0;
    uint32_t size_of_image = 0;
    uint32_t pdata_rva = 0;
    uint32_t pdata_size = 0;
    char name[64]{};
};

CrashModuleEntry g_crash_mods[kMaxCrashModules];
char g_crash_log_path[512]{};

// Lock-free lookup safe inside signal handlers
const CrashModuleEntry* find_crash_mod_signal_safe(uint64_t pc) noexcept {
    for (size_t i = 0; i < kMaxCrashModules; ++i) {
        if (g_crash_mods[i].active.load(std::memory_order_acquire) != 1u) continue;
        const uintptr_t b = g_crash_mods[i].base;
        const uint32_t sz = g_crash_mods[i].size_of_image;
        if (pc >= b && pc < b + sz) return &g_crash_mods[i];
    }
    return nullptr;
}

const recomp::eh::RuntimeFunction* lookup_pdata_signal_safe(const CrashModuleEntry* mod, uint64_t control_pc) noexcept {
    if (!mod || mod->pdata_rva == 0 || mod->pdata_size < sizeof(recomp::eh::RuntimeFunction)) return nullptr;
    const uint32_t rva = static_cast<uint32_t>(control_pc - mod->base);
    const auto* table = reinterpret_cast<const recomp::eh::RuntimeFunction*>(mod->base + mod->pdata_rva);
    const size_t count = mod->pdata_size / sizeof(recomp::eh::RuntimeFunction);
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        if (rva < table[mid].BeginAddress) {
            hi = mid;
        } else if (rva >= table[mid].EndAddress) {
            lo = mid + 1;
        } else {
            const recomp::eh::RuntimeFunction* entry = &table[mid];
            int guard = 0;
            while ((entry->UnwindData & 1u) && guard++ < 8) {
                entry = reinterpret_cast<const recomp::eh::RuntimeFunction*>(mod->base + (entry->UnwindData & ~1u));
            }
            return entry;
        }
    }
    return nullptr;
}

// Async-signal-safe string/hex formatter (zero malloc, zero stdio locks)
struct SafeBuf {
    char* data = nullptr;
    size_t cap = 0;
    size_t len = 0;

    void put_char(char c) noexcept {
        if (len + 1 < cap) data[len++] = c;
    }
    void put_str(const char* s) noexcept {
        if (!s) return;
        while (*s && len + 1 < cap) data[len++] = *s++;
    }
    void put_hex(uint64_t v, int min_digits = 1) noexcept {
        static constexpr char kHex[] = "0123456789abcdef";
        char tmp[16];
        int n = 0;
        do {
            tmp[n++] = kHex[v & 0xFu];
            v >>= 4;
        } while (v != 0 && n < 16);
        while (n < min_digits && n < 16) tmp[n++] = '0';
        while (n > 0) put_char(tmp[--n]);
    }
    void put_dec(uint64_t v) noexcept {
        char tmp[24];
        int n = 0;
        do {
            tmp[n++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0 && n < 24);
        while (n > 0) put_char(tmp[--n]);
    }
    void put_dec2(uint32_t v) noexcept {
        if (v < 10u) put_char('0');
        put_dec(v);
    }
};

const char* sig_name(int sig) noexcept {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGILL:  return "SIGILL";
#ifdef SIGBUS
    case SIGBUS:  return "SIGBUS";
#endif
    default:      return "SIGNAL";
    }
}

#if defined(__linux__) || defined(__ANDROID__)
struct HostBacktraceCtx {
    uintptr_t pcs[kMaxHostFrames]{};
    size_t count = 0;
};

_Unwind_Reason_Code host_unwind_cb(struct _Unwind_Context* context, void* arg) noexcept {
    auto* bt = static_cast<HostBacktraceCtx*>(arg);
    if (bt->count >= kMaxHostFrames) return _URC_END_OF_STACK;
    const uintptr_t ip = _Unwind_GetIP(context);
    if (ip == 0) return _URC_END_OF_STACK;
    bt->pcs[bt->count++] = ip;
    return _URC_NO_REASON;
}

void format_host_frame(SafeBuf& out, uint32_t idx, uintptr_t pc, bool adjust_call_site) noexcept {
    // For return addresses on ARM64, subtract 4 bytes to land on the exact BL/BLR instruction.
    const uintptr_t query_pc = (adjust_call_site && pc >= 4u) ? (pc - 4u) : pc;
    Dl_info dli{};
    const bool resolved = (dladdr(reinterpret_cast<const void*>(query_pc), &dli) != 0);
    const uintptr_t fbase = resolved ? reinterpret_cast<uintptr_t>(dli.dli_fbase) : 0u;
    const uintptr_t off = (resolved && query_pc >= fbase) ? (query_pc - fbase) : query_pc;

    out.put_str("  #");
    out.put_dec2(idx);
    out.put_str(" pc ");
    out.put_hex(off, 16);
    out.put_str("  ");
    out.put_str((resolved && dli.dli_fname) ? dli.dli_fname : "<unknown>");
    if (resolved && dli.dli_sname) {
        const uintptr_t saddr = reinterpret_cast<uintptr_t>(dli.dli_saddr);
        out.put_str(" (");
        out.put_str(dli.dli_sname);
        if (query_pc >= saddr) {
            out.put_str("+0x");
            out.put_hex(query_pc - saddr);
        }
        out.put_str(")");
    }
    out.put_char('\n');
}
#endif

void format_guest_stack(SafeBuf& out) noexcept {
    const recomp::CPUContext* live = t_current_ctx;
    if (!live) {
        out.put_str("Guest x64 context: <none>\n");
        return;
    }

    out.put_str("Guest x64 registers:\n");
    static constexpr const char* kRegNames[16] = {
        "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
        "R8 ", "R9 ", "R10", "R11", "R12", "R13", "R14", "R15",
    };
    for (int i = 0; i < 16; i += 4) {
        out.put_str("  ");
        for (int j = 0; j < 4; ++j) {
            out.put_str(kRegNames[i + j]);
            out.put_str("=0x");
            out.put_hex(live->gpr[i + j], 16);
            if (j < 3) out.put_str("  ");
        }
        out.put_char('\n');
    }
    out.put_str("  RIP=0x");
    out.put_hex(live->rip, 16);
    out.put_str("  RFLAGS=0x");
    out.put_hex(live->rflags, 8);
    out.put_char('\n');

    out.put_str("Guest x64 backtrace:\n");
    recomp::eh::Context64 walk{};
    recomp::eh::cpu_to_context64(live, &walk);

    uint64_t stack_base = 0;
    uint64_t stack_limit = 0;
    if (live->gs_base != 0 && (live->gs_base >> recomp::kGuestVaBits) == 0) {
        stack_base = recomp::mem_r<uint64_t>(live->gs_base + 0x08);
        stack_limit = recomp::mem_r<uint64_t>(live->gs_base + 0x10);
    }

    for (uint32_t frame = 0; frame < kMaxGuestFrames; ++frame) {
        const uint64_t pc = walk.Rip;
        const uint64_t rsp = walk.Gpr[4];
        if (pc == 0 || pc == 0xBEE0ULL || pc == 0xBEE8ULL) break;
        if (stack_base != 0 && (rsp < stack_limit || rsp >= stack_base)) break;

        const CrashModuleEntry* mod = find_crash_mod_signal_safe(pc);
        out.put_str("  [GUEST] #");
        out.put_dec2(frame);
        out.put_str(" ");
        if (mod) {
            out.put_str(mod->name);
            out.put_str("!0x");
            out.put_hex(pc - mod->base, 8);
        } else {
            out.put_str("<unknown>!0x");
            out.put_hex(pc, 16);
        }
        out.put_str(" (va=0x");
        out.put_hex(pc, 16);
        out.put_str(" rsp=0x");
        out.put_hex(rsp, 16);
        out.put_str(")\n");

        // Unwind one Guest x64 frame using signal-safe .pdata lookup
        const recomp::eh::RuntimeFunction* rf = lookup_pdata_signal_safe(mod, pc);
        if (!rf || !mod) {
            // Leaf function fallback: caller return address is at [RSP]
            if (rsp == 0 || (rsp >> recomp::kGuestVaBits) != 0) break;
            walk.Rip = recomp::mem_r<uint64_t>(rsp);
            walk.Gpr[4] = rsp + 8ULL;
        } else {
            uint64_t hdata = 0, estab = 0;
            recomp::eh::rtl_virtual_unwind(0u, mod->base, pc, rf, &walk, &hdata, &estab, nullptr);
        }
    }
}

void write_all_fd(int fd, const char* data, size_t len) noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
#else
    (void)fd; (void)data; (void)len;
#endif
}

size_t format_and_emit(int sig, const void* siginfo_ptr, const void* ucontext_ptr,
                       const char* override_path, uint64_t synthetic_fault_addr) noexcept {
    static char report_buf[16384];
    SafeBuf out{report_buf, sizeof(report_buf), 0};

    uint64_t fault_addr = synthetic_fault_addr;
    int si_code = 0;
#if defined(__linux__) || defined(__ANDROID__)
    if (siginfo_ptr) {
        const auto* si = static_cast<const siginfo_t*>(siginfo_ptr);
        fault_addr = reinterpret_cast<uintptr_t>(si->si_addr);
        si_code = si->si_code;
    }
#else
    (void)siginfo_ptr;
#endif

    out.put_str("=== SAI2-NATIVE DUAL-STACK CRASH REPORT ===\n");
    out.put_str("Signal: ");
    out.put_str(sig_name(sig));
    out.put_str(" (");
    out.put_dec(static_cast<uint64_t>(sig));
    out.put_str(") si_code=");
    out.put_dec(static_cast<uint64_t>(si_code < 0 ? 0 : si_code));
    out.put_str(" fault_addr=0x");
    out.put_hex(fault_addr, 16);
    out.put_char('\n');

#if defined(__linux__) || defined(__ANDROID__)
    uintptr_t fault_pc = 0;
#if defined(__aarch64__)
    if (ucontext_ptr) {
        const auto* uc = static_cast<const ucontext_t*>(ucontext_ptr);
        fault_pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
        out.put_str("ARM64 PC=0x");
        out.put_hex(uc->uc_mcontext.pc, 16);
        out.put_str(" SP=0x");
        out.put_hex(uc->uc_mcontext.sp, 16);
        out.put_str(" LR=0x");
        out.put_hex(uc->uc_mcontext.regs[30], 16);
        out.put_char('\n');
    }
#else
    (void)ucontext_ptr;
#endif

    out.put_str("Host ARM64 backtrace:\n");
    uint32_t frame_idx = 0;
    if (fault_pc != 0) {
        format_host_frame(out, frame_idx++, fault_pc, false);
    }
    HostBacktraceCtx bt{};
    _Unwind_Backtrace(&host_unwind_cb, &bt);
    for (size_t i = 0; i < bt.count && frame_idx < kMaxHostFrames; ++i) {
        if (bt.pcs[i] == fault_pc) continue;
        format_host_frame(out, frame_idx++, bt.pcs[i], true);
    }
#else
    (void)ucontext_ptr;
#endif

    format_guest_stack(out);
    out.put_str("=== END DUAL-STACK CRASH REPORT ===\n");

#if defined(__linux__) || defined(__ANDROID__)
    if (override_path == nullptr) {
        write_all_fd(STDERR_FILENO, out.data, out.len);
    }
    const char* path = override_path ? override_path : g_crash_log_path;
    if (!path || !*path) {
        path = getenv("RECOMP_CRASH_LOG_PATH");
    }
    if (path && *path) {
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all_fd(fd, out.data, out.len);
            ::close(fd);
        }
    }
#endif
    return out.len;
}

} // namespace

void set_crash_log_path(const char* path) noexcept {
    if (!path) {
        g_crash_log_path[0] = '\0';
        return;
    }
    const size_t n = std::strlen(path);
    const size_t copy = (n < sizeof(g_crash_log_path) - 1) ? n : (sizeof(g_crash_log_path) - 1);
    std::memcpy(g_crash_log_path, path, copy);
    g_crash_log_path[copy] = '\0';
}

void register_crash_module(uintptr_t base, uint32_t size_of_image, uint32_t pdata_rva,
                           uint32_t pdata_size, const char* module_name) noexcept {
    if (base == 0 || size_of_image == 0) return;
    size_t slot = kMaxCrashModules;
    for (size_t i = 0; i < kMaxCrashModules; ++i) {
        if (g_crash_mods[i].active.load(std::memory_order_acquire) == 1u && g_crash_mods[i].base == base) {
            slot = i;
            break;
        }
        if (slot == kMaxCrashModules && g_crash_mods[i].active.load(std::memory_order_acquire) == 0u) {
            slot = i;
        }
    }
    if (slot >= kMaxCrashModules) return;
    g_crash_mods[slot].active.store(2u, std::memory_order_release); // updating
    g_crash_mods[slot].base = base;
    g_crash_mods[slot].size_of_image = size_of_image;
    g_crash_mods[slot].pdata_rva = pdata_rva;
    g_crash_mods[slot].pdata_size = pdata_size;
    if (module_name) {
        const size_t n = std::strlen(module_name);
        const size_t copy = (n < sizeof(g_crash_mods[slot].name) - 1) ? n : (sizeof(g_crash_mods[slot].name) - 1);
        std::memcpy(g_crash_mods[slot].name, module_name, copy);
        g_crash_mods[slot].name[copy] = '\0';
    } else {
        g_crash_mods[slot].name[0] = '\0';
    }
    g_crash_mods[slot].active.store(1u, std::memory_order_release);
}

void unregister_crash_module(uintptr_t base) noexcept {
    for (size_t i = 0; i < kMaxCrashModules; ++i) {
        if (g_crash_mods[i].active.load(std::memory_order_acquire) == 1u && g_crash_mods[i].base == base) {
            g_crash_mods[i].active.store(0u, std::memory_order_release);
        }
    }
}

size_t dump_dual_stack_crash_report(int sig, const void* siginfo_ptr, const void* ucontext_ptr) noexcept {
    return format_and_emit(sig, siginfo_ptr, ucontext_ptr, nullptr, 0ULL);
}

size_t capture_dual_stack_snapshot_to_file(const char* out_path, uint64_t synthetic_fault_addr) noexcept {
    return format_and_emit(SIGSEGV, nullptr, nullptr, out_path, synthetic_fault_addr);
}

} // namespace recomp::diag
