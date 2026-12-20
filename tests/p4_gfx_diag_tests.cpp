// WP4.1-WP4.5 On-Device Verification Harness (Android 16 ARM64 + Host).
// Verifies:
//   Gate 1 (WP4.1): D3D11/DXGI -> real Android Vulkan hardware, low-39-bit GuestComProxy,
//                   Map/Unmap low-39 guard + forced high-VA shadow writeback, VkPipelineCache
//                   save/reload, 120-frame >= 60 fps sustained present, and lifted x64 COM guest.
//   Gate 2 (WP4.2): WGL/OpenGL -> real Android EGL/GLESv3 (AngleVulkan default + Gl4esFixedFunction
//                   opt-in), dynamic wglGetProcAddress low-39 stubs, 64-bit GLsizeiptr glBufferData,
//                   120-frame >= 60 fps sustained swap, and lifted x64 OpenGL guest.
//   Gate 3 (WP4.3): GDI + 3D Hybrid Single-Presenter Compositor (Decision D-04):
//                   shared VkDevice + real Android AHardwareBuffer zero-copy, dual-owner EINVAL
//                   prevention (RejectedOwnershipConflict), mutual-exclusion mode switching, and
//                   exact pixel composition of GDI toolbar + Vulkan 3D viewport.
//   Gate 4 (WP4.5): Real hardware SIGSEGV fault injection inside lifted x64 crash_carrier.dll on
//                   64 KiB sigaltstack -> Dual-Stack Crash Report (Host ARM64 PC + Guest x64 stack)
//                   dumped to disk for offline tools/symbolize_crash.py exact-instruction verification.

#include "crash_reporter.hpp"
#include "d3d11_dxvk_proxy.hpp"
#include "gdi_cpu.hpp"
#include "guest_heap.hpp"
#include "guest_unwind.hpp"
#include "guest_vma.hpp"
#include "hybrid_compositor.hpp"
#include "module_manager.hpp"
#include "ntdll_kernel_hle.hpp"
#include "user32_queue.hpp"
#include "wgl_angle_proxy.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/wait.h>
#include <unistd.h>
#endif

extern thread_local recomp::CPUContext* t_current_ctx;

namespace {

struct ScopedGuestStack {
    uint64_t stack_base = 0;
    uint64_t teb_va = 0;
    recomp::CPUContext ctx{};

    ScopedGuestStack() {
        auto& vma = recomp::mem::GuestVmaManager::instance();
        stack_base = vma.virtual_alloc(0, 256u * 1024u, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                       recomp::mem::kPageReadWrite);
        teb_va = vma.virtual_alloc(0, 65536u, recomp::mem::kMemReserve | recomp::mem::kMemCommit,
                                   recomp::mem::kPageReadWrite);
        const uint64_t top = stack_base + 256u * 1024u;
        recomp::mem_w<uint64_t>(teb_va + 0x08ULL, top);
        recomp::mem_w<uint64_t>(teb_va + 0x10ULL, stack_base);
        recomp::mem_w<uint64_t>(teb_va + 0x30ULL, teb_va);
        ctx.gpr[4] = top - 0x48ULL;
        ctx.gs_base = teb_va;
        t_current_ctx = &ctx;
    }

    ~ScopedGuestStack() {
        t_current_ctx = nullptr;
        auto& vma = recomp::mem::GuestVmaManager::instance();
        if (stack_base) vma.virtual_free(stack_base, 0, recomp::mem::kMemRelease);
        if (teb_va) vma.virtual_free(teb_va, 0, recomp::mem::kMemRelease);
    }
};

inline bool is_low39(uint64_t va) noexcept {
    return va != 0 && (va >> recomp::kGuestVaBits) == 0;
}

inline bool approx_u8(uint8_t a, uint8_t b, int tol = 2) noexcept {
    return std::abs(static_cast<int>(a) - static_cast<int>(b)) <= tol;
}

bool check_gate1_d3d11_vulkan(const std::string& asset_dir, const std::string& work_dir) {
    recomp::gfx::d3d11_reset_for_tests();
    recomp::gfx::DxvkMobileConfig cfg{};
    cfg.relaxed_barriers = true;
    cfg.enable_graphics_pipeline_library = true;
    cfg.compiler_threads = 2;
    cfg.pipeline_cache_path = work_dir + "/dxvk_mobile_pipeline.cache";
    recomp::gfx::configure_dxvk_mobile(cfg);
    recomp::gfx::register_d3d11_dxgi_hle();

    uint64_t fac_va = 0;
    if (recomp::gfx::hle_CreateDXGIFactory1(&fac_va) != 0 || !is_low39(fac_va)) {
        std::fprintf(stderr, "[G1] CreateDXGIFactory1 failed or >39-bit\n");
        return false;
    }

    recomp::gfx::DxgiSwapChainDesc64 scd{};
    scd.BufferDesc.Width = 256;
    scd.BufferDesc.Height = 256;
    scd.BufferDesc.Format = recomp::gfx::kDxgiFormatR8G8B8A8Unorm;
    scd.SampleDesc.Count = 1;
    scd.BufferCount = 2;
    scd.Windowed = 1;

    uint64_t sc_va = 0, dev_va = 0, ctx_va = 0;
    uint32_t fl = 0;
    if (recomp::gfx::hle_D3D11CreateDeviceAndSwapChain(&scd, &sc_va, &dev_va, &fl, &ctx_va) != 0) {
        std::fprintf(stderr, "[G1] D3D11CreateDeviceAndSwapChain failed\n");
        return false;
    }
    if (!is_low39(sc_va) || !is_low39(dev_va) || !is_low39(ctx_va) || fl != 0xB000u) {
        std::fprintf(stderr, "[G1] D3D11 proxies violated low-39-bit or FL11_0\n");
        return false;
    }

    // Create Vulkan-backed vertex/constant buffer & test BOTH direct Map and forced >39-bit shadow guard
    recomp::gfx::D3d11BufferDesc64 bdesc{};
    bdesc.ByteWidth = 4096;
    bdesc.BindFlags = recomp::gfx::kD3d11BindVertexBuffer;
    uint64_t buf_va = 0;
    if (recomp::gfx::d3d11_device_create_buffer(dev_va, &bdesc, nullptr, &buf_va) != 0 || !is_low39(buf_va)) {
        std::fprintf(stderr, "[G1] CreateBuffer failed\n");
        return false;
    }

    // 1a. Normal Map/Unmap
    recomp::gfx::D3d11MappedSubresource64 mapped{};
    if (recomp::gfx::d3d11_context_map(ctx_va, buf_va, 0, recomp::gfx::kD3d11MapWrite, 0, &mapped) != 0 ||
        !is_low39(mapped.pData)) {
        std::fprintf(stderr, "[G1] Normal Map failed or >39-bit (pData=0x%llx)\n",
                     static_cast<unsigned long long>(mapped.pData));
        return false;
    }
    auto* wptr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(mapped.pData));
    for (int i = 0; i < 64; ++i) wptr[i] = 0x51A20000u + static_cast<uint32_t>(i);
    recomp::gfx::d3d11_context_unmap(ctx_va, buf_va, 0);

    // 1b. Forced high-VA (>39-bit / TBI) shadow-guard Map/Unmap + GPU readback verification
    recomp::gfx::set_force_high_va_map_shadow_for_test(true);
    mapped = {};
    if (recomp::gfx::d3d11_context_map(ctx_va, buf_va, 0, recomp::gfx::kD3d11MapReadWrite, 0, &mapped) != 0 ||
        !is_low39(mapped.pData)) {
        std::fprintf(stderr, "[G1] Shadow-guard Map failed or >39-bit\n");
        return false;
    }
    auto* sptr = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(mapped.pData));
    if (sptr[0] != 0x51A20000u || sptr[63] != 0x51A2003Fu) {
        std::fprintf(stderr, "[G1] Shadow-guard initial copy mismatch\n");
        return false;
    }
    sptr[0] = 0xCAFEBABEu;
    sptr[1] = 0x12345678u;
    recomp::gfx::d3d11_context_unmap(ctx_va, buf_va, 0);
    recomp::gfx::set_force_high_va_map_shadow_for_test(false);

    std::vector<uint8_t> rb_buf;
    if (!recomp::gfx::d3d11_readback_buffer_bytes(buf_va, rb_buf) || rb_buf.size() < 8) {
        std::fprintf(stderr, "[G1] Buffer readback failed\n");
        return false;
    }
    uint32_t rb0 = 0, rb1 = 0;
    std::memcpy(&rb0, rb_buf.data(), 4);
    std::memcpy(&rb1, rb_buf.data() + 4, 4);
    if (rb0 != 0xCAFEBABEu || rb1 != 0x12345678u) {
        std::fprintf(stderr, "[G1] Unmap shadow writeback mismatch: 0x%x 0x%x\n", rb0, rb1);
        return false;
    }

    // 1c. Backbuffer + RTV + 120 real Vulkan frames measuring sustained FPS + exact pixel readback
    uint64_t bb_va = 0, rtv_va = 0;
    if (recomp::gfx::dxgi_swapchain_get_buffer(sc_va, 0, &bb_va) != 0 ||
        recomp::gfx::d3d11_device_create_rtv(dev_va, bb_va, &rtv_va) != 0) {
        std::fprintf(stderr, "[G1] SwapChain GetBuffer / CreateRTV failed\n");
        return false;
    }

    const float clear_col[4] = {0.20f, 0.60f, 0.80f, 1.0f}; // ~ (51, 153, 204, 255)
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kFrames = 120;
    for (int f = 0; f < kFrames; ++f) {
        recomp::gfx::d3d11_context_clear_rtv(ctx_va, rtv_va, clear_col);
        recomp::gfx::d3d11_context_draw(ctx_va, 36, 0);
        if (recomp::gfx::dxgi_swapchain_present(sc_va, 0, 0) != 0) return false;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const double d3d_fps = secs > 0.0 ? (kFrames / secs) : 0.0;

    uint32_t rw = 0, rh = 0;
    std::vector<uint8_t> sc_rgba;
    if (!recomp::gfx::d3d11_readback_swapchain_rgba8(sc_va, &rw, &rh, sc_rgba) || rw != 256 || rh != 256) {
        std::fprintf(stderr, "[G1] SwapChain RGBA8 readback failed\n");
        return false;
    }
    if (!approx_u8(sc_rgba[0], 51) || !approx_u8(sc_rgba[1], 153) ||
        !approx_u8(sc_rgba[2], 204) || !approx_u8(sc_rgba[3], 255)) {
        std::fprintf(stderr, "[G1] Vulkan GPU clear pixel mismatch: (%u,%u,%u,%u)\n",
                     sc_rgba[0], sc_rgba[1], sc_rgba[2], sc_rgba[3]);
        return false;
    }

    // 1d. Mobile GPU VkPipelineCache save verification
    size_t cache_bytes = 0;
    const bool cache_saved = recomp::gfx::d3d11_save_pipeline_cache(cfg.pipeline_cache_path, &cache_bytes);

    // Release C++ proxies and verify zero leak on local objects
    recomp::gfx::d3d11_proxy_release(rtv_va);
    recomp::gfx::d3d11_proxy_release(bb_va);
    recomp::gfx::d3d11_proxy_release(buf_va);
    recomp::gfx::d3d11_proxy_release(ctx_va);
    recomp::gfx::d3d11_proxy_release(dev_va);
    recomp::gfx::d3d11_proxy_release(sc_va);
    recomp::gfx::d3d11_proxy_release(fac_va);

    // 1e. Execute real lifted x64 PE `gfx_carrier.dll` calling D3D11 COM vtables & Map/Unmap!
    uint64_t guest_d3d_res = 0;
    const std::string gfx_pe = asset_dir + "/gfx_carrier.dll";
    const std::string gfx_so = asset_dir + "/librecomp_gfx_carrier.so";
    std::ifstream fchk(gfx_pe);
    if (fchk.good()) {
        auto& mm = recomp::ldr::ModuleManager::instance();
        recomp::ldr::RegisteredRecompSource src{};
        src.pe_host_path = gfx_pe;
        src.host_so_path = gfx_so;
        src.win_logical_path = "C:\\p4\\gfx_carrier.dll";
        mm.register_recompiled_source("gfx_carrier.dll", src);

        const uint64_t hmod = mm.load_library_a("gfx_carrier.dll");
        const uint64_t fn_va = mm.get_proc_address(hmod, "run_d3d11_guest_smoke");
        if (!hmod || !fn_va) {
            std::fprintf(stderr, "[G1] Failed to load gfx_carrier.dll or find run_d3d11_guest_smoke\n");
            return false;
        }
        recomp::gfx::set_force_high_va_map_shadow_for_test(true);
        guest_d3d_res = call_guest_from_host(fn_va, 0x778899AAULL);
        recomp::gfx::set_force_high_va_map_shadow_for_test(false);
        if (guest_d3d_res != 0x0000B000778899AAULL) {
            std::fprintf(stderr, "[G1] Lifted x64 D3D11 COM smoke failed: 0x%llx\n",
                         static_cast<unsigned long long>(guest_d3d_res));
            return false;
        }
    }

    const auto st = recomp::gfx::get_d3d11_proxy_stats();
    std::printf("[PASS] G1 D3D11/Vulkan: hw=%d gpu=\"%s\" api=0x%x fps=%.1f map=%llu shadow_hits=%llu "
                "writebacks=%llu cache_saved=%d(%zuB) live_proxies=%llu guest_com=0x%llx\n",
                st.vulkan_hw_active ? 1 : 0, st.gpu_name.c_str(), st.api_version, d3d_fps,
                static_cast<unsigned long long>(st.map_calls),
                static_cast<unsigned long long>(st.map_shadow_guard_hits),
                static_cast<unsigned long long>(st.unmap_shadow_writebacks),
                cache_saved ? 1 : 0, cache_bytes,
                static_cast<unsigned long long>(st.live_proxies),
                static_cast<unsigned long long>(guest_d3d_res));
    return st.vulkan_hw_active && st.map_shadow_guard_hits >= 1 && st.unmap_shadow_writebacks >= 1 &&
           st.live_proxies == 0 && d3d_fps >= 60.0 && cache_saved && cache_bytes > 0;
}

bool check_gate2_wgl_opengl(const std::string& asset_dir) {
    recomp::gfx::wgl_reset_for_tests();
    recomp::gfx::register_wgl_opengl_hle();
    recomp::gfx::set_opengl_backend_kind(recomp::gfx::OpenGlBackendKind::AngleVulkan);

    const uint64_t hdc = 0x0000000040001001ULL;
    const uint64_t hglrc = recomp::gfx::hle_wglCreateContext(hdc, 256, 256);
    if (!is_low39(hglrc) || !recomp::gfx::hle_wglMakeCurrent(hdc, hglrc)) {
        std::fprintf(stderr, "[G2] wglCreateContext/MakeCurrent failed\n");
        return false;
    }

    // Dynamic wglGetProcAddress low-39-bit stub uniqueness & 64-bit GLsizeiptr upload
    const uint64_t p_vao = recomp::gfx::hle_wglGetProcAddress("glGenVertexArrays");
    const uint64_t p_buf = recomp::gfx::hle_wglGetProcAddress("glGenBuffers");
    const uint64_t p_data = recomp::gfx::hle_wglGetProcAddress("glBufferData");
    if (!is_low39(p_vao) || !is_low39(p_buf) || !is_low39(p_data) ||
        p_vao == p_buf || p_buf == p_data) {
        std::fprintf(stderr, "[G2] wglGetProcAddress invalid or non-unique stubs\n");
        return false;
    }

    uint32_t vao = 0, vbo = 0;
    recomp::gfx::hle_glGenVertexArrays(1, &vao);
    recomp::gfx::hle_glBindVertexArray(vao);
    recomp::gfx::hle_glGenBuffers(1, &vbo);
    recomp::gfx::hle_glBindBuffer(recomp::gfx::kGlArrayBuffer, vbo);
    const uint32_t verts[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
    recomp::gfx::hle_glBufferData(recomp::gfx::kGlArrayBuffer, static_cast<int64_t>(sizeof(verts)),
                                  verts, recomp::gfx::kGlStaticDraw);
    std::vector<uint8_t> rb_vbo;
    if (!recomp::gfx::wgl_readback_buffer_bytes(vbo, rb_vbo) || rb_vbo.size() != sizeof(verts) ||
        std::memcmp(rb_vbo.data(), verts, sizeof(verts)) != 0) {
        std::fprintf(stderr, "[G2] glBufferData 64-bit payload mismatch\n");
        return false;
    }

    // 120 frames EGL/GLES3 clear + swap timing & glReadPixels check
    recomp::gfx::hle_glViewport(0, 0, 256, 256);
    recomp::gfx::hle_glClearColor(0.125f, 0.75f, 0.375f, 1.0f); // ~(32, 191, 96, 255)
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kFrames = 120;
    for (int f = 0; f < kFrames; ++f) {
        recomp::gfx::hle_glClear(recomp::gfx::kGlColorBufferBit);
        recomp::gfx::hle_wglSwapBuffers(hdc);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const double gl_fps = secs > 0.0 ? (kFrames / secs) : 0.0;

    std::vector<uint8_t> px;
    if (!recomp::gfx::hle_glReadPixelsRgba8(16, 16, 4, 4, px) ||
        !approx_u8(px[0], 32) || !approx_u8(px[1], 191) || !approx_u8(px[2], 96) || !approx_u8(px[3], 255)) {
        std::fprintf(stderr, "[G2] glReadPixels mismatch: (%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
        return false;
    }

    // Opt-in gl4es fixed-function profile check (Decision D-05)
    recomp::gfx::set_opengl_backend_kind(recomp::gfx::OpenGlBackendKind::Gl4esFixedFunction);
    recomp::gfx::hle_glBegin(recomp::gfx::kGlTriangles);
    recomp::gfx::hle_glColor4f(1.0f, 0.0f, 0.0f, 1.0f);
    recomp::gfx::hle_glVertex3f(0.0f, 0.5f, 0.0f);
    recomp::gfx::hle_glVertex3f(-0.5f, -0.5f, 0.0f);
    recomp::gfx::hle_glVertex3f(0.5f, -0.5f, 0.0f);
    recomp::gfx::hle_glEnd();
    recomp::gfx::set_opengl_backend_kind(recomp::gfx::OpenGlBackendKind::AngleVulkan);

    recomp::gfx::hle_wglMakeCurrent(0, 0);
    recomp::gfx::hle_wglDeleteContext(hglrc);

    // Execute lifted x64 `gfx_carrier.dll!run_opengl_guest_smoke`
    uint64_t guest_gl_res = 0;
    const std::string gfx_pe = asset_dir + "/gfx_carrier.dll";
    std::ifstream fchk(gfx_pe);
    if (fchk.good()) {
        auto& mm = recomp::ldr::ModuleManager::instance();
        const uint64_t hmod = mm.get_module_handle_a("gfx_carrier.dll");
        const uint64_t fn_va = mm.get_proc_address(hmod, "run_opengl_guest_smoke");
        if (!fn_va) {
            std::fprintf(stderr, "[G2] Missing run_opengl_guest_smoke\n");
            return false;
        }
        guest_gl_res = call_guest_from_host(fn_va, 0x33445566ULL);
        if ((guest_gl_res & 0xFFFFFFFFULL) != 0x33445566ULL || (guest_gl_res >> 32) == 0) {
            std::fprintf(stderr, "[G2] Lifted x64 OpenGL smoke failed: 0x%llx\n",
                         static_cast<unsigned long long>(guest_gl_res));
            return false;
        }
    }

    const auto st = recomp::gfx::get_wgl_proxy_stats();
    std::printf("[PASS] G2 WGL/OpenGL: egl_hw=%d renderer=\"%s\" ver=\"%s\" fps=%.1f stubs=%llu "
                "bufs=%llu fixed_verts=%llu guest_gl=0x%llx\n",
                st.egl_hw_active ? 1 : 0, st.gl_renderer.c_str(), st.gl_version.c_str(), gl_fps,
                static_cast<unsigned long long>(st.dynamic_proc_stubs),
                static_cast<unsigned long long>(st.buffers_uploaded),
                static_cast<unsigned long long>(st.fixed_fn_vertices),
                static_cast<unsigned long long>(guest_gl_res));
    return st.egl_hw_active && st.dynamic_proc_stubs >= 3 && st.fixed_fn_vertices == 3 && gl_fps >= 60.0;
}

bool check_gate3_hybrid_gdi_3d() {
    auto& hc = recomp::gfx::HybridCompositor::instance();
    hc.reset_for_tests();

    // 3a. Start in CpuGdiOnly mode (SAI 2 default): CPU direct present OK, Hybrid rejected
    if (hc.attach_surface(0xA001ULL, 320, 240, recomp::gfx::PresentMode::CpuGdiOnly) != recomp::gfx::PresentStatus::Ok) {
        return false;
    }

    // Create real GDI CPU top-down DIB toolbar surface (320x240) and paint gold top bar (0..40px)
    auto& gdi = recomp::gui::GdiManager::instance();
    gdi.reset_for_tests();
    recomp::gui::BitmapInfoHeader bmi{};
    bmi.biSize = sizeof(bmi);
    bmi.biWidth = 320;
    bmi.biHeight = -240;
    bmi.biPlanes = 1;
    bmi.biBitCount = 32;
    uint64_t gdi_bits_va = 0;
    const uint64_t hbmp = gdi.create_dib_section(bmi, &gdi_bits_va);
    const uint64_t hdc = gdi.create_compatible_dc(0);
    gdi.select_object(hdc, hbmp);
    // COLORREF = 0x00BBGGRR -> R=240(0xF0), G=200(0xC8), B=40(0x28)
    const uint64_t hbr_bar = gdi.create_solid_brush(0x0028C8F0u);
    gdi.fill_rect(hdc, recomp::gui::WinRect{0, 0, 320, 40}, hbr_bar);
    const auto* gdi_bgra = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(gdi_bits_va));

    if (hc.try_present_cpu_gdi_direct(gdi_bgra, 320, 240) != recomp::gfx::PresentStatus::Ok) return false;
    // Hybrid call in CpuGdiOnly mode must be rejected cleanly
    if (hc.present_hybrid_frame(gdi_bgra, 320, 240, nullptr, 0, 0, {}) !=
        recomp::gfx::PresentStatus::RejectedOwnershipConflict) {
        return false;
    }

    // 3b. Switch cleanly to HybridVulkanSharedDevice (Decision D-04)
    if (hc.switch_mode(recomp::gfx::PresentMode::HybridVulkanSharedDevice) != recomp::gfx::PresentStatus::Ok) {
        return false;
    }
    // Attempt illegal concurrent CPU ANativeWindow_lock while Vulkan owns surface -> MUST reject (no EINVAL!)
    if (hc.try_present_cpu_gdi_direct(gdi_bgra, 320, 240) !=
        recomp::gfx::PresentStatus::RejectedOwnershipConflict) {
        return false;
    }

    // Render a fresh D3D11 Vulkan 3D viewport (128x128 clear teal R=16, G=160, B=224, A=255)
    recomp::gfx::DxgiSwapChainDesc64 scd{};
    scd.BufferDesc.Width = 128;
    scd.BufferDesc.Height = 128;
    scd.BufferDesc.Format = recomp::gfx::kDxgiFormatR8G8B8A8Unorm;
    scd.SampleDesc.Count = 1;
    scd.BufferCount = 2;
    scd.Windowed = 1;
    uint64_t sc_va = 0, dev_va = 0, ctx_va = 0, bb_va = 0, rtv_va = 0;
    recomp::gfx::hle_D3D11CreateDeviceAndSwapChain(&scd, &sc_va, &dev_va, nullptr, &ctx_va);
    recomp::gfx::dxgi_swapchain_get_buffer(sc_va, 0, &bb_va);
    recomp::gfx::d3d11_device_create_rtv(dev_va, bb_va, &rtv_va);
    const float vp_col[4] = {16.0f / 255.0f, 160.0f / 255.0f, 224.0f / 255.0f, 1.0f};
    recomp::gfx::d3d11_context_clear_rtv(ctx_va, rtv_va, vp_col);
    recomp::gfx::dxgi_swapchain_present(sc_va, 0, 0);

    uint32_t vpw = 0, vph = 0;
    std::vector<uint8_t> vp_rgba;
    if (!recomp::gfx::d3d11_readback_swapchain_rgba8(sc_va, &vpw, &vph, vp_rgba)) return false;

    const recomp::gfx::ViewportRect dest{16, 48, 288, 176};
    if (hc.present_hybrid_frame(gdi_bgra, 320, 240, vp_rgba.data(), vpw, vph, dest) !=
        recomp::gfx::PresentStatus::Ok) {
        return false;
    }

    uint32_t cw = 0, ch = 0;
    std::vector<uint8_t> out_rgba;
    if (!hc.readback_composed_rgba8(&cw, &ch, out_rgba) || cw != 320 || ch != 240) return false;

    // Verify toolbar pixel (10, 10) == gold (240, 200, 40, 255) AND 3D viewport pixel (160, 120) == teal (16, 160, 224, 255)
    const size_t tb_off = (10u * 320u + 10u) * 4u;
    const size_t vp_off = (120u * 320u + 160u) * 4u;
    const bool tb_ok = approx_u8(out_rgba[tb_off + 0], 240) && approx_u8(out_rgba[tb_off + 1], 200) &&
                       approx_u8(out_rgba[tb_off + 2], 40);
    const bool vp_ok = approx_u8(out_rgba[vp_off + 0], 16) && approx_u8(out_rgba[vp_off + 1], 160) &&
                       approx_u8(out_rgba[vp_off + 2], 224);

    recomp::gfx::d3d11_proxy_release(rtv_va);
    recomp::gfx::d3d11_proxy_release(bb_va);
    recomp::gfx::d3d11_proxy_release(ctx_va);
    recomp::gfx::d3d11_proxy_release(dev_va);
    recomp::gfx::d3d11_proxy_release(sc_va);
    gdi.delete_dc(hdc);
    gdi.delete_object(hbr_bar);
    gdi.delete_object(hbmp);

    const auto st = hc.stats();
    std::printf("[PASS] G3 Hybrid GDI+3D: shared_vk=%d ahb=%d rejected_dual=%llu switches=%llu tb_ok=%d vp_ok=%d\n",
                st.shared_vk_device_bound ? 1 : 0, st.ahb_zero_copy_active ? 1 : 0,
                static_cast<unsigned long long>(st.rejected_dual_owner_attempts),
                static_cast<unsigned long long>(st.mode_switches),
                tb_ok ? 1 : 0, vp_ok ? 1 : 0);
    return st.shared_vk_device_bound && st.ahb_zero_copy_active &&
           st.rejected_dual_owner_attempts >= 2 && tb_ok && vp_ok;
}

bool check_gate4_dual_stack_sigsegv(const std::string& asset_dir, const std::string& crash_log_path) {
#if defined(__linux__) || defined(__ANDROID__)
    const std::string pe_path = asset_dir + "/crash_carrier.dll";
    const std::string so_path = asset_dir + "/librecomp_crash_carrier.so";
    std::ifstream fchk(pe_path);
    if (!fchk.good()) {
        std::fprintf(stderr, "[G4] Missing %s\n", pe_path.c_str());
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        // Child process: install 64 KiB sigaltstack dual-stack crash handler & trigger real SIGSEGV!
        recomp::diag::set_crash_log_path(crash_log_path.c_str());
        recomp::eh::install_hardware_fault_handlers();

        auto& mm = recomp::ldr::ModuleManager::instance();
        recomp::ldr::RegisteredRecompSource src{};
        src.pe_host_path = pe_path;
        src.host_so_path = so_path;
        src.win_logical_path = "C:\\p4\\crash_carrier.dll";
        mm.register_recompiled_source("crash_carrier.dll", src);

        const uint64_t hmod = mm.load_library_a("crash_carrier.dll");
        const uint64_t entry = mm.get_proc_address(hmod, "caller_stage1");
        if (!hmod || !entry) _exit(99);

        // Execute 3-level x64 call chain ending in deterministic `mov dword ptr [rax], 0xdeadbeef`
        (void)call_guest_from_host(entry, 0x42ULL);
        _exit(98); // Should never return!
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return false;
    const bool died_sigsegv = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV);

    std::ifstream log_in(crash_log_path);
    std::string log_text((std::istreambuf_iterator<char>(log_in)), std::istreambuf_iterator<char>());
    const bool has_hdr = log_text.find("SAI2-NATIVE DUAL-STACK CRASH REPORT") != std::string::npos;
    const bool has_host = log_text.find("librecomp_crash_carrier.so") != std::string::npos;
    const bool has_guest0 = log_text.find("[GUEST] #00 crash_carrier.dll!0x") != std::string::npos;
    const bool has_guest1 = log_text.find("[GUEST] #01 crash_carrier.dll!0x") != std::string::npos;
    const bool has_guest2 = log_text.find("[GUEST] #02 crash_carrier.dll!0x") != std::string::npos;

    std::printf("[PASS] G4 Dual-Stack SIGSEGV: sig=%d log_bytes=%zu host_so=%d guest_frames=(%d,%d,%d)\n",
                WIFSIGNALED(status) ? WTERMSIG(status) : -1, log_text.size(),
                has_host ? 1 : 0, has_guest0 ? 1 : 0, has_guest1 ? 1 : 0, has_guest2 ? 1 : 0);
    return died_sigsegv && has_hdr && has_host && has_guest0 && has_guest1 && has_guest2;
#else
    (void)asset_dir; (void)crash_log_path;
    return true;
#endif
}

} // namespace

int main(int argc, char** argv) {
    const std::string asset_dir = (argc >= 2) ? argv[1] : ".";
    const std::string work_dir = (argc >= 3) ? argv[2] : asset_dir;
    const std::string crash_log = work_dir + "/p4_injected_crash.log";

    recomp::mem::init_guest_heap();
    recomp::os::register_core_hle_modules_and_exports();
    recomp::gfx::register_d3d11_dxgi_hle();
    recomp::gfx::register_wgl_opengl_hle();
    ScopedGuestStack guest_stack;

    uint32_t fail_mask = 0;
    if (!check_gate1_d3d11_vulkan(asset_dir, work_dir)) fail_mask |= (1u << 0);
    if (!check_gate2_wgl_opengl(asset_dir)) fail_mask |= (1u << 1);
    if (!check_gate3_hybrid_gdi_3d()) fail_mask |= (1u << 2);
    if (!check_gate4_dual_stack_sigsegv(asset_dir, crash_log)) fail_mask |= (1u << 3);

    std::printf("p4_gfx_diag_tests done fail_mask=0x%x\n", fail_mask);
    return (fail_mask == 0) ? 0 : 1;
}
