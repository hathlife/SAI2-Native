#include <stdint.h>

extern int32_t __attribute__((dllimport)) a_ping_base(int32_t v);

static int32_t g_attach_b = 0;

int32_t __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reserved;
    if (reason == 1u) {
        g_attach_b++;
    }
    return 1;
}

__declspec(dllexport) int32_t b_get_attach_count(void) {
    return g_attach_b;
}

__declspec(dllexport) int32_t b_add(int32_t x, int32_t y) {
    return a_ping_base(x) + y;
}

__declspec(dllexport) int32_t b_ord2_mul(int32_t v) {
    return v * 7;
}

__declspec(dllexport) int32_t b_ord6_xor(int32_t v) {
    return v ^ 0x5A5A;
}
