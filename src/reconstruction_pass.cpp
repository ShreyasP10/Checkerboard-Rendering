#include "cbr/reconstruction_pass.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>
#include "cbr/config.h"
#include "cbr/depth_convention.h"
#include "cbr/hooks.h"
#include "cbr/jitter_manager.h"
#include "cbr/render_target_manager.h"
#include "cbr/logger.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#if defined(__has_include) && __has_include(<vulkan/vulkan.h>)
#define CBR_HAS_VULKAN_HEADER 1
#include <vulkan/vulkan.h>
#endif
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {

inline void* GetVulkanLoaderModule() {
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetModuleHandleA("vulkan-1.dll"));
#else
    void* h = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (!h) {
        static void* s_vkLib = []() -> void* {
            void* lib = dlopen("libvulkan.so.1", RTLD_LAZY);
            if (!lib) lib = dlopen("libvulkan.so", RTLD_LAZY);
            return lib;
        }();
        h = s_vkLib;
    }
    return h;
#endif
}

inline void* GetVulkanLoaderSymbol(void* mod, const char* name) {
    if (!mod || !name) return nullptr;
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(mod), name));
#else
    return dlsym(mod, name);
#endif
}

inline std::filesystem::path GetCurrentModuleDirectory() {
#if defined(_WIN32)
    HMODULE hSelf = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&GetVulkanLoaderModule),
            &hSelf) && hSelf) {
        char pathBuf[MAX_PATH]{};
        const DWORD len = GetModuleFileNameA(hSelf, pathBuf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            return std::filesystem::path(pathBuf).parent_path();
        }
    }
    return {};
#else
    char exeBuf[4096]{};
    const ssize_t len = readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
    if (len > 0) {
        exeBuf[len] = '\0';
        return std::filesystem::path(exeBuf).parent_path();
    }
    return {};
#endif
}

constexpr uint32_t kVkStructureTypeMemoryAllocateInfo = 5;
constexpr uint32_t kVkStructureTypeBufferCreateInfo = 12;
constexpr uint32_t kVkStructureTypeShaderModuleCreateInfo = 16;
constexpr uint32_t kVkStructureTypePipelineShaderStageCreateInfo = 18;
constexpr uint32_t kVkStructureTypeComputePipelineCreateInfo = 29;
constexpr uint32_t kVkStructureTypePipelineLayoutCreateInfo = 30;
constexpr uint32_t kVkStructureTypeDescriptorSetLayoutCreateInfo = 32;
constexpr uint32_t kVkStructureTypeDescriptorPoolCreateInfo = 33;
constexpr uint32_t kVkStructureTypeDescriptorSetAllocateInfo = 34;
constexpr uint32_t kVkStructureTypeWriteDescriptorSet = 35;
constexpr uint32_t kVkStructureTypeMemoryBarrier = 46;
constexpr uint32_t kVkStructureTypeImageMemoryBarrier = 45;

constexpr uint32_t kVkImageLayoutGeneral = 1;
constexpr uint32_t kVkImageLayoutShaderReadOnlyOptimal = 5;
constexpr uint32_t kVkImageLayoutTransferSrcOptimal = 6;
constexpr uint32_t kVkImageLayoutTransferDstOptimal = 7;
constexpr uint32_t kVkImageLayoutPresentSrcKHR = 1000001002;
constexpr uint32_t kVkImageLayoutColorAttachmentOptimal = 2;
constexpr uint32_t kVkImageLayoutDepthStencilAttachmentOptimal = 3;
constexpr uint32_t kVkPipelineStageColorAttachmentOutputBit = 0x00000400;
constexpr uint32_t kVkAccessColorAttachmentWriteBit = 0x00000100;
constexpr uint32_t kVkAccessColorAttachmentReadBit = 0x00000080;
constexpr uint32_t kVkFilterLinear = 1;
constexpr uint32_t kVkImageAspectColorBit = 0x00000001;

constexpr uint32_t kVkPipelineStageTopOfPipeBit = 0x00000001;
constexpr uint32_t kVkPipelineStageFragmentShaderBit = 0x00000080;
constexpr uint32_t kVkPipelineStageDepthStencilTestsBits = 0x00000300; // EARLY | LATE_FRAGMENT_TESTS
constexpr uint32_t kVkPipelineStageComputeShaderBit = 0x00000800;
constexpr uint32_t kVkPipelineStageTransferBit = 0x00001000;
constexpr uint32_t kVkPipelineStageBottomOfPipeBit = 0x00002000;
constexpr uint32_t kVkPipelineStageAllCommandsBit = 0x00010000;
constexpr uint32_t kVkAccessShaderWriteBit = 0x00000040;
constexpr uint32_t kVkAccessShaderReadBit = 0x00000020;
constexpr uint32_t kVkAccessTransferReadBit = 0x00000800;
constexpr uint32_t kVkAccessTransferWriteBit = 0x00001000;
constexpr uint32_t kVkAccessDepthStencilReadBit = 0x00000200;
constexpr uint32_t kVkAccessDepthStencilReadWriteBits = 0x00000600;
constexpr uint32_t kVkAccessMemoryReadBit = 0x00008000;

void StageAccessForLayout(uint32_t layout, uint32_t aspectMask, uint32_t& outStage, uint32_t& outAccess) {
    switch (layout) {
        case kVkImageLayoutGeneral:
            outStage = kVkPipelineStageComputeShaderBit;
            outAccess = kVkAccessShaderWriteBit | kVkAccessShaderReadBit;
            break;
        case kVkImageLayoutShaderReadOnlyOptimal:
            outStage = kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit;
            outAccess = kVkAccessShaderReadBit;
            break;
        case kVkImageLayoutTransferSrcOptimal:
            outStage = kVkPipelineStageTransferBit;
            outAccess = kVkAccessTransferReadBit;
            break;
        case kVkImageLayoutTransferDstOptimal:
            outStage = kVkPipelineStageTransferBit;
            outAccess = kVkAccessTransferWriteBit;
            break;
        case kVkImageLayoutColorAttachmentOptimal:
            outStage = kVkPipelineStageColorAttachmentOutputBit;
            outAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
            break;
        case kVkImageLayoutDepthStencilAttachmentOptimal:
            outStage = kVkPipelineStageDepthStencilTestsBits;
            outAccess = kVkAccessDepthStencilReadWriteBits;
            break;
        case 4u: // VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
            outStage = kVkPipelineStageDepthStencilTestsBits | kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit;
            outAccess = kVkAccessDepthStencilReadBit | kVkAccessShaderReadBit;
            break;
        case 1000117000u: // VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
        case 1000117001u: // VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL
            outStage = kVkPipelineStageDepthStencilTestsBits | kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit;
            outAccess = kVkAccessDepthStencilReadWriteBits | kVkAccessShaderReadBit;
            break;
        case 1000241000u: // VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL
            outStage = kVkPipelineStageDepthStencilTestsBits;
            outAccess = kVkAccessDepthStencilReadWriteBits;
            break;
        case 1000241001u: // VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL
            outStage = kVkPipelineStageDepthStencilTestsBits | kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit;
            outAccess = kVkAccessDepthStencilReadBit | kVkAccessShaderReadBit;
            break;
        case 1000314000u: // VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL (Synchronization2)
            outStage = kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit |
                       ((aspectMask & 6u) ? kVkPipelineStageDepthStencilTestsBits : 0u);
            outAccess = kVkAccessShaderReadBit | ((aspectMask & 6u) ? kVkAccessDepthStencilReadBit : 0u);
            break;
        case 1000314001u: // VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL (Synchronization2)
            if (aspectMask & 6u) {
                outStage = kVkPipelineStageDepthStencilTestsBits;
                outAccess = kVkAccessDepthStencilReadWriteBits;
            } else {
                outStage = kVkPipelineStageColorAttachmentOutputBit;
                outAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
            }
            break;
        case kVkImageLayoutPresentSrcKHR:
            outStage = kVkPipelineStageBottomOfPipeBit;
            outAccess = 0;
            break;
        default: // VK_IMAGE_LAYOUT_UNDEFINED (0) or unknown external state
            outStage = (layout == 0u) ? kVkPipelineStageTopOfPipeBit
                                      : ((aspectMask & 6u) ? kVkPipelineStageDepthStencilTestsBits : kVkPipelineStageAllCommandsBit);
            outAccess = 0;
            break;
    }
}

constexpr uint32_t kVkShaderStageComputeBit = 0x00000020;
constexpr uint32_t kVkPipelineBindPointCompute = 1;

constexpr uint32_t kVkDescriptorTypeCombinedImageSampler = 1;
constexpr uint32_t kVkDescriptorTypeStorageImage = 3;
constexpr uint32_t kVkDescriptorTypeUniformBuffer = 6;
constexpr uint32_t kVkBufferUsageUniformBufferBit = 0x00000010;
constexpr uint32_t kVkMemoryPropertyHostVisibleCoherentBits = 0x00000006;

struct MinimalVkShaderModuleCreateInfo {
    uint32_t        sType;
    const void*     pNext;
    uint32_t        flags;
    size_t          codeSize;
    const uint32_t* pCode;
};

struct MinimalVkPushConstantRange {
    uint32_t stageFlags;
    uint32_t offset;
    uint32_t size;
};

struct MinimalVkDescriptorSetLayoutBinding {
    uint32_t    binding;
    uint32_t    descriptorType;
    uint32_t    descriptorCount;
    uint32_t    stageFlags;
    const void* pImmutableSamplers;
};

struct MinimalVkDescriptorSetLayoutCreateInfo {
    uint32_t                                   sType;
    const void*                                pNext;
    uint32_t                                   flags;
    uint32_t                                   bindingCount;
    const MinimalVkDescriptorSetLayoutBinding* pBindings;
};

struct MinimalVkDescriptorPoolSize {
    uint32_t type;
    uint32_t descriptorCount;
};

struct MinimalVkDescriptorPoolCreateInfo {
    uint32_t                           sType;
    const void*                        pNext;
    uint32_t                           flags;
    uint32_t                           maxSets;
    uint32_t                           poolSizeCount;
    const MinimalVkDescriptorPoolSize* pPoolSizes;
};

struct MinimalVkDescriptorSetAllocateInfo {
    uint32_t    sType;
    const void* pNext;
    void*       descriptorPool;
    uint32_t    descriptorSetCount;
    const void* pSetLayouts;
};

struct MinimalVkMemoryBarrier {
    uint32_t    sType;
    const void* pNext;
    uint32_t    srcAccessMask;
    uint32_t    dstAccessMask;
};

struct MinimalVkDescriptorImageInfo {
    void*    sampler;
    void*    imageView;
    uint32_t imageLayout;
};

struct MinimalVkWriteDescriptorSet {
    uint32_t                            sType;
    const void*                         pNext;
    void*                               dstSet;
    uint32_t                            dstBinding;
    uint32_t                            dstArrayElement;
    uint32_t                            descriptorCount;
    uint32_t                            descriptorType;
    const MinimalVkDescriptorImageInfo* pImageInfo;
    const void*                         pBufferInfo;
    const void*                         pTexelBufferView;
};

struct MinimalVkImageSubresourceRange {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct MinimalVkComponentMappingLocal {
    uint32_t r;
    uint32_t g;
    uint32_t b;
    uint32_t a;
};

struct MinimalVkImageViewCreateInfoLocal {
    uint32_t                       sType;
    const void*                    pNext;
    uint32_t                       flags;
    void*                          image;
    uint32_t                       viewType;
    uint32_t                       format;
    MinimalVkComponentMappingLocal components;
    MinimalVkImageSubresourceRange subresourceRange;
};
#if defined(_WIN64) || defined(__x86_64__) || defined(_M_X64)
static_assert(sizeof(MinimalVkImageViewCreateInfoLocal) == 80, "VkImageViewCreateInfo ABI size mismatch");
#endif

struct MinimalVkImageMemoryBarrier {
    uint32_t                       sType;
    const void*                    pNext;
    uint32_t                       srcAccessMask;
    uint32_t                       dstAccessMask;
    uint32_t                       oldLayout;
    uint32_t                       newLayout;
    uint32_t                       srcQueueFamilyIndex;
    uint32_t                       dstQueueFamilyIndex;
    void*                          image;
    MinimalVkImageSubresourceRange subresourceRange;
};

struct MinimalVkPipelineLayoutCreateInfo {
    uint32_t                          sType;
    const void*                       pNext;
    uint32_t                          flags;
    uint32_t                          setLayoutCount;
    const void*                       pSetLayouts;
    uint32_t                          pushConstantRangeCount;
    const MinimalVkPushConstantRange* pPushConstantRanges;
};

struct MinimalVkSpecializationMapEntry {
    uint32_t constantID;
    uint32_t offset;
    size_t   size;
};

struct MinimalVkSpecializationInfo {
    uint32_t                              mapEntryCount;
    const MinimalVkSpecializationMapEntry* pMapEntries;
    size_t                                dataSize;
    const void*                           pData;
};

#if defined(_WIN64) || defined(__x86_64__) || defined(_M_X64)
static_assert(sizeof(MinimalVkSpecializationMapEntry) == 16, "VkSpecializationMapEntry ABI size mismatch");
static_assert(sizeof(MinimalVkSpecializationInfo) == 32, "VkSpecializationInfo ABI size mismatch");
#endif

struct MinimalVkPipelineShaderStageCreateInfo {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    uint32_t    stage;
    void*       module;
    const char* pName;
    const void* pSpecializationInfo;
};

struct MinimalVkComputePipelineCreateInfo {
    uint32_t                               sType;
    const void*                            pNext;
    uint32_t                               flags;
    MinimalVkPipelineShaderStageCreateInfo stage;
    void*                                  layout;
    void*                                  basePipelineHandle;
    int32_t                                basePipelineIndex;
};

typedef void* (*PFN_vkGetDeviceProcAddr)(void* device, const char* pName);
typedef int   (*PFN_vkCreateShaderModule)(void* device, const MinimalVkShaderModuleCreateInfo* pCreateInfo, const void* pAllocator, void** pShaderModule);
typedef void  (*PFN_vkDestroyShaderModule)(void* device, void* shaderModule, const void* pAllocator);
typedef int   (*PFN_vkCreateDescriptorSetLayout)(void* device, const MinimalVkDescriptorSetLayoutCreateInfo* pCreateInfo, const void* pAllocator, void** pSetLayout);
typedef void  (*PFN_vkDestroyDescriptorSetLayout)(void* device, void* setLayout, const void* pAllocator);
typedef int   (*PFN_vkCreateDescriptorPool)(void* device, const MinimalVkDescriptorPoolCreateInfo* pCreateInfo, const void* pAllocator, void** pDescriptorPool);
typedef void  (*PFN_vkDestroyDescriptorPool)(void* device, void* descriptorPool, const void* pAllocator);
typedef int   (*PFN_vkAllocateDescriptorSets)(void* device, const MinimalVkDescriptorSetAllocateInfo* pAllocateInfo, void** pDescriptorSets);
typedef void  (*PFN_vkUpdateDescriptorSets)(void* device, uint32_t descriptorWriteCount, const MinimalVkWriteDescriptorSet* pDescriptorWrites, uint32_t descriptorCopyCount, const void* pDescriptorCopies);
typedef int   (*PFN_vkCreatePipelineLayout)(void* device, const MinimalVkPipelineLayoutCreateInfo* pCreateInfo, const void* pAllocator, void** pPipelineLayout);
typedef void  (*PFN_vkDestroyPipelineLayout)(void* device, void* pipelineLayout, const void* pAllocator);
typedef int   (*PFN_vkCreateComputePipelines)(void* device, void* pipelineCache, uint32_t createInfoCount, const MinimalVkComputePipelineCreateInfo* pCreateInfos, const void* pAllocator, void** pPipelines);
typedef void  (*PFN_vkDestroyPipeline)(void* device, void* pipeline, const void* pAllocator);
typedef int   (*PFN_vkCreateImageViewLocal)(void* device, const MinimalVkImageViewCreateInfoLocal* pCreateInfo, const void* pAllocator, void** pView);
typedef void  (*PFN_vkDestroyImageViewLocal)(void* device, void* imageView, const void* pAllocator);
typedef void  (*PFN_vkCmdBindPipeline)(void* commandBuffer, uint32_t pipelineBindPoint, void* pipeline);
typedef void  (*PFN_vkCmdBindDescriptorSets)(void* commandBuffer, uint32_t pipelineBindPoint, void* layout, uint32_t firstSet, uint32_t descriptorSetCount, const void** pDescriptorSets, uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets);
typedef void  (*PFN_vkCmdPushConstants)(void* commandBuffer, void* layout, uint32_t stageFlags, uint32_t offset, uint32_t size, const void* pValues);
typedef void  (*PFN_vkCmdDispatch)(void* commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
typedef void  (*PFN_vkCmdPipelineBarrier)(void* commandBuffer, uint32_t srcStageMask, uint32_t dstStageMask, uint32_t dependencyFlags, uint32_t memoryBarrierCount, const MinimalVkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const void* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const void* pImageMemoryBarriers);

struct MinimalVkImageSubresourceLayers {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct MinimalVkOffset3D {
    int32_t x;
    int32_t y;
    int32_t z;
};

struct MinimalVkImageBlit {
    MinimalVkImageSubresourceLayers srcSubresource;
    MinimalVkOffset3D               srcOffsets[2];
    MinimalVkImageSubresourceLayers dstSubresource;
    MinimalVkOffset3D               dstOffsets[2];
};

typedef void (*PFN_vkCmdBlitImage)(void* commandBuffer,
                                   void* srcImage, uint32_t srcImageLayout,
                                   void* dstImage, uint32_t dstImageLayout,
                                   uint32_t regionCount, const MinimalVkImageBlit* pRegions,
                                   uint32_t filter);

struct MinimalVkExtent3D {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct MinimalVkImageCopy {
    MinimalVkImageSubresourceLayers srcSubresource;
    MinimalVkOffset3D               srcOffset;
    MinimalVkImageSubresourceLayers dstSubresource;
    MinimalVkOffset3D               dstOffset;
    MinimalVkExtent3D               extent;
};

typedef void (*PFN_vkCmdCopyImage)(void* commandBuffer,
                                   void* srcImage, uint32_t srcImageLayout,
                                   void* dstImage, uint32_t dstImageLayout,
                                   uint32_t regionCount, const MinimalVkImageCopy* pRegions);

struct MinimalVkImageResolve {
    MinimalVkImageSubresourceLayers srcSubresource;
    MinimalVkOffset3D               srcOffset;
    MinimalVkImageSubresourceLayers dstSubresource;
    MinimalVkOffset3D               dstOffset;
    MinimalVkExtent3D               extent;
};

union MinimalVkClearColorValue {
    float    float32[4];
    int32_t  int32[4];
    uint32_t uint32[4];
};

// Minimal Vulkan QueryPool types for GPU reconstruction timing (Item M-05)
constexpr uint32_t kVkStructureTypeQueryPoolCreateInfo = 11;
constexpr uint32_t kVkQueryTypeTimestamp = 2;
constexpr uint32_t kVkQueryResult64Bit = 0x00000002; // VK_QUERY_RESULT_64_BIT (0x1 would be WAIT_BIT: blocking poll)

struct MinimalVkQueryPoolCreateInfo {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    uint32_t    queryType;
    uint32_t    queryCount;
    uint32_t    pipelineStatistics;
};

typedef int  (*PFN_vkCreateQueryPool)(void* device, const MinimalVkQueryPoolCreateInfo* pCreateInfo, const void* pAllocator, void** pQueryPool);
typedef void (*PFN_vkDestroyQueryPool)(void* device, void* queryPool, const void* pAllocator);
typedef int  (*PFN_vkGetQueryPoolResults)(void* device, void* queryPool, uint32_t firstQuery, uint32_t queryCount, size_t dataSize, void* pData, uint64_t stride, uint32_t flags);
typedef void (*PFN_vkCmdResetQueryPool)(void* commandBuffer, void* queryPool, uint32_t firstQuery, uint32_t queryCount);
typedef void (*PFN_vkCmdWriteTimestamp)(void* commandBuffer, uint32_t pipelineStage, void* queryPool, uint32_t query);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(void* physicalDevice, void* pProperties);

struct MinimalVkDescriptorBufferInfo {
    void*    buffer;
    uint64_t offset;
    uint64_t range;
};
static_assert(sizeof(MinimalVkDescriptorBufferInfo) == 24, "VkDescriptorBufferInfo size mismatch");

struct MinimalVkBufferCreateInfo {
    uint32_t        sType;
    const void*     pNext;
    uint32_t        flags;
    uint64_t        size;
    uint32_t        usage;
    uint32_t        sharingMode;
    uint32_t        queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
};
static_assert(sizeof(MinimalVkBufferCreateInfo) == 56, "VkBufferCreateInfo size mismatch");

struct MinimalVkMemoryRequirements {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
};

struct MinimalVkMemoryAllocateInfo {
    uint32_t    sType;
    const void* pNext;
    uint64_t    allocationSize;
    uint32_t    memoryTypeIndex;
};

struct MinimalVkPhysMemoryType {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct MinimalVkPhysMemoryHeap {
    uint64_t size;
    uint32_t flags;
};

struct MinimalVkPhysMemoryProps {
    uint32_t                memoryTypeCount;
    MinimalVkPhysMemoryType memoryTypes[32];
    uint32_t                memoryHeapCount;
    MinimalVkPhysMemoryHeap memoryHeaps[16];
};

typedef int   (*PFN_vkCreateBuffer)(void* device, const MinimalVkBufferCreateInfo* pCreateInfo, const void* pAllocator, void** pBuffer);
typedef void  (*PFN_vkDestroyBuffer)(void* device, void* buffer, const void* pAllocator);
typedef void  (*PFN_vkGetBufferMemoryRequirements)(void* device, void* buffer, MinimalVkMemoryRequirements* pMemoryRequirements);
typedef int   (*PFN_vkAllocateMemory)(void* device, const MinimalVkMemoryAllocateInfo* pAllocateInfo, const void* pAllocator, void** pMemory);
typedef void  (*PFN_vkFreeMemory)(void* device, void* memory, const void* pAllocator);
typedef int   (*PFN_vkBindBufferMemory)(void* device, void* buffer, void* memory, uint64_t memoryOffset);
typedef int   (*PFN_vkMapMemory)(void* device, void* memory, uint64_t offset, uint64_t size, uint32_t flags, void** ppData);
typedef void  (*PFN_vkUnmapMemory)(void* device, void* memory);
typedef void  (*PFN_vkGetPhysicalDeviceMemoryProperties)(void* physicalDevice, MinimalVkPhysMemoryProps* pMemoryProperties);

#if defined(_WIN32)
// Minimal DirectX 12 Root Signature, PSO, and Barrier ABI definitions (Item H-02)
constexpr uint32_t kD3D12RootParamTypeDescriptorTable = 0;
constexpr uint32_t kD3D12RootParamType32BitConstants  = 1;
constexpr uint32_t kD3D12RootParamTypeCBV             = 2;
constexpr uint32_t kD3D12DescriptorRangeSRV = 0;
constexpr uint32_t kD3D12DescriptorRangeUAV = 1;
constexpr uint32_t kD3D12DescriptorRangeSampler = 3;
constexpr uint32_t kD3D12ShaderVisibilityAll = 0;
constexpr uint32_t kD3D12RootSignatureVersion1 = 1;
constexpr uint32_t kD3D12HeapTypeUpload = 2;
constexpr uint32_t kD3D12ResourceDimensionBuffer = 1;
constexpr uint32_t kD3D12TextureLayoutRowMajor = 1;
constexpr uint32_t kD3D12ResourceStateGenericRead = 0xAC3;
constexpr uint32_t kD3D12ResourceStateNonPixelSRV = 0x40;
constexpr uint32_t kD3D12ResourceStateUAV = 0x8;
constexpr uint32_t kD3D12ResourceBarrierAllSubresources = 0xFFFFFFFFu;

struct MinimalD3D12HeapProperties {
    uint32_t Type;
    uint32_t CPUPageProperty;
    uint32_t MemoryPoolPreference;
    uint32_t CreationNodeMask;
    uint32_t VisibleNodeMask;
};

struct MinimalD3D12BufferDesc {
    uint32_t Dimension;
    uint32_t _pad0{ 0 };
    uint64_t Alignment;
    uint64_t Width;
    uint32_t Height;
    uint16_t DepthOrArraySize;
    uint16_t MipLevels;
    uint32_t Format;
    uint32_t SampleCount;
    uint32_t SampleQuality;
    uint32_t Layout;
    uint32_t Flags;
};
static_assert(sizeof(MinimalD3D12BufferDesc) == 56, "D3D12_RESOURCE_DESC buffer size mismatch");

struct MinimalD3D12RootDescriptor {
    uint32_t ShaderRegister;
    uint32_t RegisterSpace;
};

struct MinimalD3D12DescriptorRange {
    uint32_t RangeType;
    uint32_t NumDescriptors;
    uint32_t BaseShaderRegister;
    uint32_t RegisterSpace;
    uint32_t OffsetInDescriptorsFromTableStart;
};
static_assert(sizeof(MinimalD3D12DescriptorRange) == 20, "D3D12_DESCRIPTOR_RANGE size mismatch");

struct MinimalD3D12RootDescriptorTable {
    uint32_t                          NumDescriptorRanges;
    const MinimalD3D12DescriptorRange* pDescriptorRanges;
};

struct MinimalD3D12RootConstants {
    uint32_t ShaderRegister;
    uint32_t RegisterSpace;
    uint32_t Num32BitValues;
};

struct MinimalD3D12RootParameter {
    uint32_t ParameterType;
    union {
        MinimalD3D12RootDescriptorTable DescriptorTable;
        MinimalD3D12RootConstants       Constants;
        MinimalD3D12RootDescriptor      Descriptor;
    };
    uint32_t ShaderVisibility;
};
static_assert(sizeof(MinimalD3D12RootParameter) == 32, "D3D12_ROOT_PARAMETER size mismatch");

struct MinimalD3D12RootSignatureDesc {
    uint32_t                        NumParameters;
    const MinimalD3D12RootParameter* pParameters;
    uint32_t                        NumStaticSamplers;
    const void*                     pStaticSamplers;
    uint32_t                        Flags;
};

struct MinimalD3D12ShaderBytecode {
    const void* pShaderBytecode;
    size_t      BytecodeLength;
};

struct MinimalD3D12CachedPipelineState {
    const void* pCachedBlob;
    size_t      CachedBlobSizeInBytes;
};

struct MinimalD3D12ComputePipelineStateDesc {
    void*                          pRootSignature;
    MinimalD3D12ShaderBytecode     CS;
    uint32_t                       NodeMask;
    MinimalD3D12CachedPipelineState CachedPSO;
    uint32_t                       Flags;
};
static_assert(sizeof(MinimalD3D12ComputePipelineStateDesc) == 56, "D3D12_COMPUTE_PIPELINE_STATE_DESC size mismatch");

// P0-4: minimal D3D12_GRAPHICS_PIPELINE_STATE_DESC for the MSAA blit pass.
// Layout verified field-for-field against <d3d12.h> with the Windows SDK
// headers (sizeof + offsetof(SampleDesc) static_asserts in the probe TU).
struct MinimalD3D12RtBlendDesc {
    uint32_t BlendEnable;
    uint32_t LogicOpEnable;
    uint32_t SrcBlend;
    uint32_t DestBlend;
    uint32_t BlendOp;
    uint32_t SrcBlendAlpha;
    uint32_t DestBlendAlpha;
    uint32_t BlendOpAlpha;
    uint32_t LogicOp;
    uint8_t  RenderTargetWriteMask;
    uint8_t  _pad[3];
};
static_assert(sizeof(MinimalD3D12RtBlendDesc) == 40, "D3D12_RENDER_TARGET_BLEND_DESC size mismatch");

struct MinimalD3D12BlendDesc {
    uint32_t AlphaToCoverageEnable;
    uint32_t IndependentBlendEnable;
    MinimalD3D12RtBlendDesc RenderTarget[8];
};
static_assert(sizeof(MinimalD3D12BlendDesc) == 328, "D3D12_BLEND_DESC size mismatch");

struct MinimalD3D12StreamOutputDesc2 {
    const void* pSODeclaration;
    uint32_t    NumEntries;
    uint32_t    _pad0;
    const uint32_t* pBufferStrides;
    uint32_t    NumStrides;
    uint32_t    RasterizedStream;
};
static_assert(sizeof(MinimalD3D12StreamOutputDesc2) == 32, "D3D12_STREAM_OUTPUT_DESC size mismatch");

struct MinimalD3D12RasterizerDesc2 {
    uint32_t FillMode;
    uint32_t CullMode;
    uint32_t FrontCounterClockwise;
    int32_t  DepthBias;
    float    DepthBiasClamp;
    float    SlopeScaledDepthBias;
    uint32_t DepthClipEnable;
    uint32_t MultisampleEnable;
    uint32_t AntialiasedLineEnable;
    uint32_t ForcedSampleCount;
    uint32_t ConservativeRasterizerState;
};
static_assert(sizeof(MinimalD3D12RasterizerDesc2) == 44, "D3D12_RASTERIZER_DESC size mismatch");

struct MinimalD3D12StencilOpDesc {
    uint32_t StencilFailOp;
    uint32_t StencilDepthFailOp;
    uint32_t StencilPassOp;
    uint32_t StencilFunc;
};
static_assert(sizeof(MinimalD3D12StencilOpDesc) == 16, "D3D12_DEPTH_STENCILOP_DESC size mismatch");

struct MinimalD3D12DepthStencilDesc2 {
    uint32_t DepthEnable;
    uint32_t DepthWriteMask;
    uint32_t DepthFunc;
    uint32_t StencilEnable;
    uint8_t  StencilReadMask;
    uint8_t  StencilWriteMask;
    uint8_t  _pad[2];
    MinimalD3D12StencilOpDesc FrontFace;
    MinimalD3D12StencilOpDesc BackFace;
};
static_assert(sizeof(MinimalD3D12DepthStencilDesc2) == 52, "D3D12_DEPTH_STENCIL_DESC size mismatch");

struct MinimalD3D12GraphicsPsoDesc {
    void*                          pRootSignature;
    MinimalD3D12ShaderBytecode     VS;
    MinimalD3D12ShaderBytecode     PS;
    MinimalD3D12ShaderBytecode     DS;
    MinimalD3D12ShaderBytecode     HS;
    MinimalD3D12ShaderBytecode     GS;
    MinimalD3D12StreamOutputDesc2  StreamOutput;
    MinimalD3D12BlendDesc          BlendState;
    uint32_t                       SampleMask;
    MinimalD3D12RasterizerDesc2    RasterizerState;
    MinimalD3D12DepthStencilDesc2  DepthStencilState;
    struct InputLayout { const void* pInputElementDescs; uint32_t NumElements; uint32_t _pad; } InputLayoutDesc;
    uint32_t                       IBStripCutValue;
    uint32_t                       _pad0;
    uint32_t                       PrimitiveTopologyType;
    uint32_t                       _pad1;
    uint32_t                       NumRenderTargets;
    uint32_t                       RTVFormats[8];
    uint32_t                       DSVFormat;
    uint32_t                       SampleCount;
    uint32_t                       SampleQuality;
    uint32_t                       NodeMask;
    MinimalD3D12ShaderBytecode     CachedPSO;
    uint32_t                       Flags;
};
static_assert(sizeof(MinimalD3D12GraphicsPsoDesc) == 664, "D3D12_GRAPHICS_PIPELINE_STATE_DESC size mismatch (probe-verified)");

struct MinimalD3D12Viewport2 { float TopLeftX; float TopLeftY; float Width; float Height; float MinDepth; float MaxDepth; };
static_assert(sizeof(MinimalD3D12Viewport2) == 24, "D3D12_VIEWPORT size mismatch");
struct MinimalD3D12Rect2 { int32_t left; int32_t top; int32_t right; int32_t bottom; };
static_assert(sizeof(MinimalD3D12Rect2) == 16, "D3D12_RECT size mismatch");

struct MinimalD3D12ResourceTransitionBarrier {
    void*    pResource;
    uint32_t Subresource;
    uint32_t StateBefore;
    uint32_t StateAfter;
};

struct MinimalD3D12ResourceBarrier {
    uint32_t Type;
    uint32_t Flags;
    MinimalD3D12ResourceTransitionBarrier Transition;
};
static_assert(sizeof(MinimalD3D12ResourceBarrier) == 32, "D3D12_RESOURCE_BARRIER size mismatch");

// D3D12_SHADER_RESOURCE_VIEW_DESC (40 bytes; union payload is 28 bytes in
// the SDK layout -- verified against <d3d12.h> sizeof).
struct MinimalD3D12SrvDesc {
    uint32_t Format;
    uint32_t ViewDimension; // D3D12_SRV_DIMENSION: TEXTURE2D=4, TEXTURE2DMS=6
    uint32_t Shader4ComponentMapping;
    uint32_t UnionPayload[7]{};
};
static_assert(sizeof(MinimalD3D12SrvDesc) == 40, "D3D12_SHADER_RESOURCE_VIEW_DESC size mismatch");
constexpr uint32_t kD3D12SrvDimensionTexture2D  = 4;
constexpr uint32_t kD3D12SrvDimensionTexture2DMS = 6;
// P0-2: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING = ENCODE(0,1,2,3) =
// 0 | (1<<3) | (2<<6) | (3<<9) | (1<<12) = 0x1688 (guard bit mandatory).
constexpr uint32_t kD3D12DefaultShader4ComponentMapping = 0x1688u;
static_assert(kD3D12DefaultShader4ComponentMapping == 0x1688u, "D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING drift");

// P0-1: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX == 0 (PLACED_FOOTPRINT == 1).
constexpr uint32_t kD3D12TextureCopyTypeSubresourceIndex = 0u;
static_assert(kD3D12TextureCopyTypeSubresourceIndex == 0u, "D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX drift");

// D3D12_TEXTURE_COPY_LOCATION (48 bytes) + D3D12_BOX (24 bytes)
struct MinimalD3D12TextureCopyLocation {
    void*    pResource;
    uint32_t Type; // D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX = 0
    uint32_t _pad0;
    union {
        uint32_t SubresourceIndex;
        uint32_t Payload[8]{}; // D3D12_PLACED_SUBRESOURCE_FOOTPRINT is 32 bytes
    };
};
static_assert(sizeof(MinimalD3D12TextureCopyLocation) == 48, "D3D12_TEXTURE_COPY_LOCATION size mismatch");

struct MinimalD3D12Box {
    uint32_t Left;
    uint32_t Top;
    uint32_t Front;
    uint32_t Right;
    uint32_t Bottom;
    uint32_t Back;
};
static_assert(sizeof(MinimalD3D12Box) == 24, "D3D12_BOX size mismatch");

// D3D12_QUERY_HEAP_DESC (12 bytes); heap Type TIMESTAMP = 1 (see P0-3 constants below)
struct MinimalD3D12QueryHeapDesc {
    uint32_t Type;
    uint32_t Count;
    uint32_t NodeMask;
};
static_assert(sizeof(MinimalD3D12QueryHeapDesc) == 12, "D3D12_QUERY_HEAP_DESC size mismatch");

struct MinimalD3D12CpuDescriptorHandle {
    uint64_t ptr;
};
static_assert(sizeof(MinimalD3D12CpuDescriptorHandle) == 8, "D3D12_CPU_DESCRIPTOR_HANDLE size mismatch");

struct MinimalD3D12GpuDescriptorHandle {
    uint64_t ptr;
};
static_assert(sizeof(MinimalD3D12GpuDescriptorHandle) == 8, "D3D12_GPU_DESCRIPTOR_HANDLE size mismatch");
constexpr uint32_t kD3D12HeapTypeReadback = 3;
// P0-3: heap type and query type are DIFFERENT enums with different values:
// D3D12_QUERY_HEAP_TYPE_TIMESTAMP = 1, D3D12_QUERY_TYPE_TIMESTAMP = 2.
constexpr uint32_t kD3D12QueryHeapTypeTimestamp = 1u;
constexpr uint32_t kD3D12QueryTypeTimestamp = 2u;
static_assert(kD3D12QueryHeapTypeTimestamp == 1u && kD3D12QueryTypeTimestamp == 2u, "D3D12 timestamp enum drift");

inline void* GetBlobPtr(void* blob) {
    if (!blob) return nullptr;
    typedef void* (__stdcall *PFN_GetPtr)(void*);
    void** vmt = *reinterpret_cast<void***>(blob);
    return (vmt && vmt[3]) ? reinterpret_cast<PFN_GetPtr>(vmt[3])(blob) : nullptr;
}

inline size_t GetBlobSize(void* blob) {
    if (!blob) return 0;
    typedef size_t (__stdcall *PFN_GetSize)(void*);
    void** vmt = *reinterpret_cast<void***>(blob);
    return (vmt && vmt[4]) ? reinterpret_cast<PFN_GetSize>(vmt[4])(blob) : 0;
}

inline void ReleaseBlobOrCom(void*& obj) {
    if (!obj) return;
    typedef ULONG (__stdcall *PFN_Release)(void*);
    void** vmt = *reinterpret_cast<void***>(obj);
    if (vmt && vmt[2]) {
        reinterpret_cast<PFN_Release>(vmt[2])(obj);
    }
    obj = nullptr;
}
#endif

} // namespace

namespace cbr {

ReconstructionPass& ReconstructionPass::Get() {
    static ReconstructionPass instance;
    return instance;
}

std::vector<uint32_t> ReconstructionPass::LoadSpvFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::ate | std::ios::binary);
    if (!file.is_open()) {
        return {};
    }
    const auto fileSize = file.tellg();
    if (fileSize <= 0 || (fileSize % static_cast<std::streamoff>(sizeof(uint32_t))) != 0) {
        return {};
    }
    const size_t wordCount = static_cast<size_t>(fileSize) / sizeof(uint32_t);
    std::vector<uint32_t> buffer(wordCount);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(fileSize));
    if (buffer.empty() || buffer[0] != 0x07230203) {
        CBR_LOG_ERROR("Invalid SPIR-V magic header (0x%08X) in %s", buffer.empty() ? 0 : buffer[0], PathToLogString(path).c_str());
        return {};
    }
    return buffer;
}

bool ReconstructionPass::InvertMatrix4x4(const float* m, float* outInv) {
    if (!m || !outInv) return false;
    double inv[16]{};
    const double m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3];
    const double m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
    const double m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11];
    const double m12 = m[12], m13 = m[13], m14 = m[14], m15 = m[15];

    inv[0] = m5 * m10 * m15 - m5 * m11 * m14 - m9 * m6 * m15 + m9 * m7 * m14 + m13 * m6 * m11 - m13 * m7 * m10;
    inv[4] = -m4 * m10 * m15 + m4 * m11 * m14 + m8 * m6 * m15 - m8 * m7 * m14 - m12 * m6 * m11 + m12 * m7 * m10;
    inv[8] = m4 * m9 * m15 - m4 * m11 * m13 - m8 * m5 * m15 + m8 * m7 * m13 + m12 * m5 * m11 - m12 * m7 * m9;
    inv[12] = -m4 * m9 * m14 + m4 * m10 * m13 + m8 * m5 * m14 - m8 * m6 * m13 - m12 * m5 * m10 + m12 * m6 * m9;

    inv[1] = -m1 * m10 * m15 + m1 * m11 * m14 + m9 * m2 * m15 - m9 * m3 * m14 - m13 * m2 * m11 + m13 * m3 * m10;
    inv[5] = m0 * m10 * m15 - m0 * m11 * m14 - m8 * m2 * m15 + m8 * m3 * m14 + m12 * m2 * m11 - m12 * m3 * m10;
    inv[9] = -m0 * m9 * m15 + m0 * m11 * m13 + m8 * m1 * m15 - m8 * m3 * m13 - m12 * m1 * m11 + m12 * m3 * m9;
    inv[13] = m0 * m9 * m14 - m0 * m10 * m13 - m8 * m1 * m14 + m8 * m2 * m13 + m12 * m1 * m10 - m12 * m2 * m9;

    inv[2] = m1 * m6 * m15 - m1 * m7 * m14 - m5 * m2 * m15 + m5 * m3 * m14 + m13 * m2 * m7 - m13 * m3 * m6;
    inv[6] = -m0 * m6 * m15 + m0 * m7 * m14 + m4 * m2 * m15 - m4 * m3 * m14 - m12 * m2 * m7 + m12 * m3 * m6;
    inv[10] = m0 * m5 * m15 - m0 * m7 * m13 - m4 * m1 * m15 + m4 * m3 * m13 + m12 * m1 * m7 - m12 * m3 * m5;
    inv[14] = -m0 * m5 * m14 + m0 * m6 * m13 + m4 * m1 * m14 - m4 * m2 * m13 - m12 * m1 * m6 + m12 * m2 * m5;

    inv[3] = -m1 * m6 * m11 + m1 * m7 * m10 + m5 * m2 * m11 - m5 * m3 * m10 - m9 * m2 * m7 + m9 * m3 * m6;
    inv[7] = m0 * m6 * m11 - m0 * m7 * m10 - m4 * m2 * m11 + m4 * m3 * m10 + m8 * m2 * m7 - m8 * m3 * m6;
    inv[11] = -m0 * m5 * m11 + m0 * m7 * m9 + m4 * m1 * m11 - m4 * m3 * m9 - m8 * m1 * m7 + m8 * m3 * m5;
    inv[15] = m0 * m5 * m10 - m0 * m6 * m9 - m4 * m1 * m10 + m4 * m2 * m9 + m8 * m1 * m6 - m8 * m2 * m5;

    const double det = m0 * inv[0] + m1 * inv[4] + m2 * inv[8] + m3 * inv[12];
    if (!std::isfinite(det) || std::fabs(det) < 1e-18) {
        return false;
    }
    const double invDet = 1.0 / det;
    for (int i = 0; i < 16; ++i) {
        const float val = static_cast<float>(inv[i] * invDet);
        if (!std::isfinite(val)) {
            return false;
        }
        outInv[i] = val;
    }
    return true;
}

bool ReconstructionPass::SetCameraMatrices(const float* currViewProj4x4, const float* prevViewProj4x4) {
    if (!currViewProj4x4) return false;
    float invCurr[16]{};
    if (!InvertMatrix4x4(currViewProj4x4, invCurr)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_cameraMutex);
    if (prevViewProj4x4) {
        std::memcpy(m_prevViewProj, prevViewProj4x4, sizeof(m_prevViewProj));
    } else if (m_hasPrevMatrix) {
        bool changed = false;
        float matrixDiff = 0.0f;
        for (int i = 0; i < 16; ++i) {
            const float diff = std::fabs(currViewProj4x4[i] - m_currViewProj[i]);
            matrixDiff += diff;
            if (diff > 1e-6f) {
                changed = true;
            }
        }
        if (changed) {
            std::memcpy(m_prevViewProj, m_currViewProj, sizeof(m_prevViewProj));
            // Detect camera cuts: if cumulative matrix difference exceeds threshold (camera teleport / cutscene switch),
            // trigger an immediate history flush so the old camera frame does not ghost into the new frame
            if (matrixDiff > 15.0f) {
                RenderTargetManager::Get().ForceHistoryReset();
            }
        }
    } else {
        std::memcpy(m_prevViewProj, currViewProj4x4, sizeof(m_prevViewProj));
    }
    std::memcpy(m_currViewProj, currViewProj4x4, sizeof(m_currViewProj));
    std::memcpy(m_currViewProjInv, invCurr, sizeof(m_currViewProjInv));
    m_hasCameraMatrices = true;
    m_hasPrevMatrix = true;
    return true;
}

void ReconstructionPass::ClearCameraMatrices() {
    std::lock_guard<std::mutex> lock(m_cameraMutex);
    std::memset(m_currViewProj, 0, sizeof(m_currViewProj));
    std::memset(m_currViewProjInv, 0, sizeof(m_currViewProjInv));
    std::memset(m_prevViewProj, 0, sizeof(m_prevViewProj));
    m_hasCameraMatrices = false;
    m_hasPrevMatrix = false;
}

CBRCameraUniforms ReconstructionPass::BuildCameraUniforms(bool consumeHistoryReset) const {
    CBRCameraUniforms u{};
    const auto cfg = ConfigManager::Get().GetConfig();
    u.sharpeningStrength = std::clamp(cfg.sharpeningStrength, 0.0f, 1.0f);
    u.enableCameraFallback = cfg.enableCameraMotionFallback ? 1u : 0u;
    u.velocityScaleX = std::isfinite(cfg.velocityScaleX) ? std::clamp(cfg.velocityScaleX, -4.0f, 4.0f) : 1.0f;
    u.velocityScaleY = std::isfinite(cfg.velocityScaleY) ? std::clamp(cfg.velocityScaleY, -4.0f, 4.0f) : 1.0f;
    std::lock_guard<std::mutex> lock(m_cameraMutex);
    if (m_hasCameraMatrices) {
        std::memcpy(u.currViewProjInv, m_currViewProjInv, sizeof(u.currViewProjInv));
        std::memcpy(u.prevViewProj, m_prevViewProj, sizeof(u.prevViewProj));
        u.hasCameraMatrices = 1u;
    } else {
        u.currViewProjInv[0] = u.currViewProjInv[5] = u.currViewProjInv[10] = u.currViewProjInv[15] = 1.0f;
        u.prevViewProj[0] = u.prevViewProj[5] = u.prevViewProj[10] = u.prevViewProj[15] = 1.0f;
        u.hasCameraMatrices = 0u;
    }
    u.reservedPad = 0u;
    // Defect #100: bit 6 tells HLSL shaders ICtCp is intended (mirrors the
    // Vulkan specialization-constant gate; unused by GLSL).
    if (cfg.colorSpace == ColorSpace::ICtCp) {
        u.reservedPad |= 64u;
    }
    if (consumeHistoryReset && RenderTargetManager::Get().ConsumeForceHistoryReset()) {
        u.reservedPad |= 16u;
    }
    return u;
}

void* ReconstructionPass::ResolveVulkanDeviceProc(const char* name) const {
    void* vulkanModule = GetVulkanLoaderModule();
    auto rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    if (rawResolver && m_device) {
        if (void* p = rawResolver(m_device, name)) return p;
        return nullptr;
    }
    if (vulkanModule && m_device) {
        auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
        if (pfnGetDeviceProcAddr) {
            if (void* p = pfnGetDeviceProcAddr(m_device, name)) return p;
        }
    }
    return vulkanModule ? GetVulkanLoaderSymbol(vulkanModule, name) : nullptr;
}

void* ReconstructionPass::GetOrCreateCachedVulkanImageView(void* image, uint32_t format, uint32_t aspectMask) {
    if (!m_device || !image || format == 0u || aspectMask == 0u) {
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
        for (const auto& entry : m_zeroCopyViews) {
            if (entry.image == image && entry.format == format && entry.aspectMask == aspectMask && entry.view != nullptr) {
                return entry.view;
            }
        }
    }
    if (!m_pfnCreateImageView) {
        m_pfnCreateImageView = reinterpret_cast<PFN_CreateImageView>(ResolveVulkanDeviceProc("vkCreateImageView"));
    }
    if (!m_pfnDestroyImageView) {
        m_pfnDestroyImageView = reinterpret_cast<PFN_DestroyImageView>(ResolveVulkanDeviceProc("vkDestroyImageView"));
    }
    if (!m_pfnCreateImageView) {
        return nullptr;
    }

    constexpr uint32_t kVkStructureTypeImageViewCreateInfo = 15u;
    constexpr uint32_t kVkImageViewType2D = 1u;
    MinimalVkImageViewCreateInfoLocal viewInfo{};
    viewInfo.sType = kVkStructureTypeImageViewCreateInfo;
    viewInfo.viewType = kVkImageViewType2D;
    viewInfo.image = image;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = aspectMask;
    viewInfo.subresourceRange.baseMipLevel = 0u;
    viewInfo.subresourceRange.levelCount = 1u;
    viewInfo.subresourceRange.baseArrayLayer = 0u;
    viewInfo.subresourceRange.layerCount = 1u;

    void* createdView = nullptr;
    const int vkRes = m_pfnCreateImageView(m_device, &viewInfo, nullptr, &createdView);
    if (vkRes != 0 || !createdView) {
        return nullptr;
    }

    void* duplicateView = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
        for (const auto& entry : m_zeroCopyViews) {
            if (entry.image == image && entry.format == format && entry.aspectMask == aspectMask && entry.view != nullptr) {
                duplicateView = createdView;
                createdView = entry.view;
                break;
            }
        }
        if (!duplicateView) {
            m_zeroCopyViews.push_back({ image, format, aspectMask, createdView });
        }
    }
    if (duplicateView && m_pfnDestroyImageView) {
        m_pfnDestroyImageView(m_device, duplicateView, nullptr);
    }
    return createdView;
}

void ReconstructionPass::InvalidateCachedVulkanImageViews(void* vkImage) {
    if (!vkImage) return;
    std::vector<void*> toDestroy;
    {
        std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
        for (auto it = m_zeroCopyViews.begin(); it != m_zeroCopyViews.end();) {
            if (it->image == vkImage) {
                if (it->view) {
                    toDestroy.push_back(it->view);
                }
                it = m_zeroCopyViews.erase(it);
            } else {
                ++it;
            }
        }
        for (void* view : toDestroy) {
            for (uint32_t p = 0u; p < 2u; ++p) {
                for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                    if (m_boundStage1QuarterColorView[p][s] == view) {
                        m_boundStage1QuarterColorView[p][s] = nullptr;
                    }
                    if (m_boundStage1QuarterDepthView[p][s] == view) {
                        m_boundStage1QuarterDepthView[p][s] = nullptr;
                    }
                    if (m_boundStage1VelocityView[p][s] == view) {
                        m_boundStage1VelocityView[p][s] = nullptr;
                    }
                }
            }
        }
    }
    if (!toDestroy.empty() && m_device) {
        if (!m_pfnDestroyImageView) {
            m_pfnDestroyImageView = reinterpret_cast<PFN_DestroyImageView>(ResolveVulkanDeviceProc("vkDestroyImageView"));
        }
        if (m_pfnDestroyImageView) {
            for (void* view : toDestroy) {
                m_pfnDestroyImageView(m_device, view, nullptr);
            }
        }
    }
}

void ReconstructionPass::ClearCachedVulkanImageViews() {
    std::vector<CachedZeroCopyImageView> localViews;
    {
        std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
        localViews.swap(m_zeroCopyViews);
        for (uint32_t p = 0u; p < 2u; ++p) {
            for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                m_boundStage1QuarterColorView[p][s] = nullptr;
                m_boundStage1QuarterDepthView[p][s] = nullptr;
                m_boundStage1VelocityView[p][s] = nullptr;
            }
        }
    }
    if (!localViews.empty() && m_device) {
        if (!m_pfnDestroyImageView) {
            m_pfnDestroyImageView = reinterpret_cast<PFN_DestroyImageView>(ResolveVulkanDeviceProc("vkDestroyImageView"));
        }
        if (m_pfnDestroyImageView) {
            for (const auto& entry : localViews) {
                if (entry.view) {
                    m_pfnDestroyImageView(m_device, entry.view, nullptr);
                }
            }
        }
    }
}

bool ReconstructionPass::BindStage1QuarterViewsForSlot(uint32_t readIdx, uint32_t uboSlot,
                                                       void* quarterColorView, void* quarterDepthView,
                                                       void* velocityView) {
    std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
    const uint32_t p = readIdx & 1u;
    const uint32_t s = uboSlot % kMaxInFlightFrames;
    void* dstSet = m_descriptorSets[p][s];
    if (!dstSet || !m_device || !quarterColorView || !quarterDepthView) {
        return false;
    }
    if (!RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        return false;
    }
    const auto& rtmRes = RenderTargetManager::Get().GetVulkanResources();
    void* effectiveVelocityView = velocityView ? velocityView : rtmRes.velocity.view;
    if (!effectiveVelocityView) {
        return false;
    }
    if (m_boundStage1QuarterColorView[p][s] == quarterColorView &&
        m_boundStage1QuarterDepthView[p][s] == quarterDepthView &&
        m_boundStage1VelocityView[p][s] == effectiveVelocityView) {
        return true;
    }
    void* pointSampler = rtmRes.pointSampler;
    if (!pointSampler) {
        return false;
    }
    if (!m_pfnUpdateDescriptorSets) {
        m_pfnUpdateDescriptorSets = reinterpret_cast<PFN_UpdateDescriptorSets>(ResolveVulkanDeviceProc("vkUpdateDescriptorSets"));
    }
    if (!m_pfnUpdateDescriptorSets) {
        return false;
    }

    const MinimalVkDescriptorImageInfo imgInfos[3] = {
        { pointSampler, quarterColorView, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, quarterDepthView, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, effectiveVelocityView, kVkImageLayoutShaderReadOnlyOptimal }
    };
    const uint32_t bindings[3] = { 0u, 1u, 4u };
    MinimalVkWriteDescriptorSet writes[3]{};
    for (uint32_t b = 0u; b < 3u; ++b) {
        writes[b].sType = kVkStructureTypeWriteDescriptorSet;
        writes[b].dstSet = dstSet;
        writes[b].dstBinding = bindings[b];
        writes[b].descriptorCount = 1u;
        writes[b].descriptorType = kVkDescriptorTypeCombinedImageSampler;
        writes[b].pImageInfo = &imgInfos[b];
    }
    m_pfnUpdateDescriptorSets(m_device, 3u, writes, 0u, nullptr);
    m_boundStage1QuarterColorView[p][s] = quarterColorView;
    m_boundStage1QuarterDepthView[p][s] = quarterDepthView;
    m_boundStage1VelocityView[p][s] = effectiveVelocityView;
    return true;
}

bool ReconstructionPass::CreateVulkanPipeline() {
    if (!m_device) {
        return false;
    }

    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) {
        CBR_LOG_WARN("CreateVulkanPipeline: Vulkan loader library not loaded.");
        return false;
    }

    auto resolveDeviceFunc = [&](const char* name) -> void* {
        return ResolveVulkanDeviceProc(name);
    };

    auto pfnCreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(resolveDeviceFunc("vkCreateShaderModule"));
    auto pfnDestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(resolveDeviceFunc("vkDestroyShaderModule"));
    auto pfnCreatePipelineLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(resolveDeviceFunc("vkCreatePipelineLayout"));
    auto pfnCreateComputePipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(resolveDeviceFunc("vkCreateComputePipelines"));

    if (!pfnCreateShaderModule || !pfnDestroyShaderModule || !pfnCreatePipelineLayout || !pfnCreateComputePipelines) {
        CBR_LOG_ERROR("CreateVulkanPipeline: failed to resolve core Vulkan pipeline functions.");
        return false;
    }

    auto pfnCreateDescriptorSetLayout = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(resolveDeviceFunc("vkCreateDescriptorSetLayout"));
    auto pfnDestroyDescriptorSetLayout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(resolveDeviceFunc("vkDestroyDescriptorSetLayout"));
    auto pfnDestroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"));

    MinimalVkPushConstantRange pcRange{};
    pcRange.stageFlags = kVkShaderStageComputeBit;
    pcRange.offset = 0;
    pcRange.size = sizeof(ReconstructionPushConstants);

    // 8 bindings matching cbr_reconstruct.comp (set = 0):
    // Bindings 0..4: combined image samplers
    // Bindings 5..6: storage images (OutputImage, OutputDepth)
    // Binding  7:    CBRCameraData uniform buffer (matrices, sharpening, velocityScale)
    MinimalVkDescriptorSetLayoutBinding dsBindings[8]{};
    for (uint32_t i = 0; i < 5; ++i) {
        dsBindings[i].binding = i;
        dsBindings[i].descriptorType = kVkDescriptorTypeCombinedImageSampler;
        dsBindings[i].descriptorCount = 1;
        dsBindings[i].stageFlags = kVkShaderStageComputeBit;
    }
    for (uint32_t i = 5; i < 7; ++i) {
        dsBindings[i].binding = i;
        dsBindings[i].descriptorType = kVkDescriptorTypeStorageImage;
        dsBindings[i].descriptorCount = 1;
        dsBindings[i].stageFlags = kVkShaderStageComputeBit;
    }
    dsBindings[7].binding = 7;
    dsBindings[7].descriptorType = kVkDescriptorTypeUniformBuffer;
    dsBindings[7].descriptorCount = 1;
    dsBindings[7].stageFlags = kVkShaderStageComputeBit;

    MinimalVkDescriptorSetLayoutCreateInfo dsLayoutInfo{};
    dsLayoutInfo.sType = kVkStructureTypeDescriptorSetLayoutCreateInfo;
    dsLayoutInfo.bindingCount = 8;
    dsLayoutInfo.pBindings = dsBindings;

    void* descriptorSetLayout = nullptr;
    if (!pfnCreateDescriptorSetLayout) {
        // Defect #97: never report success with a null descriptor-set layout.
        CBR_LOG_ERROR("vkCreateDescriptorSetLayout unresolved; pipeline creation failed.");
        return false;
    }
    {
        const int dsRes = pfnCreateDescriptorSetLayout(m_device, &dsLayoutInfo, nullptr, &descriptorSetLayout);
        if (dsRes != 0 || !descriptorSetLayout) {
            CBR_LOG_ERROR("vkCreateDescriptorSetLayout failed with error code: %d", dsRes);
            return false;
        }
    }

    MinimalVkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = kVkStructureTypePipelineLayoutCreateInfo;
    layoutInfo.setLayoutCount = descriptorSetLayout ? 1 : 0;
    layoutInfo.pSetLayouts = descriptorSetLayout ? &descriptorSetLayout : nullptr;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pcRange;

    void* pipelineLayout = nullptr;
    int res = pfnCreatePipelineLayout(m_device, &layoutInfo, nullptr, &pipelineLayout);
    if (res != 0 || !pipelineLayout) {
        CBR_LOG_ERROR("vkCreatePipelineLayout failed with error code: %d", res);
        if (descriptorSetLayout && pfnDestroyDescriptorSetLayout) {
            pfnDestroyDescriptorSetLayout(m_device, descriptorSetLayout, nullptr);
        }
        return false;
    }

    const auto modDir = GetCurrentModuleDirectory();
    auto appendSearchPaths = [&](std::vector<std::filesystem::path>& dstPaths, const std::string& filename) {
        if (!m_shaderDir.empty()) {
            dstPaths.push_back(m_shaderDir / filename);
        }
        if (!modDir.empty()) {
            dstPaths.push_back(modDir / "shaders" / filename);
            dstPaths.push_back(modDir / filename);
        }
        dstPaths.push_back(std::string("shaders/") + filename);
        dstPaths.push_back(std::string("shaders/spv/") + filename);
        dstPaths.push_back(std::string("package/cbr/shaders/") + filename);
    };

    auto tryBuildPipeline = [&](const std::vector<std::filesystem::path>& candidates,
                                const MinimalVkSpecializationInfo* specPtr,
                                void*& outPipeline,
                                std::filesystem::path& outResolvedPath,
                                size_t& outByteSize) -> bool {
        for (const auto& spvPath : candidates) {
            std::error_code ec;
            if (!std::filesystem::exists(spvPath, ec)) continue;
            const std::vector<uint32_t> spvBytes = LoadSpvFile(spvPath);
            if (spvBytes.empty()) continue;

            MinimalVkShaderModuleCreateInfo smCreate{};
            smCreate.sType = kVkStructureTypeShaderModuleCreateInfo;
            smCreate.codeSize = spvBytes.size() * sizeof(uint32_t);
            smCreate.pCode = spvBytes.data();

            void* smHandle = nullptr;
            const int smRes = pfnCreateShaderModule(m_device, &smCreate, nullptr, &smHandle);
            if (smRes != 0 || !smHandle) {
                CBR_LOG_WARN("vkCreateShaderModule failed for %s (code=%d); trying next candidate.",
                             PathToLogString(spvPath).c_str(), smRes);
                continue;
            }

            MinimalVkComputePipelineCreateInfo cpInfo{};
            cpInfo.sType = kVkStructureTypeComputePipelineCreateInfo;
            cpInfo.stage.sType = kVkStructureTypePipelineShaderStageCreateInfo;
            cpInfo.stage.stage = kVkShaderStageComputeBit;
            cpInfo.stage.module = smHandle;
            cpInfo.stage.pName = "main";
            cpInfo.stage.pSpecializationInfo = specPtr;
            cpInfo.layout = pipelineLayout;
            cpInfo.basePipelineIndex = -1;

            void* createdPipe = nullptr;
            const int cpRes = pfnCreateComputePipelines(m_device, nullptr, 1, &cpInfo, nullptr, &createdPipe);
            pfnDestroyShaderModule(m_device, smHandle, nullptr);
            if (cpRes == 0 && createdPipe) {
                outPipeline = createdPipe;
                outResolvedPath = spvPath;
                outByteSize = spvBytes.size() * sizeof(uint32_t);
                return true;
            }
            CBR_LOG_WARN("vkCreateComputePipelines failed for %s (code=%d); trying fallback.",
                         PathToLogString(spvPath).c_str(), cpRes);
        }
        return false;
    };

    const bool useSingleSample = (RenderTargetManager::Get().GetDimensions().msaaSamples == 1u);
    const bool useFp16 = m_vulkanFloat16Enabled.load(std::memory_order_acquire);

    std::vector<std::filesystem::path> searchPaths;
    if (useSingleSample) {
        if (useFp16) {
            appendSearchPaths(searchPaths, "cbr_reconstruct_1x_fp16.spv");
        }
        appendSearchPaths(searchPaths, "cbr_reconstruct_1x.spv");
    } else {
        if (useFp16) {
            appendSearchPaths(searchPaths, "cbr_reconstruct_fp16.spv");
        }
        appendSearchPaths(searchPaths, "cbr_reconstruct.spv");
    }

    const uint32_t enableICtCp = (ConfigManager::Get().GetConfig().colorSpace == ColorSpace::ICtCp) ? 1u : 0u;
    const MinimalVkSpecializationMapEntry specEntry{ 0u, 0u, sizeof(uint32_t) };
    const MinimalVkSpecializationInfo specInfo{ 1u, &specEntry, sizeof(enableICtCp), &enableICtCp };

    void* pipeline = nullptr;
    std::filesystem::path resolvedShaderPath;
    size_t resolvedByteSize = 0u;
    if (!tryBuildPipeline(searchPaths, &specInfo, pipeline, resolvedShaderPath, resolvedByteSize)) {
        static std::atomic<bool> s_loggedMissing{ false };
        if (!s_loggedMissing.exchange(true)) {
            CBR_LOG_WARN("SPIR-V shader binary 'cbr_reconstruct.spv' not found or failed compilation. Pipeline creation deferred.");
        }
        if (pfnDestroyPipelineLayout) pfnDestroyPipelineLayout(m_device, pipelineLayout, nullptr);
        if (descriptorSetLayout && pfnDestroyDescriptorSetLayout) {
            pfnDestroyDescriptorSetLayout(m_device, descriptorSetLayout, nullptr);
        }
        return false;
    }

    m_pipeline = pipeline;
    m_pipelineColorSpace = static_cast<int>(ConfigManager::Get().GetConfig().colorSpace); // Defect #100
    m_pipelineLayout = pipelineLayout;
    m_descriptorSetLayout = descriptorSetLayout;

    if (RenderTargetManager::Get().GetDimensions().msaaSamples == 1u) {
        m_pipeline1x = m_pipeline;
        m_ownsPipeline1x = false;
    } else {
        std::vector<std::filesystem::path> paths1x;
        if (useFp16) {
            appendSearchPaths(paths1x, "cbr_reconstruct_1x_fp16.spv");
        }
        appendSearchPaths(paths1x, "cbr_reconstruct_1x.spv");
        void* pipe1x = nullptr;
        std::filesystem::path resolved1xPath;
        size_t resolved1xBytes = 0u;
        if (tryBuildPipeline(paths1x, &specInfo, pipe1x, resolved1xPath, resolved1xBytes)) {
            m_pipeline1x = pipe1x;
            m_ownsPipeline1x = true;
            CBR_LOG_INFO("Loaded auxiliary 1x Pre-Tonemap Temporal SPIR-V shader: %s (%zu bytes)",
                         PathToLogString(resolved1xPath).c_str(), resolved1xBytes);
        }
    }

    // Variable-ratio 1x Pre-Tonemap Temporal pipeline for FSR 2 Quality/Balanced/Performance slots.
    // Uses dedicated 10-binding layout (0..7 shared + 8 u_ReactiveMask + 9 u_TransCompMask).
    void* fsr2DsLayout = nullptr;
    void* fsr2PipeLayout = nullptr;
    if (pfnCreateDescriptorSetLayout && pfnCreatePipelineLayout) {
        MinimalVkDescriptorSetLayoutBinding fsr2Bindings[10]{};
        for (uint32_t i = 0u; i < 5u; ++i) {
            fsr2Bindings[i].binding = i;
            fsr2Bindings[i].descriptorType = kVkDescriptorTypeCombinedImageSampler;
            fsr2Bindings[i].descriptorCount = 1u;
            fsr2Bindings[i].stageFlags = kVkShaderStageComputeBit;
        }
        for (uint32_t i = 5u; i < 7u; ++i) {
            fsr2Bindings[i].binding = i;
            fsr2Bindings[i].descriptorType = kVkDescriptorTypeStorageImage;
            fsr2Bindings[i].descriptorCount = 1u;
            fsr2Bindings[i].stageFlags = kVkShaderStageComputeBit;
        }
        fsr2Bindings[7].binding = 7u;
        fsr2Bindings[7].descriptorType = kVkDescriptorTypeUniformBuffer;
        fsr2Bindings[7].descriptorCount = 1u;
        fsr2Bindings[7].stageFlags = kVkShaderStageComputeBit;
        for (uint32_t i = 8u; i < 10u; ++i) {
            fsr2Bindings[i].binding = i;
            fsr2Bindings[i].descriptorType = kVkDescriptorTypeCombinedImageSampler;
            fsr2Bindings[i].descriptorCount = 1u;
            fsr2Bindings[i].stageFlags = kVkShaderStageComputeBit;
        }
        MinimalVkDescriptorSetLayoutCreateInfo fsr2DsInfo{};
        fsr2DsInfo.sType = kVkStructureTypeDescriptorSetLayoutCreateInfo;
        fsr2DsInfo.bindingCount = 10u;
        fsr2DsInfo.pBindings = fsr2Bindings;
        if (pfnCreateDescriptorSetLayout(m_device, &fsr2DsInfo, nullptr, &fsr2DsLayout) == 0 && fsr2DsLayout) {
            MinimalVkPipelineLayoutCreateInfo fsr2PlInfo{};
            fsr2PlInfo.sType = kVkStructureTypePipelineLayoutCreateInfo;
            fsr2PlInfo.setLayoutCount = 1u;
            fsr2PlInfo.pSetLayouts = &fsr2DsLayout;
            fsr2PlInfo.pushConstantRangeCount = 1u;
            fsr2PlInfo.pPushConstantRanges = &pcRange;
            if (pfnCreatePipelineLayout(m_device, &fsr2PlInfo, nullptr, &fsr2PipeLayout) != 0 || !fsr2PipeLayout) {
                if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, fsr2DsLayout, nullptr);
                fsr2DsLayout = nullptr;
                fsr2PipeLayout = nullptr;
            }
        }
    }
    m_fsr2DescriptorSetLayout = fsr2DsLayout;
    m_fsr2PipelineLayout = fsr2PipeLayout;

    if (fsr2PipeLayout) {
        auto tryBuildFsr2Pipeline = [&](const std::vector<std::filesystem::path>& candidates,
                                        const MinimalVkSpecializationInfo* specPtr,
                                        void*& outPipeline,
                                        std::filesystem::path& outResolvedPath,
                                        size_t& outByteSize) -> bool {
            for (const auto& spvPath : candidates) {
                std::error_code ec;
                if (!std::filesystem::exists(spvPath, ec)) continue;
                const std::vector<uint32_t> spvBytes = LoadSpvFile(spvPath);
                if (spvBytes.empty()) continue;
                MinimalVkShaderModuleCreateInfo smCreate{};
                smCreate.sType = kVkStructureTypeShaderModuleCreateInfo;
                smCreate.codeSize = spvBytes.size() * sizeof(uint32_t);
                smCreate.pCode = spvBytes.data();
                void* smHandle = nullptr;
                if (pfnCreateShaderModule(m_device, &smCreate, nullptr, &smHandle) != 0 || !smHandle) continue;
                MinimalVkComputePipelineCreateInfo cpInfo{};
                cpInfo.sType = kVkStructureTypeComputePipelineCreateInfo;
                cpInfo.stage.sType = kVkStructureTypePipelineShaderStageCreateInfo;
                cpInfo.stage.stage = kVkShaderStageComputeBit;
                cpInfo.stage.module = smHandle;
                cpInfo.stage.pName = "main";
                cpInfo.stage.pSpecializationInfo = specPtr;
                cpInfo.layout = fsr2PipeLayout;
                cpInfo.basePipelineIndex = -1;
                void* createdPipe = nullptr;
                const int cpRes = pfnCreateComputePipelines(m_device, nullptr, 1, &cpInfo, nullptr, &createdPipe);
                pfnDestroyShaderModule(m_device, smHandle, nullptr);
                if (cpRes == 0 && createdPipe) {
                    outPipeline = createdPipe;
                    outResolvedPath = spvPath;
                    outByteSize = spvBytes.size() * sizeof(uint32_t);
                    return true;
                }
            }
            return false;
        };
        std::vector<std::filesystem::path> temporal1xPaths;
        if (useFp16) {
            appendSearchPaths(temporal1xPaths, "cbr_temporal_1x_fp16.spv");
        }
        appendSearchPaths(temporal1xPaths, "cbr_temporal_1x.spv");
        void* pipeTemp1x = nullptr;
        std::filesystem::path resolvedTemp1xPath;
        size_t resolvedTemp1xBytes = 0u;
        if (tryBuildFsr2Pipeline(temporal1xPaths, &specInfo, pipeTemp1x, resolvedTemp1xPath, resolvedTemp1xBytes)) {
            m_temporal1xPipeline = pipeTemp1x;
            m_ownsTemporal1xPipeline = true;
            CBR_LOG_INFO("Loaded variable-ratio 1x Pre-Tonemap Temporal SPIR-V shader: %s (%zu bytes)",
                         PathToLogString(resolvedTemp1xPath).c_str(), resolvedTemp1xBytes);
        }
        std::vector<std::filesystem::path> temporal1xNoLdsPaths;
        if (useFp16) {
            appendSearchPaths(temporal1xNoLdsPaths, "cbr_temporal_1x_nolds_fp16.spv");
        }
        appendSearchPaths(temporal1xNoLdsPaths, "cbr_temporal_1x_nolds.spv");
        void* pipeTemp1xNoLds = nullptr;
        std::filesystem::path resolvedNoLdsPath;
        size_t resolvedNoLdsBytes = 0u;
        if (tryBuildFsr2Pipeline(temporal1xNoLdsPaths, &specInfo, pipeTemp1xNoLds, resolvedNoLdsPath, resolvedNoLdsBytes)) {
            m_temporal1xNoLdsPipeline = pipeTemp1xNoLds;
            m_ownsTemporal1xNoLdsPipeline = true;
            CBR_LOG_INFO("Loaded variable-ratio 1x Pre-Tonemap Temporal (no-LDS) SPIR-V shader: %s (%zu bytes)",
                         PathToLogString(resolvedNoLdsPath).c_str(), resolvedNoLdsBytes);
        }
        std::vector<std::filesystem::path> temporal1xDirectPaths;
        if (useFp16) {
            appendSearchPaths(temporal1xDirectPaths, "cbr_temporal_1x_nolds_direct_fp16.spv");
        }
        appendSearchPaths(temporal1xDirectPaths, "cbr_temporal_1x_nolds_direct.spv");
        void* pipeTemp1xDirect = nullptr;
        std::filesystem::path resolvedDirectPath;
        size_t resolvedDirectBytes = 0u;
        if (tryBuildFsr2Pipeline(temporal1xDirectPaths, &specInfo, pipeTemp1xDirect, resolvedDirectPath, resolvedDirectBytes)) {
            m_temporal1xDirectPipeline = pipeTemp1xDirect;
            m_ownsTemporal1xDirectPipeline = true;
            CBR_LOG_INFO("Loaded variable-ratio 1x Pre-Tonemap Temporal (no-LDS direct-out) SPIR-V shader: %s (%zu bytes)",
                         PathToLogString(resolvedDirectPath).c_str(), resolvedDirectBytes);
        }
    }

    CBR_LOG_INFO("Loaded Stage-1 Reconstruction SPIR-V shader from: %s (%zu bytes, kEnableICtCp=%u, MsaaSamples=%u, fp16Device=%d).",
                 PathToLogString(resolvedShaderPath).c_str(), resolvedByteSize,
                 enableICtCp, RenderTargetManager::Get().GetDimensions().msaaSamples, useFp16 ? 1 : 0);

    // Stage-2 Guided Present Composite pipeline (prefers FP16 when device enables shaderFloat16, falls back cleanly to FP32)
    {
        std::vector<std::filesystem::path> presentPaths;
        if (useFp16) {
            appendSearchPaths(presentPaths, "cbr_guided_present_fp16.spv");
        }
        appendSearchPaths(presentPaths, "cbr_guided_present.spv");

        void* pPipe = nullptr;
        std::filesystem::path resolvedPresentPath;
        size_t resolvedPresentBytes = 0u;
        if (tryBuildPipeline(presentPaths, nullptr, pPipe, resolvedPresentPath, resolvedPresentBytes)) {
            m_presentPipeline = pPipe;
            m_ownsPresentPipeline = true;
            CBR_LOG_INFO("Loaded Stage-2 Guided Present SPIR-V shader: %s (%zu bytes)",
                         PathToLogString(resolvedPresentPath).c_str(), resolvedPresentBytes);
        } else {
            CBR_LOG_WARN("Stage-2 shader 'cbr_guided_present.spv' not found; guided present composite unavailable.");
        }
    }
    struct HudUniformData {
        uint32_t targetWidth;
        uint32_t targetHeight;
        uint32_t panelX;
        uint32_t panelY;
        uint32_t panelW;
        uint32_t panelH;
        uint32_t scale;
        uint32_t lineCount;
        uint32_t accentRgba;
        uint32_t cols;
        uint32_t pad0;
        uint32_t pad1;
        uint32_t chars[10][8];
    };
    static_assert(sizeof(HudUniformData) == 368, "HudUniformData std140 ABI mismatch");

    // Optional Right-Side In-Game HUD Overlay pipeline (cbr_hud_overlay.spv; zero external dependencies)
    {
        std::vector<std::filesystem::path> hudPaths;
        appendSearchPaths(hudPaths, "cbr_hud_overlay.spv");
        std::vector<uint32_t> hudSpv;
        std::filesystem::path resolvedHudPath;
        for (const auto& spvPath : hudPaths) {
            std::error_code ec;
            if (!std::filesystem::exists(spvPath, ec)) continue;
            hudSpv = LoadSpvFile(spvPath);
            if (!hudSpv.empty()) {
                resolvedHudPath = spvPath;
                break;
            }
        }
        auto pfnCreateDescriptorPoolHud = reinterpret_cast<PFN_vkCreateDescriptorPool>(resolveDeviceFunc("vkCreateDescriptorPool"));
        auto pfnAllocateDescriptorSetsHud = reinterpret_cast<PFN_vkAllocateDescriptorSets>(resolveDeviceFunc("vkAllocateDescriptorSets"));
        if (!hudSpv.empty() && pfnCreateDescriptorSetLayout && pfnCreatePipelineLayout &&
            pfnCreateDescriptorPoolHud && pfnAllocateDescriptorSetsHud) {
            MinimalVkDescriptorSetLayoutBinding hudBindings[2]{};
            hudBindings[0].binding = 0u;
            hudBindings[0].descriptorType = kVkDescriptorTypeStorageImage;
            hudBindings[0].descriptorCount = 1u;
            hudBindings[0].stageFlags = kVkShaderStageComputeBit;
            hudBindings[1].binding = 1u;
            hudBindings[1].descriptorType = kVkDescriptorTypeUniformBuffer;
            hudBindings[1].descriptorCount = 1u;
            hudBindings[1].stageFlags = kVkShaderStageComputeBit;

            MinimalVkDescriptorSetLayoutCreateInfo hudDsInfo{};
            hudDsInfo.sType = kVkStructureTypeDescriptorSetLayoutCreateInfo;
            hudDsInfo.bindingCount = 2u;
            hudDsInfo.pBindings = hudBindings;

            void* hudDsLayout = nullptr;
            if (pfnCreateDescriptorSetLayout(m_device, &hudDsInfo, nullptr, &hudDsLayout) == 0 && hudDsLayout) {
                MinimalVkPipelineLayoutCreateInfo hudPlInfo{};
                hudPlInfo.sType = kVkStructureTypePipelineLayoutCreateInfo;
                hudPlInfo.setLayoutCount = 1u;
                hudPlInfo.pSetLayouts = &hudDsLayout;

                void* hudPipeLayout = nullptr;
                if (pfnCreatePipelineLayout(m_device, &hudPlInfo, nullptr, &hudPipeLayout) == 0 && hudPipeLayout) {
                    MinimalVkShaderModuleCreateInfo smCreate{};
                    smCreate.sType = kVkStructureTypeShaderModuleCreateInfo;
                    smCreate.codeSize = hudSpv.size() * sizeof(uint32_t);
                    smCreate.pCode = hudSpv.data();
                    void* smHandle = nullptr;
                    if (pfnCreateShaderModule(m_device, &smCreate, nullptr, &smHandle) == 0 && smHandle) {
                        MinimalVkComputePipelineCreateInfo cpInfo{};
                        cpInfo.sType = kVkStructureTypeComputePipelineCreateInfo;
                        cpInfo.stage.sType = kVkStructureTypePipelineShaderStageCreateInfo;
                        cpInfo.stage.stage = kVkShaderStageComputeBit;
                        cpInfo.stage.module = smHandle;
                        cpInfo.stage.pName = "main";
                        cpInfo.layout = hudPipeLayout;
                        cpInfo.basePipelineIndex = -1;
                        void* hudPipe = nullptr;
                        const int cpRes = pfnCreateComputePipelines(m_device, nullptr, 1, &cpInfo, nullptr, &hudPipe);
                        pfnDestroyShaderModule(m_device, smHandle, nullptr);
                        if (cpRes == 0 && hudPipe) {
                            MinimalVkDescriptorPoolSize hudPoolSizes[2]{};
                            hudPoolSizes[0].type = kVkDescriptorTypeStorageImage;
                            hudPoolSizes[0].descriptorCount = kMaxInFlightFrames;
                            hudPoolSizes[1].type = kVkDescriptorTypeUniformBuffer;
                            hudPoolSizes[1].descriptorCount = kMaxInFlightFrames;
                            MinimalVkDescriptorPoolCreateInfo hudPoolInfo{};
                            hudPoolInfo.sType = kVkStructureTypeDescriptorPoolCreateInfo;
                            hudPoolInfo.maxSets = kMaxInFlightFrames;
                            hudPoolInfo.poolSizeCount = 2u;
                            hudPoolInfo.pPoolSizes = hudPoolSizes;
                            void* hudPool = nullptr;
                            if (pfnCreateDescriptorPoolHud(m_device, &hudPoolInfo, nullptr, &hudPool) == 0 && hudPool) {
                                void* hudLayouts[kMaxInFlightFrames]{};
                                for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) hudLayouts[s] = hudDsLayout;
                                MinimalVkDescriptorSetAllocateInfo hudAlloc{};
                                hudAlloc.sType = kVkStructureTypeDescriptorSetAllocateInfo;
                                hudAlloc.descriptorPool = hudPool;
                                hudAlloc.descriptorSetCount = kMaxInFlightFrames;
                                hudAlloc.pSetLayouts = hudLayouts;
                                if (pfnAllocateDescriptorSetsHud(m_device, &hudAlloc, m_hudDescriptorSets) == 0 &&
                                    m_hudDescriptorSets[0]) {
                                    m_hudDescriptorSetLayout = hudDsLayout;
                                    m_hudPipelineLayout = hudPipeLayout;
                                    m_hudPipeline = hudPipe;
                                    m_ownsHudPipeline = true;
                                    m_hudDescriptorPool = hudPool;
                                    CBR_LOG_INFO("Loaded Right-Side HUD Overlay SPIR-V shader: %s (%zu bytes)",
                                                 PathToLogString(resolvedHudPath).c_str(), hudSpv.size() * sizeof(uint32_t));
                                } else {
                                    if (auto pfnDestroyPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(resolveDeviceFunc("vkDestroyDescriptorPool"))) {
                                        pfnDestroyPool(m_device, hudPool, nullptr);
                                    }
                                    if (auto pfnDestroyPipe = reinterpret_cast<PFN_vkDestroyPipeline>(resolveDeviceFunc("vkDestroyPipeline"))) {
                                        pfnDestroyPipe(m_device, hudPipe, nullptr);
                                    }
                                    if (auto pfnDestroyPL = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"))) {
                                        pfnDestroyPL(m_device, hudPipeLayout, nullptr);
                                    }
                                    if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, hudDsLayout, nullptr);
                                }
                            } else {
                                if (auto pfnDestroyPipe = reinterpret_cast<PFN_vkDestroyPipeline>(resolveDeviceFunc("vkDestroyPipeline"))) {
                                    pfnDestroyPipe(m_device, hudPipe, nullptr);
                                }
                                if (auto pfnDestroyPL = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"))) {
                                    pfnDestroyPL(m_device, hudPipeLayout, nullptr);
                                }
                                if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, hudDsLayout, nullptr);
                            }
                        } else {
                            if (auto pfnDestroyPL = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"))) {
                                pfnDestroyPL(m_device, hudPipeLayout, nullptr);
                            }
                            if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, hudDsLayout, nullptr);
                        }
                    } else {
                        if (auto pfnDestroyPL = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"))) {
                            pfnDestroyPL(m_device, hudPipeLayout, nullptr);
                        }
                        if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, hudDsLayout, nullptr);
                    }
                } else {
                    if (pfnDestroyDescriptorSetLayout) pfnDestroyDescriptorSetLayout(m_device, hudDsLayout, nullptr);
                }
            }
        }
    }
    auto pfnCreateDescriptorPool = reinterpret_cast<PFN_vkCreateDescriptorPool>(resolveDeviceFunc("vkCreateDescriptorPool"));
    auto pfnAllocateDescriptorSets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(resolveDeviceFunc("vkAllocateDescriptorSets"));
    void* descriptorPool = nullptr;
    constexpr uint32_t kTotalDescriptorSets = 4u * kMaxInFlightFrames;
    void* descriptorSets[kTotalDescriptorSets]{};

    if (descriptorSetLayout && pfnCreateDescriptorPool && pfnAllocateDescriptorSets) {
        MinimalVkDescriptorPoolSize poolSizes[3]{};
        poolSizes[0].type = kVkDescriptorTypeCombinedImageSampler;
        poolSizes[0].descriptorCount = 5u * kTotalDescriptorSets;
        poolSizes[1].type = kVkDescriptorTypeStorageImage;
        poolSizes[1].descriptorCount = 2u * kTotalDescriptorSets;
        poolSizes[2].type = kVkDescriptorTypeUniformBuffer;
        poolSizes[2].descriptorCount = kTotalDescriptorSets;

        MinimalVkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = kVkStructureTypeDescriptorPoolCreateInfo;
        poolInfo.maxSets = kTotalDescriptorSets; // 2 ping-pong sets x 4 in-flight UBO slots (Pass 1 + Pass 2)
        poolInfo.poolSizeCount = 3;
        poolInfo.pPoolSizes = poolSizes;

        res = pfnCreateDescriptorPool(m_device, &poolInfo, nullptr, &descriptorPool);
        if (res == 0 && descriptorPool) {
            void* layouts[kTotalDescriptorSets]{};
            for (uint32_t i = 0u; i < kTotalDescriptorSets; ++i) {
                layouts[i] = descriptorSetLayout;
            }
            MinimalVkDescriptorSetAllocateInfo allocInfo{};
            allocInfo.sType = kVkStructureTypeDescriptorSetAllocateInfo;
            allocInfo.descriptorPool = descriptorPool;
            allocInfo.descriptorSetCount = kTotalDescriptorSets;
            allocInfo.pSetLayouts = layouts;

            res = pfnAllocateDescriptorSets(m_device, &allocInfo, descriptorSets);
            if (res != 0 || !descriptorSets[0]) {
                CBR_LOG_WARN("vkAllocateDescriptorSets warning (code: %d); descriptor set binding deferred.", res);
            }
        }
    }

    m_descriptorPool = descriptorPool;
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_descriptorSets[0][s] = descriptorSets[s];
        m_descriptorSets[1][s] = descriptorSets[kMaxInFlightFrames + s];
        m_presentDescriptorSets[0][s] = descriptorSets[2u * kMaxInFlightFrames + s];
        m_presentDescriptorSets[1][s] = descriptorSets[3u * kMaxInFlightFrames + s];
        m_fsr2DescriptorSets[0][s] = nullptr;
        m_fsr2DescriptorSets[1][s] = nullptr;
    }

    if (m_fsr2DescriptorSetLayout && pfnCreateDescriptorPool && pfnAllocateDescriptorSets) {
        constexpr uint32_t kFsr2TotalSets = 2u * kMaxInFlightFrames;
        MinimalVkDescriptorPoolSize fsr2PoolSizes[3]{};
        fsr2PoolSizes[0].type = kVkDescriptorTypeCombinedImageSampler;
        fsr2PoolSizes[0].descriptorCount = 7u * kFsr2TotalSets; // bindings 0..4, 8, 9
        fsr2PoolSizes[1].type = kVkDescriptorTypeStorageImage;
        fsr2PoolSizes[1].descriptorCount = 2u * kFsr2TotalSets; // bindings 5, 6
        fsr2PoolSizes[2].type = kVkDescriptorTypeUniformBuffer;
        fsr2PoolSizes[2].descriptorCount = kFsr2TotalSets;      // binding 7

        MinimalVkDescriptorPoolCreateInfo fsr2PoolInfo{};
        fsr2PoolInfo.sType = kVkStructureTypeDescriptorPoolCreateInfo;
        fsr2PoolInfo.maxSets = kFsr2TotalSets;
        fsr2PoolInfo.poolSizeCount = 3u;
        fsr2PoolInfo.pPoolSizes = fsr2PoolSizes;

        void* fsr2Pool = nullptr;
        if (pfnCreateDescriptorPool(m_device, &fsr2PoolInfo, nullptr, &fsr2Pool) == 0 && fsr2Pool) {
            void* fsr2Layouts[kFsr2TotalSets]{};
            void* fsr2Sets[kFsr2TotalSets]{};
            for (uint32_t i = 0u; i < kFsr2TotalSets; ++i) fsr2Layouts[i] = m_fsr2DescriptorSetLayout;
            MinimalVkDescriptorSetAllocateInfo fsr2Alloc{};
            fsr2Alloc.sType = kVkStructureTypeDescriptorSetAllocateInfo;
            fsr2Alloc.descriptorPool = fsr2Pool;
            fsr2Alloc.descriptorSetCount = kFsr2TotalSets;
            fsr2Alloc.pSetLayouts = fsr2Layouts;
            if (pfnAllocateDescriptorSets(m_device, &fsr2Alloc, fsr2Sets) == 0) {
                m_fsr2DescriptorPool = fsr2Pool;
                for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                    m_fsr2DescriptorSets[0][s] = fsr2Sets[s];
                    m_fsr2DescriptorSets[1][s] = fsr2Sets[kMaxInFlightFrames + s];
                }
            } else if (auto pfnDestroyPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(resolveDeviceFunc("vkDestroyDescriptorPool"))) {
                pfnDestroyPool(m_device, fsr2Pool, nullptr);
            }
        }
    }

    // Cache Vulkan device function pointers to avoid GetProcAddress overhead in render hot loop
    m_pfnCmdPipelineBarrier = reinterpret_cast<PFN_CmdPipelineBarrier>(resolveDeviceFunc("vkCmdPipelineBarrier"));
    m_pfnCmdBlitImage = reinterpret_cast<PFN_CmdBlitImage>(resolveDeviceFunc("vkCmdBlitImage"));
    m_pfnCmdCopyImage = reinterpret_cast<PFN_CmdCopyImage>(resolveDeviceFunc("vkCmdCopyImage"));
    m_pfnCmdResolveImage = reinterpret_cast<PFN_CmdResolveImage>(resolveDeviceFunc("vkCmdResolveImage"));
    m_pfnCmdClearColorImage = reinterpret_cast<PFN_CmdClearColorImage>(resolveDeviceFunc("vkCmdClearColorImage"));
    m_pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(resolveDeviceFunc("vkCmdBindPipeline"));
    m_pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(resolveDeviceFunc("vkCmdBindDescriptorSets"));
    m_pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(resolveDeviceFunc("vkCmdPushConstants"));
    m_pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(resolveDeviceFunc("vkCmdDispatch"));
    m_pfnCmdResetQueryPool = reinterpret_cast<PFN_CmdResetQueryPool>(resolveDeviceFunc("vkCmdResetQueryPool"));
    m_pfnCmdWriteTimestamp = reinterpret_cast<PFN_CmdWriteTimestamp>(resolveDeviceFunc("vkCmdWriteTimestamp"));
    m_pfnGetQueryPoolResults = reinterpret_cast<PFN_GetQueryPoolResults>(resolveDeviceFunc("vkGetQueryPoolResults"));

    // Create host-visible coherent camera UBOs (Pass 1 + Pass 2, binding = 7)
    {
        auto pfnCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(resolveDeviceFunc("vkCreateBuffer"));
        auto pfnDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(resolveDeviceFunc("vkDestroyBuffer"));
        auto pfnGetBufMemReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(resolveDeviceFunc("vkGetBufferMemoryRequirements"));
        auto pfnAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(resolveDeviceFunc("vkAllocateMemory"));
        auto pfnFreeMem = reinterpret_cast<PFN_vkFreeMemory>(resolveDeviceFunc("vkFreeMemory"));
        auto pfnBindBufMem = reinterpret_cast<PFN_vkBindBufferMemory>(resolveDeviceFunc("vkBindBufferMemory"));
        auto pfnMapMem = reinterpret_cast<PFN_vkMapMemory>(resolveDeviceFunc("vkMapMemory"));
        auto pfnGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            GetVulkanLoaderSymbol(vulkanModule, "vkGetPhysicalDeviceMemoryProperties"));

        auto createHostVisibleUbo = [&](void*& outBuf, void*& outMem, void*& outMapped) {
            if (!pfnCreateBuffer || !pfnGetBufMemReqs || !pfnAllocMem || !pfnBindBufMem || !pfnMapMem) {
                return;
            }
            if (!m_vkPhysicalDevice || !pfnGetPhysMemProps) {
                return;
            }
            MinimalVkBufferCreateInfo bufInfo{};
            bufInfo.sType = kVkStructureTypeBufferCreateInfo;
            bufInfo.size = static_cast<uint64_t>(kMaxInFlightFrames * kUboSlotStride);
            bufInfo.usage = kVkBufferUsageUniformBufferBit;
            bufInfo.sharingMode = 0;

            void* uboBuf = nullptr;
            if (pfnCreateBuffer(m_device, &bufInfo, nullptr, &uboBuf) != 0 || !uboBuf) {
                return;
            }
            MinimalVkMemoryRequirements reqs{};
            pfnGetBufMemReqs(m_device, uboBuf, &reqs);

            uint32_t memTypeIdx = UINT32_MAX;
            MinimalVkPhysMemoryProps memProps{};
            pfnGetPhysMemProps(m_vkPhysicalDevice, &memProps);
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
                if ((reqs.memoryTypeBits & (1u << i)) &&
                    (memProps.memoryTypes[i].propertyFlags & kVkMemoryPropertyHostVisibleCoherentBits) ==
                        kVkMemoryPropertyHostVisibleCoherentBits) {
                    memTypeIdx = i;
                    break;
                }
            }
            if (memTypeIdx == UINT32_MAX) {
                if (pfnDestroyBuffer) pfnDestroyBuffer(m_device, uboBuf, nullptr);
                return;
            }

            MinimalVkMemoryAllocateInfo allocInfo{};
            allocInfo.sType = kVkStructureTypeMemoryAllocateInfo;
            allocInfo.allocationSize = reqs.size;
            allocInfo.memoryTypeIndex = memTypeIdx;

            void* uboMem = nullptr;
            if (pfnAllocMem(m_device, &allocInfo, nullptr, &uboMem) == 0 && uboMem) {
                if (pfnBindBufMem(m_device, uboBuf, uboMem, 0) == 0) {
                    void* mapped = nullptr;
                    const size_t totalUboBytes = kMaxInFlightFrames * kUboSlotStride;
                    if (pfnMapMem(m_device, uboMem, 0, totalUboBytes, 0, &mapped) == 0 && mapped) {
                        const CBRCameraUniforms initial = BuildCameraUniforms(false);
                        for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                            std::memcpy(static_cast<char*>(mapped) + s * kUboSlotStride, &initial, sizeof(initial));
                        }
                        outBuf = uboBuf;
                        outMem = uboMem;
                        outMapped = mapped;
                        return;
                    }
                }
                if (pfnFreeMem) pfnFreeMem(m_device, uboMem, nullptr);
            }
            if (pfnDestroyBuffer) pfnDestroyBuffer(m_device, uboBuf, nullptr);
        };

        createHostVisibleUbo(m_cameraUboBuffer, m_cameraUboMemory, m_cameraUboMapped);
        createHostVisibleUbo(m_presentCameraUboBuffer, m_presentCameraUboMemory, m_presentCameraUboMapped);

        if (m_hudPipeline && m_vkPhysicalDevice && pfnGetPhysMemProps) {
            MinimalVkBufferCreateInfo hBufInfo{};
            hBufInfo.sType = kVkStructureTypeBufferCreateInfo;
            hBufInfo.size = static_cast<uint64_t>(kMaxInFlightFrames * kHudUboSlotStride);
            hBufInfo.usage = kVkBufferUsageUniformBufferBit;
            hBufInfo.sharingMode = 0;
            void* hBuf = nullptr;
            if (pfnCreateBuffer(m_device, &hBufInfo, nullptr, &hBuf) == 0 && hBuf) {
                MinimalVkMemoryRequirements hReqs{};
                pfnGetBufMemReqs(m_device, hBuf, &hReqs);
                MinimalVkPhysMemoryProps hProps{};
                pfnGetPhysMemProps(m_vkPhysicalDevice, &hProps);
                uint32_t hMemType = UINT32_MAX;
                for (uint32_t i = 0u; i < hProps.memoryTypeCount; ++i) {
                    if ((hReqs.memoryTypeBits & (1u << i)) &&
                        (hProps.memoryTypes[i].propertyFlags & kVkMemoryPropertyHostVisibleCoherentBits) ==
                            kVkMemoryPropertyHostVisibleCoherentBits) {
                        hMemType = i;
                        break;
                    }
                }
                if (hMemType != UINT32_MAX) {
                    MinimalVkMemoryAllocateInfo hAlloc{};
                    hAlloc.sType = kVkStructureTypeMemoryAllocateInfo;
                    hAlloc.allocationSize = hReqs.size;
                    hAlloc.memoryTypeIndex = hMemType;
                    void* hMem = nullptr;
                    if (pfnAllocMem(m_device, &hAlloc, nullptr, &hMem) == 0 && hMem) {
                        void* hMapped = nullptr;
                        if (pfnBindBufMem(m_device, hBuf, hMem, 0) == 0 &&
                            pfnMapMem(m_device, hMem, 0, kMaxInFlightFrames * kHudUboSlotStride, 0, &hMapped) == 0 && hMapped) {
                            std::memset(hMapped, 0, kMaxInFlightFrames * kHudUboSlotStride);
                            m_hudUboBuffer = hBuf;
                            m_hudUboMemory = hMem;
                            m_hudUboMapped = hMapped;
                        } else {
                            if (pfnFreeMem) pfnFreeMem(m_device, hMem, nullptr);
                            if (pfnDestroyBuffer) pfnDestroyBuffer(m_device, hBuf, nullptr);
                        }
                    } else {
                        if (pfnDestroyBuffer) pfnDestroyBuffer(m_device, hBuf, nullptr);
                    }
                } else {
                    if (pfnDestroyBuffer) pfnDestroyBuffer(m_device, hBuf, nullptr);
                }
            }
        }
    }

    // Create double-buffered 2-timestamp VkQueryPool instances for GPU dispatch duration telemetry (Item M-05)
    m_vkTimestampPeriodNs = 0.0f;
#if defined(CBR_HAS_VULKAN_HEADER)
    if (m_vkPhysicalDevice) {
        auto pfnGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            GetVulkanLoaderSymbol(vulkanModule, "vkGetPhysicalDeviceProperties"));
        if (pfnGetPhysProps) {
            VkPhysicalDeviceProperties props{};
            pfnGetPhysProps(m_vkPhysicalDevice, &props);
            m_vkTimestampPeriodNs = props.limits.timestampPeriod;
        }
    }
#endif
    if (m_vkTimestampPeriodNs <= 0.0f && m_vkPhysicalDevice) {
        auto pfnGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            GetVulkanLoaderSymbol(vulkanModule, "vkGetPhysicalDeviceProperties"));
        if (pfnGetPhysProps) {
            uint32_t propsHeader[256]{};
            pfnGetPhysProps(m_vkPhysicalDevice, propsHeader);
            // VkPhysicalDeviceProperties memory layout (vulkan_core.h):
            //   Fixed prefix: apiVersion(4) + driverVersion(4) + vendorID(4) + deviceID(4) + deviceType(4)
            //   VkPhysicalDeviceProperties layout:
            //     apiVersion(4) + driverVersion(4) + vendorID(4) + deviceID(4) + deviceType(4)
            //     + deviceName[256] + pipelineCacheUUID[16] = 292 bytes + 4 bytes alignment padding = 296 (limits offset = 296).
            //   VkPhysicalDeviceLimits: timestampPeriod is preceded by 96 members + alignment padding:
            //     - 64-bit (LP64/LLP64: size_t=8, VkDeviceSize=8): timestampPeriod is at limits offset 424.
            //     - 32-bit (size_t=4, VkDeviceSize=8): timestampPeriod is at limits offset 416.
            //   Absolute offset in VkPhysicalDeviceProperties: 296 + 424 = 720 on 64-bit, 296 + 416 = 712 on 32-bit (H-05).
            constexpr size_t kTimestampPeriodOffset = (sizeof(void*) == 8) ? 720 : 712;
#if defined(CBR_HAS_VULKAN_HEADER)
            static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296, "limits padding drift");
            static_assert(offsetof(VkPhysicalDeviceProperties, limits) + offsetof(VkPhysicalDeviceLimits, timestampPeriod) == kTimestampPeriodOffset,
                          "timestampPeriod offset drift");
#endif
            float extractedPeriod = 0.0f;
            std::memcpy(&extractedPeriod, reinterpret_cast<const char*>(propsHeader) + kTimestampPeriodOffset, sizeof(extractedPeriod));
            if (std::isfinite(extractedPeriod) && extractedPeriod > 0.0f && extractedPeriod <= 1000.0f) {
                m_vkTimestampPeriodNs = extractedPeriod;
            }
        }
    }
    auto pfnCreateQueryPool = reinterpret_cast<PFN_vkCreateQueryPool>(resolveDeviceFunc("vkCreateQueryPool"));
    if (pfnCreateQueryPool) {
        MinimalVkQueryPoolCreateInfo qpInfo{};
        qpInfo.sType = kVkStructureTypeQueryPoolCreateInfo;
        qpInfo.queryType = kVkQueryTypeTimestamp;
        qpInfo.queryCount = 4; // 0..1 = Stage 1 reconstruction, 2..3 = Stage 2 guided present
        for (uint32_t q = 0u; q < kMaxInFlightFrames; ++q) {
            m_vkQueryRecorded[0][q] = false;
            m_vkQueryRecorded[1][q] = false;
            void* qp = nullptr;
            if (pfnCreateQueryPool(m_device, &qpInfo, nullptr, &qp) == 0 && qp) {
                m_vkQueryPools[q] = qp;
            }
        }
    }

    CBR_LOG_INFO("Vulkan CBR reconstruction compute pipeline created successfully! (Pipeline: %p, Layout: %p, Descriptors: %p, Pool: %p, Sets: %p / %p)",
        m_pipeline, m_pipelineLayout, m_descriptorSetLayout, m_descriptorPool, m_descriptorSets[0][0], m_descriptorSets[1][0]);
    return true;
}

void ReconstructionPass::DestroyVulkanPipeline() {
    if (!m_device) return;
    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) return;

    auto rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
    auto resolveDeviceFunc = [&](const char* name) -> void* {
        if (rawResolver && m_device) {
            void* p = rawResolver(m_device, name);
            if (p) return p;
        }
        if (pfnGetDeviceProcAddr && m_device) {
            void* p = pfnGetDeviceProcAddr(m_device, name);
            if (p) return p;
        }
        return GetVulkanLoaderSymbol(vulkanModule, name);
    };

    auto pfnDeviceWaitIdle = reinterpret_cast<int (*)(void*)>(resolveDeviceFunc("vkDeviceWaitIdle"));
    if (m_device && pfnDeviceWaitIdle) {
        pfnDeviceWaitIdle(m_device);
    }
    ClearCachedVulkanImageViews();
    m_pfnCreateImageView = nullptr;
    m_pfnDestroyImageView = nullptr;
    m_pfnUpdateDescriptorSets = nullptr;

    auto pfnDestroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(resolveDeviceFunc("vkDestroyPipeline"));
    auto pfnDestroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(resolveDeviceFunc("vkDestroyPipelineLayout"));
    auto pfnDestroyDescriptorSetLayout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(resolveDeviceFunc("vkDestroyDescriptorSetLayout"));
    auto pfnDestroyDescriptorPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(resolveDeviceFunc("vkDestroyDescriptorPool"));
    auto pfnDestroyQueryPool = reinterpret_cast<PFN_vkDestroyQueryPool>(resolveDeviceFunc("vkDestroyQueryPool"));
    auto pfnUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(resolveDeviceFunc("vkUnmapMemory"));
    auto pfnDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(resolveDeviceFunc("vkDestroyBuffer"));
    auto pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(resolveDeviceFunc("vkFreeMemory"));

    auto destroyHostVisibleUbo = [&](void*& uboBuf, void*& uboMem, void*& uboMapped) {
        if (uboMapped && uboMem && pfnUnmapMemory) {
            pfnUnmapMemory(m_device, uboMem);
        }
        uboMapped = nullptr;
        if (uboBuf && pfnDestroyBuffer) {
            pfnDestroyBuffer(m_device, uboBuf, nullptr);
        }
        uboBuf = nullptr;
        if (uboMem && pfnFreeMemory) {
            pfnFreeMemory(m_device, uboMem, nullptr);
        }
        uboMem = nullptr;
    };
    destroyHostVisibleUbo(m_cameraUboBuffer, m_cameraUboMemory, m_cameraUboMapped);
    destroyHostVisibleUbo(m_presentCameraUboBuffer, m_presentCameraUboMemory, m_presentCameraUboMapped);
    destroyHostVisibleUbo(m_hudUboBuffer, m_hudUboMemory, m_hudUboMapped);

    for (uint32_t q = 0u; q < kMaxInFlightFrames; ++q) {
        if (m_vkQueryPools[q] && pfnDestroyQueryPool) {
            pfnDestroyQueryPool(m_device, m_vkQueryPools[q], nullptr);
        }
        m_vkQueryPools[q] = nullptr;
        m_vkQueryRecorded[0][q] = false;
        m_vkQueryRecorded[1][q] = false;
    }
    m_vkTimestampPeriodNs = 0.0f;

    if (m_descriptorPool && pfnDestroyDescriptorPool) {
        pfnDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
        m_descriptorPool = nullptr;
        for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
            m_descriptorSets[0][s] = nullptr;
            m_descriptorSets[1][s] = nullptr;
            m_presentDescriptorSets[0][s] = nullptr;
            m_presentDescriptorSets[1][s] = nullptr;
        }
    }
    if (m_hudDescriptorPool && pfnDestroyDescriptorPool) {
        pfnDestroyDescriptorPool(m_device, m_hudDescriptorPool, nullptr);
        m_hudDescriptorPool = nullptr;
        for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
            m_hudDescriptorSets[s] = nullptr;
        }
    }
    if (m_ownsHudPipeline && m_hudPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_hudPipeline, nullptr);
    }
    m_hudPipeline = nullptr;
    m_ownsHudPipeline = false;
    if (m_hudPipelineLayout && pfnDestroyPipelineLayout) {
        pfnDestroyPipelineLayout(m_device, m_hudPipelineLayout, nullptr);
        m_hudPipelineLayout = nullptr;
    }
    if (m_hudDescriptorSetLayout && pfnDestroyDescriptorSetLayout) {
        pfnDestroyDescriptorSetLayout(m_device, m_hudDescriptorSetLayout, nullptr);
        m_hudDescriptorSetLayout = nullptr;
    }
    m_hudDescriptorsBound.store(false, std::memory_order_release);
    if (m_ownsPresentPipeline && m_presentPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_presentPipeline, nullptr);
    }
    m_presentPipeline = nullptr;
    m_ownsPresentPipeline = false;
    DestroyFsr2DummyMask();
    DestroyFsr2PrevDepth();
    if (m_fsr2DescriptorPool && pfnDestroyDescriptorPool) {
        pfnDestroyDescriptorPool(m_device, m_fsr2DescriptorPool, nullptr);
        m_fsr2DescriptorPool = nullptr;
        for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
            m_fsr2DescriptorSets[0][s] = nullptr;
            m_fsr2DescriptorSets[1][s] = nullptr;
        }
    }
    if (m_ownsTemporal1xDirectPipeline && m_temporal1xDirectPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_temporal1xDirectPipeline, nullptr);
    }
    m_temporal1xDirectPipeline = nullptr;
    m_ownsTemporal1xDirectPipeline = false;
    if (m_ownsTemporal1xNoLdsPipeline && m_temporal1xNoLdsPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_temporal1xNoLdsPipeline, nullptr);
    }
    m_temporal1xNoLdsPipeline = nullptr;
    m_ownsTemporal1xNoLdsPipeline = false;
    if (m_ownsTemporal1xPipeline && m_temporal1xPipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_temporal1xPipeline, nullptr);
    }
    m_temporal1xPipeline = nullptr;
    m_ownsTemporal1xPipeline = false;
    if (m_fsr2PipelineLayout && pfnDestroyPipelineLayout) {
        pfnDestroyPipelineLayout(m_device, m_fsr2PipelineLayout, nullptr);
        m_fsr2PipelineLayout = nullptr;
    }
    if (m_fsr2DescriptorSetLayout && pfnDestroyDescriptorSetLayout) {
        pfnDestroyDescriptorSetLayout(m_device, m_fsr2DescriptorSetLayout, nullptr);
        m_fsr2DescriptorSetLayout = nullptr;
    }
    m_lastTemporal1xMode.store(-1, std::memory_order_relaxed);
    if (m_ownsPipeline1x && m_pipeline1x && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_pipeline1x, nullptr);
    }
    m_pipeline1x = nullptr;
    m_ownsPipeline1x = false;
    if (m_pipeline && pfnDestroyPipeline) {
        pfnDestroyPipeline(m_device, m_pipeline, nullptr);
        m_pipeline = nullptr;
    }
    if (m_pipelineLayout && pfnDestroyPipelineLayout) {
        pfnDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
        m_pipelineLayout = nullptr;
    }
    if (m_descriptorSetLayout && pfnDestroyDescriptorSetLayout) {
        pfnDestroyDescriptorSetLayout(m_device, m_descriptorSetLayout, nullptr);
        m_descriptorSetLayout = nullptr;
    }
    m_pfnCmdPipelineBarrier = nullptr;
    m_pfnCmdBlitImage = nullptr;
    m_pfnCmdCopyImage = nullptr;
    m_pfnCmdResolveImage = nullptr;
    m_pfnCmdClearColorImage = nullptr;
    m_pfnCmdBindPipeline = nullptr;
    m_pfnCmdBindDescriptorSets = nullptr;
    m_pfnCmdPushConstants = nullptr;
    m_pfnCmdDispatch = nullptr;
    m_pfnCmdResetQueryPool = nullptr;
    m_pfnCmdWriteTimestamp = nullptr;
    m_pfnGetQueryPoolResults = nullptr;
    m_pfnCreateImageView = nullptr;
    m_pfnDestroyImageView = nullptr;
    m_pfnUpdateDescriptorSets = nullptr;
    m_descriptorsBound.store(false);
    m_presentDescriptorsBound.store(false);
    m_initialLayoutsTransitioned.store(false, std::memory_order_release);
}

bool ReconstructionPass::InitializeVulkan(void* vkDevice, void* vkPhysicalDevice) {
    m_isVulkan.store(true);
    m_vkPhysicalDevice = vkPhysicalDevice;
    if (!vkDevice) {
        m_initialized.store(true);
        CBR_LOG_INFO("ReconstructionPass initialized for Vulkan API pipeline (device handle deferred).");
        return true;
    }

    // Reuse existing pipeline if already initialized on the same device (dimensions are resolution-independent)
    // Defect #100: colorSpace is baked in via specialization — a runtime toggle
    // must recreate the pipeline instead of silently clamping in RGB.
    if (m_initialized.load() && m_pipeline != nullptr && m_device == vkDevice &&
        m_pipelineColorSpace == static_cast<int>(ConfigManager::Get().GetConfig().colorSpace)) {
        return true;
    }

    // Destroy existing pipeline objects on swapchain recreation to prevent driver resource leakage
    if (m_pipeline || m_descriptorPool || m_pipelineLayout || m_descriptorSetLayout ||
        m_fsr2DescriptorPool || m_fsr2PipelineLayout || m_fsr2DescriptorSetLayout) {
        DestroyVulkanPipeline();
    }

    m_device = vkDevice;
    const bool pipelineCreated = CreateVulkanPipeline();
    m_initialized.store(pipelineCreated);
    return pipelineCreated;
}

bool ReconstructionPass::LoadDX12ShaderBytecode(const std::vector<std::string>& candidateNames,
                                                  const char* hlslFileName,
                                                  const std::vector<std::pair<std::string, std::string>>& d3dCompileMacros,
                                                  std::vector<uint8_t>& outFileBytes, void*& outCompiledBlob,
                                                  std::string* outUsedCandidate) {
    outFileBytes.clear();
    outCompiledBlob = nullptr;
    if (outUsedCandidate) outUsedCandidate->clear();
#if defined(_WIN32)
    const std::filesystem::path baseShaderDir = m_shaderDir.empty() ? std::filesystem::path("shaders") : m_shaderDir;
    const std::filesystem::path shaderDirs[] = { baseShaderDir, std::filesystem::path("shaders") };
    for (const std::string& name : candidateNames) {
        for (const auto& dir : shaderDirs) {
            const std::filesystem::path candidate = dir / name;
            std::ifstream f(candidate, std::ios::binary | std::ios::ate);
            if (f.is_open()) {
                const auto sz = f.tellg();
                if (sz > 16) {
                    outFileBytes.resize(static_cast<size_t>(sz));
                    f.seekg(0);
                    f.read(reinterpret_cast<char*>(outFileBytes.data()), sz);
                    CBR_LOG_INFO("Loaded precompiled DX12 shader bytecode from %s (%zu bytes).", PathToLogString(candidate).c_str(), outFileBytes.size());
                    if (outUsedCandidate) *outUsedCandidate = name;
                    return true;
                }
            }
        }
    }

    // Fallback: runtime-compile the HLSL source with d3dcompiler_47 (cs_5_1).
    std::filesystem::path hlslPath = baseShaderDir / hlslFileName;
    std::ifstream hlslFile(hlslPath, std::ios::binary | std::ios::ate);
    if (!hlslFile.is_open()) {
        hlslPath = std::filesystem::path("shaders") / hlslFileName;
        hlslFile.open(hlslPath, std::ios::binary | std::ios::ate);
    }
    if (!hlslFile.is_open()) {
        CBR_LOG_WARN("LoadDX12ShaderBytecode: could not find %s.", hlslFileName);
        return false;
    }
    const auto hlslSize = hlslFile.tellg();
    if (hlslSize <= 0) {
        return false;
    }
    std::string hlslSource(static_cast<size_t>(hlslSize), '\0');
    hlslFile.seekg(0);
    hlslFile.read(hlslSource.data(), hlslSize);

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
    HMODULE d3dCompilerMod = GetModuleHandleA("d3dcompiler_47.dll");
    if (!d3dCompilerMod) {
        d3dCompilerMod = LoadLibraryExA("d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!d3dCompilerMod) {
        CBR_LOG_WARN("LoadDX12ShaderBytecode: d3dcompiler_47.dll unavailable; DX12 shader deferred.");
        return false;
    }
    typedef long (__stdcall *PFN_D3DCompile)(
        const void*, size_t, const char*, const void*, void*,
        const char*, const char*, uint32_t, uint32_t, void**, void**);
    auto pfnD3DCompile = reinterpret_cast<PFN_D3DCompile>(
        reinterpret_cast<void*>(GetProcAddress(d3dCompilerMod, "D3DCompile")));
    if (!pfnD3DCompile) {
        CBR_LOG_WARN("LoadDX12ShaderBytecode: D3DCompile export unavailable in d3dcompiler_47.dll.");
        return false;
    }

    struct MinimalD3DShaderMacro {
        const char* Name;
        const char* Definition;
    };
    std::vector<MinimalD3DShaderMacro> macroDefs;
    macroDefs.reserve(d3dCompileMacros.size() + 1u);
    for (const auto& kv : d3dCompileMacros) {
        macroDefs.push_back({ kv.first.c_str(), kv.second.c_str() });
    }
    macroDefs.push_back({ nullptr, nullptr });
    const void* compileMacros = d3dCompileMacros.empty() ? nullptr : static_cast<const void*>(macroDefs.data());

    void* errBlob = nullptr;
    constexpr uint32_t kD3DCompileOptLevel3 = (1u << 15);
    const long hrCompile = pfnD3DCompile(
        hlslSource.data(), hlslSource.size(),
        hlslFileName, compileMacros, nullptr,
        "CSMain", "cs_5_1", kD3DCompileOptLevel3, 0,
        &outCompiledBlob, &errBlob);
    if (errBlob) {
        const void* errPtr = GetBlobPtr(errBlob);
        const size_t errLen = GetBlobSize(errBlob);
        if (errPtr && errLen > 0) {
            CBR_LOG_WARN("DX12 HLSL compiler message: %.*s", static_cast<int>(errLen), static_cast<const char*>(errPtr));
        }
        ReleaseBlobOrCom(errBlob);
    }
    if (hrCompile < 0 || !outCompiledBlob) {
        CBR_LOG_ERROR("LoadDX12ShaderBytecode: runtime HLSL compilation failed (HRESULT=0x%08lX).", static_cast<unsigned long>(hrCompile));
        ReleaseBlobOrCom(outCompiledBlob);
        return false;
    }
    if (outUsedCandidate) *outUsedCandidate = "d3dcompiler:cs_5_1";
    return true;
#else
    (void)candidateNames;
    (void)hlslFileName;
    (void)d3dCompileMacros;
    return false;
#endif
}

bool ReconstructionPass::CreateDX12Pipeline() {
#if defined(_WIN32)
    if (!m_d3d12Device) {
        return false;
    }

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

    HMODULE d3d12Mod = GetModuleHandleA("d3d12.dll");
    if (!d3d12Mod) {
        d3d12Mod = LoadLibraryExA("d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!d3d12Mod) {
        CBR_LOG_WARN("CreateDX12Pipeline: d3d12.dll unavailable.");
        return false;
    }

    typedef long (__stdcall *PFN_D3D12SerializeRootSignature)(
        const MinimalD3D12RootSignatureDesc*, uint32_t, void**, void**);
    auto pfnSerializeRootSig = reinterpret_cast<PFN_D3D12SerializeRootSignature>(
        reinterpret_cast<void*>(GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature")));
    if (!pfnSerializeRootSig) {
        CBR_LOG_ERROR("CreateDX12Pipeline: D3D12SerializeRootSignature not found.");
        return false;
    }

    // Phase 2: FP16 capability (D3D12_FEATURE_D3D12_OPTIONS4::Native16BitShaderOpsSupported,
    // CheckFeatureSupport = device vmt[13], feature id 23; struct is 12 bytes,
    // Native16BitShaderOpsSupported at offset 8). SM 6.2 DXIL variants are
    // preferred when supported; SM 6.0 remains the automatic fallback.
    bool native16Supported = false;
    {
        void** devVmt0 = *reinterpret_cast<void***>(m_d3d12Device);
        if (devVmt0 && devVmt0[13]) {
            struct FeatureOptions4 { uint32_t msaa64Kb; uint32_t sharedTier; uint32_t native16; };
            static_assert(sizeof(FeatureOptions4) == 12, "D3D12_FEATURE_DATA_D3D12_OPTIONS4 size mismatch");
            FeatureOptions4 opts4{};
            typedef long (__stdcall *PFN_CheckFeatureSupport)(void*, uint32_t, void*, uint32_t);
            if (reinterpret_cast<PFN_CheckFeatureSupport>(devVmt0[13])(m_d3d12Device, kDx12FeatureOptions4, &opts4, static_cast<uint32_t>(sizeof(opts4))) >= 0) {
                native16Supported = (opts4.native16 != 0u);
            }
        }
    }

    // 1. Load precompiled DXIL/CSO (SM 6.2 FP16 variant first when supported),
    //    otherwise compile shaders/cbr_reconstruct.hlsl via d3dcompiler_47 (H-06).
    const bool singleSampleMode = (RenderTargetManager::Get().GetDimensions().msaaSamples == 1u);
    std::vector<std::string> shaderCandidates;
    if (singleSampleMode) {
        if (native16Supported) {
            shaderCandidates.push_back("cbr_reconstruct_1x_fp16.cso");
            shaderCandidates.push_back("cbr_reconstruct_1x_fp16.dxil");
        }
        shaderCandidates.push_back("cbr_reconstruct_1x.cso");
        shaderCandidates.push_back("cbr_reconstruct_1x.dxil");
    } else {
        if (native16Supported) {
            shaderCandidates.push_back("cbr_reconstruct_fp16.cso");
            shaderCandidates.push_back("cbr_reconstruct_fp16.dxil");
        }
        shaderCandidates.push_back("cbr_reconstruct.cso");
        shaderCandidates.push_back("cbr_reconstruct.dxil");
    }
    std::vector<std::pair<std::string, std::string>> compileMacros;
    if (singleSampleMode) {
        compileMacros.push_back({ "CBR_SINGLE_SAMPLE", "1" });
    }
    std::vector<uint8_t> bytecodeBytes;
    void* compiledShaderBlob = nullptr;
    std::string usedShaderName;
    if (!LoadDX12ShaderBytecode(shaderCandidates, "cbr_reconstruct.hlsl", compileMacros,
                                bytecodeBytes, compiledShaderBlob, &usedShaderName)) {
        return false;
    }
    const bool usedFp16Variant = usedShaderName.find("_fp16") != std::string::npos;
    m_dx12Fp16Enabled.store(usedFp16Variant, std::memory_order_release);
    CBR_LOG_INFO("DX12 compute shader variant: %s (Native16BitShaderOpsSupported=%d).",
                 usedShaderName.c_str(), native16Supported ? 1 : 0);

    // 2. Serialize root signature matching shaders/cbr_reconstruct.hlsl (b0 constants, t0..t4 SRVs, u0..u1 UAVs, s0..s1 Samplers, b1 camera CBV)
    MinimalD3D12DescriptorRange srvRange{ kD3D12DescriptorRangeSRV, 5, 0, 0, 0xFFFFFFFFu };
    MinimalD3D12DescriptorRange uavRange{ kD3D12DescriptorRangeUAV, 2, 0, 0, 0xFFFFFFFFu };
    MinimalD3D12DescriptorRange samplerRange{ kD3D12DescriptorRangeSampler, 2, 0, 0, 0xFFFFFFFFu };

    MinimalD3D12RootParameter rootParams[5]{};
    rootParams[0].ParameterType = kD3D12RootParamType32BitConstants;
    rootParams[0].Constants = { 0, 0, static_cast<uint32_t>(sizeof(ReconstructionPushConstants) / 4u) };
    rootParams[0].ShaderVisibility = kD3D12ShaderVisibilityAll;

    rootParams[1].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[1].DescriptorTable = { 1, &srvRange };
    rootParams[1].ShaderVisibility = kD3D12ShaderVisibilityAll;

    rootParams[2].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[2].DescriptorTable = { 1, &uavRange };
    rootParams[2].ShaderVisibility = kD3D12ShaderVisibilityAll;

    rootParams[3].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[3].DescriptorTable = { 1, &samplerRange };
    rootParams[3].ShaderVisibility = kD3D12ShaderVisibilityAll;

    rootParams[4].ParameterType = kD3D12RootParamTypeCBV;
    rootParams[4].Descriptor = { 1, 0 };
    rootParams[4].ShaderVisibility = kD3D12ShaderVisibilityAll;

    MinimalD3D12RootSignatureDesc rsDesc{};
    rsDesc.NumParameters = 5;
    rsDesc.pParameters = rootParams;

    void* rsBlob = nullptr;
    void* rsErrBlob = nullptr;
    const long hrSer = pfnSerializeRootSig(&rsDesc, kD3D12RootSignatureVersion1, &rsBlob, &rsErrBlob);
    ReleaseBlobOrCom(rsErrBlob);
    if (hrSer < 0 || !rsBlob) {
        CBR_LOG_ERROR("CreateDX12Pipeline: D3D12SerializeRootSignature failed (0x%08lX).", static_cast<unsigned long>(hrSer));
        ReleaseBlobOrCom(rsBlob);
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }

    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    if (!devVmt || !devVmt[11] || !devVmt[16]) {
        ReleaseBlobOrCom(rsBlob);
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }

    typedef long (__stdcall *PFN_CreateComputePSO)(void*, const MinimalD3D12ComputePipelineStateDesc*, const GUID*, void**);
    typedef long (__stdcall *PFN_CreateRootSignature)(void*, uint32_t, const void*, size_t, const GUID*, void**);

    static const GUID kIID_ID3D12RootSignature =
        { 0xc54a6b66, 0x72df, 0x4ee8, { 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14 } };
    static const GUID kIID_ID3D12PipelineState =
        { 0x765a30f3, 0xf624, 0x4c6f, { 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45 } };

    auto pfnCreateRootSig = reinterpret_cast<PFN_CreateRootSignature>(devVmt[16]);
    auto pfnCreatePSO = reinterpret_cast<PFN_CreateComputePSO>(devVmt[11]);

    void* rootSig = nullptr;
    const long hrRS = pfnCreateRootSig(m_d3d12Device, 0, GetBlobPtr(rsBlob), GetBlobSize(rsBlob), &kIID_ID3D12RootSignature, &rootSig);
    ReleaseBlobOrCom(rsBlob);
    if (hrRS < 0 || !rootSig) {
        CBR_LOG_ERROR("CreateDX12Pipeline: CreateRootSignature failed (0x%08lX).", static_cast<unsigned long>(hrRS));
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }

    MinimalD3D12ComputePipelineStateDesc psoDesc{};
    psoDesc.pRootSignature = rootSig;
    psoDesc.CS.pShaderBytecode = compiledShaderBlob ? GetBlobPtr(compiledShaderBlob) : bytecodeBytes.data();
    psoDesc.CS.BytecodeLength = compiledShaderBlob ? GetBlobSize(compiledShaderBlob) : bytecodeBytes.size();

    void* pso = nullptr;
    const long hrPSO = pfnCreatePSO(m_d3d12Device, &psoDesc, &kIID_ID3D12PipelineState, &pso);
    ReleaseBlobOrCom(compiledShaderBlob);
    if (hrPSO < 0 || !pso) {
        CBR_LOG_ERROR("CreateDX12Pipeline: CreateComputePipelineState failed (0x%08lX).", static_cast<unsigned long>(hrPSO));
        ReleaseBlobOrCom(rootSig);
        return false;
    }

    m_d3d12RootSignature = rootSig;
    m_d3d12PipelineState = pso;

    // Create upload-heap CBV ring for CBRCameraData (register(b1)): one
    // 256-byte slot per frame in flight so dispatch never overwrites a CBV
    // the GPU may still be reading (Phase 1 ring; stride matches the Vulkan
    // kUboSlotStride alignment). Failure here must fail pipeline creation:
    // silently continuing would dispatch with an unbound (zero) b1 CBV.
    if (!devVmt[27]) {
        CBR_LOG_ERROR("CreateDX12Pipeline: ID3D12Device CreateCommittedResource (vmt[27]) unavailable; cannot create camera CBV ring.");
        ReleaseBlobOrCom(pso);
        ReleaseBlobOrCom(rootSig);
        m_d3d12RootSignature = nullptr;
        m_d3d12PipelineState = nullptr;
        return false;
    }
    {
        typedef long (__stdcall *PFN_CreateCommittedResource)(void*, const MinimalD3D12HeapProperties*, uint32_t,
                                                              const MinimalD3D12BufferDesc*, uint32_t, const void*,
                                                              const GUID*, void**);
        static const GUID kIID_ID3D12Resource =
            { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
        auto pfnCreateCommitted = reinterpret_cast<PFN_CreateCommittedResource>(devVmt[27]);

        MinimalD3D12HeapProperties uploadHeap{};
        uploadHeap.Type = kD3D12HeapTypeUpload;
        uploadHeap.CreationNodeMask = 1;
        uploadHeap.VisibleNodeMask = 1;

        MinimalD3D12BufferDesc bufDesc{};
        bufDesc.Dimension = kD3D12ResourceDimensionBuffer;
        bufDesc.Width = kUboSlotStride * kMaxInFlightFrames;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.SampleCount = 1;
        bufDesc.Layout = kD3D12TextureLayoutRowMajor;

        void* cbvRes = nullptr;
        const long hrCbv = pfnCreateCommitted(m_d3d12Device, &uploadHeap, 0, &bufDesc,
                                              kD3D12ResourceStateGenericRead, nullptr,
                                              &kIID_ID3D12Resource, &cbvRes);
        if (hrCbv >= 0 && cbvRes) {
            void** resVmt = *reinterpret_cast<void***>(cbvRes);
            typedef long (__stdcall *PFN_Map)(void*, uint32_t, const void*, void**);
            typedef uint64_t (__stdcall *PFN_GetGpuVa)(void*);
            bool cbvOk = false;
            if (resVmt && resVmt[8] && resVmt[11]) {
                void* mapped = nullptr;
                if (reinterpret_cast<PFN_Map>(resVmt[8])(cbvRes, 0, nullptr, &mapped) >= 0 && mapped) {
                    const CBRCameraUniforms initial = BuildCameraUniforms(false);
                    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                        std::memcpy(static_cast<char*>(mapped) + s * kUboSlotStride, &initial, sizeof(initial));
                    }
                    m_d3d12CameraCbvResource = cbvRes;
                    m_d3d12CameraCbvMapped = mapped;
                    m_d3d12CameraCbvGpuVa = reinterpret_cast<PFN_GetGpuVa>(resVmt[11])(cbvRes);
                    cbvOk = m_d3d12CameraCbvGpuVa != 0;
                }
            }
            if (!cbvOk) {
                CBR_LOG_ERROR("CreateDX12Pipeline: camera CBV ring Map/GetGPUVirtualAddress failed; refusing pipeline (would dispatch with zero b1).");
                ReleaseBlobOrCom(cbvRes);
                ReleaseBlobOrCom(pso);
                ReleaseBlobOrCom(rootSig);
                m_d3d12RootSignature = nullptr;
                m_d3d12PipelineState = nullptr;
                m_d3d12CameraCbvResource = nullptr;
                m_d3d12CameraCbvMapped = nullptr;
                m_d3d12CameraCbvGpuVa = 0;
                return false;
            }
        } else {
            CBR_LOG_ERROR("CreateDX12Pipeline: camera CBV ring CreateCommittedResource failed (0x%08lX); refusing pipeline.", static_cast<unsigned long>(hrCbv));
            ReleaseBlobOrCom(pso);
            ReleaseBlobOrCom(rootSig);
            m_d3d12RootSignature = nullptr;
            m_d3d12PipelineState = nullptr;
            return false;
        }
    }

    CBR_LOG_INFO("DX12 CBR compute RootSignature (%p) and PSO (%p) created successfully.", rootSig, pso);
    return true;
#else
    return true;
#endif
}

void ReconstructionPass::DestroyDX12Pipeline() {
#if defined(_WIN32)
    if (m_d3d12CameraCbvResource) {
        if (m_d3d12CameraCbvMapped) {
            void** resVmt = *reinterpret_cast<void***>(m_d3d12CameraCbvResource);
            typedef void (__stdcall *PFN_Unmap)(void*, uint32_t, const void*);
            if (resVmt && resVmt[9]) {
                reinterpret_cast<PFN_Unmap>(resVmt[9])(m_d3d12CameraCbvResource, 0, nullptr);
            }
        }
        ReleaseBlobOrCom(m_d3d12CameraCbvResource);
    }
    m_d3d12CameraCbvMapped = nullptr;
    m_d3d12CameraCbvGpuVa = 0;
    ReleaseBlobOrCom(m_d3d12PipelineState);
    ReleaseBlobOrCom(m_d3d12RootSignature);
    {
        void* temporalPso = m_d3d12TemporalPipelineState.exchange(nullptr, std::memory_order_acq_rel);
        ReleaseBlobOrCom(temporalPso);
        void* temporalRoot = m_d3d12TemporalRootSignature.exchange(nullptr, std::memory_order_acq_rel);
        ReleaseBlobOrCom(temporalRoot);
    }
    m_dx12Fp16Enabled.store(false, std::memory_order_release);
    m_dx12Fsr2Active.store(false, std::memory_order_release);
    m_dx12ZeroCopyActive.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> blitLock(m_dx12BlitMutex);
        for (auto& entry : m_dx12BlitPsos) {
            ReleaseBlobOrCom(entry.pso);
            entry = {};
        }
        ReleaseBlobOrCom(m_d3d12BlitRootSignature);
    }
    DestroyDX12Profiler();
#else
    m_d3d12CameraCbvResource = nullptr;
    m_d3d12CameraCbvMapped = nullptr;
    m_d3d12CameraCbvGpuVa = 0;
    m_d3d12PipelineState = nullptr;
    m_d3d12RootSignature = nullptr;
    m_d3d12TemporalPipelineState.store(nullptr, std::memory_order_release);
    m_d3d12TemporalRootSignature.store(nullptr, std::memory_order_release);
    m_dx12Fp16Enabled.store(false, std::memory_order_release);
    m_dx12ZeroCopyActive.store(false, std::memory_order_release);
    DestroyDX12Profiler();
#endif
}

bool ReconstructionPass::CreateDX12TemporalPipeline() {
#if defined(_WIN32)
    if (!m_d3d12Device) {
        return false;
    }
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
    HMODULE d3d12Mod = GetModuleHandleA("d3d12.dll");
    if (!d3d12Mod) {
        d3d12Mod = LoadLibraryExA("d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!d3d12Mod) {
        CBR_LOG_WARN("CreateDX12TemporalPipeline: d3d12.dll unavailable.");
        return false;
    }
    typedef long (__stdcall *PFN_D3D12SerializeRootSignature)(
        const MinimalD3D12RootSignatureDesc*, uint32_t, void**, void**);
    auto pfnSerializeRootSig = reinterpret_cast<PFN_D3D12SerializeRootSignature>(
        reinterpret_cast<void*>(GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature")));
    if (!pfnSerializeRootSig) {
        CBR_LOG_ERROR("CreateDX12TemporalPipeline: D3D12SerializeRootSignature not found.");
        return false;
    }

    // FSR 2 temporal variant: shaders/cbr_temporal_1x.hlsl (HLSL port of the
    // Vulkan cbr_temporal_1x.comp: reactive t5/t6, variable ratio).
    // SM 6.2 FP16 DXIL is preferred when the device supports native 16-bit ops
    // (same detection result as the main pipeline via m_dx12Fp16Enabled,
    // which CreateDX12Pipeline sets before this runs); the no-LDS variant is
    // selected by Temporal1xNoLds, mirroring the Vulkan pipeline choice.
    const bool preferFp16 = m_dx12Fp16Enabled.load(std::memory_order_acquire);
    const bool wantNoLds = ConfigManager::Get().GetConfig().temporal1xNoLds;
    std::vector<std::string> shaderCandidates;
    if (wantNoLds) {
        if (preferFp16) {
            shaderCandidates.push_back("cbr_temporal_1x_nolds_fp16.cso");
            shaderCandidates.push_back("cbr_temporal_1x_nolds_fp16.dxil");
        }
        shaderCandidates.push_back("cbr_temporal_1x_nolds.cso");
        shaderCandidates.push_back("cbr_temporal_1x_nolds.dxil");
    } else {
        if (preferFp16) {
            shaderCandidates.push_back("cbr_temporal_1x_fp16.cso");
            shaderCandidates.push_back("cbr_temporal_1x_fp16.dxil");
        }
        shaderCandidates.push_back("cbr_temporal_1x.cso");
        shaderCandidates.push_back("cbr_temporal_1x.dxil");
    }
    // Include the alternate LDS/no-LDS set as fallback candidates.
    if (wantNoLds) {
        shaderCandidates.push_back("cbr_temporal_1x.cso");
        shaderCandidates.push_back("cbr_temporal_1x.dxil");
    } else {
        shaderCandidates.push_back("cbr_temporal_1x_nolds.cso");
        shaderCandidates.push_back("cbr_temporal_1x_nolds.dxil");
    }
    std::vector<std::pair<std::string, std::string>> compileMacros;
    if (wantNoLds) {
        compileMacros.push_back({ "CBR_NO_LDS", "1" });
    }
    std::vector<uint8_t> bytecodeBytes;
    void* compiledShaderBlob = nullptr;
    std::string usedShaderName;
    if (!LoadDX12ShaderBytecode(shaderCandidates, "cbr_temporal_1x.hlsl", compileMacros,
                                bytecodeBytes, compiledShaderBlob, &usedShaderName)) {
        CBR_LOG_WARN("CreateDX12TemporalPipeline: FSR 2 temporal shader unavailable; DX12 temporal path disabled (fail-open).");
        return false;
    }

    // Root signature mirrors the main pipeline except SRV range covers t0..t6.
    MinimalD3D12DescriptorRange srvRange{ kD3D12DescriptorRangeSRV, 7, 0, 0, 0xFFFFFFFFu };
    MinimalD3D12DescriptorRange uavRange{ kD3D12DescriptorRangeUAV, 2, 0, 0, 0xFFFFFFFFu };
    MinimalD3D12DescriptorRange samplerRange{ kD3D12DescriptorRangeSampler, 2, 0, 0, 0xFFFFFFFFu };

    MinimalD3D12RootParameter rootParams[5]{};
    rootParams[0].ParameterType = kD3D12RootParamType32BitConstants;
    rootParams[0].Constants = { 0, 0, static_cast<uint32_t>(sizeof(ReconstructionPushConstants) / 4u) };
    rootParams[0].ShaderVisibility = kD3D12ShaderVisibilityAll;
    rootParams[1].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[1].DescriptorTable = { 1, &srvRange };
    rootParams[1].ShaderVisibility = kD3D12ShaderVisibilityAll;
    rootParams[2].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[2].DescriptorTable = { 1, &uavRange };
    rootParams[2].ShaderVisibility = kD3D12ShaderVisibilityAll;
    rootParams[3].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[3].DescriptorTable = { 1, &samplerRange };
    rootParams[3].ShaderVisibility = kD3D12ShaderVisibilityAll;
    rootParams[4].ParameterType = kD3D12RootParamTypeCBV;
    rootParams[4].Descriptor = { 1, 0 };
    rootParams[4].ShaderVisibility = kD3D12ShaderVisibilityAll;

    MinimalD3D12RootSignatureDesc rsDesc{};
    rsDesc.NumParameters = 5;
    rsDesc.pParameters = rootParams;

    void* rsBlob = nullptr;
    void* rsErrBlob = nullptr;
    const long hrSer = pfnSerializeRootSig(&rsDesc, kD3D12RootSignatureVersion1, &rsBlob, &rsErrBlob);
    ReleaseBlobOrCom(rsErrBlob);
    if (hrSer < 0 || !rsBlob) {
        CBR_LOG_ERROR("CreateDX12TemporalPipeline: D3D12SerializeRootSignature failed (0x%08lX).", static_cast<unsigned long>(hrSer));
        ReleaseBlobOrCom(rsBlob);
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }

    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    if (!devVmt || !devVmt[11] || !devVmt[16]) {
        ReleaseBlobOrCom(rsBlob);
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }
    typedef long (__stdcall *PFN_CreateComputePSO)(void*, const MinimalD3D12ComputePipelineStateDesc*, const GUID*, void**);
    typedef long (__stdcall *PFN_CreateRootSignature)(void*, uint32_t, const void*, size_t, const GUID*, void**);
    static const GUID kIID_ID3D12RootSignature =
        { 0xc54a6b66, 0x72df, 0x4ee8, { 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14 } };
    static const GUID kIID_ID3D12PipelineState =
        { 0x765a30f3, 0xf624, 0x4c6f, { 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45 } };
    auto pfnCreateRootSig = reinterpret_cast<PFN_CreateRootSignature>(devVmt[16]);
    auto pfnCreatePSO = reinterpret_cast<PFN_CreateComputePSO>(devVmt[11]);

    void* rootSig = nullptr;
    const long hrRS = pfnCreateRootSig(m_d3d12Device, 0, GetBlobPtr(rsBlob), GetBlobSize(rsBlob), &kIID_ID3D12RootSignature, &rootSig);
    ReleaseBlobOrCom(rsBlob);
    if (hrRS < 0 || !rootSig) {
        CBR_LOG_ERROR("CreateDX12TemporalPipeline: CreateRootSignature failed (0x%08lX).", static_cast<unsigned long>(hrRS));
        ReleaseBlobOrCom(compiledShaderBlob);
        return false;
    }
    MinimalD3D12ComputePipelineStateDesc psoDesc{};
    psoDesc.pRootSignature = rootSig;
    psoDesc.CS.pShaderBytecode = compiledShaderBlob ? GetBlobPtr(compiledShaderBlob) : bytecodeBytes.data();
    psoDesc.CS.BytecodeLength = compiledShaderBlob ? GetBlobSize(compiledShaderBlob) : bytecodeBytes.size();
    void* pso = nullptr;
    const long hrPSO = pfnCreatePSO(m_d3d12Device, &psoDesc, &kIID_ID3D12PipelineState, &pso);
    ReleaseBlobOrCom(compiledShaderBlob);
    if (hrPSO < 0 || !pso) {
        CBR_LOG_ERROR("CreateDX12TemporalPipeline: CreateComputePipelineState failed (0x%08lX).", static_cast<unsigned long>(hrPSO));
        ReleaseBlobOrCom(rootSig);
        return false;
    }
    m_d3d12TemporalRootSignature.store(rootSig, std::memory_order_release);
    m_d3d12TemporalPipelineState.store(pso, std::memory_order_release);
    CBR_LOG_INFO("DX12 FSR 2 temporal RootSignature (%p) and PSO (%p) created (%s).", rootSig, pso, usedShaderName.c_str());
    return true;
#else
    return false;
#endif
}

bool ReconstructionPass::CreateDX12BlitPipeline() {
#if defined(_WIN32)
    if (!m_d3d12Device || m_d3d12BlitRootSignature) {
        return m_d3d12BlitRootSignature != nullptr;
    }
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
    HMODULE d3d12Mod = GetModuleHandleA("d3d12.dll");
    if (!d3d12Mod) {
        d3d12Mod = LoadLibraryExA("d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!d3d12Mod) return false;
    typedef long (__stdcall *PFN_D3D12SerializeRootSignature)(
        const MinimalD3D12RootSignatureDesc*, uint32_t, void**, void**);
    auto pfnSerializeRootSig = reinterpret_cast<PFN_D3D12SerializeRootSignature>(
        reinterpret_cast<void*>(GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature")));
    if (!pfnSerializeRootSig) return false;

    // Root signature: single SRV descriptor table (t0 = 1x source texture).
    MinimalD3D12DescriptorRange srvRange{ kD3D12DescriptorRangeSRV, 1, 0, 0, 0xFFFFFFFFu };
    MinimalD3D12RootParameter rootParams[1]{};
    rootParams[0].ParameterType = kD3D12RootParamTypeDescriptorTable;
    rootParams[0].DescriptorTable = { 1, &srvRange };
    rootParams[0].ShaderVisibility = kD3D12ShaderVisibilityAll;
    MinimalD3D12RootSignatureDesc rsDesc{};
    rsDesc.NumParameters = 1;
    rsDesc.pParameters = rootParams;
    void* rsBlob = nullptr;
    void* rsErrBlob = nullptr;
    if (pfnSerializeRootSig(&rsDesc, kD3D12RootSignatureVersion1, &rsBlob, &rsErrBlob) < 0 || !rsBlob) {
        ReleaseBlobOrCom(rsBlob);
        ReleaseBlobOrCom(rsErrBlob);
        return false;
    }
    ReleaseBlobOrCom(rsErrBlob);
    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    if (!devVmt || !devVmt[16]) {
        ReleaseBlobOrCom(rsBlob);
        return false;
    }
    typedef long (__stdcall *PFN_CreateRootSignature)(void*, uint32_t, const void*, size_t, const GUID*, void**);
    static const GUID kIID_ID3D12RootSignature2 =
        { 0xc54a6b66, 0x72df, 0x4ee8, { 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14 } };
    void* rootSig = nullptr;
    const long hrRS = reinterpret_cast<PFN_CreateRootSignature>(devVmt[16])(
        m_d3d12Device, 0, GetBlobPtr(rsBlob), GetBlobSize(rsBlob), &kIID_ID3D12RootSignature2, &rootSig);
    ReleaseBlobOrCom(rsBlob);
    if (hrRS < 0 || !rootSig) return false;
    m_d3d12BlitRootSignature = rootSig;
    CBR_LOG_INFO("DX12 blit RootSignature (%p) created (P0-4).", rootSig);
    return true;
#else
    return false;
#endif
}

void* ReconstructionPass::GetOrCreateDX12BlitPso(uint32_t rtvFormat, uint32_t samples) {
#if defined(_WIN32)
    if (!m_d3d12Device || rtvFormat == 0u || samples == 0u) return nullptr;
    std::lock_guard<std::mutex> lock(m_dx12BlitMutex);
    for (auto& entry : m_dx12BlitPsos) {
        if (entry.pso && entry.format == rtvFormat && entry.samples == samples) {
            return entry.pso;
        }
    }
    if (!CreateDX12BlitPipeline()) return nullptr;

    // Load VS/PS bytecode (precompiled DXIL preferred, D3DCompile fallback).
    auto loadStage = [&](const char* dxilName, const char* csoName, const char* entry, const char* target,
                         std::vector<uint8_t>& outBytes, void*& outBlob) -> bool {
        const std::filesystem::path baseDir = m_shaderDir.empty() ? std::filesystem::path("shaders") : m_shaderDir;
        const std::filesystem::path dirs[] = { baseDir, std::filesystem::path("shaders") };
        const char* names[] = { dxilName, csoName };
        for (const char* name : names) {
            for (const auto& dir : dirs) {
                std::ifstream f(dir / name, std::ios::binary | std::ios::ate);
                if (f.is_open()) {
                    const auto sz = f.tellg();
                    if (sz > 16) {
                        outBytes.resize(static_cast<size_t>(sz));
                        f.seekg(0);
                        f.read(reinterpret_cast<char*>(outBytes.data()), sz);
                        return true;
                    }
                }
            }
        }
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
        std::filesystem::path hlslPath = baseDir / "cbr_blit.hlsl";
        std::ifstream hf(hlslPath, std::ios::binary | std::ios::ate);
        if (!hf.is_open()) {
            hlslPath = std::filesystem::path("shaders") / "cbr_blit.hlsl";
            hf.open(hlslPath, std::ios::binary | std::ios::ate);
        }
        if (!hf.is_open()) return false;
        const auto hsz = hf.tellg();
        if (hsz <= 0) return false;
        std::string src(static_cast<size_t>(hsz), '\0');
        hf.seekg(0);
        hf.read(src.data(), hsz);
        HMODULE compilerMod = GetModuleHandleA("d3dcompiler_47.dll");
        if (!compilerMod) compilerMod = LoadLibraryExA("d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!compilerMod) return false;
        typedef long (__stdcall *PFN_D3DCompile)(const void*, size_t, const char*, const void*, void*,
                                                  const char*, const char*, uint32_t, uint32_t, void**, void**);
        auto pfnCompile = reinterpret_cast<PFN_D3DCompile>(reinterpret_cast<void*>(GetProcAddress(compilerMod, "D3DCompile")));
        if (!pfnCompile) return false;
        void* errBlob = nullptr;
        const long hr = pfnCompile(src.data(), src.size(), "cbr_blit.hlsl", nullptr, nullptr,
                                   entry, target, (1u << 15), 0, &outBlob, &errBlob);
        if (errBlob) ReleaseBlobOrCom(errBlob);
        return hr >= 0 && outBlob != nullptr;
    };

    std::vector<uint8_t> vsBytes, psBytes;
    void* vsBlob = nullptr;
    void* psBlob = nullptr;
    if (!loadStage("cbr_blit_vs.dxil", "cbr_blit_vs.cso", "VSMain", "vs_5_1", vsBytes, vsBlob) ||
        !loadStage("cbr_blit_ps.dxil", "cbr_blit_ps.cso", "PSMain", "ps_5_1", psBytes, psBlob)) {
        ReleaseBlobOrCom(vsBlob);
        ReleaseBlobOrCom(psBlob);
        CBR_LOG_WARN("GetOrCreateDX12BlitPso: blit shader unavailable (fmt=%u samples=%u); MSAA copy-back disabled (fail-open).", rtvFormat, samples);
        return nullptr;
    }

    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    if (!devVmt || !devVmt[10]) {
        ReleaseBlobOrCom(vsBlob);
        ReleaseBlobOrCom(psBlob);
        return nullptr;
    }
    typedef long (__stdcall *PFN_CreateGfxPso)(void*, const MinimalD3D12GraphicsPsoDesc*, const GUID*, void**);
    static const GUID kIID_ID3D12PipelineState2 =
        { 0x765a30f3, 0xf624, 0x4c6f, { 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45 } };

    MinimalD3D12GraphicsPsoDesc desc{};
    desc.pRootSignature = m_d3d12BlitRootSignature;
    desc.VS = { vsBlob ? GetBlobPtr(vsBlob) : static_cast<const void*>(vsBytes.data()),
                vsBlob ? GetBlobSize(vsBlob) : vsBytes.size() };
    desc.PS = { psBlob ? GetBlobPtr(psBlob) : static_cast<const void*>(psBytes.data()),
                psBlob ? GetBlobSize(psBlob) : psBytes.size() };
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    desc.SampleMask = 0xFFFFFFFFu;
    desc.RasterizerState.FillMode = 3;        // SOLID
    desc.RasterizerState.CullMode = 1;        // NONE
    desc.RasterizerState.DepthClipEnable = 1;
    desc.RasterizerState.MultisampleEnable = (samples > 1u) ? 1u : 0u;
    desc.DepthStencilState.DepthEnable = 0;
    desc.DepthStencilState.DepthWriteMask = 0;
    desc.DepthStencilState.DepthFunc = 8;     // ALWAYS (depth test disabled)
    desc.PrimitiveTopologyType = 3;           // TRIANGLE
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = rtvFormat;
    desc.DSVFormat = 0;
    desc.SampleCount = samples;
    desc.SampleQuality = 0;

    void* pso = nullptr;
    const long hrPso = reinterpret_cast<PFN_CreateGfxPso>(devVmt[10])(m_d3d12Device, &desc, &kIID_ID3D12PipelineState2, &pso);
    ReleaseBlobOrCom(vsBlob);
    ReleaseBlobOrCom(psBlob);
    if (hrPso < 0 || !pso) {
        CBR_LOG_WARN("GetOrCreateDX12BlitPso: CreateGraphicsPipelineState failed (0x%08lX) fmt=%u samples=%u.", static_cast<unsigned long>(hrPso), rtvFormat, samples);
        return nullptr;
    }
    // Cache. P1-01: NEVER evict/release a cached PSO — a previously recorded
    // command list may still reference it on the GPU. The cache holds every
    // legal (linear-HDR format x sample count) combination (2 fmt x 4 counts
    // = 8); if it ever fills, fail open instead of evicting a live PSO.
    Dx12BlitPsoEntry* slot = nullptr;
    for (auto& entry : m_dx12BlitPsos) {
        if (!entry.pso) { slot = &entry; break; }
    }
    if (!slot) {
        // Intentional small leak of the just-created PSO rather than freeing
        // a potentially in-flight one; dispatch proceeds with the new PSO.
        CBR_LOG_WARN("DX12 blit PSO cache full (fmt=%u samples=%u); using uncached PSO (intentional leak over in-flight release).", rtvFormat, samples);
        return pso;
    }
    slot->format = rtvFormat;
    slot->samples = samples;
    slot->pso = pso;
    CBR_LOG_INFO("DX12 blit PSO created (fmt=%u samples=%u, %p).", rtvFormat, samples, pso);
    return pso;
#else
    (void)rtvFormat; (void)samples;
    return nullptr;
#endif
}

bool ReconstructionPass::CreateDX12Profiler() {
#if defined(_WIN32)
    if (!m_d3d12Device) {
        return false;
    }
    DestroyDX12Profiler();
    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    if (!devVmt || !devVmt[27] || !devVmt[36] || !devVmt[39]) {
        CBR_LOG_WARN("CreateDX12Profiler: device vtable missing fence/query/resource creators.");
        return false;
    }
    typedef long (__stdcall *PFN_CreateFence)(void*, uint64_t, uint32_t, const GUID*, void**);
    typedef long (__stdcall *PFN_CreateQueryHeap)(void*, const MinimalD3D12QueryHeapDesc*, const GUID*, void**);
    typedef long (__stdcall *PFN_CreateCommittedResource)(void*, const MinimalD3D12HeapProperties*, uint32_t,
                                                          const MinimalD3D12BufferDesc*, uint32_t, const void*,
                                                          const GUID*, void**);
    static const GUID kIID_ID3D12Fence =
        { 0x0a753dcf, 0xc4d8, 0x4b91, { 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76 } };
    static const GUID kIID_ID3D12QueryHeap =
        { 0x0d9658ae, 0xed45, 0x469e, { 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4 } };
    static const GUID kIID_ID3D12Resource =
        { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };

    void* fence = nullptr;
    if (reinterpret_cast<PFN_CreateFence>(devVmt[36])(m_d3d12Device, 0, 0, &kIID_ID3D12Fence, &fence) < 0 || !fence) {
        CBR_LOG_WARN("CreateDX12Profiler: CreateFence failed.");
        return false;
    }
    m_d3d12Fence.store(fence, std::memory_order_release);

    MinimalD3D12QueryHeapDesc queryDesc{};
    queryDesc.Type = kD3D12QueryHeapTypeTimestamp;
    queryDesc.Count = 2u * kDx12FramesInFlight;
    queryDesc.NodeMask = 0;
    void* queryHeap = nullptr;
    if (reinterpret_cast<PFN_CreateQueryHeap>(devVmt[39])(m_d3d12Device, &queryDesc, &kIID_ID3D12QueryHeap, &queryHeap) < 0 || !queryHeap) {
        CBR_LOG_WARN("CreateDX12Profiler: CreateQueryHeap failed.");
        DestroyDX12Profiler();
        return false;
    }
    m_d3d12QueryHeap = queryHeap;

    MinimalD3D12HeapProperties readbackHeap{};
    readbackHeap.Type = kD3D12HeapTypeReadback;
    readbackHeap.CreationNodeMask = 1;
    readbackHeap.VisibleNodeMask = 1;
    MinimalD3D12BufferDesc bufDesc{};
    bufDesc.Dimension = kD3D12ResourceDimensionBuffer;
    bufDesc.Width = 256;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleCount = 1;
    bufDesc.Layout = kD3D12TextureLayoutRowMajor;
    void* tsBuffer = nullptr;
    if (reinterpret_cast<PFN_CreateCommittedResource>(devVmt[27])(m_d3d12Device, &readbackHeap, 0, &bufDesc,
                                                                   kD3D12ResourceStateGenericRead, nullptr,
                                                                   &kIID_ID3D12Resource, &tsBuffer) < 0 || !tsBuffer) {
        CBR_LOG_WARN("CreateDX12Profiler: timestamp readback allocation failed.");
        DestroyDX12Profiler();
        return false;
    }
    m_d3d12TimestampBuffer = tsBuffer;
    void** resVmt = *reinterpret_cast<void***>(tsBuffer);
    typedef long (__stdcall *PFN_Map)(void*, uint32_t, const void*, void**);
    void* mapped = nullptr;
    if (!resVmt || !resVmt[8] || reinterpret_cast<PFN_Map>(resVmt[8])(tsBuffer, 0, nullptr, &mapped) < 0 || !mapped) {
        CBR_LOG_WARN("CreateDX12Profiler: timestamp readback Map failed.");
        DestroyDX12Profiler();
        return false;
    }
    m_d3d12TimestampMapped = reinterpret_cast<uint64_t*>(mapped);
    std::memset(m_d3d12TimestampMapped, 0, 256);
    HANDLE fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    m_d3d12FenceEvent = fenceEvent;
    CBR_LOG_INFO("DX12 GPU profiler ready (fence %p, %u timestamp queries, readback %p).",
                 fence, queryDesc.Count, tsBuffer);
    return true;
#else
    return false;
#endif
}

void ReconstructionPass::DestroyDX12Profiler() {
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(m_dx12FenceMutex);
        if (m_d3d12TimestampBuffer && m_d3d12TimestampMapped) {
            void** resVmt = *reinterpret_cast<void***>(m_d3d12TimestampBuffer);
            typedef void (__stdcall *PFN_Unmap)(void*, uint32_t, const void*);
            if (resVmt && resVmt[9]) {
                reinterpret_cast<PFN_Unmap>(resVmt[9])(m_d3d12TimestampBuffer, 0, nullptr);
            }
        }
        m_d3d12TimestampMapped = nullptr;
        ReleaseBlobOrCom(m_d3d12TimestampBuffer);
        ReleaseBlobOrCom(m_d3d12QueryHeap);
        if (m_d3d12Queue) {
            ReleaseBlobOrCom(m_d3d12Queue);
        }
        void* fence = m_d3d12Fence.exchange(nullptr, std::memory_order_acq_rel);
        ReleaseBlobOrCom(fence);
    }
    if (m_d3d12FenceEvent) {
        CloseHandle(static_cast<HANDLE>(m_d3d12FenceEvent));
        m_d3d12FenceEvent = nullptr;
    }
    m_d3d12TimestampFreq = 0;
    m_dx12FenceNextValue = 0;
    m_dx12LastFrame = 0;
    for (uint32_t i = 0; i < kDx12FramesInFlight; ++i) {
        m_dx12SlotUsed[i] = false;
        m_dx12SlotFenceValue[i] = 0;
        m_dx12SlotFrame[i] = 0;
    }
#else
    m_d3d12TimestampMapped = nullptr;
    m_d3d12QueryHeap = nullptr;
    m_d3d12TimestampBuffer = nullptr;
    m_d3d12Queue = nullptr;
    m_d3d12Fence.store(nullptr, std::memory_order_release);
    m_d3d12FenceEvent = nullptr;
#endif
}

void ReconstructionPass::NoteDX12QueueSubmission(void* d3d12CommandQueue, uint32_t frameIndex) {
(void)d3d12CommandQueue; (void)frameIndex;
#if defined(_WIN32)
    if (!d3d12CommandQueue) return;
    void* fence = m_d3d12Fence.load(std::memory_order_acquire);
    if (!fence) return;
    std::lock_guard<std::mutex> lock(m_dx12FenceMutex);
    typedef ULONG (__stdcall *PFN_AddRelease)(void*);
    void** queueVmt = *reinterpret_cast<void***>(d3d12CommandQueue);
    if (!queueVmt || !queueVmt[1] || !queueVmt[2] || !queueVmt[14] || !queueVmt[16]) return;
    if (m_d3d12Queue != d3d12CommandQueue) {
        void* oldQueue = m_d3d12Queue;
        m_d3d12Queue = d3d12CommandQueue;
        reinterpret_cast<PFN_AddRelease>(queueVmt[1])(d3d12CommandQueue);
        if (oldQueue) {
            void** oldVmt = *reinterpret_cast<void***>(oldQueue);
            if (oldVmt && oldVmt[2]) reinterpret_cast<PFN_AddRelease>(oldVmt[2])(oldQueue);
        }
        if (m_d3d12TimestampFreq == 0u) {
            uint64_t freq = 0;
            typedef long (__stdcall *PFN_GetTimestampFrequency)(void*, uint64_t*);
            // ID3D12CommandQueue::GetTimestampFrequency returns void (slot 16);
            // call through the same vtable entry with the out-pointer ABI.
            reinterpret_cast<PFN_GetTimestampFrequency>(queueVmt[16])(d3d12CommandQueue, &freq);
            m_d3d12TimestampFreq = freq;
        }
    }
    const uint64_t value = ++m_dx12FenceNextValue;
    const uint32_t slot = Dx12FrameSlot(frameIndex);
    // P1-11: never regress a slot to an older frame (stalled-present submits
    // must not make retirement optimistic or break frame-2 polling).
    const bool prevUsed = m_dx12SlotUsed[slot];
    const uint32_t prevFrame = m_dx12SlotFrame[slot];
    const uint64_t prevValue = m_dx12SlotFenceValue[slot];
    const bool stamped = !m_dx12SlotUsed[slot] || frameIndex >= m_dx12SlotFrame[slot];
    if (stamped) {
        m_dx12SlotFrame[slot] = frameIndex;
        m_dx12SlotFenceValue[slot] = value;
        m_dx12SlotUsed[slot] = true;
    }
    if (frameIndex > m_dx12LastFrame) {
        m_dx12LastFrame = frameIndex;
    }
    typedef long (__stdcall *PFN_Signal)(void*, void*, uint64_t);
    const long signalHr = reinterpret_cast<PFN_Signal>(queueVmt[14])(d3d12CommandQueue, fence, value);
    if (signalHr < 0) {
        // The fence will never reach `value`: roll the slot stamp back so
        // retirement polling does not wait on a value that was never signaled.
        if (stamped) {
            m_dx12SlotUsed[slot] = prevUsed;
            m_dx12SlotFrame[slot] = prevFrame;
            m_dx12SlotFenceValue[slot] = prevValue;
        }
        static std::atomic<bool> s_loggedSignalFail{ false };
        if (!s_loggedSignalFail.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_WARN("NoteDX12QueueSubmission: ID3D12CommandQueue::Signal failed (hr=0x%08lX); slot stamp rolled back.", static_cast<unsigned long>(signalHr));
        }
    }
#endif
}

bool ReconstructionPass::WaitForDX12Idle(uint32_t timeoutMs) {
#if defined(_WIN32)
    void* fence = m_d3d12Fence.load(std::memory_order_acquire);
    if (!fence) return true;
    uint64_t targetValue = 0;
    {
        std::lock_guard<std::mutex> lock(m_dx12FenceMutex);
        targetValue = m_dx12FenceNextValue;
    }
    if (targetValue == 0u) return true;
    void** fenceVmt = *reinterpret_cast<void***>(fence);
    if (!fenceVmt || !fenceVmt[8] || !fenceVmt[9]) return false;
    typedef uint64_t (__stdcall *PFN_GetCompletedValue)(void*);
    auto pfnCompleted = reinterpret_cast<PFN_GetCompletedValue>(fenceVmt[8]);
    // UINT64_MAX completed usually means device-removed/garbage, not idle:
    // never treat it as "all work finished" (our values never reach MAX).
    const uint64_t completedNow = pfnCompleted(fence);
    if (completedNow != UINT64_MAX && completedNow >= targetValue) return true;
    if (!m_d3d12FenceEvent) return false;
    typedef long (__stdcall *PFN_SetEventOnCompletion)(void*, uint64_t, void*);
    if (reinterpret_cast<PFN_SetEventOnCompletion>(fenceVmt[9])(fence, targetValue, m_d3d12FenceEvent) < 0) {
        return false;
    }
    return WaitForSingleObject(static_cast<HANDLE>(m_d3d12FenceEvent), timeoutMs) == WAIT_OBJECT_0;
#else
    (void)timeoutMs;
    return true;
#endif
}

bool ReconstructionPass::IsDX12SlotRetired(uint32_t frameIndex) {
    return IsDX12SlotRetiredForFrame(frameIndex, Dx12FrameSlot(frameIndex));
}

bool ReconstructionPass::IsDX12SlotRetiredForFrame(uint32_t frameIndex, uint32_t slot) {
#if defined(_WIN32)
    void* fence = m_d3d12Fence.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(m_dx12FenceMutex);
    const uint32_t s = slot % kDx12FramesInFlight;
    if (!m_dx12SlotUsed[s] || m_dx12SlotFrame[s] == frameIndex) return true;
    if (!fence) return true; // profiler unavailable: ring reuse is unsynchronized but dispatch still gated elsewhere
    void** fenceVmt = *reinterpret_cast<void***>(fence);
    if (!fenceVmt || !fenceVmt[8]) return false;
    typedef uint64_t (__stdcall *PFN_GetCompletedValue)(void*);
    const uint64_t completedValue = reinterpret_cast<PFN_GetCompletedValue>(fenceVmt[8])(fence);
    return completedValue != UINT64_MAX && completedValue >= m_dx12SlotFenceValue[s];
#else
    (void)frameIndex;
    (void)slot;
    return true;
#endif
}

bool ReconstructionPass::PollDX12Timestamps() {
#if defined(_WIN32)
    if (!m_d3d12TimestampMapped || m_d3d12TimestampFreq == 0u) return false;
    void* fence = m_d3d12Fence.load(std::memory_order_acquire);
    uint32_t targetFrame = 0;
    uint64_t targetValue = 0;
    uint32_t slot = 0;
    {
        std::lock_guard<std::mutex> lock(m_dx12FenceMutex);
        if (m_dx12LastFrame < 2u) return false;
        targetFrame = m_dx12LastFrame - 2u; // read back frame N-2; never stall on the current frame
        slot = Dx12FrameSlot(targetFrame);
        if (!m_dx12SlotUsed[slot] || m_dx12SlotFrame[slot] != targetFrame) return false;
        targetValue = m_dx12SlotFenceValue[slot];
    }
    // Never read GPU-written timestamps without fence synchronization.
    if (!fence) return false;
    {
        void** fenceVmt = *reinterpret_cast<void***>(fence);
        if (!fenceVmt || !fenceVmt[8]) return false;
        typedef uint64_t (__stdcall *PFN_GetCompletedValue)(void*);
        const uint64_t completedValue = reinterpret_cast<PFN_GetCompletedValue>(fenceVmt[8])(fence);
        if (completedValue == UINT64_MAX || completedValue < targetValue) return false;
    }
    const volatile uint64_t* mappedVolatile = m_d3d12TimestampMapped;
    const uint64_t t0 = mappedVolatile[slot * 2u];
    const uint64_t t1 = mappedVolatile[slot * 2u + 1u];
    const float ms = Dx12TimestampDeltaMs(t0, t1, m_d3d12TimestampFreq);
    if (ms <= 0.0f) return false;
    m_lastDispatchDurationMs.store(ms, std::memory_order_release);
    return true;
#else
    return false;
#endif
}

void ReconstructionPass::Dx12BeginTimestampQuery(void* cmdList, uint32_t frameIndex) {
(void)cmdList; (void)frameIndex;
#if defined(_WIN32)
    // P0-3: timestamp queries are written with EndQuery ONLY (BeginQuery is
    // meaningless/invalid for D3D12_QUERY_TYPE_TIMESTAMP). The "begin" stamp
    // is an EndQuery at the slot's even index, mirroring VkCmdWriteTimestamp.
    if (!cmdList || !m_d3d12QueryHeap) return;
    void** vmt = *reinterpret_cast<void***>(cmdList);
    if (!vmt || !vmt[53]) return;
    typedef void (__stdcall *PFN_EndQuery)(void*, void*, uint32_t, uint32_t);
    reinterpret_cast<PFN_EndQuery>(vmt[53])(cmdList, m_d3d12QueryHeap, kD3D12QueryTypeTimestamp, Dx12FrameSlot(frameIndex) * 2u);
#endif
}

void ReconstructionPass::Dx12EndTimestampQueryAndResolve(void* cmdList, uint32_t frameIndex) {
(void)cmdList; (void)frameIndex;
#if defined(_WIN32)
    if (!cmdList || !m_d3d12QueryHeap || !m_d3d12TimestampBuffer) return;
    void** vmt = *reinterpret_cast<void***>(cmdList);
    if (!vmt || !vmt[53] || !vmt[54]) return;
    typedef void (__stdcall *PFN_EndQuery)(void*, void*, uint32_t, uint32_t);
    typedef void (__stdcall *PFN_ResolveQueryData)(void*, void*, uint32_t, uint32_t, uint32_t, void*, uint64_t);
    reinterpret_cast<PFN_EndQuery>(vmt[53])(cmdList, m_d3d12QueryHeap, kD3D12QueryTypeTimestamp, Dx12FrameSlot(frameIndex) * 2u + 1u);
    // P1-04: resolve ONLY this slot's pair (resolving not-yet-ended queries of
    // other slots yields undefined data and needless readback traffic).
    reinterpret_cast<PFN_ResolveQueryData>(vmt[54])(cmdList, m_d3d12QueryHeap, kD3D12QueryTypeTimestamp,
                                                   Dx12FrameSlot(frameIndex) * 2u, 2u, m_d3d12TimestampBuffer,
                                                   Dx12FrameSlot(frameIndex) * 2u * sizeof(uint64_t));
#endif
}

uint64_t ReconstructionPass::GetDX12CameraCbvGpuVaForFrame(uint32_t frameIndex) const {
    // CBV upload ring: kMaxInFlightFrames slots at kUboSlotStride (merged with
    // the upstream 4-slot ring allocation in CreateDX12Pipeline).
    return m_d3d12CameraCbvGpuVa + static_cast<uint64_t>(frameIndex % kMaxInFlightFrames) * kUboSlotStride;
}

void* ReconstructionPass::GetDX12CameraCbvMappedForFrame(uint32_t frameIndex) const {
    if (!m_d3d12CameraCbvMapped) return nullptr;
    return static_cast<char*>(m_d3d12CameraCbvMapped) +
           static_cast<size_t>(frameIndex % kMaxInFlightFrames) * kUboSlotStride;
}

bool ReconstructionPass::InitializeDX12(void* d3d12Device) {
    m_isVulkan.store(false);
    if (!d3d12Device) {
        m_d3d12Device = nullptr;
        m_initialized.store(true);
        CBR_LOG_INFO("ReconstructionPass initialized for DirectX 12 API pipeline (device handle deferred).");
        return true;
    }

    if (m_initialized.load() && m_d3d12PipelineState && m_d3d12Device == d3d12Device) {
        return true;
    }

    DestroyDX12Pipeline();
    m_d3d12Device = d3d12Device;
    const bool ok = CreateDX12Pipeline();
    if (ok) {
        // Phase 3 temporal pipeline and Phase 5 profiler are additive: their
        // failure leaves the main reconstruction PSO usable and dispatch
        // fail-open (slot-retire checks degrade gracefully without a fence).
        const bool temporalOk = CreateDX12TemporalPipeline();
        if (!temporalOk) {
            CBR_LOG_WARN("DX12 FSR 2 temporal pipeline unavailable; pre-tonemap FSR 2 interception stays fail-open.");
        }
        const bool profilerOk = CreateDX12Profiler();
        if (!profilerOk) {
            CBR_LOG_WARN("DX12 GPU profiler unavailable; S1 timings fall back to CPU dispatch timing.");
        }
    }
    m_initialized.store(ok);
    CBR_LOG_INFO("ReconstructionPass initialized for DirectX 12 API pipeline (device: %p, PSO: %s).",
                 d3d12Device, ok ? "READY" : "FAILED");
    return ok;
}

void ReconstructionPass::Shutdown() {
    // DX12 teardown is COM-only (no device calls): always safe to run.
    // Vulkan teardown dereferences m_device as a VkDevice, so it stays
    // gated on the active API (handles from a prior API session belong to
    // an already-destroyed device and are cleared below).
    DestroyDX12Pipeline();
    if (m_isVulkan.load()) {
        DestroyVulkanPipeline();
    }
    m_device = nullptr;
    m_vkPhysicalDevice = nullptr;
    m_pipeline = nullptr;
    m_pipeline1x = nullptr;
    m_ownsPipeline1x = false;
    m_temporal1xPipeline = nullptr;
    m_ownsTemporal1xPipeline = false;
    m_temporal1xNoLdsPipeline = nullptr;
    m_ownsTemporal1xNoLdsPipeline = false;
    m_temporal1xDirectPipeline = nullptr;
    m_ownsTemporal1xDirectPipeline = false;
    m_fsr2PrevDepth = {};
    m_fsr2DummyMask = {};
    m_fsr2PipelineLayout = nullptr;
    m_fsr2DescriptorSetLayout = nullptr;
    m_fsr2DescriptorPool = nullptr;
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_fsr2DescriptorSets[0][s] = nullptr;
        m_fsr2DescriptorSets[1][s] = nullptr;
    }
    m_lastTemporal1xMode.store(-1, std::memory_order_relaxed);
    m_presentPipeline = nullptr;
    m_ownsPresentPipeline = false;
    m_hudPipeline = nullptr;
    m_ownsHudPipeline = false;
    m_hudPipelineLayout = nullptr;
    m_hudDescriptorSetLayout = nullptr;
    m_hudDescriptorPool = nullptr;
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_hudDescriptorSets[s] = nullptr;
    }
    m_hudUboBuffer = nullptr;
    m_hudUboMemory = nullptr;
    m_hudUboMapped = nullptr;
    m_hudDescriptorsBound.store(false, std::memory_order_release);
    m_lastZeroCopyActive.store(false, std::memory_order_relaxed);
    m_lastFsr2Active.store(false, std::memory_order_relaxed);
    m_lastFsr2RenderWidth.store(0u, std::memory_order_relaxed);
    m_lastFsr2RenderHeight.store(0u, std::memory_order_relaxed);
    m_pipelineLayout = nullptr;
    m_descriptorSetLayout = nullptr;
    m_descriptorPool = nullptr;
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_descriptorSets[0][s] = nullptr;
        m_descriptorSets[1][s] = nullptr;
        m_presentDescriptorSets[0][s] = nullptr;
        m_presentDescriptorSets[1][s] = nullptr;
        m_fsr2DescriptorSets[0][s] = nullptr;
        m_fsr2DescriptorSets[1][s] = nullptr;
        m_vkQueryPools[s] = nullptr;
        m_vkQueryRecorded[0][s] = false;
        m_vkQueryRecorded[1][s] = false;
    }
    m_cameraUboBuffer = nullptr;
    m_cameraUboMemory = nullptr;
    m_cameraUboMapped = nullptr;
    m_presentCameraUboBuffer = nullptr;
    m_presentCameraUboMemory = nullptr;
    m_presentCameraUboMapped = nullptr;
    m_d3d12Device = nullptr;
    m_d3d12RootSignature = nullptr;
    m_d3d12PipelineState = nullptr;
    m_d3d12CameraCbvResource = nullptr;
    m_d3d12CameraCbvMapped = nullptr;
    m_d3d12CameraCbvGpuVa = 0;
    m_d3d12TemporalPipelineState.store(nullptr, std::memory_order_release);
    m_d3d12TemporalRootSignature.store(nullptr, std::memory_order_release);
    m_dx12Fp16Enabled.store(false, std::memory_order_release);
    m_dx12ZeroCopyActive.store(false, std::memory_order_release);
    ClearCameraMatrices();
    m_pfnCmdPipelineBarrier = nullptr;
    m_pfnCmdBlitImage = nullptr;
    m_pfnCmdCopyImage = nullptr;
    m_pfnCmdResolveImage = nullptr;
    m_pfnCmdClearColorImage = nullptr;
    m_pfnCmdBindPipeline = nullptr;
    m_pfnCmdBindDescriptorSets = nullptr;
    m_pfnCmdPushConstants = nullptr;
    m_pfnCmdDispatch = nullptr;
    m_pfnCmdResetQueryPool = nullptr;
    m_pfnCmdWriteTimestamp = nullptr;
    m_pfnGetQueryPoolResults = nullptr;
    m_pfnCreateImageView = nullptr;
    m_pfnDestroyImageView = nullptr;
    m_pfnUpdateDescriptorSets = nullptr;
    m_lastDispatchDurationMs.store(0.0f, std::memory_order_release);
    m_lastPresentDurationMs.store(0.0f, std::memory_order_release);
    m_descriptorsBound.store(false);
    m_presentDescriptorsBound.store(false);
    m_initialLayoutsTransitioned.store(false, std::memory_order_release);
    m_initialized.store(false);
    CBR_LOG_INFO("ReconstructionPass shut down cleanly.");
}

bool ReconstructionPass::UpdateVulkanDescriptors(void* quarterColorView, void* quarterDepthView,
                                                void* historyColorView, void* historyDepthView,
                                                void* velocityView,
                                                void* outputImageView, void* outputDepthView,
                                                void* linearSampler, void* pointSampler) {
    // Serialize against BindStage1QuarterViewsForSlot (same mutex): the
    // bound-view markers and vkUpdateDescriptorSets calls must not race a
    // concurrent bind on the render thread.
    std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
    if (!m_device || !m_descriptorSets[0][0]) return false;

    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) return false;

    auto rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
    auto resolveDeviceFunc = [&](const char* name) -> void* {
        if (rawResolver && m_device) {
            void* p = rawResolver(m_device, name);
            if (p) return p;
        }
        if (pfnGetDeviceProcAddr && m_device) {
            void* p = pfnGetDeviceProcAddr(m_device, name);
            if (p) return p;
        }
        return GetVulkanLoaderSymbol(vulkanModule, name);
    };

    auto pfnUpdateDescriptorSets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(resolveDeviceFunc("vkUpdateDescriptorSets"));
    if (!pfnUpdateDescriptorSets) return false;

    MinimalVkDescriptorImageInfo imageInfos[7]{};
    imageInfos[0] = { pointSampler, quarterColorView, kVkImageLayoutShaderReadOnlyOptimal };
    imageInfos[1] = { pointSampler, quarterDepthView, kVkImageLayoutShaderReadOnlyOptimal };
    imageInfos[2] = { linearSampler, historyColorView, kVkImageLayoutShaderReadOnlyOptimal };
    imageInfos[3] = { pointSampler, historyDepthView, kVkImageLayoutShaderReadOnlyOptimal };
    imageInfos[4] = { pointSampler, velocityView, kVkImageLayoutShaderReadOnlyOptimal };
    imageInfos[5] = { nullptr, outputImageView, kVkImageLayoutGeneral };
    imageInfos[6] = { nullptr, outputDepthView, kVkImageLayoutGeneral };

    MinimalVkDescriptorBufferInfo uboInfos[kMaxInFlightFrames]{};
    std::vector<MinimalVkWriteDescriptorSet> writes;
    writes.reserve(8u * kMaxInFlightFrames);
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        void* targetSet = m_descriptorSets[0][s];
        if (!targetSet) continue;
        for (uint32_t i = 0u; i < 7u; ++i) {
            MinimalVkWriteDescriptorSet w{};
            w.sType = kVkStructureTypeWriteDescriptorSet;
            w.dstSet = targetSet;
            w.dstBinding = i;
            w.descriptorCount = 1u;
            w.descriptorType = (i < 5u) ? kVkDescriptorTypeCombinedImageSampler : kVkDescriptorTypeStorageImage;
            w.pImageInfo = &imageInfos[i];
            writes.push_back(w);
        }
        if (m_cameraUboBuffer) {
            uboInfos[s].buffer = m_cameraUboBuffer;
            uboInfos[s].offset = static_cast<uint64_t>(s * kUboSlotStride);
            uboInfos[s].range = sizeof(CBRCameraUniforms);
            MinimalVkWriteDescriptorSet w{};
            w.sType = kVkStructureTypeWriteDescriptorSet;
            w.dstSet = targetSet;
            w.dstBinding = 7u;
            w.descriptorCount = 1u;
            w.descriptorType = kVkDescriptorTypeUniformBuffer;
            w.pBufferInfo = &uboInfos[s];
            writes.push_back(w);
        }
    }
    if (!writes.empty()) {
        pfnUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
    m_pfnUpdateDescriptorSets = reinterpret_cast<PFN_UpdateDescriptorSets>(pfnUpdateDescriptorSets);
    // Defect #96/#98: the legacy path writes ONLY set 0 and cannot provide a
    // valid binding 7 without the camera UBO. Mark only set 0 bound (set 1
    // keeps stale/null markers so BindStage1QuarterViewsForSlot rebinds it
    // via the ping-pong path instead of trusting stale bindings), and fail
    // when the UBO is missing instead of reporting success.
    if (!m_cameraUboBuffer) {
        CBR_LOG_ERROR("UpdateVulkanDescriptors: camera UBO missing; refusing to mark descriptors bound.");
        return false;
    }
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_boundStage1QuarterColorView[0][s] = quarterColorView;
        m_boundStage1QuarterDepthView[0][s] = quarterDepthView;
        m_boundStage1VelocityView[0][s] = velocityView;
    }
    m_descriptorsBound.store(true);
    CBR_LOG_INFO("ReconstructionPass: Vulkan descriptors successfully updated with active image views.");
    return true;
}

bool ReconstructionPass::UpdateVulkanPingPongDescriptors(void* quarterColorView, void* quarterDepthView,
                                                        void* historyColorViewA, void* historyDepthViewA,
                                                        void* historyColorViewB, void* historyDepthViewB,
                                                        void* velocityView,
                                                        void* outputImageView, void* outputDepthView,
                                                        void* linearSampler, void* pointSampler) {
    (void)outputImageView;
    (void)outputDepthView;
    // Serialize against BindStage1QuarterViewsForSlot (same mutex, see the
    // legacy updater above): markers + vkUpdateDescriptorSets must not race
    // a concurrent bind on the render thread.
    std::lock_guard<std::mutex> lock(m_zeroCopyViewMutex);
    if (!m_device || !m_descriptorSets[0][0] || !m_descriptorSets[1][0]) return false;
    if (!quarterColorView || !quarterDepthView || !velocityView ||
        !historyColorViewA || !historyDepthViewA ||
        !historyColorViewB || !historyDepthViewB) {
        CBR_LOG_ERROR("UpdateVulkanPingPongDescriptors: one or more required ping-pong image views are null.");
        return false;
    }

    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) return false;

    auto rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
    auto resolveDeviceFunc = [&](const char* name) -> void* {
        if (rawResolver && m_device) {
            void* p = rawResolver(m_device, name);
            if (p) return p;
        }
        if (pfnGetDeviceProcAddr && m_device) {
            void* p = pfnGetDeviceProcAddr(m_device, name);
            if (p) return p;
        }
        return GetVulkanLoaderSymbol(vulkanModule, name);
    };

    auto pfnUpdateDescriptorSets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(resolveDeviceFunc("vkUpdateDescriptorSets"));
    if (!pfnUpdateDescriptorSets) return false;

    auto appendPingPongWrites = [&](void* const sets[2][kMaxInFlightFrames],
                                    const MinimalVkDescriptorImageInfo (&img0)[7],
                                    const MinimalVkDescriptorImageInfo (&img1)[7],
                                    void* uboBuf,
                                    MinimalVkDescriptorBufferInfo (&uboInfos)[kMaxInFlightFrames],
                                    std::vector<MinimalVkWriteDescriptorSet>& outWrites) {
        for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
            uboInfos[s].buffer = uboBuf;
            uboInfos[s].offset = static_cast<uint64_t>(s * kUboSlotStride);
            uboInfos[s].range = sizeof(CBRCameraUniforms);
            for (uint32_t p = 0u; p < 2u; ++p) {
                void* dstSet = sets[p][s];
                if (!dstSet) continue;
                const auto& infos = (p == 0u) ? img0 : img1;
                for (uint32_t i = 0u; i < 7u; ++i) {
                    MinimalVkWriteDescriptorSet w{};
                    w.sType = kVkStructureTypeWriteDescriptorSet;
                    w.dstSet = dstSet;
                    w.dstBinding = i;
                    w.descriptorCount = 1u;
                    w.descriptorType = (i < 5u) ? kVkDescriptorTypeCombinedImageSampler : kVkDescriptorTypeStorageImage;
                    w.pImageInfo = &infos[i];
                    outWrites.push_back(w);
                }
                if (uboBuf) {
                    MinimalVkWriteDescriptorSet w{};
                    w.sType = kVkStructureTypeWriteDescriptorSet;
                    w.dstSet = dstSet;
                    w.dstBinding = 7u;
                    w.descriptorCount = 1u;
                    w.descriptorType = kVkDescriptorTypeUniformBuffer;
                    w.pBufferInfo = &uboInfos[s];
                    outWrites.push_back(w);
                }
            }
        }
    };

    MinimalVkDescriptorImageInfo imageInfos0[7]{
        { pointSampler, quarterColorView, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, quarterDepthView, kVkImageLayoutShaderReadOnlyOptimal },
        { linearSampler, historyColorViewA, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, historyDepthViewA, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, velocityView, kVkImageLayoutShaderReadOnlyOptimal },
        { nullptr, historyColorViewB, kVkImageLayoutGeneral },
        { nullptr, historyDepthViewB, kVkImageLayoutGeneral }
    };
    MinimalVkDescriptorImageInfo imageInfos1[7]{
        { pointSampler, quarterColorView, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, quarterDepthView, kVkImageLayoutShaderReadOnlyOptimal },
        { linearSampler, historyColorViewB, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, historyDepthViewB, kVkImageLayoutShaderReadOnlyOptimal },
        { pointSampler, velocityView, kVkImageLayoutShaderReadOnlyOptimal },
        { nullptr, historyColorViewA, kVkImageLayoutGeneral },
        { nullptr, historyDepthViewA, kVkImageLayoutGeneral }
    };
    if (!m_cameraUboBuffer) {
        m_descriptorsBound.store(false, std::memory_order_release);
        m_presentDescriptorsBound.store(false, std::memory_order_release);
        return false;
    }
    MinimalVkDescriptorBufferInfo stage1UboInfos[kMaxInFlightFrames]{};
    std::vector<MinimalVkWriteDescriptorSet> writes;
    writes.reserve(16u * kMaxInFlightFrames);
    appendPingPongWrites(m_descriptorSets, imageInfos0, imageInfos1, m_cameraUboBuffer, stage1UboInfos, writes);
    if (!writes.empty()) {
        pfnUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
    m_pfnUpdateDescriptorSets = reinterpret_cast<PFN_UpdateDescriptorSets>(pfnUpdateDescriptorSets);
    for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
        m_boundStage1QuarterColorView[0][s] = quarterColorView;
        m_boundStage1QuarterColorView[1][s] = quarterColorView;
        m_boundStage1QuarterDepthView[0][s] = quarterDepthView;
        m_boundStage1QuarterDepthView[1][s] = quarterDepthView;
        m_boundStage1VelocityView[0][s] = velocityView;
        m_boundStage1VelocityView[1][s] = velocityView;
    }
    m_descriptorsBound.store(true);

    // Update dedicated Pass-2 Guided Tonemap Present descriptor sets (Set 0 reads History A, Set 1 reads History B)
    bool presentBound = false;
    if (m_presentDescriptorSets[0][0] && m_presentDescriptorSets[1][0] &&
        RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        const auto& rtmRes = RenderTargetManager::Get().GetVulkanResources();
        if (rtmRes.swapchainGuide.view && rtmRes.presentOut.view) {
            // MSAA mode is msaaSamples >= 2 (RTM may fall back 2->4 when the
            // device lacks 2-bit; history targets stay 1-sample for the
            // sampler2D bindings, quarter targets carry the MSAA count).
            const bool isQuarterMsaa = (RenderTargetManager::Get().GetDimensions().msaaSamples >= 2u);
            void* stage2QuarterColorA = isQuarterMsaa ? historyColorViewA : quarterColorView;
            void* stage2QuarterDepthA = isQuarterMsaa ? historyDepthViewA : quarterDepthView;
            void* stage2QuarterColorB = isQuarterMsaa ? historyColorViewB : quarterColorView;
            void* stage2QuarterDepthB = isQuarterMsaa ? historyDepthViewB : quarterDepthView;
            void* colorSampler = linearSampler ? linearSampler : pointSampler;
            MinimalVkDescriptorImageInfo pInfos0[7]{
                { colorSampler, stage2QuarterColorA, kVkImageLayoutShaderReadOnlyOptimal },
                { pointSampler, stage2QuarterDepthA, kVkImageLayoutShaderReadOnlyOptimal },
                { colorSampler, historyColorViewA, kVkImageLayoutShaderReadOnlyOptimal },
                { pointSampler, historyDepthViewA, kVkImageLayoutShaderReadOnlyOptimal },
                { colorSampler, rtmRes.swapchainGuide.view, kVkImageLayoutShaderReadOnlyOptimal },
                { nullptr,      rtmRes.presentOut.view, kVkImageLayoutGeneral },
                { nullptr,      historyDepthViewB, kVkImageLayoutGeneral }
            };
            MinimalVkDescriptorImageInfo pInfos1[7]{
                { colorSampler, stage2QuarterColorB, kVkImageLayoutShaderReadOnlyOptimal },
                { pointSampler, stage2QuarterDepthB, kVkImageLayoutShaderReadOnlyOptimal },
                { colorSampler, historyColorViewB, kVkImageLayoutShaderReadOnlyOptimal },
                { pointSampler, historyDepthViewB, kVkImageLayoutShaderReadOnlyOptimal },
                { colorSampler, rtmRes.swapchainGuide.view, kVkImageLayoutShaderReadOnlyOptimal },
                { nullptr,      rtmRes.presentOut.view, kVkImageLayoutGeneral },
                { nullptr,      historyDepthViewA, kVkImageLayoutGeneral }
            };
            void* presUboBuf = m_presentCameraUboBuffer;
            if (presUboBuf) {
                MinimalVkDescriptorBufferInfo stage2UboInfos[kMaxInFlightFrames]{};
                std::vector<MinimalVkWriteDescriptorSet> pWrites;
                pWrites.reserve(16u * kMaxInFlightFrames);
                appendPingPongWrites(m_presentDescriptorSets, pInfos0, pInfos1, presUboBuf, stage2UboInfos, pWrites);
                if (!pWrites.empty()) {
                    pfnUpdateDescriptorSets(m_device, static_cast<uint32_t>(pWrites.size()), pWrites.data(), 0, nullptr);
                    presentBound = true;
                }
            }
        }
    }
    m_presentDescriptorsBound.store(presentBound, std::memory_order_release);

    bool hudBound = false;
    if (m_hudPipeline && m_hudDescriptorSets[0] && m_hudUboBuffer &&
        RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        const auto& rtmRes = RenderTargetManager::Get().GetVulkanResources();
        if (rtmRes.presentOut.view) {
            MinimalVkDescriptorImageInfo hudImgInfo{ nullptr, rtmRes.presentOut.view, kVkImageLayoutGeneral };
            MinimalVkDescriptorBufferInfo hudBufInfos[kMaxInFlightFrames]{};
            MinimalVkWriteDescriptorSet hudWrites[2u * kMaxInFlightFrames]{};
            uint32_t wCount = 0u;
            for (uint32_t s = 0u; s < kMaxInFlightFrames; ++s) {
                if (!m_hudDescriptorSets[s]) continue;
                hudBufInfos[s].buffer = m_hudUboBuffer;
                hudBufInfos[s].offset = static_cast<uint64_t>(s * kHudUboSlotStride);
                hudBufInfos[s].range  = 368u;

                hudWrites[wCount].sType = kVkStructureTypeWriteDescriptorSet;
                hudWrites[wCount].dstSet = m_hudDescriptorSets[s];
                hudWrites[wCount].dstBinding = 0u;
                hudWrites[wCount].descriptorCount = 1u;
                hudWrites[wCount].descriptorType = kVkDescriptorTypeStorageImage;
                hudWrites[wCount].pImageInfo = &hudImgInfo;
                ++wCount;

                hudWrites[wCount].sType = kVkStructureTypeWriteDescriptorSet;
                hudWrites[wCount].dstSet = m_hudDescriptorSets[s];
                hudWrites[wCount].dstBinding = 1u;
                hudWrites[wCount].descriptorCount = 1u;
                hudWrites[wCount].descriptorType = kVkDescriptorTypeUniformBuffer;
                hudWrites[wCount].pBufferInfo = &hudBufInfos[s];
                ++wCount;
            }
            if (wCount > 0u) {
                pfnUpdateDescriptorSets(m_device, wCount, hudWrites, 0u, nullptr);
                hudBound = true;
            }
        }
    }
    m_hudDescriptorsBound.store(hudBound, std::memory_order_release);

    CBR_LOG_INFO("ReconstructionPass: Dual ping-pong Vulkan descriptor sets (Set 0 & 1 x %u slots) updated (presentComposite=%d, hud=%d).",
                 kMaxInFlightFrames, presentBound ? 1 : 0, hudBound ? 1 : 0);
    return true;
}

void ReconstructionPass::TransitionImageBarriers(void* vkCommandBuffer,
                                                   uint32_t srcStage, uint32_t dstStage,
                                                   const VulkanImageTransition* transitions, size_t count) {
    if (!vkCommandBuffer || !transitions || count == 0u) return;

    auto pfnCmdPipelineBarrier = ReconstructionPass::Get().m_pfnCmdPipelineBarrier;
    if (!pfnCmdPipelineBarrier) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            pfnCmdPipelineBarrier = reinterpret_cast<PFN_CmdPipelineBarrier>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPipelineBarrier"));
            ReconstructionPass::Get().m_pfnCmdPipelineBarrier = pfnCmdPipelineBarrier;
        }
    }
    if (!pfnCmdPipelineBarrier) return;

    // M-01: emit barriers in <=16 chunks; the layout tracker is updated only for
    // barriers actually recorded (previously overflow entries were dropped silently
    // while the tracker still marked them transitioned).
    constexpr size_t kMaxBatch = 16u;
    for (size_t base = 0; base < count;) {
        MinimalVkImageMemoryBarrier barriers[kMaxBatch]{};
        size_t chunkSrcIdx[kMaxBatch]{};
        size_t validCount = 0u;
        size_t cursor = base;
        for (; cursor < count && validCount < kMaxBatch; ++cursor) {
            if (!transitions[cursor].image) continue;
            chunkSrcIdx[validCount] = cursor;
            MinimalVkImageMemoryBarrier& b = barriers[validCount++];
            b.sType = kVkStructureTypeImageMemoryBarrier;
            b.pNext = nullptr;
            b.srcAccessMask = transitions[cursor].srcAccess;
            b.dstAccessMask = transitions[cursor].dstAccess;
            b.oldLayout = transitions[cursor].oldLayout;
            b.newLayout = transitions[cursor].newLayout;
            b.srcQueueFamilyIndex = ~0u;
            b.dstQueueFamilyIndex = ~0u;
            b.image = transitions[cursor].image;
            b.subresourceRange.aspectMask = transitions[cursor].aspectMask;
            b.subresourceRange.baseMipLevel = 0;
            b.subresourceRange.levelCount = 1;
            b.subresourceRange.baseArrayLayer = 0;
            b.subresourceRange.layerCount = 1;
        }
        base = cursor;
        if (validCount == 0u) continue;
        pfnCmdPipelineBarrier(vkCommandBuffer, srcStage, dstStage, 0, 0, nullptr, 0, nullptr,
                              static_cast<uint32_t>(validCount), barriers);
        for (size_t i = 0; i < validCount; ++i) {
            const size_t srcIdx = chunkSrcIdx[i];
            RenderTargetManager::Get().SetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, transitions[srcIdx].image, transitions[srcIdx].newLayout);
        }
    }
}

void ReconstructionPass::TransitionImageLayout(void* vkCommandBuffer, void* vkImage,
                                              uint32_t oldLayout, uint32_t newLayout,
                                              uint32_t srcStage, uint32_t dstStage,
                                              uint32_t srcAccess, uint32_t dstAccess,
                                              uint32_t aspectMask) {
    if (!vkCommandBuffer || !vkImage) return;
    const VulkanImageTransition t{ vkImage, oldLayout, newLayout, srcAccess, dstAccess, aspectMask };
    TransitionImageBarriers(vkCommandBuffer, srcStage, dstStage, &t, 1u);
}

void ReconstructionPass::BlitToImage(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                    uint32_t srcWidth, uint32_t srcHeight,
                                    uint32_t dstWidth, uint32_t dstHeight,
                                    uint32_t targetDstLayout,
                                    uint32_t srcOldLayout,
                                    uint32_t dstOldLayout,
                                    uint32_t filter) {
    if (!vkCommandBuffer || !srcImage || !dstImage) return;

    auto pfnCmdBlitImage = ReconstructionPass::Get().m_pfnCmdBlitImage;
    if (!pfnCmdBlitImage) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            pfnCmdBlitImage = reinterpret_cast<PFN_CmdBlitImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBlitImage"));
        }
    }
    if (!pfnCmdBlitImage) return;

    uint32_t srcStage = kVkPipelineStageAllCommandsBit;
    uint32_t srcAccess = 0;
    StageAccessForLayout(srcOldLayout, kVkImageAspectColorBit, srcStage, srcAccess);

    uint32_t dstStage = kVkPipelineStageAllCommandsBit;
    uint32_t dstAccess = 0;
    StageAccessForLayout(dstOldLayout, kVkImageAspectColorBit, dstStage, dstAccess);

    // Transition srcImage from tracked layout to TRANSFER_SRC_OPTIMAL without discarding pixels
    TransitionImageLayout(vkCommandBuffer, srcImage,
                          srcOldLayout, kVkImageLayoutTransferSrcOptimal,
                          srcStage, kVkPipelineStageTransferBit,
                          srcAccess, kVkAccessTransferReadBit,
                          kVkImageAspectColorBit);

    // Transition dstImage from tracked layout to TRANSFER_DST_OPTIMAL
    TransitionImageLayout(vkCommandBuffer, dstImage,
                          dstOldLayout, kVkImageLayoutTransferDstOptimal,
                          dstStage, kVkPipelineStageTransferBit,
                          dstAccess, kVkAccessTransferWriteBit,
                          kVkImageAspectColorBit);

    MinimalVkImageBlit blitRegion{};
    blitRegion.srcSubresource.aspectMask = kVkImageAspectColorBit;
    blitRegion.srcSubresource.mipLevel = 0;
    blitRegion.srcSubresource.baseArrayLayer = 0;
    blitRegion.srcSubresource.layerCount = 1;
    blitRegion.srcOffsets[0] = { 0, 0, 0 };
    blitRegion.srcOffsets[1] = { static_cast<int32_t>(srcWidth), static_cast<int32_t>(srcHeight), 1 };

    blitRegion.dstSubresource.aspectMask = kVkImageAspectColorBit;
    blitRegion.dstSubresource.mipLevel = 0;
    blitRegion.dstSubresource.baseArrayLayer = 0;
    blitRegion.dstSubresource.layerCount = 1;
    blitRegion.dstOffsets[0] = { 0, 0, 0 };
    blitRegion.dstOffsets[1] = { static_cast<int32_t>(dstWidth), static_cast<int32_t>(dstHeight), 1 };

    pfnCmdBlitImage(vkCommandBuffer,
                    srcImage, kVkImageLayoutTransferSrcOptimal,
                    dstImage, kVkImageLayoutTransferDstOptimal,
                    1, &blitRegion, filter);

    uint32_t restoreDstStage = kVkPipelineStageBottomOfPipeBit;
    uint32_t restoreDstAccess = 0;
    StageAccessForLayout(targetDstLayout, kVkImageAspectColorBit, restoreDstStage, restoreDstAccess);
    if (targetDstLayout == kVkImageLayoutShaderReadOnlyOptimal || targetDstLayout == kVkImageLayoutGeneral) {
        restoreDstStage |= kVkPipelineStageFragmentShaderBit;
    }
    TransitionImageLayout(vkCommandBuffer, dstImage,
                          kVkImageLayoutTransferDstOptimal, targetDstLayout,
                          kVkPipelineStageTransferBit, restoreDstStage,
                          kVkAccessTransferWriteBit, restoreDstAccess,
                          kVkImageAspectColorBit);

    // Restore srcImage back to its prior layout (e.g. GENERAL)
    const uint32_t restoreSrcLayout = (srcOldLayout != 0u) ? srcOldLayout : kVkImageLayoutGeneral;
    uint32_t restoreSrcStage = kVkPipelineStageComputeShaderBit;
    uint32_t restoreSrcAccess = kVkAccessShaderWriteBit;
    StageAccessForLayout(restoreSrcLayout, kVkImageAspectColorBit, restoreSrcStage, restoreSrcAccess);
    TransitionImageLayout(vkCommandBuffer, srcImage,
                          kVkImageLayoutTransferSrcOptimal, restoreSrcLayout,
                          kVkPipelineStageTransferBit, restoreSrcStage,
                          kVkAccessTransferReadBit, restoreSrcAccess,
                          kVkImageAspectColorBit);
}

static void CopyOrResolveRegionCommon(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                      uint32_t srcX, uint32_t srcY,
                                      uint32_t dstX, uint32_t dstY,
                                      uint32_t width, uint32_t height,
                                      uint32_t aspectMask,
                                      uint32_t srcOldLayout,
                                      uint32_t dstOldLayout,
                                      uint32_t srcFinalLayout,
                                      uint32_t dstFinalLayout,
                                      uint32_t dstAspectMask,
                                      uint32_t srcBarrierAspectMask,
                                      uint32_t dstBarrierAspectMask,
                                      bool useResolve,
                                      void (*pfnCmd)(void*, void*, uint32_t, void*, uint32_t, uint32_t, const void*)) {
    if (!vkCommandBuffer || !srcImage || !dstImage || width == 0 || height == 0 || !pfnCmd) return;

    const uint32_t effectiveDstAspect = (dstAspectMask != 0u) ? dstAspectMask : aspectMask;
    const uint32_t srcBarrierAspect = (srcBarrierAspectMask != 0u) ? srcBarrierAspectMask : aspectMask;
    const uint32_t dstBarrierAspect = (dstBarrierAspectMask != 0u) ? dstBarrierAspectMask : effectiveDstAspect;

    uint32_t srcStage = kVkPipelineStageAllCommandsBit;
    uint32_t srcAccess = 0;
    StageAccessForLayout(srcOldLayout, srcBarrierAspect, srcStage, srcAccess);

    uint32_t dstStage = kVkPipelineStageAllCommandsBit;
    uint32_t dstAccess = 0;
    StageAccessForLayout(dstOldLayout, dstBarrierAspect, dstStage, dstAccess);

    // Transition srcImage from tracked layout to TRANSFER_SRC_OPTIMAL without discarding pixels
    ReconstructionPass::TransitionImageLayout(vkCommandBuffer, srcImage,
                                              srcOldLayout, kVkImageLayoutTransferSrcOptimal,
                                              srcStage, kVkPipelineStageTransferBit,
                                              srcAccess, kVkAccessTransferReadBit,
                                              srcBarrierAspect);

    // Transition dstImage to TRANSFER_DST_OPTIMAL (entire destination is overwritten or preserved cleanly)
    ReconstructionPass::TransitionImageLayout(vkCommandBuffer, dstImage,
                                              dstOldLayout, kVkImageLayoutTransferDstOptimal,
                                              dstStage, kVkPipelineStageTransferBit,
                                              dstAccess, kVkAccessTransferWriteBit,
                                              dstBarrierAspect);

    auto populateRegion = [&](auto& region) {
        region.srcSubresource.aspectMask = aspectMask;
        region.srcSubresource.mipLevel = 0;
        region.srcSubresource.baseArrayLayer = 0;
        region.srcSubresource.layerCount = 1;
        region.srcOffset = { static_cast<int32_t>(srcX), static_cast<int32_t>(srcY), 0 };

        region.dstSubresource.aspectMask = effectiveDstAspect;
        region.dstSubresource.mipLevel = 0;
        region.dstSubresource.baseArrayLayer = 0;
        region.dstSubresource.layerCount = 1;
        region.dstOffset = { static_cast<int32_t>(dstX), static_cast<int32_t>(dstY), 0 };

        region.extent = { width, height, 1 };
    };

    if (useResolve) {
        MinimalVkImageResolve resolveRegion{};
        populateRegion(resolveRegion);
        pfnCmd(vkCommandBuffer,
               srcImage, kVkImageLayoutTransferSrcOptimal,
               dstImage, kVkImageLayoutTransferDstOptimal,
               1, &resolveRegion);
    } else {
        MinimalVkImageCopy copyRegion{};
        populateRegion(copyRegion);
        pfnCmd(vkCommandBuffer,
               srcImage, kVkImageLayoutTransferSrcOptimal,
               dstImage, kVkImageLayoutTransferDstOptimal,
               1, &copyRegion);
    }

    uint32_t dstFinalStage = kVkPipelineStageComputeShaderBit;
    uint32_t dstFinalAccess = kVkAccessShaderReadBit;
    StageAccessForLayout(dstFinalLayout, dstBarrierAspect, dstFinalStage, dstFinalAccess);
    ReconstructionPass::TransitionImageLayout(vkCommandBuffer, dstImage,
                                              kVkImageLayoutTransferDstOptimal, dstFinalLayout,
                                              kVkPipelineStageTransferBit, dstFinalStage,
                                              kVkAccessTransferWriteBit, dstFinalAccess,
                                              dstBarrierAspect);

    uint32_t srcFinalStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t srcFinalAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
    StageAccessForLayout(srcFinalLayout, srcBarrierAspect, srcFinalStage, srcFinalAccess);
    ReconstructionPass::TransitionImageLayout(vkCommandBuffer, srcImage,
                                              kVkImageLayoutTransferSrcOptimal, srcFinalLayout,
                                              kVkPipelineStageTransferBit, srcFinalStage,
                                              kVkAccessTransferReadBit, srcFinalAccess,
                                              srcBarrierAspect);
}

void ReconstructionPass::CopyImageRegion(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                         uint32_t srcX, uint32_t srcY,
                                         uint32_t dstX, uint32_t dstY,
                                         uint32_t width, uint32_t height,
                                         uint32_t aspectMask,
                                         uint32_t srcOldLayout,
                                         uint32_t dstOldLayout,
                                         uint32_t srcFinalLayout,
                                         uint32_t dstFinalLayout,
                                         uint32_t dstAspectMask,
                                         uint32_t srcBarrierAspectMask,
                                         uint32_t dstBarrierAspectMask) {
    if (!vkCommandBuffer || !srcImage || !dstImage || width == 0 || height == 0) return;

    auto pfnCmdCopyImage = ReconstructionPass::Get().m_pfnCmdCopyImage;
    if (!pfnCmdCopyImage) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            pfnCmdCopyImage = reinterpret_cast<PFN_CmdCopyImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdCopyImage"));
            ReconstructionPass::Get().m_pfnCmdCopyImage = pfnCmdCopyImage;
        }
    }
    CopyOrResolveRegionCommon(vkCommandBuffer, srcImage, dstImage,
                              srcX, srcY, dstX, dstY, width, height,
                              aspectMask, srcOldLayout, dstOldLayout,
                              srcFinalLayout, dstFinalLayout, dstAspectMask,
                              srcBarrierAspectMask, dstBarrierAspectMask,
                              false, pfnCmdCopyImage);
}

void ReconstructionPass::ResolveImageRegion(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                            uint32_t srcX, uint32_t srcY,
                                            uint32_t dstX, uint32_t dstY,
                                            uint32_t width, uint32_t height,
                                            uint32_t aspectMask,
                                            uint32_t srcOldLayout,
                                            uint32_t dstOldLayout,
                                            uint32_t srcFinalLayout,
                                            uint32_t dstFinalLayout,
                                            uint32_t dstAspectMask,
                                            uint32_t srcBarrierAspectMask,
                                            uint32_t dstBarrierAspectMask) {
    if (!vkCommandBuffer || !srcImage || !dstImage || width == 0 || height == 0) return;

    auto pfnCmdResolveImage = ReconstructionPass::Get().m_pfnCmdResolveImage;
    if (!pfnCmdResolveImage) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            pfnCmdResolveImage = reinterpret_cast<PFN_CmdResolveImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdResolveImage"));
            ReconstructionPass::Get().m_pfnCmdResolveImage = pfnCmdResolveImage;
        }
    }
    CopyOrResolveRegionCommon(vkCommandBuffer, srcImage, dstImage,
                              srcX, srcY, dstX, dstY, width, height,
                              aspectMask, srcOldLayout, dstOldLayout,
                              srcFinalLayout, dstFinalLayout, dstAspectMask,
                              srcBarrierAspectMask, dstBarrierAspectMask,
                              true, pfnCmdResolveImage);
}

void ReconstructionPass::EnsureInitialLayoutsTransitioned(void* vkCommandBuffer) {
    if (!vkCommandBuffer || !RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        return;
    }
    if (m_initialLayoutsTransitioned.load(std::memory_order_acquire)) {
        return;
    }
    if (m_initialLayoutsTransitioned.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const auto& res = RenderTargetManager::Get().GetVulkanResources();

    auto pfnCmdClearColorImage = m_pfnCmdClearColorImage;
    if (!pfnCmdClearColorImage) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            pfnCmdClearColorImage = reinterpret_cast<PFN_CmdClearColorImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdClearColorImage"));
            m_pfnCmdClearColorImage = pfnCmdClearColorImage;
        }
    }

    // 1. Transition input targets out of VK_IMAGE_LAYOUT_UNDEFINED -> SHADER_READ_ONLY_OPTIMAL if not already copied (Item C-03)
    const VulkanTextureResource* inputTargets[] = { &res.quarterColor, &res.quarterDepth, &res.velocity, &res.swapchainGuide };
    for (const VulkanTextureResource* tex : inputTargets) {
        if (!tex->image) continue;
        const uint32_t currentLayout = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, tex->image);
        if (currentLayout == kVkImageLayoutShaderReadOnlyOptimal) continue;
        const uint32_t barrierAspect = (tex->barrierAspectMask != 0u) ? tex->barrierAspectMask : tex->aspectMask;
        TransitionImageLayout(vkCommandBuffer, tex->image,
                              currentLayout, kVkImageLayoutShaderReadOnlyOptimal,
                              kVkPipelineStageTopOfPipeBit, kVkPipelineStageComputeShaderBit,
                              0, kVkAccessShaderReadBit, barrierAspect);
    }

    // 2. Clear all 4 ping-pong history images to zero on initial creation (Item C-03)
    const VulkanTextureResource* historyTargets[] = {
        &res.historyColor[0], &res.historyDepth[0],
        &res.historyColor[1], &res.historyDepth[1]
    };
    const uint32_t historyInitialLayouts[] = {
        kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutShaderReadOnlyOptimal,
        kVkImageLayoutGeneral, kVkImageLayoutGeneral
    };
    const MinimalVkClearColorValue zeroColor{ { 0.0f, 0.0f, 0.0f, 0.0f } };
    // History depth clears to -1 (invalid sentinel): the B10G11R11 history color
    // has no alpha channel, so shaders detect cleared history via previousDepth < 0.
    const MinimalVkClearColorValue negOneColor{ { -1.0f, 0.0f, 0.0f, 0.0f } };
    for (size_t i = 0; i < 4; ++i) {
        const VulkanTextureResource* tex = historyTargets[i];
        if (!tex->image) continue;
        const uint32_t barrierAspect = (tex->barrierAspectMask != 0u) ? tex->barrierAspectMask : tex->aspectMask;
        TransitionImageLayout(vkCommandBuffer, tex->image,
                              tex->currentLayout, kVkImageLayoutTransferDstOptimal,
                              kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
                              0, kVkAccessTransferWriteBit, barrierAspect);
        if (pfnCmdClearColorImage) {
            MinimalVkImageSubresourceRange clearRange{};
            clearRange.aspectMask = tex->aspectMask;
            clearRange.baseMipLevel = 0;
            clearRange.levelCount = 1;
            clearRange.baseArrayLayer = 0;
            clearRange.layerCount = 1;
            const bool isDepthTarget = (i == 1u || i == 3u); // order: color0, depth0, color1, depth1
            pfnCmdClearColorImage(vkCommandBuffer, tex->image, kVkImageLayoutTransferDstOptimal,
                                  isDepthTarget ? &negOneColor : &zeroColor, 1, &clearRange);
        }
        const uint32_t targetLayout = historyInitialLayouts[i];
        uint32_t dstStage = kVkPipelineStageComputeShaderBit;
        uint32_t dstAccess = (targetLayout == kVkImageLayoutGeneral) ? kVkAccessShaderWriteBit : kVkAccessShaderReadBit;
        TransitionImageLayout(vkCommandBuffer, tex->image,
                              kVkImageLayoutTransferDstOptimal, targetLayout,
                              kVkPipelineStageTransferBit, dstStage,
                              kVkAccessTransferWriteBit, dstAccess, barrierAspect);
    }

    // 3. Transition auxiliary output staging buffers out of UNDEFINED -> GENERAL
    const VulkanTextureResource* outputTargets[] = { &res.outputColor, &res.outputDepth, &res.presentOut };
    for (const VulkanTextureResource* tex : outputTargets) {
        if (!tex->image) continue;
        const uint32_t barrierAspect = (tex->barrierAspectMask != 0u) ? tex->barrierAspectMask : tex->aspectMask;
        TransitionImageLayout(vkCommandBuffer, tex->image,
                              tex->currentLayout, kVkImageLayoutGeneral,
                              kVkPipelineStageTopOfPipeBit, kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit,
                              0, kVkAccessShaderWriteBit | kVkAccessTransferWriteBit, barrierAspect);
    }

    CBR_LOG_INFO("ReconstructionPass: All CBR VkImages transitioned out of UNDEFINED and history buffers cleared to zero.");
}

ReconstructionPushConstants BuildReconstructionPushConstants(uint32_t frameIndex) {
    const auto config = ConfigManager::Get().GetConfig();
    const auto dims = RenderTargetManager::Get().GetDimensions();
    const auto jitterDelta = JitterManager::Get().GetJitterDelta();

    ReconstructionPushConstants pc{};
    const float fw = dims.fullWidth > 0 ? static_cast<float>(dims.fullWidth) : 3840.0f;
    const float fh = dims.fullHeight > 0 ? static_cast<float>(dims.fullHeight) : 2160.0f;
    pc.targetResolution[0] = fw;
    pc.targetResolution[1] = fh;
    pc.invTargetResolution[0] = (dims.invFullWidth > 0.0f) ? dims.invFullWidth : (1.0f / fw);
    pc.invTargetResolution[1] = (dims.invFullHeight > 0.0f) ? dims.invFullHeight : (1.0f / fh);

    // Camera cuts, scope zooms, interior lighting transitions, or swapchain resets:
    // Preserve frameIndex parity for Strategy A sample-coordinate math; reset state is passed via UBO reservedPad bit 4.
    pc.frameIndex = frameIndex;
    pc.depthTolerance = config.depthTolerance;
    pc.historyWeight = config.historyWeight;
    pc.debugView = config.debugView;
    pc.enableColorClamping = config.enableColorClamping ? 1u : 0u;
    // MipLodBias applied directly to game material samplers in Hooked_vkCreateSampler (Item M-05); field preserved for push constant ABI stability
    pc.mipLodBias = config.mipLodBias;
    pc.colorSpace = (config.colorSpace == ColorSpace::RGB) ? 1u : ((config.colorSpace == ColorSpace::ICtCp) ? 2u : 0u);
    pc.enableSpatialFallback = config.enableSpatialFallback ? 1u : 0u;
    pc.jitterDelta[0] = jitterDelta.x;
    pc.jitterDelta[1] = jitterDelta.y;
    pc.enableMotionDilation = config.enableMotionDilation ? 1u : 0u;
    pc.jitterCompensation = config.jitterCompensation;
    const bool useStrategyB = (config.samplingStrategy == SamplingStrategy::StrategyB) &&
                              !ReconstructionPass::Get().IsForcingStrategyA();
    pc.shiftDirection = useStrategyB
        ? 0
        : ((config.jitterDirection < 0) ? -1 : 1);
    const DepthRange range = SanitizeDepthRange(config.depthConvention, config.depthNear, config.depthFar);
    pc.depthMode = (config.depthConvention == DepthConvention::Reversed) ? 1u : 0u;
    pc.depthNear = range.zNear;
    pc.depthFar = range.zFar;
    return pc;
}

static void TransitionTextureForCompute(void* vkCommandBuffer,
                                        const cbr::VulkanTextureResource& tex,
                                        uint32_t newLayout,
                                        uint32_t dstAccess) {
    if (!tex.image) return;
    const uint32_t oldLayout = cbr::RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, tex.image);
    if (oldLayout == newLayout && oldLayout == kVkImageLayoutShaderReadOnlyOptimal) {
        return; // Already in SHADER_READ_ONLY_OPTIMAL with compute read visibility from CopyImageRegion / previous pass
    }
    const uint32_t barrierAspect = (tex.barrierAspectMask != 0u) ? tex.barrierAspectMask : tex.aspectMask;
    uint32_t srcStage = kVkPipelineStageTopOfPipeBit;
    uint32_t srcAccess = 0;
    StageAccessForLayout(oldLayout, barrierAspect, srcStage, srcAccess);
    if (oldLayout == kVkImageLayoutShaderReadOnlyOptimal) {
        srcAccess = 0;
    } else if (oldLayout == kVkImageLayoutGeneral) {
        srcAccess = kVkAccessShaderWriteBit;
    }
    cbr::ReconstructionPass::TransitionImageLayout(
        vkCommandBuffer, tex.image,
        oldLayout, newLayout,
        srcStage ? srcStage : kVkPipelineStageTopOfPipeBit,
        kVkPipelineStageComputeShaderBit,
        srcAccess, dstAccess,
        barrierAspect);
}

bool ReconstructionPass::DispatchVulkan(void* vkCommandBuffer, uint32_t frameIndex, bool suppressRcas) {
    return DispatchVulkanInternal(vkCommandBuffer, frameIndex, suppressRcas, nullptr, nullptr);
}

bool ReconstructionPass::DispatchVulkanInternal(void* vkCommandBuffer, uint32_t frameIndex, bool suppressRcas,
                                                void* overrideQuarterColorView, void* overrideQuarterDepthView,
                                                void* overrideVelocityView) {
    if (!m_initialized.load() || !vkCommandBuffer) {
        return false;
    }

    if (!m_pipeline || !m_pipelineLayout) {
        static std::atomic<bool> s_warned{ false };
        if (!s_warned.exchange(true)) {
            CBR_LOG_WARN("DispatchVulkan: compute pipeline not loaded; skipping dispatch.");
        }
        return false;
    }

    if (!m_descriptorsBound.load()) {
        static std::atomic<bool> s_warnedDescriptors{ false };
        if (!s_warnedDescriptors.exchange(true)) {
            CBR_LOG_WARN("DispatchVulkan deferred: descriptor set not yet bound with active image views.");
        }
        return false;
    }

    // C-02: fail open if this slot's previous frame is still executing on the GPU
    // (descriptor update + UBO write below would otherwise race that CB).
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) {
        static std::atomic<bool> s_warnedSlotBusy{ false };
        if (!s_warnedSlotBusy.exchange(true)) {
            CBR_LOG_WARN("DispatchVulkan skipped: in-flight slot %u still executing on GPU (fail-open).", frameIndex % kMaxInFlightFrames);
        }
        return false;
    }

    // Item C-03: Transition all 7 CBR images out of VK_IMAGE_LAYOUT_UNDEFINED before first dispatch
    EnsureInitialLayoutsTransitioned(vkCommandBuffer);

    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdPushConstants = m_pfnCmdPushConstants;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    auto pfnCmdPipelineBarrier = m_pfnCmdPipelineBarrier;

    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            if (!pfnCmdBindPipeline) pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindPipeline"));
            if (!pfnCmdBindDescriptorSets) pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindDescriptorSets"));
            if (!pfnCmdPushConstants) pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPushConstants"));
            if (!pfnCmdDispatch) pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdDispatch"));
            if (!pfnCmdPipelineBarrier) pfnCmdPipelineBarrier = reinterpret_cast<PFN_CmdPipelineBarrier>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPipelineBarrier"));
        }
    }

    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        return false;
    }

    const uint32_t uboSlot = frameIndex % kMaxInFlightFrames;
    if (m_cameraUboMapped) {
        CBRCameraUniforms camUniforms = BuildCameraUniforms();
        if (suppressRcas) {
            camUniforms.sharpeningStrength = 0.0f;
            camUniforms.reservedPad |= 32u;
        }
        std::memcpy(static_cast<char*>(m_cameraUboMapped) + uboSlot * kUboSlotStride, &camUniforms, sizeof(camUniforms));
    }

    const ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    const auto dims = RenderTargetManager::Get().GetDimensions();

    const uint32_t targetW = dims.fullWidth > 0 ? dims.fullWidth : 3840u;
    const uint32_t targetH = dims.fullHeight > 0 ? dims.fullHeight : 2160u;
    const uint32_t groupCountX = (targetW + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (targetH + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;

    const uint32_t activeSetIdx = RenderTargetManager::Get().GetCurrentHistoryIndex() & 1u;
    const uint32_t writeIdx = 1u - activeSetIdx;
    const uint32_t readIdx  = activeSetIdx;

    const bool usingZeroCopy = (overrideQuarterColorView != nullptr && overrideQuarterDepthView != nullptr);
    if (RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        const auto& res = RenderTargetManager::Get().GetVulkanResources();
        const VulkanTextureResource* list[] = {
            &res.quarterColor, &res.quarterDepth, &res.velocity,
            &res.historyColor[readIdx], &res.historyDepth[readIdx],
            &res.historyColor[writeIdx], &res.historyDepth[writeIdx]
        };
        const uint32_t targetLayouts[] = {
            kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkImageLayoutGeneral, kVkImageLayoutGeneral
        };
        const uint32_t dstAccesses[] = {
            kVkAccessShaderReadBit, kVkAccessShaderReadBit, kVkAccessShaderReadBit,
            kVkAccessShaderReadBit, kVkAccessShaderReadBit,
            kVkAccessShaderWriteBit, kVkAccessShaderWriteBit
        };
        VulkanImageTransition batch[7]{};
        size_t batchCount = 0u;
        uint32_t combinedSrcStage = 0u;
        for (size_t i = usingZeroCopy ? 2u : 0u; i < 7u; ++i) {
            const VulkanTextureResource* tex = list[i];
            if (!tex->image) continue;
            const uint32_t oldLayout = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, tex->image);
            if (oldLayout == targetLayouts[i] && oldLayout == kVkImageLayoutShaderReadOnlyOptimal) {
                continue;
            }
            const uint32_t barrierAspect = (tex->barrierAspectMask != 0u) ? tex->barrierAspectMask : tex->aspectMask;
            uint32_t sStage = kVkPipelineStageTopOfPipeBit;
            uint32_t sAccess = 0u;
            StageAccessForLayout(oldLayout, barrierAspect, sStage, sAccess);
            if (oldLayout == kVkImageLayoutShaderReadOnlyOptimal) sAccess = 0u;
            else if (oldLayout == kVkImageLayoutGeneral) sAccess = kVkAccessShaderWriteBit;
            combinedSrcStage |= (sStage ? sStage : kVkPipelineStageTopOfPipeBit);
            batch[batchCount++] = { tex->image, oldLayout, targetLayouts[i], sAccess, dstAccesses[i], barrierAspect };
        }
        if (batchCount > 0u) {
            TransitionImageBarriers(vkCommandBuffer,
                                    combinedSrcStage ? combinedSrcStage : kVkPipelineStageTopOfPipeBit,
                                    kVkPipelineStageComputeShaderBit,
                                    batch, batchCount);
        }
    }

    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, m_pipeline);

    if (RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        const auto& rtmRes = RenderTargetManager::Get().GetVulkanResources();
        void* targetQColor = overrideQuarterColorView ? overrideQuarterColorView : rtmRes.quarterColor.view;
        void* targetQDepth = overrideQuarterDepthView ? overrideQuarterDepthView : rtmRes.quarterDepth.view;
        void* targetVel    = overrideVelocityView ? overrideVelocityView : rtmRes.velocity.view;
        if (!BindStage1QuarterViewsForSlot(readIdx, uboSlot, targetQColor, targetQDepth, targetVel)) return false; // H-04: never dispatch with stale bindings
    }

    // Defect #99: never fall back to slot 0's set (wrong ping-pong polarity
    // and wrong per-slot UBO offset). Missing set = fail open.
    void* activeSet = m_descriptorSets[activeSetIdx][uboSlot];
    if (!activeSet) {
        return false;
    }

    if (activeSet && pfnCmdBindDescriptorSets) {
        const void* const descriptorSets[] = { activeSet };
        pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, m_pipelineLayout, 0, 1, descriptorSets, 0, nullptr);
    }

    pfnCmdPushConstants(vkCommandBuffer, m_pipelineLayout, kVkShaderStageComputeBit, 0, sizeof(pushConstants), &pushConstants);
    RecordDispatchWithGpuTimer(vkCommandBuffer, frameIndex, groupCountX, groupCountY, 0u);

    if (pfnCmdPipelineBarrier) {
        if (RenderTargetManager::Get().AreVulkanResourcesCreated()) {
            const auto& res = RenderTargetManager::Get().GetVulkanResources();
            const VulkanImageTransition postBatch[4] = {
                { res.historyColor[writeIdx].image, kVkImageLayoutGeneral, kVkImageLayoutShaderReadOnlyOptimal,
                  kVkAccessShaderWriteBit, kVkAccessShaderReadBit | kVkAccessTransferReadBit, res.historyColor[writeIdx].aspectMask },
                { res.historyDepth[writeIdx].image, kVkImageLayoutGeneral, kVkImageLayoutShaderReadOnlyOptimal,
                  kVkAccessShaderWriteBit, kVkAccessShaderReadBit, res.historyDepth[writeIdx].aspectMask },
                { res.historyColor[readIdx].image, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutGeneral,
                  0u, kVkAccessShaderWriteBit, res.historyColor[readIdx].aspectMask },
                { res.historyDepth[readIdx].image, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutGeneral,
                  0u, kVkAccessShaderWriteBit, res.historyDepth[readIdx].aspectMask }
            };
            TransitionImageBarriers(vkCommandBuffer,
                                    kVkPipelineStageComputeShaderBit,
                                    kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit,
                                    postBatch, 4u);
        } else {
            MinimalVkMemoryBarrier barrier{};
            barrier.sType = kVkStructureTypeMemoryBarrier;
            barrier.srcAccessMask = kVkAccessShaderWriteBit;
            barrier.dstAccessMask = kVkAccessShaderReadBit | kVkAccessMemoryReadBit;
            pfnCmdPipelineBarrier(vkCommandBuffer,
                                  kVkPipelineStageComputeShaderBit,
                                  kVkPipelineStageAllCommandsBit,
                                  0, 1, &barrier, 0, nullptr, 0, nullptr);
        }
    }
    return true;
}

// C-02: poll (no WAIT) whether previously recorded timestamp queries in this slot are done.
bool ReconstructionPass::QueryRangeAvailable(void* queryPool, uint32_t firstQuery, uint32_t count) {
    if (!queryPool || count == 0u) return true;
    auto pfn = m_pfnGetQueryPoolResults;
    if (!pfn) {
        pfn = reinterpret_cast<PFN_GetQueryPoolResults>(ResolveVulkanDeviceProc("vkGetQueryPoolResults"));
        if (pfn) m_pfnGetQueryPoolResults = pfn;
    }
    if (!pfn || !m_device) return true; // no query infrastructure: nothing can be pending via us
    uint64_t stamps[4]{};
    const uint32_t n = (count < 4u) ? count : 4u;
    const int res = pfn(m_device, queryPool, firstQuery, n, sizeof(stamps), stamps, sizeof(uint64_t), kVkQueryResult64Bit);
    return res == 0;
}

bool ReconstructionPass::IsInFlightSlotRetired(uint32_t slot, uint32_t currentFrameIndex) {
    if (slot >= kMaxInFlightFrames) return true;
    void* pool = m_vkQueryPools[slot];
    if (!pool) {
        // No query pool to poll: fall back to frame distance. Legitimate
        // reuse is same-frame (second stage) or exactly one ring cycle
        // later; anything sooner may still be in flight on the GPU.
        if (m_vkQueryRecorded[0][slot] && m_vkQueryLastFrame[0][slot] != currentFrameIndex &&
            (currentFrameIndex - m_vkQueryLastFrame[0][slot]) < kMaxInFlightFrames) return false;
        if (m_vkQueryRecorded[1][slot] && m_vkQueryLastFrame[1][slot] != currentFrameIndex &&
            (currentFrameIndex - m_vkQueryLastFrame[1][slot]) < kMaxInFlightFrames) return false;
        return true;
    }
    if (m_vkQueryRecorded[0][slot] && m_vkQueryLastFrame[0][slot] != currentFrameIndex && !QueryRangeAvailable(pool, 0u, 2u)) return false;
    if (m_vkQueryRecorded[1][slot] && m_vkQueryLastFrame[1][slot] != currentFrameIndex && !QueryRangeAvailable(pool, 2u, 2u)) return false;
    return true;
}

void ReconstructionPass::RecordDispatchWithGpuTimer(void* vkCommandBuffer, uint32_t frameIndex,
                                                      uint32_t groupCountX, uint32_t groupCountY,
                                                      uint32_t stageIndex) {
    PFN_CmdDispatch pfnCmdDispatch = m_pfnCmdDispatch;
    if (!pfnCmdDispatch) return;

    PFN_vkCmdResetQueryPool pfnCmdResetQueryPool = reinterpret_cast<PFN_vkCmdResetQueryPool>(m_pfnCmdResetQueryPool);
    PFN_vkCmdWriteTimestamp pfnCmdWriteTimestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(m_pfnCmdWriteTimestamp);
    PFN_vkGetQueryPoolResults pfnGetQueryPoolResults = reinterpret_cast<PFN_vkGetQueryPoolResults>(m_pfnGetQueryPoolResults);
    if (!pfnCmdResetQueryPool || !pfnCmdWriteTimestamp || !pfnGetQueryPoolResults) {
        void* vulkanTimerMod = GetVulkanLoaderModule();
        if (vulkanTimerMod) {
            auto rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
            auto pfnGetDev = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanTimerMod, "vkGetDeviceProcAddr"));
            auto resolveTimerFunc = [&](const char* name) -> void* {
                if (rawResolver && m_device) {
                    void* p = rawResolver(m_device, name);
                    if (p) return p;
                }
                if (pfnGetDev && m_device) {
                    void* p = pfnGetDev(m_device, name);
                    if (p) return p;
                }
                return GetVulkanLoaderSymbol(vulkanTimerMod, name);
            };
            if (!pfnCmdResetQueryPool) pfnCmdResetQueryPool = reinterpret_cast<PFN_vkCmdResetQueryPool>(resolveTimerFunc("vkCmdResetQueryPool"));
            if (!pfnCmdWriteTimestamp) pfnCmdWriteTimestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(resolveTimerFunc("vkCmdWriteTimestamp"));
            if (!pfnGetQueryPoolResults) pfnGetQueryPoolResults = reinterpret_cast<PFN_vkGetQueryPoolResults>(resolveTimerFunc("vkGetQueryPoolResults"));
            m_pfnCmdResetQueryPool = reinterpret_cast<PFN_CmdResetQueryPool>(pfnCmdResetQueryPool);
            m_pfnCmdWriteTimestamp = reinterpret_cast<PFN_CmdWriteTimestamp>(pfnCmdWriteTimestamp);
            m_pfnGetQueryPoolResults = reinterpret_cast<PFN_GetQueryPoolResults>(pfnGetQueryPoolResults);
        }
    }

    const uint32_t sIdx = (stageIndex != 0u) ? 1u : 0u;
    const uint32_t firstQuery = sIdx * 2u;
    std::atomic<float>& targetDurationMs = (sIdx == 0u) ? m_lastDispatchDurationMs : m_lastPresentDurationMs;

    const uint32_t qpIdx = frameIndex % kMaxInFlightFrames;
    void* activeQueryPool = m_vkQueryPools[qpIdx];
    bool gpuTimestampReady = false;
    bool prevQueryPending = false;
    if (activeQueryPool && m_vkQueryRecorded[sIdx][qpIdx] && m_vkQueryLastFrame[sIdx][qpIdx] != frameIndex &&
        pfnGetQueryPoolResults && m_vkTimestampPeriodNs > 0.0f) {
        uint64_t timestamps[2]{ 0, 0 };
        const int qRes = pfnGetQueryPoolResults(m_device, activeQueryPool, firstQuery, 2,
                                                sizeof(timestamps), timestamps, sizeof(uint64_t),
                                                kVkQueryResult64Bit);
        if (qRes == 0 && timestamps[1] > timestamps[0]) {
            const double gpuNs = static_cast<double>(timestamps[1] - timestamps[0]) * static_cast<double>(m_vkTimestampPeriodNs);
            targetDurationMs.store(static_cast<float>(gpuNs * 1e-6), std::memory_order_release);
            gpuTimestampReady = true;
        } else if (qRes != 0) {
            prevQueryPending = true; // C-02: never reset pending queries
        }
    }

    const bool canRecordGpuTs = activeQueryPool && pfnCmdResetQueryPool && pfnCmdWriteTimestamp && !prevQueryPending;
    if (canRecordGpuTs) {
        pfnCmdResetQueryPool(vkCommandBuffer, activeQueryPool, firstQuery, 2);
        pfnCmdWriteTimestamp(vkCommandBuffer, kVkPipelineStageComputeShaderBit, activeQueryPool, firstQuery);
    }

    const auto cpuStart = std::chrono::steady_clock::now();
    pfnCmdDispatch(vkCommandBuffer, groupCountX, groupCountY, 1);
    const auto cpuEnd = std::chrono::steady_clock::now();

    if (canRecordGpuTs) {
        pfnCmdWriteTimestamp(vkCommandBuffer, kVkPipelineStageComputeShaderBit, activeQueryPool, firstQuery + 1u);
    }
    // Stamp unconditionally: IsInFlightSlotRetired's pool-less fallback
    // needs the last-use frame even when no query pool could be recorded.
    m_vkQueryRecorded[sIdx][qpIdx] = true;
    m_vkQueryLastFrame[sIdx][qpIdx] = frameIndex;

    if (!gpuTimestampReady) {
        if (targetDurationMs.load(std::memory_order_relaxed) <= 0.0f) {
            const float cpuMs = std::chrono::duration<float, std::milli>(cpuEnd - cpuStart).count();
            targetDurationMs.store(cpuMs > 0.001f ? cpuMs : 0.001f, std::memory_order_release);
        }
    }
}

bool ReconstructionPass::ExecuteNativeQuarterEasuComposite(void* vkCommandBuffer, uint32_t frameIndex,
                                                               void* gameColorImage, uint32_t colorAspect,
                                                               uint32_t colorLayout, bool colorNeedsFormatBlit,
                                                               void* swapchainImage, uint32_t swapchainInitialLayout,
                                                               bool hasGuide, bool encodeSrgb) {
    if (!m_initialized.load() || !vkCommandBuffer || !m_presentPipeline || !m_pipelineLayout ||
        !m_presentDescriptorsBound.load(std::memory_order_acquire) ||
        !RenderTargetManager::Get().AreVulkanResourcesCreated() ||
        !gameColorImage || !swapchainImage) {
        return false;
    }
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) return false; // C-02 fail-open

    EnsureInitialLayoutsTransitioned(vkCommandBuffer);

    const auto& res = RenderTargetManager::Get().GetVulkanResources();
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (!res.quarterColor.image || !res.presentOut.image || !m_presentDescriptorSets[0][0] ||
        dims.quarterWidth == 0u || dims.quarterHeight == 0u || dims.fullWidth == 0u || dims.fullHeight == 0u) {
        return false;
    }
    if (hasGuide && !res.swapchainGuide.image) {
        hasGuide = false;
    }

    auto pfnCmdCopyImage = m_pfnCmdCopyImage;
    auto pfnCmdBlitImage = m_pfnCmdBlitImage;
    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdPushConstants = m_pfnCmdPushConstants;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    if (!pfnCmdCopyImage || !pfnCmdBlitImage || !pfnCmdBindPipeline ||
        !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            if (!pfnCmdCopyImage) pfnCmdCopyImage = reinterpret_cast<PFN_CmdCopyImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdCopyImage"));
            if (!pfnCmdBlitImage) pfnCmdBlitImage = reinterpret_cast<PFN_CmdBlitImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBlitImage"));
            if (!pfnCmdBindPipeline) pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindPipeline"));
            if (!pfnCmdBindDescriptorSets) pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindDescriptorSets"));
            if (!pfnCmdPushConstants) pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPushConstants"));
            if (!pfnCmdDispatch) pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdDispatch"));
            m_pfnCmdCopyImage = pfnCmdCopyImage;
            m_pfnCmdBlitImage = pfnCmdBlitImage;
            m_pfnCmdBindPipeline = pfnCmdBindPipeline;
            m_pfnCmdBindDescriptorSets = pfnCmdBindDescriptorSets;
            m_pfnCmdPushConstants = pfnCmdPushConstants;
            m_pfnCmdDispatch = pfnCmdDispatch;
        }
    }
    if (!m_presentPipeline || !pfnCmdCopyImage || !pfnCmdBlitImage || !pfnCmdBindPipeline ||
        !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        return false;
    }

    // Batched Barrier #1: Pre-transfer (gameColor -> TRANSFER_SRC, quarterColor -> TRANSFER_DST, optional swapchain/guide)
    const uint32_t qColorOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.quarterColor.image);
    const uint32_t guideOld  = hasGuide ? RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.swapchainGuide.image) : 0u;
    VulkanImageTransition preXfer[4]{};
    size_t preXferCount = 0u;
    preXfer[preXferCount++] = {
        gameColorImage, colorLayout, kVkImageLayoutTransferSrcOptimal,
        kVkAccessColorAttachmentWriteBit | kVkAccessShaderReadBit, kVkAccessTransferReadBit, colorAspect
    };
    preXfer[preXferCount++] = {
        res.quarterColor.image, qColorOld, kVkImageLayoutTransferDstOptimal,
        (qColorOld == kVkImageLayoutGeneral) ? kVkAccessShaderWriteBit : 0u, kVkAccessTransferWriteBit, res.quarterColor.aspectMask
    };
    if (hasGuide) {
        preXfer[preXferCount++] = {
            swapchainImage, swapchainInitialLayout, kVkImageLayoutTransferSrcOptimal,
            kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit, kVkAccessTransferReadBit, kVkImageAspectColorBit
        };
        preXfer[preXferCount++] = {
            res.swapchainGuide.image, guideOld, kVkImageLayoutTransferDstOptimal,
            0u, kVkAccessTransferWriteBit, res.swapchainGuide.aspectMask
        };
    }
    TransitionImageBarriers(
        vkCommandBuffer,
        kVkPipelineStageColorAttachmentOutputBit | kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit,
        kVkPipelineStageTransferBit,
        preXfer, preXferCount);

    // Back-to-back quarter transfers
    if (!colorNeedsFormatBlit) {
        MinimalVkImageCopy region{};
        region.srcSubresource = { colorAspect, 0u, 0u, 1u };
        region.dstSubresource = { res.quarterColor.aspectMask, 0u, 0u, 1u };
        region.extent = { dims.quarterWidth, dims.quarterHeight, 1u };
        pfnCmdCopyImage(vkCommandBuffer,
                        gameColorImage, kVkImageLayoutTransferSrcOptimal,
                        res.quarterColor.image, kVkImageLayoutTransferDstOptimal,
                        1u, &region);
    } else {
        MinimalVkImageBlit qBlit{};
        qBlit.srcSubresource = { colorAspect, 0u, 0u, 1u };
        qBlit.srcOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
        qBlit.dstSubresource = { res.quarterColor.aspectMask, 0u, 0u, 1u };
        qBlit.dstOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
        pfnCmdBlitImage(vkCommandBuffer,
                        gameColorImage, kVkImageLayoutTransferSrcOptimal,
                        res.quarterColor.image, kVkImageLayoutTransferDstOptimal,
                        1u, &qBlit, 0u /* VK_FILTER_NEAREST */);
    }

    if (hasGuide) {
        MinimalVkImageBlit gBlit{};
        gBlit.srcSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
        gBlit.srcOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
        gBlit.dstSubresource = { res.swapchainGuide.aspectMask, 0u, 0u, 1u };
        gBlit.dstOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
        pfnCmdBlitImage(vkCommandBuffer,
                        swapchainImage, kVkImageLayoutTransferSrcOptimal,
                        res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal,
                        1u, &gBlit, kVkFilterLinear);
    }

    // Batched Barrier #2: Post-transfer + pre-compute (quarterColor & guide -> SHADER_READ_ONLY, swapchain -> TRANSFER_DST, presentOut -> GENERAL)
    uint32_t restoreGameStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t restoreGameAccess = kVkAccessColorAttachmentWriteBit;
    StageAccessForLayout(colorLayout, colorAspect, restoreGameStage, restoreGameAccess);
    const uint32_t presOutOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.presentOut.image);
    VulkanImageTransition postXfer[5]{};
    size_t postXferCount = 0u;
    postXfer[postXferCount++] = {
        gameColorImage, kVkImageLayoutTransferSrcOptimal, colorLayout,
        kVkAccessTransferReadBit, restoreGameAccess, colorAspect
    };
    postXfer[postXferCount++] = {
        res.quarterColor.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
        kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.quarterColor.aspectMask
    };
    if (hasGuide) {
        postXfer[postXferCount++] = {
            res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.swapchainGuide.aspectMask
        };
        postXfer[postXferCount++] = {
            swapchainImage, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutTransferDstOptimal,
            kVkAccessTransferReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit
        };
    } else {
        postXfer[postXferCount++] = {
            swapchainImage, swapchainInitialLayout, kVkImageLayoutTransferDstOptimal,
            kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit
        };
    }
    if (presOutOld != kVkImageLayoutGeneral) {
        postXfer[postXferCount++] = {
            res.presentOut.image, presOutOld, kVkImageLayoutGeneral,
            0u, kVkAccessShaderWriteBit, res.presentOut.aspectMask
        };
    }
    TransitionImageBarriers(
        vkCommandBuffer,
        kVkPipelineStageTransferBit | (hasGuide ? 0u : kVkPipelineStageColorAttachmentOutputBit),
        kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit | restoreGameStage,
        postXfer, postXferCount);

    // Standalone Compute Dispatch (cbr_guided_present.spv): 12-tap EASU in 12x12 LDS + Guided Tonemap + 18x18 LDS 5-tap RCAS
    const uint32_t uboSlot = frameIndex % kMaxInFlightFrames;
    void* presentUboBase = m_presentCameraUboMapped;
    if (presentUboBase) {
        CBRCameraUniforms camUniforms = BuildCameraUniforms(false);
        camUniforms.reservedPad = 1u | (hasGuide ? 2u : 0u) | (encodeSrgb ? 4u : 0u);
        std::memcpy(static_cast<char*>(presentUboBase) + uboSlot * kUboSlotStride, &camUniforms, sizeof(camUniforms));
    }

    const ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    const uint32_t groupCountX = (dims.fullWidth + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (dims.fullHeight + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;

    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, m_presentPipeline);
    void* activePresentSet = m_presentDescriptorSets[0][uboSlot] ? m_presentDescriptorSets[0][uboSlot] : m_presentDescriptorSets[0][0];
    const void* const descriptorSets[] = { activePresentSet };
    pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, m_pipelineLayout, 0, 1, descriptorSets, 0, nullptr);
    pfnCmdPushConstants(vkCommandBuffer, m_pipelineLayout, kVkShaderStageComputeBit, 0, sizeof(pushConstants), &pushConstants);
    RecordDispatchWithGpuTimer(vkCommandBuffer, frameIndex, groupCountX, groupCountY, 1u);

    if (IsHudReady() && m_hudProvider.load(std::memory_order_acquire) != nullptr) {
        const VulkanImageTransition hudPre{
            res.presentOut.image, kVkImageLayoutGeneral, kVkImageLayoutGeneral,
            kVkAccessShaderWriteBit, kVkAccessShaderReadBit | kVkAccessShaderWriteBit, res.presentOut.aspectMask
        };
        TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageComputeShaderBit, kVkPipelineStageComputeShaderBit, &hudPre, 1u);
        RecordHudOverlayOnPresentOut(vkCommandBuffer, frameIndex, !encodeSrgb);
    }

    // Barrier #3: presentOut GENERAL -> TRANSFER_SRC_OPTIMAL
    const VulkanImageTransition preFinalBlit{
        res.presentOut.image, kVkImageLayoutGeneral, kVkImageLayoutTransferSrcOptimal,
        kVkAccessShaderWriteBit, kVkAccessTransferReadBit, res.presentOut.aspectMask
    };
    TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, &preFinalBlit, 1u);

    // Final Blit: presentOut -> swapchainImage (exact 1080p, FILTER_NEAREST)
    MinimalVkImageBlit finalBlit{};
    finalBlit.srcSubresource = { res.presentOut.aspectMask, 0u, 0u, 1u };
    finalBlit.srcOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
    finalBlit.dstSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
    finalBlit.dstOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
    pfnCmdBlitImage(vkCommandBuffer,
                    res.presentOut.image, kVkImageLayoutTransferSrcOptimal,
                    swapchainImage, kVkImageLayoutTransferDstOptimal,
                    1u, &finalBlit, 0u /* VK_FILTER_NEAREST */);

    // Batched Barrier #4: Restore swapchainImage -> initialLayout & presentOut -> GENERAL ready for next frame compute write
    uint32_t restoreSwpStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t restoreSwpAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
    StageAccessForLayout(swapchainInitialLayout, kVkImageAspectColorBit, restoreSwpStage, restoreSwpAccess);
    const VulkanImageTransition postFinal[2] = {
        { swapchainImage, kVkImageLayoutTransferDstOptimal, swapchainInitialLayout,
          kVkAccessTransferWriteBit, restoreSwpAccess, kVkImageAspectColorBit },
        { res.presentOut.image, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutGeneral,
          kVkAccessTransferReadBit, kVkAccessShaderWriteBit, res.presentOut.aspectMask }
    };
    TransitionImageBarriers(vkCommandBuffer,
                            kVkPipelineStageTransferBit,
                            restoreSwpStage | kVkPipelineStageComputeShaderBit,
                            postFinal, 2u);
    return true;
}

void ReconstructionPass::DestroyFsr2PrevDepth() {
    if (!m_device || (!m_fsr2PrevDepth.view && !m_fsr2PrevDepth.image && !m_fsr2PrevDepth.memory)) {
        m_fsr2PrevDepth = {};
        return;
    }
    using PFN_WaitIdle = int (*)(void*);
    using PFN_DestroyImgView = void (*)(void*, void*, const void*);
    using PFN_DestroyImg = void (*)(void*, void*, const void*);
    using PFN_FreeMem = void (*)(void*, void*, const void*);
    if (auto pfnWait = reinterpret_cast<PFN_WaitIdle>(ResolveVulkanDeviceProc("vkDeviceWaitIdle"))) {
        pfnWait(m_device);
    }
    if (m_fsr2PrevDepth.view) {
        if (auto pfn = reinterpret_cast<PFN_DestroyImgView>(ResolveVulkanDeviceProc("vkDestroyImageView"))) {
            pfn(m_device, m_fsr2PrevDepth.view, nullptr);
        }
    }
    if (m_fsr2PrevDepth.image) {
        if (auto pfn = reinterpret_cast<PFN_DestroyImg>(ResolveVulkanDeviceProc("vkDestroyImage"))) {
            pfn(m_device, m_fsr2PrevDepth.image, nullptr);
        }
    }
    if (m_fsr2PrevDepth.memory) {
        if (auto pfn = reinterpret_cast<PFN_FreeMem>(ResolveVulkanDeviceProc("vkFreeMemory"))) {
            pfn(m_device, m_fsr2PrevDepth.memory, nullptr);
        }
    }
    m_fsr2PrevDepth = {};
}

bool ReconstructionPass::EnsureFsr2PrevDepth(uint32_t width, uint32_t height, uint32_t format) {
    if (m_fsr2PrevDepth.image && m_fsr2PrevDepth.view &&
        m_fsr2PrevDepth.width == width && m_fsr2PrevDepth.height == height && m_fsr2PrevDepth.format == format) {
        return true;
    }
    if (!m_device || !m_vkPhysicalDevice || width == 0u || height == 0u || format == 0u) {
        return false;
    }
    DestroyFsr2PrevDepth();

    struct PrevDepExtent3D { uint32_t w, h, d; };
    struct PrevDepImgCI {
        uint32_t sType; const void* pNext; uint32_t flags; uint32_t imageType; uint32_t format;
        PrevDepExtent3D extent; uint32_t mipLevels; uint32_t arrayLayers; uint32_t samples;
        uint32_t tiling; uint32_t usage; uint32_t sharingMode; uint32_t qCount; const uint32_t* pQs; uint32_t initialLayout;
    };
    struct PrevDepMemReqs { uint64_t size; uint64_t alignment; uint32_t memoryTypeBits; };
    struct PrevDepMemType { uint32_t propertyFlags; uint32_t heapIndex; };
    struct PrevDepMemHeap { uint64_t size; uint32_t flags; };
    struct PrevDepMemProps { uint32_t memoryTypeCount; PrevDepMemType memoryTypes[32]; uint32_t memoryHeapCount; PrevDepMemHeap memoryHeaps[16]; };
    struct PrevDepMemAlloc { uint32_t sType; const void* pNext; uint64_t allocationSize; uint32_t memoryTypeIndex; };
    struct PrevDepViewCI {
        uint32_t sType; const void* pNext; uint32_t flags; void* image; uint32_t viewType; uint32_t format;
        uint32_t compR, compG, compB, compA;
        uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;
    };
    using PFN_CreateImg = int (*)(void*, const PrevDepImgCI*, const void*, void**);
    using PFN_DestroyImg = void (*)(void*, void*, const void*);
    using PFN_GetImgMemReqs = void (*)(void*, void*, PrevDepMemReqs*);
    using PFN_GetPhysMemProps = void (*)(void*, PrevDepMemProps*);
    using PFN_AllocMem = int (*)(void*, const PrevDepMemAlloc*, const void*, void**);
    using PFN_FreeMem = void (*)(void*, void*, const void*);
    using PFN_BindImgMem = int (*)(void*, void*, void*, uint64_t);
    using PFN_CreateView = int (*)(void*, const PrevDepViewCI*, const void*, void**);

    auto pfnCreateImg = reinterpret_cast<PFN_CreateImg>(ResolveVulkanDeviceProc("vkCreateImage"));
    auto pfnDestroyImg = reinterpret_cast<PFN_DestroyImg>(ResolveVulkanDeviceProc("vkDestroyImage"));
    auto pfnGetReqs = reinterpret_cast<PFN_GetImgMemReqs>(ResolveVulkanDeviceProc("vkGetImageMemoryRequirements"));
    auto pfnAllocMem = reinterpret_cast<PFN_AllocMem>(ResolveVulkanDeviceProc("vkAllocateMemory"));
    auto pfnFreeMem = reinterpret_cast<PFN_FreeMem>(ResolveVulkanDeviceProc("vkFreeMemory"));
    auto pfnBindMem = reinterpret_cast<PFN_BindImgMem>(ResolveVulkanDeviceProc("vkBindImageMemory"));
    auto pfnCreateView = reinterpret_cast<PFN_CreateView>(ResolveVulkanDeviceProc("vkCreateImageView"));
    void* vkMod = GetVulkanLoaderModule();
    auto pfnGetPhysProps = vkMod ? reinterpret_cast<PFN_GetPhysMemProps>(GetVulkanLoaderSymbol(vkMod, "vkGetPhysicalDeviceMemoryProperties")) : nullptr;
    if (!pfnCreateImg || !pfnDestroyImg || !pfnGetReqs || !pfnAllocMem || !pfnFreeMem || !pfnBindMem || !pfnCreateView || !pfnGetPhysProps) {
        return false;
    }

    PrevDepImgCI ci{};
    ci.sType = 14u;
    ci.imageType = 1u;
    ci.format = format;
    ci.extent = { width, height, 1u };
    ci.mipLevels = 1u;
    ci.arrayLayers = 1u;
    ci.samples = 1u;
    ci.tiling = 0u;
    ci.usage = 0x02u /* TRANSFER_DST */ | 0x04u /* SAMPLED */;
    void* img = nullptr;
    if (pfnCreateImg(m_device, &ci, nullptr, &img) != 0 || !img) {
        return false;
    }
    PrevDepMemReqs reqs{};
    pfnGetReqs(m_device, img, &reqs);
    PrevDepMemProps props{};
    pfnGetPhysProps(m_vkPhysicalDevice, &props);
    uint32_t mt = UINT32_MAX;
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((reqs.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & 1u /* DEVICE_LOCAL */) != 0u) {
            mt = i;
            break;
        }
    }
    if (mt == UINT32_MAX) {
        for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
            if (reqs.memoryTypeBits & (1u << i)) { mt = i; break; }
        }
    }
    if (mt == UINT32_MAX) {
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    PrevDepMemAlloc ai{ 5u /* MEMORY_ALLOCATE_INFO */, nullptr, reqs.size, mt };
    void* mem = nullptr;
    if (pfnAllocMem(m_device, &ai, nullptr, &mem) != 0 || !mem || pfnBindMem(m_device, img, mem, 0u) != 0) {
        if (mem) pfnFreeMem(m_device, mem, nullptr);
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    PrevDepViewCI vci{};
    vci.sType = 15u;
    vci.image = img;
    vci.viewType = 1u; // 2D
    vci.format = format;
    vci.aspectMask = 2u; // DEPTH_BIT
    vci.levelCount = 1u;
    vci.layerCount = 1u;
    void* view = nullptr;
    if (pfnCreateView(m_device, &vci, nullptr, &view) != 0 || !view) {
        pfnFreeMem(m_device, mem, nullptr);
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    m_fsr2PrevDepth = { img, mem, view, width, height, format, RenderTargetManager::GetBarrierDepthAspect(format, 2u), false };
    return true;
}

void ReconstructionPass::DestroyFsr2DummyMask() {
    if (!m_device || (!m_fsr2DummyMask.view && !m_fsr2DummyMask.image && !m_fsr2DummyMask.memory)) {
        m_fsr2DummyMask = {};
        return;
    }
    using PFN_WaitIdle = int (*)(void*);
    using PFN_DestroyImgView = void (*)(void*, void*, const void*);
    using PFN_DestroyImg = void (*)(void*, void*, const void*);
    using PFN_FreeMem = void (*)(void*, void*, const void*);
    if (auto pfnWait = reinterpret_cast<PFN_WaitIdle>(ResolveVulkanDeviceProc("vkDeviceWaitIdle"))) {
        pfnWait(m_device);
    }
    if (m_fsr2DummyMask.view) {
        if (auto pfn = reinterpret_cast<PFN_DestroyImgView>(ResolveVulkanDeviceProc("vkDestroyImageView"))) {
            pfn(m_device, m_fsr2DummyMask.view, nullptr);
        }
    }
    if (m_fsr2DummyMask.image) {
        if (auto pfn = reinterpret_cast<PFN_DestroyImg>(ResolveVulkanDeviceProc("vkDestroyImage"))) {
            pfn(m_device, m_fsr2DummyMask.image, nullptr);
        }
    }
    if (m_fsr2DummyMask.memory) {
        if (auto pfn = reinterpret_cast<PFN_FreeMem>(ResolveVulkanDeviceProc("vkFreeMemory"))) {
            pfn(m_device, m_fsr2DummyMask.memory, nullptr);
        }
    }
    m_fsr2DummyMask = {};
}

bool ReconstructionPass::EnsureFsr2DummyMask() {
    if (m_fsr2DummyMask.image && m_fsr2DummyMask.view) {
        return true;
    }
    if (!m_device || !m_vkPhysicalDevice) {
        return false;
    }
    struct MaskExtent3D { uint32_t w, h, d; };
    struct MaskImgCI {
        uint32_t sType; const void* pNext; uint32_t flags; uint32_t imageType; uint32_t format;
        MaskExtent3D extent; uint32_t mipLevels; uint32_t arrayLayers; uint32_t samples;
        uint32_t tiling; uint32_t usage; uint32_t sharingMode; uint32_t qCount; const uint32_t* pQs; uint32_t initialLayout;
    };
    struct MaskMemReqs { uint64_t size; uint64_t alignment; uint32_t memoryTypeBits; };
    struct MaskMemType { uint32_t propertyFlags; uint32_t heapIndex; };
    struct MaskMemHeap { uint64_t size; uint32_t flags; };
    struct MaskMemProps { uint32_t memoryTypeCount; MaskMemType memoryTypes[32]; uint32_t memoryHeapCount; MaskMemHeap memoryHeaps[16]; };
    struct MaskMemAlloc { uint32_t sType; const void* pNext; uint64_t allocationSize; uint32_t memoryTypeIndex; };
    struct MaskViewCI {
        uint32_t sType; const void* pNext; uint32_t flags; void* image; uint32_t viewType; uint32_t format;
        uint32_t compR, compG, compB, compA;
        uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount;
    };
    using PFN_CreateImg = int (*)(void*, const MaskImgCI*, const void*, void**);
    using PFN_DestroyImg = void (*)(void*, void*, const void*);
    using PFN_GetImgMemReqs = void (*)(void*, void*, MaskMemReqs*);
    using PFN_GetPhysMemProps = void (*)(void*, MaskMemProps*);
    using PFN_AllocMem = int (*)(void*, const MaskMemAlloc*, const void*, void**);
    using PFN_FreeMem = void (*)(void*, void*, const void*);
    using PFN_BindImgMem = int (*)(void*, void*, void*, uint64_t);
    using PFN_CreateView = int (*)(void*, const MaskViewCI*, const void*, void**);

    auto pfnCreateImg = reinterpret_cast<PFN_CreateImg>(ResolveVulkanDeviceProc("vkCreateImage"));
    auto pfnDestroyImg = reinterpret_cast<PFN_DestroyImg>(ResolveVulkanDeviceProc("vkDestroyImage"));
    auto pfnGetReqs = reinterpret_cast<PFN_GetImgMemReqs>(ResolveVulkanDeviceProc("vkGetImageMemoryRequirements"));
    auto pfnAllocMem = reinterpret_cast<PFN_AllocMem>(ResolveVulkanDeviceProc("vkAllocateMemory"));
    auto pfnFreeMem = reinterpret_cast<PFN_FreeMem>(ResolveVulkanDeviceProc("vkFreeMemory"));
    auto pfnBindMem = reinterpret_cast<PFN_BindImgMem>(ResolveVulkanDeviceProc("vkBindImageMemory"));
    auto pfnCreateView = reinterpret_cast<PFN_CreateView>(ResolveVulkanDeviceProc("vkCreateImageView"));
    void* vkMod = GetVulkanLoaderModule();
    auto pfnGetPhysProps = vkMod ? reinterpret_cast<PFN_GetPhysMemProps>(GetVulkanLoaderSymbol(vkMod, "vkGetPhysicalDeviceMemoryProperties")) : nullptr;
    if (!pfnCreateImg || !pfnDestroyImg || !pfnGetReqs || !pfnAllocMem || !pfnFreeMem || !pfnBindMem || !pfnCreateView || !pfnGetPhysProps) {
        return false;
    }

    MaskImgCI ci{};
    ci.sType = 14u;
    ci.imageType = 1u;
    ci.format = 9u; // VK_FORMAT_R8_UNORM
    ci.extent = { 1u, 1u, 1u };
    ci.mipLevels = 1u;
    ci.arrayLayers = 1u;
    ci.samples = 1u;
    ci.tiling = 0u;
    ci.usage = 0x02u /* TRANSFER_DST */ | 0x04u /* SAMPLED */;
    void* img = nullptr;
    if (pfnCreateImg(m_device, &ci, nullptr, &img) != 0 || !img) {
        return false;
    }
    MaskMemReqs reqs{};
    pfnGetReqs(m_device, img, &reqs);
    MaskMemProps props{};
    pfnGetPhysProps(m_vkPhysicalDevice, &props);
    uint32_t mt = UINT32_MAX;
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((reqs.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & 1u) != 0u) {
            mt = i;
            break;
        }
    }
    if (mt == UINT32_MAX) {
        for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
            if (reqs.memoryTypeBits & (1u << i)) { mt = i; break; }
        }
    }
    if (mt == UINT32_MAX) {
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    MaskMemAlloc ai{ 5u, nullptr, reqs.size, mt };
    void* mem = nullptr;
    if (pfnAllocMem(m_device, &ai, nullptr, &mem) != 0 || !mem || pfnBindMem(m_device, img, mem, 0u) != 0) {
        if (mem) pfnFreeMem(m_device, mem, nullptr);
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    MaskViewCI vci{};
    vci.sType = 15u;
    vci.image = img;
    vci.viewType = 1u;
    vci.format = 9u;
    vci.aspectMask = kVkImageAspectColorBit;
    vci.levelCount = 1u;
    vci.layerCount = 1u;
    void* view = nullptr;
    if (pfnCreateView(m_device, &vci, nullptr, &view) != 0 || !view) {
        pfnFreeMem(m_device, mem, nullptr);
        pfnDestroyImg(m_device, img, nullptr);
        return false;
    }
    m_fsr2DummyMask = { img, mem, view, false };
    return true;
}

bool ReconstructionPass::ExecuteFsr2PreTonemapTemporal(void* vkCommandBuffer, uint32_t frameIndex,
                                                        void* colorImage, uint32_t colorFormat, uint32_t colorLayout,
                                                        uint32_t renderWidth, uint32_t renderHeight,
                                                        void* depthImage, uint32_t depthFormat, uint32_t depthLayout,
                                                        void* velocityImage, uint32_t velocityFormat, uint32_t velocityLayout,
                                                        void* outputImage, uint32_t outputFormat, uint32_t outputLayout,
                                                        uint32_t outputWidth, uint32_t outputHeight,
                                                        float jitterOffsetX, float jitterOffsetY,
                                                        float motionVectorScaleX, float motionVectorScaleY,
                                                        float cameraNear, float cameraFar, bool reset,
                                                        uint32_t outputUsage,
                                                        void* reactiveImage, uint32_t reactiveFormat,
                                                        uint32_t reactiveLayout, uint32_t reactiveUsage,
                                                        void* transCompImage, uint32_t transCompFormat,
                                                        uint32_t transCompLayout, uint32_t transCompUsage) {
    const auto cfgNow = ConfigManager::Get().GetConfig();
    const bool wantNoLds = cfgNow.temporal1xNoLds;
    const uint32_t effectiveColorFmt = colorFormat ? colorFormat : 97u;
    const uint32_t effectiveDepthFmt = depthFormat ? depthFormat : RenderTargetManager::Get().GetPreferredVulkanDepthFormat();
    const uint32_t effectiveVelFmt   = velocityFormat ? velocityFormat : 83u;
    const uint32_t effectiveOutFmt   = outputFormat ? outputFormat : 97u;
    const bool isExact2x = (static_cast<uint64_t>(renderWidth) * 2u == static_cast<uint64_t>(outputWidth) &&
                            static_cast<uint64_t>(renderHeight) * 2u == static_cast<uint64_t>(outputHeight));
    const bool directOutEligible = wantNoLds &&
                                   ((outputUsage & 0x08u /* STORAGE_BIT */) != 0u) &&
                                   (effectiveOutFmt == 97u /* RGBA16F */) &&
                                   (colorImage != outputImage) &&
                                   (m_temporal1xDirectPipeline != nullptr);
    void* fsr2Pipeline = directOutEligible
        ? m_temporal1xDirectPipeline
        : ((wantNoLds && m_temporal1xNoLdsPipeline) ? m_temporal1xNoLdsPipeline : m_temporal1xPipeline);
    if (!fsr2Pipeline && isExact2x) {
        fsr2Pipeline = m_pipeline1x;
    }
    const bool usingDirectOut = (fsr2Pipeline == m_temporal1xDirectPipeline && m_temporal1xDirectPipeline != nullptr);
    const bool usingTemporal1x = (fsr2Pipeline != m_pipeline1x);
    void* activePipeLayout = usingTemporal1x ? m_fsr2PipelineLayout : m_pipelineLayout;
    if (!m_initialized.load() || !vkCommandBuffer || !fsr2Pipeline || !activePipeLayout || !m_cameraUboBuffer ||
        !m_descriptorsBound.load(std::memory_order_acquire) ||
        !RenderTargetManager::Get().AreVulkanResourcesCreated() ||
        !colorImage || !depthImage || !velocityImage || !outputImage ||
        colorImage == outputImage ||
        effectiveDepthFmt == 127u /* S8_UINT */ || effectiveDepthFmt == 100u /* R32_SFLOAT */ ||
        renderWidth == 0u || renderHeight == 0u || outputWidth == 0u || outputHeight == 0u ||
        renderWidth > outputWidth || renderHeight > outputHeight) {
        return false;
    }
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) return false; // C-02 fail-open

    const auto& res = RenderTargetManager::Get().GetVulkanResources();
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth != outputWidth || dims.fullHeight != outputHeight) {
        return false;
    }
    if (!m_temporal1xPipeline && !m_temporal1xNoLdsPipeline && !m_temporal1xDirectPipeline && !isExact2x) {
        return false;
    }

    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdPushConstants = m_pfnCmdPushConstants;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    auto pfnCmdBlitImage = m_pfnCmdBlitImage;
    auto pfnCmdCopyImage = m_pfnCmdCopyImage;
    auto pfnCmdClearColorImage = m_pfnCmdClearColorImage;
    auto pfnUpdateDesc = m_pfnUpdateDescriptorSets;
    if (!pfnCmdBindPipeline) pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(ResolveVulkanDeviceProc("vkCmdBindPipeline"));
    if (!pfnCmdBindDescriptorSets) pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(ResolveVulkanDeviceProc("vkCmdBindDescriptorSets"));
    if (!pfnCmdPushConstants) pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(ResolveVulkanDeviceProc("vkCmdPushConstants"));
    if (!pfnCmdDispatch) pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(ResolveVulkanDeviceProc("vkCmdDispatch"));
    if (!pfnCmdBlitImage) pfnCmdBlitImage = reinterpret_cast<PFN_CmdBlitImage>(ResolveVulkanDeviceProc("vkCmdBlitImage"));
    if (!pfnCmdCopyImage) pfnCmdCopyImage = reinterpret_cast<PFN_CmdCopyImage>(ResolveVulkanDeviceProc("vkCmdCopyImage"));
    if (!pfnCmdClearColorImage) pfnCmdClearColorImage = reinterpret_cast<PFN_CmdClearColorImage>(ResolveVulkanDeviceProc("vkCmdClearColorImage"));
    if (!pfnUpdateDesc) pfnUpdateDesc = reinterpret_cast<PFN_UpdateDescriptorSets>(ResolveVulkanDeviceProc("vkUpdateDescriptorSets"));
    m_pfnCmdBindPipeline = pfnCmdBindPipeline;
    m_pfnCmdBindDescriptorSets = pfnCmdBindDescriptorSets;
    m_pfnCmdPushConstants = pfnCmdPushConstants;
    m_pfnCmdDispatch = pfnCmdDispatch;
    m_pfnCmdBlitImage = pfnCmdBlitImage;
    m_pfnCmdCopyImage = pfnCmdCopyImage;
    m_pfnCmdClearColorImage = pfnCmdClearColorImage;
    m_pfnUpdateDescriptorSets = pfnUpdateDesc;
    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch ||
        (!usingDirectOut && !pfnCmdBlitImage) || (usingTemporal1x && (!pfnCmdCopyImage || !pfnCmdClearColorImage || !pfnUpdateDesc))) {
        return false;
    }

    void* colorView = GetOrCreateCachedVulkanImageView(colorImage, effectiveColorFmt, kVkImageAspectColorBit);
    void* depthView = GetOrCreateCachedVulkanImageView(depthImage, effectiveDepthFmt, 2u /* DEPTH_BIT */);
    void* velView   = GetOrCreateCachedVulkanImageView(velocityImage, effectiveVelFmt, kVkImageAspectColorBit);
    void* outputView = usingDirectOut ? GetOrCreateCachedVulkanImageView(outputImage, effectiveOutFmt, kVkImageAspectColorBit) : nullptr;
    if (!colorView || !depthView || !velView || (usingDirectOut && !outputView)) {
        return false;
    }

    const uint32_t activeSetIdx = RenderTargetManager::Get().GetCurrentHistoryIndex() & 1u;
    const uint32_t readIdx = activeSetIdx;
    const uint32_t writeIdx = 1u - activeSetIdx;
    const uint32_t uboSlot = frameIndex % kMaxInFlightFrames;
    // Defect #99: no cross-slot fallback (per-slot UBO offsets differ).
    void* activeSet = usingTemporal1x
        ? m_fsr2DescriptorSets[activeSetIdx][uboSlot]
        : m_descriptorSets[activeSetIdx][uboSlot];
    if (!activeSet) {
        return false;
    }

    // Bind render-res prevDepth, optional reactive/transComp masks (+ 1x1 dummy fallback), and descriptors.
    bool prevDepthWasUninitialized = false;
    bool dummyMaskNeedsInit = false;
    auto isValidMask = [&](void* img, uint32_t fmt, uint32_t layout, uint32_t usage) -> bool {
        return img != nullptr &&
               img != outputImage && img != colorImage && img != depthImage && img != velocityImage &&
               fmt != 0u && (fmt < 124u || fmt > 130u) &&
               layout != 0u &&
               (usage == 0u || (usage & 0x04u /* SAMPLED_BIT */) != 0u);
    };
    bool useReactive = usingTemporal1x && isValidMask(reactiveImage, reactiveFormat, reactiveLayout, reactiveUsage);
    bool useTrans = usingTemporal1x && isValidMask(transCompImage, transCompFormat, transCompLayout, transCompUsage);
    void* reactiveView = useReactive ? GetOrCreateCachedVulkanImageView(reactiveImage, reactiveFormat, kVkImageAspectColorBit) : nullptr;
    if (!reactiveView) useReactive = false;
    void* transView = useTrans ? GetOrCreateCachedVulkanImageView(transCompImage, transCompFormat, kVkImageAspectColorBit) : nullptr;
    if (!transView) useTrans = false;
    const bool transDistinct = useTrans && (!useReactive || transCompImage != reactiveImage);
    if (usingTemporal1x) {
        if (!EnsureFsr2PrevDepth(renderWidth, renderHeight, effectiveDepthFmt)) {
            return false;
        }
        if ((!useReactive || !useTrans) && !EnsureFsr2DummyMask()) {
            return false;
        }
        if (!useReactive) reactiveView = m_fsr2DummyMask.view;
        if (!useTrans) transView = m_fsr2DummyMask.view;
        dummyMaskNeedsInit = (!useReactive || !useTrans) && !m_fsr2DummyMask.initialized;
        prevDepthWasUninitialized = !m_fsr2PrevDepth.initialized;
        void* colorSampler = res.linearSampler ? res.linearSampler : res.pointSampler;
        MinimalVkDescriptorImageInfo infos[9]{
            { colorSampler,     colorView,                      kVkImageLayoutShaderReadOnlyOptimal },
            { res.pointSampler, depthView,                      kVkImageLayoutShaderReadOnlyOptimal },
            { colorSampler,     res.historyColor[readIdx].view, kVkImageLayoutShaderReadOnlyOptimal },
            { res.pointSampler, m_fsr2PrevDepth.view,           kVkImageLayoutShaderReadOnlyOptimal },
            { res.pointSampler, velView,                        kVkImageLayoutShaderReadOnlyOptimal },
            { nullptr,          res.historyColor[writeIdx].view, kVkImageLayoutGeneral },
            { nullptr,          outputView,                     kVkImageLayoutGeneral },
            { colorSampler,     reactiveView,                   kVkImageLayoutShaderReadOnlyOptimal },
            { colorSampler,     transView,                      kVkImageLayoutShaderReadOnlyOptimal }
        };
        MinimalVkDescriptorBufferInfo uboInfo{ m_cameraUboBuffer, static_cast<uint64_t>(uboSlot * kUboSlotStride), sizeof(CBRCameraUniforms) };
        MinimalVkWriteDescriptorSet writes[10]{};
        uint32_t wc = 0u;
        for (uint32_t i = 0u; i < 6u; ++i) {
            writes[wc].sType = kVkStructureTypeWriteDescriptorSet;
            writes[wc].dstSet = activeSet;
            writes[wc].dstBinding = i;
            writes[wc].descriptorCount = 1u;
            writes[wc].descriptorType = (i < 5u) ? kVkDescriptorTypeCombinedImageSampler : kVkDescriptorTypeStorageImage;
            writes[wc].pImageInfo = &infos[i];
            ++wc;
        }
        if (usingDirectOut) {
            writes[wc].sType = kVkStructureTypeWriteDescriptorSet;
            writes[wc].dstSet = activeSet;
            writes[wc].dstBinding = 6u;
            writes[wc].descriptorCount = 1u;
            writes[wc].descriptorType = kVkDescriptorTypeStorageImage;
            writes[wc].pImageInfo = &infos[6];
            ++wc;
        }
        writes[wc].sType = kVkStructureTypeWriteDescriptorSet;
        writes[wc].dstSet = activeSet;
        writes[wc].dstBinding = 7u;
        writes[wc].descriptorCount = 1u;
        writes[wc].descriptorType = kVkDescriptorTypeUniformBuffer;
        writes[wc].pBufferInfo = &uboInfo;
        ++wc;
        for (uint32_t i = 0u; i < 2u; ++i) {
            writes[wc].sType = kVkStructureTypeWriteDescriptorSet;
            writes[wc].dstSet = activeSet;
            writes[wc].dstBinding = 8u + i;
            writes[wc].descriptorCount = 1u;
            writes[wc].descriptorType = kVkDescriptorTypeCombinedImageSampler;
            writes[wc].pImageInfo = &infos[7u + i];
            ++wc;
        }
        pfnUpdateDesc(m_device, wc, writes, 0u, nullptr);
    } else if (!BindStage1QuarterViewsForSlot(readIdx, uboSlot, colorView, depthView, velView)) {
        return false;
    }

    EnsureInitialLayoutsTransitioned(vkCommandBuffer);
    if (dummyMaskNeedsInit) {
        TransitionImageLayout(vkCommandBuffer, m_fsr2DummyMask.image,
                              0u, kVkImageLayoutTransferDstOptimal,
                              kVkPipelineStageTopOfPipeBit, kVkPipelineStageTransferBit,
                              0u, kVkAccessTransferWriteBit, kVkImageAspectColorBit);
        MinimalVkClearColorValue zeroVal{};
        MinimalVkImageSubresourceRange zeroRange{ kVkImageAspectColorBit, 0u, 1u, 0u, 1u };
        pfnCmdClearColorImage(vkCommandBuffer, m_fsr2DummyMask.image,
                              kVkImageLayoutTransferDstOptimal, &zeroVal, 1u, &zeroRange);
        TransitionImageLayout(vkCommandBuffer, m_fsr2DummyMask.image,
                              kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                              kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit,
                              kVkAccessTransferWriteBit, kVkAccessShaderReadBit, kVkImageAspectColorBit);
        m_fsr2DummyMask.initialized = true;
    }

    const uint32_t depthBarrierAspect = RenderTargetManager::GetBarrierDepthAspect(effectiveDepthFmt, 2u);
    uint32_t srcColorStage = kVkPipelineStageAllCommandsBit, srcColorAccess = kVkAccessShaderWriteBit | kVkAccessColorAttachmentWriteBit;
    StageAccessForLayout(colorLayout, kVkImageAspectColorBit, srcColorStage, srcColorAccess);
    uint32_t srcDepthStage = kVkPipelineStageAllCommandsBit, srcDepthAccess = kVkAccessDepthStencilReadWriteBits;
    StageAccessForLayout(depthLayout, depthBarrierAspect, srcDepthStage, srcDepthAccess);
    uint32_t srcVelStage = kVkPipelineStageAllCommandsBit, srcVelAccess = kVkAccessShaderWriteBit | kVkAccessColorAttachmentWriteBit;
    StageAccessForLayout(velocityLayout, kVkImageAspectColorBit, srcVelStage, srcVelAccess);
    uint32_t srcOutStage = kVkPipelineStageAllCommandsBit, srcOutAccess = 0u;
    StageAccessForLayout(outputLayout, kVkImageAspectColorBit, srcOutStage, srcOutAccess);
    uint32_t srcReactStage = kVkPipelineStageAllCommandsBit, srcReactAccess = kVkAccessShaderWriteBit;
    if (useReactive) StageAccessForLayout(reactiveLayout, kVkImageAspectColorBit, srcReactStage, srcReactAccess);
    uint32_t srcTransStage = kVkPipelineStageAllCommandsBit, srcTransAccess = kVkAccessShaderWriteBit;
    if (transDistinct) StageAccessForLayout(transCompLayout, kVkImageAspectColorBit, srcTransStage, srcTransAccess);

    auto& rtm = RenderTargetManager::Get();
    const uint32_t hColReadOld = rtm.GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyColor[readIdx].image);
    const uint32_t hColWriteOld = rtm.GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyColor[writeIdx].image);
    uint32_t hColReadS = 0u, hColReadA = 0u, hColWriteS = 0u, hColWriteA = 0u;
    StageAccessForLayout(hColReadOld, res.historyColor[readIdx].aspectMask, hColReadS, hColReadA);
    StageAccessForLayout(hColWriteOld, res.historyColor[writeIdx].aspectMask, hColWriteS, hColWriteA);

    VulkanImageTransition pre[12]{};
    size_t preCount = 0u;
    uint32_t preSrcStage = srcColorStage | srcDepthStage | srcVelStage | hColReadS | hColWriteS;
    pre[preCount++] = { colorImage, colorLayout, kVkImageLayoutShaderReadOnlyOptimal, srcColorAccess, kVkAccessShaderReadBit, kVkImageAspectColorBit };
    pre[preCount++] = { depthImage, depthLayout, kVkImageLayoutShaderReadOnlyOptimal, srcDepthAccess, kVkAccessShaderReadBit, depthBarrierAspect };
    pre[preCount++] = { velocityImage, velocityLayout, kVkImageLayoutShaderReadOnlyOptimal, srcVelAccess, kVkAccessShaderReadBit, kVkImageAspectColorBit };
    pre[preCount++] = { res.historyColor[readIdx].image, hColReadOld, kVkImageLayoutShaderReadOnlyOptimal, hColReadA, kVkAccessShaderReadBit, res.historyColor[readIdx].aspectMask };
    pre[preCount++] = { res.historyColor[writeIdx].image, hColWriteOld, kVkImageLayoutGeneral, hColWriteA, kVkAccessShaderWriteBit, res.historyColor[writeIdx].aspectMask };
    if (useReactive) {
        pre[preCount++] = { reactiveImage, reactiveLayout, kVkImageLayoutShaderReadOnlyOptimal, srcReactAccess, kVkAccessShaderReadBit, kVkImageAspectColorBit };
        preSrcStage |= srcReactStage;
    }
    if (transDistinct) {
        pre[preCount++] = { transCompImage, transCompLayout, kVkImageLayoutShaderReadOnlyOptimal, srcTransAccess, kVkAccessShaderReadBit, kVkImageAspectColorBit };
        preSrcStage |= srcTransStage;
    }
    if (usingTemporal1x) {
        if (prevDepthWasUninitialized) {
            pre[preCount++] = { m_fsr2PrevDepth.image, 0u, kVkImageLayoutShaderReadOnlyOptimal, 0u, kVkAccessShaderReadBit, m_fsr2PrevDepth.barrierAspect };
            preSrcStage |= kVkPipelineStageTopOfPipeBit;
        }
    } else {
        const uint32_t hDepReadOld = rtm.GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyDepth[readIdx].image);
        const uint32_t hDepWriteOld = rtm.GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyDepth[writeIdx].image);
        uint32_t hDepReadS = 0u, hDepReadA = 0u, hDepWriteS = 0u, hDepWriteA = 0u;
        StageAccessForLayout(hDepReadOld, res.historyDepth[readIdx].aspectMask, hDepReadS, hDepReadA);
        StageAccessForLayout(hDepWriteOld, res.historyDepth[writeIdx].aspectMask, hDepWriteS, hDepWriteA);
        pre[preCount++] = { res.historyDepth[readIdx].image, hDepReadOld, kVkImageLayoutShaderReadOnlyOptimal, hDepReadA, kVkAccessShaderReadBit, res.historyDepth[readIdx].aspectMask };
        pre[preCount++] = { res.historyDepth[writeIdx].image, hDepWriteOld, kVkImageLayoutGeneral, hDepWriteA, kVkAccessShaderWriteBit, res.historyDepth[writeIdx].aspectMask };
        preSrcStage |= hDepReadS | hDepWriteS;
    }
    if (usingDirectOut) {
        pre[preCount++] = { outputImage, outputLayout, kVkImageLayoutGeneral, srcOutAccess, kVkAccessShaderWriteBit, kVkImageAspectColorBit };
        preSrcStage |= srcOutStage;
    }
    TransitionImageBarriers(vkCommandBuffer, preSrcStage, kVkPipelineStageComputeShaderBit, pre, preCount);

    if (m_cameraUboMapped) {
        CBRCameraUniforms camUniforms = BuildCameraUniforms(true);
        if (usingTemporal1x) {
            camUniforms.jitterOffsetX = jitterOffsetX;
            camUniforms.jitterOffsetY = jitterOffsetY;
        } else {
            // m_pipeline1x expects UV units
            camUniforms.jitterOffsetX = jitterOffsetX / static_cast<float>(renderWidth);
            camUniforms.jitterOffsetY = jitterOffsetY / static_cast<float>(renderHeight);
        }
        float vsx = std::isfinite(motionVectorScaleX) ? motionVectorScaleX : 1.0f;
        float vsy = std::isfinite(motionVectorScaleY) ? motionVectorScaleY : 1.0f;
        if (std::fabs(vsx) > 1.5f) vsx /= static_cast<float>(renderWidth);
        if (std::fabs(vsy) > 1.5f) vsy /= static_cast<float>(renderHeight);
        if (vsx != 0.0f || vsy != 0.0f) {
            const float cfgSx = std::isfinite(cfgNow.velocityScaleX) ? std::clamp(cfgNow.velocityScaleX, -4.0f, 4.0f) : 1.0f;
            const float cfgSy = std::isfinite(cfgNow.velocityScaleY) ? std::clamp(cfgNow.velocityScaleY, -4.0f, 4.0f) : 1.0f;
            camUniforms.velocityScaleX = std::clamp(vsx * cfgSx, -4.0f, 4.0f);
            camUniforms.velocityScaleY = std::clamp(vsy * cfgSy, -4.0f, 4.0f);
        }
        if (reset || prevDepthWasUninitialized) camUniforms.reservedPad |= 16u;
        std::memcpy(static_cast<char*>(m_cameraUboMapped) + uboSlot * kUboSlotStride, &camUniforms, sizeof(camUniforms));
    }

    ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    pushConstants.jitterCompensation = 0.0f;
    if (cameraNear > 0.0f || cameraFar > 0.0f) {
        const DepthRange range = SanitizeDepthRange(cfgNow.depthConvention,
                                                    cameraNear > 0.0f ? cameraNear : cfgNow.depthNear,
                                                    cameraFar);
        pushConstants.depthNear = range.zNear;
        pushConstants.depthFar = range.zFar;
    }
    const uint32_t groupCountX = (outputWidth + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (outputHeight + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;

    const int modeTag = usingDirectOut ? 3 : (fsr2Pipeline == m_temporal1xNoLdsPipeline ? 1 : (fsr2Pipeline == m_temporal1xPipeline ? 0 : 2));
    if (m_lastTemporal1xMode.exchange(modeTag, std::memory_order_relaxed) != modeTag) {
        CBR_LOG_INFO("FSR2 1x temporal pipeline selected: %s",
                     modeTag == 3 ? "NO_LDS_DIRECT (hw bilinear + zero-blit rgba16f)"
                   : modeTag == 1 ? "NO_LDS (hw bilinear + blit fallback)"
                   : modeTag == 0 ? "LDS (2D dynamic tile)"
                   : "cbr_reconstruct_1x fallback");
    }
    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, fsr2Pipeline);
    const void* const descriptorSets[] = { activeSet };
    pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, activePipeLayout, 0, 1, descriptorSets, 0, nullptr);
    pfnCmdPushConstants(vkCommandBuffer, activePipeLayout, kVkShaderStageComputeBit, 0, sizeof(pushConstants), &pushConstants);
    RecordDispatchWithGpuTimer(vkCommandBuffer, frameIndex, groupCountX, groupCountY, 0u);

    rtm.SwapHistoryBuffers();
    const uint32_t justWrittenIdx = writeIdx;
    const uint32_t otherIdx = readIdx;

    // Transfer phase: render-res prevDepth copy (when usingTemporal1x) + optional blit fallback (when !usingDirectOut).
    const bool needBlit = !usingDirectOut;
    if (needBlit || usingTemporal1x) {
        VulkanImageTransition preXfer[4]{};
        size_t pxCount = 0u;
        uint32_t pxSrcStage = kVkPipelineStageComputeShaderBit;
        if (needBlit) {
            preXfer[pxCount++] = { res.historyColor[justWrittenIdx].image, kVkImageLayoutGeneral, kVkImageLayoutTransferSrcOptimal,
                                   kVkAccessShaderWriteBit, kVkAccessTransferReadBit, res.historyColor[justWrittenIdx].aspectMask };
            preXfer[pxCount++] = { outputImage, outputLayout, kVkImageLayoutTransferDstOptimal,
                                   srcOutAccess, kVkAccessTransferWriteBit, kVkImageAspectColorBit };
            pxSrcStage |= srcOutStage;
        }
        if (usingTemporal1x) {
            preXfer[pxCount++] = { depthImage, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferSrcOptimal,
                                   kVkAccessShaderReadBit, kVkAccessTransferReadBit, depthBarrierAspect };
            preXfer[pxCount++] = { m_fsr2PrevDepth.image, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutTransferDstOptimal,
                                   kVkAccessShaderReadBit, kVkAccessTransferWriteBit, m_fsr2PrevDepth.barrierAspect };
        }
        TransitionImageBarriers(vkCommandBuffer, pxSrcStage, kVkPipelineStageTransferBit, preXfer, pxCount);

        if (needBlit) {
            MinimalVkImageBlit outBlit{};
            outBlit.srcSubresource = { res.historyColor[justWrittenIdx].aspectMask, 0u, 0u, 1u };
            outBlit.srcOffsets[1] = { static_cast<int32_t>(outputWidth), static_cast<int32_t>(outputHeight), 1 };
            outBlit.dstSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
            outBlit.dstOffsets[1] = { static_cast<int32_t>(outputWidth), static_cast<int32_t>(outputHeight), 1 };
            pfnCmdBlitImage(vkCommandBuffer,
                            res.historyColor[justWrittenIdx].image, kVkImageLayoutTransferSrcOptimal,
                            outputImage, kVkImageLayoutTransferDstOptimal,
                            1u, &outBlit, 0u /* VK_FILTER_NEAREST */);
        }
        if (usingTemporal1x) {
            MinimalVkImageCopy dCopy{};
            dCopy.srcSubresource = { 2u /* DEPTH_BIT */, 0u, 0u, 1u };
            dCopy.dstSubresource = { 2u /* DEPTH_BIT */, 0u, 0u, 1u };
            dCopy.extent = { renderWidth, renderHeight, 1u };
            pfnCmdCopyImage(vkCommandBuffer,
                            depthImage, kVkImageLayoutTransferSrcOptimal,
                            m_fsr2PrevDepth.image, kVkImageLayoutTransferDstOptimal,
                            1u, &dCopy);
            m_fsr2PrevDepth.initialized = true;
        }
    }

    VulkanImageTransition post[12]{};
    size_t postCount = 0u;
    uint32_t postDstStage = kVkPipelineStageComputeShaderBit;
    const uint32_t outFinalLayout = outputLayout != 0u ? outputLayout : kVkImageLayoutGeneral;
    const uint32_t outDstAccess = outputLayout != 0u ? srcOutAccess : kVkAccessShaderWriteBit;
    if (colorLayout != 0u) {
        post[postCount++] = { colorImage, kVkImageLayoutShaderReadOnlyOptimal, colorLayout, kVkAccessShaderReadBit, srcColorAccess, kVkImageAspectColorBit };
        postDstStage |= srcColorStage;
    }
    if (depthLayout != 0u) {
        post[postCount++] = { depthImage, usingTemporal1x ? kVkImageLayoutTransferSrcOptimal : kVkImageLayoutShaderReadOnlyOptimal,
                              depthLayout, usingTemporal1x ? kVkAccessTransferReadBit : kVkAccessShaderReadBit, srcDepthAccess, depthBarrierAspect };
        postDstStage |= srcDepthStage;
    }
    if (velocityLayout != 0u) {
        post[postCount++] = { velocityImage, kVkImageLayoutShaderReadOnlyOptimal, velocityLayout, kVkAccessShaderReadBit, srcVelAccess, kVkImageAspectColorBit };
        postDstStage |= srcVelStage;
    }
    if (useReactive && reactiveLayout != kVkImageLayoutShaderReadOnlyOptimal) {
        post[postCount++] = { reactiveImage, kVkImageLayoutShaderReadOnlyOptimal, reactiveLayout, kVkAccessShaderReadBit, srcReactAccess, kVkImageAspectColorBit };
        postDstStage |= srcReactStage;
    }
    if (transDistinct && transCompLayout != kVkImageLayoutShaderReadOnlyOptimal) {
        post[postCount++] = { transCompImage, kVkImageLayoutShaderReadOnlyOptimal, transCompLayout, kVkAccessShaderReadBit, srcTransAccess, kVkImageAspectColorBit };
        postDstStage |= srcTransStage;
    }
    post[postCount++] = { outputImage,
                          needBlit ? kVkImageLayoutTransferDstOptimal : kVkImageLayoutGeneral,
                          outFinalLayout,
                          needBlit ? kVkAccessTransferWriteBit : kVkAccessShaderWriteBit,
                          outDstAccess, kVkImageAspectColorBit };
    if (outputLayout != 0u) postDstStage |= srcOutStage;
    post[postCount++] = { res.historyColor[justWrittenIdx].image,
                          needBlit ? kVkImageLayoutTransferSrcOptimal : kVkImageLayoutGeneral,
                          kVkImageLayoutShaderReadOnlyOptimal,
                          needBlit ? kVkAccessTransferReadBit : kVkAccessShaderWriteBit,
                          kVkAccessShaderReadBit, res.historyColor[justWrittenIdx].aspectMask };
    post[postCount++] = { res.historyColor[otherIdx].image, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutGeneral,
                          0u, kVkAccessShaderWriteBit, res.historyColor[otherIdx].aspectMask };
    if (usingTemporal1x) {
        post[postCount++] = { m_fsr2PrevDepth.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
                              kVkAccessTransferWriteBit, kVkAccessShaderReadBit, m_fsr2PrevDepth.barrierAspect };
    } else {
        post[postCount++] = { res.historyDepth[justWrittenIdx].image, kVkImageLayoutGeneral, kVkImageLayoutShaderReadOnlyOptimal,
                              kVkAccessShaderWriteBit, kVkAccessShaderReadBit, res.historyDepth[justWrittenIdx].aspectMask };
        post[postCount++] = { res.historyDepth[otherIdx].image, kVkImageLayoutShaderReadOnlyOptimal, kVkImageLayoutGeneral,
                              0u, kVkAccessShaderWriteBit, res.historyDepth[otherIdx].aspectMask };
    }
    TransitionImageBarriers(vkCommandBuffer,
                            kVkPipelineStageTransferBit | kVkPipelineStageComputeShaderBit,
                            postDstStage,
                            post, postCount);
    m_lastFsr2Active.store(true, std::memory_order_relaxed);
    m_lastZeroCopyActive.store(true, std::memory_order_relaxed);
    m_lastFsr2RenderWidth.store(renderWidth, std::memory_order_relaxed);
    m_lastFsr2RenderHeight.store(renderHeight, std::memory_order_relaxed);
    return true;
}

bool ReconstructionPass::ExecuteNativeQuarter2xCbrComposite(void* vkCommandBuffer, uint32_t frameIndex,
                                                             void* gameColorImage, uint32_t colorAspect,
                                                             uint32_t colorLayout,
                                                             void* gameDepthImage, uint32_t depthAspect,
                                                             uint32_t depthLayout,
                                                             void* gameVelocityImage, uint32_t velocityAspect,
                                                             uint32_t velocityLayout,
                                                             void* swapchainImage, uint32_t swapchainInitialLayout,
                                                             bool hasGuide, bool encodeSrgb,
                                                             bool velocityNeedsResolve, bool velocityNeedsBlit,
                                                             uint32_t gameDepthBarrierAspect,
                                                             uint32_t gameColorFormat,
                                                             uint32_t gameDepthFormat,
                                                             bool allowZeroCopy,
                                                             uint32_t gameVelocityFormat,
                                                             bool allowZeroCopyVelocity) {
    if (!m_initialized.load() || !vkCommandBuffer || !m_pipeline || !m_presentPipeline || !m_pipelineLayout ||
        !m_descriptorsBound.load(std::memory_order_acquire) ||
        !m_presentDescriptorsBound.load(std::memory_order_acquire) ||
        !RenderTargetManager::Get().AreVulkanResourcesCreated() ||
        !gameColorImage || !gameDepthImage || !swapchainImage) {
        return false;
    }
    // C-02: before ANY barrier/copy is recorded, so a busy slot fails open cleanly.
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) return false;

    EnsureInitialLayoutsTransitioned(vkCommandBuffer);

    const auto& res = RenderTargetManager::Get().GetVulkanResources();
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (!res.quarterColor.image || !res.quarterDepth.image || !res.velocity.image || !res.presentOut.image ||
        !m_presentDescriptorSets[0][0] || dims.msaaSamples < 2u || // MSAA guided path (incl. 4x fallback; sample mismatches vs game fail open below)
        dims.quarterWidth == 0u || dims.quarterHeight == 0u || dims.fullWidth == 0u || dims.fullHeight == 0u) {
        return false;
    }
    if (hasGuide && !res.swapchainGuide.image) {
        hasGuide = false;
    }

    auto pfnCmdCopyImage = m_pfnCmdCopyImage;
    auto pfnCmdResolveImage = m_pfnCmdResolveImage;
    auto pfnCmdBlitImage = m_pfnCmdBlitImage;
    auto pfnCmdClearColorImage = m_pfnCmdClearColorImage;
    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdPushConstants = m_pfnCmdPushConstants;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    if (!pfnCmdCopyImage || !pfnCmdBlitImage ||
        (gameVelocityImage && velocityNeedsResolve && !pfnCmdResolveImage) ||
        !pfnCmdBindPipeline ||
        !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            if (!pfnCmdCopyImage) pfnCmdCopyImage = reinterpret_cast<PFN_CmdCopyImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdCopyImage"));
            if (!pfnCmdResolveImage) pfnCmdResolveImage = reinterpret_cast<PFN_CmdResolveImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdResolveImage"));
            if (!pfnCmdBlitImage) pfnCmdBlitImage = reinterpret_cast<PFN_CmdBlitImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBlitImage"));
            if (!pfnCmdClearColorImage) pfnCmdClearColorImage = reinterpret_cast<PFN_CmdClearColorImage>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdClearColorImage"));
            if (!pfnCmdBindPipeline) pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindPipeline"));
            if (!pfnCmdBindDescriptorSets) pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindDescriptorSets"));
            if (!pfnCmdPushConstants) pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPushConstants"));
            if (!pfnCmdDispatch) pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdDispatch"));
            m_pfnCmdCopyImage = pfnCmdCopyImage;
            m_pfnCmdResolveImage = pfnCmdResolveImage;
            m_pfnCmdBlitImage = pfnCmdBlitImage;
            m_pfnCmdClearColorImage = pfnCmdClearColorImage;
            m_pfnCmdBindPipeline = pfnCmdBindPipeline;
            m_pfnCmdBindDescriptorSets = pfnCmdBindDescriptorSets;
            m_pfnCmdPushConstants = pfnCmdPushConstants;
            m_pfnCmdDispatch = pfnCmdDispatch;
        }
    }
    if (!m_presentPipeline || !pfnCmdCopyImage || !pfnCmdBlitImage || !pfnCmdBindPipeline ||
        !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        return false;
    }
    if (gameVelocityImage && velocityNeedsResolve && !pfnCmdResolveImage) {
        gameVelocityImage = nullptr;
    }

    const uint32_t gameDepthBarrier = (gameDepthBarrierAspect != 0u)
        ? gameDepthBarrierAspect
        : RenderTargetManager::GetBarrierDepthAspect(res.quarterDepth.format, depthAspect);
    const uint32_t qDepthBarrier = (res.quarterDepth.barrierAspectMask != 0u)
        ? res.quarterDepth.barrierAspectMask
        : res.quarterDepth.aspectMask;

    void* zcColorView = nullptr;
    void* zcDepthView = nullptr;
    void* zcVelocityView = nullptr;
    bool zeroCopyActive = false;
    bool zeroCopyVelActive = false;
    if (allowZeroCopy && gameColorFormat != 0u && gameDepthFormat != 0u &&
        colorLayout != 0u && depthLayout != 0u) {
        zcColorView = GetOrCreateCachedVulkanImageView(gameColorImage, gameColorFormat, kVkImageAspectColorBit);
        zcDepthView = GetOrCreateCachedVulkanImageView(gameDepthImage, gameDepthFormat, 2u /* VK_IMAGE_ASPECT_DEPTH_BIT */);
        zeroCopyActive = (zcColorView != nullptr && zcDepthView != nullptr);
    }
    if (allowZeroCopyVelocity && gameVelocityImage && gameVelocityFormat != 0u && velocityLayout != 0u) {
        zcVelocityView = GetOrCreateCachedVulkanImageView(gameVelocityImage, gameVelocityFormat, velocityAspect);
        zeroCopyVelActive = (zcVelocityView != nullptr);
    }

    // Batched Barrier #1: Capture transfer inputs (zero-copy skips 2x MSAA color/depth/velocity copies completely)
    const uint32_t qColorOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.quarterColor.image);
    const uint32_t qDepthOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.quarterDepth.image);
    const uint32_t velOld    = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.velocity.image);
    const uint32_t guideOld  = hasGuide ? RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.swapchainGuide.image) : 0u;
    VulkanImageTransition preXfer[8]{};
    size_t preXferCount = 0u;
    if (!zeroCopyActive) {
        preXfer[preXferCount++] = {
            gameColorImage, colorLayout, kVkImageLayoutTransferSrcOptimal,
            kVkAccessColorAttachmentWriteBit | kVkAccessShaderReadBit, kVkAccessTransferReadBit, colorAspect
        };
        preXfer[preXferCount++] = {
            res.quarterColor.image, qColorOld, kVkImageLayoutTransferDstOptimal,
            0u, kVkAccessTransferWriteBit, res.quarterColor.aspectMask
        };
        preXfer[preXferCount++] = {
            gameDepthImage, depthLayout, kVkImageLayoutTransferSrcOptimal,
            kVkAccessDepthStencilReadWriteBits | kVkAccessShaderReadBit, kVkAccessTransferReadBit, gameDepthBarrier
        };
        preXfer[preXferCount++] = {
            res.quarterDepth.image, qDepthOld, kVkImageLayoutTransferDstOptimal,
            0u, kVkAccessTransferWriteBit, qDepthBarrier
        };
    }
    if (!zeroCopyVelActive) {
        if (gameVelocityImage) {
            preXfer[preXferCount++] = {
                gameVelocityImage, velocityLayout, kVkImageLayoutTransferSrcOptimal,
                kVkAccessColorAttachmentWriteBit | kVkAccessShaderReadBit, kVkAccessTransferReadBit, velocityAspect
            };
        }
        if (gameVelocityImage || pfnCmdClearColorImage) {
            preXfer[preXferCount++] = {
                res.velocity.image, velOld, kVkImageLayoutTransferDstOptimal,
                0u, kVkAccessTransferWriteBit, res.velocity.aspectMask
            };
        }
    }
    if (hasGuide) {
        preXfer[preXferCount++] = {
            swapchainImage, swapchainInitialLayout, kVkImageLayoutTransferSrcOptimal,
            kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit, kVkAccessTransferReadBit, kVkImageAspectColorBit
        };
        preXfer[preXferCount++] = {
            res.swapchainGuide.image, guideOld, kVkImageLayoutTransferDstOptimal,
            0u, kVkAccessTransferWriteBit, res.swapchainGuide.aspectMask
        };
    }
    if (preXferCount > 0u) {
        const uint32_t preXferSrcStages = zeroCopyActive
            ? ((((!zeroCopyVelActive && (gameVelocityImage || pfnCmdClearColorImage)) || hasGuide) ? kVkPipelineStageComputeShaderBit : 0u) |
               (gameVelocityImage ? (kVkPipelineStageColorAttachmentOutputBit | kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit) : 0u) |
               (hasGuide ? kVkPipelineStageColorAttachmentOutputBit : 0u))
            : (kVkPipelineStageColorAttachmentOutputBit | kVkPipelineStageDepthStencilTestsBits |
               kVkPipelineStageFragmentShaderBit | kVkPipelineStageComputeShaderBit);
        TransitionImageBarriers(
            vkCommandBuffer,
            preXferSrcStages ? preXferSrcStages : kVkPipelineStageTopOfPipeBit,
            kVkPipelineStageTransferBit,
            preXfer, preXferCount);
    }

    if (!zeroCopyActive) {
        // 1. Copy 2x MSAA quarter color
        MinimalVkImageCopy cRegion{};
        cRegion.srcSubresource = { colorAspect, 0u, 0u, 1u };
        cRegion.dstSubresource = { res.quarterColor.aspectMask, 0u, 0u, 1u };
        cRegion.extent = { dims.quarterWidth, dims.quarterHeight, 1u };
        pfnCmdCopyImage(vkCommandBuffer,
                        gameColorImage, kVkImageLayoutTransferSrcOptimal,
                        res.quarterColor.image, kVkImageLayoutTransferDstOptimal,
                        1u, &cRegion);

        // 2. Copy 2x MSAA quarter depth
        const uint32_t srcDepthCopyAspect = (depthAspect & 2u) ? 2u : depthAspect;
        const uint32_t dstDepthCopyAspect = (res.quarterDepth.aspectMask & 2u) ? 2u : res.quarterDepth.aspectMask;
        MinimalVkImageCopy dRegion{};
        dRegion.srcSubresource = { srcDepthCopyAspect, 0u, 0u, 1u };
        dRegion.dstSubresource = { dstDepthCopyAspect, 0u, 0u, 1u };
        dRegion.extent = { dims.quarterWidth, dims.quarterHeight, 1u };
        pfnCmdCopyImage(vkCommandBuffer,
                        gameDepthImage, kVkImageLayoutTransferSrcOptimal,
                        res.quarterDepth.image, kVkImageLayoutTransferDstOptimal,
                        1u, &dRegion);
    }

    // 3. Zero-copy 2x velocity binds directly; otherwise resolve/blit/copy into res.velocity,
    //    clearing to zero only when the source format cannot be converted safely (H-07).
    if (!zeroCopyVelActive) {
        bool velHandled = false;
        if (gameVelocityImage && velocityNeedsResolve && pfnCmdResolveImage && res.velocity.samples == 1u) {
            MinimalVkImageResolve vResolve{};
            vResolve.srcSubresource = { velocityAspect, 0u, 0u, 1u };
            vResolve.dstSubresource = { res.velocity.aspectMask, 0u, 0u, 1u };
            vResolve.extent = { dims.quarterWidth, dims.quarterHeight, 1u };
            pfnCmdResolveImage(vkCommandBuffer,
                               gameVelocityImage, kVkImageLayoutTransferSrcOptimal,
                               res.velocity.image, kVkImageLayoutTransferDstOptimal,
                               1u, &vResolve);
            velHandled = true;
        } else if (gameVelocityImage && velocityNeedsBlit && pfnCmdBlitImage && res.velocity.samples == 1u) {
            MinimalVkImageBlit vBlit{};
            vBlit.srcSubresource = { velocityAspect, 0u, 0u, 1u };
            vBlit.srcOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
            vBlit.dstSubresource = { res.velocity.aspectMask, 0u, 0u, 1u };
            vBlit.dstOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
            pfnCmdBlitImage(vkCommandBuffer,
                            gameVelocityImage, kVkImageLayoutTransferSrcOptimal,
                            res.velocity.image, kVkImageLayoutTransferDstOptimal,
                            1u, &vBlit, kVkFilterLinear);
            velHandled = true;
        }
        if (!velHandled && gameVelocityImage && !velocityNeedsBlit && !allowZeroCopyVelocity) {
            MinimalVkImageCopy vRegion{};
            vRegion.srcSubresource = { velocityAspect, 0u, 0u, 1u };
            vRegion.dstSubresource = { res.velocity.aspectMask, 0u, 0u, 1u };
            vRegion.extent = { dims.quarterWidth, dims.quarterHeight, 1u };
            pfnCmdCopyImage(vkCommandBuffer,
                            gameVelocityImage, kVkImageLayoutTransferSrcOptimal,
                            res.velocity.image, kVkImageLayoutTransferDstOptimal,
                            1u, &vRegion);
        } else if (!velHandled && pfnCmdClearColorImage) {
            const float zeroVel[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
            MinimalVkImageSubresourceRange vRange{ res.velocity.aspectMask, 0u, 1u, 0u, 1u };
            pfnCmdClearColorImage(vkCommandBuffer, res.velocity.image, kVkImageLayoutTransferDstOptimal,
                                  zeroVel, 1u, &vRange);
        }
    }

    // 4. Downsample swapchain SDR color guide (if readable)
    if (hasGuide) {
        MinimalVkImageBlit gBlit{};
        gBlit.srcSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
        gBlit.srcOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
        gBlit.dstSubresource = { res.swapchainGuide.aspectMask, 0u, 0u, 1u };
        gBlit.dstOffsets[1] = { static_cast<int32_t>(dims.quarterWidth), static_cast<int32_t>(dims.quarterHeight), 1 };
        pfnCmdBlitImage(vkCommandBuffer,
                        swapchainImage, kVkImageLayoutTransferSrcOptimal,
                        res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal,
                        1u, &gBlit, kVkFilterLinear);
    }

    // Batched Barrier #2:
    //   - Fallback: post-transfer -> compute read + restore game color/depth + swapchain -> TRANSFER_DST
    //   - Zero-Copy: transition game color/depth -> SHADER_READ_ONLY_OPTIMAL + velocity/guide/swapchain
    uint32_t restoreColorStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t restoreColorAccess = kVkAccessColorAttachmentWriteBit;
    StageAccessForLayout(colorLayout, colorAspect, restoreColorStage, restoreColorAccess);
    uint32_t restoreDepthStage = kVkPipelineStageDepthStencilTestsBits;
    uint32_t restoreDepthAccess = kVkAccessDepthStencilReadWriteBits;
    StageAccessForLayout(depthLayout, gameDepthBarrier, restoreDepthStage, restoreDepthAccess);
    const uint32_t presOutOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.presentOut.image);

    VulkanImageTransition postXfer[8]{};
    size_t postXferCount = 0u;
    if (zeroCopyActive) {
        postXfer[postXferCount++] = {
            gameColorImage, colorLayout, kVkImageLayoutShaderReadOnlyOptimal,
            restoreColorAccess, kVkAccessShaderReadBit, colorAspect
        };
        postXfer[postXferCount++] = {
            gameDepthImage, depthLayout, kVkImageLayoutShaderReadOnlyOptimal,
            restoreDepthAccess, kVkAccessShaderReadBit, gameDepthBarrier
        };
    } else {
        postXfer[postXferCount++] = {
            gameColorImage, kVkImageLayoutTransferSrcOptimal, colorLayout,
            kVkAccessTransferReadBit, restoreColorAccess, colorAspect
        };
        postXfer[postXferCount++] = {
            res.quarterColor.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.quarterColor.aspectMask
        };
        postXfer[postXferCount++] = {
            gameDepthImage, kVkImageLayoutTransferSrcOptimal, depthLayout,
            kVkAccessTransferReadBit, restoreDepthAccess, gameDepthBarrier
        };
        postXfer[postXferCount++] = {
            res.quarterDepth.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, qDepthBarrier
        };
    }
    uint32_t restoreVelStage = 0u;
    uint32_t restoreVelAccess = kVkAccessColorAttachmentWriteBit;
    if (gameVelocityImage) {
        restoreVelStage = kVkPipelineStageColorAttachmentOutputBit;
        StageAccessForLayout(velocityLayout, velocityAspect, restoreVelStage, restoreVelAccess);
        if (zeroCopyVelActive) {
            postXfer[postXferCount++] = {
                gameVelocityImage, velocityLayout, kVkImageLayoutShaderReadOnlyOptimal,
                restoreVelAccess, kVkAccessShaderReadBit, velocityAspect
            };
        } else if (!velocityNeedsResolve && !velocityNeedsBlit) {
            postXfer[postXferCount++] = {
                gameVelocityImage, kVkImageLayoutTransferSrcOptimal, velocityLayout,
                kVkAccessTransferReadBit, restoreVelAccess, velocityAspect
            };
        } else {
            postXfer[postXferCount++] = {
                gameVelocityImage, kVkImageLayoutTransferSrcOptimal, velocityLayout,
                kVkAccessTransferReadBit, restoreVelAccess, velocityAspect
            };
        }
    }
    if (!zeroCopyVelActive && (gameVelocityImage || pfnCmdClearColorImage)) {
        postXfer[postXferCount++] = {
            res.velocity.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.velocity.aspectMask
        };
    }
    if (hasGuide) {
        postXfer[postXferCount++] = {
            swapchainImage, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutTransferDstOptimal,
            kVkAccessTransferReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit
        };
        postXfer[postXferCount++] = {
            res.swapchainGuide.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutShaderReadOnlyOptimal,
            kVkAccessTransferWriteBit, kVkAccessShaderReadBit, res.swapchainGuide.aspectMask
        };
    } else {
        postXfer[postXferCount++] = {
            swapchainImage, swapchainInitialLayout, kVkImageLayoutTransferDstOptimal,
            kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit
        };
    }
    const uint32_t postXferSrcStage = zeroCopyActive
        ? ((((!zeroCopyVelActive && (gameVelocityImage || pfnCmdClearColorImage)) || hasGuide) ? kVkPipelineStageTransferBit : 0u) |
           (hasGuide ? 0u : kVkPipelineStageColorAttachmentOutputBit) |
           (zeroCopyVelActive ? restoreVelStage : 0u) |
           restoreColorStage | restoreDepthStage)
        : (kVkPipelineStageTransferBit | (hasGuide ? 0u : kVkPipelineStageColorAttachmentOutputBit) |
           (zeroCopyVelActive ? restoreVelStage : 0u));
    const uint32_t postXferDstStage = zeroCopyActive
        ? (kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit | (zeroCopyVelActive ? 0u : restoreVelStage))
        : (kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit | restoreColorStage | restoreDepthStage |
           (zeroCopyVelActive ? 0u : restoreVelStage));
    TransitionImageBarriers(
        vkCommandBuffer,
        postXferSrcStage ? postXferSrcStage : kVkPipelineStageTopOfPipeBit,
        postXferDstStage,
        postXfer, postXferCount);

    if (presOutOld != kVkImageLayoutGeneral) {
        const VulkanImageTransition presPre{
            res.presentOut.image, presOutOld, kVkImageLayoutGeneral,
            0u, kVkAccessShaderWriteBit, res.presentOut.aspectMask
        };
        TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageTopOfPipeBit, kVkPipelineStageComputeShaderBit, &presPre, 1u);
    }

    // Stage 1: True 2-frame Sony Checkerboard Temporal Resolve (960x540 2x MSAA -> 1920x1080 historyColor[writeIdx])
    // Suppress Stage-1 RCAS so u_HistoryColor preserves raw reconstructed HDR for temporal feedback and Stage 2.
    if (!DispatchVulkanInternal(vkCommandBuffer, frameIndex, true /* suppressRcas */,
                                zeroCopyActive ? zcColorView : nullptr,
                                zeroCopyActive ? zcDepthView : nullptr,
                                zeroCopyVelActive ? zcVelocityView : nullptr)) {
        {
            // H-05: full restore — swapchain was moved to TRANSFER_DST by Barrier #2 in
            // BOTH guide and no-guide paths and must return to its initial layout before
            // the game presents; mod intermediates return to their pre-composite layouts.
            VulkanImageTransition errRestore[9]{};
            size_t errCount = 0u;
            uint32_t errDstStage = kVkPipelineStageComputeShaderBit;
            auto addRestore = [&](void* img, uint32_t oldL, uint32_t newL, uint32_t srcAcc, uint32_t dstAcc, uint32_t aspect, uint32_t dstStage) {
                if (!img || oldL == newL) return;
                errRestore[errCount++] = { img, oldL, newL, srcAcc, dstAcc, aspect };
                errDstStage |= dstStage;
            };
            constexpr uint32_t kSR = kVkImageLayoutShaderReadOnlyOptimal;
            if (zeroCopyActive) {
                addRestore(gameColorImage, kSR, colorLayout, kVkAccessShaderReadBit, restoreColorAccess, colorAspect, restoreColorStage);
                addRestore(gameDepthImage, kSR, depthLayout, kVkAccessShaderReadBit, restoreDepthAccess, gameDepthBarrier, restoreDepthStage);
            } else {
                addRestore(res.quarterColor.image, kSR, qColorOld, kVkAccessTransferWriteBit | kVkAccessShaderReadBit,
                           kVkAccessTransferWriteBit, res.quarterColor.aspectMask, kVkPipelineStageTransferBit);
                addRestore(res.quarterDepth.image, kSR, qDepthOld, kVkAccessTransferWriteBit | kVkAccessShaderReadBit,
                           kVkAccessTransferWriteBit, qDepthBarrier, kVkPipelineStageTransferBit);
            }
            if (zeroCopyVelActive) {
                addRestore(gameVelocityImage, kSR, velocityLayout, kVkAccessShaderReadBit, restoreVelAccess, velocityAspect, restoreVelStage);
            } else if (gameVelocityImage || pfnCmdClearColorImage) {
                addRestore(res.velocity.image, kSR, velOld, kVkAccessTransferWriteBit | kVkAccessShaderReadBit,
                           kVkAccessTransferWriteBit, res.velocity.aspectMask, kVkPipelineStageTransferBit);
            }
            if (hasGuide) {
                addRestore(res.swapchainGuide.image, kSR, guideOld, kVkAccessTransferWriteBit | kVkAccessShaderReadBit,
                           kVkAccessTransferWriteBit, res.swapchainGuide.aspectMask, kVkPipelineStageTransferBit);
            }
            if (presOutOld != kVkImageLayoutGeneral) {
                addRestore(res.presentOut.image, kVkImageLayoutGeneral, presOutOld, 0u,
                           kVkAccessShaderWriteBit, res.presentOut.aspectMask, kVkPipelineStageComputeShaderBit);
            }
            {
                uint32_t restoreSwpStage = kVkPipelineStageColorAttachmentOutputBit;
                uint32_t restoreSwpAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
                StageAccessForLayout(swapchainInitialLayout, kVkImageAspectColorBit, restoreSwpStage, restoreSwpAccess);
                addRestore(swapchainImage, kVkImageLayoutTransferDstOptimal, swapchainInitialLayout,
                           kVkAccessTransferWriteBit, restoreSwpAccess, kVkImageAspectColorBit, restoreSwpStage);
            }
            TransitionImageBarriers(vkCommandBuffer,
                                    kVkPipelineStageTransferBit | kVkPipelineStageComputeShaderBit,
                                    errDstStage, errRestore, errCount);
        }
        return false;
    }
    RenderTargetManager::Get().SwapHistoryBuffers();
    const uint32_t justWrittenIdx = RenderTargetManager::Get().GetCurrentHistoryIndex() & 1u;
    const uint32_t otherIdx = 1u - justWrittenIdx;

    // Stage 1 -> Stage 2 barrier: flush Stage 1 storage writes + restore zero-copy game color/depth back to original layouts
    const uint32_t hColOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyColor[justWrittenIdx].image);
    const uint32_t hDepOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyDepth[justWrittenIdx].image);
    const uint32_t oDepOld = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.historyDepth[otherIdx].image);
    VulkanImageTransition midStage[6]{};
    size_t midCount = 0u;
    if (hColOld != kVkImageLayoutShaderReadOnlyOptimal) {
        midStage[midCount++] = {
            res.historyColor[justWrittenIdx].image, hColOld, kVkImageLayoutShaderReadOnlyOptimal,
            (hColOld == kVkImageLayoutGeneral) ? kVkAccessShaderWriteBit : 0u,
            kVkAccessShaderReadBit, res.historyColor[justWrittenIdx].aspectMask
        };
    }
    if (hDepOld != kVkImageLayoutShaderReadOnlyOptimal) {
        midStage[midCount++] = {
            res.historyDepth[justWrittenIdx].image, hDepOld, kVkImageLayoutShaderReadOnlyOptimal,
            (hDepOld == kVkImageLayoutGeneral) ? kVkAccessShaderWriteBit : 0u,
            kVkAccessShaderReadBit, res.historyDepth[justWrittenIdx].aspectMask
        };
    }
    midStage[midCount++] = {
        res.historyDepth[otherIdx].image, oDepOld, kVkImageLayoutGeneral,
        0u, kVkAccessShaderWriteBit, res.historyDepth[otherIdx].aspectMask
    };
    uint32_t midDstStage = kVkPipelineStageComputeShaderBit;
    if (zeroCopyActive) {
        midStage[midCount++] = {
            gameColorImage, kVkImageLayoutShaderReadOnlyOptimal, colorLayout,
            kVkAccessShaderReadBit, restoreColorAccess, colorAspect
        };
        midStage[midCount++] = {
            gameDepthImage, kVkImageLayoutShaderReadOnlyOptimal, depthLayout,
            kVkAccessShaderReadBit, restoreDepthAccess, gameDepthBarrier
        };
        midDstStage |= restoreColorStage | restoreDepthStage;
    }
    if (zeroCopyVelActive) {
        midStage[midCount++] = {
            gameVelocityImage, kVkImageLayoutShaderReadOnlyOptimal, velocityLayout,
            kVkAccessShaderReadBit, restoreVelAccess, velocityAspect
        };
        midDstStage |= restoreVelStage;
    }
    TransitionImageBarriers(vkCommandBuffer,
                            kVkPipelineStageComputeShaderBit,
                            midDstStage,
                            midStage, midCount);

    m_lastFsr2Active.store(false, std::memory_order_relaxed);
    m_lastFsr2RenderWidth.store(0u, std::memory_order_relaxed);
    m_lastFsr2RenderHeight.store(0u, std::memory_order_relaxed);
    m_lastZeroCopyActive.store(zeroCopyActive, std::memory_order_relaxed);
    // Stage 2: Guided Present Composite (bind 1920x1080 Sony CBR history + graded guide -> presentOut)
    const uint32_t uboSlot = frameIndex % kMaxInFlightFrames;
    void* presentUboBase = m_presentCameraUboMapped;
    if (presentUboBase) {
        CBRCameraUniforms camUniforms = BuildCameraUniforms(false);
        camUniforms.reservedPad = 1u | (hasGuide ? 2u : 0u) | (encodeSrgb ? 4u : 0u) | 8u /* hasCbrHistory */;
        std::memcpy(static_cast<char*>(presentUboBase) + uboSlot * kUboSlotStride, &camUniforms, sizeof(camUniforms));
    }

    const ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    const uint32_t groupCountX = (dims.fullWidth + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (dims.fullHeight + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;

    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, m_presentPipeline);
    void* activePresentSet = m_presentDescriptorSets[justWrittenIdx][uboSlot] ? m_presentDescriptorSets[justWrittenIdx][uboSlot] : m_presentDescriptorSets[justWrittenIdx][0];
    const void* const descriptorSets[] = { activePresentSet };
    pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, m_pipelineLayout, 0, 1, descriptorSets, 0, nullptr);
    pfnCmdPushConstants(vkCommandBuffer, m_pipelineLayout, kVkShaderStageComputeBit, 0, sizeof(pushConstants), &pushConstants);
    RecordDispatchWithGpuTimer(vkCommandBuffer, frameIndex, groupCountX, groupCountY, 1u);

    if (IsHudReady() && m_hudProvider.load(std::memory_order_acquire) != nullptr) {
        const VulkanImageTransition hudPre{
            res.presentOut.image, kVkImageLayoutGeneral, kVkImageLayoutGeneral,
            kVkAccessShaderWriteBit, kVkAccessShaderReadBit | kVkAccessShaderWriteBit, res.presentOut.aspectMask
        };
        TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageComputeShaderBit, kVkPipelineStageComputeShaderBit, &hudPre, 1u);
        RecordHudOverlayOnPresentOut(vkCommandBuffer, frameIndex, !encodeSrgb);
    }

    // Barrier #3: presentOut GENERAL -> TRANSFER_SRC_OPTIMAL
    const VulkanImageTransition preFinalBlit{
        res.presentOut.image, kVkImageLayoutGeneral, kVkImageLayoutTransferSrcOptimal,
        kVkAccessShaderWriteBit, kVkAccessTransferReadBit, res.presentOut.aspectMask
    };
    TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageComputeShaderBit, kVkPipelineStageTransferBit, &preFinalBlit, 1u);

    // Final Blit: presentOut -> swapchainImage (exact 1080p, FILTER_NEAREST)
    MinimalVkImageBlit finalBlit{};
    finalBlit.srcSubresource = { res.presentOut.aspectMask, 0u, 0u, 1u };
    finalBlit.srcOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
    finalBlit.dstSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
    finalBlit.dstOffsets[1] = { static_cast<int32_t>(dims.fullWidth), static_cast<int32_t>(dims.fullHeight), 1 };
    pfnCmdBlitImage(vkCommandBuffer,
                    res.presentOut.image, kVkImageLayoutTransferSrcOptimal,
                    swapchainImage, kVkImageLayoutTransferDstOptimal,
                    1u, &finalBlit, 0u /* VK_FILTER_NEAREST */);

    // Batched Barrier #4: Restore swapchainImage -> initialLayout & presentOut -> GENERAL
    uint32_t restoreSwpStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t restoreSwpAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
    StageAccessForLayout(swapchainInitialLayout, kVkImageAspectColorBit, restoreSwpStage, restoreSwpAccess);
    const VulkanImageTransition postFinal[2] = {
        { swapchainImage, kVkImageLayoutTransferDstOptimal, swapchainInitialLayout,
          kVkAccessTransferWriteBit, restoreSwpAccess, kVkImageAspectColorBit },
        { res.presentOut.image, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutGeneral,
          kVkAccessTransferReadBit, kVkAccessShaderWriteBit, res.presentOut.aspectMask }
    };
    TransitionImageBarriers(vkCommandBuffer,
                            kVkPipelineStageTransferBit,
                            restoreSwpStage | kVkPipelineStageComputeShaderBit,
                            postFinal, 2u);
    return true;
}


void ReconstructionPass::ComputeHudPanelRect(uint32_t targetWidth, uint32_t targetHeight,
                                             uint32_t& outX, uint32_t& outY,
                                             uint32_t& outW, uint32_t& outH,
                                             uint32_t& outScale) {
    constexpr uint32_t kBaseW = kHudMaxCols * 6u + 16u;  // 196 px
    constexpr uint32_t kBaseH = kHudMaxLines * 10u + 12u; // 112 px
    uint32_t scale = (targetHeight >= 1800u) ? 3u : ((targetHeight >= 900u) ? 2u : 1u);
    uint32_t margin = (targetHeight >= 1800u) ? 32u : 20u;
    if (kBaseW * scale + margin > targetWidth || kBaseH * scale + margin > targetHeight) {
        scale = 1u;
        margin = 12u;
    }
    uint32_t panelW = kBaseW * scale;
    uint32_t panelH = kBaseH * scale;
    if (panelW > targetWidth) panelW = targetWidth;
    if (panelH > targetHeight) panelH = targetHeight;
    if (targetWidth <= 128u || targetHeight <= 64u) {
        // Compact right-half placement for tiny headless test targets (e.g. 64x32)
        panelW = targetWidth / 2u;
        panelH = targetHeight;
        margin = 0u;
    }
    outScale = scale;
    outW = panelW;
    outH = panelH;
    outX = (targetWidth > panelW + margin) ? (targetWidth - margin - panelW) : (targetWidth - panelW);
    if (targetWidth <= 128u || targetHeight <= 64u) {
        outY = 0u;
    } else {
        // Place below the host top-right clock/bounty icon at 720p/1080p/1440p/4K
        const uint32_t topOffset = (std::max)(100u, targetHeight / 10u);
        outY = (topOffset + panelH <= targetHeight) ? topOffset : (targetHeight - panelH);
    }
}

bool ReconstructionPass::RecordHudOverlayOnPresentOut(void* vkCommandBuffer, uint32_t frameIndex,
                                                      bool linearTarget) {
    auto provider = m_hudProvider.load(std::memory_order_acquire);
    if (!vkCommandBuffer || !provider || !IsHudReady() ||
        !m_hudPipelineLayout || !RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        return false;
    }
    HudOverlayPayload payload{};
    if (!provider(payload) || !payload.visible || payload.lineCount == 0u) {
        return false;
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth == 0u || dims.fullHeight == 0u) {
        return false;
    }
    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdDispatch) {
        return false;
    }

    uint32_t panelX = 0u, panelY = 0u, panelW = 0u, panelH = 0u, scale = 1u;
    ComputeHudPanelRect(dims.fullWidth, dims.fullHeight, panelX, panelY, panelW, panelH, scale);
    if (panelW == 0u || panelH == 0u) {
        return false;
    }

    struct HudUniformData {
        uint32_t targetWidth;
        uint32_t targetHeight;
        uint32_t panelX;
        uint32_t panelY;
        uint32_t panelW;
        uint32_t panelH;
        uint32_t scale;
        uint32_t lineCount;
        uint32_t accentRgba;
        uint32_t cols;
        uint32_t pad0;
        uint32_t pad1;
        uint32_t chars[10][8];
    } hud{};
    static_assert(sizeof(hud) == 368, "HudUniformData std140 ABI mismatch");

    hud.targetWidth  = dims.fullWidth;
    hud.targetHeight = dims.fullHeight;
    hud.panelX       = panelX;
    hud.panelY       = panelY;
    hud.panelW       = panelW;
    hud.panelH       = panelH;
    hud.scale        = scale;
    hud.lineCount    = (std::min)(payload.lineCount, kHudMaxLines);
    hud.accentRgba   = payload.accentRgba;
    hud.cols         = kHudMaxCols;
    hud.pad0         = linearTarget ? 1u : 0u;
    for (uint32_t r = 0u; r < hud.lineCount; ++r) {
        for (uint32_t c = 0u; c < kHudMaxCols; ++c) {
            const uint8_t ch = static_cast<uint8_t>(payload.lines[r][c]);
            if (ch == 0u) break;
            hud.chars[r][c >> 2u] |= static_cast<uint32_t>(ch) << ((c & 3u) * 8u);
        }
    }

    const uint32_t slot = frameIndex % kMaxInFlightFrames;
    std::memcpy(static_cast<char*>(m_hudUboMapped) + slot * kHudUboSlotStride, &hud, sizeof(hud));

    void* activeSet = m_hudDescriptorSets[slot] ? m_hudDescriptorSets[slot] : m_hudDescriptorSets[0];
    if (!activeSet) {
        return false;
    }
    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, m_hudPipeline);
    const void* const sets[] = { activeSet };
    pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, m_hudPipelineLayout, 0u, 1u, sets, 0u, nullptr);
    const uint32_t gx = (panelW + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t gy = (panelH + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;
    pfnCmdDispatch(vkCommandBuffer, gx, gy, 1u);
    return true;
}

bool ReconstructionPass::ExecuteHudOverlayOnSwapchain(void* vkCommandBuffer, uint32_t frameIndex,
                                                      void* swapchainImage, uint32_t swapchainInitialLayout,
                                                      uint32_t swapchainWidth, uint32_t swapchainHeight,
                                                      bool linearTarget) {
    auto provider = m_hudProvider.load(std::memory_order_acquire);
    if (!vkCommandBuffer || !swapchainImage || swapchainInitialLayout == 0u ||
        !provider || !IsHudReady() ||
        !RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        return false;
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth != swapchainWidth || dims.fullHeight != swapchainHeight) {
        return false;
    }
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) {
        return false;
    }
    const auto& res = RenderTargetManager::Get().GetVulkanResources();
    if (!res.presentOut.image || !m_pfnCmdBlitImage) {
        return false;
    }

    EnsureInitialLayoutsTransitioned(vkCommandBuffer);

    uint32_t panelX = 0u, panelY = 0u, panelW = 0u, panelH = 0u, scale = 1u;
    ComputeHudPanelRect(dims.fullWidth, dims.fullHeight, panelX, panelY, panelW, panelH, scale);
    if (panelW == 0u || panelH == 0u) {
        return false;
    }

    uint32_t srcSwpStage = kVkPipelineStageColorAttachmentOutputBit;
    uint32_t srcSwpAccess = kVkAccessColorAttachmentWriteBit | kVkAccessColorAttachmentReadBit;
    StageAccessForLayout(swapchainInitialLayout, kVkImageAspectColorBit, srcSwpStage, srcSwpAccess);

    // HUD must not assume presentOut is in GENERAL: use the tracked layout
    // (an interrupted prior present can leave it in TRANSFER_DST_OPTIMAL).
    const uint32_t presentOutTracked = RenderTargetManager::Get().GetVulkanImageLayoutForCmdBuffer(vkCommandBuffer, res.presentOut.image);
    const uint32_t presentOutOldLayout = (presentOutTracked != 0u) ? presentOutTracked : kVkImageLayoutGeneral;
    const uint32_t presentOutSrcAccess = (presentOutOldLayout == kVkImageLayoutGeneral)
        ? kVkAccessShaderWriteBit : kVkAccessShaderReadBit;
    const VulkanImageTransition toCopy[2] = {
        { swapchainImage, swapchainInitialLayout, kVkImageLayoutTransferSrcOptimal,
          srcSwpAccess, kVkAccessTransferReadBit, kVkImageAspectColorBit },
        { res.presentOut.image, presentOutOldLayout, kVkImageLayoutTransferDstOptimal,
          presentOutSrcAccess, kVkAccessTransferWriteBit, res.presentOut.aspectMask }
    };
    TransitionImageBarriers(vkCommandBuffer, srcSwpStage | kVkPipelineStageComputeShaderBit,
                            kVkPipelineStageTransferBit, toCopy, 2u);

    MinimalVkImageBlit region{};
    region.srcSubresource = { kVkImageAspectColorBit, 0u, 0u, 1u };
    region.srcOffsets[0]  = { static_cast<int32_t>(panelX), static_cast<int32_t>(panelY), 0 };
    region.srcOffsets[1]  = { static_cast<int32_t>(panelX + panelW), static_cast<int32_t>(panelY + panelH), 1 };
    region.dstSubresource = { res.presentOut.aspectMask, 0u, 0u, 1u };
    region.dstOffsets[0]  = { static_cast<int32_t>(panelX), static_cast<int32_t>(panelY), 0 };
    region.dstOffsets[1]  = { static_cast<int32_t>(panelX + panelW), static_cast<int32_t>(panelY + panelH), 1 };
    m_pfnCmdBlitImage(vkCommandBuffer, swapchainImage, kVkImageLayoutTransferSrcOptimal,
                      res.presentOut.image, kVkImageLayoutTransferDstOptimal, 1u, &region, 0u);

    const VulkanImageTransition toHud[1] = {
        { res.presentOut.image, kVkImageLayoutTransferDstOptimal, kVkImageLayoutGeneral,
          kVkAccessTransferWriteBit, kVkAccessShaderReadBit | kVkAccessShaderWriteBit, res.presentOut.aspectMask }
    };
    TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageTransferBit, kVkPipelineStageComputeShaderBit, toHud, 1u);

    const bool drew = RecordHudOverlayOnPresentOut(vkCommandBuffer, frameIndex, linearTarget);

    const VulkanImageTransition toBlitBack[2] = {
        { res.presentOut.image, kVkImageLayoutGeneral, kVkImageLayoutTransferSrcOptimal,
          drew ? kVkAccessShaderWriteBit : kVkAccessShaderReadBit, kVkAccessTransferReadBit, res.presentOut.aspectMask },
        { swapchainImage, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutTransferDstOptimal,
          kVkAccessTransferReadBit, kVkAccessTransferWriteBit, kVkImageAspectColorBit }
    };
    TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageComputeShaderBit | kVkPipelineStageTransferBit,
                            kVkPipelineStageTransferBit, toBlitBack, 2u);

    if (drew) {
        m_pfnCmdBlitImage(vkCommandBuffer, res.presentOut.image, kVkImageLayoutTransferSrcOptimal,
                          swapchainImage, kVkImageLayoutTransferDstOptimal, 1u, &region, 0u);
    }

    const VulkanImageTransition restore[2] = {
        { swapchainImage, kVkImageLayoutTransferDstOptimal, swapchainInitialLayout,
          kVkAccessTransferWriteBit, srcSwpAccess, kVkImageAspectColorBit },
        { res.presentOut.image, kVkImageLayoutTransferSrcOptimal, kVkImageLayoutGeneral,
          kVkAccessTransferReadBit, kVkAccessShaderWriteBit, res.presentOut.aspectMask }
    };
    TransitionImageBarriers(vkCommandBuffer, kVkPipelineStageTransferBit,
                            srcSwpStage | kVkPipelineStageComputeShaderBit, restore, 2u);
    return drew;
}

void ReconstructionPass::DispatchVulkanTonemapPresent(void* vkCommandBuffer, uint32_t frameIndex,
                                                      uint32_t justWrittenHistoryIdx,
                                                      bool hasGuide, bool encodeSrgb) {
    if (!m_initialized.load() || !vkCommandBuffer || !m_presentPipeline || !m_pipelineLayout) {
        return;
    }
    if (!m_presentDescriptorsBound.load(std::memory_order_acquire) ||
        !RenderTargetManager::Get().AreVulkanResourcesCreated()) {
        return;
    }
    if (!IsInFlightSlotRetired(frameIndex % kMaxInFlightFrames, frameIndex)) return; // C-02 fail-open

    EnsureInitialLayoutsTransitioned(vkCommandBuffer);

    const auto& res = RenderTargetManager::Get().GetVulkanResources();
    if (!res.presentOut.image || !res.swapchainGuide.image) {
        return;
    }

    auto pfnCmdBindPipeline = m_pfnCmdBindPipeline;
    auto pfnCmdBindDescriptorSets = m_pfnCmdBindDescriptorSets;
    auto pfnCmdPushConstants = m_pfnCmdPushConstants;
    auto pfnCmdDispatch = m_pfnCmdDispatch;
    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        void* vulkanModule = GetVulkanLoaderModule();
        if (vulkanModule) {
            if (!pfnCmdBindPipeline) pfnCmdBindPipeline = reinterpret_cast<PFN_CmdBindPipeline>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindPipeline"));
            if (!pfnCmdBindDescriptorSets) pfnCmdBindDescriptorSets = reinterpret_cast<PFN_CmdBindDescriptorSets>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdBindDescriptorSets"));
            if (!pfnCmdPushConstants) pfnCmdPushConstants = reinterpret_cast<PFN_CmdPushConstants>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdPushConstants"));
            if (!pfnCmdDispatch) pfnCmdDispatch = reinterpret_cast<PFN_CmdDispatch>(GetVulkanLoaderSymbol(vulkanModule, "vkCmdDispatch"));
        }
    }
    if (!pfnCmdBindPipeline || !pfnCmdBindDescriptorSets || !pfnCmdPushConstants || !pfnCmdDispatch) {
        return;
    }

    const uint32_t writtenIdx = justWrittenHistoryIdx & 1u;
    const uint32_t otherIdx = 1u - writtenIdx;
    const uint32_t uboSlot = frameIndex % kMaxInFlightFrames;
    void* activeSet = m_presentDescriptorSets[writtenIdx][uboSlot] ? m_presentDescriptorSets[writtenIdx][uboSlot] : m_presentDescriptorSets[writtenIdx][0];
    if (!activeSet) {
        return;
    }

    void* presentUboBase = m_presentCameraUboMapped;
    if (presentUboBase) {
        const bool hasCbrHistory = m_descriptorsBound.load(std::memory_order_acquire) &&
                                   (res.historyColor[writtenIdx].view != nullptr);
        CBRCameraUniforms camUniforms = BuildCameraUniforms(false);
        camUniforms.reservedPad = 1u | (hasGuide ? 2u : 0u) | (encodeSrgb ? 4u : 0u) |
                                (hasCbrHistory ? 8u : 0u);
        std::memcpy(static_cast<char*>(presentUboBase) + uboSlot * kUboSlotStride, &camUniforms, sizeof(camUniforms));
    }

    TransitionTextureForCompute(vkCommandBuffer, res.quarterColor,             kVkImageLayoutShaderReadOnlyOptimal, kVkAccessShaderReadBit);
    TransitionTextureForCompute(vkCommandBuffer, res.quarterDepth,             kVkImageLayoutShaderReadOnlyOptimal, kVkAccessShaderReadBit);
    TransitionTextureForCompute(vkCommandBuffer, res.historyColor[writtenIdx], kVkImageLayoutShaderReadOnlyOptimal, kVkAccessShaderReadBit);
    TransitionTextureForCompute(vkCommandBuffer, res.historyDepth[writtenIdx], kVkImageLayoutShaderReadOnlyOptimal, kVkAccessShaderReadBit);
    TransitionTextureForCompute(vkCommandBuffer, res.swapchainGuide,           kVkImageLayoutShaderReadOnlyOptimal, kVkAccessShaderReadBit);
    TransitionTextureForCompute(vkCommandBuffer, res.presentOut,               kVkImageLayoutGeneral,              kVkAccessShaderWriteBit);
    TransitionTextureForCompute(vkCommandBuffer, res.historyDepth[otherIdx],   kVkImageLayoutGeneral,              kVkAccessShaderWriteBit);

    const ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    const auto dims = RenderTargetManager::Get().GetDimensions();
    const uint32_t targetW = dims.fullWidth > 0 ? dims.fullWidth : 3840u;
    const uint32_t targetH = dims.fullHeight > 0 ? dims.fullHeight : 2160u;
    const uint32_t groupCountX = (targetW + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (targetH + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;

    pfnCmdBindPipeline(vkCommandBuffer, kVkPipelineBindPointCompute, m_presentPipeline);
    const void* const descriptorSets[] = { activeSet };
    pfnCmdBindDescriptorSets(vkCommandBuffer, kVkPipelineBindPointCompute, m_pipelineLayout, 0, 1, descriptorSets, 0, nullptr);
    pfnCmdPushConstants(vkCommandBuffer, m_pipelineLayout, kVkShaderStageComputeBit, 0, sizeof(pushConstants), &pushConstants);
    RecordDispatchWithGpuTimer(vkCommandBuffer, frameIndex, groupCountX, groupCountY, 1u);
}

bool ReconstructionPass::DispatchDX12Internal(void* d3d12CommandList, uint32_t frameIndex, bool temporal,
                                              void* colorResource, uint32_t colorDxgiFormat, uint32_t colorSamples,
                                              void* depthResource, uint32_t depthDxgiFormat, uint32_t depthSamples,
                                              void* velocityResource, uint32_t velocityDxgiFormat, uint32_t velocitySamples,
                                              void* reactiveResource, uint32_t reactiveDxgiFormat,
                                              void* transparencyResource, uint32_t transparencyDxgiFormat,
                                              void* copyDstResource, uint32_t copyDstDxgiFormat, uint32_t copyDstSamples, bool colorIsCopyDst,
                                              uint32_t outputWidth, uint32_t outputHeight,
                                              uint32_t renderWidth, uint32_t renderHeight,
                                              float jitterOffsetX, float jitterOffsetY,
                                              float motionVectorScaleX, float motionVectorScaleY, bool motionVectorScaleProvided,
                                              float cameraNear, float cameraFar, bool reset) {
#if defined(_WIN32)
    if (!m_initialized.load() || !d3d12CommandList || !m_d3d12Device) {
        return false;
    }
    void* rootSignature = temporal
        ? m_d3d12TemporalRootSignature.load(std::memory_order_acquire)
        : m_d3d12RootSignature;
    void* pipelineState = temporal
        ? m_d3d12TemporalPipelineState.load(std::memory_order_acquire)
        : m_d3d12PipelineState;
    auto& rtm = RenderTargetManager::Get();
    if (!rootSignature || !pipelineState || !rtm.AreDX12ResourcesCreated() ||
        !colorResource || !depthResource ||
        outputWidth == 0u || outputHeight == 0u ||
        outputWidth > kMaxTargetWidth || outputHeight > kMaxTargetHeight) {
        return false;
    }
    const auto& dx12 = rtm.GetDX12Resources();
    if (!dx12.scratchHeap || !dx12.samplerHeap || !dx12.historyColor[0].resource ||
        !dx12.historyColor[1].resource || !dx12.historyDepth[0].resource ||
        !dx12.historyDepth[1].resource || !dx12.dummyFloat.resource || !dx12.dummyFloat2.resource) {
        return false;
    }
    // Scratch slice + CBV ring reuse requires the fence slot to be retired.
    if (!IsDX12SlotRetired(frameIndex)) {
        return false;
    }
    // Never dispatch with an unbound camera CBV (zero b1): pipeline creation
    // now fails in that case, but guard here too in case of partial teardown.
    if (!m_d3d12CameraCbvGpuVa) {
        return false;
    }
    const bool polledGpuTiming = PollDX12Timestamps();

    void** devVmt = *reinterpret_cast<void***>(m_d3d12Device);
    void** cmdVmt = *reinterpret_cast<void***>(d3d12CommandList);
    if (!devVmt || !devVmt[18] || !devVmt[19] || !cmdVmt ||
        !cmdVmt[14] || !cmdVmt[16] || !cmdVmt[19] || !cmdVmt[25] || !cmdVmt[26] ||
        !cmdVmt[28] || !cmdVmt[29] || !cmdVmt[31] || !cmdVmt[35] || !cmdVmt[50]) {
        return false;
    }

    // ---- Resolve SRV formats (fail open before any barrier is recorded) ----
    const uint32_t colorSrvFmt = DxgiTypedFormatForTypeless(colorDxgiFormat);
    if (colorSrvFmt == 0u || DxgiFormatIsDepthTypeless(colorSrvFmt)) {
        return false;
    }
    uint32_t depthSrvFmt = DxgiSrvFormatForDepth(depthDxgiFormat);
    if (depthSrvFmt == 0u) {
        if (depthDxgiFormat != dxgi_format::kR32Float) {
            return false;
        }
        depthSrvFmt = dxgi_format::kR32Float;
    }
    void* velocityBindResource = nullptr;
    uint32_t velocitySrvFmt = 0;
    uint32_t velocityBindSamples = 1u; // sample count of the BOUND resource (for SRV dimension)
    bool velocityNeedsResolve = (velocityResource != nullptr && velocitySamples > 1u);
    uint32_t velocityResolveFmt = 0;
    if (velocityNeedsResolve) {
        if (!dx12.velocity.resource) {
            return false;
        }
        // ResolveSubresource requires src/dst formats to match exactly. If
        // the game's velocity format cannot resolve into our single-sample
        // target, fall back to the zero dummy (no resolve, no MSAA SRV bind)
        // instead of recording an invalid resolve.
        velocityResolveFmt = DxgiTypedFormatForTypeless(velocityDxgiFormat);
        if (velocityResolveFmt == 0u || velocityResolveFmt != dx12.velocity.format) {
            velocityNeedsResolve = false;
        }
    }
    if (velocityNeedsResolve) {
        velocitySrvFmt = DxgiTypedFormatForTypeless(dx12.velocity.format);
        if (velocitySrvFmt == 0u) return false;
        velocityBindResource = dx12.velocity.resource;
        velocityBindSamples = dx12.velocity.samples; // own resolve target is single-sample
    } else if (velocityResource != nullptr && velocitySamples <= 1u) {
        velocitySrvFmt = DxgiTypedFormatForTypeless(velocityDxgiFormat);
        if (velocitySrvFmt == 0u) return false;
        velocityBindResource = velocityResource;
        velocityBindSamples = velocitySamples;
    } else {
        velocityBindResource = dx12.dummyFloat2.resource;
        velocitySrvFmt = dxgi_format::kR16G16Float;
        velocityBindSamples = 1u;
    }
    uint32_t reactiveSrvFmt = 0;
    if (reactiveResource) {
        reactiveSrvFmt = DxgiTypedFormatForTypeless(reactiveDxgiFormat);
        if (reactiveSrvFmt == 0u) return false;
    }
    uint32_t transparencySrvFmt = 0;
    if (transparencyResource) {
        transparencySrvFmt = DxgiTypedFormatForTypeless(transparencyDxgiFormat);
        if (transparencySrvFmt == 0u) return false;
    }
    const bool doCopy = (copyDstResource != nullptr);
    // P0-4: CopyTextureRegion requires IDENTICAL SampleDesc.Count on both
    // resources. The history write is single-sample, so an MSAA destination
    // must go through the graphics blit (RTV render), never a copy.
    const bool blitToMsaa = doCopy && copyDstSamples > 1u;
    void* blitPso = nullptr;
    if (doCopy) {
        if (copyDstSamples == 0u) {
            return false; // unknown destination sample count: fail open
        }
        const bool dstLinearHdr = (copyDstDxgiFormat == dxgi_format::kR16G16B16A16Float ||
                                   copyDstDxgiFormat == dxgi_format::kR11G11B10Float);
        if (!dstLinearHdr) {
            return false; // sRGB/typed destinations would corrupt HDR values on blit
        }
        if (!blitToMsaa && copyDstDxgiFormat != dx12.historyColor[0].format) {
            return false; // copy path still needs an exact format match
        }
        {
            DX12ResourceMeta copyDstMeta{};
            if (rtm.LookupDX12ResourceMetadata(copyDstResource, copyDstMeta) &&
                copyDstMeta.samples > 1u) {
                return false; // 1x history -> MSAA copy is illegal; fail open
            }
        }
        if (temporal && colorResource == copyDstResource) {
            return false; // in-place FSR 2 aliasing unsupported on DX12 path
        }
        if (blitToMsaa) {
            if (!dx12.rtvHeap || !devVmt[20] ||
                !cmdVmt[12] || !cmdVmt[21] || !cmdVmt[22] || !cmdVmt[30] || !cmdVmt[32] || !cmdVmt[46]) {
                return false;
            }
            blitPso = GetOrCreateDX12BlitPso(copyDstDxgiFormat, copyDstSamples);
            if (!blitPso || !m_d3d12BlitRootSignature) {
                return false; // fail open BEFORE any barrier is recorded
            }
        }
    }

    const uint32_t activeSetIdx = rtm.GetCurrentHistoryIndex() & 1u;
    const uint32_t readIdx = activeSetIdx;
    const uint32_t writeIdx = 1u - activeSetIdx;
    void* histReadColor = dx12.historyColor[readIdx].resource;
    void* histReadDepth = dx12.historyDepth[readIdx].resource;
    void* histWriteColor = dx12.historyColor[writeIdx].resource;
    void* histWriteDepth = dx12.historyDepth[writeIdx].resource;

    // ---- Capture previous states (game resources MUST be tracked) ----
    auto gamePrevState = [&](void* res, uint32_t& outPrev) -> bool {
        if (!res) { outPrev = dx12_state::kCommon; return true; }
        if (!rtm.HasDX12TrackedState(res)) return false;
        outPrev = rtm.GetDX12TrackedState(res);
        return true;
    };
    uint32_t prevColor = 0, prevDepth = 0, prevVelocity = 0, prevReactive = 0, prevTransparency = 0, prevCopyDst = 0;
    if (!gamePrevState(colorResource, prevColor) ||
        !gamePrevState(depthResource, prevDepth) ||
        (velocityResource && !velocityNeedsResolve && !gamePrevState(velocityResource, prevVelocity)) ||
        (reactiveResource && !gamePrevState(reactiveResource, prevReactive)) ||
        (transparencyResource && !gamePrevState(transparencyResource, prevTransparency)) ||
        (doCopy && !colorIsCopyDst && !gamePrevState(copyDstResource, prevCopyDst))) {
        return false;
    }
    if (doCopy && colorIsCopyDst) {
        prevCopyDst = prevColor;
    }
    if (velocityNeedsResolve && !gamePrevState(velocityResource, prevVelocity)) {
        return false;
    }
    const uint32_t curHistReadColor = rtm.GetDX12ResourceState(histReadColor);
    const uint32_t curHistReadDepth = rtm.GetDX12ResourceState(histReadDepth);
    const uint32_t curHistWriteColor = rtm.GetDX12ResourceState(histWriteColor);
    const uint32_t curHistWriteDepth = rtm.GetDX12ResourceState(histWriteDepth);

    typedef void (__stdcall *PFN_Dispatch)(void*, uint32_t, uint32_t, uint32_t);
    typedef void (__stdcall *PFN_SetPipelineState)(void*, void*);
    typedef void (__stdcall *PFN_ResourceBarrier)(void*, uint32_t, const MinimalD3D12ResourceBarrier*);
    typedef void (__stdcall *PFN_SetDescriptorHeaps)(void*, uint32_t, void* const*);
    typedef void (__stdcall *PFN_SetComputeRootSignature)(void*, void*);
    typedef void (__stdcall *PFN_SetComputeRootDescriptorTable)(void*, uint32_t, uint64_t);
    typedef void (__stdcall *PFN_SetComputeRoot32BitConstants)(void*, uint32_t, uint32_t, const void*, uint32_t);
    typedef void (__stdcall *PFN_SetComputeRootConstantBufferView)(void*, uint32_t, uint64_t);
    typedef void (__stdcall *PFN_CopyTextureRegion)(void*, const MinimalD3D12TextureCopyLocation*, uint32_t, uint32_t, uint32_t,
                                                    const MinimalD3D12TextureCopyLocation*, const MinimalD3D12Box*);
    typedef void (__stdcall *PFN_ResolveSubresource)(void*, void*, uint32_t, void*, uint32_t, uint32_t);
    auto pfnDispatch       = reinterpret_cast<PFN_Dispatch>(cmdVmt[14]);
    auto pfnBarrier        = reinterpret_cast<PFN_ResourceBarrier>(cmdVmt[26]);
    auto pfnSetHeaps       = reinterpret_cast<PFN_SetDescriptorHeaps>(cmdVmt[28]);
    auto pfnSetRootSig     = reinterpret_cast<PFN_SetComputeRootSignature>(cmdVmt[29]);
    auto pfnSetPSO         = reinterpret_cast<PFN_SetPipelineState>(cmdVmt[25]);
    auto pfnSetRootTable   = reinterpret_cast<PFN_SetComputeRootDescriptorTable>(cmdVmt[31]);
    auto pfnSetConstants   = reinterpret_cast<PFN_SetComputeRoot32BitConstants>(cmdVmt[35]);
    auto pfnCopyTexture    = reinterpret_cast<PFN_CopyTextureRegion>(cmdVmt[16]);
    auto pfnResolve        = reinterpret_cast<PFN_ResolveSubresource>(cmdVmt[19]);

    // ---- Lazy zero-clear of history/dummy textures (first dispatch + FSR2 reset) ----
    // DX12 resources are created uninitialized; without this the first frames
    // (and dummy-bound frames: velocity/reactive/transparency fallbacks) sample
    // VRAM garbage. ClearUnorderedAccessViewFloat needs UAV-state resources and
    // GPU+CPU handles from the dedicated shader-visible clear heap.
    {
        const bool needClear = rtm.GetDX12Resources().historyNeedsClear || reset;
        typedef void (__stdcall *PFN_ClearUAVFloat)(void*, MinimalD3D12GpuDescriptorHandle, MinimalD3D12CpuDescriptorHandle, void*, const float*, uint32_t, const void*);
        // ID3D12GraphicsCommandList::ClearUnorderedAccessViewFloat = vtbl[50]
        // (OMSetRenderTargets=46, ClearDepthStencilView=47, ClearRenderTargetView=48,
        //  ClearUnorderedAccessViewUint=49). Slot 8 is GetDevice -- never call it.
        auto pfnClearUAV = (cmdVmt[50] != nullptr)
            ? reinterpret_cast<PFN_ClearUAVFloat>(cmdVmt[50]) : nullptr;
        if (needClear && pfnClearUAV && dx12.clearHeap) {
            // ClearUnorderedAccessViewFloat requires its heap bound on the list.
            void* clearHeapsArr[1] = { dx12.clearHeap };
            pfnSetHeaps(d3d12CommandList, 1, clearHeapsArr);
            const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            auto clearOne = [&](void* res, uint32_t slot) {
                if (!res) return;
                const uint32_t cur = rtm.GetDX12ResourceState(res);
                if (cur != dx12_state::kUnorderedAccess) {
                    MinimalD3D12ResourceBarrier b{};
                    b.Type = 0;
                    b.Transition.pResource = res;
                    b.Transition.Subresource = kDx12AllSubresources;
                    b.Transition.StateBefore = cur;
                    b.Transition.StateAfter = dx12_state::kUnorderedAccess;
                    pfnBarrier(d3d12CommandList, 1, &b);
                    rtm.SetDX12ResourceState(res, dx12_state::kUnorderedAccess);
                }
                const MinimalD3D12CpuDescriptorHandle cpuH{
                    dx12.clearCpuBase + static_cast<uint64_t>(slot) * dx12.clearDescriptorIncrement };
                const MinimalD3D12GpuDescriptorHandle gpuH{
                    dx12.clearGpuBase + static_cast<uint64_t>(slot) * dx12.clearDescriptorIncrement };
                pfnClearUAV(d3d12CommandList, gpuH, cpuH, res, zero4, 0u, nullptr);
            };
            clearOne(dx12.historyColor[0].resource, 0u);
            clearOne(dx12.historyColor[1].resource, 1u);
            clearOne(dx12.historyDepth[0].resource, 2u);
            clearOne(dx12.historyDepth[1].resource, 3u);
            clearOne(dx12.dummyFloat.resource, 4u);
            clearOne(dx12.dummyFloat2.resource, 5u);
            // History now reads as zeros; force-history-reset via reservedPad
            // (reset path) already prevents stale-history blending this frame.
            rtm.GetDX12ResourcesMutable().historyNeedsClear = false;
        }
    }

    struct BarrierStep { void* res; uint32_t before; uint32_t after; bool own; };
    auto emitBarriers = [&](const BarrierStep* steps, uint32_t count) {
        if (count == 0u) return;
        // Dedupe by resource within the batch: aliased inputs (e.g. the same
        // game texture bound as velocity and reactive) must transition once;
        // a second before/after pair for the same resource in one call is
        // invalid (StateBefore no longer matches after the first transition).
        MinimalD3D12ResourceBarrier barriers[12]{};
        uint32_t n = 0;
        void* emitted[12]{};
        for (uint32_t i = 0; i < count && n < 12u; ++i) {
            if (!steps[i].res || steps[i].before == steps[i].after) continue;
            bool dup = false;
            for (uint32_t j = 0; j < n; ++j) {
                if (emitted[j] == steps[i].res) { dup = true; break; }
            }
            if (dup) continue;
            MinimalD3D12ResourceBarrier& b = barriers[n];
            emitted[n] = steps[i].res;
            ++n;
            b.Type = 0; // TRANSITION
            b.Flags = 0;
            b.Transition.pResource = steps[i].res;
            b.Transition.Subresource = kDx12AllSubresources;
            b.Transition.StateBefore = steps[i].before;
            b.Transition.StateAfter = steps[i].after;
        }
        if (n > 0u) {
            pfnBarrier(d3d12CommandList, n, barriers);
            for (uint32_t i = 0; i < n; ++i) {
                // Tracker follows the emitted (deduped) barriers in order.
                bool own = false;
                for (uint32_t j = 0; j < count; ++j) {
                    if (steps[j].res == emitted[i] && steps[j].before != steps[j].after) {
                        own = steps[j].own;
                        break;
                    }
                }
                const uint32_t after = barriers[i].Transition.StateAfter;
                if (own) {
                    rtm.SetDX12ResourceState(emitted[i], after);
                } else {
                    rtm.RecordDX12ResourceBarrier(emitted[i], kDx12AllSubresources, after, kDx12BarrierFlagNone);
                }
            }
        }
    };

    // ---- Optional MSAA velocity resolve into the single-sample own target ----
    if (velocityNeedsResolve) {
        const uint32_t curOwnVel = rtm.GetDX12ResourceState(dx12.velocity.resource);
        const BarrierStep toResolve[] = {
            { velocityResource, prevVelocity, dx12_state::kResolveSource, false },
            { dx12.velocity.resource, curOwnVel, dx12_state::kResolveDest, true },
        };
        emitBarriers(toResolve, 2u);
        pfnResolve(d3d12CommandList, dx12.velocity.resource, 0, velocityResource, 0,
                   velocityResolveFmt);
        const BarrierStep fromResolve[] = {
            { velocityResource, dx12_state::kResolveSource, prevVelocity, false },
            { dx12.velocity.resource, dx12_state::kResolveDest, dx12_state::kNonPixelSrv, true },
        };
        emitBarriers(fromResolve, 2u);
    }

    // ---- Pre-dispatch barriers ----
    const uint32_t curVelocityBind = velocityBindResource
        ? rtm.GetDX12ResourceState(velocityBindResource)
        : dx12_state::kNonPixelSrv;
    BarrierStep preSteps[12]{};
    uint32_t preCount = 0;
    auto addStep = [&](BarrierStep* arr, uint32_t& count, void* res, uint32_t before, uint32_t after, bool own) {
        if (res && before != after) {
            arr[count++] = { res, before, after, own };
        }
    };
    addStep(preSteps, preCount, colorResource, prevColor, dx12_state::kNonPixelSrv, false);
    addStep(preSteps, preCount, depthResource, prevDepth, dx12_state::kNonPixelSrv, false);
    if (!velocityNeedsResolve && velocityResource && velocityBindResource == velocityResource) {
        addStep(preSteps, preCount, velocityResource, prevVelocity, dx12_state::kNonPixelSrv, false);
    } else if (velocityBindResource == dx12.velocity.resource && !velocityNeedsResolve) {
        addStep(preSteps, preCount, velocityBindResource, curVelocityBind, dx12_state::kNonPixelSrv, true);
    }
    if (reactiveResource) {
        addStep(preSteps, preCount, reactiveResource, prevReactive, dx12_state::kNonPixelSrv, false);
    }
    if (transparencyResource) {
        addStep(preSteps, preCount, transparencyResource, prevTransparency, dx12_state::kNonPixelSrv, false);
    }
    addStep(preSteps, preCount, histReadColor, curHistReadColor, dx12_state::kNonPixelSrv, true);
    addStep(preSteps, preCount, histReadDepth, curHistReadDepth, dx12_state::kNonPixelSrv, true);
    addStep(preSteps, preCount, histWriteColor, curHistWriteColor, dx12_state::kUnorderedAccess, true);
    addStep(preSteps, preCount, histWriteDepth, curHistWriteDepth, dx12_state::kUnorderedAccess, true);
    emitBarriers(preSteps, preCount);

    // ---- Scratch descriptors for this frame slice ----
    typedef void (__stdcall *PFN_CreateSRV)(void*, void*, const MinimalD3D12SrvDesc*, MinimalD3D12CpuDescriptorHandle);
    typedef void (__stdcall *PFN_CreateUAV)(void*, void*, void*, const void*, MinimalD3D12CpuDescriptorHandle);
    auto pfnCreateSRV = reinterpret_cast<PFN_CreateSRV>(devVmt[18]);
    auto pfnCreateUAV = reinterpret_cast<PFN_CreateUAV>(devVmt[19]);
    struct CpuHandle { uint64_t ptr; };
    auto cpuHandleAt = [&](uint32_t index) -> MinimalD3D12CpuDescriptorHandle {
        MinimalD3D12CpuDescriptorHandle handle{};
        handle.ptr = rtm.GetDX12ScratchCpuHandle(frameIndex, index);
        return handle;
    };
    auto makeSrv = [&](void* res, uint32_t srvFmt, uint32_t samples, uint32_t slotIndex) {
        MinimalD3D12SrvDesc desc{};
        desc.Format = srvFmt;
        desc.ViewDimension = (samples > 1u) ? kD3D12SrvDimensionTexture2DMS : kD3D12SrvDimensionTexture2D;
        desc.Shader4ComponentMapping = kD3D12DefaultShader4ComponentMapping;
        if (desc.ViewDimension == kD3D12SrvDimensionTexture2D) {
            desc.UnionPayload[0] = 0; // MostDetailedMip
            desc.UnionPayload[1] = 1; // MipLevels (all captured attachments are single-mip at the sampled level)
        }
        pfnCreateSRV(m_d3d12Device, res, &desc, cpuHandleAt(slotIndex));
    };
    makeSrv(colorResource, colorSrvFmt, colorSamples, 0u);
    makeSrv(depthResource, depthSrvFmt, depthSamples, 1u);
    makeSrv(histReadColor, dx12.historyColor[readIdx].format, 1u, 2u);
    makeSrv(histReadDepth, dx12.historyDepth[readIdx].format, 1u, 3u);
    makeSrv(velocityBindResource, velocitySrvFmt, velocityBindSamples, 4u);
    if (temporal) {
        if (reactiveResource) {
            makeSrv(reactiveResource, reactiveSrvFmt, 1u, 5u);
        } else {
            makeSrv(dx12.dummyFloat.resource, dxgi_format::kR32Float, 1u, 5u);
        }
        if (transparencyResource) {
            makeSrv(transparencyResource, transparencySrvFmt, 1u, 6u);
        } else {
            makeSrv(dx12.dummyFloat.resource, dxgi_format::kR32Float, 1u, 6u);
        }
    }
    pfnCreateUAV(m_d3d12Device, histWriteColor, nullptr, nullptr, cpuHandleAt(kDx12ScratchUavOffset));
    pfnCreateUAV(m_d3d12Device, histWriteDepth, nullptr, nullptr, cpuHandleAt(kDx12ScratchUavOffset + 1u));
    if (blitToMsaa) {
        // Blit source SRV (spare slot 9) + RTV for the MSAA destination.
        makeSrv(histWriteColor, dx12.historyColor[writeIdx].format, 1u, 9u);
        typedef void (__stdcall *PFN_CreateRTV)(void*, void*, const void*, MinimalD3D12CpuDescriptorHandle);
        auto pfnCreateRTV = reinterpret_cast<PFN_CreateRTV>(devVmt[20]);
        MinimalD3D12CpuDescriptorHandle rtvHandle{};
        rtvHandle.ptr = rtm.GetDX12RtvCpuHandle(frameIndex);
        pfnCreateRTV(m_d3d12Device, copyDstResource, nullptr, rtvHandle);
    }

    // ---- Root state + dispatch ----
    ReconstructionPushConstants pushConstants = BuildReconstructionPushConstants(frameIndex);
    if (temporal) {
        pushConstants.jitterCompensation = 0.0f; // UBO jitterOffset term handles unjittering (Vulkan parity)
        if (cameraNear > 0.0f || cameraFar > 0.0f) {
            const auto cfgNow = ConfigManager::Get().GetConfig();
            const DepthRange range = SanitizeDepthRange(cfgNow.depthConvention,
                                                        cameraNear > 0.0f ? cameraNear : cfgNow.depthNear,
                                                        cameraFar);
            pushConstants.depthNear = range.zNear;
            pushConstants.depthFar = range.zFar;
        }
    }
    if (void* mapped = GetDX12CameraCbvMappedForFrame(frameIndex)) {
        CBRCameraUniforms camUniforms = BuildCameraUniforms(true);
        if (temporal) {
            camUniforms.jitterOffsetX = jitterOffsetX;
            camUniforms.jitterOffsetY = jitterOffsetY;
            if (motionVectorScaleProvided) {
                // Match Vulkan ExecuteFsr2PreTonemapTemporal exactly: normalize
                // pixel-dimension MV scales by the RENDER size (not output/2,
                // which is only correct at exact 2x). Non-temporal (MSAA) path
                // passes render size 0 and keeps the output/2 derivation.
                float vsx = std::isfinite(motionVectorScaleX) ? motionVectorScaleX : 1.0f;
                float vsy = std::isfinite(motionVectorScaleY) ? motionVectorScaleY : 1.0f;
                const float renderW = static_cast<float>(renderWidth > 0u ? renderWidth : outputWidth / 2u);
                const float renderH = static_cast<float>(renderHeight > 0u ? renderHeight : outputHeight / 2u);
                if (std::fabs(vsx) > 1.5f && renderW > 0.0f) vsx /= renderW;
                if (std::fabs(vsy) > 1.5f && renderH > 0.0f) vsy /= renderH;
                if (vsx != 0.0f || vsy != 0.0f) {
                    const auto cfgNow = ConfigManager::Get().GetConfig();
                    const float cfgSx = std::isfinite(cfgNow.velocityScaleX) ? std::clamp(cfgNow.velocityScaleX, -4.0f, 4.0f) : 1.0f;
                    const float cfgSy = std::isfinite(cfgNow.velocityScaleY) ? std::clamp(cfgNow.velocityScaleY, -4.0f, 4.0f) : 1.0f;
                    camUniforms.velocityScaleX = std::clamp(vsx * cfgSx, -4.0f, 4.0f);
                    camUniforms.velocityScaleY = std::clamp(vsy * cfgSy, -4.0f, 4.0f);
                }
            }
            if (reset) camUniforms.reservedPad |= 16u; // forceHistoryReset (camera cut / fast travel)
        }
        std::memcpy(mapped, &camUniforms, sizeof(camUniforms));
    }

    void* heaps[2] = { dx12.scratchHeap, dx12.samplerHeap };
    pfnSetHeaps(d3d12CommandList, 2, heaps);
    pfnSetRootSig(d3d12CommandList, rootSignature);
    pfnSetPSO(d3d12CommandList, pipelineState);
    pfnSetConstants(d3d12CommandList, 0, static_cast<uint32_t>(sizeof(pushConstants) / 4u), &pushConstants, 0);
    pfnSetRootTable(d3d12CommandList, 1, rtm.GetDX12ScratchGpuHandle(frameIndex, 0u));
    pfnSetRootTable(d3d12CommandList, 2, rtm.GetDX12ScratchGpuHandle(frameIndex, kDx12ScratchUavOffset));
    pfnSetRootTable(d3d12CommandList, 3, dx12.samplerGpuHandle);
    if (m_d3d12CameraCbvGpuVa && cmdVmt[37]) {
        auto pfnSetRootCBV = reinterpret_cast<PFN_SetComputeRootConstantBufferView>(cmdVmt[37]);
        pfnSetRootCBV(d3d12CommandList, 4, GetDX12CameraCbvGpuVaForFrame(frameIndex));
    }

    const uint32_t groupCountX = (outputWidth + kWorkgroupSizeX - 1u) / kWorkgroupSizeX;
    const uint32_t groupCountY = (outputHeight + kWorkgroupSizeY - 1u) / kWorkgroupSizeY;
    Dx12BeginTimestampQuery(d3d12CommandList, frameIndex);
    const auto cpuStart = std::chrono::steady_clock::now();
    pfnDispatch(d3d12CommandList, groupCountX, groupCountY, 1);
    const auto cpuEnd = std::chrono::steady_clock::now();
    Dx12EndTimestampQueryAndResolve(d3d12CommandList, frameIndex);
    if (!polledGpuTiming) {
        const float cpuMs = std::chrono::duration<float, std::milli>(cpuEnd - cpuStart).count();
        m_lastDispatchDurationMs.store(cpuMs > 0.001f ? cpuMs : 0.001f, std::memory_order_release);
    }

    // ---- Post-dispatch barriers (+ optional history -> destination copy) ----
    BarrierStep postSteps[12]{};
    uint32_t postCount = 0;
    const uint32_t histWritePostState = (doCopy && !blitToMsaa) ? dx12_state::kCopySource : dx12_state::kNonPixelSrv;
    const uint32_t dstPostState = blitToMsaa ? dx12_state::kRenderTarget : dx12_state::kCopyDest;
    addStep(postSteps, postCount, histWriteColor, dx12_state::kUnorderedAccess, histWritePostState, true);
    addStep(postSteps, postCount, histWriteDepth, dx12_state::kUnorderedAccess, dx12_state::kNonPixelSrv, true);
    addStep(postSteps, postCount, histReadColor, dx12_state::kNonPixelSrv, dx12_state::kUnorderedAccess, true);
    addStep(postSteps, postCount, histReadDepth, dx12_state::kNonPixelSrv, dx12_state::kUnorderedAccess, true);
    addStep(postSteps, postCount, depthResource, dx12_state::kNonPixelSrv, prevDepth, false);
    if (reactiveResource) {
        addStep(postSteps, postCount, reactiveResource, dx12_state::kNonPixelSrv, prevReactive, false);
    }
    if (transparencyResource) {
        addStep(postSteps, postCount, transparencyResource, dx12_state::kNonPixelSrv, prevTransparency, false);
    }
    if (!velocityNeedsResolve && velocityResource && velocityBindResource == velocityResource) {
        addStep(postSteps, postCount, velocityResource, dx12_state::kNonPixelSrv, prevVelocity, false);
    }
    if (colorIsCopyDst && doCopy) {
        addStep(postSteps, postCount, colorResource, dx12_state::kNonPixelSrv, dstPostState, false);
    } else {
        addStep(postSteps, postCount, colorResource, dx12_state::kNonPixelSrv, prevColor, false);
        if (doCopy) {
            addStep(postSteps, postCount, copyDstResource, prevCopyDst, dstPostState, false);
        }
    }
    emitBarriers(postSteps, postCount);

    if (blitToMsaa) {
        // P0-4 legal path into an MSAA target: fullscreen-triangle graphics
        // blit from the 1x history SRV onto the MSAA RTV (hardware resolves
        // per-sample). Viewport/scissor are set explicitly because the game
        // may have left a quarter-res viewport from our RS hook; downstream
        // game passes re-set RS state before drawing (D3D12 requirement).
        typedef void (__stdcall *PFN_SetGraphicsRootSignature)(void*, void*);
        typedef void (__stdcall *PFN_SetGraphicsRootDescriptorTable)(void*, uint32_t, uint64_t);
        typedef void (__stdcall *PFN_OMSetRenderTargets)(void*, uint32_t, const void*, int, const void*);
        typedef void (__stdcall *PFN_DrawInstanced)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
        typedef void (__stdcall *PFN_RSSetViewports)(void*, uint32_t, const void*);
        typedef void (__stdcall *PFN_RSSetScissorRects)(void*, uint32_t, const void*);
        auto pfnSetGfxRootSig = reinterpret_cast<PFN_SetGraphicsRootSignature>(cmdVmt[30]);
        auto pfnSetGfxRootTable = reinterpret_cast<PFN_SetGraphicsRootDescriptorTable>(cmdVmt[32]);
        auto pfnOMSet = reinterpret_cast<PFN_OMSetRenderTargets>(cmdVmt[46]);
        auto pfnDraw = reinterpret_cast<PFN_DrawInstanced>(cmdVmt[12]);
        auto pfnRSVp = reinterpret_cast<PFN_RSSetViewports>(cmdVmt[21]);
        auto pfnRSSS = reinterpret_cast<PFN_RSSetScissorRects>(cmdVmt[22]);
        pfnSetGfxRootSig(d3d12CommandList, m_d3d12BlitRootSignature);
        pfnSetPSO(d3d12CommandList, blitPso);
        pfnSetGfxRootTable(d3d12CommandList, 0, rtm.GetDX12ScratchGpuHandle(frameIndex, 9u));
        const MinimalD3D12Viewport2 blitVp{ 0.0f, 0.0f, static_cast<float>(outputWidth),
                                             static_cast<float>(outputHeight), 0.0f, 1.0f };
        pfnRSVp(d3d12CommandList, 1, &blitVp);
        const MinimalD3D12Rect2 blitRect{ 0, 0, static_cast<int32_t>(outputWidth), static_cast<int32_t>(outputHeight) };
        pfnRSSS(d3d12CommandList, 1, &blitRect);
        const uint64_t rtvHandle = rtm.GetDX12RtvCpuHandle(frameIndex);
        pfnOMSet(d3d12CommandList, 1, &rtvHandle, 0, nullptr);
        pfnDraw(d3d12CommandList, 3, 1, 0, 0);
        BarrierStep restoreSteps[1]{};
        uint32_t restoreCount = 0;
        addStep(restoreSteps, restoreCount, copyDstResource, dx12_state::kRenderTarget, prevCopyDst, false);
        emitBarriers(restoreSteps, restoreCount);
    } else if (doCopy) {
        // Single-sample destination (sample counts match): legal copy path.
        // P0-1: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX == 0 (PLACED_FOOTPRINT == 1
        // would reinterpret SubresourceIndex as a zeroed footprint -> silent no-op).
        MinimalD3D12TextureCopyLocation dstLoc{}; dstLoc.pResource = copyDstResource; dstLoc.Type = kD3D12TextureCopyTypeSubresourceIndex; dstLoc.SubresourceIndex = 0u;
        MinimalD3D12TextureCopyLocation srcLoc{}; srcLoc.pResource = histWriteColor; srcLoc.Type = kD3D12TextureCopyTypeSubresourceIndex; srcLoc.SubresourceIndex = 0u;
        MinimalD3D12Box box{ 0u, 0u, 0u, outputWidth, outputHeight, 1u };
        pfnCopyTexture(d3d12CommandList, &dstLoc, 0, 0, 0, &srcLoc, &box);
        BarrierStep restoreSteps[2]{};
        uint32_t restoreCount = 0;
        addStep(restoreSteps, restoreCount, histWriteColor, dx12_state::kCopySource, dx12_state::kNonPixelSrv, true);
        addStep(restoreSteps, restoreCount, copyDstResource, dx12_state::kCopyDest, prevCopyDst, false);
        emitBarriers(restoreSteps, restoreCount);
    }

    // Restore the host game's command-list bindings (heaps/PSO/root state/
    // viewports) overwritten above. Covers BOTH paths: the MSAA hook path
    // restores again via OnScenePassEnd (idempotent), the FSR2 path had no
    // restore at all before this.
    RestoreDX12GameCommandListState(d3d12CommandList);

    m_dx12ZeroCopyActive.store(true, std::memory_order_release);
    return true;
#else
    (void)d3d12CommandList; (void)frameIndex; (void)temporal;
    (void)colorResource; (void)colorDxgiFormat; (void)colorSamples;
    (void)depthResource; (void)depthDxgiFormat; (void)depthSamples;
    (void)velocityResource; (void)velocityDxgiFormat; (void)velocitySamples;
    (void)reactiveResource; (void)reactiveDxgiFormat;
    (void)transparencyResource; (void)transparencyDxgiFormat;
    (void)copyDstResource; (void)copyDstDxgiFormat; (void)copyDstSamples; (void)colorIsCopyDst;
    (void)outputWidth; (void)outputHeight;
    (void)renderWidth; (void)renderHeight;
    (void)jitterOffsetX; (void)jitterOffsetY;
    (void)motionVectorScaleX; (void)motionVectorScaleY; (void)motionVectorScaleProvided;
    (void)cameraNear; (void)cameraFar; (void)reset;
    return false;
#endif
}

bool ReconstructionPass::DispatchDX12(void* d3d12GraphicsCommandList, uint32_t frameIndex) {
    if (!m_initialized.load() || !d3d12GraphicsCommandList) {
        static std::atomic<bool> s_warned{ false };
        if (!s_warned.exchange(true)) CBR_LOG_WARN("DispatchDX12 dropped: ReconstructionPass not initialized or null command list.");
        return false;
    }
    (void)PollDX12Timestamps();

    auto& rtm = RenderTargetManager::Get();
    const auto dims = rtm.GetDimensions();
    const DX12CapturedAttachments captured = rtm.GetDX12CapturedAttachments();
    if (!captured.valid || !captured.color || !captured.depth) {
        static std::atomic<bool> s_warnedCapture{ false };
        if (!s_warnedCapture.exchange(true)) {
            CBR_LOG_WARN("DispatchDX12: no captured quarter-resolution 2x MSAA attachments yet (fail-open; game renders natively).");
        }
        return false;
    }
    const uint32_t expectedSamples = (dims.msaaSamples == 1u) ? 1u : 2u;
    if (captured.colorMeta.samples != expectedSamples || captured.depthMeta.samples != expectedSamples) {
        return false;
    }
    // The reconstructed full-resolution frame is copied into the captured
    // scene color attachment, so it must be a full-size target (the Vulkan
    // path's full-size attachment + quarter viewport arrangement). Quarter-
    // sized game-native attachments remain unsupported (fail-open).
    if (captured.colorMeta.width != dims.fullWidth || captured.colorMeta.height != dims.fullHeight) {
        static std::atomic<bool> s_warnedQuarter{ false };
        if (!s_warnedQuarter.exchange(true)) {
            CBR_LOG_WARN("DispatchDX12: captured color attachment is quarter-sized (%ux%u); full-size scene attachment required for blit-back (fail-open).",
                         captured.colorMeta.width, captured.colorMeta.height);
        }
        return false;
    }
    DX12ResourceMeta velocityMeta{};
    void* velocityResource = captured.velocity;
    uint32_t velocityFormat = 0;
    uint32_t velocitySamples = 1;
    if (velocityResource && rtm.LookupDX12ResourceMetadata(velocityResource, velocityMeta)) {
        velocityFormat = velocityMeta.format;
        velocitySamples = velocityMeta.samples;
    } else if (velocityResource) {
        velocityFormat = captured.velocityMeta.format;
        velocitySamples = captured.velocityMeta.samples;
    } else {
        velocityResource = nullptr;
    }
    return DispatchDX12Internal(d3d12GraphicsCommandList, frameIndex, false,
                                captured.color, captured.colorMeta.format, captured.colorMeta.samples,
                                captured.depth, captured.depthMeta.format, captured.depthMeta.samples,
                                velocityResource, velocityFormat, velocitySamples,
                                nullptr, 0, nullptr, 0,
                                captured.color, captured.colorMeta.format, captured.colorMeta.samples, true,
                                dims.fullWidth, dims.fullHeight,
                                0u, 0u,
                                0.0f, 0.0f, 0.0f, 0.0f, false, 0.0f, 0.0f, false);
}

bool ReconstructionPass::ExecuteFsr2Dx12PreTonemapTemporal(void* d3d12CommandList, uint32_t frameIndex,
                                                           void* colorResource, uint32_t colorDxgiFormat,
                                                           uint32_t renderWidth, uint32_t renderHeight,
                                                           void* depthResource, uint32_t depthDxgiFormat,
                                                           void* velocityResource, uint32_t velocityDxgiFormat,
                                                           void* reactiveResource, uint32_t reactiveDxgiFormat,
                                                           void* transparencyResource, uint32_t transparencyDxgiFormat,
                                                           void* outputResource, uint32_t outputDxgiFormat,
                                                           uint32_t outputWidth, uint32_t outputHeight,
                                                           float jitterOffsetX, float jitterOffsetY,
                                                           float motionVectorScaleX, float motionVectorScaleY,
                                                           float cameraNear, float cameraFar, bool reset) {
#if defined(_WIN32)
    if (!m_initialized.load() || !d3d12CommandList || !IsDX12TemporalReady() ||
        !colorResource || !depthResource || !outputResource ||
        renderWidth == 0u || renderHeight == 0u || outputWidth == 0u || outputHeight == 0u) {
        return false;
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth != outputWidth || dims.fullHeight != outputHeight) {
        return false;
    }
    // Variable-ratio temporal shader (cbr_temporal_1x.hlsl): any render size
    // up to the output is supported, mirroring the Vulkan guards.
    if (renderWidth > outputWidth || renderHeight > outputHeight) {
        return false;
    }
    if (colorResource == outputResource) {
        return false;
    }

    auto& rtm = RenderTargetManager::Get();
    const auto& dx12 = rtm.GetDX12Resources();
    uint32_t outputSamples = 1u;
    // Validate the output through its resource desc before touching state:
    // CopyTextureRegion from the R16G16B16A16_FLOAT history requires an
    // identical destination format, and dims must match the FSR 2 output.
    {
        void** outVmt = *reinterpret_cast<void***>(outputResource);
        if (!outVmt || !outVmt[10] || !dx12.historyColor[0].resource) {
            return false;
        }
        typedef MinimalD3D12BufferDesc* (__stdcall *PFN_GetDesc)(void*, MinimalD3D12BufferDesc*);
        MinimalD3D12BufferDesc outDesc{};
        reinterpret_cast<PFN_GetDesc>(outVmt[10])(outputResource, &outDesc);
        if (outDesc.Width != outputWidth || outDesc.Height != outputHeight ||
            outDesc.Format != dx12.historyColor[0].format) {
            return false;
        }
        if (outputDxgiFormat != 0u && outputDxgiFormat != outDesc.Format) {
            return false;
        }
        outputDxgiFormat = outDesc.Format;
        outputSamples = outDesc.SampleCount;
    }

    // Prefer tracked creation metadata for true formats/samples (the FFX
    // surface format cannot distinguish depth typeless variants).
    DX12ResourceMeta meta{};
    uint32_t resolvedColorFmt = colorDxgiFormat;
    uint32_t resolvedDepthFmt = depthDxgiFormat;
    uint32_t resolvedVelocityFmt = velocityDxgiFormat;
    uint32_t velocitySamples = 1u;
    if (rtm.LookupDX12ResourceMetadata(colorResource, meta)) resolvedColorFmt = meta.format;
    if (rtm.LookupDX12ResourceMetadata(depthResource, meta)) resolvedDepthFmt = meta.format;
    if (velocityResource && rtm.LookupDX12ResourceMetadata(velocityResource, meta)) {
        resolvedVelocityFmt = meta.format;
        velocitySamples = meta.samples;
    }
    // Color/depth sample counts for the single-sample temporal shader must be 1.
    DX12ResourceMeta colorMeta{};
    DX12ResourceMeta depthMeta{};
    if (rtm.LookupDX12ResourceMetadata(colorResource, colorMeta) && colorMeta.samples > 1u) return false;
    if (rtm.LookupDX12ResourceMetadata(depthResource, depthMeta) && depthMeta.samples > 1u) return false;
    DX12ResourceMeta maskMeta{};
    if (reactiveResource && rtm.LookupDX12ResourceMetadata(reactiveResource, maskMeta) && maskMeta.samples > 1u) return false;
    if (transparencyResource && rtm.LookupDX12ResourceMetadata(transparencyResource, maskMeta) && maskMeta.samples > 1u) return false;

    if (reset) {
        rtm.ResetHistory();
    }
    const bool mvProvided = (motionVectorScaleX != 0.0f || motionVectorScaleY != 0.0f);
    if (!DispatchDX12Internal(d3d12CommandList, frameIndex, true,
                              colorResource, resolvedColorFmt, 1u,
                              depthResource, resolvedDepthFmt, 1u,
                              velocityResource, resolvedVelocityFmt, velocitySamples,
                              reactiveResource, reactiveDxgiFormat,
                              transparencyResource, transparencyDxgiFormat,
                              outputResource, outputDxgiFormat, outputSamples, false,
                              outputWidth, outputHeight,
                              renderWidth, renderHeight,
                              jitterOffsetX, jitterOffsetY,
                              motionVectorScaleX, motionVectorScaleY, mvProvided,
                              cameraNear, cameraFar, reset)) {
        return false;
    }
    rtm.SwapHistoryBuffers();
    m_dx12Fsr2Active.store(true, std::memory_order_release);
    return true;
#else
    (void)d3d12CommandList; (void)frameIndex;
    (void)colorResource; (void)colorDxgiFormat; (void)renderWidth; (void)renderHeight;
    (void)depthResource; (void)depthDxgiFormat;
    (void)velocityResource; (void)velocityDxgiFormat;
    (void)reactiveResource; (void)reactiveDxgiFormat;
    (void)transparencyResource; (void)transparencyDxgiFormat;
    (void)outputResource; (void)outputDxgiFormat; (void)outputWidth; (void)outputHeight;
    (void)jitterOffsetX; (void)jitterOffsetY;
    (void)motionVectorScaleX; (void)motionVectorScaleY;
    (void)cameraNear; (void)cameraFar; (void)reset;
    return false;
#endif
}

} // namespace cbr
