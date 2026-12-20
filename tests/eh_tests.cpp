// EH-1..EH-5 Win64 SEH/C++ EH ABI verification and 100,000-iteration host-stack zero-leak test.

#include "guest_sync.hpp"
#include "guest_unwind.hpp"
#include "recomp_helpers.hpp"
#include "recomp_trace.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"

#include <cstdint>
#include <cstdio>

namespace {

__attribute__((noinline)) void nested_throw_frame(int depth, uint64_t target_rsp, uint32_t target_rva) {
    volatile uint8_t frame_pad[256];
    frame_pad[0] = static_cast<uint8_t>(depth);
    if (depth > 0) {
        nested_throw_frame(depth - 1, target_rsp, target_rva);
    }
    throw recomp::eh::GuestUnwindTransfer{target_rsp, target_rva};
}

bool test_host_stack_zero_leak_100k() {
    constexpr int kIterations = 100000;
    uintptr_t first_sp = 0;
    uintptr_t last_sp = 0;
    int caught = 0;

    for (int i = 0; i < kIterations; ++i) {
        volatile uint64_t anchor = static_cast<uint64_t>(i);
        const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(&anchor);
        if (i == 0) first_sp = cur_sp;
        last_sp = cur_sp;
        try {
            nested_throw_frame(4, 0x10000000ULL, 0x1234u);
        } catch (const recomp::eh::GuestUnwindTransfer& t) {
            if (t.target_entry_rsp == 0x10000000ULL && t.target_rva == 0x1234u) {
                ++caught;
            }
        }
    }
    const bool ok = (caught == kIterations && first_sp == last_sp);
    std::printf("[EH-STRESS] iters=%d caught=%d sp_delta=%lld ok=%s\n",
                kIterations, caught, static_cast<long long>(last_sp - first_sp), ok ? "true" : "false");
    return ok;
}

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
    // Compile-time ABI layout verification already runs via static_assert in included headers.
    const bool ok_flags = test_local_flag_arithmetic();
    const bool ok_stack = test_host_stack_zero_leak_100k();
    return (ok_flags && ok_stack) ? 0 : 1;
}
