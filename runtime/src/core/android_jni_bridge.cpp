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
#include "canvas_gesture.hpp"
#include "cursor_manager.hpp"
#include "d3d11_dxvk_proxy.hpp"
#include "font_registry.hpp"
#include "gdi_cpu.hpp"
#include "guest_pointer_dispatch.hpp"
#include "guest_heap.hpp"
#include "guest_path.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "host_presentation_policy.hpp"
#include "hybrid_compositor.hpp"
#include "ime_bridge.hpp"
#include "lpk_patcher.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "pe_runner.hpp"
#include "recomp_neon_fixed.hpp"
#include "saf_lease_table.hpp"
#include "application_runtime.hpp"
#include "stylus_slot_override.hpp"
#include "user32_queue.hpp"
#include "win32_window_styles.hpp"
#include "wgl_angle_proxy.hpp"
#include "wintab_hle.hpp"

#include <android/log.h>
#include <android/data_space.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SAI2Native", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "SAI2Native", __VA_ARGS__)

namespace {

constexpr uint32_t kSai2DemoMagic = 0x3156544Eu; // "NTV1" compact canvas snapshot header
std::atomic<int32_t> g_present_data_space{ADATASPACE_SRGB};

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
    int32_t guest_scale = 1;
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

    bool nc_mouse_active = false;
    bool nc_client_mode = false;
    int32_t nc_mouse_hit = 1;
    uint64_t nc_mouse_hwnd = 0;
    int32_t nc_mouse_pointer_id = -1;
    bool caption_drag = false;
    int32_t caption_start_pointer_x = 0;
    int32_t caption_start_pointer_y = 0;
    int32_t caption_start_window_x = 0;
    int32_t caption_start_window_y = 0;
    int32_t caption_pointer_id = -1;
    bool primary_chrome_suppressed = false;
    int32_t primary_chrome_pointer_id = -1;
    bool close_armed = false;
    uint64_t close_target = 0;
    int32_t close_start_x = 0;
    int32_t close_start_y = 0;
    int32_t close_pointer_id = -1;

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

    // Real static-recompiled sai2.exe state
    bool sai2_loaded = false;
    uint64_t sai2_base = 0;
    uint64_t sai2_entry_va = 0;
    uint32_t sai2_pdata_count = 0;
    uint32_t sai2_iat_resolved = 0;
    uint32_t sai2_iat_total = 0;
    bool sai2_entry_resolved = false;
    bool sai2_boot_started = false;
    std::string sai2_boot_status = "IDLE";
    std::string sai2_crash_log_path;

    // Lock-free mirror for high-frequency Android UI-thread canvas hit tests
    // (nativeIsCanvasPoint), eliminating contention with recomp-stylus-input
    // and recomp-render-present on InteractiveRuntimeState::mu.
    std::atomic<bool> canvas_hit_ready{false};
    std::atomic<int32_t> atomic_guest_scale{1};

    void sync_atomic_canvas_hit_state_locked() noexcept {
        atomic_guest_scale.store(std::max<int32_t>(1, guest_scale), std::memory_order_release);
        canvas_hit_ready.store(initialized && dib_va != 0 && sai2_boot_started,
                               std::memory_order_release);
    }
};

InteractiveRuntimeState& rt() {
    static InteractiveRuntimeState s;
    return s;
}

// One blocking comdlg32 request at a time. The Guest UI thread waits here while
// Android's document picker runs on the Activity UI thread; the JNI completion
// call publishes the staged S:\saf\... path and wakes the Guest thread.
struct HostDialogPromptGate {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t next_id = 1;
    uint64_t active_id = 0;
    bool completed = false;
    bool accepted = false;
    std::string chosen_win_path;
};

HostDialogPromptGate& host_dialog_gate() {
    static HostDialogPromptGate g;
    return g;
}

struct HostDeleteConfirmGate {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t next_id = 1;
    uint64_t active_id = 0;
    bool completed = false;
    bool confirmed = false;
};

HostDeleteConfirmGate& host_delete_confirm_gate() {
    static HostDeleteConfirmGate g;
    return g;
}

JavaVM* g_host_java_vm = nullptr;
jclass g_bridge_class_global = nullptr;
jmethodID g_host_dialog_request_mid = nullptr;
jmethodID g_host_delete_confirm_mid = nullptr;
jmethodID g_saf_flush_request_mid = nullptr;
jmethodID g_host_menu_action_mid = nullptr;
jmethodID g_host_cursor_changed_mid = nullptr;

std::string jstr_to_utf8(JNIEnv* env, jstring js) {
    if (!js) return {};
    const char* p = env->GetStringUTFChars(js, nullptr);
    if (!p) return {};
    std::string out(p);
    env->ReleaseStringUTFChars(js, p);
    return out;
}

void android_host_menu_action(uint32_t action_id) {
    if (!g_host_java_vm || !g_bridge_class_global || !g_host_menu_action_mid) {
        LOGW("Host menu action %u dropped: Kotlin callback is not registered", action_id);
        return;
    }
    JNIEnv* env = nullptr;
    bool attached_here = false;
    if (g_host_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>("SAI2-HostMenuAction");
        args.group = nullptr;
        if (g_host_java_vm->AttachCurrentThread(&env, &args) != JNI_OK || !env) {
            LOGW("Host menu action %u: AttachCurrentThread failed", action_id);
            return;
        }
        attached_here = true;
    }
    env->CallStaticVoidMethod(g_bridge_class_global, g_host_menu_action_mid,
                              static_cast<jint>(action_id));
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        LOGW("Host menu action %u: Kotlin handler threw an exception", action_id);
    }
    if (attached_here) g_host_java_vm->DetachCurrentThread();
}

// Keeps native Guest threads attached to the JVM across repeated low-latency
// callbacks (such as cursor changes) and detaches cleanly only when the thread
// exits, avoiding per-call ART AttachCurrentThread/DetachCurrentThread stalls.
class PersistentThreadJvmEnv {
public:
    JNIEnv* get(JavaVM* vm, const char* thread_name) noexcept {
        if (!vm) return nullptr;
        JNIEnv* env = nullptr;
        const jint status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
        if (status == JNI_OK && env != nullptr) {
            return env;
        }
        if (status != JNI_EDETACHED) {
            return nullptr;
        }
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>(thread_name);
        args.group = nullptr;
        if (vm->AttachCurrentThread(&env, &args) != JNI_OK || !env) {
            return nullptr;
        }
        attached_vm_ = vm;
        return env;
    }

    ~PersistentThreadJvmEnv() {
        if (attached_vm_) {
            attached_vm_->DetachCurrentThread();
            attached_vm_ = nullptr;
        }
    }

private:
    JavaVM* attached_vm_ = nullptr;
};

void android_host_cursor_changed() {
    if (!g_host_java_vm || !g_bridge_class_global || !g_host_cursor_changed_mid) {
        return;
    }
    thread_local PersistentThreadJvmEnv tls_jvm_env;
    JNIEnv* env = tls_jvm_env.get(g_host_java_vm, "Recomp-CursorNotify");
    if (!env) {
        return;
    }
    env->CallStaticVoidMethod(g_bridge_class_global, g_host_cursor_changed_mid);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

bool android_saf_flush(const recomp::dialog::SafLeaseEntry& entry, const std::vector<uint8_t>& bytes) {
    // Only writable CloseHandle / atomic MoveFileExW calls invoke flush_if_leased,
    // so both Save leases and writable Open leases can safely write back here.
    if (!g_host_java_vm || !g_bridge_class_global || !g_saf_flush_request_mid) {
        LOGW("SAF flush: Kotlin flush callback is not registered");
        return false;
    }
    JNIEnv* env = nullptr;
    bool attached_here = false;
    if (g_host_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>("SAI2-SafFlush");
        args.group = nullptr;
        if (g_host_java_vm->AttachCurrentThread(&env, &args) != JNI_OK || !env) {
            LOGW("SAF flush: AttachCurrentThread failed");
            return false;
        }
        attached_here = true;
    }
    jstring j_uri = env->NewStringUTF(entry.content_uri.c_str());
    jbyteArray j_bytes = env->NewByteArray(static_cast<jsize>(bytes.size()));
    bool ok = false;
    if (j_uri && j_bytes) {
        if (!bytes.empty()) {
            env->SetByteArrayRegion(j_bytes, 0, static_cast<jsize>(bytes.size()),
                                    reinterpret_cast<const jbyte*>(bytes.data()));
        }
        const jboolean res = env->CallStaticBooleanMethod(
            g_bridge_class_global, g_saf_flush_request_mid, j_uri, j_bytes);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            LOGW("SAF flush: Kotlin writeback threw an exception");
            ok = false;
        } else {
            ok = (res == JNI_TRUE);
        }
    }
    if (j_uri) env->DeleteLocalRef(j_uri);
    if (j_bytes) env->DeleteLocalRef(j_bytes);
    if (attached_here) g_host_java_vm->DetachCurrentThread();
    LOGI("SAF flush: lease=%llu name='%s' bytes=%zu ok=%d",
         static_cast<unsigned long long>(entry.lease_id), entry.display_name.c_str(),
         bytes.size(), ok ? 1 : 0);
    return ok;
}

bool android_dialog_prompt(bool is_save, const std::string& default_name, const std::string& default_ext,
                           std::string& out_win_path) {
    if (!g_host_java_vm || !g_bridge_class_global || !g_host_dialog_request_mid) {
        LOGW("SAI dialog prompt: Kotlin host bridge is not registered");
        return false;
    }
    auto& gate = host_dialog_gate();
    uint64_t request_id = 0;
    {
        std::lock_guard<std::mutex> lk(gate.mu);
        if (gate.active_id != 0) return false;
        request_id = gate.next_id++;
        gate.active_id = request_id;
        gate.completed = false;
        gate.accepted = false;
        gate.chosen_win_path.clear();
    }
    JNIEnv* env = nullptr;
    bool attached_here = false;
    if (g_host_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>("SAI2-DialogPrompt");
        args.group = nullptr;
        if (g_host_java_vm->AttachCurrentThread(&env, &args) != JNI_OK || !env) {
            std::lock_guard<std::mutex> lk(gate.mu);
            gate.active_id = 0;
            return false;
        }
        attached_here = true;
    }
    jstring j_default = env->NewStringUTF(default_name.c_str());
    jstring j_ext = env->NewStringUTF(default_ext.c_str());
    LOGI("SAI dialog prompt: dispatch %s request=%llu default='%s' ext='%s'",
         is_save ? "GetSaveFileNameW" : "GetOpenFileNameW",
         static_cast<unsigned long long>(request_id), default_name.c_str(), default_ext.c_str());
    env->CallStaticVoidMethod(g_bridge_class_global, g_host_dialog_request_mid,
                              static_cast<jlong>(request_id), is_save ? JNI_TRUE : JNI_FALSE, j_default, j_ext);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        LOGW("SAI dialog prompt: Kotlin dispatch threw an exception");
    }
    if (j_default) env->DeleteLocalRef(j_default);
    if (j_ext) env->DeleteLocalRef(j_ext);
    if (attached_here) g_host_java_vm->DetachCurrentThread();

    bool ok = false;
    {
        std::unique_lock<std::mutex> lk(gate.mu);
        gate.cv.wait_for(lk, std::chrono::seconds(120), [&]() {
            return gate.active_id == request_id && gate.completed;
        });
        if (gate.active_id == request_id && gate.completed) {
            ok = gate.accepted && !gate.chosen_win_path.empty();
            out_win_path = gate.chosen_win_path;
            gate.active_id = 0;
            gate.completed = false;
        } else {
            LOGW("SAI dialog prompt: timed out waiting for Android document picker");
            gate.active_id = 0;
        }
    }
    LOGI("SAI dialog prompt: request=%llu completed ok=%d path='%s'",
         static_cast<unsigned long long>(request_id), ok ? 1 : 0, out_win_path.c_str());
    return ok;
}

bool android_delete_confirm(const std::vector<std::string>& items, bool any_dir, bool permanent) {
    if (!g_host_java_vm || !g_bridge_class_global || !g_host_delete_confirm_mid) {
        LOGW("SAI delete confirm: Kotlin host bridge is not registered (fail-closed)");
        return false;
    }
    auto& gate = host_delete_confirm_gate();
    uint64_t request_id = 0;
    {
        std::lock_guard<std::mutex> lk(gate.mu);
        if (gate.active_id != 0) return false;
        request_id = gate.next_id++;
        gate.active_id = request_id;
        gate.completed = false;
        gate.confirmed = false;
    }
    JNIEnv* env = nullptr;
    bool attached_here = false;
    if (g_host_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        JavaVMAttachArgs args{};
        args.version = JNI_VERSION_1_6;
        args.name = const_cast<char*>("SAI2-DeleteConfirm");
        args.group = nullptr;
        if (g_host_java_vm->AttachCurrentThread(&env, &args) != JNI_OK || !env) {
            std::lock_guard<std::mutex> lk(gate.mu);
            gate.active_id = 0;
            return false;
        }
        attached_here = true;
    }
    jclass str_cls = env->FindClass("java/lang/String");
    jobjectArray j_items = str_cls ? env->NewObjectArray(static_cast<jsize>(items.size()), str_cls, nullptr) : nullptr;
    if (j_items) {
        for (size_t i = 0; i < items.size(); ++i) {
            const std::u16string u16 = recomp::io::utf8_to_utf16(items[i]);
            jstring js = env->NewString(reinterpret_cast<const jchar*>(u16.data()),
                                        static_cast<jsize>(u16.size()));
            if (!js) {
                const jchar empty = 0;
                js = env->NewString(&empty, 0);
            }
            if (js) {
                env->SetObjectArrayElement(j_items, static_cast<jsize>(i), js);
                env->DeleteLocalRef(js);
            }
        }
    }
    bool dispatched = false;
    if (j_items) {
        env->CallStaticVoidMethod(g_bridge_class_global, g_host_delete_confirm_mid,
                                  static_cast<jlong>(request_id), j_items,
                                  any_dir ? JNI_TRUE : JNI_FALSE,
                                  permanent ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            LOGW("SAI delete confirm: Kotlin dispatch threw an exception");
        } else {
            dispatched = true;
        }
        env->DeleteLocalRef(j_items);
    }
    if (str_cls) env->DeleteLocalRef(str_cls);
    if (attached_here) g_host_java_vm->DetachCurrentThread();

    if (!dispatched) {
        std::lock_guard<std::mutex> lk(gate.mu);
        if (gate.active_id == request_id) {
            gate.active_id = 0;
            gate.completed = false;
        }
        return false;
    }

    bool confirmed = false;
    {
        std::unique_lock<std::mutex> lk(gate.mu);
        gate.cv.wait_for(lk, std::chrono::seconds(120), [&]() {
            return gate.active_id == request_id && gate.completed;
        });
        if (gate.active_id == request_id && gate.completed) {
            confirmed = gate.confirmed;
            gate.active_id = 0;
            gate.completed = false;
        } else {
            LOGW("SAI delete confirm: timed out waiting for user confirmation");
            gate.active_id = 0;
        }
    }
    LOGI("SAI delete confirm: request=%llu items=%zu confirmed=%d",
         static_cast<unsigned long long>(request_id), items.size(), confirmed ? 1 : 0);
    return confirmed;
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

struct PresentRect {
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;
};

inline void fill_rgba32_row(uint8_t* dst, int32_t count, uint32_t rgba_le) noexcept {
    if (count <= 0) return;
    std::fill_n(reinterpret_cast<uint32_t*>(dst), static_cast<size_t>(count), rgba_le);
}

inline void fill_rgba32_rect(uint8_t* dst, size_t dst_stride, const PresentRect& r, uint32_t rgba_le) noexcept {
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
    const int32_t w = r.x1 - r.x0;
    for (int32_t y = r.y0; y < r.y1; ++y) {
        fill_rgba32_row(dst + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(r.x0) * 4u, w, rgba_le);
    }
}

inline void blit_bgra_to_rgba_opaque_row(uint8_t* dst, const uint8_t* src, int32_t count) noexcept {
    int32_t i = 0;
#if defined(__aarch64__)
    const uint8x16_t alpha255 = vdupq_n_u8(255u);
    for (; i + 16 <= count; i += 16) {
        const uint8x16x4_t bgra = vld4q_u8(src + static_cast<size_t>(i) * 4u);
        uint8x16x4_t rgba;
        rgba.val[0] = bgra.val[2]; // R <- BGRA.R
        rgba.val[1] = bgra.val[1]; // G <- BGRA.G
        rgba.val[2] = bgra.val[0]; // B <- BGRA.B
        rgba.val[3] = alpha255;    // A <- 255
        vst4q_u8(dst + static_cast<size_t>(i) * 4u, rgba);
    }
#endif
    for (; i < count; ++i) {
        const uint8_t* sp = src + static_cast<size_t>(i) * 4u;
        uint8_t* dp = dst + static_cast<size_t>(i) * 4u;
        dp[0] = sp[2];
        dp[1] = sp[1];
        dp[2] = sp[0];
        dp[3] = 255u;
    }
}

void subtract_present_rect(const std::vector<PresentRect>& rects, const PresentRect& cut,
                           std::vector<PresentRect>& out) {
    out.clear();
    for (const auto& r : rects) {
        if (r.x1 <= cut.x0 || r.x0 >= cut.x1 || r.y1 <= cut.y0 || r.y0 >= cut.y1) {
            out.push_back(r);
            continue;
        }
        const int32_t ix0 = std::max(r.x0, cut.x0);
        const int32_t iy0 = std::max(r.y0, cut.y0);
        const int32_t ix1 = std::min(r.x1, cut.x1);
        const int32_t iy1 = std::min(r.y1, cut.y1);
        if (iy0 > r.y0) out.push_back(PresentRect{r.x0, r.y0, r.x1, iy0});
        if (r.y1 > iy1) out.push_back(PresentRect{r.x0, iy1, r.x1, r.y1});
        if (ix0 > r.x0) out.push_back(PresentRect{r.x0, iy0, ix0, iy1});
        if (r.x1 > ix1) out.push_back(PresentRect{ix1, iy0, r.x1, iy1});
    }
}

struct CompositorDrawWin {
    recomp::gui::WindowManager::VisibleWindowSnap ws;
    std::shared_ptr<recomp::gui::GdiObject> surf;
    int32_t dst_x0 = 0;
    int32_t dst_y0 = 0;
    PresentRect clip{};
};

void blit_window_rect(uint8_t* dst, size_t dst_stride, const CompositorDrawWin& dw,
                      const PresentRect& r, int32_t sc) noexcept {
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
    const uint8_t* wsrc = dw.surf->topdown_pixels();
    const int32_t sw = dw.surf->width;
    const int32_t sh = dw.surf->height;
    const size_t wstride = static_cast<size_t>(sw) * 4u;
    constexpr uint32_t kFallbackGrayRgba = 0xFFF0F0F0u;

    if (sc == 1) {
        const int32_t vx0 = std::clamp(dw.dst_x0, r.x0, r.x1);
        const int32_t vx1 = std::clamp(dw.dst_x0 + sw, r.x0, r.x1);
        for (int32_t y = r.y0; y < r.y1; ++y) {
            const int32_t sy = y - dw.dst_y0;
            uint8_t* dr = dst + static_cast<size_t>(y) * dst_stride;
            if (sy < 0 || sy >= sh) {
                fill_rgba32_row(dr + static_cast<size_t>(r.x0) * 4u, r.x1 - r.x0, kFallbackGrayRgba);
                continue;
            }
            if (vx0 > r.x0) {
                fill_rgba32_row(dr + static_cast<size_t>(r.x0) * 4u, vx0 - r.x0, kFallbackGrayRgba);
            }
            if (vx1 > vx0) {
                const uint8_t* sr = wsrc + static_cast<size_t>(sy) * wstride;
                blit_bgra_to_rgba_opaque_row(dr + static_cast<size_t>(vx0) * 4u,
                                             sr + static_cast<size_t>(vx0 - dw.dst_x0) * 4u,
                                             vx1 - vx0);
            }
            if (r.x1 > vx1) {
                fill_rgba32_row(dr + static_cast<size_t>(vx1) * 4u, r.x1 - vx1, kFallbackGrayRgba);
            }
        }
        return;
    }

    for (int32_t y = r.y0; y < r.y1; ++y) {
        const int32_t sy = (y - dw.dst_y0) / sc;
        uint8_t* dr = dst + static_cast<size_t>(y) * dst_stride;
        if (sy < 0 || sy >= sh) {
            fill_rgba32_row(dr + static_cast<size_t>(r.x0) * 4u, r.x1 - r.x0, kFallbackGrayRgba);
            continue;
        }
        const uint8_t* sr = wsrc + static_cast<size_t>(sy) * wstride;
        for (int32_t x = r.x0; x < r.x1; ++x) {
            const int32_t sx = (x - dw.dst_x0) / sc;
            uint8_t* dp = dr + static_cast<size_t>(x) * 4u;
            if (sx < 0 || sx >= sw) {
                dp[0] = 0xF0u; dp[1] = 0xF0u; dp[2] = 0xF0u; dp[3] = 255u;
                continue;
            }
            const uint8_t* sp = sr + static_cast<size_t>(sx) * 4u;
            dp[0] = sp[2]; // R <- BGRA.R
            dp[1] = sp[1]; // G <- BGRA.G
            dp[2] = sp[0]; // B <- BGRA.B
            dp[3] = 255u;
        }
    }
}

inline void xor_caret_rect(uint8_t* dst, size_t dst_stride, const PresentRect& r) noexcept {
    if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
    for (int32_t y = r.y0; y < r.y1; ++y) {
        uint8_t* dr = dst + static_cast<size_t>(y) * dst_stride;
        for (int32_t x = r.x0; x < r.x1; ++x) {
            uint8_t* dp = dr + static_cast<size_t>(x) * 4u;
            dp[0] ^= 0xFFu;
            dp[1] ^= 0xFFu;
            dp[2] ^= 0xFFu;
            dp[3] = 255u;
        }
    }
}

std::mutex g_present_surface_state_mu;
ANativeWindow* g_last_dataspace_win = nullptr;
int32_t g_last_applied_dataspace = -1;
ANativeWindow* g_last_geometry_win = nullptr;
int32_t g_last_geometry_w = 0;
int32_t g_last_geometry_h = 0;

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeInitRuntime(
    JNIEnv* env, jclass bridge_cls, jstring j_sandbox_root, jstring j_saf_root, jstring j_locale,
    jstring j_android_id) {
    const std::string android_id = jstr_to_utf8(env, j_android_id);
    if (!recomp::os::hle_SetAndroidIdMachineSeed(android_id)) {
        LOGW("nativeInitRuntime: machine identity v2 unavailable (ANDROID_ID missing, invalid, or changed in-process)");
        return env->NewStringUTF("runtime=error machine_identity_v2=unavailable");
    }
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);

    const std::string sandbox_root = jstr_to_utf8(env, j_sandbox_root);
    const std::string saf_root = jstr_to_utf8(env, j_saf_root);
    const std::string locale = jstr_to_utf8(env, j_locale);

    if (!s.initialized) {
        recomp::mem::init_guest_heap();
        recomp::os::register_application_hle();
        recomp::apps::register_application_overrides();
        recomp::gfx::register_d3d11_dxgi_hle();
        recomp::gfx::register_wgl_opengl_hle();
        recomp::eh::install_hardware_fault_handlers();
        recomp::gui::FontRegistry::instance().scan_system_fonts();

        // There is no synthetic shell canvas. The Activity launches the real
        // SAI2 entry immediately; until its first frame is composited,
        // nativePresentToSurface presents only a neutral backdrop.
        s.initialized = true;
        s.sync_atomic_canvas_hit_state_locked();
    }
    if (!g_host_java_vm) {
        JavaVM* vm = nullptr;
        if (env->GetJavaVM(&vm) == JNI_OK && vm) {
            jclass global_cls = static_cast<jclass>(env->NewGlobalRef(bridge_cls));
            jmethodID mid = env->GetStaticMethodID(
                bridge_cls, "onHostDialogRequest", "(JZLjava/lang/String;Ljava/lang/String;)V");
            jmethodID delete_mid = env->GetStaticMethodID(
                bridge_cls, "onHostDeleteConfirmRequest", "(J[Ljava/lang/String;ZZ)V");
            jmethodID flush_mid = env->GetStaticMethodID(
                bridge_cls, "onSafFlushRequest", "(Ljava/lang/String;[B)Z");
            jmethodID menu_mid = env->GetStaticMethodID(
                bridge_cls, "onHostMenuAction", "(I)V");
            jmethodID cursor_mid = env->GetStaticMethodID(
                bridge_cls, "onHostCursorChanged", "()V");
            if (global_cls && mid) {
                g_host_java_vm = vm;
                g_bridge_class_global = global_cls;
                g_host_dialog_request_mid = mid;
                recomp::dialog::SafLeaseTable::instance().set_dialog_prompt_callback(&android_dialog_prompt);
                LOGI("SAI dialog prompt: registered Kotlin document-picker callback");
            } else {
                env->ExceptionClear();
                LOGW("SAI dialog prompt: Kotlin onHostDialogRequest method is missing");
            }
            if (global_cls && delete_mid) {
                g_host_delete_confirm_mid = delete_mid;
                recomp::apps::set_application_delete_confirm_callback(&android_delete_confirm);
                LOGI("SAI delete confirm: registered Kotlin onHostDeleteConfirmRequest callback");
            } else {
                env->ExceptionClear();
                LOGW("SAI delete confirm: Kotlin onHostDeleteConfirmRequest method is missing");
            }
            if (global_cls && flush_mid) {
                g_saf_flush_request_mid = flush_mid;
                recomp::dialog::SafLeaseTable::instance().set_flush_callback(&android_saf_flush);
                LOGI("SAF flush: registered Kotlin URI writeback callback");
            } else {
                env->ExceptionClear();
                LOGW("SAF flush: Kotlin onSafFlushRequest method is missing");
            }
            if (global_cls && menu_mid) {
                g_host_menu_action_mid = menu_mid;
                recomp::apps::set_application_host_menu_action_callback(&android_host_menu_action);
                LOGI("Host menu: registered Kotlin onHostMenuAction callback");
            } else {
                env->ExceptionClear();
                LOGW("Host menu: Kotlin onHostMenuAction method is missing");
            }
            if (global_cls && cursor_mid) {
                g_host_cursor_changed_mid = cursor_mid;
                recomp::gui::CursorManager::instance().set_cursor_changed_callback(&android_host_cursor_changed);
                LOGI("Host cursor: registered Kotlin onHostCursorChanged callback");
            } else {
                env->ExceptionClear();
                LOGW("Host cursor: Kotlin onHostCursorChanged method is missing");
            }
        }
    }

    if (!sandbox_root.empty() && !saf_root.empty()) {
        recomp::os::configure_sandbox_roots(sandbox_root, saf_root);
        recomp::dialog::SafLeaseTable::instance().set_shadow_root(saf_root);
    }
    s.active_locale = locale.empty() ? "en" : locale;
    recomp::os::set_active_locale(s.active_locale);
    // Kotlin extracts APK assets/sai2 recursively into this install directory
    // before nativeInitRuntime(). Point the pre-boot .rdata patcher at the
    // packaged localization dictionaries; en/ja keep using native tables.
    if (!sandbox_root.empty()) {
        recomp::apps::set_application_lpk_directory(
            sandbox_root + "/Program Files/PaintTool SAI Ver.2/i18n");
        recomp::apps::set_application_profiles_directory(
            sandbox_root + "/Program Files/PaintTool SAI Ver.2/profiles");
    }

    const auto vk = recomp::gfx::get_shared_vulkan_handles();
    const size_t fonts = recomp::gui::FontRegistry::instance().discovered_font_count();

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "runtime=ok machine_identity=v2 locale=%s fonts=%zu vk_hw=%d gpu=%s wt_hctx=0x%llx",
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
    s.caption_drag = false;
    s.caption_pointer_id = -1;
    s.primary_chrome_suppressed = false;
    s.primary_chrome_pointer_id = -1;
    s.close_armed = false;
    s.close_pointer_id = -1;
    s.nc_mouse_active = false;
    s.nc_client_mode = false;
    s.nc_mouse_hwnd = 0;
    s.nc_mouse_pointer_id = -1;

    if (s.width == width && s.height == height && s.dib_va != 0) {
        return JNI_TRUE;
    }

    auto& gdi = recomp::gui::GdiManager::instance();
    if (s.hdc) { gdi.delete_dc(s.hdc); s.hdc = 0; }
    if (s.hbmp) {
        gdi.delete_object(s.hbmp);
        s.hbmp = 0;
        s.dib_va = 0;
        s.sync_atomic_canvas_hit_state_locked();
    }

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
    // Run the guest DIB at full native SurfaceView resolution (1:1) so SAI2's
    // internal UI scaling (e.g. 200% on high-DPI tablets) rasterizes glyphs on
    // the physical pixel grid instead of 2x nearest-neighbor doubling.
    s.guest_scale = 1;
    s.dpi_scale = (dpi_scale > 0.1f) ? dpi_scale : 1.0f;
    s.sync_atomic_canvas_hit_state_locked();

    const int32_t logical_w = std::max<int32_t>(640, width / s.guest_scale);
    // Native SFL owns the full desktop; there is no host menu reservation.
    const int32_t logical_h = std::max<int32_t>(480, height / s.guest_scale);
    // One coordinate contract for the whole interactive path: SurfaceView
    // pixels -> guest logical pixels by guest_scale. The legacy density value
    // must not rescale pen/mouse coordinates a second time.
    recomp::gui::WindowManager::instance().set_desktop_metrics(
        logical_w, logical_h, static_cast<float>(s.guest_scale));
    recomp::gui::set_host_dpi(static_cast<uint32_t>(std::lround(96.0f * s.dpi_scale)));
    recomp::wintab::WinTabManager::instance().set_logical_desktop(logical_w, logical_h);
    recomp::wintab::StylusInputRouter::instance().set_surface_metrics(
        static_cast<float>(width),
        static_cast<float>(height),
        static_cast<float>(s.guest_scale));
    recomp::input::GuestPointerDispatcher::instance().set_guest_scale(s.guest_scale);
    const bool notify_resize = s.sai2_boot_started;
    LOGI("nativeResizeCanvas: %dx%d logical=%dx%d guest_scale=%d dib_va=0x%llx (low39=%d)",
         width, height, logical_w, logical_h, s.guest_scale,
         static_cast<unsigned long long>(s.dib_va),
         ((s.dib_va >> recomp::kGuestVaBits) == 0) ? 1 : 0);
    if (notify_resize) {
        recomp::apps::notify_application_desktop_metrics_changed();
    }
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativePresentToSurface(
    JNIEnv* env, jclass /*cls*/, jobject j_surface) {
    if (!j_surface) return JNI_FALSE;

    auto& s = rt();
    int32_t snapshot_width = 0;
    int32_t snapshot_height = 0;
    int32_t snapshot_guest_scale = 1;
    bool snapshot_sai2_boot_started = false;
    {
        // Do not hold the global runtime mutex across ANativeWindow buffer
        // locking or the software compositor. Input/IME/telemetry JNI calls
        // need this mutex while a frame can take tens of milliseconds.
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.dib_va || s.width <= 0 || s.height <= 0) return JNI_FALSE;
        snapshot_width = s.width;
        snapshot_height = s.height;
        snapshot_guest_scale = s.guest_scale;
        snapshot_sai2_boot_started = s.sai2_boot_started;
    }
    ANativeWindow* win = ANativeWindow_fromSurface(env, j_surface);
    if (!win) return JNI_FALSE;

    bool geometry_changed =
        (ANativeWindow_getWidth(win) != snapshot_width) ||
        (ANativeWindow_getHeight(win) != snapshot_height) ||
        (ANativeWindow_getFormat(win) != WINDOW_FORMAT_RGBA_8888);
    {
        std::lock_guard<std::mutex> lk(g_present_surface_state_mu);
        if (g_last_geometry_win != win ||
            g_last_geometry_w != snapshot_width ||
            g_last_geometry_h != snapshot_height) {
            geometry_changed = true;
        }
    }
    if (geometry_changed) {
        if (ANativeWindow_setBuffersGeometry(win, snapshot_width, snapshot_height, WINDOW_FORMAT_RGBA_8888) != 0) {
            ANativeWindow_release(win);
            return JNI_FALSE;
        }
        std::lock_guard<std::mutex> lk(g_present_surface_state_mu);
        g_last_geometry_win = win;
        g_last_geometry_w = snapshot_width;
        g_last_geometry_h = snapshot_height;
        LOGI("nativePresentToSurface: setBuffersGeometry %dx%d", snapshot_width, snapshot_height);
    }
    const int32_t requested_data_space = g_present_data_space.load(std::memory_order_relaxed);
    bool need_set_dataspace = geometry_changed;
    {
        std::lock_guard<std::mutex> lk(g_present_surface_state_mu);
        if (g_last_dataspace_win != win || g_last_applied_dataspace != requested_data_space) {
            need_set_dataspace = true;
        }
    }
    if (need_set_dataspace) {
        int32_t applied_data_space = requested_data_space;
        if (ANativeWindow_setBuffersDataSpace(win, requested_data_space) != 0) {
            LOGW("nativePresentToSurface: ANativeWindow_setBuffersDataSpace failed (dataSpace=0x%x)",
                 requested_data_space);
            if (requested_data_space == ADATASPACE_SRGB ||
                ANativeWindow_setBuffersDataSpace(win, ADATASPACE_SRGB) != 0) {
                ANativeWindow_release(win);
                return JNI_FALSE;
            }
            // Present the same sRGB pixel buffers instead of leaving the display
            // permanently black on surfaces that reject the wide data space.
            applied_data_space = ADATASPACE_SRGB;
            g_present_data_space.store(ADATASPACE_SRGB, std::memory_order_relaxed);
            LOGW("nativePresentToSurface: fell back to ADATASPACE_SRGB");
        }
        std::lock_guard<std::mutex> lk(g_present_surface_state_mu);
        g_last_dataspace_win = win;
        g_last_applied_dataspace = applied_data_space;
    }

    ANativeWindow_Buffer out_buf{};
    if (ANativeWindow_lock(win, &out_buf, nullptr) != 0 || !out_buf.bits) {
        ANativeWindow_release(win);
        return JNI_FALSE;
    }
    if (out_buf.width != snapshot_width || out_buf.height != snapshot_height) {
        std::lock_guard<std::mutex> lk(g_present_surface_state_mu);
        g_last_geometry_w = 0;
        g_last_geometry_h = 0;
    }

    auto* dst = static_cast<uint8_t*>(out_buf.bits);
    const size_t dst_stride = static_cast<size_t>(out_buf.stride) * 4u;
    constexpr uint32_t kBackdropRgba = 0xFF342E2Bu; // {0x2B, 0x2E, 0x34, 0xFF}

    bool composited_guest = false;
    if (snapshot_sai2_boot_started) {
        const int32_t sc = std::max<int32_t>(1, snapshot_guest_scale);
        // SAI now renders its own SFL title bar, menu row and non-client frame
        // at desktop origin (0,0). The old in-surface host menu reservation
        // would cover the native title bar and shift all pointer coordinates.
        const int32_t guest_top = 0;
        const auto caret = recomp::input::ImeBridge::instance().caret_render_state();
        const auto wins = recomp::gui::WindowManager::instance().get_visible_windows_in_z_order();
        std::vector<CompositorDrawWin> draw_wins;
        draw_wins.reserve(wins.size());
        for (const auto& ws : wins) {
            if (ws.clip_w <= 0 || ws.clip_h <= 0) continue;
            // Compositing is read-only: never allocate (or resurrect) a
            // surface for a HWND that has just been destroyed by the Guest.
            // Prefer the last committed surface so the compositor never reads
            // a mutable working DIB mid-WM_PAINT (e.g., right after WM_ERASEBKGND
            // or the first few layer rows). Fall back to the working surface only
            // before the window has ever committed a frame.
            auto surf = recomp::gui::GdiManager::instance().find_committed_window_surface(ws.hwnd);
            const bool committed_ready = surf && surf->topdown_pixels() &&
                surf->width > 0 && surf->height > 0 &&
                (surf->has_pixels || surf->compositor_dirty);
            if (!committed_ready) {
                surf = recomp::gui::GdiManager::instance().find_window_surface(ws.hwnd);
                if (!surf || !surf->topdown_pixels() || surf->width <= 0 || surf->height <= 0 ||
                    ws.geometry_generation == 0 ||
                    surf->width != ws.w || surf->height != ws.h ||
                    surf->geometry_generation != ws.geometry_generation ||
                    (!surf->has_pixels && !surf->compositor_dirty)) {
                    continue;
                }
            }
            const int32_t dst_x0 = ws.screen_x * sc;
            const int32_t dst_y0 = ws.screen_y * sc + guest_top;
            const int32_t dst_x1 = (ws.screen_x + ws.w) * sc;
            const int32_t dst_y1 = (ws.screen_y + ws.h) * sc + guest_top;
            const int32_t clip_x0 = ws.clip_x * sc;
            const int32_t clip_y0 = ws.clip_y * sc + guest_top;
            const int32_t clip_x1 = (ws.clip_x + ws.clip_w) * sc;
            const int32_t clip_y1 = (ws.clip_y + ws.clip_h) * sc + guest_top;
            const int32_t cx0 = std::max<int32_t>({0, dst_x0, clip_x0});
            const int32_t cy0 = std::max<int32_t>({0, dst_y0, clip_y0});
            const int32_t cx1 = std::min<int32_t>({out_buf.width, dst_x1, clip_x1});
            const int32_t cy1 = std::min<int32_t>({out_buf.height, dst_y1, clip_y1});
            if (cx1 <= cx0 || cy1 <= cy0) continue;
            draw_wins.push_back(CompositorDrawWin{ws, std::move(surf), dst_x0, dst_y0, PresentRect{cx0, cy0, cx1, cy1}});
        }

        if (!draw_wins.empty()) {
            composited_guest = true;
            std::vector<PresentRect> uncovered;
            uncovered.reserve(32);
            uncovered.push_back(PresentRect{0, 0, out_buf.width, out_buf.height});
            std::vector<PresentRect> next_uncovered;
            next_uncovered.reserve(32);
            bool culling_overflow = false;

            // Top-down opaque occlusion culling: each pixel is written at most once.
            for (auto it = draw_wins.rbegin(); it != draw_wins.rend(); ++it) {
                if (uncovered.empty()) break;
                const auto& dw = *it;
                const bool draw_caret = caret.visible && caret.has_pos && caret.hwnd == dw.ws.hwnd;
                PresentRect caret_rect{};
                if (draw_caret) {
                    const int32_t kw = std::max<int32_t>(1, caret.width) * sc;
                    const int32_t kh = std::max<int32_t>(1, caret.height) * sc;
                    caret_rect.x0 = std::max<int32_t>(dw.clip.x0, (dw.ws.screen_x + caret.logical_x) * sc);
                    caret_rect.y0 = std::max<int32_t>(dw.clip.y0, (dw.ws.screen_y + caret.logical_y) * sc + guest_top);
                    caret_rect.x1 = std::min<int32_t>(dw.clip.x1, (dw.ws.screen_x + caret.logical_x) * sc + kw);
                    caret_rect.y1 = std::min<int32_t>(dw.clip.y1, (dw.ws.screen_y + caret.logical_y) * sc + guest_top + kh);
                }

                for (const auto& u : uncovered) {
                    const PresentRect vis{
                        std::max(u.x0, dw.clip.x0),
                        std::max(u.y0, dw.clip.y0),
                        std::min(u.x1, dw.clip.x1),
                        std::min(u.y1, dw.clip.y1),
                    };
                    if (vis.x1 <= vis.x0 || vis.y1 <= vis.y0) continue;
                    blit_window_rect(dst, dst_stride, dw, vis, sc);
                    if (draw_caret && caret_rect.x1 > caret_rect.x0 && caret_rect.y1 > caret_rect.y0) {
                        const PresentRect cvis{
                            std::max(vis.x0, caret_rect.x0),
                            std::max(vis.y0, caret_rect.y0),
                            std::min(vis.x1, caret_rect.x1),
                            std::min(vis.y1, caret_rect.y1),
                        };
                        xor_caret_rect(dst, dst_stride, cvis);
                    }
                }

                subtract_present_rect(uncovered, dw.clip, next_uncovered);
                uncovered.swap(next_uncovered);
                if (uncovered.size() > 128u) {
                    culling_overflow = true;
                    break;
                }
            }

            if (!culling_overflow) {
                for (const auto& u : uncovered) {
                    fill_rgba32_rect(dst, dst_stride, u, kBackdropRgba);
                }
            } else {
                // Safe fallback if heavy window overlap fragments the uncovered region.
                fill_rgba32_rect(dst, dst_stride, PresentRect{0, 0, out_buf.width, out_buf.height}, kBackdropRgba);
                for (const auto& dw : draw_wins) {
                    blit_window_rect(dst, dst_stride, dw, dw.clip, sc);
                    if (caret.visible && caret.has_pos && caret.hwnd == dw.ws.hwnd) {
                        const int32_t kw = std::max<int32_t>(1, caret.width) * sc;
                        const int32_t kh = std::max<int32_t>(1, caret.height) * sc;
                        const PresentRect caret_rect{
                            std::max<int32_t>(dw.clip.x0, (dw.ws.screen_x + caret.logical_x) * sc),
                            std::max<int32_t>(dw.clip.y0, (dw.ws.screen_y + caret.logical_y) * sc + guest_top),
                            std::min<int32_t>(dw.clip.x1, (dw.ws.screen_x + caret.logical_x) * sc + kw),
                            std::min<int32_t>(dw.clip.y1, (dw.ws.screen_y + caret.logical_y) * sc + guest_top + kh),
                        };
                        xor_caret_rect(dst, dst_stride, caret_rect);
                    }
                }
            }
        }
    }

    if (!composited_guest) {
        // Never present the old host-drawn test canvas. Before SAI2's first
        // composited frame (and after it exits), show only a neutral backdrop.
        fill_rgba32_rect(dst, dst_stride, PresentRect{0, 0, out_buf.width, out_buf.height}, kBackdropRgba);
    }

    ANativeWindow_unlockAndPost(win);
    ANativeWindow_release(win);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.present_count++;
    }
    return JNI_TRUE;
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeConfigureDisplayColorProfile(
    JNIEnv* env, jclass /*cls*/, jboolean wide_gamut, jfloatArray j_primaries, jfloatArray j_white_point,
    jdoubleArray j_transfer) {
    if (!j_primaries || !j_white_point || !j_transfer ||
        env->GetArrayLength(j_primaries) != 6 || env->GetArrayLength(j_white_point) != 2 ||
        env->GetArrayLength(j_transfer) != 7) {
        return env->NewStringUTF("");
    }
    jfloat primaries[6]{};
    jfloat white[2]{};
    jdouble transfer[7]{};
    env->GetFloatArrayRegion(j_primaries, 0, 6, primaries);
    env->GetFloatArrayRegion(j_white_point, 0, 2, white);
    env->GetDoubleArrayRegion(j_transfer, 0, 7, transfer);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return env->NewStringUTF("");
    }
    recomp::gui::DisplayRgbProfileParams params{};
    std::memcpy(params.primaries, primaries, sizeof(primaries));
    std::memcpy(params.white_point, white, sizeof(white));
    params.gamma = transfer[0];
    params.a = transfer[1];
    params.b = transfer[2];
    params.c = transfer[3];
    params.d = transfer[4];
    params.e = transfer[5];
    params.f = transfer[6];
    params.parametric = true;

    const bool wide = wide_gamut != 0;
    if (wide) {
        // The only wide Surface transport we publish is ADATASPACE_DISPLAY_P3.
        // Reject a different wide profile so Kotlin can fall back to sRGB
        // instead of combining a mismatched ICC with the P3 data space.
        constexpr float kDisplayP3Primaries[6] = {0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f};
        constexpr float kDisplayP3White[2] = {0.3127f, 0.3290f};
        for (int i = 0; i < 6; ++i) {
            if (!(std::abs(params.primaries[i] - kDisplayP3Primaries[i]) <= 0.002f)) {
                LOGW("Display color profile: wide profile is not Display P3, requesting sRGB fallback");
                return env->NewStringUTF("");
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (!(std::abs(params.white_point[i] - kDisplayP3White[i]) <= 0.002f)) {
                LOGW("Display color profile: wide white point is not Display P3, requesting sRGB fallback");
                return env->NewStringUTF("");
            }
        }
    }
    const std::string file_name = wide ? "Android_Display_P3.icm" : "Android_Display_sRGB.icm";
    const std::string description = wide ? "Android Display P3" : "Android Display sRGB";
    const std::string color_dir =
        recomp::os::get_c_drive_root() + "/Windows/System32/spool/drivers/color";
    std::string win_path;
    const bool ok = recomp::gui::install_display_rgb_color_profile(
        params, color_dir, file_name, description, &win_path);
    if (!ok) {
        LOGW("Display color profile install failed: dir='%s' file='%s'", color_dir.c_str(), file_name.c_str());
        return env->NewStringUTF("");
    }
    g_present_data_space.store(wide ? ADATASPACE_DISPLAY_P3 : ADATASPACE_SRGB, std::memory_order_relaxed);
    LOGI("Display color profile installed: path='%s' dataSpace=0x%x param(g=%.6f a=%.6f b=%.6f c=%.6f d=%.6f e=%.6f f=%.6f)",
         win_path.c_str(), g_present_data_space.load(std::memory_order_relaxed),
         params.gamma, params.a, params.b, params.c, params.d, params.e, params.f);
    return env->NewStringUTF(win_path.c_str());
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnTouchFrame(
    JNIEnv* env, jclass /*cls*/, jint device_id, jintArray j_ids, jfloatArray j_x, jfloatArray j_y,
    jint action_masked, jint changed_pointer_id, jlong time_ms) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.initialized || !s.dib_va || !s.sai2_boot_started || !j_ids || !j_x || !j_y) {
        return JNI_FALSE;
    }
    const jsize count = env->GetArrayLength(j_ids);
    if (count <= 0 || env->GetArrayLength(j_x) < count || env->GetArrayLength(j_y) < count) {
        return JNI_FALSE;
    }
    std::vector<jint> ids(static_cast<size_t>(count));
    std::vector<jfloat> xs(static_cast<size_t>(count));
    std::vector<jfloat> ys(static_cast<size_t>(count));
    env->GetIntArrayRegion(j_ids, 0, count, ids.data());
    env->GetFloatArrayRegion(j_x, 0, count, xs.data());
    env->GetFloatArrayRegion(j_y, 0, count, ys.data());
    const int32_t sc = std::max<int32_t>(1, s.guest_scale);
    std::vector<recomp::input::CanvasTouchContact> contacts;
    contacts.reserve(static_cast<size_t>(count));
    for (jsize i = 0; i < count; ++i) {
        recomp::input::CanvasTouchContact c{};
        c.device_id = device_id;
        c.pointer_id = ids[static_cast<size_t>(i)];
        c.phys_x = xs[static_cast<size_t>(i)];
        c.phys_y = ys[static_cast<size_t>(i)];
        c.guest_x = static_cast<int32_t>(std::lround(c.phys_x / static_cast<float>(sc)));
        c.guest_y = static_cast<int32_t>(std::lround(c.phys_y / static_cast<float>(sc)));
        contacts.push_back(c);
    }
    auto& router = recomp::wintab::StylusInputRouter::instance();
    auto& recognizer = recomp::input::CanvasGestureRecognizer::instance();
    if (router.stylus_proximity_active()) {
        recognizer.cancel_for_pen();
        return JNI_FALSE;
    }
    return recognizer.dispatch_frame(action_masked, changed_pointer_id,
                                     static_cast<uint64_t>(time_ms), contacts.data(),
                                     contacts.size())
               ? JNI_TRUE
               : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsCanvasPoint(
    JNIEnv* /*env*/, jclass /*cls*/, jfloat phys_x, jfloat phys_y) {
    auto& s = rt();
    if (!s.canvas_hit_ready.load(std::memory_order_acquire)) {
        return JNI_FALSE;
    }
    const int32_t sc = std::max<int32_t>(1, s.atomic_guest_scale.load(std::memory_order_acquire));
    const int32_t gx = static_cast<int32_t>(std::lround(phys_x / static_cast<float>(sc)));
    const int32_t gy = static_cast<int32_t>(std::lround(phys_y / static_cast<float>(sc)));
    return recomp::input::CanvasGestureRecognizer::instance().is_canvas_point(
               gx, gy, /*allow_stale_nc_cache=*/true)
               ? JNI_TRUE
               : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetCanvasCursorState(
    JNIEnv* /*env*/, jclass /*cls*/) {
    // Lock-free tear-free snapshot of active Win32 cursor presentation state.
    const auto st = recomp::gui::CursorManager::instance().query_canvas_pointer_state();
    const uint64_t packed =
        static_cast<uint64_t>(st.cursor_id & 0xFFFFu) |
        (static_cast<uint64_t>(static_cast<uint32_t>(st.kind) & 0xFu) << 16) |
        (static_cast<uint64_t>(static_cast<uint32_t>(st.android_system_type) & 0xFFFu) << 20) |
        (static_cast<uint64_t>(st.generation) << 32);
    return static_cast<jlong>(packed);
}

JNIEXPORT jintArray JNICALL Java_com_recomp_host_RecompNativeBridge_nativeExportCursorBitmap(
    JNIEnv* env, jclass /*cls*/, jint cursor_id, jint target_px, jintArray j_out_meta) {
    if (!j_out_meta || env->GetArrayLength(j_out_meta) < 4) {
        return nullptr;
    }
    recomp::gui::PointerIconBitmap icon{};
    if (!recomp::gui::CursorManager::instance().export_pointer_icon_argb(
            static_cast<uint32_t>(cursor_id & 0xFFFF), static_cast<int32_t>(target_px), icon) ||
        icon.width <= 0 || icon.height <= 0 || icon.argb_pixels.empty()) {
        return nullptr;
    }
    const jint meta[4] = {icon.width, icon.height, icon.hot_x, icon.hot_y};
    env->SetIntArrayRegion(j_out_meta, 0, 4, meta);
    jintArray pixels = env->NewIntArray(static_cast<jsize>(icon.argb_pixels.size()));
    if (!pixels) return nullptr;
    env->SetIntArrayRegion(pixels, 0, static_cast<jsize>(icon.argb_pixels.size()),
                           reinterpret_cast<const jint*>(icon.argb_pixels.data()));
    return pixels;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnPointerEvent(
    JNIEnv* env, jclass /*cls*/,
    jint device_id, jint pointer_id, jint tool_type, jint action_kind,
    jfloat x, jfloat y, jfloat pressure, jfloat tilt, jfloat orient, jint buttons, jlong time_ms,
    jint history_count,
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

    if (tt == InputToolType::Stylus || tt == InputToolType::Eraser) {
        recomp::input::CanvasGestureRecognizer::instance().cancel_for_pen();
    }

    // Reuse capacity across samples instead of allocating five vectors for
    // every coalesced move. Kotlin passes its reusable arrays plus the valid
    // sample count; trailing capacity is intentionally ignored.
    thread_local std::vector<HistoricalPoint> hist;
    thread_local std::vector<jfloat> hx;
    thread_local std::vector<jfloat> hy;
    thread_local std::vector<jfloat> hp;
    thread_local std::vector<jlong> ht;
    // historyCount == 0 is a normal DOWN/UP or history-less MOVE. Clear the
    // previous packet's history even when Kotlin has no arrays to unpack,
    // otherwise the router/dispatcher replays the previous stroke's samples.
    hist.clear();
    if (j_hist_x && j_hist_y && j_hist_p && j_hist_t) {
        const jsize n = std::min(
            history_count,
            std::min({env->GetArrayLength(j_hist_x), env->GetArrayLength(j_hist_y),
                      env->GetArrayLength(j_hist_p), env->GetArrayLength(j_hist_t)}));
        if (n > 0) {
            hx.resize(static_cast<size_t>(n));
            hy.resize(static_cast<size_t>(n));
            hp.resize(static_cast<size_t>(n));
            ht.resize(static_cast<size_t>(n));
            hist.resize(static_cast<size_t>(n));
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

    const int32_t sc = std::max<int32_t>(1, s.guest_scale);
    const int32_t gx = static_cast<int32_t>(std::lround(x / static_cast<float>(sc)));
    const int32_t gy_frame = static_cast<int32_t>(std::lround(y / static_cast<float>(sc)));
    if (tt == InputToolType::Stylus || tt == InputToolType::Eraser) {
        StylusMappingPhase phase = StylusMappingPhase::Move;
        if (act == InputAction::Down) phase = StylusMappingPhase::Down;
        else if (act == InputAction::Up) phase = StylusMappingPhase::Up;
        else if (act == InputAction::Cancel || act == InputAction::HoverExit)
            phase = StylusMappingPhase::Cancel;
        else if (act == InputAction::HoverEnter || act == InputAction::HoverMove)
            phase = StylusMappingPhase::Hover;
        const StylusMappedInput mapped =
            StylusMappingEngine::instance().map(tt == InputToolType::Eraser, buttons, phase);
        pkt.mapped_mouse_buttons = mapped.mouse_buttons;
        pkt.mapped_keyboard_mask = mapped.keyboard_mask;
        pkt.mapped_primary_chord = mapped.primary_chord;
        pkt.mapped_secondary_chord = mapped.secondary_chord;
        pkt.suppress_pen = mapped.suppress_pen;
        pkt.android_buttons = mapped.pen_buttons;
        if (!mapped.suppress_pen) {
            pkt.tool = mapped.eraser ? InputToolType::Eraser : InputToolType::Stylus;
            s.last_tool = mapped.eraser ? "Eraser" : "Stylus";
        }
    }
    if (s.sai2_boot_started) {
        auto& wm = recomp::gui::WindowManager::instance();
        auto screen_lparam = [&]() -> int64_t {
            return static_cast<int64_t>(
                (static_cast<uint32_t>(gy_frame & 0xFFFF) << 16) | static_cast<uint32_t>(gx & 0xFFFF));
        };
        const bool is_stylus_tool = (tt == InputToolType::Stylus || tt == InputToolType::Eraser);
        auto& mapped_dispatcher = recomp::input::GuestPointerDispatcher::instance();
        recomp::input::GuestPointerDispatchResult mapped_mouse{};
        if (is_stylus_tool) {
            mapped_mouse = mapped_dispatcher.dispatch_mapped_mouse(pkt);
            mapped_dispatcher.dispatch_mapped_keyboard(pkt);
            if (pkt.suppress_pen) return JNI_TRUE;
        }
        const bool mapped_mouse_owned =
            mapped_mouse.consumed || mapped_dispatcher.has_mapped_mouse_pressed();
        if (!mapped_mouse_owned && s.nc_mouse_active) {
            if (s.primary_chrome_suppressed) {
                if (pointer_id != s.primary_chrome_pointer_id) return JNI_TRUE;
                if (act == InputAction::Up || act == InputAction::Cancel) {
                    s.primary_chrome_suppressed = false;
                    s.primary_chrome_pointer_id = -1;
                    s.nc_mouse_active = false;
                }
                return JNI_TRUE;
            }
            if (s.close_armed) {
                if (pointer_id != s.close_pointer_id) return JNI_TRUE;
                if (act == InputAction::Up) {
                    if (std::abs(gx - s.close_start_x) <= 24 && std::abs(gy_frame - s.close_start_y) <= 24) {
                        // SFL caption buttons issue the corresponding system-menu
                        // command on release; the hit code selected on press decides
                        // whether this is close, minimize, or maximize/restore.
                        uint64_t command = recomp::win32::kScClose;
                        if (s.nc_mouse_hit == 8 /*HTMINBUTTON*/) command = recomp::win32::kScMinimize;
                        else if (s.nc_mouse_hit == 9 /*HTMAXBUTTON*/) {
                            const uint32_t style = static_cast<uint32_t>(
                                wm.get_window_long_ptr_w(s.close_target, recomp::gui::kGwlStyle));
                            command = (style & recomp::win32::kWsMaximize) != 0
                                          ? recomp::win32::kScRestore : recomp::win32::kScMaximize;
                        }
                        wm.post_message_hwnd(s.close_target, recomp::gui::kWmSysCommand, command, 0LL);
                    }
                    s.close_armed = false;
                    s.close_pointer_id = -1;
                    s.nc_mouse_active = false;
                } else if (act == InputAction::Cancel) {
                    s.close_armed = false;
                    s.close_pointer_id = -1;
                    s.nc_mouse_active = false;
                } else if (act == InputAction::Move &&
                           (std::abs(gx - s.close_start_x) > 24 || std::abs(gy_frame - s.close_start_y) > 24)) {
                    // Dragging away before release cancels the close button.
                    s.close_armed = false;
                    s.close_pointer_id = -1;
                    s.nc_mouse_active = false;
                }
                return JNI_TRUE;
            }
            if (s.caption_drag) {
                if (pointer_id != s.caption_pointer_id) return JNI_TRUE;
                if (act == InputAction::Up || act == InputAction::Cancel) {
                    s.caption_drag = false;
                    s.caption_pointer_id = -1;
                    s.nc_mouse_active = false;
                } else if (act == InputAction::Move || act == InputAction::HoverMove) {
                    recomp::gui::WinRect current{};
                    if (wm.get_window_rect(s.nc_mouse_hwnd, &current)) {
                        int32_t nx = s.caption_start_window_x + gx - s.caption_start_pointer_x;
                        int32_t ny = s.caption_start_window_y + gy_frame - s.caption_start_pointer_y;
                        const uint32_t style = static_cast<uint32_t>(
                            wm.get_window_long_ptr_w(s.nc_mouse_hwnd, recomp::gui::kGwlStyle));
                        if ((style & recomp::win32::kWsChild) == 0) {
                            const int32_t desk_w = wm.get_system_metrics(recomp::gui::kSmCxScreen);
                            const int32_t desk_h = wm.get_system_metrics(recomp::gui::kSmCyScreen);
                            const int32_t width = current.right - current.left;
                            const int32_t height = current.bottom - current.top;
                            recomp::gui::clamp_top_level_caption_position(
                                width, height, desk_w, desk_h, nx, ny);
                        }
                        wm.move_window_async(s.nc_mouse_hwnd, nx, ny);
                    }
                }
                return JNI_TRUE;
            }
            if (pointer_id != s.nc_mouse_pointer_id) return JNI_TRUE;
            const uint64_t capture = wm.get_capture();
            // SFL's non-client button tracker calls SetCapture and then pumps
            // ordinary mouse messages. Once the same window owns capture too,
            // moves/up are client mouse messages even if the press began as NC.
            const bool normal_mouse = recomp::input::nc_mouse_uses_client_delivery(capture, s.nc_client_mode);
            const uint64_t capture_target = capture != 0 ? capture : s.nc_mouse_hwnd;
            if (act == InputAction::Move || act == InputAction::HoverMove) {
                wm.set_cursor_pos(gx, gy_frame);
                if (normal_mouse) {
                    wm.post_client_mouse_message(capture_target, recomp::gui::kWmMouseMove, 1ULL, gx, gy_frame);
                } else {
                    wm.post_message_hwnd(s.nc_mouse_hwnd, recomp::gui::kWmNcMouseMove,
                                         static_cast<uint64_t>(s.nc_mouse_hit), screen_lparam());
                }
            } else if (act == InputAction::Up) {
                wm.set_cursor_pos(gx, gy_frame);
                if (normal_mouse) {
                    wm.post_client_mouse_message(capture_target, recomp::gui::kWmLButtonUp, 0ULL, gx, gy_frame);
                } else {
                    wm.post_message_hwnd(s.nc_mouse_hwnd, recomp::gui::kWmNcLButtonUp,
                                         static_cast<uint64_t>(s.nc_mouse_hit), screen_lparam());
                }
                s.nc_mouse_active = false;
                s.nc_client_mode = false;
                s.nc_mouse_pointer_id = -1;
                s.nc_mouse_hit = 1;
                s.nc_mouse_hwnd = 0;
            } else if (act == InputAction::Cancel) {
                wm.set_cursor_pos(gx, gy_frame);
                if (normal_mouse) {
                    wm.post_client_mouse_message(capture_target, recomp::gui::kWmLButtonUp, 0ULL, gx, gy_frame);
                } else {
                    wm.post_message_hwnd(s.nc_mouse_hwnd, recomp::gui::kWmNcLButtonUp,
                                         static_cast<uint64_t>(s.nc_mouse_hit), screen_lparam());
                }
                // Let Guest controls cancel any modal drag state and drop their
                // capture after the synthetic release is consumed.
                wm.post_message_hwnd(capture_target, recomp::gui::kWmCancelMode, 0ULL, 0LL);
                s.nc_mouse_active = false;
                s.nc_client_mode = false;
                s.nc_mouse_pointer_id = -1;
                s.nc_mouse_hit = 1;
                s.nc_mouse_hwnd = 0;
            }
            return JNI_TRUE;
        }
        const uint64_t nc_target = mapped_mouse_owned ? 0 : wm.hit_test_window(gx, gy_frame);
        if (nc_target != 0) {
            int hit_code = wm.nonclient_hit_test_cached(nc_target, gx, gy_frame);
            const uint32_t target_style = static_cast<uint32_t>(
                wm.get_window_long_ptr_w(nc_target, recomp::gui::kGwlStyle));
            if ((target_style & recomp::win32::kWsMinimize) != 0 &&
                (target_style & recomp::win32::kWsChild) == 0) {
                recomp::gui::WinRect wr{};
                if (wm.get_window_rect_local(nc_target, &wr)) {
                    const int iconic_hit = recomp::input::iconic_main_caption_hit(
                        gx - wr.left, gy_frame - wr.top, wr.right - wr.left, wr.bottom - wr.top);
                    if (iconic_hit != 0) hit_code = iconic_hit;
                }
            }
            if (wm.is_host_primary_window(nc_target)) {
                const auto presentation = recomp::host::host_presentation_mode();
                if (hit_code == 2 /*HTCAPTION*/ &&
                    !recomp::host::allows_primary_caption_drag(presentation)) {
                    if (act == InputAction::Down) {
                        wm.request_focus_async(nc_target);
                        s.primary_chrome_suppressed = true;
                        s.primary_chrome_pointer_id = pointer_id;
                        s.nc_mouse_active = true;
                    }
                    return JNI_TRUE;
                }
                if ((hit_code == 8 /*HTMINBUTTON*/ || hit_code == 9 /*HTMAXBUTTON*/) &&
                    !recomp::host::allows_primary_caption_actions(presentation)) {
                    // A strip reached through a pre-policy/minimized state still
                    // keeps its restore recovery; normal primary caption actions
                    // are not accepted by the fullscreen HUD profile.
                    const bool iconic_restore = hit_code == 9 && (target_style & recomp::win32::kWsMinimize) != 0;
                    if (!iconic_restore) {
                        if (act == InputAction::Down) {
                            s.primary_chrome_suppressed = true;
                            s.primary_chrome_pointer_id = pointer_id;
                            s.nc_mouse_active = true;
                        }
                        return JNI_TRUE;
                    }
                }
            }
            if (act == InputAction::Down && (hit_code == 20 /*HTCLOSE*/ ||
                                             hit_code == 8 /*HTMINBUTTON*/ ||
                                             hit_code == 9 /*HTMAXBUTTON*/)) {
                s.close_armed = true;
                s.nc_mouse_active = true;
                s.nc_mouse_hit = hit_code;
                s.close_target = nc_target;
                s.close_pointer_id = pointer_id;
                s.close_start_x = gx;
                s.close_start_y = gy_frame;
                return JNI_TRUE;
            }
            if (act == InputAction::Down && hit_code == 2 /*HTCAPTION*/) {
                recomp::gui::WinRect current{};
                // move_window_async expects MoveWindow coordinates: screen
                // space for top-level windows and parent-client space for a
                // WS_CHILD SFL pane. GetWindowRect itself now returns screen
                // coordinates for both, so keep the two spaces separate.
                if (wm.get_window_rect_local(nc_target, &current)) {
                    // Caption activation is also what paints SFL's focused
                    // pane outline; publish it before the drag gesture starts.
                    wm.request_focus_async(nc_target);
                    s.caption_drag = true;
                    s.caption_pointer_id = pointer_id;
                    s.nc_mouse_active = true;
                    s.nc_mouse_hwnd = nc_target;
                    s.caption_start_pointer_x = gx;
                    s.caption_start_pointer_y = gy_frame;
                    s.caption_start_window_x = current.left;
                    s.caption_start_window_y = current.top;
                    wm.set_cursor_pos(gx, gy_frame);
                    return JNI_TRUE;
                }
            }
            if (hit_code != 1 /*HTCLIENT*/) {
                wm.set_cursor_pos(gx, gy_frame);
                const int64_t lp = screen_lparam();
                wm.post_message_hwnd(nc_target, recomp::gui::kWmNcMouseMove,
                                     static_cast<uint64_t>(hit_code), lp);
                if (act == InputAction::Down) {
                    wm.post_message_hwnd(nc_target, recomp::gui::kWmNcLButtonDown,
                                         static_cast<uint64_t>(hit_code), lp);
                    if (hit_code == 6 || hit_code == 7) {
                        int32_t lx = 0, ly = 0;
                        if (wm.screen_to_client_coords(nc_target, gx, gy_frame, &lx, &ly)) {
                            const int64_t client_lp = static_cast<int64_t>(
                                (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF));
                            wm.post_message_hwnd(nc_target, recomp::gui::kWmLButtonDown, 1ULL, client_lp);
                        }
                    }
                    s.nc_mouse_active = true;
                    // SFL's non-client scrollbar tracker captures its pane and
                    // consumes ordinary pressed mouse moves after the NC hit.
                    s.nc_client_mode = (hit_code == 6 || hit_code == 7);
                    s.nc_mouse_hit = hit_code;
                    s.nc_mouse_hwnd = nc_target;
                    s.nc_mouse_pointer_id = pointer_id;
                }
                if (act == InputAction::Down || act == InputAction::HoverMove ||
                    act == InputAction::HoverEnter) {
                    return JNI_TRUE;
                }
            }
        }
    }
    if (pkt.suppress_pen) return JNI_FALSE;

    auto& router = StylusInputRouter::instance();
    auto& dispatcher = recomp::input::GuestPointerDispatcher::instance();
    const bool accepted = router.process_packet(pkt);
    if (!accepted) {
        if (act == InputAction::Cancel) dispatcher.cancel_active_pointer();
        if (tt == InputToolType::Finger) s.palm_rejected++;
        return JNI_FALSE;
    }

    // WinTab packets stay in the context ring until the Guest calls
    // WTPacketsGet/WTPacket from its WT_PACKET handler. Draining here stole
    // every stroke sample before SAI could read it.
    if (s.wt_hctx && (tt == InputToolType::Stylus || tt == InputToolType::Eraser)) {
        s.wintab_packets += hist.size() + 1u;
    }

    s.last_pressure = pressure;
    if (!s.sai2_boot_started) return JNI_FALSE;
    // Router.accept above only filters palm/session and fills WinTab.
    // GuestPointerDispatcher is the one and only Win32 mouse dispatcher.
    // pkt.phys_y is already expressed in the Guest viewport space.
    const int32_t guest_y = static_cast<int32_t>(std::lround(pkt.phys_y / static_cast<float>(sc)));
    const auto dispatched = dispatcher.dispatch(pkt);
    return dispatched.consumed ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSetStylusMapping(
    JNIEnv* /*env*/, jclass /*cls*/, jint primary, jint secondary, jint eraser_tip,
    jint primary_chord, jint secondary_chord) {
    if (primary < 0 || primary > recomp::wintab::kStylusActionKeyboardShortcut || secondary < 0 ||
        secondary > recomp::wintab::kStylusActionKeyboardShortcut || eraser_tip < 0 ||
        eraser_tip > recomp::wintab::kStylusActionMiddleClick) {
        return JNI_FALSE;
    }
    recomp::wintab::StylusMappingConfig cfg{};
    cfg.primary = static_cast<recomp::wintab::StylusAction>(primary);
    cfg.secondary = static_cast<recomp::wintab::StylusAction>(secondary);
    cfg.eraser_tip = static_cast<recomp::wintab::StylusAction>(eraser_tip);
    cfg.primary_chord = primary_chord < 0 || primary_chord > 0xFFFF ? 0
                                                                      : static_cast<uint16_t>(primary_chord);
    cfg.secondary_chord =
        secondary_chord < 0 || secondary_chord > 0xFFFF ? 0 : static_cast<uint16_t>(secondary_chord);
    if (primary_chord < 0 || primary_chord > 0xFFFF || secondary_chord < 0 ||
        secondary_chord > 0xFFFF) {
        return JNI_FALSE;
    }
    return recomp::wintab::StylusMappingEngine::instance().configure(cfg)
               ? JNI_TRUE
               : JNI_FALSE;
}

JNIEXPORT jintArray JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetStylusMapping(
    JNIEnv* env, jclass /*cls*/) {
    const recomp::wintab::StylusMappingConfig cfg =
        recomp::wintab::StylusMappingEngine::instance().config();
    const jint values[5] = {static_cast<jint>(cfg.primary), static_cast<jint>(cfg.secondary),
                            static_cast<jint>(cfg.eraser_tip),
                            static_cast<jint>(cfg.primary_chord),
                            static_cast<jint>(cfg.secondary_chord)};
    jintArray out = env->NewIntArray(5);
    if (out) env->SetIntArrayRegion(out, 0, 5, values);
    return out;
}

static jintArray stylus_slot_override_to_java(
    JNIEnv* env, const recomp::wintab::StylusSlotOverride::State& state) {
    jint values[19] = {};
    values[0] = state.enabled ? 1 : 0;
    values[1] = state.applied ? 1 : 0;
    values[2] = state.has_backup ? 1 : 0;
    values[3] = state.restore_pending ? 1 : 0;
    values[4] = static_cast<jint>(state.eraser_bid);
    values[5] = static_cast<jint>(state.eraser_ref);
    for (size_t i = 0; i < state.backup.size(); ++i) {
        values[6 + i] = static_cast<jint>(state.backup[i]);
        values[12 + i] = static_cast<jint>(state.current[i]);
    }
    values[18] = state.supported ? 1 : 0;
    jintArray out = env->NewIntArray(19);
    if (out) env->SetIntArrayRegion(out, 0, 19, values);
    return out;
}

JNIEXPORT jintArray JNICALL
Java_com_recomp_host_RecompNativeBridge_nativeSetStylusSlotOverride(
    JNIEnv* env, jclass /*cls*/, jboolean enabled, jintArray j_backup) {
    recomp::wintab::StylusSlotOverride::Slots backup{};
    const recomp::wintab::StylusSlotOverride::Slots* backup_ptr = nullptr;
    if (j_backup && env->GetArrayLength(j_backup) >= 6) {
        jint values[6] = {};
        env->GetIntArrayRegion(j_backup, 0, 6, values);
        for (size_t i = 0; i < backup.size(); ++i) backup[i] = static_cast<uint32_t>(values[i]);
        backup_ptr = &backup;
    } else if (enabled == JNI_TRUE) {
        // First enable from the HUD: capture the original alternate slots
        // synchronously. This is read-only on the UI thread; all writes happen
        // later on the guest HLE message-loop thread.
        auto& s = rt();
        std::lock_guard<std::mutex> lk(s.mu);
        const auto* layout = recomp::apps::get_application_stylus_slot_layout();
        if (s.sai2_boot_started && layout != nullptr) {
            const size_t count =
                std::min<size_t>(backup.size(), static_cast<size_t>(layout->slot_count) * 2u);
            if (count != 0 && layout->slots_va >= 0x10000ULL &&
                layout->slots_va < recomp::kGuestVaLimit &&
                count * sizeof(uint32_t) <= recomp::kGuestVaLimit - layout->slots_va) {
                for (size_t i = 0; i < count; ++i) {
                    backup[i] = recomp::mem_r<uint32_t>(layout->slots_va + i * sizeof(uint32_t));
                }
                if (backup[0] != 0) backup_ptr = &backup;
            }
        }
        // Never arm the override without a captured backup; otherwise SAI2 could
        // persist overridden slots with no recovery path on the next launch.
        if (backup_ptr == nullptr) {
            return stylus_slot_override_to_java(
                env, recomp::wintab::StylusSlotOverride::instance().snapshot());
        }
    }
    const auto state =
        recomp::wintab::StylusSlotOverride::instance().request(enabled == JNI_TRUE, backup_ptr);
    return stylus_slot_override_to_java(env, state);
}

JNIEXPORT jintArray JNICALL
Java_com_recomp_host_RecompNativeBridge_nativeGetStylusSlotOverrideState(
    JNIEnv* env, jclass /*cls*/) {
    return stylus_slot_override_to_java(
        env, recomp::wintab::StylusSlotOverride::instance().snapshot());
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnMouseWheel(
    JNIEnv* /*env*/, jclass /*cls*/, jfloat v_scroll, jfloat h_scroll, jfloat x, jfloat y) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.initialized || !s.dib_va || !s.sai2_boot_started) return JNI_FALSE;
    const int32_t sc = std::max<int32_t>(1, s.guest_scale);
    const int32_t gx = static_cast<int32_t>(std::lround(x / static_cast<float>(sc)));
    const int32_t gy_frame = static_cast<int32_t>(std::lround(y / static_cast<float>(sc)));
    const int32_t gy = gy_frame;
    auto& wm = recomp::gui::WindowManager::instance();
    wm.set_cursor_pos(gx, gy);
    const uint64_t hit = wm.hit_test_window(gx, gy);
    if (hit == 0) return JNI_FALSE;
    // SAI's custom scroll page is deliberately taller/wider than its viewport
    // (e.g. Options -> Preference page 805x1202 inside an 822x560 viewport).
    // Its WM_MOUSEWHEEL handler calls GetFocus() to find the scrolling body.
    // Native Windows normally has that body focused after clicking in it;
    // hover wheel input needs the same focus before the message is handled.
    uint64_t scroll_owner = hit;
    bool scrollable = false;
    for (unsigned depth = 0; depth < 32u; ++depth) {
        const uint64_t parent = wm.get_parent(scroll_owner);
        if (parent == 0) break;
        recomp::gui::WinRect child_rect{};
        recomp::gui::WinRect parent_rect{};
        if (wm.get_window_rect(scroll_owner, &child_rect) && wm.get_window_rect(parent, &parent_rect) &&
            ((child_rect.bottom - child_rect.top) > (parent_rect.bottom - parent_rect.top) ||
             (child_rect.right - child_rect.left) > (parent_rect.right - parent_rect.left))) {
            scrollable = true;
            break;
        }
        scroll_owner = parent;
    }
    const uint64_t target = scrollable ? scroll_owner : hit;
    if (scrollable && wm.get_focus() != target) wm.request_focus_async(target);
    // WM_MOUSEWHEEL carries screen coordinates in lParam and a signed delta in
    // the high word of wParam (120 per wheel notch).
    const int64_t lparam = static_cast<int64_t>(
        (static_cast<uint32_t>(gy & 0xFFFF) << 16) | static_cast<uint32_t>(gx & 0xFFFF));
    auto wheel_delta = [](float axis) -> int16_t {
        return static_cast<int16_t>(std::clamp<long>(
            std::lround(static_cast<double>(axis) * 120.0), -32768L, 32767L));
    };
    bool posted = false;
    if (std::fabs(static_cast<float>(v_scroll)) > 1e-4f) {
        const int16_t delta = wheel_delta(v_scroll);
        const uint64_t wparam = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
        posted |= wm.post_message_hwnd(target, recomp::gui::kWmMouseWheel, wparam, lparam);
    }
    if (std::fabs(static_cast<float>(h_scroll)) > 1e-4f) {
        const int16_t delta = wheel_delta(h_scroll);
        const uint64_t wparam = static_cast<uint64_t>(static_cast<uint16_t>(delta)) << 16;
        posted |= wm.post_message_hwnd(target, recomp::gui::kWmMouseHWheel, wparam, lparam);
    }
    return posted ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnKeyEvent(
    JNIEnv* /*env*/, jclass /*cls*/, jint vk, jboolean down) {
    bool booted = false;
    {
        auto& s = rt();
        std::lock_guard<std::mutex> lk(s.mu);
        booted = s.sai2_boot_started;
    }
    if (!booted) return JNI_FALSE;
    recomp::input::HardwareKeyEvent ev{};
    ev.vk = static_cast<uint32_t>(vk);
    ev.is_down = (down == JNI_TRUE);
    return recomp::input::ImeBridge::instance().on_hardware_key_event(ev) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeOnHardwareKeyEvent(
    JNIEnv* /*env*/, jclass /*cls*/, jint vk, jint specific_vk, jint scan_code, jboolean down,
    jboolean extended, jint repeat_count, jint meta_flags, jint unicode_char) {
    bool booted = false;
    {
        auto& s = rt();
        std::lock_guard<std::mutex> lk(s.mu);
        booted = s.sai2_boot_started;
    }
    if (!booted) return JNI_FALSE;
    recomp::input::HardwareKeyEvent ev{};
    ev.vk = static_cast<uint32_t>(vk);
    ev.specific_vk = static_cast<uint8_t>(specific_vk & 0xFF);
    ev.xt_scancode = static_cast<uint8_t>(scan_code & 0xFF);
    ev.is_down = (down == JNI_TRUE);
    ev.extended_key = (extended == JNI_TRUE);
    ev.repeat_count = static_cast<uint16_t>(std::clamp<jint>(repeat_count, 1, 65535));
    ev.unicode_char = unicode_char > 0 ? static_cast<uint32_t>(unicode_char) : 0u;
    const uint32_t mf = static_cast<uint32_t>(meta_flags);
    ev.has_meta_sync = (mf & 0x20u) != 0u;
    ev.meta_shift = (mf & 0x01u) != 0u;
    ev.meta_ctrl = (mf & 0x02u) != 0u;
    ev.meta_alt = (mf & 0x04u) != 0u;
    ev.meta_caps_lock = (mf & 0x08u) != 0u;
    ev.meta_num_lock = (mf & 0x10u) != 0u;
    return recomp::input::ImeBridge::instance().on_hardware_key_event(ev) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeReleaseAllHardwareKeys(
    JNIEnv* /*env*/, jclass /*cls*/) {
    bool booted = false;
    {
        auto& s = rt();
        std::lock_guard<std::mutex> lk(s.mu);
        booted = s.sai2_boot_started;
    }
    if (!booted) return JNI_FALSE;
    return recomp::input::ImeBridge::instance().release_all_hardware_keys(0ULL) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsGuestImeEnabled(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return recomp::input::ImeBridge::instance().is_focused_ime_enabled() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsGuestImeComposing(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return recomp::input::ImeBridge::instance().is_composing() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetImeCancelGeneration(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return static_cast<jlong>(recomp::input::ImeBridge::instance().host_state().ime_cancel_generation);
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
    uint64_t target = recomp::gui::WindowManager::instance().get_focus();
    if (target == 0) target = s.hwnd;

    if (kind == 0) { // setComposingText
        ime.on_set_composing_text(target, u16, cursor_pos);
        s.ime_composing = utf8;
    } else if (kind == 1) { // commitText
        ime.on_commit_text(target, u16);
        // Never call ime.take_result_utf16() here: result_utf16_ must remain
        // intact until the Guest thread dequeues WM_IME_COMPOSITION and calls
        // ImmGetCompositionStringW(GCS_RESULTSTR) / DefWindowProcW.
        s.ime_committed += utf8;
        if (s.ime_committed.size() > 64) {
            s.ime_committed = s.ime_committed.substr(s.ime_committed.size() - 64);
        }
        s.ime_composing.clear();
    } else if (kind == 2) { // finishComposing
        ime.on_finish_composing_text(target);
        if (!s.ime_composing.empty()) {
            s.ime_committed += s.ime_composing;
            s.ime_composing.clear();
        }
    } else if (kind == 3) { // deleteSurrounding
        ime.on_delete_surrounding_text(target, del_before, del_after);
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

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSetHostPresentationMode(
    JNIEnv*, jclass, jint mode) {
    using recomp::host::HostPresentationMode;
    if (mode == static_cast<jint>(HostPresentationMode::AndroidFullscreenHud)) {
        recomp::host::set_host_presentation_mode(HostPresentationMode::AndroidFullscreenHud);
    } else if (mode == static_cast<jint>(HostPresentationMode::NativeWindowed)) {
        recomp::host::set_host_presentation_mode(HostPresentationMode::NativeWindowed);
    } else {
        LOGW("Invalid host presentation mode %d ignored", static_cast<int>(mode));
    }
}

JNIEXPORT jint JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetHostPresentationMode(
    JNIEnv*, jclass) {
    return static_cast<jint>(recomp::host::host_presentation_mode());
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsHostMenuSupported(
    JNIEnv*, jclass) {
    return recomp::apps::is_application_host_menu_supported() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsPrimaryMenuBarHidden(
    JNIEnv*, jclass) {
    return recomp::apps::is_application_fullscreen_chrome_hidden() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetFullscreenStage2EnterGeneration(
    JNIEnv*, jclass) {
    return static_cast<jlong>(recomp::apps::get_application_fullscreen_chrome_hidden_enter_generation());
}

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeConfigureHostMenu(
    JNIEnv* env, jclass, jboolean j_enabled, jintArray j_action_ids, jobjectArray j_labels,
    jobjectArray j_submenu_labels, jbooleanArray j_checkables, jbooleanArray j_checkeds,
    jbooleanArray j_enableds, jbooleanArray j_seps) {
    std::vector<recomp::host::HostMenuEntry> entries;
    if (j_enabled == JNI_TRUE && j_action_ids && j_labels && j_submenu_labels &&
        j_checkables && j_checkeds && j_enableds && j_seps) {
        const jsize n = std::min({
            env->GetArrayLength(j_action_ids),
            env->GetArrayLength(j_labels),
            env->GetArrayLength(j_submenu_labels),
            env->GetArrayLength(j_checkables),
            env->GetArrayLength(j_checkeds),
            env->GetArrayLength(j_enableds),
            env->GetArrayLength(j_seps),
        });
        if (n > 0) {
            std::vector<jint> action_ids(static_cast<size_t>(n));
            std::vector<jboolean> checkables(static_cast<size_t>(n));
            std::vector<jboolean> checkeds(static_cast<size_t>(n));
            std::vector<jboolean> enableds(static_cast<size_t>(n));
            std::vector<jboolean> seps(static_cast<size_t>(n));
            env->GetIntArrayRegion(j_action_ids, 0, n, action_ids.data());
            env->GetBooleanArrayRegion(j_checkables, 0, n, checkables.data());
            env->GetBooleanArrayRegion(j_checkeds, 0, n, checkeds.data());
            env->GetBooleanArrayRegion(j_enableds, 0, n, enableds.data());
            env->GetBooleanArrayRegion(j_seps, 0, n, seps.data());
            entries.reserve(static_cast<size_t>(n));
            for (jsize i = 0; i < n; ++i) {
                auto* j_label = static_cast<jstring>(env->GetObjectArrayElement(j_labels, i));
                auto* j_sub = static_cast<jstring>(env->GetObjectArrayElement(j_submenu_labels, i));
                recomp::host::HostMenuEntry e{};
                e.action_id = static_cast<uint32_t>(action_ids[static_cast<size_t>(i)]);
                e.label = jstr_to_utf8(env, j_label);
                e.submenu_label = jstr_to_utf8(env, j_sub);
                e.checkable = checkables[static_cast<size_t>(i)] == JNI_TRUE;
                e.checked = checkeds[static_cast<size_t>(i)] == JNI_TRUE;
                e.enabled = enableds[static_cast<size_t>(i)] == JNI_TRUE;
                e.separator_before = seps[static_cast<size_t>(i)] == JNI_TRUE;
                if (j_label) env->DeleteLocalRef(j_label);
                if (j_sub) env->DeleteLocalRef(j_sub);
                entries.push_back(std::move(e));
            }
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
                entries.clear();
            }
        }
    }
    recomp::apps::configure_application_host_menu(j_enabled == JNI_TRUE, entries);
    LOGI("nativeConfigureHostMenu: enabled=%d entries=%zu",
         j_enabled == JNI_TRUE ? 1 : 0, entries.size());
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

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeCompleteHostDialogRequest(
    JNIEnv* env, jclass /*cls*/, jlong request_id, jstring j_chosen_win_path) {
    const std::string path = jstr_to_utf8(env, j_chosen_win_path);
    auto& gate = host_dialog_gate();
    {
        std::lock_guard<std::mutex> lk(gate.mu);
        if (gate.active_id != static_cast<uint64_t>(request_id)) {
            LOGW("SAI dialog prompt: ignoring stale completion request=%lld active=%llu",
                 static_cast<long long>(request_id), static_cast<unsigned long long>(gate.active_id));
            return;
        }
        gate.chosen_win_path = path;
        gate.accepted = !path.empty();
        gate.completed = true;
    }
    gate.cv.notify_all();
}

JNIEXPORT void JNICALL Java_com_recomp_host_RecompNativeBridge_nativeCompleteHostDeleteConfirm(
    JNIEnv* /*env*/, jclass /*cls*/, jlong request_id, jboolean j_confirmed) {
    auto& gate = host_delete_confirm_gate();
    {
        std::lock_guard<std::mutex> lk(gate.mu);
        if (gate.active_id != static_cast<uint64_t>(request_id)) {
            LOGW("SAI delete confirm: ignoring stale completion request=%lld active=%llu",
                 static_cast<long long>(request_id), static_cast<unsigned long long>(gate.active_id));
            return;
        }
        gate.confirmed = (j_confirmed == JNI_TRUE);
        gate.completed = true;
    }
    gate.cv.notify_all();
}

JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeFlushSafLeases(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return recomp::dialog::SafLeaseTable::instance().flush_all_dirty() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetTelemetryLine(
    JNIEnv* env, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const auto bt = recomp::os::get_win32_hle_telemetry();
    char buf[640];
    if (s.sai2_loaded) {
        std::snprintf(buf, sizeof(buf),
                      "%s | SAI2@0x%llx IAT=%u/%u pdata=%u [%s calls=%llu wins=%llu last=%s] | %dx%d frames=%llu",
                      s.active_locale.c_str(),
                      static_cast<unsigned long long>(s.sai2_base),
                      s.sai2_iat_resolved, s.sai2_iat_total, s.sai2_pdata_count,
                      s.sai2_boot_status.c_str(),
                      static_cast<unsigned long long>(bt.total_api_calls),
                      static_cast<unsigned long long>(bt.windows_created),
                      bt.last_api.empty() ? "-" : bt.last_api.c_str(),
                      s.width, s.height,
                      static_cast<unsigned long long>(s.present_count));
    } else {
        std::snprintf(buf, sizeof(buf),
                      "%s | %dx%d (0x%llx low39=%d) | %s p=%.2f | WT=%llu | strokes=%llu | frames=%llu",
                      s.active_locale.c_str(), s.width, s.height,
                      static_cast<unsigned long long>(s.dib_va),
                      (s.dib_va != 0 && (s.dib_va >> recomp::kGuestVaBits) == 0) ? 1 : 0,
                      s.last_tool.c_str(), s.last_pressure,
                      static_cast<unsigned long long>(s.wintab_packets),
                      static_cast<unsigned long long>(s.strokes_drawn),
                      static_cast<unsigned long long>(s.present_count));
    }
    return env->NewStringUTF(buf);
}

JNIEXPORT jint JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetSai2LifecycleState(
    JNIEnv* /*env*/, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.sai2_loaded || !s.sai2_boot_started) return 0; // READY / first launch
    if (s.sai2_boot_status == "RUNNING") return 1;
    // Only SAI2's own clean termination (SFL titlebar red close or File->Exit)
    // returns to the initial Start label. Abnormal exits keep Restart.
    if (s.sai2_boot_status == "EXITED(0)" || s.sai2_boot_status == "RETURNED(0x0)") return 2;
    return 3;
}

JNIEXPORT jlong JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetSoftKeyboardRequestGeneration(
    JNIEnv* /*env*/, jclass /*cls*/) {
    return static_cast<jlong>(recomp::input::ImeBridge::instance().host_state().soft_keyboard_generation);
}

JNIEXPORT jlong JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetCaretAnchorInfo(
    JNIEnv* env, jclass /*cls*/, jfloatArray j_values) {
    if (!j_values || env->GetArrayLength(j_values) < 3) return 0;
    const auto state = recomp::input::ImeBridge::instance().host_state();
    if (state.caret_anchor_generation == 0) return 0;
    const jfloat values[3] = {state.caret_anchor.left_px, state.caret_anchor.top_px,
                              state.caret_anchor.bottom_px};
    env->SetFloatArrayRegion(j_values, 0, 3, values);
    return static_cast<jlong>(state.caret_anchor_generation);
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeGetImeHostDiagnostics(
    JNIEnv* env, jclass /*cls*/) {
    auto& ime = recomp::input::ImeBridge::instance();
    const auto state = ime.host_state();
    char buf[768];
    std::snprintf(buf, sizeof(buf),
                  "caret[create=%llu show=%llu hide=%llu destroy=%llu setpos=%llu visible=%d] "
                  "soft_keyboard_gen=%llu anchor_gen=%llu cancel_gen=%llu ime_active=%d composing=%d "
                  "anchor=(%.1f,%.1f,%.1f) "
                  "imm[get=%llu release=%llu assoc=%llu assocEx=%llu setWin=%llu setFont=%llu notify=%llu compStr=%llu] "
                  "cursor[load=%llu set=%llu lastLoad=%u active=%u changes=%llu]",
                  static_cast<unsigned long long>(state.create_caret_calls),
                  static_cast<unsigned long long>(state.show_caret_calls),
                  static_cast<unsigned long long>(state.hide_caret_calls),
                  static_cast<unsigned long long>(state.destroy_caret_calls),
                  static_cast<unsigned long long>(state.set_caret_pos_calls), state.caret_visible ? 1 : 0,
                  static_cast<unsigned long long>(state.soft_keyboard_generation),
                  static_cast<unsigned long long>(state.caret_anchor_generation),
                  static_cast<unsigned long long>(state.ime_cancel_generation),
                  ime.is_focused_ime_enabled() ? 1 : 0,
                  ime.is_composing() ? 1 : 0,
                  state.caret_anchor.left_px, state.caret_anchor.top_px, state.caret_anchor.bottom_px,
                  static_cast<unsigned long long>(state.imm_get_context_calls),
                  static_cast<unsigned long long>(state.imm_release_context_calls),
                  static_cast<unsigned long long>(state.imm_associate_context_calls),
                  static_cast<unsigned long long>(state.imm_associate_context_ex_calls),
                  static_cast<unsigned long long>(state.imm_set_composition_window_calls),
                  static_cast<unsigned long long>(state.imm_set_composition_font_calls),
                  static_cast<unsigned long long>(state.imm_notify_ime_calls),
                  static_cast<unsigned long long>(state.imm_get_composition_string_calls),
                  static_cast<unsigned long long>(state.load_cursor_calls),
                  static_cast<unsigned long long>(state.set_cursor_calls),
                  state.last_loaded_cursor, state.active_cursor_id,
                  static_cast<unsigned long long>(state.cursor_generation));
    return env->NewStringUTF(buf);
}

// Selected-tool state is loaded from apps/sai2/profiles/*.json and validated
// against the loaded sai2.exe PE fingerprint (TimeDateStamp + SizeOfImage).
// Fails closed (returns false) when missing or mismatched.
JNIEXPORT jboolean JNICALL Java_com_recomp_host_RecompNativeBridge_nativeIsSai2TextToolActive(
    JNIEnv* /*env*/, jclass /*cls*/) {
    auto& s = rt();
    uint64_t base = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        base = s.sai2_base;
    }
    if (!base) return JNI_FALSE;
    return recomp::apps::is_application_text_tool_active(base) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeRunSelfDiagnostics(
    JNIEnv* env, jclass /*cls*/) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const auto vk = recomp::gfx::get_shared_vulkan_handles();
    const size_t fonts = recomp::gui::FontRegistry::instance().discovered_font_count();
    const size_t leases = recomp::dialog::SafLeaseTable::instance().active_lease_count();
    const bool low39_ok = (s.dib_va != 0 && (s.dib_va >> recomp::kGuestVaBits) == 0);
        const auto bt = recomp::os::get_win32_hle_telemetry();

    // Quick Q15 NEON pmulhrsw exact self-check
    const uint8x16_t a = vreinterpretq_u8_s16(vdupq_n_s16(-32768));
    const uint8x16_t b = vreinterpretq_u8_s16(vdupq_n_s16(-32768));
    const int16_t pmul_val = vgetq_lane_s16(vreinterpretq_s16_u8(recomp::simd::pmulhrsw(a, b)), 0);
    const bool simd_ok = (pmul_val == -32768);

    char buf[1536];
    std::snprintf(buf, sizeof(buf),
                  "SAI2-Native Live Diagnostics (Android ARM64)\n"
                  "- Real sai2.exe: %s (base=0x%llx low39=%d, entry=0x%llx ok=%d)\n"
                  "- sai2.exe PE/Lifter: pdata=%u funcs, IAT=%u/%u resolved\n"
                  "- sai2.exe Boot State: %s (Win32 calls=%llu: K32=%llu U32=%llu GDI=%llu)\n"
                  "- sai2.exe UI/Threads: windows=%llu dibs=%llu msgs=%llu threads=%llu\n"
                  "- Last Win32 API: %s%s%s\n"
                  "- Low-39-bit GDI DIB VA: 0x%llx (%s)\n"
                  "- Canvas Surface: %dx%d (event-driven frames=%llu)\n"
                  "- Vulkan Hardware: %s (%s, api=0x%x)\n"
                  "- System Fonts Discovered: %zu (locale=%s)\n"
                  "- WinTab 1.4 Context: 0x%llx (packets=%llu, palm_rej=%llu)\n"
                  "- NEON Q15 pmulhrsw(-32768,-32768): %d (%s)\n"
                  "- Active SAF Leases: %zu (%s)",
                  s.sai2_loaded ? "LOADED" : "NOT_BUNDLED",
                  static_cast<unsigned long long>(s.sai2_base),
                  (s.sai2_base != 0 && (s.sai2_base >> recomp::kGuestVaBits) == 0) ? 1 : 0,
                  static_cast<unsigned long long>(s.sai2_entry_va), s.sai2_entry_resolved ? 1 : 0,
                  s.sai2_pdata_count, s.sai2_iat_resolved, s.sai2_iat_total,
                  s.sai2_boot_status.c_str(),
                  static_cast<unsigned long long>(bt.total_api_calls),
                  static_cast<unsigned long long>(bt.kernel32_calls),
                  static_cast<unsigned long long>(bt.user32_calls),
                  static_cast<unsigned long long>(bt.gdi32_calls),
                  static_cast<unsigned long long>(bt.windows_created),
                  static_cast<unsigned long long>(bt.dib_sections_created),
                  static_cast<unsigned long long>(bt.messages_dispatched),
                  static_cast<unsigned long long>(bt.threads_spawned),
                  bt.last_api.empty() ? "<none>" : bt.last_api.c_str(),
                  bt.last_message_box.empty() ? "" : "\n- MessageBoxW: ",
                  bt.last_message_box.empty() ? "" : bt.last_message_box.c_str(),
                  static_cast<unsigned long long>(s.dib_va), low39_ok ? "PASS" : "FAIL",
                  s.width, s.height, static_cast<unsigned long long>(s.present_count),
                  vk.hardware_vulkan_ready ? "ACTIVE" : "FALLBACK",
                  vk.device_name.empty() ? "unknown" : vk.device_name.c_str(), vk.api_version,
                  fonts, s.active_locale.c_str(),
                  static_cast<unsigned long long>(s.wt_hctx),
                  static_cast<unsigned long long>(s.wintab_packets),
                  static_cast<unsigned long long>(s.palm_rejected),
                  static_cast<int>(pmul_val), simd_ok ? "EXACT" : "DIFF",
                  leases, s.active_saf_win_path.empty() ? "none" : s.active_saf_win_path.c_str());
    std::string out(buf);
    auto& wm = recomp::gui::WindowManager::instance();
    const int32_t sc = std::max<int32_t>(1, s.guest_scale);
    const int32_t desk_w = wm.get_system_metrics(0);
    const int32_t desk_h = wm.get_system_metrics(1);
    const auto vis = wm.get_visible_windows_in_z_order();
    char hdr[160];
    std::snprintf(hdr, sizeof(hdr),
                  "\n- Layout: guest_scale=%d desktop=%dx%d visible=%zu",
                  sc, desk_w, desk_h, vis.size());
    out += hdr;
    LOGI("DiagLayout: guest_scale=%d desktop=%dx%d visible=%zu", sc, desk_w, desk_h, vis.size());

    size_t shown = 0;
    for (const auto& ws : vis) {
        if (ws.w < 40 && ws.h < 40) continue;
        const bool is_clipped = (ws.clip_w < ws.w || ws.clip_h < ws.h);
        const bool touches_edge = (ws.screen_x + ws.w >= desk_w - 4) || (ws.screen_y + ws.h >= desk_h - 4);
        const bool is_major = (ws.w >= 120 && ws.h >= 200) || (ws.w >= desk_w / 2 && ws.h >= 18);
        if (!is_clipped && !touches_edge && !is_major) continue;
        auto surf = recomp::gui::GdiManager::instance().find_window_surface(ws.hwnd);
        const int32_t sw = surf ? surf->width : -1;
        const int32_t sh = surf ? surf->height : -1;
        const int has_px = (surf && surf->has_pixels) ? 1 : 0;
        const uint64_t parent = wm.get_parent(ws.hwnd);
        char line[224];
        std::snprintf(line, sizeof(line),
                      "  w=0x%llx p=0x%llx r=(%d,%d,%dx%d) cl=(%d,%d,%dx%d) sf=(%dx%d,px=%d)",
                      static_cast<unsigned long long>(ws.hwnd),
                      static_cast<unsigned long long>(parent),
                      ws.screen_x, ws.screen_y, ws.w, ws.h,
                      ws.clip_x, ws.clip_y, ws.clip_w, ws.clip_h,
                      sw, sh, has_px);
        LOGI("DiagWin: %s", line);
        if (shown < 16) {
            out += '\n';
            out += line;
            ++shown;
        }
    }
    return env->NewStringUTF(out.c_str());
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeLoadRealSai2(
    JNIEnv* env, jclass /*cls*/, jstring j_pe_path, jstring j_so_path) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const std::string pe_path = jstr_to_utf8(env, j_pe_path);
    const std::string so_path = jstr_to_utf8(env, j_so_path);

    if (s.sai2_loaded) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "sai2=ALREADY_LOADED base=0x%llx entry=0x%llx iat=%u/%u",
                      static_cast<unsigned long long>(s.sai2_base),
                      static_cast<unsigned long long>(s.sai2_entry_va),
                      s.sai2_iat_resolved, s.sai2_iat_total);
        return env->NewStringUTF(buf);
    }

    recomp::os::register_application_hle();
    auto& mm = recomp::ldr::ModuleManager::instance();
    recomp::ldr::RegisteredRecompSource src{};
    src.pe_host_path = pe_path;
    src.win_logical_path = "C:\\Program Files\\PaintTool SAI Ver.2\\sai2.exe";
    src.host_so_path = so_path;
    mm.register_recompiled_source("sai2.exe", std::move(src));

    const uint64_t base = mm.load_library_a("sai2.exe");
    recomp::ldr::LoadedModule snap{};
    if (base == 0 || !mm.get_module_snapshot("sai2.exe", snap)) {
        LOGW("nativeLoadRealSai2 FAILED pe=%s so=%s", pe_path.c_str(), so_path.c_str());
        return env->NewStringUTF("sai2=LOAD_FAILED");
    }
    const auto& lpk = recomp::apps::get_last_application_lpk_result();
    LOGI("SAI2 LPK: locale=%s status=%u entries=%u pool_bytes=%zu",
         recomp::os::get_active_locale().c_str(), static_cast<unsigned>(lpk.status),
         lpk.patched_entries, lpk.pool_bytes);
    const std::string profile_summary = recomp::apps::get_last_application_profile_summary();
    LOGI("SAI2 Profile: %s", profile_summary.c_str());

    const uint64_t entry_va = base + snap.entry_rva;
    const bool entry_ok = (mm.resolve_code_va(entry_va) != nullptr);
    s.sai2_loaded = true;
    s.sai2_base = base;
    s.sai2_entry_va = entry_va;
    s.sai2_pdata_count = snap.pdata_size / 12u;
    s.sai2_iat_resolved = snap.iat_resolved_count;
    s.sai2_iat_total = snap.iat_total_count;
    s.sai2_entry_resolved = entry_ok;
    s.sai2_boot_status = entry_ok ? "READY" : "NO_ENTRY";

    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "sai2=LOADED base=0x%llx entry=0x%llx resolved=%d pdata=%u iat=%u/%u",
                  static_cast<unsigned long long>(s.sai2_base),
                  static_cast<unsigned long long>(s.sai2_entry_va),
                  entry_ok ? 1 : 0, s.sai2_pdata_count, s.sai2_iat_resolved, s.sai2_iat_total);
    LOGI("nativeLoadRealSai2: %s", buf);
    return env->NewStringUTF(buf);
}

JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeLaunchRealSai2Entry(
    JNIEnv* env, jclass /*cls*/, jstring j_crash_log_path) {
    auto& s = rt();
    uint64_t base = 0;
    uint64_t entry_va = 0;
    std::string crash_log = jstr_to_utf8(env, j_crash_log_path);
    uint64_t demo_hwnd_to_destroy = 0;
    uint64_t demo_wt_to_close = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.sai2_loaded || !s.sai2_entry_resolved) {
            return env->NewStringUTF("sai2=NOT_LOADED");
        }
        if (s.sai2_boot_started) {
            return env->NewStringUTF(("sai2=" + s.sai2_boot_status).c_str());
        }
        s.sai2_boot_started = true;
        s.sai2_boot_status = "RUNNING";
        s.sync_atomic_canvas_hit_state_locked();
        s.sai2_crash_log_path = crash_log;
        demo_hwnd_to_destroy = s.hwnd;
        s.hwnd = 0;
        demo_wt_to_close = s.wt_hctx;
        s.wt_hctx = 0;
        base = s.sai2_base;
        entry_va = s.sai2_entry_va;
    }
    // Remove placeholder UI-thread demo HWND & WinTab ctx so real sai2.exe owns focus & stylus!
    if (demo_wt_to_close != 0) {
        recomp::wintab::WinTabManager::instance().wt_close(demo_wt_to_close);
    }
    if (demo_hwnd_to_destroy != 0) {
        recomp::gui::WindowManager::instance().destroy_window(demo_hwnd_to_destroy);
    }

    recomp::os::reset_win32_hle_telemetry();
    if (!crash_log.empty()) {
        std::remove(crash_log.c_str());
        recomp::diag::set_crash_log_path(crash_log.c_str());
        const auto slash = crash_log.find_last_of('/');
        const std::string trace_log = (slash != std::string::npos)
            ? (crash_log.substr(0, slash + 1) + "sai2_boot_trace.log")
            : "sai2_boot_trace.log";
        recomp::os::set_win32_hle_trace_file(trace_log);
    }

    std::thread([base, entry_va]() {
        auto& mm = recomp::ldr::ModuleManager::instance();
        auto& vma = recomp::mem::GuestVmaManager::instance();
        recomp::RecompFn entry_fn = mm.resolve_code_va(entry_va);
        if (!entry_fn) {
            std::lock_guard<std::mutex> lk(rt().mu);
            rt().sai2_boot_status = "ENTRY_MISSING";
            return;
        }

        constexpr size_t kGuestStackBytes = 4u * 1024u * 1024u; // 4 MiB Guest stack for SAI 2
        const uint64_t stack_base = vma.virtual_alloc(
            0, kGuestStackBytes, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
        const uint64_t teb_va = vma.virtual_alloc(
            0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
        const uint64_t peb_va = vma.virtual_alloc(
            0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit, recomp::mem::kPageReadWrite);
        uint64_t tls_va = 0;

        if (!stack_base || !teb_va || !peb_va) {
            std::lock_guard<std::mutex> lk(rt().mu);
            rt().sai2_boot_status = "STACK_ALLOC_FAILED";
            return;
        }

        const uint64_t stack_top = stack_base + kGuestStackBytes;
        recomp::mem_w<uint64_t>(peb_va + 0x10ULL, base);                     // ImageBaseAddress
        recomp::mem_w<uint64_t>(peb_va + 0x30ULL, 0x000000007E000000ULL);    // ProcessHeap
        recomp::mem_w<uint32_t>(peb_va + 0xB8ULL, 8u);                       // NumberOfProcessors
        recomp::mem_w<uint32_t>(peb_va + 0x118ULL, 10u);                     // OSMajorVersion
        recomp::mem_w<uint32_t>(peb_va + 0x11CULL, 0u);                      // OSMinorVersion
        recomp::mem_w<uint16_t>(peb_va + 0x120ULL, 19045u);                  // OSBuildNumber

        recomp::mem_w<uint64_t>(teb_va + 0x08ULL, stack_top);
        recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
        recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);
        recomp::mem_w<uint64_t>(teb_va + 0x40ULL, 1000ULL);                  // PID
        recomp::mem_w<uint64_t>(teb_va + 0x48ULL, 1004ULL);                  // TID
        recomp::mem_w<uint64_t>(teb_va + 0x60ULL, peb_va);                   // PEB*
        recomp::os::init_application_guest_thread_tls(base, teb_va, &tls_va);

        recomp::CPUContext ctx{};
        ctx.gpr[4] = stack_top - 0x48ULL;
        recomp::mem_w<uint64_t>(ctx.gpr[4], 0x000000007F00BEE8ULL);
        ctx.rip = entry_va;
        ctx.gs_base = teb_va;
        t_current_ctx = &ctx;

        LOGI("Entering real sai2.exe entry=0x%llx rsp=0x%llx teb=0x%llx tls=0x%llx",
             static_cast<unsigned long long>(entry_va), static_cast<unsigned long long>(ctx.gpr[4]),
             static_cast<unsigned long long>(teb_va), static_cast<unsigned long long>(tls_va));

        std::string final_status = "RETURNED";
        try {
            entry_fn(&ctx);
            char b[64];
            std::snprintf(b, sizeof(b), "RETURNED(0x%x)", static_cast<uint32_t>(ctx.gpr[0]));
            final_status = b;
        } catch (const recomp::ldr::GuestExitException& ex) {
            char b[64];
            std::snprintf(b, sizeof(b), "EXITED(%u)", ex.exit_code);
            final_status = b;
        } catch (const recomp::eh::GuestUnwindTransfer& u) {
            char b[96];
            std::snprintf(b, sizeof(b), "UNCAUGHT_SEH(rsp=0x%llx,rva=0x%x)",
                          static_cast<unsigned long long>(u.target_entry_rsp), u.target_rva);
            final_status = b;
        } catch (const std::exception& ex) {
            final_status = std::string("STD_EX:") + ex.what();
        } catch (...) {
            final_status = "UNKNOWN_EX";
        }

    const auto bt = recomp::os::get_win32_hle_telemetry();
        LOGI("Real sai2.exe entry finished: %s (total_calls=%llu last=%s recent=[%s])",
             final_status.c_str(), static_cast<unsigned long long>(bt.total_api_calls),
             bt.last_api.c_str(), bt.recent_apis.c_str());

        t_current_ctx = nullptr;
        {
            std::lock_guard<std::mutex> lk(rt().mu);
            rt().sai2_boot_status = final_status;
        }
    }).detach();

    return env->NewStringUTF("sai2=BOOT_THREAD_LAUNCHED");
}

// Quarantined NTV1 demo snapshot writer. It must not be used as a real SAI save
// path: once the real Guest session starts the entry refuses before creating a
// lease, so it cannot flush raw BGRA over a user's .sai2 project.
JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeSaveCanvasToSafLease(
    JNIEnv* env, jclass /*cls*/, jstring j_uri, jstring j_display_name) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    // NTV1 is a raw BGRA demo snapshot, never a real SAI project file. Once
    // the real Guest boot starts this legacy path must not even register a
    // shadow lease that could replace a user's .sai2 document.
    if (s.sai2_boot_started) {
        LOGW("nativeSaveCanvasToSafLease refused: real sai2.exe session is active");
        return env->NewStringUTF("");
    }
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

// Register a write-back SAF lease for Save / Save As / Export.
// Guest writes to the returned S:\saf\<id>\<name> path; CloseHandle / MoveFileExW
// automatically flushes bytes back to the content:// URI through onSafFlushRequest.
JNIEXPORT jstring JNICALL Java_com_recomp_host_RecompNativeBridge_nativeRegisterSaveSafLease(
    JNIEnv* env, jclass /*cls*/, jstring j_uri, jstring j_display_name, jstring j_expected_ext) {
    auto& s = rt();
    std::lock_guard<std::mutex> lk(s.mu);
    const std::string uri = jstr_to_utf8(env, j_uri);
    const std::string name = jstr_to_utf8(env, j_display_name);
    const std::string ext = jstr_to_utf8(env, j_expected_ext);
    if (uri.empty()) return env->NewStringUTF("");
    const auto entry = recomp::dialog::SafLeaseTable::instance().register_save_lease(uri, name, ext);
    s.active_saf_win_path = entry.shadow_win_path;
    LOGI("SAF save lease: id=%llu uri='%s' name='%s' win='%s'",
         static_cast<unsigned long long>(entry.lease_id), uri.c_str(),
         entry.display_name.c_str(), entry.shadow_win_path.c_str());
    return env->NewStringUTF(entry.shadow_win_path.c_str());
}

} // extern "C"

#endif // defined(__ANDROID__)
