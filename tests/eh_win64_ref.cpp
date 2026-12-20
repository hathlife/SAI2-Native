// Native Windows x64 C++ EH reference carrier (WP1.5: EH-3 polymorphic+RAII, EH-4 100k stress).
// Compile with locked LLVM-MinGW UCRT: x86_64-w64-mingw32-clang++ -O2 -std=c++20 tests/eh_win64_ref.cpp -o eh_win64_ref.exe

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

std::string g_eh3_log;

struct Base {
    int base_tag = 0;
    explicit Base(int t) : base_tag(t) {}
    virtual ~Base() = default;
    virtual int value() const { return base_tag; }
};

struct Mixin {
    int64_t pad = 0x1122334455667788LL;
};

struct Derived : Mixin, Base {
    int derived_tag = 0;
    Derived(int b, int d) : Base(b), derived_tag(d) {}
    int value() const override { return base_tag * 100 + derived_tag; }
};

struct RaiiGuard {
    char id;
    explicit RaiiGuard(char c) : id(c) {}
    ~RaiiGuard() { g_eh3_log.push_back(id); }
};

__attribute__((noinline)) void eh3_thrower() {
    RaiiGuard g('T');
    throw Derived(7, 42);
}

__attribute__((noinline)) void eh3_middle() {
    RaiiGuard g('M');
    eh3_thrower();
}

int run_eh3() {
    g_eh3_log.clear();
    int caught_val = 0;
    try {
        RaiiGuard g('O');
        eh3_middle();
    } catch (const Base& b) {
        g_eh3_log.push_back('C');
        caught_val = b.value();
    }
    // Destruction MUST occur in strict reverse order before catch body: T -> M -> O -> C
    const bool ok = (caught_val == 742 && g_eh3_log == "TMOC");
    std::printf("[WIN-EH-3] log=%s caught_val=%d ok=%d\n", g_eh3_log.c_str(), caught_val, ok ? 1 : 0);
    return ok ? 0 : 1;
}

__attribute__((noinline)) void eh4_throw_int(int v) {
    throw v;
}

int run_eh4() {
    constexpr int kIters = 100000;
    uintptr_t first_sp = 0;
    uintptr_t last_sp = 0;
    int caught = 0;
    for (int i = 0; i < kIters; ++i) {
        volatile int anchor = i;
        const uintptr_t sp = reinterpret_cast<uintptr_t>(&anchor);
        if (i == 0) first_sp = sp;
        last_sp = sp;
        try {
            eh4_throw_int(i);
        } catch (int v) {
            if (v == i) ++caught;
        }
    }
    const bool ok = (caught == kIters && first_sp == last_sp);
    std::printf("[WIN-EH-4] iters=%d caught=%d sp_delta=%lld ok=%d\n",
                kIters, caught, static_cast<long long>(last_sp - first_sp), ok ? 1 : 0);
    return ok ? 0 : 1;
}

} // namespace

int main() {
    uint32_t fail_mask = 0;
    if (run_eh3() != 0) fail_mask |= (1u << 2);
    if (run_eh4() != 0) fail_mask |= (1u << 3);
    std::printf("[WIN-CXX-REF] fail_mask=0x%x\n", fail_mask);
    return static_cast<int>(fail_mask);
}
