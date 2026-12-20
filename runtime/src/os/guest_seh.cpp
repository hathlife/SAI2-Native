#include "guest_unwind.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern thread_local recomp::CPUContext* t_current_ctx;
extern uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                                     uint64_t a3 = 0);

namespace recomp::eh {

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

void hle_RtlUnwindEx(uint64_t target_frame, uint64_t target_ip, ExceptionRecord64* exc_rec, uint64_t return_value,
                     Context64* orig_ctx, void* history_table) {
    CPUContext* live_cpu = t_current_ctx;
    const uint64_t saved_live_rsp = live_cpu->gpr[4];
    uint64_t exc_va = reinterpret_cast<uintptr_t>(exc_rec);
    if (!exc_rec) {
        exc_va = guest_stack_scratch_alloc(live_cpu, sizeof(ExceptionRecord64));
        ExceptionRecord64 synth{};
        synth.ExceptionCode = 0xC0000027u; // STATUS_UNWIND
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(exc_va)), &synth, sizeof(synth));
        exc_rec = reinterpret_cast<ExceptionRecord64*>(static_cast<uintptr_t>(exc_va));
    }
    const uint64_t disp_va = guest_stack_scratch_alloc(live_cpu, sizeof(DispatcherContext64));
    const uint64_t ctx_va = guest_stack_scratch_alloc(live_cpu, sizeof(Context64));
    auto* disp_ptr = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(disp_va));
    auto* work_ctx = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx_va));

    cpu_to_context64(live_cpu, work_ctx);
    work_ctx->Gpr[4] = saved_live_rsp;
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
            const uint64_t target_entry_rsp = work_ctx->Gpr[4] - 8ULL;
            frame_ctx.Gpr[0] = return_value;
            frame_ctx.Rip = target_ip;
            if (orig_ctx) *orig_ctx = frame_ctx;
            context64_to_cpu(&frame_ctx, live_cpu);
            const ModulePdata* mod = find_module_by_pc(target_ip);
            const uint32_t target_rva = mod ? static_cast<uint32_t>(target_ip - mod->base) : 0u;
            throw GuestUnwindTransfer{target_entry_rsp, target_rva};
        }
        if (work_ctx->Rip == 0 || work_ctx->Rip == 0xBEE0ULL || work_ctx->Rip == 0xBEE8ULL) {
            break;
        }
    }
    std::fprintf(stderr, "[FATAL] RtlUnwindEx failed to reach TargetFrame=0x%llx\n",
                 static_cast<unsigned long long>(target_frame));
    std::abort();
}

bool rtl_dispatch_exception(ExceptionRecord64* exc_rec, Context64* fault_ctx) {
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

struct ScopeRecord {
    uint32_t BeginAddress;
    uint32_t EndAddress;
    uint32_t HandlerAddress;
    uint32_t JumpTarget;
};

struct ScopeTable {
    uint32_t Count;
    ScopeRecord ScopeRecords[1];
};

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

} // namespace recomp::eh
