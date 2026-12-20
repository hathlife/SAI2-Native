// Native Windows x64 SEH reference carrier (WP1.5: EH-1, EH-2, EH-5).
// Compile with locked LLVM-MinGW UCRT: x86_64-w64-mingw32-clang -O2 -fms-extensions tests/eh_seh_ref.c -o eh_seh_ref.exe

#include <stdint.h>
#include <stdio.h>
#include <windows.h>

static char g_trace[128];
static int g_trace_len = 0;

static void trace_push(char ch) {
    if (g_trace_len < (int)sizeof(g_trace) - 1) {
        g_trace[g_trace_len++] = ch;
        g_trace[g_trace_len] = '\0';
    }
}

// ---------------- EH-1: 3 non-leaf + 1 leaf + nested __finally + target_rva guard ----------------
static void __attribute__((noinline)) eh1_leaf_throw(void) {
    RaiseException(0xE0000001u, 0, 0, NULL);
}

static void __attribute__((noinline)) eh1_inner(void) {
    __try {
        eh1_leaf_throw();
    } __finally {
        trace_push('I');
    }
}

static void __attribute__((noinline)) eh1_mid(void) {
    __try {
        eh1_inner();
    } __finally {
        trace_push('M');
    }
}

static LONG eh1_filter(DWORD code) {
    trace_push('F');
    return (code == 0xE0000001u) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

static int run_eh1(void) {
    g_trace_len = 0;
    g_trace[0] = '\0';
    int caught = 0;
    __try {
        __try {
            __try {
                eh1_mid();
            } __finally {
                trace_push('i'); // Inner finally inside __try MUST fire before __except
            }
        } __except (eh1_filter(GetExceptionCode())) {
            trace_push('E');
            caught = 1;
        }
    } __finally {
        trace_push('O'); // Outer finally enclosing __except MUST fire AFTER __except
    }
    // Expected exact order: F -> I -> M -> i -> E -> O
    const int ok = (caught == 1 && g_trace_len == 6 &&
                    g_trace[0] == 'F' && g_trace[1] == 'I' && g_trace[2] == 'M' &&
                    g_trace[3] == 'i' && g_trace[4] == 'E' && g_trace[5] == 'O');
    printf("[WIN-EH-1] trace=%s caught=%d ok=%d\n", g_trace, caught, ok);
    return ok ? 0 : 1;
}

// ---------------- EH-2: 5-level self-recursion, depth 5 throws, depth 2 catches ----------------
static int g_eh2_caught_depth = -1;

static int __attribute__((noinline)) eh2_rec(int depth) {
    int res = 0;
    __try {
        __try {
            if (depth == 5) {
                RaiseException(0xE0000002u, 0, 0, NULL);
            } else {
                res = eh2_rec(depth + 1);
            }
        } __finally {
            if (AbnormalTermination()) {
                trace_push((char)('0' + depth));
            }
        }
    } __except ((depth == 2 && GetExceptionCode() == 0xE0000002u)
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        g_eh2_caught_depth = depth;
        res = 200 + depth;
    }
    return res;
}

static int run_eh2(void) {
    g_trace_len = 0;
    g_trace[0] = '\0';
    g_eh2_caught_depth = -1;
    const int res = eh2_rec(1);
    // Expected unwind finally trace: 5 -> 4 -> 3 -> 2 (depth 2's inner finally runs before depth 2's __except)
    const int ok = (res == 202 && g_eh2_caught_depth == 2 && g_trace_len == 4 &&
                    g_trace[0] == '5' && g_trace[1] == '4' && g_trace[2] == '3' && g_trace[3] == '2');
    printf("[WIN-EH-2] caught_depth=%d res=%d unwind=%s ok=%d\n", g_eh2_caught_depth, res, g_trace, ok);
    return ok ? 0 : 1;
}

// ---------------- EH-5: Hardware SIGSEGV (0xC0000005) & Integer Divide-by-Zero (0xC0000094) ----------------
static void __attribute__((noinline)) trigger_null_write(volatile int* p) {
    *p = 1;
}

static int __attribute__((noinline)) trigger_div_zero(int a, int b) {
    int q = a;
    __asm__ volatile("cdq; idivl %[d]" : "+a"(q) : [d] "r"(b) : "edx");
    return q;
}

static int run_eh5(void) {
    int av_ok = 0;
    int div_ok = 0;
    volatile int* null_p = NULL;
    __try {
        trigger_null_write(null_p);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        av_ok = 1;
    }
    volatile int zero = 0;
    __try {
        (void)trigger_div_zero(42, zero);
    } __except (GetExceptionCode() == EXCEPTION_INT_DIVIDE_BY_ZERO ? EXCEPTION_EXECUTE_HANDLER
                                                                   : EXCEPTION_CONTINUE_SEARCH) {
        div_ok = 1;
    }
    const int ok = (av_ok == 1 && div_ok == 1);
    printf("[WIN-EH-5] av_ok=%d divzero_ok=%d ok=%d\n", av_ok, div_ok, ok);
    return ok ? 0 : 1;
}

int main(void) {
    uint32_t fail_mask = 0;
    if (run_eh1() != 0) fail_mask |= (1u << 0);
    if (run_eh2() != 0) fail_mask |= (1u << 1);
    if (run_eh5() != 0) fail_mask |= (1u << 4);
    printf("[WIN-SEH-REF] fail_mask=0x%x\n", fail_mask);
    return (int)fail_mask;
}
