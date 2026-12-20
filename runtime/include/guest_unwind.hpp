#pragma once

#include "recomp_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace recomp::eh {

inline constexpr uint8_t kUnwFlagEHandler = 0x01u;
inline constexpr uint8_t kUnwFlagUHandler = 0x02u;
inline constexpr uint8_t kUnwFlagChainInfo = 0x04u;

inline constexpr uint32_t kExcNoncontinuable = 0x01u;
inline constexpr uint32_t kExcUnwinding = 0x02u;
inline constexpr uint32_t kExcExitUnwind = 0x04u;
inline constexpr uint32_t kExcTargetUnwind = 0x20u;
inline constexpr uint32_t kExcCollidedUnwind = 0x40u;
inline constexpr uint32_t kExcUnwindMask =
    kExcUnwinding | kExcExitUnwind | kExcTargetUnwind | kExcCollidedUnwind;

inline constexpr uint32_t kDispContinueExecution = 0u;
inline constexpr uint32_t kDispContinueSearch = 1u;
inline constexpr uint32_t kDispNestedException = 2u;
inline constexpr uint32_t kDispCollidedUnwind = 3u;

// Exact Win64 PE32+ RUNTIME_FUNCTION (12 bytes)
struct RuntimeFunction {
    uint32_t BeginAddress;
    uint32_t EndAddress;
    uint32_t UnwindData;
};

static_assert(sizeof(RuntimeFunction) == 12);

// Exact Win64 EXCEPTION_RECORD (152 bytes)
struct ExceptionRecord64 {
    uint32_t ExceptionCode;
    uint32_t ExceptionFlags;
    uint64_t ExceptionRecord;
    uint64_t ExceptionAddress;
    uint32_t NumberParameters;
    uint32_t _pad0;
    uint64_t ExceptionInformation[15];
};

static_assert(sizeof(ExceptionRecord64) == 0x98);

// Exact Win64 CONTEXT (1232 bytes, 16-byte aligned)
struct alignas(16) Context64 {
    uint64_t PHome[6];                                 // +0x000
    uint32_t ContextFlags;                             // +0x030
    uint32_t MxCsr;                                    // +0x034
    uint16_t SegCs, SegDs, SegEs, SegFs, SegGs, SegSs; // +0x038
    uint32_t EFlags;                                   // +0x044
    uint64_t Dr[6];                                    // +0x048
    uint64_t Gpr[16];                                  // +0x078: Rax..R15
    uint64_t Rip;                                      // +0x0F8
    uint8_t FltPrefix[0xA0];                           // +0x100
    __uint128_t Xmm[16];                               // +0x1A0: Xmm0..Xmm15
    uint8_t FltSuffix[0x60];                           // +0x2A0
    __uint128_t VectorReg[26];                         // +0x300
    uint64_t VectorControl;                            // +0x4A0
    uint64_t DebugControl;                             // +0x4A8
    uint64_t LastBranch[4];                            // +0x4B0
};

static_assert(offsetof(Context64, Gpr) == 0x78 && offsetof(Context64, Rip) == 0xF8 &&
              offsetof(Context64, Xmm) == 0x1A0 && sizeof(Context64) == 0x4D0);

// Exact Win64 DISPATCHER_CONTEXT (80 bytes)
struct DispatcherContext64 {
    uint64_t ControlPc;        // +0x00
    uint64_t ImageBase;        // +0x08
    uint64_t FunctionEntry;    // +0x10: RuntimeFunction*
    uint64_t EstablisherFrame; // +0x18
    uint64_t TargetIp;         // +0x20
    uint64_t ContextRecord;    // +0x28: Context64*
    uint64_t LanguageHandler;  // +0x30
    uint64_t HandlerData;      // +0x38
    uint64_t HistoryTable;     // +0x40
    uint32_t ScopeIndex;       // +0x48
    uint32_t Fill0;            // +0x4C
};

static_assert(sizeof(DispatcherContext64) == 0x50);

struct GuestUnwindTransfer {
    uint64_t target_entry_rsp;
    uint32_t target_rva;
};

struct ModulePdata {
    uintptr_t base = 0;
    uint32_t size_of_image = 0;
    uint32_t pdata_rva = 0;
    uint32_t pdata_size = 0;
};

extern const ModulePdata* find_module_by_pc(uint64_t pc) noexcept;

inline void cpu_to_context64(const CPUContext* src, Context64* dst) noexcept {
    std::memset(dst, 0, sizeof(*dst));
    dst->ContextFlags = 0x0010001Fu; // CONTEXT_AMD64 | CONTEXT_FULL
    dst->MxCsr = src->mxcsr;
    dst->EFlags = static_cast<uint32_t>(src->rflags);
    std::memcpy(dst->Gpr, src->gpr, sizeof(dst->Gpr));
    dst->Rip = src->rip;
    std::memcpy(dst->Xmm, src->xmm, sizeof(dst->Xmm));
}

inline void context64_to_cpu(const Context64* src, CPUContext* dst) noexcept {
    dst->mxcsr = src->MxCsr;
    dst->rflags = (dst->rflags & ~0xFFFFFFFFULL) | src->EFlags | 0x2ULL;
    std::memcpy(dst->gpr, src->Gpr, sizeof(dst->gpr));
    dst->rip = src->Rip;
    std::memcpy(dst->xmm, src->Xmm, sizeof(dst->xmm));
}

inline RuntimeFunction* rtl_lookup_function_entry(uint64_t control_pc, uint64_t* out_image_base,
                                                  void* /*history_table*/) noexcept {
    const ModulePdata* mod = find_module_by_pc(control_pc);
    if (!mod || mod->pdata_rva == 0 || mod->pdata_size < sizeof(RuntimeFunction)) {
        if (out_image_base) *out_image_base = 0;
        return nullptr;
    }
    if (out_image_base) *out_image_base = mod->base;
    const uint32_t rva = static_cast<uint32_t>(control_pc - mod->base);
    auto* table = reinterpret_cast<RuntimeFunction*>(mod->base + mod->pdata_rva);
    const size_t count = mod->pdata_size / sizeof(RuntimeFunction);
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (rva < table[mid].BeginAddress) {
            hi = mid;
        } else if (rva >= table[mid].EndAddress) {
            lo = mid + 1;
        } else {
            RuntimeFunction* entry = &table[mid];
            while (entry->UnwindData & 1u) {
                entry = reinterpret_cast<RuntimeFunction*>(mod->base + (entry->UnwindData & ~1u));
            }
            return entry;
        }
    }
    return nullptr;
}

inline bool try_unwind_epilogue(uint64_t control_pc, Context64* ctx) noexcept {
    const auto* p = reinterpret_cast<const uint8_t*>(control_pc);
    uint64_t sim_rsp = ctx->Gpr[4];
    uint64_t sim_gpr[16];
    std::memcpy(sim_gpr, ctx->Gpr, sizeof(sim_gpr));
    size_t i = 0;
    if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xC4) {
        sim_rsp += static_cast<int8_t>(p[3]);
        i = 4;
    } else if (p[0] == 0x48 && p[1] == 0x81 && p[2] == 0xC4) {
        int32_t disp = 0;
        std::memcpy(&disp, p + 3, 4);
        sim_rsp += disp;
        i = 7;
    } else if (p[0] == 0x48 && p[1] == 0x8D && (p[2] == 0x65 || p[2] == 0xA5)) {
        if (p[2] == 0x65) {
            sim_rsp = sim_gpr[5] + static_cast<int8_t>(p[3]);
            i = 4;
        } else {
            int32_t d = 0;
            std::memcpy(&d, p + 3, 4);
            sim_rsp = sim_gpr[5] + d;
            i = 7;
        }
    } else if (!((p[0] >= 0x58 && p[0] <= 0x5F) || (p[0] == 0x41 && p[1] >= 0x58 && p[1] <= 0x5F) || p[0] == 0xC3)) {
        return false;
    }
    for (int step = 0; step < 16; ++step) {
        if (p[i] >= 0x58 && p[i] <= 0x5F) {
            sim_gpr[p[i] - 0x58] = recomp::mem_r<uint64_t>(sim_rsp);
            sim_rsp += 8;
            i += 1;
        } else if (p[i] == 0x41 && p[i + 1] >= 0x58 && p[i + 1] <= 0x5F) {
            sim_gpr[8 + (p[i + 1] - 0x58)] = recomp::mem_r<uint64_t>(sim_rsp);
            sim_rsp += 8;
            i += 2;
        } else if (p[i] == 0xC3 || p[i] == 0xE9 || p[i] == 0xEB || (p[i] == 0xF3 && p[i + 1] == 0xC3)) {
            std::memcpy(ctx->Gpr, sim_gpr, sizeof(sim_gpr));
            ctx->Rip = recomp::mem_r<uint64_t>(sim_rsp);
            ctx->Gpr[4] = sim_rsp + 8;
            return true;
        } else {
            return false;
        }
    }
    return false;
}

inline uint64_t rtl_virtual_unwind(uint32_t handler_type, uint64_t image_base, uint64_t control_pc,
                                   const RuntimeFunction* func_entry, Context64* ctx, uint64_t* out_handler_data,
                                   uint64_t* out_establisher_frame, void* /*context_pointers*/) noexcept {
    if (out_handler_data) *out_handler_data = 0;
    const uint8_t* init_info = reinterpret_cast<const uint8_t*>(image_base + func_entry->UnwindData);
    const uint8_t init_prolog = init_info[1];
    const uint64_t pc_off = control_pc - (image_base + func_entry->BeginAddress);
    if (pc_off >= init_prolog && try_unwind_epilogue(control_pc, ctx)) {
        if (out_establisher_frame) *out_establisher_frame = ctx->Gpr[4] - 8;
        return 0;
    }
    const RuntimeFunction* cur_rf = func_entry;
    bool is_chained = false;
    bool mach_frame_popped = false;
    uint64_t establisher = ctx->Gpr[4];
    uint64_t handler_va = 0;
    uint64_t handler_data_va = 0;
    for (;;) {
        const uint8_t* info = reinterpret_cast<const uint8_t*>(image_base + cur_rf->UnwindData);
        const uint8_t ver_flags = info[0];
        const uint8_t flags = ver_flags >> 3;
        const uint8_t prolog_sz = info[1];
        const uint8_t code_count = info[2];
        const uint8_t frame_reg = info[3] & 0x0Fu;
        const uint8_t frame_off = info[3] >> 4;
        const uint16_t* codes = reinterpret_cast<const uint16_t*>(info + 4);
        const uint64_t cur_prolog_off = is_chained ? 0xFFULL : (control_pc - (image_base + cur_rf->BeginAddress));
        bool fpreg_active = false;
        if (frame_reg != 0) {
            if (cur_prolog_off >= prolog_sz) {
                fpreg_active = true;
            } else {
                for (uint32_t i = 0; i < code_count;) {
                    uint8_t c_off = codes[i] & 0xFFu;
                    uint8_t op = (codes[i] >> 8) & 0x0Fu;
                    uint8_t op_i = (codes[i] >> 12) & 0x0Fu;
                    if (op == 3 && c_off <= cur_prolog_off) {
                        fpreg_active = true;
                        break;
                    }
                    i += (op == 1) ? (op_i == 0 ? 2u : 3u)
                         : (op == 4 || op == 8) ? 2u
                         : (op == 5 || op == 7 || op == 9) ? 3u
                                                           : 1u;
                }
            }
        }
        establisher = fpreg_active ? (ctx->Gpr[frame_reg] - static_cast<uint64_t>(frame_off) * 16ULL) : ctx->Gpr[4];
        for (uint32_t i = 0; i < code_count;) {
            const uint8_t c_off = static_cast<uint8_t>(codes[i] & 0xFFu);
            const uint8_t op = static_cast<uint8_t>((codes[i] >> 8) & 0x0Fu);
            const uint8_t op_i = static_cast<uint8_t>((codes[i] >> 12) & 0x0Fu);
            uint32_t step = 1;
            if (op == 1)
                step = (op_i == 0) ? 2u : 3u;
            else if (op == 4 || op == 8)
                step = 2u;
            else if (op == 5 || op == 7 || op == 9)
                step = 3u;
            if (c_off > cur_prolog_off) {
                i += step;
                continue;
            }
            switch (op) {
            case 0:
                ctx->Gpr[op_i] = recomp::mem_r<uint64_t>(ctx->Gpr[4]);
                ctx->Gpr[4] += 8;
                break;
            case 1: {
                uint64_t sz = (op_i == 0)
                                  ? static_cast<uint64_t>(codes[i + 1]) * 8ULL
                                  : (static_cast<uint64_t>(codes[i + 1]) | (static_cast<uint64_t>(codes[i + 2]) << 16));
                ctx->Gpr[4] += sz;
                break;
            }
            case 2:
                ctx->Gpr[4] += static_cast<uint64_t>(op_i) * 8ULL + 8ULL;
                break;
            case 3:
                ctx->Gpr[4] = ctx->Gpr[frame_reg] - static_cast<uint64_t>(frame_off) * 16ULL;
                break;
            case 4: {
                uint64_t off = static_cast<uint64_t>(codes[i + 1]) * 8ULL;
                ctx->Gpr[op_i] = recomp::mem_r<uint64_t>(ctx->Gpr[4] + off);
                break;
            }
            case 5: {
                uint64_t off = static_cast<uint64_t>(codes[i + 1]) | (static_cast<uint64_t>(codes[i + 2]) << 16);
                ctx->Gpr[op_i] = recomp::mem_r<uint64_t>(ctx->Gpr[4] + off);
                break;
            }
            case 8: {
                uint64_t off = static_cast<uint64_t>(codes[i + 1]) * 16ULL;
                ctx->Xmm[op_i] = recomp::mem_r<__uint128_t>(ctx->Gpr[4] + off);
                break;
            }
            case 9: {
                uint64_t off = static_cast<uint64_t>(codes[i + 1]) | (static_cast<uint64_t>(codes[i + 2]) << 16);
                ctx->Xmm[op_i] = recomp::mem_r<__uint128_t>(ctx->Gpr[4] + off);
                break;
            }
            case 10: {
                uint64_t base_sp = ctx->Gpr[4] + (op_i ? 8ULL : 0ULL);
                ctx->Rip = recomp::mem_r<uint64_t>(base_sp);
                ctx->Gpr[4] = recomp::mem_r<uint64_t>(base_sp + 24ULL);
                mach_frame_popped = true;
                break;
            }
            default:
                break;
            }
            i += step;
        }
        const size_t trail_off = 4u + (((static_cast<size_t>(code_count) + 1u) & ~1ULL) * 2u);
        if (flags & kUnwFlagChainInfo) {
            cur_rf = reinterpret_cast<const RuntimeFunction*>(info + trail_off);
            is_chained = true;
            continue;
        }
        if (flags & handler_type) {
            uint32_t h_rva = 0;
            std::memcpy(&h_rva, info + trail_off, 4);
            handler_va = image_base + h_rva;
            handler_data_va = reinterpret_cast<uintptr_t>(info + trail_off + 4);
        }
        break;
    }
    if (!mach_frame_popped) {
        ctx->Rip = recomp::mem_r<uint64_t>(ctx->Gpr[4]);
        ctx->Gpr[4] += 8;
    }
    if (out_establisher_frame) *out_establisher_frame = establisher;
    if (out_handler_data) *out_handler_data = handler_data_va;
    return handler_va;
}

} // namespace recomp::eh
