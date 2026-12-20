#pragma once

#include "recomp_helpers.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace recomp::gfx {

// ============================================================================
// WP4.1: D3D11 / DXGI -> Android Vulkan HLE Proxy (Appendix J.1.1)
//
// Invariants:
//   1. Never statically recompile d3d11.dll or dxgi.dll; all COM calls route
//      through low-39-bit GuestComProxy vtables directly to Android libvulkan.so.
//   2. Every Guest-visible pointer (COM proxies, vtables, Map() pData) MUST
//      satisfy (va >> 39) == 0 (no TBI tag, strictly inside low 39-bit VA).
//   3. When vkMapMemory() returns a pointer >= (1ULL << 39) or TBI-tagged,
//      Map() transparently allocates a low-39-bit shadow buffer and Unmap()
//      copies back + flushes to Vulkan device memory.
// ============================================================================

inline constexpr uint32_t kD3d11MapRead = 1u;
inline constexpr uint32_t kD3d11MapWrite = 2u;
inline constexpr uint32_t kD3d11MapReadWrite = 3u;
inline constexpr uint32_t kD3d11MapWriteDiscard = 4u;
inline constexpr uint32_t kD3d11MapWriteNoOverwrite = 5u;

inline constexpr uint32_t kD3d11BindVertexBuffer = 0x1u;
inline constexpr uint32_t kD3d11BindIndexBuffer = 0x2u;
inline constexpr uint32_t kD3d11BindConstantBuffer = 0x4u;
inline constexpr uint32_t kD3d11BindShaderResource = 0x8u;
inline constexpr uint32_t kD3d11BindRenderTarget = 0x20u;

inline constexpr uint32_t kDxgiFormatR8G8B8A8Unorm = 28u;
inline constexpr uint32_t kDxgiFormatB8G8R8A8Unorm = 87u;

// Exact Win64 DXGI / D3D11 ABI structs
struct DxgiModeDesc64 {
    uint32_t Width;
    uint32_t Height;
    uint32_t RefreshNumerator;
    uint32_t RefreshDenominator;
    uint32_t Format;
    uint32_t ScanlineOrdering;
    uint32_t Scaling;
};

struct DxgiSampleDesc64 {
    uint32_t Count;
    uint32_t Quality;
};

struct DxgiSwapChainDesc64 {
    DxgiModeDesc64 BufferDesc;
    DxgiSampleDesc64 SampleDesc;
    uint32_t BufferUsage;
    uint32_t BufferCount;
    uint64_t OutputWindow; // HWND
    int32_t Windowed;
    uint32_t SwapEffect;
    uint32_t Flags;
};

struct D3d11BufferDesc64 {
    uint32_t ByteWidth;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
    uint32_t StructureByteStride;
};

struct D3d11Texture2DDesc64 {
    uint32_t Width;
    uint32_t Height;
    uint32_t MipLevels;
    uint32_t ArraySize;
    uint32_t Format;
    DxgiSampleDesc64 SampleDesc;
    uint32_t Usage;
    uint32_t BindFlags;
    uint32_t CPUAccessFlags;
    uint32_t MiscFlags;
};

struct D3d11SubresourceData64 {
    uint64_t pSysMem;
    uint32_t SysMemPitch;
    uint32_t SysMemSlicePitch;
};

struct D3d11MappedSubresource64 {
    uint64_t pData;
    uint32_t RowPitch;
    uint32_t DepthPitch;
};

struct D3d11Viewport64 {
    float TopLeftX;
    float TopLeftY;
    float Width;
    float Height;
    float MinDepth;
    float MaxDepth;
};

// Mobile GPU (Adreno/Mali TBDR) DXVK configuration profile
struct DxvkMobileConfig {
    bool relaxed_barriers = true;
    bool enable_graphics_pipeline_library = true;
    uint32_t compiler_threads = 2;
    std::string pipeline_cache_path;
};

// Shared Vulkan handles exposed for WP4.3 HybridCompositor (Decision D-04: single VkDevice)
struct VulkanSharedHandles {
    bool hardware_vulkan_ready = false;
    void* vk_instance = nullptr;
    void* vk_physical_device = nullptr;
    void* vk_device = nullptr;
    void* vk_queue = nullptr;
    uint32_t graphics_queue_family = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t api_version = 0;
    std::string device_name;
};

struct D3d11ProxyStats {
    bool vulkan_hw_active = false;
    std::string gpu_name;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t api_version = 0;
    uint64_t live_proxies = 0;
    uint64_t map_calls = 0;
    uint64_t map_low39_direct = 0;
    uint64_t map_shadow_guard_hits = 0;
    uint64_t unmap_shadow_writebacks = 0;
    uint64_t present_frames = 0;
    uint64_t draw_calls = 0;
    size_t pipeline_cache_bytes = 0;
    bool pipeline_cache_reloaded = false;
};

// Lifecycle & configuration
bool d3d11_dxvk_available() noexcept;
void configure_dxvk_mobile(const DxvkMobileConfig& cfg);
void register_d3d11_dxgi_hle();
VulkanSharedHandles get_shared_vulkan_handles();
D3d11ProxyStats get_d3d11_proxy_stats();

// Diagnostic test hook: forces Map() to treat vkMapMemory() as high-VA (>39-bit) to verify shadow writeback
void set_force_high_va_map_shadow_for_test(bool enable) noexcept;

// C++ direct HLE entry points (also exposed as Win64 IAT thunks in d3d11.dll / dxgi.dll)
int32_t hle_CreateDXGIFactory1(uint64_t* out_factory_va);
int32_t hle_D3D11CreateDeviceAndSwapChain(const DxgiSwapChainDesc64* desc,
                                          uint64_t* out_swapchain_va,
                                          uint64_t* out_device_va,
                                          uint32_t* out_feature_level,
                                          uint64_t* out_context_va);
int32_t hle_D3D11CreateDevice(uint64_t* out_device_va, uint32_t* out_feature_level, uint64_t* out_context_va);

// Direct COM helpers (mirror exact Win64 vtable invocations for both C++ tests and Guest thunks)
uint32_t d3d11_proxy_addref(uint64_t proxy_va);
uint32_t d3d11_proxy_release(uint64_t proxy_va);
int32_t d3d11_device_create_buffer(uint64_t device_va, const D3d11BufferDesc64* desc,
                                   const D3d11SubresourceData64* init_data, uint64_t* out_buffer_va);
int32_t d3d11_device_create_texture2d(uint64_t device_va, const D3d11Texture2DDesc64* desc,
                                      const D3d11SubresourceData64* init_data, uint64_t* out_tex_va);
int32_t d3d11_device_create_rtv(uint64_t device_va, uint64_t resource_va, uint64_t* out_rtv_va);
int32_t d3d11_context_map(uint64_t ctx_va, uint64_t resource_va, uint32_t subresource, uint32_t map_type,
                          uint32_t map_flags, D3d11MappedSubresource64* out_mapped);
void d3d11_context_unmap(uint64_t ctx_va, uint64_t resource_va, uint32_t subresource);
void d3d11_context_clear_rtv(uint64_t ctx_va, uint64_t rtv_va, const float color_rgba[4]);
void d3d11_context_draw(uint64_t ctx_va, uint32_t vertex_count, uint32_t start_vertex);
int32_t dxgi_swapchain_get_buffer(uint64_t sc_va, uint32_t buffer_idx, uint64_t* out_tex_va);
int32_t dxgi_swapchain_present(uint64_t sc_va, uint32_t sync_interval, uint32_t flags);

// Read back swapchain backbuffer (RGBA8) or buffer contents directly from Vulkan GPU memory for verification
bool d3d11_readback_buffer_bytes(uint64_t buffer_va, std::vector<uint8_t>& out_bytes);
bool d3d11_readback_swapchain_rgba8(uint64_t sc_va, uint32_t* out_w, uint32_t* out_h,
                                    std::vector<uint8_t>& out_rgba);
bool d3d11_save_pipeline_cache(const std::string& path, size_t* out_bytes = nullptr);
void d3d11_reset_for_tests();

} // namespace recomp::gfx
