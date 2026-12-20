/* WP4.1 & WP4.2 Recompiled x64 Graphics Carrier (compiled with LLVM-MinGW UCRT).
 * Exercises:
 *   1. Win64 D3D11/DXGI COM vtables (D3D11CreateDeviceAndSwapChain, CreateBuffer,
 *      ID3D11DeviceContext::Map/Unmap with low-39-bit pData assertion, ClearRenderTargetView,
 *      Draw, IDXGISwapChain::Present, Release).
 *   2. Win64 OpenGL/WGL dynamic wglGetProcAddress thunks (glGenVertexArrays, glGenBuffers,
 *      glBindBuffer, 64-bit GLsizeiptr glBufferData, XMM float glClearColor, glClear, SwapBuffers).
 */

#include <stdint.h>

typedef struct {
    uint32_t Width, Height, RefreshNum, RefreshDen, Format, Scanline, Scaling;
} DXGI_MODE_DESC_MIN;

typedef struct {
    uint32_t Count, Quality;
} DXGI_SAMPLE_DESC_MIN;

typedef struct {
    DXGI_MODE_DESC_MIN BufferDesc;
    DXGI_SAMPLE_DESC_MIN SampleDesc;
    uint32_t BufferUsage;
    uint32_t BufferCount;
    uint64_t OutputWindow;
    int32_t Windowed;
    uint32_t SwapEffect;
    uint32_t Flags;
} DXGI_SWAP_CHAIN_DESC_MIN;

typedef struct {
    uint32_t ByteWidth, Usage, BindFlags, CPUAccessFlags, MiscFlags, StructureByteStride;
} D3D11_BUFFER_DESC_MIN;

typedef struct {
    uint64_t pData;
    uint32_t RowPitch;
    uint32_t DepthPitch;
} D3D11_MAPPED_SUBRESOURCE_MIN;

/* Imported from d3d11.dll / opengl32.dll / gdi32.dll HLE builtins */
__declspec(dllimport) int32_t __stdcall D3D11CreateDeviceAndSwapChain(
    void* pAdapter, uint32_t DriverType, void* Software, uint32_t Flags,
    const uint32_t* pFeatureLevels, uint32_t FeatureLevels, uint32_t SDKVersion,
    const DXGI_SWAP_CHAIN_DESC_MIN* pSwapChainDesc,
    void** ppSwapChain, void** ppDevice, uint32_t* pFeatureLevel, void** ppImmediateContext);

__declspec(dllimport) void* __stdcall wglCreateContext(void* hdc);
__declspec(dllimport) int32_t __stdcall wglMakeCurrent(void* hdc, void* hglrc);
__declspec(dllimport) int32_t __stdcall wglDeleteContext(void* hglrc);
__declspec(dllimport) void* __stdcall wglGetProcAddress(const char* name);
__declspec(dllimport) void __stdcall glClearColor(float r, float g, float b, float a);
__declspec(dllimport) void __stdcall glClear(uint32_t mask);
__declspec(dllimport) int32_t __stdcall SwapBuffers(void* hdc);

typedef uint32_t (__stdcall *PfnRelease)(void* self);
typedef int32_t (__stdcall *PfnCreateBuffer)(void* self, const D3D11_BUFFER_DESC_MIN*, const void*, void**);
typedef int32_t (__stdcall *PfnCreateRtv)(void* self, void* res, const void* desc, void** out_rtv);
typedef int32_t (__stdcall *PfnScPresent)(void* self, uint32_t sync, uint32_t flags);
typedef int32_t (__stdcall *PfnScGetBuffer)(void* self, uint32_t idx, const void* riid, void** out_surf);
typedef void (__stdcall *PfnCtxDraw)(void* self, uint32_t vcnt, uint32_t start);
typedef int32_t (__stdcall *PfnCtxMap)(void* self, void* res, uint32_t sub, uint32_t type, uint32_t flags,
                                       D3D11_MAPPED_SUBRESOURCE_MIN* out);
typedef void (__stdcall *PfnCtxUnmap)(void* self, void* res, uint32_t sub);
typedef void (__stdcall *PfnCtxClearRtv)(void* self, void* rtv, const float rgba[4]);

typedef void (__stdcall *PfnGlGenBuffers)(int32_t n, uint32_t* bufs);
typedef void (__stdcall *PfnGlBindBuffer)(uint32_t target, uint32_t buf);
typedef void (__stdcall *PfnGlBufferData)(uint32_t target, int64_t size, const void* data, uint32_t usage);
typedef void (__stdcall *PfnGlGenVertexArrays)(int32_t n, uint32_t* vaos);

static inline void** vtbl_of(void* obj) {
    return *(void***)obj;
}

__declspec(dllexport) __attribute__((noinline))
uint64_t run_d3d11_guest_smoke(uint32_t magic_word) {
    DXGI_SWAP_CHAIN_DESC_MIN scd;
    uint8_t* p = (uint8_t*)&scd;
    for (uint32_t i = 0; i < sizeof(scd); ++i) p[i] = 0;
    scd.BufferDesc.Width = 128;
    scd.BufferDesc.Height = 128;
    scd.BufferDesc.Format = 28; /* DXGI_FORMAT_R8G8B8A8_UNORM */
    scd.SampleDesc.Count = 1;
    scd.BufferCount = 2;
    scd.Windowed = 1;

    void* sc = 0;
    void* dev = 0;
    void* ctx = 0;
    uint32_t fl = 0;
    int32_t hr = D3D11CreateDeviceAndSwapChain(0, 1, 0, 0, 0, 0, 7, &scd, &sc, &dev, &fl, &ctx);
    if (hr != 0 || !sc || !dev || !ctx) return 0xE001ULL;

    /* Assert all COM proxy pointers strictly inside low 39-bit VA */
    if (((uint64_t)(uintptr_t)sc >> 39) != 0) return 0xE002ULL;
    if (((uint64_t)(uintptr_t)dev >> 39) != 0) return 0xE003ULL;
    if (((uint64_t)(uintptr_t)ctx >> 39) != 0) return 0xE004ULL;

    D3D11_BUFFER_DESC_MIN bd;
    bd.ByteWidth = 256;
    bd.Usage = 2;
    bd.BindFlags = 1;
    bd.CPUAccessFlags = 0x10000;
    bd.MiscFlags = 0;
    bd.StructureByteStride = 0;

    void* vbuf = 0;
    PfnCreateBuffer create_buf = (PfnCreateBuffer)vtbl_of(dev)[3];
    if (create_buf(dev, &bd, 0, &vbuf) != 0 || !vbuf) return 0xE005ULL;
    if (((uint64_t)(uintptr_t)vbuf >> 39) != 0) return 0xE006ULL;

    D3D11_MAPPED_SUBRESOURCE_MIN mapped;
    mapped.pData = 0;
    mapped.RowPitch = 0;
    mapped.DepthPitch = 0;
    PfnCtxMap fn_map = (PfnCtxMap)vtbl_of(ctx)[14];
    PfnCtxUnmap fn_unmap = (PfnCtxUnmap)vtbl_of(ctx)[15];
    if (fn_map(ctx, vbuf, 0, 2 /*WRITE*/, 0, &mapped) != 0) return 0xE007ULL;
    if (mapped.pData == 0 || (mapped.pData >> 39) != 0) return 0xE008ULL;

    volatile uint32_t* words = (volatile uint32_t*)(uintptr_t)mapped.pData;
    words[0] = magic_word;
    words[1] = magic_word ^ 0xA5A55A5Au;
    fn_unmap(ctx, vbuf, 0);

    /* Re-map READ and verify round-trip through Vulkan/shadow writeback */
    mapped.pData = 0;
    if (fn_map(ctx, vbuf, 0, 1 /*READ*/, 0, &mapped) != 0) return 0xE009ULL;
    if (mapped.pData == 0 || (mapped.pData >> 39) != 0) return 0xE00AULL;
    uint32_t r0 = ((volatile uint32_t*)(uintptr_t)mapped.pData)[0];
    uint32_t r1 = ((volatile uint32_t*)(uintptr_t)mapped.pData)[1];
    fn_unmap(ctx, vbuf, 0);
    if (r0 != magic_word || r1 != (magic_word ^ 0xA5A55A5Au)) return 0xE00BULL;

    /* Backbuffer + ClearRenderTargetView + Draw + Present */
    void* bb = 0;
    void* rtv = 0;
    PfnScGetBuffer get_buf = (PfnScGetBuffer)vtbl_of(sc)[9];
    if (get_buf(sc, 0, 0, &bb) != 0 || !bb) return 0xE00CULL;
    PfnCreateRtv create_rtv = (PfnCreateRtv)vtbl_of(dev)[9];
    if (create_rtv(dev, bb, 0, &rtv) != 0 || !rtv) return 0xE00DULL;

    float clear_col[4] = {0.25f, 0.50f, 0.75f, 1.0f};
    ((PfnCtxClearRtv)vtbl_of(ctx)[50])(ctx, rtv, clear_col);
    ((PfnCtxDraw)vtbl_of(ctx)[13])(ctx, 3, 0);
    if (((PfnScPresent)vtbl_of(sc)[8])(sc, 0, 0) != 0) return 0xE00EULL;

    ((PfnRelease)vtbl_of(rtv)[2])(rtv);
    ((PfnRelease)vtbl_of(bb)[2])(bb);
    ((PfnRelease)vtbl_of(vbuf)[2])(vbuf);
    ((PfnRelease)vtbl_of(ctx)[2])(ctx);
    ((PfnRelease)vtbl_of(dev)[2])(dev);
    ((PfnRelease)vtbl_of(sc)[2])(sc);
    return ((uint64_t)fl << 32) | (uint64_t)r0;
}

__declspec(dllexport) __attribute__((noinline))
uint64_t run_opengl_guest_smoke(uint32_t tag) {
    void* fake_hdc = (void*)(uintptr_t)0x12340ULL;
    void* rc = wglCreateContext(fake_hdc);
    if (!rc || ((uint64_t)(uintptr_t)rc >> 39) != 0) return 0xF001ULL;
    if (!wglMakeCurrent(fake_hdc, rc)) return 0xF002ULL;

    PfnGlGenVertexArrays pGenVao = (PfnGlGenVertexArrays)wglGetProcAddress("glGenVertexArrays");
    PfnGlGenBuffers pGenBuf = (PfnGlGenBuffers)wglGetProcAddress("glGenBuffers");
    PfnGlBindBuffer pBindBuf = (PfnGlBindBuffer)wglGetProcAddress("glBindBuffer");
    PfnGlBufferData pBufData = (PfnGlBufferData)wglGetProcAddress("glBufferData");
    if (!pGenVao || !pGenBuf || !pBindBuf || !pBufData) return 0xF003ULL;
    if (((uint64_t)(uintptr_t)pBufData >> 39) != 0) return 0xF004ULL;

    uint32_t vao = 0, vbo = 0;
    pGenVao(1, &vao);
    pGenBuf(1, &vbo);
    pBindBuf(0x8892u /*GL_ARRAY_BUFFER*/, vbo);

    uint32_t payload[4] = {tag, tag + 1u, tag + 2u, tag + 3u};
    pBufData(0x8892u, (int64_t)sizeof(payload), payload, 0x88E4u /*GL_STATIC_DRAW*/);

    glClearColor(0.125f, 0.75f, 0.375f, 1.0f);
    glClear(0x00004000u /*GL_COLOR_BUFFER_BIT*/);
    SwapBuffers(fake_hdc);

    wglMakeCurrent(0, 0);
    wglDeleteContext(rc);
    return ((uint64_t)vbo << 32) | (uint64_t)tag;
}

int __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reason;
    (void)reserved;
    return 1;
}
