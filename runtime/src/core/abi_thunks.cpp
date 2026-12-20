#include "module_manager.hpp"
#include "recomp_helpers.hpp"

#include <atomic>
#include <cstdint>

thread_local recomp::CPUContext* t_current_ctx = nullptr;

namespace {
std::atomic<uint32_t> g_next_guest_tid{1000u};
thread_local uint32_t t_guest_tid = 0;
} // namespace

uint32_t current_guest_tid() noexcept {
    if (t_guest_tid == 0) {
        t_guest_tid = g_next_guest_tid.fetch_add(4u, std::memory_order_relaxed);
    }
    return t_guest_tid;
}

// Host -> Guest callback trampoline adhering to Win64 fastcall ABI (RCX/RDX/R8/R9 + 32B shadow space).
uint64_t call_guest_from_host(uint64_t guest_fn_rip, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    if (!t_current_ctx || guest_fn_rip == 0) {
        return 0;
    }
    recomp::CPUContext* ctx = t_current_ctx;
    const uint64_t saved_rip = ctx->rip;
    const uint64_t saved_rsp = ctx->gpr[4];

    // Reserve 32-byte Win64 home space + 8-byte sentinel return address (0xBEE8 = host callback sentinel).
    uint64_t sp = (saved_rsp - 40ULL) & ~15ULL;
    sp -= 8ULL;
    recomp::mem_w<uint64_t>(sp, 0xBEE8ULL);

    ctx->gpr[4] = sp;
    ctx->gpr[1] = a0; // RCX
    ctx->gpr[2] = a1; // RDX
    ctx->gpr[8] = a2; // R8
    ctx->gpr[9] = a3; // R9
    ctx->rip = guest_fn_rip;

    auto& mm = recomp::ldr::ModuleManager::instance();
    if (!mm.try_dispatch_hle(ctx, guest_fn_rip)) {
        recomp::RecompFn fn = mm.resolve_code_va(guest_fn_rip);
        if (!fn) {
            ctx->gpr[4] = saved_rsp;
            ctx->rip = saved_rip;
            return 0;
        }
        fn(ctx);
    }

    const uint64_t ret_rax = ctx->gpr[0];
    ctx->gpr[4] = saved_rsp;
    ctx->rip = saved_rip;
    return ret_rax;
}
