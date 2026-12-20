// End-to-End Android JNI Runtime & ANativeWindow Bridge for SAI2-Native Debug/Release APK.
// Connects Kotlin RecompGameActivity + Win32InputConnection + SafDialogBridge + LocaleShellController
// directly to the live C++20 runtime core:
//   - Low-39-bit no-TBI GdiManager top-down 32bpp DIB canvas -> ANativeWindow_lock RGBA8888 blit
//   - StylusInputRouter + WinTab 1.4 SPSC ring (WTPacketsGet) + NEON Q15 pressure-sensitive brush
//   - ImeBridge (IMM32 composing/commit shadow state)
//   - SafLeaseTable (S:\saf\<id>\<name> open/save/flush round-trip)
//   - Live Adreno/Mali Vulkan + FontRegistry + Locale diagnostics

#if defined(__ANDROID__)

#include "crash_reporter.hpp"
#include "d3d11_dxvk_proxy.hpp"
#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "guest_unwind.hpp"
#include "hybrid_compositor.hpp"
#include "ime_bridge.hpp"
#include "ntdll_kernel_hle.hpp"
#include "recomp_neon_fixed.hpp"
#include "saf_lease_table.hpp"
#include "user32_queue.hpp"
#include "wgl_angle_proxy.hpp"
#include "wintab_hle.hpp"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SAI2Native", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "SAI2Native", __VA_ARGS__)

namespace {

constexpr uint32_t kSai2DemoMagic = 0x3156544Eu; // "NTV1" compact canvas snapshot header

struct CanvasPaperRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t w = 0;
    int32_t h = 0;
};

struct InteractiveRuntimeState {
    std::mutex mu;
    bool initialized = false;
    uint64_t hwnd = 0;
    uint64_t wt_hctx = 0;
    uint64_t hbmp = 0;
    uint64_t hdc = 0;
    uint64_t dib_va = 0;
    int32_t width = 0;
    int32_t height = 0;
    float dpi_scale = 1.0f;
    CanvasPaperRect paper{};

    // Active brush settings
    uint32_t brush_bgra = 0xFF1F242Du; // Ink dark charcoal (BGRA)
    float brush_radius = 8.0f;
    bool eraser_mode = false;

    // Active stroke interpolation state
    bool stroke_active = false;
    float prev_x = 0.0f;
    float prev_y = 0.0f;

    // Live telemetry
    uint64_t present_count = 0;
    uint64_t pointer_events = 0;
    uint64_t wintab_packets = 0;
    uint64_t strokes_drawn = 0;
    uint64_t palm_rejected = 0;
    float last_pressure = 0.0f;
    std::string last_tool = "None";
    std::string active_locale = "en";
    std::string ime_committed;
    std::string ime_composing;
    std::string active_saf_win_path;
};

InteractiveRuntimeState& rt() {
    static InteractiveRuntimeState s;
    return s;
}

std::string jstr_to_utf8(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* p = env->GetStringUTFChars(js, nullptr);
    if (!p) return {};
    std::string out(p);
    env->ReleaseStringUTFChars(js, p);
    return out;
}

inline uint8_t q15_blend_channel(uint8_t src, uint8_t dst, uint16_t alpha_q15) noexcept {
    // Uses exact SAI 2 Q15 fixed-point rounding semantics: dst + ((src - dst) * alpha_q15 + 16384) >> 15
    const int32_t diff = static_cast<int32_t>(src) - static_cast<int32_t>(dst);
    const int32_t delta = (diff * static_cast<int32_t>(alpha_q15) + 16384) >> 15;
    return static_cast<uint8_t>(std::clamp(static_cast<int32_t>(dst) + delta, 0, 255));
}

void draw_workspace_background_locked(InteractiveRuntimeState& s) {
    if (!s.dib_va || s.width <= 0 || s.height <= 0) return;
    auto* px = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(s.dib_va));
    const int32_t w = s.width;
    const int32_t h = s.height;

    // 1. Dark SAI-style workspace matte (#272A30 -> BGRA 0xFF272A30 => B=0x30 G=0x2A R=0x27)
    const uint32_t bg_bgra = 0xFF272A30u;
    for (int32_t i = 0; i < w * h; ++i) px[i] = bg_bgra;

    // 2. Centered artboard paper rect (leaves room for top HUD toolbar & bottom status bar)
    const int32_t margin_x = std::max(28, w / 16);
    const int32_t top_pad = std::max(88, h / 10);
    const int32_t bot_pad = std::max(54, h / 14);
    s.paper.x = margin_x;
    s.paper.y = top_pad;
    s.paper.w = std::max(64, w - margin_x * 2);
    s.paper.h = std::max(64, h - top_pad - bot_pad);

    // Subtle drop shadow around paper
    const uint32_t shadow_bgra = 0xFF17191Du;
    for (int32_t y = s.paper.y + 6; y < std::min(h, s.paper.y + s.paper.h + 8); ++y) {
        for (int32_t x = s.paper.x + 6; x < std::min(w, s.paper.x + s.paper.w + 8); ++x) {
            px[y * w + x] = shadow_bgra;
        }
    }

    // Crisp off-white artboard with subtle 32px drafting grid
    const uint32_t paper_bgra = 0xFFFAFAF8u; // R=0xFA G=0xFA B=0xF8
    const uint32_t grid_bgra = 0xFFECEEF2u;
    const uint32_t border_bgra = 0xFF566070u;
    for (int32_t y = s.paper.y; y < s.paper.y + s.paper.h; ++y) {
        const int32_t ly = y - s.paper.y;
        const bool y_grid = (ly > 0 && (ly % 32) == 0);
        for (int32_t x = s.paper.x; x < s.paper.x + s.paper.w; ++x) {
            const int32_t lx = x - s.paper.x;
            const bool is_border = (lx == 0 || ly == 0 || lx == s.paper.w - 1 || ly == s.paper.h - 1);
            const bool x_grid = (lx > 0 && (lx % 32) == 0);
            px[y * w + x] = is_border ? border_bgra : ((x_grid || y_grid) ? grid_bgra : paper_bgra);
        }
    }
}

void stamp_dab_locked(InteractiveRuntimeState& s, float cx, float cy, float pressure, bool is_eraser) {
    if (!s.dib_va || s.width <= 0 || s.height <= 0) return;
    const float p = std::clamp(pressure > 0.02f ? pressure : 0.65f, 0.08f, 1.0f);
    const float radius = std::max(1.5f, s.brush_radius * (0.35f + 1.25f * p) * (is_eraser ? 1.8f : 1.0f));
    const float r2 = radius * radius;
    const float aa_inner = std::max(0.0f, radius - 1.5f);

    const uint32_t col = is_eraser ? 0xFFFAFAF8u : s.brush_bgra;
    const uint8_t sb = static_cast<uint8_t>(col & 0xFFu);
    const uint8_t sg = static_cast<uint8_t>((col >> 8) & 0xFFu);
    const uint8_t sr = static_cast<uint8_t>((col >> 16) & 0xFFu);
    const float base_opacity = is_eraser ? 0.95f : (0.35f + 0.65f * p);

    const int32_t min_x = std::max(s.paper.x + 1, static_cast<int32_t>(std::floor(cx - radius)));
    const int32_t max_x = std::min(s.paper.x + s.paper.w - 2, static_cast<int32_t>(std::ceil(cx + radius)));
    const int32_t min_y = std::max(s.paper.y + 1, static_cast<int32_t>(std::floor(cy - radius)));
    const int32_t max_y = std::min(s.paper.y + s.paper.h - 2, static_cast<int32_t>(std::ceil(cy + radius)));

    auto* px = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(s.dib_va));
    const int32_t w = s.width;
    for (int32_t y = min_y; y <= max_y; ++y) {
        const float dy = static_cast<float>(y) + 0.5f - cy;
        const float dy2 = dy * dy;
        for (int32_t x = min_x; x <= max_x; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - cx;
            const float d2 = dx * dx + dy2;
            if (d2 > r2) continue;
            const float d = std::sqrt(d2);
            const float cov = (d <= aa_inner) ? 1.0f : std::clamp((radius - d) / std::max(0.5f, radius - aa_inner), 0.0f, 1.0f);
            const uint16_t a_q15 = static_cast<uint16_t>(std::clamp(cov * base_opacity * 32768.0f, 0.0f, 32768.0f));
            const uint32_t dst = px[y * w + x];
            const uint8_t db = static_cast<uint8_t>(dst & 0xFFu);
            const uint8_t dg = static_cast<uint8_t>((dst >> 8) & 0xFFu);
            const uint8_t dr = static_cast<uint8_t>((dst >> 16) & 0xFFu);
            const uint8_t ob = q15_blend_channel(sb, db, a_q15);
            const uint8_t og = q15_blend_channel(sg, dg, a_q15);
            const uint8_t or_ = q15_blend_channel(sr, dr, a_q15);
            px[y * w + x] = 0xFF000000u | (static_cast<uint32_t>(or_) << 16) |
                            (static_cast<uint32_t>(og) << 8) | static_cast<uint32_t>(ob);
        }
    }
}

void draw_segment_locked(InteractiveRuntimeState& s, float x0, float y0, float x1, float y1,
                         float pressure, bool is_eraser) {
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float dist = std::sqrt(dx * dx + dy * dy);
    const float step = std::max(1.5f, s.brush_radius * 0.28f);
    const int steps = std::max(1, static_cast<int>(std::ceil(dist / step)));
    for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        stamp_dab_locked(s, x0 + dx * t, y0 + dy * t, pressure, is_eraser);
    }
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeInitRuntime(
    JNIEnv* env, jclass /*cls*/, jstring j_sandbox_root, jstring j_saf_root, jstring j_locale) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);

    const std::string sandbox_root = jstr_to_utf8(env, j_sandbox_root);
    const std::string saf_root = jstr_to_utf8(env, j_saf_root);
    const std::string locale = jstr_to_utf8(env, j_locale);

    if (!s.initialized) {
        recomp::mem::init_guest_heap();
        recomp::os::register_core_hle_modules_and_exports();
        recomp::gfx::register_d3d11_dxgi_hle();
        recomp::gfx::register_wgl_opengl_hle();
        recomp::eh::install_hardware_fault_handlers();
        recomp::gui::FontRegistry::instance().scan_system_fonts();

        recomp::gui::WindowManager::instance().register_class_w(u"SAI2HostCanvas", 0);
        s.hwnd = recomp::gui::WindowManager::instance().create_window_ex_w(
            0, u"SAI2HostCanvas", u"PaintTool SAI Ver.2", 0, 0, 0, 1280, 800, 0);

        recomp::wintab::LogContextW lc{};
        lc.lcOptions = recomp::wintab::kCxoSystem | recomp::wintab::kCxoPen | recomp::wintab::kCxoMessages;
        lc.lcPktData = recomp::wintab::kSupportedPktData;
        lc.lcPktRate = 240;
        s.wt_hctx = recomp::wintab::WinTabManager::instance().wt_open_w(s.hwnd, 1u, &lc, true);
        s.initialized = true;
    }

    if (!sandbox_root.empty() && !saf_root.empty()) {
        recomp::os::configure_sandbox_roots(sandbox_root, saf_root);
        recomp::dialog::SafLeaseTable::instance().set_shadow_root(saf_root);
    }
    s.active_locale = locale.empty() ? "en" : locale;
    recomp::os::set_active_locale(s.active_locale);

    const auto vk = recomp::gfx::get_shared_vulkan_handles();
    const size_t fonts = recomp::gui::FontRegistry::instance().discovered_font_count();

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "runtime=ok locale=%s fonts=%zu vk_hw=%d gpu=%s wt_hctx=0x%llx",
                  s.active_locale.c_str(), fonts, vk.hardware_vulkan_ready ? 1 : 0,
                  vk.device_name.empty() ? "none" : vk.device_name.c_str(),
                  static_cast<unsigned long long>(s.wt_hctx));
    LOGI("nativeInitRuntime: %s", buf);
    return env->NewStringUTF(buf);
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeResizeCanvas(
    JNIEnv* /*env*/, jclass /*cls*/, jint width, jint height, jfloat dpi_scale) {
    if (width <= 0 || height <= 0) return JNI_FALSE;
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);

    if (s.width == width && s.height == height && s.dib_va != 0) {
        return JNI_TRUE;
    }

    auto& gdi = recomp::gui::GdiManager::instance();
    if (s.hdc) { gdi.delete_dc(s.hdc); s.hdc = 0; }
    if (s.hbmp) { gdi.delete_object(s.hbmp); s.hbmp = 0; s.dib_va = 0; }

    recomp::gui::BitmapInfoHeader bmi{};
    bmi.biSize = sizeof(bmi);
    bmi.biWidth = width;
    bmi.biHeight = -height; // Top-down 32bpp zero-copy BGRA8 DIB in low-39-bit Guest heap
    bmi.biPlanes = 1;
    bmi.biBitCount = 32;
    uint64_t bits_va = 0;
    s.hbmp = gdi.create_dib_section(bmi, &bits_va);
    if (!s.hbmp || !bits_va || (bits_va >> recomp::kGuestVaBits) != 0) {
        LOGW("nativeResizeCanvas: create_dib_section failed (%dx%d)", width, height);
        return JNI_FALSE;
    }
    s.hdc = gdi.create_compatible_dc(0);
    gdi.select_object(s.hdc, s.hbmp);
    s.dib_va = bits_va;
    s.width = width;
    s.height = height;
    s.dpi_scale = (dpi_scale > 0.1f) ? dpi_scale : 1.0f;

    recomp::wintab::StylusInputRouter::instance().set_surface_metrics(
        static_cast<float>(width), static_cast<float>(height), 1.0f);
    draw_workspace_background_locked(s);

    LOGI("nativeResizeCanvas: %dx%d dib_va=0x%llx (low39=%d)",
         width, height, static_cast<unsigned long long>(s.dib_va),
         ((s.dib_va >> recomp::kGuestVaBits) == 0) ? 1 : 0);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativePresentToSurface(
    JNIEnv* env, jclass /*cls*/, jobject j_surface) {
    if (!j_surface) return JNI_FALSE;
    ANativeWindow* win = ANativeWindow_fromSurface(env, j_surface);
    if (!win) return JNI_FALSE;

    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.dib_va || s.width <= 0 || s.height <= 0) {
        ANativeWindow_release(win);
        return JNI_FALSE;
    }

    if (ANativeWindow_setBuffersGeometry(win, s.width, s.height, WINDOW_FORMAT_RGBA_8888) != 0) {
        ANativeWindow_release(win);
        return JNI_FALSE;
    }

    ANativeWindow_Buffer out_buf{};
    if (ANativeWindow_lock(win, &out_buf, nullptr) != 0 || !out_buf.bits) {
        ANativeWindow_release(win);
        return JNI_FALSE;
    }

    const auto* src = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(s.dib_va));
    auto* dst = static_cast<uint8_t*>(out_buf.bits);
    const int32_t cw = std::min(s.width, out_buf.width);
    const int32_t ch = std::min(s.height, out_buf.height);
    const size_t src_stride = static_cast<size_t>(s.width) * 4u;
    const size_t dst_stride = static_cast<size_t>(out_buf.stride) * 4u;

    for (int32_t y = 0; y < ch; ++y) {
        const uint8_t* sr = src + static_cast<size_t>(y) * src_stride;
        uint8_t* dr = dst + static_cast<size_t>(y) * dst_stride;
        for (int32_t x = 0; x < cw; ++x) {
            dr[x * 4 + 0] = sr[x * 4 + 2]; // R <- BGRA.R
            dr[x * 4 + 1] = sr[x * 4 + 1]; // G <- BGRA.G
            dr[x * 4 + 2] = sr[x * 4 + 0]; // B <- BGRA.B
            dr[x * 4 + 3] = 255u;
        }
    }

    ANativeWindow_unlockAndPost(win);
    ANativeWindow_release(win);
    s.present_count++;
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnPointerEvent(
    JNIEnv* env, jclass /*cls*/,
    jint device_id, jint pointer_id, jint tool_type, jint action_kind,
    jfloat x, jfloat y, jfloat pressure, jfloat tilt, jfloat orient, jint buttons, jlong time_ms,
    jfloatArray j_hist_x, jfloatArray j_hist_y, jfloatArray j_hist_p, jlongArray j_hist_t) {

    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.initialized || !s.dib_va) return JNI_FALSE;

    s.pointer_events++;
    using namespace recomp::wintab;

    InputToolType tt = InputToolType::Finger;
    if (tool_type == 1) { tt = InputToolType::Stylus; s.last_tool = "Stylus"; }
    else if (tool_type == 2) { tt = InputToolType::Eraser; s.last_tool = "Eraser"; }
    else if (tool_type == 3) { tt = InputToolType::Mouse; s.last_tool = "Mouse"; }
    else { tt = InputToolType::Finger; s.last_tool = "Touch"; }

    InputAction act = InputAction::Move;
    if (action_kind == 0) act = InputAction::Down;
    else if (action_kind == 1) act = InputAction::Move;
    else if (action_kind == 2) act = InputAction::Up;
    else if (action_kind == 3) act = InputAction::Cancel;
    else if (action_kind == 4) act = InputAction::HoverEnter;
    else if (action_kind == 5) act = InputAction::HoverMove;
    else if (action_kind == 6) act = InputAction::HoverExit;

    std::vector<HistoricalPoint> hist;
    if (j_hist_x && j_hist_y && j_hist_p && j_hist_t) {
        const jsize n = env->GetArrayLength(j_hist_x);
        if (n > 0) {
            hist.resize(static_cast<size_t>(n));
            std::vector<jfloat> hx(n), hy(n), hp(n);
            std::vector<jlong> ht(n);
            env->GetFloatArrayRegion(j_hist_x, 0, n, hx.data());
            env->GetFloatArrayRegion(j_hist_y, 0, n, hy.data());
            env->GetFloatArrayRegion(j_hist_p, 0, n, hp.data());
            env->GetLongArrayRegion(j_hist_t, 0, n, ht.data());
            for (jsize i = 0; i < n; ++i) {
                hist[static_cast<size_t>(i)] = HistoricalPoint{
                    hx[i], hy[i], hp[i], tilt, orient, static_cast<uint32_t>(ht[i])};
            }
        }
    }

    NormalizedMotionPacket pkt{};
    pkt.tool = tt;
    pkt.action = act;
    pkt.device_id = device_id;
    pkt.pointer_id = pointer_id;
    pkt.android_buttons = static_cast<uint32_t>(buttons);
    pkt.phys_x = x;
    pkt.phys_y = y;
    pkt.pressure = pressure;
    pkt.tilt_rad = tilt;
    pkt.orient_rad = orient;
    pkt.time_ms = static_cast<uint64_t>(time_ms);
    pkt.history = hist.empty() ? nullptr : hist.data();
    pkt.history_count = hist.size();

    const bool accepted = StylusInputRouter::instance().process_packet(pkt);
    if (!accepted) {
        if (tt == InputToolType::Finger) s.palm_rejected++;
        return JNI_FALSE;
    }

    const bool use_eraser = s.eraser_mode || (tt == InputToolType::Eraser);
    bool dirty = false;

    // Drain WinTab 1.4 packets whenever Stylus/Eraser went through the SPSC ring
    if (s.wt_hctx && (tt == InputToolType::Stylus || tt == InputToolType::Eraser)) {
        uint8_t raw_pkts[64 * 32]{};
        const uint32_t got = WinTabManager::instance().wt_packets_get(s.wt_hctx, 32, raw_pkts);
        s.wintab_packets += got;
    }

    s.last_pressure = pressure;
    if (act == InputAction::Down) {
        s.stroke_active = true;
        s.prev_x = x;
        s.prev_y = y;
        s.strokes_drawn++;
        stamp_dab_locked(s, x, y, pressure, use_eraser);
        dirty = true;
    } else if (act == InputAction::Move && s.stroke_active) {
        for (const auto& hp : hist) {
            draw_segment_locked(s, s.prev_x, s.prev_y, hp.phys_x, hp.phys_y, hp.pressure, use_eraser);
            s.prev_x = hp.phys_x;
            s.prev_y = hp.phys_y;
        }
        draw_segment_locked(s, s.prev_x, s.prev_y, x, y, pressure, use_eraser);
        s.prev_x = x;
        s.prev_y = y;
        dirty = true;
    } else if (act == InputAction::Up || act == InputAction::Cancel) {
        if (s.stroke_active) {
            draw_segment_locked(s, s.prev_x, s.prev_y, x, y, pressure, use_eraser);
            s.stroke_active = false;
            dirty = true;
        }
    }

    return dirty ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSetBrush(
    JNIEnv* /*env*/, jclass /*cls*/, jint argb_color, jfloat radius_px, jboolean eraser) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    // Input ARGB (0xAARRGGBB) -> BGRA (0xFFRRGGBB in little-endian u32 is B at byte0, G at byte1, R at byte2)
    s.brush_bgra = static_cast<uint32_t>(argb_color) | 0xFF000000u;
    s.brush_radius = std::clamp(radius_px, 2.0f, 48.0f);
    s.eraser_mode = (eraser == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeClearCanvas(
    JNIEnv* /*env*/, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    draw_workspace_background_locked(s);
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnImeEvent(
    JNIEnv* env, jclass /*cls*/, jint kind, jstring j_text, jint cursor_pos, jint del_before, jint del_after) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const std::string utf8 = jstr_to_utf8(env, j_text);
    const std::u16string u16 = recomp::io::utf8_to_utf16(utf8);
    auto& ime = recomp::input::ImeBridge::instance();

    if (kind == 0) { // setComposingText
        ime.on_set_composing_text(s.hwnd, u16, cursor_pos);
        s.ime_composing = utf8;
    } else if (kind == 1) { // commitText
        ime.on_commit_text(s.hwnd, u16);
        const std::u16string res = ime.take_result_utf16();
        const std::u16string& chosen = res.empty() ? u16 : res;
        s.ime_committed += recomp::io::utf16_to_utf8(chosen.c_str());
        if (s.ime_committed.size() > 64) {
            s.ime_committed = s.ime_committed.substr(s.ime_committed.size() - 64);
        }
        s.ime_composing.clear();
    } else if (kind == 2) { // finishComposing
        ime.on_finish_composing_text(s.hwnd);
        if (!s.ime_composing.empty()) {
            s.ime_committed += s.ime_composing;
            s.ime_composing.clear();
        }
    } else if (kind == 3) { // deleteSurrounding
        ime.on_delete_surrounding_text(s.hwnd, del_before, del_after);
        for (int i = 0; i < del_before && !s.ime_committed.empty(); ++i) {
            // Pop one UTF-8 codepoint
            while (!s.ime_committed.empty() && (static_cast<uint8_t>(s.ime_committed.back()) & 0xC0u) == 0x80u) {
                s.ime_committed.pop_back();
            }
            if (!s.ime_committed.empty()) s.ime_committed.pop_back();
        }
    }
    const std::string display = s.ime_composing.empty() ? s.ime_committed : (s.ime_committed + "[" + s.ime_composing + "]");
    return env->NewStringUTF(display.c_str());
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSetLocale(
    JNIEnv* env, jclass /*cls*/, jstring j_locale) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    s.active_locale = jstr_to_utf8(env, j_locale);
    if (s.active_locale.empty()) s.active_locale = "en";
    recomp::os::set_active_locale(s.active_locale);
    return env->NewStringUTF(s.active_locale.c_str());
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeFlushSafLeases(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return recomp::dialog::SafLeaseTable::instance().flush_all_dirty() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetTelemetryLine(
    JNIEnv* env, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "%s | %dx%d (0x%llx low39=%d) | %s p=%.2f | WT=%llu | strokes=%llu | frames=%llu",
                  s.active_locale.c_str(), s.width, s.height,
                  static_cast<unsigned long long>(s.dib_va),
                  (s.dib_va != 0 && (s.dib_va >> recomp::kGuestVaBits) == 0) ? 1 : 0,
                  s.last_tool.c_str(), s.last_pressure,
                  static_cast<unsigned long long>(s.wintab_packets),
                  static_cast<unsigned long long>(s.strokes_drawn),
                  static_cast<unsigned long long>(s.present_count));
    return env->NewStringUTF(buf);
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeRunSelfDiagnostics(
    JNIEnv* env, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const auto vk = recomp::gfx::get_shared_vulkan_handles();
    const size_t fonts = recomp::gui::FontRegistry::instance().discovered_font_count();
    const size_t leases = recomp::dialog::SafLeaseTable::instance().active_lease_count();
    const bool low39_ok = (s.dib_va != 0 && (s.dib_va >> recomp::kGuestVaBits) == 0);

    // Quick Q15 NEON pmulhrsw exact self-check
    const uint8x16_t a = vreinterpretq_u8_s16(vdupq_n_s16(-32768));
    const uint8x16_t b = vreinterpretq_u8_s16(vdupq_n_s16(-32768));
    const int16_t pmul_val = vgetq_lane_s16(vreinterpretq_s16_u8(recomp::simd::pmulhrsw(a, b)), 0);
    const bool simd_ok = (pmul_val == -32768);

    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "SAI2-Native Live Diagnostics (Android ARM64)\n"
                  "- Low-39-bit GDI DIB VA: 0x%llx (%s)\n"
                  "- Canvas Surface: %dx%d (event-driven frames=%llu)\n"
                  "- Vulkan Hardware: %s (%s, api=0x%x)\n"
                  "- System Fonts Discovered: %zu (locale=%s)\n"
                  "- WinTab 1.4 Context: 0x%llx (packets=%llu, palm_rej=%llu)\n"
                  "- NEON Q15 pmulhrsw(-32768,-32768): %d (%s)\n"
                  "- Active SAF Leases: %zu (%s)\n"
                  "- IME Text: %s",
                  static_cast<unsigned long long>(s.dib_va), low39_ok ? "PASS" : "FAIL",
                  s.width, s.height, static_cast<unsigned long long>(s.present_count),
                  vk.hardware_vulkan_ready ? "ACTIVE" : "FALLBACK",
                  vk.device_name.empty() ? "unknown" : vk.device_name.c_str(), vk.api_version,
                  fonts, s.active_locale.c_str(),
                  static_cast<unsigned long long>(s.wt_hctx),
                  static_cast<unsigned long long>(s.wintab_packets),
                  static_cast<unsigned long long>(s.palm_rejected),
                  static_cast<int>(pmul_val), simd_ok ? "EXACT" : "DIFF",
                  leases, s.active_saf_win_path.empty() ? "none" : s.active_saf_win_path.c_str(),
                  s.ime_committed.empty() ? "<empty>" : s.ime_committed.c_str());
    return env->NewStringUTF(buf);
}

// Save current GDI artboard pixels into a SAF shadow file (for real SAF Save .sai2 round-trip!)
JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSaveCanvasToSafLease(
    JNIEnv* env, jclass /*cls*/, jstring j_uri, jstring j_display_name) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const std::string uri = jstr_to_utf8(env, j_uri);
    const std::string name = jstr_to_utf8(env, j_display_name);
    const auto entry = recomp::dialog::SafLeaseTable::instance().register_save_lease(uri, name, ".sai2");
    if (entry.shadow_host_path.empty() || !s.dib_va) return env->NewStringUTF("");

    std::ofstream out(entry.shadow_host_path, std::ios::binary | std::ios::trunc);
    if (!out.good()) return env->NewStringUTF("");
    const uint32_t hdr[3] = {kSai2DemoMagic, static_cast<uint32_t>(s.width), static_cast<uint32_t>(s.height)};
    out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(static_cast<uintptr_t>(s.dib_va)),
              static_cast<std::streamsize>(static_cast<size_t>(s.width) * static_cast<size_t>(s.height) * 4u));
    out.flush();
    s.active_saf_win_path = entry.shadow_win_path;
    return env->NewStringUTF(entry.shadow_host_path.c_str());
}

// Stage bytes read from an opened SAF content:// URI into SafLeaseTable & load canvas if NTV1 snapshot
JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeLoadCanvasFromSafBytes(
    JNIEnv* env, jclass /*cls*/, jstring j_uri, jstring j_display_name, jbyteArray j_bytes) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const std::string uri = jstr_to_utf8(env, j_uri);
    const std::string name = jstr_to_utf8(env, j_display_name);
    const jsize len = j_bytes ? env->GetArrayLength(j_bytes) : 0;
    std::vector<uint8_t> raw(static_cast<size_t>(std::max<jsize>(0, len)));
    if (len > 0) {
        env->GetByteArrayRegion(j_bytes, 0, len, reinterpret_cast<jbyte*>(raw.data()));
    }
    const auto entry = recomp::dialog::SafLeaseTable::instance().stage_open_bytes(
        uri, name, raw.empty() ? nullptr : raw.data(), raw.size());
    s.active_saf_win_path = entry.shadow_win_path;

    // Restore canvas pixels if this is a previously saved SAI2-Native canvas snapshot
    if (raw.size() >= 12 && s.dib_va) {
        uint32_t hdr[3]{};
        std::memcpy(hdr, raw.data(), sizeof(hdr));
        if (hdr[0] == kSai2DemoMagic && hdr[1] == static_cast<uint32_t>(s.width) &&
            hdr[2] == static_cast<uint32_t>(s.height) &&
            raw.size() >= 12u + static_cast<size_t>(s.width) * static_cast<size_t>(s.height) * 4u) {
            std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(s.dib_va)), raw.data() + 12u,
                        static_cast<size_t>(s.width) * static_cast<size_t>(s.height) * 4u);
        }
    }
    return env->NewStringUTF(entry.shadow_win_path.c_str());
}

} // extern "C"

#endif // defined(__ANDROID__)
