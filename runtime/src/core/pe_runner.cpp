#include "pe_runner.hpp"

#include "guest_vma.hpp"
#include "recomp_helpers.hpp"
#include "wintab_hle.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

extern thread_local recomp::CPUContext* t_current_ctx;

namespace recomp::ldr {

namespace {

inline constexpr uint64_t kHleStubBase = 0x000000007F010000ULL;
inline constexpr uint64_t kHleStubStride = 16ULL;

using HleThunkFn = void (*)(CPUContext* ctx);

struct HleExportEntry {
    const char* dll_lower;
    const char* name;
    HleThunkFn fn;
};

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
    const uint64_t addr = ctx->gpr[1];
    const size_t size = static_cast<size_t>(ctx->gpr[2]);
    const uint32_t alloc_type = static_cast<uint32_t>(ctx->gpr[8]);
    const uint32_t protect = static_cast<uint32_t>(ctx->gpr[9]);
    ctx->gpr[0] = recomp::mem::GuestVmaManager::instance().virtual_alloc(addr, size, alloc_type, protect);
}

void thunk_VirtualFree(CPUContext* ctx) {
    const uint64_t addr = ctx->gpr[1];
    const size_t size = static_cast<size_t>(ctx->gpr[2]);
    const uint32_t free_type = static_cast<uint32_t>(ctx->gpr[8]);
    ctx->gpr[0] = recomp::mem::GuestVmaManager::instance().virtual_free(addr, size, free_type) ? 1ULL : 0ULL;
}

void thunk_QueryPerformanceFrequency(CPUContext* ctx) {
    const uint64_t out_ptr = ctx->gpr[1];
    if (out_ptr != 0) {
        recomp::mem_w<int64_t>(out_ptr, 1000000000LL);
    }
    ctx->gpr[0] = 1ULL;
}

void thunk_QueryPerformanceCounter(CPUContext* ctx) {
    const uint64_t out_ptr = ctx->gpr[1];
    if (out_ptr != 0) {
        recomp::mem_w<int64_t>(out_ptr, static_cast<int64_t>(monotonic_ns()));
    }
    ctx->gpr[0] = 1ULL;
}

void thunk_GetStdHandle(CPUContext* ctx) {
    const uint32_t which = static_cast<uint32_t>(ctx->gpr[1]);
    if (which == static_cast<uint32_t>(-11)) {
        ctx->gpr[0] = 0x101ULL; // stdout
    } else if (which == static_cast<uint32_t>(-12)) {
        ctx->gpr[0] = 0x102ULL; // stderr
    } else if (which == static_cast<uint32_t>(-10)) {
        ctx->gpr[0] = 0x100ULL; // stdin
    } else {
        ctx->gpr[0] = 0ULL;
    }
}

void thunk_WriteFile(CPUContext* ctx) {
    const uint64_t h = ctx->gpr[1];
    const uint64_t buf_va = ctx->gpr[2];
    const uint32_t len = static_cast<uint32_t>(ctx->gpr[8]);
    const uint64_t written_va = ctx->gpr[9];
    FILE* out = (h == 0x102ULL) ? stderr : stdout;
    uint32_t written = 0;
    if (buf_va != 0 && len > 0) {
        const auto* ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(buf_va));
        written = static_cast<uint32_t>(std::fwrite(ptr, 1, len, out));
        std::fflush(out);
    }
    if (written_va != 0) {
        recomp::mem_w<uint32_t>(written_va, written);
    }
    ctx->gpr[0] = 1ULL;
}

void thunk_ExitProcess(CPUContext* ctx) {
    throw GuestExitException{static_cast<uint32_t>(ctx->gpr[1])};
}

void thunk_GetVersionExW(CPUContext* ctx) {
    auto* info = reinterpret_cast<recomp::wintab::OsVersionInfoW64*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = recomp::wintab::hle_GetVersionExW(info) ? 1ULL : 0ULL;
}

constexpr HleExportEntry kHleExports[] = {
    {"kernel32.dll", "VirtualAlloc", &thunk_VirtualAlloc},
    {"kernel32.dll", "VirtualFree", &thunk_VirtualFree},
    {"kernel32.dll", "QueryPerformanceFrequency", &thunk_QueryPerformanceFrequency},
    {"kernel32.dll", "QueryPerformanceCounter", &thunk_QueryPerformanceCounter},
    {"kernel32.dll", "GetStdHandle", &thunk_GetStdHandle},
    {"kernel32.dll", "WriteFile", &thunk_WriteFile},
    {"kernel32.dll", "ExitProcess", &thunk_ExitProcess},
    {"kernel32.dll", "GetVersionExW", &thunk_GetVersionExW},
};

constexpr size_t kNumHleExports = sizeof(kHleExports) / sizeof(kHleExports[0]);

std::string to_lower_ascii(const char* s) {
    std::string out;
    if (!s) return out;
    while (*s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*s++))));
    }
    return out;
}

uint64_t resolve_hle_import(const std::string& dll_lower, const char* sym_name) noexcept {
    if (!sym_name) return 0;
    for (size_t i = 0; i < kNumHleExports; ++i) {
        if (dll_lower == kHleExports[i].dll_lower && std::strcmp(sym_name, kHleExports[i].name) == 0) {
            return kHleStubBase + static_cast<uint64_t>(i) * kHleStubStride;
        }
    }
    return 0;
}

uint16_t rd_u16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

uint32_t rd_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t rd_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

} // namespace

int run_recompiled_pe_exe(const char* pe_path, const RecompModuleDesc* desc) {
    if (!pe_path || !desc || !desc->lookup_rva || !desc->mod_base_slot) {
        std::fprintf(stderr, "[pe_runner] invalid arguments\n");
        return 2;
    }

    std::ifstream ifs(pe_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::fprintf(stderr, "[pe_runner] failed to open PE file: %s\n", pe_path);
        return 3;
    }
    const std::streamsize fsize = ifs.tellg();
    if (fsize < 0x100) {
        std::fprintf(stderr, "[pe_runner] PE file too small: %s\n", pe_path);
        return 4;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(fsize));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), fsize)) {
        std::fprintf(stderr, "[pe_runner] failed to read PE file: %s\n", pe_path);
        return 5;
    }

    if (raw[0] != 'M' || raw[1] != 'Z') {
        std::fprintf(stderr, "[pe_runner] missing MZ header\n");
        return 6;
    }
    const uint32_t pe_off = rd_u32(raw.data() + 0x3C);
    if (pe_off + 24 > raw.size() || std::memcmp(raw.data() + pe_off, "PE\0\0", 4) != 0) {
        std::fprintf(stderr, "[pe_runner] missing PE signature\n");
        return 7;
    }

    const uint16_t machine = rd_u16(raw.data() + pe_off + 4);
    const uint16_t num_sections = rd_u16(raw.data() + pe_off + 6);
    const uint16_t opt_size = rd_u16(raw.data() + pe_off + 20);
    const size_t opt_off = pe_off + 24;
    if (machine != 0x8664u || opt_off + 112 > raw.size() || rd_u16(raw.data() + opt_off) != 0x20Bu) {
        std::fprintf(stderr, "[pe_runner] expected PE32+ x64 image\n");
        return 8;
    }

    const uint32_t entry_rva = rd_u32(raw.data() + opt_off + 16);
    const uint64_t preferred_base = rd_u64(raw.data() + opt_off + 24);
    const uint32_t size_of_image = rd_u32(raw.data() + opt_off + 56);
    const uint32_t size_of_headers = rd_u32(raw.data() + opt_off + 60);
    const uint32_t num_dd = rd_u32(raw.data() + opt_off + 108);

    uint32_t imp_rva = 0, imp_size = 0;
    uint32_t pdata_rva = 0, pdata_size = 0;
    uint32_t reloc_rva = 0, reloc_size = 0;
    const size_t dd_off = opt_off + 112;
    if (num_dd > 1 && dd_off + 16 <= raw.size()) {
        imp_rva = rd_u32(raw.data() + dd_off + 8);
        imp_size = rd_u32(raw.data() + dd_off + 12);
    }
    if (num_dd > 3 && dd_off + 32 <= raw.size()) {
        pdata_rva = rd_u32(raw.data() + dd_off + 24);
        pdata_size = rd_u32(raw.data() + dd_off + 28);
    }
    if (num_dd > 5 && dd_off + 48 <= raw.size()) {
        reloc_rva = rd_u32(raw.data() + dd_off + 40);
        reloc_size = rd_u32(raw.data() + dd_off + 44);
    }

    auto& vma = recomp::mem::GuestVmaManager::instance();
    const uint64_t image_va = vma.virtual_alloc(
        preferred_base, size_of_image, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
        recomp::mem::kPageReadWrite);
    if (image_va == 0) {
        std::fprintf(stderr, "[pe_runner] VirtualAlloc failed for PE image (size=0x%x)\n", size_of_image);
        return 9;
    }

    auto* img = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(image_va));
    const size_t hdr_copy = std::min<size_t>(size_of_headers, std::min<size_t>(raw.size(), size_of_image));
    std::memcpy(img, raw.data(), hdr_copy);

    const size_t sec_off = opt_off + opt_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const size_t s = sec_off + static_cast<size_t>(i) * 40u;
        if (s + 40u > raw.size()) break;
        const uint32_t vaddr = rd_u32(raw.data() + s + 12);
        const uint32_t raw_size = rd_u32(raw.data() + s + 16);
        const uint32_t raw_ptr = rd_u32(raw.data() + s + 20);
        if (raw_size == 0 || raw_ptr >= raw.size() || vaddr >= size_of_image) continue;
        const size_t n = std::min<size_t>(raw_size, std::min<size_t>(raw.size() - raw_ptr, size_of_image - vaddr));
        std::memcpy(img + vaddr, raw.data() + raw_ptr, n);
    }

    // Apply PE32+ DIR64 base relocations if mapped base differs from preferred_base
    if (image_va != preferred_base && reloc_rva != 0 && reloc_size >= 8) {
        const int64_t delta = static_cast<int64_t>(image_va - preferred_base);
        size_t pos = reloc_rva;
        const size_t end = std::min<size_t>(reloc_rva + reloc_size, size_of_image);
        while (pos + 8 <= end) {
            const uint32_t page_rva = rd_u32(img + pos);
            const uint32_t blk_size = rd_u32(img + pos + 4);
            if (blk_size < 8 || pos + blk_size > end) break;
            const size_t cnt = (blk_size - 8) / 2;
            for (size_t k = 0; k < cnt; ++k) {
                const uint16_t ent = rd_u16(img + pos + 8 + k * 2);
                const uint16_t typ = ent >> 12;
                const uint16_t off = ent & 0x0FFFu;
                if (typ == 10u /*IMAGE_REL_BASED_DIR64*/ && page_rva + off + 8 <= size_of_image) {
                    uint64_t cur = rd_u64(img + page_rva + off);
                    cur = static_cast<uint64_t>(static_cast<int64_t>(cur) + delta);
                    std::memcpy(img + page_rva + off, &cur, 8);
                }
            }
            pos += blk_size;
        }
    }

    // Patch IAT entries with synthetic low-39-bit HLE stub VAs
    if (imp_rva != 0 && imp_size >= 20) {
        size_t cur = imp_rva;
        while (cur + 20 <= size_of_image) {
            const uint32_t ilt_rva = rd_u32(img + cur + 0);
            const uint32_t name_rva = rd_u32(img + cur + 12);
            const uint32_t iat_rva = rd_u32(img + cur + 16);
            if (ilt_rva == 0 && name_rva == 0 && iat_rva == 0) break;
            const std::string dll = to_lower_ascii(reinterpret_cast<const char*>(img + name_rva));
            const uint32_t lookup_rva = ilt_rva ? ilt_rva : iat_rva;
            for (size_t idx = 0;; ++idx) {
                if (lookup_rva + idx * 8 + 8 > size_of_image || iat_rva + idx * 8 + 8 > size_of_image) break;
                const uint64_t thunk = rd_u64(img + lookup_rva + idx * 8);
                if (thunk == 0) break;
                if (thunk & (1ULL << 63)) {
                    std::fprintf(stderr, "[pe_runner] ordinal import not supported in minimal runner (%s)\n",
                                 dll.c_str());
                    vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
                    return 10;
                }
                const uint32_t hint_name_rva = static_cast<uint32_t>(thunk & 0x7FFFFFFFULL);
                if (hint_name_rva + 2 >= size_of_image) break;
                const char* sym = reinterpret_cast<const char*>(img + hint_name_rva + 2);
                const uint64_t stub_va = resolve_hle_import(dll, sym);
                if (stub_va == 0) {
                    std::fprintf(stderr, "[pe_runner] unresolved HLE import: %s!%s\n", dll.c_str(), sym);
                    vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
                    return 11;
                }
                std::memcpy(img + iat_rva + idx * 8, &stub_va, 8);
            }
            cur += 20;
        }
    }

    // Bind module descriptor & register in ModuleManager
    *desc->mod_base_slot = static_cast<uintptr_t>(image_va);
    LoadedModule mod{};
    mod.name_lower = "main.exe";
    mod.kind = ModKind::RecompiledPe;
    mod.base = static_cast<uintptr_t>(image_va);
    mod.size_of_image = size_of_image;
    mod.entry_rva = entry_rva;
    mod.pdata_rva = pdata_rva;
    mod.pdata_size = pdata_size;
    mod.lookup_rva = desc->lookup_rva;
    ModuleManager::instance().register_module(&mod);

    // Allocate 1 MiB Guest stack + 64 KiB Guest TEB in low-39-bit VA
    constexpr size_t kGuestStackBytes = 1024u * 1024u;
    const uint64_t stack_base = vma.virtual_alloc(
        0, kGuestStackBytes, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    const uint64_t teb_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (stack_base == 0 || teb_va == 0) {
        std::fprintf(stderr, "[pe_runner] failed to allocate Guest stack/TEB\n");
        ModuleManager::instance().unregister_module("main.exe");
        if (stack_base) vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
        vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
        return 12;
    }

    const uint64_t stack_top = stack_base + kGuestStackBytes;
    recomp::mem_w<uint64_t>(teb_va + 0x08ULL, stack_top);
    recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
    recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);

    RecompFn entry_fn = desc->lookup_rva(entry_rva);
    if (!entry_fn) {
        std::fprintf(stderr, "[pe_runner] entry RVA 0x%x not in dispatch table\n", entry_rva);
        ModuleManager::instance().unregister_module("main.exe");
        vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
        vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
        return 13;
    }

    CPUContext ctx{};
    // Win64 ABI: at function entry RSP % 16 == 8 (return address pushed on 16B-aligned caller frame)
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
    ModuleManager::instance().unregister_module("main.exe");
    vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
    vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
    vma.virtual_free(image_va, 0, recomp::mem::kMemRelease);
    return exit_code;
}

} // namespace recomp::ldr

namespace recomp {

void dispatch_indirect(CPUContext* ctx, uint64_t target_va) {
    using namespace recomp::ldr;
    if (target_va >= kHleStubBase &&
        target_va < kHleStubBase + static_cast<uint64_t>(kNumHleExports) * kHleStubStride &&
        ((target_va - kHleStubBase) % kHleStubStride) == 0) {
        const size_t idx = static_cast<size_t>((target_va - kHleStubBase) / kHleStubStride);
        kHleExports[idx].fn(ctx);
        // Simulate x86_64 RET: pop return RIP pushed by Guest CALL
        ctx->rip = recomp::mem_r<uint64_t>(ctx->gpr[4]);
        ctx->gpr[4] += 8ULL;
        return;
    }
    RecompFn fn = ModuleManager::instance().resolve_code_va(target_va);
    if (fn) {
        fn(ctx);
        return;
    }
    std::fprintf(stderr, "[recomp] fatal: unresolved indirect call target VA 0x%llx\n",
                 static_cast<unsigned long long>(target_va));
    std::abort();
}

} // namespace recomp
