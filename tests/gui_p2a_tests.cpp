// P2A (WP2.1-WP2.4) On-Device & Host Verification Suite.
// Validates:
//   - WP2.1: Nested CreateWindowExW in WM_CREATE, subclassing CallWindowProcW, 4-level
//            priority message pump (coalescing, WM_QUIT, WM_PAINT, WM_TIMER), 2-thread
//            bidirectional A<->B SendMessageW deadlock-free stress test, dwmapi stubs.
//   - WP2.2: Low-39-bit no-TBI top-down & bottom-up CreateDIBSection, bidirectional row-flip
//            sync, SaveDC/RestoreDC, exact 1px Rectangle bounds, BitBlt SRCCOPY/XOR,
//            GetICMProfileW & mscms stubs.
//   - WP2.3: Real Android NDK ASystemFontIterator + AFont_getCollectionIndex TTC preservation,
//            en/ja/zh-cn/zh-tw locale alias resolution, virtual HKLM\...\Fonts registry sync,
//            real SFNT 'head'/'cmap' GetFontData reading, and shared UTF-16 text metrics.
//   - WP2.4: Full B.3.1 IME shadow composition state machine, two-phase ImmGetCompositionStringW
//            (excluding NUL), DefWindowProcW GCS_RESULTSTR -> WM_CHAR loop, SetCaretPos DPI
//            scaling, 256B keyboard state, mouse wheel/dblclick, and dual-mode touch routing.

#include "application_runtime.hpp"
#include "cursor_manager.hpp"
#include "font_registry.hpp"
#include "draw_text_prefix.hpp"
#include "gdi_cpu.hpp"
#include "guest_pointer_dispatch.hpp"
#include "guest_heap.hpp"
#include "guest_vma.hpp"
#include "host_presentation_policy.hpp"
#include "ime_bridge.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "sai2_owned_window_policy.hpp"
#include "sai2_sfl_layout.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"
#include "win32_input_constants.hpp"
#include "win32_shell_constants.hpp"
#include "win32_status.hpp"
#include "win32_window_commands.hpp"
#include "win32_window_styles.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

extern thread_local recomp::CPUContext* t_current_ctx;

namespace {

using namespace recomp::gui;
using namespace recomp::input;
using namespace recomp::win32;

inline constexpr uint32_t kSubclassProbeMessage = kWmApp + 1u;
inline constexpr uint32_t kCrossThreadPingMessage = kWmApp + 0x10u;

// ============================================================================
// WP2.1: User32 Nested Creation, Subclassing, 4-Level Queue, Cross-Thread A<->B
// ============================================================================
namespace wp21 {

uint64_t g_child_class_proc = 0;
uint64_t g_orig_parent_proc = 0;
uint64_t g_nested_child_hwnd = 0;
std::string g_subclass_trace;

int64_t child_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmCreate) {
        WindowManager::instance().set_window_long_ptr_w(hwnd, kGwlpUserData, 0x1234LL);
        return 0;
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

int64_t parent_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmCreate) {
        // Re-enter CreateWindowExW INSIDE WM_CREATE (must NOT deadlock on WindowManager::mu_!)
        g_nested_child_hwnd = WindowManager::instance().create_window_ex_w(
            0, u"P2AChildClass", u"Child", recomp::win32::kWsVisible, 10, 10, 100, 40, hwnd, 0);
        return (g_nested_child_hwnd != 0) ? 0 : -1;
    }
if (msg == kSubclassProbeMessage) {
        g_subclass_trace.push_back('O');
        return static_cast<int64_t>(wp + 10ULL);
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

int64_t subclass_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
if (msg == kSubclassProbeMessage) {
        g_subclass_trace.push_back('S');
        return WindowManager::instance().call_window_proc_w(g_orig_parent_proc, hwnd, msg, wp + 5ULL, lp);
    }
    return WindowManager::instance().call_window_proc_w(g_orig_parent_proc, hwnd, msg, wp, lp);
}

std::atomic<uint64_t> g_hwnd_a{0};
std::atomic<uint64_t> g_hwnd_b{0};
std::atomic<int> g_ping_handled{0};

int64_t cross_thread_wndproc(uint64_t /*hwnd*/, uint32_t msg, uint64_t wp, int64_t /*lp*/) {
if (msg == kCrossThreadPingMessage) {
        g_ping_handled.fetch_add(1, std::memory_order_relaxed);
        return static_cast<int64_t>(wp * 2ULL + 1ULL);
    }
    return 1;
}

bool run() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(1600, 1000, 2.0f);

    std::atomic<int> wakeup_count{0};
    wm.set_present_wakeup_callback([&]() { wakeup_count.fetch_add(1, std::memory_order_relaxed); });

    g_child_class_proc = wm.register_native_wndproc(&child_wndproc);
    const uint64_t parent_proc = wm.register_native_wndproc(&parent_wndproc);
    const uint64_t sub_proc = wm.register_native_wndproc(&subclass_wndproc);

    wm.register_class_w(u"P2AChildClass", g_child_class_proc);
    wm.register_class_w(u"P2AParentClass", parent_proc);

    g_nested_child_hwnd = 0;
    const uint64_t hwnd = wm.create_window_ex_w(0, u"P2AParentClass", u"Main", recomp::win32::kWsVisible, 0, 0, 800, 600, 0, 0);
    bool ok = (hwnd != 0 && g_nested_child_hwnd != 0);
    ok &= (wm.get_window_long_ptr_w(g_nested_child_hwnd, kGwlpUserData) == 0x1234LL);
    ok &= (wakeup_count.load() > 0);

    // Subclassing + CallWindowProcW
    g_subclass_trace.clear();
    g_orig_parent_proc = static_cast<uint64_t>(wm.set_window_long_ptr_w(hwnd, kGwlpWndProc, static_cast<int64_t>(sub_proc)));
    const int64_t sub_res = wm.send_message(hwnd, kSubclassProbeMessage, 7ULL, 0LL);
    ok &= (g_subclass_trace == "SO" && sub_res == 22LL); // (7 + 5) + 10

    // Fair-paint budget & WM_MOUSEMOVE coalescing. A pending unfiltered
    // WM_MOUSEMOVE yields to pending paints before the coalesced mouse/key
    // message, matching the 16ms splitter-drag fairness contract.
    for (int i = 0; i < 10; ++i) {
        wm.post_message_hwnd(hwnd, kWmMouseMove, 0ULL, static_cast<int64_t>(i));
    }
    wm.post_message_hwnd(hwnd, kWmKeyDown, 0x41ULL, 1LL);
    wm.set_timer(hwnd, 42ULL, 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    WinMsg64 m1{}, m2{}, m3{}, m4{}, m5{};
    // Both parent and nested child are visible with needs_paint=true, so both WM_PAINTs must precede WM_TIMER (4a > 4b)
    ok &= wm.fetch_message(&m1, 0, 0, 0, false, true) && m1.message == kWmPaint;
    ok &= wm.fetch_message(&m2, 0, 0, 0, false, true) && m2.message == kWmPaint;
    ok &= wm.fetch_message(&m3, 0, 0, 0, false, true) && m3.message == kWmMouseMove && m3.lParam == 9LL;
    ok &= wm.fetch_message(&m4, 0, 0, 0, false, true) && m4.message == kWmKeyDown && m4.wParam == 0x41ULL;
    ok &= wm.fetch_message(&m5, 0, 0, 0, false, true) && m5.message == kWmTimer && m5.wParam == 42ULL;
    wm.kill_timer(hwnd, 42ULL);

    // dwmapi stubs + DPI metrics
    int32_t dwm_on = 0;
    WinRect dwm_rc{};
    ok &= (hle_DwmIsCompositionEnabled(&dwm_on) == 0 && dwm_on == 1);
    ok &= (hle_DwmGetWindowAttribute(hwnd, 9u, &dwm_rc, sizeof(dwm_rc)) == 0 && dwm_rc.right == 800 && dwm_rc.bottom == 600);
    ok &= (wm.get_dpi() == 192u && wm.get_system_metrics(kSmCxScreen) == 1600);

    // Real 2-thread bidirectional A <-> B SendMessageW stress test (50 rounds, zero deadlock!)
    const uint64_t ct_proc = wm.register_native_wndproc(&cross_thread_wndproc);
    wm.register_class_w(u"P2ACrossClass", ct_proc);
    g_hwnd_a.store(0);
    g_hwnd_b.store(0);
    g_ping_handled.store(0);
    std::atomic<bool> ab_ok{true};

    std::thread ta([&]() {
        const uint64_t ha = wm.create_window_ex_w(0, u"P2ACrossClass", u"A", 0, 0, 0, 100, 100, 0, 0);
        g_hwnd_a.store(ha, std::memory_order_release);
        while (g_hwnd_b.load(std::memory_order_acquire) == 0) std::this_thread::yield();
        const uint64_t hb = g_hwnd_b.load(std::memory_order_acquire);
        for (uint64_t i = 0; i < 50; ++i) {
            const int64_t expected = static_cast<int64_t>(i * 2ULL + 1ULL);
            const int64_t actual = wm.send_message(hb, kCrossThreadPingMessage, i, 0);
            if (actual != expected) {
                std::fprintf(stderr, "[WP2.1-MISMATCH] A->B i=%llu expected=%lld actual=%lld\n",
                             static_cast<unsigned long long>(i),
                             static_cast<long long>(expected), static_cast<long long>(actual));
                ab_ok.store(false);
            }
        }
        // Drain any remaining inbound packets from B while B completes
        auto q = wm.get_or_create_queue(current_guest_tid());
        for (int spin = 0; spin < 200 && g_ping_handled.load() < 100; ++spin) {
            wm.drain_sent_messages(*q);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    std::thread tb([&]() {
        const uint64_t hb = wm.create_window_ex_w(0, u"P2ACrossClass", u"B", 0, 0, 0, 100, 100, 0, 0);
        g_hwnd_b.store(hb, std::memory_order_release);
        while (g_hwnd_a.load(std::memory_order_acquire) == 0) std::this_thread::yield();
        const uint64_t ha = g_hwnd_a.load(std::memory_order_acquire);
        for (uint64_t i = 0; i < 50; ++i) {
            const int64_t expected = static_cast<int64_t>((i + 100ULL) * 2ULL + 1ULL);
            const int64_t actual = wm.send_message(ha, kCrossThreadPingMessage, i + 100ULL, 0);
            if (actual != expected) {
                std::fprintf(stderr, "[WP2.1-MISMATCH] B->A i=%llu expected=%lld actual=%lld\n",
                             static_cast<unsigned long long>(i),
                             static_cast<long long>(expected), static_cast<long long>(actual));
                ab_ok.store(false);
            }
        }
        auto q = wm.get_or_create_queue(current_guest_tid());
        for (int spin = 0; spin < 200 && g_ping_handled.load() < 100; ++spin) {
            wm.drain_sent_messages(*q);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    ta.join();
    tb.join();
    if (!ok) {
        std::fprintf(stderr,
                     "[WP2.1-DETAIL] wake=%d sub_res=%lld trace=%s m1=(0x%x,%lld) "
                     "m2=(0x%x,0x%llx) m3=(0x%x,0x%llx) m4=(0x%x,0x%llx) m5=(0x%x,0x%llx) "
                     "dwm_on=%d dwm_rc=(%d,%d) dpi=%u screen=%d ab=%d pings=%d\n",
                     wakeup_count.load(), static_cast<long long>(sub_res), g_subclass_trace.c_str(),
                     m1.message, static_cast<long long>(m1.lParam),
                     m2.message, static_cast<unsigned long long>(m2.wParam),
                     m3.message, static_cast<long long>(m3.lParam),
                     m4.message, static_cast<unsigned long long>(m4.wParam),
                     m5.message, static_cast<unsigned long long>(m5.wParam),
                     dwm_on, dwm_rc.right, dwm_rc.bottom,
                     wm.get_dpi(), wm.get_system_metrics(kSmCxScreen),
                     ab_ok.load() ? 1 : 0, g_ping_handled.load());
    }
    ok &= (ab_ok.load() && g_ping_handled.load() == 100);

    std::printf("[WP2.1-USER32] nested_create=%d subclass=%s coalesced=%d cross_thread_pings=%d ok=%s\n",
                g_nested_child_hwnd != 0 ? 1 : 0, g_subclass_trace.c_str(),
                (m3.message == kWmMouseMove && m3.lParam == 9LL) ? 1 : 0,
                g_ping_handled.load(), ok ? "true" : "false");
    return ok;
}

} // namespace wp21

// Low-39-bit Guest heap: recycle freed blocks, coalesce neighbors, roll back
// the bump frontier, preserve realloc contents and reject foreign pointers.
bool test_guest_heap_recycling() {
    if (!recomp::mem::init_guest_heap()) return false;
    bool ok = true;
    const size_t large = 150u * 1024u * 1024u;
    const size_t larger = 200u * 1024u * 1024u;
    auto* first = static_cast<uint8_t*>(recomp::mem::hle_malloc(large));
    if (!first) return false;
    first[0] = 0x11;
    first[large - 1] = 0x22;
    recomp::mem::hle_free(first);
    auto* second = static_cast<uint8_t*>(recomp::mem::hle_malloc(larger));
    ok &= (second != nullptr);
    if (second) {
        second[0] = 0x33;
        second[larger - 1] = 0x44;
        recomp::mem::hle_free(second);
    }

    const size_t block = 1024u * 1024u;
    auto* a = static_cast<uint8_t*>(recomp::mem::hle_malloc(block));
    auto* b = static_cast<uint8_t*>(recomp::mem::hle_malloc(block));
    auto* c = static_cast<uint8_t*>(recomp::mem::hle_malloc(block));
    ok &= (a && b && c);
    if (a && b && c) {
        std::memset(a, 0xA1, block);
        std::memset(b, 0xB2, block);
        std::memset(c, 0xC3, block);
        recomp::mem::hle_free(a);
        recomp::mem::hle_free(c);
        recomp::mem::hle_free(b);
        auto* joined = static_cast<uint8_t*>(recomp::mem::hle_malloc(block * 3));
        const size_t stride = static_cast<size_t>(b - a);
        ok &= (joined == a);
        ok &= (joined && joined[0] == 0xA1 && joined[stride] == 0xB2 && joined[stride * 2 + block - 1] == 0xC3);
        recomp::mem::hle_free(joined);
    }

    auto* raw = static_cast<uint8_t*>(recomp::mem::hle_malloc(257));
    ok &= (raw != nullptr);
    if (raw) {
        for (size_t i = 0; i < 257; ++i) raw[i] = static_cast<uint8_t>(i ^ 0x5Au);
        auto* grown = static_cast<uint8_t*>(recomp::mem::hle_realloc(raw, block * 3 + 17));
        ok &= (grown != nullptr);
        if (grown) {
            bool preserved = true;
            for (size_t i = 0; i < 257; ++i) preserved &= (grown[i] == static_cast<uint8_t>(i ^ 0x5Au));
            ok &= preserved;
            auto* shrunk = static_cast<uint8_t*>(recomp::mem::hle_realloc(grown, 128));
            ok &= (shrunk == grown && shrunk[127] == static_cast<uint8_t>(127 ^ 0x5Au));
            recomp::mem::hle_free(shrunk);
        } else {
            recomp::mem::hle_free(raw);
        }
    }

    int foreign = 0;
    ok &= (recomp::mem::hle_realloc(&foreign, 64) == nullptr);
    recomp::mem::hle_free(&foreign);
    auto* dead = static_cast<uint8_t*>(recomp::mem::hle_malloc(64));
    recomp::mem::hle_free(dead);
    ok &= (recomp::mem::hle_realloc(dead, 64) == nullptr);
    auto* dirty = static_cast<uint8_t*>(recomp::mem::hle_malloc(16));
    ok &= (dirty != nullptr);
    if (dirty) {
        std::memset(dirty, 0xAA, 16);
        recomp::mem::hle_free(dirty);
        auto* zeroed = static_cast<uint8_t*>(recomp::mem::hle_calloc(0, 999));
        ok &= (zeroed != nullptr);
        if (zeroed) {
            for (int i = 0; i < 16; ++i) ok &= (zeroed[i] == 0);
            recomp::mem::hle_free(zeroed);
        }
    }

    std::atomic<bool> concurrent_ok{true};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t, &concurrent_ok]() {
            for (int i = 0; i < 200 && concurrent_ok.load(); ++i) {
                const size_t n = static_cast<size_t>((i * 37 + t * 11) % 8192 + 1);
                auto* p = static_cast<uint8_t*>(recomp::mem::hle_malloc(n));
                if (!p) { concurrent_ok = false; break; }
                std::memset(p, static_cast<uint8_t>(t + 1), n);
                if (p[0] != t + 1 || p[n - 1] != t + 1) { concurrent_ok = false; recomp::mem::hle_free(p); break; }
                auto* q = static_cast<uint8_t*>(recomp::mem::hle_realloc(p, n + 193));
                if (!q) { concurrent_ok = false; recomp::mem::hle_free(p); break; }
                if (q[0] != t + 1 || q[n - 1] != t + 1) { concurrent_ok = false; recomp::mem::hle_free(q); break; }
                recomp::mem::hle_free(q);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    ok &= concurrent_ok.load();
    std::printf("[GUEST-HEAP] tail_rollback_coalesce_realloc_guards_concurrent=%s\n", ok ? "true" : "false");
    return ok;
}

// EnableWindow returns TRUE only when the previous state was disabled. A
// disabled WS_CHILD is excluded from hit testing through its parent's state.
std::vector<uint64_t> g_enable_wparams;

int64_t enable_test_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmEnable) g_enable_wparams.push_back(wp);
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool test_enable_window_semantics() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    g_enable_wparams.clear();
    wm.register_class_w(u"EnableSemanticsChild", wm.register_native_wndproc(&enable_test_wndproc));
    const uint64_t parent = wm.create_window_ex_w(
        0, u"EnableSemanticsParent", u"Parent", recomp::win32::kWsVisible, 10, 10, 300, 200, 0, 0, 0);
    const uint64_t child = wm.create_window_ex_w(
        0, u"EnableSemanticsChild", u"Child", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 20, 20, 100, 80, parent, 0, 0);
    bool ok = parent != 0 && child != 0;
    if (!ok) return false;
    const bool initial = wm.is_window_enabled(child);
    const bool disable_return = wm.enable_window(child, false); // was enabled -> FALSE
    const bool after_disable = wm.is_window_enabled(child);
    const bool enable_return = wm.enable_window(child, true); // was disabled -> TRUE
    const bool after_enable = wm.is_window_enabled(child);
    const bool parent_disable_return = wm.enable_window(parent, false);
    const bool parent_enabled = wm.is_window_enabled(parent);
    const bool child_via_disabled_parent = wm.is_window_enabled(child);
    const uint64_t hit = wm.hit_test_window(50, 50);
    const bool parent_enable_return = wm.enable_window(parent, true);
    const bool child_after_parent_enable = wm.is_window_enabled(child);
    ok &= (g_enable_wparams.size() == 2 && g_enable_wparams[0] == 0 && g_enable_wparams[1] == 1);
    ok &= initial && !disable_return && !after_disable && enable_return && after_enable;
    ok &= !parent_disable_return && !parent_enabled && !child_via_disabled_parent && hit == 0;
    ok &= parent_enable_return && child_after_parent_enable;
    const uint64_t overflow = wm.create_window_ex_w(
        0, u"EnableSemanticsOverflow", u"Overflow", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 250, 150, 100, 80, parent, 0, 0);
    bool clip_ok = overflow != 0;
    bool saw_overflow = false;
    for (const auto& visible : wm.get_visible_windows_in_z_order()) {
        if (visible.hwnd != overflow) continue;
        saw_overflow = true;
        clip_ok &= (visible.screen_x == 260 && visible.screen_y == 160 &&
                    visible.w == 100 && visible.h == 80 &&
                    visible.clip_x == 260 && visible.clip_y == 160 &&
                    visible.clip_w == 50 && visible.clip_h == 50);
    }
    clip_ok &= saw_overflow;
    clip_ok &= (wm.hit_test_window(300, 190) == overflow);
    clip_ok &= (wm.hit_test_window(330, 190) != overflow);
    clip_ok &= (wm.hit_test_window(300, 230) != overflow);
    std::printf("[CHILD-CLIP] visible_rect_hit=%s\n", clip_ok ? "true" : "false");
    ok &= clip_ok;
    ok &= wm.destroy_window(parent);
    std::printf("[ENABLE-WINDOW] return_parent_propagation=%s\n", ok ? "true" : "false");
    return ok;
}

// ============================================================================
// Win32 pointer/key-state, zero-size window, hit-testing and DC clip contracts
// ============================================================================
bool test_queue_synchronized_pointer_button_state() {
    auto& wm = WindowManager::instance();
    auto& ime = ImeBridge::instance();
    wm.reset_for_tests();
    ime.reset_for_tests();
    wm.set_desktop_metrics(1280, 720, 1.0f);
    wm.register_class_w(u"ButtonStateQueueClass", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"ButtonStateQueueClass", u"ButtonState", 0, 0, 0, 80, 40, 0, 0);
    bool ok = hwnd != 0;
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    auto down = [&](uint32_t vk) {
        return (static_cast<uint16_t>(ime.get_key_state(vk)) & 0x8000u) != 0;
    };
    struct ButtonCase {
        uint32_t down_msg;
        uint32_t up_msg;
        uint32_t dbl_msg;
        uint32_t nc_down;
        uint32_t nc_up;
        uint32_t nc_dbl;
        uint32_t vk;
    };
    const ButtonCase cases[] = {
        {kWmLButtonDown, kWmLButtonUp, kWmLButtonDblClk, kWmNcLButtonDown, kWmNcLButtonUp, kWmNcLButtonDblClk, 0x01u},
        {kWmRButtonDown, kWmRButtonUp, kWmRButtonDblClk, kWmNcRButtonDown, kWmNcRButtonUp, kWmNcRButtonDblClk, 0x02u},
        {kWmMButtonDown, kWmMButtonUp, kWmMButtonDblClk, kWmNcMButtonDown, kWmNcMButtonUp, kWmNcMButtonDblClk, 0x04u},
    };
    for (const auto& c : cases) {
        // Posting alone must not mutate GetKeyState. Peek without PM_REMOVE
        // also leaves the queue-synchronized state untouched.
        ok &= wm.post_message_hwnd(hwnd, c.down_msg, 1ULL, 0LL);
        ok &= !down(c.vk);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, false) && msg.message == c.down_msg && !down(c.vk);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == c.down_msg && down(c.vk);
        // The release is still invisible until Guest removes WM_*BUTTONUP.
        ok &= wm.post_message_hwnd(hwnd, c.up_msg, 0ULL, 0LL);
        ok &= down(c.vk);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == c.up_msg && !down(c.vk);
        // Double-click and non-client button messages use the same button bits.
        ok &= wm.post_message_hwnd(hwnd, c.dbl_msg, 1ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && down(c.vk);
        ok &= wm.post_message_hwnd(hwnd, c.nc_up, 0ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == c.nc_up && !down(c.vk);
        ok &= wm.post_message_hwnd(hwnd, c.nc_down, 1ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && down(c.vk);
        ok &= wm.post_message_hwnd(hwnd, c.nc_up, 0ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && !down(c.vk);
        ok &= wm.post_message_hwnd(hwnd, c.nc_dbl, 1ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && down(c.vk);
        ok &= wm.post_message_hwnd(hwnd, c.nc_up, 0ULL, 0LL);
        ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && !down(c.vk);
    }
    // DispatchMessage is the second consumption entry point. It must also
    // synchronize the bit for callers that construct/inspect a WinMsg64 directly.
    WinMsg64 direct{};
    direct.hwnd = hwnd;
    direct.message = kWmRButtonDown; // WM_RBUTTONDOWN
    wm.dispatch_message(direct);
    const bool direct_down = down(0x02u);
    direct.message = kWmNcRButtonUp; // WM_NCRBUTTONUP
    wm.dispatch_message(direct);
    const bool direct_up = !down(0x02u);
    ok &= direct_down && direct_up;
    // SFL's own NC button tracker captures the same window before consuming
    // ordinary client mouse moves/up. Any nonzero capture takes that path.
    ok &= nc_mouse_uses_client_delivery(hwnd, false);
    ok &= nc_mouse_uses_client_delivery(hwnd + 4u, false);
    ok &= nc_mouse_uses_client_delivery(0, true);
    ok &= !nc_mouse_uses_client_delivery(0, false);
    // SAI's 160x24 iconic top-level strip still exposes three caption zones.
    ok &= iconic_main_caption_hit(108, 12, 160, 24) == 8;
    ok &= iconic_main_caption_hit(127, 12, 160, 24) == 9;
    ok &= iconic_main_caption_hit(146, 12, 160, 24) == 20;
    ok &= iconic_main_caption_hit(90, 12, 160, 24) == 0;
    ok &= iconic_main_caption_hit(127, 24, 160, 24) == 0;
    using recomp::host::HostPresentationMode;
    ok &= !recomp::host::allows_primary_caption_actions(HostPresentationMode::AndroidFullscreenHud);
    ok &= !recomp::host::allows_primary_caption_drag(HostPresentationMode::AndroidFullscreenHud);
    ok &= recomp::host::allows_primary_caption_actions(HostPresentationMode::NativeWindowed);
    ok &= recomp::host::allows_primary_caption_drag(HostPresentationMode::NativeWindowed);
    using recomp::apps::SflWindowInfoLayout;
    const SflWindowInfoLayout sfl_layout{
        true, 0xc0u,
        recomp::win32::kWsMinimizeBox | recomp::win32::kWsMaximizeBox,
        recomp::win32::kWsMaximize | recomp::win32::kWsMinimize};
    const uint32_t sfl_current =
        recomp::win32::kWsVisible | recomp::win32::kWsMaximize |
        recomp::win32::kWsSysMenu | recomp::win32::kWsMaximizeBox |
        recomp::win32::kWsMinimizeBox;
    const uint32_t sfl_restricted = recomp::apps::apply_sai2_sfl_virtual_style_policy(
        sfl_current, sfl_current, true, true, sfl_layout);
    ok &= sfl_restricted ==
          (recomp::win32::kWsVisible | recomp::win32::kWsMaximize | recomp::win32::kWsSysMenu);
    const uint32_t sfl_unrestricted = recomp::apps::apply_sai2_sfl_virtual_style_policy(
        sfl_current, sfl_current, true, false, sfl_layout);
    ok &= sfl_unrestricted == sfl_current;
    // A decorated child keeps its own caption boxes; only the primary window
    // is subject to the fullscreen-HUD close-only policy.
    ok &= recomp::apps::apply_sai2_sfl_virtual_style_policy(
              sfl_current, sfl_current, false, true, sfl_layout) == sfl_current;
    const SflWindowInfoLayout no_sfl_layout{};
    ok &= recomp::apps::apply_sai2_sfl_virtual_style_policy(
              sfl_current, sfl_current, true, true, no_sfl_layout) == sfl_current;
    const auto saved_presentation = recomp::host::host_presentation_mode();
    recomp::host::set_host_presentation_mode(HostPresentationMode::NativeWindowed);
    ok &= recomp::host::host_presentation_mode() == HostPresentationMode::NativeWindowed;
    recomp::host::set_host_presentation_mode(HostPresentationMode::AndroidFullscreenHud);
    ok &= recomp::host::host_presentation_mode() == HostPresentationMode::AndroidFullscreenHud;
    recomp::host::set_host_presentation_mode(saved_presentation);
    const auto file_rect = recomp::host::sai2_file_browser_default_rect(1696, 1087, 754, 261);
    ok &= file_rect.x == 471 && file_rect.y == 292 && file_rect.width == 754 && file_rect.height == 503;
    const auto options_rect = recomp::host::sai2_centered_default_rect(1696, 1087, 800, 600);
    ok &= options_rect.x == 448 && options_rect.y == 243 &&
          options_rect.width == 800 && options_rect.height == 600;
    const auto new_canvas_rect = recomp::host::sai2_centered_default_rect(1696, 1087, 500, 336);
    ok &= new_canvas_rect.x == 598 && new_canvas_rect.y == 375;
    const auto toolbar_rect = recomp::host::sai2_centered_default_rect(1696, 1087, 252, 1006);
    ok &= toolbar_rect.x == 722 && toolbar_rect.y == 40 &&
          toolbar_rect.width == 252 && toolbar_rect.height == 1006;
    ok &= recomp::host::sai2_centered_default_rect(1696, 1087, 0, 100).width == 0;
    // A move does not change button state.
    ok &= wm.post_message_hwnd(hwnd, kWmLButtonDown, 1ULL, 0LL);
    ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && down(0x01u);
    ok &= wm.post_message_hwnd(hwnd, kWmMouseMove, 1ULL, 0LL);
    ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == kWmMouseMove && down(0x01u);
    ok &= wm.post_message_hwnd(hwnd, kWmLButtonUp, 0ULL, 0LL);
    ok &= wm.fetch_message(&msg, 0, 0, 0, false, true) && !down(0x01u);
    ime.reset_for_tests();
    wm.reset_for_tests();
    std::printf("[POINTER-KEYSTATE] peek_remove_nc_dispatch_sync=%s\n", ok ? "true" : "false");
    return ok;
}

bool test_cancel_mode_and_syscommand_defaults() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"CancelModeDefaultClass", u"CancelMode", 0, 10, 20, 100, 80, 0);
    bool ok = hwnd != 0 && wm.set_capture(hwnd) == 0 && wm.get_capture() == hwnd;
    WinMsg64 msg{};
    ok &= wm.post_message_hwnd(hwnd, kWmCancelMode, 0ULL, 0LL);
    ok &= wm.fetch_message(&msg, hwnd, kWmCancelMode, kWmCancelMode, false, true) &&
          msg.message == kWmCancelMode;
    wm.dispatch_message(msg);
    ok &= wm.get_capture() == 0; // DefWindowProc cancels the Guest capture.

    // SC_MOVE is not a close command.
    ok &= wm.post_message_hwnd(hwnd, kWmSysCommand, kScMove, 0LL);
    ok &= wm.fetch_message(&msg, hwnd, kWmSysCommand, kWmSysCommand, false, true);
    wm.dispatch_message(msg);
    WinRect r{};
    ok &= wm.get_window_rect(hwnd, &r);

    // DefWindowProc translates SC_CLOSE into WM_CLOSE (which destroys a
    // default-proc window), just like real USER32.
    ok &= wm.post_message_hwnd(hwnd, kWmSysCommand, static_cast<uint64_t>(kScClose), 0LL);
    ok &= wm.fetch_message(&msg, hwnd, kWmSysCommand, kWmSysCommand, false, true) &&
          msg.message == kWmSysCommand && msg.wParam == kScClose;
    wm.dispatch_message(msg);
    ok &= !wm.get_window_rect(hwnd, &r);
    wm.reset_for_tests();
    std::printf("[USER32-CLOSE] cancel_mode_releases_capture_sc_close_destroys=%s\n", ok ? "true" : "false");
    return ok;
}

uint64_t g_placement_size_state = UINT64_MAX;

int64_t placement_recording_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmSize) g_placement_size_state = wp;
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

int64_t placement_inset_frame_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmNcCalcSize && wp != 0) {
        struct Params {
            WinRect rgrc[3];
            uint64_t lppos;
        };
        auto* params = reinterpret_cast<Params*>(static_cast<uintptr_t>(lp));
        params->rgrc[0].left += 4;
        params->rgrc[0].right -= 4;
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool test_window_placement_state() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);
    wm.register_class_w(u"PlacementChildClass", wm.register_native_wndproc(&placement_recording_wndproc));
    const uint64_t root = wm.create_window_ex_w(
        0, u"PlacementRootClass", u"Root", 0, 30, 40, 500, 400, 0);
    const uint64_t child = wm.create_window_ex_w(
        0, u"PlacementChildClass", u"Document", 0x460f9820u, 10, 20, 100, 80, root);
    bool ok = root != 0 && child != 0;
    wm.set_host_primary_window(root);
    ok &= wm.is_host_primary_window(root) && !wm.is_host_primary_window(child);
    uint32_t show = 0;
    WinRect normal{}, rect{};
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1 &&
          normal.left == 40 && normal.top == 60 && normal.right == 140 && normal.bottom == 140;

    // SW_SHOWMAXIMIZED fills the parent's client area and retains the normal
    // rectangle separately from the maximized bounds.
    g_placement_size_state = UINT64_MAX;
    ok &= !wm.show_window(child, kSwShowMaximized); // ShowWindow returns the previous visibility.
    ok &= g_placement_size_state == kSizeMaximized;
    const uint32_t max_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle));
    ok &= (max_style & recomp::win32::kWsMaximize) != 0;
    ok &= wm.get_window_rect_local(child, &rect) && rect.left == 0 && rect.top == 0 &&
          rect.right == 500 && rect.bottom == 400;
    ok &= wm.get_window_placement(child, &show, &normal) && show == 3 &&
          normal.left == 40 && normal.top == 60 && normal.right == 140 && normal.bottom == 140;
    // SW_SHOW and SW_SHOWNA are visibility-only commands: they must preserve
    // an existing maximized state.
    ok &= wm.show_window(child, kSwShow) && wm.show_window(child, kSwShowNA);
    ok &= (static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle)) & recomp::win32::kWsMaximize) != 0;
    ok &= wm.get_window_rect_local(child, &rect) && rect.left == 0 && rect.top == 0 &&
          rect.right == 500 && rect.bottom == 400;
    ok &= wm.get_window_placement(child, &show, &normal) && show == 3;

    // SW_RESTORE returns to the saved normal rectangle and clears both state bits.
    g_placement_size_state = UINT64_MAX;
    ok &= wm.show_window(child, kSwRestore);
    ok &= g_placement_size_state == kSizeRestored;
    const uint32_t restored_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle));
    ok &= (restored_style & 0x21000000u) == 0;
    ok &= wm.get_window_rect_local(child, &rect) && rect.left == 10 && rect.top == 20 &&
          rect.right == 110 && rect.bottom == 100;
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1;

    // Normal move/resize operations refresh the window placement's saved
    // normal rectangle, including asynchronous caption dragging.
    ok &= wm.move_window(child, 20, 30, 120, 90, false);
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1 &&
          normal.left == 50 && normal.top == 70 && normal.right == 170 && normal.bottom == 160;
    ok &= wm.set_window_pos(child, 22, 31, 110, 70, 0);
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1 &&
          normal.left == 52 && normal.top == 71 && normal.right == 162 && normal.bottom == 141;
    ok &= wm.move_window_async(child, 26, 34);
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1 &&
          normal.left == 56 && normal.top == 74 && normal.right == 166 && normal.bottom == 144;
    ok &= wm.move_window(child, 10, 20, 100, 80, false);

    // SFL clears WS_MAXIMIZE directly through SetWindowLong before repositioning
    // the restored document. The cached placement state must follow that edit.
    ok &= wm.show_window(child, kSwShowMaximized);
    const uint32_t zoomed_style = static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle));
    ok &= (zoomed_style & recomp::win32::kWsMaximize) != 0;
    wm.set_window_long_ptr_w(child, kGwlStyle, static_cast<int64_t>(zoomed_style & ~recomp::win32::kWsMaximize));
    ok &= wm.get_window_placement(child, &show, &normal) && show == 1 &&
          normal.left == 40 && normal.top == 60 && normal.right == 140 && normal.bottom == 140;
    ok &= wm.move_window(child, 10, 20, 100, 80, false);

    // Default SC_MAXIMIZE / SC_RESTORE / SC_MINIMIZE handling follows the same
    // placement state machine used by the caption buttons.
    g_placement_size_state = UINT64_MAX;
    ok &= wm.def_window_proc_w(child, kWmSysCommand, kScMaximize, 0) == 0;
    ok &= g_placement_size_state == kSizeMaximized;
    ok &= (static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle)) & recomp::win32::kWsMaximize) != 0;
    ok &= wm.get_window_rect_local(child, &rect) && rect.right == 500 && rect.bottom == 400;
    g_placement_size_state = UINT64_MAX;
    ok &= wm.def_window_proc_w(child, kWmSysCommand, kScRestore, 0) == 0;
    ok &= g_placement_size_state == kSizeRestored;
    ok &= (static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle)) & 0x21000000u) == 0;
    ok &= wm.get_window_rect_local(child, &rect) && rect.left == 10 && rect.top == 20 &&
          rect.right == 110 && rect.bottom == 100;
    g_placement_size_state = UINT64_MAX;
    ok &= wm.def_window_proc_w(child, kWmSysCommand, kScMinimize, 0) == 0;
    ok &= g_placement_size_state == kSizeMinimized;
    ok &= (static_cast<uint32_t>(wm.get_window_long_ptr_w(child, kGwlStyle)) & recomp::win32::kWsMinimize) != 0;
    ok &= wm.get_window_placement(child, &show, &normal) && show == 2;
    g_placement_size_state = UINT64_MAX;
    ok &= wm.def_window_proc_w(child, kWmSysCommand, kScRestore, 0) == 0;
    ok &= g_placement_size_state == kSizeRestored;
    ok &= wm.get_window_rect_local(child, &rect) && rect.left == 10 && rect.top == 20 &&
          rect.right == 110 && rect.bottom == 100;

    // A maximized top-level SFL frame moves its horizontal resize inset outside
    // the monitor (native Windows behavior), while the child above still fills
    // its parent exactly. Restore returns to the saved normal rectangle.
    wm.register_class_w(u"PlacementFrameClass", wm.register_native_wndproc(&placement_inset_frame_wndproc));
    const uint64_t framed = wm.create_window_ex_w(
        0, u"PlacementFrameClass", u"Framed", 0, 30, 40, 500, 400, 0);
    ok &= framed != 0 && !wm.show_window(framed, kSwShowMaximized);
    ok &= wm.get_window_rect_local(framed, &rect) && rect.left == -4 && rect.top == 0 &&
          rect.right == 804 && rect.bottom == 600;
    ok &= wm.show_window(framed, kSwRestore);
    ok &= wm.get_window_rect_local(framed, &rect) && rect.left == 30 && rect.top == 40 &&
          rect.right == 530 && rect.bottom == 440;

    wm.destroy_window(root);
    wm.reset_for_tests();
    std::printf("[WINDOW-PLACEMENT] maximize_restore_minimize_normal_rect=%s\n", ok ? "true" : "false");
    return ok;
}

int32_t g_create_cx = -1;
int32_t g_create_cy = -1;

int64_t create_struct_probe_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmNcCreate && lp != 0) {
        const auto* raw = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(lp));
        std::memcpy(&g_create_cx, raw + 0x24, sizeof(g_create_cx));
        std::memcpy(&g_create_cy, raw + 0x20, sizeof(g_create_cy));
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool test_zero_size_window_contracts() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& gdi = GdiManager::instance();
    wm.reset_for_tests();
    gdi.reset_for_tests();
    wm.set_desktop_metrics(1600, 1000, 1.0f);
    wm.register_class_w(u"ZeroCreateProbe", wm.register_native_wndproc(&create_struct_probe_wndproc));
    wm.register_class_w(u"ZeroPlainClass", kHleDefWindowProcRip);

    // Explicit zero plus an unrelated top-level style (tooltip-like) must stay 0x0.
    g_create_cx = g_create_cy = -1;
    const uint64_t zero = wm.create_window_ex_w(
        0, u"ZeroCreateProbe", u"TooltipEmpty", 0x80002000u, 11, 22, 0, 0, 0);
    bool ok = zero != 0 && g_create_cx == 0 && g_create_cy == 0;
    WinRect wr{}, cr{}, cb{};
    ok &= wm.get_window_rect(zero, &wr) && wr.left == 11 && wr.top == 22 && wr.right == 11 && wr.bottom == 22;
    ok &= wm.get_client_rect(zero, &cr) && cr.left == 0 && cr.top == 0 && cr.right == 0 && cr.bottom == 0;
    ok &= wm.get_client_bounds(zero, &cb) && cb.left == 0 && cb.top == 0 && cb.right == 0 && cb.bottom == 0;
    ok &= gdi.find_window_surface(zero) == nullptr;

    // DC/BeginPaint on an empty window must not create a 1x1 or desktop DIB.
    const uint64_t zdc = gdi.get_dc(zero);
    ok &= zdc != 0 && gdi.find_window_surface(zero) == nullptr;
    PaintStruct64 ps{};
    const uint64_t pdc = gdi.begin_paint(zero, &ps);
    ok &= pdc != 0 && ps.hdc == pdc && ps.rcPaint.left == 0 && ps.rcPaint.top == 0 &&
          ps.rcPaint.right == 0 && ps.rcPaint.bottom == 0 && gdi.find_window_surface(zero) == nullptr;
    ok &= gdi.end_paint(zero, &ps);
    if (zdc) gdi.release_dc(zero, zdc);

    // Growing to a real size allocates a matching surface; shrinking back to
    // zero releases it and restores empty client geometry.
    ok &= wm.set_window_pos(zero, 15, 16, 80, 60, 0);
    ok &= wm.get_client_rect(zero, &cr) && cr.right == 80 && cr.bottom == 60;
    const uint64_t sized_dc = gdi.get_dc(zero);
    auto sized_surface = gdi.find_window_surface(zero);
    ok &= sized_dc != 0 && sized_surface && sized_surface->width == 80 && sized_surface->height == 60;
    if (sized_dc) gdi.release_dc(zero, sized_dc);
    ok &= wm.set_window_pos(zero, 15, 16, 0, 0, 0);
    ok &= gdi.find_window_surface(zero) == nullptr;
    ok &= wm.get_client_rect(zero, &cr) && cr.right == 0 && cr.bottom == 0;
    const uint64_t shrunk_dc = gdi.get_dc(zero);
    ok &= gdi.find_window_surface(zero) == nullptr;
    if (shrunk_dc) gdi.release_dc(zero, shrunk_dc);
    bool zero_composited = false;
    for (const auto& snap : wm.get_visible_windows_in_z_order()) zero_composited |= (snap.hwnd == zero);
    ok &= !zero_composited;

    // Only CW_USEDEFAULT selects desktop dimensions, including in CREATESTRUCTW.
    g_create_cx = g_create_cy = -1;
    const uint64_t dflt = wm.create_window_ex_w(
        0, u"ZeroCreateProbe", u"DefaultSized", 0, kCwUsedDefault, kCwUsedDefault,
        kCwUsedDefault, kCwUsedDefault, 0);
    ok &= dflt != 0 && g_create_cx == 1600 && g_create_cy == 1000;
    ok &= wm.get_window_rect(dflt, &wr) && wr.left == 0 && wr.top == 0 && wr.right == 1600 && wr.bottom == 1000;
    ok &= wm.get_client_rect(dflt, &cr) && cr.right == 1600 && cr.bottom == 1000;
    wm.destroy_window(zero);
    wm.destroy_window(dflt);
    gdi.reset_for_tests();
    wm.reset_for_tests();
    std::printf("[ZERO-WINDOW] explicit_0x0_keep_client_dc_no_dib_cw_default=%s\n", ok ? "true" : "false");
    return ok;
}

int64_t surface_generation_probe_wndproc(uint64_t hwnd, uint32_t msg, uint64_t /*wp*/, int64_t /*lp*/) {
    if (msg == kWmNcCreate) return 1;
    return WindowManager::instance().def_window_proc_w(hwnd, msg, 0, 0);
}

bool test_surface_geometry_generation() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& gdi = GdiManager::instance();
    wm.reset_for_tests();
    gdi.reset_for_tests();
    wm.set_desktop_metrics(1600, 1000, 1.0f);
    wm.register_class_w(u"SurfaceGenerationProbe", wm.register_native_wndproc(&surface_generation_probe_wndproc));
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"SurfaceGenerationProbe", u"SurfaceGeneration", 0x90000000u, 20, 30, 100, 80, 0);
    bool ok = hwnd != 0;
    WinMsg64 queued{};
    while (wm.fetch_message(&queued, 0, 0, 0, false, true)) {}

    auto snap_generation = [&]() {
        for (const auto& snap : wm.get_visible_windows_in_z_order()) {
            if (snap.hwnd == hwnd) return snap.geometry_generation;
        }
        return uint64_t{0};
    };
    const uint64_t gen0 = snap_generation();
    const uint64_t dc0 = gdi.get_dc(hwnd);
    auto surface0 = gdi.find_window_surface(hwnd);
    ok &= gen0 != 0 && dc0 != 0 && surface0 && surface0->width == 100 && surface0->height == 80;
    ok &= surface0 && surface0->geometry_generation == gen0 && !surface0->has_pixels;
    const uint64_t red_brush = gdi.create_solid_brush(0x000000FFu);
    ok &= surface0 && red_brush != 0 && gdi.fill_rect(dc0, WinRect{0, 0, 100, 80}, red_brush);
    ok &= gdi.release_dc(hwnd, dc0);
    ok &= surface0 && surface0->has_pixels;

    // A resize must make the old bitmap stale immediately. WM_NCPAINT via
    // GetWindowDC draws the frame/scrollbars without publishing an unpainted
    // client surface; only client painting marks has_pixels = true.
    ok &= wm.move_window(hwnd, 20, 30, 140, 90, true);
    const uint64_t gen1 = snap_generation();
    ok &= gen1 > gen0 && surface0 && surface0->geometry_generation == gen0;
    const uint64_t nc_dc = gdi.get_window_dc(hwnd);
    auto surface1_nc = gdi.find_window_surface(hwnd);
    ok &= nc_dc != 0 && surface1_nc && surface1_nc != surface0;
    ok &= gdi.fill_rect(nc_dc, WinRect{0, 0, 140, 4}, red_brush);
    ok &= gdi.release_dc(hwnd, nc_dc);
    ok &= surface1_nc && !surface1_nc->has_pixels;

    PaintStruct64 ps{};
    const uint64_t paint_dc = gdi.begin_paint(hwnd, &ps);
    auto surface1 = gdi.find_window_surface(hwnd);
    ok &= surface1 && surface1 == surface1_nc && surface1->width == 140 && surface1->height == 90;
    ok &= surface1 && surface1->geometry_generation == gen1 && !surface1->has_pixels;
    if (surface1) {
        const auto pixel = [&](int32_t x, int32_t y) {
            return *reinterpret_cast<const uint32_t*>(
                surface1->topdown_pixels() + static_cast<size_t>(y) * surface1->stride_bytes +
                static_cast<size_t>(x) * 4u);
        };
        // Resized Guest surfaces start clean (COLOR_BTNFACE) in the client
        // interior with no stale pixels copied forward from the previous layout.
        ok &= pixel(70, 45) == 0xFFF0F0F0u;
        ok &= pixel(139, 89) == 0xFFF0F0F0u;
    } else {
        ok = false;
    }
    ok &= surface1 && gdi.fill_rect(paint_dc, WinRect{0, 0, 140, 90}, 0x35000002ULL);
    ok &= surface1 && surface1->has_pixels;

    // Before EndPaint, the committed surface still points to the last fully
    // painted surface0; after EndPaint it atomically promotes to surface1.
    ok &= gdi.find_committed_window_surface(hwnd) == surface0;
    ok &= gdi.end_paint(hwnd, &ps);
    ok &= gdi.find_committed_window_surface(hwnd) == surface1;

    // Dequeue-time ScreenToClient: post a mouse move at screen (150, 80) while
    // hwnd is at (20, 30), move hwnd to (100, 30) before dequeue, and verify
    // fetch_message recomputes lParam relative to the live origin (50, 50).
    ok &= wm.post_client_mouse_message(hwnd, kWmMouseMove, 1ULL, 150, 80);
    ok &= wm.move_window(hwnd, 100, 30, 140, 90, false);
    WinMsg64 moved_msg{};
    ok &= wm.fetch_message(&moved_msg, hwnd, kWmMouseMove, kWmMouseMove, false, true);
    const int32_t moved_lx = static_cast<int16_t>(static_cast<uint16_t>(moved_msg.lParam & 0xFFFF));
    const int32_t moved_ly = static_cast<int16_t>(static_cast<uint16_t>((moved_msg.lParam >> 16) & 0xFFFF));
    ok &= moved_msg.pt_x == 150 && moved_msg.pt_y == 80 && moved_lx == 50 && moved_ly == 50;

    // Atomic DeferWindowPos batch + RedrawWindow(RDW_UPDATENOW | RDW_ALLCHILDREN)
    const uint64_t child = wm.create_window_ex_w(
        0, u"SurfaceGenerationProbe", u"Child", (recomp::win32::kWsChild | recomp::win32::kWsVisible) /*WS_CHILD|WS_VISIBLE*/, 0, 0, 50, 40, hwnd);
    ok &= child != 0;
    std::vector<WindowManager::DeferredWindowPosItem> batch{
        {hwnd, 20, 30, 180, 110, 0x0004u /*SWP_NOZORDER*/},
        {child, 10, 10, 80, 60, 0x0004u /*SWP_NOZORDER*/},
    };
    ok &= wm.apply_deferred_window_pos(batch);
    WinRect child_rc{};
    ok &= wm.get_window_rect_local(child, &child_rc) &&
          child_rc.left == 10 && child_rc.top == 10 &&
          (child_rc.right - child_rc.left) == 80 && (child_rc.bottom - child_rc.top) == 60;
    ok &= wm.redraw_window(hwnd, nullptr, 0x0180u /*RDW_UPDATENOW|RDW_ALLCHILDREN*/);

    // WM_PAINT fairness budget + batch present: continuous WM_MOUSEMOVE must
    // not starve pending dirty windows, and compositor wakeups coalesce until
    // the whole paint batch finishes draining.
    int wakeup_count = 0;
    wm.set_present_wakeup_callback([&]() { ++wakeup_count; });
    wm.invalidate_rect(hwnd, nullptr);
    wm.invalidate_rect(child, nullptr);
    wakeup_count = 0;
    ok &= wm.post_client_mouse_message(hwnd, kWmMouseMove, 1ULL, 160, 85);
    WinMsg64 fair_msg0{};
    ok &= wm.fetch_message(&fair_msg0, 0, 0, 0, false, true);
    ok &= fair_msg0.message == kWmPaint;
    wm.notify_compositor();
    ok &= wakeup_count == 0;
    WinMsg64 fair_msg1{};
    ok &= wm.fetch_message(&fair_msg1, 0, 0, 0, false, true);
    ok &= fair_msg1.message == kWmPaint && fair_msg1.hwnd != fair_msg0.hwnd;
    wm.notify_compositor();
    ok &= wakeup_count == 0;
    WinMsg64 next_move{};
    ok &= wm.fetch_message(&next_move, 0, 0, 0, false, true);
    ok &= next_move.message == kWmMouseMove && next_move.hwnd == hwnd;
    ok &= wakeup_count == 1;
    wm.set_present_wakeup_callback(nullptr);

    wm.destroy_window(child);
    wm.destroy_window(hwnd);
    gdi.reset_for_tests();
    wm.reset_for_tests();
    std::printf("[SURFACE-GEN] old_invalidated_on_resize=true fresh_surface_for_new_generation=true=%s\n",
                ok ? "true" : "false");
    return ok;
}

struct TestNcCalcSizeParams {
    WinRect rgrc[3];
    uint64_t lppos;
};

struct MoveCapture {
    uint64_t hwnd = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t count = 0;
};
MoveCapture g_move_capture;

struct SizeCapture {
    uint64_t hwnd = 0;
    int32_t cx = 0;
    int32_t cy = 0;
    int32_t count = 0;
};
SizeCapture g_size_capture;

struct ParentNotifyCapture {
    uint64_t parent = 0;
    uint64_t child = 0;
    uint32_t event = 0;
    uint32_t id = 0;
    int32_t count = 0;
};
ParentNotifyCapture g_parent_notify;

int64_t inset_client_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmMove) {
        g_move_capture.hwnd = hwnd;
        g_move_capture.x = static_cast<int16_t>(static_cast<uint16_t>(lp & 0xFFFF));
        g_move_capture.y = static_cast<int16_t>(static_cast<uint16_t>((lp >> 16) & 0xFFFF));
        ++g_move_capture.count;
    }
    if (msg == kWmSize) {
        g_size_capture.hwnd = hwnd;
        g_size_capture.cx = static_cast<int32_t>(static_cast<uint16_t>(lp & 0xFFFF));
        g_size_capture.cy = static_cast<int32_t>(static_cast<uint16_t>((lp >> 16) & 0xFFFF));
        ++g_size_capture.count;
    }
    if (msg == kWmParentNotify) {
        g_parent_notify.parent = hwnd;
        g_parent_notify.child = static_cast<uint64_t>(lp);
        g_parent_notify.event = static_cast<uint32_t>(wp & 0xFFFFu);
        g_parent_notify.id = static_cast<uint32_t>((wp >> 16) & 0xFFFFu);
        ++g_parent_notify.count;
    }
    if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
        auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
        params->rgrc[0].left += 10;
        params->rgrc[0].top += 20;
        params->rgrc[0].right -= 8;
        params->rgrc[0].bottom -= 6;
        return 0;
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

int64_t gdi_clip_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
        auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
        params->rgrc[0].left += 8;
        params->rgrc[0].top += 6;
        params->rgrc[0].right -= 5;
        params->rgrc[0].bottom -= 4;
        return 0;
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool test_hit_testing_and_screen_rect_contracts() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);
    wm.register_class_w(u"ContractInsetParent", wm.register_native_wndproc(&inset_client_wndproc));
    wm.register_class_w(u"ContractPlainChild", kHleDefWindowProcRip);
    const uint64_t parent = wm.create_window_ex_w(
        0, u"ContractInsetParent", u"Parent", recomp::win32::kWsVisible, 100, 100, 300, 200, 0);
    WinRect cb{};
    bool ok = parent != 0 && wm.get_client_bounds(parent, &cb) &&
              cb.left == 10 && cb.top == 20 && cb.right == 292 && cb.bottom == 194;
    // Screen origin: parent(100,100) + client inset(10,20) + child(20,30).
    const uint64_t child = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"Child", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 20, 30, 80, 60, parent);
    const uint64_t grandchild = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"Grandchild", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 5, 5, 20, 20, child);
    WinRect r{}, local{};
    ok &= child != 0 && grandchild != 0;
    ok &= wm.get_window_rect(child, &r) && r.left == 130 && r.top == 150 && r.right == 210 && r.bottom == 210;
    ok &= wm.get_window_rect_local(child, &local) && local.left == 20 && local.top == 30 &&
          local.right == 100 && local.bottom == 90;
    ok &= wm.get_window_rect(grandchild, &r) && r.left == 135 && r.top == 155 && r.right == 155 && r.bottom == 175;
    int32_t sx = 0, sy = 0, cx = 0, cy = 0;
    ok &= wm.client_to_screen_coords(grandchild, 1, 1, &sx, &sy) && sx == 136 && sy == 156;
    ok &= wm.screen_to_client_coords(grandchild, 136, 156, &cx, &cy) && cx == 1 && cy == 1;
    ok &= wm.client_to_screen_coords(parent, 25, 35, &sx, &sy) && sx == 135 && sy == 155;

    // ChildWindowFromPointEx checks only direct children and honors each flag.
    ok &= wm.child_window_from_point_ex(parent, 25, 35, kCwpAll) == child; // not grandchild
    ok &= wm.child_window_from_point_ex(parent, 60, 60, kCwpAll) == child;
    // Inside the parent client area with no eligible child, Win32 returns the
    // parent itself; NULL is reserved for points outside the client area.
    ok &= wm.child_window_from_point_ex(parent, 1, 1, kCwpAll) == parent;
    ok &= wm.child_window_from_point_ex(parent, -1, 0, kCwpAll) == 0;
    ok &= wm.child_window_from_point_ex(parent, 282, 0, kCwpAll) == 0;
    ok &= wm.child_window_from_point_ex(parent, 0, 174, kCwpAll) == 0;
    const uint64_t hidden_child = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"HiddenChild", recomp::win32::kWsChild, 120, 30, 60, 60, parent);
    ok &= wm.child_window_from_point_ex(parent, 130, 40, kCwpAll) == hidden_child;
    ok &= wm.child_window_from_point_ex(parent, 130, 40, kCwpSkipInvisible) == parent;
    const uint64_t disabled_child = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"DisabledChild", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 120, 100, 60, 60, parent);
    // EnableWindow returns the previous enabled state: disabling an enabled
    // child therefore returns FALSE even though the state change succeeded.
    ok &= !wm.enable_window(disabled_child, false);
    ok &= wm.child_window_from_point_ex(parent, 130, 110, kCwpAll) == disabled_child;
    ok &= wm.child_window_from_point_ex(parent, 130, 110, kCwpSkipDisabled) == parent;
    const uint64_t transparent_child = wm.create_window_ex_w(
        recomp::win32::kWsExTransparent, u"ContractPlainChild", u"TransparentChild",
        (recomp::win32::kWsChild | recomp::win32::kWsVisible), 200, 120, 60, 40, parent);
    ok &= wm.child_window_from_point_ex(parent, 210, 130, kCwpAll) == transparent_child;
    ok &= wm.child_window_from_point_ex(parent, 210, 130, kCwpSkipTransparent) == parent;
    // A zero-sized visible sibling is never returned.
    const uint64_t empty_child = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"EmptyChild", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 0, 0, 0, 0, parent);
    ok &= wm.child_window_from_point_ex(parent, 0, 0, kCwpAll) == parent;

    // Child creation sends WM_PARENTNOTIFY with the child HWND in lParam and
    // WM_CREATE|menu-id in wParam. This is how SFL registers document viewers.
    g_parent_notify = {};
    const uint64_t notify_child = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"NotifyChild", recomp::win32::kWsChild, 10, 10, 20, 20, parent, 0, 0x1234);
    const bool create_notify_ok = notify_child != 0 && g_parent_notify.parent == parent &&
                                  g_parent_notify.child == notify_child &&
                                  g_parent_notify.event == 1u && g_parent_notify.id == 0x1234u &&
                                  g_parent_notify.count == 1;
    g_parent_notify = {};
    const uint64_t notify_suppressed = wm.create_window_ex_w(
        recomp::win32::kWsExNoParentNotify, u"ContractPlainChild", u"NotifySuppressed",
        recomp::win32::kWsChild, 10, 10, 20, 20, parent, 0, 0x2345);
    const bool notify_suppressed_ok = notify_suppressed != 0 && g_parent_notify.count == 0;
    g_parent_notify = {};
    const bool destroy_notify_ok = wm.destroy_window(notify_child) &&
                                   g_parent_notify.parent == parent &&
                                   g_parent_notify.child == notify_child &&
                                   g_parent_notify.event == 2u && g_parent_notify.id == 0x1234u &&
                                   g_parent_notify.count == 1;
    g_parent_notify = {};
    wm.destroy_window(notify_suppressed);
    const bool suppressed_destroy_ok = g_parent_notify.count == 0;
    // Owned popups use WS_POPUP without WS_CHILD and are not child notifications.
    g_parent_notify = {};
    const uint64_t owned_popup = wm.create_window_ex_w(
        0, u"ContractPlainChild", u"OwnedPopup", recomp::win32::kWsPopup, 10, 10, 20, 20, parent, 0, 0x3456);
    const bool popup_create_suppressed = owned_popup != 0 && g_parent_notify.count == 0;
    g_parent_notify = {};
    wm.destroy_window(owned_popup);
    const bool popup_destroy_suppressed = g_parent_notify.count == 0;
    ok &= create_notify_ok && notify_suppressed_ok && destroy_notify_ok &&
          suppressed_destroy_ok && popup_create_suppressed && popup_destroy_suppressed;

    // WindowFromPoint ignores capture, returns the true deepest topmost child,
    // and reports visible disabled windows. hit_test_window still honors capture.
    ok &= wm.window_from_point(140, 160) == grandchild;
    ok &= wm.set_capture(empty_child) == 0;
    ok &= wm.window_from_point(140, 160) == grandchild;
    ok &= wm.hit_test_window(140, 160) == empty_child;
    wm.release_capture();
    ok &= wm.window_from_point(240, 230) == disabled_child;
    ok &= wm.hit_test_window(240, 230) == parent;
    // Zero-sized windows are absent from snapshots and therefore never composited.
    bool saw_empty = false;
    for (const auto& snap : wm.get_visible_windows_in_z_order()) saw_empty |= (snap.hwnd == empty_child);
    ok &= !saw_empty;

    // Owned top-level dialogs use WS_POPUP without WS_CHILD, so they take the
    // top-level clamp just like unowned windows. Narrow/short windows stay
    // wholly on-screen and never violate std::clamp's lo <= hi precondition.
    int32_t cap_x = 5000, cap_y = -5000;
    clamp_top_level_caption_position(800, 600, 1696, 1087, cap_x, cap_y);
    ok &= cap_x == 1600 && cap_y == 0;
    cap_x = -5000;
    cap_y = 5000;
    clamp_top_level_caption_position(800, 600, 1696, 1087, cap_x, cap_y);
    ok &= cap_x == -704 && cap_y == 1055;
    cap_x = -200;
    cap_y = 5000;
    clamp_top_level_caption_position(40, 20, 1696, 1087, cap_x, cap_y);
    ok &= cap_x == 0 && cap_y == 1067;
    cap_x = 5000;
    clamp_top_level_caption_position(40, 20, 1696, 1087, cap_x, cap_y);
    ok &= cap_x == 1656;
    constexpr uint32_t kOwnedPopupStyle = 0x820c81a8u;
    ok &= (kOwnedPopupStyle & recomp::win32::kWsChild) == 0;

    // WM_MOVE reports the upper-left corner of the CLIENT area. For this SFL-
    // style top-level window the client origin is outer + (10,20).
    g_move_capture = {};
    ok &= wm.set_window_pos(parent, 120, 140, 300, 200, 0);
    ok &= g_move_capture.hwnd == parent && g_move_capture.x == 130 && g_move_capture.y == 160;
    g_move_capture = {};
    ok &= wm.move_window(parent, 130, 150, 300, 200, false);
    ok &= g_move_capture.hwnd == parent && g_move_capture.x == 140 && g_move_capture.y == 170;
    g_move_capture = {};
    ok &= wm.move_window_async(parent, 110, 130);
    WinMsg64 move_msg{};
    const bool got_async_move = wm.fetch_message(&move_msg, parent, kWmMove, kWmMove, false, true) &&
                                move_msg.message == kWmMove;
    const int16_t async_x = static_cast<int16_t>(static_cast<uint16_t>(move_msg.lParam & 0xFFFF));
    const int16_t async_y = static_cast<int16_t>(static_cast<uint16_t>((move_msg.lParam >> 16) & 0xFFFF));
    ok &= got_async_move && async_x == 120 && async_y == 150;
    if (got_async_move) wm.dispatch_message(move_msg);
    ok &= g_move_capture.hwnd == parent && g_move_capture.x == 120 && g_move_capture.y == 150;

    // WM_SIZE carries CLIENT width/height, not the outer frame dimensions.
    // The inset WndProc above turns outer 340x230 into a 322x204 client area.
    bool size_ok = true;
    g_size_capture = {};
    size_ok &= wm.set_window_pos(parent, 120, 140, 340, 230, 0);
    size_ok &= g_size_capture.count > 0 && g_size_capture.hwnd == parent &&
               g_size_capture.cx == 322 && g_size_capture.cy == 204;
    // MoveWindow: outer 360x240 -> client 342x214 (insets 10,20,18,26 total).
    g_size_capture = {};
    size_ok &= wm.move_window(parent, 130, 150, 360, 240, false);
    size_ok &= g_size_capture.count > 0 && g_size_capture.hwnd == parent &&
               g_size_capture.cx == 342 && g_size_capture.cy == 214;
    ok &= size_ok;

    if (!ok) {
        WinRect dr{}, dl{};
        wm.get_client_bounds(parent, &cb);
        wm.get_window_rect(grandchild, &dr);
        wm.get_window_rect_local(child, &dl);
        int32_t dsx = 0, dsy = 0, scx = 0, scy = 0, psx = 0, psy = 0;
        const bool conv_g = wm.client_to_screen_coords(grandchild, 1, 1, &dsx, &dsy);
        const bool conv_s = wm.screen_to_client_coords(grandchild, 136, 156, &scx, &scy);
        const bool conv_p = wm.client_to_screen_coords(parent, 25, 35, &psx, &psy);
        bool cap_hit = false;
        if (wm.set_capture(empty_child) == 0) {
            cap_hit = wm.hit_test_window(140, 160) == empty_child;
            wm.release_capture();
        }
        bool saw_empty_now = false;
        for (const auto& snap : wm.get_visible_windows_in_z_order()) saw_empty_now |= (snap.hwnd == empty_child);
        std::printf("[HIT-RECT-DIAG] parent=%llx child=%llx gc=%llx cb=%d,%d,%d,%d gc_rect=%d,%d,%d,%d child_local=%d,%d,%d,%d "
                    "cwp=%llx/%llx/%llx/%llx/%llx/%llx/%llx/%llx cwp60=%llx wfp=%llx/%llx/%llx/%llx h=%llx/%llx cap=%llx caphit=%d sawempty=%d conv=%d:%d,%d/%d:%d,%d/%d:%d,%d move=(%d,%d),%d\n",
                    static_cast<unsigned long long>(parent), static_cast<unsigned long long>(child),
                    static_cast<unsigned long long>(grandchild), cb.left, cb.top, cb.right, cb.bottom,
                    dr.left, dr.top, dr.right, dr.bottom, dl.left, dl.top, dl.right, dl.bottom,
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 25, 35, kCwpAll)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 130, 40, kCwpAll)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 130, 40, kCwpSkipInvisible)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 130, 110, kCwpAll)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 130, 110, kCwpSkipDisabled)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 210, 130, kCwpAll)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 210, 130, kCwpSkipTransparent)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 0, 0, kCwpAll)),
                    static_cast<unsigned long long>(wm.child_window_from_point_ex(parent, 60, 60, kCwpAll)),
                    static_cast<unsigned long long>(wm.window_from_point(140, 160)),
                    static_cast<unsigned long long>(wm.window_from_point(240, 230)),
                    static_cast<unsigned long long>(wm.window_from_point(1, 1)),
                    static_cast<unsigned long long>(wm.window_from_point(400, 300)),
                    static_cast<unsigned long long>(wm.hit_test_window(240, 230)),
                    static_cast<unsigned long long>(wm.hit_test_window(1, 1)),
                    static_cast<unsigned long long>(wm.get_capture()),
                    cap_hit ? 1 : 0, saw_empty_now ? 1 : 0,
                    conv_g ? 1 : 0, dsx, dsy, conv_s ? 1 : 0, scx, scy, conv_p ? 1 : 0, psx, psy,
                    g_move_capture.x, g_move_capture.y, g_move_capture.count);
    }
    wm.destroy_window(parent);
    wm.reset_for_tests();
    std::printf("[PARENT-NOTIFY] create=%s destroy=%s noparentnotify_suppressed=%s popup_suppressed=%s\n",
                create_notify_ok ? "true" : "false", destroy_notify_ok ? "true" : "false",
                (notify_suppressed_ok && suppressed_destroy_ok) ? "true" : "false",
                (popup_create_suppressed && popup_destroy_suppressed) ? "true" : "false");
    std::printf("[HIT-RECT] child_screen_rect_direct_child_flags_capture_disabled=%s\n", ok ? "true" : "false");
    std::printf("[WM-SIZE] SetWindowPos_MoveWindow_client_dims_not_outer=%s\n", size_ok ? "true" : "false");
    return ok;
}

bool test_owned_popup_window_semantics() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);
    const uint64_t owner = wm.create_window_ex_w(
        0, u"OwnedSemanticsRoot", u"Main", 0x90000000u, 10, 10, 500, 400, 0);
    const uint64_t child = wm.create_window_ex_w(
        0, u"OwnedSemanticsRoot", u"Child", (recomp::win32::kWsChild | recomp::win32::kWsVisible), 4, 4, 100, 80, owner);
    const uint64_t popup = wm.create_window_ex_w(
        0, u"OwnedSemanticsRoot", u"FileViewer", 0x90000000u, 20, 30, 200, 150, owner);
    bool ok = owner != 0 && child != 0 && popup != 0;
    const auto children = wm.get_child_windows(owner);
    ok &= std::find(children.begin(), children.end(), child) != children.end();
    ok &= std::find(children.begin(), children.end(), popup) == children.end();
    const uint32_t tid = wm.get_window_owner_tid(owner);
    const auto thread_windows = wm.get_thread_windows(tid);
    ok &= std::find(thread_windows.begin(), thread_windows.end(), owner) != thread_windows.end();
    ok &= std::find(thread_windows.begin(), thread_windows.end(), popup) != thread_windows.end();
    ok &= std::find(thread_windows.begin(), thread_windows.end(), child) == thread_windows.end();
    const auto visible = wm.get_visible_windows_in_z_order();
    ok &= std::count_if(visible.begin(), visible.end(), [popup](const auto& v) { return v.hwnd == popup; }) == 1;
    WinRect destroyed_rect{};
    ok &= wm.destroy_window(owner);
    ok &= !wm.get_window_rect(child, &destroyed_rect);
    ok &= !wm.get_window_rect(popup, &destroyed_rect);
    wm.reset_for_tests();
    std::printf("[OWNED-WINDOW] enum_thread_includes_owned_enum_child_excludes_popup=%s\n", ok ? "true" : "false");
    return ok;
}

bool test_gdi_dc_clip_all_primitives() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& gdi = GdiManager::instance();
    wm.reset_for_tests();
    gdi.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);
    wm.register_class_w(u"GdiClipWindow", wm.register_native_wndproc(&gdi_clip_wndproc));
    constexpr int32_t kW = 48, kH = 40;
    constexpr int32_t kClipL = 8, kClipT = 6, kClipR = 43, kClipB = 36;
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"GdiClipWindow", u"Clip", recomp::win32::kWsVisible, 100, 200, kW, kH, 0);
    WinRect client{};
    bool ok = hwnd != 0 && wm.get_client_bounds(hwnd, &client) &&
              client.left == kClipL && client.top == kClipT && client.right == kClipR && client.bottom == kClipB;
    const uint64_t hdc_win = gdi.get_window_dc(hwnd);
    const uint64_t hdc_client = gdi.get_dc(hwnd);
    auto surface = gdi.find_window_surface(hwnd);
    ok &= hdc_win != 0 && hdc_client != 0 && surface && surface->width == kW && surface->height == kH &&
          surface->stride_bytes == kW * 4 && surface->topdown_pixels();
    if (!ok) {
        std::printf("[GDI-CLIP-DIAG] hwnd=0x%llx client=%d,%d,%d,%d hdc_win=0x%llx hdc_client=0x%llx surface=%p\n",
                    static_cast<unsigned long long>(hwnd), client.left, client.top, client.right, client.bottom,
                    static_cast<unsigned long long>(hdc_win), static_cast<unsigned long long>(hdc_client),
                    static_cast<void*>(surface.get()));
        return false;
    }
    const uint8_t* base = surface->topdown_pixels();
    auto px = [&](int32_t x, int32_t y) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, base + static_cast<size_t>(y) * surface->stride_bytes + static_cast<size_t>(x) * 4u, 4);
        return v;
    };
    auto inside_clip = [&](int32_t x, int32_t y) {
        return x >= kClipL && x < kClipR && y >= kClipT && y < kClipB;
    };
    constexpr uint32_t kBgRef = 0x00112233u;
    const uint32_t bg = colorref_to_bgra(kBgRef);
    const uint64_t bg_brush = gdi.create_solid_brush(kBgRef);
    const uint32_t red = colorref_to_bgra(0x000000FFu);
    const uint32_t green = colorref_to_bgra(0x0000FF00u);
    const uint32_t blue = colorref_to_bgra(0x00FF0000u);
    const uint32_t magenta = colorref_to_bgra(0x00FF00FFu);
    const uint64_t red_brush = gdi.create_solid_brush(0x000000FFu);
    const uint64_t green_brush = gdi.create_solid_brush(0x0000FF00u);
    const uint64_t magenta_brush = gdi.create_solid_brush(0x00FF00FFu);
    const uint64_t blue_pen = gdi.create_pen(0, 1, 0x00FF0000u);
    const uint64_t red_pen = gdi.create_pen(0, 1, 0x000000FFu);
    auto reset_bg = [&]() { gdi.fill_rect(hdc_win, WinRect{0, 0, kW, kH}, bg_brush); };
    auto only_clip_changed = [&](uint32_t expected_inside_color) {
        bool good = true;
        for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
            const uint32_t v = px(x, y);
            if (!inside_clip(x, y)) good &= (v == bg);
            else if (expected_inside_color && v != bg) good &= (v == expected_inside_color);
        }
        return good;
    };
    int failed_stage = 0;
    auto stage = [&](int n) { if (!ok && failed_stage == 0) failed_stage = n; };

    // GetDC excludes the non-client inset; FillRect through it cannot spill out.
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, red_brush);
    ok &= only_clip_changed(red) && px(8, 6) == red && px(42, 35) == red;
    stage(1);

    // Rectangle: border and interior both obey the same clip.
    reset_bg();
    gdi.select_object(hdc_client, green_brush);
    gdi.select_object(hdc_client, blue_pen);
    ok &= gdi.rectangle(hdc_client, -4, -4, 30, 26);
    ok &= px(10, 10) == green && px(37, 10) == blue && px(10, 31) == blue;
    ok &= px(7, 10) == bg && px(42, 10) == bg && px(10, 4) == bg && px(10, 34) == bg;
    ok &= only_clip_changed(0);
    stage(2);

    // LineTo: the Bresenham trace is clipped even when both endpoints lie over
    // the frame/outside the DC's bounds.
    reset_bg();
    gdi.select_object(hdc_client, red_pen);
    ok &= gdi.move_to_ex(hdc_client, -5, 10) && gdi.line_to(hdc_client, 25, 10);
    ok &= px(7, 16) == bg && px(8, 16) == red && px(32, 16) == red && px(33, 16) == bg && px(10, 10) == bg;
    ok &= only_clip_changed(0);
    stage(3);

    // BitBlt destination clipping via a memory DC source.
    reset_bg();
    BitmapInfoHeader src_bmi{};
    src_bmi.biSize = sizeof(src_bmi);
    src_bmi.biWidth = 16;
    src_bmi.biHeight = -16;
    src_bmi.biPlanes = 1;
    src_bmi.biBitCount = 32;
    uint64_t src_bits = 0;
    const uint64_t src_bmp = gdi.create_dib_section(src_bmi, &src_bits);
    const uint64_t src_dc = gdi.create_compatible_dc();
    ok &= src_bmp != 0 && src_dc != 0 && gdi.select_object(src_dc, src_bmp) != 0;
    gdi.fill_rect(src_dc, WinRect{0, 0, 16, 16}, magenta_brush);
    ok &= gdi.bit_blt(hdc_client, -4, -2, 16, 16, src_dc, 0, 0, kRopSrcCopy);
    ok &= px(7, 8) == bg && px(8, 6) == magenta && px(19, 19) == magenta &&
          px(20, 8) == bg && px(10, 5) == bg;
    ok &= only_clip_changed(0);
    stage(4);
    gdi.delete_dc(src_dc);
    gdi.delete_object(src_bmp);

    // SetDIBitsToDevice destination clipping with 32bpp top-down source.
    reset_bg();
    std::vector<uint32_t> raw_dib(8 * 8, 0xFFFFFF00u); // BGRA yellow
    BitmapInfoHeader raw_bmi{};
    raw_bmi.biSize = sizeof(raw_bmi);
    raw_bmi.biWidth = 8;
    raw_bmi.biHeight = -8;
    raw_bmi.biPlanes = 1;
    raw_bmi.biBitCount = 32;
    ok &= gdi.set_dibits_to_device(hdc_client, -3, -2, 8, 8, 0, 0, 0, 8,
                                   raw_dib.data(), &raw_bmi) > 0;
    ok &= px(7, 8) == bg && px(8, 6) == 0xFFFFFF00u && px(12, 11) == 0xFFFFFF00u &&
          px(13, 8) == bg && px(11, 5) == bg;
    ok &= only_clip_changed(0);
    stage(5);

    // ExtTextOutW: compare an unclipped DrawText-style placement with the same
    // absolute glyph origin through the clipped client DC.
    const uint64_t font = gdi.create_font_w(16, 400, false, u"Tahoma");
    ok &= font != 0;
    gdi.select_object(hdc_win, font);
    gdi.select_object(hdc_client, font);
    gdi.set_text_color(hdc_win, 0x000000FFu);
    gdi.set_text_color(hdc_client, 0x000000FFu);
    const char16_t text[] = u"HHHH";
    reset_bg();
    ok &= gdi.ext_text_out_w(hdc_win, 4, 0, text, 4, nullptr);
    std::vector<uint8_t> expected(kW * kH, 0);
    bool unclipped_spills = false;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        expected[static_cast<size_t>(y) * kW + x] = (px(x, y) != bg) ? 1u : 0u;
        if (expected[static_cast<size_t>(y) * kW + x] && !inside_clip(x, y)) unclipped_spills = true;
    }
    ok &= unclipped_spills;
    reset_bg();
    ok &= gdi.ext_text_out_w(hdc_client, -4, -6, text, 4, nullptr);
    bool text_correct = true, text_saw_draw = false;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        const bool drawn = px(x, y) != bg;
        if (drawn) text_saw_draw = true;
        text_correct &= (drawn == (inside_clip(x, y) && expected[static_cast<size_t>(y) * kW + x] != 0));
    }
    ok &= text_correct && text_saw_draw;
    // DrawText supplies per-code-unit underline marks after prefix decoding.
    // A marked Latin glyph must paint a real underline in its text color.
    reset_bg();
    const std::vector<uint8_t> underline_mask = {0u, 1u, 0u, 0u};
    ok &= gdi.ext_text_out_w(hdc_win, 4, 0, u"WWWW", 4, nullptr, underline_mask.data());
    int32_t underline_pixels = 0;
    for (int32_t x = 0; x < kW; ++x) underline_pixels += (px(x, 15) != bg) ? 1 : 0;
    ok &= underline_pixels >= 8;
    stage(6);

    // Guest-selected rectangular clip regions are intersected with the base
    // client/window clip and honored by all drawing paths.
    auto region_contains = [](const GdiRegionRects& region, int32_t x, int32_t y) {
        for (const auto& rr : region) {
            if (x >= rr.left && x < rr.right && y >= rr.top && y < rr.bottom) return true;
        }
        return false;
    };
    // SelectClipRgn coordinates are device coordinates of the client DC.
    // Their surface-space equivalents are shifted by the client inset.
    const GdiRegionRects region_a = gdi_rect_region(WinRect{4, 4, 22, 18});
    const GdiRegionRects region_b = gdi_rect_region(WinRect{12, 9, 28, 24});
    const GdiRegionRects region_a_surface = gdi_offset_region(region_a, kClipL, kClipT);
    ok &= gdi.select_clip_region(hdc_client, region_a, kRgnCopy) &&
          gdi.clip_region_type(hdc_client) == kRgnSimple;
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, red_brush);
    bool region_ok = true;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        const uint32_t expected = region_contains(region_a_surface, x, y) ? red : bg;
        region_ok &= (px(x, y) == expected);
    }
    ok &= region_ok;

    // RGN_AND (ExtSelectClipRgn) intersects with the current custom region.
    ok &= gdi.select_clip_region(hdc_client, region_b, kRgnAnd) &&
          gdi.clip_region_type(hdc_client) == kRgnSimple;
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, green_brush);
    region_ok = true;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        const uint32_t expected =
            region_contains(region_a_surface, x, y) && region_contains(region_b, x - kClipL, y - kClipT)
                ? green : bg;
        region_ok &= (px(x, y) == expected);
    }
    ok &= region_ok;

    // OffsetClipRgn moves the active clip region in surface coordinates.
    ok &= gdi.offset_clip_region(hdc_client, 3, -2) &&
          gdi.clip_region_type(hdc_client) == kRgnSimple;
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, magenta_brush);
    region_ok = true;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        const uint32_t expected =
            region_contains(region_a_surface, x - 3, y + 2) &&
                region_contains(region_b, x - 3 - kClipL, y + 2 - kClipT) ? magenta : bg;
        region_ok &= (px(x, y) == expected);
    }
    ok &= region_ok;
    ok &= gdi.reset_clip_region(hdc_client) && gdi.clip_region_type(hdc_client) == kRgnSimple;
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, red_brush);
    ok &= only_clip_changed(red);

    // SaveDC/RestoreDC must restore the selected clip region as well.
    ok &= gdi.select_clip_region(hdc_client, region_a, kRgnCopy);
    const int32_t saved_clip_state = gdi.save_dc(hdc_client);
    ok &= saved_clip_state != 0 &&
          gdi.select_clip_region(hdc_client, region_b, kRgnAnd);
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, green_brush);
    region_ok = true;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        region_ok &= (px(x, y) ==
                      (region_contains(region_a_surface, x, y) &&
                               region_contains(region_b, x - kClipL, y - kClipT)
                           ? green : bg));
    }
    ok &= region_ok;
    ok &= gdi.restore_dc(hdc_client, saved_clip_state);
    reset_bg();
    gdi.fill_rect(hdc_client, WinRect{-20, -20, 100, 100}, magenta_brush);
    region_ok = true;
    for (int32_t y = 0; y < kH; ++y) for (int32_t x = 0; x < kW; ++x) {
        region_ok &= (px(x, y) == (region_contains(region_a_surface, x, y) ? magenta : bg));
    }
    ok &= region_ok;
    ok &= gdi.reset_clip_region(hdc_client);
    stage(7);

    // Rectilinear CombineRgn algebra (used by the HLE CombineRgn entry).
    const GdiRegionRects algebra_a = gdi_rect_region(WinRect{12, 10, 30, 24});
    const GdiRegionRects algebra_b = gdi_rect_region(WinRect{20, 15, 36, 30});
    const GdiRegionRects reg_or = gdi_combine_regions(algebra_a, algebra_b, kRgnOr);
    const GdiRegionRects reg_diff = gdi_combine_regions(algebra_a, algebra_b, kRgnDiff);
    const GdiRegionRects reg_xor = gdi_combine_regions(algebra_a, algebra_b, kRgnXor);
    ok &= gdi_region_type(reg_or) == kRgnComplex && gdi_region_type(reg_diff) == kRgnComplex &&
          gdi_region_type(reg_xor) == kRgnComplex;
    ok &= region_contains(reg_or, 13, 11) && region_contains(reg_or, 25, 20) &&
          region_contains(reg_or, 33, 25) && !region_contains(reg_or, 11, 11) &&
          !region_contains(reg_or, 35, 12);
    ok &= region_contains(reg_diff, 15, 12) && region_contains(reg_diff, 25, 12) &&
          !region_contains(reg_diff, 25, 20) && !region_contains(reg_diff, 33, 25);
    ok &= region_contains(reg_xor, 15, 20) && region_contains(reg_xor, 25, 12) &&
          region_contains(reg_xor, 33, 25) && !region_contains(reg_xor, 25, 20);
    stage(7);

    // ExtCreateRegion input: RGNDATAHEADER + RECT[] with an XFORM translation.
    // It must not be interpreted as the four corners of CreateRectRgn.
    std::vector<uint8_t> rgndata(32u + 2u * 16u, 0);
    auto put_le32 = [](std::vector<uint8_t>& bytes, size_t off, uint32_t v) {
        bytes[off] = static_cast<uint8_t>(v); bytes[off + 1] = static_cast<uint8_t>(v >> 8);
        bytes[off + 2] = static_cast<uint8_t>(v >> 16); bytes[off + 3] = static_cast<uint8_t>(v >> 24);
    };
    put_le32(rgndata, 0, 32); // dwSize
    put_le32(rgndata, 4, 1);  // RDH_RECTANGLES
    put_le32(rgndata, 8, 2);  // nCount
    put_le32(rgndata, 12, 32); // nRgnSize
    const int32_t rects[2][4] = {{10, 20, 30, 40}, {40, 10, 50, 20}};
    for (size_t i = 0; i < 2; ++i)
        for (size_t c = 0; c < 4; ++c)
            put_le32(rgndata, 32u + i * 16u + c * 4u, static_cast<uint32_t>(rects[i][c]));
    GdiXformF translate{};
    translate.eDx = 5.0f;
    translate.eDy = -3.0f;
    GdiRegionRects parsed_region;
    ok &= gdi_region_from_rgndata(rgndata.data(), static_cast<uint32_t>(rgndata.size()),
                                  &translate, &parsed_region);
    ok &= region_contains(parsed_region, 16, 18) && region_contains(parsed_region, 50, 8) &&
          !region_contains(parsed_region, 11, 18) && !region_contains(parsed_region, 50, 20);
    // ExtCreateRegion(NULL, ...) keeps each RGNDATA rectangle unchanged.
    GdiRegionRects identity_region;
    ok &= gdi_region_from_rgndata(rgndata.data(), static_cast<uint32_t>(rgndata.size()),
                                  nullptr, &identity_region);
    ok &= gdi_region_type(identity_region) == kRgnComplex &&
          region_contains(identity_region, 11, 21) && region_contains(identity_region, 29, 39) &&
          region_contains(identity_region, 41, 11) && region_contains(identity_region, 49, 19) &&
          !region_contains(identity_region, 9, 20) && !region_contains(identity_region, 30, 20);
    auto truncated = rgndata;
    truncated.resize(truncated.size() - 1u);
    ok &= !gdi_region_from_rgndata(truncated.data(), static_cast<uint32_t>(truncated.size()),
                                   &translate, &parsed_region);
    auto wrong_type = rgndata;
    put_le32(wrong_type, 4, 2);
    ok &= !gdi_region_from_rgndata(wrong_type.data(), static_cast<uint32_t>(wrong_type.size()),
                                   &translate, &parsed_region);
    stage(8);

    gdi.release_dc(hwnd, hdc_client);
    gdi.release_dc(hwnd, hdc_win);
    wm.destroy_window(hwnd);
    gdi.reset_for_tests();
    wm.reset_for_tests();
    if (failed_stage != 0) std::printf("[GDI-CLIP-FAIL] stage=%d\n", failed_stage);
    std::printf("[GDI-CLIP] fill_rect_rectangle_line_bitblt_setdibits_text_region=%s\n", ok ? "true" : "false");
    return ok;
}

// ============================================================================
// WP2.2: GDI CPU Raster, Zero-TBI Top-Down / Bottom-Up DIB, SaveDC, XOR BitBlt
// ============================================================================
bool test_wp22_gdi() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& gdi = GdiManager::instance();
    gdi.reset_for_tests();

    // 1. Top-down DIB (biHeight < 0) zero-copy + low-39-bit no-TBI check
    BitmapInfoHeader td_bmi{};
    td_bmi.biSize = sizeof(td_bmi);
    td_bmi.biWidth = 32;
    td_bmi.biHeight = -32;
    td_bmi.biPlanes = 1;
    td_bmi.biBitCount = 32;
    uint64_t td_bits_va = 0;
    const uint64_t h_td = gdi.create_dib_section(td_bmi, &td_bits_va);
    bool ok = (h_td != 0 && td_bits_va != 0 && (td_bits_va >> recomp::kGuestVaBits) == 0);
    auto td_obj = gdi.get_object(h_td);
    ok &= (td_obj && td_obj->top_down && td_obj->topdown_pixels() == td_obj->guest_bits);

    // 2. Bottom-up DIB (biHeight > 0) low-39-bit + bidirectional row-flip sync check
    BitmapInfoHeader bu_bmi = td_bmi;
    bu_bmi.biHeight = 32; // Positive => bottom-up!
    uint64_t bu_bits_va = 0;
    const uint64_t h_bu = gdi.create_dib_section(bu_bmi, &bu_bits_va);
    ok &= (h_bu != 0 && bu_bits_va != 0 && (bu_bits_va >> recomp::kGuestVaBits) == 0);
    auto bu_obj = gdi.get_object(h_bu);
    ok &= (bu_obj && !bu_obj->top_down && bu_obj->topdown_pixels() != bu_obj->guest_bits);

    // Guest writes bright red (BGRA = 0xFFFF0000) to Guest row 0 (BOTTOM row of bottom-up DIB!)
    auto* bu_guest_px = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(bu_bits_va));
    bu_guest_px[0 * 32 + 5] = 0xFFFF0000u;
    bu_obj->guest_dirty = true;

    const uint64_t dc_bu = gdi.create_compatible_dc();
    const uint64_t dc_td = gdi.create_compatible_dc();
    gdi.select_object(dc_bu, h_bu);
    gdi.select_object(dc_td, h_td);

    // BitBlt bottom-up -> top-down: Guest row 0 must land at top-down row 31 (y=31, x=5)!
    ok &= gdi.bit_blt(dc_td, 0, 0, 32, 32, dc_bu, 0, 0, kRopSrcCopy);
    const auto* td_px = reinterpret_cast<const uint32_t*>(td_obj->topdown_pixels());
    ok &= (td_px[31 * 32 + 5] == 0xFFFF0000u && td_px[0 * 32 + 5] == 0x00000000u);

    // 3. Exact 1px GDI Rectangle(2, 2, 6, 6) + SaveDC/RestoreDC + XOR BitBlt
    const uint64_t br_green = gdi.create_solid_brush(0x0000FF00u); // COLORREF green
    const uint64_t pen_blue = gdi.create_pen(0, 1, 0x00FF0000u);   // COLORREF blue
    const int32_t saved = gdi.save_dc(dc_td);
    gdi.select_object(dc_td, br_green);
    gdi.select_object(dc_td, pen_blue);
    gdi.rectangle(dc_td, 2, 2, 6, 6);
    ok &= (td_px[2 * 32 + 2] == colorref_to_bgra(0x00FF0000u)); // Top-left border = blue
    ok &= (td_px[5 * 32 + 5] == colorref_to_bgra(0x00FF0000u)); // Bottom-right border = blue
    ok &= (td_px[3 * 32 + 3] == colorref_to_bgra(0x0000FF00u)); // Interior = green
    ok &= (td_px[6 * 32 + 6] == 0x00000000u);                   // Exclusive (6,6) untouched!
    ok &= gdi.restore_dc(dc_td, saved);

    // XOR SRCINVERT twice restores original pixel identically
    const uint32_t before_xor = td_px[3 * 32 + 3];
    ok &= gdi.bit_blt(dc_td, 3, 3, 1, 1, dc_td, 2, 2, kRopSrcInvert);
    ok &= (td_px[3 * 32 + 3] != before_xor);
    ok &= gdi.bit_blt(dc_td, 3, 3, 1, 1, dc_td, 2, 2, kRopSrcInvert);
    ok &= (td_px[3 * 32 + 3] == before_xor);

    // 4. GetICMProfileW & mscms stubs
    char16_t icm_buf[128]{};
    uint32_t icm_chars = 128;
    ok &= hle_GetICMProfileW(dc_td, &icm_chars, icm_buf);
    const uint64_t hprof = hle_mscms_OpenColorProfileW(nullptr, 0, 0, 0);
    ok &= (hprof != 0 && (hprof >> recomp::kGuestVaBits) == 0 && hle_mscms_CloseColorProfile(hprof));

    // 5. Real ICC v2 synthesis from Android ColorSpace.Rgb sRGB parameters.
    DisplayRgbProfileParams icc_params{};
    const float srgb_primaries[6] = {0.640f, 0.330f, 0.300f, 0.600f, 0.150f, 0.060f};
    const float srgb_white[2] = {0.3127f, 0.3290f};
    std::memcpy(icc_params.primaries, srgb_primaries, sizeof(srgb_primaries));
    std::memcpy(icc_params.white_point, srgb_white, sizeof(srgb_white));
    icc_params.gamma = 2.4;
    icc_params.a = 1.0 / 1.055;
    icc_params.b = 0.055 / 1.055;
    icc_params.c = 1.0 / 12.92;
    icc_params.d = 0.04045;
    icc_params.parametric = true;
    std::vector<uint8_t> icc;
    bool icc_ok = build_display_rgb_icc_v2(icc_params, "Android Display sRGB", icc);
    auto icc_be32 = [&](size_t off) -> uint32_t {
        return (static_cast<uint32_t>(icc[off]) << 24) | (static_cast<uint32_t>(icc[off + 1]) << 16) |
               (static_cast<uint32_t>(icc[off + 2]) << 8) | static_cast<uint32_t>(icc[off + 3]);
    };
    icc_ok &= icc.size() > 240 && icc_be32(0) == icc.size();
    icc_ok &= icc_be32(8) == 0x02100000u && icc_be32(12) == 0x6D6E7472u;
    icc_ok &= icc_be32(16) == 0x52474220u && icc_be32(20) == 0x58595A20u && icc_be32(36) == 0x61637370u;
    // Header illuminant is already s15Fixed16: raw << 16 would encode negative D50 XYZ.
    icc_ok &= icc_be32(68) == 63190u && icc_be32(72) == 65536u && icc_be32(76) == 54061u;
    const uint32_t tag_count = icc_be32(128);
    icc_ok &= tag_count == 9;
    auto icc_tag_off = [&](uint32_t sig) -> size_t {
        for (uint32_t i = 0; i < tag_count; ++i) {
            const size_t e = 132 + static_cast<size_t>(i) * 12;
            if (icc_be32(e) == sig) return icc_be32(e + 4);
        }
        return 0;
    };
    double col_sum[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t sigs[3] = {0x7258595Au, 0x6758595Au, 0x6258595Au};
        const size_t off = icc_tag_off(sigs[i]);
        icc_ok &= off != 0 && off + 20 <= icc.size() && icc_be32(off) == 0x58595A20u;
        if (off != 0 && off + 20 <= icc.size()) {
            for (int c = 0; c < 3; ++c) {
                col_sum[c] += static_cast<double>(static_cast<int32_t>(icc_be32(off + 8 + c * 4))) / 65536.0;
            }
        }
    }
    icc_ok &= std::abs(col_sum[0] - 0.96420288) < 0.001 && std::abs(col_sum[1] - 1.0) < 0.001 &&
              std::abs(col_sum[2] - 0.82490540) < 0.001;
    const size_t trc_off = icc_tag_off(0x72545243u);
    icc_ok &= trc_off != 0 && trc_off + 2060 <= icc.size() && icc_be32(trc_off) == 0x63757276u;
    if (trc_off != 0 && trc_off + 2060 <= icc.size()) {
        icc_ok &= icc_be32(trc_off + 8) == 1024;
        icc_ok &= ((icc[trc_off + 12] << 8) | icc[trc_off + 13]) == 0;
        icc_ok &= ((icc[trc_off + 2058] << 8) | icc[trc_off + 2059]) == 65535;
    }
    const size_t desc_off = icc_tag_off(0x64657363u);
    uint32_t desc_size = 0;
    for (uint32_t i = 0; i < tag_count; ++i) {
        const size_t e = 132 + static_cast<size_t>(i) * 12;
        if (icc_be32(e) == 0x64657363u) desc_size = icc_be32(e + 8);
    }
    // textDescriptionType v2: ASCII + NUL is followed immediately by the
    // Unicode language code, without 4-byte alignment padding.
    icc_ok &= desc_off != 0 && desc_size == 112 && desc_off + desc_size <= icc.size() &&
              icc_be32(desc_off + 8) == 21 && icc_be32(desc_off + 33) == 0 &&
              icc_be32(desc_off + 37) == 0;
    std::printf("[ICC-V2] bytes=%zu tags=%u d50_sum=(%.6f,%.6f,%.6f) ok=%s\n", icc.size(), tag_count,
                col_sum[0], col_sum[1], col_sum[2], icc_ok ? "true" : "false");
    ok &= icc_ok;
#if defined(__ANDROID__)
    const DisplayColorProfileState previous_profile = snapshot_active_display_color_profile();
    std::string installed_icc_path;
    const bool install_ok = install_display_rgb_color_profile(
        icc_params, "/data/local/tmp/sai2_reg_tests", "android_display_srgb_test.icm", "Android Display sRGB",
        &installed_icc_path);
    char16_t active_icm[160]{};
    uint32_t active_icm_chars = 160;
    const bool active_read_ok = install_ok && hle_GetICMProfileW(dc_td, &active_icm_chars, active_icm);
    std::string active_icm_ascii;
    for (size_t i = 0; i < 160 && active_icm[i]; ++i) active_icm_ascii.push_back(static_cast<char>(active_icm[i]));
    const bool active_path_ok = active_read_ok && active_icm_ascii == installed_icc_path &&
                                active_display_color_profile_file_name() == "android_display_srgb_test.icm";
    std::printf("[ICC-INSTALL] path='%s' active_path_ok=%s\n", installed_icc_path.c_str(),
                active_path_ok ? "true" : "false");
    ok &= active_path_ok;
    // Installing the test profile is a global side effect; restore the
    // profile that the interactive process was using before this test.
    restore_active_display_color_profile(previous_profile);
    ok &= active_display_color_profile_file_name() == previous_profile.file_name &&
          active_display_color_profile_win_path() == previous_profile.win_path;
#endif

    std::printf("[WP2.2-GDI] td_va=0x%llx bu_va=0x%llx low39_ok=%d rowflip_ok=%d rect1px_xor_ok=%d ok=%s\n",
                static_cast<unsigned long long>(td_bits_va),
                static_cast<unsigned long long>(bu_bits_va),
                ((td_bits_va >> recomp::kGuestVaBits) == 0 && (bu_bits_va >> recomp::kGuestVaBits) == 0) ? 1 : 0,
                (td_px[31 * 32 + 5] == 0xFFFF0000u) ? 1 : 0,
                ok ? 1 : 0, ok ? "true" : "false");
    return ok;
}

// ============================================================================
// WP2.3: Real Android 16 ASystemFontIterator, TTC Index, SFNT GetFontData, Text
// ============================================================================
bool test_wp23_fonts() {
    auto& fr = FontRegistry::instance();
    const size_t n_fonts = fr.scan_system_fonts();
    const auto reg_fonts = fr.snapshot_virtual_registry_fonts();
    const auto font_snapshot = fr.snapshot_system_fonts();

    bool ok = true;
#if defined(__ANDROID__) && __ANDROID_API__ >= 29
    ok &= (n_fonts > 10 && reg_fonts.size() == n_fonts);
#endif

    // Verify locale-specific resolution for Tahoma (en / ja / zh-cn / zh-tw) + Meiji/Meiryo UI
    fr.set_active_locale(UiLocale::En);
    const auto tahoma_en = fr.resolve_family("Tahoma");
    fr.set_active_locale(UiLocale::ZhCn);
    const auto tahoma_cn = fr.resolve_family("Tahoma");
    fr.set_active_locale(UiLocale::ZhTw);
    const auto tahoma_tw = fr.resolve_family("Tahoma");
    fr.set_active_locale(UiLocale::Ja);
    const auto tahoma_ja = fr.resolve_family("Tahoma");
    const auto meiryo_ja = fr.resolve_family("Meiryo UI");

    ok &= (!tahoma_en.faces.empty() && !tahoma_cn.faces.empty() &&
           !tahoma_tw.faces.empty() && !tahoma_ja.faces.empty() && !meiryo_ja.faces.empty());

    // Check that CJK locales resolve to distinct subfont collection_index or distinct font files
    const bool cjk_distinct =
        (tahoma_cn.faces[0].file_path != tahoma_ja.faces[0].file_path ||
         tahoma_cn.faces[0].collection_index != tahoma_ja.faces[0].collection_index ||
         tahoma_cn.faces[0].collection_index != tahoma_tw.faces[0].collection_index);
    ok &= cjk_distinct;

    // Verify real GDI32!GetFontData reads SFNT 'head' table (magic 0x5F0F3CF5 at offset +12!)
    auto& gdi = GdiManager::instance();
    const uint64_t dc = gdi.create_compatible_dc();
    const uint64_t hf = gdi.create_font_w(16, 400, false, u"Tahoma");
    gdi.select_object(dc, hf);
    uint8_t head_tbl[54]{};
    // Win32 GDI little-endian 4CC for "head": 'h' | ('e'<<8) | ('a'<<16) | ('d'<<24) = 0x64616568
    constexpr uint32_t kTagHead = 0x64616568u;
    constexpr uint32_t kTagCmap = 0x70616D63u;
    const uint32_t head_read = gdi.get_font_data(dc, kTagHead, 0, head_tbl, sizeof(head_tbl));
    const uint32_t cmap_sz = gdi.get_font_data(dc, kTagCmap, 0, nullptr, 0);
    const uint32_t sfnt_magic = (static_cast<uint32_t>(head_tbl[12]) << 24) |
                                (static_cast<uint32_t>(head_tbl[13]) << 16) |
                                (static_cast<uint32_t>(head_tbl[14]) << 8) |
                                static_cast<uint32_t>(head_tbl[15]);
    ok &= (head_read == sizeof(head_tbl) && sfnt_magic == 0x5F0F3CF5u && cmap_sz > 0 && cmap_sz != 0xFFFFFFFFu);

    // Shared GetTextExtentPoint32W + ExtTextOutW(lpDx) on mixed EN + ZH-CN + ZH-TW + JA + Emoji
    const char16_t sample[] = u"SAI2 简体 繁體 日本語 \xD83D\xDFA8";
    const int32_t sample_len = static_cast<int32_t>(std::char_traits<char16_t>::length(sample));
    int32_t cx = 0, cy = 0;
    ok &= gdi.get_text_extent_point32_w(dc, sample, sample_len, &cx, &cy);
    ok &= (cx > 100 && cy == 16);

    // The bundled FreeType + HarfBuzz path produces proportional real-font
    // advances. The old fixed 9px ASCII heuristic made these two widths equal.
    int32_t narrow_cx = 0, wide_cx = 0, shape_cy = 0;
    std::vector<TextGlyphAdvance> shaped_advances;
    const bool shaped_narrow = fr.measure_utf16("Tahoma", 16, 400, false, u"iiii", 4, nullptr,
                                                &narrow_cx, &shape_cy, &shaped_advances);
    const bool narrow_has_four_cells = shaped_advances.size() == 4;
    const bool shaped_wide = fr.measure_utf16("Tahoma", 16, 400, false, u"WWWW", 4, nullptr,
                                              &wide_cx, &shape_cy);
    const bool proportional_shape = shaped_narrow && narrow_has_four_cells && shaped_wide &&
                                    narrow_cx > 0 && wide_cx > narrow_cx;
    ok &= proportional_shape;

    // SAI2 selects the active tablet API / selected radio label with
    // CreateFontIndirectW(FW_BOLD=700). Vendor Android fonts may expose only
    // variable or default Regular faces: weight 700 must either move the wght
    // axis or synthesize bold coverage, never render identically to 400.
    fr.set_active_locale(UiLocale::ZhCn);
    const char16_t weight_sample[] = u"使用 Windows API";
    const int32_t weight_count = static_cast<int32_t>(std::char_traits<char16_t>::length(weight_sample));
    std::vector<RasterizedGlyph> regular_glyphs, bold_glyphs;
    int32_t regular_w = 0, regular_h = 0, bold_w = 0, bold_h = 0;
    const bool regular_ok = fr.rasterize_utf16("Tahoma", 24, 400, false, weight_sample, weight_count,
                                               &regular_w, &regular_h, &regular_glyphs);
    const bool bold_ok = fr.rasterize_utf16("Tahoma", 24, 700, false, weight_sample, weight_count,
                                            &bold_w, &bold_h, &bold_glyphs);
    auto coverage_sum = [](const std::vector<RasterizedGlyph>& glyphs) {
        uint64_t total = 0;
        for (const auto& glyph : glyphs) {
            for (const auto& layer : glyph.layers) {
                for (const uint8_t alpha : layer.coverage) total += alpha;
            }
        }
        return total;
    };
    const uint64_t regular_coverage = coverage_sum(regular_glyphs);
    const uint64_t bold_coverage = coverage_sum(bold_glyphs);
    const bool weight_effect_ok = regular_ok && bold_ok && regular_coverage > 0 &&
                                  bold_coverage > regular_coverage * 105 / 100;
    ok &= weight_effect_ok;

    // Localized SAI menus write "窗口(&W)" / "其他(&O)": punctuation stays
    // visible, & is removed, and the nearest English letter to the right gets
    // the mnemonic underline. Doubled && is a literal ampersand.
    const auto menu_prefix = decode_draw_text_prefix(u"窗口(&W) 其他(&O)", 13, true);
    const bool menu_text_exact = menu_prefix.text == u"窗口(W) 其他(O)" &&
                                 menu_prefix.text.find(u'&') == std::u16string::npos;
    size_t underline_count = 0;
    size_t marked_w = menu_prefix.text.size(), marked_o = menu_prefix.text.size();
    for (size_t i = 0; i < menu_prefix.underline.size(); ++i) {
        if (menu_prefix.underline[i]) {
            ++underline_count;
            if (menu_prefix.text[i] == u'W') marked_w = i;
            if (menu_prefix.text[i] == u'O') marked_o = i;
        }
    }
    const bool menu_marks = underline_count == 2 && marked_w < menu_prefix.text.size() &&
                            marked_o < menu_prefix.text.size();
    const auto literal_amp = decode_draw_text_prefix(u"R&&D &&", 7, true);
    const bool literal_amp_ok = literal_amp.text == u"R&D &" &&
                                std::find(literal_amp.underline.begin(), literal_amp.underline.end(), 1u) ==
                                    literal_amp.underline.end();
    const auto no_prefix = decode_draw_text_prefix(u"&File", 5, false);
    const bool no_prefix_ok = no_prefix.text == u"&File" && no_prefix.underline.empty();
    ok &= menu_text_exact && menu_marks && literal_amp_ok && no_prefix_ok;

    const int32_t custom_dx[4] = {10, 12, 14, 16};
    int32_t dx_cx = 0, dx_cy = 0;
    ok &= fr.measure_utf16("Tahoma", 16, 400, false, u"ABCD", 4, custom_dx, &dx_cx, &dx_cy);
    ok &= (dx_cx == 52 && dx_cy == 16);
    // EnumFontFamiliesExW needs the real SFNT family, not a file basename.
    // Actual Android families must also resolve back to their selected face.
    size_t named_faces = 0;
    bool has_roboto_family = false;
    bool has_noto_cjk_family = false;
    for (const auto& face : font_snapshot) {
        if (!face.family_name.empty() && !face.style_name.empty()) ++named_faces;
        if (face.family_name == "Roboto") has_roboto_family = true;
        if (face.family_name.find("Noto Sans CJK") != std::string::npos) has_noto_cjk_family = true;
    }
    const auto roboto_chain = fr.resolve_family("Roboto", 400, false);
    const bool named_faces_ok = n_fonts > 10 && named_faces == n_fonts && has_roboto_family &&
                                has_noto_cjk_family && !roboto_chain.faces.empty() &&
                                roboto_chain.faces[0].family_name == "Roboto";
    ok &= named_faces_ok;

    std::printf("[WP2.3-FONTS] system_fonts=%zu vreg=%zu cn=(%s#%u) tw=(%s#%u) ja=(%s#%u) sfnt_magic=0x%08x cmap=%u ok=%s\n",
                n_fonts, reg_fonts.size(),
                tahoma_cn.faces[0].file_name.c_str(), tahoma_cn.faces[0].collection_index,
                tahoma_tw.faces[0].file_name.c_str(), tahoma_tw.faces[0].collection_index,
                tahoma_ja.faces[0].file_name.c_str(), tahoma_ja.faces[0].collection_index,
                sfnt_magic, cmap_sz, ok ? "true" : "false");
    std::printf("[WP2.3-FAMILY] sfnt_named=%zu roboto=%s noto_cjk=%s roundtrip=%s ok=%s\n",
                named_faces, has_roboto_family ? "true" : "false", has_noto_cjk_family ? "true" : "false",
                roboto_chain.faces[0].family_name.c_str(), named_faces_ok ? "true" : "false");
    std::printf("[WP2.3-SHAPE] freetype_harfbuzz=%s iiii=%d WWWW=%d cells=%zu ok=%s\n",
                proportional_shape ? "PROPORTIONAL" : "FALLBACK", narrow_cx, wide_cx,
                shaped_advances.size(), proportional_shape ? "true" : "false");
    std::printf("[WP2.3-WEIGHT] regular_coverage=%llu bold_coverage=%llu ok=%s\n",
                static_cast<unsigned long long>(regular_coverage),
                static_cast<unsigned long long>(bold_coverage), weight_effect_ok ? "true" : "false");
    std::printf("[WP2.3-PREFIX] menu=&W:&O literal_amp=%s ok=%s\n",
                literal_amp_ok ? "true" : "false",
                (menu_text_exact && menu_marks && literal_amp_ok && no_prefix_ok) ? "true" : "false");
    return ok;
}

// ============================================================================
// WP2.4: B.3.1 IME Shadow State Machine, Two-Phase IMM32, DefWindowProcW WM_CHAR,
//        Caret Anchor, 256B Keyboard State, Wheel, Double-Click & Touch Modes
// ============================================================================
namespace wp24 {

std::u16string g_received_chars;
std::vector<uint32_t> g_received_msgs;
int32_t g_last_wheel_delta = 0;
bool g_got_dblclk = false;

int64_t ime_test_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    g_received_msgs.push_back(msg);
    if (msg == kWmChar) {
        g_received_chars.push_back(static_cast<char16_t>(wp));
        return 0;
    }
    if (msg == kWmMouseWheel) {
        g_last_wheel_delta = static_cast<int16_t>((wp >> 16) & 0xFFFFu);
        return 0;
    }
    if (msg == kWmLButtonDblClk) {
        g_got_dblclk = true;
        return 0;
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool run() {
    auto& wm = WindowManager::instance();
    auto& ime = ImeBridge::instance();
    wm.reset_for_tests();
    ime.reset_for_tests();
    wm.set_desktop_metrics(1280, 720, 2.0f);

    const uint64_t proc = wm.register_native_wndproc(&ime_test_wndproc);
    wm.register_class_w(u"P2AImeClass", proc);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"P2AImeClass", u"Editor", recomp::win32::kWsVisible, 100, 50, 600, 400, 0, 0);
    wm.set_focus(hwnd);
    wm.validate_rect(hwnd, nullptr);

    g_received_chars.clear();
    g_received_msgs.clear();

    // 1. Composing start + two-phase ImmGetCompositionStringW (must exclude NUL!)
    ime.on_set_composing_text(hwnd, u"ni", 2);
    const int32_t comp_bytes = ime.imm_get_composition_string_w(kGcsCompStr, nullptr, 0);
    char16_t comp_buf[8]{};
    const int32_t copied = ime.imm_get_composition_string_w(kGcsCompStr, comp_buf, sizeof(comp_buf));
    bool ok = (comp_bytes == 4 && copied == 4 && comp_buf[0] == u'n' && comp_buf[1] == u'i');

    // 2. Continue composing then commit Chinese "你好" -> DefWindowProcW auto-emits WM_CHAR!
    ime.on_set_composing_text(hwnd, u"nihao", 5);
    ime.on_commit_text(hwnd, u"\u4F60\u597D");
    // Idle commit -> direct WM_CHAR
    ime.on_commit_text(hwnd, u"OK");

    // Pump and dispatch posted messages
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        wm.dispatch_message(msg);
    }
    ok &= (g_received_chars == u"\u4F60\u597DOK");

    // 3. Delete surrounding text -> VK_BACK + VK_DELETE synthesis
    g_received_msgs.clear();
    ime.on_delete_surrounding_text(hwnd, 2, 1);
    int back_downs = 0, del_downs = 0;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message == kWmKeyDown && msg.wParam == kVkBack) ++back_downs;
        if (msg.message == kWmKeyDown && msg.wParam == kVkDelete) ++del_downs;
    }
    ok &= (back_downs == 2 && del_downs == 1);

    // 4. Caret anchor DPI scaling (window at (100,50) + caret (20,30) * dpi 2.0 => phys (240, 160))
    CaretAnchorPx got_anchor{};
    ime.set_caret_anchor_callback([&](const CaretAnchorPx& a) { got_anchor = a; });
    ime.set_caret_pos(hwnd, 20, 30, 18);
    ok &= (got_anchor.left_px == 240.0f && got_anchor.top_px == 160.0f && got_anchor.bottom_px == 196.0f);
    // Win32 caret activation is the non-blocking host signal for requesting
    // the Android soft keyboard when SAI enters its text editing mode.
    const uint64_t anchor_generation = ime.host_state().caret_anchor_generation;
    const uint64_t request_before = ime.host_state().soft_keyboard_generation;
    ime.on_create_caret(hwnd, 1, 20);
    ime.on_show_caret(hwnd);
    const auto caret_active = ime.host_state();
    ime.on_hide_caret(hwnd);
    const auto caret_hidden = ime.host_state();
    ime.on_show_caret(hwnd);
    const auto caret_shown_again = ime.host_state();
    ime.on_destroy_caret();
    const auto caret_destroyed = ime.host_state();
    ok &= (anchor_generation == 1 && caret_active.create_caret_calls == 1 &&
           caret_active.show_caret_calls == 1 && caret_active.caret_visible &&
           caret_active.soft_keyboard_generation == request_before + 2 &&
           !caret_hidden.caret_visible &&
           caret_shown_again.soft_keyboard_generation == request_before + 3 &&
           caret_destroyed.destroy_caret_calls == 1 && !caret_destroyed.caret_visible);

    // 5. 256B keyboard state + mouse wheel (120) + double-click + virtual touchpad
    ime.on_key_event(hwnd, kVkControl, 0x1Du, true, true);
    ok &= ((ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) != 0);
    ime.on_key_event(hwnd, kVkControl, 0x1Du, false, true);
    ok &= ((ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) == 0);

    g_last_wheel_delta = 0;
    g_got_dblclk = false;
    ime.on_physical_mouse_wheel(1.0f, 0.0f, 300.0f, 200.0f, 100u);
    ime.on_physical_mouse_button(0, true, 300.0f, 200.0f, 110u);
    ime.on_physical_mouse_button(0, false, 300.0f, 200.0f, 120u);
    ime.on_physical_mouse_button(0, true, 302.0f, 200.0f, 200u);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        wm.dispatch_message(msg);
    }
    ok &= (g_last_wheel_delta == 120 && g_got_dblclk);

    ime.set_touch_mode(TouchMode::VirtualTouchpad);
    ime.on_touch_event(false, false, 0.0f, 0.0f, 40.0f, 30.0f, 250u);
    ok &= (ime.touch_mode() == TouchMode::VirtualTouchpad);

    std::printf("[WP2.4-IME] comp_bytes=%d chars_len=%zu wheel=%d dblclk=%d caret=(%.0f,%.0f) caret_hook=%s ok=%s\n",
                comp_bytes, g_received_chars.size(), g_last_wheel_delta, g_got_dblclk ? 1 : 0,
                got_anchor.left_px, got_anchor.top_px,
                caret_shown_again.soft_keyboard_generation == request_before + 3 ? "true" : "false",
                ok ? "true" : "false");
    return ok;
}

} // namespace wp24

bool test_queue_coalescing_and_nc_hit_cache() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(800, 600, 1.0f);

    static int g_nchittest_calls = 0;
    g_nchittest_calls = 0;

    // Register a custom top-level class with a 40px top caption bar, 8px
    // left/right/bottom borders, a 4px top resize edge, and a 24x24 close
    // button at [368, 392) x [8, 32).
    const uint64_t nc_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            auto& wmgr = WindowManager::instance();
            if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                auto* rc = reinterpret_cast<WinRect*>(static_cast<uintptr_t>(lp));
                rc->left += 8;
                rc->top += 40;
                rc->right -= 8;
                rc->bottom -= 8;
                return 0;
            }
            if (msg == kWmNcHitTest) {
                ++g_nchittest_calls;
                WinRect wr{};
                if (!wmgr.get_window_rect(hwnd, &wr)) return 1;
                const int32_t sx = static_cast<int16_t>(static_cast<uint16_t>(lp & 0xFFFF));
                const int32_t sy = static_cast<int16_t>(static_cast<uint16_t>((lp >> 16) & 0xFFFF));
                const int32_t lx = sx - wr.left;
                const int32_t ly = sy - wr.top;
                const int32_t w = wr.right - wr.left;
                const int32_t h = wr.bottom - wr.top;
                if (ly < 4) return 12; // HTTOP
                if (lx < 8) return 10; // HTLEFT
                if (lx >= w - 8) return 11; // HTRIGHT
                if (ly >= h - 8) return 15; // HTBOTTOM
                if (ly < 40) {
                    if (lx >= 368 && lx < 392 && ly >= 8 && ly < 32) return 20; // HTCLOSE
                    return 2; // HTCAPTION
                }
                return 1; // HTCLIENT
            }
            return wmgr.def_window_proc_w(hwnd, msg, wp, lp);
        });

    wm.register_class_w(u"NcCoalesceHost", nc_proc);
    const uint64_t w1 = wm.create_window_ex_w(
        0, u"NcCoalesceHost", u"Host", recomp::win32::kWsVisible, 100, 50, 400, 200, 0);
    const uint64_t child = wm.create_window_ex_w(
        0, u"NcCoalescePlain", u"Child",
        recomp::win32::kWsChild | recomp::win32::kWsVisible, 10, 10, 120, 60, w1);
    bool ok = (w1 != 0 && child != 0);

    // 1. WM_NCMOUSEMOVE tail coalescing
    for (int i = 0; i < 5; ++i) {
        wm.post_message_hwnd(w1, kWmNcMouseMove, 2ULL, static_cast<int64_t>(100 + i));
    }
    WinMsg64 m{};
    ok &= wm.fetch_message(&m, w1, kWmNcMouseMove, kWmNcMouseMove, false, true);
    ok &= (m.message == kWmNcMouseMove && m.lParam == 104LL);
    ok &= !wm.fetch_message(&m, w1, kWmNcMouseMove, kWmNcMouseMove, false, true);

    // 2. WM_MOVE coalescing across interleaved unrelated-window message
    wm.post_message_hwnd(w1, kWmMove, 0ULL, 10LL);
    wm.post_message_hwnd(child, kWmUser + 1u, 0ULL, 77LL);
    wm.post_message_hwnd(w1, kWmMove, 0ULL, 20LL);
    wm.post_message_hwnd(w1, kWmMove, 0ULL, 30LL);
    ok &= wm.fetch_message(&m, w1, kWmMove, kWmMove, false, true);
    ok &= (m.message == kWmMove && m.lParam == 30LL);
    ok &= !wm.fetch_message(&m, w1, kWmMove, kWmMove, false, true);
    ok &= wm.fetch_message(&m, child, kWmUser + 1u, kWmUser + 1u, false, true);

    // 3. WM_MOUSEWHEEL same-direction delta accumulation & opposite-direction separation
    const uint64_t wp_pos = (static_cast<uint64_t>(static_cast<uint16_t>(int16_t{120})) << 16) | 0x0008ULL;
    const uint64_t wp_neg = (static_cast<uint64_t>(static_cast<uint16_t>(int16_t{-120})) << 16) | 0x0008ULL;
    wm.post_message_hwnd(w1, kWmMouseWheel, wp_pos, 1000LL);
    wm.post_message_hwnd(w1, kWmMouseWheel, wp_pos, 1005LL);
    wm.post_message_hwnd(w1, kWmMouseWheel, wp_neg, 1010LL);
    ok &= wm.fetch_message(&m, w1, kWmMouseWheel, kWmMouseWheel, false, true);
    ok &= (static_cast<int16_t>((m.wParam >> 16) & 0xFFFFULL) == 240 &&
           (m.wParam & 0xFFFFULL) == 0x0008ULL && m.lParam == 1005LL);
    ok &= wm.fetch_message(&m, w1, kWmMouseWheel, kWmMouseWheel, false, true);
    ok &= (static_cast<int16_t>((m.wParam >> 16) & 0xFFFFULL) == -120 && m.lParam == 1010LL);
    ok &= !wm.fetch_message(&m, w1, kWmMouseWheel, kWmMouseWheel, false, true);

    // 4. WM_POINTERUPDATE must NEVER be coalesced (preserves stylus stroke fidelity)
    for (int i = 0; i < 3; ++i) {
        wm.post_message_hwnd(w1, kWmPointerUpdate, 1ULL, static_cast<int64_t>(500 + i));
    }
    for (int i = 0; i < 3; ++i) {
        ok &= wm.fetch_message(&m, w1, kWmPointerUpdate, kWmPointerUpdate, false, true);
        ok &= (m.lParam == static_cast<int64_t>(500 + i));
    }
    ok &= !wm.fetch_message(&m, w1, kWmPointerUpdate, kWmPointerUpdate, false, true);

    // 5. All-HTCLIENT child window stays ready across InvalidateRect & request_nonclient_paint
    wm.rebuild_nonclient_hit_cache(child);
    ok &= wm.nonclient_hit_cache_ready(child);
    wm.invalidate_rect(child, nullptr);
    ok &= wm.nonclient_hit_cache_ready(child);
    wm.request_nonclient_paint(child, false);
    ok &= wm.nonclient_hit_cache_ready(child);

    // 6. Coarse-to-fine NC hit-test cache: exact 4px hit codes with far fewer WM_NCHITTEST calls
    g_nchittest_calls = 0;
    wm.invalidate_nonclient_hit_cache(w1);
    wm.rebuild_nonclient_hit_cache(w1);
    const int calls = g_nchittest_calls;
    ok &= wm.nonclient_hit_cache_ready(w1);
    // Brute-force 4px non-client cells for 400x200 with (8,40,392,192) client is ~1440 calls.
    ok &= (calls > 0 && calls < 750);
    // Verify exact hit codes in screen coordinates (window at 100, 50):
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 200, 50 + 2) == 12);   // HTTOP
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 200, 50 + 20) == 2);   // HTCAPTION
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 378, 50 + 20) == 20);  // HTCLOSE
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 4, 50 + 100) == 10);   // HTLEFT
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 396, 50 + 100) == 11); // HTRIGHT
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 200, 50 + 196) == 15); // HTBOTTOM
    ok &= (wm.nonclient_hit_test_cached(w1, 100 + 200, 50 + 100) == 1);  // HTCLIENT

    std::printf("[QUEUE-COALESCE-NCHIT] nchittest_calls=%d ok=%s\n", calls, ok ? "true" : "false");
    wm.destroy_window(w1);
    wm.reset_for_tests();
    return ok;
}

bool test_sfl_host_menu_injection_and_desktop_resize() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto& vma = recomp::mem::GuestVmaManager::instance();
    wm.reset_for_tests();
    recomp::os::register_application_hle();
    recomp::os::reset_win32_hle_telemetry();
    recomp::apps::set_sai2_sfl_menu_layout_for_tests({});
    recomp::apps::configure_application_host_menu(false, {});

    const uint64_t scratch_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (!scratch_va) return false;
    const uint64_t stack_va = scratch_va + 0x4000ULL;
    const uint64_t data_va = scratch_va + 0x6000ULL;

    auto call_u32 = [&](const char* sym, uint64_t p1 = 0, uint64_t p2 = 0, uint64_t p3 = 0,
                        uint64_t p4 = 0, uint64_t p5 = 0, uint64_t p6 = 0, uint64_t p7 = 0,
                        uint64_t p8 = 0, uint64_t p9 = 0, uint64_t p10 = 0, uint64_t p11 = 0,
                        uint64_t p12 = 0) -> uint64_t {
        const uint64_t stub = mm.lookup_hle_stub_va("user32.dll", sym);
        if (!stub) return 0;
        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_va;
        recomp::mem_w<uint64_t>(stack_va, 0x000000007F00BEE8ULL);
        ctx.gpr[1] = p1;
        ctx.gpr[2] = p2;
        ctx.gpr[8] = p3;
        ctx.gpr[9] = p4;
        recomp::mem_w<uint64_t>(stack_va + 0x28ULL, p5);
        recomp::mem_w<uint64_t>(stack_va + 0x30ULL, p6);
        recomp::mem_w<uint64_t>(stack_va + 0x38ULL, p7);
        recomp::mem_w<uint64_t>(stack_va + 0x40ULL, p8);
        recomp::mem_w<uint64_t>(stack_va + 0x48ULL, p9);
        recomp::mem_w<uint64_t>(stack_va + 0x50ULL, p10);
        recomp::mem_w<uint64_t>(stack_va + 0x58ULL, p11);
        recomp::mem_w<uint64_t>(stack_va + 0x60ULL, p12);
        mm.try_dispatch_hle(&ctx, stub);
        return ctx.gpr[0];
    };

    auto call_u32_with_ctx = [&](const char* sym, uint64_t p1 = 0, uint64_t p2 = 0, uint64_t p3 = 0,
                                 uint64_t p4 = 0) -> uint64_t {
        const uint64_t stub = mm.lookup_hle_stub_va("user32.dll", sym);
        if (!stub) return 0;
        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_va;
        recomp::mem_w<uint64_t>(stack_va, 0x000000007F00BEE8ULL);
        ctx.gpr[1] = p1;
        ctx.gpr[2] = p2;
        ctx.gpr[8] = p3;
        ctx.gpr[9] = p4;
        recomp::CPUContext* prev_ctx = t_current_ctx;
        t_current_ctx = &ctx;
        mm.try_dispatch_hle(&ctx, stub);
        t_current_ctx = prev_ctx;
        return ctx.gpr[0];
    };

    struct TestMenuInfoW64 {
        uint32_t cbSize;
        uint32_t fMask;
        uint32_t dwStyle;
        uint32_t cyMax;
        uint64_t hbrBack;
        uint32_t dwContextHelpID;
        uint64_t dwMenuData;
    };
    struct TestMenuItemInfoW64 {
        uint32_t cbSize;
        uint32_t fMask;
        uint32_t fType;
        uint32_t fState;
        uint32_t wID;
        uint64_t hSubMenu;
        uint64_t hbmpChecked;
        uint64_t hbmpUnchecked;
        uint64_t dwItemData;
        uint64_t dwTypeData;
        uint32_t cch;
        uint64_t hbmpItem;
    };

    bool ok = !recomp::apps::is_application_host_menu_supported();
    recomp::apps::set_sai2_sfl_menu_layout_for_tests(recomp::apps::SflMenuLayout{true, 0x200AAu});
    ok &= recomp::apps::is_application_host_menu_supported();

    wm.set_desktop_metrics(1280, 720, 1.0f);
    // Simulate a real Guest WndProc that clobbers volatile Win64 R8/R9 inside
    // WM_INITMENUPOPUP; u32_SendMessageW must preserve the original wParam HMENU.
    const uint64_t clobber_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmInitMenuPopup && t_current_ctx) {
                t_current_ctx->gpr[8] = 0xDEADBEEFCAFEBABEULL;
                t_current_ctx->gpr[9] = 0x1122334455667788ULL;
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"HostMenuMain", clobber_proc);
    const uint64_t cls_va = data_va;
    const uint64_t title_va = data_va + 0x100ULL;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(cls_va)), u"HostMenuMain", 13 * sizeof(char16_t));
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(title_va)), u"SAI2", 5 * sizeof(char16_t));
    const uint64_t primary = call_u32(
        "CreateWindowExW", 0, cls_va, title_va,
        recomp::win32::kWsOverlappedWindow | recomp::win32::kWsVisible,
        0, 0, 800, 600, 0, 0, 0, 0);
    ok &= (primary != 0);
    call_u32("ShowWindow", primary, recomp::win32::kSwShowMaximized);

    const uint64_t h_other = call_u32("CreatePopupMenu");
    const uint64_t h_window = call_u32("CreatePopupMenu");
    ok &= (h_other != 0 && h_window != 0);

    auto set_menu_data = [&](uint64_t hmenu, uint32_t id) {
        TestMenuInfoW64 mi{};
        mi.cbSize = sizeof(mi);
        mi.fMask = 0x00000008u; // MIM_MENUDATA
        mi.dwMenuData = id;
        const uint64_t mi_va = data_va + 0x200ULL;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(mi_va)), &mi, sizeof(mi));
        return call_u32("SetMenuInfo", hmenu, mi_va) != 0;
    };
    auto insert_native_item = [&](uint64_t hmenu, uint32_t pos, uint32_t wid, const char16_t* text) {
        const uint64_t str_va = data_va + 0x300ULL;
        const size_t len = std::char_traits<char16_t>::length(text);
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(str_va)), text, (len + 1u) * sizeof(char16_t));
        TestMenuItemInfoW64 mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = 0x00000042u | 0x00000100u; // MIIM_STRING | MIIM_ID | MIIM_FTYPE
        mii.fType = 0;
        mii.wID = wid;
        mii.dwTypeData = str_va;
        const uint64_t mii_va = data_va + 0x400ULL;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(mii_va)), &mii, sizeof(mii));
        return call_u32("InsertMenuItemW", hmenu, pos, 1, mii_va) != 0;
    };
    auto query_item = [&](uint64_t hmenu, uint32_t pos, TestMenuItemInfoW64& out, std::u16string& out_text) {
        const uint64_t mii_va = data_va + 0x500ULL;
        const uint64_t txt_va = data_va + 0x600ULL;
        std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(txt_va)), 0, 256);
        TestMenuItemInfoW64 mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = 0x000001FFu; // all fields
        mii.dwTypeData = txt_va;
        mii.cch = 120;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(mii_va)), &mii, sizeof(mii));
        if (call_u32("GetMenuItemInfoW", hmenu, pos, 1, mii_va) == 0) return false;
        std::memcpy(&out, reinterpret_cast<const void*>(static_cast<uintptr_t>(mii_va)), sizeof(out));
        out_text = reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(txt_va));
        return true;
    };

    ok &= set_menu_data(h_other, 0x200AAu);
    ok &= set_menu_data(h_window, 0x200A9u);
    ok &= insert_native_item(h_other, 0, 0x201E6u, u"Options...");
    ok &= insert_native_item(h_other, 1, 0x201E7u, u"System ID...");
    ok &= insert_native_item(h_window, 0, 0x201AAu, u"FullScreen");

    std::vector<recomp::host::HostMenuEntry> entries;
    entries.push_back(recomp::host::HostMenuEntry{1u, "Toggle &IME", "", false, false, true, false});
    entries.push_back(recomp::host::HostMenuEntry{3u, "English", "Language", true, false, true, false});
    entries.push_back(recomp::host::HostMenuEntry{4u, "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "Language", true, true, true, false});
    entries.push_back(recomp::host::HostMenuEntry{10u, "Show Top Toolbar", "", true, false, true, true});
    recomp::apps::configure_application_host_menu(true, entries);

    // Startup menu construction before WM_INITMENUPOPUP stays strictly native.
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_other)) == 2);

    // WM_INITMENUPOPUP injects the host section cleanly into Other, not Window,
    // even when Guest WndProc clobbers volatile R8/R9 on t_current_ctx.
    call_u32_with_ctx("SendMessageW", primary, kWmInitMenuPopup, h_other, 0);
    call_u32_with_ctx("SendMessageW", primary, kWmInitMenuPopup, h_window, 0);
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_window)) == 1);
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_other)) == 7);

    TestMenuItemInfoW64 item{};
    std::u16string text;
    ok &= query_item(h_other, 2, item, text) && item.fType == 0x800u &&
          item.wID == recomp::apps::kSai2HostMenuSeparatorId;
    ok &= query_item(h_other, 3, item, text) && item.wID == 0x28101u &&
          text == u"Toggle &&IME" && item.hbmpItem == 0ULL;
    ok &= query_item(h_other, 4, item, text) && item.hSubMenu != 0 &&
          text == u"Language" && item.wID == recomp::apps::kSai2HostMenuSubmenuBase;
    const uint64_t lang_sub = item.hSubMenu;
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", lang_sub)) == 2);
    ok &= query_item(lang_sub, 0, item, text) && item.wID == 0x28103u &&
          text == u"English" && item.hbmpItem == 3ULL && (item.fState & 0x8u) == 0u;
    ok &= query_item(lang_sub, 1, item, text) && item.wID == 0x28104u &&
          item.hbmpItem == 3ULL && (item.fState & 0x8u) == 0x8u;
    ok &= query_item(h_other, 5, item, text) && item.fType == 0x800u;
    ok &= query_item(h_other, 6, item, text) && item.wID == 0x2810Au &&
          text == u"Show Top Toolbar" && item.hbmpItem == 3ULL && (item.fState & 0x8u) == 0u;

    // Repeated GetMenuItemCount on open menu preserves submenu handle stability.
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_other)) == 7);
    ok &= query_item(h_other, 4, item, text) && item.hSubMenu == lang_sub;

    // Re-opening via WM_INITMENUPOPUP is idempotent (no duplicate items).
    call_u32("SendMessageW", primary, kWmInitMenuPopup, h_other, 0);
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_other)) == 7);

    // WM_COMMAND interception: host range invokes callback and is not queued;
    // native SAI2 command IDs still pass through untouched.
    static std::vector<uint32_t> g_menu_actions;
    g_menu_actions.clear();
    recomp::apps::set_application_host_menu_action_callback(
        [](uint32_t action_id) { g_menu_actions.push_back(action_id); });
    ok &= (call_u32("PostMessageW", primary, kWmCommand, 0x28104u, 0) == 1ULL);
    ok &= (call_u32("SendMessageW", primary, kWmCommand, 0x2810Au, 0) == 0ULL);
    ok &= (g_menu_actions.size() == 2u && g_menu_actions[0] == 4u && g_menu_actions[1] == 10u);

    WinMsg64 qmsg{};
    ok &= !wm.fetch_message(&qmsg, primary, kWmCommand, kWmCommand, false, true);
    ok &= (call_u32("PostMessageW", primary, kWmCommand, 0x201E6u, 0) == 1ULL);
    ok &= (g_menu_actions.size() == 2u);
    ok &= wm.fetch_message(&qmsg, primary, kWmCommand, kWmCommand, false, true) &&
          qmsg.wParam == 0x201E6u;

    // Disabling injection cleanly restores native-only Other menu.
    recomp::apps::configure_application_host_menu(false, {});
    call_u32("SendMessageW", primary, kWmInitMenuPopup, h_other, 0);
    ok &= (static_cast<int32_t>(call_u32("GetMenuItemCount", h_other)) == 2);

    // Live desktop resize: toggling Kotlin chrome updates desktop metrics,
    // open WinTab contexts, and the maximized primary HWND on the Guest safe point.
    auto& wt = recomp::wintab::WinTabManager::instance();
    wt.set_logical_desktop(1280, 720);
    auto wt_lc = wt.make_default_context(true);
    const uint64_t hctx = wt.wt_open_w(primary, wm.get_window_owner_tid(primary), &wt_lc, true);
    ok &= (hctx != 0);
    wm.set_desktop_metrics(1280, 800, 1.0f);
    wt.set_logical_desktop(1280, 800);
    const auto active_wt = wt.active_context();
    ok &= (active_wt && active_wt->lc.lcOutExtY == -(800 * recomp::wintab::kSubpixelScale) &&
           active_wt->lc.lcSysExtY == 800);
    wt.wt_close(hctx);
    recomp::apps::notify_application_desktop_metrics_changed();
    const uint64_t msg_va = data_va + 0x900ULL;
    ok &= (call_u32("GetMessageW", msg_va, 0, 0, 0) == 1ULL);
    WinRect resized_rect{};
    ok &= wm.get_window_rect(primary, &resized_rect) &&
          (resized_rect.bottom - resized_rect.top) == 800;

    call_u32("DestroyMenu", h_other);
    call_u32("DestroyMenu", h_window);
    call_u32("DestroyWindow", primary);
    recomp::apps::set_application_host_menu_action_callback(nullptr);
    recomp::apps::configure_application_host_menu(false, {});
    recomp::apps::set_sai2_sfl_menu_layout_for_tests({});
    recomp::os::reset_win32_hle_telemetry();
    wm.reset_for_tests();
    vma.virtual_free(scratch_va, 0, recomp::mem::kMemRelease);
    std::printf("[SFL-HOST-MENU-RESIZE] injected_submenu_cmd_intercept_live_resize=%s\n",
                ok ? "true" : "false");
    return ok;
}

bool test_fullscreen_windowposchanging_and_framechanged() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(1280, 720, 1.0f);

    static int32_t g_fs_mode = 0; // 0 = normal (frame_x=6, top=80), 1 = no title (0, 44), 2 = pure (0, 0)
    static int32_t g_fs_size_w = 0;
    static int32_t g_fs_size_h = 0;
    static int32_t g_fs_size_calls = 0;
    static int32_t g_fs_changing_calls = 0;
    g_fs_mode = 0;
    g_fs_size_w = 0;
    g_fs_size_h = 0;
    g_fs_size_calls = 0;
    g_fs_changing_calls = 0;

    struct TestWindowPos64 {
        uint64_t hwnd;
        uint64_t hwnd_insert_after;
        int32_t x, y, cx, cy;
        uint32_t flags;
        uint32_t reserved;
    };
    const uint64_t proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmWindowPosChanging && lp != 0) {
                ++g_fs_changing_calls;
                auto* pos = reinterpret_cast<TestWindowPos64*>(static_cast<uintptr_t>(lp));
                pos->flags &= ~0x0003u; // clear SWP_NOSIZE | SWP_NOMOVE like SFL 0x140243b10
                if (g_fs_mode != 0) {
                    pos->x = 0;
                    pos->y = 0;
                    pos->cx = 1280;
                    pos->cy = 720;
                } else {
                    pos->x = -6;
                    pos->y = 0;
                    pos->cx = 1292;
                    pos->cy = 720;
                }
                return 0;
            }
            if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
                if (g_fs_mode == 0) {
                    params->rgrc[0].left += 6;
                    params->rgrc[0].top += 80;
                    params->rgrc[0].right -= 6;
                } else if (g_fs_mode == 1) {
                    params->rgrc[0].top += 44;
                }
                return 0;
            }
            if (msg == kWmSize) {
                ++g_fs_size_calls;
                g_fs_size_w = static_cast<int32_t>(static_cast<uint16_t>(lp & 0xFFFF));
                g_fs_size_h = static_cast<int32_t>(static_cast<uint16_t>((lp >> 16) & 0xFFFF));
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"SflFullscreenSim", proc);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"SflFullscreenSim", u"Main",
        recomp::win32::kWsOverlappedWindow | recomp::win32::kWsVisible,
        40, 40, 800, 600, 0);
    bool ok = (hwnd != 0);
    wm.show_window(hwnd, kSwShowMaximized);
    WinRect wr{};
    WinRect cb{};
    ok &= wm.get_window_rect(hwnd, &wr) && wr.left == -6 && wr.right == 1286 && wr.bottom == 720;
    ok &= wm.get_client_bounds(hwnd, &cb) && cb.left == 6 && cb.top == 80;

    // Mode 0 -> Mode 1 via SetWindowPos(..., 0x3f): WM_WINDOWPOSCHANGING must
    // snap outer rect to exact monitor (0, 0, 1280, 720), drop titlebar inset,
    // and deliver WM_SIZE with the larger client height (720 - 44 = 676).
    g_fs_mode = 1;
    g_fs_size_calls = 0;
    ok &= wm.set_window_pos(hwnd, 0, 0, 0, 0, 0x3fu);
    ok &= (g_fs_changing_calls >= 1);
    ok &= wm.get_window_rect(hwnd, &wr) && wr.left == 0 && wr.top == 0 &&
          wr.right == 1280 && wr.bottom == 720;
    ok &= wm.get_client_bounds(hwnd, &cb) && cb.left == 0 && cb.top == 44;
    ok &= (g_fs_size_calls >= 1 && g_fs_size_w == 1280 && g_fs_size_h == 676);

    // Mode 1 -> Mode 2 via SetWindowPos(..., 0x3f): outer rect is unchanged
    // (0, 0, 1280, 720), only client top inset changes 44 -> 0. SWP_FRAMECHANGED
    // must still trigger WM_SIZE with (1280, 720).
    g_fs_mode = 2;
    g_fs_size_calls = 0;
    ok &= wm.set_window_pos(hwnd, 0, 0, 0, 0, 0x3fu);
    ok &= wm.get_window_rect(hwnd, &wr) && wr.left == 0 && wr.top == 0 &&
          wr.right == 1280 && wr.bottom == 720;
    ok &= wm.get_client_bounds(hwnd, &cb) && cb.left == 0 && cb.top == 0;
    ok &= (g_fs_size_calls >= 1 && g_fs_size_w == 1280 && g_fs_size_h == 720);

    // Mode 2 -> Mode 0 via SetWindowPos(..., 0x3f): restores border overhang and
    // titlebar + menubar insets with updated WM_SIZE.
    g_fs_mode = 0;
    g_fs_size_calls = 0;
    ok &= wm.set_window_pos(hwnd, 0, 0, 0, 0, 0x3fu);
    ok &= wm.get_window_rect(hwnd, &wr) && wr.left == -6 && wr.top == 0 &&
          wr.right == 1286 && wr.bottom == 720;
    ok &= wm.get_client_bounds(hwnd, &cb) && cb.left == 6 && cb.top == 80;
    ok &= (g_fs_size_calls >= 1 && g_fs_size_w == 1280 && g_fs_size_h == 640);

    // SFL virtual style policy preserves WS_MAXIMIZE while stripping min/max
    // caption boxes for AndroidFullscreenHud.
    const recomp::apps::SflWindowInfoLayout layout{true, 0xc0u, 0x00030000u, 0x21000000u};
    const uint32_t next_style = recomp::apps::apply_sai2_sfl_virtual_style_policy(
        0x14CF0000u, 0x15CF0000u, /*primary=*/true, /*restrict_caption_actions=*/true, layout);
    ok &= ((next_style & recomp::win32::kWsMaximize) != 0);
    ok &= ((next_style & (recomp::win32::kWsMinimizeBox | recomp::win32::kWsMaximizeBox)) == 0);

    wm.destroy_window(hwnd);
    wm.reset_for_tests();
    std::printf("[FULLSCREEN-POSCHANGING] mode_0_1_2_0_wm_size_and_ws_maximize=%s\n",
                ok ? "true" : "false");
    return ok;
}

bool test_nested_enum_child_swp_noredraw_and_rdw_frame() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& gdi = GdiManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(1280, 720, 1.0f);

    static std::unordered_map<uint64_t, int> g_nccalc_counts;
    static std::unordered_map<uint64_t, int> g_ncpaint_counts;
    static std::unordered_map<uint64_t, int> g_paint_counts;
    static bool g_draw_in_ncpaint = false;
    static uint64_t g_hide_on_show_hwnd = 0;
    g_nccalc_counts.clear();
    g_ncpaint_counts.clear();
    g_paint_counts.clear();
    g_draw_in_ncpaint = false;
    g_hide_on_show_hwnd = 0;

    const uint64_t proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmShowWindow && wp != 0 && g_hide_on_show_hwnd != 0) {
                const uint64_t target = g_hide_on_show_hwnd;
                g_hide_on_show_hwnd = 0;
                WindowManager::instance().show_window(target, kSwHide);
                return 0;
            }
            if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                ++g_nccalc_counts[hwnd];
                auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
                params->rgrc[0].left += 2;
                params->rgrc[0].top += 2;
                params->rgrc[0].right -= 2;
                params->rgrc[0].bottom -= 2;
                return 0;
            }
            if (msg == kWmNcPaint) {
                ++g_ncpaint_counts[hwnd];
                if (g_draw_in_ncpaint) {
                    auto& g = GdiManager::instance();
                    const uint64_t hdc = g.get_window_dc(hwnd);
                    const uint64_t br = g.create_solid_brush(0x00445566u);
                    WinRect r{0, 0, 2, 20};
                    g.fill_rect(hdc, r, br);
                    g.delete_object(br);
                    g.release_dc(hwnd, hdc);
                }
                return 0;
            }
            if (msg == kWmPaint) {
                ++g_paint_counts[hwnd];
                WindowManager::instance().validate_rect(hwnd, nullptr);
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"NestedNcSim", proc);

    // 4-level hierarchy simulating main_hwnd -> scroll -> host -> panel -> brush_view
    // plus a hidden sibling panel with a visible child to verify visibility & ancestor filtering.
    const uint64_t main_hwnd = wm.create_window_ex_w(
        0, u"NestedNcSim", u"Main", recomp::win32::kWsOverlappedWindow,
        0, 0, 800, 600, 0);
    const uint64_t scroll = wm.create_window_ex_w(
        0, u"NestedNcSim", u"Scroll", recomp::win32::kWsChild | recomp::win32::kWsVisible,
        0, 0, 760, 560, main_hwnd);
    const uint64_t host = wm.create_window_ex_w(
        0, u"NestedNcSim", u"Host", recomp::win32::kWsChild | recomp::win32::kWsVisible,
        0, 0, 300, 540, scroll);
    const uint64_t panel = wm.create_window_ex_w(
        0, u"NestedNcSim", u"Panel", recomp::win32::kWsChild | recomp::win32::kWsVisible,
        0, 0, 280, 500, host);
    const uint64_t brush_view = wm.create_window_ex_w(
        0, u"NestedNcSim", u"BrushView", recomp::win32::kWsChild | recomp::win32::kWsVisible,
        0, 0, 260, 480, panel);
    const uint64_t hidden_panel = wm.create_window_ex_w(
        0, u"NestedNcSim", u"HiddenPanel", recomp::win32::kWsChild,
        0, 0, 280, 100, host);
    const uint64_t hidden_leaf = wm.create_window_ex_w(
        0, u"NestedNcSim", u"HiddenLeaf", recomp::win32::kWsChild | recomp::win32::kWsVisible,
        0, 0, 240, 80, hidden_panel);

    bool ok = (main_hwnd != 0 && scroll != 0 && host != 0 &&
               panel != 0 && brush_view != 0 && hidden_panel != 0 && hidden_leaf != 0);
    uint32_t sub_fail = 0;
    auto check_step = [&](int bit, bool cond) {
        if (!cond) {
            sub_fail |= (1u << bit);
            ok = false;
        }
    };

    // 1. Direct children vs recursive pre-order descendants (EnumChildWindows semantics),
    //    including parent == 0 top-level enumeration.
    const auto direct = wm.get_child_windows(main_hwnd);
    check_step(0, direct.size() == 1 && direct[0] == scroll);

    const auto descendants = wm.get_descendant_windows(main_hwnd);
    const std::vector<uint64_t> expected_desc{scroll, host, panel, brush_view, hidden_panel, hidden_leaf};
    check_step(1, descendants == expected_desc);

    const auto top_levels = wm.get_descendant_windows(0);
    check_step(2, top_levels.size() == 1 && top_levels[0] == main_hwnd);

    // Snapshot safety: mutating children during iteration must not corrupt the returned list.
    size_t visited = 0;
    uint64_t temp_child = 0;
    for (uint64_t ch : wm.get_descendant_windows(main_hwnd)) {
        ++visited;
        if (ch == host) {
            temp_child = wm.create_window_ex_w(
                0, u"NestedNcSim", u"Temp", recomp::win32::kWsChild,
                0, 0, 40, 40, host);
        }
    }
    check_step(3, visited == expected_desc.size() && temp_child != 0);
    wm.destroy_window(temp_child);

    // 2. ShowWindow hidden -> visible recursively syncs needs_paint & WM_NCPAINT to visible descendants,
    //    re-snapshots after WM_SHOWWINDOW, and guards hidden ancestors / SWP_SHOWWINDOW parity.
    g_ncpaint_counts.clear();
    int wakeup_count = 0;
    wm.set_present_wakeup_callback([&]() { ++wakeup_count; });
    wm.show_window(main_hwnd, kSwShow);
    check_step(4, g_ncpaint_counts[main_hwnd] == 1 &&
           g_ncpaint_counts[scroll] == 1 &&
           g_ncpaint_counts[host] == 1 &&
           g_ncpaint_counts[panel] == 1 &&
           g_ncpaint_counts[brush_view] == 1 &&
           g_ncpaint_counts[hidden_panel] == 0 &&
           g_ncpaint_counts[hidden_leaf] == 0 &&
           wakeup_count == 1);

    // Hidden ancestor guard: showing hidden_leaf or calling RedrawWindow(RDW_FRAME) on hidden_panel
    // while hidden_panel is hidden must not emit WM_NCPAINT or wake the compositor.
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    wm.show_window(hidden_leaf, kSwShow);
    wm.redraw_window(hidden_panel, nullptr, 0x481u);
    check_step(5, g_ncpaint_counts[hidden_panel] == 0 && g_ncpaint_counts[hidden_leaf] == 0 && wakeup_count == 0);

    // Re-showing a panel hidden during a theme switch (via ShowWindow and via SWP_SHOWWINDOW)
    // must recursively repaint its visible descendants in one coalesced wakeup.
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    wm.show_window(hidden_panel, kSwShow);
    check_step(6, g_ncpaint_counts[hidden_panel] == 1 && g_ncpaint_counts[hidden_leaf] == 1 && wakeup_count == 1);

    // If WM_SHOWWINDOW hides a child mid-transition, the re-snapshot must skip that child.
    wm.show_window(hidden_panel, kSwHide);
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    g_hide_on_show_hwnd = hidden_leaf;
    wm.show_window(hidden_panel, kSwShow);
    check_step(7, g_ncpaint_counts[hidden_panel] == 1 && g_ncpaint_counts[hidden_leaf] == 0 && wakeup_count == 1);
    wm.show_window(hidden_leaf, kSwShow);

    // SWP_SHOWWINDOW hidden -> visible parity with ShowWindow for descendants.
    wm.show_window(hidden_panel, kSwHide);
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    check_step(8, wm.set_window_pos(hidden_panel, 0, 0, 0, 0, 0x0043u /*SWP_SHOWWINDOW|SWP_NOSIZE|SWP_NOMOVE*/) &&
           g_ncpaint_counts[hidden_panel] == 1 && g_ncpaint_counts[hidden_leaf] == 1 && wakeup_count == 1);
    wm.show_window(hidden_panel, kSwHide);

    // Commit client surfaces on panel (container) and brush_view (leaf).
    for (uint64_t target : {panel, brush_view}) {
        PaintStruct64 ps{};
        const uint64_t hdc = gdi.begin_paint(target, &ps);
        const uint64_t br = gdi.create_solid_brush(0x00112233u);
        WinRect cr{0, 0, 256, 476};
        gdi.fill_rect(hdc, cr, br);
        gdi.delete_object(br);
        gdi.end_paint(target, &ps);
    }

    // 3. Standalone WM_NCPAINT via GetWindowDC + draw + ReleaseDC wakes compositor once,
    //    whereas releasing an untouched or fully-clipped nonclient_only_dc (Rectangle/LineTo) does not wake.
    wakeup_count = 0;
    {
        const uint64_t empty_nc_dc = gdi.get_window_dc(brush_view);
        gdi.release_dc(brush_view, empty_nc_dc);
    }
    check_step(9, wakeup_count == 0);
    {
        const uint64_t clipped_nc_dc = gdi.get_window_dc(brush_view);
        gdi.rectangle(clipped_nc_dc, -40, -40, -10, -10);
        gdi.move_to_ex(clipped_nc_dc, -30, -30);
        gdi.line_to(clipped_nc_dc, -5, -5);
        gdi.release_dc(brush_view, clipped_nc_dc);
    }
    check_step(10, wakeup_count == 0);
    {
        const uint64_t drawn_nc_dc = gdi.get_window_dc(brush_view);
        const uint64_t br = gdi.create_solid_brush(0x00778899u);
        WinRect nr{0, 0, 2, 40};
        gdi.fill_rect(drawn_nc_dc, nr, br);
        gdi.delete_object(br);
        gdi.release_dc(brush_view, drawn_nc_dc);
    }
    check_step(11, wakeup_count == 1);
    {
        const uint64_t line_nc_dc = gdi.get_window_dc(brush_view);
        gdi.move_to_ex(line_nc_dc, 0, 0);
        gdi.line_to(line_nc_dc, 10, 0);
        gdi.release_dc(brush_view, line_nc_dc);
    }
    check_step(12, wakeup_count == 2);

    // 4. EnumChildWindows + SetWindowPos(0x3f = NOSIZE|NOMOVE|NOZORDER|NOREDRAW|NOACTIVATE|FRAMECHANGED):
    //    WM_NCCALCSIZE reaches Depth 1..4, while SWP_NOREDRAW suppresses premature WM_NCPAINT,
    //    client needs_paint invalidation, and compositor wakeups.
    for (uint64_t h : {main_hwnd, scroll, host, panel, brush_view}) {
        wm.validate_rect(h, nullptr);
    }
    g_nccalc_counts.clear();
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    for (uint64_t ch : wm.get_descendant_windows(main_hwnd)) {
        check_step(13, wm.set_window_pos(ch, 0, 0, 0, 0, 0x3fu));
    }
    check_step(13, g_nccalc_counts[scroll] == 1 &&
           g_nccalc_counts[host] == 1 &&
           g_nccalc_counts[panel] == 1 &&
           g_nccalc_counts[brush_view] == 1 &&
           g_ncpaint_counts[scroll] == 0 &&
           g_ncpaint_counts[host] == 0 &&
           g_ncpaint_counts[panel] == 0 &&
           g_ncpaint_counts[brush_view] == 0 &&
           wakeup_count == 0);
    for (uint64_t h : {scroll, host, panel, brush_view}) {
        WinMsg64 probe{};
        check_step(14, !wm.fetch_message(&probe, h, kWmPaint, kWmPaint, false, false));
    }

    // apply_deferred_window_pos also honors SWP_NOREDRAW (0x3f) including client needs_paint.
    g_nccalc_counts.clear();
    g_ncpaint_counts.clear();
    wakeup_count = 0;
    std::vector<WindowManager::DeferredWindowPosItem> dwp_batch;
    for (uint64_t ch : {scroll, host, panel, brush_view}) {
        dwp_batch.push_back(WindowManager::DeferredWindowPosItem{ch, 0, 0, 0, 0, 0x3fu});
    }
    check_step(15, wm.apply_deferred_window_pos(dwp_batch) &&
           g_nccalc_counts[scroll] == 1 &&
           g_nccalc_counts[host] == 1 &&
           g_nccalc_counts[panel] == 1 &&
           g_nccalc_counts[brush_view] == 1 &&
           g_ncpaint_counts[scroll] == 0 &&
           g_ncpaint_counts[host] == 0 &&
           g_ncpaint_counts[panel] == 0 &&
           g_ncpaint_counts[brush_view] == 0 &&
           wakeup_count == 0);
    for (uint64_t h : {scroll, host, panel, brush_view}) {
        WinMsg64 probe{};
        check_step(16, !wm.fetch_message(&probe, h, kWmPaint, kWmPaint, false, false));
    }

    // 5. RedrawWindow(0x481 = RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME):
    //    WM_NCPAINT reaches main_hwnd and Depth 1..4 visible descendants, skips hidden_panel/hidden_leaf,
    //    and coalesces into a single compositor wakeup at batch end.
    g_ncpaint_counts.clear();
    g_draw_in_ncpaint = true;
    wakeup_count = 0;
    check_step(17, wm.redraw_window(main_hwnd, nullptr, 0x481u) &&
           g_ncpaint_counts[main_hwnd] == 1 &&
           g_ncpaint_counts[scroll] == 1 &&
           g_ncpaint_counts[host] == 1 &&
           g_ncpaint_counts[panel] == 1 &&
           g_ncpaint_counts[brush_view] == 1 &&
           g_ncpaint_counts[hidden_panel] == 0 &&
           g_ncpaint_counts[hidden_leaf] == 0 &&
           wakeup_count == 1);

    // Combined RDW_FRAME | RDW_UPDATENOW | RDW_INVALIDATE | RDW_ALLCHILDREN (0x581):
    // runs both NC and client WM_PAINT inside one unified present batch (1 wakeup).
    g_ncpaint_counts.clear();
    g_paint_counts.clear();
    wakeup_count = 0;
    check_step(18, wm.redraw_window(main_hwnd, nullptr, 0x581u) &&
           g_ncpaint_counts[brush_view] == 1 && g_paint_counts[brush_view] == 1 &&
           g_paint_counts[hidden_panel] == 0 && g_paint_counts[hidden_leaf] == 0 &&
           wakeup_count == 1);

    // 6. Container-window vs leaf-window NC-only commit after resize:
    //    6a. Container (panel, has child brush_view) forward order: WM_NCPAINT -> 0-draw EndPaint
    //        commits the surface while keeping has_full_paint == false (even across repeated 0-draw EndPaint).
    g_draw_in_ncpaint = false;
    {
        auto surf_before = gdi.find_committed_window_surface(panel);
        check_step(19, surf_before != nullptr && wm.move_window(panel, 0, 0, 284, 504, true));
        const uint64_t nc_dc = gdi.get_window_dc(panel);
        auto surf_resized = gdi.find_window_surface(panel);
        check_step(19, surf_resized != nullptr && surf_resized != surf_before);
        const uint64_t br = gdi.create_solid_brush(0x00223344u);
        gdi.fill_rect(nc_dc, WinRect{0, 0, 284, 2}, br);
        gdi.delete_object(br);
        gdi.release_dc(panel, nc_dc);
        // Must NOT commit before EndPaint (preserves no-flash invariant).
        check_step(20, gdi.find_committed_window_surface(panel) == surf_before);
        // Container WM_PAINT: BeginPaint + EndPaint with 0 client draws.
        PaintStruct64 ps{};
        gdi.begin_paint(panel, &ps);
        gdi.end_paint(panel, &ps);
        check_step(21, gdi.find_committed_window_surface(panel) == surf_resized &&
               !surf_resized->has_full_paint && !surf_resized->has_client_pixels);
        // A second 0-draw EndPaint must still not falsely mark has_full_paint.
        gdi.begin_paint(panel, &ps);
        gdi.end_paint(panel, &ps);
        check_step(22, !surf_resized->has_full_paint);
        // Subsequent standalone WM_NCPAINT (e.g. 2nd theme change) wakes compositor.
        wakeup_count = 0;
        const uint64_t nc_dc2 = gdi.get_window_dc(panel);
        const uint64_t br2 = gdi.create_solid_brush(0x00556677u);
        gdi.fill_rect(nc_dc2, WinRect{0, 0, 284, 2}, br2);
        gdi.delete_object(br2);
        gdi.release_dc(panel, nc_dc2);
        check_step(23, wakeup_count == 1);

        // 6b. Container reverse order: 0-draw BeginPaint/EndPaint BEFORE WM_NCPAINT
        //     must defer promotion until release_dc() sees drawn NC pixels.
        check_step(24, wm.move_window(panel, 0, 0, 286, 506, true));
        PaintStruct64 ps_rev{};
        gdi.begin_paint(panel, &ps_rev);
        auto surf_rev = gdi.find_window_surface(panel);
        check_step(24, surf_rev != nullptr && surf_rev != surf_resized);
        gdi.end_paint(panel, &ps_rev);
        check_step(24, gdi.find_committed_window_surface(panel) == surf_resized);
        wakeup_count = 0;
        const uint64_t nc_dc_rev = gdi.get_window_dc(panel);
        const uint64_t br_rev = gdi.create_solid_brush(0x00667788u);
        gdi.fill_rect(nc_dc_rev, WinRect{0, 0, 286, 2}, br_rev);
        gdi.delete_object(br_rev);
        gdi.release_dc(panel, nc_dc_rev);
        check_step(25, gdi.find_committed_window_surface(panel) == surf_rev &&
               !surf_rev->has_full_paint && wakeup_count == 1);

        // 6c. Leaf window (brush_view, 0 children, non-empty client): 0-draw EndPaint must NOT
        //     publish an unpainted #F0F0F0 client interior; only real client draws commit it.
        auto leaf_before = gdi.find_committed_window_surface(brush_view);
        check_step(26, leaf_before != nullptr && wm.move_window(brush_view, 0, 0, 264, 484, true));
        const uint64_t leaf_nc = gdi.get_window_dc(brush_view);
        auto leaf_resized = gdi.find_window_surface(brush_view);
        check_step(26, leaf_resized != nullptr && leaf_resized != leaf_before);
        const uint64_t lbr = gdi.create_solid_brush(0x00223344u);
        gdi.fill_rect(leaf_nc, WinRect{0, 0, 264, 2}, lbr);
        gdi.release_dc(brush_view, leaf_nc);
        PaintStruct64 leaf_ps{};
        gdi.begin_paint(brush_view, &leaf_ps);
        gdi.end_paint(brush_view, &leaf_ps);
        check_step(27, gdi.find_committed_window_surface(brush_view) == leaf_before && !leaf_resized->has_pixels);
        const uint64_t leaf_dc = gdi.begin_paint(brush_view, &leaf_ps);
        gdi.fill_rect(leaf_dc, WinRect{0, 0, 260, 480}, lbr);
        gdi.delete_object(lbr);
        gdi.end_paint(brush_view, &leaf_ps);
        check_step(28, gdi.find_committed_window_surface(brush_view) == leaf_resized &&
               leaf_resized->has_client_pixels && leaf_resized->has_full_paint);
    }

    // 7. Maximized top-level WM_WINDOWPOSCHANGING negative vertical overhang guard
    //    across 100%, 300%, and 400% high-DPI scales (plus genuine off-screen move preservation).
    {
        struct TestWindowPos64 {
            uint64_t hwnd;
            uint64_t hwnd_insert_after;
            int32_t x, y, cx, cy;
            uint32_t flags;
            uint32_t reserved;
        };
        static int32_t g_test_frame_px = 6;
        static int32_t g_test_desk_w = 1280;
        static int32_t g_test_desk_h = 720;
        static int32_t g_test_propose_y = -6;
        const uint64_t max_proc = wm.register_native_wndproc(
            [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
                if (msg == kWmWindowPosChanging && lp != 0) {
                    auto* pos = reinterpret_cast<TestWindowPos64*>(static_cast<uintptr_t>(lp));
                    pos->flags &= ~0x0003u;
                    pos->x = -g_test_frame_px;
                    pos->y = g_test_propose_y;
                    pos->cx = g_test_desk_w + g_test_frame_px * 2;
                    pos->cy = g_test_desk_h + (g_test_propose_y < 0 ? (-g_test_propose_y - 1) : 0);
                    return 0;
                }
                if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                    auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
                    params->rgrc[0].left += g_test_frame_px;
                    params->rgrc[0].top += g_test_frame_px * 10;
                    params->rgrc[0].right -= g_test_frame_px;
                    return 0;
                }
                return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
            });
        wm.register_class_w(u"MaxOverhangSim", max_proc);

        struct DpiCase {
            uint32_t host_dpi;
            int32_t desk_w;
            int32_t desk_h;
            int32_t frame_px;
        };
        const DpiCase cases[] = {
            {96u, 1280, 720, 6},    // 100% DPI
            {288u, 2560, 1600, 18}, // 300% DPI (exceeds old 16px cap)
            {384u, 3840, 2160, 24}, // 400% DPI
        };
        for (const auto& dc : cases) {
            wm.set_desktop_metrics(dc.desk_w, dc.desk_h, 1.0f);
            set_host_dpi(dc.host_dpi);
            g_test_frame_px = dc.frame_px;
            g_test_desk_w = dc.desk_w;
            g_test_desk_h = dc.desk_h;
            g_test_propose_y = -dc.frame_px;
            const uint64_t max_hwnd = wm.create_window_ex_w(
                0, u"MaxOverhangSim", u"Max",
                recomp::win32::kWsOverlappedWindow | recomp::win32::kWsVisible,
                40, 40, 800, 600, 0);
            wm.show_window(max_hwnd, kSwShowMaximized);
            WinRect wr{};
            check_step(29, wm.get_window_rect(max_hwnd, &wr) &&
                  wr.left == -dc.frame_px && wr.top == 0 &&
                  wr.right == dc.desk_w + dc.frame_px && wr.bottom == dc.desk_h);
            check_step(30, wm.set_window_pos(max_hwnd, 0, 0, 0, 0, 0x3fu) &&
                  wm.get_window_rect(max_hwnd, &wr) &&
                  wr.left == -dc.frame_px && wr.top == 0 &&
                  wr.right == dc.desk_w + dc.frame_px && wr.bottom == dc.desk_h);
            wm.destroy_window(max_hwnd);
        }

        // Genuine large off-screen negative Y (-200 at 96 DPI) must NOT be misclassified as frame overhang.
        wm.set_desktop_metrics(1280, 720, 1.0f);
        set_host_dpi(96u);
        g_test_frame_px = 6;
        g_test_desk_w = 1280;
        g_test_desk_h = 720;
        g_test_propose_y = -200;
        const uint64_t offscreen_hwnd = wm.create_window_ex_w(
            0, u"MaxOverhangSim", u"Offscreen",
            recomp::win32::kWsOverlappedWindow | recomp::win32::kWsVisible,
            40, 40, 800, 600, 0);
        wm.show_window(offscreen_hwnd, kSwShowMaximized);
        check_step(31, wm.set_window_pos(offscreen_hwnd, 0, 0, 0, 0, 0x3fu));
        WinRect owr{};
        check_step(31, wm.get_window_rect(offscreen_hwnd, &owr) && owr.top == -200);
        wm.destroy_window(offscreen_hwnd);
    }

    wm.set_present_wakeup_callback(nullptr);
    wm.destroy_window(main_hwnd);
    wm.reset_for_tests();
    std::printf("[NESTED-NC-REDRAW] enum_descendants_swp_noredraw_rdw_frame_show_sync=%s sub_fail=0x%x\n",
                ok ? "true" : "false", sub_fail);
    return ok;
}

bool test_shell_folder_rename_and_shfileop() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto& vma = recomp::mem::GuestVmaManager::instance();
    recomp::os::register_application_hle();

    const std::string prev_c_root = recomp::os::get_c_drive_root();
    std::error_code ec;
#if defined(__ANDROID__)
    const std::filesystem::path base_tmp = "/data/local/tmp/sai2_fv_shellop_test_sandbox";
#else
    std::filesystem::path tmp_root = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_root.empty()) tmp_root = std::filesystem::current_path(ec);
    const std::filesystem::path base_tmp = tmp_root / "sai2_fv_shellop_test_sandbox";
#endif
    const std::filesystem::path c_root = base_tmp / "c_drive";
    const std::filesystem::path saf_root = base_tmp / "saf_shadow";
    std::filesystem::remove_all(base_tmp, ec);
    std::filesystem::create_directories(c_root / "fv_test" / "sub_dir", ec);
    std::filesystem::create_directories(c_root / "fv_test" / "move_dst", ec);
    std::filesystem::create_directories(saf_root, ec);

    auto write_file = [](const std::filesystem::path& p, const std::string& body) -> bool {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs.good()) return false;
        ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
        return ofs.good();
    };
    auto read_file_str = [](const std::filesystem::path& p) -> std::string {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.good()) return {};
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };
    auto has_exact_entry = [](const std::filesystem::path& dir, const std::string& exact_name) -> bool {
        std::error_code lec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, lec)) {
            if (entry.path().filename().string() == exact_name) return true;
        }
        return false;
    };

    recomp::os::configure_sandbox_roots(c_root.string(), saf_root.string());

    const uint64_t scratch_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (!scratch_va) {
        recomp::os::configure_sandbox_roots(prev_c_root, "");
        std::filesystem::remove_all(base_tmp, ec);
        return false;
    }
    const uint64_t stack_va = scratch_va + 0x4000ULL;
    const uint64_t data_va = scratch_va + 0x6000ULL;

    auto invoke_va = [&](uint64_t stub_va, uint64_t p1 = 0, uint64_t p2 = 0, uint64_t p3 = 0,
                         uint64_t p4 = 0, uint64_t p5 = 0, uint64_t p6 = 0, uint64_t p7 = 0) -> uint64_t {
        if (!stub_va) return 0xFFFFFFFFFFFFFFFFULL;
        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_va;
        recomp::mem_w<uint64_t>(stack_va, 0x000000007F00BEE8ULL);
        ctx.gpr[1] = p1;
        ctx.gpr[2] = p2;
        ctx.gpr[8] = p3;
        ctx.gpr[9] = p4;
        recomp::mem_w<uint64_t>(stack_va + 0x28ULL, p5);
        recomp::mem_w<uint64_t>(stack_va + 0x30ULL, p6);
        recomp::mem_w<uint64_t>(stack_va + 0x38ULL, p7);
        mm.try_dispatch_hle(&ctx, stub_va);
        return ctx.gpr[0];
    };
    auto call_sh32 = [&](const char* sym, uint64_t p1 = 0, uint64_t p2 = 0, uint64_t p3 = 0,
                         uint64_t p4 = 0, uint64_t p5 = 0) -> uint64_t {
        return invoke_va(mm.lookup_hle_stub_va("shell32.dll", sym), p1, p2, p3, p4, p5);
    };
    auto call_isf = [&](uint64_t obj_va, size_t slot, uint64_t p2 = 0, uint64_t p3 = 0,
                        uint64_t p4 = 0, uint64_t p5 = 0, uint64_t p6 = 0, uint64_t p7 = 0) -> uint64_t {
        const uint64_t vtbl = recomp::mem_r<uint64_t>(obj_va);
        const uint64_t fn_va = recomp::mem_r<uint64_t>(vtbl + slot * sizeof(uint64_t));
        return invoke_va(fn_va, obj_va, p2, p3, p4, p5, p6, p7);
    };
    auto put_u16 = [&](uint64_t offset, const std::u16string& s) -> uint64_t {
        const uint64_t va = data_va + offset;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), s.c_str(),
                    (s.size() + 1u) * sizeof(char16_t));
        return va;
    };
    auto put_double_nul_u16 = [&](uint64_t offset, const std::vector<std::u16string>& items) -> uint64_t {
        const uint64_t va = data_va + offset;
        auto* dst = reinterpret_cast<char16_t*>(static_cast<uintptr_t>(va));
        size_t pos = 0;
        for (const auto& item : items) {
            std::memcpy(dst + pos, item.c_str(), (item.size() + 1u) * sizeof(char16_t));
            pos += item.size() + 1u;
        }
        dst[pos] = u'\0';
        return va;
    };

    bool ok = true;
    uint32_t sub_fail = 0;
    auto check_step = [&](int bit, bool cond) {
        if (!cond) {
            sub_fail |= (1u << bit);
            ok = false;
        }
    };

    check_step(0, write_file(c_root / "fv_test" / "sketch.sai2", "SKETCH_DATA_1"));
    check_step(0, write_file(c_root / "fv_test" / "other.sai2", "OTHER_DATA_2"));
    check_step(0, write_file(c_root / "fv_test" / "sub_dir" / "nested.txt", "NESTED_DATA"));

    // 1. SHGetDesktopFolder + drive root SFGAO protection (C:\ must NOT be CANRENAME/CANDELETE)
    const uint64_t out_ptr_va = data_va + 0x0100ULL;
    const uint64_t attr_va = data_va + 0x0110ULL;
    const uint64_t pidl_arr_va = data_va + 0x0120ULL;
    const uint64_t strret_va = data_va + 0x0200ULL;
    recomp::mem_w<uint64_t>(out_ptr_va, 0);
    check_step(1, call_sh32("SHGetDesktopFolder", out_ptr_va) == hresult_to_guest_rax(kSOk));
    const uint64_t desktop = recomp::mem_r<uint64_t>(out_ptr_va);
    check_step(1, desktop != 0);

    uint64_t drive_pidl = 0;
    {
        const uint64_t s_va = put_u16(0x0400ULL, u"C:\\");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        recomp::mem_w<uint32_t>(attr_va, 0x600FC177u);
        check_step(2, call_isf(desktop, 3 /*ParseDisplayName*/, 0, 0, s_va, 0, out_ptr_va, attr_va) ==
                          hresult_to_guest_rax(kSOk));
        drive_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        const uint32_t drive_attrs = recomp::mem_r<uint32_t>(attr_va);
        check_step(2, drive_pidl != 0 && (drive_attrs & kSfgaoFileSystem) != 0 &&
                          (drive_attrs & kSfgaoFolder) != 0 &&
                          (drive_attrs & (kSfgaoCanRename | kSfgaoCanDelete)) == 0);
        recomp::mem_w<uint64_t>(pidl_arr_va, drive_pidl);
        recomp::mem_w<uint32_t>(attr_va, 0x600FC177u);
        check_step(3, call_isf(desktop, 9 /*GetAttributesOf*/, 1, pidl_arr_va, attr_va) ==
                          hresult_to_guest_rax(kSOk));
        const uint32_t drive_attrs2 = recomp::mem_r<uint32_t>(attr_va);
        check_step(3, (drive_attrs2 & (kSfgaoCanRename | kSfgaoCanDelete)) == 0);
    }

    // 2. BindToObject(C:\fv_test) + normal file & folder SFGAO capabilities
    uint64_t fv_folder = 0;
    {
        const uint64_t s_va = put_u16(0x0400ULL, u"C:\\fv_test");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        check_step(4, call_isf(desktop, 3, 0, 0, s_va, 0, out_ptr_va, 0) == hresult_to_guest_rax(kSOk));
        const uint64_t fv_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        check_step(4, call_isf(desktop, 5 /*BindToObject*/, fv_pidl, 0, 0, out_ptr_va) ==
                          hresult_to_guest_rax(kSOk));
        fv_folder = recomp::mem_r<uint64_t>(out_ptr_va);
        check_step(4, fv_folder != 0);
    }

    const uint32_t kExpectedFileSfgao =
        kSfgaoFileSystem | kSfgaoCanCopy | kSfgaoCanMove | kSfgaoCanRename | kSfgaoCanDelete;
    const uint32_t kExpectedDirSfgao = kExpectedFileSfgao | kSfgaoFolder | kSfgaoDropTarget;
    uint64_t file_pidl = 0;
    uint64_t dir_pidl = 0;
    {
        const uint64_t f_va = put_u16(0x0400ULL, u"sketch.sai2");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        recomp::mem_w<uint32_t>(attr_va, 0x600FC177u);
        check_step(5, call_isf(fv_folder, 3, 0, 0, f_va, 0, out_ptr_va, attr_va) ==
                          hresult_to_guest_rax(kSOk));
        file_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        const uint32_t f_attrs = recomp::mem_r<uint32_t>(attr_va);
        check_step(5, file_pidl != 0 && (f_attrs & kExpectedFileSfgao) == kExpectedFileSfgao &&
                          (f_attrs & kSfgaoFolder) == 0);

        const uint64_t d_va = put_u16(0x0400ULL, u"sub_dir");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        recomp::mem_w<uint32_t>(attr_va, 0x600FC177u);
        check_step(6, call_isf(fv_folder, 3, 0, 0, d_va, 0, out_ptr_va, attr_va) ==
                          hresult_to_guest_rax(kSOk));
        dir_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        const uint32_t d_attrs = recomp::mem_r<uint32_t>(attr_va);
        check_step(6, dir_pidl != 0 && (d_attrs & kExpectedDirSfgao) == kExpectedDirSfgao);
    }

    // 3. IShellFolder::SetNameOf (file rename, case-only rename, collision, invalid name, folder rename)
    uint64_t renamed_pidl = 0;
    {
        const uint64_t n_va = put_u16(0x0400ULL, u"renamed.sai2");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        check_step(7, call_isf(fv_folder, 12 /*SetNameOf*/, 0, file_pidl, n_va, kShgdnNormal, out_ptr_va) ==
                          hresult_to_guest_rax(kSOk));
        renamed_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        check_step(7, renamed_pidl != 0 && (renamed_pidl >> recomp::kGuestVaBits) == 0 &&
                          !std::filesystem::exists(c_root / "fv_test" / "sketch.sai2") &&
                          read_file_str(c_root / "fv_test" / "renamed.sai2") == "SKETCH_DATA_1");

        // GetDisplayNameOf on returned relative PIDL (both editing name and parsing path)
        check_step(8, call_isf(fv_folder, 11 /*GetDisplayNameOf*/, renamed_pidl, kShgdnInFolder, strret_va) ==
                          hresult_to_guest_rax(kSOk));
        const uint64_t w_leaf = recomp::mem_r<uint64_t>(strret_va + 8ULL);
        check_step(8, w_leaf != 0 &&
                          std::u16string(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(w_leaf))) ==
                              u"renamed.sai2");
        check_step(8, call_isf(fv_folder, 11, renamed_pidl, kShgdnForParsing, strret_va) ==
                          hresult_to_guest_rax(kSOk));
        const uint64_t w_full = recomp::mem_r<uint64_t>(strret_va + 8ULL);
        check_step(8, w_full != 0 &&
                          std::u16string(reinterpret_cast<const char16_t*>(static_cast<uintptr_t>(w_full))) ==
                              u"C:\\fv_test\\renamed.sai2");

        // Case-only rename via SetNameOf
        const uint64_t c_va = put_u16(0x0400ULL, u"Renamed.SAI2");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        check_step(9, call_isf(fv_folder, 12, 0, renamed_pidl, c_va, kShgdnNormal, out_ptr_va) ==
                          hresult_to_guest_rax(kSOk));
        renamed_pidl = recomp::mem_r<uint64_t>(out_ptr_va);
        check_step(9, renamed_pidl != 0 && has_exact_entry(c_root / "fv_test", "Renamed.SAI2"));

        // Sibling collision & invalid filename & protected drive root rejection
        const uint64_t col_va = put_u16(0x0400ULL, u"other.sai2");
        recomp::mem_w<uint64_t>(out_ptr_va, 0x1234ULL);
        const uint64_t hr_col = call_isf(fv_folder, 12, 0, renamed_pidl, col_va, kShgdnNormal, out_ptr_va);
        check_step(10, hr_col == hresult_to_guest_rax(kHrAlreadyExists) &&
                           recomp::mem_r<uint64_t>(out_ptr_va) == 0ULL &&
                           read_file_str(c_root / "fv_test" / "other.sai2") == "OTHER_DATA_2");

        const uint64_t bad_va = put_u16(0x0400ULL, u"bad:name.sai2");
        const uint64_t hr_bad = call_isf(fv_folder, 12, 0, renamed_pidl, bad_va, kShgdnNormal, out_ptr_va);
        check_step(11, hr_bad == hresult_to_guest_rax(kEInvalidArg));
        const uint64_t dev_va = put_u16(0x0400ULL, u"CON");
        const uint64_t hr_dev = call_isf(fv_folder, 12, 0, renamed_pidl, dev_va, kShgdnNormal, out_ptr_va);
        check_step(11, hr_dev == hresult_to_guest_rax(kEInvalidArg));
        const uint64_t hr_root = call_isf(desktop, 12, 0, drive_pidl, n_va, kShgdnNormal, out_ptr_va);
        check_step(11, hr_root == hresult_to_guest_rax(kEInvalidArg));

        // Folder rename preserves nested children
        const uint64_t dn_va = put_u16(0x0400ULL, u"sub_renamed");
        recomp::mem_w<uint64_t>(out_ptr_va, 0);
        check_step(12, call_isf(fv_folder, 12, 0, dir_pidl, dn_va, kShgdnNormal, out_ptr_va) ==
                           hresult_to_guest_rax(kSOk));
        check_step(12, recomp::mem_r<uint64_t>(out_ptr_va) != 0 &&
                           !std::filesystem::exists(c_root / "fv_test" / "sub_dir") &&
                           read_file_str(c_root / "fv_test" / "sub_renamed" / "nested.txt") == "NESTED_DATA");
    }

    // 4. hle_MoveFileExW case-only rename without false ERROR_ALREADY_EXISTS
    {
        check_step(13, recomp::os::hle_MoveFileExW(
                           u"C:\\fv_test\\other.sai2", u"C:\\fv_test\\Other.SAI2",
                           recomp::os::kMoveFileWriteThrough));
        check_step(13, has_exact_entry(c_root / "fv_test", "Other.SAI2") &&
                           read_file_str(c_root / "fv_test" / "Other.SAI2") == "OTHER_DATA_2");
    }

    // 5. SHFileOperationW (Plan A delete confirmation, cancel, recursive dir delete, FOF_NOCONFIRMATION,
    //    protected root guard, FO_COPY with FOF_RENAMEONCOLLISION & DE_SAMEFILE, FO_MOVE, FO_RENAME)
    struct TestShFileOp64 {
        uint64_t hwnd;
        uint32_t wFunc;
        uint32_t _pad0;
        uint64_t pFrom;
        uint64_t pTo;
        uint16_t fFlags;
        uint16_t _pad1;
        int32_t fAnyOperationsAborted;
        uint64_t hNameMappings;
        uint64_t lpszProgressTitle;
    };
    static_assert(sizeof(TestShFileOp64) == 0x38);
    const uint64_t op_va = data_va + 0x0800ULL;

    int confirm_calls = 0;
    std::vector<std::string> last_confirm_items;
    bool last_any_dir = false;
    bool last_permanent = false;
    bool next_confirm_answer = false;
    recomp::apps::set_application_delete_confirm_callback(
        [&](const std::vector<std::string>& items, bool any_dir, bool permanent) -> bool {
            ++confirm_calls;
            last_confirm_items = items;
            last_any_dir = any_dir;
            last_permanent = permanent;
            return next_confirm_answer;
        });

    // 5a. FO_DELETE cancelled by user (Plan A) -> ERROR_CANCELLED + fAnyOperationsAborted=1 + files intact
    {
        next_confirm_answer = false;
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\Renamed.SAI2", u"C:\\fv_test\\sub_renamed"});
        TestShFileOp64 op{};
        op.wFunc = kFoDelete;
        op.pFrom = from_va;
        op.fFlags = kFofAllowUndo; // confirm still required
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        std::memcpy(&op, reinterpret_cast<const void*>(static_cast<uintptr_t>(op_va)), sizeof(op));
        check_step(14, res == recomp::os::kErrorCancelled && op.fAnyOperationsAborted == 1 && confirm_calls == 1 &&
                           last_confirm_items.size() == 2u && last_any_dir && !last_permanent &&
                           std::filesystem::exists(c_root / "fv_test" / "Renamed.SAI2") &&
                           std::filesystem::exists(c_root / "fv_test" / "sub_renamed" / "nested.txt"));
    }

    // 5b. FO_DELETE confirmed by user -> removes file and recursively deletes non-empty folder
    {
        next_confirm_answer = true;
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\Renamed.SAI2", u"C:\\fv_test\\sub_renamed"});
        TestShFileOp64 op{};
        op.wFunc = kFoDelete;
        op.pFrom = from_va;
        op.fFlags = 0u; // permanent (Shift+Delete)
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        std::memcpy(&op, reinterpret_cast<const void*>(static_cast<uintptr_t>(op_va)), sizeof(op));
        check_step(15, res == recomp::os::kErrorSuccess && op.fAnyOperationsAborted == 0 &&
                           confirm_calls == 2 && last_permanent &&
                           !std::filesystem::exists(c_root / "fv_test" / "Renamed.SAI2") &&
                           !std::filesystem::exists(c_root / "fv_test" / "sub_renamed"));
    }

    // 5c. FO_DELETE with FOF_NOCONFIRMATION bypasses confirmation callback
    {
        check_step(16, write_file(c_root / "fv_test" / "silent.sai2", "SILENT"));
        const int before_calls = confirm_calls;
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\silent.sai2"});
        TestShFileOp64 op{};
        op.wFunc = kFoDelete;
        op.pFrom = from_va;
        op.fFlags = kFofNoConfirmation;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        check_step(16, res == recomp::os::kErrorSuccess && confirm_calls == before_calls &&
                           !std::filesystem::exists(c_root / "fv_test" / "silent.sai2"));
    }

    // 5d. Protected root rejection on FO_DELETE (C:\)
    {
        const int before_calls = confirm_calls;
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\"});
        TestShFileOp64 op{};
        op.wFunc = kFoDelete;
        op.pFrom = from_va;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        check_step(17, res == recomp::os::kErrorAccessDenied && confirm_calls == before_calls &&
                           std::filesystem::exists(c_root));
    }

    // 5e. FO_COPY onto itself without FOF_RENAMEONCOLLISION -> DE_SAMEFILE without truncating file
    {
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\Other.SAI2"});
        const uint64_t to_va = put_double_nul_u16(0x0B00ULL, {u"C:\\fv_test\\Other.SAI2"});
        TestShFileOp64 op{};
        op.wFunc = kFoCopy;
        op.pFrom = from_va;
        op.pTo = to_va;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        check_step(18, res == kDeSameFile &&
                           read_file_str(c_root / "fv_test" / "Other.SAI2") == "OTHER_DATA_2");
    }

    // 5f. FO_COPY with FOF_RENAMEONCOLLISION creates unique sibling copy ("Other (2).SAI2")
    {
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\Other.SAI2"});
        const uint64_t to_va = put_double_nul_u16(0x0B00ULL, {u"C:\\fv_test"});
        TestShFileOp64 op{};
        op.wFunc = kFoCopy;
        op.pFrom = from_va;
        op.pTo = to_va;
        op.fFlags = kFofRenameOnCollision;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res = call_sh32("SHFileOperationW", op_va);
        check_step(19, res == recomp::os::kErrorSuccess &&
                           read_file_str(c_root / "fv_test" / "Other (2).SAI2") == "OTHER_DATA_2");
    }

    // 5g. FO_MOVE into directory + FO_RENAME
    {
        const uint64_t from_va = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\Other (2).SAI2"});
        const uint64_t to_va = put_double_nul_u16(0x0B00ULL, {u"C:\\fv_test\\move_dst"});
        TestShFileOp64 op{};
        op.wFunc = kFoMove;
        op.pFrom = from_va;
        op.pTo = to_va;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res_mv = call_sh32("SHFileOperationW", op_va);
        check_step(20, res_mv == recomp::os::kErrorSuccess &&
                           !std::filesystem::exists(c_root / "fv_test" / "Other (2).SAI2") &&
                           read_file_str(c_root / "fv_test" / "move_dst" / "Other (2).SAI2") == "OTHER_DATA_2");

        const uint64_t rn_from = put_double_nul_u16(0x0900ULL, {u"C:\\fv_test\\move_dst\\Other (2).SAI2"});
        const uint64_t rn_to = put_double_nul_u16(0x0B00ULL, {u"C:\\fv_test\\move_dst\\final.sai2"});
        op.wFunc = kFoRename;
        op.pFrom = rn_from;
        op.pTo = rn_to;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(op_va)), &op, sizeof(op));
        const uint64_t res_rn = call_sh32("SHFileOperationW", op_va);
        check_step(21, res_rn == recomp::os::kErrorSuccess &&
                           read_file_str(c_root / "fv_test" / "move_dst" / "final.sai2") == "OTHER_DATA_2");
    }

    recomp::apps::set_application_delete_confirm_callback(nullptr);
    vma.virtual_free(scratch_va, 0, recomp::mem::kMemRelease);
    recomp::os::configure_sandbox_roots(prev_c_root, "");
    std::filesystem::remove_all(base_tmp, ec);

    std::printf("[SHELL-RENAME-SHFILEOP] sfgao_setnameof_movefile_shfileop=%s sub_fail=0x%x\n",
                ok ? "true" : "false", sub_fail);
    return ok;
}

bool test_hardware_keyboard_ime_bridge_contracts() {
    auto& wm = WindowManager::instance();
    auto& ime = ImeBridge::instance();
    wm.reset_for_tests();
    ime.reset_for_tests();

    bool ok = true;
    uint32_t sub_fail = 0;
    auto check = [&](uint32_t bit, bool cond) {
        if (!cond) {
            ok = false;
            sub_fail |= (1u << bit);
        }
    };

    static std::u16string s_sai2_direct_commits;
    static int s_sai2_wm_chars = 0;
    static int s_sai2_wm_ime_chars = 0;
    s_sai2_direct_commits.clear();
    s_sai2_wm_chars = 0;
    s_sai2_wm_ime_chars = 0;

    // Mimics SAI2 Canvas (0x1402014c0 / 0x1401fdf70) & SFL Edit (0x1402cf3b0):
    // reads ImmGetCompositionStringW(GCS_RESULTSTR), forwards WM_IME_COMPOSITION
    // to DefWindowProcW, and swallows WM_IME_CHAR (0x0286) returning 0.
    const uint64_t sai2_edit_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmImeComposition && (static_cast<uint32_t>(lp) & kGcsResultStr) != 0) {
                auto& b = ImeBridge::instance();
                const int32_t bytes = b.imm_get_composition_string_w(kGcsResultStr, nullptr, 0);
                if (bytes > 0) {
                    std::u16string buf(static_cast<size_t>(bytes) / 2u, u'\0');
                    b.imm_get_composition_string_w(kGcsResultStr, buf.data(), static_cast<uint32_t>(bytes));
                    s_sai2_direct_commits += buf;
                }
                return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
            }
            if (msg == kWmImeChar) {
                ++s_sai2_wm_ime_chars;
                return 0;
            }
            if (msg == kWmChar) {
                ++s_sai2_wm_chars;
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"HwKbdCanvasClass", kHleDefWindowProcRip);
    wm.register_class_w(u"HwKbdEditClass", sai2_edit_proc);

    const uint64_t canvas = wm.create_window_ex_w(0, u"HwKbdCanvasClass", u"Canvas", kWsVisible, 0, 0, 800, 600, 0);
    const uint64_t edit = wm.create_window_ex_w(0, u"HwKbdEditClass", u"Edit", kWsVisible, 10, 10, 200, 30, canvas);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    // 1. P0: Per-HWND IMM32 association & lock-free focus tracking
    check(0, ime.imm_get_context(canvas) != 0 && ime.imm_get_context(edit) != 0);
    const uint64_t prev_canvas_himc = ime.imm_associate_context(canvas, 0ULL);
    check(1, prev_canvas_himc != 0 && ime.imm_get_context(canvas) == 0 && !ime.is_hwnd_ime_enabled(canvas));
    wm.set_focus(canvas);
    check(2, !ime.is_focused_ime_enabled());
    wm.set_focus(edit);
    check(3, ime.is_focused_ime_enabled());
    // Detach edit (like keyc / ES_NUMBER) then re-attach with IACE_DEFAULT
    ime.imm_associate_context(edit, 0ULL);
    check(4, ime.imm_get_context(edit) == 0 && !ime.is_focused_ime_enabled());
    check(5, ime.imm_associate_context_ex(edit, 0ULL, kIaceDefault) &&
                 ime.imm_get_context(edit) != 0 && ime.is_focused_ime_enabled());

    // ImmNotifyIME(NI_COMPOSITIONSTR, CPS_CANCEL) clears composing and bumps cancel gen
    const uint64_t cancel_before = ime.host_state().ime_cancel_generation;
    ime.on_set_composing_text(edit, u"nihao", 5);
    check(6, ime.is_composing());
    ime.imm_notify_ime(ime.imm_get_context(edit), kNiCompositionStr, kCpsCancel, 0u);
    check(7, !ime.is_composing() && ime.host_state().ime_cancel_generation == cancel_before + 1);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    // 2. P1: Queue-synchronized GetKeyState vs GetAsyncKeyState on fast Ctrl+Z tap
    wm.set_focus(canvas);
    HardwareKeyEvent ev{};
    ev.focus_hwnd = canvas;
    ev.vk = kVkLControl;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkZ;
    ev.specific_vk = 0;
    ev.is_down = true;
    ev.unicode_char = 'z';
    ime.on_hardware_key_event(ev);
    ev.is_down = false;
    ev.unicode_char = 0;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkLControl;
    ev.is_down = false;
    ime.on_hardware_key_event(ev);

    // Physical keys are already released in async state, while queue state
    // replays chronologically as Guest fetches each message (no fast-tap race).
    check(8, (ime.get_async_key_state(kVkControl) & static_cast<int16_t>(0x8000)) == 0 &&
                 (ime.get_async_key_state(kVkZ) & static_cast<int16_t>(0x8000)) == 0);
    check(9, wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == kWmKeyDown &&
                 msg.wParam == kVkControl &&
                 (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) != 0);
    check(10, wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == kWmKeyDown &&
                  msg.wParam == kVkZ &&
                  (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) != 0 &&
                  (ime.get_key_state(kVkZ) & static_cast<int16_t>(0x8000)) != 0);
    // Hotkey consumed -> TranslateMessage NOT called -> next msg must be WM_KEYUP(Z), zero WM_CHAR!
    check(11, wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == kWmKeyUp &&
                  msg.wParam == kVkZ &&
                  (ime.get_key_state(kVkZ) & static_cast<int16_t>(0x8000)) == 0 &&
                  (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) != 0);
    check(12, wm.fetch_message(&msg, 0, 0, 0, false, true) && msg.message == kWmKeyUp &&
                  msg.wParam == kVkControl &&
                  (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) == 0);

    // 3. P1: TranslateMessage produces Ctrl+A -> WM_CHAR(0x01) before WM_KEYUP,
    //    Shift+2 -> WM_CHAR('@'), and Alt+F -> WM_SYSKEYDOWN/WM_SYSCHAR (never WM_CHAR).
    wm.set_focus(edit);
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = edit;
    ev.vk = kVkControl;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkA;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    ev.is_down = false;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkControl;
    ev.is_down = false;
    ime.on_hardware_key_event(ev);

    std::vector<std::pair<uint32_t, uint64_t>> trace;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        trace.push_back({msg.message, msg.wParam});
        wm.translate_message(msg);
    }
    check(13, trace.size() == 5 &&
                  trace[0].first == kWmKeyDown && trace[0].second == kVkControl &&
                  trace[1].first == kWmKeyDown && trace[1].second == kVkA &&
                  trace[2].first == kWmChar && trace[2].second == 0x01ULL &&
                  trace[3].first == kWmKeyUp && trace[3].second == kVkA &&
                  trace[4].first == kWmKeyUp && trace[4].second == kVkControl);

    // Alt+F uses WM_SYSKEYDOWN/WM_SYSKEYUP with lParam bit 29 and emits WM_SYSCHAR
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = edit;
    ev.vk = kVkLMenu;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkF;
    ev.specific_vk = 0;
    ev.is_down = true;
    ev.unicode_char = 'f';
    ime.on_hardware_key_event(ev);
    ev.is_down = false;
    ev.unicode_char = 0;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkLMenu;
    ev.is_down = false;
    ime.on_hardware_key_event(ev);

    bool saw_alt_sysdown = false, saw_f_sysdown_ctx = false, saw_syschar_f = false, saw_any_wmchar = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message == kWmSysKeyDown && msg.wParam == kVkMenu) saw_alt_sysdown = true;
        if (msg.message == kWmSysKeyDown && msg.wParam == kVkF && ((msg.lParam >> 29) & 1) != 0) {
            saw_f_sysdown_ctx = true;
        }
        if (msg.message == kWmSysChar && msg.wParam == 'f') saw_syschar_f = true;
        if (msg.message == kWmChar) saw_any_wmchar = true;
        wm.translate_message(msg);
    }
    check(14, saw_alt_sysdown && saw_f_sysdown_ctx && saw_syschar_f && !saw_any_wmchar);

    // Unicode character from host layout (Shift+2 -> '@')
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = edit;
    ev.vk = kVk2;
    ev.is_down = true;
    ev.unicode_char = '@';
    ime.on_hardware_key_event(ev);
    ev.is_down = false;
    ev.unicode_char = 0;
    ime.on_hardware_key_event(ev);
    bool saw_at_char = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message == kWmChar && msg.wParam == '@') saw_at_char = true;
        wm.translate_message(msg);
    }
    check(15, saw_at_char);

    // 4. P2: L/R Shift merge + multi-source isolation (Hardware Space vs Gesture Space)
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = canvas;
    ev.vk = kVkLShift;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkRShift;
    ime.on_hardware_key_event(ev);
    ev.vk = kVkLShift;
    ev.is_down = false;
    ime.on_hardware_key_event(ev);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    // RShift is still down, so VK_SHIFT must stay held!
    check(16, (ime.get_key_state(kVkShift) & static_cast<int16_t>(0x8000)) != 0 &&
                  (ime.get_async_key_state(kVkShift) & static_cast<int16_t>(0x8000)) != 0);
    ev.vk = kVkRShift;
    ev.is_down = false;
    ime.on_hardware_key_event(ev);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    check(17, (ime.get_key_state(kVkShift) & static_cast<int16_t>(0x8000)) == 0);

    // Hardware Space held while Gesture Space presses & releases -> Space must stay held
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = canvas;
    ev.vk = kVkSpace;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    ime.on_sourced_key_event(KeyInputSource::Gesture, canvas, kVkSpace, 0x39u, true, false);
    ime.on_sourced_key_event(KeyInputSource::Gesture, canvas, kVkSpace, 0x39u, false, false);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    check(18, (ime.get_key_state(kVkSpace) & static_cast<int16_t>(0x8000)) != 0);

    // 5. P2: metaState drift auto-heal & release_all_hardware_keys
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = canvas;
    ev.vk = kVkControl;
    ev.is_down = true;
    ime.on_hardware_key_event(ev);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    // Next key reports meta_ctrl == false (OS swallowed Ctrl UP) -> auto-heals Ctrl UP before B DOWN!
    ev = HardwareKeyEvent{};
    ev.focus_hwnd = canvas;
    ev.vk = kVkB;
    ev.is_down = true;
    ev.has_meta_sync = true;
    ev.meta_ctrl = false;
    ime.on_hardware_key_event(ev);
    bool healed_ctrl_up_before_b = false;
    bool saw_b_down_after_heal = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message == kWmKeyUp && msg.wParam == kVkControl && !saw_b_down_after_heal) {
            healed_ctrl_up_before_b = true;
        }
        if (msg.message == kWmKeyDown && msg.wParam == kVkB) {
            saw_b_down_after_heal = true;
        }
    }
    check(19, healed_ctrl_up_before_b && saw_b_down_after_heal &&
                  (ime.get_key_state(kVkControl) & static_cast<int16_t>(0x8000)) == 0);

    // release_all_hardware_keys releases physical Space & B without touching Stylus-held E
    ime.on_sourced_key_event(KeyInputSource::Stylus, canvas, kVkE, 0u, true, false);
    check(20, ime.release_all_hardware_keys(canvas));
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    check(21, (ime.get_key_state(kVkSpace) & static_cast<int16_t>(0x8000)) == 0 &&
                  (ime.get_key_state(kVkB) & static_cast<int16_t>(0x8000)) == 0 &&
                  (ime.get_key_state(kVkE) & static_cast<int16_t>(0x8000)) != 0);
    ime.on_sourced_key_event(KeyInputSource::Stylus, canvas, kVkE, 0u, false, false);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    // 6. P2: SAI2 WM_IME_COMPOSITION -> WM_IME_CHAR dedup (single commit, zero duplicate WM_CHAR)
    wm.set_focus(edit);
    ime.on_set_composing_text(edit, u"nihao", 5);
    ime.on_commit_text(edit, u"\u4F60\u597D");
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        wm.dispatch_message(msg);
    }
    check(22, s_sai2_direct_commits == u"\u4F60\u597D" &&
                  s_sai2_wm_ime_chars == 2 && s_sai2_wm_chars == 0);

    wm.destroy_window(canvas);
    check(23, !ime.is_focused_ime_enabled());

    std::printf("[HW-KBD-IME] ok=%s sub_fail=0x%x\n", ok ? "true" : "false", sub_fail);
    return ok;
}

bool test_fullscreen_stage2_enter_generation_and_profile_fallback() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto& vma = recomp::mem::GuestVmaManager::instance();
    wm.reset_for_tests();
    recomp::os::register_application_hle();
    recomp::os::reset_win32_hle_telemetry();
    recomp::apps::set_sai2_sfl_window_info_layout_for_tests({});

    const uint64_t scratch_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (!scratch_va) return false;
    const uint64_t stack_va = scratch_va + 0x4000ULL;
    const uint64_t data_va = scratch_va + 0x6000ULL;

    auto call_u32 = [&](const char* sym, uint64_t p1 = 0, uint64_t p2 = 0, uint64_t p3 = 0,
                        uint64_t p4 = 0, uint64_t p5 = 0, uint64_t p6 = 0, uint64_t p7 = 0,
                        uint64_t p8 = 0, uint64_t p9 = 0, uint64_t p10 = 0, uint64_t p11 = 0,
                        uint64_t p12 = 0) -> uint64_t {
        const uint64_t stub = mm.lookup_hle_stub_va("user32.dll", sym);
        if (!stub) return 0;
        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_va;
        recomp::mem_w<uint64_t>(stack_va, 0x000000007F00BEE8ULL);
        ctx.gpr[1] = p1;
        ctx.gpr[2] = p2;
        ctx.gpr[8] = p3;
        ctx.gpr[9] = p4;
        recomp::mem_w<uint64_t>(stack_va + 0x28ULL, p5);
        recomp::mem_w<uint64_t>(stack_va + 0x30ULL, p6);
        recomp::mem_w<uint64_t>(stack_va + 0x38ULL, p7);
        recomp::mem_w<uint64_t>(stack_va + 0x40ULL, p8);
        recomp::mem_w<uint64_t>(stack_va + 0x48ULL, p9);
        recomp::mem_w<uint64_t>(stack_va + 0x50ULL, p10);
        recomp::mem_w<uint64_t>(stack_va + 0x58ULL, p11);
        recomp::mem_w<uint64_t>(stack_va + 0x60ULL, p12);
        mm.try_dispatch_hle(&ctx, stub);
        return ctx.gpr[0];
    };

    bool ok = true;
    uint32_t sub_fail = 0;
    auto check = [&](uint32_t bit, bool cond) {
        if (!cond) {
            ok = false;
            sub_fail |= (1u << bit);
        }
    };

    // 0. Pure profile evaluator contracts (flags bit 1 + WININFO+0xe2 == 2)
    const recomp::apps::SflWindowInfoLayout fs_layout{
        true, 0xc0u, 0x00030000u, 0x21000000u, true, 0xdcu, 0x02u, 0xe2u};
    const recomp::apps::SflWindowInfoLayout no_fs_layout{
        true, 0xc0u, 0x00030000u, 0x21000000u, false, 0u, 0u, 0u};
    check(0, !recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x03u, 2u, no_fs_layout) &&
                 !recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x01u, 2u, fs_layout) &&
                 !recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x03u, 0u, fs_layout) &&
                 !recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x03u, 1u, fs_layout) &&
                 recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x03u, 2u, fs_layout) &&
                 recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x02u, 2u, fs_layout) &&
                 recomp::apps::evaluate_sai2_sfl_fullscreen_stage2(0x82u, 2u, fs_layout));

    // Shared WndProc simulating SFL WM_NCCALCSIZE insets for modes 0 / 1 / 2
    static int32_t s_sim_mode = 0;
    s_sim_mode = 0;
    const uint64_t sim_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
                if (s_sim_mode == 0) {
                    params->rgrc[0].left += 6;
                    params->rgrc[0].top += 80;
                    params->rgrc[0].right -= 6;
                } else if (s_sim_mode == 1) {
                    params->rgrc[0].top += 44;
                }
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"SflFsStage2Sim", sim_proc);
    wm.set_desktop_metrics(1280, 720, 1.0f);

    const uint64_t cls_va = data_va;
    const uint64_t title_va = data_va + 0x100ULL;
    const uint64_t prop_va = data_va + 0x200ULL;
    const uint64_t wininfo_va = data_va + 0x400ULL;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(cls_va)),
                u"SflFsStage2Sim", 15 * sizeof(char16_t));
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(title_va)),
                u"PaintTool SAI Ver.2", 20 * sizeof(char16_t));
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(prop_va)),
                u"SYSTEMAX-WININFO", 17 * sizeof(char16_t));
    std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(wininfo_va)), 0, 0x100u);

    // Part A: Profile-backed WININFO+0xdc/+0xe2 observation
    recomp::apps::set_sai2_sfl_window_info_layout_for_tests(fs_layout);
    recomp::mem_w<uint32_t>(wininfo_va + 0xc0ULL, 0x15CF0000u);
    recomp::mem_w<uint32_t>(wininfo_va + 0xdcULL, 0x03u); // custom theme + fullscreen-capable
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 0u);

    // Create primary window hidden (as real SFL does before sub_140003dc0)
    const uint64_t hwnd1 = call_u32(
        "CreateWindowExW", 0ULL, cls_va, title_va,
        static_cast<uint64_t>(recomp::win32::kWsOverlappedWindow),
        0ULL, 0ULL, 1280ULL, 720ULL, 0ULL, 0ULL, 0ULL, 0ULL);
    call_u32("SetPropW", hwnd1, prop_va, wininfo_va);
    check(1, hwnd1 != 0 && !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 0u);

    // Cold-start persisted mode 2: SflSetFullScreenMode(..., 2, apply_now=0) + ShowWindow(SW_MAXIMIZE)
    s_sim_mode = 2;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 2u);
    call_u32("ShowWindow", hwnd1, static_cast<uint64_t>(kSwShowMaximized));
    check(2, recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 1u);

    // Idempotent reframe/redraw while staying in mode 2 must not re-fire
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    call_u32("RedrawWindow", hwnd1, 0ULL, 0ULL, 0x481u);
    check(3, recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 1u);

    // 2 -> 0 exit clears active flag without incrementing enter generation
    s_sim_mode = 0;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 0u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(4, !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 1u);

    // 0 -> 1 (titlebar hidden, menu bar visible) must not trigger stage-2 toast
    s_sim_mode = 1;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 1u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(5, !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 1u);

    // 1 -> 2 runtime toggle triggers a fresh rising edge (gen == 2)
    s_sim_mode = 2;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 2u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    call_u32("RedrawWindow", hwnd1, 0ULL, 0ULL, 0x481u);
    check(6, recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 2u);

    // SC_RESTORE clears WININFO+0xe2 before DefWindowProcW -> resets active state so next entry fires (gen == 3)
    s_sim_mode = 0;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 0u);
    call_u32("DefWindowProcW", hwnd1, static_cast<uint64_t>(kWmSysCommand),
             static_cast<uint64_t>(recomp::win32::kScRestore), 0ULL);
    const bool cleared_after_sc_restore = !recomp::apps::is_application_fullscreen_chrome_hidden();
    s_sim_mode = 2;
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 2u);
    call_u32("RedrawWindow", hwnd1, 0ULL, 0ULL, 0x481u);
    check(7, cleared_after_sc_restore && recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 3u);

    // Classic theme (flags = 0x02, no bit 0) still detects stage 2 authoritatively
    s_sim_mode = 0;
    recomp::mem_w<uint32_t>(wininfo_va + 0xdcULL, 0x02u);
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 0u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 2u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(8, recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 4u);

    // Missing fullscreen-capable bit (flags = 0x01) must fail closed even when mode byte is 2
    recomp::mem_w<uint32_t>(wininfo_va + 0xdcULL, 0x01u);
    recomp::mem_w<uint8_t>(wininfo_va + 0xe2ULL, 2u);
    call_u32("SetWindowPos", hwnd1, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(9, !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                 recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 4u);

    call_u32("DestroyWindow", hwnd1);

    // Part B: Unprofiled build fail-closed Win32 client-rect fallback
    recomp::apps::set_sai2_sfl_window_info_layout_for_tests({});
    recomp::os::reset_win32_hle_telemetry();
    wm.reset_for_tests();
    const uint64_t sim_proc2 = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmNcCalcSize && wp != 0 && lp != 0) {
                auto* params = reinterpret_cast<TestNcCalcSizeParams*>(static_cast<uintptr_t>(lp));
                if (s_sim_mode == 0) {
                    params->rgrc[0].left += 6;
                    params->rgrc[0].top += 80;
                    params->rgrc[0].right -= 6;
                } else if (s_sim_mode == 1) {
                    params->rgrc[0].top += 44;
                }
                return 0;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"SflFsStage2Sim", sim_proc2);
    wm.set_desktop_metrics(1280, 720, 1.0f);

    // Before observing non-zero chrome (client.top > 0), borderless startup keeps Back escape
    // active (is_application_fullscreen_chrome_hidden == true) without emitting a spurious toast.
    s_sim_mode = 2;
    const uint64_t hwnd2 = call_u32(
        "CreateWindowExW", 0ULL, cls_va, title_va,
        static_cast<uint64_t>(recomp::win32::kWsOverlappedWindow),
        0ULL, 0ULL, 1280ULL, 720ULL, 0ULL, 0ULL, 0ULL, 0ULL);
    call_u32("ShowWindow", hwnd2, static_cast<uint64_t>(kSwShowMaximized));
    WinRect fb_cb{};
    check(10, hwnd2 != 0 && wm.get_client_bounds(hwnd2, &fb_cb) && fb_cb.top == 0 &&
                  recomp::apps::is_application_fullscreen_chrome_hidden() &&
                  recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 0u);

    // Observe mode 0 (top=80) and mode 1 (top=44): latches chrome, no toast
    s_sim_mode = 0;
    call_u32("SetWindowPos", hwnd2, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(11, wm.get_client_bounds(hwnd2, &fb_cb) && fb_cb.top == 80 &&
                  !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                  recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 0u);
    s_sim_mode = 1;
    call_u32("SetWindowPos", hwnd2, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    check(12, wm.get_client_bounds(hwnd2, &fb_cb) && fb_cb.top == 44 &&
                  !recomp::apps::is_application_fullscreen_chrome_hidden() &&
                  recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 0u);

    // Transition mode 1 -> mode 2 (top: 44 -> 0) fires exactly once
    s_sim_mode = 2;
    call_u32("SetWindowPos", hwnd2, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0x3fu);
    call_u32("RedrawWindow", hwnd2, 0ULL, 0ULL, 0x481u);
    check(13, wm.get_client_bounds(hwnd2, &fb_cb) && fb_cb.top == 0 &&
                  recomp::apps::is_application_fullscreen_chrome_hidden() &&
                  recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation() == 1u);

    call_u32("DestroyWindow", hwnd2);
    recomp::apps::set_sai2_sfl_window_info_layout_for_tests({});
    recomp::os::reset_win32_hle_telemetry();
    wm.reset_for_tests();
    std::printf("[FULLSCREEN-STAGE2-HINT] ok=%s sub_fail=0x%x\n", ok ? "true" : "false", sub_fail);
    return ok;
}

bool test_cursor_manager_and_wm_setcursor_contracts() {
    if (!recomp::mem::init_guest_heap()) return false;
    auto& wm = WindowManager::instance();
    auto& cm = CursorManager::instance();
    auto& mm = recomp::ldr::ModuleManager::instance();
    auto& vma = recomp::mem::GuestVmaManager::instance();
    wm.reset_for_tests();
    cm.reset_for_tests();
    recomp::os::register_application_hle();

    bool ok = true;
    uint32_t sub_fail = 0;
    auto check = [&](int bit, bool cond) {
        if (!cond) {
            sub_fail |= (1u << bit);
            ok = false;
        }
    };

    // 1. Decode a synthetic 4x4 1bpp RT_CURSOR blob (bottom-up XOR + AND masks)
    // Top row (y=0, stored as bottom-up row 3): [Transparent, Black, White, Invert]
    //   AND bits = 1, 0, 0, 1 => 0x90
    //   XOR bits = 0, 0, 1, 1 => 0x30
    // Remaining rows (y=1..3): all Transparent (AND=0xF0, XOR=0x00)
    std::vector<uint8_t> blob(4u + 40u + 8u + 16u + 16u, 0u);
    auto wr_u16 = [&](size_t off, uint16_t v) { std::memcpy(blob.data() + off, &v, 2); };
    auto wr_u32 = [&](size_t off, uint32_t v) { std::memcpy(blob.data() + off, &v, 4); };
    wr_u16(0, 1u);  // hot_x
    wr_u16(2, 2u);  // hot_y
    wr_u32(4, 40u); // biSize
    wr_u32(8, 4u);  // biWidth
    wr_u32(12, 8u); // biHeight (2 * 4 = XOR + AND)
    wr_u16(16, 1u); // biPlanes
    wr_u16(18, 1u); // biBitCount
    wr_u32(4 + 40 + 4, 0x00FFFFFFu);
    const size_t xor_base = 4u + 40u + 8u;
    const size_t and_base = xor_base + 16u;
    blob[xor_base + 3u * 4u] = 0x30u;
    blob[and_base + 3u * 4u] = 0x90u;
    for (size_t r = 0; r < 3u; ++r) {
        blob[xor_base + r * 4u] = 0x00u;
        blob[and_base + r * 4u] = 0xF0u;
    }

    CursorVariant decoded{};
    check(0, CursorManager::decode_rt_cursor_blob(blob.data(), blob.size(), decoded) &&
                 decoded.width == 4 && decoded.height == 4 &&
                 decoded.hot_x == 1 && decoded.hot_y == 2 && !decoded.is_argb &&
                 decoded.mono_pixels.size() == 16u);
    if (decoded.mono_pixels.size() == 16u) {
        check(1, decoded.mono_pixels[0] == static_cast<uint8_t>(CursorPixel::Transparent) &&
                     decoded.mono_pixels[1] == static_cast<uint8_t>(CursorPixel::Black) &&
                     decoded.mono_pixels[2] == static_cast<uint8_t>(CursorPixel::White) &&
                     decoded.mono_pixels[3] == static_cast<uint8_t>(CursorPixel::Invert));
    }

    // 2. Route A ARGB icon export for XOR cursor: 1px padding + crisp white outline around Invert
    PointerIconBitmap icon_xor{};
    check(2, CursorManager::render_variant_to_argb_icon(decoded, icon_xor) &&
                 icon_xor.width == 6 && icon_xor.height == 6 &&
                 icon_xor.hot_x == 2 && icon_xor.hot_y == 3 &&
                 icon_xor.argb_pixels.size() == 36u);
    constexpr int32_t kBlack = static_cast<int32_t>(0xFF000000u);
    constexpr int32_t kWhite = static_cast<int32_t>(0xFFFFFFFFu);
    if (icon_xor.argb_pixels.size() == 36u) {
        // Original row y=0 maps to y=1, x=0..3 map to x=1..4:
        // (1,1)=Transparent(0), (2,1)=Black, (3,1)=White, (4,1)=Invert->Black, (5,1)=halo White, (4,0)=halo White
        check(3, icon_xor.argb_pixels[1 * 6 + 1] == 0 &&
                     icon_xor.argb_pixels[1 * 6 + 2] == kBlack &&
                     icon_xor.argb_pixels[1 * 6 + 3] == kWhite &&
                     icon_xor.argb_pixels[1 * 6 + 4] == kBlack &&
                     icon_xor.argb_pixels[1 * 6 + 5] == kWhite &&
                     icon_xor.argb_pixels[0 * 6 + 4] == kWhite);
    }

    // 3. Crosshair with Black+Invert and zero native White (like SAI2 0x12d) outlines Black too
    CursorVariant cross{};
    cross.width = 3;
    cross.height = 3;
    cross.nominal_size = 32;
    cross.hot_x = 1;
    cross.hot_y = 1;
    cross.mono_pixels = {
        0, static_cast<uint8_t>(CursorPixel::Black), 0,
        static_cast<uint8_t>(CursorPixel::Invert), static_cast<uint8_t>(CursorPixel::Black),
        static_cast<uint8_t>(CursorPixel::Invert),
        0, static_cast<uint8_t>(CursorPixel::Black), 0,
    };
    PointerIconBitmap icon_cross{};
    check(4, CursorManager::render_variant_to_argb_icon(cross, icon_cross) &&
                 icon_cross.width == 5 && icon_cross.height == 5 &&
                 icon_cross.hot_x == 2 && icon_cross.hot_y == 2 &&
                 icon_cross.argb_pixels[0 * 5 + 2] == kWhite && // white halo above top Black pixel
                 icon_cross.argb_pixels[1 * 5 + 2] == kBlack &&
                 icon_cross.argb_pixels[2 * 5 + 1] == kBlack);

    // 4. Non-XOR opaque cursor (Black+White only, like 0x138 Move) keeps exact size without padding
    CursorVariant move_v1{};
    move_v1.width = 32;
    move_v1.height = 32;
    move_v1.nominal_size = 32;
    move_v1.hot_x = 0;
    move_v1.hot_y = 0;
    move_v1.mono_pixels.assign(32u * 32u, static_cast<uint8_t>(CursorPixel::Transparent));
    move_v1.mono_pixels[0] = static_cast<uint8_t>(CursorPixel::Black);
    move_v1.mono_pixels[1] = static_cast<uint8_t>(CursorPixel::White);
    CursorVariant move_v2{};
    move_v2.width = 64;
    move_v2.height = 64;
    move_v2.nominal_size = 64;
    move_v2.hot_x = 0;
    move_v2.hot_y = 0;
    move_v2.mono_pixels.assign(64u * 64u, static_cast<uint8_t>(CursorPixel::Transparent));
    move_v2.mono_pixels[0] = static_cast<uint8_t>(CursorPixel::Black);

    cm.register_decoded_variant_for_tests(0x138u, move_v1);
    cm.register_decoded_variant_for_tests(0x138u, move_v2);
    cm.register_decoded_variant_for_tests(0x12Du, cross);
    PointerIconBitmap exported_1x{};
    PointerIconBitmap exported_2x{};
    check(5, cm.export_pointer_icon_argb(0x138u, 32, exported_1x) &&
                 exported_1x.width == 32 && exported_1x.height == 32 &&
                 exported_1x.argb_pixels[0] == kBlack && exported_1x.argb_pixels[1] == kWhite &&
                 cm.export_pointer_icon_argb(0x138u, 64, exported_2x) &&
                 exported_2x.width == 64 && exported_2x.height == 64);

    // 5. SAI2 brush-hide policy:
    //    - 0x194..0x196 & 0x1b8 -> always HideNull
    //    - 0x191..0x193 (lasso/wand + / - / intersect) -> never hidden (CustomBitmap)
    //    - 0x190 (shared small arrow) -> dynamically HideNull for brush-circle tools
    //      and CustomBitmap for non-brush tools without requiring a new SetCursor ID
    //    - CustomBitmap for other PE tool cursors & SystemDefault mapping for IDC_*
    static std::atomic<int> s_cursor_changed_calls{0};
    s_cursor_changed_calls.store(0);
    cm.set_cursor_changed_callback([]() { s_cursor_changed_calls.fetch_add(1); });

    cm.register_decoded_variant_for_tests(0x190u, move_v1);
    cm.register_decoded_variant_for_tests(0x191u, move_v1);
    cm.register_decoded_variant_for_tests(0x192u, move_v1);
    cm.register_decoded_variant_for_tests(0x193u, move_v1);

    cm.set_active_cursor(0x195u); // brush/selection-pen family -> HideNull
    auto st = cm.query_canvas_pointer_state();
    check(6, st.kind == PointerIconKind::HideNull && st.cursor_id == 0x195u &&
                 s_cursor_changed_calls.load() == 1);

    cm.set_active_cursor(0x1b8u); // brush circle dot -> HideNull
    st = cm.query_canvas_pointer_state();
    check(7, st.kind == PointerIconKind::HideNull && st.cursor_id == 0x1b8u);

    cm.set_active_cursor(0u); // SetCursor(NULL) -> HideNull
    st = cm.query_canvas_pointer_state();
    check(8, st.kind == PointerIconKind::HideNull && st.cursor_id == 0u);

    cm.set_active_cursor(0x138u); // Move tool -> CustomBitmap
    st = cm.query_canvas_pointer_state();
    check(9, st.kind == PointerIconKind::CustomBitmap && st.cursor_id == 0x138u);

    cm.set_active_cursor(CursorManager::kIdcSizeWe);
    st = cm.query_canvas_pointer_state();
    check(10, st.kind == PointerIconKind::SystemDefault &&
                  st.android_system_type == 1014 /*TYPE_HORIZONTAL_DOUBLE_ARROW*/);

    // 6. WM_SETCURSOR dispatch in WindowManager::dispatch_message, child-to-parent bubbling,
    // NC resize defaults, capture suppression, and u32_LoadCursorW / u32_SetCursor HLE
    const uint64_t scratch_va = vma.virtual_alloc(
        0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
    if (!scratch_va) return false;

    // 5b. Tool-aware 0x190 dynamic toggle + 0x191..0x193 selection-only visibility
    const uint64_t active_ptr_va = scratch_va + 0x100ULL;
    const uint64_t tool_inner_va = scratch_va + 0x200ULL;
    recomp::mem_w<uint64_t>(active_ptr_va, tool_inner_va);
    recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, 13u /*pencil*/);
    recomp::apps::set_sai2_active_tool_type_layout_for_tests({0ULL, 0u});

    // Unprofiled fallback: 0x190 must remain visible (CustomBitmap) rather than breaking tools
    cm.set_active_cursor(0x190u);
    st = cm.query_canvas_pointer_state();
    check(17, st.kind == PointerIconKind::CustomBitmap && st.cursor_id == 0x190u);

    // Enable validated profile probe with active_tool = Pencil (13) -> 0x190 flips to HideNull
    // dynamically WITHOUT re-calling set_active_cursor(0x190u).
    recomp::apps::set_sai2_active_tool_type_layout_for_tests({active_ptr_va, 0x1Cu});
    st = cm.query_canvas_pointer_state();
    check(18, st.kind == PointerIconKind::HideNull && st.cursor_id == 0x190u);

    // Switch active tool in-place across non-brush tools (Lasso=2, Wand=3, Text=5, Bucket=31,
    // InkCurv=38) and brush tools (InkPen=35, Eraser=15) while cursor_id stays 0x190.
    bool dynamic_0x190_ok = true;
    for (uint32_t non_brush_tid : {2u, 3u, 5u, 30u, 31u, 32u, 38u, 48u}) {
        recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, non_brush_tid);
        if (cm.query_canvas_pointer_state().kind != PointerIconKind::CustomBitmap) {
            dynamic_0x190_ok = false;
        }
    }
    for (uint32_t brush_tid : {11u, 13u, 15u, 16u, 27u, 35u, 36u, 40u, 41u}) {
        recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, brush_tid);
        if (cm.query_canvas_pointer_state().kind != PointerIconKind::HideNull) {
            dynamic_0x190_ok = false;
        }
    }
    check(19, dynamic_0x190_ok);

    // 0x191/0x192/0x193 (lasso/wand + / - / intersect) are NEVER hidden even while brush active;
    // 0x194/0x196 remain HideNull even while Lasso (tid=2) is active.
    recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, 13u /*pencil*/);
    bool sel_cursors_ok = true;
    for (uint32_t sel_cid : {0x191u, 0x192u, 0x193u}) {
        cm.set_active_cursor(sel_cid);
        if (cm.query_canvas_pointer_state().kind != PointerIconKind::CustomBitmap) {
            sel_cursors_ok = false;
        }
    }
    recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, 2u /*lasso*/);
    for (uint32_t brush_cid : {0x194u, 0x196u}) {
        cm.set_active_cursor(brush_cid);
        if (cm.query_canvas_pointer_state().kind != PointerIconKind::HideNull) {
            sel_cursors_ok = false;
        }
    }
    check(20, sel_cursors_ok);
    recomp::apps::set_sai2_active_tool_type_layout_for_tests({0ULL, 0u});
    const uint64_t stack_va = scratch_va + 0x4000ULL;
    auto call_u32 = [&](const char* sym, uint64_t p1 = 0, uint64_t p2 = 0) -> uint64_t {
        const uint64_t stub = mm.lookup_hle_stub_va("user32.dll", sym);
        if (!stub) return 0;
        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_va;
        recomp::mem_w<uint64_t>(stack_va, 0x000000007F00BEE8ULL);
        ctx.gpr[1] = p1;
        ctx.gpr[2] = p2;
        mm.try_dispatch_hle(&ctx, stub);
        return ctx.gpr[0];
    };

    static int s_parent_setcursor_calls = 0;
    static int s_child_setcursor_calls = 0;
    static uint64_t s_parent_setcursor_target = 0;
    s_parent_setcursor_calls = 0;
    s_child_setcursor_calls = 0;
    s_parent_setcursor_target = 0;
    const uint64_t marquee_handle = call_u32("LoadCursorW", 0ULL, 0x12Du);
    check(11, marquee_handle == 0x3600012DULL);

    const uint64_t parent_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmSetCursor) {
                ++s_parent_setcursor_calls;
                s_parent_setcursor_target = wp;
                if ((lp & 0xFFFFLL) == 1LL /*HTCLIENT*/) {
                    CursorManager::instance().set_active_cursor(0x12Du);
                    return 1;
                }
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    const uint64_t child_proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            if (msg == kWmSetCursor) {
                ++s_child_setcursor_calls;
            }
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    wm.register_class_w(u"CursorParentTest", parent_proc);
    wm.register_class_w(u"CursorChildTest", child_proc);
    const uint64_t parent_hwnd = wm.create_window_ex_w(
        0, u"CursorParentTest", u"Parent", kWsOverlappedWindow | kWsVisible, 0, 0, 800, 600, 0);
    const uint64_t child_hwnd = wm.create_window_ex_w(
        0, u"CursorChildTest", u"Child", kWsChild | kWsVisible, 10, 10, 400, 400, parent_hwnd);

    // Dispatch WM_MOUSEMOVE on child: WM_SETCURSOR fires on child -> bubbles to parent -> sets 0x12D
    WinMsg64 mv{};
    mv.hwnd = child_hwnd;
    mv.message = kWmMouseMove;
    mv.lParam = (50LL << 16) | 50LL;
    wm.dispatch_message(mv);
    st = cm.query_canvas_pointer_state();
    check(12, s_child_setcursor_calls == 1 && s_parent_setcursor_calls == 1 &&
                  s_parent_setcursor_target == child_hwnd &&
                  st.cursor_id == 0x12Du && st.kind == PointerIconKind::CustomBitmap);

    // Consecutive same-HWND same-HTCLIENT WM_MOUSEMOVE coalesces WM_SETCURSOR,
    // while WM_LBUTTONDOWN on the same HWND still re-dispatches WM_SETCURSOR.
    mv.lParam = (60LL << 16) | 60LL;
    wm.dispatch_message(mv);
    const int calls_after_coalesced_move = s_child_setcursor_calls;
    WinMsg64 ldown{};
    ldown.hwnd = child_hwnd;
    ldown.message = kWmLButtonDown;
    ldown.lParam = (60LL << 16) | 60LL;
    wm.dispatch_message(ldown);
    const int calls_after_ldown = s_child_setcursor_calls;

    // Dispatch WM_NCMOUSEMOVE with HTLEFT (10) -> DefWindowProcW selects IDC_SIZEWE (0x7F84)
    WinMsg64 ncmv{};
    ncmv.hwnd = parent_hwnd;
    ncmv.message = kWmNcMouseMove;
    ncmv.wParam = 10ULL; // HTLEFT
    wm.dispatch_message(ncmv);
    check(13, cm.active_cursor_id() == CursorManager::kIdcSizeWe);

    // Dispatch WM_NCMOUSEMOVE with HTTOP (12) -> DefWindowProcW selects IDC_SIZENS (0x7F85)
    ncmv.wParam = 12ULL; // HTTOP
    wm.dispatch_message(ncmv);
    check(14, cm.active_cursor_id() == CursorManager::kIdcSizeNs);

    // SetCapture suppresses WM_SETCURSOR during active drags; release_capture()
    // clears coalescing state so the next WM_MOUSEMOVE re-dispatches WM_SETCURSOR.
    const int before_cap_calls = s_child_setcursor_calls;
    wm.set_capture(child_hwnd);
    wm.dispatch_message(mv);
    check(15, s_child_setcursor_calls == before_cap_calls &&
                  cm.active_cursor_id() == CursorManager::kIdcSizeNs);
    wm.release_capture();
    wm.dispatch_message(mv);
    check(21, calls_after_coalesced_move == 1 &&
                  calls_after_ldown == 2 &&
                  s_child_setcursor_calls == before_cap_calls + 1 &&
                  cm.active_cursor_id() == 0x12Du);

    // Stale toolbar IDC_ARROW (0x7F00) over canvas must never flash TYPE_ARROW:
    // - with a brush-circle tool active -> HideNull
    // - with a non-brush tool active -> holds last visible PE custom cursor (0x12D)
    // - non-arrow system cursors (IDC_SIZEWE) still resolve as SystemDefault
    recomp::apps::set_sai2_active_tool_type_layout_for_tests({active_ptr_va, 0x1Cu});
    recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, 13u /*pencil*/);
    cm.set_active_cursor(CursorManager::kIdcArrow);
    const auto stale_arrow_brush = cm.query_canvas_pointer_state();
    recomp::mem_w<uint32_t>(tool_inner_va + 0x1Cu, 2u /*lasso*/);
    const auto stale_arrow_non_brush = cm.query_canvas_pointer_state();
    cm.set_active_cursor(CursorManager::kIdcSizeWe);
    const auto nc_resize_state = cm.query_canvas_pointer_state();
    check(22, stale_arrow_brush.kind == PointerIconKind::HideNull &&
                  stale_arrow_non_brush.kind == PointerIconKind::CustomBitmap &&
                  stale_arrow_non_brush.cursor_id == 0x12Du &&
                  nc_resize_state.kind == PointerIconKind::SystemDefault &&
                  nc_resize_state.android_system_type == 1014);
    recomp::apps::set_sai2_active_tool_type_layout_for_tests({0ULL, 0u});

    // u32_SetCursor returns previous HCURSOR and fires cursor-changed callback on transition
    cm.set_active_cursor(CursorManager::kIdcSizeNs);
    const int cbs_before = s_cursor_changed_calls.load();
    const uint64_t prev_hcur = call_u32("SetCursor", marquee_handle);
    check(16, prev_hcur == (0x36000000ULL | CursorManager::kIdcSizeNs) &&
                  cm.active_cursor_id() == 0x12Du &&
                  s_cursor_changed_calls.load() == cbs_before + 1);

    // Cold-start IDC_ARROW before any custom PE cursor was displayed:
    // - with canvas hide predicate installed -> HideNull (no OS arrow flash)
    // - without canvas hide predicate (generic Win32 app) -> SystemDefault (TYPE_ARROW)
    cm.reset_for_tests();
    recomp::os::register_application_hle();
    const auto cold_with_pred = cm.query_canvas_pointer_state();
    cm.set_canvas_hide_cursor_predicate(nullptr);
    const auto cold_generic = cm.query_canvas_pointer_state();
    check(23, cold_with_pred.kind == PointerIconKind::HideNull &&
                  cold_generic.kind == PointerIconKind::SystemDefault &&
                  cold_generic.android_system_type == 1000);

    wm.destroy_window(child_hwnd);
    wm.destroy_window(parent_hwnd);
    wm.reset_for_tests();
    vma.virtual_free(scratch_va, 0, recomp::mem::kMemRelease);
    std::printf("[CURSOR-MGR-SETCURSOR] ok=%s sub_fail=0x%x\n", ok ? "true" : "false", sub_fail);
    return ok;
}

} // namespace

int main() {
    uint32_t fail_mask = 0;
    if (!test_guest_heap_recycling()) fail_mask |= (1u << 4);
    if (!wp21::run()) fail_mask |= (1u << 0);
    if (!test_enable_window_semantics()) fail_mask |= (1u << 5);
    if (!test_queue_synchronized_pointer_button_state()) fail_mask |= (1u << 6);
    if (!test_cancel_mode_and_syscommand_defaults()) fail_mask |= (1u << 10);
    if (!test_window_placement_state()) fail_mask |= (1u << 11);
    if (!test_owned_popup_window_semantics()) fail_mask |= (1u << 12);
    if (!test_zero_size_window_contracts()) fail_mask |= (1u << 7);
    if (!test_surface_geometry_generation()) fail_mask |= (1u << 13);
    if (!test_hit_testing_and_screen_rect_contracts()) fail_mask |= (1u << 8);
    if (!test_wp22_gdi()) fail_mask |= (1u << 1);
    if (!test_wp23_fonts()) fail_mask |= (1u << 2);
    if (!test_gdi_dc_clip_all_primitives()) fail_mask |= (1u << 9);
    if (!wp24::run()) fail_mask |= (1u << 3);
    if (!test_queue_coalescing_and_nc_hit_cache()) fail_mask |= (1u << 14);
    if (!test_sfl_host_menu_injection_and_desktop_resize()) fail_mask |= (1u << 15);
    if (!test_fullscreen_windowposchanging_and_framechanged()) fail_mask |= (1u << 16);
    if (!test_nested_enum_child_swp_noredraw_and_rdw_frame()) fail_mask |= (1u << 17);
    if (!test_shell_folder_rename_and_shfileop()) fail_mask |= (1u << 18);
    if (!test_hardware_keyboard_ime_bridge_contracts()) fail_mask |= (1u << 19);
    if (!test_fullscreen_stage2_enter_generation_and_profile_fallback()) fail_mask |= (1u << 20);
    if (!test_cursor_manager_and_wm_setcursor_contracts()) fail_mask |= (1u << 21);
    std::printf("[P2A-GUI-SUITE] fail_mask=0x%x\n", fail_mask);
    return fail_mask ? 1 : 0;
}
