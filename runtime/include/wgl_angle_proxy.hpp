#pragma once

#include "recomp_helpers.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace recomp::gfx {

// ============================================================================
// WP4.2: Win32 OpenGL / WGL -> Android EGL / Vulkan HLE Proxy (Appendix J.1.2)
//
// Decision D-05:
//   - AngleVulkan (default): Modern OpenGL Core / ES-compatible subset backed by
//     Android libEGL.so + libGLESv3.so (ANGLE / vendor Vulkan-GLES driver).
//   - Gl4esFixedFunction (opt-in per app manifest): Adds OpenGL 1.x/2.x fixed-
//     pipeline compatibility (glBegin/glVertex/glColor/glEnd, matrix stack).
//   - wglGetProcAddress dynamically allocates unique low-39-bit HLE stubs with
//     exact Win64 64-bit GLintptr/GLsizeiptr/pointer and XMM float marshaling.
// ============================================================================

enum class OpenGlBackendKind : uint8_t {
    AngleVulkan = 0,
    Gl4esFixedFunction = 1,
};

inline constexpr uint32_t kGlColorBufferBit = 0x00004000u;
inline constexpr uint32_t kGlArrayBuffer = 0x8892u;
inline constexpr uint32_t kGlStaticDraw = 0x88E4u;
inline constexpr uint32_t kGlTriangles = 0x0004u;
inline constexpr uint32_t kGlRgba = 0x1908u;
inline constexpr uint32_t kGlUnsignedByte = 0x1401u;
inline constexpr uint32_t kGlVendor = 0x1F00u;
inline constexpr uint32_t kGlRenderer = 0x1F01u;
inline constexpr uint32_t kGlVersion = 0x1F02u;

struct WglProxyStats {
    OpenGlBackendKind backend = OpenGlBackendKind::AngleVulkan;
    bool egl_hw_active = false;
    std::string gl_vendor;
    std::string gl_renderer;
    std::string gl_version;
    uint64_t dynamic_proc_stubs = 0;
    uint64_t buffers_uploaded = 0;
    uint64_t total_buffer_bytes = 0;
    uint64_t vaos_created = 0;
    uint64_t fixed_fn_vertices = 0;
    uint64_t swap_frames = 0;
};

bool wgl_angle_available() noexcept;
void set_opengl_backend_kind(OpenGlBackendKind kind) noexcept;
OpenGlBackendKind get_opengl_backend_kind() noexcept;
void register_wgl_opengl_hle();
WglProxyStats get_wgl_proxy_stats();

// Direct WGL HLE APIs
uint64_t hle_wglCreateContext(uint64_t hdc, uint32_t width = 256, uint32_t height = 256);
uint64_t hle_wglCreateContextAttribsARB(uint64_t hdc, uint64_t share_ctx, const int32_t* attribs);
bool hle_wglMakeCurrent(uint64_t hdc, uint64_t hglrc);
bool hle_wglDeleteContext(uint64_t hglrc);
bool hle_wglSwapBuffers(uint64_t hdc);
uint64_t hle_wglGetProcAddress(const char* proc_name);

// Direct GL helpers (shared by Win64 thunks & C++ integration tests)
void hle_glViewport(int32_t x, int32_t y, int32_t w, int32_t h);
void hle_glClearColor(float r, float g, float b, float a);
void hle_glClear(uint32_t mask);
void hle_glGenBuffers(int32_t n, uint32_t* buffers);
void hle_glBindBuffer(uint32_t target, uint32_t buffer);
void hle_glBufferData(uint32_t target, int64_t size, const void* data, uint32_t usage);
void hle_glGenVertexArrays(int32_t n, uint32_t* arrays);
void hle_glBindVertexArray(uint32_t array);
void hle_glBegin(uint32_t mode);
void hle_glColor4f(float r, float g, float b, float a);
void hle_glVertex3f(float x, float y, float z);
void hle_glEnd();
bool hle_glReadPixelsRgba8(int32_t x, int32_t y, int32_t w, int32_t h, std::vector<uint8_t>& out_rgba);
bool wgl_readback_buffer_bytes(uint32_t buf_id, std::vector<uint8_t>& out_bytes);
void wgl_reset_for_tests();

} // namespace recomp::gfx
