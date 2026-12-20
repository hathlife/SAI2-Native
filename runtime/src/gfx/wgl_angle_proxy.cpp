// WP4.2: Win32 OpenGL / WGL -> Android EGL / Vulkan HLE Proxy (Appendix J.1.2).
// Dynamically loads Android libEGL.so + libGLESv3.so (zero static link cost for non-GL apps),
// supports app-manifest backend selection (AngleVulkan vs opt-in Gl4esFixedFunction),
// and dynamically allocates unique low-39-bit HLE stubs for wglGetProcAddress().

#include "wgl_angle_proxy.hpp"
#include "guest_heap.hpp"
#include "module_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#endif

#if defined(__has_include)
#if __has_include(<EGL/egl.h>) && __has_include(<GLES3/gl3.h>)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#define RECOMP_HAS_EGL_GLES3 1
#endif
#endif

namespace recomp::gfx {

namespace {

inline bool is_low39_va(uint64_t va) noexcept {
    return va != 0 && (va >> kGuestVaBits) == 0;
}

inline uint8_t f2u8(float v) noexcept {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

inline float xmm_f32(const CPUContext* ctx, int idx) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &ctx->xmm[idx], sizeof(float));
    return f;
}

inline uint64_t stack_arg(const CPUContext* ctx, uint32_t idx_from_0) noexcept {
    return recomp::mem_r<uint64_t>(ctx->gpr[4] + 8ULL + static_cast<uint64_t>(idx_from_0) * 8ULL);
}

#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
struct EglGlApi {
    void* lib_egl = nullptr;
    void* lib_gles = nullptr;
    bool loaded = false;

    using PfnEglGetDisplay = EGLDisplay (*)(EGLNativeDisplayType);
    using PfnEglInitialize = EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*);
    using PfnEglChooseConfig = EGLBoolean (*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
    using PfnEglCreatePbufferSurface = EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint*);
    using PfnEglCreateContext = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
    using PfnEglMakeCurrent = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    using PfnEglSwapBuffers = EGLBoolean (*)(EGLDisplay, EGLSurface);
    using PfnEglDestroySurface = EGLBoolean (*)(EGLDisplay, EGLSurface);
    using PfnEglDestroyContext = EGLBoolean (*)(EGLDisplay, EGLContext);

    PfnEglGetDisplay eglGetDisplay = nullptr;
    PfnEglInitialize eglInitialize = nullptr;
    PfnEglChooseConfig eglChooseConfig = nullptr;
    PfnEglCreatePbufferSurface eglCreatePbufferSurface = nullptr;
    PfnEglCreateContext eglCreateContext = nullptr;
    PfnEglMakeCurrent eglMakeCurrent = nullptr;
    PfnEglSwapBuffers eglSwapBuffers = nullptr;
    PfnEglDestroySurface eglDestroySurface = nullptr;
    PfnEglDestroyContext eglDestroyContext = nullptr;

    using PfnGlViewport = void (*)(GLint, GLint, GLsizei, GLsizei);
    using PfnGlClearColor = void (*)(GLfloat, GLfloat, GLfloat, GLfloat);
    using PfnGlClear = void (*)(GLbitfield);
    using PfnGlGenBuffers = void (*)(GLsizei, GLuint*);
    using PfnGlBindBuffer = void (*)(GLenum, GLuint);
    using PfnGlBufferData = void (*)(GLenum, GLsizeiptr, const void*, GLenum);
    using PfnGlGenVertexArrays = void (*)(GLsizei, GLuint*);
    using PfnGlBindVertexArray = void (*)(GLuint);
    using PfnGlReadPixels = void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
    using PfnGlFinish = void (*)();
    using PfnGlGetString = const GLubyte* (*)(GLenum);
    using PfnGlGetError = GLenum (*)();

    PfnGlViewport glViewport = nullptr;
    PfnGlClearColor glClearColor = nullptr;
    PfnGlClear glClear = nullptr;
    PfnGlGenBuffers glGenBuffers = nullptr;
    PfnGlBindBuffer glBindBuffer = nullptr;
    PfnGlBufferData glBufferData = nullptr;
    PfnGlGenVertexArrays glGenVertexArrays = nullptr;
    PfnGlBindVertexArray glBindVertexArray = nullptr;
    PfnGlReadPixels glReadPixels = nullptr;
    PfnGlFinish glFinish = nullptr;
    PfnGlGetString glGetString = nullptr;
    PfnGlGetError glGetError = nullptr;

    bool init() {
        if (loaded) return (eglGetDisplay != nullptr && glClear != nullptr);
        loaded = true;
        lib_egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
        lib_gles = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib_egl || !lib_gles) return false;

        auto load = [](void* h, auto& dst, const char* sym) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(dlsym(h, sym));
            return dst != nullptr;
        };
        const bool ok =
            load(lib_egl, eglGetDisplay, "eglGetDisplay") &&
            load(lib_egl, eglInitialize, "eglInitialize") &&
            load(lib_egl, eglChooseConfig, "eglChooseConfig") &&
            load(lib_egl, eglCreatePbufferSurface, "eglCreatePbufferSurface") &&
            load(lib_egl, eglCreateContext, "eglCreateContext") &&
            load(lib_egl, eglMakeCurrent, "eglMakeCurrent") &&
            load(lib_egl, eglSwapBuffers, "eglSwapBuffers") &&
            load(lib_egl, eglDestroySurface, "eglDestroySurface") &&
            load(lib_egl, eglDestroyContext, "eglDestroyContext") &&
            load(lib_gles, glViewport, "glViewport") &&
            load(lib_gles, glClearColor, "glClearColor") &&
            load(lib_gles, glClear, "glClear") &&
            load(lib_gles, glGenBuffers, "glGenBuffers") &&
            load(lib_gles, glBindBuffer, "glBindBuffer") &&
            load(lib_gles, glBufferData, "glBufferData") &&
            load(lib_gles, glGenVertexArrays, "glGenVertexArrays") &&
            load(lib_gles, glBindVertexArray, "glBindVertexArray") &&
            load(lib_gles, glReadPixels, "glReadPixels") &&
            load(lib_gles, glFinish, "glFinish") &&
            load(lib_gles, glGetString, "glGetString") &&
            load(lib_gles, glGetError, "glGetError");
        if (!ok) {
            eglGetDisplay = nullptr;
            glClear = nullptr;
        }
        return ok;
    }
};
#endif

struct WglContextObj {
    uint64_t hglrc = 0;
    uint64_t hdc = 0;
    uint32_t width = 256;
    uint32_t height = 256;
    bool egl_backed = false;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
#endif
    float clear_rgba[4] = {0, 0, 0, 1};
    std::vector<uint8_t> fallback_rgba;
    uint32_t bound_array_buffer = 0;
    uint32_t bound_vao = 0;
    std::unordered_map<uint32_t, std::vector<uint8_t>> buffer_mirrors;
    uint32_t next_sw_buf = 1;
    uint32_t next_sw_vao = 1;
    // Fixed-function (gl4es compatibility) state
    bool in_begin = false;
    uint32_t begin_mode = 0;
    float cur_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint64_t fixed_fn_vertex_count = 0;
};

struct WglState {
    std::mutex mu;
    OpenGlBackendKind backend = OpenGlBackendKind::AngleVulkan;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    EglGlApi api{};
#endif
    bool egl_hw_active = false;
    std::string gl_vendor;
    std::string gl_renderer;
    std::string gl_version;

    uint64_t next_hglrc = 0x0000000051000001ULL; // Low-39-bit synthetic handle
    uint64_t current_hglrc = 0;
    std::unordered_map<uint64_t, std::unique_ptr<WglContextObj>> contexts;
    std::unordered_map<std::string, uint64_t> proc_stubs;

    uint64_t buffers_uploaded = 0;
    uint64_t total_buffer_bytes = 0;
    uint64_t vaos_created = 0;
    uint64_t fixed_fn_vertices = 0;
    uint64_t swap_frames = 0;
    uint64_t guest_vendor_va = 0;
    uint64_t guest_renderer_va = 0;
    uint64_t guest_version_va = 0;
};

WglState& wgl_state() {
    static WglState s;
    return s;
}

uint64_t intern_guest_cstr(const std::string& s, uint64_t& slot) {
    if (slot != 0) return slot;
    auto* p = static_cast<char*>(recomp::mem::hle_malloc(s.size() + 1));
    if (!p) return 0;
    std::memcpy(p, s.c_str(), s.size() + 1);
    slot = reinterpret_cast<uintptr_t>(p);
    return slot;
}

// ============================================================================
// Win64 HLE Thunks for WGL + OpenGL (dynamic wglGetProcAddress & static IAT)
// ============================================================================
void thunk_wgl_create_context(CPUContext* ctx) { ctx->gpr[0] = hle_wglCreateContext(ctx->gpr[1]); }
void thunk_wgl_create_context_attribs(CPUContext* ctx) {
    ctx->gpr[0] = hle_wglCreateContextAttribsARB(
        ctx->gpr[1], ctx->gpr[2], reinterpret_cast<const int32_t*>(static_cast<uintptr_t>(ctx->gpr[8])));
}
void thunk_wgl_make_current(CPUContext* ctx) { ctx->gpr[0] = hle_wglMakeCurrent(ctx->gpr[1], ctx->gpr[2]) ? 1ULL : 0ULL; }
void thunk_wgl_delete_context(CPUContext* ctx) { ctx->gpr[0] = hle_wglDeleteContext(ctx->gpr[1]) ? 1ULL : 0ULL; }
void thunk_wgl_swap_buffers(CPUContext* ctx) { ctx->gpr[0] = hle_wglSwapBuffers(ctx->gpr[1]) ? 1ULL : 0ULL; }
void thunk_wgl_get_proc_address(CPUContext* ctx) {
    const auto* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(ctx->gpr[1]));
    ctx->gpr[0] = hle_wglGetProcAddress(name);
}
void thunk_gdi_choose_pixel_format(CPUContext* ctx) { ctx->gpr[0] = 1ULL; }
void thunk_gdi_set_pixel_format(CPUContext* ctx) { ctx->gpr[0] = 1ULL; }

void thunk_gl_viewport(CPUContext* ctx) {
    hle_glViewport(static_cast<int32_t>(ctx->gpr[1]), static_cast<int32_t>(ctx->gpr[2]),
                   static_cast<int32_t>(ctx->gpr[8]), static_cast<int32_t>(ctx->gpr[9]));
}
void thunk_gl_clear_color(CPUContext* ctx) {
    hle_glClearColor(xmm_f32(ctx, 0), xmm_f32(ctx, 1), xmm_f32(ctx, 2), xmm_f32(ctx, 3));
}
void thunk_gl_clear(CPUContext* ctx) { hle_glClear(static_cast<uint32_t>(ctx->gpr[1])); }
void thunk_gl_gen_buffers(CPUContext* ctx) {
    hle_glGenBuffers(static_cast<int32_t>(ctx->gpr[1]),
                     reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ctx->gpr[2])));
}
void thunk_gl_bind_buffer(CPUContext* ctx) {
    hle_glBindBuffer(static_cast<uint32_t>(ctx->gpr[1]), static_cast<uint32_t>(ctx->gpr[2]));
}
void thunk_gl_buffer_data(CPUContext* ctx) {
    // glBufferData(GLenum target=rcx, GLsizeiptr size=rdx (64-bit!), const void* data=r8 (64-bit!), GLenum usage=r9)
    hle_glBufferData(static_cast<uint32_t>(ctx->gpr[1]), static_cast<int64_t>(ctx->gpr[2]),
                     reinterpret_cast<const void*>(static_cast<uintptr_t>(ctx->gpr[8])),
                     static_cast<uint32_t>(ctx->gpr[9]));
}
void thunk_gl_gen_vaos(CPUContext* ctx) {
    hle_glGenVertexArrays(static_cast<int32_t>(ctx->gpr[1]),
                          reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(ctx->gpr[2])));
}
void thunk_gl_bind_vao(CPUContext* ctx) { hle_glBindVertexArray(static_cast<uint32_t>(ctx->gpr[1])); }
void thunk_gl_begin(CPUContext* ctx) { hle_glBegin(static_cast<uint32_t>(ctx->gpr[1])); }
void thunk_gl_color4f(CPUContext* ctx) {
    hle_glColor4f(xmm_f32(ctx, 0), xmm_f32(ctx, 1), xmm_f32(ctx, 2), xmm_f32(ctx, 3));
}
void thunk_gl_vertex3f(CPUContext* ctx) {
    hle_glVertex3f(xmm_f32(ctx, 0), xmm_f32(ctx, 1), xmm_f32(ctx, 2));
}
void thunk_gl_end(CPUContext* /*ctx*/) { hle_glEnd(); }
void thunk_gl_finish(CPUContext* /*ctx*/) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (st.egl_hw_active && st.api.glFinish) st.api.glFinish();
#endif
}
void thunk_gl_get_error(CPUContext* ctx) { ctx->gpr[0] = 0ULL; }
void thunk_gl_get_string(CPUContext* ctx) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    const uint32_t name = static_cast<uint32_t>(ctx->gpr[1]);
    if (name == kGlVendor) {
        ctx->gpr[0] = intern_guest_cstr(st.gl_vendor.empty() ? "SAI2-Native ANGLE/Vulkan" : st.gl_vendor,
                                        st.guest_vendor_va);
    } else if (name == kGlRenderer) {
        ctx->gpr[0] = intern_guest_cstr(st.gl_renderer.empty() ? "Android EGL/GLES3" : st.gl_renderer,
                                        st.guest_renderer_va);
    } else {
        ctx->gpr[0] = intern_guest_cstr(st.gl_version.empty() ? "3.3 Core (ANGLE-Vulkan)" : st.gl_version,
                                        st.guest_version_va);
    }
}
void thunk_gl_read_pixels(CPUContext* ctx) {
    // glReadPixels(x=rcx, y=rdx, w=r8, h=r9, format=[rsp+0x28], type=[rsp+0x30], pixels=[rsp+0x38])
    const int32_t x = static_cast<int32_t>(ctx->gpr[1]);
    const int32_t y = static_cast<int32_t>(ctx->gpr[2]);
    const int32_t w = static_cast<int32_t>(ctx->gpr[8]);
    const int32_t h = static_cast<int32_t>(ctx->gpr[9]);
    const uint64_t pixels_va = stack_arg(ctx, 6);
    if (!pixels_va || w <= 0 || h <= 0) return;
    std::vector<uint8_t> rgba;
    if (hle_glReadPixelsRgba8(x, y, w, h, rgba)) {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(pixels_va)), rgba.data(), rgba.size());
    }
}
void thunk_gl_noop(CPUContext* ctx) { ctx->gpr[0] = 0ULL; }

recomp::ldr::HleThunkFn lookup_gl_thunk(const std::string& name) {
    if (name == "wglCreateContextAttribsARB") return &thunk_wgl_create_context_attribs;
    if (name == "glGenBuffers" || name == "glGenBuffersARB") return &thunk_gl_gen_buffers;
    if (name == "glBindBuffer" || name == "glBindBufferARB") return &thunk_gl_bind_buffer;
    if (name == "glBufferData" || name == "glBufferDataARB") return &thunk_gl_buffer_data;
    if (name == "glGenVertexArrays" || name == "glGenVertexArraysARB") return &thunk_gl_gen_vaos;
    if (name == "glBindVertexArray" || name == "glBindVertexArrayARB") return &thunk_gl_bind_vao;
    if (name == "glViewport") return &thunk_gl_viewport;
    if (name == "glClearColor") return &thunk_gl_clear_color;
    if (name == "glClear") return &thunk_gl_clear;
    if (name == "glReadPixels") return &thunk_gl_read_pixels;
    if (name == "glFinish" || name == "glFlush") return &thunk_gl_finish;
    if (name == "glGetString") return &thunk_gl_get_string;
    if (name == "glGetError") return &thunk_gl_get_error;
    if (name == "glBegin") return &thunk_gl_begin;
    if (name == "glColor4f") return &thunk_gl_color4f;
    if (name == "glVertex3f") return &thunk_gl_vertex3f;
    if (name == "glEnd") return &thunk_gl_end;
    return &thunk_gl_noop;
}

} // namespace

bool wgl_angle_available() noexcept {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    return st.api.init();
#else
    return false;
#endif
}

void set_opengl_backend_kind(OpenGlBackendKind kind) noexcept {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.backend = kind;
}

OpenGlBackendKind get_opengl_backend_kind() noexcept {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.backend;
}

void register_wgl_opengl_hle() {
    auto& mm = recomp::ldr::ModuleManager::instance();
    mm.register_hle_module("opengl32.dll");
    mm.register_hle_module("gdi32.dll");
    mm.register_hle_export("opengl32.dll", "wglCreateContext", &thunk_wgl_create_context);
    mm.register_hle_export("opengl32.dll", "wglMakeCurrent", &thunk_wgl_make_current);
    mm.register_hle_export("opengl32.dll", "wglDeleteContext", &thunk_wgl_delete_context);
    mm.register_hle_export("opengl32.dll", "wglGetProcAddress", &thunk_wgl_get_proc_address);
    mm.register_hle_export("opengl32.dll", "glViewport", &thunk_gl_viewport);
    mm.register_hle_export("opengl32.dll", "glClearColor", &thunk_gl_clear_color);
    mm.register_hle_export("opengl32.dll", "glClear", &thunk_gl_clear);
    mm.register_hle_export("opengl32.dll", "glReadPixels", &thunk_gl_read_pixels);
    mm.register_hle_export("opengl32.dll", "glFinish", &thunk_gl_finish);
    mm.register_hle_export("opengl32.dll", "glFlush", &thunk_gl_finish);
    mm.register_hle_export("opengl32.dll", "glGetString", &thunk_gl_get_string);
    mm.register_hle_export("opengl32.dll", "glGetError", &thunk_gl_get_error);
    mm.register_hle_export("opengl32.dll", "glBegin", &thunk_gl_begin);
    mm.register_hle_export("opengl32.dll", "glColor4f", &thunk_gl_color4f);
    mm.register_hle_export("opengl32.dll", "glVertex3f", &thunk_gl_vertex3f);
    mm.register_hle_export("opengl32.dll", "glEnd", &thunk_gl_end);
    mm.register_hle_export("gdi32.dll", "ChoosePixelFormat", &thunk_gdi_choose_pixel_format);
    mm.register_hle_export("gdi32.dll", "SetPixelFormat", &thunk_gdi_set_pixel_format);
    mm.register_hle_export("gdi32.dll", "SwapBuffers", &thunk_wgl_swap_buffers);
}

WglProxyStats get_wgl_proxy_stats() {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    WglProxyStats out{};
    out.backend = st.backend;
    out.egl_hw_active = st.egl_hw_active;
    out.gl_vendor = st.gl_vendor;
    out.gl_renderer = st.gl_renderer;
    out.gl_version = st.gl_version;
    out.dynamic_proc_stubs = st.proc_stubs.size();
    out.buffers_uploaded = st.buffers_uploaded;
    out.total_buffer_bytes = st.total_buffer_bytes;
    out.vaos_created = st.vaos_created;
    out.fixed_fn_vertices = st.fixed_fn_vertices;
    out.swap_frames = st.swap_frames;
    return out;
}

uint64_t hle_wglCreateContext(uint64_t hdc, uint32_t width, uint32_t height) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);

    auto obj = std::make_unique<WglContextObj>();
    obj->hglrc = st.next_hglrc++;
    obj->hdc = hdc;
    obj->width = width > 0 ? width : 256u;
    obj->height = height > 0 ? height : 256u;
    obj->fallback_rgba.assign(static_cast<size_t>(obj->width) * obj->height * 4u, 0u);

#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (st.api.init()) {
        EGLDisplay dpy = st.api.eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint maj = 0, min = 0;
        if (dpy != EGL_NO_DISPLAY && st.api.eglInitialize(dpy, &maj, &min)) {
            const EGLint cfg_attr[] = {
                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                EGL_NONE
            };
            EGLConfig cfg = nullptr;
            EGLint ncfg = 0;
            if (st.api.eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) && ncfg > 0) {
                const EGLint pb_attr[] = {
                    EGL_WIDTH, static_cast<EGLint>(obj->width),
                    EGL_HEIGHT, static_cast<EGLint>(obj->height),
                    EGL_NONE
                };
                EGLSurface surf = st.api.eglCreatePbufferSurface(dpy, cfg, pb_attr);
                const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
                EGLContext ectx = st.api.eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
                if (surf != EGL_NO_SURFACE && ectx != EGL_NO_CONTEXT) {
                    obj->display = dpy;
                    obj->surface = surf;
                    obj->context = ectx;
                    obj->egl_backed = true;
                    st.egl_hw_active = true;
                } else {
                    if (surf != EGL_NO_SURFACE) st.api.eglDestroySurface(dpy, surf);
                    if (ectx != EGL_NO_CONTEXT) st.api.eglDestroyContext(dpy, ectx);
                }
            }
        }
    }
#endif
    const uint64_t handle = obj->hglrc;
    st.contexts[handle] = std::move(obj);
    return handle;
}

uint64_t hle_wglCreateContextAttribsARB(uint64_t hdc, uint64_t /*share_ctx*/, const int32_t* /*attribs*/) {
    return hle_wglCreateContext(hdc, 256, 256);
}

bool hle_wglMakeCurrent(uint64_t /*hdc*/, uint64_t hglrc) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (hglrc == 0) {
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
        auto it = st.contexts.find(st.current_hglrc);
        if (it != st.contexts.end() && it->second->egl_backed) {
            st.api.eglMakeCurrent(it->second->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
#endif
        st.current_hglrc = 0;
        return true;
    }
    auto it = st.contexts.find(hglrc);
    if (it == st.contexts.end()) return false;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        if (!st.api.eglMakeCurrent(it->second->display, it->second->surface, it->second->surface,
                                   it->second->context)) {
            return false;
        }
        if (st.gl_vendor.empty() && st.api.glGetString) {
            if (const auto* s = st.api.glGetString(kGlVendor)) st.gl_vendor = reinterpret_cast<const char*>(s);
            if (const auto* s = st.api.glGetString(kGlRenderer)) st.gl_renderer = reinterpret_cast<const char*>(s);
            if (const auto* s = st.api.glGetString(kGlVersion)) st.gl_version = reinterpret_cast<const char*>(s);
        }
    }
#endif
    st.current_hglrc = hglrc;
    return true;
}

bool hle_wglDeleteContext(uint64_t hglrc) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(hglrc);
    if (it == st.contexts.end()) return false;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        if (st.current_hglrc == hglrc) {
            st.api.eglMakeCurrent(it->second->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        st.api.eglDestroyContext(it->second->display, it->second->context);
        st.api.eglDestroySurface(it->second->display, it->second->surface);
    }
#endif
    if (st.current_hglrc == hglrc) st.current_hglrc = 0;
    st.contexts.erase(it);
    return true;
}

bool hle_wglSwapBuffers(uint64_t /*hdc*/) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return false;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        st.api.glFinish();
        st.api.eglSwapBuffers(it->second->display, it->second->surface);
    }
#endif
    st.swap_frames++;
    return true;
}

uint64_t hle_wglGetProcAddress(const char* proc_name) {
    if (!proc_name || !*proc_name) return 0;
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    const std::string key(proc_name);
    if (auto it = st.proc_stubs.find(key); it != st.proc_stubs.end()) {
        return it->second;
    }
    auto& mm = recomp::ldr::ModuleManager::instance();
    mm.register_hle_module("opengl32.dll");
    const uint64_t stub_va = mm.register_hle_export("opengl32.dll", proc_name, lookup_gl_thunk(key));
    if (!is_low39_va(stub_va)) return 0;
    st.proc_stubs[key] = stub_va;
    return stub_va;
}

void hle_glViewport(int32_t x, int32_t y, int32_t w, int32_t h) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) st.api.glViewport(x, y, w, h);
#else
    (void)x; (void)y; (void)w; (void)h;
#endif
}

void hle_glClearColor(float r, float g, float b, float a) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    it->second->clear_rgba[0] = r;
    it->second->clear_rgba[1] = g;
    it->second->clear_rgba[2] = b;
    it->second->clear_rgba[3] = a;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) st.api.glClearColor(r, g, b, a);
#endif
}

void hle_glClear(uint32_t mask) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    auto& c = *it->second;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (c.egl_backed) {
        st.api.glClear(mask);
        return;
    }
#endif
    if (mask & kGlColorBufferBit) {
        const uint8_t r = f2u8(c.clear_rgba[0]);
        const uint8_t g = f2u8(c.clear_rgba[1]);
        const uint8_t b = f2u8(c.clear_rgba[2]);
        const uint8_t a = f2u8(c.clear_rgba[3]);
        for (size_t i = 0; i + 3 < c.fallback_rgba.size(); i += 4) {
            c.fallback_rgba[i + 0] = r;
            c.fallback_rgba[i + 1] = g;
            c.fallback_rgba[i + 2] = b;
            c.fallback_rgba[i + 3] = a;
        }
    }
}

void hle_glGenBuffers(int32_t n, uint32_t* buffers) {
    if (n <= 0 || !buffers) return;
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        st.api.glGenBuffers(n, buffers);
        return;
    }
#endif
    for (int32_t i = 0; i < n; ++i) buffers[i] = it->second->next_sw_buf++;
}

void hle_glBindBuffer(uint32_t target, uint32_t buffer) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    if (target == kGlArrayBuffer) it->second->bound_array_buffer = buffer;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) st.api.glBindBuffer(target, buffer);
#endif
}

void hle_glBufferData(uint32_t target, int64_t size, const void* data, uint32_t usage) {
    if (size < 0) return;
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    auto& c = *it->second;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (c.egl_backed) {
        st.api.glBufferData(target, static_cast<GLsizeiptr>(size), data, usage);
    }
#else
    (void)target; (void)usage;
#endif
    auto& mirror = c.buffer_mirrors[c.bound_array_buffer];
    mirror.resize(static_cast<size_t>(size));
    if (data && size > 0) std::memcpy(mirror.data(), data, static_cast<size_t>(size));
    st.buffers_uploaded++;
    st.total_buffer_bytes += static_cast<uint64_t>(size);
}

void hle_glGenVertexArrays(int32_t n, uint32_t* arrays) {
    if (n <= 0 || !arrays) return;
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        st.api.glGenVertexArrays(n, arrays);
        st.vaos_created += static_cast<uint64_t>(n);
        return;
    }
#endif
    for (int32_t i = 0; i < n; ++i) arrays[i] = it->second->next_sw_vao++;
    st.vaos_created += static_cast<uint64_t>(n);
}

void hle_glBindVertexArray(uint32_t array) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    it->second->bound_vao = array;
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) st.api.glBindVertexArray(array);
#endif
}

void hle_glBegin(uint32_t mode) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.backend != OpenGlBackendKind::Gl4esFixedFunction) return;
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    it->second->in_begin = true;
    it->second->begin_mode = mode;
}

void hle_glColor4f(float r, float g, float b, float a) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return;
    it->second->cur_color[0] = r;
    it->second->cur_color[1] = g;
    it->second->cur_color[2] = b;
    it->second->cur_color[3] = a;
}

void hle_glVertex3f(float /*x*/, float /*y*/, float /*z*/) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.backend != OpenGlBackendKind::Gl4esFixedFunction) return;
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end() || !it->second->in_begin) return;
    it->second->fixed_fn_vertex_count++;
    st.fixed_fn_vertices++;
}

void hle_glEnd() {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end() || !it->second->in_begin) return;
    it->second->in_begin = false;
}

bool hle_glReadPixelsRgba8(int32_t x, int32_t y, int32_t w, int32_t h, std::vector<uint8_t>& out_rgba) {
    if (w <= 0 || h <= 0) return false;
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return false;
    out_rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
    if (it->second->egl_backed) {
        st.api.glFinish();
        st.api.glReadPixels(x, y, w, h, kGlRgba, kGlUnsignedByte, out_rgba.data());
        return true;
    }
#endif
    const auto& c = *it->second;
    for (int32_t row = 0; row < h; ++row) {
        const int32_t sy = y + row;
        if (sy < 0 || sy >= static_cast<int32_t>(c.height)) continue;
        for (int32_t col = 0; col < w; ++col) {
            const int32_t sx = x + col;
            if (sx < 0 || sx >= static_cast<int32_t>(c.width)) continue;
            const size_t si = (static_cast<size_t>(sy) * c.width + static_cast<size_t>(sx)) * 4u;
            const size_t di = (static_cast<size_t>(row) * w + static_cast<size_t>(col)) * 4u;
            std::memcpy(&out_rgba[di], &c.fallback_rgba[si], 4u);
        }
    }
    return true;
}

bool wgl_readback_buffer_bytes(uint32_t buf_id, std::vector<uint8_t>& out_bytes) {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto it = st.contexts.find(st.current_hglrc);
    if (it == st.contexts.end()) return false;
    auto bit = it->second->buffer_mirrors.find(buf_id);
    if (bit == it->second->buffer_mirrors.end()) return false;
    out_bytes = bit->second;
    return true;
}

void wgl_reset_for_tests() {
    auto& st = wgl_state();
    std::lock_guard<std::mutex> lk(st.mu);
    for (auto& kv : st.contexts) {
#if defined(RECOMP_HAS_EGL_GLES3) && (defined(__linux__) || defined(__ANDROID__))
        if (kv.second && kv.second->egl_backed) {
            st.api.eglMakeCurrent(kv.second->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            st.api.eglDestroyContext(kv.second->display, kv.second->context);
            st.api.eglDestroySurface(kv.second->display, kv.second->surface);
        }
#endif
    }
    st.contexts.clear();
    st.current_hglrc = 0;
    st.buffers_uploaded = 0;
    st.total_buffer_bytes = 0;
    st.vaos_created = 0;
    st.fixed_fn_vertices = 0;
    st.swap_frames = 0;
}

} // namespace recomp::gfx
