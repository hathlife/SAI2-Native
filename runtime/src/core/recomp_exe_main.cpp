// Standalone CLI runner entry point for any offline-recompiled PE32+ verification carrier.

#include "pe_runner.hpp"

#include <cstdio>

extern "C" const recomp::ldr::RecompModuleDesc* recomp_get_module_desc() noexcept;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <path-to-x64.exe>\n", argc > 0 ? argv[0] : "recomp_carrier");
        return 1;
    }
    return recomp::ldr::run_recompiled_pe_exe(argv[1], recomp_get_module_desc());
}
