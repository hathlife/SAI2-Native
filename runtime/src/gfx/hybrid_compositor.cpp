// WP4.3: GDI + 3D Hybrid Single-Presenter Compositor (Decision D-04).
// Uses Android AHardwareBuffer (libandroid.so API 29+) + shared VkDevice handles from WP4.1
// to guarantee single-presenter ownership and prevent ANativeWindow EINVAL conflicts.

#include "hybrid_compositor.hpp"
#include "d3d11_dxvk_proxy.hpp"

#include <algorithm>
#include <cstring>

#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#define RECOMP_HAS_AHB 1
#endif

namespace recomp::gfx {

namespace {

#if defined(RECOMP_HAS_AHB)
struct AhbApi {
    void* lib = nullptr;
    bool loaded = false;
    int (*allocate)(const AHardwareBuffer_Desc*, AHardwareBuffer**) = nullptr;
    void (*describe)(const AHardwareBuffer*, AHardwareBuffer_Desc*) = nullptr;
    int (*lock)(AHardwareBuffer*, uint64_t, int32_t, const ARect*, void**) = nullptr;
    int (*unlock)(AHardwareBuffer*, int32_t*) = nullptr;
    void (*release)(AHardwareBuffer*) = nullptr;

    bool init() {
        if (loaded) return allocate != nullptr;
        loaded = true;
        lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return false;
        allocate = reinterpret_cast<decltype(allocate)>(dlsym(lib, "AHardwareBuffer_allocate"));
        describe = reinterpret_cast<decltype(describe)>(dlsym(lib, "AHardwareBuffer_describe"));
        lock = reinterpret_cast<decltype(lock)>(dlsym(lib, "AHardwareBuffer_lock"));
        unlock = reinterpret_cast<decltype(unlock)>(dlsym(lib, "AHardwareBuffer_unlock"));
        release = reinterpret_cast<decltype(release)>(dlsym(lib, "AHardwareBuffer_release"));
        if (!allocate || !describe || !lock || !unlock || !release) {
            allocate = nullptr;
            return false;
        }
        return true;
    }
};

AhbApi& ahb_api() {
    static AhbApi api;
    return api;
}
#endif

} // namespace

HybridCompositor::~HybridCompositor() {
    std::lock_guard<std::mutex> lk(mu_);
    release_ahb_locked();
}

void HybridCompositor::release_ahb_locked() {
#if defined(RECOMP_HAS_AHB)
    if (ahb_handle_) {
        if (ahb_api().release) {
            ahb_api().release(reinterpret_cast<AHardwareBuffer*>(ahb_handle_));
        }
        ahb_handle_ = nullptr;
    }
#endif
    ahb_active_ = false;
    ahb_stride_pixels_ = 0;
}

bool HybridCompositor::allocate_ahb_locked(uint32_t width, uint32_t height) {
    release_ahb_locked();
#if defined(RECOMP_HAS_AHB)
    if (width == 0 || height == 0) return false;
    auto& api = ahb_api();
    if (!api.init()) return false;

    AHardwareBuffer_Desc desc{};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    AHardwareBuffer* buf = nullptr;
    if (api.allocate(&desc, &buf) != 0 || !buf) return false;

    AHardwareBuffer_Desc actual{};
    api.describe(buf, &actual);
    ahb_handle_ = buf;
    ahb_stride_pixels_ = actual.stride > 0 ? actual.stride : width;
    ahb_active_ = true;
    return true;
#else
    (void)width;
    (void)height;
    return false;
#endif
}

PresentStatus HybridCompositor::attach_surface(uint64_t surface_token, uint32_t width, uint32_t height,
                                               PresentMode initial_mode) {
    if (surface_token == 0 || width == 0 || height == 0) return PresentStatus::InvalidSurface;
    std::lock_guard<std::mutex> lk(mu_);
    release_ahb_locked();
    surface_token_ = surface_token;
    width_ = width;
    height_ = height;
    mode_ = initial_mode;
    composed_rgba_.assign(static_cast<size_t>(width) * height * 4u, 0u);
    shared_vk_device_bound_ = false;

    if (initial_mode == PresentMode::HybridVulkanSharedDevice) {
        const auto vk = get_shared_vulkan_handles();
        shared_vk_device_bound_ = vk.hardware_vulkan_ready && (vk.vk_device != nullptr);
        allocate_ahb_locked(width, height);
    }
    return PresentStatus::Ok;
}

PresentStatus HybridCompositor::switch_mode(PresentMode new_mode) {
    std::lock_guard<std::mutex> lk(mu_);
    if (surface_token_ == 0 || width_ == 0 || height_ == 0) return PresentStatus::InvalidSurface;
    if (mode_ == new_mode) return PresentStatus::Ok;

    // Tear down prior presenter ownership before binding new mode (prevents ANativeWindow EINVAL).
    release_ahb_locked();
    shared_vk_device_bound_ = false;
    mode_ = new_mode;
    mode_switches_++;

    if (new_mode == PresentMode::HybridVulkanSharedDevice) {
        const auto vk = get_shared_vulkan_handles();
        shared_vk_device_bound_ = vk.hardware_vulkan_ready && (vk.vk_device != nullptr);
        allocate_ahb_locked(width_, height_);
    }
    return PresentStatus::Ok;
}

PresentStatus HybridCompositor::try_present_cpu_gdi_direct(const uint8_t* gdi_bgra, uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lk(mu_);
    if (surface_token_ == 0 || !gdi_bgra || width == 0 || height == 0) return PresentStatus::InvalidSurface;
    if (mode_ != PresentMode::CpuGdiOnly) {
        // Guard: NEVER allow ANativeWindow_lock while Hybrid Vulkan presenter owns the surface!
        rejected_dual_owner_attempts_++;
        return PresentStatus::RejectedOwnershipConflict;
    }
    const uint32_t cw = std::min(width, width_);
    const uint32_t ch = std::min(height, height_);
    for (uint32_t y = 0; y < ch; ++y) {
        for (uint32_t x = 0; x < cw; ++x) {
            const size_t si = (static_cast<size_t>(y) * width + x) * 4u;
            const size_t di = (static_cast<size_t>(y) * width_ + x) * 4u;
            composed_rgba_[di + 0] = gdi_bgra[si + 2]; // B -> R
            composed_rgba_[di + 1] = gdi_bgra[si + 1]; // G -> G
            composed_rgba_[di + 2] = gdi_bgra[si + 0]; // R -> B
            composed_rgba_[di + 3] = 255u;
        }
    }
    cpu_gdi_presents_++;
    return PresentStatus::Ok;
}

PresentStatus HybridCompositor::present_hybrid_frame(const uint8_t* gdi_bgra, uint32_t gdi_w, uint32_t gdi_h,
                                                     const uint8_t* viewport_rgba, uint32_t vp_w, uint32_t vp_h,
                                                     const ViewportRect& vp_dest) {
    std::lock_guard<std::mutex> lk(mu_);
    if (surface_token_ == 0 || width_ == 0 || height_ == 0) return PresentStatus::InvalidSurface;
    if (mode_ != PresentMode::HybridVulkanSharedDevice) {
        rejected_dual_owner_attempts_++;
        return PresentStatus::RejectedOwnershipConflict;
    }

    // 1. Base layer: GDI CPU UI (toolbars, menus, borders) converted BGRA8 -> RGBA8
    if (gdi_bgra && gdi_w > 0 && gdi_h > 0) {
        const uint32_t cw = std::min(gdi_w, width_);
        const uint32_t ch = std::min(gdi_h, height_);
        for (uint32_t y = 0; y < ch; ++y) {
            for (uint32_t x = 0; x < cw; ++x) {
                const size_t si = (static_cast<size_t>(y) * gdi_w + x) * 4u;
                const size_t di = (static_cast<size_t>(y) * width_ + x) * 4u;
                composed_rgba_[di + 0] = gdi_bgra[si + 2];
                composed_rgba_[di + 1] = gdi_bgra[si + 1];
                composed_rgba_[di + 2] = gdi_bgra[si + 0];
                composed_rgba_[di + 3] = gdi_bgra[si + 3];
            }
        }
    }

    // 2. Embedded 3D viewport layer (D3D11 SwapChain / OpenGL RGBA8) composited at vp_dest
    if (viewport_rgba && vp_w > 0 && vp_h > 0 && vp_dest.width > 0 && vp_dest.height > 0) {
        const int32_t x0 = std::max<int32_t>(0, vp_dest.x);
        const int32_t y0 = std::max<int32_t>(0, vp_dest.y);
        const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(width_), vp_dest.x + vp_dest.width);
        const int32_t y1 = std::min<int32_t>(static_cast<int32_t>(height_), vp_dest.y + vp_dest.height);
        for (int32_t y = y0; y < y1; ++y) {
            const uint32_t sy = static_cast<uint32_t>(
                std::min<int64_t>(vp_h - 1, (static_cast<int64_t>(y - vp_dest.y) * vp_h) / vp_dest.height));
            for (int32_t x = x0; x < x1; ++x) {
                const uint32_t sx = static_cast<uint32_t>(
                    std::min<int64_t>(vp_w - 1, (static_cast<int64_t>(x - vp_dest.x) * vp_w) / vp_dest.width));
                const size_t si = (static_cast<size_t>(sy) * vp_w + sx) * 4u;
                const size_t di = (static_cast<size_t>(y) * width_ + static_cast<size_t>(x)) * 4u;
                std::memcpy(&composed_rgba_[di], &viewport_rgba[si], 4u);
            }
        }
    }

    // 3. Upload composed frame into Android AHardwareBuffer (zero-copy GPU-sampled surface transport)
#if defined(RECOMP_HAS_AHB)
    if (ahb_active_ && ahb_handle_) {
        void* dst = nullptr;
        if (ahb_api().lock(reinterpret_cast<AHardwareBuffer*>(ahb_handle_),
                           AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst) == 0 && dst) {
            auto* dst_bytes = static_cast<uint8_t*>(dst);
            const size_t src_row_bytes = static_cast<size_t>(width_) * 4u;
            const size_t dst_row_bytes = static_cast<size_t>(ahb_stride_pixels_) * 4u;
            for (uint32_t y = 0; y < height_; ++y) {
                std::memcpy(dst_bytes + y * dst_row_bytes, composed_rgba_.data() + y * src_row_bytes, src_row_bytes);
            }
            ahb_api().unlock(reinterpret_cast<AHardwareBuffer*>(ahb_handle_), nullptr);
        }
    }
#endif

    hybrid_presents_++;
    return PresentStatus::Ok;
}

bool HybridCompositor::readback_composed_rgba8(uint32_t* out_w, uint32_t* out_h,
                                               std::vector<uint8_t>& out_rgba) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (width_ == 0 || height_ == 0) return false;
    if (out_w) *out_w = width_;
    if (out_h) *out_h = height_;

#if defined(RECOMP_HAS_AHB)
    if (ahb_active_ && ahb_handle_) {
        void* src = nullptr;
        if (ahb_api().lock(reinterpret_cast<AHardwareBuffer*>(ahb_handle_),
                           AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &src) == 0 && src) {
            out_rgba.resize(static_cast<size_t>(width_) * height_ * 4u);
            const auto* src_bytes = static_cast<const uint8_t*>(src);
            const size_t dst_row_bytes = static_cast<size_t>(width_) * 4u;
            const size_t src_row_bytes = static_cast<size_t>(ahb_stride_pixels_) * 4u;
            for (uint32_t y = 0; y < height_; ++y) {
                std::memcpy(out_rgba.data() + y * dst_row_bytes, src_bytes + y * src_row_bytes, dst_row_bytes);
            }
            ahb_api().unlock(reinterpret_cast<AHardwareBuffer*>(ahb_handle_), nullptr);
            return true;
        }
    }
#endif
    out_rgba = composed_rgba_;
    return !out_rgba.empty();
}

HybridCompositorStats HybridCompositor::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    HybridCompositorStats s{};
    s.active_mode = mode_;
    s.shared_vk_device_bound = shared_vk_device_bound_;
    s.ahb_zero_copy_active = ahb_active_;
    s.surface_width = width_;
    s.surface_height = height_;
    s.cpu_gdi_presents = cpu_gdi_presents_;
    s.hybrid_presents = hybrid_presents_;
    s.rejected_dual_owner_attempts = rejected_dual_owner_attempts_;
    s.mode_switches = mode_switches_;
    return s;
}

void HybridCompositor::reset_for_tests() {
    std::lock_guard<std::mutex> lk(mu_);
    release_ahb_locked();
    surface_token_ = 0;
    width_ = 0;
    height_ = 0;
    mode_ = PresentMode::CpuGdiOnly;
    shared_vk_device_bound_ = false;
    composed_rgba_.clear();
    cpu_gdi_presents_ = 0;
    hybrid_presents_ = 0;
    rejected_dual_owner_attempts_ = 0;
    mode_switches_ = 0;
}

} // namespace recomp::gfx
