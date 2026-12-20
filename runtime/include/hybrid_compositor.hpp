#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace recomp::gfx {

// ============================================================================
// WP4.3: GDI + 3D Hybrid Single-Presenter Compositor (Decision D-04, J.1.1)
//
// Invariants:
//   1. A single presenter owns the Android ANativeWindow at any point in time:
//      either CpuGdiOnly (SAI 2 default, event-driven, no Swappy) OR
//      HybridVulkanSharedDevice (shared VkDevice + AHardwareBuffer layer
//      transport for GDI toolbars + 3D D3D11/OpenGL viewports).
//   2. Attempting ANativeWindow_lock (CPU GDI direct present) while
//      HybridVulkanSharedDevice owns the window is intercepted cleanly
//      (PresentStatus::RejectedOwnershipConflict), never hitting Android EINVAL.
//   3. Mode transitions cleanly tear down the previous owner before binding.
// ============================================================================

enum class PresentMode : uint8_t {
    CpuGdiOnly = 0,
    HybridVulkanSharedDevice = 1,
};

enum class PresentStatus : uint8_t {
    Ok = 0,
    RejectedOwnershipConflict = 1,
    InvalidSurface = 2,
    BackendError = 3,
};

struct ViewportRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
};

struct HybridCompositorStats {
    PresentMode active_mode = PresentMode::CpuGdiOnly;
    bool shared_vk_device_bound = false;
    bool ahb_zero_copy_active = false;
    uint32_t surface_width = 0;
    uint32_t surface_height = 0;
    uint64_t cpu_gdi_presents = 0;
    uint64_t hybrid_presents = 0;
    uint64_t rejected_dual_owner_attempts = 0;
    uint64_t mode_switches = 0;
};

class HybridCompositor {
public:
    static HybridCompositor& instance() {
        static HybridCompositor inst;
        return inst;
    }

    // Bind/resize logical window dimensions and establish single-presenter mode.
    PresentStatus attach_surface(uint64_t surface_token, uint32_t width, uint32_t height, PresentMode initial_mode);

    // Mutually exclusive mode switch: releases prior owner before binding new mode.
    PresentStatus switch_mode(PresentMode new_mode);

    // CPU GDI direct present path (only allowed in CpuGdiOnly mode; rejected in Hybrid mode to prevent EINVAL).
    PresentStatus try_present_cpu_gdi_direct(const uint8_t* gdi_bgra, uint32_t width, uint32_t height);

    // Hybrid single-presenter frame: composites GDI UI (BGRA8) + 3D viewport (RGBA8) into shared
    // AHardwareBuffer / Vulkan surface (only allowed in HybridVulkanSharedDevice mode).
    PresentStatus present_hybrid_frame(const uint8_t* gdi_bgra, uint32_t gdi_w, uint32_t gdi_h,
                                       const uint8_t* viewport_rgba, uint32_t vp_w, uint32_t vp_h,
                                       const ViewportRect& vp_dest);

    // Read back the latest presented RGBA8 composite frame (including from real AHardwareBuffer when active).
    bool readback_composed_rgba8(uint32_t* out_w, uint32_t* out_h, std::vector<uint8_t>& out_rgba) const;

    HybridCompositorStats stats() const;
    void reset_for_tests();

private:
    HybridCompositor() = default;
    ~HybridCompositor();

    bool allocate_ahb_locked(uint32_t width, uint32_t height);
    void release_ahb_locked();

    mutable std::mutex mu_;
    uint64_t surface_token_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    PresentMode mode_ = PresentMode::CpuGdiOnly;
    bool shared_vk_device_bound_ = false;
    bool ahb_active_ = false;
    void* ahb_handle_ = nullptr; // AHardwareBuffer*
    uint32_t ahb_stride_pixels_ = 0;
    std::vector<uint8_t> composed_rgba_;

    uint64_t cpu_gdi_presents_ = 0;
    uint64_t hybrid_presents_ = 0;
    uint64_t rejected_dual_owner_attempts_ = 0;
    uint64_t mode_switches_ = 0;
};

} // namespace recomp::gfx
