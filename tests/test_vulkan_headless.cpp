#include "cbr/config.h"
#include "cbr/hooks.h"
#include "cbr/jitter_manager.h"
#include "cbr/logger.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"

#include <atomic>
#include <cstdlib>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

// reconstruction_pass.cpp (in CBR_TEST_CORE_SOURCES) calls this hooks_dx12
// entry point; stub it for the headless test like other hook symbols.
namespace cbr {
void RestoreDX12GameCommandListState(void*) {}
} // namespace cbr

namespace {

// Minimal headless Vulkan ABI definitions (matching Khronos Vulkan 1.1+ x64 C ABI without SDK headers)
constexpr uint32_t kVkStructureTypeApplicationInfo = 0;
constexpr uint32_t kVkStructureTypeInstanceCreateInfo = 1;
constexpr uint32_t kVkStructureTypeDeviceQueueCreateInfo = 2;
constexpr uint32_t kVkStructureTypeDeviceCreateInfo = 3;
constexpr uint32_t kVkStructureTypeSubmitInfo = 4;
constexpr uint32_t kVkStructureTypeMemoryAllocateInfo = 5;
constexpr uint32_t kVkStructureTypeBufferCreateInfo = 12;
constexpr uint32_t kVkStructureTypeFramebufferCreateInfo = 37;
constexpr uint32_t kVkStructureTypeRenderPassCreateInfo = 38;
constexpr uint32_t kVkStructureTypeCommandPoolCreateInfo = 39;
constexpr uint32_t kVkStructureTypeCommandBufferAllocateInfo = 40;
constexpr uint32_t kVkStructureTypeCommandBufferBeginInfo = 42;
constexpr uint32_t kVkStructureTypeRenderPassBeginInfo = 43;
constexpr uint32_t kVkStructureTypeImageMemoryBarrier = 45;

constexpr uint32_t kVkQueueGraphicsBit = 0x00000001;
constexpr uint32_t kVkQueueComputeBit = 0x00000002;
constexpr uint32_t kVkCommandPoolCreateResetCommandBufferBit = 0x00000002;
constexpr uint32_t kVkCommandBufferLevelPrimary = 0;
constexpr uint32_t kVkCommandBufferUsageOneTimeSubmitBit = 0x00000001;
constexpr uint32_t kVkBufferUsageTransferDstBit = 0x00000002;
constexpr uint32_t kVkMemoryPropertyHostVisibleCoherentBits = 0x00000006;

constexpr uint32_t kVkFormatR16G16B16A16Sfloat = 97;
constexpr uint32_t kVkFormatR32Sfloat = 100;
constexpr uint32_t kVkFormatD32Sfloat = 126;
constexpr uint32_t kVkSampleCount2Bit = 0x00000002;
constexpr uint32_t kVkAttachmentLoadOpClear = 1;
constexpr uint32_t kVkAttachmentStoreOpStore = 0;
constexpr uint32_t kVkAttachmentLoadOpDontCare = 2;
constexpr uint32_t kVkAttachmentStoreOpDontCare = 1;
constexpr uint32_t kVkPipelineBindPointGraphics = 0;
constexpr uint32_t kVkImageLayoutUndefined = 0;
constexpr uint32_t kVkImageLayoutColorAttachmentOptimal = 2;
constexpr uint32_t kVkImageLayoutDepthStencilAttachmentOptimal = 3;
constexpr uint32_t kVkImageLayoutShaderReadOnlyOptimal = 5;
constexpr uint32_t kVkImageLayoutTransferSrcOptimal = 6;
constexpr uint32_t kVkImageLayoutTransferDstOptimal = 7;
constexpr uint32_t kVkImageAspectColorBit = 0x00000001;
constexpr uint32_t kVkImageAspectDepthBit = 0x00000002;
constexpr uint32_t kVkPipelineStageTopOfPipeBit = 0x00000001;
constexpr uint32_t kVkPipelineStageComputeShaderBit = 0x00000800;
constexpr uint32_t kVkPipelineStageTransferBit = 0x00001000;
constexpr uint32_t kVkAccessShaderReadBit = 0x00000020;
constexpr uint32_t kVkAccessTransferReadBit = 0x00000800;
constexpr uint32_t kVkAccessTransferWriteBit = 0x00001000;
constexpr uint32_t kVkSubpassContentsInline = 0;

constexpr uint32_t kVkStructureTypeDebugUtilsMessengerCreateInfoEXT = 1000128004u;
constexpr uint32_t kVkDebugUtilsMessageSeverityErrorBitEXT = 0x00001000u;
constexpr uint32_t kVkDebugUtilsMessageSeverityWarningBitEXT = 0x00000100u;
constexpr uint32_t kVkDebugUtilsMessageTypeGeneralBitEXT = 0x00000001u;
constexpr uint32_t kVkDebugUtilsMessageTypeValidationBitEXT = 0x00000002u;

#if defined(_WIN32)
#define CBR_VK_CALL __stdcall
#else
#define CBR_VK_CALL
#endif

struct VkAppInfo {
    uint32_t    sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t    applicationVersion;
    const char* pEngineName;
    uint32_t    engineVersion;
    uint32_t    apiVersion;
};

struct VkInstanceCreateInfoMin {
    uint32_t          sType;
    const void*       pNext;
    uint32_t          flags;
    const VkAppInfo*  pApplicationInfo;
    uint32_t          enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t          enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkQueueFamilyPropsMin {
    uint32_t queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    uint32_t minImageTransferGranularity[3];
};
static_assert(sizeof(VkQueueFamilyPropsMin) == 24, "VkQueueFamilyProperties size mismatch");

struct VkDeviceQueueCreateInfoMin {
    uint32_t     sType;
    const void*  pNext;
    uint32_t     flags;
    uint32_t     queueFamilyIndex;
    uint32_t     queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfoMin {
    uint32_t                         sType;
    const void*                      pNext;
    uint32_t                         flags;
    uint32_t                         queueCreateInfoCount;
    const VkDeviceQueueCreateInfoMin* pQueueCreateInfos;
    uint32_t                         enabledLayerCount;
    const char* const*               ppEnabledLayerNames;
    uint32_t                         enabledExtensionCount;
    const char* const*               ppEnabledExtensionNames;
    const void*                      pEnabledFeatures;
};

struct VkCommandPoolCreateInfoMin {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    uint32_t    queueFamilyIndex;
};

struct VkCommandBufferAllocateInfoMin {
    uint32_t    sType;
    const void* pNext;
    void*       commandPool;
    uint32_t    level;
    uint32_t    commandBufferCount;
};

struct VkCommandBufferBeginInfoMin {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    const void* pInheritanceInfo;
};

struct VkSubmitInfoMin {
    uint32_t        sType;
    const void*     pNext;
    uint32_t        waitSemaphoreCount;
    const void*     pWaitSemaphores;
    const uint32_t* pWaitDstStageMask;
    uint32_t        commandBufferCount;
    void* const*    pCommandBuffers;
    uint32_t        signalSemaphoreCount;
    const void*     pSignalSemaphores;
};

struct VkAttachmentDescriptionMin {
    uint32_t flags;
    uint32_t format;
    uint32_t samples;
    uint32_t loadOp;
    uint32_t storeOp;
    uint32_t stencilLoadOp;
    uint32_t stencilStoreOp;
    uint32_t initialLayout;
    uint32_t finalLayout;
};

struct VkAttachmentReferenceMin {
    uint32_t attachment;
    uint32_t layout;
};

struct VkSubpassDescriptionMin {
    uint32_t                       flags;
    uint32_t                       pipelineBindPoint;
    uint32_t                       inputAttachmentCount;
    const void*                    pInputAttachments;
    uint32_t                       colorAttachmentCount;
    const VkAttachmentReferenceMin* pColorAttachments;
    const void*                    pResolveAttachments;
    const void*                    pDepthStencilAttachment;
    uint32_t                       preserveAttachmentCount;
    const uint32_t*                pPreserveAttachments;
};

struct VkRenderPassCreateInfoMin {
    uint32_t                        sType;
    const void*                     pNext;
    uint32_t                        flags;
    uint32_t                        attachmentCount;
    const VkAttachmentDescriptionMin* pAttachments;
    uint32_t                        subpassCount;
    const VkSubpassDescriptionMin*  pSubpasses;
    uint32_t                        dependencyCount;
    const void*                     pDependencies;
};

struct VkFramebufferCreateInfoMin {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    void*       renderPass;
    uint32_t    attachmentCount;
    void* const* pAttachments;
    uint32_t    width;
    uint32_t    height;
    uint32_t    layers;
};

struct VkRect2DMin {
    int32_t  x;
    int32_t  y;
    uint32_t width;
    uint32_t height;
};

union VkClearColorValueMin {
    float    float32[4];
    int32_t  int32[4];
    uint32_t uint32[4];
};

union VkClearValueMin {
    VkClearColorValueMin color;
    struct {
        float    depth;
        uint32_t stencil;
    } depthStencil;
};

struct VkRenderPassBeginInfoMin {
    uint32_t               sType;
    const void*            pNext;
    void*                  renderPass;
    void*                  framebuffer;
    VkRect2DMin            renderArea;
    uint32_t               clearValueCount;
    const VkClearValueMin* pClearValues;
};

struct VkClearAttachmentMin {
    uint32_t        aspectMask;
    uint32_t        colorAttachment;
    VkClearValueMin clearValue;
};

struct VkClearRectMin {
    VkRect2DMin rect;
    uint32_t    baseArrayLayer;
    uint32_t    layerCount;
};

struct VkBufferCreateInfoMin {
    uint32_t        sType;
    const void*     pNext;
    uint32_t        flags;
    uint64_t        size;
    uint32_t        usage;
    uint32_t        sharingMode;
    uint32_t        queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
};

struct VkMemoryRequirementsMin {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
};

struct VkMemoryAllocateInfoMin {
    uint32_t    sType;
    const void* pNext;
    uint64_t    allocationSize;
    uint32_t    memoryTypeIndex;
};

struct VkMemTypeMin {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct VkMemHeapMin {
    uint64_t size;
    uint32_t flags;
};

struct VkPhysMemPropsMin {
    uint32_t     memoryTypeCount;
    VkMemTypeMin memoryTypes[32];
    uint32_t     memoryHeapCount;
    VkMemHeapMin memoryHeaps[16];
};

struct VkImageSubresourceLayersMin {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct VkOffset3DMin {
    int32_t x;
    int32_t y;
    int32_t z;
};

struct VkExtent3DMin {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct VkBufferImageCopyMin {
    uint64_t                    bufferOffset;
    uint32_t                    bufferRowLength;
    uint32_t                    bufferImageHeight;
    VkImageSubresourceLayersMin imageSubresource;
    VkOffset3DMin               imageOffset;
    VkExtent3DMin               imageExtent;
};
static_assert(sizeof(VkBufferImageCopyMin) == 56, "VkBufferImageCopy size mismatch");

struct VkImageSubresourceRangeMin {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct VkClearDepthStencilValueMin {
    float    depth;
    uint32_t stencil;
};

struct VkExtensionPropsMin {
    char     extensionName[256];
    uint32_t specVersion;
};

struct VkDebugUtilsMessengerCallbackDataEXTMin {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    const char* pMessageIdName;
    int32_t     messageIdNumber;
    const char* pMessage;
};

using PFN_DebugUtilsMessengerCallbackEXT = uint32_t (CBR_VK_CALL *)(
    uint32_t messageSeverity,
    uint32_t messageTypes,
    const VkDebugUtilsMessengerCallbackDataEXTMin* pCallbackData,
    void* pUserData);

struct VkDebugUtilsMessengerCreateInfoEXTMin {
    uint32_t                           sType;
    const void*                        pNext;
    uint32_t                           flags;
    uint32_t                           messageSeverity;
    uint32_t                           messageType;
    PFN_DebugUtilsMessengerCallbackEXT pfnUserCallback;
    void*                              pUserData;
};

// Defect #12: errors and warnings counted separately. Errors always fail
// the test; warnings fail only in strict mode (CBR_STRICT_HEADLESS=1, CI),
// so local runs keep warning visibility without false CI failures on
// driver noise that upstream later decides to allowlist explicitly.
struct ValidationCounters {
    std::atomic<uint32_t> errors{ 0 };
    std::atomic<uint32_t> warnings{ 0 };
};

static uint32_t CBR_VK_CALL HeadlessDebugUtilsCallback(
    uint32_t messageSeverity,
    uint32_t /*messageTypes*/,
    const VkDebugUtilsMessengerCallbackDataEXTMin* pCallbackData,
    void* pUserData) {
    auto* counters = reinterpret_cast<ValidationCounters*>(pUserData);
    const bool isError = (messageSeverity & kVkDebugUtilsMessageSeverityErrorBitEXT) != 0u;
    const bool isWarning = !isError && (messageSeverity & kVkDebugUtilsMessageSeverityWarningBitEXT) != 0u;
    if (isError || isWarning) {
        if (counters) {
            (isError ? counters->errors : counters->warnings).fetch_add(1u, std::memory_order_relaxed);
        }
        const char* id = (pCallbackData && pCallbackData->pMessageIdName) ? pCallbackData->pMessageIdName : "UNKNOWN";
        const char* msg = (pCallbackData && pCallbackData->pMessage) ? pCallbackData->pMessage : "";
        std::cerr << (isError ? "[VULKAN VALIDATION ERROR] " : "[VULKAN VALIDATION WARNING] ") << id << ": " << msg << "\n";
    }
    return 0u;
}

// Decode IEEE-754 binary16 (VK_FORMAT_R16G16B16A16_SFLOAT) to float32
float HalfToFloat(uint16_t h) {
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127u - 14u;
            while ((m & 0x0400u) == 0u) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// Decode one B10G11R11_UFLOAT_PACK32 channel: totalBits includes the 5-bit
// exponent (bias 15, no sign), so mantissa bits = totalBits - 5 (5 or 6).
float DecodeRg11B10Channel(uint32_t bits, int shift, int totalBits) {
    const int mantBits = totalBits - 5;
    const uint32_t chanMask = (1u << totalBits) - 1u;
    const uint32_t chan = (bits >> shift) & chanMask;
    const uint32_t exp = (chan >> mantBits) & 0x1Fu;
    const uint32_t man = chan & ((1u << mantBits) - 1u);
    const float frac = static_cast<float>(man) / static_cast<float>(1u << mantBits);
    if (exp == 0u) return std::ldexp(frac, -14);
    if (exp == 31u) return (man == 0u) ? std::numeric_limits<float>::infinity()
                                        : std::numeric_limits<float>::quiet_NaN();
    return std::ldexp(1.0f + frac, static_cast<int>(exp) - 15);
}

// historyColor is now B10G11R11 (4 B/px, alpha synthesized as 1).
void LoadHistoryPixel(const void* mapped, size_t pixelIdx, float out[4]) {
    const uint32_t packed = static_cast<const uint32_t*>(mapped)[pixelIdx];
    out[0] = DecodeRg11B10Channel(packed, 0, 11);  // R11 (bits 10:0)
    out[1] = DecodeRg11B10Channel(packed, 11, 11); // G11 (bits 21:11)
    out[2] = DecodeRg11B10Channel(packed, 22, 10); // B10 (bits 31:22)
    out[3] = 1.0f;
}

// presentOut is now R8G8B8A8_UNORM (4 B/px).
void LoadPresentPixel(const void* mapped, size_t pixelIdx, float out[4]) {
    const uint8_t* bytes = static_cast<const uint8_t*>(mapped) + pixelIdx * 4u;
    const float inv255 = 1.0f / 255.0f;
    out[0] = static_cast<float>(bytes[0]) * inv255;
    out[1] = static_cast<float>(bytes[1]) * inv255;
    out[2] = static_cast<float>(bytes[2]) * inv255;
    out[3] = static_cast<float>(bytes[3]) * inv255;
}

class DynamicVulkanLoader {
public:
    bool Open() {
#if defined(_WIN32)
        m_mod = LoadLibraryA("vulkan-1.dll");
#else
        m_mod = dlopen("libvulkan.so.1", RTLD_LAZY);
        if (!m_mod) m_mod = dlopen("libvulkan.so", RTLD_LAZY);
#endif
        return m_mod != nullptr;
    }

    ~DynamicVulkanLoader() {
        // Leave loader mapped across singleton destructors unless explicitly needed
    }

    void* GetSym(const char* name) const {
        if (!m_mod || !name) return nullptr;
#if defined(_WIN32)
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(m_mod), name));
#else
        return dlsym(m_mod, name);
#endif
    }

private:
    void* m_mod{ nullptr };
};

} // namespace

// Defects #9/#10/#12: strict mode (CBR_STRICT_HEADLESS=1, set in CI) turns
// every provisioning skip into a hard failure so a broken runner cannot go
// green with zero GPU execution. Local runs without the env keep skip-as-pass.
static bool StrictHeadless() {
    const char* v = std::getenv("CBR_STRICT_HEADLESS");
    return v && v[0] && v[0] != '0';
}

int main() {
    cbr::Logger::Get().Disable();

    DynamicVulkanLoader vk;
    if (!vk.Open()) {
        if (StrictHeadless()) { std::cerr << "[FAIL] Vulkan loader required in strict headless mode.\n"; return 1; }
        std::cout << "[SKIP] Vulkan loader library not installed on host; skipping headless Vulkan compute test.\n";
        return 0;
    }

    using PFN_vkGetInstanceProcAddr = void* (*)(void*, const char*);
    using PFN_vkCreateInstance = int (*)(const VkInstanceCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyInstance = void (*)(void*, const void*);
    using PFN_vkEnumeratePhysicalDevices = int (*)(void*, uint32_t*, void**);
    using PFN_vkGetPhysicalDeviceProperties = void (*)(void*, void*);
    using PFN_vkGetPhysicalDeviceMemoryProperties = void (*)(void*, VkPhysMemPropsMin*);
    using PFN_vkGetPhysicalDeviceQueueFamilyProperties = void (*)(void*, uint32_t*, VkQueueFamilyPropsMin*);
    using PFN_vkCreateDevice = int (*)(void*, const VkDeviceCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyDevice = void (*)(void*, const void*);
    using PFN_vkGetDeviceQueue = void (*)(void*, uint32_t, uint32_t, void**);
    using PFN_vkDeviceWaitIdle = int (*)(void*);
    using PFN_vkQueueSubmit = int (*)(void*, uint32_t, const VkSubmitInfoMin*, void*);
    using PFN_vkQueueWaitIdle = int (*)(void*);
    using PFN_vkCreateCommandPool = int (*)(void*, const VkCommandPoolCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyCommandPool = void (*)(void*, void*, const void*);
    using PFN_vkAllocateCommandBuffers = int (*)(void*, const VkCommandBufferAllocateInfoMin*, void**);
    using PFN_vkBeginCommandBuffer = int (*)(void*, const VkCommandBufferBeginInfoMin*);
    using PFN_vkEndCommandBuffer = int (*)(void*);
    using PFN_vkResetCommandBuffer = int (*)(void*, uint32_t);
    using PFN_vkCreateRenderPass = int (*)(void*, const VkRenderPassCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyRenderPass = void (*)(void*, void*, const void*);
    using PFN_vkCreateFramebuffer = int (*)(void*, const VkFramebufferCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyFramebuffer = void (*)(void*, void*, const void*);
    using PFN_vkCmdBeginRenderPass = void (*)(void*, const VkRenderPassBeginInfoMin*, uint32_t);
    using PFN_vkCmdEndRenderPass = void (*)(void*);
    using PFN_vkCmdClearAttachments = void (*)(void*, uint32_t, const VkClearAttachmentMin*, uint32_t, const VkClearRectMin*);
    using PFN_vkCmdClearColorImage = void (*)(void*, void*, uint32_t, const VkClearColorValueMin*, uint32_t, const VkImageSubresourceRangeMin*);
    using PFN_vkCmdClearDepthStencilImage = void (*)(void*, void*, uint32_t, const VkClearDepthStencilValueMin*, uint32_t, const VkImageSubresourceRangeMin*);
    using PFN_vkCmdCopyImageToBuffer = void (*)(void*, void*, uint32_t, void*, uint32_t, const VkBufferImageCopyMin*);
    using PFN_vkCreateBuffer = int (*)(void*, const VkBufferCreateInfoMin*, const void*, void**);
    using PFN_vkDestroyBuffer = void (*)(void*, void*, const void*);
    using PFN_vkGetBufferMemoryRequirements = void (*)(void*, void*, VkMemoryRequirementsMin*);
    using PFN_vkAllocateMemory = int (*)(void*, const VkMemoryAllocateInfoMin*, const void*, void**);
    using PFN_vkFreeMemory = void (*)(void*, void*, const void*);
    using PFN_vkBindBufferMemory = int (*)(void*, void*, void*, uint64_t);
    using PFN_vkMapMemory = int (*)(void*, void*, uint64_t, uint64_t, uint32_t, void**);
    using PFN_vkUnmapMemory = void (*)(void*, void*);

    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.GetSym("vkGetInstanceProcAddr"));
    if (!pfnGetInstanceProcAddr) {
        if (StrictHeadless()) { std::cerr << "[FAIL] vkGetInstanceProcAddr unavailable in strict mode.\n"; return 1; }
        std::cout << "[SKIP] vkGetInstanceProcAddr unavailable; skipping headless Vulkan compute test.\n";
        return 0;
    }

    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(pfnGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    if (!pfnCreateInstance) {
        if (StrictHeadless()) { std::cerr << "[FAIL] vkCreateInstance unavailable in strict mode.\n"; return 1; }
        std::cout << "[SKIP] vkCreateInstance unavailable; skipping headless Vulkan compute test.\n";
        return 0;
    }

    VkAppInfo appInfo{};
    appInfo.sType = kVkStructureTypeApplicationInfo;
    appInfo.pApplicationName = "cbr_vulkan_headless";
    appInfo.applicationVersion = 1;
    appInfo.pEngineName = "CBR";
    appInfo.engineVersion = 1;
    appInfo.apiVersion = (1u << 22) | (1u << 12); // Vulkan 1.1

    typedef int (*PFN_vkEnumerateInstanceLayerProperties)(uint32_t*, void*);
    struct VkLayerPropsMin {
        char     layerName[256];
        uint32_t specVersion;
        uint32_t implementationVersion;
        char     description[256];
    };
    using PFN_vkEnumerateInstanceExtensionProperties = int (*)(const char*, uint32_t*, VkExtensionPropsMin*);
    using PFN_vkCreateDebugUtilsMessengerEXT = int (*)(void*, const VkDebugUtilsMessengerCreateInfoEXTMin*, const void*, void**);
    using PFN_vkDestroyDebugUtilsMessengerEXT = void (*)(void*, void*, const void*);

    std::vector<const char*> enabledLayers;
    auto pfnEnumLayers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        pfnGetInstanceProcAddr(nullptr, "vkEnumerateInstanceLayerProperties"));
    if (pfnEnumLayers) {
        uint32_t layerCount = 0;
        if (pfnEnumLayers(&layerCount, nullptr) == 0 && layerCount > 0) {
            std::vector<VkLayerPropsMin> layers(layerCount);
            if (pfnEnumLayers(&layerCount, layers.data()) == 0) {
                for (const auto& l : layers) {
                    if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                        enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
                        std::cout << "[INFO] Vulkan validation layer enabled: VK_LAYER_KHRONOS_validation\n";
                        break;
                    }
                }
            }
        }
    }

    std::vector<const char*> enabledExtensions;
    bool hasDebugUtilsExt = false;
    auto pfnEnumExts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        pfnGetInstanceProcAddr(nullptr, "vkEnumerateInstanceExtensionProperties"));
    if (pfnEnumExts) {
        auto hasExtFromLayer = [&](const char* layerName) -> bool {
            uint32_t extCount = 0;
            if (pfnEnumExts(layerName, &extCount, nullptr) != 0 || extCount == 0) return false;
            std::vector<VkExtensionPropsMin> exts(extCount);
            if (pfnEnumExts(layerName, &extCount, exts.data()) != 0) return false;
            for (const auto& ext : exts) {
                if (std::strcmp(ext.extensionName, "VK_EXT_debug_utils") == 0) return true;
            }
            return false;
        };
        hasDebugUtilsExt = hasExtFromLayer(nullptr) || (!enabledLayers.empty() && hasExtFromLayer("VK_LAYER_KHRONOS_validation"));
        if (hasDebugUtilsExt) {
            enabledExtensions.push_back("VK_EXT_debug_utils");
        }
    }

    VkInstanceCreateInfoMin instInfo{};
    instInfo.sType = kVkStructureTypeInstanceCreateInfo;
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    instInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    instInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
    instInfo.ppEnabledExtensionNames = enabledExtensions.empty() ? nullptr : enabledExtensions.data();

    void* instance = nullptr;
    if (pfnCreateInstance(&instInfo, nullptr, &instance) != 0 || !instance) {
        if (StrictHeadless()) { std::cerr << "[FAIL] vkCreateInstance failed in strict mode (no ICD).\n"; return 1; }
        std::cout << "[SKIP] No headless Vulkan ICD available on this machine (vkCreateInstance failed).\n";
        return 0;
    }

    auto instSym = [&](const char* name) -> void* {
        void* p = pfnGetInstanceProcAddr(instance, name);
        return p ? p : vk.GetSym(name);
    };

    ValidationCounters validationCounters;
    void* debugMessenger = nullptr;
    auto pfnCreateDbgMsg = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        hasDebugUtilsExt ? instSym("vkCreateDebugUtilsMessengerEXT") : nullptr);
    auto pfnDestroyDbgMsg = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        hasDebugUtilsExt ? instSym("vkDestroyDebugUtilsMessengerEXT") : nullptr);
    if (pfnCreateDbgMsg) {
        VkDebugUtilsMessengerCreateInfoEXTMin dbgCreate{};
        dbgCreate.sType = kVkStructureTypeDebugUtilsMessengerCreateInfoEXT;
        dbgCreate.messageSeverity = kVkDebugUtilsMessageSeverityErrorBitEXT | kVkDebugUtilsMessageSeverityWarningBitEXT;
        dbgCreate.messageType = kVkDebugUtilsMessageTypeGeneralBitEXT | kVkDebugUtilsMessageTypeValidationBitEXT;
        dbgCreate.pfnUserCallback = &HeadlessDebugUtilsCallback;
        dbgCreate.pUserData = &validationCounters;
        if (pfnCreateDbgMsg(instance, &dbgCreate, nullptr, &debugMessenger) == 0 && debugMessenger) {
            std::cout << "[INFO] VK_EXT_debug_utils validation messenger attached.\n";
        }
    }
    // Defect #12: a requested-but-unattached validation messenger must not
    // silently assert "0 validation errors" downstream.
    if (!enabledLayers.empty() && !debugMessenger) {
        if (StrictHeadless()) {
            std::cerr << "[FAIL] Validation layer enabled but debug messenger could not be attached in strict mode.\n";
            if (pfnDestroyDbgMsg && debugMessenger) pfnDestroyDbgMsg(instance, debugMessenger, nullptr);
            return 1;
        }
        std::cout << "[WARN] Validation layer enabled but no debug messenger attached; error count may under-report.\n";
    }

    auto pfnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(instSym("vkDestroyInstance"));
    auto pfnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(instSym("vkEnumeratePhysicalDevices"));
    auto pfnGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(instSym("vkGetPhysicalDeviceProperties"));
    auto pfnGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instSym("vkGetPhysicalDeviceMemoryProperties"));
    auto pfnGetQueueProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(instSym("vkGetPhysicalDeviceQueueFamilyProperties"));
    auto pfnCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(instSym("vkCreateDevice"));

    // Defect #11: queue-family and memory-property PFNs are used
    // unconditionally below; a missing symbol is a clean failure/skip.
    if (!pfnGetQueueProps || !pfnGetPhysMemProps) {
        if (StrictHeadless()) { std::cerr << "[FAIL] vkGetPhysicalDeviceQueueFamilyProperties/vkGetPhysicalDeviceMemoryProperties unresolved in strict mode.\n"; if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr); return 1; }
        std::cout << "[SKIP] Required physical-device PFNs unresolved on host.\n";
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 0;
    }

    uint32_t physCount = 0;
    if (!pfnEnumPhys || pfnEnumPhys(instance, &physCount, nullptr) != 0 || physCount == 0) {
        if (StrictHeadless()) { std::cerr << "[FAIL] No Vulkan physical devices in strict mode.\n"; if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr); return 1; }
        std::cout << "[SKIP] No Vulkan physical devices / ICD available on host.\n";
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 0;
    }
    std::vector<void*> physDevs(physCount);
    pfnEnumPhys(instance, &physCount, physDevs.data());

    void* physDev = nullptr;
    uint32_t chosenQueueFamily = 0;
    bool foundQueue = false;
    for (void* cand : physDevs) {
        uint32_t qCount = 0;
        pfnGetQueueProps(cand, &qCount, nullptr);
        std::vector<VkQueueFamilyPropsMin> qProps(qCount);
        pfnGetQueueProps(cand, &qCount, qProps.data());
        for (uint32_t q = 0; q < qCount; ++q) {
            if ((qProps[q].queueFlags & (kVkQueueGraphicsBit | kVkQueueComputeBit)) ==
                (kVkQueueGraphicsBit | kVkQueueComputeBit)) {
                physDev = cand;
                chosenQueueFamily = q;
                foundQueue = true;
                break;
            }
        }
        if (foundQueue) break;
    }
    if (!foundQueue || !physDev) {
        if (StrictHeadless()) { std::cerr << "[FAIL] No graphics+compute queue family in strict mode.\n"; if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr); return 1; }
        std::cout << "[SKIP] No Vulkan queue family supporting both graphics and compute.\n";
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 0;
    }

    if (pfnGetPhysProps) {
        uint8_t propsBuf[1024]{};
        pfnGetPhysProps(physDev, propsBuf);
        const char* devName = reinterpret_cast<const char*>(propsBuf + 20);
        std::cout << "[INFO] Headless Vulkan physical device: " << devName << "\n";
    }

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfoMin queueInfo{};
    queueInfo.sType = kVkStructureTypeDeviceQueueCreateInfo;
    queueInfo.queueFamilyIndex = chosenQueueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &queuePriority;

    VkDeviceCreateInfoMin devInfo{};
    devInfo.sType = kVkStructureTypeDeviceCreateInfo;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &queueInfo;

    // Defect #11: pfnCreateDevice itself must exist before use.
    if (!pfnCreateDevice) {
        std::cerr << "[FAIL] vkCreateDevice unresolved.\n";
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    void* device = nullptr;
    if (pfnCreateDevice(physDev, &devInfo, nullptr, &device) != 0 || !device) {
        std::cerr << "[FAIL] vkCreateDevice failed.\n";
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    auto pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(vk.GetSym("vkDestroyDevice"));
    auto pfnGetDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(vk.GetSym("vkGetDeviceQueue"));
    auto pfnDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(vk.GetSym("vkDeviceWaitIdle"));
    auto pfnQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(vk.GetSym("vkQueueSubmit"));
    auto pfnQueueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(vk.GetSym("vkQueueWaitIdle"));
    auto pfnCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(vk.GetSym("vkCreateCommandPool"));
    auto pfnDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(vk.GetSym("vkDestroyCommandPool"));
    auto pfnAllocCmdBufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(vk.GetSym("vkAllocateCommandBuffers"));
    auto pfnBeginCmdBuf = reinterpret_cast<PFN_vkBeginCommandBuffer>(vk.GetSym("vkBeginCommandBuffer"));
    auto pfnEndCmdBuf = reinterpret_cast<PFN_vkEndCommandBuffer>(vk.GetSym("vkEndCommandBuffer"));
    auto pfnResetCmdBuf = reinterpret_cast<PFN_vkResetCommandBuffer>(vk.GetSym("vkResetCommandBuffer"));
    auto pfnCreateRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(vk.GetSym("vkCreateRenderPass"));
    auto pfnDestroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(vk.GetSym("vkDestroyRenderPass"));
    auto pfnCreateFramebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(vk.GetSym("vkCreateFramebuffer"));
    auto pfnDestroyFramebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(vk.GetSym("vkDestroyFramebuffer"));
    auto pfnCmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(vk.GetSym("vkCmdBeginRenderPass"));
    auto pfnCmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(vk.GetSym("vkCmdEndRenderPass"));
    auto pfnCmdClearAttachments = reinterpret_cast<PFN_vkCmdClearAttachments>(vk.GetSym("vkCmdClearAttachments"));
    auto pfnCmdClearColorImage = reinterpret_cast<PFN_vkCmdClearColorImage>(vk.GetSym("vkCmdClearColorImage"));
    auto pfnCmdClearDepthStencilImage = reinterpret_cast<PFN_vkCmdClearDepthStencilImage>(vk.GetSym("vkCmdClearDepthStencilImage"));
    auto pfnCmdCopyImageToBuffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(vk.GetSym("vkCmdCopyImageToBuffer"));
    auto pfnCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(vk.GetSym("vkCreateBuffer"));
    auto pfnDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(vk.GetSym("vkDestroyBuffer"));
    auto pfnGetBufMemReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(vk.GetSym("vkGetBufferMemoryRequirements"));
    auto pfnAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(vk.GetSym("vkAllocateMemory"));
    auto pfnFreeMem = reinterpret_cast<PFN_vkFreeMemory>(vk.GetSym("vkFreeMemory"));
    auto pfnBindBufMem = reinterpret_cast<PFN_vkBindBufferMemory>(vk.GetSym("vkBindBufferMemory"));
    auto pfnMapMem = reinterpret_cast<PFN_vkMapMemory>(vk.GetSym("vkMapMemory"));
    auto pfnUnmapMem = reinterpret_cast<PFN_vkUnmapMemory>(vk.GetSym("vkUnmapMemory"));

    // Defect #11: aggregate null check for device PFNs used unconditionally
    // below (incl. reset/render-pass/framebuffer/clear PFNs the subtests
    // call directly); a missing symbol is a clean failure, not a segfault.
    if (!pfnGetDeviceQueue || !pfnDestroyDevice || !pfnDeviceWaitIdle || !pfnQueueSubmit || !pfnQueueWaitIdle ||
        !pfnCreateCommandPool || !pfnDestroyCommandPool || !pfnAllocCmdBufs || !pfnBeginCmdBuf || !pfnEndCmdBuf ||
        !pfnResetCmdBuf || !pfnCreateRenderPass || !pfnDestroyRenderPass || !pfnCreateFramebuffer ||
        !pfnDestroyFramebuffer || !pfnCmdBeginRenderPass || !pfnCmdEndRenderPass || !pfnCmdClearAttachments ||
        !pfnCmdClearColorImage || !pfnCmdClearDepthStencilImage ||
        !pfnCreateBuffer || !pfnDestroyBuffer || !pfnGetBufMemReqs || !pfnAllocMem || !pfnFreeMem ||
        !pfnBindBufMem || !pfnMapMem || !pfnUnmapMem || !pfnCmdCopyImageToBuffer) {
        std::cerr << "[FAIL] One or more required Vulkan device PFNs unresolved.\n";
        if (pfnDestroyDevice) pfnDestroyDevice(device, nullptr);
        if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    void* queue = nullptr;
    pfnGetDeviceQueue(device, chosenQueueFamily, 0, &queue);

    // Configure synthetic 64x32 full-res (32x16 quarter-res 2x MSAA) CBR test environment
    constexpr uint32_t kTargetW = 64;
    constexpr uint32_t kTargetH = 32;
    constexpr uint32_t kQuarterW = kTargetW / 2;
    constexpr uint32_t kQuarterH = kTargetH / 2;

    cbr::ConfigManager::Get().Modify([&](cbr::CBRConfig& c) {
        c.targetWidth = kTargetW;
        c.targetHeight = kTargetH;
        c.enabled = true;
        c.enableSpatialFallback = true;
        c.enableColorClamping = true;
        c.historyWeight = 0.90f;
        c.depthTolerance = 0.05f;
        c.jitterDirection = 1;
        c.depthConvention = cbr::DepthConvention::Reversed;
        c.depthNear = 0.1f;
        c.depthFar = 0.0f;
        c.debugView = 0;
        c.sharpeningStrength = 0.0f;
        c.enableCameraMotionFallback = false;
    });

    auto& rtm = cbr::RenderTargetManager::Get();
    auto& pass = cbr::ReconstructionPass::Get();
    auto& jitter = cbr::JitterManager::Get();

    rtm.Initialize(kTargetW, kTargetH);
    rtm.SetPreferredVulkanDepthFormat(126u); // Headless test uses VK_FORMAT_D32_SFLOAT (F-01)
    jitter.Initialize(kTargetW, kTargetH);

    if (!rtm.CreateVulkanResources(device, physDev)) {
        std::cerr << "[FAIL] RenderTargetManager::CreateVulkanResources failed.\n";
        pfnDestroyDevice(device, nullptr);
        pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    // Resolve compiled cbr_reconstruct.spv across build/source layouts
    std::filesystem::path spvDir;
    const std::filesystem::path candidates[] = {
#ifdef CBR_DEFAULT_SHADER_DIR
        std::filesystem::path(CBR_DEFAULT_SHADER_DIR),
#endif
#ifdef CBR_SOURCE_SHADER_SPV_DIR
        std::filesystem::path(CBR_SOURCE_SHADER_SPV_DIR),
#endif
        std::filesystem::path("shaders/spv"),
        std::filesystem::path("shaders"),
        std::filesystem::path("../shaders/spv")
    };
    for (const auto& dir : candidates) {
        std::error_code ec;
        if (!dir.empty() && std::filesystem::exists(dir / "cbr_reconstruct.spv", ec)) {
            spvDir = dir;
            break;
        }
    }
    if (spvDir.empty()) {
        // Defects #9/#10: in strict (CI) mode a missing core shader is a
        // provisioning failure, never a pass.
        if (StrictHeadless()) {
            std::cerr << "[FAIL] Compiled cbr_reconstruct.spv not present on disk (strict headless).\n";
            rtm.DestroyVulkanResources();
            pfnDestroyDevice(device, nullptr);
            pfnDestroyInstance(instance, nullptr);
            return 1;
        }
        std::cout << "[SKIP] Compiled cbr_reconstruct.spv not present on disk; skipping GPU dispatch verification.\n";
        rtm.DestroyVulkanResources();
        pfnDestroyDevice(device, nullptr);
        pfnDestroyInstance(instance, nullptr);
        return 0;
    }
    // Defect #10 (strict mode): required shader variants must exist up front;
    // silently skipping their subtests would overstate coverage in CI.
    if (StrictHeadless()) {
        const char* requiredVariants[] = {
            "cbr_guided_present.spv",
            "cbr_temporal_1x.spv",
            "cbr_reconstruct_1x.spv",
        };
        for (const char* reqName : requiredVariants) {
            std::error_code ecReq;
            if (!std::filesystem::exists(spvDir / reqName, ecReq)) {
                std::cerr << "[FAIL] Required shader variant missing in strict mode: " << (spvDir / reqName).string() << "\n";
                rtm.DestroyVulkanResources();
                pfnDestroyDevice(device, nullptr);
                pfnDestroyInstance(instance, nullptr);
                return 1;
            }
        }
    }

    pass.SetShaderDirectory(spvDir);

    if (!pass.InitializeVulkan(device, physDev) || !pass.GetPipeline()) {
        std::cerr << "[FAIL] ReconstructionPass::InitializeVulkan failed to build compute pipeline from "
                  << (spvDir / "cbr_reconstruct.spv").string() << ".\n";
        pass.Shutdown();
        rtm.DestroyVulkanResources();
        pfnDestroyDevice(device, nullptr);
        pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    const auto& res = rtm.GetVulkanResources();
    if (!pass.UpdateVulkanPingPongDescriptors(
            res.quarterColor.view,
            res.quarterDepth.view,
            res.historyColor[0].view, res.historyDepth[0].view,
            res.historyColor[1].view, res.historyDepth[1].view,
            res.velocity.view,
            res.outputColor.view, res.outputDepth.view,
            res.linearSampler, res.pointSampler)) {
        std::cerr << "[FAIL] UpdateVulkanPingPongDescriptors failed.\n";
        pass.Shutdown();
        rtm.DestroyVulkanResources();
        pfnDestroyDevice(device, nullptr);
        pfnDestroyInstance(instance, nullptr);
        return 1;
    }

    // Command pool & buffer
    VkCommandPoolCreateInfoMin poolInfo{};
    poolInfo.sType = kVkStructureTypeCommandPoolCreateInfo;
    poolInfo.flags = kVkCommandPoolCreateResetCommandBufferBit;
    poolInfo.queueFamilyIndex = chosenQueueFamily;

    void* cmdPool = nullptr;
    void* cmdBuf = nullptr;
    pfnCreateCommandPool(device, &poolInfo, nullptr, &cmdPool);
    VkCommandBufferAllocateInfoMin allocBufInfo{};
    allocBufInfo.sType = kVkStructureTypeCommandBufferAllocateInfo;
    allocBufInfo.commandPool = cmdPool;
    allocBufInfo.level = kVkCommandBufferLevelPrimary;
    allocBufInfo.commandBufferCount = 1;
    pfnAllocCmdBufs(device, &allocBufInfo, &cmdBuf);

    // MSAA RenderPass to populate quarterColor & quarterDepth without TRANSFER MSAA restrictions
    // Uses exact sample count resolved by CreateVulkanResources (2x on GPU, 4x fallback on Lavapipe)
    VkAttachmentDescriptionMin rpAtts[2]{};
    rpAtts[0].format = kVkFormatR16G16B16A16Sfloat;
    rpAtts[0].samples = (res.quarterColor.samples != 0u) ? res.quarterColor.samples : kVkSampleCount2Bit;
    rpAtts[0].loadOp = kVkAttachmentLoadOpClear;
    rpAtts[0].storeOp = kVkAttachmentStoreOpStore;
    rpAtts[0].stencilLoadOp = kVkAttachmentLoadOpDontCare;
    rpAtts[0].stencilStoreOp = kVkAttachmentStoreOpDontCare;
    rpAtts[0].initialLayout = kVkImageLayoutUndefined;
    rpAtts[0].finalLayout = kVkImageLayoutShaderReadOnlyOptimal;

    rpAtts[1].format = kVkFormatD32Sfloat;
    rpAtts[1].samples = (res.quarterDepth.samples != 0u) ? res.quarterDepth.samples : kVkSampleCount2Bit;
    rpAtts[1].loadOp = kVkAttachmentLoadOpClear;
    rpAtts[1].storeOp = kVkAttachmentStoreOpStore;
    rpAtts[1].stencilLoadOp = kVkAttachmentLoadOpDontCare;
    rpAtts[1].stencilStoreOp = kVkAttachmentStoreOpDontCare;
    rpAtts[1].initialLayout = kVkImageLayoutUndefined;
    rpAtts[1].finalLayout = kVkImageLayoutShaderReadOnlyOptimal;

    VkAttachmentReferenceMin colorRef = { 0, kVkImageLayoutColorAttachmentOptimal };
    VkAttachmentReferenceMin depthRef = { 1, kVkImageLayoutDepthStencilAttachmentOptimal };

    VkSubpassDescriptionMin subpass{};
    subpass.pipelineBindPoint = kVkPipelineBindPointGraphics;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    VkRenderPassCreateInfoMin rpInfo{};
    rpInfo.sType = kVkStructureTypeRenderPassCreateInfo;
    rpInfo.attachmentCount = 2;
    rpInfo.pAttachments = rpAtts;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;

    void* renderPass = nullptr;
    void* framebuffer = nullptr;
    if (pfnCreateRenderPass(device, &rpInfo, nullptr, &renderPass) != 0 || !renderPass) {
        std::cerr << "[FAIL] vkCreateRenderPass failed.\n";
        return 1;
    }

    void* fbViews[2] = { res.quarterColor.view, res.quarterDepth.view };
    VkFramebufferCreateInfoMin fbInfo{};
    fbInfo.sType = kVkStructureTypeFramebufferCreateInfo;
    fbInfo.renderPass = renderPass;
    fbInfo.attachmentCount = 2;
    fbInfo.pAttachments = fbViews;
    fbInfo.width = kQuarterW;
    fbInfo.height = kQuarterH;
    fbInfo.layers = 1;
    if (pfnCreateFramebuffer(device, &fbInfo, nullptr, &framebuffer) != 0 || !framebuffer) {
        std::cerr << "[FAIL] vkCreateFramebuffer failed.\n";
        return 1;
    }

    // Host-visible staging buffer for 64x32 readback (oversized: historyColor is
// B10G11R11 and presentOut is RGBA8 now, both 4 bytes/pixel)
    constexpr size_t kStagingSize = static_cast<size_t>(kTargetW) * kTargetH * 8u;
    VkBufferCreateInfoMin bufInfo{};
    bufInfo.sType = kVkStructureTypeBufferCreateInfo;
    bufInfo.size = kStagingSize;
    bufInfo.usage = kVkBufferUsageTransferDstBit;
    bufInfo.sharingMode = 0;

    void* stagingBuf = nullptr;
    void* stagingMem = nullptr;
    pfnCreateBuffer(device, &bufInfo, nullptr, &stagingBuf);
    VkMemoryRequirementsMin memReqs{};
    pfnGetBufMemReqs(device, stagingBuf, &memReqs);

    VkPhysMemPropsMin memProps{};
    pfnGetPhysMemProps(physDev, &memProps);
    uint32_t hostMemType = 0;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memReqs.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & kVkMemoryPropertyHostVisibleCoherentBits) ==
                kVkMemoryPropertyHostVisibleCoherentBits) {
            hostMemType = i;
            break;
        }
    }
    VkMemoryAllocateInfoMin memAlloc{};
    memAlloc.sType = kVkStructureTypeMemoryAllocateInfo;
    memAlloc.allocationSize = memReqs.size;
    memAlloc.memoryTypeIndex = hostMemType;
    pfnAllocMem(device, &memAlloc, nullptr, &stagingMem);
    pfnBindBufMem(device, stagingBuf, stagingMem, 0);

    bool failed = false;

    // Execute Frame 0 (parity 0, writes history[1]), Frame 1 (parity 1, reads history[1] and writes history[0]),
    // and Frame 2 (parity 0, reads history[0] and writes history[1]) to verify full ping-pong feedback loop (Section 5.10)
    for (uint32_t frame = 0; frame < 3; ++frame) {
        jitter.Update(frame);
        pfnResetCmdBuf(cmdBuf, 0);

        VkCommandBufferBeginInfoMin beginInfo{};
        beginInfo.sType = kVkStructureTypeCommandBufferBeginInfo;
        beginInfo.flags = kVkCommandBufferUsageOneTimeSubmitBit;
        pfnBeginCmdBuf(cmdBuf, &beginInfo);

        // Populate 2x MSAA quarterColor with alternating 4x4 quarter-res (8x8 full-res) checkerboard tiles
        // Tile A = (0.75, 0.25, 0.50), Tile B = (0.25, 0.75, 0.50); quarterDepth = 0.50
        VkClearValueMin rpClears[2]{};
        rpClears[0].color = { { 0.75f, 0.25f, 0.50f, 1.0f } };
        rpClears[1].depthStencil = { 0.50f, 0u };

        VkRenderPassBeginInfoMin rpBegin{};
        rpBegin.sType = kVkStructureTypeRenderPassBeginInfo;
        rpBegin.renderPass = renderPass;
        rpBegin.framebuffer = framebuffer;
        rpBegin.renderArea = { 0, 0, kQuarterW, kQuarterH };
        rpBegin.clearValueCount = 2;
        rpBegin.pClearValues = rpClears;

        pfnCmdBeginRenderPass(cmdBuf, &rpBegin, kVkSubpassContentsInline);
        std::vector<VkClearRectMin> oddTileRects;
        for (uint32_t ty = 0; ty < kQuarterH; ty += 4u) {
            for (uint32_t tx = 0; tx < kQuarterW; tx += 4u) {
                if ((((tx / 4u) + (ty / 4u)) & 1u) != 0u) {
                    VkClearRectMin cr{};
                    cr.rect = { static_cast<int32_t>(tx), static_cast<int32_t>(ty), 4u, 4u };
                    cr.baseArrayLayer = 0;
                    cr.layerCount = 1;
                    oddTileRects.push_back(cr);
                }
            }
        }
        VkClearAttachmentMin tileClear{};
        tileClear.aspectMask = kVkImageAspectColorBit;
        tileClear.colorAttachment = 0;
        tileClear.clearValue.color = { { 0.25f, 0.75f, 0.50f, 1.0f } };
        pfnCmdClearAttachments(cmdBuf, 1, &tileClear, static_cast<uint32_t>(oddTileRects.size()), oddTileRects.data());
        pfnCmdEndRenderPass(cmdBuf);

        rtm.SetVulkanImageLayout(res.quarterColor.image, kVkImageLayoutShaderReadOnlyOptimal);
        rtm.SetVulkanImageLayout(res.quarterDepth.image, kVkImageLayoutShaderReadOnlyOptimal);

        // Zero velocity buffer explicitly and keep tracked layout in SHADER_READ_ONLY_OPTIMAL
        const uint32_t oldVelLayout = (frame == 0u) ? kVkImageLayoutUndefined : kVkImageLayoutShaderReadOnlyOptimal;
        cbr::ReconstructionPass::TransitionImageLayout(
            cmdBuf, res.velocity.image,
            oldVelLayout, kVkImageLayoutTransferDstOptimal,
            kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
            0, kVkAccessTransferWriteBit, res.velocity.aspectMask);
        const VkClearColorValueMin zeroVel{ { 0.0f, 0.0f, 0.0f, 0.0f } };
        const VkImageSubresourceRangeMin velRange{ kVkImageAspectColorBit, 0, 1, 0, 1 };
        pfnCmdClearColorImage(cmdBuf, res.velocity.image, kVkImageLayoutTransferDstOptimal, &zeroVel, 1, &velRange);
        cbr::ReconstructionPass::TransitionImageLayout(
            cmdBuf, res.velocity.image,
            kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.velocity.aspectMask);

        const uint32_t activeSetIdx = rtm.GetCurrentHistoryIndex() & 1u;
        const uint32_t writtenIdx = 1u - activeSetIdx;

        // Dispatch CBR reconstruction compute shader
        if (!pass.DispatchVulkan(cmdBuf, frame)) {
            std::cerr << "[FAIL] DispatchVulkan returned false on frame " << frame << ".\n";
            failed = true;
            break;
        }
        rtm.SwapHistoryBuffers();

        // Read back just-written history color buffer into staging buffer
        cbr::ReconstructionPass::TransitionImageLayout(
            cmdBuf, res.historyColor[writtenIdx].image,
            kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferSrcOptimal,
            kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
            kVkAccessShaderReadBit, kVkAccessTransferReadBit, res.historyColor[writtenIdx].aspectMask);

        VkBufferImageCopyMin copyRegion{};
        copyRegion.imageSubresource = { kVkImageAspectColorBit, 0, 0, 1 };
        copyRegion.imageOffset = { 0, 0, 0 };
        copyRegion.imageExtent = { kTargetW, kTargetH, 1 };
        pfnCmdCopyImageToBuffer(cmdBuf, res.historyColor[writtenIdx].image,
                                kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyRegion);

        cbr::ReconstructionPass::TransitionImageLayout(
            cmdBuf, res.historyColor[writtenIdx].image,
            kVkImageLayoutTransferSrcOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
            kVkAccessTransferReadBit, kVkAccessShaderReadBit, res.historyColor[writtenIdx].aspectMask);

        pfnEndCmdBuf(cmdBuf);

        VkSubmitInfoMin submitInfo{};
        submitInfo.sType = kVkStructureTypeSubmitInfo;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &cmdBuf;
        if (pfnQueueSubmit(queue, 1, &submitInfo, nullptr) != 0) {
            std::cerr << "[FAIL] vkQueueSubmit failed on frame " << frame << ".\n";
            failed = true;
            break;
        }
        pfnQueueWaitIdle(queue);

        void* mapped = nullptr;
        if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mapped) != 0 || !mapped) {
            std::cerr << "[FAIL] vkMapMemory failed on frame " << frame << ".\n";
            failed = true;
            break;
        }
        size_t nonZeroCount = 0;
        size_t interiorExactCount = 0;
        size_t interiorTotalCount = 0;
        for (uint32_t y = 0; y < kTargetH; ++y) {
            for (uint32_t x = 0; x < kTargetW; ++x) {
                float px[4];
                LoadHistoryPixel(mapped, static_cast<size_t>(y) * kTargetW + x, px);
                const float r = px[0];
                const float g = px[1];
                const float b = px[2];
                const float a = px[3];

                const bool finite = std::isfinite(r) && std::isfinite(g) && std::isfinite(b) && std::isfinite(a);
                const bool nonzero = finite && (r > 0.1f && g > 0.1f && b > 0.1f) && (std::fabs(a - 1.0f) < 1e-2f);
                if (nonzero) ++nonZeroCount;

                // Each 4x4 quarter tile corresponds to an 8x8 full-res tile; check interior pixels away from 1-pixel borders
                const uint32_t lx = x % 8u;
                const uint32_t ly = y % 8u;
                if (lx >= 1u && lx <= 6u && ly >= 1u && ly <= 6u) {
                    ++interiorTotalCount;
                    const bool oddTile = ((((x / 8u) + (y / 8u)) & 1u) != 0u);
                    const float expR = oddTile ? 0.25f : 0.75f;
                    const float expG = oddTile ? 0.75f : 0.25f;
                    const float expB = 0.50f;
                    if (std::fabs(r - expR) < 1e-2f &&
                        std::fabs(g - expG) < 1e-2f &&
                        std::fabs(b - expB) < 1e-2f) {
                        ++interiorExactCount;
                    }
                }
            }
        }
        pfnUnmapMem(device, stagingMem);

        std::cout << "[INFO] Frame " << frame << " readback (history[" << writtenIdx << "]): "
                  << nonZeroCount << "/" << (kTargetW * kTargetH) << " non-zero, "
                  << interiorExactCount << "/" << interiorTotalCount << " interior matches.\n";

        if (nonZeroCount != static_cast<size_t>(kTargetW) * kTargetH ||
            interiorExactCount != interiorTotalCount) {
            std::cerr << "[FAIL] Frame " << frame << " reconstructed image mismatch.\n";
            failed = true;
            break;
        }
    }

    // Subtest 2x Stage 1 + Stage 2 (cbr_guided_present.spv with hasCbrHistory = true / bit 8u)
    if (!failed && std::filesystem::exists(spvDir / "cbr_guided_present.spv")) {
        if (!res.presentOut.image) {
            std::cerr << "[FAIL] 2x Stage 2 presentOut image is VK_NULL_HANDLE.\n";
            failed = true;
        }
    }
    if (!failed && std::filesystem::exists(spvDir / "cbr_guided_present.spv")) {
        const uint32_t justWritten2x = rtm.GetCurrentHistoryIndex() & 1u;
        for (int s2Pass = 0; s2Pass < 2 && !failed; ++s2Pass) {
            const float sharpVal = (s2Pass == 0) ? 0.0f : 0.25f;
            const uint32_t s2FrameIdx = 2u + static_cast<uint32_t>(s2Pass);
            cbr::ConfigManager::Get().Modify([sharpVal](cbr::CBRConfig& c) {
                c.sharpeningStrength = sharpVal;
            });
            pfnResetCmdBuf(cmdBuf, 0);
            VkCommandBufferBeginInfoMin beginInfoS2{};
            beginInfoS2.sType = kVkStructureTypeCommandBufferBeginInfo;
            beginInfoS2.flags = kVkCommandBufferUsageOneTimeSubmitBit;
            pfnBeginCmdBuf(cmdBuf, &beginInfoS2);

            pass.DispatchVulkanTonemapPresent(cmdBuf, s2FrameIdx, justWritten2x, false /* hasGuide */, true /* encodeSrgb */);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.presentOut.image, 1 /* GENERAL */, kVkImageLayoutTransferSrcOptimal,
                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                0x40 /* SHADER_WRITE */, kVkAccessTransferReadBit, res.presentOut.aspectMask);
            VkBufferImageCopyMin copyS2{};
            copyS2.imageSubresource = { kVkImageAspectColorBit, 0, 0, 1 };
            copyS2.imageExtent = { kTargetW, kTargetH, 1 };
            pfnCmdCopyImageToBuffer(cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyS2);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1 /* GENERAL */,
                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                kVkAccessTransferReadBit, 0x40 /* SHADER_WRITE */, res.presentOut.aspectMask);
            pfnEndCmdBuf(cmdBuf);

            VkSubmitInfoMin submitS2{};
            submitS2.sType = kVkStructureTypeSubmitInfo;
            submitS2.commandBufferCount = 1;
            submitS2.pCommandBuffers = &cmdBuf;
            pfnQueueSubmit(queue, 1, &submitS2, nullptr);
            pfnQueueWaitIdle(queue);

            void* mapped2xS2 = nullptr;
            if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mapped2xS2) == 0 && mapped2xS2) {
                size_t valid2xS2 = 0;
                double sumMaxS2 = 0.0; // Defect #13: mean-brightness sanity beyond per-pixel validity
                for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                    float px[4];
                    LoadPresentPixel(mapped2xS2, i, px);
                    const float r = px[0];
                    const float g = px[1];
                    const float b = px[2];
                    const float a = px[3];
                    if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
                        (r > 0.05f || g > 0.05f || b > 0.05f) && std::fabs(a - 1.0f) < 1e-2f) {
                        ++valid2xS2;
                        sumMaxS2 += std::max(r, std::max(g, b));
                    }
                }
                pfnUnmapMem(device, stagingMem);
                const double meanMaxS2 = sumMaxS2 / static_cast<double>(kTargetW * kTargetH);
                if (meanMaxS2 < 0.05 || meanMaxS2 > 0.98) {
                    std::cerr << "[FAIL] Stage-2 mean brightness out of range: " << meanMaxS2 << "\n";
                    failed = true;
                }
                std::cout << "[INFO] 2x MSAA Stage 1 + Stage 2 subtest (sharp=" << sharpVal
                          << ", cbr_guided_present.spv): "
                          << valid2xS2 << "/" << (kTargetW * kTargetH) << " valid non-zero pixels.\n";
                if (valid2xS2 != static_cast<size_t>(kTargetW) * kTargetH) {
                    failed = true;
                }
            } else {
                failed = true;
            }
        }
        // Guided Stage-2 composite (hasGuide = true) + ring-buffer slot wraparound (frames 4, 5 mod 4)
        for (int s2GuidePass = 0; s2GuidePass < 2 && !failed; ++s2GuidePass) {
            const float sharpVal = (s2GuidePass == 0) ? 0.0f : 0.25f;
            const uint32_t s2GuideFrameIdx = 4u + static_cast<uint32_t>(s2GuidePass);
            cbr::ConfigManager::Get().Modify([sharpVal](cbr::CBRConfig& c) {
                c.sharpeningStrength = sharpVal;
            });
            pfnResetCmdBuf(cmdBuf, 0);
            VkCommandBufferBeginInfoMin beginGuide{};
            beginGuide.sType = kVkStructureTypeCommandBufferBeginInfo;
            beginGuide.flags = kVkCommandBufferUsageOneTimeSubmitBit;
            pfnBeginCmdBuf(cmdBuf, &beginGuide);

            const uint32_t gOld = rtm.GetVulkanImageLayout(res.swapchainGuide.image);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.swapchainGuide.image, gOld, kVkImageLayoutTransferDstOptimal,
                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                kVkAccessShaderReadBit, kVkAccessTransferWriteBit, res.swapchainGuide.aspectMask);
            const VkClearColorValueMin guideCol{ { 0.40f, 0.50f, 0.60f, 1.0f } };
            const VkImageSubresourceRangeMin guideRange{ kVkImageAspectColorBit, 0, 1, 0, 1 };
            pfnCmdClearColorImage(cmdBuf, res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal, &guideCol, 1, &guideRange);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.swapchainGuide.aspectMask);

            pass.DispatchVulkanTonemapPresent(cmdBuf, s2GuideFrameIdx, justWritten2x, true /* hasGuide */, true /* encodeSrgb */);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.presentOut.image, 1 /* GENERAL */, kVkImageLayoutTransferSrcOptimal,
                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                0x40 /* SHADER_WRITE */, kVkAccessTransferReadBit, res.presentOut.aspectMask);
            VkBufferImageCopyMin copyGuide{};
            copyGuide.imageSubresource = { kVkImageAspectColorBit, 0, 0, 1 };
            copyGuide.imageExtent = { kTargetW, kTargetH, 1 };
            pfnCmdCopyImageToBuffer(cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyGuide);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1 /* GENERAL */,
                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                kVkAccessTransferReadBit, 0x40 /* SHADER_WRITE */, res.presentOut.aspectMask);
            pfnEndCmdBuf(cmdBuf);

            VkSubmitInfoMin submitGuide{};
            submitGuide.sType = kVkStructureTypeSubmitInfo;
            submitGuide.commandBufferCount = 1;
            submitGuide.pCommandBuffers = &cmdBuf;
            pfnQueueSubmit(queue, 1, &submitGuide, nullptr);
            pfnQueueWaitIdle(queue);

            void* mappedGuide = nullptr;
            if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mappedGuide) == 0 && mappedGuide) {
                size_t validGuide = 0;
                double sumMaxGuide = 0.0; // Defect #13
                for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                    float px[4];
                    LoadPresentPixel(mappedGuide, i, px);
                    const float r = px[0];
                    const float g = px[1];
                    const float b = px[2];
                    const float a = px[3];
                    if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
                        (r > 0.05f || g > 0.05f || b > 0.05f) && std::fabs(a - 1.0f) < 1e-2f) {
                        ++validGuide;
                        sumMaxGuide += std::max(r, std::max(g, b));
                    }
                }
                pfnUnmapMem(device, stagingMem);
                const double meanMaxGuide = sumMaxGuide / static_cast<double>(kTargetW * kTargetH);
                if (meanMaxGuide < 0.05 || meanMaxGuide > 0.98) {
                    std::cerr << "[FAIL] Guided Stage-2 mean brightness out of range: " << meanMaxGuide << "\n";
                    failed = true;
                }
                std::cout << "[INFO] 2x MSAA Stage 2 Guided composite subtest (hasGuide=1, sharp=" << sharpVal
                          << ", frame=" << s2GuideFrameIdx << "): "
                          << validGuide << "/" << (kTargetW * kTargetH) << " valid pixels.\n";
                if (validGuide != static_cast<size_t>(kTargetW) * kTargetH) {
                    failed = true;
                }
            } else {
                failed = true;
            }
        }
        cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) { c.sharpeningStrength = 0.0f; });
    }

    // Subtest: Reversed-Z Skybox (d=0.0) & +Inf/NaN Velocity Disocclusion + Odd-Frame Parity-Preserving Edge
    if (!failed) {
        auto run2xFrame = [&](uint32_t frameIdx, bool splitHalfSky, bool splitEdge,
                              float velX, float velY, uint32_t dbgMode,
                              std::vector<float>& outRgba) -> bool {
            cbr::ConfigManager::Get().Modify([&](cbr::CBRConfig& c) {
                c.debugView = dbgMode;
                c.depthTolerance = 0.01f;
                c.historyWeight = 0.90f;
            });
            jitter.Update(frameIdx);
            pfnResetCmdBuf(cmdBuf, 0);
            VkCommandBufferBeginInfoMin bInfo{};
            bInfo.sType = kVkStructureTypeCommandBufferBeginInfo;
            bInfo.flags = kVkCommandBufferUsageOneTimeSubmitBit;
            pfnBeginCmdBuf(cmdBuf, &bInfo);

            VkClearValueMin clears[2]{};
            if (splitEdge) {
                clears[0].color = { { 0.10f, 0.10f, 0.10f, 1.0f } };
            } else {
                clears[0].color = { { 0.80f, 0.10f, 0.10f, 1.0f } };
            }
            clears[1].depthStencil = { 0.50f, 0u };

            VkRenderPassBeginInfoMin rpB{};
            rpB.sType = kVkStructureTypeRenderPassBeginInfo;
            rpB.renderPass = renderPass;
            rpB.framebuffer = framebuffer;
            rpB.renderArea = { 0, 0, kQuarterW, kQuarterH };
            rpB.clearValueCount = 2;
            rpB.pClearValues = clears;
            pfnCmdBeginRenderPass(cmdBuf, &rpB, kVkSubpassContentsInline);

            if (splitHalfSky) {
                VkClearAttachmentMin skyClears[2]{};
                skyClears[0].aspectMask = kVkImageAspectColorBit;
                skyClears[0].colorAttachment = 0;
                skyClears[0].clearValue.color = { { 0.10f, 0.40f, 0.90f, 1.0f } };
                skyClears[1].aspectMask = kVkImageAspectDepthBit;
                skyClears[1].clearValue.depthStencil = { 0.0f, 0u };
                VkClearRectMin skyRect{};
                skyRect.rect = { static_cast<int32_t>(kQuarterW / 2u), 0, kQuarterW / 2u, kQuarterH };
                skyRect.layerCount = 1;
                pfnCmdClearAttachments(cmdBuf, 2, skyClears, 1, &skyRect);
            } else if (splitEdge) {
                VkClearAttachmentMin fgClear{};
                fgClear.aspectMask = kVkImageAspectColorBit;
                fgClear.colorAttachment = 0;
                fgClear.clearValue.color = { { 0.90f, 0.90f, 0.90f, 1.0f } };
                VkClearRectMin fgRect{};
                fgRect.rect = { static_cast<int32_t>(kQuarterW / 2u), 0, kQuarterW / 2u, kQuarterH };
                fgRect.layerCount = 1;
                pfnCmdClearAttachments(cmdBuf, 1, &fgClear, 1, &fgRect);
            }
            pfnCmdEndRenderPass(cmdBuf);

            rtm.SetVulkanImageLayout(res.quarterColor.image, kVkImageLayoutShaderReadOnlyOptimal);
            rtm.SetVulkanImageLayout(res.quarterDepth.image, kVkImageLayoutShaderReadOnlyOptimal);

            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.velocity.image,
                rtm.GetVulkanImageLayout(res.velocity.image), kVkImageLayoutTransferDstOptimal,
                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                kVkAccessShaderReadBit, kVkAccessTransferWriteBit, res.velocity.aspectMask);
            const VkClearColorValueMin vClear{ { velX, velY, 0.0f, 0.0f } };
            const VkImageSubresourceRangeMin vRange{ kVkImageAspectColorBit, 0, 1, 0, 1 };
            pfnCmdClearColorImage(cmdBuf, res.velocity.image, kVkImageLayoutTransferDstOptimal, &vClear, 1, &vRange);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.velocity.image,
                kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.velocity.aspectMask);

            const uint32_t wIdx = 1u - (rtm.GetCurrentHistoryIndex() & 1u);
            if (!pass.DispatchVulkan(cmdBuf, frameIdx)) return false;
            rtm.SwapHistoryBuffers();

            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.historyColor[wIdx].image,
                kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferSrcOptimal,
                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                kVkAccessShaderReadBit, kVkAccessTransferReadBit, res.historyColor[wIdx].aspectMask);
            VkBufferImageCopyMin copyRg{};
            copyRg.imageSubresource = { kVkImageAspectColorBit, 0, 0, 1 };
            copyRg.imageExtent = { kTargetW, kTargetH, 1 };
            pfnCmdCopyImageToBuffer(cmdBuf, res.historyColor[wIdx].image,
                                    kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyRg);
            cbr::ReconstructionPass::TransitionImageLayout(
                cmdBuf, res.historyColor[wIdx].image,
                kVkImageLayoutTransferSrcOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                kVkAccessTransferReadBit, kVkAccessShaderReadBit, res.historyColor[wIdx].aspectMask);
            pfnEndCmdBuf(cmdBuf);

            VkSubmitInfoMin sInfo{};
            sInfo.sType = kVkStructureTypeSubmitInfo;
            sInfo.commandBufferCount = 1;
            sInfo.pCommandBuffers = &cmdBuf;
            if (pfnQueueSubmit(queue, 1, &sInfo, nullptr) != 0) return false;
            pfnQueueWaitIdle(queue);

            void* mPtr = nullptr;
            if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mPtr) != 0 || !mPtr) return false;
            outRgba.resize(static_cast<size_t>(kTargetW) * kTargetH * 4u);
            for (size_t p = 0; p < static_cast<size_t>(kTargetW) * kTargetH; ++p) {
                float px[4];
                LoadHistoryPixel(mPtr, p, px);
                for (int c = 0; c < 4; ++c) outRgba[p * 4u + static_cast<size_t>(c)] = px[c];
            }
            pfnUnmapMem(device, stagingMem);
            return true;
        };

        std::vector<float> rgba;
        // 1) Skybox disocclusion (fg 0.50 -> right half sky 0.0 in DebugView=2 must mark right half RED, left half GREEN)
        rtm.ResetHistory();
        if (!run2xFrame(0u, false, false, 0.0f, 0.0f, 0u, rgba)) failed = true;
        if (!failed && !run2xFrame(1u, true, false, 0.0f, 0.0f, 2u, rgba)) failed = true;
        if (!failed) {
            size_t fgGreen = 0, skyRed = 0;
            for (uint32_t y = 2; y < kTargetH - 2; ++y) {
                const size_t fgIdx = (static_cast<size_t>(y) * kTargetW + 8u) * 4u;
                const size_t skyIdx = (static_cast<size_t>(y) * kTargetW + 48u) * 4u;
                if (rgba[fgIdx + 1] > 0.85f && rgba[fgIdx + 0] < 0.15f) ++fgGreen;
                if (rgba[skyIdx + 0] > 0.85f && rgba[skyIdx + 1] < 0.15f) ++skyRed;
            }
            std::cout << "[INFO] Skybox DebugView=2 subtest: fgGreen=" << fgGreen
                      << "/28, skyRed=" << skyRed << "/28.\n";
            if (fgGreen != 28u || skyRed != 28u) {
                const size_t dbgFg = (16u * kTargetW + 8u) * 4u;
                const size_t dbgSky = (16u * kTargetW + 48u) * 4u;
                std::cerr << "[FAIL] Skybox sample y=16 fg=(" << rgba[dbgFg] << "," << rgba[dbgFg + 1]
                          << "," << rgba[dbgFg + 2] << ") sky=(" << rgba[dbgSky] << ","
                          << rgba[dbgSky + 1] << "," << rgba[dbgSky + 2] << ").\n";
                failed = true;
            }
        }

        // 2) +Inf / NaN velocity must force disocclusion without writing NaN/Inf pixels
        if (!failed) {
            rtm.ResetHistory();
            if (!run2xFrame(0u, true, false, 0.0f, 0.0f, 0u, rgba)) failed = true;
            const float infVal = std::numeric_limits<float>::infinity();
            const float nanVal = std::numeric_limits<float>::quiet_NaN();
            if (!failed && !run2xFrame(1u, false, false, infVal, nanVal, 0u, rgba)) failed = true;
            if (!failed) {
                size_t cleanRed = 0;
                for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                    const float r = rgba[i * 4 + 0];
                    const float g = rgba[i * 4 + 1];
                    const float b = rgba[i * 4 + 2];
                    const float a = rgba[i * 4 + 3];
                    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(a)) {
                        failed = true;
                        break;
                    }
                    if (r > 0.70f && g < 0.20f && b < 0.20f) ++cleanRed;
                }
                std::cout << "[INFO] +Inf/NaN velocity disocclusion subtest: cleanRed="
                          << cleanRed << "/" << (kTargetW * kTargetH) << ".\n";
                if (cleanRed != static_cast<size_t>(kTargetW) * kTargetH) failed = true;
            }
        }

        // 3) Odd-frame shifted edge with ResetHistory parity preservation (Frame 1 stays parity 1, clean monotonic edge)
        if (!failed) {
            rtm.ResetHistory();
            if (!run2xFrame(0u, false, true, 0.0f, 0.0f, 0u, rgba)) failed = true;
            rtm.ResetHistory();
            if (!failed && !run2xFrame(1u, false, true, 0.0f, 0.0f, 0u, rgba)) failed = true;
            if (!failed) {
                const size_t row = 16u * kTargetW;
                const float leftVal  = rgba[(row + 28u) * 4u];
                const float rightVal = rgba[(row + 36u) * 4u];
                const float c31      = rgba[(row + 31u) * 4u];
                const float c33      = rgba[(row + 33u) * 4u];
                const bool cleanStep = std::isfinite(leftVal) && std::isfinite(rightVal) &&
                                       (leftVal < 0.20f) && (rightVal > 0.80f) &&
                                       (c31 < 0.20f) && (c33 > 0.80f) && (c31 <= c33 + 1e-4f);
                std::cout << "[INFO] Odd-frame edge alignment subtest: x=28(" << leftVal
                          << ") -> x=31(" << c31 << ") -> x=33(" << c33
                          << ") -> x=36(" << rightVal << ").\n";
                if (!cleanStep) failed = true;
            }
        }

        // 4) DebugView=1 (CheckerboardMask) Stage 1 + Stage 2 passthrough preserves exact parity mask
        if (!failed) {
            rtm.ResetHistory();
            if (!run2xFrame(6u /* even parity, ring slot 2 */, false, false, 0.0f, 0.0f, 1u, rgba)) failed = true;
            if (!failed) {
                size_t whiteOk = 0, darkOk = 0;
                for (uint32_t y = 0; y < kTargetH; ++y) {
                    for (uint32_t x = 0; x < kTargetW; ++x) {
                        const size_t idx = (static_cast<size_t>(y) * kTargetW + x) * 4u;
                        const bool expActive = (((x ^ y) & 1u) == 0u);
                        if (expActive && rgba[idx] > 0.90f && rgba[idx + 1] > 0.90f && rgba[idx + 2] > 0.90f) {
                            ++whiteOk;
                        } else if (!expActive && rgba[idx] < 0.10f && rgba[idx + 1] < 0.10f && rgba[idx + 2] < 0.10f) {
                            ++darkOk;
                        }
                    }
                }
                std::cout << "[INFO] DebugView=1 Stage 1 mask subtest: white=" << whiteOk
                          << "/1024, dark=" << darkOk << "/1024.\n";
                if (whiteOk != 1024u || darkOk != 1024u) failed = true;
            }
            if (!failed && std::filesystem::exists(spvDir / "cbr_guided_present.spv")) {
                const uint32_t maskHistIdx = rtm.GetCurrentHistoryIndex() & 1u;
                pfnResetCmdBuf(cmdBuf, 0);
                VkCommandBufferBeginInfoMin bMaskS2{};
                bMaskS2.sType = kVkStructureTypeCommandBufferBeginInfo;
                bMaskS2.flags = kVkCommandBufferUsageOneTimeSubmitBit;
                pfnBeginCmdBuf(cmdBuf, &bMaskS2);
                pass.DispatchVulkanTonemapPresent(cmdBuf, 6u, maskHistIdx, false /* hasGuide */, false /* linear */);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res.presentOut.image, 1 /* GENERAL */, kVkImageLayoutTransferSrcOptimal,
                    kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                    0x40 /* SHADER_WRITE */, kVkAccessTransferReadBit, res.presentOut.aspectMask);
                VkBufferImageCopyMin copyMaskS2{};
                copyMaskS2.imageSubresource = { kVkImageAspectColorBit, 0, 0, 1 };
                copyMaskS2.imageExtent = { kTargetW, kTargetH, 1 };
                pfnCmdCopyImageToBuffer(cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyMaskS2);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1 /* GENERAL */,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                    kVkAccessTransferReadBit, 0x40 /* SHADER_WRITE */, res.presentOut.aspectMask);
                pfnEndCmdBuf(cmdBuf);
                VkSubmitInfoMin sMaskS2{};
                sMaskS2.sType = kVkStructureTypeSubmitInfo;
                sMaskS2.commandBufferCount = 1;
                sMaskS2.pCommandBuffers = &cmdBuf;
                pfnQueueSubmit(queue, 1, &sMaskS2, nullptr);
                pfnQueueWaitIdle(queue);
                void* mappedMask = nullptr;
                if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mappedMask) == 0 && mappedMask) {
                    size_t s2White = 0, s2Dark = 0;
                    for (uint32_t y = 0; y < kTargetH; ++y) {
                        for (uint32_t x = 0; x < kTargetW; ++x) {
                            float px[4];
                            LoadPresentPixel(mappedMask, static_cast<size_t>(y) * kTargetW + x, px);
                            const float r = px[0];
                            const bool expActive = (((x ^ y) & 1u) == 0u);
                            if (expActive && r > 0.90f) ++s2White;
                            else if (!expActive && r < 0.10f) ++s2Dark;
                        }
                    }
                    pfnUnmapMem(device, stagingMem);
                    std::cout << "[INFO] DebugView=1 Stage 2 passthrough subtest: white=" << s2White
                              << "/1024, dark=" << s2Dark << "/1024.\n";
                    if (s2White != 1024u || s2Dark != 1024u) failed = true;
                } else {
                    failed = true;
                }
            }
        }

        // 5) DebugView=7 (SampleDiff) with identical sample0/sample1 reports clean blue baseline (0, 0, 0.08)
        if (!failed) {
            rtm.ResetHistory();
            if (!run2xFrame(7u /* odd parity, ring slot 3 */, false, false, 0.0f, 0.0f, 7u, rgba)) failed = true;
            if (!failed) {
                size_t cleanFloor = 0;
                for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                    const float r = rgba[i * 4 + 0];
                    const float g = rgba[i * 4 + 1];
                    const float b = rgba[i * 4 + 2];
                    const float a = rgba[i * 4 + 3];
                    if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
                        r < 0.05f && g < 0.05f && b > 0.04f && b < 0.15f && std::fabs(a - 1.0f) < 1e-2f) {
                        ++cleanFloor;
                    }
                }
                std::cout << "[INFO] DebugView=7 (SampleDiff) uniform-sample subtest: cleanFloor="
                          << cleanFloor << "/" << (kTargetW * kTargetH) << ".\n";
                if (cleanFloor != static_cast<size_t>(kTargetW) * kTargetH) failed = true;
            }
        }
        cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
            c.debugView = 0u;
            c.sharpeningStrength = 0.0f;
        });

        // 6) Zero-Copy Direct View Binding subtest (ExecuteNativeQuarter2xCbrComposite without TRANSFER_SRC_BIT)
        if (!failed && rtm.GetDimensions().msaaSamples == 2u &&
            std::filesystem::exists(spvDir / "cbr_guided_present.spv")) {
            struct VkImageCreateInfoMin {
                uint32_t        sType;
                const void*     pNext;
                uint32_t        flags;
                uint32_t        imageType;
                uint32_t        format;
                VkExtent3DMin   extent;
                uint32_t        mipLevels;
                uint32_t        arrayLayers;
                uint32_t        samples;
                uint32_t        tiling;
                uint32_t        usage;
                uint32_t        sharingMode;
                uint32_t        queueFamilyIndexCount;
                const uint32_t* pQueueFamilyIndices;
                uint32_t        initialLayout;
            };
            struct VkImageViewCreateInfoMin {
                uint32_t                   sType;
                const void*                pNext;
                uint32_t                   flags;
                void*                      image;
                uint32_t                   viewType;
                uint32_t                   format;
                struct { uint32_t r, g, b, a; } components;
                VkImageSubresourceRangeMin subresourceRange;
            };
#if defined(_WIN64) || defined(__x86_64__) || defined(__LP64__)
            static_assert(sizeof(VkImageCreateInfoMin) == 88, "VkImageCreateInfo size mismatch");
            static_assert(sizeof(VkImageViewCreateInfoMin) == 80, "VkImageViewCreateInfo size mismatch");
#endif
            using PFN_vkCreateImage = int (CBR_VK_CALL *)(void*, const VkImageCreateInfoMin*, const void*, void**);
            using PFN_vkDestroyImage = void (CBR_VK_CALL *)(void*, void*, const void*);
            using PFN_vkGetImageMemoryRequirements = void (CBR_VK_CALL *)(void*, void*, VkMemoryRequirementsMin*);
            using PFN_vkBindImageMemory = int (CBR_VK_CALL *)(void*, void*, void*, uint64_t);
            using PFN_vkCreateImageView = int (CBR_VK_CALL *)(void*, const VkImageViewCreateInfoMin*, const void*, void**);
            using PFN_vkDestroyImageView = void (CBR_VK_CALL *)(void*, void*, const void*);

            auto pfnCreateImage = reinterpret_cast<PFN_vkCreateImage>(vk.GetSym("vkCreateImage"));
            auto pfnDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(vk.GetSym("vkDestroyImage"));
            auto pfnGetImgMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(vk.GetSym("vkGetImageMemoryRequirements"));
            auto pfnBindImgMem = reinterpret_cast<PFN_vkBindImageMemory>(vk.GetSym("vkBindImageMemory"));
            auto pfnCreateImageView = reinterpret_cast<PFN_vkCreateImageView>(vk.GetSym("vkCreateImageView"));
            auto pfnDestroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(vk.GetSym("vkDestroyImageView"));

            if (pfnCreateImage && pfnDestroyImage && pfnGetImgMemReqs && pfnBindImgMem &&
                pfnCreateImageView && pfnDestroyImageView && pfnGetPhysMemProps) {
                VkPhysMemPropsMin physMem{};
                pfnGetPhysMemProps(physDev, &physMem);
                auto findMemType = [&](uint32_t typeBits, uint32_t reqProps) -> uint32_t {
                    for (uint32_t mi = 0; mi < physMem.memoryTypeCount; ++mi) {
                        if ((typeBits & (1u << mi)) && (physMem.memoryTypes[mi].propertyFlags & reqProps) == reqProps) {
                            return mi;
                        }
                    }
                    for (uint32_t mi = 0; mi < physMem.memoryTypeCount; ++mi) {
                        if (typeBits & (1u << mi)) return mi;
                    }
                    return 0u;
                };
                auto createImageAndView = [&](uint32_t w, uint32_t h, uint32_t fmt, uint32_t samples,
                                              uint32_t usage, uint32_t aspect,
                                              void*& outImg, void*& outMem, void*& outView) -> bool {
                    VkImageCreateInfoMin imgCi{};
                    imgCi.sType = 14u;
                    imgCi.imageType = 1u;
                    imgCi.format = fmt;
                    imgCi.extent = { w, h, 1u };
                    imgCi.mipLevels = 1u;
                    imgCi.arrayLayers = 1u;
                    imgCi.samples = samples;
                    imgCi.tiling = 0u;
                    imgCi.usage = usage;
                    if (pfnCreateImage(device, &imgCi, nullptr, &outImg) != 0 || !outImg) return false;
                    VkMemoryRequirementsMin req{};
                    pfnGetImgMemReqs(device, outImg, &req);
                    VkMemoryAllocateInfoMin allocI{ kVkStructureTypeMemoryAllocateInfo, nullptr, req.size, findMemType(req.memoryTypeBits, 1u) };
                    if (pfnAllocMem(device, &allocI, nullptr, &outMem) != 0 || !outMem) return false;
                    if (pfnBindImgMem(device, outImg, outMem, 0u) != 0) return false;
                    VkImageViewCreateInfoMin viewCi{};
                    viewCi.sType = 15u;
                    viewCi.image = outImg;
                    viewCi.viewType = 1u;
                    viewCi.format = fmt;
                    viewCi.subresourceRange = { aspect, 0u, 1u, 0u, 1u };
                    return pfnCreateImageView(device, &viewCi, nullptr, &outView) == 0 && outView != nullptr;
                };

                void* zcColImg = nullptr; void* zcColMem = nullptr; void* zcColView = nullptr;
                void* zcDepImg = nullptr; void* zcDepMem = nullptr; void* zcDepView = nullptr;
                void* zcSwpImg = nullptr; void* zcSwpMem = nullptr; void* zcSwpView = nullptr;
                // Crucially omit VK_IMAGE_USAGE_TRANSFER_SRC_BIT (0x1) on zcColImg & zcDepImg so validation fails if CopyImageRegion is used
                const uint32_t msaaS = (res.quarterColor.samples != 0u) ? res.quarterColor.samples : kVkSampleCount2Bit;
                const bool zcAllocOk =
                    createImageAndView(kQuarterW, kQuarterH, kVkFormatR16G16B16A16Sfloat, msaaS, 0x04u | 0x10u, kVkImageAspectColorBit, zcColImg, zcColMem, zcColView) &&
                    createImageAndView(kQuarterW, kQuarterH, kVkFormatD32Sfloat, (res.quarterDepth.samples != 0u) ? res.quarterDepth.samples : msaaS, 0x04u | 0x20u, kVkImageAspectDepthBit, zcDepImg, zcDepMem, zcDepView) &&
                    createImageAndView(kTargetW, kTargetH, kVkFormatR16G16B16A16Sfloat, 1u, 0x01u | 0x02u | 0x10u, kVkImageAspectColorBit, zcSwpImg, zcSwpMem, zcSwpView);

                VkAttachmentDescriptionMin zcAtts[2]{};
                zcAtts[0] = rpAtts[0];
                zcAtts[0].samples = msaaS;
                zcAtts[0].finalLayout = kVkImageLayoutColorAttachmentOptimal;
                zcAtts[1] = rpAtts[1];
                zcAtts[1].samples = (res.quarterDepth.samples != 0u) ? res.quarterDepth.samples : msaaS;
                zcAtts[1].finalLayout = kVkImageLayoutDepthStencilAttachmentOptimal;
                VkRenderPassCreateInfoMin zcRpInfo = rpInfo;
                zcRpInfo.pAttachments = zcAtts;
                void* zcRp = nullptr;
                void* zcFb = nullptr;
                if (zcAllocOk && pfnCreateRenderPass(device, &zcRpInfo, nullptr, &zcRp) == 0 && zcRp) {
                    void* zcFbViews[2] = { zcColView, zcDepView };
                    VkFramebufferCreateInfoMin zcFbInfo{};
                    zcFbInfo.sType = kVkStructureTypeFramebufferCreateInfo;
                    zcFbInfo.renderPass = zcRp;
                    zcFbInfo.attachmentCount = 2;
                    zcFbInfo.pAttachments = zcFbViews;
                    zcFbInfo.width = kQuarterW;
                    zcFbInfo.height = kQuarterH;
                    zcFbInfo.layers = 1;
                    if (pfnCreateFramebuffer(device, &zcFbInfo, nullptr, &zcFb) == 0 && zcFb) {
                        rtm.ResetHistory();
                        for (uint32_t zcFrame = 10u; zcFrame <= 11u && !failed; ++zcFrame) {
                            pfnResetCmdBuf(cmdBuf, 0);
                            VkCommandBufferBeginInfoMin zcBegin{};
                            zcBegin.sType = kVkStructureTypeCommandBufferBeginInfo;
                            zcBegin.flags = kVkCommandBufferUsageOneTimeSubmitBit;
                            pfnBeginCmdBuf(cmdBuf, &zcBegin);

                            // Poison fallback res.quarterColor black on zcFrame==10 to prove Stage 1 sampled zcColImg directly
                            if (zcFrame == 10u) {
                                VkClearValueMin blackClear[2]{};
                                blackClear[0].color = { { 0.0f, 0.0f, 0.0f, 1.0f } };
                                blackClear[1].depthStencil = { 0.0f, 0u };
                                VkRenderPassBeginInfoMin fbPass{};
                                fbPass.sType = kVkStructureTypeRenderPassBeginInfo;
                                fbPass.renderPass = renderPass;
                                fbPass.framebuffer = framebuffer;
                                fbPass.renderArea = { 0, 0, kQuarterW, kQuarterH };
                                fbPass.clearValueCount = 2;
                                fbPass.pClearValues = blackClear;
                                pfnCmdBeginRenderPass(cmdBuf, &fbPass, kVkSubpassContentsInline);
                                pfnCmdEndRenderPass(cmdBuf);
                                rtm.SetVulkanImageLayout(res.quarterColor.image, kVkImageLayoutShaderReadOnlyOptimal);
                                rtm.SetVulkanImageLayout(res.quarterDepth.image, kVkImageLayoutShaderReadOnlyOptimal);
                            }

                            VkClearValueMin zcClear[2]{};
                            if (zcFrame == 10u) {
                                zcClear[0].color = { { 0.25f, 0.85f, 0.45f, 1.0f } };
                            } else {
                                zcClear[0].color = { { 0.05f, 0.05f, 0.05f, 1.0f } };
                            }
                            zcClear[1].depthStencil = { 0.40f, 0u };
                            VkRenderPassBeginInfoMin zcBeginRp{};
                            zcBeginRp.sType = kVkStructureTypeRenderPassBeginInfo;
                            zcBeginRp.renderPass = zcRp;
                            zcBeginRp.framebuffer = zcFb;
                            zcBeginRp.renderArea = { 0, 0, kQuarterW, kQuarterH };
                            zcBeginRp.clearValueCount = 2;
                            zcBeginRp.pClearValues = zcClear;
                            pfnCmdBeginRenderPass(cmdBuf, &zcBeginRp, kVkSubpassContentsInline);
                            if (zcFrame == 11u && pfnCmdClearAttachments) {
                                VkClearAttachmentMin edgeCol{};
                                edgeCol.aspectMask = kVkImageAspectColorBit;
                                edgeCol.colorAttachment = 0;
                                edgeCol.clearValue.color = { { 0.12f, 0.90f, 0.12f, 1.0f } };
                                VkClearRectMin edgeRect{};
                                edgeRect.rect = { static_cast<int32_t>(kQuarterW / 2u), 0, kQuarterW / 2u, kQuarterH };
                                edgeRect.layerCount = 1;
                                pfnCmdClearAttachments(cmdBuf, 1, &edgeCol, 1, &edgeRect);
                            }
                            pfnCmdEndRenderPass(cmdBuf);

                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, zcSwpImg, (zcFrame == 10u) ? kVkImageLayoutUndefined : kVkImageLayoutColorAttachmentOptimal,
                                kVkImageLayoutTransferDstOptimal,
                                (zcFrame == 10u) ? kVkPipelineStageTopOfPipeBit : 0x00000400u /* COLOR_ATTACHMENT_OUTPUT */,
                                kVkPipelineStageTransferBit,
                                (zcFrame == 10u) ? 0u : 0x00000180u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                            const VkClearColorValueMin swpClearCol{ { 0.35f, 0.35f, 0.35f, 1.0f } };
                            const VkImageSubresourceRangeMin swpRange{ kVkImageAspectColorBit, 0u, 1u, 0u, 1u };
                            pfnCmdClearColorImage(cmdBuf, zcSwpImg, kVkImageLayoutTransferDstOptimal, &swpClearCol, 1u, &swpRange);
                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, zcSwpImg, kVkImageLayoutTransferDstOptimal, kVkImageLayoutColorAttachmentOptimal,
                                kVkPipelineStageTransferBit, 0x00000400u /* COLOR_ATTACHMENT_OUTPUT */,
                                kVkAccessTransferWriteBit, 0x00000180u /* COLOR_ATTACHMENT_RW */, kVkImageAspectColorBit);

                            const bool zcUseGuide = (zcFrame == 11u);
                            if (!pass.ExecuteNativeQuarter2xCbrComposite(
                                    cmdBuf, zcFrame,
                                    zcColImg, kVkImageAspectColorBit, kVkImageLayoutColorAttachmentOptimal,
                                    zcDepImg, kVkImageAspectDepthBit, kVkImageLayoutDepthStencilAttachmentOptimal,
                                    nullptr, 0u, 0u,
                                    zcSwpImg, kVkImageLayoutColorAttachmentOptimal,
                                    zcUseGuide, false /* linear */,
                                    false /* velResolve */, false /* velBlit */,
                                    kVkImageAspectDepthBit,
                                    kVkFormatR16G16B16A16Sfloat, kVkFormatD32Sfloat,
                                    true /* allowZeroCopy */)) {
                                std::cerr << "[FAIL] ExecuteNativeQuarter2xCbrComposite(zeroCopy=true) returned false on frame " << zcFrame << ".\n";
                                failed = true;
                            }

                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, zcSwpImg, kVkImageLayoutColorAttachmentOptimal, kVkImageLayoutTransferSrcOptimal,
                                0x00000400u, kVkPipelineStageTransferBit,
                                0x00000180u, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                            VkBufferImageCopyMin zcCopy{};
                            zcCopy.imageSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
                            zcCopy.imageExtent = { kTargetW, kTargetH, 1u };
                            pfnCmdCopyImageToBuffer(cmdBuf, zcSwpImg, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1u, &zcCopy);
                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, zcSwpImg, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutColorAttachmentOptimal,
                                kVkPipelineStageTransferBit, 0x00000400u,
                                kVkAccessTransferReadBit, 0x00000180u, kVkImageAspectColorBit);
                            pfnEndCmdBuf(cmdBuf);

                            VkSubmitInfoMin zcSub{};
                            zcSub.sType = kVkStructureTypeSubmitInfo;
                            zcSub.commandBufferCount = 1u;
                            zcSub.pCommandBuffers = &cmdBuf;
                            pfnQueueSubmit(queue, 1u, &zcSub, nullptr);
                            pfnQueueWaitIdle(queue);

                            if (!failed) {
                                void* mZc = nullptr;
                                if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mZc) == 0 && mZc) {
                                    const auto* hZc = static_cast<const uint16_t*>(mZc);
                                    size_t zcValid = 0u;
                                    size_t zcEvenEdgeChroma = 0u;
                                    size_t zcOddEdgeNeutral = 0u;
                                    for (uint32_t y = 0u; y < kTargetH; ++y) {
                                        for (uint32_t x = 0u; x < kTargetW; ++x) {
                                            const size_t pi = static_cast<size_t>(y) * kTargetW + x;
                                            const float r = HalfToFloat(hZc[pi * 4u + 0u]);
                                            const float g = HalfToFloat(hZc[pi * 4u + 1u]);
                                            const float b = HalfToFloat(hZc[pi * 4u + 2u]);
                                            const float a = HalfToFloat(hZc[pi * 4u + 3u]);
                                            if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
                                                std::fabs(a - 1.0f) < 1e-2f &&
                                                (!zcUseGuide ? (g > 0.35f && g > r && g > b) : true)) {
                                                ++zcValid;
                                            }
                                            if (zcUseGuide && x == (kTargetW / 2u) && y >= 2u && y < kTargetH - 2u) {
                                                if ((y & 1u) == 0u && g > r + 0.03f && g > b + 0.03f) {
                                                    ++zcEvenEdgeChroma;
                                                } else if ((y & 1u) == 1u && g < r && g < b && g < 0.30f) {
                                                    ++zcOddEdgeNeutral;
                                                }
                                            }
                                        }
                                    }
                                    pfnUnmapMem(device, stagingMem);
                                    const size_t expectedHalfEdge = (kTargetH - 4u) / 2u;
                                    std::cout << "[INFO] Zero-Copy Frame " << zcFrame << " (hasGuide=" << (zcUseGuide ? 1 : 0)
                                              << ", no TRANSFER_SRC): valid=" << zcValid << "/" << (kTargetW * kTargetH)
                                              << ", evenEdgeChroma=" << zcEvenEdgeChroma << "/" << expectedHalfEdge
                                              << ", oddEdgeNeutral=" << zcOddEdgeNeutral << "/" << expectedHalfEdge << ".\n";
                                    if (zcValid != static_cast<size_t>(kTargetW) * kTargetH ||
                                        (zcUseGuide && (zcEvenEdgeChroma != expectedHalfEdge || zcOddEdgeNeutral != expectedHalfEdge))) {
                                        failed = true;
                                    }
                                } else {
                                    failed = true;
                                }
                            }
                        }
                    }
                } else {
                    failed = true;
                }
                pfnDeviceWaitIdle(device);
                pass.InvalidateCachedVulkanImageViews(zcColImg);
                pass.InvalidateCachedVulkanImageViews(zcDepImg);
                if (zcFb) pfnDestroyFramebuffer(device, zcFb, nullptr);
                if (zcRp) pfnDestroyRenderPass(device, zcRp, nullptr);
                if (zcSwpView) pfnDestroyImageView(device, zcSwpView, nullptr);
                if (zcDepView) pfnDestroyImageView(device, zcDepView, nullptr);
                if (zcColView) pfnDestroyImageView(device, zcColView, nullptr);
                if (zcSwpImg) pfnDestroyImage(device, zcSwpImg, nullptr);
                if (zcDepImg) pfnDestroyImage(device, zcDepImg, nullptr);
                if (zcColImg) pfnDestroyImage(device, zcColImg, nullptr);
                if (zcSwpMem) pfnFreeMem(device, zcSwpMem, nullptr);
                if (zcDepMem) pfnFreeMem(device, zcDepMem, nullptr);
                if (zcColMem) pfnFreeMem(device, zcColMem, nullptr);
            }
        }
    }

    pfnDeviceWaitIdle(device);
    pass.Shutdown();
    rtm.DestroyVulkanResources();

    // 1x Single-Sample APU subtest (cbr_reconstruct_1x.spv, M-03)
    if (!failed && std::filesystem::exists(spvDir / "cbr_reconstruct_1x.spv")) {
        cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
            c.msaaSamples = 1;
        });
        rtm.Initialize(kTargetW, kTargetH);
        rtm.SetPreferredVulkanDepthFormat(126u);
        if (!rtm.CreateVulkanResources(device, physDev) ||
            !pass.InitializeVulkan(device, physDev) ||
            !pass.GetPipeline()) {
            std::cerr << "[FAIL] 1x APU subtest setup failed for cbr_reconstruct_1x.spv.\n";
            failed = true;
        } else {
            const auto& res1x = rtm.GetVulkanResources();
            if (!pass.UpdateVulkanPingPongDescriptors(
                    res1x.quarterColor.view, res1x.quarterDepth.view,
                    res1x.historyColor[0].view, res1x.historyDepth[0].view,
                    res1x.historyColor[1].view, res1x.historyDepth[1].view,
                    res1x.velocity.view, res1x.outputColor.view, res1x.outputDepth.view,
                    res1x.linearSampler, res1x.pointSampler)) {
                std::cerr << "[FAIL] 1x APU descriptor update failed.\n";
                failed = true;
            } else {
                pfnResetCmdBuf(cmdBuf, 0);
                VkCommandBufferBeginInfoMin beginInfo{};
                beginInfo.sType = kVkStructureTypeCommandBufferBeginInfo;
                beginInfo.flags = kVkCommandBufferUsageOneTimeSubmitBit;
                pfnBeginCmdBuf(cmdBuf, &beginInfo);

                // Initialize 1x quarterColor, quarterDepth, and velocity cleanly before 1x dispatch
                const uint32_t qcOld1x = rtm.GetVulkanImageLayout(res1x.quarterColor.image);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.quarterColor.image, qcOld1x, kVkImageLayoutTransferDstOptimal,
                    kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
                    0u, kVkAccessTransferWriteBit, res1x.quarterColor.aspectMask);
                const VkClearColorValueMin color1x{ { 0.40f, 0.60f, 0.80f, 1.0f } };
                const VkImageSubresourceRangeMin colorRange1x{ kVkImageAspectColorBit, 0, 1, 0, 1 };
                pfnCmdClearColorImage(cmdBuf, res1x.quarterColor.image, kVkImageLayoutTransferDstOptimal, &color1x, 1, &colorRange1x);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.quarterColor.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                    kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res1x.quarterColor.aspectMask);

                const uint32_t qdOld1x = rtm.GetVulkanImageLayout(res1x.quarterDepth.image);
                const uint32_t qdAspect1x = (res1x.quarterDepth.barrierAspectMask != 0u) ? res1x.quarterDepth.barrierAspectMask : res1x.quarterDepth.aspectMask;
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.quarterDepth.image, qdOld1x, kVkImageLayoutTransferDstOptimal,
                    kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
                    0u, kVkAccessTransferWriteBit, qdAspect1x);
                if (pfnCmdClearDepthStencilImage) {
                    const VkClearDepthStencilValueMin depth1x{ 0.50f, 0u };
                    const VkImageSubresourceRangeMin depthRange1x{ qdAspect1x, 0, 1, 0, 1 };
                    pfnCmdClearDepthStencilImage(cmdBuf, res1x.quarterDepth.image, kVkImageLayoutTransferDstOptimal, &depth1x, 1, &depthRange1x);
                }
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.quarterDepth.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                    kVkAccessTransferWriteBit, kVkAccessShaderReadBit, qdAspect1x);

                const uint32_t velOld1x = rtm.GetVulkanImageLayout(res1x.velocity.image);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.velocity.image, velOld1x, kVkImageLayoutTransferDstOptimal,
                    kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
                    0u, kVkAccessTransferWriteBit, res1x.velocity.aspectMask);
                const VkClearColorValueMin zeroVel1x{ { 0.0f, 0.0f, 0.0f, 0.0f } };
                pfnCmdClearColorImage(cmdBuf, res1x.velocity.image, kVkImageLayoutTransferDstOptimal, &zeroVel1x, 1, &colorRange1x);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, res1x.velocity.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                    kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res1x.velocity.aspectMask);

                if (!pass.DispatchVulkan(cmdBuf, 0u)) {
                    std::cerr << "[FAIL] 1x APU DispatchVulkan returned false.\n";
                    failed = true;
                }
                const uint32_t writtenIdx1x = rtm.GetPreviousHistoryIndex();
                void* readImg1x = res1x.historyColor[writtenIdx1x].image;
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, readImg1x, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferSrcOptimal,
                    kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                    kVkAccessShaderReadBit, kVkAccessTransferReadBit, kVkImageAspectColorBit);

                VkBufferImageCopyMin copyRegion1x{};
                copyRegion1x.imageSubresource.aspectMask = kVkImageAspectColorBit;
                copyRegion1x.imageSubresource.layerCount = 1;
                copyRegion1x.imageExtent = { kTargetW, kTargetH, 1 };
                pfnCmdCopyImageToBuffer(cmdBuf, readImg1x, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyRegion1x);
                cbr::ReconstructionPass::TransitionImageLayout(
                    cmdBuf, readImg1x, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                    kVkAccessTransferReadBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                pfnEndCmdBuf(cmdBuf);

                VkSubmitInfoMin submitInfo{};
                submitInfo.sType = kVkStructureTypeSubmitInfo;
                submitInfo.commandBufferCount = 1;
                submitInfo.pCommandBuffers = &cmdBuf;
                pfnQueueSubmit(queue, 1, &submitInfo, nullptr);
                pfnQueueWaitIdle(queue);

                void* mapped = nullptr;
                if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mapped) == 0 && mapped) {
                    size_t finiteCount = 0;
                    for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                        float px[4];
                        LoadHistoryPixel(mapped, i, px);
                        const float r = px[0];
                        const float a = px[3];
                        if (std::isfinite(r) && std::isfinite(a)) ++finiteCount;
                    }
                    pfnUnmapMem(device, stagingMem);
                    std::cout << "[INFO] 1x APU subtest (cbr_reconstruct_1x.spv): "
                              << finiteCount << "/" << (kTargetW * kTargetH) << " finite pixels.\n";
                    if (finiteCount != static_cast<size_t>(kTargetW) * kTargetH) {
                        failed = true;
                    }
                } else {
                    failed = true;
                }

                // Stage-2 Guided Present subtest (cbr_guided_present.spv) on 1x single-sample targets
                if (!failed && std::filesystem::exists(spvDir / "cbr_guided_present.spv")) {
                    for (int pass1xS2 = 0; pass1xS2 < 2 && !failed; ++pass1xS2) {
                        const bool useGuide1x = (pass1xS2 == 1);
                        const float sharp1x = useGuide1x ? 0.25f : 0.0f;
                        cbr::ConfigManager::Get().Modify([sharp1x](cbr::CBRConfig& c) {
                            c.sharpeningStrength = sharp1x;
                        });
                        pfnResetCmdBuf(cmdBuf, 0);
                        pfnBeginCmdBuf(cmdBuf, &beginInfo);

                        if (useGuide1x) {
                            const uint32_t gOld1x = rtm.GetVulkanImageLayout(res1x.swapchainGuide.image);
                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, res1x.swapchainGuide.image, gOld1x, kVkImageLayoutTransferDstOptimal,
                                kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                                kVkAccessShaderReadBit, kVkAccessTransferWriteBit, res1x.swapchainGuide.aspectMask);
                            const VkClearColorValueMin guideCol1x{ { 0.40f, 0.60f, 0.80f, 1.0f } };
                            pfnCmdClearColorImage(cmdBuf, res1x.swapchainGuide.image, kVkImageLayoutTransferDstOptimal,
                                                  &guideCol1x, 1, &colorRange1x);
                            cbr::ReconstructionPass::TransitionImageLayout(
                                cmdBuf, res1x.swapchainGuide.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                                kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                                kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res1x.swapchainGuide.aspectMask);
                        }

                        pass.DispatchVulkanTonemapPresent(cmdBuf, static_cast<uint32_t>(pass1xS2), writtenIdx1x, useGuide1x, true /* encodeSrgb */);
                        cbr::ReconstructionPass::TransitionImageLayout(
                            cmdBuf, res1x.presentOut.image, 1 /* GENERAL */, kVkImageLayoutTransferSrcOptimal,
                            kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                            0x40 /* SHADER_WRITE */, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                        pfnCmdCopyImageToBuffer(cmdBuf, res1x.presentOut.image, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1, &copyRegion1x);
                        cbr::ReconstructionPass::TransitionImageLayout(
                            cmdBuf, res1x.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1 /* GENERAL */,
                            kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                            kVkAccessTransferReadBit, 0x40 /* SHADER_WRITE */, kVkImageAspectColorBit);
                        pfnEndCmdBuf(cmdBuf);

                        pfnQueueSubmit(queue, 1, &submitInfo, nullptr);
                        pfnQueueWaitIdle(queue);

                        void* mappedS2 = nullptr;
                        if (pfnMapMem(device, stagingMem, 0, kStagingSize, 0, &mappedS2) == 0 && mappedS2) {
                            size_t finiteS2 = 0;
                            for (uint32_t i = 0; i < kTargetW * kTargetH; ++i) {
                                float px[4];
                                LoadPresentPixel(mappedS2, i, px);
                                const float r = px[0];
                                const float g = px[1];
                                const float b = px[2];
                                const float a = px[3];
                                if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) &&
                                    (r > 0.05f || g > 0.05f || b > 0.05f) && std::fabs(a - 1.0f) < 1e-2f) {
                                    ++finiteS2;
                                }
                            }
                            pfnUnmapMem(device, stagingMem);
                            std::cout << "[INFO] Stage-2 Guided Present subtest (cbr_guided_present.spv, hasGuide="
                                      << (useGuide1x ? 1 : 0) << ", sharp=" << sharp1x << "): "
                                      << finiteS2 << "/" << (kTargetW * kTargetH) << " valid pixels.\n";
                            if (finiteS2 != static_cast<size_t>(kTargetW) * kTargetH) {
                                failed = true;
                            }
                        } else {
                            failed = true;
                        }
                    }
                    cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) { c.sharpeningStrength = 0.0f; });
                }
            }
        }
        pfnDeviceWaitIdle(device);
        pass.Shutdown();
        rtm.DestroyVulkanResources();
    }

    // Variable-ratio 1x Pre-Tonemap FSR 2 Temporal subtest (42x21 -> 64x32, ~1.52x Quality ratio)
    if (!failed && std::filesystem::exists(spvDir / "cbr_temporal_1x.spv")) {
        struct VkImageCreateInfoMin {
            uint32_t        sType;
            const void*     pNext;
            uint32_t        flags;
            uint32_t        imageType;
            uint32_t        format;
            VkExtent3DMin   extent;
            uint32_t        mipLevels;
            uint32_t        arrayLayers;
            uint32_t        samples;
            uint32_t        tiling;
            uint32_t        usage;
            uint32_t        sharingMode;
            uint32_t        queueFamilyIndexCount;
            const uint32_t* pQueueFamilyIndices;
            uint32_t        initialLayout;
        };
        using PFN_vkCreateImage = int (CBR_VK_CALL *)(void*, const VkImageCreateInfoMin*, const void*, void**);
        using PFN_vkDestroyImage = void (CBR_VK_CALL *)(void*, void*, const void*);
        using PFN_vkGetImageMemoryRequirements = void (CBR_VK_CALL *)(void*, void*, VkMemoryRequirementsMin*);
        using PFN_vkBindImageMemory = int (CBR_VK_CALL *)(void*, void*, void*, uint64_t);
        auto pfnCreateImage = reinterpret_cast<PFN_vkCreateImage>(vk.GetSym("vkCreateImage"));
        auto pfnDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(vk.GetSym("vkDestroyImage"));
        auto pfnGetImgMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(vk.GetSym("vkGetImageMemoryRequirements"));
        auto pfnBindImgMem = reinterpret_cast<PFN_vkBindImageMemory>(vk.GetSym("vkBindImageMemory"));

        auto makeTempImg = [&](uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, void*& outImg, void*& outMem) -> bool {
            if (!pfnCreateImage || !pfnDestroyImage || !pfnGetImgMemReqs || !pfnBindImgMem) return false;
            VkImageCreateInfoMin ci{};
            ci.sType = 14u;
            ci.imageType = 1u;
            ci.format = fmt;
            ci.extent = { w, h, 1u };
            ci.mipLevels = 1u;
            ci.arrayLayers = 1u;
            ci.samples = 1u;
            ci.tiling = 0u;
            ci.usage = usage;
            if (pfnCreateImage(device, &ci, nullptr, &outImg) != 0 || !outImg) return false;
            VkMemoryRequirementsMin req{};
            pfnGetImgMemReqs(device, outImg, &req);
            uint32_t mt = UINT32_MAX;
            for (uint32_t m = 0u; m < memProps.memoryTypeCount; ++m) {
                if ((req.memoryTypeBits & (1u << m)) && (memProps.memoryTypes[m].propertyFlags & 1u) != 0u) {
                    mt = m;
                    break;
                }
            }
            if (mt == UINT32_MAX) {
                for (uint32_t m = 0u; m < memProps.memoryTypeCount; ++m) {
                    if (req.memoryTypeBits & (1u << m)) { mt = m; break; }
                }
            }
            if (mt == UINT32_MAX) return false;
            VkMemoryAllocateInfoMin ai{ kVkStructureTypeMemoryAllocateInfo, nullptr, req.size, mt };
            if (pfnAllocMem(device, &ai, nullptr, &outMem) != 0 || !outMem) return false;
            return pfnBindImgMem(device, outImg, outMem, 0u) == 0;
        };

        constexpr uint32_t kFsrRenderW = 42u;
        constexpr uint32_t kFsrRenderH = 21u;
        void* fCol = nullptr; void* fColM = nullptr;
        void* fDep = nullptr; void* fDepM = nullptr;
        void* fVel = nullptr; void* fVelM = nullptr;
        void* fReact = nullptr; void* fReactM = nullptr;
        void* fTrans = nullptr; void* fTransM = nullptr;
        void* fOut = nullptr; void* fOutM = nullptr;

        cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
            c.msaaSamples = 1;
            c.debugView = 0;
            c.historyWeight = 0.85f;
            c.sharpeningStrength = 0.2f;
        });
        rtm.Initialize(kTargetW, kTargetH);
        rtm.SetPreferredVulkanDepthFormat(kVkFormatD32Sfloat);
        pass.SetVulkanFloat16Enabled(false);

        const bool fAllocOk =
            makeTempImg(kFsrRenderW, kFsrRenderH, kVkFormatR16G16B16A16Sfloat, 0x02u | 0x04u, fCol, fColM) &&
            makeTempImg(kFsrRenderW, kFsrRenderH, kVkFormatD32Sfloat,           0x01u | 0x02u | 0x04u, fDep, fDepM) &&
            makeTempImg(kFsrRenderW, kFsrRenderH, 83u /* RG16F */,             0x02u | 0x04u, fVel, fVelM) &&
            makeTempImg(kFsrRenderW, kFsrRenderH, 9u /* R8_UNORM */,           0x02u | 0x04u, fReact, fReactM) &&
            makeTempImg(kFsrRenderW, kFsrRenderH, 9u /* R8_UNORM */,           0x02u | 0x04u, fTrans, fTransM) &&
            makeTempImg(kTargetW,    kTargetH,    kVkFormatR16G16B16A16Sfloat, 0x01u | 0x02u | 0x08u, fOut, fOutM);

        if (fAllocOk && rtm.CreateVulkanResources(device, physDev) && pass.InitializeVulkan(device, physDev)) {
            const auto& rT = rtm.GetVulkanResources();
            if (pass.UpdateVulkanPingPongDescriptors(
                    rT.quarterColor.view, rT.quarterDepth.view,
                    rT.historyColor[0].view, rT.historyDepth[0].view,
                    rT.historyColor[1].view, rT.historyDepth[1].view,
                    rT.velocity.view, rT.outputColor.view, rT.outputDepth.view,
                    rT.linearSampler, rT.pointSampler)) {
                const bool hasNoLds = std::filesystem::exists(spvDir / "cbr_temporal_1x_nolds.spv");
                const bool hasDirect = std::filesystem::exists(spvDir / "cbr_temporal_1x_nolds_direct.spv");
                const uint32_t variants = hasDirect ? 3u : (hasNoLds ? 2u : 1u);
                for (uint32_t v = 0u; v < variants && !failed; ++v) {
                    const bool noLdsMode = (v >= 1u);
                    const uint32_t outUsageArg = (v == 2u) ? (0x01u | 0x02u | 0x08u) : 0u;
                    cbr::ConfigManager::Get().Modify([noLdsMode](cbr::CBRConfig& c) {
                        c.temporal1xNoLds = noLdsMode;
                    });
                    for (uint32_t tf = 0u; tf < 2u && !failed; ++tf) {
                        pfnResetCmdBuf(cmdBuf, 0);
                        VkCommandBufferBeginInfoMin tb{ kVkStructureTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr };
                        pfnBeginCmdBuf(cmdBuf, &tb);
                        const uint32_t colOld = (v == 0u && tf == 0u) ? kVkImageLayoutUndefined : kVkImageLayoutShaderReadOnlyOptimal;
                        const uint32_t outOld = (v == 0u && tf == 0u) ? kVkImageLayoutUndefined : kVkImageLayoutTransferSrcOptimal;
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fCol, colOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fDep, colOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectDepthBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fVel, colOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fReact, colOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fTrans, colOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fOut, outOld, kVkImageLayoutTransferDstOptimal, (v == 0u && tf == 0u) ? kVkPipelineStageTopOfPipeBit : kVkPipelineStageTransferBit, kVkPipelineStageTransferBit, (v == 0u && tf == 0u) ? 0u : kVkAccessTransferReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        const VkImageSubresourceRangeMin cRange{ kVkImageAspectColorBit, 0u, 1u, 0u, 1u };
                        const VkImageSubresourceRangeMin dRange{ kVkImageAspectDepthBit, 0u, 1u, 0u, 1u };
                        const VkClearColorValueMin colVal{ { 0.3f, 0.7f, 0.5f, 1.0f } };
                        const VkClearColorValueMin velVal{ { 0.0f, 0.0f, 0.0f, 0.0f } };
                        const VkClearDepthStencilValueMin depVal{ 0.5f, 0u };
                        pfnCmdClearColorImage(cmdBuf, fCol, kVkImageLayoutTransferDstOptimal, &colVal, 1u, &cRange);
                        pfnCmdClearDepthStencilImage(cmdBuf, fDep, kVkImageLayoutTransferDstOptimal, &depVal, 1u, &dRange);
                        pfnCmdClearColorImage(cmdBuf, fVel, kVkImageLayoutTransferDstOptimal, &velVal, 1u, &cRange);
                        pfnCmdClearColorImage(cmdBuf, fReact, kVkImageLayoutTransferDstOptimal, &velVal, 1u, &cRange);
                        pfnCmdClearColorImage(cmdBuf, fTrans, kVkImageLayoutTransferDstOptimal, &velVal, 1u, &cRange);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fCol, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fDep, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectDepthBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fVel, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fReact, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fTrans, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);

                        // v == 1 tests the 1x1 dummy mask fallback (null masks); v == 0/2 bind real R8_UNORM masks.
                        const bool bindRealMasks = (v != 1u);
                        if (!pass.ExecuteFsr2PreTonemapTemporal(
                                cmdBuf, v * 2u + tf,
                                fCol, kVkFormatR16G16B16A16Sfloat, kVkImageLayoutShaderReadOnlyOptimal, kFsrRenderW, kFsrRenderH,
                                fDep, kVkFormatD32Sfloat, kVkImageLayoutShaderReadOnlyOptimal,
                                fVel, 83u, kVkImageLayoutShaderReadOnlyOptimal,
                                fOut, kVkFormatR16G16B16A16Sfloat, kVkImageLayoutTransferDstOptimal,
                                kTargetW, kTargetH,
                                (tf == 0u) ? 0.25f : -0.25f, (tf == 0u) ? -0.25f : 0.25f,
                                1.0f, 1.0f, 0.1f, 0.0f, (tf == 0u), outUsageArg,
                                bindRealMasks ? fReact : nullptr, 9u, kVkImageLayoutShaderReadOnlyOptimal, 0x06u,
                                bindRealMasks ? fTrans : nullptr, 9u, kVkImageLayoutShaderReadOnlyOptimal, 0x06u)) {
                            std::cerr << "[FAIL] ExecuteFsr2PreTonemapTemporal(42x21->64x32, noLds=" << noLdsMode
                                      << ", direct=" << (v == 2u ? 1 : 0) << ") returned false on frame " << tf << ".\n";
                            failed = true;
                        }
                        // Transition fOut to TRANSFER_SRC and copy back
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fOut, kVkImageLayoutTransferDstOptimal, kVkImageLayoutTransferSrcOptimal, kVkPipelineStageTransferBit, kVkPipelineStageTransferBit, kVkAccessTransferWriteBit, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                        VkBufferImageCopyMin fCopy{};
                        fCopy.imageSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
                        fCopy.imageExtent = { kTargetW, kTargetH, 1u };
                        pfnCmdCopyImageToBuffer(cmdBuf, fOut, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1u, &fCopy);
                        pfnEndCmdBuf(cmdBuf);

                        VkSubmitInfoMin fSub{ kVkStructureTypeSubmitInfo, nullptr, 0u, nullptr, nullptr, 1u, &cmdBuf, 0u, nullptr };
                        pfnQueueSubmit(queue, 1u, &fSub, nullptr);
                        pfnQueueWaitIdle(queue);

                        if (!failed) {
                            void* fm = nullptr;
                            if (pfnMapMem(device, stagingMem, 0u, kStagingSize, 0u, &fm) == 0 && fm) {
                                const auto* h = static_cast<const uint16_t*>(fm);
                                size_t validCount = 0u;
                                for (uint32_t i = 0u; i < kTargetW * kTargetH; ++i) {
                                    const float r = HalfToFloat(h[i * 4u + 0u]);
                                    const float g = HalfToFloat(h[i * 4u + 1u]);
                                    const float b = HalfToFloat(h[i * 4u + 2u]);
                                    if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) && g > 0.4f && r > 0.1f && b > 0.2f) {
                                        ++validCount;
                                    }
                                }
                                pfnUnmapMem(device, stagingMem);
                                std::cout << "[INFO] Variable-ratio FSR2 temporal subtest (42x21->64x32, noLds=" << noLdsMode
                                          << ", direct=" << (v == 2u ? 1 : 0) << ", frame=" << tf << "): "
                                          << validCount << "/" << (kTargetW * kTargetH) << " valid pixels.\n";
                                if (validCount != static_cast<size_t>(kTargetW) * kTargetH) {
                                    failed = true;
                                }
                            } else {
                                failed = true;
                            }
                        }
                    }
                }
                cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) { c.temporal1xNoLds = false; });

                // Reactive mask dampening subtest: seed green history, then swap to red with reactive=1.0;
                // effective history weight must collapse so output snaps sharply toward red.
                if (!failed) {
                    cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
                        c.temporal1xNoLds = false;
                        c.enableColorClamping = false;
                        c.sharpeningStrength = 0.0f;
                    });
                    for (uint32_t rf = 0u; rf < 2u && !failed; ++rf) {
                        pfnResetCmdBuf(cmdBuf, 0);
                        VkCommandBufferBeginInfoMin tb{ kVkStructureTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr };
                        pfnBeginCmdBuf(cmdBuf, &tb);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fCol, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fDep, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectDepthBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fVel, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fReact, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fTrans, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fOut, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutTransferDstOptimal, kVkPipelineStageTransferBit, kVkPipelineStageTransferBit, kVkAccessTransferReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                        const VkImageSubresourceRangeMin cRange{ kVkImageAspectColorBit, 0u, 1u, 0u, 1u };
                        const VkImageSubresourceRangeMin dRange{ kVkImageAspectDepthBit, 0u, 1u, 0u, 1u };
                        const VkClearColorValueMin colVal{ (rf == 0u) ? VkClearColorValueMin{ { 0.1f, 0.9f, 0.1f, 1.0f } } : VkClearColorValueMin{ { 0.9f, 0.1f, 0.1f, 1.0f } } };
                        const VkClearColorValueMin zeroVal{ { 0.0f, 0.0f, 0.0f, 0.0f } };
                        const VkClearColorValueMin reactVal{ { (rf == 0u) ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f } };
                        const VkClearDepthStencilValueMin depVal{ 0.5f, 0u };
                        pfnCmdClearColorImage(cmdBuf, fCol, kVkImageLayoutTransferDstOptimal, &colVal, 1u, &cRange);
                        pfnCmdClearDepthStencilImage(cmdBuf, fDep, kVkImageLayoutTransferDstOptimal, &depVal, 1u, &dRange);
                        pfnCmdClearColorImage(cmdBuf, fVel, kVkImageLayoutTransferDstOptimal, &zeroVal, 1u, &cRange);
                        pfnCmdClearColorImage(cmdBuf, fReact, kVkImageLayoutTransferDstOptimal, &reactVal, 1u, &cRange);
                        pfnCmdClearColorImage(cmdBuf, fTrans, kVkImageLayoutTransferDstOptimal, &zeroVal, 1u, &cRange);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fCol, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fDep, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectDepthBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fVel, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fReact, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fTrans, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
                        if (!pass.ExecuteFsr2PreTonemapTemporal(
                                cmdBuf, 10u + rf,
                                fCol, kVkFormatR16G16B16A16Sfloat, kVkImageLayoutShaderReadOnlyOptimal, kFsrRenderW, kFsrRenderH,
                                fDep, kVkFormatD32Sfloat, kVkImageLayoutShaderReadOnlyOptimal,
                                fVel, 83u, kVkImageLayoutShaderReadOnlyOptimal,
                                fOut, kVkFormatR16G16B16A16Sfloat, kVkImageLayoutTransferDstOptimal,
                                kTargetW, kTargetH, 0.0f, 0.0f, 1.0f, 1.0f, 0.1f, 0.0f, (rf == 0u), 0u,
                                fReact, 9u, kVkImageLayoutShaderReadOnlyOptimal, 0x06u,
                                fTrans, 9u, kVkImageLayoutShaderReadOnlyOptimal, 0x06u)) {
                            std::cerr << "[FAIL] Reactive mask subtest ExecuteFsr2PreTonemapTemporal failed on frame " << rf << ".\n";
                            failed = true;
                        }
                        cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, fOut, kVkImageLayoutTransferDstOptimal, kVkImageLayoutTransferSrcOptimal, kVkPipelineStageTransferBit, kVkPipelineStageTransferBit, kVkAccessTransferWriteBit, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                        VkBufferImageCopyMin fCopy{};
                        fCopy.imageSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
                        fCopy.imageExtent = { kTargetW, kTargetH, 1u };
                        pfnCmdCopyImageToBuffer(cmdBuf, fOut, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1u, &fCopy);
                        pfnEndCmdBuf(cmdBuf);
                        VkSubmitInfoMin fSub{ kVkStructureTypeSubmitInfo, nullptr, 0u, nullptr, nullptr, 1u, &cmdBuf, 0u, nullptr };
                        pfnQueueSubmit(queue, 1u, &fSub, nullptr);
                        pfnQueueWaitIdle(queue);
                        if (rf == 1u && !failed) {
                            void* fm = nullptr;
                            if (pfnMapMem(device, stagingMem, 0u, kStagingSize, 0u, &fm) == 0 && fm) {
                                const auto* h = static_cast<const uint16_t*>(fm);
                                size_t snapped = 0u;
                                for (uint32_t i = 0u; i < kTargetW * kTargetH; ++i) {
                                    const float r = HalfToFloat(h[i * 4u + 0u]);
                                    const float g = HalfToFloat(h[i * 4u + 1u]);
                                    if (std::isfinite(r) && std::isfinite(g) && r > 0.75f && g < 0.25f) {
                                        ++snapped;
                                    }
                                }
                                pfnUnmapMem(device, stagingMem);
                                std::cout << "[INFO] FSR2 reactive mask dampening subtest (react=1.0): "
                                          << snapped << "/" << (kTargetW * kTargetH) << " snapped to current frame.\n";
                                if (snapped != static_cast<size_t>(kTargetW) * kTargetH) {
                                    failed = true;
                                }
                            } else {
                                failed = true;
                            }
                        }
                    }
                    cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
                        c.enableColorClamping = true;
                        c.sharpeningStrength = 0.2f;
                    });
                }
            } else {
                failed = true;
            }
        } else {
            std::cerr << "[FAIL] Variable-ratio FSR2 temporal subtest setup failed.\n";
            failed = true;
        }
        pfnDeviceWaitIdle(device);
        pass.Shutdown();
        rtm.DestroyVulkanResources();
        if (fCol) pfnDestroyImage(device, fCol, nullptr);
        if (fColM) pfnFreeMem(device, fColM, nullptr);
        if (fDep) pfnDestroyImage(device, fDep, nullptr);
        if (fDepM) pfnFreeMem(device, fDepM, nullptr);
        if (fVel) pfnDestroyImage(device, fVel, nullptr);
        if (fVelM) pfnFreeMem(device, fVelM, nullptr);
        if (fReact) pfnDestroyImage(device, fReact, nullptr);
        if (fReactM) pfnFreeMem(device, fReactM, nullptr);
        if (fTrans) pfnDestroyImage(device, fTrans, nullptr);
        if (fTransM) pfnFreeMem(device, fTransM, nullptr);
        if (fOut) pfnDestroyImage(device, fOut, nullptr);
        if (fOutM) pfnFreeMem(device, fOutM, nullptr);
    }

    // Right-side HUD Overlay subtest (cbr_hud_overlay.spv; leaves left half untouched)
    if (!failed && std::filesystem::exists(spvDir / "cbr_hud_overlay.spv")) {
        static bool s_hudTestVisible = true;
        auto hudMock = +[](cbr::ReconstructionPass::HudOverlayPayload& out) -> bool {
            if (!s_hudTestVisible) return false;
            out.visible = true;
            out.lineCount = 3u;
            out.accentRgba = 0xFF70E840u;
            std::snprintf(out.lines[0], sizeof(out.lines[0]), "%s", "CBR HUD [F11/INS]");
            std::snprintf(out.lines[1], sizeof(out.lines[1]), "%s", "MODE: 2X MSAA CBR");
            std::snprintf(out.lines[2], sizeof(out.lines[2]), "%s", "FPS : 60.0 (16.7 MS)");
            return true;
        };

        cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) { c.msaaSamples = 2; });
        rtm.Initialize(kTargetW, kTargetH);
        rtm.SetPreferredVulkanDepthFormat(kVkFormatD32Sfloat);
        pass.SetVulkanFloat16Enabled(false);
        pass.SetHudPayloadProvider(hudMock);

        if (rtm.CreateVulkanResources(device, physDev) && pass.InitializeVulkan(device, physDev)) {
            const auto& rH = rtm.GetVulkanResources();
            if (pass.UpdateVulkanPingPongDescriptors(
                    rH.quarterColor.view, rH.quarterDepth.view,
                    rH.historyColor[0].view, rH.historyDepth[0].view,
                    rH.historyColor[1].view, rH.historyDepth[1].view,
                    rH.velocity.view, rH.outputColor.view, rH.outputDepth.view,
                    rH.linearSampler, rH.pointSampler) && pass.IsHudReady()) {
                pfnResetCmdBuf(cmdBuf, 0);
                VkCommandBufferBeginInfoMin hb{ kVkStructureTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr };
                pfnBeginCmdBuf(cmdBuf, &hb);
                pass.EnsureInitialLayoutsTransitioned(cmdBuf);

                // Clear presentOut to mid-gray (0.5, 0.5, 0.5, 1.0)
                cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, rH.presentOut.image, 1u, kVkImageLayoutTransferDstOptimal,
                    kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0x40u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
                const VkClearColorValueMin grayClear{ { 0.5f, 0.5f, 0.5f, 1.0f } };
                const VkImageSubresourceRangeMin fullRange{ kVkImageAspectColorBit, 0u, 1u, 0u, 1u };
                pfnCmdClearColorImage(cmdBuf, rH.presentOut.image, kVkImageLayoutTransferDstOptimal, &grayClear, 1u, &fullRange);
                cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, rH.presentOut.image, kVkImageLayoutTransferDstOptimal, 1u,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferWriteBit, 0x60u /* RW */, kVkImageAspectColorBit);

                s_hudTestVisible = false;
                if (pass.RecordHudOverlayOnPresentOut(cmdBuf, 0u)) {
                    std::cerr << "[FAIL] HUD overlay dispatched while hidden.\n";
                    failed = true;
                }
                s_hudTestVisible = true;
                if (!pass.RecordHudOverlayOnPresentOut(cmdBuf, 0u)) {
                    std::cerr << "[FAIL] HUD overlay failed to dispatch while visible.\n";
                    failed = true;
                }

                cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, rH.presentOut.image, 1u, kVkImageLayoutTransferSrcOptimal,
                    kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, 0x40u, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                VkBufferImageCopyMin hCopy{};
                hCopy.imageSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
                hCopy.imageExtent = { kTargetW, kTargetH, 1u };
                pfnCmdCopyImageToBuffer(cmdBuf, rH.presentOut.image, kVkImageLayoutTransferSrcOptimal, stagingBuf, 1u, &hCopy);
                cbr::ReconstructionPass::TransitionImageLayout(cmdBuf, rH.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1u,
                    kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, kVkAccessTransferReadBit, 0x40u, kVkImageAspectColorBit);
                pfnEndCmdBuf(cmdBuf);

                VkSubmitInfoMin hSub{ kVkStructureTypeSubmitInfo, nullptr, 0u, nullptr, nullptr, 1u, &cmdBuf, 0u, nullptr };
                pfnQueueSubmit(queue, 1u, &hSub, nullptr);
                pfnQueueWaitIdle(queue);

                uint32_t hx = 0u, hy = 0u, hw = 0u, hh = 0u, hs = 1u;
                cbr::ReconstructionPass::ComputeHudPanelRect(kTargetW, kTargetH, hx, hy, hw, hh, hs);
                void* hm = nullptr;
                if (!failed && pfnMapMem(device, stagingMem, 0u, kStagingSize, 0u, &hm) == 0 && hm) {
                    size_t leftUntouched = 0u, leftTotal = 0u, rightChanged = 0u, rightTotal = 0u;
                    for (uint32_t y = 0u; y < kTargetH; ++y) {
                        for (uint32_t x = 0u; x < kTargetW; ++x) {
                            float px[4];
                            LoadPresentPixel(hm, y * kTargetW + x, px);
                            const bool isGray = (std::fabs(px[0] - 0.5f) < 0.03f &&
                                                 std::fabs(px[1] - 0.5f) < 0.03f &&
                                                 std::fabs(px[2] - 0.5f) < 0.03f);
                            if (x < hx) {
                                ++leftTotal;
                                if (isGray) ++leftUntouched;
                            } else if (x < hx + hw && y >= hy && y < hy + hh) {
                                ++rightTotal;
                                if (!isGray) ++rightChanged;
                            }
                        }
                    }
                    pfnUnmapMem(device, stagingMem);
                    std::cout << "[INFO] Right-side HUD overlay subtest (panelX=" << hx << "): leftUntouched="
                              << leftUntouched << "/" << leftTotal << ", rightChanged=" << rightChanged << "/" << rightTotal << ".\n";
                    if (leftUntouched != leftTotal || rightChanged != rightTotal) {
                        std::cerr << "[FAIL] Right-side HUD overlay geometry/blend check failed.\n";
                        failed = true;
                    }
                } else {
                    failed = true;
                }
            } else {
                failed = true;
            }
        } else {
            std::cerr << "[FAIL] Right-side HUD overlay subtest setup failed.\n";
            failed = true;
        }
        pfnDeviceWaitIdle(device);
        pass.SetHudPayloadProvider(nullptr);
        pass.Shutdown();
        rtm.DestroyVulkanResources();
    }

    // Explicit FP16 SPIR-V live Vulkan validation when physical device exposes shaderFloat16
    if (!failed && std::filesystem::exists(spvDir / "cbr_reconstruct_fp16.spv") &&
        std::filesystem::exists(spvDir / "cbr_guided_present_fp16.spv")) {
        using PFN_vkGetPhysicalDeviceFeatures2 = void (CBR_VK_CALL *)(void*, void*);
        using PFN_vkEnumerateDeviceExtensionProperties = int (CBR_VK_CALL *)(void*, const char*, uint32_t*, VkExtensionPropsMin*);
        auto pfnGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(instSym("vkGetPhysicalDeviceFeatures2"));
        if (!pfnGetFeats2) {
            pfnGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(instSym("vkGetPhysicalDeviceFeatures2KHR"));
        }
        auto pfnEnumDevExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(instSym("vkEnumerateDeviceExtensionProperties"));
        bool physFloat16 = false;
        bool hasKhrF16Ext = false;
        if (pfnEnumDevExts) {
            uint32_t devExtCount = 0u;
            if (pfnEnumDevExts(physDev, nullptr, &devExtCount, nullptr) == 0 && devExtCount > 0u) {
                std::vector<VkExtensionPropsMin> devExts(devExtCount);
                if (pfnEnumDevExts(physDev, nullptr, &devExtCount, devExts.data()) == 0) {
                    for (const auto& ext : devExts) {
                        if (std::strcmp(ext.extensionName, "VK_KHR_shader_float16_int8") == 0) {
                            hasKhrF16Ext = true;
                            break;
                        }
                    }
                }
            }
        }
        if (pfnGetFeats2 && hasKhrF16Ext) {
            struct VkPhysDevF16Query { uint32_t sType; void* pNext; uint32_t shaderFloat16; uint32_t shaderInt8; };
            struct VkPhysDevFeats2Query { uint32_t sType; void* pNext; uint32_t feats[55]; };
            VkPhysDevF16Query qF16{ 1000082000u, nullptr, 0u, 0u };
            VkPhysDevFeats2Query qF2{ 1000059000u, &qF16, {} };
            pfnGetFeats2(physDev, &qF2);
            physFloat16 = (qF16.shaderFloat16 != 0u);
        }
        if (physFloat16 && hasKhrF16Ext) {
            struct VkPhysDevF16Create { uint32_t sType; const void* pNext; uint32_t shaderFloat16; uint32_t shaderInt8; };
            VkPhysDevF16Create enF16{ 1000082000u, nullptr, 1u, 0u };
            const char* f16ExtName = "VK_KHR_shader_float16_int8";
            VkDeviceCreateInfoMin fp16DevInfo = devInfo;
            fp16DevInfo.pNext = &enF16;
            fp16DevInfo.enabledExtensionCount = 1u;
            fp16DevInfo.ppEnabledExtensionNames = &f16ExtName;
            void* fp16Dev = nullptr;
            if (pfnCreateDevice(physDev, &fp16DevInfo, nullptr, &fp16Dev) == 0 && fp16Dev) {
                auto pfnCreateCmdPool16 = reinterpret_cast<PFN_vkCreateCommandPool>(vk.GetSym("vkCreateCommandPool"));
                auto pfnDestroyCmdPool16 = reinterpret_cast<PFN_vkDestroyCommandPool>(vk.GetSym("vkDestroyCommandPool"));
                auto pfnAllocCmd16 = reinterpret_cast<PFN_vkAllocateCommandBuffers>(vk.GetSym("vkAllocateCommandBuffers"));
                void* queueFp16 = nullptr;
                pfnGetDeviceQueue(fp16Dev, chosenQueueFamily, 0, &queueFp16);
                void* pool16 = nullptr; void* cmd16 = nullptr;
                if (pfnCreateCmdPool16 && pfnAllocCmd16 &&
                    pfnCreateCmdPool16(fp16Dev, &poolInfo, nullptr, &pool16) == 0 && pool16) {
                    VkCommandBufferAllocateInfoMin alloc16{ kVkStructureTypeCommandBufferAllocateInfo, nullptr, pool16, kVkCommandBufferLevelPrimary, 1u };
                    pfnAllocCmd16(fp16Dev, &alloc16, &cmd16);
                }

                cbr::ConfigManager::Get().Modify([](cbr::CBRConfig& c) {
                    c.msaaSamples = 2;
                    c.sharpeningStrength = 0.25f;
                });
                rtm.Initialize(kTargetW, kTargetH);
                rtm.SetPreferredVulkanDepthFormat(126u);
                pass.SetVulkanFloat16Enabled(true);
                if (cmd16 && rtm.CreateVulkanResources(fp16Dev, physDev) && pass.InitializeVulkan(fp16Dev, physDev) && pass.GetPipeline()) {
                    const auto& r16 = rtm.GetVulkanResources();
                    if (pass.UpdateVulkanPingPongDescriptors(
                            r16.quarterColor.view, r16.quarterDepth.view,
                            r16.historyColor[0].view, r16.historyDepth[0].view,
                            r16.historyColor[1].view, r16.historyDepth[1].view,
                            r16.velocity.view, r16.outputColor.view, r16.outputDepth.view,
                            r16.linearSampler, r16.pointSampler)) {
                        VkCommandBufferBeginInfoMin b16{ kVkStructureTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr };
                        pfnResetCmdBuf(cmd16, 0);
                        pfnBeginCmdBuf(cmd16, &b16);
                        pass.EnsureInitialLayoutsTransitioned(cmd16);
                        if (!pass.DispatchVulkan(cmd16, 0u)) {
                            failed = true;
                        } else {
                            rtm.SwapHistoryBuffers();
                            const uint32_t w16 = rtm.GetCurrentHistoryIndex() & 1u;
                            pass.DispatchVulkanTonemapPresent(cmd16, 0u, w16, false, true);
                        }
                        void* stg16Buf = nullptr;
                        void* stg16Mem = nullptr;
                        VkBufferCreateInfoMin stg16Info{ kVkStructureTypeBufferCreateInfo, nullptr, 0u, kStagingSize, kVkBufferUsageTransferDstBit, 0u, 0u, nullptr };
                        if (!failed && pfnCreateBuffer(fp16Dev, &stg16Info, nullptr, &stg16Buf) == 0 && stg16Buf) {
                            VkMemoryRequirementsMin req16{};
                            pfnGetBufMemReqs(fp16Dev, stg16Buf, &req16);
                            uint32_t mt16 = UINT32_MAX;
                            for (uint32_t m = 0u; m < memProps.memoryTypeCount; ++m) {
                                if ((req16.memoryTypeBits & (1u << m)) && (memProps.memoryTypes[m].propertyFlags & 0x6u) == 0x6u) {
                                    mt16 = m;
                                    break;
                                }
                            }
                            if (mt16 != UINT32_MAX) {
                                VkMemoryAllocateInfoMin ma16{ kVkStructureTypeMemoryAllocateInfo, nullptr, req16.size, mt16 };
                                if (pfnAllocMem(fp16Dev, &ma16, nullptr, &stg16Mem) == 0 && stg16Mem) {
                                    pfnBindBufMem(fp16Dev, stg16Buf, stg16Mem, 0u);
                                    cbr::ReconstructionPass::TransitionImageLayout(
                                        cmd16, r16.presentOut.image, 1 /* GENERAL */, kVkImageLayoutTransferSrcOptimal,
                                        kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit,
                                        0x40 /* SHADER_WRITE */, kVkAccessTransferReadBit, kVkImageAspectColorBit);
                                    VkBufferImageCopyMin cp16{};
                                    cp16.imageSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
                                    cp16.imageExtent = { kTargetW, kTargetH, 1u };
                                    pfnCmdCopyImageToBuffer(cmd16, r16.presentOut.image, kVkImageLayoutTransferSrcOptimal, stg16Buf, 1u, &cp16);
                                    cbr::ReconstructionPass::TransitionImageLayout(
                                        cmd16, r16.presentOut.image, kVkImageLayoutTransferSrcOptimal, 1 /* GENERAL */,
                                        kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                                        kVkAccessTransferReadBit, 0x40 /* SHADER_WRITE */, kVkImageAspectColorBit);
                                }
                            }
                        }
                        pfnEndCmdBuf(cmd16);
                        VkSubmitInfoMin sub16{ kVkStructureTypeSubmitInfo, nullptr, 0, nullptr, nullptr, 1, &cmd16, 0, nullptr };
                        pfnQueueSubmit(queueFp16, 1, &sub16, nullptr);
                        pfnQueueWaitIdle(queueFp16);
                        if (!failed && stg16Mem) {
                            void* m16 = nullptr;
                            if (pfnMapMem(fp16Dev, stg16Mem, 0, kStagingSize, 0, &m16) == 0 && m16) {
                                size_t valid16 = 0u;
                                for (uint32_t i = 0u; i < kTargetW * kTargetH; ++i) {
                                    float px[4];
                                    LoadPresentPixel(m16, i, px);
                                    if (std::isfinite(px[0]) && std::isfinite(px[1]) && std::isfinite(px[2])) {
                                        ++valid16;
                                    }
                                }
                                pfnUnmapMem(fp16Dev, stg16Mem);
                                if (valid16 != static_cast<size_t>(kTargetW) * kTargetH) {
                                    std::cerr << "[FAIL] FP16 readback had non-finite pixels: " << valid16 << "/" << (kTargetW * kTargetH) << "\n";
                                    failed = true;
                                }
                            }
                        }
                        if (stg16Mem) pfnFreeMem(fp16Dev, stg16Mem, nullptr);
                        if (stg16Buf) pfnDestroyBuffer(fp16Dev, stg16Buf, nullptr);
                        std::cout << "[INFO] Explicit FP16 SPIR-V pipeline & dispatch subtest passed on shaderFloat16 device.\n";
                    } else {
                        failed = true;
                    }
                } else {
                    std::cerr << "[FAIL] Explicit FP16 SPIR-V pipeline initialization failed on shaderFloat16 device.\n";
                    failed = true;
                }
                pfnDeviceWaitIdle(fp16Dev);
                pass.Shutdown();
                pass.SetVulkanFloat16Enabled(false);
                rtm.DestroyVulkanResources();
                if (pool16 && pfnDestroyCmdPool16) pfnDestroyCmdPool16(fp16Dev, pool16, nullptr);
                pfnDestroyDevice(fp16Dev, nullptr);
            }
        } else {
            std::cout << "[INFO] Physical device shaderFloat16/VK_KHR_shader_float16_int8 not exposed; FP16 SPIR-V binary still compiled by glslangValidator.\n";
        }
    }

    pfnFreeMem(device, stagingMem, nullptr);
    pfnDestroyBuffer(device, stagingBuf, nullptr);
    pfnDestroyFramebuffer(device, framebuffer, nullptr);
    pfnDestroyRenderPass(device, renderPass, nullptr);
    pfnDestroyCommandPool(device, cmdPool, nullptr);
    pfnDestroyDevice(device, nullptr);
    if (debugMessenger && pfnDestroyDbgMsg) {
        pfnDestroyDbgMsg(instance, debugMessenger, nullptr);
    }
    if (pfnDestroyInstance) pfnDestroyInstance(instance, nullptr);

    if (validationCounters.errors.load(std::memory_order_relaxed) > 0u) {
        std::cerr << "[FAIL] Headless Vulkan test hit " << validationCounters.errors.load() << " validation error(s).\n";
        return 1;
    }
    // Defect #12: warnings fail only in strict mode (CI); local runs report.
    if (validationCounters.warnings.load(std::memory_order_relaxed) > 0u) {
        if (StrictHeadless()) {
            std::cerr << "[FAIL] Headless Vulkan test hit " << validationCounters.warnings.load() << " validation warning(s) in strict mode.\n";
            return 1;
        }
        std::cerr << "[WARN] Headless Vulkan test hit " << validationCounters.warnings.load() << " validation warning(s) (non-strict: not failing).\n";
    }
    if (failed) return 1;
    std::cout << "Headless Vulkan compute reconstruction test passed (Frames 0, 1, 2, Stage 2, Skybox, NaN/Inf velocity, 1x APU).\n";
    return 0;
}

