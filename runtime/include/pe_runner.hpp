#pragma once

#include "module_manager.hpp"

#include <cstdint>

namespace recomp::ldr {

struct
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((visibility("default")))
#endif
    GuestExitException {
    uint32_t exit_code = 0;
    explicit GuestExitException(uint32_t code = 0) noexcept : exit_code(code) {}
    virtual ~GuestExitException() noexcept;
};

// Loads a PE32+ executable into low-39-bit Guest memory, patches IAT slots to synthetic HLE stub VAs,
// binds *desc->mod_base_slot, and executes entry_rva on a 1 MiB Guest stack + TEB.
// Returns the Guest ExitProcess() exit code (or non-zero host loader error code).
int run_recompiled_pe_exe(const char* pe_path, const RecompModuleDesc* desc);

} // namespace recomp::ldr
