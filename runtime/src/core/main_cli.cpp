// Headless CLI entry point for P0/P1 verification carriers (sqlite3_cli, 7za_cli, bench_sai2_blend).

#include "guest_heap.hpp"
#include "guest_vma.hpp"
#include "module_manager.hpp"
#include "recomp_trace.hpp"

#include <cstdio>
#include <cstring>

#ifndef RECOMP_TARGET_APP
#define RECOMP_TARGET_APP "sai2"
#endif

int main(int argc, char** argv) {
    const char* pe_path = nullptr;
    const char* trace_out = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pe") == 0 && i + 1 < argc) {
            pe_path = argv[++i];
        } else if (std::strcmp(argv[i], "--trace-out") == 0 && i + 1 < argc) {
            trace_out = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf("Usage: recomp_cli --pe <path.exe> [--trace-out <file.rctrace>]\n");
            return 0;
        }
    }

    if (!recomp::mem::init_guest_heap()) {
        std::fprintf(stderr, "[recomp_cli] Failed to initialize low-39-bit Guest heap.\n");
        return 1;
    }

    recomp::trace::TraceWriter tracer;
    if (trace_out && !tracer.open(trace_out)) {
        std::fprintf(stderr, "[recomp_cli] Failed to open trace output: %s\n", trace_out);
        return 1;
    }

    if (!pe_path) {
        std::printf("[recomp_cli] P0 runtime core ready (target_app=%s). Pass --pe <exe> once P1 loader lands.\n",
                    RECOMP_TARGET_APP);
        return 0;
    }

    const uint64_t hmod = recomp::ldr::ModuleManager::instance().load_library_a(pe_path);
    std::printf("[recomp_cli] load_library_a(%s) -> 0x%llx (P0 stub)\n",
                pe_path, static_cast<unsigned long long>(hmod));
    return 0;
}
