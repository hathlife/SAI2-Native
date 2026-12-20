#include <stdint.h>

extern int32_t __attribute__((dllimport)) b_add(int32_t x, int32_t y);
extern int32_t __attribute__((dllimport)) b_get_attach_count(void);

static int32_t g_attach_a = 0;

int32_t __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reserved;
    if (reason == 1u) {
        g_attach_a++;
    }
    return 1;
}

__declspec(dllexport) int32_t a_get_attach_count(void) {
    return g_attach_a;
}

__declspec(dllexport) int32_t a_ping_base(int32_t v) {
    return v + 100;
}

__declspec(dllexport) int32_t a_call_b_sum(int32_t x, int32_t y) {
    return b_add(x, y) + b_get_attach_count();
}
