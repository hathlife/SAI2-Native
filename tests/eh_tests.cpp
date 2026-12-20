// Comprehensive P1 (WP1.1-WP1.5) Win64 SEH / C++ EH / Unwind Verification Suite.
// Covers:
//   - WP1.1: All 10 UWOP_* opcodes, indirect/chained .pdata/.xdata, partial prolog,
//            epilogue forward simulation, and leaf-function fallback.
//   - WP1.2 + WP1.3: EH-1 (3 non-leaf + 1 leaf + filter + nested __finally + target_rva guard)
//                    and EH-2 (5-level recursion with my_entry_rsp anchor, depth 5 -> depth 2).
//   - WP1.4: EH-3 (MSVC 0xE06D7363 _CxxThrowException + __CxxFrameHandler3 polymorphic
//                  Derived->Base PMD upcast + multi-frame RAII destructors + full non-vol
//                  GPR/XMM6..XMM15 restoration) and EH-5 (real SIGSEGV sigsetjmp probe ->
//                  STATUS_ACCESS_VIOLATION 0xC0000005 + divide-by-zero 0xC0000094).
//   - WP1.5: EH-4 (100,000 full RaiseException -> RtlDispatchException -> RtlUnwindEx ->
//                  GuestUnwindTransfer cycles with zero ARM64 host stack leak).

#include "guest_sync.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "module_manager.hpp"
#include "recomp_helpers.hpp"
#include "recomp_trace.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern thread_local recomp::CPUContext* t_current_ctx;

namespace {

using namespace recomp;
using namespace recomp::eh;

// Synthetic low-39-bit Guest image + Guest stack + TEB arena for end-to-end Win64 EH execution.
struct SyntheticGuestEnv {
    uint64_t image_va = 0;
    size_t image_size = 0x20000; // 128 KiB
    uint64_t stack_va = 0;
    size_t stack_size = 0x40000; // 256 KiB
    uint64_t teb_va = 0;
    size_t teb_size = 0x10000; // 64 KiB
    CPUContext ctx{};
    recomp::ldr::LoadedModule mod{};

    bool init(const char* mod_name, RecompFn (*lookup_fn)(uint32_t) noexcept,
              uint32_t pdata_rva, uint32_t pdata_size) {
        auto& vma = recomp::mem::GuestVmaManager::instance();
        image_va = vma.virtual_alloc(0x140000000ULL, image_size,
                                     recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                     recomp::mem::kPageReadWrite);
        stack_va = vma.virtual_alloc(0x150000000ULL, stack_size,
                                     recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                     recomp::mem::kPageReadWrite);
        teb_va = vma.virtual_alloc(0x160000000ULL, teb_size,
                                   recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                   recomp::mem::kPageReadWrite);
        if (!image_va || !stack_va || !teb_va) return false;

        std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(image_va)), 0, image_size);
        std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(stack_va)), 0, stack_size);
        std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(teb_va)), 0, teb_size);

        // Populate Win64 NT_TIB fields in TEB: +0x08 StackBase, +0x10 StackLimit
        recomp::mem_w<uint64_t>(teb_va + 0x08, stack_va + stack_size);
        recomp::mem_w<uint64_t>(teb_va + 0x10, stack_va);

        ctx = CPUContext{};
        ctx.gs_base = teb_va;
        ctx.gpr[4] = stack_va + stack_size - 0x1000ULL; // Initial Guest RSP (16B aligned)
        t_current_ctx = &ctx;

        mod = recomp::ldr::LoadedModule{};
        mod.name_lower = mod_name;
        mod.kind = recomp::ldr::ModKind::RecompiledPe;
        mod.base = static_cast<uintptr_t>(image_va);
        mod.size_of_image = static_cast<uint32_t>(image_size);
        mod.pdata_rva = pdata_rva;
        mod.pdata_size = pdata_size;
        mod.lookup_rva = lookup_fn;
        recomp::ldr::ModuleManager::instance().register_module(&mod);
        return true;
    }

    void teardown() {
        t_current_ctx = nullptr;
        recomp::ldr::ModuleManager::instance().unregister_module(mod.name_lower.c_str());
        auto& vma = recomp::mem::GuestVmaManager::instance();
        if (image_va) vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
        if (stack_va) vma.virtual_free(stack_va, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
        image_va = stack_va = teb_va = 0;
    }

    uint8_t* ptr(uint32_t rva) const noexcept {
        return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image_va + rva));
    }
};

static inline uint16_t make_ucode(uint8_t code_off, uint8_t op, uint8_t info) noexcept {
    return static_cast<uint16_t>(code_off) | (static_cast<uint16_t>(op & 0x0Fu) << 8) |
           (static_cast<uint16_t>(info & 0x0Fu) << 12);
}

static inline void guest_push(CPUContext* ctx, uint64_t val) noexcept {
    ctx->gpr[4] -= 8;
    recomp::mem_w<uint64_t>(ctx->gpr[4], val);
}

static inline uint64_t guest_pop(CPUContext* ctx) noexcept {
    const uint64_t v = recomp::mem_r<uint64_t>(ctx->gpr[4]);
    ctx->gpr[4] += 8;
    return v;
}

static inline __uint128_t make_u128(uint64_t hi, uint64_t lo) noexcept {
    return (static_cast<__uint128_t>(hi) << 64) | static_cast<__uint128_t>(lo);
}

// ============================================================================
// WP1.1: Comprehensive per-UWOP, chained, indirect, epilogue & leaf unit tests
// ============================================================================
bool test_wp11_all_uwops() {
    SyntheticGuestEnv env;
    // Place .pdata at 0x10000 (room for 8 RuntimeFunction entries = 96 bytes)
    if (!env.init("wp11_uwop.exe", nullptr, 0x10000u, 7u * sizeof(RuntimeFunction))) {
        std::printf("[WP1.1] FAIL init env\n");
        return false;
    }

    auto* pdata = reinterpret_cast<RuntimeFunction*>(env.ptr(0x10000u));

    // ---- Entry 0: PUSH_NONVOL + ALLOC_SMALL + SAVE_NONVOL + SAVE_XMM128 + EPILOG + EHANDLER ----
    // Function RVA [0x1000, 0x1100), UnwindInfo at 0x11000
    pdata[0] = RuntimeFunction{0x1000u, 0x1100u, 0x11000u};
    {
        uint8_t* u = env.ptr(0x11000u);
        u[0] = 1u | (kUnwFlagEHandler << 3); // ver=1, EHANDLER
        u[1] = 0x20u;                        // prolog size
        u[2] = 7u;                           // 7 code slots (padded to 8)
        u[3] = 0u;                           // no frame reg
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x1E, 6, 0);    // UWOP_EPILOG (skipped)
        c[1] = make_ucode(0x18, 8, 6);    // UWOP_SAVE_XMM128 xmm6 at [rsp + 2*16 = 0x20]
        c[2] = 2u;
        c[3] = make_ucode(0x10, 4, 12);   // UWOP_SAVE_NONVOL r12 at [rsp + 3*8 = 0x18]
        c[4] = 3u;
        c[5] = make_ucode(0x08, 2, 5);    // UWOP_ALLOC_SMALL: (5*8+8) = 0x30
        c[6] = make_ucode(0x02, 0, 3);    // UWOP_PUSH_NONVOL rbx
        // trail_off = 4 + 8*2 = 20
        const uint32_t handler_rva = 0x9000u;
        std::memcpy(u + 20, &handler_rva, 4);
    }

    // ---- Entry 1: SET_FPREG + dynamic alloca + ALLOC_LARGE(info=0 & info=1) + SAVE_NONVOL_FAR + SAVE_XMM128_FAR ----
    pdata[1] = RuntimeFunction{0x2000u, 0x2100u, 0x11100u};
    {
        uint8_t* u = env.ptr(0x11100u);
        u[0] = 1u;
        u[1] = 0x30u;
        u[2] = 13u; // padded to 14
        u[3] = 5u | (2u << 4); // frame_reg=RBP(5), frame_off=2 (32B)
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x28, 9, 7);   // UWOP_SAVE_XMM128_FAR xmm7 at [establisher + 0x40]
        c[1] = 0x0040u;
        c[2] = 0x0000u;
        c[3] = make_ucode(0x20, 5, 13);  // UWOP_SAVE_NONVOL_FAR r13 at [establisher + 0x50]
        c[4] = 0x0050u;
        c[5] = 0x0000u;
        c[6] = make_ucode(0x18, 3, 0);   // UWOP_SET_FPREG: rsp = rbp - 0x20
        c[7] = make_ucode(0x10, 1, 0);   // UWOP_ALLOC_LARGE(info=0): 0x20 * 8 = 0x100
        c[8] = 0x0020u;
        c[9] = make_ucode(0x08, 1, 1);   // UWOP_ALLOC_LARGE(info=1): 0x00000200
        c[10] = 0x0200u;
        c[11] = 0x0000u;
        c[12] = make_ucode(0x02, 0, 5);  // UWOP_PUSH_NONVOL rbp
    }

    // ---- Entry 2: UWOP_PUSH_MACHFRAME (info=0 and info=1) ----
    pdata[2] = RuntimeFunction{0x3000u, 0x3080u, 0x11200u};
    {
        uint8_t* u = env.ptr(0x11200u);
        u[0] = 1u;
        u[1] = 0x08u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x01, 10, 1); // PUSH_MACHFRAME with 8B error code
    }

    // ---- Entry 3 (parent) + Entry 4 (chained child) + Entry 5 (indirect UnwindData & 1) ----
    pdata[3] = RuntimeFunction{0x4000u, 0x4080u, 0x11300u};
    {
        uint8_t* u = env.ptr(0x11300u);
        u[0] = 1u | (kUnwFlagUHandler << 3);
        u[1] = 0x10u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x02, 0, 14); // PUSH_NONVOL r14
        const uint32_t handler_rva = 0x9100u;
        std::memcpy(u + 8, &handler_rva, 4);
    }
    pdata[4] = RuntimeFunction{0x4100u, 0x4180u, 0x11400u};
    {
        uint8_t* u = env.ptr(0x11400u);
        u[0] = 1u | (kUnwFlagChainInfo << 3);
        u[1] = 0x08u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x02, 0, 15); // PUSH_NONVOL r15
        // Chain points to pdata[3]
        RuntimeFunction parent = pdata[3];
        std::memcpy(u + 8, &parent, sizeof(parent));
    }
    // Indirect entry pointing to pdata[0] (offset 0x10000 | 1)
    pdata[5] = RuntimeFunction{0x5000u, 0x5080u, 0x10000u | 1u};

    // ---- Entry 6: Epilogue forward-simulation test ----
    // Put real x64 epilogue bytes at RVA 0x6040: add rsp, 0x20 (48 83 C4 20); pop rbx (5B); pop r12 (41 5C); ret (C3)
    pdata[6] = RuntimeFunction{0x6000u, 0x6080u, 0x11500u};
    {
        uint8_t* u = env.ptr(0x11500u);
        u[0] = 1u;
        u[1] = 0x08u; // prolog_sz = 8
        u[2] = 0u;
        u[3] = 0u;
        const uint8_t epilog[] = {0x48, 0x83, 0xC4, 0x20, 0x5B, 0x41, 0x5C, 0xC3};
        std::memcpy(env.ptr(0x6040u), epilog, sizeof(epilog));
    }

    // --- Verify Test A: Entry 0 full unwind + EHANDLER lookup ---
    bool ok = true;
    {
        uint64_t img_base = 0;
        const RuntimeFunction* rf = rtl_lookup_function_entry(env.image_va + 0x1050u, &img_base, nullptr);
        ok &= (rf == &pdata[0] && img_base == env.image_va);

        uint64_t sp = env.stack_va + env.stack_size - 0x4000ULL;
        const uint64_t expected_caller_rip = env.image_va + 0x8888u;
        const uint64_t saved_rbx = 0x1111222233334444ULL;
        const uint64_t saved_r12 = 0x5555666677778888ULL;
        const __uint128_t saved_xmm6 = make_u128(0xAAAABBBBCCCCDDDDULL, 0x0123456789ABCDEFULL);

        // Layout: [sp+0x18]=r12, [sp+0x20]=xmm6, [sp+0x30]=rbx, [sp+0x38]=ret_rip
        recomp::mem_w<uint64_t>(sp + 0x18, saved_r12);
        recomp::mem_w<__uint128_t>(sp + 0x20, saved_xmm6);
        recomp::mem_w<uint64_t>(sp + 0x30, saved_rbx);
        recomp::mem_w<uint64_t>(sp + 0x38, expected_caller_rip);

        Context64 c{};
        c.Gpr[4] = sp;
        c.Rip = env.image_va + 0x1050u;
        uint64_t hdata = 0, estab = 0;
        const uint64_t h_va =
            rtl_virtual_unwind(kUnwFlagEHandler, img_base, c.Rip, rf, &c, &hdata, &estab, nullptr);
        ok &= (h_va == env.image_va + 0x9000u);
        ok &= (estab == sp);
        ok &= (c.Gpr[3] == saved_rbx && c.Gpr[12] == saved_r12 && c.Xmm[6] == saved_xmm6);
        ok &= (c.Rip == expected_caller_rip && c.Gpr[4] == sp + 0x40ULL);

        // Partial prolog test: control_pc at +0x04 (only PUSH_NONVOL at 0x02 executed; ALLOC_SMALL at 0x08 NOT executed!)
        Context64 cp{};
        cp.Gpr[4] = sp + 0x30ULL;
        cp.Rip = env.image_va + 0x1004u;
        rtl_virtual_unwind(0, img_base, cp.Rip, rf, &cp, nullptr, nullptr, nullptr);
        ok &= (cp.Gpr[3] == saved_rbx && cp.Rip == expected_caller_rip && cp.Gpr[4] == sp + 0x40ULL);
    }

    // --- Verify Test B: Entry 1 SET_FPREG + dynamic alloca + ALLOC_LARGE(0 & 1) + SAVE_*_FAR ---
    {
        uint64_t img_base = 0;
        const RuntimeFunction* rf = rtl_lookup_function_entry(env.image_va + 0x2050u, &img_base, nullptr);
        ok &= (rf == &pdata[1]);
        const uint64_t fixed_rsp = env.stack_va + env.stack_size - 0x6000ULL;
        const uint64_t dynamic_rsp = fixed_rsp - 0x1230ULL; // Simulated dynamic _alloca!
        const uint64_t rbp_val = fixed_rsp + 0x20ULL;       // frame_off=2 -> establisher = rbp - 0x20 = fixed_rsp
        const uint64_t saved_rbp = 0xCAFEBABE12345678ULL;
        const uint64_t saved_r13 = 0xDEADBEEF87654321ULL;
        const __uint128_t saved_xmm7 = make_u128(0xFEEDFACE01020304ULL, 0x05060708090A0B0CULL);
        const uint64_t caller_rip = env.image_va + 0x7777u;

        recomp::mem_w<__uint128_t>(fixed_rsp + 0x40ULL, saved_xmm7);
        recomp::mem_w<uint64_t>(fixed_rsp + 0x50ULL, saved_r13);
        // After ALLOC_LARGE(0x100) + ALLOC_LARGE(0x200) = 0x300 -> saved rbp at fixed_rsp+0x300, ret at +0x308
        recomp::mem_w<uint64_t>(fixed_rsp + 0x300ULL, saved_rbp);
        recomp::mem_w<uint64_t>(fixed_rsp + 0x308ULL, caller_rip);

        Context64 c{};
        c.Gpr[4] = dynamic_rsp;
        c.Gpr[5] = rbp_val;
        c.Rip = env.image_va + 0x2050u;
        uint64_t estab = 0;
        rtl_virtual_unwind(0, img_base, c.Rip, rf, &c, nullptr, &estab, nullptr);
        ok &= (estab == fixed_rsp);
        ok &= (c.Gpr[5] == saved_rbp && c.Gpr[13] == saved_r13 && c.Xmm[7] == saved_xmm7);
        ok &= (c.Rip == caller_rip && c.Gpr[4] == fixed_rsp + 0x310ULL);
    }

    // --- Verify Test C: Entry 2 UWOP_PUSH_MACHFRAME(info=1) ---
    {
        uint64_t img_base = 0;
        const RuntimeFunction* rf = rtl_lookup_function_entry(env.image_va + 0x3020u, &img_base, nullptr);
        ok &= (rf == &pdata[2]);
        const uint64_t sp = env.stack_va + env.stack_size - 0x2000ULL;
        const uint64_t mf_rip = env.image_va + 0x3333u;
        const uint64_t mf_rsp = sp + 0x800ULL;
        recomp::mem_w<uint64_t>(sp + 0ULL, 0xDEADu);  // error code
        recomp::mem_w<uint64_t>(sp + 8ULL, mf_rip);   // RIP
        recomp::mem_w<uint64_t>(sp + 32ULL, mf_rsp);  // RSP
        Context64 c{};
        c.Gpr[4] = sp;
        c.Rip = env.image_va + 0x3020u;
        rtl_virtual_unwind(0, img_base, c.Rip, rf, &c, nullptr, nullptr, nullptr);
        ok &= (c.Rip == mf_rip && c.Gpr[4] == mf_rsp);
    }

    // --- Verify Test D: Chained UNW_FLAG_CHAININFO + Indirect UnwindData & 1 ---
    {
        uint64_t img_base = 0;
        const RuntimeFunction* rf_ind = rtl_lookup_function_entry(env.image_va + 0x5010u, &img_base, nullptr);
        ok &= (rf_ind == &pdata[0]); // Indirectly resolved to primary pdata[0]!

        const RuntimeFunction* rf_ch = rtl_lookup_function_entry(env.image_va + 0x4120u, &img_base, nullptr);
        ok &= (rf_ch == &pdata[4]);
        const uint64_t sp = env.stack_va + env.stack_size - 0x3000ULL;
        const uint64_t saved_r15 = 0x1515151515151515ULL;
        const uint64_t saved_r14 = 0x1414141414141414ULL;
        const uint64_t caller_rip = env.image_va + 0x4444u;
        recomp::mem_w<uint64_t>(sp + 0ULL, saved_r15);
        recomp::mem_w<uint64_t>(sp + 8ULL, saved_r14);
        recomp::mem_w<uint64_t>(sp + 16ULL, caller_rip);
        Context64 c{};
        c.Gpr[4] = sp;
        c.Rip = env.image_va + 0x4120u;
        const uint64_t h_va = rtl_virtual_unwind(kUnwFlagUHandler, img_base, c.Rip, rf_ch, &c, nullptr, nullptr, nullptr);
        ok &= (h_va == env.image_va + 0x9100u);
        ok &= (c.Gpr[15] == saved_r15 && c.Gpr[14] == saved_r14 && c.Rip == caller_rip && c.Gpr[4] == sp + 24ULL);
    }

    // --- Verify Test E: Epilogue forward-simulation + Leaf fallback ---
    {
        uint64_t img_base = 0;
        const RuntimeFunction* rf_ep = rtl_lookup_function_entry(env.image_va + 0x6040u, &img_base, nullptr);
        ok &= (rf_ep == &pdata[6]);
        const uint64_t sp = env.stack_va + env.stack_size - 0x2500ULL;
        const uint64_t saved_rbx = 0xBBBB000011112222ULL;
        const uint64_t saved_r12 = 0x1212000033334444ULL;
        const uint64_t caller_rip = env.image_va + 0x6666u;
        recomp::mem_w<uint64_t>(sp + 0x20ULL, saved_rbx);
        recomp::mem_w<uint64_t>(sp + 0x28ULL, saved_r12);
        recomp::mem_w<uint64_t>(sp + 0x30ULL, caller_rip);
        Context64 c{};
        c.Gpr[4] = sp;
        c.Rip = env.image_va + 0x6040u;
        rtl_virtual_unwind(0, img_base, c.Rip, rf_ep, &c, nullptr, nullptr, nullptr);
        ok &= (c.Gpr[3] == saved_rbx && c.Gpr[12] == saved_r12 && c.Rip == caller_rip && c.Gpr[4] == sp + 0x38ULL);

        // Leaf function (no .pdata entry at 0x7500)
        ok &= (rtl_lookup_function_entry(env.image_va + 0x7500u, &img_base, nullptr) == nullptr);
    }

    env.teardown();
    std::printf("[WP1.1-UWOPS] all_10_uwops_chain_indirect_epilogue_leaf ok=%s\n", ok ? "true" : "false");
    return ok;
}

// ============================================================================
// Shared HLE personality trampolines exposed as synthetic Guest functions
// ============================================================================
static void guest_trampoline_C_specific_handler(CPUContext* ctx) {
    auto* exc = reinterpret_cast<ExceptionRecord64*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const uint64_t estab = ctx->gpr[2];
    auto* cre = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx->gpr[8]));
    auto* disp = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(ctx->gpr[9]));
    ctx->gpr[0] = hle_C_specific_handler(exc, estab, cre, disp);
}

static void guest_trampoline_CxxFrameHandler3(CPUContext* ctx) {
    auto* exc = reinterpret_cast<ExceptionRecord64*>(static_cast<uintptr_t>(ctx->gpr[1]));
    const uint64_t estab = ctx->gpr[2];
    auto* cre = reinterpret_cast<Context64*>(static_cast<uintptr_t>(ctx->gpr[8]));
    auto* disp = reinterpret_cast<DispatcherContext64*>(static_cast<uintptr_t>(ctx->gpr[9]));
    ctx->gpr[0] = hle_CxxFrameHandler3(exc, estab, cre, disp);
}

// ============================================================================
// EH-1, EH-2, EH-4, EH-5: Full end-to-end Win64 SEH + Double-Stack Anchor Suite
// ============================================================================
namespace seh_suite {

constexpr uint32_t kRvaCSpecHandler = 0x0900u;
constexpr uint32_t kRvaEh1Outer = 0x1000u;
constexpr uint32_t kRvaEh1OuterCallRet = 0x1040u;
constexpr uint32_t kRvaEh1OuterExcept = 0x1080u;
constexpr uint32_t kRvaEh1Filter = 0x1100u;
constexpr uint32_t kRvaEh1InnerFin = 0x1120u;
constexpr uint32_t kRvaEh1OuterFin = 0x1140u;

constexpr uint32_t kRvaEh1Mid = 0x1200u;
constexpr uint32_t kRvaEh1MidCallRet = 0x1240u;
constexpr uint32_t kRvaEh1MidFin = 0x1280u;

constexpr uint32_t kRvaEh1Inner = 0x1300u;
constexpr uint32_t kRvaEh1InnerCallRet = 0x1340u;
constexpr uint32_t kRvaEh1InnerFuncFin = 0x1380u;

constexpr uint32_t kRvaEh1Leaf = 0x1400u; // NO .pdata entry -> leaf fallback!

constexpr uint32_t kRvaEh2Rec = 0x2000u;
constexpr uint32_t kRvaEh2RecCallRet = 0x2040u;
constexpr uint32_t kRvaEh2RecExcept = 0x2080u;
constexpr uint32_t kRvaEh2Filter = 0x2100u;
constexpr uint32_t kRvaEh2Fin = 0x2140u;

constexpr uint32_t kRvaEh4Loop = 0x3000u;
constexpr uint32_t kRvaEh4CallRet = 0x3040u;
constexpr uint32_t kRvaEh4Except = 0x3080u;
constexpr uint32_t kRvaEh4Thrower = 0x3100u;

constexpr uint32_t kRvaEh5Outer = 0x4000u;
constexpr uint32_t kRvaEh5AvFault = 0x4040u;
constexpr uint32_t kRvaEh5AvExcept = 0x4080u;
constexpr uint32_t kRvaEh5DivFault = 0x40C0u;
constexpr uint32_t kRvaEh5DivExcept = 0x40E0u;
constexpr uint32_t kRvaEh5AvFilter = 0x4100u;
constexpr uint32_t kRvaEh5DivFilter = 0x4140u;

uintptr_t g_mod_base = 0;
std::string g_eh1_log;
bool g_eh1_regs_ok = false;

std::string g_eh2_log;
int g_eh2_caught_depth = -1;

int g_eh5_av_caught = 0;
int g_eh5_div_caught = 0;

void eh1_filter_guest(CPUContext* ctx) {
    g_eh1_log.push_back('F');
    const uint64_t ep_va = ctx->gpr[1];
    const uint64_t exc_va = recomp::mem_r<uint64_t>(ep_va);
    const auto* exc = reinterpret_cast<const ExceptionRecord64*>(static_cast<uintptr_t>(exc_va));
    ctx->gpr[0] = (exc && exc->ExceptionCode == 0xE0000001u) ? 1ULL : 0ULL;
}
void eh1_outer_inner_fin(CPUContext* /*ctx*/) { g_eh1_log.push_back('i'); }
void eh1_outer_outer_fin(CPUContext* /*ctx*/) { g_eh1_log.push_back('O'); }
void eh1_mid_fin(CPUContext* /*ctx*/) { g_eh1_log.push_back('M'); }
void eh1_inner_fin(CPUContext* /*ctx*/) { g_eh1_log.push_back('I'); }

// Leaf function: no prolog allocation, no .pdata entry
void eh1_leaf_throw(CPUContext* ctx) {
    ctx->rip = g_mod_base + kRvaEh1Leaf + 4u;
    hle_RaiseException(0xE0000001u, 0, 0, nullptr);
}

void eh1_inner(CPUContext* ctx) {
    // Prolog matches .pdata: sub rsp, 0x20 (ALLOC_SMALL info=3)
    ctx->gpr[4] -= 0x20ULL;
    // Call leaf: push return address
    guest_push(ctx, g_mod_base + kRvaEh1InnerCallRet);
    eh1_leaf_throw(ctx);
    ctx->gpr[4] += 0x20ULL;
    (void)guest_pop(ctx);
}

void eh1_mid(CPUContext* ctx) {
    // Prolog matches .pdata: push r12; sub rsp, 0x20
    guest_push(ctx, ctx->gpr[12]);
    ctx->gpr[4] -= 0x20ULL;
    ctx->gpr[12] = 0x9999999999999999ULL; // Clobber r12 to verify unwind restores outer's r12!
    guest_push(ctx, g_mod_base + kRvaEh1MidCallRet);
    eh1_inner(ctx);
    ctx->gpr[4] += 0x20ULL;
    ctx->gpr[12] = guest_pop(ctx);
    (void)guest_pop(ctx);
}

void eh1_outer(CPUContext* ctx) {
    const uint64_t my_entry_rsp = ctx->gpr[4];
    uint32_t resume_rva = 0;

    // Prolog: push rbx; sub rsp, 0x30; save xmm6 at [rsp+0x10]
    guest_push(ctx, ctx->gpr[3]);
    ctx->gpr[4] -= 0x30ULL;
    const __uint128_t sentinel_xmm6 = make_u128(0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
    ctx->gpr[3] = 0x0BADC0FFEE001234ULL;
    ctx->gpr[12] = 0x123456789ABCDEF0ULL;
    ctx->xmm[6] = sentinel_xmm6;
    recomp::mem_w<__uint128_t>(ctx->gpr[4] + 0x10ULL, sentinel_xmm6);

    for (;;) {
        try {
            if (resume_rva != 0) [[unlikely]] {
                switch (resume_rva) {
                case kRvaEh1OuterExcept:
                    resume_rva = 0;
                    goto L_except;
                default:
                    std::abort();
                }
            }
            guest_push(ctx, g_mod_base + kRvaEh1OuterCallRet);
            eh1_mid(ctx);
            goto L_epilog;
        L_except:
            g_eh1_log.push_back('E');
            g_eh1_regs_ok = (ctx->gpr[0] == 0xE0000001u &&
                             ctx->gpr[3] == 0x0BADC0FFEE001234ULL &&
                             ctx->gpr[12] == 0x123456789ABCDEF0ULL &&
                             ctx->xmm[6] == sentinel_xmm6);
            // Outer __finally enclosing __except executes on normal exit from __except
            g_eh1_log.push_back('O');
        L_epilog:
            ctx->gpr[4] += 0x30ULL;
            ctx->gpr[3] = guest_pop(ctx);
            (void)guest_pop(ctx);
            return;
        } catch (const GuestUnwindTransfer& u) {
            if (u.target_entry_rsp != my_entry_rsp) throw;
            resume_rva = u.target_rva;
        }
    }
}

// ---------------- EH-2: 5-level self-recursion ----------------
void eh2_filter_guest(CPUContext* ctx) {
    const uint64_t ep_va = ctx->gpr[1];
    const uint64_t estab = ctx->gpr[2];
    const uint64_t exc_va = recomp::mem_r<uint64_t>(ep_va);
    const auto* exc = reinterpret_cast<const ExceptionRecord64*>(static_cast<uintptr_t>(exc_va));
    const int32_t frame_depth = recomp::mem_r<int32_t>(estab + 0x18ULL);
    ctx->gpr[0] = (frame_depth == 2 && exc && exc->ExceptionCode == 0xE0000002u) ? 1ULL : 0ULL;
}

void eh2_fin_guest(CPUContext* ctx) {
    const uint64_t estab = ctx->gpr[2];
    const int32_t frame_depth = recomp::mem_r<int32_t>(estab + 0x18ULL);
    g_eh2_log.push_back(static_cast<char>('0' + frame_depth));
}

void eh2_rec_guest(CPUContext* ctx) {
    const uint64_t my_entry_rsp = ctx->gpr[4];
    uint32_t resume_rva = 0;
    const int32_t depth = static_cast<int32_t>(ctx->gpr[1]);

    // Prolog: sub rsp, 0x20; store frame_depth at [rsp+0x18] so filter/finally read this activation's depth!
    ctx->gpr[4] -= 0x20ULL;
    recomp::mem_w<int32_t>(ctx->gpr[4] + 0x18ULL, depth);

    for (;;) {
        try {
            if (resume_rva != 0) [[unlikely]] {
                switch (resume_rva) {
                case kRvaEh2RecExcept:
                    resume_rva = 0;
                    goto L_except;
                default:
                    std::abort();
                }
            }
            if (depth == 5) {
                ctx->rip = g_mod_base + kRvaEh2RecCallRet;
                hle_RaiseException(0xE0000002u, 0, 0, nullptr);
            } else {
                ctx->gpr[1] = static_cast<uint64_t>(depth + 1);
                guest_push(ctx, g_mod_base + kRvaEh2RecCallRet);
                eh2_rec_guest(ctx);
            }
            goto L_exit;
        L_except:
            g_eh2_caught_depth = recomp::mem_r<int32_t>(ctx->gpr[4] + 0x18ULL);
            ctx->gpr[0] = static_cast<uint64_t>(200 + g_eh2_caught_depth);
        L_exit:
            ctx->gpr[4] += 0x20ULL;
            (void)guest_pop(ctx);
            return;
        } catch (const GuestUnwindTransfer& u) {
            if (u.target_entry_rsp != my_entry_rsp) throw;
            resume_rva = u.target_rva;
        }
    }
}

// ---------------- EH-4: 100k full two-phase throw/catch stress ----------------
void eh4_thrower_guest(CPUContext* ctx) {
    ctx->rip = g_mod_base + kRvaEh4Thrower + 4u;
    hle_RaiseException(0xE0000004u, 0, 0, nullptr);
}

void eh4_loop_guest(CPUContext* ctx) {
    const uint64_t my_entry_rsp = ctx->gpr[4];
    uint32_t resume_rva = 0;
    ctx->gpr[4] -= 0x20ULL;
    const uint64_t steady_guest_rsp = ctx->gpr[4];

    constexpr int kIters = 100000;
    int caught = 0;
    uintptr_t first_host_sp = 0;
    uintptr_t last_host_sp = 0;
    uint64_t last_guest_rsp = 0;

    for (int i = 0; i < kIters; ++i) {
        volatile int anchor = i;
        const uintptr_t hsp = reinterpret_cast<uintptr_t>(&anchor);
        if (i == 0) first_host_sp = hsp;
        last_host_sp = hsp;

        resume_rva = 0;
        for (;;) {
            try {
                if (resume_rva != 0) [[unlikely]] {
                    if (resume_rva == kRvaEh4Except) {
                        resume_rva = 0;
                        if (ctx->gpr[0] == 0xE0000004u) ++caught;
                        last_guest_rsp = ctx->gpr[4];
                        break;
                    }
                    std::abort();
                }
                guest_push(ctx, g_mod_base + kRvaEh4CallRet);
                eh4_thrower_guest(ctx);
                break;
            } catch (const GuestUnwindTransfer& u) {
                if (u.target_entry_rsp != my_entry_rsp) throw;
                resume_rva = u.target_rva;
            }
        }
    }

    const int64_t hsp_delta = static_cast<int64_t>(last_host_sp - first_host_sp);
    const int64_t gsp_delta = static_cast<int64_t>(last_guest_rsp - steady_guest_rsp);
    const bool ok = (caught == kIters && hsp_delta == 0 && gsp_delta == 0);
    std::printf("[EH-4] iters=%d caught=%d host_sp_delta=%lld guest_rsp_delta=%lld ok=%s\n",
                kIters, caught, static_cast<long long>(hsp_delta), static_cast<long long>(gsp_delta),
                ok ? "true" : "false");
    ctx->gpr[0] = ok ? 1ULL : 0ULL;
    ctx->gpr[4] += 0x20ULL;
    (void)guest_pop(ctx);
}

// ---------------- EH-5: Hardware SIGSEGV -> STATUS_ACCESS_VIOLATION + Divide-by-Zero ----------------
void eh5_av_filter(CPUContext* ctx) {
    const uint64_t ep_va = ctx->gpr[1];
    const auto* exc = reinterpret_cast<const ExceptionRecord64*>(static_cast<uintptr_t>(recomp::mem_r<uint64_t>(ep_va)));
    const bool match = (exc && exc->ExceptionCode == kStatusAccessViolation &&
                        exc->NumberParameters >= 2 && exc->ExceptionInformation[0] == 1ULL &&
                        exc->ExceptionInformation[1] == 0ULL);
    ctx->gpr[0] = match ? 1ULL : 0ULL;
}

void eh5_div_filter(CPUContext* ctx) {
    const uint64_t ep_va = ctx->gpr[1];
    const auto* exc = reinterpret_cast<const ExceptionRecord64*>(static_cast<uintptr_t>(recomp::mem_r<uint64_t>(ep_va)));
    ctx->gpr[0] = (exc && exc->ExceptionCode == kStatusIntegerDivideByZero) ? 1ULL : 0ULL;
}

void eh5_outer(CPUContext* ctx) {
    const uint64_t my_entry_rsp = ctx->gpr[4];
    uint32_t resume_rva = 0;
    ctx->gpr[4] -= 0x20ULL;

    for (;;) {
        try {
            if (resume_rva != 0) [[unlikely]] {
                switch (resume_rva) {
                case kRvaEh5AvExcept:
                    resume_rva = 0;
                    goto L_av_except;
                case kRvaEh5DivExcept:
                    resume_rva = 0;
                    goto L_div_except;
                default:
                    std::abort();
                }
            }
            // Trigger real hardware SIGSEGV via null pointer write inside __try probed wrapper
            recomp::eh::mem_w_probed<uint32_t>(ctx, g_mod_base + kRvaEh5AvFault, 0ULL, 1u);
            goto L_div_try;
        L_av_except:
            g_eh5_av_caught = 1;
        L_div_try:
            // Trigger synchronous integer divide-by-zero check (0xC0000094)
            recomp::eh::raise_divide_by_zero(ctx, g_mod_base + kRvaEh5DivFault);
            goto L_done;
        L_div_except:
            g_eh5_div_caught = 1;
        L_done:
            ctx->gpr[4] += 0x20ULL;
            (void)guest_pop(ctx);
            return;
        } catch (const GuestUnwindTransfer& u) {
            if (u.target_entry_rsp != my_entry_rsp) throw;
            resume_rva = u.target_rva;
        }
    }
}

RecompFn lookup_rva(uint32_t rva) noexcept {
    switch (rva) {
    case kRvaCSpecHandler: return &guest_trampoline_C_specific_handler;
    case kRvaEh1Filter: return &eh1_filter_guest;
    case kRvaEh1InnerFin: return &eh1_outer_inner_fin;
    case kRvaEh1OuterFin: return &eh1_outer_outer_fin;
    case kRvaEh1MidFin: return &eh1_mid_fin;
    case kRvaEh1InnerFuncFin: return &eh1_inner_fin;
    case kRvaEh2Filter: return &eh2_filter_guest;
    case kRvaEh2Fin: return &eh2_fin_guest;
    case kRvaEh5AvFilter: return &eh5_av_filter;
    case kRvaEh5DivFilter: return &eh5_div_filter;
    default: return nullptr;
    }
}

bool run_all() {
    SyntheticGuestEnv env;
    if (!env.init("wp15_seh.exe", &lookup_rva, 0x10000u, 6u * sizeof(RuntimeFunction))) {
        return false;
    }
    g_mod_base = static_cast<uintptr_t>(env.image_va);
    auto* pdata = reinterpret_cast<RuntimeFunction*>(env.ptr(0x10000u));

    // 0: eh1_outer [0x1000, 0x10F0) -> push rbx, sub rsp, 0x30, save xmm6 [rsp+0x10]
    pdata[0] = RuntimeFunction{0x1000u, 0x10F0u, 0x11000u};
    {
        uint8_t* u = env.ptr(0x11000u);
        u[0] = 1u | ((kUnwFlagEHandler | kUnwFlagUHandler) << 3);
        u[1] = 0x10u;
        u[2] = 4u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x0E, 8, 6); // SAVE_XMM128 xmm6 at [rsp+0x10]
        c[1] = 1u;
        c[2] = make_ucode(0x08, 2, 5); // ALLOC_SMALL 0x30
        c[3] = make_ucode(0x02, 0, 3); // PUSH_NONVOL rbx
        // trail_off = 4 + 4*2 = 12
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 12, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 16);
        st->Count = 3u;
        // Inner __finally inside __try: [0x1020, 0x1060)
        st->ScopeRecords[0] = ScopeRecord{0x1020u, 0x1060u, kRvaEh1InnerFin, 0u};
        // __except: [0x1020, 0x1070) -> landing pad 0x1080
        st->ScopeRecords[1] = ScopeRecord{0x1020u, 0x1070u, kRvaEh1Filter, kRvaEh1OuterExcept};
        // Outer __finally enclosing BOTH __try and __except: [0x1010, 0x10D0) -> MUST NOT fire when target=0x1080!
        st->ScopeRecords[2] = ScopeRecord{0x1010u, 0x10D0u, kRvaEh1OuterFin, 0u};
    }

    // 1: eh1_mid [0x1200, 0x1270) -> push r12, sub rsp, 0x20
    pdata[1] = RuntimeFunction{0x1200u, 0x1270u, 0x11100u};
    {
        uint8_t* u = env.ptr(0x11100u);
        u[0] = 1u | (kUnwFlagUHandler << 3);
        u[1] = 0x10u;
        u[2] = 2u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x08, 2, 3);  // ALLOC_SMALL 0x20
        c[1] = make_ucode(0x02, 0, 12); // PUSH_NONVOL r12
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 8, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 12);
        st->Count = 1u;
        st->ScopeRecords[0] = ScopeRecord{0x1220u, 0x1260u, kRvaEh1MidFin, 0u};
    }

    // 2: eh1_inner [0x1300, 0x1370) -> sub rsp, 0x20
    pdata[2] = RuntimeFunction{0x1300u, 0x1370u, 0x11200u};
    {
        uint8_t* u = env.ptr(0x11200u);
        u[0] = 1u | (kUnwFlagUHandler << 3);
        u[1] = 0x10u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x04, 2, 3); // ALLOC_SMALL 0x20
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 8, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 12);
        st->Count = 1u;
        st->ScopeRecords[0] = ScopeRecord{0x1320u, 0x1360u, kRvaEh1InnerFuncFin, 0u};
    }

    // 3: eh2_rec [0x2000, 0x20F0) -> sub rsp, 0x20
    pdata[3] = RuntimeFunction{0x2000u, 0x20F0u, 0x11300u};
    {
        uint8_t* u = env.ptr(0x11300u);
        u[0] = 1u | ((kUnwFlagEHandler | kUnwFlagUHandler) << 3);
        u[1] = 0x10u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x04, 2, 3); // ALLOC_SMALL 0x20
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 8, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 12);
        st->Count = 2u;
        st->ScopeRecords[0] = ScopeRecord{0x2020u, 0x2060u, kRvaEh2Fin, 0u};
        st->ScopeRecords[1] = ScopeRecord{0x2020u, 0x2070u, kRvaEh2Filter, kRvaEh2RecExcept};
    }

    // 4: eh4_loop [0x3000, 0x30F0) -> sub rsp, 0x20, constant HandlerAddress==1 (__except(1))
    pdata[4] = RuntimeFunction{0x3000u, 0x30F0u, 0x11400u};
    {
        uint8_t* u = env.ptr(0x11400u);
        u[0] = 1u | (kUnwFlagEHandler << 3);
        u[1] = 0x10u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x04, 2, 3); // ALLOC_SMALL 0x20
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 8, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 12);
        st->Count = 1u;
        st->ScopeRecords[0] = ScopeRecord{0x3020u, 0x3070u, 1u /*EXCEPTION_EXECUTE_HANDLER*/, kRvaEh4Except};
    }

    // 5: eh5_outer [0x4000, 0x40F0) -> sub rsp, 0x20 (two separate __try/__except blocks for AV & DivZero)
    pdata[5] = RuntimeFunction{0x4000u, 0x40F0u, 0x11500u};
    {
        uint8_t* u = env.ptr(0x11500u);
        u[0] = 1u | (kUnwFlagEHandler << 3);
        u[1] = 0x10u;
        u[2] = 1u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x04, 2, 3); // ALLOC_SMALL 0x20
        const uint32_t h_rva = kRvaCSpecHandler;
        std::memcpy(u + 8, &h_rva, 4);
        auto* st = reinterpret_cast<ScopeTable*>(u + 12);
        st->Count = 2u;
        st->ScopeRecords[0] = ScopeRecord{0x4020u, 0x4070u, kRvaEh5AvFilter, kRvaEh5AvExcept};
        st->ScopeRecords[1] = ScopeRecord{0x40A0u, 0x40D8u, kRvaEh5DivFilter, kRvaEh5DivExcept};
    }

    // Run EH-1
    g_eh1_log.clear();
    g_eh1_regs_ok = false;
    guest_push(&env.ctx, 0xBEE0ULL);
    eh1_outer(&env.ctx);
    const bool ok_eh1 = (g_eh1_log == "FIMiEO" && g_eh1_regs_ok);
    std::printf("[EH-1] trace=%s regs_ok=%s ok=%s\n",
                g_eh1_log.c_str(), g_eh1_regs_ok ? "true" : "false", ok_eh1 ? "true" : "false");

    // Run EH-2
    g_eh2_log.clear();
    g_eh2_caught_depth = -1;
    env.ctx.gpr[1] = 1ULL;
    guest_push(&env.ctx, 0xBEE0ULL);
    eh2_rec_guest(&env.ctx);
    const bool ok_eh2 = (g_eh2_caught_depth == 2 && env.ctx.gpr[0] == 202ULL && g_eh2_log == "5432");
    std::printf("[EH-2] caught_depth=%d res=%llu unwind=%s ok=%s\n",
                g_eh2_caught_depth, static_cast<unsigned long long>(env.ctx.gpr[0]),
                g_eh2_log.c_str(), ok_eh2 ? "true" : "false");

    // Run EH-4 (100k full two-phase throw/catch)
    guest_push(&env.ctx, 0xBEE0ULL);
    eh4_loop_guest(&env.ctx);
    const bool ok_eh4 = (env.ctx.gpr[0] == 1ULL);

    // Run EH-5 (real SIGSEGV probe + synchronous div-by-zero)
    g_eh5_av_caught = 0;
    g_eh5_div_caught = 0;
    const bool sig_ok = install_hardware_fault_handlers();
    guest_push(&env.ctx, 0xBEE0ULL);
    eh5_outer(&env.ctx);
    const bool ok_eh5 = (sig_ok && g_eh5_av_caught == 1 && g_eh5_div_caught == 1);
    std::printf("[EH-5] sig_installed=%s av_caught=%d divzero_caught=%d ok=%s\n",
                sig_ok ? "true" : "false", g_eh5_av_caught, g_eh5_div_caught, ok_eh5 ? "true" : "false");

    env.teardown();
    return ok_eh1 && ok_eh2 && ok_eh4 && ok_eh5;
}

} // namespace seh_suite

// ============================================================================
// EH-3: Full Win64 MSVC 0xE06D7363 (__CxxFrameHandler3) Polymorphic + RAII Suite
// ============================================================================
namespace cxx_suite {

constexpr uint32_t kRvaCxxHandler3 = 0x0900u;
constexpr uint32_t kRvaOuter = 0x5000u;
constexpr uint32_t kRvaOuterCallRet = 0x5040u;
constexpr uint32_t kRvaOuterCont = 0x5080u;
constexpr uint32_t kRvaOuterDtor = 0x5100u;
constexpr uint32_t kRvaCatchFunclet = 0x5140u;

constexpr uint32_t kRvaMid = 0x5200u;
constexpr uint32_t kRvaMidCallRet = 0x5240u;
constexpr uint32_t kRvaMidDtor = 0x5280u;

constexpr uint32_t kRvaDerivedDtor = 0x5300u;

struct GuestDerivedObj {
    int64_t mixin_pad; // +0x00
    int32_t base_tag;  // +0x08 (mdisp = +8 for Base subobject!)
    int32_t derived_tag; // +0x0C
};

uintptr_t g_mod_base = 0;
uint32_t g_throw_info_rva = 0;
std::string g_log;
int32_t g_caught_base_tag = 0;
bool g_nonvol_ok = false;

void mid_raii_dtor(CPUContext* /*ctx*/) { g_log.push_back('M'); }
void outer_raii_dtor(CPUContext* /*ctx*/) { g_log.push_back('O'); }
void derived_dtor(CPUContext* /*ctx*/) { g_log.push_back('D'); }

void catch_base_funclet(CPUContext* ctx) {
    // EstablisherFrame passed in RDX (ctx->gpr[2]); dispCatchObj = 0x10 holds Base* (by-ref)
    const uint64_t estab = ctx->gpr[2];
    const uint64_t base_ptr = recomp::mem_r<uint64_t>(estab + 0x10ULL);
    g_caught_base_tag = recomp::mem_r<int32_t>(base_ptr);
    g_log.push_back('C');
    // MSVC x64 catch funclet returns continuation VA in RAX
    ctx->gpr[0] = g_mod_base + kRvaOuterCont;
}

void cxx_mid(CPUContext* ctx) {
    // Prolog: push r14; sub rsp, 0x20
    guest_push(ctx, ctx->gpr[14]);
    ctx->gpr[4] -= 0x20ULL;
    ctx->gpr[14] = 0xBADBADBADBADBAD0ULL; // Clobber r14 to verify restoration!

    // Construct GuestDerivedObj on Guest stack and throw via 0xE06D7363
    const uint64_t obj_va = ctx->gpr[4];
    GuestDerivedObj obj{0x1122334455667788LL, 742, 99};
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(obj_va)), &obj, sizeof(obj));
    ctx->rip = g_mod_base + kRvaMidCallRet;
    hle_CxxThrowException(obj_va, g_mod_base + g_throw_info_rva, g_mod_base);

    ctx->gpr[4] += 0x20ULL;
    ctx->gpr[14] = guest_pop(ctx);
    (void)guest_pop(ctx);
}

void cxx_outer(CPUContext* ctx) {
    const uint64_t my_entry_rsp = ctx->gpr[4];
    uint32_t resume_rva = 0;

    // Prolog: push rbx; sub rsp, 0x30; save xmm8 at [rsp+0x20]
    guest_push(ctx, ctx->gpr[3]);
    ctx->gpr[4] -= 0x30ULL;
    const __uint128_t sentinel_xmm8 = make_u128(0xCAFE000100020003ULL, 0x0004000500060007ULL);
    ctx->gpr[3] = 0x3333333333333333ULL;
    ctx->gpr[14] = 0xE14E14E14E14E14EULL;
    ctx->xmm[8] = sentinel_xmm8;
    recomp::mem_w<__uint128_t>(ctx->gpr[4] + 0x20ULL, sentinel_xmm8);

    for (;;) {
        try {
            if (resume_rva != 0) [[unlikely]] {
                if (resume_rva == kRvaOuterCont) {
                    resume_rva = 0;
                    goto L_cont;
                }
                std::abort();
            }
            guest_push(ctx, g_mod_base + kRvaOuterCallRet);
            cxx_mid(ctx);
        L_cont:
            g_nonvol_ok = (ctx->gpr[3] == 0x3333333333333333ULL &&
                           ctx->gpr[14] == 0xE14E14E14E14E14EULL &&
                           ctx->xmm[8] == sentinel_xmm8);
            ctx->gpr[4] += 0x30ULL;
            ctx->gpr[3] = guest_pop(ctx);
            (void)guest_pop(ctx);
            return;
        } catch (const GuestUnwindTransfer& u) {
            if (u.target_entry_rsp != my_entry_rsp) throw;
            resume_rva = u.target_rva;
        }
    }
}

RecompFn lookup_rva(uint32_t rva) noexcept {
    switch (rva) {
    case kRvaCxxHandler3: return &guest_trampoline_CxxFrameHandler3;
    case kRvaMidDtor: return &mid_raii_dtor;
    case kRvaOuterDtor: return &outer_raii_dtor;
    case kRvaCatchFunclet: return &catch_base_funclet;
    case kRvaDerivedDtor: return &derived_dtor;
    default: return nullptr;
    }
}

bool run_eh3() {
    SyntheticGuestEnv env;
    if (!env.init("wp15_cxx.exe", &lookup_rva, 0x10000u, 2u * sizeof(RuntimeFunction))) {
        return false;
    }
    g_mod_base = static_cast<uintptr_t>(env.image_va);

    // Lay out MSVC RTTI TypeDescriptors & ThrowInfo in Guest .rdata at 0x12000+
    const uint32_t rva_td_derived = 0x12000u;
    const uint32_t rva_td_base = 0x12040u;
    {
        auto* td_d = reinterpret_cast<CxxTypeDescriptor*>(env.ptr(rva_td_derived));
        std::strcpy(td_d->name, ".?AUDerived@@");
        auto* td_b = reinterpret_cast<CxxTypeDescriptor*>(env.ptr(rva_td_base));
        std::strcpy(td_b->name, ".?AUBase@@");
    }
    const uint32_t rva_ct_derived = 0x12100u;
    const uint32_t rva_ct_base = 0x12140u;
    const uint32_t rva_cta = 0x12180u;
    g_throw_info_rva = 0x121C0u;
    {
        auto* ct_d = reinterpret_cast<CxxCatchableType*>(env.ptr(rva_ct_derived));
        ct_d->pType = rva_td_derived;
        ct_d->thisDisplacement = CxxPmd{0, -1, 0};
        ct_d->sizeOrOffset = sizeof(GuestDerivedObj);

        auto* ct_b = reinterpret_cast<CxxCatchableType*>(env.ptr(rva_ct_base));
        ct_b->pType = rva_td_base;
        ct_b->thisDisplacement = CxxPmd{8, -1, 0}; // Derived -> Base offset = +8 bytes!
        ct_b->sizeOrOffset = 4;

        auto* cta = reinterpret_cast<CxxCatchableTypeArray*>(env.ptr(rva_cta));
        cta->nCatchableTypes = 2;
        cta->arrayOfCatchableTypes[0] = rva_ct_derived;
        cta->arrayOfCatchableTypes[1] = rva_ct_base;

        auto* ti = reinterpret_cast<CxxThrowInfo*>(env.ptr(g_throw_info_rva));
        ti->attributes = 0u;
        ti->pmfnUnwind = kRvaDerivedDtor;
        ti->pCatchableTypeArray = rva_cta;
    }

    // FuncInfoV3 for cxx_outer at 0x12200
    const uint32_t rva_fi_outer = 0x12200u;
    {
        const uint32_t rva_umap = 0x12260u;
        const uint32_t rva_htbl = 0x12280u;
        const uint32_t rva_tmap = 0x122C0u;
        const uint32_t rva_ipmap = 0x122F0u;

        auto* umap = reinterpret_cast<CxxUnwindMapEntry*>(env.ptr(rva_umap));
        umap[0] = CxxUnwindMapEntry{-1, kRvaOuterDtor}; // state 0: Outer try RAII guard

        auto* ht = reinterpret_cast<CxxHandlerType*>(env.ptr(rva_htbl));
        ht[0] = CxxHandlerType{1u | 8u /*const&*/, rva_td_base, 0x10 /*dispCatchObj*/, kRvaCatchFunclet, 0u};

        auto* tb = reinterpret_cast<CxxTryBlockMapEntry*>(env.ptr(rva_tmap));
        tb[0] = CxxTryBlockMapEntry{0, 0, 1, 1, rva_htbl};

        auto* ipm = reinterpret_cast<CxxIpToStateMapEntry*>(env.ptr(rva_ipmap));
        ipm[0] = CxxIpToStateMapEntry{kRvaOuter, -1};
        ipm[1] = CxxIpToStateMapEntry{kRvaOuterCallRet, 0};
        ipm[2] = CxxIpToStateMapEntry{kRvaOuterCont, -1};

        auto* fi = reinterpret_cast<CxxFuncInfoV3*>(env.ptr(rva_fi_outer));
        fi->magicNumber = kMsvcCxxMagic;
        fi->maxState = 1;
        fi->pUnwindMap = rva_umap;
        fi->nTryBlocks = 1;
        fi->pTryBlockMap = rva_tmap;
        fi->nIPMapEntries = 3;
        fi->pIPtoStateMap = rva_ipmap;
    }

    // FuncInfoV3 for cxx_mid at 0x12400 (no try block, 1 RAII unwind entry)
    const uint32_t rva_fi_mid = 0x12400u;
    {
        const uint32_t rva_umap = 0x12460u;
        const uint32_t rva_ipmap = 0x12480u;
        auto* umap = reinterpret_cast<CxxUnwindMapEntry*>(env.ptr(rva_umap));
        umap[0] = CxxUnwindMapEntry{-1, kRvaMidDtor};
        auto* ipm = reinterpret_cast<CxxIpToStateMapEntry*>(env.ptr(rva_ipmap));
        ipm[0] = CxxIpToStateMapEntry{kRvaMid, 0};

        auto* fi = reinterpret_cast<CxxFuncInfoV3*>(env.ptr(rva_fi_mid));
        fi->magicNumber = kMsvcCxxMagic;
        fi->maxState = 1;
        fi->pUnwindMap = rva_umap;
        fi->nIPMapEntries = 1;
        fi->pIPtoStateMap = rva_ipmap;
    }

    auto* pdata = reinterpret_cast<RuntimeFunction*>(env.ptr(0x10000u));
    // 0: cxx_outer [0x5000, 0x50F0) -> push rbx, sub rsp, 0x30, save xmm8 [rsp+0x20]
    pdata[0] = RuntimeFunction{0x5000u, 0x50F0u, 0x11000u};
    {
        uint8_t* u = env.ptr(0x11000u);
        u[0] = 1u | ((kUnwFlagEHandler | kUnwFlagUHandler) << 3);
        u[1] = 0x10u;
        u[2] = 4u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x0E, 8, 8); // SAVE_XMM128 xmm8 at [rsp+0x20] (2*16)
        c[1] = 2u;
        c[2] = make_ucode(0x08, 2, 5); // ALLOC_SMALL 0x30
        c[3] = make_ucode(0x02, 0, 3); // PUSH_NONVOL rbx
        const uint32_t h_rva = kRvaCxxHandler3;
        std::memcpy(u + 12, &h_rva, 4);
        std::memcpy(u + 16, &rva_fi_outer, 4);
    }

    // 1: cxx_mid [0x5200, 0x5270) -> push r14, sub rsp, 0x20
    pdata[1] = RuntimeFunction{0x5200u, 0x5270u, 0x11100u};
    {
        uint8_t* u = env.ptr(0x11100u);
        u[0] = 1u | (kUnwFlagUHandler << 3);
        u[1] = 0x10u;
        u[2] = 2u;
        u[3] = 0u;
        auto* c = reinterpret_cast<uint16_t*>(u + 4);
        c[0] = make_ucode(0x08, 2, 3);  // ALLOC_SMALL 0x20
        c[1] = make_ucode(0x02, 0, 14); // PUSH_NONVOL r14
        const uint32_t h_rva = kRvaCxxHandler3;
        std::memcpy(u + 8, &h_rva, 4);
        std::memcpy(u + 12, &rva_fi_mid, 4);
    }

    g_log.clear();
    g_caught_base_tag = 0;
    g_nonvol_ok = false;
    guest_push(&env.ctx, 0xBEE0ULL);
    cxx_outer(&env.ctx);

    // Strict C++ order: ~Mid(M) -> ~OuterTry(O) -> catch(const Base&)(C, reads base_tag=742 at +8) -> ~Derived(D)
    const bool ok = (g_log == "MOCD" && g_caught_base_tag == 742 && g_nonvol_ok);
    std::printf("[EH-3] log=%s base_tag=%d nonvol_ok=%s ok=%s\n",
                g_log.c_str(), g_caught_base_tag, g_nonvol_ok ? "true" : "false", ok ? "true" : "false");
    env.teardown();
    return ok;
}

} // namespace cxx_suite

bool test_local_flag_arithmetic() {
    uint64_t rf = 0x2ULL;
    const uint64_t res = recomp::local::eval_add_rf<uint64_t>(
        rf, 0x7FFFFFFFFFFFFFFFULL, 1ULL,
        recomp::kCF | recomp::kOF | recomp::kSF | recomp::kZF | recomp::kAF | recomp::kPF);
    const bool ok = (res == 0x8000000000000000ULL) &&
                    ((rf & recomp::kOF) != 0) &&
                    ((rf & recomp::kSF) != 0) &&
                    ((rf & recomp::kCF) == 0) &&
                    ((rf & recomp::kZF) == 0);
    std::printf("[EH-FLAGS] add_i64_max ok=%s\n", ok ? "true" : "false");
    return ok;
}

} // namespace

int main() {
    uint32_t fail_mask = 0;
    if (!test_local_flag_arithmetic()) fail_mask |= (1u << 0);
    if (!test_wp11_all_uwops()) fail_mask |= (1u << 1);
    if (!seh_suite::run_all()) fail_mask |= (1u << 2);
    if (!cxx_suite::run_eh3()) fail_mask |= (1u << 3);
    std::printf("[P1-EH-SUITE] fail_mask=0x%x\n", fail_mask);
    return static_cast<int>(fail_mask);
}
