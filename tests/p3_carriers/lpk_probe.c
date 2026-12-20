#include <stdint.h>

// Read-only .rdata string pointer table mimicking SAI 2's English UI pointer table.
// Verifies §3.3 #8 invariant: Lifter MUST NOT fold scalar `.rdata` [rip+disp] loads,
// so pre-boot `.lpk` pointer patching takes effect live in recompiled ARM64 code!
static const uint16_t kDefaultTitle0[] = { 'L', 'a', 'y', 'e', 'r', 0 };
static const uint16_t kDefaultTitle1[] = { 'B', 'r', 'u', 's', 'h', 0 };

// Placed in .rdata; exported symbol gives exact RVA of slot [0] for .lpk patching!
__declspec(dllexport) const uint16_t* const g_rdata_ui_table[2] = {
    kDefaultTitle0,
    kDefaultTitle1,
};

int32_t __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reason;
    (void)reserved;
    return 1;
}

// Reads g_rdata_ui_table[idx] from .rdata at runtime and packs first 2 UTF-16LE code units.
__declspec(dllexport) uint32_t lpk_read_first_two_u16(uint32_t idx) {
    const uint16_t* p = g_rdata_ui_table[idx & 1u];
    return ((uint32_t)p[0]) | (((uint32_t)p[1]) << 16);
}
