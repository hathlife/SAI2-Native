#include "crash_reporter.hpp"
#include "guest_unwind.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__linux__) || defined(__ANDROID__)
#include <unistd.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;
extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                                     uint64_t a3 = 0);

namespace recomp::eh {

GuestUnwindTransfer::~GuestUnwindTransfer() noexcept = default;

thread_local FaultProbeFrame* t_active_fault_probe = nullptr;
thread_local Context64* t_active_dispatch_fault_ctx = nullptr;

struct ActiveFaultCtxGuard {
    Context64* prev;
    explicit ActiveFaultCtxGuard(Context64* cur) noexcept : prev(t_active_dispatch_fault_ctx) {
        t_active_dispatch_fault_ctx = cur;
    }
    ~ActiveFaultCtxGuard() noexcept { t_active_dispatch_fault_ctx = prev; }
};

namespace {

std::atomic<bool> g_fault_handlers_installed{false};
alignas(16) uint8_t g_alt_sig_stack[65536];

#if defined(__linux__) || defined(__ANDROID__)
void hardware_fault_signal_handler(int sig, siginfo_t* info, void* uctx) noexcept {
    FaultProbeFrame* probe = t_active_fault_probe;
    if (probe != nullptr && (sig == SIGSEGV || sig == SIGBUS)) {
        probe->fault_sig = sig;
        probe->fault_addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0ULL;
        // Return synchronously out of signal context before constructing SEH / throwing C++ unwind.
        siglongjmp(probe->jmp_buf, 1);
    }
    // Unprotected fault: emit async-signal-safe Dual-Stack Crash Report on sigaltstack (WP4.5),
    // then restore default signal action and re-raise for Android Tombstone capture.
    recomp::diag::dump_dual_stack_crash_report(sig, info, uctx);
    struct sigaction sa{};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    raise(sig);
}
#endif

static inline uint64_t guest_stack_scratch_alloc(CPUContext* ctx, size_t bytes) noexcept {
    const uint64_t p = (ctx->gpr[4] - bytes) & ~15ULL;
    ctx->gpr[4] = p;
    return p;
}

static uint64_t unwind_one_frame(uint32_t handler_type, Context64* inout_ctx, DispatcherContext64* out_disp) noexcept {
    uint64_t img_base = 0;
    RuntimeFunction* rf = rtl_lookup_function_entry(inout_ctx->Rip, &img_base, nullptr);
    out_disp->ControlPc = inout_ctx->Rip;
    out_disp->ImageBase = img_base;
    out_disp->FunctionEntry = reinterpret_cast<uintptr_t>(rf);
    out_disp->ScopeIndex = 0;
    if (!rf) {
        out_disp->EstablisherFrame = inout_ctx->Gpr[4];
        out_disp->LanguageHandler = 0;
        out_disp->HandlerData = 0;
        inout_ctx->Rip = recomp::mem_r<uint64_t>(inout_ctx->Gpr[4]);
        inout_ctx->Gpr[4] += 8;
        return 0;
    }
    uint64_t h_data = 0, estab = 0;
    const uint64_t h_va =
        rtl_virtual_unwind(handler_type, img_base, inout_ctx->Rip, rf, inout_ctx, &h_data, &estab, nullptr);
    out_disp->EstablisherFrame = estab;
    out_disp->LanguageHandler = h_va;
    out_disp->HandlerData = h_data;
    return h_va;
}

static int32_t cxx_ip_to_state(const CxxFuncInfoV3* fi, uint64_t img_base, uint32_t rel_pc) noexcept {
    if (!fi || fi->nIPMapEntries == 0 || fi->pIPtoStateMap == 0) return -1;
    const auto* entries =
        reinterpret_cast<const CxxIpToStateMapEntry*>(static_cast<uintptr_t>(img_base + fi->pIPtoStateMap));
    int32_t state = -1;
    for (uint32_t i = 0; i < fi->nIPMapEntries; ++i) {
        if (rel_pc < entries[i].ip) break;
        state = entries[i].state;
    }
    return state;
}

static void cxx_run_unwind_map(const CxxFuncInfoV3* fi, uint64_t img_base, uint64_t establisher_frame,
                               int32_t cur_state, int32_t target_state) {
    if (!fi || fi->pUnwindMap == 0 || fi->maxState <= 0) return;
    const auto* map = reinterpret_cast<const CxxUnwindMapEntry*>(static_cast<uintptr_t>(img_base + fi->pUnwindMap));
    int32_t s = cur_state;
    while (s > target_state && s >= 0 && s < fi->maxState) {
        const CxxUnwindMapEntry entry = map[s];
        s = entry.toState;
        if (entry.action != 0) {
            // MSVC x64 cleanup funclet ABI: RCX = 0 (unused/reserved), RDX = EstablisherFrame
            call_guest_from_host(img_base + entry.action, 0ULL, establisher_frame);
        }
    }
}

static const CxxCatchableType* cxx_match_handler(const CxxHandlerType& handler, uint64_t handler_img_base,
                                                 const CxxThrowInfo* throw_info, uint64_t throw_img_base) noexcept {
    // catch(...) matches any C++ exception
    if (handler.pType == 0) {
        if (!throw_info || throw_info->pCatchableTypeArray == 0) return nullptr;
        const auto* cta = reinterpret_cast<const CxxCatchableTypeArray*>(
            static_cast<uintptr_t>(throw_img_base + throw_info->pCatchableTypeArray));
        if (cta->nCatchableTypes <= 0) return nullptr;
        return reinterpret_cast<const CxxCatchableType*>(
            static_cast<uintptr_t>(throw_img_base + cta->arrayOfCatchableTypes[0]));
    }
    if (!throw_info || throw_info->pCatchableTypeArray == 0) return nullptr;
    // Check const/volatile qualification compatibility (MSVC ThrowInfo::attributes vs HandlerType::adjectives)
    if ((throw_info->attributes & 1u) && !(handler.adjectives & 1u)) return nullptr;
    if ((throw_info->attributes & 2u) && !(handler.adjectives & 2u)) return nullptr;

    const auto* h_td = reinterpret_cast<const CxxTypeDescriptor*>(
        static_cast<uintptr_t>(handler_img_base + handler.pType));
    const auto* cta = reinterpret_cast<const CxxCatchableTypeArray*>(
        static_cast<uintptr_t>(throw_img_base + throw_info->pCatchableTypeArray));
    for (int32_t i = 0; i < cta->nCatchableTypes; ++i) {
        const auto* ct = reinterpret_cast<const CxxCatchableType*>(
            static_cast<uintptr_t>(throw_img_base + cta->arrayOfCatchableTypes[i]));
        if (ct->pType == 0) continue;
        const auto* c_td = reinterpret_cast<const CxxTypeDescriptor*>(
            static_cast<uintptr_t>(throw_img_base + ct->pType));
        if (std::strcmp(h_td->name, c_td->name) == 0) {
            return ct;
        }
    }
    return nullptr;
}

static uint64_t cxx_apply_pmd(uint64_t obj_va, const CxxPmd& pmd) noexcept {
    uint64_t ptr = obj_va;
    if (pmd.pdisp >= 0) {
        const uint64_t vbptr = recomp::mem_r<uint64_t>(ptr + static_cast<uint64_t>(pmd.pdisp));
        const int32_t voff = recomp::mem_r<int32_t>(vbptr + static_cast<uint64_t>(pmd.vdisp));
        ptr += static_cast<uint64_t>(pmd.pdisp) + static_cast<uint64_t>(voff);
    }
    return ptr + static_cast<uint64_t>(pmd.mdisp);
}

} // namespace

bool install_hardware_fault_handlers() noexcept {
    bool expected = false;
    if (!g_fault_handlers_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return true;
    }
#if defined(__linux__) || defined(__ANDROID__)
    stack_t ss{};
    ss.ss_sp = g_alt_sig_stack;
    ss.ss_size = sizeof(g_alt_sig_stack);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, nullptr) != 0) {
        g_fault_handlers_installed.store(false, std::memory_order_release);
        return false;
    }
    struct sigaction sa{};
    sa.sa_sigaction = hardware_fault_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, nullptr) != 0 || sigaction(SIGBUS, &sa, nullptr) != 0 ||
        sigaction(SIGILL, &sa, nullptr) != 0 || sigaction(SIGABRT, &sa, nullptr) != 0) {
        g_fault_handlers_installed.store(false, std::memory_order_release);
        return false;
    }
#endif
    return true;
}

void hle_RaiseException(uint32_t exc_code, uint32_t exc_flags, uint32_t num_params, const uint64_t* params) {
    CPUContext* live_cpu = t_current_ctx;
    if (!live_cpu) {
        std::fprintf(stderr, "[FATAL] hle_RaiseException(0x%08x) with null t_current_ctx\n", exc_code);
        std::abort();
    }
    const uint64_t saved_rsp = live_cpu->gpr[4];
    const uint64_t exc_va = guest_stack_scratch_alloc(live_cpu, sizeof(ExceptionRecord64));
    const uint64_t ctx_va = guest_stack_scratch_alloc(live_cpu, sizeof(Context64));
    auto* exc_rec = reinterpret_cast<ExceptionRecord64*>(static_cast<uintptr_t>(exc_va));
    auto* fault_ctx = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx_va));

    std::memset(exc_rec, 0, sizeof(*exc_rec));
    exc_rec->ExceptionCode = exc_code;
    exc_rec->ExceptionFlags = exc_flags & kExcNoncontinuable;
    exc_rec->ExceptionAddress = live_cpu->rip;
    const uint32_t n = (num_params > 15u) ? 15u : num_params;
    exc_rec->NumberParameters = n;
    if (params && n > 0) {
        std::memcpy(exc_rec->ExceptionInformation, params, n * sizeof(uint64_t));
    }

    cpu_to_context64(live_cpu, fault_ctx);
    fault_ctx->Gpr[4] = saved_rsp;

    if (!rtl_dispatch_exception(exc_rec, fault_ctx)) {
        std::fprintf(stderr, "[FATAL] Unhandled Guest exception 0x%08x at RIP=0x%llx\n",
                     exc_code, static_cast<unsigned long long>(exc_rec->ExceptionAddress));
        std::abort();
    }
}

void raise_access_violation_from_probe(uint64_t guest_rip, uint64_t fault_addr, bool is_write) {
    if (t_current_ctx) {
        t_current_ctx->rip = guest_rip;
    }
    const uint64_t params[2] = {is_write ? 1ULL : 0ULL, fault_addr};
    hle_RaiseException(kStatusAccessViolation, 0u, 2u, params);
}

void raise_divide_by_zero(CPUContext* ctx, uint64_t guest_rip) {
    if (ctx) {
        ctx->rip = guest_rip;
    }
    hle_RaiseException(kStatusIntegerDivideByZero, 0u, 0u, nullptr);
}

void hle_CxxThrowException(uint64_t p_exception_object, uint64_t p_throw_info, uint64_t throw_image_base) {
    const uint64_t params[4] = {
        kMsvcCxxMagic,
        p_exception_object,
        p_throw_info,
        throw_image_base,
    };
    hle_RaiseException(kStatusMsvcCxxException, kExcNoncontinuable, 4u, params);
}

// Shared Phase-2 stack walk: runs all intermediate cleanup handlers and target frame's
// in-scope cleanups, capturing target_frame_ctx and target_entry_rsp without throwing yet.
static bool unwind_to_target_frame(uint64_t target_frame, uint64_t target_ip, ExceptionRecord64* exc_rec,
                                   Context64* orig_ctx, void* history_table, Context64* out_frame_ctx,
                                   uint64_t* out_target_entry_rsp) {
    CPUContext* live_cpu = t_current_ctx;
    const uint64_t saved_live_rsp = live_cpu->gpr[4];
    uint64_t exc_va = reinterpret_cast<uintptr_t>(exc_rec);
    if (!exc_rec) {
        exc_va = guest_stack_scratch_alloc(live_cpu, sizeof(ExceptionRecord64));
        ExceptionRecord64 synth{};
        synth.ExceptionCode = kStatusUnwind;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(exc_va)), &synth, sizeof(synth));
        exc_rec = reinterpret_cast<ExceptionRecord64*>(static_cast<uintptr_t>(exc_va));
    }
    const uint64_t disp_va = guest_stack_scratch_alloc(live_cpu, sizeof(DispatcherContext64));
    const uint64_t ctx_va = guest_stack_scratch_alloc(live_cpu, sizeof(Context64));
    auto* disp_ptr = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(disp_va));
    auto* work_ctx = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx_va));

    if (t_active_dispatch_fault_ctx != nullptr) {
        *work_ctx = *t_active_dispatch_fault_ctx;
    } else if (orig_ctx && orig_ctx->Rip != 0 && orig_ctx->Gpr[4] != 0) {
        *work_ctx = *orig_ctx;
    } else {
        cpu_to_context64(live_cpu, work_ctx);
        work_ctx->Gpr[4] = saved_live_rsp;
    }

    exc_rec->ExceptionFlags |= kExcUnwinding;
    if (target_frame == 0) exc_rec->ExceptionFlags |= kExcExitUnwind;

    const uint64_t stack_base = recomp::mem_r<uint64_t>(live_cpu->gs_base + 0x08);
    const uint64_t stack_limit = recomp::mem_r<uint64_t>(live_cpu->gs_base + 0x10);
    while (work_ctx->Gpr[4] >= stack_limit && work_ctx->Gpr[4] < stack_base) {
        Context64 frame_ctx = *work_ctx;
        std::memset(disp_ptr, 0, sizeof(*disp_ptr));
        disp_ptr->TargetIp = target_ip;
        disp_ptr->ContextRecord = ctx_va;
        disp_ptr->HistoryTable = reinterpret_cast<uintptr_t>(history_table);
        const uint64_t handler_va = unwind_one_frame(kUnwFlagUHandler, work_ctx, disp_ptr);
        const bool is_target = (target_frame != 0 && disp_ptr->EstablisherFrame == target_frame);
        if (is_target) exc_rec->ExceptionFlags |= kExcTargetUnwind;
        if (handler_va != 0) {
            const uint32_t disp_res = static_cast<uint32_t>(
                call_guest_from_host(handler_va, exc_va, disp_ptr->EstablisherFrame, ctx_va, disp_va));
            if (disp_res == kDispCollidedUnwind) {
                auto* nested = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(disp_ptr->ContextRecord));
                if (nested) {
                    *work_ctx = *reinterpret_cast<Context64*>(static_cast<uintptr_t>(nested->ContextRecord));
                }
                continue;
            }
        }
        if (is_target) {
            *out_target_entry_rsp = work_ctx->Gpr[4] - 8ULL;
            *out_frame_ctx = frame_ctx;
            return true;
        }
        if (work_ctx->Rip == 0 || work_ctx->Rip == 0xBEE0ULL || work_ctx->Rip == 0xBEE8ULL) {
            break;
        }
    }
    return false;
}

// ============================================================================
// Phase 2: RtlUnwindEx (cleanups + restore TargetFrame's own frame_ctx + throw)
// ============================================================================
void hle_RtlUnwindEx(uint64_t target_frame, uint64_t target_ip, ExceptionRecord64* exc_rec, uint64_t return_value,
                     Context64* orig_ctx, void* history_table) {
    CPUContext* live_cpu = t_current_ctx;
    Context64 frame_ctx{};
    uint64_t target_entry_rsp = 0;
    if (!unwind_to_target_frame(target_frame, target_ip, exc_rec, orig_ctx, history_table, &frame_ctx,
                                &target_entry_rsp)) {
        std::fprintf(stderr, "[FATAL] RtlUnwindEx failed to reach TargetFrame=0x%llx\n",
                     static_cast<unsigned long long>(target_frame));
        std::abort();
    }
    frame_ctx.Gpr[0] = return_value;
    frame_ctx.Rip = target_ip;
    if (orig_ctx) *orig_ctx = frame_ctx;
    context64_to_cpu(&frame_ctx, live_cpu);
    const ModulePdata* mod = find_module_by_pc(target_ip);
    const uint32_t target_rva = mod ? static_cast<uint32_t>(target_ip - mod->base) : 0u;
    throw GuestUnwindTransfer{target_entry_rsp, target_rva};
}

// ============================================================================
// Phase 1: RtlDispatchException
// ============================================================================
bool rtl_dispatch_exception(ExceptionRecord64* exc_rec, Context64* fault_ctx) {
    ActiveFaultCtxGuard fault_guard(fault_ctx);
    CPUContext* live_cpu = t_current_ctx;
    const uint64_t disp_va = guest_stack_scratch_alloc(live_cpu, sizeof(DispatcherContext64));
    const uint64_t ctx_va = guest_stack_scratch_alloc(live_cpu, sizeof(Context64));
    auto* disp_ptr = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(disp_va));
    auto* walk_ctx = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx_va));
    *walk_ctx = *fault_ctx;

    const uint64_t stack_base = recomp::mem_r<uint64_t>(live_cpu->gs_base + 0x08);
    const uint64_t stack_limit = recomp::mem_r<uint64_t>(live_cpu->gs_base + 0x10);
    const uint64_t exc_va = reinterpret_cast<uintptr_t>(exc_rec);
    while (walk_ctx->Gpr[4] >= stack_limit && walk_ctx->Gpr[4] < stack_base) {
        std::memset(disp_ptr, 0, sizeof(*disp_ptr));
        disp_ptr->ContextRecord = ctx_va;
        const uint64_t handler_va = unwind_one_frame(kUnwFlagEHandler, walk_ctx, disp_ptr);
        if (handler_va != 0) {
            const uint32_t res = static_cast<uint32_t>(call_guest_from_host(
                handler_va, exc_va, disp_ptr->EstablisherFrame, reinterpret_cast<uintptr_t>(fault_ctx), disp_va));
            if (res == kDispContinueExecution) {
                if (exc_rec->ExceptionFlags & kExcNoncontinuable) return false;
                context64_to_cpu(fault_ctx, live_cpu);
                return true;
            }
        }
        if (walk_ctx->Rip == 0 || walk_ctx->Rip == 0xBEE0ULL || walk_ctx->Rip == 0xBEE8ULL) {
            break;
        }
    }
    return false;
}

// ============================================================================
// Win64 SEH Personality: __C_specific_handler
// ============================================================================
struct ExceptionPointers64 {
    uint64_t ExceptionRecord;
    uint64_t ContextRecord;
};

uint32_t hle_C_specific_handler(ExceptionRecord64* exc_rec, uint64_t establisher_frame, Context64* ctx_rec,
                                DispatcherContext64* disp_ctx) {
    const uint64_t img_base = disp_ctx->ImageBase;
    const uint32_t rel_pc = static_cast<uint32_t>(disp_ctx->ControlPc - img_base);
    auto* scope_tbl = reinterpret_cast<const ScopeTable*>(static_cast<uintptr_t>(disp_ctx->HandlerData));
    if (!scope_tbl) return kDispContinueSearch;

    if ((exc_rec->ExceptionFlags & kExcUnwindMask) == 0) {
        CPUContext* live_cpu = t_current_ctx;
        const uint64_t ep_va = guest_stack_scratch_alloc(live_cpu, sizeof(ExceptionPointers64));
        ExceptionPointers64 ep{reinterpret_cast<uintptr_t>(exc_rec), reinterpret_cast<uintptr_t>(ctx_rec)};
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(ep_va)), &ep, sizeof(ep));
        for (uint32_t i = disp_ctx->ScopeIndex; i < scope_tbl->Count; ++i) {
            const ScopeRecord& rec = scope_tbl->ScopeRecords[i];
            if (rel_pc < rec.BeginAddress || rel_pc >= rec.EndAddress) continue;
            if (rec.JumpTarget == 0) continue;
            int32_t filter_res = 0;
            if (rec.HandlerAddress == 1u) {
                filter_res = 1;
            } else {
                filter_res = static_cast<int32_t>(
                    call_guest_from_host(img_base + rec.HandlerAddress, ep_va, establisher_frame));
            }
            if (filter_res < 0) return kDispContinueExecution;
            if (filter_res > 0) {
                hle_RtlUnwindEx(establisher_frame, img_base + rec.JumpTarget, exc_rec, exc_rec->ExceptionCode, ctx_rec,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(disp_ctx->HistoryTable)));
            }
        }
        return kDispContinueSearch;
    }

    const uint32_t target_rva = static_cast<uint32_t>(disp_ctx->TargetIp - img_base);
    const bool is_target = (exc_rec->ExceptionFlags & kExcTargetUnwind) != 0;
    for (uint32_t i = disp_ctx->ScopeIndex; i < scope_tbl->Count; ++i) {
        const ScopeRecord& rec = scope_tbl->ScopeRecords[i];
        if (rel_pc < rec.BeginAddress || rel_pc >= rec.EndAddress) continue;
        if (is_target && target_rva >= rec.BeginAddress && target_rva < rec.EndAddress) break;
        if (rec.JumpTarget == 0) {
            disp_ctx->ScopeIndex = i + 1;
            call_guest_from_host(img_base + rec.HandlerAddress, 1ULL, establisher_frame);
        }
    }
    return kDispContinueSearch;
}

// ============================================================================
// Win64 MSVC C++ EH Personality: __CxxFrameHandler3 (clean-room /MD handler)
// ============================================================================
uint32_t hle_CxxFrameHandler3(ExceptionRecord64* exc_rec, uint64_t establisher_frame, Context64* ctx_rec,
                              DispatcherContext64* disp_ctx) {
    if (!exc_rec || !disp_ctx || disp_ctx->HandlerData == 0) return kDispContinueSearch;
    const uint64_t img_base = disp_ctx->ImageBase;
    uint32_t fi_rva = 0;
    std::memcpy(&fi_rva, reinterpret_cast<const void*>(static_cast<uintptr_t>(disp_ctx->HandlerData)), 4);
    if (fi_rva == 0) return kDispContinueSearch;

    const auto* fi = reinterpret_cast<const CxxFuncInfoV3*>(static_cast<uintptr_t>(img_base + fi_rva));
    const uint32_t rel_pc = static_cast<uint32_t>(disp_ctx->ControlPc - img_base);
    const int32_t cur_state = cxx_ip_to_state(fi, img_base, rel_pc);

    // Phase 2: unwind local RAII objects registered in pUnwindMap
    if ((exc_rec->ExceptionFlags & kExcUnwindMask) != 0) {
        int32_t target_state = -1;
        if ((exc_rec->ExceptionFlags & kExcTargetUnwind) != 0) {
            if (disp_ctx->TargetIp != 0) {
                const uint32_t target_rva = static_cast<uint32_t>(disp_ctx->TargetIp - img_base);
                target_state = cxx_ip_to_state(fi, img_base, target_rva);
            } else {
                // TargetIp == 0 during pre-catch unwind: unwind down to tryLow - 1 via ExceptionInformation[4]
                // if present, otherwise full local unwind for the try block.
                target_state = static_cast<int32_t>(exc_rec->ExceptionInformation[14]);
            }
        }
        cxx_run_unwind_map(fi, img_base, establisher_frame, cur_state, target_state);
        return kDispContinueSearch;
    }

    // Phase 1: match MSVC C++ exception (0xE06D7363) against TryBlockMap
    if (exc_rec->ExceptionCode != kStatusMsvcCxxException || exc_rec->NumberParameters < 4 ||
        exc_rec->ExceptionInformation[0] != kMsvcCxxMagic) {
        return kDispContinueSearch;
    }
    if (fi->nTryBlocks == 0 || fi->pTryBlockMap == 0) return kDispContinueSearch;

    const uint64_t obj_va = exc_rec->ExceptionInformation[1];
    const auto* throw_info =
        reinterpret_cast<const CxxThrowInfo*>(static_cast<uintptr_t>(exc_rec->ExceptionInformation[2]));
    const uint64_t throw_img_base = exc_rec->ExceptionInformation[3];
    const auto* try_blocks =
        reinterpret_cast<const CxxTryBlockMapEntry*>(static_cast<uintptr_t>(img_base + fi->pTryBlockMap));

    for (uint32_t tb = 0; tb < fi->nTryBlocks; ++tb) {
        const CxxTryBlockMapEntry& entry = try_blocks[tb];
        if (cur_state < entry.tryLow || cur_state > entry.tryHigh) continue;
        if (entry.nCatches <= 0 || entry.pHandlerArray == 0) continue;

        const auto* handlers =
            reinterpret_cast<const CxxHandlerType*>(static_cast<uintptr_t>(img_base + entry.pHandlerArray));
        for (int32_t h = 0; h < entry.nCatches; ++h) {
            const CxxHandlerType& ht = handlers[h];
            const CxxCatchableType* matched = cxx_match_handler(ht, img_base, throw_info, throw_img_base);
            if (!matched && ht.pType != 0) continue;

            // 1. Unwind all intermediate frames and local try-block RAII objects down to (tryLow - 1)
            //    BEFORE executing the catch funclet (strict C++ destruction-before-catch ordering).
            exc_rec->ExceptionInformation[14] = static_cast<uint64_t>(static_cast<int64_t>(entry.tryLow - 1));
            Context64 target_frame_ctx{};
            uint64_t target_entry_rsp = 0;
            if (!unwind_to_target_frame(establisher_frame, 0ULL, exc_rec, ctx_rec,
                                        reinterpret_cast<void*>(static_cast<uintptr_t>(disp_ctx->HistoryTable)),
                                        &target_frame_ctx, &target_entry_rsp)) {
                std::fprintf(stderr, "[FATAL] __CxxFrameHandler3 failed to unwind to EstablisherFrame=0x%llx\n",
                             static_cast<unsigned long long>(establisher_frame));
                std::abort();
            }

            // 2. Bind caught object (with polymorphic PMD upcast) into EstablisherFrame + dispCatchObj
            if (ht.dispCatchObj != 0 && obj_va != 0) {
                const uint64_t catch_slot =
                    establisher_frame + static_cast<uint64_t>(static_cast<int64_t>(ht.dispCatchObj));
                const uint64_t adj_obj = matched ? cxx_apply_pmd(obj_va, matched->thisDisplacement) : obj_va;
                if (ht.adjectives & 8u) { // Catch by reference: store adjusted pointer
                    recomp::mem_w<uint64_t>(catch_slot, adj_obj);
                } else if (matched && matched->sizeOrOffset > 0) {
                    if (matched->copyFunction != 0) {
                        call_guest_from_host(throw_img_base + matched->copyFunction, catch_slot, adj_obj);
                    } else {
                        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(catch_slot)),
                                    reinterpret_cast<const void*>(static_cast<uintptr_t>(adj_obj)),
                                    static_cast<size_t>(matched->sizeOrOffset));
                    }
                }
            }

            // 3. Execute Guest catch funclet -> returns continuation VA in RAX
            const uint64_t cont_va =
                call_guest_from_host(img_base + ht.addressOfHandler, 0ULL, establisher_frame);

            // 4. Destroy the thrown object if throw_info provides a destructor
            if (throw_info && throw_info->pmfnUnwind != 0 && obj_va != 0) {
                call_guest_from_host(throw_img_base + throw_info->pmfnUnwind, obj_va);
            }

            // 5. Restore TargetFrame's exact non-volatile registers & RSP and transfer host stack to cont_va!
            CPUContext* live_cpu = t_current_ctx;
            target_frame_ctx.Rip = cont_va;
            if (ctx_rec) *ctx_rec = target_frame_ctx;
            context64_to_cpu(&target_frame_ctx, live_cpu);
            const ModulePdata* mod = find_module_by_pc(cont_va);
            const uint32_t cont_rva = mod ? static_cast<uint32_t>(cont_va - mod->base) : 0u;
            throw GuestUnwindTransfer{target_entry_rsp, cont_rva};
        }
    }
    return kDispContinueSearch;
}

} // namespace recomp::eh
