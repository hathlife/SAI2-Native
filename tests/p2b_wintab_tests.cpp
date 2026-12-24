// WP2.6 verification suite (Appendix E.4): WinTab 1.4 HLE, GetVersionExW Win10,
// PACKET 8-byte alignment, historical point expansion, 3-layer anti-double-fire defense,
// palm rejection, eraser invert, and 1024-slot ring edge-packet preservation.

#include "ime_bridge.hpp"
#include "canvas_gesture.hpp"
#include "guest_pointer_dispatch.hpp"
#include "pointer_hle.hpp"
#include "stylus_slot_override.hpp"
#include "user32_queue.hpp"
#include "wintab_hle.hpp"
#include "win32_input_constants.hpp"
#include "win32_window_commands.hpp"
#include "win32_window_styles.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace recomp::gui;
using namespace recomp::input;
using namespace recomp::win32;
using namespace recomp::wintab;

namespace {

uint32_t rd_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
int32_t rd_i32(const uint8_t* p) noexcept {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
uint64_t rd_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

// Decodes packet using kSupportedPktData layout (64 bytes, 8-byte aligned)
struct DecodedPacket {
    uint64_t hctx;
    uint32_t status;
    uint32_t time_ms;
    uint32_t changed;
    uint32_t serial;
    uint32_t cursor;
    uint32_t buttons;
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t pressure;
    int32_t azimuth;
    int32_t altitude;
    int32_t twist;
};

DecodedPacket decode_supported_packet(const uint8_t* p) noexcept {
    DecodedPacket d{};
    size_t off = 0;
    d.hctx = rd_u64(p + off); off += 8;
    d.status = rd_u32(p + off); off += 4;
    d.time_ms = rd_u32(p + off); off += 4;
    d.changed = rd_u32(p + off); off += 4;
    d.serial = rd_u32(p + off); off += 4;
    d.cursor = rd_u32(p + off); off += 4;
    d.buttons = rd_u32(p + off); off += 4;
    d.x = rd_i32(p + off); off += 4;
    d.y = rd_i32(p + off); off += 4;
    d.z = rd_i32(p + off); off += 4;
    d.pressure = rd_u32(p + off); off += 4;
    d.azimuth = rd_i32(p + off); off += 4;
    d.altitude = rd_i32(p + off); off += 4;
    d.twist = rd_i32(p + off); off += 4;
    return d;
}

bool test_wintab_info_alignment_and_win10() {
    // 1. GetVersionExW returns Win10 (10.0.19045) so SAI 2 bypasses Vista/Win7 RTS COM
    OsVersionInfoW64 osv{};
    osv.dwOSVersionInfoSize = sizeof(osv);
    if (!hle_GetVersionExW(&osv) || osv.dwMajorVersion != 10u || osv.dwMinorVersion != 0u ||
        osv.dwBuildNumber < 19045u || osv.dwPlatformId != 2u) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: GetVersionExW unexpected version\n");
        return false;
    }

    auto& wt = WinTabManager::instance();
    wt.reset_for_tests();
    wt.set_logical_desktop(2000, 1000);

    // 2. WTInfoW DVC_NAME must NEVER contain "microsoft device"
    char16_t dev_name[64]{};
    const uint32_t name_bytes = wt.wt_info_w(kWtiDevices, kDvcName, dev_name);
    if (name_bytes == 0) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: DVC_NAME empty\n");
        return false;
    }
    std::string lower_name;
    for (size_t i = 0; i < 64 && dev_name[i] != 0; ++i) {
        lower_name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(dev_name[i] & 0x7Fu))));
    }
    if (lower_name.find("microsoft device") != std::string::npos) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: DVC_NAME blacklisted: %s\n", lower_name.c_str());
        return false;
    }

    // 3. Axes & Eraser cursor metadata
    WinTabAxis ax_x{}, ax_p{}, ax_ori[3]{};
    if (wt.wt_info_w(kWtiDevices, kDvcX, &ax_x) != sizeof(WinTabAxis) || ax_x.axMax != 2000 * kSubpixelScale) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: DVC_X mismatch\n");
        return false;
    }
    if (wt.wt_info_w(kWtiDevices, kDvcNPressure, &ax_p) != sizeof(WinTabAxis) || ax_p.axMax != kMaxPressure) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: DVC_NPRESSURE mismatch\n");
        return false;
    }
    if (wt.wt_info_w(kWtiDevices, kDvcOrientation, ax_ori) != sizeof(ax_ori) || ax_ori[1].axMin != -900) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: DVC_ORIENTATION mismatch\n");
        return false;
    }
    uint32_t eraser_type = 0;
    if (wt.wt_info_w(kWtiCursors + 1u, kCsrType, &eraser_type) != 4u || eraser_type != kCsrTypeEraser) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: eraser CSR_TYPE mismatch (0x%x)\n", eraser_type);
        return false;
    }
    // SAI2 validates cursor metadata during startup; incomplete WTInfo fields
    // produce WinTab driver errors. That is a separate issue from the exit
    // crash: sflWintabCtrlWindow's WndProc passes legacy Get/SetWindowLongW a
    // GWLP_USERDATA pointer whose high 32 bits are truncated, so teardown
    // dereferences an invalid low address unless the object fits in 32 bits.
    for (uint32_t cursor = 0; cursor < 2; ++cursor) {
        const uint32_t category = kWtiCursors + cursor;
        uint32_t capabilities = ~0u, type = 0;
        uint8_t buttons = 0, button_bits = 0;
        std::array<uint8_t, 32> button_map{};
        if (wt.wt_info_w(category, kCsrCapabilities, &capabilities) != sizeof(capabilities) ||
            wt.wt_info_w(category, kCsrButtons, &buttons) != sizeof(buttons) || buttons != 3u ||
            wt.wt_info_w(category, kCsrButtonBits, &button_bits) != sizeof(button_bits) ||
            button_bits < buttons ||
            wt.wt_info_w(category, kCsrButtonMap, button_map.data()) != button_map.size() ||
            button_map[0] != 1u || button_map[1] != 2u || button_map[2] != 3u ||
            wt.wt_info_w(category, kCsrType, &type) != sizeof(type)) {
            std::fprintf(stderr, "[WP2.6-A] FAIL: cursor %u metadata incomplete\n", cursor);
            return false;
        }
    }
    uint32_t packet_rate = 0, packet_data = 0, cursor_types = 0;
    if (wt.wt_info_w(kWtiDevices, kDvcPktRate, &packet_rate) != sizeof(packet_rate) || packet_rate != 240u ||
        wt.wt_info_w(kWtiDevices, kDvcPktData, &packet_data) != sizeof(packet_data) ||
        packet_data != kSupportedPktData ||
        wt.wt_info_w(kWtiDevices, kDvcNCsrTypes, &cursor_types) != sizeof(cursor_types) || cursor_types != 2u) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: device metadata incomplete\n");
        return false;
    }

    // 4. 8-byte alignment of PACKET with PK_CONTEXT + Y-axis top-down vs bottom-up mapping
    const size_t stride = calc_packet_stride(kSupportedPktData);
    if ((stride % 8u) != 0 || stride != 64u) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: expected 64B (8-byte aligned) stride, got %zu\n", stride);
        return false;
    }

    // Top-down (lcOutExtY < 0) vs bottom-up (lcOutExtY > 0)
    LogContextW lc_sys{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc_sys); // lcOutExtY = -16000
    LogContextW lc_dig{};
    wt.wt_info_w(kWtiDefContext, 0, &lc_dig); // lcOutExtY = +16000

    RawStylusSample s{};
    s.serial = 42;
    s.norm_x = 0.5f;
    s.norm_y = 0.25f;
    s.pressure = 0.5f;
    uint8_t buf_sys[64]{}, buf_dig[64]{};
    pack_wintab_packet(0x60000100ULL, lc_sys, s, buf_sys);
    pack_wintab_packet(0x60000100ULL, lc_dig, s, buf_dig);
    const auto d_sys = decode_supported_packet(buf_sys);
    const auto d_dig = decode_supported_packet(buf_dig);
    if (d_sys.hctx != 0x60000100ULL || d_sys.pressure != static_cast<uint32_t>(kMaxPressure / 2) ||
        d_sys.x != 1000 * kSubpixelScale || d_sys.y != 250 * kSubpixelScale ||
        d_dig.y != 750 * kSubpixelScale) {
        std::fprintf(stderr, "[WP2.6-A] FAIL: coord/pressure pack mismatch (sys.y=%d dig.y=%d p=%u)\n",
                     d_sys.y, d_dig.y, d_sys.pressure);
        return false;
    }
    return true;
}

bool test_history_expansion_and_dual_exports() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();

    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiCanvas", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SaiCanvas", u"Canvas", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    // Drain initial WM_PAINT so queue is clean
    WinMsg64 tmp{};
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoMessages; // CXO_SYSTEM off for pure WinTab batch check
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    // First DOWN at t=100
    NormalizedMotionPacket down{};
    down.tool = InputToolType::Stylus;
    down.action = InputAction::Down;
    down.device_id = 3;
    down.pointer_id = 1;
    down.phys_x = 100.0f;
    down.phys_y = 200.0f;
    down.pressure = 0.2f;
    down.time_ms = 100;
    router.process_packet(down);

    // Next MOVE carries 6 historical points + 1 final point (7 new samples -> 8 total with DOWN)
    std::array<HistoricalPoint, 6> hist{};
    for (size_t i = 0; i < 6; ++i) {
        hist[i].phys_x = 110.0f + static_cast<float>(i) * 10.0f;
        hist[i].phys_y = 200.0f;
        hist[i].pressure = 0.3f + static_cast<float>(i) * 0.1f;
        hist[i].time_ms = 102u + static_cast<uint32_t>(i) * 2u;
    }
    NormalizedMotionPacket mv = down;
    mv.action = InputAction::Move;
    mv.phys_x = 170.0f;
    mv.phys_y = 200.0f;
    mv.pressure = 0.9f;
    mv.time_ms = 114;
    mv.history = hist.data();
    mv.history_count = hist.size();
    router.process_packet(mv);

    // Coalesced WT_PACKET wake message must appear exactly once
    int wt_msgs = 0;
    int mouse_msgs = 0;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWtPacketMsg) ++wt_msgs;
        if (tmp.message == kWmLButtonDown || tmp.message == kWmMouseMove || tmp.message == kWmLButtonUp) ++mouse_msgs;
    }
    if (wt_msgs != 1 || mouse_msgs != 0) {
        std::fprintf(stderr, "[WP2.6-B] FAIL: expected 1 coalesced WT_PACKET and 0 mouse msgs, got wt=%d mouse=%d\n",
                     wt_msgs, mouse_msgs);
        return false;
    }

    // Primary export #2: WTPacketsGet drains all 8 chronological packets cleanly aligned at 64B stride
    std::vector<uint8_t> raw(16 * 64u, 0);
    const int32_t got = wt.wt_packets_get(hctx, 16, raw.data());
    if (got != 8) {
        std::fprintf(stderr, "[WP2.6-B] FAIL: expected 8 packets (1 down + 6 hist + 1 final), got %d\n", got);
        return false;
    }
    uint32_t prev_serial = 0;
    int32_t prev_x = -1;
    uint32_t target_serial = 0;
    int32_t target_x = 0;
    for (int32_t i = 0; i < got; ++i) {
        const auto d = decode_supported_packet(raw.data() + static_cast<size_t>(i) * 64u);
        if (d.hctx != hctx || d.serial <= prev_serial || d.x <= prev_x) {
            std::fprintf(stderr, "[WP2.6-B] FAIL: packet #%d ordering/alignment broken (serial=%u x=%d)\n",
                         i, d.serial, d.x);
            return false;
        }
        prev_serial = d.serial;
        prev_x = d.x;
        if (i == 3) {
            target_serial = d.serial;
            target_x = d.x;
        }
    }

    // Primary export #1: WTPacket(hctx, serial, lpPkt) fetches exact packet by serial
    uint8_t single[64]{};
    if (!wt.wt_packet(hctx, target_serial, single)) {
        std::fprintf(stderr, "[WP2.6-B] FAIL: WTPacket failed for serial %u\n", target_serial);
        return false;
    }
    const auto ds = decode_supported_packet(single);
    if (ds.serial != target_serial || ds.x != target_x) {
        std::fprintf(stderr, "[WP2.6-B] FAIL: WTPacket mismatch (got serial=%u x=%d, want %u/%d)\n",
                     ds.serial, ds.x, target_serial, target_x);
        return false;
    }
    return true;
}

bool test_anti_double_fire_and_ordinary_pen_mouse_messages() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    auto& dispatcher = recomp::input::GuestPointerDispatcher::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();

    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiCanvas2", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SaiCanvas2", u"Canvas2", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 tmp{};
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    // CXO_SYSTEM ON. The router only feeds WinTab; the unified dispatcher is
    // solely responsible for the final point's ordinary Win32 mouse message.
    // SAI's modal loops drop MI_WP_SIGNATURE-tagged mouse messages, so pen
    // clicks on menus/buttons must arrive untagged (zero extra info).
    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoSystem | kCxoMessages;
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    std::array<HistoricalPoint, 6> hist{};
    for (size_t i = 0; i < 6; ++i) {
        hist[i].phys_x = 300.0f + static_cast<float>(i) * 5.0f;
        hist[i].phys_y = 300.0f;
        hist[i].pressure = 0.5f;
        hist[i].time_ms = 200u + static_cast<uint32_t>(i);
    }
    NormalizedMotionPacket mv{};
    mv.tool = InputToolType::Stylus;
    mv.action = InputAction::Move;
    mv.device_id = 5;
    mv.pointer_id = 0x2A;
    mv.phys_x = 350.0f;
    mv.phys_y = 300.0f;
    mv.pressure = 0.6f;
    mv.time_ms = 210;
    mv.history = hist.data();
    mv.history_count = hist.size();
    router.process_packet(mv);

    int mouse_moves = 0;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmMouseMove || tmp.message == kWmLButtonDown || tmp.message == kWmLButtonUp) ++mouse_moves;
    }
    if (mouse_moves != 0) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: router synthesised %d mouse messages; dispatcher is not sole owner\n",
                     mouse_moves);
        return false;
    }
    const auto hover_result = dispatcher.dispatch(mv);
    constexpr uint64_t expected_extra = 0ULL;
    mouse_moves = 0;
    uint64_t seen_extra = 0;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmMouseMove) {
            ++mouse_moves;
            seen_extra = hle_GetMessageExtraInfo();
            const int16_t x = static_cast<int16_t>(tmp.lParam & 0xFFFF);
            const int16_t y = static_cast<int16_t>((tmp.lParam >> 16) & 0xFFFF);
            if (x != 350 || y != 300 || tmp.wParam != 0) {
                std::fprintf(stderr, "[WP2.6-C] FAIL: final-point local/lParam mismatch x=%d y=%d wp=0x%llx\n",
                             x, y, static_cast<unsigned long long>(tmp.wParam));
                return false;
            }
        }
    }
    if (!hover_result.posted || mouse_moves != 1 || seen_extra != expected_extra) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: mouse_moves=%d extra=0x%llx (want 1, 0x%llx)\n",
                     mouse_moves, static_cast<unsigned long long>(seen_extra),
                     static_cast<unsigned long long>(expected_extra));
        return false;
    }

    // Confirm all 7 samples still went to WinTab (history is NOT replayed as mouse messages).
    std::vector<uint8_t> raw(16 * 64u, 0);
    if (wt.wt_packets_get(hctx, 16, raw.data()) != 7) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: expected 7 WinTab samples with CXO_SYSTEM on\n");
        return false;
    }

    // Unified drag path: one left-button capture target and MK_LBUTTON moves.
    NormalizedMotionPacket pen{};
    pen.tool = InputToolType::Stylus;
    pen.device_id = 5;
    pen.pointer_id = 0x2A;
    pen.action = InputAction::Down;
    pen.phys_x = 360.0f;
    pen.phys_y = 320.0f;
    pen.time_ms = 220;
    router.process_packet(pen);
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    auto fetch_legacy_mouse = [&](WinMsg64& out_msg) -> bool {
        while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
            if (tmp.message < kWmPointerUpdate || tmp.message > kWmPointerHWheel) {
                out_msg = tmp;
                return true;
            }
        }
        return false;
    };
    dispatcher.dispatch(pen);
    WinMsg64 legacy{};
    if (!fetch_legacy_mouse(legacy) || legacy.message != kWmMouseMove ||
        !fetch_legacy_mouse(legacy) || legacy.message != kWmLButtonDown ||
        tmp.hwnd != hwnd || tmp.wParam != 1ULL || hle_GetMessageExtraInfo() != expected_extra) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: unified pen down sequence/tag mismatch\n");
        return false;
    }
    auto drag = pen;
    drag.action = InputAction::Move;
    drag.phys_x = 390.0f;
    drag.phys_y = 330.0f;
    drag.time_ms = 222;
    dispatcher.dispatch(drag);
    if (!fetch_legacy_mouse(legacy) || legacy.message != kWmMouseMove ||
        tmp.wParam != 1ULL || tmp.lParam != ((330LL << 16) | 390LL) || hle_GetMessageExtraInfo() != expected_extra) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: captured drag was not delivered once with MK_LBUTTON to local coords\n");
        return false;
    }
    auto lift = drag;
    lift.action = InputAction::Up;
    lift.time_ms = 224;
    dispatcher.dispatch(lift);
    if (!fetch_legacy_mouse(legacy) || legacy.message != kWmLButtonUp ||
        tmp.hwnd != hwnd || tmp.wParam != 0ULL || hle_GetMessageExtraInfo() != expected_extra) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: unified pen up mismatch\n");
        return false;
    }

    // Physical mouse: router emits nothing, dispatcher emits exactly one untagged move.
    NormalizedMotionPacket mouse_pkt{};
    mouse_pkt.tool = InputToolType::Mouse;
    mouse_pkt.action = InputAction::Move;
    mouse_pkt.phys_x = 400.0f;
    mouse_pkt.phys_y = 400.0f;
    mouse_pkt.time_ms = 300;
    router.process_packet(mouse_pkt);
    if (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: router emitted a message for a physical mouse packet\n");
        return false;
    }
    dispatcher.dispatch(mouse_pkt);
    if (!wm.fetch_message(&tmp, 0, 0, 0, false, true) || tmp.message != kWmMouseMove ||
        tmp.wParam != 0ULL || hle_GetMessageExtraInfo() != 0ULL) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: physical mouse mis-tagged with extra=0x%llx\n",
                     static_cast<unsigned long long>(hle_GetMessageExtraInfo()));
        return false;
    }
    if (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: physical mouse was dispatched more than once\n");
        return false;
    }

    // CXO_SYSTEM off: pen still reaches WinTab but the sole Win32 mouse gate suppresses all Guest mouse messages.
    wt.active_context()->lc.lcOptions = kCxoMessages;
    auto suppressed = drag;
    suppressed.action = InputAction::HoverMove;
    suppressed.history = nullptr;
    suppressed.history_count = 0;
    suppressed.time_ms = 400;
    router.process_packet(suppressed);
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    const auto gated = dispatcher.dispatch(suppressed);
    bool saw_pointer_only = false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmLButtonDown || tmp.message == kWmMouseMove || tmp.message == kWmLButtonUp) {
            std::fprintf(stderr, "[WP2.6-C] FAIL: CXO_SYSTEM-off pen mouse message escaped unified gate\n");
            return false;
        }
        if (tmp.message == kWmPointerUpdate || tmp.message == kWmPointerEnter) saw_pointer_only = true;
    }
    if (!gated.posted || !saw_pointer_only) {
        std::fprintf(stderr, "[WP2.6-C] FAIL: Windows Ink pointer update missing with CXO_SYSTEM off\n");
        return false;
    }
    return true;
}

bool test_palm_rejection_eraser_and_ring_edge_preservation() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();

    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiCanvas3", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SaiCanvas3", u"Canvas3", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);

    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoMessages;
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    // 1. Palm rejection during stylus hover & <150ms after hover exit
    NormalizedMotionPacket hover{};
    hover.tool = InputToolType::Stylus;
    hover.action = InputAction::HoverEnter;
    hover.device_id = 7;
    hover.pointer_id = 1;
    hover.phys_x = 500.0f;
    hover.phys_y = 500.0f;
    hover.time_ms = 1000;
    if (!router.process_packet(hover)) return false;

    NormalizedMotionPacket finger{};
    finger.tool = InputToolType::Finger;
    finger.action = InputAction::Down;
    finger.phys_x = 900.0f;
    finger.phys_y = 700.0f;
    finger.time_ms = 1010;
    if (router.process_packet(finger)) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: finger accepted during stylus proximity\n");
        return false;
    }

    hover.action = InputAction::HoverExit;
    hover.time_ms = 1050;
    router.process_packet(hover);

    finger.time_ms = 1150; // 100ms < 150ms post-hover guard
    if (router.process_packet(finger)) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: finger accepted 100ms after hover exit\n");
        return false;
    }
    finger.time_ms = 1205; // 155ms >= 150ms -> allowed
    if (!router.process_packet(finger)) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: finger rejected 155ms after hover exit\n");
        return false;
    }
    {
        std::vector<uint8_t> hover_drain(4 * 64u, 0);
        wt.wt_packets_get(hctx, 4, hover_drain.data());
    }

    // 2. A fresh DOWN supersedes the previous stroke even if Android changed
    // the pointer id. The old transaction must receive an UP edge first.
    NormalizedMotionPacket s1{};
    s1.tool = InputToolType::Stylus;
    s1.action = InputAction::Down;
    s1.device_id = 7;
    s1.pointer_id = 1;
    s1.phys_x = 600.0f;
    s1.phys_y = 400.0f;
    s1.pressure = 0.5f;
    s1.time_ms = 1300;
    if (!router.process_packet(s1)) return false;

    NormalizedMotionPacket s2 = s1;
    s2.pointer_id = 2;
    s2.time_ms = 1305;
    if (!router.process_packet(s2)) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: new DOWN rejected while previous pointer was active\n");
        return false;
    }

    // Lift the new pointer. The stale UP for the superseded pointer must not
    // terminate the new session.
    s2.action = InputAction::Up;
    s2.pressure = 0.0f;
    s2.time_ms = 1310;
    if (!router.process_packet(s2) || router.has_active_stylus()) return false;

    // Drain ring before eraser check: DOWN(1) + synthetic UP(1) + new DOWN(1) + UP(1).
    std::vector<uint8_t> drain(1024 * 64u, 0);
    if (wt.wt_packets_get(hctx, 1024, drain.data()) != 4) return false;
    const auto superseded_up = decode_supported_packet(drain.data() + 64u);
    if (superseded_up.buttons != 0u || superseded_up.pressure != 0u) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: superseded pointer did not receive lift packet\n");
        return false;
    }

    // 3. Eraser detection: cursor_id == 1, TPS_INVERT set, negative altitude
    NormalizedMotionPacket er{};
    er.tool = InputToolType::Eraser;
    er.action = InputAction::Down;
    er.device_id = 7;
    er.pointer_id = 3;
    er.phys_x = 700.0f;
    er.phys_y = 500.0f;
    er.pressure = 0.75f;
    er.tilt_rad = 0.5235988f; // 30 deg -> altitude = -600
    er.orient_rad = 1.5707963f; // 90 deg -> azimuth = 900
    er.time_ms = 1400;
    router.process_packet(er);

    uint8_t epkt[64]{};
    if (wt.wt_packets_get(hctx, 1, epkt) != 1) return false;
    const auto de = decode_supported_packet(epkt);
    if (de.cursor != 1u || (de.status & kTpsInvert) == 0u || de.altitude >= 0 || de.azimuth != 900) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: eraser packet invalid (csr=%u status=0x%x alt=%d az=%d)\n",
                     de.cursor, de.status, de.altitude, de.azimuth);
        return false;
    }

    // 4. Ring saturation edge-packet preservation: push 1100 MOVE + 1 UP into 1024-slot ring
    for (int i = 0; i < 1100; ++i) {
        NormalizedMotionPacket m = er;
        m.action = InputAction::Move;
        m.phys_x = 700.0f + static_cast<float>(i % 500);
        m.pressure = 0.8f;
        m.time_ms = 1401u + static_cast<uint64_t>(i);
        router.process_packet(m);
    }
    NormalizedMotionPacket up = er;
    up.action = InputAction::Up;
    up.phys_x = 999.0f;
    up.pressure = 0.0f;
    up.time_ms = 3000;
    router.process_packet(up);

    const int32_t popped = wt.wt_packets_get(hctx, 1024, drain.data());
    if (popped != 1023) {
        // 1022 moves (leaving 2 reserved slots) + 1 UP edge = 1023 total!
        std::fprintf(stderr, "[WP2.6-D] FAIL: expected 1023 ring packets (1022 moves + 1 UP), got %d\n", popped);
        return false;
    }
    const auto last = decode_supported_packet(drain.data() + static_cast<size_t>(popped - 1) * 64u);
    if (last.time_ms != 3000u || last.pressure != 0u || (last.buttons & 0x01u) != 0u) {
        std::fprintf(stderr, "[WP2.6-D] FAIL: UP edge packet dropped under 1024-slot saturation (t=%u p=%u btn=%u)\n",
                     last.time_ms, last.pressure, last.buttons);
        return false;
    }
    return true;
}

bool test_stylus_cancel_recovery_and_ring_priority() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    auto& dispatcher = recomp::input::GuestPointerDispatcher::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiCanvasRecovery", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"SaiCanvasRecovery", u"Canvas", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 tmp{};
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoSystem | kCxoMessages;
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    NormalizedMotionPacket pen{};
    pen.tool = InputToolType::Stylus;
    pen.action = InputAction::Down;
    pen.device_id = 7;
    pen.pointer_id = 11;
    pen.phys_x = 300.0f;
    pen.phys_y = 300.0f;
    pen.pressure = 0.6f;
    pen.time_ms = 100;
    if (!router.process_packet(pen)) return false;
    if (dispatcher.dispatch(pen).posted != true) return false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    // Android may label the cancel with a finger/palm index. The active pen
    // transaction must still receive a pressure=0/buttons=0 UP packet.
    NormalizedMotionPacket cancel{};
    cancel.tool = InputToolType::Finger;
    cancel.action = InputAction::Cancel;
    cancel.device_id = 1;
    cancel.pointer_id = 2;
    cancel.phys_x = 100.0f;
    cancel.phys_y = 100.0f;
    cancel.time_ms = 120;
    if (!router.process_packet(cancel) || router.has_active_stylus()) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: global cancel left stylus state active\n");
        return false;
    }
    std::array<uint8_t, 4 * 64> raw{};
    const int32_t canceled = wt.wt_packets_get(hctx, 4, raw.data());
    const auto cancel_up = canceled >= 2 ? decode_supported_packet(raw.data() + 64) : DecodedPacket{};
    if (canceled != 2 || cancel_up.buttons != 0u || cancel_up.pressure != 0u ||
        cancel_up.time_ms != 120u) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: cancel UP missing (packets=%d buttons=%u pressure=%u)\n",
                     canceled, cancel_up.buttons, cancel_up.pressure);
        return false;
    }
    // The dispatcher cancel path must also release an outstanding Guest
    // capture, and its queued button-up must precede CAPTURECHANGED.
    wm.set_capture(hwnd);
    dispatcher.cancel_active_pointer();
    bool saw_up = false, saw_capture_changed = false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmLButtonUp) saw_up = true;
        if (tmp.message == kWmCaptureChanged && !saw_capture_changed) saw_capture_changed = saw_up;
    }
    if (!saw_up || !saw_capture_changed || wm.get_capture() != 0 || dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: cancel did not release capture/pressed pointer\n");
        return false;
    }

    // HoverExit while the tip is down is the final possible notification on
    // devices that withdraw the pen without sending ACTION_UP.
    pen.pointer_id = 12;
    pen.time_ms = 200;
    if (!router.process_packet(pen) || !router.has_active_stylus()) return false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    dispatcher.dispatch(pen);
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    NormalizedMotionPacket exit = pen;
    exit.action = InputAction::HoverExit;
    exit.pressure = 0.0f;
    exit.time_ms = 240;
    if (!router.process_packet(exit) || router.has_active_stylus()) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: HoverExit left tip down\n");
        return false;
    }
    const int32_t exited = wt.wt_packets_get(hctx, 4, raw.data());
    const auto exit_up = exited >= 2 ? decode_supported_packet(raw.data() + 64) : DecodedPacket{};
    if (exited != 2 || exit_up.buttons != 0u || exit_up.pressure != 0u) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: HoverExit lift packet missing\n");
        return false;
    }

    // Direct ring test: after a saturated stroke, the next stroke can fill the
    // final reserved slot. A third edge packet must evict an oldest sample
    // rather than dropping the newest UP.
    LockFreeStylusRing<4> ring;
    RawStylusSample sample{};
    sample.pressure = 0.5f;
    for (uint32_t serial = 1; serial <= 6; ++serial) {
        sample.serial = serial;
        sample.is_state_edge = serial != 2 && serial != 3;
        const bool pushed = ring.try_push(sample);
        if ((serial == 3 && pushed) || (serial != 3 && !pushed)) {
            std::fprintf(stderr, "[WP2.6-E] FAIL: ring priority changed at serial %u\n", serial);
            return false;
        }
    }
    RawStylusSample popped{};
    uint32_t last_serial = 0;
    int count = 0;
    while (ring.try_pop(popped)) {
        ++count;
        last_serial = popped.serial;
    }
    if (count != 4 || last_serial != 6u) {
        std::fprintf(stderr, "[WP2.6-E] FAIL: saturated ring dropped newest UP (count=%d last=%u)\n",
                     count, last_serial);
        return false;
    }
    return true;
}

bool test_menu_capture_not_preempted_by_fresh_down() {
    auto& wm = WindowManager::instance();
    auto& dispatcher = recomp::input::GuestPointerDispatcher::instance();
    wm.reset_for_tests();
    dispatcher.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    wm.register_class_w(u"SaiMenuBar", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"SaiMenuBar", u"Menu", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 tmp{};
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    NormalizedMotionPacket pkt{};
    pkt.tool = InputToolType::Finger;
    pkt.action = InputAction::Down;
    pkt.device_id = 1;
    pkt.pointer_id = 1;
    pkt.phys_x = 100.0f;
    pkt.phys_y = 100.0f;
    pkt.time_ms = 100;
    const auto first = dispatcher.dispatch(pkt);
    if (!first.posted || !dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-F] FAIL: first menu tap posted=%d hwnd=0x%x msg=0x%x capture=0x%llx hwnd=0x%llx pressed=%d\n",
                     first.posted ? 1 : 0, static_cast<unsigned>(first.hwnd),
                     static_cast<unsigned>(first.message),
                     static_cast<unsigned long long>(wm.get_capture()),
                     static_cast<unsigned long long>(hwnd),
                     dispatcher.has_pressed_pointer() ? 1 : 0);
        return false;
    }
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    // SAI sets capture on its menu helper when the first tap opens a top-bar
    // dropdown. The matching UP must leave that capture for the Guest.
    wm.set_capture(hwnd);
    pkt.action = InputAction::Up;
    pkt.time_ms = 130;
    dispatcher.dispatch(pkt);
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    if (wm.get_capture() != hwnd || dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-F] FAIL: normal UP reset an open menu's capture\n");
        return false;
    }

    // A fresh tap on a dropdown item is not a supersession of the dispatcher
    // transaction (there is none). It must remain routed through SAI's menu
    // capture instead of queuing CAPTURECHANGED and dismissing the dropdown.
    pkt.action = InputAction::Down;
    pkt.phys_x = 150.0f;
    pkt.phys_y = 80.0f;
    pkt.time_ms = 200;
    const auto fresh = dispatcher.dispatch(pkt);
    if (!fresh.posted || wm.get_capture() != hwnd || !dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-F] FAIL: fresh dropdown tap posted=%d hwnd=0x%x msg=0x%x capture=0x%llx want=0x%llx pressed=%d\n",
                     fresh.posted ? 1 : 0, static_cast<unsigned>(fresh.hwnd),
                     static_cast<unsigned>(fresh.message),
                     static_cast<unsigned long long>(wm.get_capture()),
                     static_cast<unsigned long long>(hwnd),
                     dispatcher.has_pressed_pointer() ? 1 : 0);
        return false;
    }
    bool saw_capture_changed = false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmCaptureChanged) saw_capture_changed = true;
    }
    if (saw_capture_changed) {
        std::fprintf(stderr, "[WP2.6-F] FAIL: dropdown tap queued WM_CAPTURECHANGED\n");
        return false;
    }

    // Real cancellation still has to clear the menu transaction and capture.
    dispatcher.cancel_active_pointer();
    if (wm.get_capture() != 0 || dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-F] FAIL: explicit cancellation did not release menu input\n");
        return false;
    }
    return true;
}

bool test_windows_ink_default_pointer_pen_channel() {
    auto& wm = WindowManager::instance();
    auto& dispatcher = recomp::input::GuestPointerDispatcher::instance();
    auto& pointer = recomp::input::PointerInputManager::instance();
    auto& wt = WinTabManager::instance();
    wm.reset_for_tests();
    dispatcher.reset_for_tests();
    pointer.reset_for_tests();
    wt.reset_for_tests(); // SAI's Windows API mode has no active WinTab context.
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    wm.register_class_w(u"SaiInkCanvas", kHleDefWindowProcRip);
    const uint64_t hwnd = wm.create_window_ex_w(
        0, u"SaiInkCanvas", u"Ink Canvas", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 tmp{};
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}

    NormalizedMotionPacket pen{};
    pen.tool = InputToolType::Stylus;
    pen.action = InputAction::Down;
    pen.device_id = 9;
    pen.pointer_id = 5;
    pen.phys_x = 100.0f;
    pen.phys_y = 120.0f;
    pen.pressure = 0.5f;
    pen.time_ms = 100;
    auto r = dispatcher.dispatch(pen);
    if (!r.posted ||
        !wm.fetch_message(&tmp, 0, 0, 0, false, true) || tmp.message != kWmPointerEnter ||
        !wm.fetch_message(&tmp, 0, 0, 0, false, true) || tmp.message != kWmPointerDown ||
        (tmp.wParam & 0xFFFFu) != 5u || tmp.lParam != ((120LL << 16) | 100LL)) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: Windows Ink DOWN message shape\n");
        return false;
    }
    if ((hle_GetMessageExtraInfo() & ~0xFFULL) != kMiWpSignature) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: WM_POINTER missing MI_WP_SIGNATURE extra info\n");
        return false;
    }
    uint32_t type = 0;
    recomp::input::PointerPenInfoData down{};
    if (!pointer.pointer_type(5, type) || type != kPtPen || !pointer.pen_info(5, down) ||
        (down.pointerInfo.pointerFlags & (kPointerFlagDown | kPointerFlagInContact |
                                          kPointerFlagFirstButton)) !=
            (kPointerFlagDown | kPointerFlagInContact | kPointerFlagFirstButton) ||
        down.pressure != 512u || down.penMask !=
            (kPenMaskPressure | kPenMaskRotation | kPenMaskTiltX | kPenMaskTiltY)) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: GetPointerPenInfo DOWN snapshot type=%u flags=0x%x pressure=%u\n",
                     type, down.pointerInfo.pointerFlags, down.pressure);
        return false;
    }

    // As in the verified GrazySAI Android path, a coalesced MotionEvent sends
    // one WM_POINTERUPDATE for its final sample. Hidden historical batches are
    // not replayed as independent pointer frames.
    std::array<HistoricalPoint, 2> hist{};
    hist[0] = HistoricalPoint{110.0f, 120.0f, 0.25f, 0.0f, 0.0f, 110u};
    hist[1] = HistoricalPoint{120.0f, 122.0f, 0.30f, 0.0f, 0.0f, 112u};
    NormalizedMotionPacket move = pen;
    move.action = InputAction::Move;
    move.history = hist.data();
    move.history_count = hist.size();
    move.phys_x = 130.0f;
    move.phys_y = 124.0f;
    move.pressure = 0.6f;
    move.time_ms = 114;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    if (!dispatcher.dispatch(move).posted) return false;
    recomp::input::PointerPenInfoData info{};
    if (!wm.fetch_message(&tmp, 0, 0, 0, false, true) || tmp.message != kWmPointerUpdate ||
        !pointer.pen_info(5, info) || info.pointerInfo.ptPixelLocation.x != 130 ||
        info.pressure != 614u ||
        (info.pointerInfo.pointerFlags & (kPointerFlagUpdate | kPointerFlagInContact |
                                          kPointerFlagFirstButton)) !=
            (kPointerFlagUpdate | kPointerFlagInContact | kPointerFlagFirstButton)) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: final UPDATE x=%d pressure=%u flags=0x%x\n",
                     info.pointerInfo.ptPixelLocation.x, info.pressure,
                     info.pointerInfo.pointerFlags);
        return false;
    }
    // The first DOWN was queued before SAI revealed that it consumes Windows
    // Ink. The first following event cancels that one legacy fallback press;
    // it must never continue as a second held mouse-move stream.
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message != kWmLButtonUp && tmp.message != kWmCaptureChanged) {
            std::fprintf(stderr, "[WP2.6-G] FAIL: history replay/legacy mouse duplicated pen MOVE (msg=0x%x)\n",
                         tmp.message);
            return false;
        }
    }
    {
        uint32_t count = 1;
        recomp::input::PointerPenInfoData hist_out{};
        if (!pointer.pen_info_history(5, count, &hist_out) || hist_out.pressure != 614u) {
            std::fprintf(stderr, "[WP2.6-G] FAIL: GetPointerPenInfoHistory snapshot mismatch\n");
            return false;
        }
    }
    pen.action = InputAction::Up;
    pen.phys_x = 140.0f;
    pen.phys_y = 125.0f;
    pen.pressure = 0.0f;
    pen.time_ms = 130;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    const auto up_result = dispatcher.dispatch(pen);
    if (up_result.message != kWmPointerUp ||
        !wm.fetch_message(&tmp, 0, 0, 0, false, true) || tmp.message != kWmPointerUp ||
        !pointer.pen_info(5, down) ||
        (down.pointerInfo.pointerFlags & (kPointerFlagUp | kPointerFlagInContact)) != kPointerFlagUp ||
        down.pressure != 0u || pointer.has_active_contact()) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: Windows Ink UP did not close pressure/contact\n");
        return false;
    }

    // Global Android cancel (even labelled as finger) terminates an active
    // Windows Ink contact with an UP|CANCELED packet.
    pen.action = InputAction::Down;
    pen.phys_x = 150.0f;
    pen.pressure = 0.4f;
    pen.time_ms = 200;
    dispatcher.dispatch(pen);
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {}
    NormalizedMotionPacket cancel{};
    cancel.tool = InputToolType::Finger;
    cancel.action = InputAction::Cancel;
    cancel.phys_x = 155.0f;
    cancel.phys_y = 125.0f;
    cancel.time_ms = 220;
    dispatcher.dispatch(cancel);
    bool saw_cancel_up = false;
    while (wm.fetch_message(&tmp, 0, 0, 0, false, true)) {
        if (tmp.message == kWmPointerUp) {
            saw_cancel_up = true;
            break;
        }
    }
    if (!saw_cancel_up || !pointer.pen_info(5, down) ||
        (down.pointerInfo.pointerFlags & kPointerFlagCanceled) == 0u ||
        pointer.has_active_contact()) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: Windows Ink cancel did not emit UP|CANCELED\n");
        return false;
    }

    // Finger input stays on the existing Win32 mouse path in the same mode.
    NormalizedMotionPacket finger{};
    finger.tool = InputToolType::Finger;
    finger.action = InputAction::Down;
    finger.phys_x = 100.0f;
    finger.phys_y = 120.0f;
    finger.time_ms = 500;
    auto finger_result = dispatcher.dispatch(finger);
    if (!finger_result.posted || finger_result.message != kWmLButtonDown) {
        std::fprintf(stderr, "[WP2.6-G] FAIL: finger no longer uses mouse path in Windows Ink mode\n");
        return false;
    }
    return true;
}

bool test_palm_grip_touch_rollback_before_pen() {
    auto& wm = WindowManager::instance();
    auto& dispatcher = GuestPointerDispatcher::instance();
    auto& pointer = PointerInputManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    auto reset = [&]() {
        wm.reset_for_tests();
        dispatcher.reset_for_tests();
        pointer.reset_for_tests();
        wt.reset_for_tests();
        router.reset_for_tests();
        wm.set_desktop_metrics(1920, 1080, 1.0f);
        router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
        wm.register_class_w(u"SaiPalmCanvas", kHleDefWindowProcRip);
        return wm.create_window_ex_w(
            0, u"SaiPalmCanvas", u"Palm Canvas", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    };
    auto finger_pkt = [](int32_t device, int32_t pointer_id, InputAction action,
                         float x, float y, uint64_t time_ms) {
        NormalizedMotionPacket p{};
        p.tool = InputToolType::Finger;
        p.action = action;
        p.device_id = device;
        p.pointer_id = pointer_id;
        p.phys_x = x;
        p.phys_y = y;
        p.time_ms = time_ms;
        return p;
    };
    WinMsg64 msg{};
    auto next_nonpointer = [&]() -> bool {
        while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
            if (msg.message < kWmPointerUpdate || msg.message > kWmPointerHWheel) return true;
        }
        return false;
    };

    // A cold-start single palm contact starts a finger stroke. The first pen
    // proximity report (including an OEM plain MOVE hover) must release its
    // held mouse button before publishing the pen position, not extend it.
    uint64_t hwnd = reset();
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    auto palm = finger_pkt(4, 1, InputAction::Down, 100.0f, 100.0f, 1000);
    if (!dispatcher.dispatch(palm).posted || !dispatcher.has_pressed_pointer() ||
        !next_nonpointer() || msg.message != kWmMouseMove || !next_nonpointer() ||
        msg.message != kWmLButtonDown || msg.wParam != 1ULL) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: cold palm did not start normal emulated touch\n");
        return false;
    }
    wm.set_capture(hwnd); // Guest handling the touch DOWN claimed capture.
    palm.action = InputAction::Move;
    palm.phys_x = 120.0f;
    palm.phys_y = 110.0f;
    palm.time_ms = 1010;
    dispatcher.dispatch(palm);
    if (!next_nonpointer() || msg.message != kWmMouseMove || msg.wParam != 1ULL) return false;

    NormalizedMotionPacket pen_hover{};
    pen_hover.tool = InputToolType::Stylus;
    pen_hover.action = InputAction::HoverEnter;
    pen_hover.device_id = 9;
    pen_hover.pointer_id = 1;
    pen_hover.phys_x = 300.0f;
    pen_hover.phys_y = 300.0f;
    pen_hover.time_ms = 1020;
    if (!router.process_packet(pen_hover)) return false;
    dispatcher.dispatch(pen_hover);
    bool got_palm_up = false;
    bool got_capture_changed = false;
    while (next_nonpointer()) {
        if (msg.message == kWmLButtonUp && msg.wParam == 0ULL &&
            msg.lParam == ((110LL << 16) | 120LL)) got_palm_up = true;
        if (msg.message == kWmCaptureChanged) got_capture_changed = true;
        if (msg.message == kWmLButtonDown) {
            std::fprintf(stderr, "[WP2.6-H] FAIL: pen hover emitted a held mouse DOWN over palm\n");
            return false;
        }
    }
    if (!got_palm_up || !got_capture_changed || wm.get_capture() != 0 ||
        dispatcher.has_pressed_pointer() || !dispatcher.finger_gesture_active()) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: pen proximity did not cancel held palm stroke\n");
        return false;
    }
    palm.time_ms = 1030;
    if (router.process_packet(palm)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: palm MOVE accepted while pen is in proximity\n");
        return false;
    }
    palm.action = InputAction::Up;
    palm.time_ms = 1040;
    if (!router.process_packet(palm)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: palm UP swallowed during pen proximity\n");
        return false;
    }
    dispatcher.dispatch(palm);
    if (dispatcher.has_pressed_pointer() || dispatcher.finger_gesture_active() ||
        next_nonpointer()) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: palm UP left gesture or duplicate mouse release\n");
        return false;
    }

    // OEM firmware may send proximity as a plain stylus MOVE with no HOVER_*.
    hwnd = reset();
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    palm = finger_pkt(4, 1, InputAction::Down, 140.0f, 140.0f, 2000);
    dispatcher.dispatch(palm);
    if (!dispatcher.has_pressed_pointer()) return false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    NormalizedMotionPacket plain_hover{};
    plain_hover.tool = InputToolType::Stylus;
    plain_hover.action = InputAction::Move;
    plain_hover.device_id = 9;
    plain_hover.pointer_id = 1;
    plain_hover.phys_x = 310.0f;
    plain_hover.phys_y = 310.0f;
    plain_hover.time_ms = 2010;
    if (!router.process_packet(plain_hover)) return false;
    dispatcher.dispatch(plain_hover);
    if (dispatcher.has_pressed_pointer() || !dispatcher.finger_gesture_active() ||
        !next_nonpointer() || msg.message != kWmLButtonUp) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: OEM plain-MOVE hover did not roll back palm stroke\n");
        return false;
    }
    auto new_palm_down = finger_pkt(4, 2, InputAction::Down, 180.0f, 160.0f, 2015);
    if (router.process_packet(new_palm_down)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: new palm DOWN accepted after plain-MOVE proximity\n");
        return false;
    }

    // Two gripping fingers can land before the pen approaches. The second
    // DOWN starts a gesture, rolls back the first finger's held stroke once,
    // and blocks all its moves instead of chaining a straight stroke.
    hwnd = reset();
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    auto f1 = finger_pkt(4, 1, InputAction::Down, 100.0f, 100.0f, 3000);
    if (!dispatcher.dispatch(f1).posted) return false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    f1.action = InputAction::Move;
    f1.phys_x = 120.0f;
    f1.phys_y = 110.0f;
    f1.time_ms = 3010;
    dispatcher.dispatch(f1);
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    auto f2 = finger_pkt(5, 1, InputAction::Down, 180.0f, 160.0f, 3020); // same ptrId, other device
    dispatcher.dispatch(f2);
    if (dispatcher.has_pressed_pointer() || !dispatcher.finger_gesture_active() ||
        !next_nonpointer() || msg.message != kWmLButtonUp || msg.wParam != 0ULL ||
        msg.lParam != ((110LL << 16) | 120LL)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: second gripping finger did not roll back first stroke\n");
        return false;
    }
    if (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: second finger DOWN started another stroke\n");
        return false;
    }
    f2.action = InputAction::Move;
    f2.phys_x = 190.0f;
    f2.phys_y = 170.0f;
    f2.time_ms = 3030;
    dispatcher.dispatch(f2);
    f1.action = InputAction::Up;
    f1.time_ms = 3040;
    dispatcher.dispatch(f1);
    if (!dispatcher.finger_gesture_active() || dispatcher.has_pressed_pointer() ||
        wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: gesture emitted moves/release before all fingers lifted\n");
        return false;
    }
    f2.action = InputAction::Up;
    f2.time_ms = 3050;
    dispatcher.dispatch(f2);
    if (dispatcher.finger_gesture_active()) return false;
    auto fresh = finger_pkt(4, 7, InputAction::Down, 300.0f, 300.0f, 4000);
    if (!dispatcher.dispatch(fresh).posted || !dispatcher.has_pressed_pointer()) {
        std::fprintf(stderr, "[WP2.6-H] FAIL: fresh single finger cannot draw after gesture ends\n");
        return false;
    }
    return true;
}

bool test_windows_ink_pointer_snapshot_generations() {
    auto& wm = WindowManager::instance();
    auto& pointer = PointerInputManager::instance();
    wm.reset_for_tests();
    pointer.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    wm.register_class_w(u"SaiInkRing", kHleDefWindowProcRip);
    wm.create_window_ex_w(0, u"SaiInkRing", u"Ink Ring", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    NormalizedMotionPacket pkt{};
    pkt.tool = InputToolType::Stylus;
    pkt.device_id = 3;
    pkt.pointer_id = 7;
    pkt.action = InputAction::Down;
    pkt.phys_x = 100.0f;
    pkt.phys_y = 100.0f;
    pkt.pressure = 0.25f;
    pkt.time_ms = 10;
    if (!pointer.dispatch(pkt, 100, 100, 1).posted) return false;
    pkt.action = InputAction::Move;
    pkt.pressure = 0.5f;
    pkt.phys_y = 200.0f;
    for (int i = 0; i < 300; ++i) {
        pkt.phys_x = 101.0f + static_cast<float>(i);
        pkt.time_ms = 20u + static_cast<uint64_t>(i);
        if (!pointer.dispatch(pkt, 101 + i, 200, 1).posted) return false;
    }

    // Drain the proximity ENTER, then resolve the oldest queued DOWN after
    // more than the old 256-slot ring has wrapped. It must still report the
    // DOWN sample (100,100/256), never a newer cycled slot or latest state.
    recomp::input::PointerPenInfoData info{};
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerEnter ||
        !wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerDown ||
        !pointer.pen_info(7, info) || info.pointerInfo.ptPixelLocation.x != 100 ||
        info.pressure != 256u || info.pointerInfo.dwTime != 10u ||
        (info.pointerInfo.pointerFlags & kPointerFlagDown) == 0u) {
        std::fprintf(stderr, "[WP2.6-I] FAIL: wrapped snapshot aliased old DOWN x=%d pressure=%u time=%u\n",
                     info.pointerInfo.ptPixelLocation.x, info.pressure, info.pointerInfo.dwTime);
        return false;
    }
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerUpdate ||
        !pointer.pen_info(7, info) || info.pointerInfo.ptPixelLocation.x != 101 ||
        info.pressure != 512u || info.pointerInfo.dwTime != 20u) {
        std::fprintf(stderr, "[WP2.6-I] FAIL: oldest UPDATE generation mismatch\n");
        return false;
    }
    return true;
}

bool test_pointer_defwndproc_promotion_and_msg_time() {
    auto& wm = WindowManager::instance();
    auto& pointer = PointerInputManager::instance();
    wm.reset_for_tests();
    pointer.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);

    static std::vector<uint32_t> s_msgs;
    static std::vector<uint64_t> s_extras;
    static std::vector<uint64_t> s_wparams;
    s_msgs.clear();
    s_extras.clear();
    s_wparams.clear();
    auto wndproc = [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
        if (msg == kWmMouseMove || msg == kWmLButtonDown || msg == kWmLButtonUp) {
            s_msgs.push_back(msg);
            s_extras.push_back(hle_GetMessageExtraInfo());
            s_wparams.push_back(wp);
        }
        return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
    };
    const uint64_t proc = wm.register_native_wndproc(wndproc);
    wm.register_class_w(u"SaiInkDefWnd", proc);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SaiInkDefWnd", u"Ink DefWnd", recomp::win32::kWsVisible,
                                                 10, 20, 800, 600, 0);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    NormalizedMotionPacket pkt{};
    pkt.tool = InputToolType::Stylus;
    pkt.device_id = 3;
    pkt.pointer_id = 9;
    pkt.action = InputAction::Down;
    pkt.phys_x = 120.0f;
    pkt.phys_y = 220.0f;
    pkt.pressure = 0.5f;
    pkt.time_ms = 12345;
    if (!pointer.dispatch(pkt, 120, 220, 1).posted) return false;
    pkt.action = InputAction::Move;
    pkt.phys_x = 130.0f;
    pkt.phys_y = 230.0f;
    pkt.time_ms = 12355;
    if (!pointer.dispatch(pkt, 130, 230, 1).posted) return false;
    pkt.action = InputAction::Up;
    pkt.pressure = 0.0f;
    pkt.time_ms = 12365;
    if (!pointer.dispatch(pkt, 130, 230, 1).posted) return false;

    // 1) Drain ENTER + DOWN, verify real MSG.time and PM_NOREMOVE TLS isolation.
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerEnter) return false;
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerDown) return false;
    if (msg.time != 12345u) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: MSG.time=%u expected 12345\n", msg.time);
        return false;
    }
    const uint64_t saved_extra = hle_GetMessageExtraInfo();
    const uint32_t saved_gen = t_current_pointer_generation;
    WinMsg64 peeked{};
    if (!wm.fetch_message(&peeked, 0, 0, 0, false, false) || peeked.message != kWmPointerUpdate) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: PM_NOREMOVE peek did not see UPDATE\n");
        return false;
    }
    if (hle_GetMessageExtraInfo() != saved_extra || t_current_pointer_generation != saved_gen) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: PM_NOREMOVE clobbered TLS metadata\n");
        return false;
    }

    // 2) Before GetPointerPenInfo is called, DefWindowProcW must NOT promote.
    wm.dispatch_message(msg);
    if (!s_msgs.empty()) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: promoted WM_POINTERDOWN before Ink API opt-in\n");
        return false;
    }

    // 3) Once GetPointerPenInfo is called, DefWindowProcW promotes unhandled
    // WM_POINTERDOWN/UPDATE/UP to ordinary mouse messages (extra_info = 0).
    recomp::input::PointerPenInfoData pen{};
    if (!pointer.pen_info(9, pen) || pen.pointerInfo.dwTime != 12345u) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: GetPointerPenInfo failed on DOWN\n");
        return false;
    }
    wm.dispatch_message(msg);
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerUpdate ||
        msg.time != 12355u) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: expected UPDATE with time 12355\n");
        return false;
    }
    wm.dispatch_message(msg);
    if (!wm.fetch_message(&msg, 0, 0, 0, false, true) || msg.message != kWmPointerUp ||
        msg.time != 12365u) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: expected UP with time 12365\n");
        return false;
    }
    wm.dispatch_message(msg);
    if (s_msgs.size() != 4 ||
        s_msgs[0] != kWmMouseMove || s_wparams[0] != 0ULL ||
        s_msgs[1] != kWmLButtonDown || s_wparams[1] != 1ULL ||
        s_msgs[2] != kWmMouseMove || s_wparams[2] != 1ULL ||
        s_msgs[3] != kWmLButtonUp || s_wparams[3] != 0ULL) {
        std::fprintf(stderr, "[WP2.6-J] FAIL: unexpected promoted mouse sequence (count=%zu)\n",
                     s_msgs.size());
        return false;
    }
    for (uint64_t ex : s_extras) {
        if (ex != 0ULL) {
            std::fprintf(stderr, "[WP2.6-J] FAIL: promoted mouse carried extra=0x%llx\n",
                         static_cast<unsigned long long>(ex));
            return false;
        }
    }
    return hwnd != 0;
}

bool test_canvas_touch_gesture_disambiguation_and_injection() {
    auto& wm = WindowManager::instance();
    auto& dispatcher = GuestPointerDispatcher::instance();
    auto& recognizer = CanvasGestureRecognizer::instance();
    wm.reset_for_tests();
    dispatcher.reset_for_tests();
    recognizer.reset_for_tests();
    wm.set_desktop_metrics(1696, 1087, 1.0f);
    const uint64_t proc = wm.register_native_wndproc(
        [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
            return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
        });
    const uint16_t atom = wm.register_class_w(u"SaiGestureTest", proc);
    const uint64_t main = wm.create_window_ex_w(0, u"SaiGestureTest", u"main", recomp::win32::kWsVisible,
                                                 0, 0, 1696, 1087, 0);
    const uint64_t pane = wm.create_window_ex_w(0, u"SaiGestureTest", u"pane", (recomp::win32::kWsChild | recomp::win32::kWsVisible),
                                                 273, 74, 1173, 988, main);
    const uint64_t canvas = wm.create_window_ex_w(0, u"SaiGestureTest", u"canvas", 0x56000400u,
                                                  0, 0, 1173, 988, pane);
    if (!main || !pane || !canvas) { std::fprintf(stderr, "gesture create atom=%u %llx %llx %llx\n", atom, (unsigned long long)main, (unsigned long long)pane, (unsigned long long)canvas); return false; }
    WinMsg64 m{};
    auto drain = [&]() {
        std::vector<WinMsg64> out;
        while (wm.fetch_message(&m, 0, 0, 0, false, true)) out.push_back(m);
        return out;
    };
    drain();
    auto contact = [](int id, int x, int y) {
        CanvasTouchContact c{};
        c.device_id = 7;
        c.pointer_id = id;
        c.phys_x = static_cast<float>(x);
        c.phys_y = static_cast<float>(y);
        c.guest_x = x;
        c.guest_y = y;
        return c;
    };
    auto has = [](const std::vector<WinMsg64>& v, uint32_t msg) {
        return std::any_of(v.begin(), v.end(), [msg](const WinMsg64& x) { return x.message == msg; });
    };
    // Outside the dedicated canvas child: recognizer must not intercept.
    CanvasTouchContact outside = contact(1, 500, 60);
    if (recognizer.dispatch_frame(0, 1, 10, &outside, 1)) { std::fprintf(stderr, "gesture outside intercepted canvas=0x%llx\n", (unsigned long long)recognizer.canvas_hwnd()); return false; }
    // A canvas tap is deferred, then promoted with its original down and up.
    CanvasTouchContact a = contact(1, 500, 300);
    if (!recognizer.dispatch_frame(0, 1, 20, &a, 1) || !recognizer.pending_active()) {
        WinRect mr{}, pr{}, cr{};
        wm.get_window_rect(main, &mr); wm.get_window_rect(pane, &pr); wm.get_window_rect(canvas, &cr);
        std::fprintf(stderr, "gesture pending fail canvas=0x%llx hit=0x%llx main=%d,%d,%d,%d pane=%d,%d,%d,%d canvas=%d,%d,%d,%d\n",
                     (unsigned long long)recognizer.canvas_hwnd(), (unsigned long long)wm.hit_test_window(500,300),
                     mr.left,mr.top,mr.right,mr.bottom,pr.left,pr.top,pr.right,pr.bottom,cr.left,cr.top,cr.right,cr.bottom);
        return false;
    }
    auto pending_msgs = drain();
    if (has(pending_msgs, kWmLButtonDown) || has(pending_msgs, kWmLButtonUp))
        { std::fprintf(stderr, "gesture stage: pending emitted\n"); return false; }
    if (!recognizer.dispatch_frame(1, 1, 25, &a, 1)) { std::fprintf(stderr, "gesture tap up not consumed\n"); return false; }
    auto tap = drain();
    if (recognizer.pending_active() || !has(tap, kWmLButtonDown) || !has(tap, kWmLButtonUp)) {
        std::fprintf(stderr, "gesture tap bad pending=%d count=%zu:", recognizer.pending_active(), tap.size());
        for (auto& q : tap) std::fprintf(stderr, " %x(h=%llx)", q.message, (unsigned long long)q.hwnd);
        std::fprintf(stderr, "\n"); return false;
    }
    // First-finger movement beyond slop promotes a single stroke, not a gesture.
    dispatcher.reset_for_tests();
    a = contact(1, 500, 300);
    if (!recognizer.dispatch_frame(0, 1, 30, &a, 1)) return false;
    CanvasTouchContact am = contact(1, 520, 300);
    if (!recognizer.dispatch_frame(2, 1, 35, &am, 1) || recognizer.pending_active()) return false;
    auto single = drain();
    if (!has(single, kWmLButtonDown) || has(single, kWmMButtonDown) || has(single, kWmMouseWheel)) {
        std::fprintf(stderr, "gesture single messages %zu\n", single.size());
        for (auto& q : single) std::fprintf(stderr, " %x", q.message);
        std::fprintf(stderr, "\n"); return false;
    }
    CanvasTouchContact au = contact(1, 510, 300);
    dispatcher.dispatch(NormalizedMotionPacket{InputToolType::Finger, InputAction::Up, 7, 1, 0, 510, 300,
                                                0, 0, 0, 40, nullptr, 0});
    drain();
    dispatcher.reset_for_tests();
    // Two fingers: the first finger's buffered stroke is dropped completely.
    CanvasTouchContact f1 = contact(2, 500, 300), f2 = contact(3, 700, 300);
    if (!recognizer.dispatch_frame(0, 2, 100, &f1, 1)) return false;
    std::array<CanvasTouchContact, 2> both{f1, f2};
    if (!recognizer.dispatch_frame(5, 3, 105, both.data(), 2) || !recognizer.gesture_active()) return false;
    auto gesture_msgs = drain();
    if (has(gesture_msgs, kWmLButtonDown) || has(gesture_msgs, kWmLButtonUp) ||
        has(gesture_msgs, kWmMButtonDown)) { std::fprintf(stderr, "gesture stage: gesture emitted\n"); return false; } // Crucially no LButton down/up or dot.
    both[0] = contact(2, 520, 300);
    both[1] = contact(3, 720, 300);
    if (!recognizer.dispatch_frame(2, 2, 110, both.data(), 2)) return false;
    auto pan = drain();
    if (!has(pan, kWmKeyDown) || !has(pan, kWmLButtonDown) || !has(pan, kWmMouseMove) ||
        has(pan, kWmMButtonDown)) return false;
    both[0] = contact(2, 500, 300);
    both[1] = contact(3, 780, 300); // distance 280 vs 200 => zoom in.
    if (!recognizer.dispatch_frame(2, 2, 115, both.data(), 2)) return false;
    auto zoom = drain();
    bool wheel_in = false;
    for (const auto& x : zoom) {
        if (x.message == kWmMouseWheel && static_cast<int16_t>(x.wParam >> 16) > 0) wheel_in = true;
    }
    // A pinch notch releases any active pan drag (LButton + Space) before wheel delivery.
    if (!wheel_in || !has(zoom, kWmLButtonUp) || !has(zoom, kWmKeyUp)) {
        std::fprintf(stderr, "gesture wheel missing %zu\n", zoom.size());
        for (auto& q : zoom) std::fprintf(stderr, " %x", q.message);
        std::fprintf(stderr, "\n"); return false;
    }
    // The wheel already released the pan drag. Lifting one finger must keep
    // the gesture lock for the remaining finger so it cannot start a stroke.
    if (!recognizer.dispatch_frame(6, 2, 120, both.data(), 2)) return false;
    auto up = drain();
    if (has(up, kWmLButtonDown) || has(up, kWmMouseWheel) || recognizer.gesture_active()) return false;
    CanvasTouchContact remain = contact(3, 780, 300);
    if (!recognizer.dispatch_frame(2, 3, 125, &remain, 1) || !drain().empty()) return false;
    if (!recognizer.dispatch_frame(1, 3, 130, &remain, 1) || !drain().empty()) return false;
    // Once all fingers are up a fresh canvas touch can draw again.
    CanvasTouchContact fresh = contact(4, 520, 310);
    if (!recognizer.dispatch_frame(0, 4, 140, &fresh, 1) || !recognizer.pending_active()) return false;
    recognizer.cancel_for_pen();
    return !recognizer.pending_active() && !recognizer.gesture_active();
}

bool test_nonclient_hit_cache_rebuilds_before_guest_dispatch() {
    auto& wm = WindowManager::instance();
    wm.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    static int s_hit_code = 6;
    auto proc = [](uint64_t hwnd, uint32_t msg, uint64_t wp, int64_t lp) -> int64_t {
        if (msg == kWmNcHitTest) return s_hit_code;
        if (msg == kWmNcCalcSize && lp != 0) {
            auto* r = reinterpret_cast<WinRect*>(static_cast<uintptr_t>(lp));
            r->left += 8;
            r->top += 8;
            r->right -= 8;
            r->bottom -= 8;
            return 0;
        }
        return WindowManager::instance().def_window_proc_w(hwnd, msg, wp, lp);
    };
    const uint64_t native = wm.register_native_wndproc(proc);
    wm.register_class_w(u"SaiNcCacheTest", native);
    const uint64_t hwnd = wm.create_window_ex_w(0, u"SaiNcCacheTest", u"Options view", recomp::win32::kWsVisible,
                                                100, 100, 600, 400, 0);
    if (!hwnd) return false;
    wm.rebuild_nonclient_hit_cache(hwnd);
    if (!wm.nonclient_hit_cache_ready(hwnd) || wm.nonclient_hit_test_cached(hwnd, 102, 102) != 6) {
        std::fprintf(stderr, "nc_cache initial build failed\n");
        return false;
    }
    // A page switch invalidates client content without resizing the window.
    // The old HTVSCROLL map is stale until the Guest thread dispatches again.
    s_hit_code = 1;
    wm.invalidate_rect(hwnd, nullptr);
    if (wm.nonclient_hit_cache_ready(hwnd)) {
        std::fprintf(stderr, "nc_cache dirty state was reported ready\n");
        return false;
    }
    if (wm.nonclient_hit_test_cached(hwnd, 102, 102) != 6) {
        std::fprintf(stderr, "nc_cache old map disappeared before rebuild\n");
        return false;
    }
    // Guest dispatch rebuilds first, using the current page's hit test before
    // the message reaches the window procedure.
    WinMsg64 wake{};
    wake.hwnd = hwnd;
    wake.message = kWmNull;
    wm.dispatch_message(wake);
    if (!wm.nonclient_hit_cache_ready(hwnd) || wm.nonclient_hit_test_cached(hwnd, 102, 102) != 1) {
        std::fprintf(stderr, "nc_cache was not rebuilt before Guest dispatch\n");
        return false;
    }
    // A later invalidation is likewise refreshed on dispatch and can return
    // the cache to identifying the custom scrollbar again.
    s_hit_code = 6;
    wm.invalidate_rect(hwnd, nullptr);
    wm.dispatch_message(wake);
    return wm.nonclient_hit_cache_ready(hwnd) && wm.nonclient_hit_test_cached(hwnd, 102, 102) == 6;
}

bool test_stylus_mapping_engine() {
    StylusMappingEngine engine;
    auto m = engine.map(false, 0x3u, StylusMappingPhase::Move);
    if (m.suppress_pen || m.eraser || m.pen_buttons != 0x3u || m.mouse_buttons != 0 ||
        !engine.configure(kStylusActionEraser, kStylusActionPassThrough,
                          kStylusActionPassThrough)) {
        std::fprintf(stderr, "stylus mapping default or configuration failed\n");
        return false;
    }
    // Primary side button mapped to Eraser must latch for the whole contact,
    // even if the physical button is released before the pen tip lifts.
    m = engine.map(false, 0x1u, StylusMappingPhase::Down);
    if (m.suppress_pen || !m.eraser || m.pen_buttons != 0 || m.mouse_buttons != 0) {
        std::fprintf(stderr, "stylus mapping primary-to-eraser down failed\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Move);
    if (!m.eraser) {
        std::fprintf(stderr, "stylus mapping eraser did not latch across contact\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Up);
    if (!m.eraser) {
        std::fprintf(stderr, "stylus mapping eraser missing on up\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Hover);
    if (m.eraser) {
        std::fprintf(stderr, "stylus mapping eraser leaked after contact\n");
        return false;
    }

    // Right/middle edges are represented by held-button masks. A mapping
    // change is snapshotted at Down and does not alter the active contact.
    if (!engine.configure(kStylusActionPassThrough, kStylusActionRightClick,
                          kStylusActionPassThrough)) {
        return false;
    }
    m = engine.map(false, 0x2u, StylusMappingPhase::Down);
    if (m.mouse_buttons != 0x1u || m.pen_buttons != 0) {
        std::fprintf(stderr, "stylus mapping right click down failed\n");
        return false;
    }
    if (!engine.configure(kStylusActionMiddleClick, kStylusActionPassThrough,
                          kStylusActionPassThrough)) {
        return false;
    }
    m = engine.map(false, 0x2u, StylusMappingPhase::Move);
    if (m.mouse_buttons != 0x1u || m.pen_buttons != 0) {
        std::fprintf(stderr, "stylus mapping contact snapshot failed\n");
        return false;
    }
    m = engine.map(false, 0x2u, StylusMappingPhase::Up);
    if (m.mouse_buttons != 0x1u) {
        std::fprintf(stderr, "stylus mapping right click released before physical button\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Hover);
    if (m.mouse_buttons != 0) {
        std::fprintf(stderr, "stylus mapping right click release edge failed\n");
        return false;
    }
    m = engine.map(false, 0x1u, StylusMappingPhase::Hover);
    if (m.mouse_buttons != 0x2u || m.pen_buttons != 0) {
        std::fprintf(stderr, "stylus mapping next-contact middle click failed\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Cancel);
    if (m.mouse_buttons != 0) {
        std::fprintf(stderr, "stylus mapping cancel did not release mouse mask\n");
        return false;
    }

    // Side buttons mapped to keyboard shortcuts report the source-held mask
    // and the exact VK/modifier chord selected for that contact.
    StylusMappingConfig keyboard{};
    keyboard.primary = StylusAction::KeyboardShortcut;
    keyboard.secondary = StylusAction::KeyboardShortcut;
    keyboard.eraser_tip = StylusAction::Disabled;
    keyboard.primary_chord = stylus_key_chord('Z', kStylusModifierCtrl);
    keyboard.secondary_chord = stylus_key_chord(' ', 0);
    if (!engine.configure(keyboard)) {
        std::fprintf(stderr, "stylus mapping keyboard configuration failed\n");
        return false;
    }
    m = engine.map(false, 0x1u, StylusMappingPhase::Down);
    if (m.keyboard_mask != 0x1u || m.primary_chord != keyboard.primary_chord ||
        m.secondary_chord != 0 || m.mouse_buttons != 0) {
        std::fprintf(stderr, "stylus mapping keyboard primary down failed\n");
        return false;
    }
    m = engine.map(false, 0x3u, StylusMappingPhase::Move);
    if (m.keyboard_mask != 0x3u || m.primary_chord != keyboard.primary_chord ||
        m.secondary_chord != keyboard.secondary_chord) {
        std::fprintf(stderr, "stylus mapping keyboard chord selection failed\n");
        return false;
    }
    auto& keyboard_dispatcher = GuestPointerDispatcher::instance();
    keyboard_dispatcher.reset_for_tests();
    NormalizedMotionPacket keyboard_pkt{};
    keyboard_pkt.mapped_keyboard_mask = m.keyboard_mask;
    keyboard_pkt.mapped_primary_chord = m.primary_chord;
    keyboard_pkt.mapped_secondary_chord = m.secondary_chord;
    keyboard_dispatcher.dispatch_mapped_keyboard(keyboard_pkt);
    auto key_down = [](uint32_t vk) {
        return (recomp::input::ImeBridge::instance().get_key_state(vk) & 0x8000) != 0;
    };
    if (!key_down(kVkControl) || !key_down(kVkZ) || !key_down(kVkSpace)) {
        std::fprintf(stderr, "stylus mapping keyboard chord was not injected\n");
        return false;
    }
    keyboard_pkt.mapped_keyboard_mask = 0;
    keyboard_dispatcher.dispatch_mapped_keyboard(keyboard_pkt);
    if (key_down(kVkControl) || key_down(kVkZ) || key_down(kVkSpace)) {
        std::fprintf(stderr, "stylus mapping keyboard chord stuck after release\n");
        return false;
    }
    keyboard_dispatcher.reset_for_tests();
    m = engine.map(false, 0x2u, StylusMappingPhase::Up);
    if (m.keyboard_mask != 0x2u || m.secondary_chord != keyboard.secondary_chord) {
        std::fprintf(stderr, "stylus mapping keyboard held-source mask failed\n");
        return false;
    }
    m = engine.map(false, 0u, StylusMappingPhase::Cancel);
    if (m.keyboard_mask != 0) {
        std::fprintf(stderr, "stylus mapping keyboard cancel did not release\n");
        return false;
    }
    StylusMappingConfig missing_chord{};
    missing_chord.primary = StylusAction::KeyboardShortcut;
    if (engine.configure(missing_chord)) {
        std::fprintf(stderr, "stylus mapping accepted empty keyboard chord\n");
        return false;
    }
    if (!engine.configure(kStylusActionPassThrough, kStylusActionPassThrough,
                          kStylusActionPassThrough)) {
        return false;
    }

    // Physical eraser tip stays an eraser by default, can be suppressed, and
    // can be turned into an ordinary held right-button drag.
    if (!engine.configure(kStylusActionPassThrough, kStylusActionPassThrough,
                          kStylusActionPassThrough)) {
        return false;
    }
    m = engine.map(true, 0u, StylusMappingPhase::Down);
    if (m.suppress_pen || !m.eraser || m.mouse_buttons != 0) {
        std::fprintf(stderr, "stylus mapping eraser passthrough failed\n");
        return false;
    }
    engine.map(true, 0u, StylusMappingPhase::Up);
    if (!engine.configure(kStylusActionPassThrough, kStylusActionPassThrough,
                          kStylusActionRightClick)) {
        return false;
    }
    m = engine.map(true, 0u, StylusMappingPhase::Down);
    const bool right_down = m.suppress_pen && !m.eraser && m.mouse_buttons == 0x1u;
    m = engine.map(true, 0u, StylusMappingPhase::Move);
    const bool right_held = m.suppress_pen && m.mouse_buttons == 0x1u;
    m = engine.map(true, 0u, StylusMappingPhase::Up);
    const bool right_up = m.suppress_pen && m.mouse_buttons == 0;
    if (!right_down || !right_held || !right_up) {
        std::fprintf(stderr, "stylus mapping eraser-to-right failed\n");
        return false;
    }
    if (!engine.configure(kStylusActionPassThrough, kStylusActionPassThrough,
                          kStylusActionDisabled)) {
        return false;
    }
    m = engine.map(true, 0u, StylusMappingPhase::Down);
    if (!m.suppress_pen || m.eraser) {
        std::fprintf(stderr, "stylus mapping eraser-disable failed\n");
        return false;
    }
    engine.map(true, 0u, StylusMappingPhase::Up);
    if (engine.configure(9, 0, 0)) {
        std::fprintf(stderr, "stylus mapping accepted invalid action\n");
        return false;
    }
    std::printf("[P2B-STYLUS-MAP] default=ok eraser_latch=ok right_middle=ok snapshot=ok "
                "keyboard_chords=ok eraser_tip_remap=ok disabled=ok action_validation=ok\n");
    return true;
}

bool test_wintab_eraser_skips_windows_pointer() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    auto& dispatcher = GuestPointerDispatcher::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiEraserCanvas", kHleDefWindowProcRip);
    const uint64_t hwnd =
        wm.create_window_ex_w(0, u"SaiEraserCanvas", u"EraserCanvas", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoSystem | kCxoMessages;
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    NormalizedMotionPacket eraser{};
    eraser.tool = InputToolType::Eraser;
    eraser.action = InputAction::Down;
    eraser.device_id = 7;
    eraser.pointer_id = 3;
    eraser.phys_x = 500.0f;
    eraser.phys_y = 400.0f;
    eraser.pressure = 0.5f;
    eraser.time_ms = 700;
    router.process_packet(eraser);
    dispatcher.dispatch(eraser);
    bool saw_pointer = false;
    bool saw_legacy_mouse = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message >= kWmPointerUpdate && msg.message <= kWmPointerHWheel) saw_pointer = true;
        if (msg.message == kWmMouseMove || msg.message == kWmLButtonDown ||
            msg.message == kWmLButtonUp) {
            saw_legacy_mouse = true;
        }
    }
    std::vector<uint8_t> raw(64u * 4u, 0);
    const uint32_t packets = wt.wt_packets_get(hctx, 4, raw.data());
    if (saw_pointer || saw_legacy_mouse || packets != 1u) {
        std::fprintf(stderr, "WinTab eraser wrong channel: pointer=%d mouse=%d packets=%u\n",
                     saw_pointer ? 1 : 0, saw_legacy_mouse ? 1 : 0, packets);
        return false;
    }
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();
    return true;
}

bool test_mapped_mouse_cross_window_and_cursor_pos() {
    auto& wm = WindowManager::instance();
    auto& dispatcher = GuestPointerDispatcher::instance();
    wm.reset_for_tests();
    dispatcher.reset_for_tests();
    wm.set_desktop_metrics(1920, 1080, 1.0f);
    dispatcher.set_guest_scale(1);
    wm.register_class_w(u"SaiMappedA", kHleDefWindowProcRip);
    wm.register_class_w(u"SaiMappedB", kHleDefWindowProcRip);
    const uint64_t hwnd_a =
        wm.create_window_ex_w(0, u"SaiMappedA", u"A", recomp::win32::kWsVisible, 0, 0, 800, 1080, 0);
    const uint64_t hwnd_b =
        wm.create_window_ex_w(0, u"SaiMappedB", u"B", recomp::win32::kWsVisible, 900, 0, 800, 1080, 0);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}

    NormalizedMotionPacket pkt{};
    pkt.tool = InputToolType::Eraser;
    pkt.suppress_pen = true;
    pkt.phys_x = 200.0f;
    pkt.phys_y = 300.0f;
    pkt.mapped_mouse_buttons = 0x1u; // right button down on A
    dispatcher.dispatch_mapped_mouse(pkt);
    int32_t cx = 0, cy = 0;
    wm.get_cursor_pos(&cx, &cy);
    if (cx != 200 || cy != 300) {
        std::fprintf(stderr, "mapped mouse did not update cursor pos on A: (%d,%d)\n", cx, cy);
        return false;
    }
    bool saw_a_down = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.hwnd == hwnd_a && msg.message == kWmRButtonDown) saw_a_down = true;
    }
    if (!saw_a_down) {
        std::fprintf(stderr, "mapped mouse did not post WM_RBUTTONDOWN to A\n");
        return false;
    }

    // Release on A must clear mapped_mouse_hwnd_ so B can receive the next press.
    pkt.mapped_mouse_buttons = 0u;
    dispatcher.dispatch_mapped_mouse(pkt);
    bool saw_a_up = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.hwnd == hwnd_a && msg.message == kWmRButtonUp) saw_a_up = true;
    }
    if (!saw_a_up) {
        std::fprintf(stderr, "mapped mouse did not post WM_RBUTTONUP to A\n");
        return false;
    }

    pkt.phys_x = 1100.0f;
    pkt.phys_y = 450.0f;
    pkt.mapped_mouse_buttons = 0x1u; // right button down on B
    dispatcher.dispatch_mapped_mouse(pkt);
    wm.get_cursor_pos(&cx, &cy);
    bool saw_b_down = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.hwnd == hwnd_b && msg.message == kWmRButtonDown) saw_b_down = true;
    }
    if (!saw_b_down || cx != 1100 || cy != 450) {
        std::fprintf(stderr, "mapped mouse failed on B after A release: down=%d cursor=(%d,%d)\n",
                     saw_b_down ? 1 : 0, cx, cy);
        return false;
    }

    wm.reset_for_tests();
    dispatcher.reset_for_tests();
    return true;
}

bool test_wintab_eraser_requires_applied_override() {
    auto& wm = WindowManager::instance();
    auto& wt = WinTabManager::instance();
    auto& router = StylusInputRouter::instance();
    auto& dispatcher = GuestPointerDispatcher::instance();
    auto& slot_override = StylusSlotOverride::instance();
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();
    slot_override.request(true, nullptr); // enabled=true, applied=false

    wm.set_desktop_metrics(1920, 1080, 1.0f);
    router.set_surface_metrics(1920.0f, 1080.0f, 1.0f);
    wm.register_class_w(u"SaiEraserGated", kHleDefWindowProcRip);
    const uint64_t hwnd =
        wm.create_window_ex_w(0, u"SaiEraserGated", u"EraserGated", recomp::win32::kWsVisible, 0, 0, 1920, 1080, 0);
    WinMsg64 msg{};
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {}
    LogContextW lc{};
    wt.wt_info_w(kWtiDefSysCtx, 0, &lc);
    lc.lcOptions = kCxoSystem | kCxoMessages;
    const uint64_t hctx = wt.wt_open_w(hwnd, current_guest_tid(), &lc, true);

    NormalizedMotionPacket eraser{};
    eraser.tool = InputToolType::Eraser;
    eraser.action = InputAction::Down;
    eraser.device_id = 7;
    eraser.pointer_id = 4;
    eraser.phys_x = 500.0f;
    eraser.phys_y = 400.0f;
    eraser.pressure = 0.5f;
    eraser.time_ms = 800;
    router.process_packet(eraser);
    dispatcher.dispatch(eraser);
    bool saw_pointer = false;
    while (wm.fetch_message(&msg, 0, 0, 0, false, true)) {
        if (msg.message >= kWmPointerUpdate && msg.message <= kWmPointerHWheel) saw_pointer = true;
    }
    std::vector<uint8_t> raw(64u * 4u, 0);
    const uint32_t packets = wt.wt_packets_get(hctx, 4, raw.data());
    slot_override.request(false, nullptr);
    wm.reset_for_tests();
    wt.reset_for_tests();
    router.reset_for_tests();
    dispatcher.reset_for_tests();
    if (saw_pointer || packets != 1u) {
        std::fprintf(stderr, "WinTab eraser leaked WM_POINTER before override applied: ptr=%d pkt=%u\n",
                     saw_pointer ? 1 : 0, packets);
        return false;
    }
    return true;
}

} // namespace

int main() {
    uint32_t fail_mask = 0;
    if (!test_wintab_info_alignment_and_win10()) fail_mask |= (1u << 0);
    if (!test_history_expansion_and_dual_exports()) fail_mask |= (1u << 1);
    if (!test_anti_double_fire_and_ordinary_pen_mouse_messages()) fail_mask |= (1u << 2);
    if (!test_palm_rejection_eraser_and_ring_edge_preservation()) fail_mask |= (1u << 3);
    if (!test_stylus_cancel_recovery_and_ring_priority()) fail_mask |= (1u << 4);
    if (!test_menu_capture_not_preempted_by_fresh_down()) fail_mask |= (1u << 5);
    if (!test_windows_ink_default_pointer_pen_channel()) fail_mask |= (1u << 6);
    if (!test_palm_grip_touch_rollback_before_pen()) fail_mask |= (1u << 7);
    if (!test_windows_ink_pointer_snapshot_generations()) fail_mask |= (1u << 8);
    if (!test_pointer_defwndproc_promotion_and_msg_time()) fail_mask |= (1u << 9);
    if (!test_canvas_touch_gesture_disambiguation_and_injection()) fail_mask |= (1u << 10);
    if (!test_nonclient_hit_cache_rebuilds_before_guest_dispatch()) fail_mask |= (1u << 11);
    if (!test_stylus_mapping_engine()) fail_mask |= (1u << 12);
    if (!test_wintab_eraser_skips_windows_pointer()) fail_mask |= (1u << 13);
    if (!test_mapped_mouse_cross_window_and_cursor_pos()) fail_mask |= (1u << 14);
    if (!test_wintab_eraser_requires_applied_override()) fail_mask |= (1u << 15);
    std::printf("[P2B-WINTAB] fail_mask=0x%x (info_win10=%s hist_dual=%s anti_dbl=%s palm_ring=%s cancel_recovery=%s menu_capture=%s win_ink=%s grip_palm=%s snapshot_ring=%s defwnd_promo=%s canvas_gesture=%s nc_cache=%s stylus_map=%s wt_eraser=%s map_mouse=%s wt_applied=%s)\n",
                fail_mask,
                (fail_mask & 1u) ? "FAIL" : "PASS",
                (fail_mask & 2u) ? "FAIL" : "PASS",
                (fail_mask & 4u) ? "FAIL" : "PASS",
                (fail_mask & 8u) ? "FAIL" : "PASS",
                (fail_mask & 16u) ? "FAIL" : "PASS",
                (fail_mask & 32u) ? "FAIL" : "PASS",
                (fail_mask & 64u) ? "FAIL" : "PASS",
                (fail_mask & 128u) ? "FAIL" : "PASS",
                (fail_mask & 256u) ? "FAIL" : "PASS",
                (fail_mask & 512u) ? "FAIL" : "PASS",
                (fail_mask & 1024u) ? "FAIL" : "PASS",
                (fail_mask & 2048u) ? "FAIL" : "PASS",
                (fail_mask & 4096u) ? "FAIL" : "PASS",
                (fail_mask & 8192u) ? "FAIL" : "PASS",
                (fail_mask & 16384u) ? "FAIL" : "PASS",
                (fail_mask & 32768u) ? "FAIL" : "PASS");
    return static_cast<int>(fail_mask);
}
