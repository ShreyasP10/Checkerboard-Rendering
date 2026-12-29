#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <MinHook.h>
#include "cbr/cbr_engine.h"
#include "cbr/config.h"
#include "cbr/jitter_manager.h"
#include "cbr/logger.h"
#include "cbr/pattern_scanner.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"
#include "cbr/ui_overlay.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace cbr {

namespace {

struct MinimalVkViewport;
struct MinimalVkRect2D;
struct MinimalVkSampleLocationsInfoEXT;
struct MinimalVkSamplerCreateInfo;

struct MinimalVkImageCreateInfo;
struct MinimalVkImageViewCreateInfo;
struct MinimalVkFramebufferCreateInfo;
struct MinimalVkRenderPassCreateInfo;
struct MinimalVkGraphicsPipelineCreateInfo;

// Function pointer typedefs matching Vulkan loader signatures
typedef void  (*PFN_vkGetPhysicalDeviceFeatures)(void* physicalDevice, void* pFeatures);
typedef int   (*PFN_vkCreateGraphicsPipelines)(void* device, void* pipelineCache, uint32_t createInfoCount, const MinimalVkGraphicsPipelineCreateInfo* pCreateInfos, const void* pAllocator, void** pPipelines);
typedef void* (*PFN_vkGetDeviceProcAddr)(void* device, const char* pName);
typedef void* (*PFN_vkGetInstanceProcAddr)(void* instance, const char* pName);
typedef int   (*PFN_vkQueuePresentKHR)(void* queue, const void* pPresentInfo);
typedef int   (*PFN_vkCreateSwapchainKHR)(void* device, const void* pCreateInfo, const void* pAllocator, void* pSwapchain);
typedef void  (*PFN_vkCmdSetViewport)(void* commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const MinimalVkViewport* pViewports);
typedef void  (*PFN_vkCmdSetScissor)(void* commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const MinimalVkRect2D* pScissors);
typedef void  (*PFN_vkCmdBeginRenderPass)(void* commandBuffer, const void* pRenderPassBegin, uint32_t contents);
typedef void  (*PFN_vkCmdEndRenderPass)(void* commandBuffer);
typedef void  (*PFN_vkCmdBeginRenderPass2)(void* commandBuffer, const void* pRenderPassBegin, const void* pSubpassBeginInfo);
typedef void  (*PFN_vkCmdEndRenderPass2)(void* commandBuffer, const void* pSubpassEndInfo);
typedef void  (*PFN_vkCmdSetViewportWithCount)(void* commandBuffer, uint32_t viewportCount, const MinimalVkViewport* pViewports);
typedef void  (*PFN_vkCmdSetScissorWithCount)(void* commandBuffer, uint32_t scissorCount, const MinimalVkRect2D* pScissors);
typedef void  (*PFN_vkCmdSetSampleLocationsEXT)(void* commandBuffer, const MinimalVkSampleLocationsInfoEXT* pSampleLocationsInfo);
typedef int   (*PFN_vkGetSwapchainImagesKHR)(void* device, void* swapchain, uint32_t* pSwapchainImageCount, void** pSwapchainImages);
struct MinimalVkAcquireNextImageInfoKHR {
    uint32_t    sType;      // VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR = 1000060010
    const void* pNext;
    void*       swapchain;
    uint64_t    timeout;
    void*       semaphore;
    void*       fence;
    uint32_t    deviceMask;
};
static_assert(sizeof(MinimalVkAcquireNextImageInfoKHR) == sizeof(void*) * 7,
              "VkAcquireNextImageInfoKHR ABI size mismatch");

typedef int   (*PFN_vkAcquireNextImageKHR)(void* device, void* swapchain, uint64_t timeout, void* semaphore, void* fence, uint32_t* pImageIndex);
typedef int   (*PFN_vkAcquireNextImage2KHR)(void* device, const MinimalVkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex);
typedef void  (*PFN_vkCmdDraw)(void* commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
typedef void  (*PFN_vkCmdDrawIndexed)(void* commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
typedef void  (*PFN_vkCmdDrawIndirect)(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride);
typedef void  (*PFN_vkCmdDrawIndexedIndirect)(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride);
typedef void  (*PFN_vkCmdDrawIndirectCount)(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride);
typedef int   (*PFN_vkCreateDevice)(void* physicalDevice, const void* pCreateInfo, const void* pAllocator, void** pDevice);
typedef void  (*PFN_vkDestroyDevice)(void* device, const void* pAllocator);
typedef void  (*PFN_vkDestroySwapchainKHR)(void* device, void* swapchain, const void* pAllocator);
typedef int   (*PFN_vkCreateSampler)(void* device, const MinimalVkSamplerCreateInfo* pCreateInfo, const void* pAllocator, void* pSampler);
typedef int   (*PFN_vkCreateImage)(void* device, const MinimalVkImageCreateInfo* pCreateInfo, const void* pAllocator, void** pImage);
typedef void  (*PFN_vkDestroyImage)(void* device, void* image, const void* pAllocator);
typedef int   (*PFN_vkCreateImageView)(void* device, const MinimalVkImageViewCreateInfo* pCreateInfo, const void* pAllocator, void** pView);
typedef void  (*PFN_vkDestroyImageView)(void* device, void* imageView, const void* pAllocator);
typedef int   (*PFN_vkCreateFramebuffer)(void* device, const MinimalVkFramebufferCreateInfo* pCreateInfo, const void* pAllocator, void** pFramebuffer);
typedef void  (*PFN_vkDestroyFramebuffer)(void* device, void* framebuffer, const void* pAllocator);
typedef int   (*PFN_vkCreateRenderPass)(void* device, const MinimalVkRenderPassCreateInfo* pCreateInfo, const void* pAllocator, void** pRenderPass);
typedef int   (*PFN_vkCreateRenderPass2)(void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass);
typedef void  (*PFN_vkDestroyRenderPass)(void* device, void* renderPass, const void* pAllocator);
typedef int   (*PFN_vkEnumeratePhysicalDevices)(void* instance, uint32_t* pPhysicalDeviceCount, void** pPhysicalDevices);
typedef void  (*PFN_vkGetPhysicalDeviceProperties)(void* physicalDevice, void* pProperties);
typedef void  (*PFN_vkGetPhysicalDeviceMemoryProperties)(void* physicalDevice, void* pMemoryProperties);
typedef void  (*PFN_vkCmdResolveImage)(void* commandBuffer, void* srcImage, uint32_t srcImageLayout, void* dstImage, uint32_t dstImageLayout, uint32_t regionCount, const void* pRegions);
typedef int   (*PFN_vkBeginCommandBuffer)(void* commandBuffer, const void* pBeginInfo);
typedef int   (*PFN_vkEndCommandBuffer)(void* commandBuffer);
typedef void  (*PFN_vkCmdExecuteCommands)(void* commandBuffer, uint32_t commandBufferCount, void* const* pCommandBuffers);
typedef void  (*PFN_vkCmdBeginRendering)(void* commandBuffer, const void* pRenderingInfo);
typedef void  (*PFN_vkCmdEndRendering)(void* commandBuffer);
typedef void  (*PFN_vkCmdDispatch)(void* commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
typedef void  (*PFN_vkCmdBlitImage)(void* commandBuffer, void* srcImage, uint32_t srcImageLayout, void* dstImage, uint32_t dstImageLayout, uint32_t regionCount, const void* pRegions, uint32_t filter);

PFN_vkGetDeviceProcAddr                     g_Original_vkGetDeviceProcAddr = nullptr;
PFN_vkGetInstanceProcAddr                   g_Original_vkGetInstanceProcAddr = nullptr;
PFN_vkQueuePresentKHR                       g_Original_vkQueuePresentKHR = nullptr;
PFN_vkCreateSwapchainKHR                    g_Original_vkCreateSwapchainKHR = nullptr;
PFN_vkDestroySwapchainKHR                   g_Original_vkDestroySwapchainKHR = nullptr;
PFN_vkCreateDevice                          g_Original_vkCreateDevice = nullptr;
PFN_vkDestroyDevice                         g_Original_vkDestroyDevice = nullptr;
PFN_vkCreateGraphicsPipelines               g_Original_vkCreateGraphicsPipelines = nullptr;
PFN_vkGetSwapchainImagesKHR                 g_Original_vkGetSwapchainImagesKHR = nullptr;
PFN_vkAcquireNextImageKHR                   g_Original_vkAcquireNextImageKHR = nullptr;
PFN_vkAcquireNextImage2KHR                  g_Original_vkAcquireNextImage2KHR = nullptr;
PFN_vkCmdSetViewport                        g_Original_vkCmdSetViewport = nullptr;
PFN_vkCmdSetScissor                         g_Original_vkCmdSetScissor = nullptr;
PFN_vkCmdSetViewportWithCount               g_Original_vkCmdSetViewportWithCount = nullptr;
PFN_vkCmdSetViewportWithCount               g_Original_vkCmdSetViewportWithCountEXT = nullptr;
PFN_vkCmdSetScissorWithCount                g_Original_vkCmdSetScissorWithCount = nullptr;
PFN_vkCmdSetScissorWithCount                g_Original_vkCmdSetScissorWithCountEXT = nullptr;
PFN_vkCmdBeginRenderPass                    g_Original_vkCmdBeginRenderPass = nullptr;
PFN_vkCmdEndRenderPass                      g_Original_vkCmdEndRenderPass = nullptr;
PFN_vkCmdBeginRenderPass2                   g_Original_vkCmdBeginRenderPass2 = nullptr;
PFN_vkCmdEndRenderPass2                     g_Original_vkCmdEndRenderPass2 = nullptr;
PFN_vkCmdBeginRenderPass2                   g_Original_vkCmdBeginRenderPass2KHR = nullptr;
PFN_vkCmdEndRenderPass2                     g_Original_vkCmdEndRenderPass2KHR = nullptr;
PFN_vkCmdBeginRendering                     g_Original_vkCmdBeginRendering = nullptr;
PFN_vkCmdEndRendering                       g_Original_vkCmdEndRendering = nullptr;
PFN_vkCmdBeginRendering                     g_Original_vkCmdBeginRenderingKHR = nullptr;
PFN_vkCmdEndRendering                       g_Original_vkCmdEndRenderingKHR = nullptr;
PFN_vkCmdDraw                               g_Original_vkCmdDraw = nullptr;
PFN_vkCmdDrawIndexed                        g_Original_vkCmdDrawIndexed = nullptr;
PFN_vkCmdDrawIndirect                       g_Original_vkCmdDrawIndirect = nullptr;
PFN_vkCmdDrawIndexedIndirect                g_Original_vkCmdDrawIndexedIndirect = nullptr;
PFN_vkCmdDrawIndirectCount                  g_Original_vkCmdDrawIndirectCount = nullptr;
PFN_vkCmdDrawIndirectCount                  g_Original_vkCmdDrawIndexedIndirectCount = nullptr;
PFN_vkCmdDrawIndirectCount                  g_Original_vkCmdDrawIndirectCountKHR = nullptr;
PFN_vkCmdDrawIndirectCount                  g_Original_vkCmdDrawIndexedIndirectCountKHR = nullptr;
PFN_vkCmdSetSampleLocationsEXT              g_Original_vkCmdSetSampleLocationsEXT = nullptr;
PFN_vkCreateSampler                         g_Original_vkCreateSampler = nullptr;
PFN_vkCreateImage                           g_Original_vkCreateImage = nullptr;
PFN_vkDestroyImage                          g_Original_vkDestroyImage = nullptr;
PFN_vkCreateImageView                       g_Original_vkCreateImageView = nullptr;
PFN_vkDestroyImageView                      g_Original_vkDestroyImageView = nullptr;
PFN_vkCreateFramebuffer                     g_Original_vkCreateFramebuffer = nullptr;
PFN_vkDestroyFramebuffer                    g_Original_vkDestroyFramebuffer = nullptr;
PFN_vkCreateRenderPass                      g_Original_vkCreateRenderPass = nullptr;
PFN_vkCreateRenderPass2                     g_Original_vkCreateRenderPass2 = nullptr;
PFN_vkCreateRenderPass2                     g_Original_vkCreateRenderPass2KHR = nullptr;
PFN_vkDestroyRenderPass                     g_Original_vkDestroyRenderPass = nullptr;
PFN_vkEnumeratePhysicalDevices              g_Original_vkEnumeratePhysicalDevices = nullptr;
PFN_vkGetPhysicalDeviceProperties           g_Original_vkGetPhysicalDeviceProperties = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties     g_Original_vkGetPhysicalDeviceMemoryProperties = nullptr;
PFN_vkCmdResolveImage                       g_Original_vkCmdResolveImage = nullptr;
PFN_vkBeginCommandBuffer                    g_Original_vkBeginCommandBuffer = nullptr;
PFN_vkEndCommandBuffer                      g_Original_vkEndCommandBuffer = nullptr;
PFN_vkCmdExecuteCommands                    g_Original_vkCmdExecuteCommands = nullptr;
PFN_vkCmdDispatch                           g_Original_vkCmdDispatch = nullptr;
PFN_vkCmdBlitImage                          g_Original_vkCmdBlitImage = nullptr;
static std::atomic<void*>                   g_pendingResolveColorImage{ nullptr };
static std::atomic<uint32_t>                g_pendingResolveFrame{ 0u }; // Defect #68: frame the token was armed in
// Defect #66: depth-format recreation is deferred to the next BeginCommandBuffer
// (never mid-recording inside EndRenderPass capture).
static std::atomic<bool>                    g_pendingDepthRecreate{ false };
static std::atomic<uint32_t>                g_pendingDepthFormat{ 0 };
static std::atomic<bool>                    g_sampleRateShadingActive{ false };
static std::atomic<bool>                    g_extSampleLocationsActive{ false };
static std::atomic<uint32_t>                g_samplerTotalCount{ 0 };
static std::atomic<uint32_t>                g_samplerBiasAppliedCount{ 0 };
static std::atomic<uint32_t>                g_pso2xTotalCount{ 0 };
static std::atomic<uint32_t>                g_pso2xShadedCount{ 0 };
static std::atomic<uint32_t>                g_pso2xExcludedCount{ 0 };
static std::atomic<uint32_t>                g_pso2xStaticViewportCount{ 0 };
static std::atomic<uint32_t>                g_secondaryCmdBeginCount{ 0 };
static std::atomic<uint32_t>                g_executeCommandsCount{ 0 };

std::mutex         g_vkHookMutex;
// P0-6: in-flight detour tracking for drain-before-remove teardown.
std::atomic<bool>     g_vulkanShuttingDown{ false };
std::atomic<uint64_t> g_vulkanInFlight{ 0 };
struct ScopedVulkanHookGuard {
    ScopedVulkanHookGuard() { g_vulkanInFlight.fetch_add(1, std::memory_order_acq_rel); }
    ~ScopedVulkanHookGuard() { g_vulkanInFlight.fetch_sub(1, std::memory_order_acq_rel); }
    ScopedVulkanHookGuard(const ScopedVulkanHookGuard&) = delete;
    ScopedVulkanHookGuard& operator=(const ScopedVulkanHookGuard&) = delete;
};
bool DrainVulkanHookInFlight(uint32_t timeoutMs) {
    for (uint32_t spin = 0; spin < timeoutMs; ++spin) {
        if (g_vulkanInFlight.load(std::memory_order_acquire) == 0u) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return g_vulkanInFlight.load(std::memory_order_acquire) == 0u;
}
std::mutex         g_vkProcResolveMutex;
std::vector<void*> g_HookedVulkanTargets;
static std::atomic<void*> g_activeDevice{ nullptr };

void* ResolveRawVkDeviceProc(void* device, const char* pName) {
    if (g_Original_vkGetDeviceProcAddr && device && pName) {
        return g_Original_vkGetDeviceProcAddr(device, pName);
    }
    return nullptr;
}

void* Hooked_vkGetDeviceProcAddr(void* device, const char* pName);
void* Hooked_vkGetInstanceProcAddr(void* instance, const char* pName);
int   Hooked_vkCreateDevice(void* physicalDevice, const void* pCreateInfo, const void* pAllocator, void** pDevice);
void  Hooked_vkDestroyDevice(void* device, const void* pAllocator);
int   Hooked_vkCreateGraphicsPipelines(void* device, void* pipelineCache, uint32_t createInfoCount, const MinimalVkGraphicsPipelineCreateInfo* pCreateInfos, const void* pAllocator, void** pPipelines);
void  Hooked_vkDestroySwapchainKHR(void* device, void* swapchain, const void* pAllocator);
int   Hooked_vkGetSwapchainImagesKHR(void* device, void* swapchain, uint32_t* pSwapchainImageCount, void** pSwapchainImages);
int   Hooked_vkAcquireNextImageKHR(void* device, void* swapchain, uint64_t timeout, void* semaphore, void* fence, uint32_t* pImageIndex);
int   Hooked_vkAcquireNextImage2KHR(void* device, const MinimalVkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex);
void  Hooked_vkCmdSetViewport(void* commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const MinimalVkViewport* pViewports);
void  Hooked_vkCmdSetScissor(void* commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const MinimalVkRect2D* pScissors);
void  Hooked_vkCmdSetViewportWithCount(void* commandBuffer, uint32_t viewportCount, const MinimalVkViewport* pViewports);
void  Hooked_vkCmdSetViewportWithCountEXT(void* commandBuffer, uint32_t viewportCount, const MinimalVkViewport* pViewports);
void  Hooked_vkCmdSetScissorWithCount(void* commandBuffer, uint32_t scissorCount, const MinimalVkRect2D* pScissors);
void  Hooked_vkCmdSetScissorWithCountEXT(void* commandBuffer, uint32_t scissorCount, const MinimalVkRect2D* pScissors);
void  Hooked_vkCmdBeginRenderPass(void* commandBuffer, const void* pRenderPassBegin, uint32_t contents);
void  Hooked_vkCmdEndRenderPass(void* commandBuffer);
void  Hooked_vkCmdBeginRenderPass2(void* commandBuffer, const void* pRenderPassBegin, const void* pSubpassBeginInfo);
void  Hooked_vkCmdEndRenderPass2(void* commandBuffer, const void* pSubpassEndInfo);
void  Hooked_vkCmdBeginRenderPass2KHR(void* commandBuffer, const void* pRenderPassBegin, const void* pSubpassBeginInfo);
void  Hooked_vkCmdEndRenderPass2KHR(void* commandBuffer, const void* pSubpassEndInfo);
void  Hooked_vkCmdBeginRendering(void* commandBuffer, const void* pRenderingInfo);
void  Hooked_vkCmdEndRendering(void* commandBuffer);
void  Hooked_vkCmdBeginRenderingKHR(void* commandBuffer, const void* pRenderingInfo);
void  Hooked_vkCmdEndRenderingKHR(void* commandBuffer);
int   Hooked_vkBeginCommandBuffer(void* commandBuffer, const void* pBeginInfo);
int   Hooked_vkEndCommandBuffer(void* commandBuffer);
void  Hooked_vkCmdExecuteCommands(void* commandBuffer, uint32_t commandBufferCount, void* const* pCommandBuffers);
void  Hooked_vkCmdDraw(void* commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
void  Hooked_vkCmdDrawIndexed(void* commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
void  Hooked_vkCmdDrawIndirect(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride);
void  Hooked_vkCmdDrawIndexedIndirect(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride);
void  Hooked_vkCmdDrawIndirectCount(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride);
void  Hooked_vkCmdDrawIndexedIndirectCount(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride);
void  Hooked_vkCmdDrawIndirectCountKHR(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride);
void  Hooked_vkCmdDrawIndexedIndirectCountKHR(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride);
void  Hooked_vkCmdSetSampleLocationsEXT(void* commandBuffer, const MinimalVkSampleLocationsInfoEXT* pSampleLocationsInfo);
int   Hooked_vkCreateSampler(void* device, const MinimalVkSamplerCreateInfo* pCreateInfo, const void* pAllocator, void* pSampler);
int   Hooked_vkCreateImage(void* device, const MinimalVkImageCreateInfo* pCreateInfo, const void* pAllocator, void** pImage);
void  Hooked_vkDestroyImage(void* device, void* image, const void* pAllocator);
int   Hooked_vkCreateImageView(void* device, const MinimalVkImageViewCreateInfo* pCreateInfo, const void* pAllocator, void** pView);
void  Hooked_vkDestroyImageView(void* device, void* imageView, const void* pAllocator);
int   Hooked_vkCreateFramebuffer(void* device, const MinimalVkFramebufferCreateInfo* pCreateInfo, const void* pAllocator, void** pFramebuffer);
void  Hooked_vkDestroyFramebuffer(void* device, void* framebuffer, const void* pAllocator);
int   Hooked_vkCreateRenderPass(void* device, const MinimalVkRenderPassCreateInfo* pCreateInfo, const void* pAllocator, void** pRenderPass);
int   Hooked_vkCreateRenderPass2(void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass);
int   Hooked_vkCreateRenderPass2KHR(void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass);
void  Hooked_vkDestroyRenderPass(void* device, void* renderPass, const void* pAllocator);
int   Hooked_vkEnumeratePhysicalDevices(void* instance, uint32_t* pPhysicalDeviceCount, void** pPhysicalDevices);
void  Hooked_vkGetPhysicalDeviceProperties(void* physicalDevice, void* pProperties);
void  Hooked_vkGetPhysicalDeviceMemoryProperties(void* physicalDevice, void* pMemoryProperties);
void  Hooked_vkCmdResolveImage(void* commandBuffer, void* srcImage, uint32_t srcImageLayout, void* dstImage, uint32_t dstImageLayout, uint32_t regionCount, const void* pRegions);
void  Hooked_vkCmdDispatch(void* commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
void  Hooked_vkCmdBlitImage(void* commandBuffer, void* srcImage, uint32_t srcImageLayout, void* dstImage, uint32_t dstImageLayout, uint32_t regionCount, const void* pRegions, uint32_t filter);

// VK_ERROR_INITIALIZATION_FAILED: returned if a hook is ever invoked without a valid trampoline,
// so the failure is visible to the caller instead of silently dropping frames / swapchains.
constexpr int kVkErrorInitializationFailed = -3;

// Minimal Vulkan struct layouts for headerless extraction of swapchain and extent.
// WARNING: headerless ABI hack. Offsets must match VkSwapchainCreateInfoKHR /
// VkPresentInfoKHR from the Vulkan headers. Prefer including <vulkan/vulkan.h>
// when the SDK is available. Static asserts below pin the assumed layout.
struct MinimalVkExtent2D {
    uint32_t width;
    uint32_t height;
};

struct MinimalVkSwapchainCreateInfoKHR {
    uint32_t          sType;
    const void*       pNext;
    uint32_t          flags;
    uint64_t          surface;
    uint32_t          minImageCount;
    int32_t           imageFormat;
    int32_t           imageColorSpace;
    MinimalVkExtent2D imageExtent;
    uint32_t          imageArrayLayers;
    uint32_t          imageUsage;
    uint32_t          imageSharingMode;
    uint32_t          queueFamilyIndexCount;
    const uint32_t*   pQueueFamilyIndices;
    uint32_t          preTransform;
    uint32_t          compositeAlpha;
    uint32_t          presentMode;
    uint32_t          clipped;
    uint64_t          oldSwapchain;
};
static_assert(offsetof(MinimalVkSwapchainCreateInfoKHR, sType) == 0, "ABI drift");
static_assert(offsetof(MinimalVkSwapchainCreateInfoKHR, imageExtent) == (sizeof(void*) == 8 ? 44 : 28), "ABI drift: imageExtent offset");
static_assert(offsetof(MinimalVkSwapchainCreateInfoKHR, imageUsage) == (sizeof(void*) == 8 ? 56 : 40), "ABI drift: imageUsage offset");
#if defined(_WIN64) || defined(__x86_64__) || defined(__LP64__)
static_assert(sizeof(MinimalVkSwapchainCreateInfoKHR) == 104, "VkSwapchainCreateInfoKHR ABI size drift");
#endif

struct MinimalVkSurfaceCapabilitiesKHR {
    uint32_t          minImageCount;
    uint32_t          maxImageCount;
    MinimalVkExtent2D currentExtent;
    MinimalVkExtent2D minImageExtent;
    MinimalVkExtent2D maxImageExtent;
    uint32_t          maxImageArrayLayers;
    uint32_t          supportedTransforms;
    uint32_t          currentTransform;
    uint32_t          supportedCompositeAlpha;
    uint32_t          supportedUsageFlags;
};
static_assert(sizeof(MinimalVkSurfaceCapabilitiesKHR) == 52, "VkSurfaceCapabilitiesKHR ABI size drift");
typedef int (*PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(void* physicalDevice, uint64_t surface, MinimalVkSurfaceCapabilitiesKHR* pSurfaceCapabilities);

struct MinimalVkPresentInfoKHR {
    uint32_t     sType;
    const void*  pNext;
    uint32_t     waitSemaphoreCount;
    const void*  pWaitSemaphores;
    uint32_t     swapchainCount;
    const void** pSwapchains;
    const uint32_t* pImageIndices;
    int*         pResults;
};
static_assert(sizeof(MinimalVkPresentInfoKHR) == (sizeof(void*) == 8 ? 64 : 32), "VkPresentInfoKHR ABI size drift");
static_assert(offsetof(MinimalVkPresentInfoKHR, pSwapchains) == (sizeof(void*) == 8 ? 40 : 20), "ABI drift: pSwapchains offset");
#if defined(_WIN64) || defined(__x86_64__) || defined(__LP64__)
static_assert(offsetof(MinimalVkPresentInfoKHR, pSwapchains) == 40, "pSwapchains offset must equal 40 on 64-bit targets");
#endif

// =============================================================================
// Vulkan Checkerboard Structures & Enums (CHECKERBOARD.md: Vulkan Setup)
// =============================================================================
constexpr uint32_t kVkSampleCount2Bit = 0x00000002;
constexpr uint32_t kVkStructureTypeSampleLocationsInfoEXT = 1000143000;
constexpr uint32_t kVkStructureTypePipelineSampleLocationsStateCreateInfoEXT = 1000143002;
constexpr uint32_t kVkStructureTypeRenderPassSampleLocationsBeginInfoEXT = 1000143003;
constexpr uint32_t kVkDynamicStateViewport = 0;
constexpr uint32_t kVkDynamicStateSampleLocationsEXT = 1000143000;
constexpr uint32_t kVkImageCreateSampleLocationsCompatibleDepthBitEXT = 0x00001000;

struct MinimalVkSampleLocationEXT {
    float x;
    float y;
};

struct MinimalVkSampleLocationsInfoEXT {
    uint32_t                          sType;
    const void*                       pNext;
    uint32_t                          sampleLocationsPerPixel; // kVkSampleCount2Bit
    MinimalVkExtent2D                 sampleLocationGridSize;  // {1, 1}
    uint32_t                          sampleLocationsCount;    // 2
    const MinimalVkSampleLocationEXT* pSampleLocations;
};

struct MinimalVkPipelineSampleLocationsStateCreateInfoEXT {
    uint32_t                        sType;
    const void*                     pNext;
    uint32_t                        sampleLocationsEnable;
    MinimalVkSampleLocationsInfoEXT sampleLocationsInfo;
};
static_assert(sizeof(MinimalVkPipelineSampleLocationsStateCreateInfoEXT) == (sizeof(void*) == 8 ? 64 : 40),
              "VkPipelineSampleLocationsStateCreateInfoEXT ABI size mismatch");
static_assert(offsetof(MinimalVkPipelineSampleLocationsStateCreateInfoEXT, sampleLocationsInfo) == (sizeof(void*) == 8 ? 24 : 12),
              "VkPipelineSampleLocationsStateCreateInfoEXT::sampleLocationsInfo ABI offset mismatch");

struct MinimalVkPipelineMultisampleStateCreateInfo {
    uint32_t     sType;
    const void*  pNext;
    uint32_t     flags;
    uint32_t     rasterizationSamples; // VK_SAMPLE_COUNT_2_BIT
    uint32_t     sampleShadingEnable;  // VK_TRUE
    float        minSampleShading;     // 1.0f (CHECKERBOARD.md line 199)
    const uint32_t* pSampleMask;
    uint32_t     alphaToCoverageEnable;
    uint32_t     alphaToOneEnable;
};

struct MinimalVkPhysicalDeviceFeatures {
    uint32_t features[55]; // index 6 = sampleRateShading
};
static_assert(sizeof(MinimalVkPhysicalDeviceFeatures) == 220, "VkPhysicalDeviceFeatures ABI size mismatch");
constexpr size_t kVkFeatureSampleRateShadingIndex = 6u;
// index 29 = shaderStorageImageExtendedFormats (gates B10G11R11 storage images)
constexpr size_t kVkFeatureShaderStorageImageExtendedFormatsIndex = 29u;

struct MinimalVkPhysicalDeviceFeatures2 {
    uint32_t                      sType; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 = 1000059000
    const void*                   pNext;
    MinimalVkPhysicalDeviceFeatures features;
};

struct MinimalVkDeviceCreateInfo {
    uint32_t                               sType;
    const void*                            pNext;
    uint32_t                               flags;
    uint32_t                               queueCreateInfoCount;
    const void*                            pQueueCreateInfos;
    uint32_t                               enabledLayerCount;
    const char* const*                     ppEnabledLayerNames;
    uint32_t                               enabledExtensionCount;
    const char* const*                     ppEnabledExtensionNames;
    const MinimalVkPhysicalDeviceFeatures* pEnabledFeatures;
};

struct MinimalVkGraphicsPipelineCreateInfo {
    uint32_t                                         sType; // 28
    const void*                                      pNext;
    uint32_t                                         flags;
    uint32_t                                         stageCount;
    const void*                                      pStages;
    const void*                                      pVertexInputState;
    const void*                                      pInputAssemblyState;
    const void*                                      pTessellationState;
    const void*                                      pViewportState;
    const void*                                      pRasterizationState;
    const MinimalVkPipelineMultisampleStateCreateInfo* pMultisampleState;
    const void*                                      pDepthStencilState;
    const void*                                      pColorBlendState;
    const void*                                      pDynamicState;
    void*                                            layout;
    void*                                            renderPass;
    uint32_t                                         subpass;
    void*                                            basePipelineHandle;
    int32_t                                          basePipelineIndex;
};

struct MinimalVkStencilOpState {
    int32_t  failOp;
    int32_t  passOp;
    int32_t  depthFailOp;
    int32_t  compareOp;
    uint32_t compareMask;
    uint32_t writeMask;
    uint32_t reference;
};

struct MinimalVkPipelineDepthStencilStateCreateInfo {
    uint32_t                sType; // 25
    const void*             pNext;
    uint32_t                flags;
    uint32_t                depthTestEnable;
    uint32_t                depthWriteEnable;
    int32_t                 depthCompareOp;
    uint32_t                depthBoundsTestEnable;
    uint32_t                stencilTestEnable;
    MinimalVkStencilOpState front;
    MinimalVkStencilOpState back;
    float                   minDepthBounds;
    float                   maxDepthBounds;
};

struct MinimalVkPipelineColorBlendStateCreateInfo {
    uint32_t    sType; // 26
    const void* pNext;
    uint32_t    flags;
    uint32_t    logicOpEnable;
    int32_t     logicOp;
    uint32_t    attachmentCount;
    const void* pAttachments;
    float       blendConstants[4];
};

struct MinimalVkPipelineDynamicStateCreateInfo {
    uint32_t        sType; // 27
    const void*     pNext;
    uint32_t        flags;
    uint32_t        dynamicStateCount;
    const uint32_t* pDynamicStates;
};

struct MinimalVkCommandBufferInheritanceInfo {
    uint32_t    sType; // 41
    const void* pNext;
    void*       renderPass;
    uint32_t    subpass;
    void*       framebuffer;
    uint32_t    occlusionQueryEnable;
    uint32_t    queryFlags;
    uint32_t    pipelineStatistics;
};

struct MinimalVkCommandBufferBeginInfo {
    uint32_t                                     sType; // 42
    const void*                                  pNext;
    uint32_t                                     flags;
    const MinimalVkCommandBufferInheritanceInfo* pInheritanceInfo;
};

#if defined(_WIN64) || defined(__x86_64__) || defined(_M_X64)
static_assert(sizeof(MinimalVkPipelineMultisampleStateCreateInfo) == 48, "VkPipelineMultisampleStateCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkPhysicalDeviceFeatures2) == 240, "VkPhysicalDeviceFeatures2 ABI size mismatch");
static_assert(sizeof(MinimalVkDeviceCreateInfo) == 72, "VkDeviceCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkGraphicsPipelineCreateInfo) == 144, "VkGraphicsPipelineCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkStencilOpState) == 28, "VkStencilOpState ABI size mismatch");
static_assert(sizeof(MinimalVkPipelineDepthStencilStateCreateInfo) == 104, "VkPipelineDepthStencilStateCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkPipelineColorBlendStateCreateInfo) == 56, "VkPipelineColorBlendStateCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkPipelineDynamicStateCreateInfo) == 32, "VkPipelineDynamicStateCreateInfo ABI size mismatch");
static_assert(sizeof(MinimalVkCommandBufferInheritanceInfo) == 56, "VkCommandBufferInheritanceInfo ABI size mismatch");
static_assert(sizeof(MinimalVkCommandBufferBeginInfo) == 32, "VkCommandBufferBeginInfo ABI size mismatch");
static_assert(offsetof(MinimalVkGraphicsPipelineCreateInfo, pMultisampleState) == 72, "ABI drift: pMultisampleState");
static_assert(offsetof(MinimalVkGraphicsPipelineCreateInfo, pDepthStencilState) == 80, "ABI drift: pDepthStencilState");
static_assert(offsetof(MinimalVkGraphicsPipelineCreateInfo, pColorBlendState) == 88, "ABI drift: pColorBlendState");
static_assert(offsetof(MinimalVkGraphicsPipelineCreateInfo, pDynamicState) == 96, "ABI drift: pDynamicState");
static_assert(offsetof(MinimalVkPipelineDepthStencilStateCreateInfo, depthWriteEnable) == 24, "ABI drift: depthWriteEnable");
static_assert(offsetof(MinimalVkPipelineColorBlendStateCreateInfo, attachmentCount) == 28, "ABI drift: attachmentCount");
static_assert(offsetof(MinimalVkPipelineDynamicStateCreateInfo, pDynamicStates) == 24, "ABI drift: pDynamicStates");
static_assert(offsetof(MinimalVkCommandBufferBeginInfo, pInheritanceInfo) == 24, "ABI drift: pInheritanceInfo");
#endif

struct MinimalVkSamplerCreateInfo {
    uint32_t     sType;
    const void*  pNext;
    uint32_t     flags;
    int32_t      magFilter;
    int32_t      minFilter;
    int32_t      mipmapMode;
    int32_t      addressModeU;
    int32_t      addressModeV;
    int32_t      addressModeW;
    float        mipLodBias;
    uint32_t     anisotropyEnable;
    float        maxAnisotropy;
    uint32_t     compareEnable;
    int32_t      compareOp;
    float        minLod;
    float        maxLod;
    int32_t      borderColor;
    uint32_t     unnormalizedCoordinates;
};
static_assert(offsetof(MinimalVkSamplerCreateInfo, mipLodBias) == 44, "MinimalVkSamplerCreateInfo mipLodBias offset mismatch");

struct MinimalVkViewport {
    float x;
    float y;
    float width;
    float height;
    float minDepth;
    float maxDepth;
};

struct MinimalVkOffset2D {
    int32_t x;
    int32_t y;
};

struct MinimalVkRect2D {
    MinimalVkOffset2D offset;
    MinimalVkExtent2D extent;
};

struct MinimalVkExtent3D {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct MinimalVkImageCreateInfo {
    uint32_t          sType;
    const void*       pNext;
    uint32_t          flags;
    uint32_t          imageType;
    uint32_t          format;
    MinimalVkExtent3D extent;
    uint32_t          mipLevels;
    uint32_t          arrayLayers;
    uint32_t          samples;
    uint32_t          tiling;
    uint32_t          usage;
};
static_assert(offsetof(MinimalVkImageCreateInfo, sType) == 0, "ABI drift");
static_assert(offsetof(MinimalVkImageCreateInfo, format) == (sizeof(void*) == 8 ? 24 : 16), "ABI drift: format offset");
static_assert(offsetof(MinimalVkImageCreateInfo, extent) == (sizeof(void*) == 8 ? 28 : 20), "ABI drift: extent offset");
static_assert(offsetof(MinimalVkImageCreateInfo, samples) == (sizeof(void*) == 8 ? 48 : 40), "ABI drift: samples offset");
static_assert(offsetof(MinimalVkImageCreateInfo, usage) == (sizeof(void*) == 8 ? 56 : 48), "ABI drift: usage offset");

struct MinimalVkFullImageCreateInfo {
    uint32_t          sType;
    const void*       pNext;
    uint32_t          flags;
    uint32_t          imageType;
    uint32_t          format;
    MinimalVkExtent3D extent;
    uint32_t          mipLevels;
    uint32_t          arrayLayers;
    uint32_t          samples;
    uint32_t          tiling;
    uint32_t          usage;
    uint32_t          sharingMode;
    uint32_t          queueFamilyIndexCount;
    const uint32_t*   pQueueFamilyIndices;
    uint32_t          initialLayout;
};
#if defined(_WIN64) || defined(__x86_64__) || defined(_M_X64)
static_assert(offsetof(MinimalVkFullImageCreateInfo, initialLayout) == 80, "ABI drift: initialLayout offset");
static_assert(sizeof(MinimalVkFullImageCreateInfo) == 88, "VkImageCreateInfo size mismatch");
#endif

struct MinimalVkSubresourceRange {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct MinimalVkImageViewCreateInfo {
    uint32_t                  sType;
    const void*               pNext;
    uint32_t                  flags;
    void*                     image;
    int32_t                   viewType;
    int32_t                   format;
    int32_t                   components[4];
    MinimalVkSubresourceRange subresourceRange;
};

struct MinimalVkFramebufferCreateInfo {
    uint32_t            sType;
    const void*         pNext;
    uint32_t            flags;
    void*               renderPass;
    uint32_t            attachmentCount;
    const void* const*  pAttachments;
    uint32_t            width;
    uint32_t            height;
    uint32_t            layers;
};

struct MinimalVkAttachmentDescription {
    uint32_t flags;
    int32_t  format;
    uint32_t samples;
    uint32_t loadOp;
    uint32_t storeOp;
    uint32_t stencilLoadOp;
    uint32_t stencilStoreOp;
    uint32_t initialLayout;
    uint32_t finalLayout;
};
static_assert(sizeof(MinimalVkAttachmentDescription) == 36, "VkAttachmentDescription size mismatch");

struct MinimalVkRenderPassCreateInfo {
    uint32_t                             sType;
    const void*                          pNext;
    uint32_t                             flags;
    uint32_t                             attachmentCount;
    const MinimalVkAttachmentDescription* pAttachments;
    uint32_t                             subpassCount;
    const void*                          pSubpasses;
    uint32_t                             dependencyCount;
    const void*                          pDependencies;
};

struct MinimalVkAttachmentDescription2 {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    int32_t     format;
    uint32_t    samples;
    uint32_t    loadOp;
    uint32_t    storeOp;
    uint32_t    stencilLoadOp;
    uint32_t    stencilStoreOp;
    uint32_t    initialLayout;
    uint32_t    finalLayout;
};

struct MinimalVkRenderPassCreateInfo2 {
    uint32_t                              sType;
    const void*                           pNext;
    uint32_t                              flags;
    uint32_t                              attachmentCount;
    const MinimalVkAttachmentDescription2* pAttachments;
};

struct MinimalVkRenderPassAttachmentBeginInfo {
    uint32_t           sType;
    const void*        pNext;
    uint32_t           attachmentCount;
    const void* const* pAttachments;
};

union MinimalVkClearValue {
    float    float32[4];
    int32_t  int32[4];
    uint32_t uint32[4];
};

struct MinimalVkRenderingAttachmentInfo {
    uint32_t            sType;
    const void*         pNext;
    void*               imageView;
    uint32_t            imageLayout;
    uint32_t            resolveMode;
    void*               resolveImageView;
    uint32_t            resolveImageLayout;
    uint32_t            loadOp;
    uint32_t            storeOp;
    MinimalVkClearValue clearValue;
};

struct MinimalVkRenderingInfo {
    uint32_t                              sType;
    const void*                           pNext;
    uint32_t                              flags;
    MinimalVkRect2D                       renderArea;
    uint32_t                              layerCount;
    uint32_t                              viewMask;
    uint32_t                              colorAttachmentCount;
    const MinimalVkRenderingAttachmentInfo* pColorAttachments;
    const MinimalVkRenderingAttachmentInfo* pDepthAttachment;
    const MinimalVkRenderingAttachmentInfo* pStencilAttachment;
};

#if defined(_WIN64) || defined(__x86_64__) || defined(_M_X64)
static_assert(sizeof(MinimalVkAttachmentDescription2) == 56, "VkAttachmentDescription2 size mismatch");
static_assert(sizeof(MinimalVkRenderingAttachmentInfo) == 72, "VkRenderingAttachmentInfo size mismatch");
static_assert(sizeof(MinimalVkRenderingInfo) == 72, "VkRenderingInfo size mismatch");
static_assert(offsetof(MinimalVkRenderingInfo, renderArea) == 20, "ABI drift: VkRenderingInfo::renderArea");
static_assert(offsetof(MinimalVkRenderingInfo, pColorAttachments) == 48, "ABI drift: VkRenderingInfo::pColorAttachments");
static_assert(offsetof(MinimalVkRenderingInfo, pDepthAttachment) == 56, "ABI drift: VkRenderingInfo::pDepthAttachment");
static_assert(offsetof(MinimalVkFramebufferCreateInfo, sType) == 0, "ABI drift");
static_assert(offsetof(MinimalVkFramebufferCreateInfo, attachmentCount) == 32, "ABI drift: attachmentCount offset");
static_assert(offsetof(MinimalVkFramebufferCreateInfo, pAttachments) == 40, "ABI drift: pAttachments offset");
static_assert(offsetof(MinimalVkFramebufferCreateInfo, width) == 48, "ABI drift: width offset");
static_assert(offsetof(MinimalVkFramebufferCreateInfo, height) == 52, "ABI drift: height offset");
static_assert(offsetof(MinimalVkImageViewCreateInfo, sType) == 0, "ABI drift");
static_assert(offsetof(MinimalVkImageViewCreateInfo, image) == 24, "ABI drift: image offset");
static_assert(offsetof(MinimalVkImageViewCreateInfo, format) == 36, "ABI drift: format offset");
static_assert(offsetof(MinimalVkRenderPassCreateInfo, attachmentCount) == 20, "ABI drift: rp attachmentCount");
static_assert(offsetof(MinimalVkRenderPassCreateInfo, pAttachments) == 24, "ABI drift: rp pAttachments");
static_assert(offsetof(MinimalVkRenderPassCreateInfo2, attachmentCount) == 20, "ABI drift: rp2 attachmentCount");
static_assert(offsetof(MinimalVkRenderPassCreateInfo2, pAttachments) == 24, "ABI drift: rp2 pAttachments");
static_assert(offsetof(MinimalVkRenderPassAttachmentBeginInfo, attachmentCount) == 16, "ABI drift: rpAttBegin count");
static_assert(offsetof(MinimalVkRenderPassAttachmentBeginInfo, pAttachments) == 24, "ABI drift: rpAttBegin pAttachments");
#endif

// Configures alternating 2x MSAA sample locations per frame according to CHECKERBOARD.md (Strategy B).
// NOTE (MUTUAL EXCLUSIVITY): When using programmable sample locations (Strategy B),
// viewport horizontal jittering (Strategy A via GetQuarterViewportShiftX) MUST be disabled (set to 0).
// Combining sample location alternation with viewport shifting cancels out checkerboard coverage.
inline void ConfigureCheckerboardSampleLocations(uint32_t frameIndex,
                                                MinimalVkSampleLocationsInfoEXT& outInfo,
                                                MinimalVkSampleLocationEXT outLocations[2]) {
    outInfo.sType = kVkStructureTypeSampleLocationsInfoEXT;
    outInfo.pNext = nullptr;
    outInfo.sampleLocationsPerPixel = kVkSampleCount2Bit;
    outInfo.sampleLocationGridSize = { 1, 1 };
    outInfo.sampleLocationsCount = 2;

    if ((frameIndex & 1u) == 0u) {
        // Frame 0: Standard 2x MSAA (0.75, 0.75) and (0.25, 0.25)
        outLocations[0] = { 0.75f, 0.75f };
        outLocations[1] = { 0.25f, 0.25f };
    } else {
        // Frame 1: Alternating positions (0.25, 0.75) and (0.75, 0.25)
        outLocations[0] = { 0.25f, 0.75f };
        outLocations[1] = { 0.75f, 0.25f };
    }
    outInfo.pSampleLocations = outLocations;
}

struct MinimalVkRenderPassBeginInfo {
    uint32_t        sType;
    const void*     pNext;
    void*           renderPass;
    void*           framebuffer;
    MinimalVkRect2D renderArea;
    uint32_t        clearValueCount;
    const void*     pClearValues;
};

struct MinimalVkBlitSubresourceLayers {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct MinimalVkBlitOffset3D {
    int32_t x;
    int32_t y;
    int32_t z;
};

struct MinimalVkImageBlit {
    MinimalVkBlitSubresourceLayers srcSubresource;
    MinimalVkBlitOffset3D          srcOffsets[2];
    MinimalVkBlitSubresourceLayers dstSubresource;
    MinimalVkBlitOffset3D          dstOffsets[2];
};
static_assert(sizeof(MinimalVkImageBlit) == 80, "VkImageBlit ABI size mismatch");

// Swapchain backbuffer tracking
std::mutex g_swapchainMutex;
std::unordered_map<void*, std::vector<void*>> g_swapchainImages;
// P1-06: per-swapchain metadata (the global atomics below are only the
// fallback for swapchains created before the hook existed).
std::unordered_map<void*, VulkanImageMetadata> g_swapchainMeta;
std::atomic<void*> g_activeSwapchain{ nullptr };
std::atomic<uint32_t> g_activeImageIndex{ 0 };
std::atomic<void*> g_activePhysicalDevice{ nullptr };
std::atomic<uint32_t> g_swapchainFormat{ 0 };
std::atomic<uint32_t> g_swapchainColorSpace{ 0 };
std::atomic<uint32_t> g_swapchainUsage{ 0 };
std::atomic<uint32_t> g_swapchainWidth{ 0 };
std::atomic<uint32_t> g_swapchainHeight{ 0 };

inline bool IsSrgbSwapchainFormat(uint32_t fmt) {
    return fmt == 43u /* R8G8B8A8_SRGB */ ||
           fmt == 50u /* B8G8R8A8_SRGB */ ||
           fmt == 57u /* A8B8G8R8_SRGB_PACK32 */;
}

inline void* GetActiveSwapchainImage() {
    std::lock_guard<std::mutex> lock(g_swapchainMutex);
    void* swp = g_activeSwapchain.load();
    auto it = g_swapchainImages.find(swp);
    if (it != g_swapchainImages.end()) {
        uint32_t idx = g_activeImageIndex.load();
        if (idx < it->second.size()) {
            return it->second[idx];
        }
    }
    return nullptr;
}

inline bool IsSwapchainImage(const void* vkImage) {
    if (!vkImage) return false;
    std::lock_guard<std::mutex> lock(g_swapchainMutex);
    for (const auto& entry : g_swapchainImages) {
        for (const void* img : entry.second) {
            if (img == vkImage) return true;
        }
    }
    return false;
}

// Game Attachment & Framebuffer Tracking (Item C-01)
struct TrackedImageView {
    void*    image{ nullptr };
    int32_t  format{ 0 };
    uint32_t aspectMask{ 0 };
};

struct TrackedFramebuffer {
    uint32_t           width{ 0 };
    uint32_t           height{ 0 };
    std::vector<void*> attachments;
};

struct TrackedRenderPassAttachment {
    int32_t  format{ 0 };
    uint32_t samples{ 1 };
    uint32_t finalLayout{ 2 };
    uint32_t loadOp{ 2 };
    uint32_t initialLayout{ 0 };
};

struct TrackedRenderPass {
    bool                                     isCandidateGeometryPass{ false };
    uint32_t                                 colorCount{ 0 };
    bool                                     hasHdrColor{ false };
    bool                                     hasDepth{ false };
    bool                                     hasMsaa2x{ false };
    uint32_t                                 maxDrawsSeen{ 0 };
    bool                                     seenIndirectCount{ false };
    std::vector<TrackedRenderPassAttachment> attachments;
};

std::mutex g_attachmentMutex;
std::unordered_map<void*, VulkanImageMetadata> g_images;
std::unordered_map<void*, TrackedImageView> g_imageViews;
std::unordered_map<void*, TrackedFramebuffer> g_framebuffers;
std::unordered_map<void*, TrackedRenderPass> g_renderPasses;

struct NativeQuarterFrameState {
    void*    colorImage{ nullptr };
    void*    depthImage{ nullptr };
    void*    velocityImage{ nullptr };
    uint32_t colorAspect{ 1 };
    uint32_t depthAspect{ 2 };
    uint32_t velocityAspect{ 1 };
    uint32_t colorFinalLayout{ 5 };
    uint32_t depthFinalLayout{ 3 };
    uint32_t velocityFinalLayout{ 5 };
    uint32_t colorFormat{ 0 };
    uint32_t depthFormat{ 0 };
    uint32_t velocityFormat{ 0 };
    uint32_t colorSamples{ 1 };
    uint32_t depthSamples{ 1 };
    uint32_t frameIndex{ 0 };
    bool     hasScenePass{ false };
    bool     consumed{ false };
};
std::mutex g_nativeQuarterMutex;
NativeQuarterFrameState g_nativeQuarterFrame{};

struct FrameVelocityCache {
    void*    image{ nullptr };
    uint32_t aspect{ 1 };
    uint32_t layout{ 5 };
    uint32_t format{ 0 };
    uint32_t frameIndex{ 0 };
};
FrameVelocityCache g_frameVelocity{};

inline void ResetNativeQuarterFrameState() {
    std::lock_guard<std::mutex> lock(g_nativeQuarterMutex);
    g_nativeQuarterFrame = {};
    g_frameVelocity = {};
}

struct ResolvedSceneAttachments {
    void*               colorImage{ nullptr };
    void*               resolveColorImage{ nullptr };
    void*               depthImage{ nullptr };
    void*               velocityImage{ nullptr };
    uint32_t            colorAspect{ 1 };
    uint32_t            depthAspect{ 2 };
    uint32_t            velocityAspect{ 1 };
    uint32_t            colorFinalLayout{ 2 };
    uint32_t            colorInitialLayout{ 0 };
    uint32_t            colorLoadOp{ 2 };
    uint32_t            resolveFinalLayout{ 2 };
    uint32_t            depthFinalLayout{ 3 };
    uint32_t            velocityFinalLayout{ 2 };
    VulkanImageMetadata colorMeta{};
    VulkanImageMetadata resolveColorMeta{};
    VulkanImageMetadata depthMeta{};
    VulkanImageMetadata velocityMeta{};
    bool                colorIsSwapchain{ false };
    bool                rpTracked{ false };
    bool                rpCandidateGeometryPass{ true };
    bool                rpRegistryNonEmpty{ false };
    bool                rpHasHdrColor{ false };
    bool                rpHasDepth{ false };
    bool                rpHasMsaa2x{ false };
    uint32_t            rpColorCount{ 0 };
    uint32_t            rpMaxDrawsSeen{ 0 };
    bool                rpSeenIndirectCount{ false };
};

inline bool IsVelocityCandidateFormat(int32_t fmt) {
    // True 2-component velocity vector formats: RG16_UNORM(77)/SNORM(78)/SINT(82)/SFLOAT(83), RG32_SINT(102)/SFLOAT(103)
    return fmt == 77 || fmt == 78 || fmt == 82 || fmt == 83 || fmt == 102 || fmt == 103;
}

inline ResolvedSceneAttachments ResolveAttachmentViews(const std::vector<void*>& overrideViews,
                                                      void* framebuffer,
                                                      void* renderPass) {
    ResolvedSceneAttachments resolved{};

    struct ViewCandidate {
        void*               image{ nullptr };
        int32_t             format{ 0 };
        uint32_t            aspectMask{ 0 };
        uint32_t            finalLayout{ 0 };
        uint32_t            initialLayout{ 0 };
        uint32_t            loadOp{ 2 };
        bool                hasFinalLayout{ false };
        VulkanImageMetadata meta{};
    };
    std::vector<ViewCandidate> candidates;
    {
        std::lock_guard<std::mutex> lock(g_attachmentMutex);
        resolved.rpRegistryNonEmpty = !g_renderPasses.empty();
        const TrackedFramebuffer* fbPtr = nullptr;
        if (framebuffer) {
            auto fbit = g_framebuffers.find(framebuffer);
            if (fbit != g_framebuffers.end()) {
                fbPtr = &fbit->second;
            }
        }
        const TrackedRenderPass* rpPtr = nullptr;
        if (renderPass) {
            auto rpit = g_renderPasses.find(renderPass);
            if (rpit != g_renderPasses.end()) {
                rpPtr = &rpit->second;
                resolved.rpTracked = true;
                resolved.rpCandidateGeometryPass = rpPtr->isCandidateGeometryPass;
                resolved.rpHasHdrColor = rpPtr->hasHdrColor;
                resolved.rpHasDepth = rpPtr->hasDepth;
                resolved.rpHasMsaa2x = rpPtr->hasMsaa2x;
                resolved.rpColorCount = rpPtr->colorCount;
                resolved.rpMaxDrawsSeen = rpPtr->maxDrawsSeen;
                resolved.rpSeenIndirectCount = rpPtr->seenIndirectCount;
            }
        }

        const std::vector<void*>* views = !overrideViews.empty() ? &overrideViews : (fbPtr ? &fbPtr->attachments : nullptr);
        if (!views) {
            return resolved;
        }
        candidates.reserve(views->size());
        for (size_t idx = 0; idx < views->size(); ++idx) {
            void* attView = (*views)[idx];
            auto vit = g_imageViews.find(attView);
            if (vit == g_imageViews.end() || !vit->second.image) continue;
            ViewCandidate c{};
            c.image = vit->second.image;
            c.format = vit->second.format;
            c.aspectMask = vit->second.aspectMask;
            auto iit = g_images.find(c.image);
            if (iit != g_images.end()) {
                c.meta = iit->second;
            }
            if (c.meta.format == 0 && c.format > 0) {
                c.meta.format = static_cast<uint32_t>(c.format);
            }
            if (c.meta.width == 0 && fbPtr && fbPtr->width > 0) {
                c.meta.width = fbPtr->width;
                c.meta.height = fbPtr->height;
            }
            if (rpPtr && idx < rpPtr->attachments.size()) {
                c.finalLayout = rpPtr->attachments[idx].finalLayout;
                c.initialLayout = rpPtr->attachments[idx].initialLayout;
                c.loadOp = rpPtr->attachments[idx].loadOp;
                c.hasFinalLayout = true;
                if (c.meta.format == 0 && rpPtr->attachments[idx].format > 0) {
                    c.meta.format = static_cast<uint32_t>(rpPtr->attachments[idx].format);
                }
                if (c.meta.samples == 0 && rpPtr->attachments[idx].samples > 0) {
                    c.meta.samples = rpPtr->attachments[idx].samples;
                }
            }
            candidates.push_back(c);
        }
    }

    // Check swapchain membership outside g_attachmentMutex to preserve strict lock hierarchy
    bool velocityMatchedFormat = false;
    for (const auto& c : candidates) {
        const int32_t effectiveFormat = (c.format != 0) ? c.format : static_cast<int32_t>(c.meta.format);
        const bool isDepth = RenderTargetManager::IsVulkanDepthFormat(effectiveFormat) || ((c.aspectMask & 2u) != 0u);
        if (isDepth) {
            if (!resolved.depthImage) {
                resolved.depthImage = c.image;
                resolved.depthAspect = (c.aspectMask != 0u) ? c.aspectMask : 2u;
                resolved.depthFinalLayout = (c.hasFinalLayout && c.finalLayout != 0u) ? c.finalLayout : 3u;
                resolved.depthMeta = c.meta;
            }
            continue;
        }

        const bool isSwapchain = IsSwapchainImage(c.image);
        if (isSwapchain) {
            if (!resolved.colorImage) {
                resolved.colorImage = c.image;
                resolved.colorAspect = (c.aspectMask != 0u) ? c.aspectMask : 1u;
                resolved.colorFinalLayout = (c.hasFinalLayout && c.finalLayout != 0u) ? c.finalLayout : 2u;
                resolved.colorInitialLayout = c.initialLayout;
                resolved.colorLoadOp = c.loadOp;
                resolved.colorMeta = c.meta;
                resolved.colorIsSwapchain = true;
            }
            continue;
        }

        const uint32_t attLayout = (c.hasFinalLayout && c.finalLayout != 0u) ? c.finalLayout : 2u;
        const bool isVelFormat = IsVelocityCandidateFormat(effectiveFormat);

        // Prefer non-velocity, multi-sampled / first non-swapchain offscreen HDR scene color attachment over swapchain backbuffers
        if (!isVelFormat && (!resolved.colorImage || resolved.colorIsSwapchain || (c.meta.samples > 1u && resolved.colorMeta.samples <= 1u))) {
            if (resolved.colorImage && !resolved.colorIsSwapchain && resolved.colorMeta.samples <= 1u && !resolved.resolveColorImage) {
                resolved.resolveColorImage = resolved.colorImage;
                resolved.resolveFinalLayout = resolved.colorFinalLayout;
                resolved.resolveColorMeta = resolved.colorMeta;
            }
            resolved.colorImage = c.image;
            resolved.colorAspect = (c.aspectMask != 0u) ? c.aspectMask : 1u;
            resolved.colorFinalLayout = attLayout;
            resolved.colorInitialLayout = c.initialLayout;
            resolved.colorLoadOp = c.loadOp;
            resolved.colorMeta = c.meta;
            resolved.colorIsSwapchain = false;
        } else if (isVelFormat && (!resolved.velocityImage || !velocityMatchedFormat || (effectiveFormat == 83 && resolved.velocityMeta.format != 83u))) {
            resolved.velocityImage = c.image;
            resolved.velocityAspect = (c.aspectMask != 0u) ? c.aspectMask : 1u;
            resolved.velocityFinalLayout = attLayout;
            resolved.velocityMeta = c.meta;
            velocityMatchedFormat = true;
        } else if (c.meta.samples <= 1u && !resolved.resolveColorImage && resolved.colorMeta.samples > 1u) {
            // Track 1x single-sample resolved offscreen color attachment separately from MSAA capture source (Item C-04)
            resolved.resolveColorImage = c.image;
            resolved.resolveFinalLayout = attLayout;
            resolved.resolveColorMeta = c.meta;
        } else if (!resolved.velocityImage) {
            resolved.velocityImage = c.image;
            resolved.velocityAspect = (c.aspectMask != 0u) ? c.aspectMask : 1u;
            resolved.velocityFinalLayout = attLayout;
            resolved.velocityMeta = c.meta;
        }
    }
    return resolved;
}

inline ResolvedSceneAttachments ResolveFramebufferAttachments(void* framebuffer, void* renderPass = nullptr) {
    return ResolveAttachmentViews({}, framebuffer, renderPass);
}

inline VulkanImageMetadata LookupImageMetadata(const void* vkImage) {
    if (!vkImage) return {};
    std::lock_guard<std::mutex> lock(g_attachmentMutex);
    auto it = g_images.find(const_cast<void*>(vkImage));
    if (it != g_images.end()) {
        return it->second;
    }
    return {};
}

// Scene pass identification and draw tracking using lock-free slot pool
struct PassSlot {
    std::atomic<void*>    cmdBuffer{ nullptr };
    std::atomic<bool>     hasMatchingExtent{ false };
    std::atomic<bool>     viewportDownscaled{ false };
    std::atomic<uint32_t> drawCount{ 0 };
    std::atomic<void*>    activeFramebuffer{ nullptr };
    std::atomic<void*>    activeRenderPass{ nullptr };
    std::atomic<uint32_t> renderWidth{ 0 };
    std::atomic<uint32_t> renderHeight{ 0 };
    std::atomic<void*>    sceneColorImage{ nullptr };
    std::atomic<void*>    sceneResolveColorImage{ nullptr };
    std::atomic<void*>    sceneDepthImage{ nullptr };
    std::atomic<void*>    sceneVelocityImage{ nullptr };
    std::atomic<uint32_t> colorAspect{ 1 };
    std::atomic<uint32_t> depthAspect{ 2 };
    std::atomic<uint32_t> velocityAspect{ 1 };
    std::atomic<uint32_t> colorFinalLayout{ 2 };
    std::atomic<uint32_t> resolveFinalLayout{ 2 };
    std::atomic<uint32_t> depthFinalLayout{ 3 };
    std::atomic<uint32_t> velocityFinalLayout{ 2 };
    std::atomic<uint32_t> fbSamples{ 0 }; // P1-07: framebuffer sample count for sample-location gating
    std::atomic<uint32_t> activeContents{ 0u }; // VkSubpassContents of the open pass (2 = SECONDARY_COMMAND_BUFFERS)
    std::atomic<bool>     cbOpen{ false }; // Defect #86: CB between Begin/EndCommandBuffer (never steal)
    std::atomic<bool>     colorIsSwapchain{ false };
    std::atomic<bool>     rpCandidateGeometryPass{ true };
    std::atomic<bool>     nativeQuarterPass{ false };
    std::atomic<bool>     nativeQuarterJitterCandidate{ false };
    std::atomic<bool>     nativeQuarterShifted{ false };
    std::atomic<bool>     isSecondaryCmdBuffer{ false };
    std::atomic<uint32_t> lastFrame{ 0 };
    std::atomic<bool>     isCandidateActive{ false }; // Per-command-buffer candidate flag (H-03)
    std::atomic<bool>     hasSavedViewport{ false }; // pendingFullViewport deferred rewrite for candidate pass (P-03)
    std::atomic<bool>     hasSavedScissor{ false };
    std::atomic<bool>     hasIndirectCountDraws{ false };
    MinimalVkViewport     savedViewport{};
    MinimalVkRect2D       savedScissor{};
};

constexpr size_t kMaxTrackedPassSlots = 1024;
static PassSlot g_passSlots[kMaxTrackedPassSlots];
static std::atomic<void*> g_verifiedSceneRenderPass{ nullptr };
// H-01: a candidate scene pass must win on 3 consecutive frames before it is
// pinned/processed; until then CBR fails open (native rendering) for that pass.
static std::atomic<void*>   g_candidateSceneRenderPass{ nullptr };
static std::atomic<uint32_t> g_candidateSceneRpStreak{ 0 };
static std::atomic<uint32_t> g_candidateSceneRpLastFrame{ 0xFFFFFFFFu };

inline void ResetScenePassConfirmation() {
    g_candidateSceneRenderPass.store(nullptr, std::memory_order_release);
    g_candidateSceneRpStreak.store(0u, std::memory_order_release);
    g_candidateSceneRpLastFrame.store(0xFFFFFFFFu, std::memory_order_release);
}

// H-01 gate shared by the downscale paths (immediate vkCmdSetViewport/Scissor
// rewrite and the deferred rewrite in FinalizeCandidatePassBegin). The dispatch
// gate in vkCmdEndRenderPass only dispatches once the pass is confirmed, so
// downscaling must be withheld until confirmation is certain for THIS pass
// instance; otherwise the scene is squeezed into the quarter viewport while no
// reconstruction runs (the old code did exactly that for the first two frames
// of every new candidate RP, and after every confirmation reset).
// "Certain" means one of:
//   - the RP is already the verified scene RP, or the user pinned it via
//     ForcedSceneRenderPassHandle (EndRenderPass confirms those immediately);
//   - the RP is the current candidate with streak >= 2 from earlier frames and
//     this pass instance is in a new frame, so EndRenderPass will increment
//     the streak to 3 and confirm (mirroring that code exactly, including the
//     same-frame no-increment rule), allowing dispatch in this same frame.
// A null RP (dynamic rendering, where the EndRenderPass H-01 block is skipped
// entirely) keeps the legacy always-allowed behaviour so both gates stay aligned.
inline bool ScenePassDownscaleConfirmed(const void* activeRp) {
    if (!activeRp) return true;
    if (g_verifiedSceneRenderPass.load(std::memory_order_acquire) == activeRp) return true;
    if (g_candidateSceneRenderPass.load(std::memory_order_acquire) == activeRp) {
        const uint32_t streak = g_candidateSceneRpStreak.load(std::memory_order_acquire);
        if (streak >= 3u) return true;
        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
        return streak >= 2u &&
               g_candidateSceneRpLastFrame.load(std::memory_order_acquire) != curFrame;
    }
    const uint64_t forcedRp = CBREngine::Get().GetCachedFrameConfig().forcedSceneRenderPassHandle;
    return forcedRp != 0u && forcedRp == reinterpret_cast<uint64_t>(activeRp);
}

// FSR2 lazy-install retry state (file-scope so UninstallVulkanHooks can reset it).
static std::atomic<bool>     g_fsr2InstallDone{ false };
static std::atomic<uint32_t> g_fsr2PresentTick{ 0 };
static std::atomic<bool>  g_loggedFirstScenePassSuccess{ false };

constexpr uint32_t kMaxDiagHdrEntries = 24;
struct DiagHdrEntry {
    void*    rp{ nullptr };
    uint32_t w{ 0 };
    uint32_t h{ 0 };
    uint32_t manyDraws{ 0 };
};
std::mutex                g_diagHdrMutex;
DiagHdrEntry              g_diagHdrEntries[kMaxDiagHdrEntries]{};
uint32_t                  g_diagHdrCount = 0;
std::atomic<bool>         g_diagHdrExhausted{ false };

constexpr uint32_t kMaxDiagDispatchEntries = 24;
struct DiagDispatchEntry {
    uint32_t gx{ 0 };
    uint32_t gy{ 0 };
    uint32_t gz{ 0 };
};
std::mutex                g_diagDispatchMutex;
DiagDispatchEntry         g_diagDispatchEntries[kMaxDiagDispatchEntries]{};
uint32_t                  g_diagDispatchCount = 0;
std::atomic<bool>         g_diagDispatchExhausted{ false };

constexpr uint32_t kMaxDiagFrameLines = 160;
constexpr uint32_t kNoCaptureFrame = 0xFFFFFFFFu;

struct DiagFrameCapture {
    std::atomic<uint32_t> targetFrame{ kNoCaptureFrame };
    std::atomic<uint32_t> lineCount{ 0 };
    std::atomic<bool>     done{ false };

    void Reset() {
        targetFrame.store(kNoCaptureFrame, std::memory_order_release);
        lineCount.store(0u, std::memory_order_release);
        done.store(false, std::memory_order_release);
    }

    bool TryReserveLine(uint32_t curFrame, const char* tag, uint32_t& outSeq) {
        if (done.load(std::memory_order_relaxed)) {
            return false;
        }
        const uint32_t target = targetFrame.load(std::memory_order_acquire);
        if (target == kNoCaptureFrame || curFrame < target) {
            return false;
        }
        if (curFrame > target) {
            if (!done.exchange(true, std::memory_order_acq_rel)) {
                const uint32_t rawCaptured = lineCount.load(std::memory_order_relaxed);
                const uint32_t captured = (rawCaptured < kMaxDiagFrameLines) ? rawCaptured : kMaxDiagFrameLines;
                CBR_LOG_INFO("[%s] Frame %u capture complete (%u lines).", tag, target, captured);
            }
            return false;
        }
        const uint32_t seq = lineCount.fetch_add(1u, std::memory_order_relaxed);
        if (seq >= kMaxDiagFrameLines) {
            if (!done.exchange(true, std::memory_order_acq_rel)) {
                CBR_LOG_INFO("[%s] Frame %u capture reached cap (%u lines).", tag, target, kMaxDiagFrameLines);
            }
            return false;
        }
        outSeq = seq + 1u;
        return true;
    }
};

DiagFrameCapture g_diagF1Cap;
DiagFrameCapture g_diag2xCap;

inline bool TryReserveDiagF1Line(uint32_t curFrame, uint32_t& outSeq) {
    return g_diagF1Cap.TryReserveLine(curFrame, "DIAG-F1", outSeq);
}

inline bool TryReserveDiag2xLine(uint32_t curFrame, uint32_t& outSeq) {
    return g_diag2xCap.TryReserveLine(curFrame, "DIAG-2X", outSeq);
}

inline void ResetDiagnosticsTrackers() {
    {
        std::lock_guard<std::mutex> lock(g_diagHdrMutex);
        g_diagHdrCount = 0;
        g_diagHdrExhausted.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g_diagDispatchMutex);
        g_diagDispatchCount = 0;
        g_diagDispatchExhausted.store(false, std::memory_order_release);
    }
    g_diagF1Cap.Reset();
    g_diag2xCap.Reset();
    g_samplerTotalCount.store(0u, std::memory_order_relaxed);
    g_samplerBiasAppliedCount.store(0u, std::memory_order_relaxed);
    g_pso2xTotalCount.store(0u, std::memory_order_relaxed);
    g_pso2xShadedCount.store(0u, std::memory_order_relaxed);
    g_pso2xExcludedCount.store(0u, std::memory_order_relaxed);
    g_pso2xStaticViewportCount.store(0u, std::memory_order_relaxed);
    g_secondaryCmdBeginCount.store(0u, std::memory_order_relaxed);
    g_executeCommandsCount.store(0u, std::memory_order_relaxed);
    ResetNativeQuarterFrameState();
}

inline void ResetPassSlotState(PassSlot& slot) {
    slot.hasMatchingExtent.store(false, std::memory_order_relaxed);
    slot.viewportDownscaled.store(false, std::memory_order_relaxed);
    slot.nativeQuarterPass.store(false, std::memory_order_relaxed);
    slot.nativeQuarterJitterCandidate.store(false, std::memory_order_relaxed);
    slot.nativeQuarterShifted.store(false, std::memory_order_relaxed);
    slot.isSecondaryCmdBuffer.store(false, std::memory_order_relaxed);
    slot.lastFrame.store(0u, std::memory_order_relaxed);
    slot.isCandidateActive.store(false, std::memory_order_relaxed);
    slot.drawCount.store(0, std::memory_order_relaxed);
    slot.cbOpen.store(false, std::memory_order_relaxed); // Defect #86
    slot.activeContents.store(0u, std::memory_order_relaxed);
    slot.hasSavedViewport.store(false, std::memory_order_relaxed);
    slot.hasSavedScissor.store(false, std::memory_order_relaxed);
    slot.hasIndirectCountDraws.store(false, std::memory_order_relaxed);
    slot.activeFramebuffer.store(nullptr, std::memory_order_relaxed);
    slot.activeRenderPass.store(nullptr, std::memory_order_relaxed);
    slot.renderWidth.store(0, std::memory_order_relaxed);
    slot.renderHeight.store(0, std::memory_order_relaxed);
    slot.sceneColorImage.store(nullptr, std::memory_order_relaxed);
    slot.sceneResolveColorImage.store(nullptr, std::memory_order_relaxed);
    slot.sceneDepthImage.store(nullptr, std::memory_order_relaxed);
    slot.sceneVelocityImage.store(nullptr, std::memory_order_relaxed);
    slot.colorIsSwapchain.store(false, std::memory_order_relaxed);
    slot.rpCandidateGeometryPass.store(true, std::memory_order_relaxed);
}

inline void ResetAllPassSlots() {
    for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
        g_passSlots[i].cmdBuffer.store(nullptr, std::memory_order_relaxed);
        ResetPassSlotState(g_passSlots[i]);
    }
}

inline PassSlot* GetOrCreatePassSlot(void* cmdBuffer) {
    if (!cmdBuffer) return nullptr;
    const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
    const size_t startIdx = (reinterpret_cast<uintptr_t>(cmdBuffer) >> 4) % kMaxTrackedPassSlots;
    for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
        size_t idx = (startIdx + i) % kMaxTrackedPassSlots;
        if (g_passSlots[idx].cmdBuffer.load(std::memory_order_relaxed) == cmdBuffer) {
            g_passSlots[idx].lastFrame.store(curFrame, std::memory_order_relaxed);
            return &g_passSlots[idx];
        }
    }
    // Publish via a sentinel so concurrent FindPassSlot readers never match
    // the slot half-way through ResetPassSlotState (slot-steal race): the
    // real cmdBuffer is stored (release) only after the reset completes.
    void* const kSlotPublishing = reinterpret_cast<void*>(static_cast<uintptr_t>(1u));
    for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
        size_t idx = (startIdx + i) % kMaxTrackedPassSlots;
        void* expected = nullptr;
        if (g_passSlots[idx].cmdBuffer.compare_exchange_strong(expected, kSlotPublishing, std::memory_order_acq_rel)) {
            ResetPassSlotState(g_passSlots[idx]);
            g_passSlots[idx].lastFrame.store(curFrame, std::memory_order_relaxed);
            g_passSlots[idx].cmdBuffer.store(cmdBuffer, std::memory_order_release);
            return &g_passSlots[idx];
        }
    }
    // Reclaim a stale slot from a much older frame if transient command buffers filled the pool
    for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
        size_t idx = (startIdx + i) % kMaxTrackedPassSlots;
        const uint32_t slotFrame = g_passSlots[idx].lastFrame.load(std::memory_order_relaxed);
        if (curFrame > slotFrame + 4u && !g_passSlots[idx].cbOpen.load(std::memory_order_acquire)) { // Defect #86: never steal a still-open CB
            void* expected = g_passSlots[idx].cmdBuffer.load(std::memory_order_acquire);
            if (expected && expected != kSlotPublishing &&
                g_passSlots[idx].cmdBuffer.compare_exchange_strong(expected, kSlotPublishing, std::memory_order_acq_rel)) {
                ResetPassSlotState(g_passSlots[idx]);
                g_passSlots[idx].lastFrame.store(curFrame, std::memory_order_relaxed);
                g_passSlots[idx].cmdBuffer.store(cmdBuffer, std::memory_order_release);
                return &g_passSlots[idx];
            }
        }
    }
    return nullptr;
}

inline PassSlot* FindPassSlot(void* cmdBuffer) {
    if (!cmdBuffer) return nullptr;
    const size_t startIdx = (reinterpret_cast<uintptr_t>(cmdBuffer) >> 4) % kMaxTrackedPassSlots;
    for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
        size_t idx = (startIdx + i) % kMaxTrackedPassSlots;
        if (g_passSlots[idx].cmdBuffer.load(std::memory_order_relaxed) == cmdBuffer) {
            return &g_passSlots[idx];
        }
    }
    return nullptr;
}

inline bool CanDownscaleCommandBuffer(void* commandBuffer) {
    // 1. Never downscale any pass (post-FX, bloom, UI/HUD) after CBR has already dispatched this frame
    if (CBREngine::Get().HasDispatchedThisFrame()) {
        return false;
    }
    PassSlot* slot = FindPassSlot(commandBuffer);
    if (!slot) {
        // vkCmdSetViewport called before vkCmdBeginRenderPass: do not downscale provisionally;
        // stash viewport and perform deferred rewrite in Hooked_vkCmdBeginRenderPass once pass is qualified (P-03).
        return false;
    }
    // Only downscale if a render pass is actively running and has been qualified as an offscreen HDR+Depth scene candidate
    if (slot->activeRenderPass.load(std::memory_order_acquire) == nullptr &&
        slot->activeFramebuffer.load(std::memory_order_acquire) == nullptr) {
        return false;
    }
    if (!slot->hasMatchingExtent.load(std::memory_order_acquire) ||
        !slot->rpCandidateGeometryPass.load(std::memory_order_acquire) ||
        slot->colorIsSwapchain.load(std::memory_order_acquire)) {
        return false;
    }
    void* verifiedRp = g_verifiedSceneRenderPass.load(std::memory_order_acquire);
    void* activeRp   = slot->activeRenderPass.load(std::memory_order_acquire);
    if (verifiedRp != nullptr && activeRp != nullptr && activeRp != verifiedRp) {
        return false;
    }
    // H-01: never downscale before the EndRenderPass confirmation gate will
    // dispatch for this pass instance (see ScenePassDownscaleConfirmed).
    if (!ScenePassDownscaleConfirmed(activeRp)) {
        return false;
    }
    return true;
}

inline void IncrementDrawCount(void* cmdBuffer, uint32_t count = 1u) {
    // Count draws for any active render pass on this commandBuffer (supports depthless/fullscreen telemetry + CBR H-03)
    if (count == 0u) return;
    PassSlot* slot = FindPassSlot(cmdBuffer);
    if (slot &&
        slot->renderWidth.load(std::memory_order_relaxed) > 0u &&
        slot->renderHeight.load(std::memory_order_relaxed) > 0u) {
        slot->drawCount.fetch_add(count, std::memory_order_relaxed);
    }
}

inline void MarkIndirectCountDraw(void* cmdBuffer) {
    PassSlot* slot = FindPassSlot(cmdBuffer);
    if (slot &&
        slot->renderWidth.load(std::memory_order_relaxed) > 0u &&
        slot->renderHeight.load(std::memory_order_relaxed) > 0u) {
        slot->hasIndirectCountDraws.store(true, std::memory_order_relaxed);
        slot->drawCount.fetch_add(1u, std::memory_order_relaxed);
    }
}

int Hooked_vkQueuePresentKHR(void* queue, const void* pPresentInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkQueuePresentKHR) {
        return kVkErrorInitializationFailed;
    }

    static std::atomic<bool> s_loggedFirstPresent{ false };
    g_pendingResolveColorImage.store(nullptr, std::memory_order_relaxed);

    void* presentTarget = queue;
    if (pPresentInfo) {
        // Safe copy-out: avoid strict-aliasing violation from reinterpret_cast
        // of the game's struct; copy only the fields we need.
        MinimalVkPresentInfoKHR info{};
        std::memcpy(&info, pPresentInfo, sizeof(info));
        if (info.swapchainCount > 0 && info.swapchainCount < 16 && info.pSwapchains) {
            void* first = nullptr;
            std::memcpy(&first, info.pSwapchains, sizeof(first));
            if (first) {
                presentTarget = first;
                g_activeSwapchain.store(first);
            }
            if (info.pImageIndices) {
                uint32_t idx = 0;
                std::memcpy(&idx, info.pImageIndices, sizeof(idx));
                g_activeImageIndex.store(idx);
            }
        }
    }
    if (!s_loggedFirstPresent.exchange(true, std::memory_order_relaxed)) {
        CBR_LOG_INFO("First vkQueuePresentKHR intercepted (queue=%p, target=%p).", queue, presentTarget);
    }

    // FSR2 DLLs may load after vkCreateDevice (game initializes its upscaler later);
    // retry the idempotent install periodically until it succeeds.
    if (!g_fsr2InstallDone.load(std::memory_order_relaxed) &&
        (g_fsr2PresentTick.fetch_add(1u, std::memory_order_relaxed) % 300u) == 0u) {
        if (InstallFsr2Hooks()) g_fsr2InstallDone.store(true, std::memory_order_relaxed);
    }

    // Exceptions must never propagate into the game's render thread.
    try {
        CBREngine::Get().OnPrePresent(presentTarget, pPresentInfo);
    } catch (...) {
    }

    int result = g_Original_vkQueuePresentKHR(queue, pPresentInfo);

    if (result >= 0) {
        try {
            CBREngine::Get().OnPostPresent(presentTarget);
        } catch (...) {
        }
    }
    return result;
}

int Hooked_vkCreateSwapchainKHR(void* device, const void* pCreateInfo, const void* pAllocator, void* pSwapchain) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateSwapchainKHR) {
        return kVkErrorInitializationFailed;
    }
    CBR_LOG_INFO("Vulkan Swapchain creation intercepted.");

    uint32_t w = 0, h = 0;
    uint32_t swpFmt = 0;
    uint32_t swpColorSpace = 0;
    uint32_t swpUsage = 0;
    MinimalVkSwapchainCreateInfoKHR modInfo{};
    bool hasValidInfo = false;
    bool passModifiedInfo = false;

    if (pCreateInfo) {
        uint32_t sType = 0;
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeSwapchainCreateInfoKHR = 1000001000;
        if (sType == kVkStructureTypeSwapchainCreateInfoKHR) {
            std::memcpy(&modInfo, pCreateInfo, sizeof(modInfo));
            hasValidInfo = true;
            w = modInfo.imageExtent.width;
            h = modInfo.imageExtent.height;
            swpFmt = static_cast<uint32_t>(modInfo.imageFormat);
            swpColorSpace = static_cast<uint32_t>(modInfo.imageColorSpace);
            swpUsage = modInfo.imageUsage;
            if (w < 2 || h < 2 || w > 16384 || h > 16384) { w = 0; h = 0; }

            // Ensure TRANSFER_SRC | TRANSFER_DST on swapchain images when surface caps permit so
            // Host guided tonemap present can read/composite cleanly without altering present format.
#if defined(_WIN32)
            void* physDev = g_activePhysicalDevice.load(std::memory_order_acquire);
            if (physDev && modInfo.surface != 0) {
                HMODULE vkMod = GetModuleHandleA("vulkan-1.dll");
                auto pfnCaps = vkMod
                    ? reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
                          reinterpret_cast<void*>(GetProcAddress(vkMod, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")))
                    : nullptr;
                if (pfnCaps) {
                    MinimalVkSurfaceCapabilitiesKHR caps{};
                    if (pfnCaps(physDev, modInfo.surface, &caps) == 0) {
                        constexpr uint32_t kTransferBits = 0x00000003u; // TRANSFER_SRC | TRANSFER_DST
                        const uint32_t extra = (caps.supportedUsageFlags & kTransferBits) & ~modInfo.imageUsage;
                        if (extra != 0u) {
                            modInfo.imageUsage |= extra;
                            swpUsage = modInfo.imageUsage;
                            passModifiedInfo = true;
                        }
                    }
                }
            }
#endif
        } else {
            CBR_LOG_WARN("vkCreateSwapchainKHR: unexpected sType (%u), skipping extent extraction.", sType);
        }
    }

    int result = g_Original_vkCreateSwapchainKHR(
        device, passModifiedInfo ? static_cast<const void*>(&modInfo) : pCreateInfo, pAllocator, pSwapchain);
    // VK_SUBOPTIMAL_KHR (-1000001003) is a *successful* create with a valid
    // handle: retrying it would leak the first swapchain, and skipping the
    // tracking below would leave this swapchain invisible to CBR.
    constexpr int kVkSuboptimalKHR = -1000001003;
    if (result < 0 && result != kVkSuboptimalKHR && passModifiedInfo) {
        if (hasValidInfo) {
            MinimalVkSwapchainCreateInfoKHR origCopy{};
            std::memcpy(&origCopy, pCreateInfo, sizeof(origCopy));
            swpUsage = origCopy.imageUsage;
        }
        result = g_Original_vkCreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
    }

    if (result == 0 || result == kVkSuboptimalKHR) { // VK_SUCCESS / VK_SUBOPTIMAL_KHR (valid handle either way)
        if (pSwapchain) {
            void* createdSwapchain = nullptr;
            std::memcpy(&createdSwapchain, pSwapchain, sizeof(createdSwapchain));
            if (createdSwapchain) {
                g_activeSwapchain.store(createdSwapchain, std::memory_order_release);
            }
        }
        if (hasValidInfo) {
            g_swapchainFormat.store(swpFmt, std::memory_order_release);
            g_swapchainColorSpace.store(swpColorSpace, std::memory_order_release);
            g_swapchainUsage.store(swpUsage, std::memory_order_release);
            g_swapchainWidth.store(w, std::memory_order_release);
            g_swapchainHeight.store(h, std::memory_order_release);
            if (pSwapchain) {
                void* swpHandle = nullptr;
                std::memcpy(&swpHandle, pSwapchain, sizeof(swpHandle));
                if (swpHandle) {
                    VulkanImageMetadata perSwpMeta{};
                    perSwpMeta.width = w;
                    perSwpMeta.height = h;
                    perSwpMeta.format = swpFmt;
                    perSwpMeta.samples = 1u;
                    perSwpMeta.usage = swpUsage;
                    std::lock_guard<std::mutex> lock(g_swapchainMutex);
                    g_swapchainMeta[swpHandle] = perSwpMeta;
                }
            }
        }
        try {
            if (device) {
                g_activeDevice.store(device, std::memory_order_release);
            }
            ResetNativeQuarterFrameState();
            CBREngine::Get().OnSwapchainRecreated(w, h);
            void* physDev = g_activePhysicalDevice.load();
            ReconstructionPass::Get().InvalidateDescriptorBindings();
            const bool rtmOk = RenderTargetManager::Get().CreateVulkanResources(device, physDev);
            ReconstructionPass::Get().ResetLayoutTransitions();
            const bool rpOk = ReconstructionPass::Get().InitializeVulkan(device, physDev);
            bool descOk = false;
            if (rtmOk && rpOk) {
                const auto& res = RenderTargetManager::Get().GetVulkanResources();
                descOk = ReconstructionPass::Get().UpdateVulkanPingPongDescriptors(
                    res.quarterColor.view, res.quarterDepth.view,
                    res.historyColor[0].view, res.historyDepth[0].view,
                    res.historyColor[1].view, res.historyDepth[1].view,
                    res.velocity.view,
                    res.outputColor.view, res.outputDepth.view,
                    res.linearSampler, res.pointSampler
                );
            }
            CBR_LOG_INFO("Swapchain %ux%u initialized: fmt=%u usage=0x%X RTM=%d, Pipeline=%d, Descriptors=%d (device=%p, physDev=%p).",
                         w, h, swpFmt, swpUsage, rtmOk ? 1 : 0, rpOk ? 1 : 0, descOk ? 1 : 0, device, physDev);
        } catch (...) {}
    }
    return result;
}

int Hooked_vkCreateDevice(void* physicalDevice, const void* pCreateInfo, const void* pAllocator, void** pDevice) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateDevice) {
        return kVkErrorInitializationFailed;
    }
    if (physicalDevice) {
        g_activePhysicalDevice.store(physicalDevice);
        CBR_LOG_INFO("Vulkan physical device captured from vkCreateDevice: %p", physicalDevice);
    }
    // P1-05: tracking is cleared only after the original call SUCCEEDS
    // (see success branch below) — a failed/secondary vkCreateDevice must
    // never wipe the primary device's metadata.

    bool sampleRateSupported = false;
    bool float16Supported = false;
    bool storageImageExtendedSupported = false;
    uint32_t physApiVersion = 0u;
    if (physicalDevice) {
        PFN_vkGetPhysicalDeviceFeatures pfnGetFeats = nullptr;
        PFN_vkGetPhysicalDeviceProperties pfnGetProps = g_Original_vkGetPhysicalDeviceProperties;
        using PFN_vkGetPhysicalDeviceFeatures2Local = void (*)(void*, void*);
        PFN_vkGetPhysicalDeviceFeatures2Local pfnGetFeats2 = nullptr;
#if defined(_WIN32)
        HMODULE mod = GetModuleHandleA("vulkan-1.dll");
        if (mod) {
            pfnGetFeats = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
                reinterpret_cast<void*>(GetProcAddress(mod, "vkGetPhysicalDeviceFeatures")));
            if (!pfnGetProps) {
                pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                    reinterpret_cast<void*>(GetProcAddress(mod, "vkGetPhysicalDeviceProperties")));
            }
            pfnGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2Local>(
                reinterpret_cast<void*>(GetProcAddress(mod, "vkGetPhysicalDeviceFeatures2")));
            if (!pfnGetFeats2) {
                pfnGetFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2Local>(
                    reinterpret_cast<void*>(GetProcAddress(mod, "vkGetPhysicalDeviceFeatures2KHR")));
            }
        }
#endif
        if (!pfnGetFeats && g_Original_vkGetInstanceProcAddr) {
            pfnGetFeats = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
                g_Original_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFeatures"));
        }
        if (!pfnGetProps && g_Original_vkGetInstanceProcAddr) {
            pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                g_Original_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceProperties"));
        }
        if (pfnGetProps) {
            uint8_t propsBuf[1024]{};
            pfnGetProps(physicalDevice, propsBuf);
            std::memcpy(&physApiVersion, propsBuf, sizeof(physApiVersion));
        }
        if (pfnGetFeats) {
            MinimalVkPhysicalDeviceFeatures supported{};
            pfnGetFeats(physicalDevice, &supported);
            sampleRateSupported = (supported.features[kVkFeatureSampleRateShadingIndex] != 0u);
            storageImageExtendedSupported =
                (supported.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] != 0u);
        }
        constexpr uint32_t kVkApiVersion11 = (1u << 22) | (1u << 12);
        if (physApiVersion >= kVkApiVersion11 && pfnGetFeats2) {
            struct MinimalVkPhysDevFloat16Int8Query {
                uint32_t sType;
                void*    pNext;
                uint32_t shaderFloat16;
                uint32_t shaderInt8;
            };
            struct MinimalVkPhysDevFeatures2Query {
                uint32_t                        sType;
                void*                           pNext;
                MinimalVkPhysicalDeviceFeatures features;
            };
            MinimalVkPhysDevFloat16Int8Query qF16{ 1000082000u, nullptr, 0u, 0u };
            MinimalVkPhysDevFeatures2Query qF2{ 1000059000u, &qF16, {} };
            pfnGetFeats2(physicalDevice, &qF2);
            float16Supported = (qF16.shaderFloat16 != 0u);
            storageImageExtendedSupported = storageImageExtendedSupported ||
                (qF2.features.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] != 0u);
        }
    }

    struct MinimalVkPhysDevFloat16Int8Create {
        uint32_t    sType;
        const void* pNext;
        uint32_t    shaderFloat16;
        uint32_t    shaderInt8;
    };

    bool extSampleLocationsFound = false;
    bool extFloat16Int8Found = false;
    bool sampleRateShadingEnabled = false;
    bool float16Enabled = false;
    bool storageImageExtendedEnabled = false;
    bool hasF16Int8Node = false;
    bool hasVk12FeaturesNode = false;
    MinimalVkDeviceCreateInfo modDevInfo{};
    MinimalVkPhysicalDeviceFeatures modFeatures{};
    MinimalVkPhysicalDeviceFeatures2 modFeatures2{};
    MinimalVkPhysDevFloat16Int8Create modF16Features{};
    bool useModifiedDevInfo = false;
    std::vector<const char*> modDeviceExtensions;

    if (pCreateInfo) {
        uint32_t devSType = 0;
        std::memcpy(&devSType, pCreateInfo, sizeof(devSType));
        constexpr uint32_t kVkStructureTypeDeviceCreateInfo = 3u;
        constexpr uint32_t kVkStructureTypePhysicalDeviceFeatures2 = 1000059000u;
        constexpr uint32_t kVkStructureTypeShaderFloat16Int8Features = 1000082000u;
        constexpr uint32_t kVkStructureTypePhysicalDeviceVulkan12Features = 51u;
        if (devSType == kVkStructureTypeDeviceCreateInfo) {
            std::memcpy(&modDevInfo, pCreateInfo, sizeof(modDevInfo));
            if (modDevInfo.enabledExtensionCount > 0u && modDevInfo.enabledExtensionCount < 4096u &&
                modDevInfo.ppEnabledExtensionNames != nullptr) {
                for (uint32_t ei = 0u; ei < modDevInfo.enabledExtensionCount; ++ei) {
                    const char* extName = modDevInfo.ppEnabledExtensionNames[ei];
                    if (!extName) continue;
                    if (std::strcmp(extName, "VK_EXT_sample_locations") == 0) {
                        extSampleLocationsFound = true;
                    } else if (std::strcmp(extName, "VK_KHR_shader_float16_int8") == 0) {
                        extFloat16Int8Found = true;
                    }
                }
            }
            {
                const void* pNextScan = modDevInfo.pNext;
                for (int scanHop = 0; scanHop < 64 && pNextScan != nullptr; ++scanHop) {
                    uint32_t scanSType = 0u;
                    std::memcpy(&scanSType, pNextScan, sizeof(scanSType));
                    if (scanSType == kVkStructureTypeShaderFloat16Int8Features) {
                        MinimalVkPhysDevFloat16Int8Create f16Node{};
                        std::memcpy(&f16Node, pNextScan, sizeof(f16Node));
                        hasF16Int8Node = true;
                        float16Enabled = (f16Node.shaderFloat16 != 0u);
                    } else if (scanSType == kVkStructureTypePhysicalDeviceVulkan12Features) {
                        struct MinimalVkVulkan12FeatsHead {
                            uint32_t    sType;
                            const void* pNext;
                            uint32_t    flags[9]; // flags[7] == shaderFloat16
                        };
                        MinimalVkVulkan12FeatsHead vk12Node{};
                        std::memcpy(&vk12Node, pNextScan, sizeof(vk12Node));
                        hasVk12FeaturesNode = true;
                        float16Enabled = (vk12Node.flags[7] != 0u);
                    }
                    struct MinimalVkBaseScan {
                        uint32_t    sType;
                        const void* pNext;
                    };
                    MinimalVkBaseScan baseScan{};
                    std::memcpy(&baseScan, pNextScan, sizeof(baseScan));
                    pNextScan = baseScan.pNext;
                }
            }
            if (sampleRateSupported && ConfigManager::Get().GetConfig().msaaSamples == 2u) {
                if (modDevInfo.pEnabledFeatures != nullptr) {
                    std::memcpy(&modFeatures, modDevInfo.pEnabledFeatures, sizeof(modFeatures));
                    if (modFeatures.features[kVkFeatureSampleRateShadingIndex] == 0u) {
                        modFeatures.features[kVkFeatureSampleRateShadingIndex] = 1u;
                        modDevInfo.pEnabledFeatures = &modFeatures;
                        useModifiedDevInfo = true;
                    }
                    sampleRateShadingEnabled = true;
                } else if (modDevInfo.pNext != nullptr) {
                    uint32_t nextSType = 0u;
                    std::memcpy(&nextSType, modDevInfo.pNext, sizeof(nextSType));
                    if (nextSType == kVkStructureTypePhysicalDeviceFeatures2) {
                        std::memcpy(&modFeatures2, modDevInfo.pNext, sizeof(modFeatures2));
                        if (modFeatures2.features.features[kVkFeatureSampleRateShadingIndex] == 0u) {
                            modFeatures2.features.features[kVkFeatureSampleRateShadingIndex] = 1u;
                            modDevInfo.pNext = &modFeatures2;
                            useModifiedDevInfo = true;
                        }
                        sampleRateShadingEnabled = true;
                    } else {
                        // Scan pNext for Features2 before falling back to pEnabledFeatures
                        bool hasFeatures2 = false;
                        const void* cursor = modDevInfo.pNext;
                        for (int hop = 0; hop < 64 && cursor != nullptr; ++hop) {
                            uint32_t nodeSType = 0u;
                            std::memcpy(&nodeSType, cursor, sizeof(nodeSType));
                            if (nodeSType == kVkStructureTypePhysicalDeviceFeatures2) {
                                MinimalVkPhysicalDeviceFeatures2 f2{};
                                std::memcpy(&f2, cursor, sizeof(f2));
                                sampleRateShadingEnabled = (f2.features.features[kVkFeatureSampleRateShadingIndex] != 0u);
                                hasFeatures2 = true;
                                break;
                            }
                            struct MinimalVkBaseInStructure {
                                uint32_t    sType;
                                const void* pNext;
                            };
                            MinimalVkBaseInStructure base{};
                            std::memcpy(&base, cursor, sizeof(base));
                            cursor = base.pNext;
                        }
                        if (!hasFeatures2) {
                            modFeatures.features[kVkFeatureSampleRateShadingIndex] = 1u;
                            modDevInfo.pEnabledFeatures = &modFeatures;
                            useModifiedDevInfo = true;
                            sampleRateShadingEnabled = true;
                        }
                    }
                } else {
                    modFeatures.features[kVkFeatureSampleRateShadingIndex] = 1u;
                    modDevInfo.pEnabledFeatures = &modFeatures;
                    useModifiedDevInfo = true;
                    sampleRateShadingEnabled = true;
                }
            }
            // shaderStorageImageExtendedFormats gates storage-image use of the
            // B10G11R11 history format (r11f_g11f_b10f), so enable it whenever the
            // device supports it, independent of MSAA mode (unlike sample-rate above).
            if (storageImageExtendedSupported) {
                if (modDevInfo.pEnabledFeatures != nullptr) {
                    if (modDevInfo.pEnabledFeatures != &modFeatures) {
                        std::memcpy(&modFeatures, modDevInfo.pEnabledFeatures, sizeof(modFeatures));
                    }
                    modFeatures.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] = 1u;
                    modDevInfo.pEnabledFeatures = &modFeatures;
                    useModifiedDevInfo = true;
                    storageImageExtendedEnabled = true;
                } else if (modDevInfo.pNext != nullptr) {
                    uint32_t headSType = 0u;
                    std::memcpy(&headSType, modDevInfo.pNext, sizeof(headSType));
                    if (headSType == kVkStructureTypePhysicalDeviceFeatures2) {
                        if (modDevInfo.pNext != &modFeatures2) {
                            std::memcpy(&modFeatures2, modDevInfo.pNext, sizeof(modFeatures2));
                        }
                        modFeatures2.features.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] = 1u;
                        modDevInfo.pNext = &modFeatures2;
                        useModifiedDevInfo = true;
                        storageImageExtendedEnabled = true;
                    } else {
                        // Features2 deeper in the chain (or absent): only allocate
                        // pEnabledFeatures when no Features2 node exists at all.
                        bool chainHasFeatures2 = false;
                        const void* cursor = modDevInfo.pNext;
                        for (int hop = 0; hop < 64 && cursor != nullptr; ++hop) {
                            uint32_t nodeSType = 0u;
                            std::memcpy(&nodeSType, cursor, sizeof(nodeSType));
                            if (nodeSType == kVkStructureTypePhysicalDeviceFeatures2) { chainHasFeatures2 = true; break; }
                            struct MinimalVkBaseInStructure2 { uint32_t sType; const void* pNext; };
                            MinimalVkBaseInStructure2 base{};
                            std::memcpy(&base, cursor, sizeof(base));
                            cursor = base.pNext;
                        }
                        if (!chainHasFeatures2) {
                            modFeatures = {};
                            modFeatures.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] = 1u;
                            modDevInfo.pEnabledFeatures = &modFeatures;
                            useModifiedDevInfo = true;
                            storageImageExtendedEnabled = true;
                        } else {
                            CBR_LOG_WARN("shaderStorageImageExtendedFormats: Features2 node is not at chain head; leaving game-managed feature state untouched.");
                        }
                    }
                } else {
                    modFeatures = {};
                    modFeatures.features[kVkFeatureShaderStorageImageExtendedFormatsIndex] = 1u;
                    modDevInfo.pEnabledFeatures = &modFeatures;
                    useModifiedDevInfo = true;
                    storageImageExtendedEnabled = true;
                }
            } else {
                CBR_LOG_WARN("Physical device does not support shaderStorageImageExtendedFormats; B10G11R11 history storage images may fail pipeline creation.");
            }
            constexpr uint32_t kVkApiVersion11 = (1u << 22) | (1u << 12);
            constexpr uint32_t kVkApiVersion12 = (1u << 22) | (2u << 12);
            // physApiVersion is the DRIVER's max version, not the game's instance version:
            // a 1.1 instance on a 1.3 driver still needs the KHR extension appended.
            if (!hasF16Int8Node && !hasVk12FeaturesNode && float16Supported &&
                physApiVersion >= kVkApiVersion11 && !extFloat16Int8Found &&
                physicalDevice) {
                using PFN_vkEnumDevExts = int (*)(void*, const char*, uint32_t*, void*);
                PFN_vkEnumDevExts pfnEnumDevExts = nullptr;
#if defined(_WIN32)
                if (HMODULE mod = GetModuleHandleA("vulkan-1.dll")) {
                    pfnEnumDevExts = reinterpret_cast<PFN_vkEnumDevExts>(
                        reinterpret_cast<void*>(GetProcAddress(mod, "vkEnumerateDeviceExtensionProperties")));
                }
#endif
                if (!pfnEnumDevExts && g_Original_vkGetInstanceProcAddr) {
                    pfnEnumDevExts = reinterpret_cast<PFN_vkEnumDevExts>(
                        g_Original_vkGetInstanceProcAddr(nullptr, "vkEnumerateDeviceExtensionProperties"));
                }
                if (pfnEnumDevExts) {
                    uint32_t devExtCount = 0u;
                    if (pfnEnumDevExts(physicalDevice, nullptr, &devExtCount, nullptr) == 0 &&
                        devExtCount > 0u && devExtCount <= 4096u) {
                        struct MinimalVkExtProps { char extensionName[256]; uint32_t specVersion; };
                        std::vector<MinimalVkExtProps> devExts(devExtCount);
                        if (pfnEnumDevExts(physicalDevice, nullptr, &devExtCount, devExts.data()) == 0) {
                            for (const auto& ext : devExts) {
                                if (std::strncmp(ext.extensionName, "VK_KHR_shader_float16_int8", 256) == 0) {
                                    if (modDevInfo.enabledExtensionCount > 0u && modDevInfo.ppEnabledExtensionNames) {
                                        modDeviceExtensions.assign(
                                            modDevInfo.ppEnabledExtensionNames,
                                            modDevInfo.ppEnabledExtensionNames + modDevInfo.enabledExtensionCount);
                                    }
                                    modDeviceExtensions.push_back("VK_KHR_shader_float16_int8");
                                    modDevInfo.enabledExtensionCount = static_cast<uint32_t>(modDeviceExtensions.size());
                                    modDevInfo.ppEnabledExtensionNames = modDeviceExtensions.data();
                                    extFloat16Int8Found = true;
                                    useModifiedDevInfo = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (!hasF16Int8Node && !hasVk12FeaturesNode && float16Supported &&
                (physApiVersion >= kVkApiVersion12 || extFloat16Int8Found)) {
                modF16Features.sType = kVkStructureTypeShaderFloat16Int8Features;
                modF16Features.pNext = modDevInfo.pNext;
                modF16Features.shaderFloat16 = 1u;
                modF16Features.shaderInt8 = 0u;
                modDevInfo.pNext = &modF16Features;
                useModifiedDevInfo = true;
                float16Enabled = true;
            }
        }
    }

    int res = g_Original_vkCreateDevice(
        physicalDevice, useModifiedDevInfo ? static_cast<const void*>(&modDevInfo) : pCreateInfo, pAllocator, pDevice);
    if (res != 0 && useModifiedDevInfo) {
        res = g_Original_vkCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
        sampleRateShadingEnabled = false;
        float16Enabled = false;
        storageImageExtendedEnabled = false;
    }
    if (res == 0 && pDevice && *pDevice) {
        // P1-05: clear stale tracked metadata only now that creation succeeded.
        {
            std::lock_guard<std::mutex> lock(g_attachmentMutex);
            g_images.clear();
            g_imageViews.clear();
            g_framebuffers.clear();
            g_renderPasses.clear();
        }
        ResetAllPassSlots();
        ResetDiagnosticsTrackers();
        g_verifiedSceneRenderPass.store(nullptr, std::memory_order_release);
        ResetScenePassConfirmation();
        g_loggedFirstScenePassSuccess.store(false, std::memory_order_relaxed);
        g_activeDevice.store(*pDevice, std::memory_order_release);
        g_extSampleLocationsActive.store(extSampleLocationsFound, std::memory_order_release);
        g_sampleRateShadingActive.store(sampleRateShadingEnabled, std::memory_order_release);
        ReconstructionPass::Get().SetForceStrategyA(!extSampleLocationsFound);
        ReconstructionPass::Get().SetVulkanFloat16Enabled(float16Enabled);
        const auto& devCfg = ConfigManager::Get().GetConfig();
        const char* reqStrat = (devCfg.samplingStrategy == SamplingStrategy::StrategyB) ? "StrategyB" : "StrategyA";
        const char* effStrat = (devCfg.samplingStrategy == SamplingStrategy::StrategyB && extSampleLocationsFound)
                                   ? "StrategyB"
                                   : "StrategyA";
        CBR_LOG_INFO("vkCreateDevice succeeded: device=%p (physDev=%p, sampleRateShading=%d, float16=%d[sup=%d], storageExtFmt=%d[sup=%d], extSampleLocations=%d, requestedStrategy=%s, effectiveStrategy=%s).",
                     *pDevice, physicalDevice, sampleRateShadingEnabled ? 1 : 0,
                     float16Enabled ? 1 : 0, float16Supported ? 1 : 0,
                     storageImageExtendedEnabled ? 1 : 0, storageImageExtendedSupported ? 1 : 0,
                     extSampleLocationsFound ? 1 : 0, reqStrat, effStrat);
        if (InstallFsr2Hooks()) {
            g_fsr2InstallDone.store(true, std::memory_order_release);
        }
        if (devCfg.samplingStrategy == SamplingStrategy::StrategyB && !extSampleLocationsFound) {
            CBR_LOG_WARN("SamplingStrategy = StrategyB requested, but VK_EXT_sample_locations is absent on device (extSampleLocations=0). Effective strategy: StrategyA (viewport shift).");
        }
    }
    return res;
}

void Hooked_vkDestroyDevice(void* device, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (device) {
        // Defect #75 (residual): only the active/owning device may wipe the
        // process-global tracking maps; destroying a secondary device must
        // not blind the primary device's tracking.
        const bool isActiveDevice =
            (device == g_activeDevice.load(std::memory_order_acquire)) ||
            (device == RenderTargetManager::Get().GetVulkanDevice());
        if (device == g_activeDevice.load(std::memory_order_acquire)) {
            g_activeDevice.store(nullptr, std::memory_order_release);
        }
        if (device == RenderTargetManager::Get().GetVulkanDevice()) {
            ReconstructionPass::Get().Shutdown();
            ReconstructionPass::Get().SetVulkanFloat16Enabled(false);
            RenderTargetManager::Get().DestroyVulkanResources();
        }
        if (isActiveDevice) {
            std::lock_guard<std::mutex> lock(g_attachmentMutex);
            g_images.clear();
            g_imageViews.clear();
            g_framebuffers.clear();
            g_renderPasses.clear();
            g_verifiedSceneRenderPass.store(nullptr, std::memory_order_release);
            ResetScenePassConfirmation();
            ResetAllPassSlots();
            ResetDiagnosticsTrackers();
        }
        CBR_LOG_INFO("vkDestroyDevice intercepted for device %p.", device);
    }
    if (g_Original_vkDestroyDevice) {
        g_Original_vkDestroyDevice(device, pAllocator);
    }
}

void Hooked_vkDestroySwapchainKHR(void* device, void* swapchain, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (swapchain) {
        std::vector<void*> retiredImages;
        bool noRemainingSwapchains = false;
        {
            std::lock_guard<std::mutex> lock(g_swapchainMutex);
            auto it = g_swapchainImages.find(swapchain);
            if (it != g_swapchainImages.end()) {
                retiredImages.swap(it->second);
                g_swapchainImages.erase(it);
            }
            g_swapchainMeta.erase(swapchain); // P1-06 per-swapchain metadata
            noRemainingSwapchains = g_swapchainImages.empty();
        }
        if (!retiredImages.empty()) {
            {
                std::lock_guard<std::mutex> attLock(g_attachmentMutex);
                // Defect #74: purge framebuffers referencing retired images
                // (directly or via their views) before any handle reuse.
                for (auto fit = g_framebuffers.begin(); fit != g_framebuffers.end(); ) {
                    bool touchesRetired = false;
                    for (void* att : fit->second.attachments) {
                        if (!att) continue;
                        if (std::find(retiredImages.begin(), retiredImages.end(), att) != retiredImages.end()) {
                            touchesRetired = true; break;
                        }
                        auto vit = g_imageViews.find(att);
                        if (vit != g_imageViews.end() &&
                            std::find(retiredImages.begin(), retiredImages.end(), vit->second.image) != retiredImages.end()) {
                            touchesRetired = true; break;
                        }
                    }
                    if (touchesRetired) fit = g_framebuffers.erase(fit);
                    else ++fit;
                }
                for (void* img : retiredImages) {
                    if (img) {
                        g_images.erase(img);
                        for (auto vit = g_imageViews.begin(); vit != g_imageViews.end(); ) {
                            if (vit->second.image == img) vit = g_imageViews.erase(vit);
                            else ++vit;
                        }
                    }
                }
            }
            for (void* img : retiredImages) {
                if (img) {
                    ReconstructionPass::Get().InvalidateCachedVulkanImageViews(img);
                    RenderTargetManager::Get().ForgetVulkanImageLayouts(img);
                }
            }
        }
        void* activeSc = g_activeSwapchain.load(std::memory_order_acquire);
        const bool isActiveSwapchain = (activeSc == swapchain);
        if (isActiveSwapchain) {
            g_activeSwapchain.store(nullptr, std::memory_order_release);
            g_activeImageIndex.store(0, std::memory_order_release);
        }
        if (isActiveSwapchain || noRemainingSwapchains) {
            g_verifiedSceneRenderPass.store(nullptr, std::memory_order_release);
ResetScenePassConfirmation();
            // Preserve device-lifetime offscreen handles across swapchain recreation; only reset
            // frame/pass state when tearing down the active/last swapchain (not retired oldSwapchain).
            ResetAllPassSlots();
            g_diagF1Cap.Reset();
            g_diag2xCap.Reset();
            ResetNativeQuarterFrameState();
        }
        CBR_LOG_INFO("Vulkan swapchain %p destroyed (active=%d); %zu retired image(s) purged.",
                     swapchain, isActiveSwapchain ? 1 : 0, retiredImages.size());
    }
    if (g_Original_vkDestroySwapchainKHR) {
        g_Original_vkDestroySwapchainKHR(device, swapchain, pAllocator);
    }
}

int Hooked_vkGetSwapchainImagesKHR(void* device, void* swapchain, uint32_t* pSwapchainImageCount, void** pSwapchainImages) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkGetSwapchainImagesKHR) {
        return kVkErrorInitializationFailed;
    }
    int result = g_Original_vkGetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);
    if (result == 0 && pSwapchainImages && pSwapchainImageCount && *pSwapchainImageCount > 0) {
        {
            std::lock_guard<std::mutex> lock(g_swapchainMutex);
            auto& imgs = g_swapchainImages[swapchain];
            imgs.clear();
            for (uint32_t i = 0; i < *pSwapchainImageCount; ++i) {
                imgs.push_back(pSwapchainImages[i]);
            }
        }
        {
            VulkanImageMetadata swpMeta{};
            bool havePerSwpMeta = false;
            {
                std::lock_guard<std::mutex> lock(g_swapchainMutex);
                auto metaIt = g_swapchainMeta.find(swapchain);
                if (metaIt != g_swapchainMeta.end()) {
                    swpMeta = metaIt->second;
                    havePerSwpMeta = true;
                }
            }
            if (!havePerSwpMeta) {
                swpMeta.width = g_swapchainWidth.load(std::memory_order_acquire);
                swpMeta.height = g_swapchainHeight.load(std::memory_order_acquire);
                swpMeta.format = g_swapchainFormat.load(std::memory_order_acquire);
                swpMeta.samples = 1u;
                swpMeta.usage = g_swapchainUsage.load(std::memory_order_acquire);
            }
            std::lock_guard<std::mutex> attLock(g_attachmentMutex);
            for (uint32_t i = 0; i < *pSwapchainImageCount; ++i) {
                if (pSwapchainImages[i]) {
                    g_images[pSwapchainImages[i]] = swpMeta;
                }
            }
        }
        CBR_LOG_INFO("vkGetSwapchainImagesKHR: %u swapchain image(s) captured for swapchain %p (device %p).",
                     *pSwapchainImageCount, swapchain, device);
    }
    return result;
}

int Hooked_vkAcquireNextImageKHR(void* device, void* swapchain, uint64_t timeout, void* semaphore, void* fence, uint32_t* pImageIndex) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkAcquireNextImageKHR) {
        return kVkErrorInitializationFailed;
    }
    int result = g_Original_vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
    if (result == 0 && pImageIndex) {
        g_activeSwapchain.store(swapchain);
        g_activeImageIndex.store(*pImageIndex);
    }
    return result;
}

int Hooked_vkAcquireNextImage2KHR(void* device, const MinimalVkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkAcquireNextImage2KHR) {
        return kVkErrorInitializationFailed;
    }
    int result = g_Original_vkAcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);
    if (result == 0 && pImageIndex) {
        constexpr uint32_t kVkStructureTypeAcquireNextImageInfoKHR = 1000060010u;
        if (pAcquireInfo && pAcquireInfo->sType == kVkStructureTypeAcquireNextImageInfoKHR && pAcquireInfo->swapchain) {
            g_activeSwapchain.store(pAcquireInfo->swapchain);
        }
        g_activeImageIndex.store(*pImageIndex);
    }
    return result;
}

int Hooked_vkCreateImage(void* device, const MinimalVkImageCreateInfo* pCreateInfo, const void* pAllocator, void** pImage) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateImage) {
        return kVkErrorInitializationFailed;
    }

    uint32_t sType = 0;
    constexpr uint32_t kVkStructureTypeImageCreateInfo = 14u;
    if (pCreateInfo) {
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
    }

    MinimalVkFullImageCreateInfo augmentedInfo{};
    bool usedAugmented = false;
    bool calledOrig = false;
    int result = -1;

    if (pCreateInfo && sType == kVkStructureTypeImageCreateInfo) {
        std::memcpy(&augmentedInfo, pCreateInfo, sizeof(augmentedInfo));
        constexpr uint32_t kVkImageUsageTransferSrcBit = 0x00000001u;
        constexpr uint32_t kVkImageUsageTransferDstBit = 0x00000002u;
        constexpr uint32_t kVkImageUsageColorAttBit = 0x00000010u;
        constexpr uint32_t kVkImageUsageDepthAttBit = 0x00000020u;
        constexpr uint32_t kVkImageUsageTransientBit = 0x00000040u;

        uint32_t extraUsage = 0u;
        if (augmentedInfo.imageType == 1u && augmentedInfo.tiling == 0u &&
            (augmentedInfo.usage & kVkImageUsageTransientBit) == 0u &&
            augmentedInfo.extent.width >= 64u && augmentedInfo.extent.height >= 64u) {
            if ((augmentedInfo.usage & kVkImageUsageColorAttBit) != 0u) {
                extraUsage |= (kVkImageUsageTransferSrcBit | kVkImageUsageTransferDstBit);
            }
            if ((augmentedInfo.usage & kVkImageUsageDepthAttBit) != 0u) {
                extraUsage |= kVkImageUsageTransferSrcBit;
            }
        }
        // Defect #83: only augment when the format actually supports the
        // requested TRANSFER usage bits (queried, not assumed); otherwise
        // fall through to the untouched create info.
        if ((extraUsage & ~augmentedInfo.usage) != 0u) {
            bool formatSupportsTransfer = false;
            if (void* physDevForFmt = g_activePhysicalDevice.load(std::memory_order_acquire)) {
                struct FmtPropsMin { uint32_t linearTilingFeatures; uint32_t optimalTilingFeatures; uint32_t bufferFeatures; };
                using PFN_GetFormatProps = void (*)(void*, uint32_t, FmtPropsMin*);
                PFN_GetFormatProps pfnFmt = nullptr;
#if defined(_WIN32)
                if (HMODULE vkMod = GetModuleHandleA("vulkan-1.dll")) {
                    pfnFmt = reinterpret_cast<PFN_GetFormatProps>(
                        reinterpret_cast<void*>(GetProcAddress(vkMod, "vkGetPhysicalDeviceFormatProperties")));
                }
#endif
                if (!pfnFmt && g_Original_vkGetInstanceProcAddr) {
                    pfnFmt = reinterpret_cast<PFN_GetFormatProps>(
                        reinterpret_cast<void*>(g_Original_vkGetInstanceProcAddr(nullptr, "vkGetPhysicalDeviceFormatProperties")));
                }
                if (pfnFmt) {
                    FmtPropsMin props{};
                    pfnFmt(physDevForFmt, augmentedInfo.format, &props);
                    constexpr uint32_t kFeatTransferSrc = 0x00004000u; // VK_FORMAT_FEATURE_TRANSFER_SRC_BIT
                    constexpr uint32_t kFeatTransferDst = 0x00008000u; // VK_FORMAT_FEATURE_TRANSFER_DST_BIT
                    uint32_t needed = 0;
                    if ((extraUsage & kVkImageUsageTransferSrcBit) != 0u && (augmentedInfo.usage & kVkImageUsageTransferSrcBit) == 0u) needed |= kFeatTransferSrc;
                    if ((extraUsage & kVkImageUsageTransferDstBit) != 0u && (augmentedInfo.usage & kVkImageUsageTransferDstBit) == 0u) needed |= kFeatTransferDst;
                    formatSupportsTransfer = (needed == 0u) || ((props.optimalTilingFeatures & needed) == needed);
                }
            }
            if (!formatSupportsTransfer) {
                extraUsage = 0u; // fall through to the untouched original create below
            }
        }
        if ((extraUsage & ~augmentedInfo.usage) != 0u) {
            augmentedInfo.usage |= extraUsage;
            usedAugmented = true;
            calledOrig = true;
            result = g_Original_vkCreateImage(
                device,
                reinterpret_cast<const MinimalVkImageCreateInfo*>(&augmentedInfo),
                pAllocator,
                pImage);
            if (result != 0) {
                usedAugmented = false;
                result = g_Original_vkCreateImage(device, pCreateInfo, pAllocator, pImage);
            }
        }
    }

    if (!calledOrig) {
        result = g_Original_vkCreateImage(device, pCreateInfo, pAllocator, pImage);
    }

    if (result == 0 && pImage && *pImage && pCreateInfo && sType == kVkStructureTypeImageCreateInfo) {
        MinimalVkImageCreateInfo info{};
        if (usedAugmented) {
            std::memcpy(&info, &augmentedInfo, sizeof(info));
        } else {
            std::memcpy(&info, pCreateInfo, sizeof(info));
        }
        VulkanImageMetadata meta{};
        meta.width = info.extent.width;
        meta.height = info.extent.height;
        meta.format = info.format;
        meta.samples = info.samples;
        meta.usage = info.usage;
        std::lock_guard<std::mutex> lock(g_attachmentMutex);
        g_images[*pImage] = meta;
    }
    return result;
}

void Hooked_vkDestroyImage(void* device, void* image, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (image) {
        RenderTargetManager::Get().ForgetVulkanImageLayouts(image);
        if (device == RenderTargetManager::Get().GetVulkanDevice()) {
            ReconstructionPass::Get().InvalidateCachedVulkanImageViews(image);
        }
        {
            std::lock_guard<std::mutex> lock(g_attachmentMutex);
            g_images.erase(image);
            for (auto vit = g_imageViews.begin(); vit != g_imageViews.end(); ) {
                if (vit->second.image == image) vit = g_imageViews.erase(vit);
                else ++vit;
            }
        }
        {
            void* pending = g_pendingResolveColorImage.load(std::memory_order_acquire);
            if (pending == image) {
                g_pendingResolveColorImage.compare_exchange_strong(pending, nullptr, std::memory_order_release);
            }
        }
        for (size_t i = 0; i < kMaxTrackedPassSlots; ++i) {
            PassSlot& s = g_passSlots[i];
            if (s.sceneColorImage.load(std::memory_order_acquire) == image) s.sceneColorImage.store(nullptr, std::memory_order_release);
            if (s.sceneDepthImage.load(std::memory_order_acquire) == image) s.sceneDepthImage.store(nullptr, std::memory_order_release);
            if (s.sceneVelocityImage.load(std::memory_order_acquire) == image) s.sceneVelocityImage.store(nullptr, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(g_nativeQuarterMutex);
            if (g_frameVelocity.image == image) {
                g_frameVelocity = {};
            }
            if (g_nativeQuarterFrame.colorImage == image ||
                g_nativeQuarterFrame.depthImage == image ||
                g_nativeQuarterFrame.velocityImage == image) {
                g_nativeQuarterFrame = {};
            }
        }
    }
    if (g_Original_vkDestroyImage) {
        g_Original_vkDestroyImage(device, image, pAllocator);
    }
}

int Hooked_vkCreateImageView(void* device, const MinimalVkImageViewCreateInfo* pCreateInfo, const void* pAllocator, void** pView) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateImageView) {
        return kVkErrorInitializationFailed;
    }
    const int result = g_Original_vkCreateImageView(device, pCreateInfo, pAllocator, pView);
    if (result == 0 && pView && *pView && pCreateInfo) {
        uint32_t sType = 0;
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeImageViewCreateInfo = 15;
        if (sType == kVkStructureTypeImageViewCreateInfo) {
            MinimalVkImageViewCreateInfo info{};
            std::memcpy(&info, pCreateInfo, sizeof(info));
            std::lock_guard<std::mutex> lock(g_attachmentMutex);
            g_imageViews[*pView] = { info.image, info.format, info.subresourceRange.aspectMask };
        }
    }
    return result;
}

void Hooked_vkDestroyImageView(void* device, void* imageView, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (imageView) {
        std::lock_guard<std::mutex> lock(g_attachmentMutex);
        g_imageViews.erase(imageView);
    }
    if (g_Original_vkDestroyImageView) {
        g_Original_vkDestroyImageView(device, imageView, pAllocator);
    }
}

int Hooked_vkCreateFramebuffer(void* device, const MinimalVkFramebufferCreateInfo* pCreateInfo, const void* pAllocator, void** pFramebuffer) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateFramebuffer) {
        return kVkErrorInitializationFailed;
    }
    const int result = g_Original_vkCreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
    if (result == 0 && pFramebuffer && *pFramebuffer && pCreateInfo) {
        uint32_t sType = 0;
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeFramebufferCreateInfo = 37;
        if (sType == kVkStructureTypeFramebufferCreateInfo) {
            MinimalVkFramebufferCreateInfo info{};
            std::memcpy(&info, pCreateInfo, sizeof(info));
            TrackedFramebuffer fb{};
            fb.width = info.width;
            fb.height = info.height;
            if ((info.flags & 0x1u) == 0u && info.attachmentCount > 0 && info.attachmentCount < 32 && info.pAttachments) {
                for (uint32_t i = 0; i < info.attachmentCount; ++i) {
                    void* attView = nullptr;
                    std::memcpy(&attView, &info.pAttachments[i], sizeof(attView));
                    fb.attachments.push_back(attView);
                }
            }
            std::lock_guard<std::mutex> lock(g_attachmentMutex);
            g_framebuffers[*pFramebuffer] = std::move(fb);
        }
    }
    return result;
}

void Hooked_vkDestroyFramebuffer(void* device, void* framebuffer, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (framebuffer) {
        std::lock_guard<std::mutex> lock(g_attachmentMutex);
        g_framebuffers.erase(framebuffer);
    }
    if (g_Original_vkDestroyFramebuffer) {
        g_Original_vkDestroyFramebuffer(device, framebuffer, pAllocator);
    }
}

inline bool IsAcceptedDepthFinalLayout(uint32_t finalLayout) {
    return finalLayout == 1u /* GENERAL */ ||
           finalLayout == 3u /* DEPTH_STENCIL_ATTACHMENT_OPTIMAL */ ||
           finalLayout == 4u /* DEPTH_STENCIL_READ_ONLY_OPTIMAL */ ||
           finalLayout == 5u /* SHADER_READ_ONLY_OPTIMAL */ ||
           finalLayout == 1000117000u /* DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL */ ||
           finalLayout == 1000117001u /* DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL */ ||
           finalLayout == 1000241000u /* DEPTH_ATTACHMENT_OPTIMAL */ ||
           finalLayout == 1000241001u /* DEPTH_READ_ONLY_OPTIMAL */ ||
           finalLayout == 1000314000u /* READ_ONLY_OPTIMAL */ ||
           finalLayout == 1000314001u /* ATTACHMENT_OPTIMAL */;
}

inline bool IsHdrColorFormat(int32_t fmt) {
    return fmt == 97  /* R16G16B16A16_SFLOAT */ ||
           fmt == 122 /* B10G11R11_UFLOAT_PACK32 */ ||
           fmt == 109 /* R32G32B32A32_SFLOAT */;
}

inline void RecordTrackedRenderPass(void* rpHandle, const std::vector<TrackedRenderPassAttachment>& atts) {
    TrackedRenderPass rp{};
    rp.attachments = atts;
    bool hasHdrColor = false;
    bool hasDepth = false;
    bool hasMsaa2x = false;
    bool hasVelocityFmt = false;
    bool depthFinalLayoutValid = false;
    uint32_t colorCount = 0;
    int32_t depthFmt = 0;
    uint32_t depthLayout = 0;
    int32_t firstColorFmt = 0;
    for (const auto& att : rp.attachments) {
        if (RenderTargetManager::IsVulkanDepthFormat(att.format)) {
            hasDepth = true;
            if (att.samples == 2u) {
                hasMsaa2x = true;
            }
            if (depthFmt == 0) {
                depthFmt = att.format;
                depthLayout = att.finalLayout;
            }
            if (IsAcceptedDepthFinalLayout(att.finalLayout)) {
                depthFinalLayoutValid = true;
            }
        } else {
            ++colorCount;
            if (firstColorFmt == 0) {
                firstColorFmt = att.format;
            }
            if (IsHdrColorFormat(att.format)) {
                hasHdrColor = true;
            }
            if (IsVelocityCandidateFormat(att.format)) {
                hasVelocityFmt = true;
            }
            if (att.samples == 2u) {
                hasMsaa2x = true;
            }
        }
    }
    rp.colorCount = colorCount;
    rp.hasHdrColor = hasHdrColor;
    rp.hasDepth = hasDepth;
    rp.hasMsaa2x = hasMsaa2x;
    const uint32_t targetSamples = RenderTargetManager::Get().GetDimensions().msaaSamples;
    const auto config = CBREngine::Get().GetCachedFrameConfig(); // per-frame snapshot, matches dispatch gates
    if (config.forcedSceneRenderPassHandle != 0) {
        rp.isCandidateGeometryPass = (reinterpret_cast<uint64_t>(rpHandle) == config.forcedSceneRenderPassHandle);
    } else {
        rp.isCandidateGeometryPass = hasHdrColor && hasDepth && depthFinalLayoutValid &&
                                     (targetSamples == 1u || hasMsaa2x || hasVelocityFmt || colorCount >= 2u);
    }
    if (rp.isCandidateGeometryPass) {
        for (const auto& att : rp.attachments) {
            if (att.format == 124 || att.format == 126 || att.format == 128 || att.format == 129 || att.format == 130) {
                RenderTargetManager::Get().SetPreferredVulkanDepthFormat(static_cast<uint32_t>(att.format));
                break;
            }
        }
    }
    if (rp.isCandidateGeometryPass || (hasDepth && colorCount > 0)) {
        static std::atomic<uint32_t> s_rpLogCount{ 0 };
        if (s_rpLogCount.fetch_add(1, std::memory_order_relaxed) < 32u) {
            CBR_LOG_INFO("Tracked VkRenderPass %p: candidate=%d hdr=%d depth=%d(fmt=%d,layout=%u) colors=%u(firstFmt=%d) msaa2x=%d vel=%d",
                         rpHandle, rp.isCandidateGeometryPass ? 1 : 0, hasHdrColor ? 1 : 0,
                         hasDepth ? 1 : 0, depthFmt, depthLayout, colorCount, firstColorFmt,
                         hasMsaa2x ? 1 : 0, hasVelocityFmt ? 1 : 0);
        }
    }
    std::lock_guard<std::mutex> lock(g_attachmentMutex);
    g_renderPasses[rpHandle] = std::move(rp);
}

int Hooked_vkCreateRenderPass(void* device, const MinimalVkRenderPassCreateInfo* pCreateInfo, const void* pAllocator, void** pRenderPass) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateRenderPass) {
        return kVkErrorInitializationFailed;
    }
    const int result = g_Original_vkCreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
    if (result == 0 && pRenderPass && *pRenderPass && pCreateInfo) {
        uint32_t sType = 0;
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeRenderPassCreateInfo = 38;
        if (sType == kVkStructureTypeRenderPassCreateInfo) {
            MinimalVkRenderPassCreateInfo info{};
            std::memcpy(&info, pCreateInfo, sizeof(info));
            if (info.attachmentCount < 64 && (!info.attachmentCount || info.pAttachments)) {
                std::vector<TrackedRenderPassAttachment> atts;
                atts.reserve(info.attachmentCount);
                for (uint32_t i = 0; i < info.attachmentCount; ++i) {
                    MinimalVkAttachmentDescription desc{};
                    std::memcpy(&desc, &info.pAttachments[i], sizeof(desc));
                    atts.push_back({ desc.format, desc.samples, desc.finalLayout, desc.loadOp, desc.initialLayout });
                }
                RecordTrackedRenderPass(*pRenderPass, atts);
            }
        }
    }
    return result;
}

template <typename Fn>
inline int HandleCreateRenderPass2(Fn origFn, void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass) {
    if (!origFn) {
        return kVkErrorInitializationFailed;
    }
    const int result = origFn(device, pCreateInfo, pAllocator, pRenderPass);
    if (result == 0 && pRenderPass && *pRenderPass && pCreateInfo) {
        uint32_t sType = 0;
        std::memcpy(&sType, pCreateInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeRenderPassCreateInfo2 = 1000109004;
        if (sType == kVkStructureTypeRenderPassCreateInfo2) {
            MinimalVkRenderPassCreateInfo2 info{};
            std::memcpy(&info, pCreateInfo, sizeof(info));
            if (info.attachmentCount < 64 && (!info.attachmentCount || info.pAttachments)) {
                std::vector<TrackedRenderPassAttachment> atts;
                atts.reserve(info.attachmentCount);
                for (uint32_t i = 0; i < info.attachmentCount; ++i) {
                    MinimalVkAttachmentDescription2 desc{};
                    std::memcpy(&desc, &info.pAttachments[i], sizeof(desc));
                    atts.push_back({ desc.format, desc.samples, desc.finalLayout, desc.loadOp, desc.initialLayout });
                }
                RecordTrackedRenderPass(*pRenderPass, atts);
            }
        }
    }
    return result;
}

int Hooked_vkCreateRenderPass2(void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    return HandleCreateRenderPass2(g_Original_vkCreateRenderPass2, device, pCreateInfo, pAllocator, pRenderPass);
}

int Hooked_vkCreateRenderPass2KHR(void* device, const void* pCreateInfo, const void* pAllocator, void** pRenderPass) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    return HandleCreateRenderPass2(g_Original_vkCreateRenderPass2KHR, device, pCreateInfo, pAllocator, pRenderPass);
}

void Hooked_vkDestroyRenderPass(void* device, void* renderPass, const void* pAllocator) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (renderPass) {
        if (g_verifiedSceneRenderPass.load(std::memory_order_acquire) == renderPass) {
            g_verifiedSceneRenderPass.store(nullptr, std::memory_order_release);
            ResetScenePassConfirmation();
        }
        if (g_candidateSceneRenderPass.load(std::memory_order_acquire) == renderPass) {
            ResetScenePassConfirmation();
        }
        std::lock_guard<std::mutex> lock(g_attachmentMutex);
        g_renderPasses.erase(renderPass);
    }
    if (g_Original_vkDestroyRenderPass) {
        g_Original_vkDestroyRenderPass(device, renderPass, pAllocator);
    }
}

inline void CapturePhysicalDeviceIfUnset(void* physDev) {
    if (!physDev) return;
    void* expected = nullptr;
    if (g_activePhysicalDevice.compare_exchange_strong(expected, physDev)) {
        CBR_LOG_INFO("Late Vulkan physical device captured: %p (Item H-06)", physDev);
    }
}

int Hooked_vkEnumeratePhysicalDevices(void* instance, uint32_t* pPhysicalDeviceCount, void** pPhysicalDevices) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkEnumeratePhysicalDevices) {
        return kVkErrorInitializationFailed;
    }
    const int result = g_Original_vkEnumeratePhysicalDevices(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if ((result == 0 || result == 5 /* VK_INCOMPLETE */) &&
        pPhysicalDeviceCount && *pPhysicalDeviceCount > 0 && pPhysicalDevices &&
        g_activePhysicalDevice.load() == nullptr) {
        void* chosen = pPhysicalDevices[0];
        if (*pPhysicalDeviceCount > 1) {
            PFN_vkGetPhysicalDeviceProperties pfnGetProps = g_Original_vkGetPhysicalDeviceProperties;
            if (!pfnGetProps) {
                if (instance && g_Original_vkGetInstanceProcAddr) {
                    pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                        g_Original_vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
                }
#if defined(_WIN32)
                if (!pfnGetProps) {
                    HMODULE mod = GetModuleHandleA("vulkan-1.dll");
                    if (mod) {
                        pfnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                            reinterpret_cast<void*>(GetProcAddress(mod, "vkGetPhysicalDeviceProperties")));
                    }
                }
#endif
                if (pfnGetProps) {
                    g_Original_vkGetPhysicalDeviceProperties = pfnGetProps;
                }
            }
            if (pfnGetProps) {
                for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i) {
                    if (!pPhysicalDevices[i]) continue;
                    uint32_t propsHeader[256]{};
                    pfnGetProps(pPhysicalDevices[i], propsHeader);
                    if (propsHeader[4] == 2u /* VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU */) {
                        chosen = pPhysicalDevices[i];
                        break;
                    }
                }
            }
        }
        CapturePhysicalDeviceIfUnset(chosen);
    }
    return result;
}

void Hooked_vkGetPhysicalDeviceProperties(void* physicalDevice, void* pProperties) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    CapturePhysicalDeviceIfUnset(physicalDevice);
    if (g_Original_vkGetPhysicalDeviceProperties) {
        g_Original_vkGetPhysicalDeviceProperties(physicalDevice, pProperties);
    }
}

void Hooked_vkGetPhysicalDeviceMemoryProperties(void* physicalDevice, void* pMemoryProperties) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    CapturePhysicalDeviceIfUnset(physicalDevice);
    if (g_Original_vkGetPhysicalDeviceMemoryProperties) {
        g_Original_vkGetPhysicalDeviceMemoryProperties(physicalDevice, pMemoryProperties);
    }
}

inline uint32_t SafeViewportExtentU32(float val) {
    if (!std::isfinite(val)) return 0u;
    const float absVal = std::fabs(val);
    if (absVal >= static_cast<float>(0x7FFFFFFFu)) return 0u;
    return static_cast<uint32_t>(absVal);
}

inline float ComputeStrategyJitterOrSampleLoc(void* commandBuffer, uint32_t fbSamples = 0u) {
    const auto config = CBREngine::Get().GetCachedFrameConfig();
    const uint32_t currentFrame = CBREngine::Get().GetCurrentFrameIndex();
    const bool extActive = g_extSampleLocationsActive.load(std::memory_order_acquire);
    const bool useStrategyB = (config.samplingStrategy == SamplingStrategy::StrategyB) && extActive;

    if (config.samplingStrategy == SamplingStrategy::StrategyB && !extActive) {
        static std::atomic<bool> s_warnedExtFallback{ false };
        if (!s_warnedExtFallback.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_WARN("SamplingStrategy=StrategyB requested, but VK_EXT_sample_locations is not enabled on this Vulkan device; falling back to Strategy A (0.5px checkerboard viewport jitter).");
        }
        ReconstructionPass::Get().SetForceStrategyA(true);
    }

    if (!useStrategyB) {
        if (config.jitterDirection != 0) {
            PatternScanner::UpdateCameraJitter(currentFrame, true);
        }
        if (config.jitterDirection != 0 && PatternScanner::GetCameraProjectionMatrix() == nullptr) {
            return JitterManager::Get().GetQuarterViewportShiftX(currentFrame);
        }
    } else if (g_Original_vkCmdSetSampleLocationsEXT && fbSamples == 2u) {
        // P1-07: sample locations are only valid on a 2x MSAA framebuffer
        // (and require the dynamic state); never issue them blindly.
        MinimalVkSampleLocationsInfoEXT sampleInfo{};
        MinimalVkSampleLocationEXT sampleLocs[2]{};
        ConfigureCheckerboardSampleLocations(currentFrame, sampleInfo, sampleLocs);
        g_Original_vkCmdSetSampleLocationsEXT(commandBuffer, &sampleInfo);
    }
    return 0.0f;
}

inline MinimalVkViewport BuildQuarterViewport(const MinimalVkViewport& orig, const TargetDimensions& dims, float shiftX) {
    MinimalVkViewport redirected = orig;
    redirected.width = static_cast<float>(dims.quarterWidth);
    if (orig.height < 0.0f) {
        // Preserve VK_KHR_maintenance1 negative-height Y-flip while targeting top-left [0..quarterHeight)
        const float topEdge = orig.y + orig.height;
        redirected.y = topEdge + static_cast<float>(dims.quarterHeight);
        redirected.height = -static_cast<float>(dims.quarterHeight);
    } else {
        redirected.height = static_cast<float>(dims.quarterHeight);
    }
    redirected.x += shiftX;
    return redirected;
}

inline void ApplyAnySetViewport(void* commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const MinimalVkViewport* pViewports) {
    if (g_Original_vkCmdSetViewport) {
        g_Original_vkCmdSetViewport(commandBuffer, firstViewport, viewportCount, pViewports);
    } else if (firstViewport == 0u) {
        if (g_Original_vkCmdSetViewportWithCount) {
            g_Original_vkCmdSetViewportWithCount(commandBuffer, viewportCount, pViewports);
        } else if (g_Original_vkCmdSetViewportWithCountEXT) {
            g_Original_vkCmdSetViewportWithCountEXT(commandBuffer, viewportCount, pViewports);
        }
    }
}

inline void ApplyAnySetScissor(void* commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const MinimalVkRect2D* pScissors) {
    if (g_Original_vkCmdSetScissor) {
        g_Original_vkCmdSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
    } else if (firstScissor == 0u) {
        if (g_Original_vkCmdSetScissorWithCount) {
            g_Original_vkCmdSetScissorWithCount(commandBuffer, scissorCount, pScissors);
        } else if (g_Original_vkCmdSetScissorWithCountEXT) {
            g_Original_vkCmdSetScissorWithCountEXT(commandBuffer, scissorCount, pScissors);
        }
    }
}

template <typename OrigFn>
inline void HandleSetViewportCommon(void* commandBuffer, uint32_t firstViewport, uint32_t viewportCount,
                                    const MinimalVkViewport* pViewports, OrigFn&& callOrig) {
    // Secondary-contents passes: the primary CB may only record ExecuteCommands
    // between Begin/EndRenderPass; rewriting the viewport here is a VUID.
    if (const PassSlot* activeSlot = FindPassSlot(commandBuffer)) {
        if (activeSlot->activeContents.load(std::memory_order_acquire) == 2u) {
            callOrig(viewportCount, pViewports);
            return;
        }
    }
    if (!pViewports || viewportCount == 0 || !CBREngine::Get().IsEnabled()) {
        callOrig(viewportCount, pViewports);
        return;
    }

    const auto dims = RenderTargetManager::Get().GetDimensions();
    const uint32_t vpW = SafeViewportExtentU32(pViewports[0].width);
    const uint32_t vpH = SafeViewportExtentU32(pViewports[0].height);
    const bool isFullTarget = RenderTargetManager::Get().IsTargetInterceptCandidate(vpW, vpH, 0);
    const bool isQuarterExtent = (dims.msaaSamples == 2u && vpW == dims.quarterWidth && vpH == dims.quarterHeight);

    if (firstViewport == 0u && viewportCount == 1 && isFullTarget && CanDownscaleCommandBuffer(commandBuffer)) {
        CBREngine::Get().MarkCandidatePassActive(commandBuffer);
        PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
        if (slot) {
            slot->viewportDownscaled.store(true, std::memory_order_release);
            slot->savedViewport = pViewports[0];
            slot->hasSavedViewport.store(true, std::memory_order_release);
        }
        const float shiftX = ComputeStrategyJitterOrSampleLoc(commandBuffer, slot ? slot->fbSamples.load(std::memory_order_acquire) : 0u);
        MinimalVkViewport redirected = BuildQuarterViewport(pViewports[0], dims, shiftX);
        callOrig(1u, &redirected);
        return;
    }

    if (firstViewport == 0u && viewportCount == 1 && isQuarterExtent) {
        PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
        if (slot) {
            slot->savedViewport = pViewports[0];
            slot->hasSavedViewport.store(true, std::memory_order_release);
            const bool canShift = slot->nativeQuarterJitterCandidate.load(std::memory_order_acquire) &&
                                  !CBREngine::Get().HasDispatchedThisFrame();
            const uint32_t vpFrame = CBREngine::Get().GetCurrentFrameIndex();
            if (canShift) {
                CBREngine::Get().MarkCandidatePassActive(commandBuffer);
                const float shiftX = ComputeStrategyJitterOrSampleLoc(commandBuffer, slot ? slot->fbSamples.load(std::memory_order_acquire) : 0u);
                MinimalVkViewport shifted = BuildQuarterViewport(pViewports[0], dims, shiftX);
                slot->nativeQuarterShifted.store(true, std::memory_order_release);
                if (!g_diag2xCap.done.load(std::memory_order_relaxed)) {
                    uint32_t d2Seq = 0;
                    if (TryReserveDiag2xLine(vpFrame, d2Seq)) {
                        CBR_LOG_INFO("[DIAG-2X] #%03u VP_SHIFT: f=%u cmd=%p sec=%d rp=%p vp=(%.2f,%.2f,%.0fx%.0f)->shift=%.2f",
                                     d2Seq, vpFrame, commandBuffer,
                                     slot->isSecondaryCmdBuffer.load(std::memory_order_relaxed) ? 1 : 0,
                                     slot->activeRenderPass.load(std::memory_order_relaxed),
                                     pViewports[0].x, pViewports[0].y, pViewports[0].width, pViewports[0].height,
                                     shifted.x);
                    }
                }
                callOrig(1u, &shifted);
                return;
            }
            if (!g_diag2xCap.done.load(std::memory_order_relaxed)) {
                uint32_t d2Seq = 0;
                if (TryReserveDiag2xLine(vpFrame, d2Seq)) {
                    CBR_LOG_INFO("[DIAG-2X] #%03u VP_RAW: f=%u cmd=%p sec=%d cand=%d rp=%p vp=(%.2f,%.2f,%.0fx%.0f)",
                                 d2Seq, vpFrame, commandBuffer,
                                 slot->isSecondaryCmdBuffer.load(std::memory_order_relaxed) ? 1 : 0,
                                 slot->nativeQuarterJitterCandidate.load(std::memory_order_relaxed) ? 1 : 0,
                                 slot->activeRenderPass.load(std::memory_order_relaxed),
                                 pViewports[0].x, pViewports[0].y, pViewports[0].width, pViewports[0].height);
                }
            }
        }
    }

    if (firstViewport == 0u && viewportCount == 1 && isFullTarget) {
        PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
        if (slot) {
            slot->savedViewport = pViewports[0];
            slot->hasSavedViewport.store(true, std::memory_order_release);
        }
    } else if (firstViewport == 0u) {
        PassSlot* slot = FindPassSlot(commandBuffer);
        if (slot && !slot->isCandidateActive.load(std::memory_order_acquire)) {
            slot->hasSavedViewport.store(false, std::memory_order_release);
        }
    }

    callOrig(viewportCount, pViewports);
}

template <typename OrigFn>
inline void HandleSetScissorCommon(void* commandBuffer, uint32_t firstScissor, uint32_t scissorCount,
                                   const MinimalVkRect2D* pScissors, OrigFn&& callOrig) {
    // Secondary-contents passes: primary-CB scissor rewrites are VUIDs here
    // (see HandleSetViewportCommon).
    if (const PassSlot* activeSlot = FindPassSlot(commandBuffer)) {
        if (activeSlot->activeContents.load(std::memory_order_acquire) == 2u) {
            callOrig(scissorCount, pScissors);
            return;
        }
    }
    if (!pScissors || scissorCount == 0 || !CBREngine::Get().IsEnabled()) {
        callOrig(scissorCount, pScissors);
        return;
    }

    const auto dims = RenderTargetManager::Get().GetDimensions();
    const bool isFullTarget = RenderTargetManager::Get().IsTargetInterceptCandidate(
        pScissors[0].extent.width, pScissors[0].extent.height, 0);

    if (firstScissor == 0u && scissorCount == 1 && isFullTarget && CanDownscaleCommandBuffer(commandBuffer)) {
        PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
        if (slot) {
            slot->savedScissor = pScissors[0];
            slot->hasSavedScissor.store(true, std::memory_order_release);
        }
        MinimalVkRect2D redirected = pScissors[0];
        redirected.extent.width = dims.quarterWidth;
        redirected.extent.height = dims.quarterHeight;
        callOrig(1u, &redirected);
        return;
    }

    if (firstScissor == 0u && scissorCount == 1 && isFullTarget) {
        PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
        if (slot) {
            slot->savedScissor = pScissors[0];
            slot->hasSavedScissor.store(true, std::memory_order_release);
        }
    } else if (firstScissor == 0u) {
        PassSlot* slot = FindPassSlot(commandBuffer);
        if (slot && !slot->isCandidateActive.load(std::memory_order_acquire)) {
            slot->hasSavedScissor.store(false, std::memory_order_release);
        }
    }

    callOrig(scissorCount, pScissors);
}

void Hooked_vkCmdSetViewport(void* commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const MinimalVkViewport* pViewports) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetViewport) return;
    HandleSetViewportCommon(commandBuffer, firstViewport, viewportCount, pViewports,
        [&](uint32_t cnt, const MinimalVkViewport* vps) {
            g_Original_vkCmdSetViewport(commandBuffer, firstViewport, cnt, vps);
        });
}

void Hooked_vkCmdSetViewportWithCount(void* commandBuffer, uint32_t viewportCount, const MinimalVkViewport* pViewports) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetViewportWithCount) return;
    HandleSetViewportCommon(commandBuffer, 0u, viewportCount, pViewports,
        [&](uint32_t cnt, const MinimalVkViewport* vps) {
            g_Original_vkCmdSetViewportWithCount(commandBuffer, cnt, vps);
        });
}

void Hooked_vkCmdSetViewportWithCountEXT(void* commandBuffer, uint32_t viewportCount, const MinimalVkViewport* pViewports) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetViewportWithCountEXT) return;
    HandleSetViewportCommon(commandBuffer, 0u, viewportCount, pViewports,
        [&](uint32_t cnt, const MinimalVkViewport* vps) {
            g_Original_vkCmdSetViewportWithCountEXT(commandBuffer, cnt, vps);
        });
}

void Hooked_vkCmdSetScissor(void* commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const MinimalVkRect2D* pScissors) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetScissor) return;
    HandleSetScissorCommon(commandBuffer, firstScissor, scissorCount, pScissors,
        [&](uint32_t cnt, const MinimalVkRect2D* scs) {
            g_Original_vkCmdSetScissor(commandBuffer, firstScissor, cnt, scs);
        });
}

void Hooked_vkCmdSetScissorWithCount(void* commandBuffer, uint32_t scissorCount, const MinimalVkRect2D* pScissors) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetScissorWithCount) return;
    HandleSetScissorCommon(commandBuffer, 0u, scissorCount, pScissors,
        [&](uint32_t cnt, const MinimalVkRect2D* scs) {
            g_Original_vkCmdSetScissorWithCount(commandBuffer, cnt, scs);
        });
}

void Hooked_vkCmdSetScissorWithCountEXT(void* commandBuffer, uint32_t scissorCount, const MinimalVkRect2D* pScissors) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetScissorWithCountEXT) return;
    HandleSetScissorCommon(commandBuffer, 0u, scissorCount, pScissors,
        [&](uint32_t cnt, const MinimalVkRect2D* scs) {
            g_Original_vkCmdSetScissorWithCountEXT(commandBuffer, cnt, scs);
        });
}

struct BeginPassQualifyResult {
    PassSlot*         slot{ nullptr };
    bool              passCandidate{ false };
    bool              downscaleConfirmed{ false };
    bool              nativeQuarter2xShift{ false };
    bool              restoreViewport{ false };
    bool              restoreScissor{ false };
    MinimalVkViewport restoredVp{};
    MinimalVkRect2D   restoredSc{};
};

inline bool PrepareAndCopyQuarterInputs(void* commandBuffer,
                                         void* gameColorImage, uint32_t colorAspect, uint32_t colorFinalLayout,
                                         void* gameDepthImage, uint32_t depthAspect, uint32_t depthFinalLayout,
                                         void* gameVelocityImage, uint32_t velocityAspect, uint32_t velocityFinalLayout,
                                         bool& outCopiedColor, bool& outCopiedDepth) {
    outCopiedColor = false;
    outCopiedDepth = false;

    auto& rtm = RenderTargetManager::Get();
    if (!rtm.AreVulkanResourcesCreated()) {
        return false;
    }

    // Recreate quarterDepth BEFORE recording any barriers or copies into commandBuffer if scene depth format differs (F-01)
    if (gameDepthImage) {
        const VulkanImageMetadata depthMetaPre = LookupImageMetadata(gameDepthImage);
        const auto& curRes = rtm.GetVulkanResources();
        if ((depthMetaPre.format == 124u || depthMetaPre.format == 126u || depthMetaPre.format == 128u ||
             depthMetaPre.format == 129u || depthMetaPre.format == 130u) &&
            curRes.quarterDepth.format != 0u &&
            depthMetaPre.format != curRes.quarterDepth.format) {
            // Defect #66: never destroy/recreate resources mid-recording.
            // Defer to the next vkBeginCommandBuffer (see consumer there);
            // this frame fails open (no barriers/copies recorded yet).
            g_pendingDepthFormat.store(depthMetaPre.format, std::memory_order_release);
            g_pendingDepthRecreate.store(true, std::memory_order_release);
            CBR_LOG_INFO("Depth format mismatch (scene=%u vs quarterDepth=%u); deferring Vulkan resource recreation to next BeginCommandBuffer (F-01).",
                         depthMetaPre.format, curRes.quarterDepth.format);
            return false;
        }
    }

    // Transition newly created images out of UNDEFINED and clear history buffers to zero before first copy/dispatch (Item C-03)
    ReconstructionPass::Get().EnsureInitialLayoutsTransitioned(commandBuffer);

    const auto& res = rtm.GetVulkanResources();
    const auto dims = rtm.GetDimensions();

    if (gameColorImage) {
        const VulkanImageMetadata colorMeta = LookupImageMetadata(gameColorImage);
        if (rtm.CanCopyToQuarterColor(colorMeta)) {
            if (dims.msaaSamples == 1u && colorMeta.format != 0u && colorMeta.format != 97u) {
                // 1x APU mode: hardware blit converts B10G11R11 / R32G32B32A32 -> R16G16B16A16_SFLOAT (C-06).
                ReconstructionPass::BlitToImage(
                    commandBuffer,
                    gameColorImage, res.quarterColor.image,
                    dims.quarterWidth, dims.quarterHeight,
                    dims.quarterWidth, dims.quarterHeight,
                    5 /* SHADER_READ_ONLY_OPTIMAL */,
                    colorFinalLayout,
                    rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.quarterColor.image),
                    0 /* VK_FILTER_NEAREST */
                );
            } else {
                ReconstructionPass::CopyImageRegion(
                    commandBuffer,
                    gameColorImage, res.quarterColor.image,
                    0, 0, 0, 0,
                    dims.quarterWidth, dims.quarterHeight,
                    colorAspect,
                    colorFinalLayout,
                    rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.quarterColor.image),
                    colorFinalLayout,
                    5 /* SHADER_READ_ONLY_OPTIMAL */,
                    res.quarterColor.aspectMask
                );
            }
            outCopiedColor = true;
        } else {
            static std::atomic<bool> s_warnedColorCopy{ false };
            if (!s_warnedColorCopy.exchange(true)) {
                CBR_LOG_WARN("vkCmdCopyImage skipped for scene color (%ux%u, samples=%u, fmt=%u, usage=0x%X): incompatible with quarterColor (%ux%u, samples=%u).",
                             colorMeta.width, colorMeta.height, colorMeta.samples, colorMeta.format, colorMeta.usage,
                             dims.quarterWidth, dims.quarterHeight, dims.msaaSamples);
            }
        }
    }

    if (gameDepthImage) {
        const VulkanImageMetadata depthMeta = LookupImageMetadata(gameDepthImage);
        if (rtm.CanCopyToQuarterDepth(depthMeta)) {
            const uint32_t srcDepthCopyAspect = (depthAspect & 2u) ? 2u : depthAspect;
            const uint32_t dstDepthCopyAspect = (res.quarterDepth.aspectMask & 2u) ? 2u : res.quarterDepth.aspectMask;
            const uint32_t srcDepthBarrierAspect = RenderTargetManager::GetBarrierDepthAspect(depthMeta.format, depthAspect);
            ReconstructionPass::CopyImageRegion(
                commandBuffer,
                gameDepthImage, res.quarterDepth.image,
                0, 0, 0, 0,
                dims.quarterWidth, dims.quarterHeight,
                srcDepthCopyAspect,
                depthFinalLayout,
                rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.quarterDepth.image),
                depthFinalLayout,
                5 /* SHADER_READ_ONLY_OPTIMAL */,
                dstDepthCopyAspect,
                srcDepthBarrierAspect,
                res.quarterDepth.barrierAspectMask
            );
            outCopiedDepth = true;
        } else {
            static std::atomic<bool> s_warnedDepthCopy{ false };
            if (!s_warnedDepthCopy.exchange(true)) {
                CBR_LOG_WARN("vkCmdCopyImage skipped for scene depth (fmt=%u, samples=%u, usage=0x%X): incompatible with quarterDepth (fmt=%u, samples=%u).",
                             depthMeta.format, depthMeta.samples, depthMeta.usage, res.quarterDepth.format, dims.msaaSamples);
            }
        }
    }

    if (gameVelocityImage) {
        const VulkanImageMetadata velMeta = LookupImageMetadata(gameVelocityImage);
        if (rtm.CanCopyToVelocity(velMeta)) {
            if (velMeta.format != 0u && velMeta.format != 83u) {
                ReconstructionPass::BlitToImage(
                    commandBuffer,
                    gameVelocityImage, res.velocity.image,
                    dims.quarterWidth, dims.quarterHeight,
                    dims.quarterWidth, dims.quarterHeight,
                    5 /* SHADER_READ_ONLY_OPTIMAL */,
                    velocityFinalLayout,
                    rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.velocity.image),
                    0 /* VK_FILTER_NEAREST */
                );
            } else {
                ReconstructionPass::CopyImageRegion(
                    commandBuffer,
                    gameVelocityImage, res.velocity.image,
                    0, 0, 0, 0,
                    dims.quarterWidth, dims.quarterHeight,
                    velocityAspect,
                    velocityFinalLayout,
                    rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.velocity.image),
                    velocityFinalLayout,
                    5 /* SHADER_READ_ONLY_OPTIMAL */,
                    res.velocity.aspectMask
                );
            }
        } else if (rtm.CanResolveToVelocity(velMeta)) {
            ReconstructionPass::ResolveImageRegion(
                commandBuffer,
                gameVelocityImage, res.velocity.image,
                0, 0, 0, 0,
                dims.quarterWidth, dims.quarterHeight,
                velocityAspect,
                velocityFinalLayout,
                rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, res.velocity.image),
                velocityFinalLayout,
                5 /* SHADER_READ_ONLY_OPTIMAL */,
                res.velocity.aspectMask
            );
        } else {
            static std::atomic<bool> s_warnedVelCopy{ false };
            if (!s_warnedVelCopy.exchange(true)) {
                CBR_LOG_WARN("vkCmdCopyImage/Resolve skipped for scene velocity (%ux%u, fmt=%u, samples=%u, usage=0x%X): incompatible with 1x R16G16F velocity buffer.",
                             velMeta.width, velMeta.height, velMeta.format, velMeta.samples, velMeta.usage);
            }
        }
    }

    return outCopiedColor && outCopiedDepth;
}

static std::atomic<uint32_t> g_hudDrawnFrame{ ~0u };

inline void TryDrawStandaloneHudOnSwapchain(void* commandBuffer,
                                            const ResolvedSceneAttachments& resolved,
                                            uint32_t w,
                                            uint32_t h) {
    if (!commandBuffer || !resolved.colorIsSwapchain || !resolved.colorImage ||
        !UIOverlay::Get().IsVisible() || !ReconstructionPass::Get().IsHudReady()) {
        return;
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (w != dims.fullWidth || h != dims.fullHeight) {
        return;
    }
    // Preserve already-rendered scene (LoadOp=LOAD or HUD depth pass) and valid initial layout
    if (resolved.colorInitialLayout == 0u || (resolved.colorLoadOp != 0u && resolved.depthImage == nullptr)) {
        return;
    }
    const uint32_t swpUsage = g_swapchainUsage.load(std::memory_order_acquire);
    if ((swpUsage & 0x00000003u /* TRANSFER_SRC | TRANSFER_DST */) != 0x00000003u) {
        return;
    }
    const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
    if (g_hudDrawnFrame.exchange(curFrame, std::memory_order_acq_rel) == curFrame) {
        return;
    }
    const bool isSrgbSwp = IsSrgbSwapchainFormat(g_swapchainFormat.load(std::memory_order_acquire));
    if (!ReconstructionPass::Get().ExecuteHudOverlayOnSwapchain(
            commandBuffer, curFrame, resolved.colorImage, resolved.colorInitialLayout, w, h, isSrgbSwp)) {
        uint32_t expected = curFrame;
        g_hudDrawnFrame.compare_exchange_strong(expected, ~0u, std::memory_order_release);
    }
}

inline void TryConsumeNativeQuarterComposite(void* commandBuffer,
                                             const ResolvedSceneAttachments& resolved,
                                             uint32_t w,
                                             uint32_t h) {
    if (!commandBuffer || !resolved.colorIsSwapchain || !resolved.colorImage) {
        return;
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (w != dims.fullWidth || h != dims.fullHeight || dims.quarterWidth == 0u || dims.quarterHeight == 0u) {
        return;
    }
    if (CBREngine::Get().HasDispatchedThisFrame()) {
        return;
    }
    // Only trigger on a swapchain pass that preserves the already-rendered world image (LoadOp=LOAD or HUD depth pass)
    if (resolved.colorInitialLayout == 0u || (resolved.colorLoadOp != 0u && resolved.depthImage == nullptr)) {
        return;
    }

    const uint32_t swpUsage = g_swapchainUsage.load(std::memory_order_acquire);
    if (swpUsage == 0u || (swpUsage & 0x00000002u /* TRANSFER_DST_BIT */) == 0u) {
        return;
    }

    auto& rtm = RenderTargetManager::Get();
    if (!rtm.AreVulkanResourcesCreated()) {
        return;
    }

    const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
    NativeQuarterFrameState snap{};
    {
        std::lock_guard<std::mutex> lock(g_nativeQuarterMutex);
        if (!g_nativeQuarterFrame.hasScenePass || g_nativeQuarterFrame.consumed ||
            g_nativeQuarterFrame.frameIndex != curFrame ||
            !g_nativeQuarterFrame.colorImage || !g_nativeQuarterFrame.depthImage) {
            return;
        }
        if (dims.msaaSamples == 2u) {
            if (!ReconstructionPass::Get().AreDescriptorsBound() ||
                !ReconstructionPass::Get().ArePresentDescriptorsBound()) {
                return;
            }
        } else if (dims.msaaSamples != 1u || !ReconstructionPass::Get().ArePresentDescriptorsBound()) {
            return;
        }
        g_nativeQuarterFrame.consumed = true;
        snap = g_nativeQuarterFrame;
    }

    auto rollbackConsumed = [&]() {
        std::lock_guard<std::mutex> lock(g_nativeQuarterMutex);
        if (g_nativeQuarterFrame.frameIndex == snap.frameIndex) {
            g_nativeQuarterFrame.consumed = false;
        }
    };

    try {
        const auto colorMeta = LookupImageMetadata(snap.colorImage);
        if (!rtm.CanCopyToQuarterColor(colorMeta)) {
            rollbackConsumed();
            if (dims.msaaSamples == 2u && colorMeta.samples == 1u) {
                static std::atomic<bool> s_warnedNative1xWith2xConfig{ false };
                if (!s_warnedNative1xWith2xConfig.exchange(true)) {
                    CBR_LOG_WARN("MsaaSamples=2 configured, but Host rendered 960x540 at 1x MSAA. Enable 2x MSAA in host settings for true 2x diagonal checkerboard, or set MsaaSamples=1.");
                }
            }
            return;
        }

        const auto& res = rtm.GetVulkanResources();
        if (!res.presentOut.image) {
            rollbackConsumed();
            return;
        }

        const auto cfg = CBREngine::Get().GetCachedFrameConfig(); // per-frame snapshot, matches dispatch gates
        const bool hasGuide = !cfg.skipStage2Guide &&
                              ((swpUsage & 0x00000001u /* TRANSFER_SRC_BIT */) != 0u) &&
                              (res.swapchainGuide.image != nullptr);
        const uint32_t swpColorSpace = g_swapchainColorSpace.load(std::memory_order_acquire);
        if (swpColorSpace != 0u /* VK_COLOR_SPACE_SRGB_NONLINEAR_KHR */) {
            rollbackConsumed();
            return;
        }
        const uint32_t swpFmt = g_swapchainFormat.load(std::memory_order_acquire);
        const bool encodeSrgb = !IsSrgbSwapchainFormat(swpFmt);

        if (dims.msaaSamples == 2u) {
            const auto depthMeta = LookupImageMetadata(snap.depthImage);
            if (!rtm.CanCopyToQuarterDepth(depthMeta)) {
                rollbackConsumed();
                return;
            }
            void* velImg = snap.velocityImage;
            uint32_t velAsp = snap.velocityAspect;
            uint32_t velLay = snap.velocityFinalLayout;
            uint32_t velFmt = 0u;
            uint32_t velSamples = 0u;
            bool velResolve = false;
            bool velBlit = false;
            bool zeroCopyVelEligible = false;
            constexpr uint32_t kVkImageUsageSampledBit = 0x00000004u;
            if (velImg) {
                const auto velMeta = LookupImageMetadata(velImg);
                velFmt = velMeta.format;
                velSamples = velMeta.samples;
                const bool isFloatNormVelFmt = IsVelocityCandidateFormat(static_cast<int32_t>(velFmt)) &&
                                               velFmt != 82u /* R16G16_SINT */ &&
                                               velFmt != 102u /* R32G32_SINT */;
                if (velSamples == dims.msaaSamples &&
                    (velMeta.usage & kVkImageUsageSampledBit) != 0u &&
                    isFloatNormVelFmt &&
                    velMeta.width >= dims.quarterWidth && velMeta.height >= dims.quarterHeight &&
                    velLay != 0u) {
                    zeroCopyVelEligible = true;
                } else if (rtm.CanCopyToVelocity(velMeta) && (velSamples == dims.msaaSamples || velSamples == 1u)) {
                    // H-07: MSAA RG16F velocity takes the resolve/copy path; blit is
                    // only valid for single-sample foreign-format sources.
                    velResolve = (velSamples == 2u && velFmt == 83u);
                    velBlit = (velFmt != 0u && velFmt != 83u && velSamples == 1u);
                } else {
                    velImg = nullptr;
                }
            }
            if (!CBREngine::Get().TryClaimFrameDispatch()) {
                return;
            }
            const uint32_t gameDepthBarrierAspect = RenderTargetManager::GetBarrierDepthAspect(depthMeta.format, snap.depthAspect);
            const uint32_t zcColorFmt = colorMeta.format != 0u ? colorMeta.format : snap.colorFormat;
            const uint32_t zcDepthFmt = depthMeta.format != 0u ? depthMeta.format : snap.depthFormat;
            const bool zeroCopyEligible =
                ((colorMeta.usage & kVkImageUsageSampledBit) != 0u) &&
                ((depthMeta.usage & kVkImageUsageSampledBit) != 0u) &&
                (colorMeta.samples == dims.msaaSamples) &&
                (depthMeta.samples == dims.msaaSamples) &&
                (zcColorFmt != 0u) && (zcDepthFmt != 0u) &&
                (snap.colorFinalLayout != 0u) && (snap.depthFinalLayout != 0u);
            if (!ReconstructionPass::Get().ExecuteNativeQuarter2xCbrComposite(
                    commandBuffer,
                    snap.frameIndex,
                    snap.colorImage, snap.colorAspect, snap.colorFinalLayout,
                    snap.depthImage, snap.depthAspect, snap.depthFinalLayout,
                    velImg, velAsp, velLay,
                    resolved.colorImage, resolved.colorInitialLayout,
                    hasGuide,
                    encodeSrgb,
                    velResolve,
                    velBlit,
                    gameDepthBarrierAspect,
                    zcColorFmt,
                    zcDepthFmt,
                    zeroCopyEligible,
                    velFmt,
                    zeroCopyVelEligible)) {
                rollbackConsumed(); // Defect #81: failed composite must not poison the frame
                return;
            }
            if (UIOverlay::Get().IsVisible() && ReconstructionPass::Get().IsHudReady()) {
                g_hudDrawnFrame.store(snap.frameIndex, std::memory_order_release);
            }
            CBREngine::Get().SetLastStageDurationsMs(
                ReconstructionPass::Get().GetLastDispatchDurationMs(),
                ReconstructionPass::Get().GetLastPresentDurationMs());

            static std::atomic<bool> s_loggedNative2xCbr{ false };
            if (!s_loggedNative2xCbr.exchange(true, std::memory_order_relaxed)) {
                uint32_t expected2x = kNoCaptureFrame;
                if (g_diag2xCap.targetFrame.compare_exchange_strong(expected2x, snap.frameIndex + 2u, std::memory_order_acq_rel)) {
                    CBR_LOG_INFO("[DIAG-2X] Armed 1-frame active gameplay capture (max %u lines) for frame=%u.",
                                 kMaxDiagFrameLines, snap.frameIndex + 2u);
                }
                CBR_LOG_INFO("Sony 2x MSAA Checkerboard active! %ux%u->%ux%u hdrColor=%p(fmt=%u,s=%u,u=0x%x) depth=%p(fmt=%u,s=%u,u=0x%x) vel=%p(fmt=%u,s=%u,resolve=%d) strat=%s sampleShading=%d zeroCopy=%d fp16=%d guide=%d srgb=%d samplersBiased=%u/%u pso2x=%u(shaded=%u,excl=%u,staticVp=%u) secBegin=%u execCmds=%u",
                             dims.quarterWidth, dims.quarterHeight, dims.fullWidth, dims.fullHeight,
                             snap.colorImage, snap.colorFormat, colorMeta.samples, colorMeta.usage,
                             snap.depthImage, snap.depthFormat, depthMeta.samples, depthMeta.usage,
                             velImg, velFmt, velSamples, velResolve ? 1 : 0,
                             ReconstructionPass::Get().IsForcingStrategyA() ? "StrategyA" : "Config",
                             g_sampleRateShadingActive.load() ? 1 : 0,
                             zeroCopyEligible ? 1 : 0,
                             ReconstructionPass::Get().IsVulkanFloat16Enabled() ? 1 : 0,
                             hasGuide ? 1 : 0, encodeSrgb ? 1 : 0,
                             g_samplerBiasAppliedCount.load(std::memory_order_relaxed),
                             g_samplerTotalCount.load(std::memory_order_relaxed),
                             g_pso2xTotalCount.load(std::memory_order_relaxed),
                             g_pso2xShadedCount.load(std::memory_order_relaxed),
                             g_pso2xExcludedCount.load(std::memory_order_relaxed),
                             g_pso2xStaticViewportCount.load(std::memory_order_relaxed),
                             g_secondaryCmdBeginCount.load(std::memory_order_relaxed),
                             g_executeCommandsCount.load(std::memory_order_relaxed));
            }
            return;
        }

        if (!CBREngine::Get().TryClaimFrameDispatch()) {
            return;
        }

        const bool needsFormatBlit = (colorMeta.format != 0u && colorMeta.format != 97u);

        // Single-pass 12-tap EASU + pre-TAA luma detail + 16x16 LDS 5-tap RCAS
        if (!ReconstructionPass::Get().ExecuteNativeQuarterEasuComposite(
                commandBuffer,
                snap.frameIndex,
                snap.colorImage, snap.colorAspect, snap.colorFinalLayout,
                needsFormatBlit,
                resolved.colorImage, resolved.colorInitialLayout,
                hasGuide,
                encodeSrgb)) {
            rollbackConsumed(); // Defect #81
            return;
        }

        if (UIOverlay::Get().IsVisible() && ReconstructionPass::Get().IsHudReady()) {
            g_hudDrawnFrame.store(snap.frameIndex, std::memory_order_release);
        }
        CBREngine::Get().SetLastStageDurationsMs(
            0.0f,
            ReconstructionPass::Get().GetLastPresentDurationMs());

        static std::atomic<bool> s_loggedNativeComposite{ false };
        if (!s_loggedNativeComposite.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("Native EASU+RCAS composite active! %ux%u->%ux%u hdrColor=%p(fmt=%u,l=%u,blit=%d) depth=%p(fmt=%u) vel=%p swapFmt=%u loadOp=%u initLayout=%u guide=%d srgb=%d",
                         dims.quarterWidth, dims.quarterHeight, dims.fullWidth, dims.fullHeight,
                         snap.colorImage, snap.colorFormat, snap.colorFinalLayout, needsFormatBlit ? 1 : 0,
                         snap.depthImage, snap.depthFormat, snap.velocityImage,
                         swpFmt, resolved.colorLoadOp, resolved.colorInitialLayout,
                         hasGuide ? 1 : 0, encodeSrgb ? 1 : 0);
        }
    } catch (...) {
    }
}

inline BeginPassQualifyResult PrepareCandidatePassBegin(void* commandBuffer,
                                                        void* renderPass,
                                                        void* framebuffer,
                                                        uint32_t w,
                                                        uint32_t h,
                                                        const ResolvedSceneAttachments& resolved,
                                                        bool matching,
                                                        bool candidateAllowed) {
    BeginPassQualifyResult out{};
    const auto dims = RenderTargetManager::Get().GetDimensions();
    const bool isFullExtent = (w == dims.fullWidth && h == dims.fullHeight);
    const bool isNativeQuarter = (!isFullExtent && w == dims.quarterWidth && h == dims.quarterHeight && !resolved.colorIsSwapchain);
    if (matching) {
        const auto config = CBREngine::Get().GetCachedFrameConfig();
        if (isFullExtent && !resolved.colorIsSwapchain &&
            config.samplingStrategy == SamplingStrategy::StrategyA && config.jitterDirection != 0) {
            PatternScanner::UpdateCameraJitter(CBREngine::Get().GetCurrentFrameIndex(), true);
        }
        // H-03: PatternScanner yields a projection-only matrix; feeding it to the
        // shader as ViewProj produces garbage camera velocity. Camera fallback stays
        // inert (hasCameraMatrices=0) until a verified ViewProj source exists.
    }

    PassSlot* slot = GetOrCreatePassSlot(commandBuffer);
    out.slot = slot;
    if (!slot) {
        return out;
    }
    slot->lastFrame.store(CBREngine::Get().GetCurrentFrameIndex(), std::memory_order_relaxed);

    void* verifiedRp = g_verifiedSceneRenderPass.load(std::memory_order_acquire);
    const bool wasProvisionallyDownscaled = slot->viewportDownscaled.load(std::memory_order_acquire) ||
                                            slot->nativeQuarterShifted.load(std::memory_order_acquire);
    // Dynamic rendering has no VkRenderPass handle: key the H-01 streak on
    // the framebuffer/scene color instead of bypassing qualification entirely.
    void* const confirmId = renderPass ? renderPass : (framebuffer ? framebuffer : resolved.colorImage);
    const bool passCandidate = isFullExtent &&
                               candidateAllowed &&
                               !resolved.colorIsSwapchain &&
                               !CBREngine::Get().HasDispatchedThisFrame() &&
                               (!verifiedRp || !confirmId || confirmId == verifiedRp);
    // H-01: passCandidate only describes tracking/qualification; the deferred
    // viewport/scissor rewrite in FinalizeCandidatePassBegin must additionally
    // wait for ScenePassDownscaleConfirmed so it never downscales a pass that
    // EndRenderPass will refuse to dispatch (unconfirmed streak < 3).
    const bool downscaleConfirmed = passCandidate && ScenePassDownscaleConfirmed(confirmId);
    const bool isFullscreenSingleTargetQuad =
        CBREngine::Get().GetCachedFrameConfig().shiftOnlyGeometryPasses &&
        resolved.rpTracked &&
        !resolved.rpSeenIndirectCount &&
        resolved.rpMaxDrawsSeen > 0u &&
        resolved.rpMaxDrawsSeen <= 2u &&
        resolved.rpColorCount == 1u &&
        (resolved.colorImage != nullptr);

    const bool nativeQuarter2xShift = isNativeQuarter &&
                                      (dims.msaaSamples == 2u) &&
                                      !resolved.colorIsSwapchain &&
                                      !isFullscreenSingleTargetQuad &&
                                      (resolved.depthImage != nullptr) &&
                                      !IsVelocityCandidateFormat(static_cast<int32_t>(resolved.colorMeta.format)) &&
                                      (resolved.colorMeta.samples == 2u || resolved.depthMeta.samples == 2u) &&
                                      !CBREngine::Get().HasDispatchedThisFrame();

    if (isNativeQuarter && (dims.msaaSamples == 2u) && isFullscreenSingleTargetQuad) {
        static std::atomic<uint32_t> s_skippedQuadLogs{ 0 };
        if (s_skippedQuadLogs.fetch_add(1, std::memory_order_relaxed) < 8u) {
            CBR_LOG_INFO("Strategy A: Excluding non-geometry fullscreen pass rp=%p (%ux%u, maxDraws=%u, colors=%u) from +0.5px viewport shift.",
                         renderPass, w, h, resolved.rpMaxDrawsSeen, resolved.rpColorCount);
        }
    }

    if (wasProvisionallyDownscaled && !passCandidate && !nativeQuarter2xShift) {
        slot->viewportDownscaled.store(false, std::memory_order_release);
        slot->nativeQuarterShifted.store(false, std::memory_order_release);
        CBREngine::Get().ConsumeCandidatePassActive(commandBuffer);
        if (slot->hasSavedViewport.load(std::memory_order_acquire)) {
            out.restoreViewport = true;
            out.restoredVp = slot->savedViewport;
        }
        if (slot->hasSavedScissor.load(std::memory_order_acquire)) {
            out.restoreScissor = true;
            out.restoredSc = slot->savedScissor;
        }
    }

    slot->hasMatchingExtent.store(matching, std::memory_order_release);
    slot->nativeQuarterPass.store(isNativeQuarter, std::memory_order_release);
    slot->nativeQuarterJitterCandidate.store(nativeQuarter2xShift, std::memory_order_release);
    if (!passCandidate) {
        slot->viewportDownscaled.store(false, std::memory_order_release);
    }
    if (!nativeQuarter2xShift) {
        slot->nativeQuarterShifted.store(false, std::memory_order_release);
    }
    slot->drawCount.store(0, std::memory_order_release);
    slot->hasIndirectCountDraws.store(false, std::memory_order_release);
    slot->activeFramebuffer.store(framebuffer, std::memory_order_release);
    slot->activeRenderPass.store(renderPass, std::memory_order_release);
    slot->renderWidth.store(w, std::memory_order_release);
    slot->renderHeight.store(h, std::memory_order_release);
    slot->fbSamples.store(resolved.colorMeta.samples, std::memory_order_release); // P1-07
    slot->sceneColorImage.store(resolved.colorImage, std::memory_order_release);
    slot->sceneResolveColorImage.store(resolved.resolveColorImage, std::memory_order_release);
    slot->sceneDepthImage.store(resolved.depthImage, std::memory_order_release);
    slot->sceneVelocityImage.store(resolved.velocityImage, std::memory_order_release);
    slot->colorAspect.store(resolved.colorAspect, std::memory_order_release);
    slot->depthAspect.store(resolved.depthAspect, std::memory_order_release);
    slot->velocityAspect.store(resolved.velocityAspect, std::memory_order_release);
    slot->colorFinalLayout.store(resolved.colorFinalLayout, std::memory_order_release);
    slot->resolveFinalLayout.store(resolved.resolveFinalLayout, std::memory_order_release);
    slot->depthFinalLayout.store(resolved.depthFinalLayout, std::memory_order_release);
    slot->velocityFinalLayout.store(resolved.velocityFinalLayout, std::memory_order_release);
    slot->colorIsSwapchain.store(resolved.colorIsSwapchain, std::memory_order_release);
    slot->rpCandidateGeometryPass.store(candidateAllowed, std::memory_order_release);
    slot->isCandidateActive.store(passCandidate, std::memory_order_release);
    out.passCandidate = passCandidate;
    out.downscaleConfirmed = downscaleConfirmed;
    out.nativeQuarter2xShift = nativeQuarter2xShift;
    return out;
}

inline void FinalizeCandidatePassBegin(void* commandBuffer, const BeginPassQualifyResult& q) {
    // Secondary-contents passes: no viewport/scissor/sample-location commands
    // may be recorded on the primary CB between Begin/EndRenderPass.
    if (q.slot && q.slot->activeContents.load(std::memory_order_acquire) == 2u) {
        return;
    }
    // H-01: passCandidate alone must not downscale; require the same
    // confirmation predicate as CanDownscaleCommandBuffer (native-quarter
    // shift is exempt: the EndRenderPass H-01 block never applies there).
    if (q.slot && (q.nativeQuarter2xShift || (q.passCandidate && q.downscaleConfirmed))) {
        if (q.slot->hasSavedViewport.load(std::memory_order_acquire)) {
            const auto dims = RenderTargetManager::Get().GetDimensions();
            const float shiftX = ComputeStrategyJitterOrSampleLoc(commandBuffer, q.slot ? q.slot->fbSamples.load(std::memory_order_acquire) : 0u); // P1-07
            MinimalVkViewport redirected = BuildQuarterViewport(q.slot->savedViewport, dims, shiftX);
            ApplyAnySetViewport(commandBuffer, 0u, 1u, &redirected);
            if (q.passCandidate) {
                q.slot->viewportDownscaled.store(true, std::memory_order_release);
            } else {
                q.slot->nativeQuarterShifted.store(true, std::memory_order_release);
            }
            CBREngine::Get().MarkCandidatePassActive(commandBuffer);
        }
        if (q.passCandidate && q.slot->hasSavedScissor.load(std::memory_order_acquire)) {
            const auto dims = RenderTargetManager::Get().GetDimensions();
            MinimalVkRect2D redirected = q.slot->savedScissor;
            redirected.extent.width = dims.quarterWidth;
            redirected.extent.height = dims.quarterHeight;
            ApplyAnySetScissor(commandBuffer, 0u, 1u, &redirected);
        }
    }

    if (q.restoreViewport) {
        ApplyAnySetViewport(commandBuffer, 0u, 1u, &q.restoredVp);
    }
    if (q.restoreScissor) {
        ApplyAnySetScissor(commandBuffer, 0u, 1u, &q.restoredSc);
    }
}

template <typename OrigFn>
inline void HandleBeginRenderPassCommon(void* commandBuffer, const void* pRenderPassBegin, uint32_t contents, OrigFn&& callOrig) {
    BeginPassQualifyResult q{};

    const bool cbrOn = CBREngine::Get().IsEnabled();
    const bool hudOn = UIOverlay::Get().IsVisible();
    if (pRenderPassBegin && (cbrOn || hudOn)) {
        uint32_t sType = 0;
        std::memcpy(&sType, pRenderPassBegin, sizeof(sType));
        constexpr uint32_t kVkStructureTypeRenderPassBeginInfo = 43;
        constexpr uint32_t kVkStructureTypeRenderPassAttachmentBeginInfo = 1000108003;
        if (sType == kVkStructureTypeRenderPassBeginInfo) {
            MinimalVkRenderPassBeginInfo info{};
            std::memcpy(&info, pRenderPassBegin, sizeof(info));
            const auto dims = RenderTargetManager::Get().GetDimensions();
            const uint32_t w = info.renderArea.extent.width;
            const uint32_t h = info.renderArea.extent.height;
            const bool matching = ((w == dims.fullWidth && h == dims.fullHeight) ||
                                   (w == dims.quarterWidth && h == dims.quarterHeight));

            // Support VK_KHR_imageless_framebuffer / Vulkan 1.2 VkRenderPassAttachmentBeginInfo in pNext chain (Item C-01)
            std::vector<void*> overrideViews;
            if (matching) {
                const void* pNextCursor = info.pNext;
                for (int hop = 0; hop < 64 && pNextCursor != nullptr; ++hop) {
                    uint32_t extSType = 0;
                    std::memcpy(&extSType, pNextCursor, sizeof(extSType));
                    if (extSType == kVkStructureTypeRenderPassAttachmentBeginInfo) {
                        MinimalVkRenderPassAttachmentBeginInfo attBegin{};
                        std::memcpy(&attBegin, pNextCursor, sizeof(attBegin));
                        if (attBegin.attachmentCount > 0 && attBegin.attachmentCount < 32 && attBegin.pAttachments) {
                            overrideViews.reserve(attBegin.attachmentCount);
                            for (uint32_t ai = 0; ai < attBegin.attachmentCount; ++ai) {
                                void* viewPtr = nullptr;
                                std::memcpy(&viewPtr, &attBegin.pAttachments[ai], sizeof(viewPtr));
                                overrideViews.push_back(viewPtr);
                            }
                        }
                        break;
                    }
                    const void* nextPtr = nullptr;
                    std::memcpy(&nextPtr, reinterpret_cast<const uint8_t*>(pNextCursor) + offsetof(MinimalVkRenderPassAttachmentBeginInfo, pNext), sizeof(nextPtr));
                    pNextCursor = nextPtr;
                }
            }

            ResolvedSceneAttachments resolved{};
            if (matching && (info.framebuffer || !overrideViews.empty())) {
                resolved = ResolveAttachmentViews(overrideViews, info.framebuffer, info.renderPass);
            } else if (info.renderPass) {
                resolved = ResolveAttachmentViews({}, nullptr, info.renderPass);
            }

            const bool hasHdrAndDepth = (resolved.colorImage != nullptr) &&
                                        (resolved.depthImage != nullptr) &&
                                        IsHdrColorFormat(static_cast<int32_t>(resolved.colorMeta.format));
            const bool candidateAllowed = resolved.rpTracked
                ? resolved.rpCandidateGeometryPass
                : (!resolved.rpRegistryNonEmpty && !resolved.colorIsSwapchain && hasHdrAndDepth);
            if (cbrOn) {
                q = PrepareCandidatePassBegin(commandBuffer, info.renderPass, info.framebuffer, w, h, resolved, matching, candidateAllowed);
            }
            if (q.slot) {
                // Remember subpass contents so Finalize/SetViewport/SetScissor
                // can suppress primary-CB rewrites for SECONDARY passes.
                q.slot->activeContents.store(contents, std::memory_order_release);
            }
            if (matching && w == dims.fullWidth && h == dims.fullHeight && resolved.colorIsSwapchain) {
                if (cbrOn) {
                    TryConsumeNativeQuarterComposite(commandBuffer, resolved, w, h);
                }
                if (hudOn) {
                    TryDrawStandaloneHudOnSwapchain(commandBuffer, resolved, w, h);
                }
            }
        }
    }

    callOrig();
    FinalizeCandidatePassBegin(commandBuffer, q);
}

template <typename OrigFn>
inline void HandleBeginRenderingCommon(void* commandBuffer, const void* pRenderingInfo, OrigFn&& callOrig) {
    static std::atomic<bool> s_loggedDynRender{ false };
    if (!s_loggedDynRender.exchange(true, std::memory_order_relaxed)) {
        CBR_LOG_INFO("Dynamic rendering (vkCmdBeginRendering) intercepted.");
    }

    BeginPassQualifyResult q{};
    if (pRenderingInfo && CBREngine::Get().IsEnabled()) {
        uint32_t sType = 0;
        std::memcpy(&sType, pRenderingInfo, sizeof(sType));
        constexpr uint32_t kVkStructureTypeRenderingInfo = 1000044000u;
        if (sType == kVkStructureTypeRenderingInfo) {
            MinimalVkRenderingInfo info{};
            std::memcpy(&info, pRenderingInfo, sizeof(info));
            const auto dims = RenderTargetManager::Get().GetDimensions();
            const uint32_t w = info.renderArea.extent.width;
            const uint32_t h = info.renderArea.extent.height;
            const bool matching = ((w == dims.fullWidth && h == dims.fullHeight) ||
                                   (w == dims.quarterWidth && h == dims.quarterHeight));

            std::vector<void*> dynViews;
            if (matching) {
                if (info.colorAttachmentCount > 0u && info.colorAttachmentCount < 16u && info.pColorAttachments) {
                    for (uint32_t ci = 0; ci < info.colorAttachmentCount; ++ci) {
                        MinimalVkRenderingAttachmentInfo att{};
                        std::memcpy(&att, &info.pColorAttachments[ci], sizeof(att));
                        if (att.imageView) dynViews.push_back(att.imageView);
                        if (att.resolveImageView) dynViews.push_back(att.resolveImageView);
                    }
                }
                if (info.pDepthAttachment) {
                    MinimalVkRenderingAttachmentInfo depthAtt{};
                    std::memcpy(&depthAtt, info.pDepthAttachment, sizeof(depthAtt));
                    if (depthAtt.imageView) dynViews.push_back(depthAtt.imageView);
                }
                if (info.pStencilAttachment) {
                    // Defect #84: include stencil views so stencil-bound passes classify correctly.
                    MinimalVkRenderingAttachmentInfo stencilAtt{};
                    std::memcpy(&stencilAtt, info.pStencilAttachment, sizeof(stencilAtt));
                    if (stencilAtt.imageView) dynViews.push_back(stencilAtt.imageView);
                    if (stencilAtt.resolveImageView) dynViews.push_back(stencilAtt.resolveImageView);
                }
            }

            ResolvedSceneAttachments resolved{};
            if (!dynViews.empty()) {
                resolved = ResolveAttachmentViews(dynViews, nullptr, nullptr);
            }
            if (info.colorAttachmentCount > 0u && info.colorAttachmentCount < 16u && info.pColorAttachments) {
                MinimalVkRenderingAttachmentInfo firstColorAtt{};
                std::memcpy(&firstColorAtt, &info.pColorAttachments[0], sizeof(firstColorAtt));
                if (firstColorAtt.imageLayout != 0u) {
                    resolved.colorFinalLayout = firstColorAtt.imageLayout;
                    resolved.colorInitialLayout = firstColorAtt.imageLayout;
                }
                resolved.colorLoadOp = firstColorAtt.loadOp;
                resolved.rpColorCount = info.colorAttachmentCount;
            }
            if (info.pDepthAttachment) {
                MinimalVkRenderingAttachmentInfo depthAtt{};
                std::memcpy(&depthAtt, info.pDepthAttachment, sizeof(depthAtt));
                if (depthAtt.imageLayout != 0u) {
                    resolved.depthFinalLayout = depthAtt.imageLayout;
                }
            }
            resolved.rpHasDepth = (resolved.depthImage != nullptr);
            resolved.rpHasHdrColor = (resolved.colorImage != nullptr) &&
                                     IsHdrColorFormat(static_cast<int32_t>(resolved.colorMeta.format));
            resolved.rpHasMsaa2x = (resolved.colorMeta.samples == 2u) || (resolved.depthMeta.samples == 2u);
            const bool hasHdrAndDepth = resolved.rpHasHdrColor && resolved.rpHasDepth;
            q = PrepareCandidatePassBegin(commandBuffer, nullptr, nullptr, w, h, resolved, matching, hasHdrAndDepth);
            if (matching && w == dims.fullWidth && h == dims.fullHeight && resolved.colorIsSwapchain) {
                TryConsumeNativeQuarterComposite(commandBuffer, resolved, w, h);
                TryDrawStandaloneHudOnSwapchain(commandBuffer, resolved, w, h);
            }
        }
    }

    callOrig();
    FinalizeCandidatePassBegin(commandBuffer, q);
}

int Hooked_vkEndCommandBuffer(void* commandBuffer) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkEndCommandBuffer) return kVkErrorInitializationFailed;
    if (commandBuffer) {
        if (PassSlot* slot = GetOrCreatePassSlot(commandBuffer)) {
            slot->cbOpen.store(false, std::memory_order_release); // Defect #86: CB closed, slot stealable again
        }
    }
    return g_Original_vkEndCommandBuffer(commandBuffer);
}

int Hooked_vkBeginCommandBuffer(void* commandBuffer, const void* pBeginInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkBeginCommandBuffer) return kVkErrorInitializationFailed;

    if (commandBuffer && CBREngine::Get().IsEnabled()) {
        // Defect #66 consumer: perform the deferred depth-format recreation
        // here (between frames, before any recording into this CB).
        if (g_pendingDepthRecreate.exchange(false, std::memory_order_acq_rel)) {
            const uint32_t pendingFmt = g_pendingDepthFormat.load(std::memory_order_acquire);
            void* activeDev = RenderTargetManager::Get().GetVulkanDevice();
            if (!activeDev) activeDev = g_activeDevice.load(std::memory_order_acquire);
            void* physDev = g_activePhysicalDevice.load(std::memory_order_acquire);
            if (activeDev && pendingFmt != 0u) {
                CBR_LOG_INFO("Deferred depth-format recreation (fmt=%u) at BeginCommandBuffer.", pendingFmt);
                RenderTargetManager::Get().SetPreferredVulkanDepthFormat(pendingFmt);
                ReconstructionPass::Get().InvalidateDescriptorBindings();
                if (RenderTargetManager::Get().CreateVulkanResources(activeDev, physDev)) {
                    ReconstructionPass::Get().ResetLayoutTransitions();
                    ReconstructionPass::Get().InitializeVulkan(activeDev, physDev);
                    const auto& newRes = RenderTargetManager::Get().GetVulkanResources();
                    ReconstructionPass::Get().UpdateVulkanPingPongDescriptors(
                        newRes.quarterColor.view, newRes.quarterDepth.view,
                        newRes.historyColor[0].view, newRes.historyDepth[0].view,
                        newRes.historyColor[1].view, newRes.historyDepth[1].view,
                        newRes.velocity.view,
                        newRes.outputColor.view, newRes.outputDepth.view,
                        newRes.linearSampler, newRes.pointSampler);
                }
            }
        }
        RenderTargetManager::Get().ResetVulkanCommandBufferLayouts(commandBuffer);
        if (PassSlot* slot = GetOrCreatePassSlot(commandBuffer)) {
            slot->cbOpen.store(true, std::memory_order_release); // Defect #86: CB is now open
            slot->hasMatchingExtent.store(false, std::memory_order_relaxed);
            slot->viewportDownscaled.store(false, std::memory_order_relaxed);
            slot->nativeQuarterPass.store(false, std::memory_order_relaxed);
            slot->nativeQuarterJitterCandidate.store(false, std::memory_order_relaxed);
            slot->nativeQuarterShifted.store(false, std::memory_order_relaxed);
            slot->isSecondaryCmdBuffer.store(false, std::memory_order_relaxed);
            slot->isCandidateActive.store(false, std::memory_order_relaxed);
            slot->drawCount.store(0, std::memory_order_relaxed);
            slot->hasSavedViewport.store(false, std::memory_order_relaxed);
            slot->hasSavedScissor.store(false, std::memory_order_relaxed);
            slot->hasIndirectCountDraws.store(false, std::memory_order_relaxed);
            slot->activeFramebuffer.store(nullptr, std::memory_order_relaxed);
            slot->activeRenderPass.store(nullptr, std::memory_order_relaxed);
            slot->renderWidth.store(0, std::memory_order_relaxed);
            slot->renderHeight.store(0, std::memory_order_relaxed);
            const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
            slot->lastFrame.store(curFrame, std::memory_order_relaxed);

            if (pBeginInfo) {
                uint32_t sType = 0;
                std::memcpy(&sType, pBeginInfo, sizeof(sType));
                constexpr uint32_t kVkStructureTypeCommandBufferBeginInfo = 42u;
                constexpr uint32_t kVkStructureTypeCommandBufferInheritanceInfo = 41u;
                constexpr uint32_t kVkCommandBufferUsageRenderPassContinueBit = 0x00000002u;
                if (sType == kVkStructureTypeCommandBufferBeginInfo) {
                    MinimalVkCommandBufferBeginInfo begin{};
                    std::memcpy(&begin, pBeginInfo, sizeof(begin));
                    if ((begin.flags & kVkCommandBufferUsageRenderPassContinueBit) != 0u &&
                        begin.pInheritanceInfo != nullptr) {
                        MinimalVkCommandBufferInheritanceInfo inh{};
                        std::memcpy(&inh, begin.pInheritanceInfo, sizeof(inh));
                        if (inh.sType == kVkStructureTypeCommandBufferInheritanceInfo && inh.renderPass != nullptr) {
                            g_secondaryCmdBeginCount.fetch_add(1u, std::memory_order_relaxed);
                            slot->isSecondaryCmdBuffer.store(true, std::memory_order_relaxed);
                            slot->activeRenderPass.store(inh.renderPass, std::memory_order_relaxed);
                            slot->activeFramebuffer.store(inh.framebuffer, std::memory_order_relaxed);

                            const auto dims = RenderTargetManager::Get().GetDimensions();
                            uint32_t fbW = 0u, fbH = 0u;
                            if (inh.framebuffer) {
                                std::lock_guard<std::mutex> fbLock(g_attachmentMutex);
                                auto fbit = g_framebuffers.find(inh.framebuffer);
                                if (fbit != g_framebuffers.end()) {
                                    fbW = fbit->second.width;
                                    fbH = fbit->second.height;
                                }
                            }
                            const ResolvedSceneAttachments resolved = ResolveAttachmentViews({}, inh.framebuffer, inh.renderPass);
                            const bool matchesQuarter = (dims.msaaSamples == 2u) &&
                                                        !resolved.colorIsSwapchain &&
                                                        ((fbW == dims.quarterWidth && fbH == dims.quarterHeight) ||
                                                         (fbW == 0u && resolved.rpTracked && resolved.rpHasDepth && resolved.rpHasMsaa2x));
                            const bool isQuad = CBREngine::Get().GetCachedFrameConfig().shiftOnlyGeometryPasses &&
                                                resolved.rpTracked &&
                                                !resolved.rpSeenIndirectCount &&
                                                resolved.rpMaxDrawsSeen > 0u &&
                                                resolved.rpMaxDrawsSeen <= 2u &&
                                                resolved.rpColorCount == 1u;
                            const bool isSecGeo = matchesQuarter && !isQuad &&
                                                  !IsVelocityCandidateFormat(static_cast<int32_t>(resolved.colorMeta.format)) &&
                                                  resolved.rpHasDepth && (resolved.rpHasMsaa2x || resolved.rpColorCount >= 2u);
                            if (matchesQuarter) {
                                slot->renderWidth.store(dims.quarterWidth, std::memory_order_relaxed);
                                slot->renderHeight.store(dims.quarterHeight, std::memory_order_relaxed);
                                slot->nativeQuarterPass.store(true, std::memory_order_release);
                            }
                            if (isSecGeo) {
                                slot->nativeQuarterJitterCandidate.store(true, std::memory_order_release);
                            }
                            if (!g_diag2xCap.done.load(std::memory_order_relaxed)) {
                                uint32_t d2Seq = 0;
                                if (TryReserveDiag2xLine(curFrame, d2Seq)) {
                                    CBR_LOG_INFO("[DIAG-2X] #%03u SEC_BEGIN: f=%u cmd=%p flags=0x%X rp=%p fb=%p(%ux%u) qMatch=%d jCand=%d rpCand=%d colors=%u msaa2x=%d",
                                                 d2Seq, curFrame, commandBuffer, begin.flags,
                                                 inh.renderPass, inh.framebuffer, fbW, fbH,
                                                 matchesQuarter ? 1 : 0, isSecGeo ? 1 : 0,
                                                 resolved.rpCandidateGeometryPass ? 1 : 0,
                                                 resolved.rpColorCount, resolved.rpHasMsaa2x ? 1 : 0);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return g_Original_vkBeginCommandBuffer(commandBuffer, pBeginInfo);
}

void Hooked_vkCmdExecuteCommands(void* commandBuffer, uint32_t commandBufferCount, void* const* pCommandBuffers) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdExecuteCommands) return;

    if (commandBuffer && commandBufferCount > 0u && pCommandBuffers && CBREngine::Get().IsEnabled()) {
        g_executeCommandsCount.fetch_add(1u, std::memory_order_relaxed);
        uint32_t secDraws = 0u;
        bool secIndirect = false;
        bool anySecShifted = false;
        for (uint32_t i = 0u; i < commandBufferCount; ++i) {
            if (!pCommandBuffers[i]) continue;
            if (PassSlot* secSlot = FindPassSlot(pCommandBuffers[i])) {
                secDraws += secSlot->drawCount.load(std::memory_order_relaxed);
                if (secSlot->hasIndirectCountDraws.load(std::memory_order_relaxed)) {
                    secIndirect = true;
                }
                if (secSlot->nativeQuarterShifted.load(std::memory_order_relaxed)) {
                    anySecShifted = true;
                }
            }
        }
        if (secDraws > 0u) {
            IncrementDrawCount(commandBuffer, secDraws);
        }
        if (secIndirect) {
            MarkIndirectCountDraw(commandBuffer);
        }
        if (!g_diag2xCap.done.load(std::memory_order_relaxed)) {
            const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
            uint32_t d2Seq = 0;
            if (TryReserveDiag2xLine(curFrame, d2Seq)) {
                CBR_LOG_INFO("[DIAG-2X] #%03u EXEC_CMDS: f=%u cmd=%p count=%u secDraws=%u anySecShifted=%d",
                             d2Seq, curFrame, commandBuffer, commandBufferCount, secDraws, anySecShifted ? 1 : 0);
            }
        }
    }

    g_Original_vkCmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
}

void Hooked_vkCmdBeginRenderPass(void* commandBuffer, const void* pRenderPassBegin, uint32_t contents) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdBeginRenderPass) return;
    HandleBeginRenderPassCommon(commandBuffer, pRenderPassBegin, contents, [&]() {
        g_Original_vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
    });
}

void Hooked_vkCmdBeginRenderPass2(void* commandBuffer, const void* pRenderPassBegin, const void* pSubpassBeginInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdBeginRenderPass2) return;
    HandleBeginRenderPassCommon(commandBuffer, pRenderPassBegin, 0u, [&]() {
        g_Original_vkCmdBeginRenderPass2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
    });
}

void Hooked_vkCmdBeginRenderPass2KHR(void* commandBuffer, const void* pRenderPassBegin, const void* pSubpassBeginInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdBeginRenderPass2KHR) return;
    HandleBeginRenderPassCommon(commandBuffer, pRenderPassBegin, 0u, [&]() {
        g_Original_vkCmdBeginRenderPass2KHR(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
    });
}

void Hooked_vkCmdBeginRendering(void* commandBuffer, const void* pRenderingInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdBeginRendering) return;
    HandleBeginRenderingCommon(commandBuffer, pRenderingInfo, [&]() {
        g_Original_vkCmdBeginRendering(commandBuffer, pRenderingInfo);
    });
}

void Hooked_vkCmdBeginRenderingKHR(void* commandBuffer, const void* pRenderingInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdBeginRenderingKHR) return;
    HandleBeginRenderingCommon(commandBuffer, pRenderingInfo, [&]() {
        g_Original_vkCmdBeginRenderingKHR(commandBuffer, pRenderingInfo);
    });
}

void Hooked_vkCmdDraw(void* commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDraw) return;
    if (CBREngine::Get().IsEnabled()) {
        IncrementDrawCount(commandBuffer, 1u);
    }
    g_Original_vkCmdDraw(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
}

void Hooked_vkCmdDrawIndexed(void* commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndexed) return;
    if (CBREngine::Get().IsEnabled()) {
        IncrementDrawCount(commandBuffer, 1u);
    }
    g_Original_vkCmdDrawIndexed(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

void Hooked_vkCmdDrawIndirect(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndirect) return;
    if (CBREngine::Get().IsEnabled()) {
        IncrementDrawCount(commandBuffer, drawCount);
    }
    g_Original_vkCmdDrawIndirect(commandBuffer, buffer, offset, drawCount, stride);
}

void Hooked_vkCmdDrawIndexedIndirect(void* commandBuffer, void* buffer, uint64_t offset, uint32_t drawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndexedIndirect) return;
    if (CBREngine::Get().IsEnabled()) {
        IncrementDrawCount(commandBuffer, drawCount);
    }
    g_Original_vkCmdDrawIndexedIndirect(commandBuffer, buffer, offset, drawCount, stride);
}

void Hooked_vkCmdDrawIndirectCount(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndirectCount) return;
    if (CBREngine::Get().IsEnabled() && maxDrawCount > 0u) {
        MarkIndirectCountDraw(commandBuffer);
    }
    g_Original_vkCmdDrawIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

void Hooked_vkCmdDrawIndexedIndirectCount(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndexedIndirectCount) return;
    if (CBREngine::Get().IsEnabled() && maxDrawCount > 0u) {
        MarkIndirectCountDraw(commandBuffer);
    }
    g_Original_vkCmdDrawIndexedIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

void Hooked_vkCmdDrawIndirectCountKHR(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndirectCountKHR) return;
    if (CBREngine::Get().IsEnabled() && maxDrawCount > 0u) {
        MarkIndirectCountDraw(commandBuffer);
    }
    g_Original_vkCmdDrawIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

void Hooked_vkCmdDrawIndexedIndirectCountKHR(void* commandBuffer, void* buffer, uint64_t offset, void* countBuffer, uint64_t countBufferOffset, uint32_t maxDrawCount, uint32_t stride) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDrawIndexedIndirectCountKHR) return;
    if (CBREngine::Get().IsEnabled() && maxDrawCount > 0u) {
        MarkIndirectCountDraw(commandBuffer);
    }
    g_Original_vkCmdDrawIndexedIndirectCountKHR(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

void Hooked_vkCmdDispatch(void* commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdDispatch) return;
    if ((!g_diagF1Cap.done.load(std::memory_order_relaxed) ||
         !g_diag2xCap.done.load(std::memory_order_relaxed) ||
         !g_diagDispatchExhausted.load(std::memory_order_relaxed)) &&
        CBREngine::Get().IsEnabled()) {
        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
        const bool bigDispatch = (groupCountY >= 16u &&
                                  (static_cast<uint64_t>(groupCountX) * static_cast<uint64_t>(groupCountY)) >= 510ULL);
        if (bigDispatch && !g_diagF1Cap.done.load(std::memory_order_relaxed)) {
            uint32_t f1Seq = 0;
            if (TryReserveDiagF1Line(curFrame, f1Seq)) {
                CBR_LOG_INFO("[DIAG-F1] #%03u DISP: f=%u cmd=%p groups=(%u,%u,%u) (8x=%ux%u, 16x=%ux%u)",
                             f1Seq, curFrame, commandBuffer, groupCountX, groupCountY, groupCountZ,
                             groupCountX * 8u, groupCountY * 8u,
                             groupCountX * 16u, groupCountY * 16u);
            }
        }
        if (bigDispatch && !g_diag2xCap.done.load(std::memory_order_relaxed)) {
            uint32_t d2Seq = 0;
            if (TryReserveDiag2xLine(curFrame, d2Seq)) {
                CBR_LOG_INFO("[DIAG-2X] #%03u DISP: f=%u cmd=%p groups=(%u,%u,%u) (8x=%ux%u, 16x=%ux%u)",
                             d2Seq, curFrame, commandBuffer, groupCountX, groupCountY, groupCountZ,
                             groupCountX * 8u, groupCountY * 8u,
                             groupCountX * 16u, groupCountY * 16u);
            }
        }
        if (!g_diagDispatchExhausted.load(std::memory_order_relaxed) && curFrame >= 90u) {
            bool shouldLogDisp = false;
            {
                std::lock_guard<std::mutex> dispLock(g_diagDispatchMutex);
                bool seen = false;
                for (uint32_t i = 0; i < g_diagDispatchCount; ++i) {
                    if (g_diagDispatchEntries[i].gx == groupCountX &&
                        g_diagDispatchEntries[i].gy == groupCountY &&
                        g_diagDispatchEntries[i].gz == groupCountZ) {
                        seen = true;
                        break;
                    }
                }
                if (!seen && g_diagDispatchCount < kMaxDiagDispatchEntries) {
                    g_diagDispatchEntries[g_diagDispatchCount++] = { groupCountX, groupCountY, groupCountZ };
                    shouldLogDisp = true;
                    if (g_diagDispatchCount >= kMaxDiagDispatchEntries) {
                        g_diagDispatchExhausted.store(true, std::memory_order_release);
                    }
                }
            }
            if (shouldLogDisp) {
                CBR_LOG_INFO("[DIAG-DISP] vkCmdDispatch frame=%u cmd=%p groups=(%u,%u,%u) (8x=%ux%u, 16x=%ux%u)",
                             curFrame, commandBuffer, groupCountX, groupCountY, groupCountZ,
                             groupCountX * 8u, groupCountY * 8u,
                             groupCountX * 16u, groupCountY * 16u);
            }
        }
    }
    g_Original_vkCmdDispatch(commandBuffer, groupCountX, groupCountY, groupCountZ);
}

void Hooked_vkCmdBlitImage(void* commandBuffer, void* srcImage, uint32_t srcImageLayout,
                           void* dstImage, uint32_t dstImageLayout,
                           uint32_t regionCount, const void* pRegions, uint32_t filter) {
    if (!g_Original_vkCmdBlitImage) return;
    if ((!g_diagF1Cap.done.load(std::memory_order_relaxed) || !g_diag2xCap.done.load(std::memory_order_relaxed)) &&
        CBREngine::Get().IsEnabled()) {
        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
        uint32_t f1Seq = 0;
        uint32_t d2Seq = 0;
        const bool logF1 = !g_diagF1Cap.done.load(std::memory_order_relaxed) && TryReserveDiagF1Line(curFrame, f1Seq);
        const bool log2x = !g_diag2xCap.done.load(std::memory_order_relaxed) && TryReserveDiag2xLine(curFrame, d2Seq);
        if (logF1 || log2x) {
            MinimalVkImageBlit r0{};
            if (regionCount > 0u && pRegions != nullptr) {
                std::memcpy(&r0, pRegions, sizeof(r0));
            }
            const VulkanImageMetadata sMeta = LookupImageMetadata(srcImage);
            const VulkanImageMetadata dMeta = LookupImageMetadata(dstImage);
            if (logF1) {
                CBR_LOG_INFO("[DIAG-F1] #%03u BLIT: f=%u cmd=%p src=%p(%ux%u,fmt=%u,u=0x%X) -> dst=%p(%ux%u,fmt=%u,u=0x%X) src=(%d,%d)-(%d,%d) dst=(%d,%d)-(%d,%d) regions=%u filter=%u swapDst=%d",
                             f1Seq, curFrame, commandBuffer,
                             srcImage, sMeta.width, sMeta.height, sMeta.format, sMeta.usage,
                             dstImage, dMeta.width, dMeta.height, dMeta.format, dMeta.usage,
                             r0.srcOffsets[0].x, r0.srcOffsets[0].y, r0.srcOffsets[1].x, r0.srcOffsets[1].y,
                             r0.dstOffsets[0].x, r0.dstOffsets[0].y, r0.dstOffsets[1].x, r0.dstOffsets[1].y,
                             regionCount, filter, IsSwapchainImage(dstImage) ? 1 : 0);
            }
            if (log2x) {
                CBR_LOG_INFO("[DIAG-2X] #%03u BLIT: f=%u cmd=%p src=%p(%ux%u,s=%u,fmt=%u) -> dst=%p(%ux%u,s=%u,fmt=%u) src=(%d,%d)-(%d,%d) dst=(%d,%d)-(%d,%d) filter=%u swapDst=%d",
                             d2Seq, curFrame, commandBuffer,
                             srcImage, sMeta.width, sMeta.height, sMeta.samples, sMeta.format,
                             dstImage, dMeta.width, dMeta.height, dMeta.samples, dMeta.format,
                             r0.srcOffsets[0].x, r0.srcOffsets[0].y, r0.srcOffsets[1].x, r0.srcOffsets[1].y,
                             r0.dstOffsets[0].x, r0.dstOffsets[0].y, r0.dstOffsets[1].x, r0.dstOffsets[1].y,
                             filter, IsSwapchainImage(dstImage) ? 1 : 0);
            }
        }
    }
    g_Original_vkCmdBlitImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
}

template <typename OrigFn>
inline void HandleEndRenderPassCommon(void* commandBuffer, OrigFn&& callOrig) {
    callOrig();

    if (CBREngine::Get().IsEnabled()) {
        try {
            bool isScenePass = false;
            void* activeFb = nullptr;
            void* activeRp = nullptr;
            uint32_t rw = 0, rh = 0;
            uint32_t draws = 0;
            bool downscaled = false;
            bool nativeQuarter = false;
            void* gameColorImage = nullptr;
            void* gameResolveColorImage = nullptr;
            void* gameDepthImage = nullptr;
            void* gameVelocityImage = nullptr;
            uint32_t colorAspect = 1;
            uint32_t depthAspect = 2;
            uint32_t velocityAspect = 1;
            uint32_t colorFinalLayout = 2;
            uint32_t resolveFinalLayout = 2;
            uint32_t depthFinalLayout = 3;
            uint32_t velocityFinalLayout = 2;
            bool colorIsSwapchain = false;
            bool rpCandidate = true;
            bool hasIndirectCnt = false;
            bool restoreVpOnEnd = false;
            bool restoreScOnEnd = false;
            MinimalVkViewport vpToRestore{};
            MinimalVkRect2D scToRestore{};

            bool nativeQuarterShifted = false;
            PassSlot* slot = FindPassSlot(commandBuffer);
            if (slot) {
                slot->activeContents.store(0u, std::memory_order_release); // pass ended; secondary-contents gate lifts
                downscaled = slot->viewportDownscaled.load(std::memory_order_acquire);
                const bool matching = slot->hasMatchingExtent.load(std::memory_order_acquire);
                nativeQuarter = slot->nativeQuarterPass.load(std::memory_order_acquire);
                nativeQuarterShifted = slot->nativeQuarterShifted.load(std::memory_order_acquire);
                draws = slot->drawCount.load(std::memory_order_acquire);
                hasIndirectCnt = slot->hasIndirectCountDraws.load(std::memory_order_acquire);
                activeFb = slot->activeFramebuffer.load(std::memory_order_acquire);
                activeRp = slot->activeRenderPass.load(std::memory_order_acquire);
                rw = slot->renderWidth.load(std::memory_order_acquire);
                rh = slot->renderHeight.load(std::memory_order_acquire);
                gameColorImage = slot->sceneColorImage.load(std::memory_order_acquire);
                gameResolveColorImage = slot->sceneResolveColorImage.load(std::memory_order_acquire);
                gameDepthImage = slot->sceneDepthImage.load(std::memory_order_acquire);
                gameVelocityImage = slot->sceneVelocityImage.load(std::memory_order_acquire);
                colorAspect = slot->colorAspect.load(std::memory_order_acquire);
                depthAspect = slot->depthAspect.load(std::memory_order_acquire);
                velocityAspect = slot->velocityAspect.load(std::memory_order_acquire);
                colorFinalLayout = slot->colorFinalLayout.load(std::memory_order_acquire);
                resolveFinalLayout = slot->resolveFinalLayout.load(std::memory_order_acquire);
                depthFinalLayout = slot->depthFinalLayout.load(std::memory_order_acquire);
                velocityFinalLayout = slot->velocityFinalLayout.load(std::memory_order_acquire);
                colorIsSwapchain = slot->colorIsSwapchain.load(std::memory_order_acquire);
                rpCandidate = slot->rpCandidateGeometryPass.load(std::memory_order_acquire);

                const bool vpModified = downscaled || slot->nativeQuarterShifted.load(std::memory_order_acquire);
                if (vpModified && slot->hasSavedViewport.load(std::memory_order_acquire)) {
                    restoreVpOnEnd = true;
                    vpToRestore = slot->savedViewport;
                }
                if (downscaled && slot->hasSavedScissor.load(std::memory_order_acquire)) {
                    restoreScOnEnd = true;
                    scToRestore = slot->savedScissor;
                }

                // Gate on HDR+depth RenderPass candidate (when tracked) AND multi-pass draw threshold (Item H-03).
                const auto sceneDims = RenderTargetManager::Get().GetDimensions();
                const bool extentMatchesMainScene = (rw == sceneDims.fullWidth && rh == sceneDims.fullHeight) ||
                                                    (downscaled && (rw == sceneDims.quarterWidth && rh == sceneDims.quarterHeight));
                const bool drawThresholdMet = (draws >= 8u) || (hasIndirectCnt && draws >= 2u);
                isScenePass = (downscaled || matching) && !nativeQuarter && extentMatchesMainScene && rpCandidate && drawThresholdMet && !colorIsSwapchain;

                // Release slot back to pool
                ResetPassSlotState(*slot);
                slot->cmdBuffer.store(nullptr, std::memory_order_release);
            }

            if (restoreVpOnEnd) {
                ApplyAnySetViewport(commandBuffer, 0u, 1u, &vpToRestore);
            }
            if (restoreScOnEnd) {
                ApplyAnySetScissor(commandBuffer, 0u, 1u, &scToRestore);
            }

            // Record observed draw high-water mark per VkRenderPass for ShiftOnlyGeometryPasses scoping
            if (activeRp && rw >= 640u && rh >= 360u && (draws > 0u || hasIndirectCnt)) {
                std::lock_guard<std::mutex> rpDrawLock(g_attachmentMutex);
                auto rpIt = g_renderPasses.find(activeRp);
                if (rpIt != g_renderPasses.end()) {
                    if (draws > rpIt->second.maxDrawsSeen) {
                        rpIt->second.maxDrawsSeen = draws;
                    }
                    if (hasIndirectCnt) {
                        rpIt->second.seenIndirectCount = true;
                    }
                }
            }

            // Always consume any candidate pass marker for this commandBuffer, while requiring >= 250 draws before dispatch (Item H-03)
            CBREngine::Get().ConsumeCandidatePassActive(commandBuffer);

            if ((!g_diagF1Cap.done.load(std::memory_order_relaxed) || !g_diag2xCap.done.load(std::memory_order_relaxed)) &&
                rw >= 640u && rh >= 360u) {
                const uint32_t f1Frame = CBREngine::Get().GetCurrentFrameIndex();
                if (!g_diagF1Cap.done.load(std::memory_order_relaxed) && draws >= 1u) {
                    uint32_t f1Target = g_diagF1Cap.targetFrame.load(std::memory_order_acquire);
                    if (f1Target == kNoCaptureFrame &&
                        ((f1Frame >= 90u && !colorIsSwapchain && draws >= 20u) || (f1Frame >= 180u))) {
                        const uint32_t nextCapFrame = f1Frame + 1u;
                        uint32_t expectedNoFrame = kNoCaptureFrame;
                        if (g_diagF1Cap.targetFrame.compare_exchange_strong(expectedNoFrame, nextCapFrame, std::memory_order_acq_rel)) {
                            CBR_LOG_INFO("[DIAG-F1] Armed 1-frame capture (max %u lines) for frame=%u (trigger f=%u rp=%p %ux%u draws=%u).",
                                         kMaxDiagFrameLines, nextCapFrame, f1Frame, activeRp, rw, rh, draws);
                        }
                    }
                }
                uint32_t f1Seq = 0;
                uint32_t d2Seq = 0;
                const bool logF1 = !g_diagF1Cap.done.load(std::memory_order_relaxed) && draws >= 1u && TryReserveDiagF1Line(f1Frame, f1Seq);
                const bool log2x = !g_diag2xCap.done.load(std::memory_order_relaxed) && TryReserveDiag2xLine(f1Frame, d2Seq);
                if (logF1 || log2x) {
                    void* f1ColorImg = gameColorImage;
                    void* f1DepthImg = gameDepthImage;
                    void* f1VelImg = gameVelocityImage;
                    if (!f1ColorImg && activeFb) {
                        const ResolvedSceneAttachments fbResolved = ResolveFramebufferAttachments(activeFb, activeRp);
                        f1ColorImg = fbResolved.colorImage;
                        if (!f1DepthImg) f1DepthImg = fbResolved.depthImage;
                        if (!f1VelImg) f1VelImg = fbResolved.velocityImage;
                    }
                    const VulkanImageMetadata f1CMeta = LookupImageMetadata(f1ColorImg);
                    const VulkanImageMetadata f1DMeta = LookupImageMetadata(f1DepthImg);
                    const VulkanImageMetadata f1VMeta = LookupImageMetadata(f1VelImg);
                    if (logF1) {
                        CBR_LOG_INFO("[DIAG-F1] #%03u RP: f=%u rp=%p fb=%p %ux%u draws=%u indCnt=%d rpCand=%d swap=%d color=%p(fmt=%u,s=%u,u=0x%X) depth=%p(fmt=%u) vel=%p(fmt=%u)",
                                     f1Seq, f1Frame, activeRp, activeFb, rw, rh, draws, hasIndirectCnt ? 1 : 0,
                                     rpCandidate ? 1 : 0, colorIsSwapchain ? 1 : 0,
                                     f1ColorImg, f1CMeta.format, f1CMeta.samples, f1CMeta.usage,
                                     f1DepthImg, f1DMeta.format,
                                     f1VelImg, f1VMeta.format);
                    }
                    if (log2x) {
                        CBR_LOG_INFO("[DIAG-2X] #%03u RP: f=%u cmd=%p rp=%p fb=%p %ux%u draws=%u indCnt=%d shifted=%d rpCand=%d swap=%d color=%p(fmt=%u,s=%u) depth=%p(fmt=%u,s=%u) vel=%p(fmt=%u,s=%u)",
                                     d2Seq, f1Frame, commandBuffer, activeRp, activeFb, rw, rh, draws,
                                     hasIndirectCnt ? 1 : 0, nativeQuarterShifted ? 1 : 0,
                                     rpCandidate ? 1 : 0, colorIsSwapchain ? 1 : 0,
                                     f1ColorImg, f1CMeta.format, f1CMeta.samples,
                                     f1DepthImg, f1DMeta.format, f1DMeta.samples,
                                     f1VelImg, f1VMeta.format, f1VMeta.samples);
                    }
                }
            }

            if (!isScenePass && !g_loggedFirstScenePassSuccess.load(std::memory_order_relaxed) &&
                rw >= 640u && rh >= 360u && draws >= 10u) {
                static std::atomic<uint32_t> s_diagNonSceneLogs{ 0 };
                if (s_diagNonSceneLogs.fetch_add(1, std::memory_order_relaxed) < 25u) {
                    const VulkanImageMetadata cMeta = LookupImageMetadata(gameColorImage);
                    const VulkanImageMetadata dMeta = LookupImageMetadata(gameDepthImage);
                    CBR_LOG_INFO("[DIAG] Non-CBR pass: rp=%p fb=%p extent=%ux%u draws=%u indirectCnt=%d downscaled=%d rpCand=%d swapchain=%d color=%p(fmt=%u,s=%u,u=0x%X) depth=%p(fmt=%u,s=%u,u=0x%X)",
                                 activeRp, activeFb, rw, rh, draws, hasIndirectCnt ? 1 : 0, downscaled ? 1 : 0,
                                 rpCandidate ? 1 : 0, colorIsSwapchain ? 1 : 0,
                                 gameColorImage, cMeta.format, cMeta.samples, cMeta.usage,
                                 gameDepthImage, dMeta.format, dMeta.samples, dMeta.usage);
                }
            }

            if (rpCandidate && !colorIsSwapchain && rw >= 640u && rh >= 360u && draws >= 1u &&
                !g_diagHdrExhausted.load(std::memory_order_relaxed)) {
                const uint32_t manyDraws = (draws >= 10u) ? 1u : 0u;
                bool shouldLogHdr = false;
                {
                    std::lock_guard<std::mutex> diagLock(g_diagHdrMutex);
                    bool seen = false;
                    for (uint32_t i = 0; i < g_diagHdrCount; ++i) {
                        if (g_diagHdrEntries[i].rp == activeRp &&
                            g_diagHdrEntries[i].w == rw &&
                            g_diagHdrEntries[i].h == rh &&
                            g_diagHdrEntries[i].manyDraws == manyDraws) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen && g_diagHdrCount < kMaxDiagHdrEntries) {
                        g_diagHdrEntries[g_diagHdrCount++] = { activeRp, rw, rh, manyDraws };
                        shouldLogHdr = true;
                        if (g_diagHdrCount >= kMaxDiagHdrEntries) {
                            g_diagHdrExhausted.store(true, std::memory_order_release);
                        }
                    }
                }
                if (shouldLogHdr) {
                    void* diagColorImg = gameColorImage;
                    void* diagDepthImg = gameDepthImage;
                    if (!diagColorImg && activeFb) {
                        const ResolvedSceneAttachments fbFallback = ResolveFramebufferAttachments(activeFb, activeRp);
                        diagColorImg = fbFallback.colorImage;
                        if (!diagDepthImg) diagDepthImg = fbFallback.depthImage;
                    }
                    const VulkanImageMetadata hdrColorMeta = LookupImageMetadata(diagColorImg);
                    const VulkanImageMetadata hdrDepthMeta = LookupImageMetadata(diagDepthImg);
                    CBR_LOG_INFO("[DIAG-HDR] HDR candidate: rp=%p fb=%p extent=%ux%u draws=%u indirectCnt=%d downscaled=%d scene=%d color=%p(fmt=%u,s=%u,u=0x%X) depth=%p(fmt=%u,s=%u,u=0x%X)",
                                 activeRp, activeFb, rw, rh, draws, hasIndirectCnt ? 1 : 0, downscaled ? 1 : 0,
                                 isScenePass ? 1 : 0,
                                 diagColorImg, hdrColorMeta.format, hdrColorMeta.samples, hdrColorMeta.usage,
                                 diagDepthImg, hdrDepthMeta.format, hdrDepthMeta.samples, hdrDepthMeta.usage);
                }
            }

            // H-01 confirmation gate (runs before the dispatch branches below).
            // Restrict to the full-res downscale path ONLY: nativeQuarter executes many
            // distinct VkRenderPass handles per frame, so per-pass streaks there would
            // either never confirm or pin a non-HDR G-Buffer pass seen 3x in one frame.
            bool scenePassConfirmed = true;
            // Dynamic rendering (activeRp == nullptr): key the streak on the
            // scene color image so qualification is not bypassed entirely.
            void* const confirmId = activeRp ? activeRp : gameColorImage;
            if (isScenePass && !nativeQuarter && !colorIsSwapchain && confirmId) {
                void* verifiedRpNow = g_verifiedSceneRenderPass.load(std::memory_order_acquire);
                const uint64_t forcedRp = CBREngine::Get().GetCachedFrameConfig().forcedSceneRenderPassHandle;
                const bool userPinned = (forcedRp != 0u && forcedRp == reinterpret_cast<uint64_t>(confirmId));
                if (!userPinned && verifiedRpNow != confirmId) {
                    const uint32_t curFrameH01 = CBREngine::Get().GetCurrentFrameIndex();
                    uint32_t streak = 1u;
                    if (g_candidateSceneRenderPass.load(std::memory_order_acquire) == confirmId) {
                        if (g_candidateSceneRpLastFrame.load(std::memory_order_acquire) == curFrameH01) {
                            streak = g_candidateSceneRpStreak.load(std::memory_order_acquire); // same frame: no increment
                        } else {
                            g_candidateSceneRpLastFrame.store(curFrameH01, std::memory_order_release);
                            streak = g_candidateSceneRpStreak.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                        }
                    } else {
                        g_candidateSceneRenderPass.store(confirmId, std::memory_order_release);
                        g_candidateSceneRpStreak.store(1u, std::memory_order_release);
                        g_candidateSceneRpLastFrame.store(curFrameH01, std::memory_order_release);
                    }
                    if (streak < 3u) {
                        scenePassConfirmed = false;
                        isScenePass = false; // fail open: native rendering until confirmed
                    } else {
                        g_verifiedSceneRenderPass.store(confirmId, std::memory_order_release);
                        CBR_LOG_INFO("Scene render pass confirmed after %u consecutive frames (rp=%p) and pinned. Set ForcedSceneRenderPassHandle=%llu to override.", streak, confirmId, static_cast<unsigned long long>(reinterpret_cast<uint64_t>(confirmId)));
                    }
                }
            }

            // Require an actual quarter downscale for this pass instance: a merely
            // extent-matching (full-res) pass must fail open to native rendering
            // instead of reconstructing from full-resolution input as if it were
            // quarter-resolution checkerboard data. The downscale paths above now
            // only fire when this dispatch is certain to be reached (H-01), so
            // the two gates cannot diverge in either direction.
            if (isScenePass && downscaled && !colorIsSwapchain) {
                if (activeRp) {
                    g_verifiedSceneRenderPass.store(activeRp, std::memory_order_release);
                }
                if (!gameColorImage && activeFb) {
                    const ResolvedSceneAttachments fallback = ResolveFramebufferAttachments(activeFb, activeRp);
                    gameColorImage = fallback.colorImage;
                    gameResolveColorImage = fallback.resolveColorImage;
                    gameDepthImage = fallback.depthImage;
                    gameVelocityImage = fallback.velocityImage;
                    colorAspect = fallback.colorAspect;
                    depthAspect = fallback.depthAspect;
                    velocityAspect = fallback.velocityAspect;
                    colorFinalLayout = fallback.colorFinalLayout;
                    resolveFinalLayout = fallback.resolveFinalLayout;
                    depthFinalLayout = fallback.depthFinalLayout;
                    velocityFinalLayout = fallback.velocityFinalLayout;
                    colorIsSwapchain = fallback.colorIsSwapchain;
                }

                if (colorIsSwapchain) {
                    static std::atomic<bool> s_warnedSwapchainPass{ false };
                    if (!s_warnedSwapchainPass.exchange(true)) {
                        CBR_LOG_WARN("Skipping CBR capture/blit on swapchain backbuffer pass inside vkCmdEndRenderPass (Item C-04).");
                    }
                    return;
                }

                if (!gameVelocityImage) {
                    const uint32_t curFrameVel = CBREngine::Get().GetCurrentFrameIndex();
                    std::lock_guard<std::mutex> velLock(g_nativeQuarterMutex);
                    if (g_frameVelocity.image && g_frameVelocity.frameIndex == curFrameVel) {
                        gameVelocityImage = g_frameVelocity.image;
                        velocityAspect = g_frameVelocity.aspect;
                        velocityFinalLayout = g_frameVelocity.layout;
                    }
                }

                auto& rtm = RenderTargetManager::Get();
                if (rtm.AreVulkanResourcesCreated() && !CBREngine::Get().HasDispatchedThisFrame()) {
                    const auto& res = rtm.GetVulkanResources();
                    const auto dims = rtm.GetDimensions();

                    // Step 1: Copy compatible offscreen scene geometry attachments into quarterColor, quarterDepth, and velocity (Item C-01)
                    bool copiedColor = false;
                    bool copiedDepth = false;
                    if (!PrepareAndCopyQuarterInputs(commandBuffer,
                                                     gameColorImage, colorAspect, colorFinalLayout,
                                                     gameDepthImage, depthAspect, depthFinalLayout,
                                                     gameVelocityImage, velocityAspect, velocityFinalLayout,
                                                     copiedColor, copiedDepth)) {
                        static std::atomic<bool> s_warnedSkipPass{ false };
                        if (!s_warnedSkipPass.exchange(true)) {
                            CBR_LOG_WARN("Skipping CBR reconstruction & blit: required attachments not copied (copiedColor=%d, copiedDepth=%d). Preserving native rendering.",
                                         copiedColor ? 1 : 0, copiedDepth ? 1 : 0);
                        }
                        return;
                    }

                    // Step 2: Transition layouts and execute CBR reconstruction compute dispatch
                    // H-06: gate the blit on actual dispatch success, not the claim flag
                    // (claim is consumed before dispatch; a failed dispatch must not blit stale history).
                    if (!CBREngine::Get().OnScenePassEnd(commandBuffer)) {
                        return;
                    }

                    // Step 3: Upscale and blit reconstructed full-resolution output back ONLY into the offscreen 1x scene HDR attachment (Item C-04).
                    // Never blit to a swapchain backbuffer or multi-sampled image, and never emit PRESENT_SRC_KHR mid-frame.
                    void* blitDst = gameResolveColorImage ? gameResolveColorImage : gameColorImage;
                    const uint32_t blitDstLayout = gameResolveColorImage ? resolveFinalLayout : colorFinalLayout;
                    const VulkanImageMetadata blitDstMeta = LookupImageMetadata(blitDst);
                    const bool blitSafe = rtm.ShouldBlitReconstructionToSceneColor(
                        blitDst, IsSwapchainImage(blitDst), rw, rh, blitDstMeta);
                    if (blitSafe) {
                        g_pendingResolveColorImage.store(nullptr, std::memory_order_release);
                        // DispatchVulkan writes historyColor[1 - activeSetIdx] and OnScenePassEnd() then swaps ping-pong state,
                        // so GetCurrentHistoryIndex() here is the just-written reconstructed history buffer (Item C-02).
                        const uint32_t justWrittenIdx = rtm.GetCurrentHistoryIndex() & 1u;
                        void* blitSource = res.historyColor[justWrittenIdx].image ? res.historyColor[justWrittenIdx].image : res.outputColor.image;
                        const uint32_t blitSrcLayout = rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, blitSource);
                        ReconstructionPass::BlitToImage(
                            commandBuffer,
                            blitSource,
                            blitDst,
                            dims.fullWidth, dims.fullHeight,
                            dims.fullWidth, dims.fullHeight,
                            blitDstLayout,
                            blitSrcLayout,
                            blitDstLayout
                        );
                    } else if (gameColorImage && !gameResolveColorImage) {
                        // Game rendered 2x MSAA without inline resolve attachment; arm vkCmdResolveImage to intercept (Item C-02)
                        // Defect #68: key the token by frame as well as image;
                        // a resolve recorded in a later frame must not consume
                        // a stale token (it falls through to the native resolve).
                        g_pendingResolveFrame.store(CBREngine::Get().GetCurrentFrameIndex(), std::memory_order_release);
                        g_pendingResolveColorImage.store(gameColorImage, std::memory_order_release);
                    }

                    if (!g_loggedFirstScenePassSuccess.exchange(true, std::memory_order_relaxed)) {
                        CBR_LOG_INFO("First CBR scene pass executed! rp=%p extent=%ux%u draws=%u downscaled=%d blitSafe=%d vel=%d",
                                     activeRp, rw, rh, draws, downscaled ? 1 : 0, blitSafe ? 1 : 0, gameVelocityImage ? 1 : 0);
                    }
                }
            } else if (nativeQuarter && scenePassConfirmed && !downscaled && !colorIsSwapchain && draws >= 1u) {
                if (!gameColorImage && activeFb) {
                    const ResolvedSceneAttachments fallback = ResolveFramebufferAttachments(activeFb, activeRp);
                    gameColorImage = fallback.colorImage;
                    gameResolveColorImage = fallback.resolveColorImage;
                    gameDepthImage = fallback.depthImage;
                    gameVelocityImage = fallback.velocityImage;
                    colorAspect = fallback.colorAspect;
                    depthAspect = fallback.depthAspect;
                    velocityAspect = fallback.velocityAspect;
                    colorFinalLayout = fallback.colorFinalLayout;
                    resolveFinalLayout = fallback.resolveFinalLayout;
                    depthFinalLayout = fallback.depthFinalLayout;
                    velocityFinalLayout = fallback.velocityFinalLayout;
                    colorIsSwapchain = fallback.colorIsSwapchain;
                }
                if (!colorIsSwapchain) {
                    const auto nqDims = RenderTargetManager::Get().GetDimensions();
                    void* effectiveColor = (nqDims.msaaSamples == 2u && gameColorImage)
                        ? gameColorImage
                        : (gameResolveColorImage ? gameResolveColorImage : gameColorImage);
                    const uint32_t effectiveColorLayout = (effectiveColor == gameResolveColorImage && gameResolveColorImage)
                        ? resolveFinalLayout
                        : colorFinalLayout;
                    const VulkanImageMetadata cMeta = LookupImageMetadata(effectiveColor);
                    const VulkanImageMetadata dMeta = LookupImageMetadata(gameDepthImage);
                    const VulkanImageMetadata vMeta = LookupImageMetadata(gameVelocityImage);

                    const bool sampleMatch = (nqDims.msaaSamples == 2u) ? (cMeta.samples == 2u) : (cMeta.samples <= 1u);
                    const bool isHdrScenePass = (effectiveColor != nullptr) && (gameDepthImage != nullptr) &&
                                                IsHdrColorFormat(static_cast<int32_t>(cMeta.format)) &&
                                                sampleMatch;
                    void* velCandidate = nullptr;
                    uint32_t velCandAspect = velocityAspect;
                    uint32_t velCandLayout = velocityFinalLayout;
                    uint32_t velCandFormat = 0u;
                    auto isAllowedVelSource = [&](const VulkanImageMetadata& vm) -> bool {
                        if (vm.samples <= 1u) return true;
                        return (nqDims.msaaSamples == 2u && vm.format == 83u && (vm.samples == 2u || vm.samples == 4u));
                    };
                    if (gameVelocityImage && IsVelocityCandidateFormat(static_cast<int32_t>(vMeta.format)) && isAllowedVelSource(vMeta)) {
                        velCandidate = gameVelocityImage;
                        velCandFormat = vMeta.format;
                    } else if (effectiveColor && IsVelocityCandidateFormat(static_cast<int32_t>(cMeta.format)) && isAllowedVelSource(cMeta)) {
                        velCandidate = effectiveColor;
                        velCandAspect = colorAspect;
                        velCandLayout = effectiveColorLayout;
                        velCandFormat = cMeta.format;
                    } else if (gameResolveColorImage) {
                        const VulkanImageMetadata rMeta = LookupImageMetadata(gameResolveColorImage);
                        if (IsVelocityCandidateFormat(static_cast<int32_t>(rMeta.format)) && isAllowedVelSource(rMeta)) {
                            velCandidate = gameResolveColorImage;
                            velCandAspect = colorAspect;
                            velCandLayout = resolveFinalLayout;
                            velCandFormat = rMeta.format;
                        }
                    }

                    if (isHdrScenePass || velCandidate) {
                        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
                        std::lock_guard<std::mutex> lock(g_nativeQuarterMutex);
                        if (g_nativeQuarterFrame.frameIndex != curFrame) {
                            g_nativeQuarterFrame = {};
                            g_nativeQuarterFrame.frameIndex = curFrame;
                        }
                        if (velCandidate &&
                            (g_frameVelocity.frameIndex != curFrame || g_frameVelocity.format != 83u || velCandFormat == 83u)) {
                            g_frameVelocity.image = velCandidate;
                            g_frameVelocity.aspect = velCandAspect;
                            g_frameVelocity.layout = velCandLayout;
                            g_frameVelocity.format = velCandFormat;
                            g_frameVelocity.frameIndex = curFrame;
                        }
                        if (!g_nativeQuarterFrame.consumed) {
                            if (isHdrScenePass) {
                                g_nativeQuarterFrame.colorImage = effectiveColor;
                                g_nativeQuarterFrame.depthImage = gameDepthImage;
                                g_nativeQuarterFrame.colorAspect = colorAspect;
                                g_nativeQuarterFrame.depthAspect = depthAspect;
                                g_nativeQuarterFrame.colorFinalLayout = effectiveColorLayout;
                                g_nativeQuarterFrame.depthFinalLayout = depthFinalLayout;
                                g_nativeQuarterFrame.colorFormat = cMeta.format;
                                g_nativeQuarterFrame.depthFormat = dMeta.format;
                                g_nativeQuarterFrame.colorSamples = cMeta.samples;
                                g_nativeQuarterFrame.depthSamples = dMeta.samples;
                                g_nativeQuarterFrame.hasScenePass = true;
                            }
                            if (velCandidate &&
                                (!g_nativeQuarterFrame.velocityImage || g_nativeQuarterFrame.velocityFormat != 83u || velCandFormat == 83u)) {
                                g_nativeQuarterFrame.velocityImage = velCandidate;
                                g_nativeQuarterFrame.velocityAspect = velCandAspect;
                                g_nativeQuarterFrame.velocityFinalLayout = velCandLayout;
                                g_nativeQuarterFrame.velocityFormat = velCandFormat;
                            }
                        }
                    }
                }
            }
        } catch (...) {
        }
    }
}

void Hooked_vkCmdEndRenderPass(void* commandBuffer) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdEndRenderPass) return;
    HandleEndRenderPassCommon(commandBuffer, [&]() {
        g_Original_vkCmdEndRenderPass(commandBuffer);
    });
}

void Hooked_vkCmdEndRenderPass2(void* commandBuffer, const void* pSubpassEndInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdEndRenderPass2) return;
    HandleEndRenderPassCommon(commandBuffer, [&]() {
        g_Original_vkCmdEndRenderPass2(commandBuffer, pSubpassEndInfo);
    });
}

void Hooked_vkCmdEndRenderPass2KHR(void* commandBuffer, const void* pSubpassEndInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdEndRenderPass2KHR) return;
    HandleEndRenderPassCommon(commandBuffer, [&]() {
        g_Original_vkCmdEndRenderPass2KHR(commandBuffer, pSubpassEndInfo);
    });
}

void Hooked_vkCmdEndRendering(void* commandBuffer) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdEndRendering) return;
    HandleEndRenderPassCommon(commandBuffer, [&]() {
        g_Original_vkCmdEndRendering(commandBuffer);
    });
}

void Hooked_vkCmdEndRenderingKHR(void* commandBuffer) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdEndRenderingKHR) return;
    HandleEndRenderPassCommon(commandBuffer, [&]() {
        g_Original_vkCmdEndRenderingKHR(commandBuffer);
    });
}

void Hooked_vkCmdResolveImage(void* commandBuffer, void* srcImage, uint32_t srcImageLayout, void* dstImage, uint32_t dstImageLayout, uint32_t regionCount, const void* pRegions) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdResolveImage) return;

    if ((!g_diagF1Cap.done.load(std::memory_order_relaxed) || !g_diag2xCap.done.load(std::memory_order_relaxed)) &&
        CBREngine::Get().IsEnabled()) {
        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
        uint32_t f1Seq = 0;
        uint32_t d2Seq = 0;
        const bool logF1 = !g_diagF1Cap.done.load(std::memory_order_relaxed) && TryReserveDiagF1Line(curFrame, f1Seq);
        const bool log2x = !g_diag2xCap.done.load(std::memory_order_relaxed) && TryReserveDiag2xLine(curFrame, d2Seq);
        if (logF1 || log2x) {
            const VulkanImageMetadata sMeta = LookupImageMetadata(srcImage);
            const VulkanImageMetadata dMeta = LookupImageMetadata(dstImage);
            if (logF1) {
                CBR_LOG_INFO("[DIAG-F1] #%03u RESOLVE: f=%u cmd=%p src=%p(%ux%u,s=%u,fmt=%u) -> dst=%p(%ux%u,s=%u,fmt=%u) regions=%u swapDst=%d",
                             f1Seq, curFrame, commandBuffer,
                             srcImage, sMeta.width, sMeta.height, sMeta.samples, sMeta.format,
                             dstImage, dMeta.width, dMeta.height, dMeta.samples, dMeta.format,
                             regionCount, IsSwapchainImage(dstImage) ? 1 : 0);
            }
            if (log2x) {
                CBR_LOG_INFO("[DIAG-2X] #%03u RESOLVE: f=%u cmd=%p src=%p(%ux%u,s=%u,fmt=%u) -> dst=%p(%ux%u,s=%u,fmt=%u) regions=%u swapDst=%d",
                             d2Seq, curFrame, commandBuffer,
                             srcImage, sMeta.width, sMeta.height, sMeta.samples, sMeta.format,
                             dstImage, dMeta.width, dMeta.height, dMeta.samples, dMeta.format,
                             regionCount, IsSwapchainImage(dstImage) ? 1 : 0);
            }
        }
    }

    if (CBREngine::Get().IsEnabled() && srcImage) {
        void* pending = g_pendingResolveColorImage.load(std::memory_order_acquire);
        const uint32_t pendingFrame = g_pendingResolveFrame.load(std::memory_order_acquire);
        if (pending && srcImage == pending &&
            pendingFrame == CBREngine::Get().GetCurrentFrameIndex()) {
            // P1-08: peek only — the token is cleared below solely when the
            // blit-back is actually taken, so a failed eligibility check
            // does not permanently lose this frame's blit-back.
            auto& rtm = RenderTargetManager::Get();
            if (rtm.AreVulkanResourcesCreated()) {
                const auto& res = rtm.GetVulkanResources();
                const auto dims = rtm.GetDimensions();
                const uint32_t justWrittenIdx = rtm.GetCurrentHistoryIndex() & 1u;
                void* blitSource = res.historyColor[justWrittenIdx].image ? res.historyColor[justWrittenIdx].image : res.outputColor.image;
                if (blitSource && dstImage && dstImageLayout != 0u && regionCount == 1u && !IsSwapchainImage(dstImage)) {
                    const uint32_t blitSrcLayout = rtm.GetVulkanImageLayoutForCmdBuffer(commandBuffer, blitSource);
                    const VulkanImageMetadata dstMeta = LookupImageMetadata(dstImage);
                    constexpr uint32_t kTransferDstBit = 0x00000002u;
                    if (dstMeta.width > 0u && dstMeta.height > 0u &&
                        dstMeta.samples <= 1u &&
                        (dstMeta.usage & kTransferDstBit) != 0u &&
                        !RenderTargetManager::IsVulkanDepthFormat(static_cast<int32_t>(dstMeta.format)) &&
                        rtm.ShouldBlitReconstructionToSceneColor(dstImage, false, dims.fullWidth, dims.fullHeight, dstMeta)) {
                        g_pendingResolveColorImage.store(nullptr, std::memory_order_release); // P1-08: consume only on taken blit
                        ReconstructionPass::BlitToImage(
                            commandBuffer,
                            blitSource,
                            dstImage,
                            dims.fullWidth, dims.fullHeight,
                            dstMeta.width, dstMeta.height,
                            dstImageLayout,
                            blitSrcLayout,
                            dstImageLayout
                        );
                        return;
                    }
                }
            }
        }
    }

    g_Original_vkCmdResolveImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
}

void Hooked_vkCmdSetSampleLocationsEXT(void* commandBuffer, const MinimalVkSampleLocationsInfoEXT* pSampleLocationsInfo) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCmdSetSampleLocationsEXT) return;

    if (CBREngine::Get().IsEnabled() && g_extSampleLocationsActive.load(std::memory_order_acquire)) {
        const auto config = CBREngine::Get().GetCachedFrameConfig();
        if (config.samplingStrategy == SamplingStrategy::StrategyB &&
            CBREngine::Get().IsCandidatePassActive(commandBuffer)) {
            const uint32_t currentFrame = CBREngine::Get().GetCurrentFrameIndex();
            MinimalVkSampleLocationsInfoEXT sampleInfo{};
            MinimalVkSampleLocationEXT sampleLocs[2]{};
            ConfigureCheckerboardSampleLocations(currentFrame, sampleInfo, sampleLocs);
            g_Original_vkCmdSetSampleLocationsEXT(commandBuffer, &sampleInfo);
            return;
        }
    }

    g_Original_vkCmdSetSampleLocationsEXT(commandBuffer, pSampleLocationsInfo);
}

int Hooked_vkCreateGraphicsPipelines(void* device, void* pipelineCache, uint32_t createInfoCount,
                                     const MinimalVkGraphicsPipelineCreateInfo* pCreateInfos,
                                     const void* pAllocator, void** pPipelines) {
    if (!g_Original_vkCreateGraphicsPipelines) {
        return kVkErrorInitializationFailed;
    }

    const auto psoConfig = ConfigManager::Get().GetConfig();
    const bool wireStrategyBPso = (psoConfig.samplingStrategy == SamplingStrategy::StrategyB) &&
                                  !ReconstructionPass::Get().IsForcingStrategyA();
    if (CBREngine::Get().IsEnabled() &&
        (g_sampleRateShadingActive.load(std::memory_order_acquire) || wireStrategyBPso) &&
        psoConfig.msaaSamples == 2u &&
        pCreateInfos && createInfoCount > 0u && createInfoCount <= 4096u) {
        constexpr uint32_t kVkStructureTypeGraphicsPipelineCreateInfo = 28u;
        constexpr uint32_t kVkStructureTypePipelineMultisampleStateCreateInfo = 24u;
        constexpr uint32_t kVkStructureTypePipelineDepthStencilStateCreateInfo = 25u;
        constexpr uint32_t kVkStructureTypePipelineColorBlendStateCreateInfo = 26u;
        constexpr uint32_t kVkDynamicStateDepthWriteEnable = 1000267007u;
        static constexpr MinimalVkSampleLocationEXT kDefaultStrategyBLocations[2] = {
            { 0.75f, 0.75f }, { 0.25f, 0.25f }
        };
        bool anyModified = false;
        uint32_t modCountBatch = 0u;
        uint32_t scopedOutBatch = 0u;
        std::vector<MinimalVkGraphicsPipelineCreateInfo> modInfos(createInfoCount);
        std::vector<MinimalVkPipelineMultisampleStateCreateInfo> modMs(createInfoCount);
        std::vector<MinimalVkPipelineSampleLocationsStateCreateInfoEXT> modSampleLocs(createInfoCount);
        std::vector<MinimalVkPipelineSampleLocationsStateCreateInfoEXT> modExistingLocs(createInfoCount);
        std::vector<MinimalVkPipelineDynamicStateCreateInfo> modDynInfos(createInfoCount);
        std::vector<std::vector<uint32_t>> modDynStates(createInfoCount);

        for (uint32_t i = 0u; i < createInfoCount; ++i) {
            modInfos[i] = pCreateInfos[i];
            if (modInfos[i].sType == kVkStructureTypeGraphicsPipelineCreateInfo &&
                modInfos[i].pMultisampleState != nullptr) {
                std::memcpy(&modMs[i], modInfos[i].pMultisampleState, sizeof(MinimalVkPipelineMultisampleStateCreateInfo));
                if (modMs[i].sType == kVkStructureTypePipelineMultisampleStateCreateInfo &&
                    modMs[i].rasterizationSamples == kVkSampleCount2Bit) {
                    g_pso2xTotalCount.fetch_add(1u, std::memory_order_relaxed);
                    bool dynamicViewport = false;
                    bool dynamicDepthWrite = false;
                    bool hasDynamicSampleLoc = false;
                    if (modInfos[i].pDynamicState != nullptr) {
                        MinimalVkPipelineDynamicStateCreateInfo dynInfo{};
                        std::memcpy(&dynInfo, modInfos[i].pDynamicState, sizeof(dynInfo));
                        constexpr uint32_t kVkStructureTypePipelineDynamicStateCreateInfo = 27u;
                        constexpr uint32_t kVkDynamicStateViewportWithCount = 1000267003u;
                        if (dynInfo.sType == kVkStructureTypePipelineDynamicStateCreateInfo &&
                            dynInfo.dynamicStateCount > 0u && dynInfo.dynamicStateCount <= 64u &&
                            dynInfo.pDynamicStates != nullptr) {
                            for (uint32_t dIdx = 0u; dIdx < dynInfo.dynamicStateCount; ++dIdx) {
                                uint32_t dynState = 0u;
                                std::memcpy(&dynState, &dynInfo.pDynamicStates[dIdx], sizeof(dynState));
                                if (dynState == kVkDynamicStateViewport || dynState == kVkDynamicStateViewportWithCount) {
                                    dynamicViewport = true;
                                } else if (dynState == kVkDynamicStateDepthWriteEnable) {
                                    dynamicDepthWrite = true;
                                } else if (dynState == kVkDynamicStateSampleLocationsEXT) {
                                    hasDynamicSampleLoc = true;
                                }
                            }
                        }
                    }
                    if (!dynamicViewport && modInfos[i].pViewportState != nullptr) {
                        g_pso2xStaticViewportCount.fetch_add(1u, std::memory_order_relaxed);
                    }

                    bool isGeometryPipeline = true;
                    if (psoConfig.scopeSampleRateShading) {
                        bool depthWrites = dynamicDepthWrite;
                        if (!depthWrites && modInfos[i].pDepthStencilState != nullptr) {
                            MinimalVkPipelineDepthStencilStateCreateInfo ds{};
                            std::memcpy(&ds, modInfos[i].pDepthStencilState, sizeof(ds));
                            if (ds.sType == kVkStructureTypePipelineDepthStencilStateCreateInfo && ds.depthWriteEnable != 0u) {
                                depthWrites = true;
                            }
                        }
                        bool mrtColors = false;
                        bool allColorBlended = false;
                        bool hasColorAttachment = false;
                        bool hasColorBlendInfo = false;
                        if (modInfos[i].pColorBlendState != nullptr) {
                            MinimalVkPipelineColorBlendStateCreateInfo cb{};
                            std::memcpy(&cb, modInfos[i].pColorBlendState, sizeof(cb));
                            if (cb.sType == kVkStructureTypePipelineColorBlendStateCreateInfo) {
                                hasColorBlendInfo = true;
                                if (cb.attachmentCount > 0u) {
                                    hasColorAttachment = true;
                                }
                                if (cb.attachmentCount >= 2u) {
                                    mrtColors = true;
                                }
                                if (cb.attachmentCount > 0u && cb.attachmentCount <= 16u && cb.pAttachments != nullptr) {
                                    allColorBlended = true;
                                    const auto* attBytes = static_cast<const uint8_t*>(cb.pAttachments);
                                    for (uint32_t a = 0u; a < cb.attachmentCount; ++a) {
                                        uint32_t blendEnable = 0u;
                                        std::memcpy(&blendEnable, attBytes + a * 32u, sizeof(blendEnable));
                                        if (blendEnable == 0u) {
                                            allColorBlended = false;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        bool rpHdr2x = false;
                        bool hasRenderPassInfo = false;
                        if (modInfos[i].renderPass != nullptr) {
                            std::lock_guard<std::mutex> rpLock(g_attachmentMutex);
                            auto rpIt = g_renderPasses.find(modInfos[i].renderPass);
                            if (rpIt != g_renderPasses.end()) {
                                hasRenderPassInfo = true;
                                if (rpIt->second.colorCount > 0u) {
                                    hasColorAttachment = true;
                                }
                                if (rpIt->second.colorCount >= 2u) {
                                    mrtColors = true;
                                }
                                if (rpIt->second.hasHdrColor && rpIt->second.hasMsaa2x) {
                                    rpHdr2x = true;
                                }
                            }
                        }
                        if (!hasColorBlendInfo && !hasRenderPassInfo) {
                            hasColorAttachment = true;
                        }
                        const bool alphaToCoverage = (modMs[i].alphaToCoverageEnable != 0u);
                        const bool needsHdr2xSampleShading = rpHdr2x && !allColorBlended;
                        const bool hasInspectableState = (modInfos[i].pDepthStencilState != nullptr) ||
                                                         hasColorBlendInfo ||
                                                         hasRenderPassInfo;
                        if (hasInspectableState && !(depthWrites && hasColorAttachment) &&
                            !mrtColors && !alphaToCoverage && !needsHdr2xSampleShading) {
                            isGeometryPipeline = false;
                            ++scopedOutBatch;
                            g_pso2xExcludedCount.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }

                    if (wireStrategyBPso && isGeometryPipeline) {
                        // If the game already chained a sample-locations node, reuse a copy
                        // of it (enable=1) instead of inserting a duplicate sType node.
                        bool hasExistingLocNode = false;
                        bool existingLocAtHead = false;
                        {
                            const void* scanNode = modMs[i].pNext;
                            for (int hop = 0; hop < 64 && scanNode != nullptr; ++hop) {
                                uint32_t nodeSType = 0u;
                                std::memcpy(&nodeSType, scanNode, sizeof(nodeSType));
                                struct MinimalVkBaseNode { uint32_t sType; const void* pNext; };
                                MinimalVkBaseNode baseNode{};
                                std::memcpy(&baseNode, scanNode, sizeof(baseNode));
                                if (nodeSType == kVkStructureTypePipelineSampleLocationsStateCreateInfoEXT) {
                                    std::memcpy(&modExistingLocs[i], scanNode, sizeof(modExistingLocs[i]));
                                    hasExistingLocNode = true;
                                    existingLocAtHead = (hop == 0);
                                    break;
                                }
                                scanNode = baseNode.pNext;
                            }
                        }
                        if (hasExistingLocNode && existingLocAtHead) {
                            modExistingLocs[i].sampleLocationsEnable = 1u;
                            modMs[i].pNext = &modExistingLocs[i];
                        } else if (hasExistingLocNode) {
                            // Existing node sits behind other pNext structs we cannot safely
                            // copy/rebuild generically — leave the chain untouched.
                        } else {
                            modSampleLocs[i].sType = kVkStructureTypePipelineSampleLocationsStateCreateInfoEXT;
                            modSampleLocs[i].pNext = modMs[i].pNext;
                            modSampleLocs[i].sampleLocationsEnable = 1u;
                            modSampleLocs[i].sampleLocationsInfo.sType = kVkStructureTypeSampleLocationsInfoEXT;
                            modSampleLocs[i].sampleLocationsInfo.pNext = nullptr;
                            modSampleLocs[i].sampleLocationsInfo.sampleLocationsPerPixel = kVkSampleCount2Bit;
                            modSampleLocs[i].sampleLocationsInfo.sampleLocationGridSize = { 1u, 1u };
                            modSampleLocs[i].sampleLocationsInfo.sampleLocationsCount = 2u;
                            modSampleLocs[i].sampleLocationsInfo.pSampleLocations = kDefaultStrategyBLocations;
                            modMs[i].pNext = &modSampleLocs[i];
                        }
                        modInfos[i].pMultisampleState = &modMs[i];
                        if (!hasDynamicSampleLoc) {
                            constexpr uint32_t kVkStructureTypePipelineDynamicStateCreateInfo = 27u;
                            if (modInfos[i].pDynamicState != nullptr) {
                                std::memcpy(&modDynInfos[i], modInfos[i].pDynamicState, sizeof(modDynInfos[i]));
                                if (modDynInfos[i].sType == kVkStructureTypePipelineDynamicStateCreateInfo &&
                                    modDynInfos[i].dynamicStateCount > 0u && modDynInfos[i].dynamicStateCount <= 64u &&
                                    modDynInfos[i].pDynamicStates != nullptr) {
                                    modDynStates[i].assign(modDynInfos[i].pDynamicStates,
                                                           modDynInfos[i].pDynamicStates + modDynInfos[i].dynamicStateCount);
                                }
                            } else {
                                modDynInfos[i].sType = kVkStructureTypePipelineDynamicStateCreateInfo;
                            }
                            modDynStates[i].push_back(kVkDynamicStateSampleLocationsEXT);
                            modDynInfos[i].dynamicStateCount = static_cast<uint32_t>(modDynStates[i].size());
                            modDynInfos[i].pDynamicStates = modDynStates[i].data();
                            modInfos[i].pDynamicState = &modDynInfos[i];
                        }
                        anyModified = true;
                    }

                    if (g_sampleRateShadingActive.load(std::memory_order_acquire) &&
                        (modMs[i].sampleShadingEnable == 0u || modMs[i].minSampleShading < 0.99f)) {
                        if (isGeometryPipeline) {
                            modMs[i].sampleShadingEnable = 1u;
                            modMs[i].minSampleShading = 1.0f;
                            modInfos[i].pMultisampleState = &modMs[i];
                            anyModified = true;
                            ++modCountBatch;
                            g_pso2xShadedCount.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                    // (previously the else branch also incremented shadedCount — telemetry only)
                }
            }
        }

        if (scopedOutBatch > 0u) {
            static std::atomic<uint32_t> s_scopedOutTotal{ 0u };
            const uint32_t prev = s_scopedOutTotal.fetch_add(scopedOutBatch, std::memory_order_relaxed);
            if (prev == 0u) {
                CBR_LOG_INFO("Sony CBR: ScopeSampleRateShading excluded %u non-geometry 2x MSAA pipeline(s) (depthWrite=0, colorCount<=1).",
                             scopedOutBatch);
            }
        }

        if (anyModified) {
            const int res = g_Original_vkCreateGraphicsPipelines(device, pipelineCache, createInfoCount,
                                                                 modInfos.data(), pAllocator, pPipelines);
            if (res == 0) {
                static std::atomic<bool> s_loggedSampleShading{ false };
                if (!s_loggedSampleShading.exchange(true, std::memory_order_relaxed)) {
                    CBR_LOG_INFO("Sony CBR: Enabled per-sample shading (sampleShadingEnable=VK_TRUE, minSampleShading=1.0) on %u 2x MSAA geometry pipeline(s) (scoped=%d).",
                                 modCountBatch, psoConfig.scopeSampleRateShading ? 1 : 0);
                }
                return res;
            }
        }
    }

    return g_Original_vkCreateGraphicsPipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

int Hooked_vkCreateSampler(void* device, const MinimalVkSamplerCreateInfo* pCreateInfo, const void* pAllocator, void* pSampler) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_vkCreateSampler) {
        // Fail-open: resolve the real entry point directly instead of
        // failing the game's vkCreateSampler (null sampler downstream).
        if (device) {
            if (void* resolved = ResolveRawVkDeviceProc(device, "vkCreateSampler")) {
                g_Original_vkCreateSampler = reinterpret_cast<PFN_vkCreateSampler>(resolved);
            }
        }
    }
    if (!g_Original_vkCreateSampler) {
        return kVkErrorInitializationFailed; // -3 (was hardcoded -1 = VK_ERROR_OUT_OF_HOST_MEMORY)
    }
    const auto& config = ConfigManager::Get().GetConfig();
    g_samplerTotalCount.fetch_add(1u, std::memory_order_relaxed);
    // Item M-09: Validate sType == 31 (VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO) via memcpy before reading pCreateInfo
    constexpr uint32_t kVkStructureTypeSamplerCreateInfo = 31;
    uint32_t sType = 0;
    if (pCreateInfo) {
        std::memcpy(&sType, pCreateInfo, sizeof(uint32_t));
    }
    // Apply mipLodBias selectively to tiling mipmapped scene material samplers (both anisotropic and AF-off trilinear).
    // Excludes shadow comparison samplers (compareEnable != 0), unnormalized coords, and CLAMP_TO_EDGE LUT/mip chains.
    constexpr int32_t kVkFilterLinear = 1;
    constexpr int32_t kVkSamplerMipmapModeLinear = 1;
    constexpr int32_t kVkSamplerAddressModeRepeat = 0;
    constexpr int32_t kVkSamplerAddressModeMirroredRepeat = 1;
    // H-08: kill-switch gate — like every other mutation hook, biasing must stop
    // the moment CBR self-disables (e.g. late anti-cheat detection).
    if (CBREngine::Get().IsEnabled() && pCreateInfo && sType == kVkStructureTypeSamplerCreateInfo && config.mipLodBias != 0.0f) {
        const bool isRepeatTile =
            (pCreateInfo->addressModeU == kVkSamplerAddressModeRepeat || pCreateInfo->addressModeU == kVkSamplerAddressModeMirroredRepeat) &&
            (pCreateInfo->addressModeV == kVkSamplerAddressModeRepeat || pCreateInfo->addressModeV == kVkSamplerAddressModeMirroredRepeat);
        const bool isTrilinearOrAniso =
            (pCreateInfo->anisotropyEnable == 1u) ||
            (pCreateInfo->magFilter == kVkFilterLinear &&
             pCreateInfo->minFilter == kVkFilterLinear &&
             pCreateInfo->mipmapMode == kVkSamplerMipmapModeLinear);
        if (pCreateInfo->compareEnable == 0u &&
            pCreateInfo->unnormalizedCoordinates == 0u &&
            pCreateInfo->maxLod > 1.0f &&
            isRepeatTile &&
            isTrilinearOrAniso) {
            MinimalVkSamplerCreateInfo modifiedInfo = *pCreateInfo;
            modifiedInfo.mipLodBias += config.mipLodBias;
            if (g_samplerBiasAppliedCount.fetch_add(1u, std::memory_order_relaxed) == 0u) {
                CBR_LOG_INFO("Hooked_vkCreateSampler: Applied MipLodBias %.2f (aniso=%u, maxAniso=%.1f, maxLod=%.1f).",
                             config.mipLodBias, pCreateInfo->anisotropyEnable, pCreateInfo->maxAnisotropy, pCreateInfo->maxLod);
            }
            return g_Original_vkCreateSampler(device, &modifiedInfo, pAllocator, pSampler);
        }
    }
    return g_Original_vkCreateSampler(device, pCreateInfo, pAllocator, pSampler);
}

struct VkHookEntry {
    const char* name;
    void*       hookFn;
    void**      origSlot;
    bool        countsAsCore;
};

inline const VkHookEntry* GetDeviceVkHooks(size_t& outCount) {
    static const VkHookEntry kEntries[] = {
        { "vkCreateDevice",                     reinterpret_cast<void*>(&Hooked_vkCreateDevice),                     reinterpret_cast<void**>(&g_Original_vkCreateDevice),                     true  },
        { "vkDestroyDevice",                    reinterpret_cast<void*>(&Hooked_vkDestroyDevice),                    reinterpret_cast<void**>(&g_Original_vkDestroyDevice),                    false },
        { "vkCreateGraphicsPipelines",          reinterpret_cast<void*>(&Hooked_vkCreateGraphicsPipelines),          reinterpret_cast<void**>(&g_Original_vkCreateGraphicsPipelines),          false },
        { "vkQueuePresentKHR",                  reinterpret_cast<void*>(&Hooked_vkQueuePresentKHR),                  reinterpret_cast<void**>(&g_Original_vkQueuePresentKHR),                  true  },
        { "vkCreateSwapchainKHR",               reinterpret_cast<void*>(&Hooked_vkCreateSwapchainKHR),               reinterpret_cast<void**>(&g_Original_vkCreateSwapchainKHR),               true  },
        { "vkDestroySwapchainKHR",              reinterpret_cast<void*>(&Hooked_vkDestroySwapchainKHR),              reinterpret_cast<void**>(&g_Original_vkDestroySwapchainKHR),              true  },
        { "vkGetSwapchainImagesKHR",            reinterpret_cast<void*>(&Hooked_vkGetSwapchainImagesKHR),            reinterpret_cast<void**>(&g_Original_vkGetSwapchainImagesKHR),            true  },
        { "vkAcquireNextImageKHR",              reinterpret_cast<void*>(&Hooked_vkAcquireNextImageKHR),              reinterpret_cast<void**>(&g_Original_vkAcquireNextImageKHR),              true  },
        { "vkAcquireNextImage2KHR",             reinterpret_cast<void*>(&Hooked_vkAcquireNextImage2KHR),             reinterpret_cast<void**>(&g_Original_vkAcquireNextImage2KHR),             false },
        { "vkCmdSetViewport",                   reinterpret_cast<void*>(&Hooked_vkCmdSetViewport),                   reinterpret_cast<void**>(&g_Original_vkCmdSetViewport),                   true  },
        { "vkCmdSetScissor",                    reinterpret_cast<void*>(&Hooked_vkCmdSetScissor),                    reinterpret_cast<void**>(&g_Original_vkCmdSetScissor),                    true  },
        { "vkCmdSetViewportWithCount",          reinterpret_cast<void*>(&Hooked_vkCmdSetViewportWithCount),          reinterpret_cast<void**>(&g_Original_vkCmdSetViewportWithCount),          false },
        { "vkCmdSetViewportWithCountEXT",       reinterpret_cast<void*>(&Hooked_vkCmdSetViewportWithCountEXT),       reinterpret_cast<void**>(&g_Original_vkCmdSetViewportWithCountEXT),       false },
        { "vkCmdSetScissorWithCount",           reinterpret_cast<void*>(&Hooked_vkCmdSetScissorWithCount),           reinterpret_cast<void**>(&g_Original_vkCmdSetScissorWithCount),           false },
        { "vkCmdSetScissorWithCountEXT",        reinterpret_cast<void*>(&Hooked_vkCmdSetScissorWithCountEXT),        reinterpret_cast<void**>(&g_Original_vkCmdSetScissorWithCountEXT),        false },
        { "vkCmdBeginRenderPass",               reinterpret_cast<void*>(&Hooked_vkCmdBeginRenderPass),               reinterpret_cast<void**>(&g_Original_vkCmdBeginRenderPass),               true  },
        { "vkCmdEndRenderPass",                 reinterpret_cast<void*>(&Hooked_vkCmdEndRenderPass),                 reinterpret_cast<void**>(&g_Original_vkCmdEndRenderPass),                 true  },
        { "vkCmdBeginRenderPass2",              reinterpret_cast<void*>(&Hooked_vkCmdBeginRenderPass2),              reinterpret_cast<void**>(&g_Original_vkCmdBeginRenderPass2),              false },
        { "vkCmdEndRenderPass2",                reinterpret_cast<void*>(&Hooked_vkCmdEndRenderPass2),                reinterpret_cast<void**>(&g_Original_vkCmdEndRenderPass2),                false },
        { "vkCmdBeginRenderPass2KHR",           reinterpret_cast<void*>(&Hooked_vkCmdBeginRenderPass2KHR),           reinterpret_cast<void**>(&g_Original_vkCmdBeginRenderPass2KHR),           false },
        { "vkCmdEndRenderPass2KHR",             reinterpret_cast<void*>(&Hooked_vkCmdEndRenderPass2KHR),             reinterpret_cast<void**>(&g_Original_vkCmdEndRenderPass2KHR),             false },
        { "vkCmdBeginRendering",                reinterpret_cast<void*>(&Hooked_vkCmdBeginRendering),                reinterpret_cast<void**>(&g_Original_vkCmdBeginRendering),                false },
        { "vkCmdEndRendering",                  reinterpret_cast<void*>(&Hooked_vkCmdEndRendering),                  reinterpret_cast<void**>(&g_Original_vkCmdEndRendering),                  false },
        { "vkCmdBeginRenderingKHR",             reinterpret_cast<void*>(&Hooked_vkCmdBeginRenderingKHR),             reinterpret_cast<void**>(&g_Original_vkCmdBeginRenderingKHR),             false },
        { "vkCmdEndRenderingKHR",               reinterpret_cast<void*>(&Hooked_vkCmdEndRenderingKHR),               reinterpret_cast<void**>(&g_Original_vkCmdEndRenderingKHR),               false },
        { "vkBeginCommandBuffer",               reinterpret_cast<void*>(&Hooked_vkBeginCommandBuffer),               reinterpret_cast<void**>(&g_Original_vkBeginCommandBuffer),               false },
        { "vkEndCommandBuffer",                 reinterpret_cast<void*>(&Hooked_vkEndCommandBuffer),                 reinterpret_cast<void**>(&g_Original_vkEndCommandBuffer),                 false },
        { "vkCmdExecuteCommands",               reinterpret_cast<void*>(&Hooked_vkCmdExecuteCommands),               reinterpret_cast<void**>(&g_Original_vkCmdExecuteCommands),               false },
        { "vkCmdResolveImage",                  reinterpret_cast<void*>(&Hooked_vkCmdResolveImage),                  reinterpret_cast<void**>(&g_Original_vkCmdResolveImage),                  false },
        { "vkCmdDispatch",                      reinterpret_cast<void*>(&Hooked_vkCmdDispatch),                      reinterpret_cast<void**>(&g_Original_vkCmdDispatch),                      false },
        { "vkCmdBlitImage",                     reinterpret_cast<void*>(&Hooked_vkCmdBlitImage),                     reinterpret_cast<void**>(&g_Original_vkCmdBlitImage),                     false },
        { "vkCmdDraw",                          reinterpret_cast<void*>(&Hooked_vkCmdDraw),                          reinterpret_cast<void**>(&g_Original_vkCmdDraw),                          true  },
        { "vkCmdDrawIndexed",                   reinterpret_cast<void*>(&Hooked_vkCmdDrawIndexed),                   reinterpret_cast<void**>(&g_Original_vkCmdDrawIndexed),                   true  },
        { "vkCmdDrawIndirect",                  reinterpret_cast<void*>(&Hooked_vkCmdDrawIndirect),                  reinterpret_cast<void**>(&g_Original_vkCmdDrawIndirect),                  false },
        { "vkCmdDrawIndexedIndirect",           reinterpret_cast<void*>(&Hooked_vkCmdDrawIndexedIndirect),           reinterpret_cast<void**>(&g_Original_vkCmdDrawIndexedIndirect),           false },
        { "vkCmdDrawIndirectCount",             reinterpret_cast<void*>(&Hooked_vkCmdDrawIndirectCount),             reinterpret_cast<void**>(&g_Original_vkCmdDrawIndirectCount),             false },
        { "vkCmdDrawIndexedIndirectCount",      reinterpret_cast<void*>(&Hooked_vkCmdDrawIndexedIndirectCount),      reinterpret_cast<void**>(&g_Original_vkCmdDrawIndexedIndirectCount),      false },
        { "vkCmdDrawIndirectCountKHR",          reinterpret_cast<void*>(&Hooked_vkCmdDrawIndirectCountKHR),          reinterpret_cast<void**>(&g_Original_vkCmdDrawIndirectCountKHR),          false },
        { "vkCmdDrawIndexedIndirectCountKHR",   reinterpret_cast<void*>(&Hooked_vkCmdDrawIndexedIndirectCountKHR),   reinterpret_cast<void**>(&g_Original_vkCmdDrawIndexedIndirectCountKHR),   false },
        { "vkCmdSetSampleLocationsEXT",         reinterpret_cast<void*>(&Hooked_vkCmdSetSampleLocationsEXT),         reinterpret_cast<void**>(&g_Original_vkCmdSetSampleLocationsEXT),         false },
        { "vkCreateSampler",                    reinterpret_cast<void*>(&Hooked_vkCreateSampler),                    reinterpret_cast<void**>(&g_Original_vkCreateSampler),                    true  },
        { "vkCreateImage",                      reinterpret_cast<void*>(&Hooked_vkCreateImage),                      reinterpret_cast<void**>(&g_Original_vkCreateImage),                      true  },
        { "vkDestroyImage",                     reinterpret_cast<void*>(&Hooked_vkDestroyImage),                     reinterpret_cast<void**>(&g_Original_vkDestroyImage),                     true  },
        { "vkCreateImageView",                  reinterpret_cast<void*>(&Hooked_vkCreateImageView),                  reinterpret_cast<void**>(&g_Original_vkCreateImageView),                  true  },
        { "vkDestroyImageView",                 reinterpret_cast<void*>(&Hooked_vkDestroyImageView),                 reinterpret_cast<void**>(&g_Original_vkDestroyImageView),                 true  },
        { "vkCreateFramebuffer",                reinterpret_cast<void*>(&Hooked_vkCreateFramebuffer),                reinterpret_cast<void**>(&g_Original_vkCreateFramebuffer),                true  },
        { "vkDestroyFramebuffer",               reinterpret_cast<void*>(&Hooked_vkDestroyFramebuffer),               reinterpret_cast<void**>(&g_Original_vkDestroyFramebuffer),               true  },
        { "vkCreateRenderPass",                 reinterpret_cast<void*>(&Hooked_vkCreateRenderPass),                 reinterpret_cast<void**>(&g_Original_vkCreateRenderPass),                 true  },
        { "vkCreateRenderPass2",                reinterpret_cast<void*>(&Hooked_vkCreateRenderPass2),                reinterpret_cast<void**>(&g_Original_vkCreateRenderPass2),                true  },
        { "vkCreateRenderPass2KHR",             reinterpret_cast<void*>(&Hooked_vkCreateRenderPass2KHR),             reinterpret_cast<void**>(&g_Original_vkCreateRenderPass2KHR),             false },
        { "vkDestroyRenderPass",                reinterpret_cast<void*>(&Hooked_vkDestroyRenderPass),                reinterpret_cast<void**>(&g_Original_vkDestroyRenderPass),                true  }
    };
    outCount = sizeof(kEntries) / sizeof(kEntries[0]);
    return kEntries;
}

inline const VkHookEntry* GetInstanceVkHooks(size_t& outCount) {
    static const VkHookEntry kEntries[] = {
        { "vkEnumeratePhysicalDevices",              reinterpret_cast<void*>(&Hooked_vkEnumeratePhysicalDevices),              reinterpret_cast<void**>(&g_Original_vkEnumeratePhysicalDevices),              true },
        { "vkGetPhysicalDeviceProperties",           reinterpret_cast<void*>(&Hooked_vkGetPhysicalDeviceProperties),           reinterpret_cast<void**>(&g_Original_vkGetPhysicalDeviceProperties),           true },
        { "vkGetPhysicalDeviceMemoryProperties",     reinterpret_cast<void*>(&Hooked_vkGetPhysicalDeviceMemoryProperties),     reinterpret_cast<void**>(&g_Original_vkGetPhysicalDeviceMemoryProperties),     true }
    };
    outCount = sizeof(kEntries) / sizeof(kEntries[0]);
    return kEntries;
}

void* Hooked_vkGetDeviceProcAddr(void* device, const char* pName) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!pName || !g_Original_vkGetDeviceProcAddr) {
        return nullptr;
    }

    static std::atomic<bool> s_loggedFirstDevProc{ false };
    if (device && !s_loggedFirstDevProc.exchange(true, std::memory_order_relaxed)) {
        CBR_LOG_INFO("Hooked_vkGetDeviceProcAddr active (first device=%p, first proc='%s').", device, pName);
    }

    void* realProc = g_Original_vkGetDeviceProcAddr(device, pName);
    if (!realProc) {
        return nullptr;
    }

    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<void*>(&Hooked_vkGetDeviceProcAddr);
    }

    size_t count = 0;
    const VkHookEntry* entries = GetDeviceVkHooks(count);
    for (size_t i = 0; i < count; ++i) {
        if (std::strcmp(pName, entries[i].name) == 0) {
            std::lock_guard<std::mutex> lock(g_vkProcResolveMutex);
            if (!*entries[i].origSlot) {
                *entries[i].origSlot = realProc;
            }
            return entries[i].hookFn;
        }
    }
    return realProc;
}

void* Hooked_vkGetInstanceProcAddr(void* instance, const char* pName) {
    ScopedVulkanHookGuard hookGuard; // P0-6 in-flight tracking
    if (!pName || !g_Original_vkGetInstanceProcAddr) {
        return nullptr;
    }

    void* realProc = g_Original_vkGetInstanceProcAddr(instance, pName);
    if (!realProc) {
        return nullptr;
    }

    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<void*>(&Hooked_vkGetInstanceProcAddr);
    }

    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        std::lock_guard<std::mutex> lock(g_vkProcResolveMutex);
        if (!g_Original_vkGetDeviceProcAddr) {
            g_Original_vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(realProc);
        }
        return reinterpret_cast<void*>(&Hooked_vkGetDeviceProcAddr);
    }

    size_t devCount = 0;
    const VkHookEntry* devEntries = GetDeviceVkHooks(devCount);
    for (size_t i = 0; i < devCount; ++i) {
        if (std::strcmp(pName, devEntries[i].name) == 0) {
            std::lock_guard<std::mutex> lock(g_vkProcResolveMutex);
            if (!*devEntries[i].origSlot) {
                *devEntries[i].origSlot = realProc;
            }
            return devEntries[i].hookFn;
        }
    }

    size_t instCount = 0;
    const VkHookEntry* instEntries = GetInstanceVkHooks(instCount);
    for (size_t i = 0; i < instCount; ++i) {
        if (std::strcmp(pName, instEntries[i].name) == 0) {
            std::lock_guard<std::mutex> lock(g_vkProcResolveMutex);
            if (!*instEntries[i].origSlot) {
                *instEntries[i].origSlot = realProc;
            }
            return instEntries[i].hookFn;
        }
    }

    return realProc;
}

} // namespace

bool LookupTrackedVulkanImageMetadata(const void* vkImage,
                                      uint32_t& outFormat,
                                      uint32_t& outSamples,
                                      uint32_t& outUsage) {
    outFormat = 0u;
    outSamples = 0u;
    outUsage = 0u;
    if (!vkImage) return false;
    const VulkanImageMetadata meta = LookupImageMetadata(vkImage);
    if (meta.format == 0u && meta.width == 0u && meta.height == 0u && meta.samples == 0u && meta.usage == 0u) {
        return false;
    }
    outFormat = meta.format;
    outSamples = meta.samples;
    outUsage = meta.usage;
    return true;
}

bool HookManager::InstallVulkanHooks() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex); // P0-6/#54: serialize vs Shutdown/MH_Uninitialize
    HMODULE vulkanModule = GetModuleHandleA("vulkan-1.dll");
    if (!vulkanModule) {
        static std::atomic<bool> s_warnedMissing{ false };
        if (!s_warnedMissing.exchange(true)) {
            CBR_LOG_WARN("vulkan-1.dll not loaded in host process. Deferring Vulkan hooks.");
        }
        return false;
    }

    static std::atomic<bool> s_warnedFound{ false };
    if (!s_warnedFound.exchange(true)) {
        CBR_LOG_INFO("Vulkan module located at 0x%p. Initializing Vulkan function interception via MinHook...", vulkanModule);
    }

    bool hookedAny = false;
    auto installExportHook = [&](const char* name, void* hookFn, void** origSlot, bool countsAsCore) {
        void* target = reinterpret_cast<void*>(GetProcAddress(vulkanModule, name));
        if (!target) return;
        {
            // Retry guard: if WE already installed this target, MH_CreateHook
            // returns MH_ERROR_ALREADY_CREATED without writing *origSlot;
            // falling back to the bare export would make our detour call
            // itself (infinite recursion). The trampoline from the first
            // install is already in *origSlot — just re-enable.
            std::lock_guard<std::mutex> trackedLock(g_vkHookMutex);
            for (void* existing : g_HookedVulkanTargets) {
                if (existing == target) {
                    // Enable result is load-bearing: a failed enable must not
                    // report success (hook-enable false-success).
                    if (MH_EnableHook(target) == MH_OK && countsAsCore) hookedAny = true;
                    return;
                }
            }
        }
        const MH_STATUS st = MH_CreateHook(target, reinterpret_cast<LPVOID>(hookFn), reinterpret_cast<LPVOID*>(origSlot));
        if (st == MH_OK || st == MH_ERROR_ALREADY_CREATED) {
            // M-13: if another module created the hook first, MH_CreateHook does not
            // write ppOriginal — fall back to the loader export so wrappers never
            // dereference null and silently drop game calls.
            if (!*origSlot) *origSlot = target;
            const MH_STATUS enableStatus = MH_EnableHook(target);
            {
                std::lock_guard<std::mutex> lock(g_vkHookMutex);
                bool alreadyTracked = false;
                for (void* existing : g_HookedVulkanTargets) {
                    if (existing == target) { alreadyTracked = true; break; }
                }
                if (!alreadyTracked) {
                    g_HookedVulkanTargets.push_back(target);
                }
            }
            if (enableStatus == MH_OK) {
                CBR_LOG_INFO("MinHook: Successfully detoured %s (export at 0x%p).", name, target);
                if (countsAsCore) hookedAny = true;
            } else {
                // Hook created but NOT enabled: detours will not fire. Stay
                // tracked so a retry re-enables via the guard above, but do
                // not count this as a successful install.
                CBR_LOG_WARN("MinHook: MH_EnableHook failed for %s (status: %d); hook inactive until retry.", name, static_cast<int>(enableStatus));
            }
        } else if (!countsAsCore) {
            *origSlot = target;
            CBR_LOG_INFO("Directly resolved %s: 0x%p", name, target);
        } else {
            CBR_LOG_WARN("MinHook: Could not detour %s (status: %d).", name, st);
        }
    };

    installExportHook("vkGetInstanceProcAddr",
                      reinterpret_cast<void*>(&Hooked_vkGetInstanceProcAddr),
                      reinterpret_cast<void**>(&g_Original_vkGetInstanceProcAddr),
                      true);

    installExportHook("vkGetDeviceProcAddr",
                      reinterpret_cast<void*>(&Hooked_vkGetDeviceProcAddr),
                      reinterpret_cast<void**>(&g_Original_vkGetDeviceProcAddr),
                      true);

    RenderTargetManager::Get().SetRawVulkanDeviceProcResolver(&ResolveRawVkDeviceProc);
    ReconstructionPass::Get().SetRawVulkanDeviceProcResolver(&ResolveRawVkDeviceProc);

    size_t instCount = 0;
    const VkHookEntry* instEntries = GetInstanceVkHooks(instCount);
    for (size_t i = 0; i < instCount; ++i) {
        installExportHook(instEntries[i].name, instEntries[i].hookFn, instEntries[i].origSlot, instEntries[i].countsAsCore);
    }

    size_t devCount = 0;
    const VkHookEntry* devEntries = GetDeviceVkHooks(devCount);
    for (size_t i = 0; i < devCount; ++i) {
        installExportHook(devEntries[i].name, devEntries[i].hookFn, devEntries[i].origSlot, devEntries[i].countsAsCore);
    }

    // Item M-11: Gate m_vulkanHooked on critical load-bearing hooks being successfully resolved
    const bool hasRequiredHooks = (g_Original_vkCmdEndRenderPass != nullptr) &&
                                  (g_Original_vkQueuePresentKHR != nullptr) &&
                                  (g_Original_vkCreateSwapchainKHR != nullptr);
    if (hookedAny && hasRequiredHooks) {
        m_vulkanHooked.store(true);
        CBR_LOG_INFO("Vulkan graphics interception is now ACTIVE.");
        return true;
    }

    if (hookedAny && !hasRequiredHooks) {
        CBR_LOG_ERROR("InstallVulkanHooks: core export hooks installed, but load-bearing hooks "
                      "(vkCmdEndRenderPass=%p, vkQueuePresentKHR=%p, vkCreateSwapchainKHR=%p) failed to detour.",
                      g_Original_vkCmdEndRenderPass, g_Original_vkQueuePresentKHR, g_Original_vkCreateSwapchainKHR);
    } else {
        CBR_LOG_ERROR("Failed to establish any Vulkan detour hooks.");
    }
    return false;
}

void HookManager::UninstallVulkanHooks() {
    // P0-6: disable first (no new detour entries), drain in-flight detours,
    // and only then remove trampolines. On drain timeout the (disabled)
    // trampolines are left intact and teardown is retryable, never freed
    // under a live detour thread.
    g_vulkanShuttingDown.store(true, std::memory_order_release);
    std::vector<void*> targetsCopy;
    {
        std::lock_guard<std::mutex> lock(g_vkHookMutex);
        targetsCopy = g_HookedVulkanTargets;
    }
    if (m_vulkanHooked.load() || !targetsCopy.empty()) {
        for (void* target : targetsCopy) {
            if (target) MH_DisableHook(target);
        }
        if (!DrainVulkanHookInFlight(2000u)) {
            CBR_LOG_WARN("UninstallVulkanHooks: in-flight detours did not drain (count=%llu); leaving disabled trampolines intact for retry.",
                         static_cast<unsigned long long>(g_vulkanInFlight.load(std::memory_order_acquire)));
            return;
        }
        std::lock_guard<std::mutex> lock(g_vkHookMutex);
        CBR_LOG_INFO("Restoring original Vulkan function dispatch table (scoped M-04 teardown).");
        RenderTargetManager::Get().SetRawVulkanDeviceProcResolver(nullptr);
        ReconstructionPass::Get().SetRawVulkanDeviceProcResolver(nullptr);
        for (void* target : g_HookedVulkanTargets) {
            if (target) {
                MH_RemoveHook(target);
            }
        }
        g_HookedVulkanTargets.clear();
        m_vulkanHooked.store(false);
        g_activeDevice.store(nullptr, std::memory_order_release);
        g_activeSwapchain.store(nullptr, std::memory_order_release);
        g_pendingResolveColorImage.store(nullptr, std::memory_order_release);
        {
            std::lock_guard<std::mutex> attLock(g_attachmentMutex);
            g_images.clear();
            g_imageViews.clear();
            g_framebuffers.clear();
            g_renderPasses.clear();
        }
        ResetAllPassSlots();
        ResetDiagnosticsTrackers();
        g_verifiedSceneRenderPass.store(nullptr, std::memory_order_release);
        ResetScenePassConfirmation();
        RemoveFsr2Hooks();
        g_fsr2InstallDone.store(false, std::memory_order_release);
        g_fsr2PresentTick.store(0u, std::memory_order_release);
        g_loggedFirstScenePassSuccess.store(false, std::memory_order_relaxed);
    }
}

} // namespace cbr
