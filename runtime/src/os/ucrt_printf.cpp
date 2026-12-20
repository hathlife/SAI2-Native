// UCRT formatting bridge skeleton (handles Win64 va_list -> host formatting for CLI/debug paths;
// full Wine ucrtbase.dll runs on the controlled-LLVM recompiled DLL track in WP1.3+).

#include "recomp_helpers.hpp"

#include <cstdint>
#include <cstdio>

namespace recomp::os {

int hle_ucrt_puts(const char* s) noexcept {
    if (!s) return EOF;
    return std::puts(s);
}

int hle_ucrt_putchar(int ch) noexcept {
    return std::putchar(ch);
}

} // namespace recomp::os
