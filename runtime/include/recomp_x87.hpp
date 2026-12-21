#pragma once

// Minimal clean-room x87 FPU compatibility helper for legacy MSVC x64 CRT math/setjmp
// fallbacks (fld, fst/fstp, fsincos, fxam, fprem, fnstsw, fldcw, fnstcw, fnclex).
// Kept out of CPUContext so GPR/XMM hot-path layout and sizeof(CPUContext) stay untouched.

#include <cmath>
#include <cstdint>

namespace recomp::x87 {

struct State {
    double st[8]{};
    bool valid[8]{};
    uint8_t top = 0;
    uint16_t sw = 0;
    uint16_t cw = 0x037Fu;
};

inline State& tls() noexcept {
    static thread_local State s{};
    return s;
}

inline void push(double v) noexcept {
    auto& s = tls();
    s.top = static_cast<uint8_t>((s.top - 1u) & 7u);
    s.st[s.top] = v;
    s.valid[s.top] = true;
}

inline double peek(unsigned i = 0u) noexcept {
    auto& s = tls();
    return s.st[(s.top + i) & 7u];
}

inline double pop() noexcept {
    auto& s = tls();
    const double v = s.st[s.top];
    s.valid[s.top] = false;
    s.top = static_cast<uint8_t>((s.top + 1u) & 7u);
    return v;
}

inline void fld_st(unsigned i) noexcept {
    push(peek(i));
}

inline void fst_st(unsigned i) noexcept {
    auto& s = tls();
    const unsigned dst = (s.top + i) & 7u;
    s.st[dst] = s.st[s.top];
    s.valid[dst] = s.valid[s.top];
}

inline void fstp_st(unsigned i) noexcept {
    if (i == 0u) {
        (void)pop();
        return;
    }
    fst_st(i);
    (void)pop();
}

inline void fsincos() noexcept {
    auto& s = tls();
    const double x = s.st[s.top];
    s.st[s.top] = std::sin(x);
    s.valid[s.top] = true;
    push(std::cos(x));
    s.sw &= static_cast<uint16_t>(~0x0400u); // Clear C2 (in-range)
}

inline void fxam() noexcept {
    auto& s = tls();
    s.sw &= static_cast<uint16_t>(~0x4700u); // Clear C3, C2, C1, C0
    if (!s.valid[s.top]) {
        s.sw |= 0x4100u; // Empty: C3=1, C2=0, C0=1
        return;
    }
    const double v = s.st[s.top];
    if (std::signbit(v)) s.sw |= 0x0200u; // C1 = sign
    if (std::isnan(v)) {
        s.sw |= 0x0100u; // NaN: C3=0, C2=0, C0=1
    } else if (std::isinf(v)) {
        s.sw |= 0x0500u; // Inf: C3=0, C2=1, C0=1
    } else if (v == 0.0) {
        s.sw |= 0x4000u; // Zero: C3=1, C2=0, C0=0
    } else if (std::fpclassify(v) == FP_SUBNORMAL) {
        s.sw |= 0x4400u; // Denormal: C3=1, C2=1, C0=0
    } else {
        s.sw |= 0x0400u; // Normal: C3=0, C2=1, C0=0
    }
}

inline void fprem() noexcept {
    auto& s = tls();
    const double a = s.st[s.top];
    const double b = s.st[(s.top + 1u) & 7u];
    s.st[s.top] = std::fmod(a, b);
    s.sw &= static_cast<uint16_t>(~0x0400u); // Clear C2 (complete reduction)
}

inline void fnclex() noexcept {
    tls().sw &= static_cast<uint16_t>(~0x80FFu);
}

inline uint16_t fnstsw() noexcept {
    const auto& s = tls();
    return static_cast<uint16_t>((s.sw & ~0x3800u) | (static_cast<uint16_t>(s.top & 7u) << 11));
}

inline void fldcw(uint16_t cw) noexcept {
    tls().cw = cw;
}

inline uint16_t fnstcw() noexcept {
    return tls().cw;
}

} // namespace recomp::x87
