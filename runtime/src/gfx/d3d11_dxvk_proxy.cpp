// WP4.1: D3D11 / DXGI -> Android Vulkan HLE Proxy (Appendix J.1.1).
// Loads Android system libvulkan.so dynamically (zero static link bloat for CPU GDI apps like SAI 2),
// exposes low-39-bit no-TBI GuestComProxy objects, enforces 39-bit VA guard with transparent shadow
// copy-back on ID3D11DeviceContext::Map/Unmap, and persists VkPipelineCache for mobile TBDR GPUs.

#include "d3d11_dxvk_proxy.hpp"
#include "guest_heap.hpp"
#include "module_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#endif

#if defined(__has_include)
#if __has_include(<vulkan/vulkan.h>)
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define RECOMP_HAS_VULKAN_HEADER 1
#endif
#endif

namespace recomp::gfx {

namespace {

inline constexpr int32_t kSOk = 0;
inline constexpr int32_t kEFail = static_cast<int32_t>(0x80004005u);
inline constexpr int32_t kEInvalidArg = static_cast<int32_t>(0x80070057u);
inline constexpr int32_t kEOutOfMemory = static_cast<int32_t>(0x8007000Eu);
inline constexpr uint32_t kD3dFeatureLevel11_0 = 0xB000u;

enum class ProxyKind : uint32_t {
    DxgiFactory = 1,
    DxgiSwapChain = 2,
    D3D11Device = 3,
    D3D11DeviceContext = 4,
    D3D11Buffer = 5,
    D3D11Texture2D = 6,
    D3D11RenderTargetView = 7,
    D3D11Shader = 8,
};

// Strictly allocated in low-39-bit no-TBI GuestHeapManager so Guest code can dereference
// COM interfaces and indirect vtable calls safely. Native Vulkan pointers NEVER leak here.
struct GuestComProxy {
    uint64_t lpVtbl;      // +0x00: low-39-bit COM vtable array
    ProxyKind kind;       // +0x08
    uint32_t ref_count;   // +0x0C
    uint64_t native_id;   // +0x10: opaque native handle into internal table
};

static_assert(offsetof(GuestComProxy, lpVtbl) == 0);
static_assert(sizeof(GuestComProxy) == 24);

inline bool is_low39_va(uint64_t va) noexcept {
    return va != 0 && (va >> kGuestVaBits) == 0;
}

inline uint8_t float_to_u8(float v) noexcept {
    const float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(c * 255.0f));
}

// ============================================================================
// Dynamic Android libvulkan.so Backend (Shared VkDevice for WP4.1 & WP4.3)
// ============================================================================
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))

struct VkApi {
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkCreateDevice vkCreateDevice = nullptr;

    // Device-level
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers vkFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;
    PFN_vkQueueWaitIdle vkQueueWaitIdle = nullptr;
    PFN_vkCreateBuffer vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkMapMemory vkMapMemory = nullptr;
    PFN_vkUnmapMemory vkUnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges vkFlushMappedMemoryRanges = nullptr;
    PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
    PFN_vkCreatePipelineCache vkCreatePipelineCache = nullptr;
    PFN_vkDestroyPipelineCache vkDestroyPipelineCache = nullptr;
    PFN_vkGetPipelineCacheData vkGetPipelineCacheData = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdClearColorImage vkCmdClearColorImage = nullptr;
    PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
};

struct VkBackend {
    VkApi fn{};
    bool initialized = false;
    bool hw_ready = false;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    size_t pipeline_cache_bytes = 0;
    bool pipeline_cache_reloaded = false;

    uint32_t find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags req) const noexcept {
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((type_bits & (1u << i)) && ((mem_props.memoryTypes[i].propertyFlags & req) == req)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    bool init(const DxvkMobileConfig& cfg) {
        if (initialized) return hw_ready;
        initialized = true;

        fn.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!fn.lib) fn.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!fn.lib) return false;

        fn.vkGetInstanceProcAddr =
            reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(fn.lib, "vkGetInstanceProcAddr"));
        if (!fn.vkGetInstanceProcAddr) return false;

        fn.vkCreateInstance =
            reinterpret_cast<PFN_vkCreateInstance>(fn.vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!fn.vkCreateInstance) return false;

        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "SAI2-Native-DXVK-HLE";
        app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        app_info.pEngineName = "SAI2-Native";
        app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        app_info.apiVersion = VK_API_VERSION_1_1;

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app_info;
        if (fn.vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
            return false;
        }

        auto load_inst = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(
                fn.vkGetInstanceProcAddr(instance, name));
            return dst != nullptr;
        };
        if (!load_inst(fn.vkDestroyInstance, "vkDestroyInstance") ||
            !load_inst(fn.vkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices") ||
            !load_inst(fn.vkGetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties") ||
            !load_inst(fn.vkGetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties") ||
            !load_inst(fn.vkGetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties") ||
            !load_inst(fn.vkCreateDevice, "vkCreateDevice") ||
            !load_inst(fn.vkGetDeviceProcAddr, "vkGetDeviceProcAddr")) {
            return false;
        }

        uint32_t dev_count = 0;
        if (fn.vkEnumeratePhysicalDevices(instance, &dev_count, nullptr) != VK_SUCCESS || dev_count == 0) {
            return false;
        }
        std::vector<VkPhysicalDevice> devs(dev_count);
        if (fn.vkEnumeratePhysicalDevices(instance, &dev_count, devs.data()) != VK_SUCCESS) {
            return false;
        }
        phys = devs[0];
        fn.vkGetPhysicalDeviceProperties(phys, &props);
        fn.vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);

        uint32_t qf_count = 0;
        fn.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        fn.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
        bool found_qf = false;
        for (uint32_t i = 0; i < qf_count; ++i) {
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                queue_family = i;
                found_qf = true;
                break;
            }
        }
        if (!found_qf) return false;

        float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queue_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &q_prio;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (fn.vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS || device == VK_NULL_HANDLE) {
            return false;
        }

        auto load_dev = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(
                fn.vkGetDeviceProcAddr(device, name));
            return dst != nullptr;
        };
        if (!load_dev(fn.vkDestroyDevice, "vkDestroyDevice") ||
            !load_dev(fn.vkGetDeviceQueue, "vkGetDeviceQueue") ||
            !load_dev(fn.vkCreateCommandPool, "vkCreateCommandPool") ||
            !load_dev(fn.vkDestroyCommandPool, "vkDestroyCommandPool") ||
            !load_dev(fn.vkAllocateCommandBuffers, "vkAllocateCommandBuffers") ||
            !load_dev(fn.vkFreeCommandBuffers, "vkFreeCommandBuffers") ||
            !load_dev(fn.vkBeginCommandBuffer, "vkBeginCommandBuffer") ||
            !load_dev(fn.vkEndCommandBuffer, "vkEndCommandBuffer") ||
            !load_dev(fn.vkResetCommandBuffer, "vkResetCommandBuffer") ||
            !load_dev(fn.vkCreateFence, "vkCreateFence") ||
            !load_dev(fn.vkDestroyFence, "vkDestroyFence") ||
            !load_dev(fn.vkWaitForFences, "vkWaitForFences") ||
            !load_dev(fn.vkResetFences, "vkResetFences") ||
            !load_dev(fn.vkQueueSubmit, "vkQueueSubmit") ||
            !load_dev(fn.vkQueueWaitIdle, "vkQueueWaitIdle") ||
            !load_dev(fn.vkCreateBuffer, "vkCreateBuffer") ||
            !load_dev(fn.vkDestroyBuffer, "vkDestroyBuffer") ||
            !load_dev(fn.vkGetBufferMemoryRequirements, "vkGetBufferMemoryRequirements") ||
            !load_dev(fn.vkBindBufferMemory, "vkBindBufferMemory") ||
            !load_dev(fn.vkCreateImage, "vkCreateImage") ||
            !load_dev(fn.vkDestroyImage, "vkDestroyImage") ||
            !load_dev(fn.vkGetImageMemoryRequirements, "vkGetImageMemoryRequirements") ||
            !load_dev(fn.vkBindImageMemory, "vkBindImageMemory") ||
            !load_dev(fn.vkAllocateMemory, "vkAllocateMemory") ||
            !load_dev(fn.vkFreeMemory, "vkFreeMemory") ||
            !load_dev(fn.vkMapMemory, "vkMapMemory") ||
            !load_dev(fn.vkUnmapMemory, "vkUnmapMemory") ||
            !load_dev(fn.vkFlushMappedMemoryRanges, "vkFlushMappedMemoryRanges") ||
            !load_dev(fn.vkInvalidateMappedMemoryRanges, "vkInvalidateMappedMemoryRanges") ||
            !load_dev(fn.vkCreatePipelineCache, "vkCreatePipelineCache") ||
            !load_dev(fn.vkDestroyPipelineCache, "vkDestroyPipelineCache") ||
            !load_dev(fn.vkGetPipelineCacheData, "vkGetPipelineCacheData") ||
            !load_dev(fn.vkCmdPipelineBarrier, "vkCmdPipelineBarrier") ||
            !load_dev(fn.vkCmdClearColorImage, "vkCmdClearColorImage") ||
            !load_dev(fn.vkCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer") ||
            !load_dev(fn.vkCmdCopyBufferToImage, "vkCmdCopyBufferToImage")) {
            return false;
        }

        fn.vkGetDeviceQueue(device, queue_family, 0, &queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queue_family;
        if (fn.vkCreateCommandPool(device, &cpci, nullptr, &cmd_pool) != VK_SUCCESS) return false;

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (fn.vkAllocateCommandBuffers(device, &cbai, &cmd_buf) != VK_SUCCESS) return false;

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (fn.vkCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS) return false;

        // Mobile GPU VkPipelineCache (reload existing cache blob if available)
        std::vector<uint8_t> init_cache;
        if (!cfg.pipeline_cache_path.empty()) {
            std::ifstream in(cfg.pipeline_cache_path, std::ios::binary | std::ios::ate);
            if (in.good()) {
                const auto sz = in.tellg();
                if (sz > 0) {
                    init_cache.resize(static_cast<size_t>(sz));
                    in.seekg(0);
                    in.read(reinterpret_cast<char*>(init_cache.data()), sz);
                    pipeline_cache_reloaded = true;
                }
            }
        }
        VkPipelineCacheCreateInfo pcci{};
        pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        pcci.initialDataSize = init_cache.size();
        pcci.pInitialData = init_cache.empty() ? nullptr : init_cache.data();
        if (fn.vkCreatePipelineCache(device, &pcci, nullptr, &pipeline_cache) == VK_SUCCESS) {
            size_t data_sz = 0;
            if (fn.vkGetPipelineCacheData(device, pipeline_cache, &data_sz, nullptr) == VK_SUCCESS) {
                pipeline_cache_bytes = data_sz;
            }
        }

        hw_ready = true;
        return true;
    }

    bool submit_and_wait() {
        if (!hw_ready) return false;
        fn.vkResetFences(device, 1, &fence);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_buf;
        if (fn.vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) return false;
        return fn.vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ULL) == VK_SUCCESS;
    }

    bool create_host_buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkBuffer* out_buf,
                            VkDeviceMemory* out_mem, bool* out_coherent) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = std::max<VkDeviceSize>(bytes, 16);
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (fn.vkCreateBuffer(device, &bci, nullptr, out_buf) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        fn.vkGetBufferMemoryRequirements(device, *out_buf, &req);
        uint32_t mt = find_mem_type(req.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        bool coh = true;
        if (mt == UINT32_MAX) {
            mt = find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            coh = false;
        }
        if (mt == UINT32_MAX) {
            fn.vkDestroyBuffer(device, *out_buf, nullptr);
            *out_buf = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (fn.vkAllocateMemory(device, &mai, nullptr, out_mem) != VK_SUCCESS) {
            fn.vkDestroyBuffer(device, *out_buf, nullptr);
            *out_buf = VK_NULL_HANDLE;
            return false;
        }
        if (fn.vkBindBufferMemory(device, *out_buf, *out_mem, 0) != VK_SUCCESS) {
            fn.vkFreeMemory(device, *out_mem, nullptr);
            fn.vkDestroyBuffer(device, *out_buf, nullptr);
            *out_buf = VK_NULL_HANDLE;
            *out_mem = VK_NULL_HANDLE;
            return false;
        }
        if (out_coherent) *out_coherent = coh;
        return true;
    }

    bool create_color_image(uint32_t w, uint32_t h, VkImage* out_img, VkDeviceMemory* out_mem) {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (fn.vkCreateImage(device, &ici, nullptr, out_img) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        fn.vkGetImageMemoryRequirements(device, *out_img, &req);
        uint32_t mt = find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = find_mem_type(req.memoryTypeBits, 0);
        if (mt == UINT32_MAX) {
            fn.vkDestroyImage(device, *out_img, nullptr);
            *out_img = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (fn.vkAllocateMemory(device, &mai, nullptr, out_mem) != VK_SUCCESS) {
            fn.vkDestroyImage(device, *out_img, nullptr);
            *out_img = VK_NULL_HANDLE;
            return false;
        }
        if (fn.vkBindImageMemory(device, *out_img, *out_mem, 0) != VK_SUCCESS) {
            fn.vkFreeMemory(device, *out_mem, nullptr);
            fn.vkDestroyImage(device, *out_img, nullptr);
            *out_img = VK_NULL_HANDLE;
            *out_mem = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }

    bool gpu_clear_image(VkImage img, VkImageLayout* cur_layout, const float rgba[4]) {
        if (!hw_ready || img == VK_NULL_HANDLE) return false;
        fn.vkResetCommandBuffer(cmd_buf, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (fn.vkBeginCommandBuffer(cmd_buf, &bi) != VK_SUCCESS) return false;

        VkImageMemoryBarrier bar{};
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout = *cur_layout;
        bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = img;
        bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        bar.srcAccessMask = (*cur_layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0u : VK_ACCESS_MEMORY_READ_BIT;
        bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        fn.vkCmdPipelineBarrier(cmd_buf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &bar);

        VkClearColorValue cc{};
        cc.float32[0] = rgba[0];
        cc.float32[1] = rgba[1];
        cc.float32[2] = rgba[2];
        cc.float32[3] = rgba[3];
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        fn.vkCmdClearColorImage(cmd_buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);

        *cur_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        if (fn.vkEndCommandBuffer(cmd_buf) != VK_SUCCESS) return false;
        return submit_and_wait();
    }

    bool gpu_readback_image(VkImage img, VkImageLayout* cur_layout, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out_rgba) {
        if (!hw_ready || img == VK_NULL_HANDLE) return false;
        const VkDeviceSize total = static_cast<VkDeviceSize>(w) * h * 4ULL;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory smem = VK_NULL_HANDLE;
        bool coh = true;
        if (!create_host_buffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &staging, &smem, &coh)) {
            return false;
        }

        fn.vkResetCommandBuffer(cmd_buf, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        fn.vkBeginCommandBuffer(cmd_buf, &bi);

        VkImageMemoryBarrier bar{};
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout = *cur_layout;
        bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = img;
        bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        fn.vkCmdPipelineBarrier(cmd_buf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &bar);

        VkBufferImageCopy reg{};
        reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.imageExtent = {w, h, 1};
        fn.vkCmdCopyImageToBuffer(cmd_buf, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &reg);
        *cur_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        fn.vkEndCommandBuffer(cmd_buf);

        bool ok = submit_and_wait();
        if (ok) {
            void* mapped = nullptr;
            if (fn.vkMapMemory(device, smem, 0, total, 0, &mapped) == VK_SUCCESS && mapped) {
                if (!coh) {
                    VkMappedMemoryRange mr{};
                    mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                    mr.memory = smem;
                    mr.offset = 0;
                    mr.size = VK_WHOLE_SIZE;
                    fn.vkInvalidateMappedMemoryRanges(device, 1, &mr);
                }
                out_rgba.resize(static_cast<size_t>(total));
                std::memcpy(out_rgba.data(), mapped, static_cast<size_t>(total));
                fn.vkUnmapMemory(device, smem);
            } else {
                ok = false;
            }
        }
        fn.vkDestroyBuffer(device, staging, nullptr);
        fn.vkFreeMemory(device, smem, nullptr);
        return ok;
    }

    bool save_pipeline_cache(const std::string& path, size_t* out_bytes) {
        if (!hw_ready || pipeline_cache == VK_NULL_HANDLE || path.empty()) return false;
        size_t sz = 0;
        if (fn.vkGetPipelineCacheData(device, pipeline_cache, &sz, nullptr) != VK_SUCCESS || sz == 0) {
            return false;
        }
        std::vector<uint8_t> blob(sz);
        if (fn.vkGetPipelineCacheData(device, pipeline_cache, &sz, blob.data()) != VK_SUCCESS) {
            return false;
        }
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.good()) return false;
        out.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(sz));
        out.flush();
        pipeline_cache_bytes = sz;
        if (out_bytes) *out_bytes = sz;
        return out.good();
    }
};

#else
struct VkBackend {
    bool initialized = false;
    bool hw_ready = false;
    size_t pipeline_cache_bytes = 0;
    bool pipeline_cache_reloaded = false;
    bool init(const DxvkMobileConfig&) { initialized = true; return false; }
    bool save_pipeline_cache(const std::string&, size_t*) { return false; }
};
#endif

// ============================================================================
// Native Object Table (Never exposed as raw host pointers to Guest)
// ============================================================================
struct NativeBufferObj {
    uint32_t byte_width = 0;
    uint32_t bind_flags = 0;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    VkBuffer vk_buf = VK_NULL_HANDLE;
    VkDeviceMemory vk_mem = VK_NULL_HANDLE;
    bool vk_coherent = true;
#endif
    std::vector<uint8_t> fallback_cpu;
    // Active Map() tracking
    bool mapped = false;
    void* raw_mapped_ptr = nullptr;
    void* shadow_low39_ptr = nullptr;
    uint32_t map_type = 0;
};

struct NativeTexture2DObj {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = kDxgiFormatR8G8B8A8Unorm;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    VkImage vk_img = VK_NULL_HANDLE;
    VkDeviceMemory vk_mem = VK_NULL_HANDLE;
    VkImageLayout vk_layout = VK_IMAGE_LAYOUT_UNDEFINED;
#endif
    std::vector<uint8_t> fallback_rgba;
    float last_clear_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
};

struct NativeRtvObj {
    uint64_t texture_native_id = 0;
};

struct NativeSwapChainObj {
    DxgiSwapChainDesc64 desc{};
    uint64_t backbuffer_tex_native_id = 0;
    uint64_t backbuffer_proxy_va = 0;
    uint64_t present_count = 0;
};

struct NativeContextObj {
    uint64_t bound_rtv_native_id = 0;
    D3d11Viewport64 viewport{};
    uint64_t draw_calls = 0;
};

struct D3d11State {
    std::mutex mu;
    DxvkMobileConfig cfg{};
    VkBackend vk{};
    uint64_t next_native_id = 1;

    std::unordered_map<uint64_t, std::unique_ptr<NativeBufferObj>> buffers;
    std::unordered_map<uint64_t, std::unique_ptr<NativeTexture2DObj>> textures;
    std::unordered_map<uint64_t, std::unique_ptr<NativeRtvObj>> rtvs;
    std::unordered_map<uint64_t, std::unique_ptr<NativeSwapChainObj>> swapchains;
    std::unordered_map<uint64_t, std::unique_ptr<NativeContextObj>> contexts;

    uint64_t live_proxies = 0;
    uint64_t map_calls = 0;
    uint64_t map_low39_direct = 0;
    uint64_t map_shadow_guard_hits = 0;
    uint64_t unmap_shadow_writebacks = 0;
    uint64_t total_presents = 0;
    uint64_t total_draws = 0;

    std::atomic<bool> force_high_va_shadow{false};

    // Low-39-bit synthetic COM vtables (initialized once)
    bool vtables_ready = false;
    uint64_t vtbl_unknown = 0;
    uint64_t vtbl_factory = 0;
    uint64_t vtbl_swapchain = 0;
    uint64_t vtbl_device = 0;
    uint64_t vtbl_context = 0;
};

D3d11State& state() {
    static D3d11State s;
    return s;
}

uint64_t alloc_proxy_locked(D3d11State& st, ProxyKind kind, uint64_t vtbl_va, uint64_t native_id) {
    auto* p = static_cast<GuestComProxy*>(recomp::mem::hle_calloc(1, sizeof(GuestComProxy)));
    if (!p) return 0;
    const uint64_t va = reinterpret_cast<uintptr_t>(p);
    if (!is_low39_va(va)) {
        recomp::mem::hle_free(p);
        return 0;
    }
    p->lpVtbl = vtbl_va;
    p->kind = kind;
    p->ref_count = 1;
    p->native_id = native_id;
    st.live_proxies++;
    return va;
}

void destroy_native_locked(D3d11State& st, ProxyKind kind, uint64_t native_id) {
    switch (kind) {
    case ProxyKind::D3D11Buffer: {
        auto it = st.buffers.find(native_id);
        if (it != st.buffers.end()) {
            auto& b = *it->second;
            if (b.shadow_low39_ptr) {
                recomp::mem::hle_free(b.shadow_low39_ptr);
                b.shadow_low39_ptr = nullptr;
            }
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
            if (st.vk.hw_ready) {
                if (b.mapped && b.vk_mem != VK_NULL_HANDLE) st.vk.fn.vkUnmapMemory(st.vk.device, b.vk_mem);
                if (b.vk_buf != VK_NULL_HANDLE) st.vk.fn.vkDestroyBuffer(st.vk.device, b.vk_buf, nullptr);
                if (b.vk_mem != VK_NULL_HANDLE) st.vk.fn.vkFreeMemory(st.vk.device, b.vk_mem, nullptr);
            }
#endif
            st.buffers.erase(it);
        }
        break;
    }
    case ProxyKind::D3D11Texture2D: {
        auto it = st.textures.find(native_id);
        if (it != st.textures.end()) {
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
            if (st.vk.hw_ready) {
                if (it->second->vk_img != VK_NULL_HANDLE)
                    st.vk.fn.vkDestroyImage(st.vk.device, it->second->vk_img, nullptr);
                if (it->second->vk_mem != VK_NULL_HANDLE)
                    st.vk.fn.vkFreeMemory(st.vk.device, it->second->vk_mem, nullptr);
            }
#endif
            st.textures.erase(it);
        }
        break;
    }
    case ProxyKind::D3D11RenderTargetView:
        st.rtvs.erase(native_id);
        break;
    case ProxyKind::DxgiSwapChain:
        st.swapchains.erase(native_id);
        break;
    case ProxyKind::D3D11DeviceContext:
        st.contexts.erase(native_id);
        break;
    default:
        break;
    }
}

// ============================================================================
// Win64 COM Vtable Thunks (MS x64 ABI: RCX=this, RDX=arg1, R8=arg2, R9=arg3, [RSP+0x28]=arg4...)
// ============================================================================
static inline uint64_t stack_arg(const CPUContext* ctx, uint32_t idx_from_0) noexcept {
    // At HLE stub entry (before simulated RET), [RSP+0x00] = ret_addr, [RSP+0x08..0x27] = shadow space,
    // [RSP+0x28] = 5th arg (index 4), [RSP+0x30] = 6th arg (index 5), etc.
    return recomp::mem_r<uint64_t>(ctx->gpr[4] + 8ULL + static_cast<uint64_t>(idx_from_0) * 8ULL);
}

void thunk_d3d_qi(CPUContext* ctx) {
    const uint64_t self_va = ctx->gpr[1];
    const uint64_t ppv_va = ctx->gpr[8];
    if (!is_low39_va(self_va) || !ppv_va) {
        ctx->gpr[0] = static_cast<uint32_t>(kEInvalidArg);
        return;
    }
    d3d11_proxy_addref(self_va);
    recomp::mem_w<uint64_t>(ppv_va, self_va);
    ctx->gpr[0] = 0ULL;
}

void thunk_d3d_addref(CPUContext* ctx) { ctx->gpr[0] = d3d11_proxy_addref(ctx->gpr[1]); }
void thunk_d3d_release(CPUContext* ctx) { ctx->gpr[0] = d3d11_proxy_release(ctx->gpr[1]); }
void thunk_d3d_noop_ok(CPUContext* ctx) { ctx->gpr[0] = 0ULL; }

void thunk_sc_present(CPUContext* ctx) {
    ctx->gpr[0] = static_cast<uint32_t>(
        dxgi_swapchain_present(ctx->gpr[1], static_cast<uint32_t>(ctx->gpr[2]), static_cast<uint32_t>(ctx->gpr[8])));
}

void thunk_sc_get_buffer(CPUContext* ctx) {
    uint64_t tex_va = 0;
    const int32_t hr = dxgi_swapchain_get_buffer(ctx->gpr[1], static_cast<uint32_t>(ctx->gpr[2]), &tex_va);
    if (hr == kSOk && ctx->gpr[9] != 0) recomp::mem_w<uint64_t>(ctx->gpr[9], tex_va);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_dev_create_buffer(CPUContext* ctx) {
    uint64_t buf_va = 0;
    const auto* desc = reinterpret_cast<const D3d11BufferDesc64*>(static_cast<uintptr_t>(ctx->gpr[2]));
    const auto* init = reinterpret_cast<const D3d11SubresourceData64*>(static_cast<uintptr_t>(ctx->gpr[8]));
    const int32_t hr = d3d11_device_create_buffer(ctx->gpr[1], desc, init, &buf_va);
    if (hr == kSOk && ctx->gpr[9] != 0) recomp::mem_w<uint64_t>(ctx->gpr[9], buf_va);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_dev_create_tex2d(CPUContext* ctx) {
    uint64_t tex_va = 0;
    const auto* desc = reinterpret_cast<const D3d11Texture2DDesc64*>(static_cast<uintptr_t>(ctx->gpr[2]));
    const auto* init = reinterpret_cast<const D3d11SubresourceData64*>(static_cast<uintptr_t>(ctx->gpr[8]));
    const int32_t hr = d3d11_device_create_texture2d(ctx->gpr[1], desc, init, &tex_va);
    if (hr == kSOk && ctx->gpr[9] != 0) recomp::mem_w<uint64_t>(ctx->gpr[9], tex_va);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_dev_create_rtv(CPUContext* ctx) {
    uint64_t rtv_va = 0;
    const int32_t hr = d3d11_device_create_rtv(ctx->gpr[1], ctx->gpr[2], &rtv_va);
    if (hr == kSOk && ctx->gpr[9] != 0) recomp::mem_w<uint64_t>(ctx->gpr[9], rtv_va);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_ctx_draw(CPUContext* ctx) {
    d3d11_context_draw(ctx->gpr[1], static_cast<uint32_t>(ctx->gpr[2]), static_cast<uint32_t>(ctx->gpr[8]));
    ctx->gpr[0] = 0ULL;
}

void thunk_ctx_map(CPUContext* ctx) {
    const uint64_t map_flags = stack_arg(ctx, 4);
    const uint64_t mapped_va = stack_arg(ctx, 5);
    auto* mapped = reinterpret_cast<D3d11MappedSubresource64*>(static_cast<uintptr_t>(mapped_va));
    const int32_t hr = d3d11_context_map(ctx->gpr[1], ctx->gpr[2], static_cast<uint32_t>(ctx->gpr[8]),
                                         static_cast<uint32_t>(ctx->gpr[9]), static_cast<uint32_t>(map_flags), mapped);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_ctx_unmap(CPUContext* ctx) {
    d3d11_context_unmap(ctx->gpr[1], ctx->gpr[2], static_cast<uint32_t>(ctx->gpr[8]));
    ctx->gpr[0] = 0ULL;
}

void thunk_ctx_clear_rtv(CPUContext* ctx) {
    const auto* rgba = reinterpret_cast<const float*>(static_cast<uintptr_t>(ctx->gpr[8]));
    if (rgba) d3d11_context_clear_rtv(ctx->gpr[1], ctx->gpr[2], rgba);
    ctx->gpr[0] = 0ULL;
}

void thunk_ctx_om_set_rtvs(CPUContext* ctx) {
    // OMSetRenderTargets(this, NumViews, ppRenderTargetViews, pDepthStencilView)
    const uint32_t n = static_cast<uint32_t>(ctx->gpr[2]);
    if (n > 0 && ctx->gpr[8] != 0) {
        const uint64_t rtv_va = recomp::mem_r<uint64_t>(ctx->gpr[8]);
        auto& st = state();
        std::lock_guard<std::mutex> lk(st.mu);
        auto* cp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(ctx->gpr[1]));
        auto* rp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(rtv_va));
        if (cp && rp) {
            if (auto it = st.contexts.find(cp->native_id); it != st.contexts.end()) {
                it->second->bound_rtv_native_id = rp->native_id;
            }
        }
    }
    ctx->gpr[0] = 0ULL;
}

void thunk_api_create_dxgi_factory1(CPUContext* ctx) {
    uint64_t fac_va = 0;
    const int32_t hr = hle_CreateDXGIFactory1(&fac_va);
    if (hr == kSOk && ctx->gpr[2] != 0) recomp::mem_w<uint64_t>(ctx->gpr[2], fac_va);
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_api_d3d11_create_device_and_swapchain(CPUContext* ctx) {
    // Win64 D3D11CreateDeviceAndSwapChain:
    // 0:pAdapter(rcx), 1:DriverType(rdx), 2:Software(r8), 3:Flags(r9),
    // 4:pFeatureLevels, 5:FeatureLevels, 6:SDKVersion, 7:pSwapChainDesc,
    // 8:ppSwapChain, 9:ppDevice, 10:pFeatureLevel, 11:ppImmediateContext
    const auto* sc_desc = reinterpret_cast<const DxgiSwapChainDesc64*>(static_cast<uintptr_t>(stack_arg(ctx, 7)));
    const uint64_t pp_sc = stack_arg(ctx, 8);
    const uint64_t pp_dev = stack_arg(ctx, 9);
    const uint64_t p_fl = stack_arg(ctx, 10);
    const uint64_t pp_ctx = stack_arg(ctx, 11);

    uint64_t sc_va = 0, dev_va = 0, ctx_va = 0;
    uint32_t fl = kD3dFeatureLevel11_0;
    const int32_t hr = hle_D3D11CreateDeviceAndSwapChain(sc_desc, &sc_va, &dev_va, &fl, &ctx_va);
    if (hr == kSOk) {
        if (pp_sc) recomp::mem_w<uint64_t>(pp_sc, sc_va);
        if (pp_dev) recomp::mem_w<uint64_t>(pp_dev, dev_va);
        if (p_fl) recomp::mem_w<uint32_t>(p_fl, fl);
        if (pp_ctx) recomp::mem_w<uint64_t>(pp_ctx, ctx_va);
    }
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

void thunk_api_d3d11_create_device(CPUContext* ctx) {
    const uint64_t pp_dev = stack_arg(ctx, 7);
    const uint64_t p_fl = stack_arg(ctx, 8);
    const uint64_t pp_ctx = stack_arg(ctx, 9);
    uint64_t dev_va = 0, ctx_va = 0;
    uint32_t fl = kD3dFeatureLevel11_0;
    const int32_t hr = hle_D3D11CreateDevice(&dev_va, &fl, &ctx_va);
    if (hr == kSOk) {
        if (pp_dev) recomp::mem_w<uint64_t>(pp_dev, dev_va);
        if (p_fl) recomp::mem_w<uint32_t>(p_fl, fl);
        if (pp_ctx) recomp::mem_w<uint64_t>(pp_ctx, ctx_va);
    }
    ctx->gpr[0] = static_cast<uint32_t>(hr);
}

uint64_t alloc_vtbl(size_t slots, uint64_t default_stub) {
    auto* tbl = static_cast<uint64_t*>(recomp::mem::hle_calloc(slots, sizeof(uint64_t)));
    if (!tbl) return 0;
    for (size_t i = 0; i < slots; ++i) tbl[i] = default_stub;
    return reinterpret_cast<uintptr_t>(tbl);
}

void ensure_vtables_locked(D3d11State& st) {
    if (st.vtables_ready) return;
    auto& mm = recomp::ldr::ModuleManager::instance();
    mm.register_hle_module("d3d11_com_vtbl.dll");
    const uint64_t s_qi = mm.register_hle_export("d3d11_com_vtbl.dll", "IUnknown_QI", &thunk_d3d_qi);
    const uint64_t s_ar = mm.register_hle_export("d3d11_com_vtbl.dll", "IUnknown_AddRef", &thunk_d3d_addref);
    const uint64_t s_rl = mm.register_hle_export("d3d11_com_vtbl.dll", "IUnknown_Release", &thunk_d3d_release);
    const uint64_t s_ok = mm.register_hle_export("d3d11_com_vtbl.dll", "Com_NoopOk", &thunk_d3d_noop_ok);

    const uint64_t s_present = mm.register_hle_export("d3d11_com_vtbl.dll", "IDXGISwapChain_Present", &thunk_sc_present);
    const uint64_t s_getbuf = mm.register_hle_export("d3d11_com_vtbl.dll", "IDXGISwapChain_GetBuffer", &thunk_sc_get_buffer);
    const uint64_t s_cbuf = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11Device_CreateBuffer", &thunk_dev_create_buffer);
    const uint64_t s_ctex = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11Device_CreateTexture2D", &thunk_dev_create_tex2d);
    const uint64_t s_crtv = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11Device_CreateRTV", &thunk_dev_create_rtv);
    const uint64_t s_draw = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11DeviceContext_Draw", &thunk_ctx_draw);
    const uint64_t s_map = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11DeviceContext_Map", &thunk_ctx_map);
    const uint64_t s_unmap = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11DeviceContext_Unmap", &thunk_ctx_unmap);
    const uint64_t s_omrtv = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11DeviceContext_OMSetRTVs", &thunk_ctx_om_set_rtvs);
    const uint64_t s_clear = mm.register_hle_export("d3d11_com_vtbl.dll", "ID3D11DeviceContext_ClearRTV", &thunk_ctx_clear_rtv);

    st.vtbl_unknown = alloc_vtbl(16, s_ok);
    auto* u = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(st.vtbl_unknown));
    u[0] = s_qi; u[1] = s_ar; u[2] = s_rl;

    st.vtbl_factory = alloc_vtbl(16, s_ok);
    auto* f = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(st.vtbl_factory));
    f[0] = s_qi; f[1] = s_ar; f[2] = s_rl;

    st.vtbl_swapchain = alloc_vtbl(20, s_ok);
    auto* sc = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(st.vtbl_swapchain));
    sc[0] = s_qi; sc[1] = s_ar; sc[2] = s_rl;
    sc[8] = s_present;
    sc[9] = s_getbuf;

    st.vtbl_device = alloc_vtbl(44, s_ok);
    auto* dev = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(st.vtbl_device));
    dev[0] = s_qi; dev[1] = s_ar; dev[2] = s_rl;
    dev[3] = s_cbuf;
    dev[5] = s_ctex;
    dev[9] = s_crtv;

    st.vtbl_context = alloc_vtbl(116, s_ok);
    auto* dc = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(st.vtbl_context));
    dc[0] = s_qi; dc[1] = s_ar; dc[2] = s_rl;
    dc[13] = s_draw;
    dc[14] = s_map;
    dc[15] = s_unmap;
    dc[33] = s_omrtv;
    dc[50] = s_clear;

    st.vtables_ready = true;
}

} // namespace

bool d3d11_dxvk_available() noexcept {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.vk.init(st.cfg);
}

void configure_dxvk_mobile(const DxvkMobileConfig& cfg) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.cfg = cfg;
}

void register_d3d11_dxgi_hle() {
    auto& mm = recomp::ldr::ModuleManager::instance();
    mm.register_hle_module("d3d11.dll");
    mm.register_hle_module("dxgi.dll");
    mm.register_hle_export("d3d11.dll", "D3D11CreateDevice", &thunk_api_d3d11_create_device);
    mm.register_hle_export("d3d11.dll", "D3D11CreateDeviceAndSwapChain", &thunk_api_d3d11_create_device_and_swapchain);
    mm.register_hle_export("dxgi.dll", "CreateDXGIFactory", &thunk_api_create_dxgi_factory1);
    mm.register_hle_export("dxgi.dll", "CreateDXGIFactory1", &thunk_api_create_dxgi_factory1);

    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);
}

VulkanSharedHandles get_shared_vulkan_handles() {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.vk.init(st.cfg);
    VulkanSharedHandles h{};
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    h.hardware_vulkan_ready = st.vk.hw_ready;
    if (st.vk.hw_ready) {
        h.vk_instance = reinterpret_cast<void*>(st.vk.instance);
        h.vk_physical_device = reinterpret_cast<void*>(st.vk.phys);
        h.vk_device = reinterpret_cast<void*>(st.vk.device);
        h.vk_queue = reinterpret_cast<void*>(st.vk.queue);
        h.graphics_queue_family = st.vk.queue_family;
        h.vendor_id = st.vk.props.vendorID;
        h.device_id = st.vk.props.deviceID;
        h.api_version = st.vk.props.apiVersion;
        h.device_name = st.vk.props.deviceName;
    }
#endif
    return h;
}

D3d11ProxyStats get_d3d11_proxy_stats() {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    D3d11ProxyStats s{};
    s.vulkan_hw_active = st.vk.hw_ready;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready) {
        s.gpu_name = st.vk.props.deviceName;
        s.vendor_id = st.vk.props.vendorID;
        s.device_id = st.vk.props.deviceID;
        s.api_version = st.vk.props.apiVersion;
    }
#endif
    s.live_proxies = st.live_proxies;
    s.map_calls = st.map_calls;
    s.map_low39_direct = st.map_low39_direct;
    s.map_shadow_guard_hits = st.map_shadow_guard_hits;
    s.unmap_shadow_writebacks = st.unmap_shadow_writebacks;
    s.present_frames = st.total_presents;
    s.draw_calls = st.total_draws;
    s.pipeline_cache_bytes = st.vk.pipeline_cache_bytes;
    s.pipeline_cache_reloaded = st.vk.pipeline_cache_reloaded;
    return s;
}

void set_force_high_va_map_shadow_for_test(bool enable) noexcept {
    state().force_high_va_shadow.store(enable, std::memory_order_release);
}

int32_t hle_CreateDXGIFactory1(uint64_t* out_factory_va) {
    if (!out_factory_va) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);
    st.vk.init(st.cfg);
    const uint64_t nid = st.next_native_id++;
    const uint64_t va = alloc_proxy_locked(st, ProxyKind::DxgiFactory, st.vtbl_factory, nid);
    if (!va) return kEOutOfMemory;
    *out_factory_va = va;
    return kSOk;
}

int32_t hle_D3D11CreateDevice(uint64_t* out_device_va, uint32_t* out_feature_level, uint64_t* out_context_va) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);
    st.vk.init(st.cfg);

    if (out_feature_level) *out_feature_level = kD3dFeatureLevel11_0;
    if (out_device_va) {
        const uint64_t dev_va = alloc_proxy_locked(st, ProxyKind::D3D11Device, st.vtbl_device, st.next_native_id++);
        if (!dev_va) return kEOutOfMemory;
        *out_device_va = dev_va;
    }
    if (out_context_va) {
        auto ctx_obj = std::make_unique<NativeContextObj>();
        const uint64_t cid = st.next_native_id++;
        st.contexts[cid] = std::move(ctx_obj);
        const uint64_t ctx_va = alloc_proxy_locked(st, ProxyKind::D3D11DeviceContext, st.vtbl_context, cid);
        if (!ctx_va) return kEOutOfMemory;
        *out_context_va = ctx_va;
    }
    return kSOk;
}

int32_t hle_D3D11CreateDeviceAndSwapChain(const DxgiSwapChainDesc64* desc, uint64_t* out_swapchain_va,
                                          uint64_t* out_device_va, uint32_t* out_feature_level,
                                          uint64_t* out_context_va) {
    const int32_t hr = hle_D3D11CreateDevice(out_device_va, out_feature_level, out_context_va);
    if (hr != kSOk) return hr;

    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    const uint32_t w = (desc && desc->BufferDesc.Width > 0) ? desc->BufferDesc.Width : 256u;
    const uint32_t h = (desc && desc->BufferDesc.Height > 0) ? desc->BufferDesc.Height : 256u;

    // Create backbuffer texture backed by real VkImage on Android hardware Vulkan
    auto tex = std::make_unique<NativeTexture2DObj>();
    tex->width = w;
    tex->height = h;
    tex->format = (desc && desc->BufferDesc.Format) ? desc->BufferDesc.Format : kDxgiFormatR8G8B8A8Unorm;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready) {
        st.vk.create_color_image(w, h, &tex->vk_img, &tex->vk_mem);
    }
#endif
    tex->fallback_rgba.assign(static_cast<size_t>(w) * h * 4u, 0u);
    const uint64_t tex_nid = st.next_native_id++;
    st.textures[tex_nid] = std::move(tex);

    auto sc = std::make_unique<NativeSwapChainObj>();
    if (desc) sc->desc = *desc;
    sc->desc.BufferDesc.Width = w;
    sc->desc.BufferDesc.Height = h;
    sc->backbuffer_tex_native_id = tex_nid;
    const uint64_t sc_nid = st.next_native_id++;
    st.swapchains[sc_nid] = std::move(sc);

    if (out_swapchain_va) {
        const uint64_t sc_va = alloc_proxy_locked(st, ProxyKind::DxgiSwapChain, st.vtbl_swapchain, sc_nid);
        if (!sc_va) return kEOutOfMemory;
        *out_swapchain_va = sc_va;
    }
    return kSOk;
}

uint32_t d3d11_proxy_addref(uint64_t proxy_va) {
    if (!is_low39_va(proxy_va)) return 0;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* p = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(proxy_va));
    return ++p->ref_count;
}

uint32_t d3d11_proxy_release(uint64_t proxy_va) {
    if (!is_low39_va(proxy_va)) return 0;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* p = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(proxy_va));
    if (p->ref_count == 0) return 0;
    const uint32_t rem = --p->ref_count;
    if (rem == 0) {
        destroy_native_locked(st, p->kind, p->native_id);
        recomp::mem::hle_free(p);
        if (st.live_proxies > 0) st.live_proxies--;
    }
    return rem;
}

int32_t d3d11_device_create_buffer(uint64_t /*device_va*/, const D3d11BufferDesc64* desc,
                                   const D3d11SubresourceData64* init_data, uint64_t* out_buffer_va) {
    if (!desc || !out_buffer_va || desc->ByteWidth == 0) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);

    auto obj = std::make_unique<NativeBufferObj>();
    obj->byte_width = desc->ByteWidth;
    obj->bind_flags = desc->BindFlags;

    bool vk_ok = false;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready) {
        vk_ok = st.vk.create_host_buffer(
            desc->ByteWidth,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            &obj->vk_buf, &obj->vk_mem, &obj->vk_coherent);
        if (vk_ok && init_data && init_data->pSysMem) {
            void* ptr = nullptr;
            if (st.vk.fn.vkMapMemory(st.vk.device, obj->vk_mem, 0, desc->ByteWidth, 0, &ptr) == VK_SUCCESS && ptr) {
                std::memcpy(ptr, reinterpret_cast<const void*>(static_cast<uintptr_t>(init_data->pSysMem)),
                            desc->ByteWidth);
                if (!obj->vk_coherent) {
                    VkMappedMemoryRange mr{};
                    mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                    mr.memory = obj->vk_mem;
                    mr.offset = 0;
                    mr.size = VK_WHOLE_SIZE;
                    st.vk.fn.vkFlushMappedMemoryRanges(st.vk.device, 1, &mr);
                }
                st.vk.fn.vkUnmapMemory(st.vk.device, obj->vk_mem);
            }
        }
    }
#endif
    if (!vk_ok) {
        obj->fallback_cpu.assign(desc->ByteWidth, 0u);
        if (init_data && init_data->pSysMem) {
            std::memcpy(obj->fallback_cpu.data(),
                        reinterpret_cast<const void*>(static_cast<uintptr_t>(init_data->pSysMem)), desc->ByteWidth);
        }
    }

    const uint64_t nid = st.next_native_id++;
    st.buffers[nid] = std::move(obj);
    const uint64_t va = alloc_proxy_locked(st, ProxyKind::D3D11Buffer, st.vtbl_unknown, nid);
    if (!va) {
        destroy_native_locked(st, ProxyKind::D3D11Buffer, nid);
        return kEOutOfMemory;
    }
    *out_buffer_va = va;
    return kSOk;
}

int32_t d3d11_device_create_texture2d(uint64_t /*device_va*/, const D3d11Texture2DDesc64* desc,
                                      const D3d11SubresourceData64* init_data, uint64_t* out_tex_va) {
    if (!desc || !out_tex_va || desc->Width == 0 || desc->Height == 0) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);

    auto obj = std::make_unique<NativeTexture2DObj>();
    obj->width = desc->Width;
    obj->height = desc->Height;
    obj->format = desc->Format ? desc->Format : kDxgiFormatR8G8B8A8Unorm;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready) {
        st.vk.create_color_image(desc->Width, desc->Height, &obj->vk_img, &obj->vk_mem);
    }
#endif
    const size_t total = static_cast<size_t>(desc->Width) * desc->Height * 4u;
    obj->fallback_rgba.assign(total, 0u);
    if (init_data && init_data->pSysMem) {
        std::memcpy(obj->fallback_rgba.data(),
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(init_data->pSysMem)), total);
    }
    const uint64_t nid = st.next_native_id++;
    st.textures[nid] = std::move(obj);
    const uint64_t va = alloc_proxy_locked(st, ProxyKind::D3D11Texture2D, st.vtbl_unknown, nid);
    if (!va) {
        destroy_native_locked(st, ProxyKind::D3D11Texture2D, nid);
        return kEOutOfMemory;
    }
    *out_tex_va = va;
    return kSOk;
}

int32_t d3d11_device_create_rtv(uint64_t /*device_va*/, uint64_t resource_va, uint64_t* out_rtv_va) {
    if (!is_low39_va(resource_va) || !out_rtv_va) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    ensure_vtables_locked(st);
    auto* rp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(resource_va));
    if (rp->kind != ProxyKind::D3D11Texture2D) return kEInvalidArg;

    auto rtv = std::make_unique<NativeRtvObj>();
    rtv->texture_native_id = rp->native_id;
    const uint64_t nid = st.next_native_id++;
    st.rtvs[nid] = std::move(rtv);
    const uint64_t va = alloc_proxy_locked(st, ProxyKind::D3D11RenderTargetView, st.vtbl_unknown, nid);
    if (!va) {
        st.rtvs.erase(nid);
        return kEOutOfMemory;
    }
    *out_rtv_va = va;
    return kSOk;
}

int32_t d3d11_context_map(uint64_t /*ctx_va*/, uint64_t resource_va, uint32_t /*subresource*/, uint32_t map_type,
                          uint32_t /*map_flags*/, D3d11MappedSubresource64* out_mapped) {
    if (!is_low39_va(resource_va) || !out_mapped) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* rp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(resource_va));
    if (rp->kind != ProxyKind::D3D11Buffer) return kEInvalidArg;
    auto it = st.buffers.find(rp->native_id);
    if (it == st.buffers.end()) return kEInvalidArg;
    auto& buf = *it->second;
    if (buf.mapped) return kEFail;

    void* raw_ptr = nullptr;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready && buf.vk_mem != VK_NULL_HANDLE) {
        if (st.vk.fn.vkMapMemory(st.vk.device, buf.vk_mem, 0, buf.byte_width, 0, &raw_ptr) != VK_SUCCESS || !raw_ptr) {
            return kEFail;
        }
        if (!buf.vk_coherent && (map_type == kD3d11MapRead || map_type == kD3d11MapReadWrite)) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = buf.vk_mem;
            mr.offset = 0;
            mr.size = VK_WHOLE_SIZE;
            st.vk.fn.vkInvalidateMappedMemoryRanges(st.vk.device, 1, &mr);
        }
    }
#endif
    if (!raw_ptr) {
        if (buf.fallback_cpu.size() < buf.byte_width) buf.fallback_cpu.resize(buf.byte_width, 0u);
        raw_ptr = buf.fallback_cpu.data();
    }

    st.map_calls++;
    const uint64_t raw_va = reinterpret_cast<uintptr_t>(raw_ptr);
    const bool needs_shadow =
        !is_low39_va(raw_va) || st.force_high_va_shadow.load(std::memory_order_acquire);

    uint64_t guest_va = raw_va;
    if (needs_shadow) {
        // Appendix J.1.1 critical guard: GPU driver vkMapMemory returned >= 39-bit or TBI pointer.
        // Allocate same-size shadow buffer in low-39-bit Guest heap and copy-back on Unmap().
        void* shadow = recomp::mem::hle_malloc(buf.byte_width);
        if (!shadow || !is_low39_va(reinterpret_cast<uintptr_t>(shadow))) {
            if (shadow) recomp::mem::hle_free(shadow);
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
            if (st.vk.hw_ready && buf.vk_mem != VK_NULL_HANDLE) st.vk.fn.vkUnmapMemory(st.vk.device, buf.vk_mem);
#endif
            return kEOutOfMemory;
        }
        if (map_type != kD3d11MapWriteDiscard) {
            std::memcpy(shadow, raw_ptr, buf.byte_width);
        } else {
            std::memset(shadow, 0, buf.byte_width);
        }
        buf.shadow_low39_ptr = shadow;
        guest_va = reinterpret_cast<uintptr_t>(shadow);
        st.map_shadow_guard_hits++;
    } else {
        buf.shadow_low39_ptr = nullptr;
        st.map_low39_direct++;
    }

    buf.mapped = true;
    buf.raw_mapped_ptr = raw_ptr;
    buf.map_type = map_type;
    out_mapped->pData = guest_va;
    out_mapped->RowPitch = buf.byte_width;
    out_mapped->DepthPitch = buf.byte_width;
    return kSOk;
}

void d3d11_context_unmap(uint64_t /*ctx_va*/, uint64_t resource_va, uint32_t /*subresource*/) {
    if (!is_low39_va(resource_va)) return;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* rp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(resource_va));
    if (rp->kind != ProxyKind::D3D11Buffer) return;
    auto it = st.buffers.find(rp->native_id);
    if (it == st.buffers.end() || !it->second->mapped) return;
    auto& buf = *it->second;

    if (buf.shadow_low39_ptr) {
        if (buf.map_type != kD3d11MapRead && buf.raw_mapped_ptr) {
            std::memcpy(buf.raw_mapped_ptr, buf.shadow_low39_ptr, buf.byte_width);
            st.unmap_shadow_writebacks++;
        }
        recomp::mem::hle_free(buf.shadow_low39_ptr);
        buf.shadow_low39_ptr = nullptr;
    }
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready && buf.vk_mem != VK_NULL_HANDLE) {
        if (!buf.vk_coherent && buf.map_type != kD3d11MapRead) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = buf.vk_mem;
            mr.offset = 0;
            mr.size = VK_WHOLE_SIZE;
            st.vk.fn.vkFlushMappedMemoryRanges(st.vk.device, 1, &mr);
        }
        st.vk.fn.vkUnmapMemory(st.vk.device, buf.vk_mem);
    }
#endif
    buf.mapped = false;
    buf.raw_mapped_ptr = nullptr;
}

void d3d11_context_clear_rtv(uint64_t /*ctx_va*/, uint64_t rtv_va, const float color_rgba[4]) {
    if (!is_low39_va(rtv_va) || !color_rgba) return;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* rp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(rtv_va));
    if (rp->kind != ProxyKind::D3D11RenderTargetView) return;
    auto rit = st.rtvs.find(rp->native_id);
    if (rit == st.rtvs.end()) return;
    auto tit = st.textures.find(rit->second->texture_native_id);
    if (tit == st.textures.end()) return;
    auto& tex = *tit->second;
    std::memcpy(tex.last_clear_rgba, color_rgba, 4 * sizeof(float));

    bool cleared_gpu = false;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready && tex.vk_img != VK_NULL_HANDLE) {
        cleared_gpu = st.vk.gpu_clear_image(tex.vk_img, &tex.vk_layout, color_rgba);
    }
#endif
    if (!cleared_gpu) {
        const uint8_t r = float_to_u8(color_rgba[0]);
        const uint8_t g = float_to_u8(color_rgba[1]);
        const uint8_t b = float_to_u8(color_rgba[2]);
        const uint8_t a = float_to_u8(color_rgba[3]);
        for (size_t i = 0; i + 3 < tex.fallback_rgba.size(); i += 4) {
            tex.fallback_rgba[i + 0] = r;
            tex.fallback_rgba[i + 1] = g;
            tex.fallback_rgba[i + 2] = b;
            tex.fallback_rgba[i + 3] = a;
        }
    }
}

void d3d11_context_draw(uint64_t ctx_va, uint32_t /*vertex_count*/, uint32_t /*start_vertex*/) {
    if (!is_low39_va(ctx_va)) return;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* cp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(ctx_va));
    if (cp->kind != ProxyKind::D3D11DeviceContext) return;
    if (auto it = st.contexts.find(cp->native_id); it != st.contexts.end()) {
        it->second->draw_calls++;
    }
    st.total_draws++;
}

int32_t dxgi_swapchain_get_buffer(uint64_t sc_va, uint32_t buffer_idx, uint64_t* out_tex_va) {
    if (!is_low39_va(sc_va) || !out_tex_va || buffer_idx != 0) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* scp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(sc_va));
    if (scp->kind != ProxyKind::DxgiSwapChain) return kEInvalidArg;
    auto it = st.swapchains.find(scp->native_id);
    if (it == st.swapchains.end()) return kEInvalidArg;
    if (it->second->backbuffer_proxy_va == 0) {
        it->second->backbuffer_proxy_va =
            alloc_proxy_locked(st, ProxyKind::D3D11Texture2D, st.vtbl_unknown, it->second->backbuffer_tex_native_id);
    } else {
        auto* bp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(it->second->backbuffer_proxy_va));
        bp->ref_count++;
    }
    *out_tex_va = it->second->backbuffer_proxy_va;
    return *out_tex_va ? kSOk : kEOutOfMemory;
}

int32_t dxgi_swapchain_present(uint64_t sc_va, uint32_t /*sync_interval*/, uint32_t /*flags*/) {
    if (!is_low39_va(sc_va)) return kEInvalidArg;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* scp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(sc_va));
    if (scp->kind != ProxyKind::DxgiSwapChain) return kEInvalidArg;
    auto it = st.swapchains.find(scp->native_id);
    if (it == st.swapchains.end()) return kEInvalidArg;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready) {
        st.vk.fn.vkQueueWaitIdle(st.vk.queue);
    }
#endif
    it->second->present_count++;
    st.total_presents++;
    return kSOk;
}

bool d3d11_readback_buffer_bytes(uint64_t buffer_va, std::vector<uint8_t>& out_bytes) {
    if (!is_low39_va(buffer_va)) return false;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* bp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(buffer_va));
    if (bp->kind != ProxyKind::D3D11Buffer) return false;
    auto it = st.buffers.find(bp->native_id);
    if (it == st.buffers.end() || it->second->mapped) return false;
    auto& buf = *it->second;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready && buf.vk_mem != VK_NULL_HANDLE) {
        void* ptr = nullptr;
        if (st.vk.fn.vkMapMemory(st.vk.device, buf.vk_mem, 0, buf.byte_width, 0, &ptr) != VK_SUCCESS || !ptr) {
            return false;
        }
        if (!buf.vk_coherent) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = buf.vk_mem;
            mr.offset = 0;
            mr.size = VK_WHOLE_SIZE;
            st.vk.fn.vkInvalidateMappedMemoryRanges(st.vk.device, 1, &mr);
        }
        out_bytes.resize(buf.byte_width);
        std::memcpy(out_bytes.data(), ptr, buf.byte_width);
        st.vk.fn.vkUnmapMemory(st.vk.device, buf.vk_mem);
        return true;
    }
#endif
    out_bytes = buf.fallback_cpu;
    return !out_bytes.empty();
}

bool d3d11_readback_swapchain_rgba8(uint64_t sc_va, uint32_t* out_w, uint32_t* out_h,
                                    std::vector<uint8_t>& out_rgba) {
    if (!is_low39_va(sc_va)) return false;
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    auto* scp = reinterpret_cast<GuestComProxy*>(static_cast<uintptr_t>(sc_va));
    if (scp->kind != ProxyKind::DxgiSwapChain) return false;
    auto sc_it = st.swapchains.find(scp->native_id);
    if (sc_it == st.swapchains.end()) return false;
    auto t_it = st.textures.find(sc_it->second->backbuffer_tex_native_id);
    if (t_it == st.textures.end()) return false;
    auto& tex = *t_it->second;
    if (out_w) *out_w = tex.width;
    if (out_h) *out_h = tex.height;
#if defined(RECOMP_HAS_VULKAN_HEADER) && (defined(__linux__) || defined(__ANDROID__))
    if (st.vk.hw_ready && tex.vk_img != VK_NULL_HANDLE) {
        return st.vk.gpu_readback_image(tex.vk_img, &tex.vk_layout, tex.width, tex.height, out_rgba);
    }
#endif
    out_rgba = tex.fallback_rgba;
    return !out_rgba.empty();
}

bool d3d11_save_pipeline_cache(const std::string& path, size_t* out_bytes) {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.vk.save_pipeline_cache(path, out_bytes);
}

void d3d11_reset_for_tests() {
    auto& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.buffers.clear();
    st.textures.clear();
    st.rtvs.clear();
    st.swapchains.clear();
    st.contexts.clear();
    st.live_proxies = 0;
    st.map_calls = 0;
    st.map_low39_direct = 0;
    st.map_shadow_guard_hits = 0;
    st.unmap_shadow_writebacks = 0;
    st.total_presents = 0;
    st.total_draws = 0;
    st.force_high_va_shadow.store(false, std::memory_order_release);
}

} // namespace recomp::gfx
