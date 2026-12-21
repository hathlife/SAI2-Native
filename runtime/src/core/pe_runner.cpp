#include "pe_runner.hpp"

#include "guest_vma.hpp"
#include "ntdll_kernel_hle.hpp"
#include "recomp_helpers.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#if defined(__ANDROID__)
#include <android/log.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;

namespace recomp::ldr {

GuestExitException::~GuestExitException() noexcept = default;

namespace {

void thunk_ExitProcess(CPUContext* ctx) {
    throw GuestExitException{static_cast<uint32_t>(ctx->gpr[1])};
}

std::once_flag g_exit_thunk_once;

void ensure_runner_hle_ready() {
    recomp::os::register_core_hle_modules_and_exports();
    std::call_once(g_exit_thunk_once, []() {
        ModuleManager::instance().register_hle_export("kernel32.dll", "ExitProcess", &thunk_ExitProcess);
    });
}

} // namespace

int run_recompiled_pe_exe(const char* pe_path, const RecompModuleDesc* desc) {
    if (!pe_path || !desc || !desc->lookup_rva || !desc->mod_base_slot) {
        std::fprintf(stderr, "[pe_runner] invalid arguments\n");
        return 2;
    }

    ensure_runner_hle_ready();
    auto& mm = ModuleManager::instance();
    RegisteredRecompSource src{};
    src.pe_host_path = pe_path;
    src.win_logical_path = "C:\\Program Files\\PaintTool SAI Ver.2\\main.exe";
    src.desc = desc;
    mm.register_recompiled_source("main.exe", std::move(src));

    const uint64_t image_va = mm.load_library_a("main.exe");
    if (image_va == 0) {
        std::fprintf(stderr, "[pe_runner] failed to load PE image: %s\n", pe_path);
        return 9;
    }

    // Read EntryPoint RVA directly from mapped PE32+ optional header in low-39-bit Guest memory
    const uint32_t pe_off = recomp::mem_r<uint32_t>(image_va + 0x3CULL);
    const uint32_t entry_rva = recomp::mem_r<uint32_t>(image_va + pe_off + 24ULL + 16ULL);
    RecompFn entry_fn = desc->lookup_rva(entry_rva);
    if (!entry_fn) {
        std::fprintf(stderr, "[pe_runner] entry RVA 0x%x not in dispatch table\n", entry_rva);
        mm.free_library(image_va);
        return 13;
    }

    // Allocate 1 MiB Guest stack + 64 KiB Guest TEB in low-39-bit VA
    auto& vma = recomp::mem::GuestVmaManager::instance();
    constexpr size_t kGuestStackBytes = 1024u * 1024u;
    const uint64_t stack_base = vma.virtual_alloc(
        0, kGuestStackBytes, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    const uint64_t teb_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (stack_base == 0 || teb_va == 0) {
        std::fprintf(stderr, "[pe_runner] failed to allocate Guest stack/TEB\n");
        mm.free_library(image_va);
        if (stack_base) vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
        return 12;
    }

    const uint64_t stack_top = stack_base + kGuestStackBytes;
    recomp::mem_w<uint64_t>(teb_va + 0x08ULL, stack_top);
    recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
    recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);

    CPUContext ctx{};
    ctx.gpr[4] = stack_top - 0x48ULL;
    recomp::mem_w<uint64_t>(ctx.gpr[4], 0x000000007F00BEE8ULL);
    ctx.rip = image_va + entry_rva;
    ctx.gs_base = teb_va;
    t_current_ctx = &ctx;

    int exit_code = 0;
    try {
        entry_fn(&ctx);
        exit_code = static_cast<int>(static_cast<uint32_t>(ctx.gpr[0]));
    } catch (const GuestExitException& ex) {
        exit_code = static_cast<int>(ex.exit_code);
    }

    t_current_ctx = nullptr;
    mm.free_library(image_va);
    vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
    vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
    return exit_code;
}

} // namespace recomp::ldr

namespace recomp {

void dispatch_indirect(CPUContext* ctx, uint64_t target_va) {
    auto& mm = recomp::ldr::ModuleManager::instance();
    if (mm.try_dispatch_hle(ctx, target_va)) {
        return;
    }
    RecompFn fn = mm.resolve_code_va(target_va);
    if (fn) {
        fn(ctx);
        return;
    }
    std::fprintf(stderr, "[recomp] fatal: unresolved indirect call target VA 0x%llx (caller rip=0x%llx)\n",
                 static_cast<unsigned long long>(target_va), static_cast<unsigned long long>(ctx->rip));
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_ERROR, "SAI2Native",
                        "[recomp] fatal: unresolved indirect call target VA 0x%llx (caller rip=0x%llx)",
                        static_cast<unsigned long long>(target_va), static_cast<unsigned long long>(ctx->rip));
#endif
    std::abort();
}

} // namespace recomp
