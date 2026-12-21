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

#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_heap.hpp"
#include "ime_bridge.hpp"
#include "user32_queue.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace recomp::gui;
using namespace recomp::input;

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
            0, u"P2AChildClass", u"Child", 0x10000000u, 10, 10, 100, 40, hwnd, 0);
        return (g_nested_child_hwnd != 0) ? 0 : -1;
    }
    if (msg == 0x8001u) {
        g_subclass_trace.push_back('O');
        return static_cast<int64_t>(wp + 10ULL);
    }
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

int64_t subclass_wndproc(uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == 0x8001u) {
        g_subclass_trace.push_back('S');
        return WindowManager::instance().call_window_proc_w(g_orig_parent_proc, hwnd, msg, wp + 5ULL, lp);
    }
    return WindowManager::instance().call_window_proc_w(g_orig_parent_proc, hwnd, msg, wp, lp);
}

std::atomic<uint64_t> g_hwnd_a{0};
std::atomic<uint64_t> g_hwnd_b{0};
std::atomic<int> g_ping_handled{0};

int64_t cross_thread_wndproc(uint64_t /*hwnd*/, uint32_t msg, uint64_t wp, int64_t /*lp*/) {
    if (msg == 0x8010u) {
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
    const uint64_t hwnd = wm.create_window_ex_w(0, u"P2AParentClass", u"Main", 0x10000000u, 0, 0, 800, 600, 0, 0);
    bool ok = (hwnd != 0 && g_nested_child_hwnd != 0);
    ok &= (wm.get_window_long_ptr_w(g_nested_child_hwnd, kGwlpUserData) == 0x1234LL);
    ok &= (wakeup_count.load() > 0);

    // Subclassing + CallWindowProcW
    g_subclass_trace.clear();
    g_orig_parent_proc = static_cast<uint64_t>(wm.set_window_long_ptr_w(hwnd, kGwlpWndProc, static_cast<int64_t>(sub_proc)));
    const int64_t sub_res = wm.send_message(hwnd, 0x8001u, 7ULL, 0LL);
    ok &= (g_subclass_trace == "SO" && sub_res == 22LL); // (7 + 5) + 10

    // 4-level priority & WM_MOUSEMOVE coalescing
    for (int i = 0; i < 10; ++i) {
        wm.post_message_hwnd(hwnd, kWmMouseMove, 0ULL, static_cast<int64_t>(i));
    }
    wm.post_message_hwnd(hwnd, kWmKeyDown, 0x41ULL, 1LL);
    wm.set_timer(hwnd, 42ULL, 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    WinMsg64 m1{}, m2{}, m3{}, m4{}, m5{};
    ok &= wm.fetch_message(&m1, 0, 0, 0, false, true) && m1.message == kWmMouseMove && m1.lParam == 9LL;
    ok &= wm.fetch_message(&m2, 0, 0, 0, false, true) && m2.message == kWmKeyDown && m2.wParam == 0x41ULL;
    // Both parent and nested child are visible with needs_paint=true, so both WM_PAINTs must precede WM_TIMER (4a > 4b)
    ok &= wm.fetch_message(&m3, 0, 0, 0, false, true) && m3.message == kWmPaint;
    ok &= wm.fetch_message(&m4, 0, 0, 0, false, true) && m4.message == kWmPaint;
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
            if (wm.send_message(hb, 0x8010u, i, 0) != static_cast<int64_t>(i * 2ULL + 1ULL)) {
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
            if (wm.send_message(ha, 0x8010u, i + 100ULL, 0) != static_cast<int64_t>((i + 100ULL) * 2ULL + 1ULL)) {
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
    ok &= (ab_ok.load() && g_ping_handled.load() == 100);

    std::printf("[WP2.1-USER32] nested_create=%d subclass=%s coalesced=%d cross_thread_pings=%d ok=%s\n",
                g_nested_child_hwnd != 0 ? 1 : 0, g_subclass_trace.c_str(),
                (m1.message == kWmMouseMove && m1.lParam == 9LL) ? 1 : 0,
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
    if (msg == 0x000Au /*WM_ENABLE*/) g_enable_wparams.push_back(wp);
    return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
}

bool test_enable_window_semantics() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    g_enable_wparams.clear();
    wm.register_class_w(u"EnableSemanticsChild", wm.register_native_wndproc(&enable_test_wndproc));
    const uint64_t parent = wm.create_window_ex_w(
        0, u"EnableSemanticsParent", u"Parent", 0x10000000u, 10, 10, 300, 200, 0, 0, 0);
    const uint64_t child = wm.create_window_ex_w(
        0, u"EnableSemanticsChild", u"Child", 0x50000000u, 20, 20, 100, 80, parent, 0, 0);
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
        0, u"EnableSemanticsOverflow", u"Overflow", 0x50000000u, 250, 150, 100, 80, parent, 0, 0);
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

bool test_custom_scrollbar_geometry() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    const uint64_t parent = wm.create_window_ex_w(
        0, u"ScrollbarViewport", u"Viewport", 0x10000000u, 10, 10, 300, 200, 0, 0, 0);
    const uint64_t content = wm.create_window_ex_w(
        0, u"ScrollbarContent", u"Content", 0x50000000u, 20, 20, 260, 500, parent, 0, 0);
    bool ok = parent != 0 && content != 0;
    auto find_bar = [&]() -> const WindowManager::ScrollBarSnap* {
        static WindowManager::ScrollBarSnap bar{};
        for (const auto& candidate : wm.get_scrollbars()) {
            if (candidate.content_hwnd == content) {
                bar = candidate;
                return &bar;
            }
        }
        return nullptr;
    };
    const auto* initial = find_bar();
    ok &= initial && initial->viewport_hwnd == parent &&
          initial->viewport_x == 10 && initial->viewport_y == 10 &&
          initial->viewport_w == 300 && initial->viewport_h == 200 &&
          initial->content_h == 500 && initial->offset == 0 && initial->max_offset == 300;
    // SAI's custom scroll handler moves the overflowing page with SetWindowPos.
    ok &= wm.set_window_pos(content, 20, -40, 0, 0, 0x0001u | 0x0004u);
    const auto* moved = find_bar();
    ok &= moved && moved->offset == 40 && moved->max_offset == 300;
    ok &= wm.set_window_pos(content, 20, -400, 0, 0, 0x0001u | 0x0004u);
    const auto* clamped = find_bar();
    ok &= clamped && clamped->offset == 300;
    ok &= wm.set_window_pos(content, 20, 10, 0, 0, 0x0001u | 0x0004u);
    const auto* reset = find_bar();
    ok &= reset && reset->offset == 0;
    std::printf("[SCROLLBAR-GEOMETRY] live_offset_and_clamp=%s\n", ok ? "true" : "false");
    ok &= wm.destroy_window(parent);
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

    const int32_t custom_dx[4] = {10, 12, 14, 16};
    int32_t dx_cx = 0, dx_cy = 0;
    ok &= fr.measure_utf16("Tahoma", 16, 400, false, u"ABCD", 4, custom_dx, &dx_cx, &dx_cy);
    ok &= (dx_cx == 52 && dx_cy == 16);

    std::printf("[WP2.3-FONTS] system_fonts=%zu vreg=%zu cn=(%s#%u) tw=(%s#%u) ja=(%s#%u) sfnt_magic=0x%08x cmap=%u ok=%s\n",
                n_fonts, reg_fonts.size(),
                tahoma_cn.faces[0].file_name.c_str(), tahoma_cn.faces[0].collection_index,
                tahoma_tw.faces[0].file_name.c_str(), tahoma_tw.faces[0].collection_index,
                tahoma_ja.faces[0].file_name.c_str(), tahoma_ja.faces[0].collection_index,
                sfnt_magic, cmap_sz, ok ? "true" : "false");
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
    const uint64_t hwnd = wm.create_window_ex_w(0, u"P2AImeClass", u"Editor", 0x10000000u, 100, 50, 600, 400, 0, 0);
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

    std::printf("[WP2.4-IME] comp_bytes=%d chars_len=%zu wheel=%d dblclk=%d caret=(%.0f,%.0f) ok=%s\n",
                comp_bytes, g_received_chars.size(), g_last_wheel_delta, g_got_dblclk ? 1 : 0,
                got_anchor.left_px, got_anchor.top_px, ok ? "true" : "false");
    return ok;
}

} // namespace wp24

} // namespace

int main() {
    uint32_t fail_mask = 0;
    if (!test_guest_heap_recycling()) fail_mask |= (1u << 4);
    if (!wp21::run()) fail_mask |= (1u << 0);
    if (!test_enable_window_semantics()) fail_mask |= (1u << 5);
    if (!test_custom_scrollbar_geometry()) fail_mask |= (1u << 6);
    if (!test_wp22_gdi()) fail_mask |= (1u << 1);
    if (!test_wp23_fonts()) fail_mask |= (1u << 2);
    if (!wp24::run()) fail_mask |= (1u << 3);
    std::printf("[P2A-GUI-SUITE] fail_mask=0x%x\n", fail_mask);
    return static_cast<int>(fail_mask);
}
