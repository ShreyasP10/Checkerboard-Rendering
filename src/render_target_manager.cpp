#include "cbr/render_target_manager.h"
#include "cbr/config.h"
#include "cbr/logger.h"
#include <cstring>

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

namespace {

// Official Vulkan Specification equivalents for minimal ABI definitions:
// VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5
constexpr uint32_t kVkStructureTypeMemoryAllocateInfo   = 5;
// VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14
constexpr uint32_t kVkStructureTypeImageCreateInfo        = 14;
// VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15
constexpr uint32_t kVkStructureTypeImageViewCreateInfo    = 15;
// VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO = 31
constexpr uint32_t kVkStructureTypeSamplerCreateInfo      = 31;

// VK_IMAGE_TYPE_2D = 1
constexpr uint32_t kVkImageType2D                         = 1;
// VK_IMAGE_VIEW_TYPE_2D = 1
constexpr uint32_t kVkImageViewType2D                     = 1;

// VK_FORMAT_R16G16_SFLOAT = 83
constexpr uint32_t kVkFormatR16G16Sfloat                   = 83;
// VK_FORMAT_R16G16B16A16_SFLOAT = 97
constexpr uint32_t kVkFormatR16G16B16A16Sfloat            = 97;
// VK_FORMAT_B10G11R11_UFLOAT_PACK32 = 122 (history color: 4 B/px HDR, no alpha;
// validity is carried by the history-depth sentinel instead, see shaders)
constexpr uint32_t kVkFormatB10G11R11UfloatPack32         = 122;
// VK_FORMAT_R8G8B8A8_UNORM = 37 (presentOut: tonemapped LDR, 4 B/px)
constexpr uint32_t kVkFormatR8G8B8A8Unorm                 = 37;
// VK_FORMAT_R32_SFLOAT = 100
constexpr uint32_t kVkFormatR32Sfloat                     = 100;
// VK_FORMAT_D32_SFLOAT = 126
constexpr uint32_t kVkFormatD32Sfloat                     = 126;
// VK_FORMAT_D32_SFLOAT_S8_UINT = 130
constexpr uint32_t kVkFormatD32SfloatS8Uint               = 130;

constexpr uint32_t kVkImageTilingOptimal                  = 0;
constexpr uint32_t kVkSharingModeExclusive                = 0;
constexpr uint32_t kVkImageLayoutUndefined                = 0;
constexpr uint32_t kVkSampleCount1Bit                     = 0x00000001;
constexpr uint32_t kVkSampleCount2Bit                     = 0x00000002;
constexpr uint32_t kVkSampleCount4Bit                     = 0x00000004;

constexpr uint32_t kVkImageUsageTransferSrcBit            = 0x00000001;
constexpr uint32_t kVkImageUsageTransferDstBit            = 0x00000002;
constexpr uint32_t kVkImageUsageSampledBit                = 0x00000004;
constexpr uint32_t kVkImageUsageStorageBit                = 0x00000008;
constexpr uint32_t kVkImageUsageColorAttachmentBit        = 0x00000010;
constexpr uint32_t kVkImageUsageDepthStencilAttachmentBit = 0x00000020;

constexpr uint32_t kVkImageAspectColorBit                 = 0x00000001;
constexpr uint32_t kVkImageAspectDepthBit                 = 0x00000002;
constexpr uint32_t kVkImageAspectStencilBit               = 0x00000004;

constexpr uint32_t kVkMemoryPropertyDeviceLocalBit        = 0x00000001;

constexpr uint32_t kVkFilterNearest                       = 0;
constexpr uint32_t kVkFilterLinear                        = 1;
constexpr uint32_t kVkSamplerMipmapModeLinear             = 1;
constexpr uint32_t kVkSamplerAddressModeClampToEdge       = 2;
constexpr uint32_t kVkBorderColorFloatTransparentBlack    = 0;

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
    uint32_t          sharingMode;
    uint32_t          queueFamilyIndexCount;
    const uint32_t*   pQueueFamilyIndices;
    uint32_t          initialLayout;
};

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

struct MinimalVkComponentMapping {
    uint32_t r;
    uint32_t g;
    uint32_t b;
    uint32_t a;
};

struct MinimalVkImageSubresourceRange {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct MinimalVkImageViewCreateInfo {
    uint32_t                       sType;
    const void*                    pNext;
    uint32_t                       flags;
    void*                          image;
    uint32_t                       viewType;
    uint32_t                       format;
    MinimalVkComponentMapping      components;
    MinimalVkImageSubresourceRange subresourceRange;
};

struct MinimalVkSamplerCreateInfo {
    uint32_t    sType;
    const void* pNext;
    uint32_t    flags;
    uint32_t    magFilter;
    uint32_t    minFilter;
    uint32_t    mipmapMode;
    uint32_t    addressModeU;
    uint32_t    addressModeV;
    uint32_t    addressModeW;
    float       mipLodBias;
    uint32_t    anisotropyEnable;
    float       maxAnisotropy;
    uint32_t    compareEnable;
    uint32_t    compareOp;
    float       minLod;
    float       maxLod;
    uint32_t    borderColor;
    uint32_t    unnormalizedCoordinates;
};

struct MinimalVkMemoryType {
    uint32_t propertyFlags;
    uint32_t heapIndex;
};

struct MinimalVkMemoryHeap {
    uint64_t size;
    uint32_t flags;
};

struct MinimalVkPhysicalDeviceMemoryProperties {
    uint32_t            memoryTypeCount;
    MinimalVkMemoryType memoryTypes[32];
    uint32_t            memoryHeapCount;
    MinimalVkMemoryHeap memoryHeaps[16];
};

struct MinimalVkImageFormatProperties {
    MinimalVkExtent3D maxExtent;
    uint32_t          maxMipLevels;
    uint32_t          maxArrayLayers;
    uint32_t          sampleCounts;
    uint64_t          maxResourceSize;
};
static_assert(sizeof(MinimalVkImageFormatProperties) == 32, "VkImageFormatProperties size mismatch");

typedef int (*PFN_vkGetPhysicalDeviceImageFormatProperties)(
    void* physicalDevice, uint32_t format, uint32_t type, uint32_t tiling,
    uint32_t usage, uint32_t flags, MinimalVkImageFormatProperties* pImageFormatProperties);

typedef void* (*PFN_vkGetDeviceProcAddr)(void* device, const char* pName);
typedef int   (*PFN_vkCreateImage)(void* device, const MinimalVkImageCreateInfo* pCreateInfo, const void* pAllocator, void** pImage);
typedef void  (*PFN_vkDestroyImage)(void* device, void* image, const void* pAllocator);
typedef void  (*PFN_vkGetImageMemoryRequirements)(void* device, void* image, MinimalVkMemoryRequirements* pMemoryRequirements);
typedef int   (*PFN_vkAllocateMemory)(void* device, const MinimalVkMemoryAllocateInfo* pAllocateInfo, const void* pAllocator, void** pMemory);
typedef void  (*PFN_vkFreeMemory)(void* device, void* memory, const void* pAllocator);
typedef int   (*PFN_vkBindImageMemory)(void* device, void* image, void* memory, uint64_t memoryOffset);
typedef int   (*PFN_vkCreateImageView)(void* device, const MinimalVkImageViewCreateInfo* pCreateInfo, const void* pAllocator, void** pView);
typedef void  (*PFN_vkDestroyImageView)(void* device, void* imageView, const void* pAllocator);
typedef int   (*PFN_vkCreateSampler)(void* device, const MinimalVkSamplerCreateInfo* pCreateInfo, const void* pAllocator, void** pSampler);
typedef void  (*PFN_vkDestroySampler)(void* device, void* sampler, const void* pAllocator);
typedef void  (*PFN_vkGetPhysicalDeviceMemoryProperties)(void* physicalDevice, MinimalVkPhysicalDeviceMemoryProperties* pMemoryProperties);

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

#if defined(_WIN32)
// Minimal headerless D3D12 ABI structures (Item H-02)
constexpr uint32_t kDxgiFormatR16G16B16A16Float     = 10;
constexpr uint32_t kDxgiFormatR16G16Float           = 34;
constexpr uint32_t kDxgiFormatR32Float              = 41;
constexpr uint32_t kD3D12HeapTypeDefault            = 1;
constexpr uint32_t kD3D12ResourceDimensionTexture2D = 3;
constexpr uint32_t kD3D12TextureLayoutUnknown       = 0;
constexpr uint32_t kD3D12ResourceFlagNone           = 0x0;
constexpr uint32_t kD3D12ResourceFlagAllowUAV       = 0x4;
constexpr uint32_t kD3D12ResourceStateCommon        = 0x0;
constexpr uint32_t kD3D12ResourceStateNonPixelSRV   = 0x40;
constexpr uint32_t kD3D12ResourceStateUAV           = 0x8;
constexpr uint32_t kD3D12DescriptorHeapTypeCbvSrvUav = 0;
constexpr uint32_t kD3D12DescriptorHeapTypeSampler   = 1;
constexpr uint32_t kD3D12DescriptorHeapFlagNone = 0x0;
constexpr uint32_t kD3D12DescriptorHeapFlagShaderVisible = 0x1;
constexpr uint32_t kD3D12FilterMinMagMipPoint       = 0x0;
constexpr uint32_t kD3D12FilterMinMagMipLinear      = 0x15;
constexpr uint32_t kD3D12TextureAddressClamp        = 3;
constexpr uint32_t kD3D12ComparisonNever            = 1;

struct MinimalD3D12HeapProperties {
    uint32_t Type;
    uint32_t CPUPageProperty;
    uint32_t MemoryPoolPreference;
    uint32_t CreationNodeMask;
    uint32_t VisibleNodeMask;
};
static_assert(sizeof(MinimalD3D12HeapProperties) == 20, "D3D12_HEAP_PROPERTIES size mismatch");

struct MinimalDxgiSampleDesc {
    uint32_t Count;
    uint32_t Quality;
};

struct MinimalD3D12ResourceDesc {
    uint32_t              Dimension;
    uint32_t              _pad0{ 0 };
    uint64_t              Alignment;
    uint64_t              Width;
    uint32_t              Height;
    uint16_t              DepthOrArraySize;
    uint16_t              MipLevels;
    uint32_t              Format;
    MinimalDxgiSampleDesc SampleDesc;
    uint32_t              Layout;
    uint32_t              Flags;
};
static_assert(sizeof(MinimalD3D12ResourceDesc) == 56, "D3D12_RESOURCE_DESC size mismatch");

struct MinimalD3D12DescriptorHeapDesc {
    uint32_t Type;
    uint32_t NumDescriptors;
    uint32_t Flags;
    uint32_t NodeMask;
};
static_assert(sizeof(MinimalD3D12DescriptorHeapDesc) == 16, "D3D12_DESCRIPTOR_HEAP_DESC size mismatch");

struct MinimalD3D12SamplerDesc {
    uint32_t Filter;
    uint32_t AddressU;
    uint32_t AddressV;
    uint32_t AddressW;
    float    MipLODBias;
    uint32_t MaxAnisotropy;
    uint32_t ComparisonFunc;
    float    BorderColor[4];
    float    MinLOD;
    float    MaxLOD;
};
static_assert(sizeof(MinimalD3D12SamplerDesc) == 52, "D3D12_SAMPLER_DESC size mismatch");

struct MinimalD3D12CpuDescriptorHandle {
    size_t ptr;
};

struct MinimalD3D12GpuDescriptorHandle {
    uint64_t ptr;
};

inline void ReleaseD3D12Com(void*& obj) {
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

RenderTargetManager& RenderTargetManager::Get() {
    static RenderTargetManager instance;
    return instance;
}

void RenderTargetManager::Initialize(uint32_t width, uint32_t height) {
    if (width < 2 || height < 2 || width > 16384 || height > 16384) {
        CBR_LOG_ERROR("RenderTargetManager::Initialize rejected invalid %ux%u (must be 2..16384).", width, height);
        return;
    }
    const uint32_t evenW = MakeEvenUp(width);
    const uint32_t evenH = MakeEvenUp(height);
    if (evenW != width || evenH != height) {
        CBR_LOG_INFO("RenderTargetManager::Initialize rounded odd extent (%ux%u) to even (%ux%u) for 2x MSAA symmetry.",
                     width, height, evenW, evenH);
    }
    width = evenW;
    height = evenH;
    TargetDimensions dims{};
    dims.fullWidth = width;
    dims.fullHeight = height;
    dims.quarterWidth = width / 2;
    dims.quarterHeight = height / 2;
    const uint32_t configuredSamples = (ConfigManager::Get().GetConfig().msaaSamples == 1u) ? 1u : 2u;
    dims.msaaSamples = configuredSamples;
    dims.invFullWidth = (width > 0) ? (1.0f / static_cast<float>(width)) : 0.0f;
    dims.invFullHeight = (height > 0) ? (1.0f / static_cast<float>(height)) : 0.0f;
    m_historyPingPong.store(0);

    // Calculate VRAM footprint:
    size_t qColor = static_cast<size_t>(dims.quarterWidth) * dims.quarterHeight * 8 * dims.msaaSamples;
    size_t qDepth = static_cast<size_t>(dims.quarterWidth) * dims.quarterHeight * 4 * dims.msaaSamples;
    size_t histColor = static_cast<size_t>(dims.fullWidth) * dims.fullHeight * 4 * 2; // B10G11R11 (4 B/px)
    size_t histDepth = static_cast<size_t>(dims.fullWidth) * dims.fullHeight * 4 * 2;
    // M-07: swapchainGuide + presentOut + velocity are allocated in BOTH modes
    // (CreateVulkanResources), so count them unconditionally.
    const size_t presentGuideBytes =
        (static_cast<size_t>(dims.quarterWidth) * dims.quarterHeight * 8u) +   // swapchainGuide RGBA16F
        (static_cast<size_t>(dims.fullWidth) * dims.fullHeight * 4u) +          // presentOut RGBA8 (4 B/px)
        (static_cast<size_t>(dims.quarterWidth) * dims.quarterHeight * 4u * dims.msaaSamples); // velocity RG16F x samples
    // Item M-06: Auxiliary output storage color and depth are omitted because reconstruction writes directly
    // to alternating history targets; saves ~95 MiB at 4K.
    const size_t total = qColor + qDepth + histColor + histDepth + presentGuideBytes;
    // Defect #71: extent change invalidates existing GPU resources (they were
    // sized for the old dims). Destroy BEFORE storing the new dims so copies
    // can never target old-sized images with new extents.
    {
        bool extentChanged = false;
        {
            std::shared_lock<std::shared_mutex> lock(m_mutex);
            extentChanged = m_initialized.load(std::memory_order_acquire) &&
                            (m_dims.fullWidth != dims.fullWidth || m_dims.fullHeight != dims.fullHeight);
        }
        if (extentChanged) {
            CBR_LOG_INFO("RenderTargetManager: extent changed %ux%u -> %ux%u; destroying stale GPU resources (epoch invalidation).",
                         m_dims.fullWidth, m_dims.fullHeight, dims.fullWidth, dims.fullHeight);
            DestroyVulkanResources();
            DestroyDX12Resources();
        }
    }
    {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        m_dims = dims;
        m_totalAllocatedVramBytes.store(total);
        m_initialized.store(true);
    }

    CBR_LOG_INFO("RenderTargetManager initialized for target: %ux%u", width, height);
    CBR_LOG_INFO("Quarter-Resolution %ux MSAA Buffer size: %ux%u", dims.msaaSamples, dims.quarterWidth, dims.quarterHeight);
    CBR_LOG_INFO("Total CBR VRAM Footprint: %.2f MiB (%.2f MB)",
        static_cast<double>(total) / (1024.0 * 1024.0),
        static_cast<double>(total) / 1000000.0);
}

void RenderTargetManager::Shutdown() {
    DestroyVulkanResources();
    DestroyDX12Resources();
    {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        m_initialized.store(false);
        m_totalAllocatedVramBytes.store(0);
    }
    CBR_LOG_INFO("RenderTargetManager shut down.");
}

bool RenderTargetManager::CreateVulkanResources(void* vkDevice, void* vkPhysicalDevice) {
    if (!vkDevice) {
        return false;
    }
    if (!m_initialized.load(std::memory_order_acquire)) {
        // Defect #72: never create targets from stale/default dimensions
        // before Initialize() has established the active extent.
        CBR_LOG_ERROR("CreateVulkanResources called before RenderTargetManager::Initialize; refusing (fail-open).");
        return false;
    }
    {
        // Defect #72 (residual): a zero extent (e.g. swapchain hook saw an
        // invalid 0x0) must never allocate targets at stale/default dims.
        const TargetDimensions dimsNow = GetDimensions();
        if (dimsNow.fullWidth == 0u || dimsNow.fullHeight == 0u) {
            CBR_LOG_ERROR("CreateVulkanResources: zero target extent (%ux%u); refusing (fail-open).",
                          dimsNow.fullWidth, dimsNow.fullHeight);
            return false;
        }
    }

    DestroyVulkanResources();
    m_vkDevice = vkDevice;

    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) {
        CBR_LOG_WARN("CreateVulkanResources: Vulkan loader library not loaded.");
        m_vkDevice = nullptr;
        return false;
    }

    RawVkDeviceProcFn rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
    auto resolveDeviceFunc = [&](const char* name) -> void* {
        if (rawResolver && vkDevice) {
            void* p = rawResolver(vkDevice, name);
            if (p) return p;
        }
        // Fallback avoids loader trampolines only when no raw resolver is attached.
        if (!rawResolver && pfnGetDeviceProcAddr && vkDevice) {
            void* p = pfnGetDeviceProcAddr(vkDevice, name);
            if (p) return p;
        }
        return rawResolver ? nullptr : GetVulkanLoaderSymbol(vulkanModule, name);
    };

    auto pfnCreateImage = reinterpret_cast<PFN_vkCreateImage>(resolveDeviceFunc("vkCreateImage"));
    auto pfnDeviceWaitIdle = reinterpret_cast<int (*)(void*)>(resolveDeviceFunc("vkDeviceWaitIdle"));
    if (m_vkDevice && pfnDeviceWaitIdle) {
        pfnDeviceWaitIdle(m_vkDevice);
    }

    auto pfnDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(resolveDeviceFunc("vkDestroyImage"));
    auto pfnGetImageMemoryRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(resolveDeviceFunc("vkGetImageMemoryRequirements"));
    auto pfnAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(resolveDeviceFunc("vkAllocateMemory"));
    auto pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(resolveDeviceFunc("vkFreeMemory"));
    auto pfnBindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(resolveDeviceFunc("vkBindImageMemory"));
    auto pfnCreateImageView = reinterpret_cast<PFN_vkCreateImageView>(resolveDeviceFunc("vkCreateImageView"));
    auto pfnCreateSampler = reinterpret_cast<PFN_vkCreateSampler>(resolveDeviceFunc("vkCreateSampler"));
    // Defect #82: try the raw device-proc resolver first so creation does
    // not depend on the loader module being present (static-ICD hosts);
    // loader symbol remains the fallback.
    auto pfnGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        rawResolver ? rawResolver(vkDevice, "vkGetPhysicalDeviceMemoryProperties") : nullptr);
    if (!pfnGetPhysMemProps) {
        pfnGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            GetVulkanLoaderSymbol(vulkanModule, "vkGetPhysicalDeviceMemoryProperties"));
    }

    if (!pfnCreateImage || !pfnGetImageMemoryRequirements || !pfnAllocateMemory ||
        !pfnBindImageMemory || !pfnCreateImageView || !pfnCreateSampler) {
        CBR_LOG_ERROR("CreateVulkanResources: failed to resolve required Vulkan allocation functions.");
        m_vkDevice = nullptr;
        return false;
    }

    MinimalVkPhysicalDeviceMemoryProperties memProps{};
    bool hasMemProps = false;
    if (vkPhysicalDevice && pfnGetPhysMemProps) {
        pfnGetPhysMemProps(vkPhysicalDevice, &memProps);
        hasMemProps = true;
    }

    auto findMemoryType = [&](uint32_t typeBits, uint32_t properties) -> uint32_t {
        if (hasMemProps) {
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
                if ((typeBits & (1u << i)) &&
                    (memProps.memoryTypes[i].propertyFlags & properties) == properties) {
                    return i;
                }
            }
        }
        // Defect #70: no property-matching type -> sentinel (caller fails
        // creation) instead of silently returning bit 0 / a wrong heap.
        for (uint32_t i = 0; i < 32; ++i) {
            if ((typeBits & (1u << i)) && properties == 0u) return i;
        }
        return 0xFFFFFFFFu;
    };

    const TargetDimensions dims = GetDimensions();
    size_t totalDriverVram = 0;

    auto createTexture = [&](uint32_t width, uint32_t height, uint32_t format,
                             uint32_t usage, uint32_t aspectMask, VulkanTextureResource& out,
                             uint32_t samples = kVkSampleCount1Bit) -> bool {
        MinimalVkImageCreateInfo imageInfo{};
        imageInfo.sType = kVkStructureTypeImageCreateInfo;
        imageInfo.imageType = kVkImageType2D;
        imageInfo.format = format;
        imageInfo.extent = { width, height, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = samples;
        imageInfo.tiling = kVkImageTilingOptimal;
        imageInfo.usage = usage;
        imageInfo.sharingMode = kVkSharingModeExclusive;
        imageInfo.initialLayout = kVkImageLayoutUndefined;

        void* image = nullptr;
        if (pfnCreateImage(vkDevice, &imageInfo, nullptr, &image) != 0 || !image) {
            return false;
        }

        MinimalVkMemoryRequirements memReqs{};
        pfnGetImageMemoryRequirements(vkDevice, image, &memReqs);

        MinimalVkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = kVkStructureTypeMemoryAllocateInfo;
        allocInfo.allocationSize = memReqs.size;
        allocInfo.memoryTypeIndex = findMemoryType(memReqs.memoryTypeBits, kVkMemoryPropertyDeviceLocalBit);

        void* memory = nullptr;
        if (pfnAllocateMemory(vkDevice, &allocInfo, nullptr, &memory) != 0 || !memory) {
            pfnDestroyImage(vkDevice, image, nullptr);
            return false;
        }

        if (pfnBindImageMemory(vkDevice, image, memory, 0) != 0) {
            pfnFreeMemory(vkDevice, memory, nullptr);
            pfnDestroyImage(vkDevice, image, nullptr);
            return false;
        }

        // Support true depth aspect mask if a native depth format is requested
        uint32_t barrierAspectMask = aspectMask;
        if (format == kVkFormatD16Unorm || format == kVkFormatD32Sfloat ||
            format == kVkFormatD16UnormS8Uint || format == kVkFormatD24UnormS8Uint ||
            format == kVkFormatD32SfloatS8Uint) {
            aspectMask = kVkImageAspectDepthBit;
            barrierAspectMask = GetBarrierDepthAspect(format, kVkImageAspectDepthBit);
        }

        MinimalVkImageViewCreateInfo viewInfo{};
        viewInfo.sType = kVkStructureTypeImageViewCreateInfo;
        viewInfo.image = image;
        viewInfo.viewType = kVkImageViewType2D;
        viewInfo.format = format;
        viewInfo.subresourceRange.aspectMask = aspectMask;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;

        void* view = nullptr;
        if (pfnCreateImageView(vkDevice, &viewInfo, nullptr, &view) != 0 || !view) {
            pfnFreeMemory(vkDevice, memory, nullptr);
            pfnDestroyImage(vkDevice, image, nullptr);
            return false;
        }

        totalDriverVram += memReqs.size;

        out.image = image;
        out.memory = memory;
        out.view = view;
        out.width = width;
        out.height = height;
        out.format = format;
        out.samples = samples;
        out.aspectMask = aspectMask;
        out.barrierAspectMask = barrierAspectMask;
        out.currentLayout = kVkImageLayoutUndefined;
        return true;
    };

    // 2x MSAA sampled inputs must NOT carry STORAGE_BIT (VUID-VkImageCreateInfo-samples-02258).
    constexpr uint32_t msaaInputUsage = kVkImageUsageSampledBit | kVkImageUsageTransferSrcBit |
                                        kVkImageUsageTransferDstBit | kVkImageUsageColorAttachmentBit;
    constexpr uint32_t msaaDepthUsage = kVkImageUsageSampledBit | kVkImageUsageTransferSrcBit |
                                        kVkImageUsageTransferDstBit | kVkImageUsageDepthStencilAttachmentBit;
    constexpr uint32_t colorUsage = kVkImageUsageSampledBit | kVkImageUsageStorageBit |
                                    kVkImageUsageTransferSrcBit | kVkImageUsageTransferDstBit;
    constexpr uint32_t depthUsage = kVkImageUsageSampledBit | kVkImageUsageStorageBit |
                                    kVkImageUsageTransferSrcBit | kVkImageUsageTransferDstBit;
    // Velocity mirrors the quarter-res MSAA sample count in 2x mode and is only
    // ever transfer-copied + sampled (sampler2DMS) — STORAGE_BIT on a multisampled
    // image is invalid (VUID-VkImageCreateInfo-samples-02258) and fails vkCreateImage
    // on strict drivers, which previously killed all RTM creation.
    constexpr uint32_t velocityUsage = kVkImageUsageSampledBit | kVkImageUsageTransferSrcBit |
                                       kVkImageUsageTransferDstBit;

    // 1. Create Quarter-Res 2x MSAA / 1x ASO Color, Depth, and Velocity targets
    // Binding 0 & 1 in cbr_reconstruct.comp sample these as sampler2DMS (2x MSAA) or sampler2D (1x ASO)
    uint32_t quarterSampleBit = (dims.msaaSamples == 1u) ? kVkSampleCount1Bit : kVkSampleCount2Bit;
    const uint32_t depthFormat = m_preferredVulkanDepthFormat.load(std::memory_order_acquire);
    if (quarterSampleBit == kVkSampleCount2Bit && vkPhysicalDevice) {
        // Defect #82: raw resolver first, loader symbol fallback (see above).
        auto pfnGetImgFmtProps = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
            rawResolver ? rawResolver(vkDevice, "vkGetPhysicalDeviceImageFormatProperties") : nullptr);
        if (!pfnGetImgFmtProps) {
            pfnGetImgFmtProps = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
                GetVulkanLoaderSymbol(vulkanModule, "vkGetPhysicalDeviceImageFormatProperties"));
        }
        if (pfnGetImgFmtProps) {
            MinimalVkImageFormatProperties qColorFmtProps{};
            MinimalVkImageFormatProperties qDepthFmtProps{};
            const bool qColorOk = (pfnGetImgFmtProps(vkPhysicalDevice, kVkFormatR16G16B16A16Sfloat,
                                                      kVkImageType2D, kVkImageTilingOptimal,
                                                      msaaInputUsage, 0u, &qColorFmtProps) == 0);
            const bool qDepthOk = (pfnGetImgFmtProps(vkPhysicalDevice, depthFormat,
                                                      kVkImageType2D, kVkImageTilingOptimal,
                                                      msaaDepthUsage, 0u, &qDepthFmtProps) == 0);
            if (qColorOk && qDepthOk) {
                const uint32_t sharedSamples = qColorFmtProps.sampleCounts & qDepthFmtProps.sampleCounts;
                if ((sharedSamples & kVkSampleCount2Bit) == 0u &&
                    (sharedSamples & kVkSampleCount4Bit) != 0u) {
                    // Defect #64: falling back to 4x while dims.msaaSamples
                    // stayed 2 desynced every copy/resolve sample count.
                    // Keep the fallback but SYNC the stored dimensions so
                    // CanCopy*/ValidateImageTransfer see the real count.
                    CBR_LOG_WARN("Physical device lacks VK_SAMPLE_COUNT_2_BIT for quarter targets; falling back to 4x MSAA with synced dimensions.");
                    quarterSampleBit = kVkSampleCount4Bit;
                    std::unique_lock<std::shared_mutex> lock(m_mutex);
                    m_dims.msaaSamples = 4u;
                } else if ((sharedSamples & kVkSampleCount2Bit) == 0u) {
                    CBR_LOG_ERROR("Physical device lacks 2x/4x MSAA for quarter targets; cannot create CBR targets (fail-open).");
                    DestroyVulkanResources();
                    return false;
                }
            }
        }
    }
    if (!createTexture(dims.quarterWidth, dims.quarterHeight, kVkFormatR16G16B16A16Sfloat,
                       msaaInputUsage, kVkImageAspectColorBit, m_vkResources.quarterColor, quarterSampleBit)) {
        CBR_LOG_ERROR("Failed to allocate device-local QuarterColor buffer (%ux samples)", dims.msaaSamples);
        DestroyVulkanResources();
        return false;
    }
    if (!createTexture(dims.quarterWidth, dims.quarterHeight, depthFormat,
                       msaaDepthUsage, kVkImageAspectDepthBit, m_vkResources.quarterDepth, quarterSampleBit)) {
        CBR_LOG_ERROR("Failed to allocate device-local QuarterDepth buffer (fmt=%u, %ux samples)", depthFormat, dims.msaaSamples);
        DestroyVulkanResources();
        return false;
    }
    if (!createTexture(dims.quarterWidth, dims.quarterHeight, kVkFormatR16G16Sfloat,
                       velocityUsage, kVkImageAspectColorBit, m_vkResources.velocity, quarterSampleBit)) {
        CBR_LOG_ERROR("Failed to allocate device-local Velocity buffer (R16G16_SFLOAT)");
        DestroyVulkanResources();
        return false;
    }

    // 2. Create Ping-Pong History Color (A & B). B10G11R11_UFLOAT_PACK32 halves
    // history traffic vs RGBA16F (4 vs 8 B/px read+write every frame), which is
    // the dominant bandwidth cost on shared-DDR4 iGPUs. It has no alpha channel:
    // history validity is signalled by the history-depth sentinel (-1 = cleared)
    // instead of the old alpha<0.5 check (see cbr_reconstruct.comp).
    for (int i = 0; i < 2; ++i) {
        if (!createTexture(dims.fullWidth, dims.fullHeight, kVkFormatB10G11R11UfloatPack32,
                           colorUsage, kVkImageAspectColorBit, m_vkResources.historyColor[i])) {
            CBR_LOG_ERROR("Failed to allocate device-local HistoryColor buffer [%d]", i);
            DestroyVulkanResources();
            return false;
        }
    }

    // 3. Create Ping-Pong History Depth (A & B)
    for (int i = 0; i < 2; ++i) {
        if (!createTexture(dims.fullWidth, dims.fullHeight, kVkFormatR32Sfloat,
                           depthUsage, kVkImageAspectColorBit, m_vkResources.historyDepth[i])) {
            CBR_LOG_ERROR("Failed to allocate device-local HistoryDepth buffer [%d]", i);
            DestroyVulkanResources();
            return false;
        }
    }

    // 4. Auxiliary full-res output targets omitted: reconstruction writes directly to alternating
    // history targets (Item M-06), saving ~95 MiB of device-local VRAM at 4K.
    m_vkResources.outputColor = {};
    m_vkResources.outputDepth = {};
    if (!createTexture(dims.quarterWidth, dims.quarterHeight, kVkFormatR16G16B16A16Sfloat,
                       colorUsage, kVkImageAspectColorBit, m_vkResources.swapchainGuide)) {
        CBR_LOG_ERROR("Failed to allocate device-local SwapchainGuide buffer");
        DestroyVulkanResources();
        return false;
    }
    // presentOut holds tonemapped LDR in [0,1] (Stage 2 output), so RGBA8
    // halves its write + blit traffic vs RGBA16F on bandwidth-bound devices.
    if (!createTexture(dims.fullWidth, dims.fullHeight, kVkFormatR8G8B8A8Unorm,
                       colorUsage, kVkImageAspectColorBit, m_vkResources.presentOut)) {
        CBR_LOG_ERROR("Failed to allocate device-local PresentOut buffer");
        DestroyVulkanResources();
        return false;
    }

    // 5. Create Linear & Point Samplers (Clamp-to-Edge)
    MinimalVkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = kVkStructureTypeSamplerCreateInfo;
    samplerInfo.magFilter = kVkFilterLinear;
    samplerInfo.minFilter = kVkFilterLinear;
    samplerInfo.mipmapMode = kVkSamplerMipmapModeLinear;
    samplerInfo.addressModeU = kVkSamplerAddressModeClampToEdge;
    samplerInfo.addressModeV = kVkSamplerAddressModeClampToEdge;
    samplerInfo.addressModeW = kVkSamplerAddressModeClampToEdge;
    samplerInfo.borderColor = kVkBorderColorFloatTransparentBlack;
    samplerInfo.maxLod = 1.0f;

    void* linearSampler = nullptr;
    if (pfnCreateSampler(vkDevice, &samplerInfo, nullptr, &linearSampler) != 0 || !linearSampler) {
        CBR_LOG_ERROR("CreateVulkanResources: failed to create linear sampler.");
        DestroyVulkanResources();
        return false;
    }
    m_vkResources.linearSampler = linearSampler;

    samplerInfo.magFilter = kVkFilterNearest;
    samplerInfo.minFilter = kVkFilterNearest;
    void* pointSampler = nullptr;
    if (pfnCreateSampler(vkDevice, &samplerInfo, nullptr, &pointSampler) != 0 || !pointSampler) {
        CBR_LOG_ERROR("CreateVulkanResources: failed to create point sampler.");
        DestroyVulkanResources();
        return false;
    }
    m_vkResources.pointSampler = pointSampler;

    m_totalAllocatedVramBytes.store(totalDriverVram);
    m_vkResourcesCreated.store(true);
    CBR_LOG_INFO("Vulkan device-local render targets & samplers instantiated (%ux%u). Driver VRAM: %.2f MiB (%.2f MB)",
                 dims.fullWidth, dims.fullHeight,
                 static_cast<double>(totalDriverVram) / (1024.0 * 1024.0),
                 static_cast<double>(totalDriverVram) / 1000000.0);
    return true;
}

void RenderTargetManager::DestroyVulkanResources() {
    if (!m_vkDevice) {
        // Defect #69/#62: never leave AreCreated()==true over dead handles,
        // and publish the empty set under the same lock snapshot readers use.
        {
            std::unique_lock<std::shared_mutex> lock(m_mutex);
            m_vkResources = {};
        }
        m_vkResourcesCreated.store(false, std::memory_order_release);
        return;
    }

    void* vulkanModule = GetVulkanLoaderModule();
    if (!vulkanModule) {
        {
            std::unique_lock<std::shared_mutex> lock(m_mutex);
            m_layoutByCmdBuffer.clear();
            m_layoutCbOrder.clear();
            m_vkResources = {};
        }
        m_vkResourcesCreated.store(false);
        m_vkDevice = nullptr;
        return;
    }

    RawVkDeviceProcFn rawResolver = m_rawVkDeviceProcFn.load(std::memory_order_acquire);
    auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetVulkanLoaderSymbol(vulkanModule, "vkGetDeviceProcAddr"));
    auto resolveDeviceFunc = [&](const char* name) -> void* {
        if (rawResolver && m_vkDevice) {
            void* p = rawResolver(m_vkDevice, name);
            if (p) return p;
        }
        if (!rawResolver && pfnGetDeviceProcAddr && m_vkDevice) {
            void* p = pfnGetDeviceProcAddr(m_vkDevice, name);
            if (p) return p;
        }
        return rawResolver ? nullptr : GetVulkanLoaderSymbol(vulkanModule, name);
    };

    auto pfnDeviceWaitIdle = reinterpret_cast<int (*)(void*)>(resolveDeviceFunc("vkDeviceWaitIdle"));
    if (m_vkDevice && pfnDeviceWaitIdle) {
        pfnDeviceWaitIdle(m_vkDevice);
    }

    auto pfnDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(resolveDeviceFunc("vkDestroyImage"));
    auto pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(resolveDeviceFunc("vkFreeMemory"));
    auto pfnDestroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(resolveDeviceFunc("vkDestroyImageView"));
    auto pfnDestroySampler = reinterpret_cast<PFN_vkDestroySampler>(resolveDeviceFunc("vkDestroySampler"));

    // Defect #62: snapshot the live set and publish the empty set under the
    // writer lock FIRST, so snapshot readers never observe half-destroyed
    // (torn view/image/memory) fields; the driver destroys below then run
    // on the private copy outside the lock (a concurrent snapshot simply
    // sees "no resources" and fails open).
    VulkanRenderTargetSet dying{};
    void* dyingDevice = m_vkDevice;
    {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        dying = m_vkResources;
    }
    {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        m_vkResources = {};
        m_layoutByCmdBuffer.clear();
        m_layoutCbOrder.clear();
    }
    m_vkResourcesCreated.store(false, std::memory_order_release);

    auto destroyTexture = [&](VulkanTextureResource& tex) {
        // Defect #69: view -> image -> memory (freeing memory of a live
        // image is a validation error / use-after-free).
        if (pfnDestroyImageView && tex.view) {
            pfnDestroyImageView(dyingDevice, tex.view, nullptr);
            tex.view = nullptr;
        }
        if (pfnDestroyImage && tex.image) {
            pfnDestroyImage(dyingDevice, tex.image, nullptr);
            tex.image = nullptr;
        }
        if (pfnFreeMemory && tex.memory) {
            pfnFreeMemory(dyingDevice, tex.memory, nullptr);
            tex.memory = nullptr;
        }
    };

    destroyTexture(dying.quarterColor);
    destroyTexture(dying.quarterDepth);
    destroyTexture(dying.velocity);
    for (int i = 0; i < 2; ++i) {
        destroyTexture(dying.historyColor[i]);
        destroyTexture(dying.historyDepth[i]);
    }
    destroyTexture(dying.outputColor);
    destroyTexture(dying.outputDepth);
    destroyTexture(dying.swapchainGuide);
    destroyTexture(dying.presentOut);

    if (pfnDestroySampler) {
        if (dying.linearSampler) {
            pfnDestroySampler(dyingDevice, dying.linearSampler, nullptr);
            dying.linearSampler = nullptr;
        }
        if (dying.pointSampler) {
            pfnDestroySampler(dyingDevice, dying.pointSampler, nullptr);
            dying.pointSampler = nullptr;
        }
    }

    m_vkDevice = nullptr;
    CBR_LOG_INFO("Vulkan render targets & samplers released.");
}

void RenderTargetManager::SetVulkanImageLayout(void* vkImage, uint32_t newLayout) {
    if (!vkImage) return;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    VulkanTextureResource* const targets[] = {
        &m_vkResources.quarterColor,
        &m_vkResources.quarterDepth,
        &m_vkResources.velocity,
        &m_vkResources.historyColor[0],
        &m_vkResources.historyColor[1],
        &m_vkResources.historyDepth[0],
        &m_vkResources.historyDepth[1],
        &m_vkResources.outputColor,
        &m_vkResources.outputDepth,
        &m_vkResources.swapchainGuide,
        &m_vkResources.presentOut
    };
    for (VulkanTextureResource* tex : targets) {
        if (tex->image == vkImage) {
            tex->currentLayout = newLayout;
        }
    }
}

void RenderTargetManager::SetVulkanImageLayoutForCmdBuffer(void* cmdBuffer, void* vkImage, uint32_t newLayout) {
    if (cmdBuffer && vkImage) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        if (m_layoutByCmdBuffer.find(cmdBuffer) == m_layoutByCmdBuffer.end()) {
            m_layoutCbOrder.push_back(cmdBuffer);
        }
        m_layoutByCmdBuffer[cmdBuffer][vkImage] = newLayout;
        // Defect #77: FIFO eviction of the oldest CBs instead of clearing the
        // whole map (which dropped live CBs' layouts to the global fallback).
        while (m_layoutByCmdBuffer.size() > 256u && !m_layoutCbOrder.empty()) {
            void* oldest = m_layoutCbOrder.front();
            m_layoutCbOrder.pop_front();
            if (oldest == cmdBuffer) {
                // Never evict the CB being written right now; rotate it to
                // the back so it stays tracked instead of losing its entry.
                m_layoutCbOrder.push_back(oldest);
                if (m_layoutCbOrder.size() <= 1u) break;
                continue;
            }
            m_layoutByCmdBuffer.erase(oldest);
        }
    }
    SetVulkanImageLayout(vkImage, newLayout); // global last-writer fallback
}

void RenderTargetManager::ResetVulkanCommandBufferLayouts(void* cmdBuffer) {
    if (!cmdBuffer) return;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_layoutByCmdBuffer.erase(cmdBuffer);
    // Keep the FIFO in[u]sync: a stale deque entry would later evict a live
    // re-inserted entry for the same (recycled) CB pointer.
    for (auto it = m_layoutCbOrder.begin(); it != m_layoutCbOrder.end();) {
        if (*it == cmdBuffer) it = m_layoutCbOrder.erase(it);
        else ++it;
    }
}

void RenderTargetManager::ForgetVulkanImageLayouts(void* vkImage) {
    if (!vkImage) return;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    for (auto& kv : m_layoutByCmdBuffer) {
        kv.second.erase(vkImage);
    }
}

uint32_t RenderTargetManager::GetVulkanImageLayoutForCmdBuffer(void* cmdBuffer, void* vkImage) const {
    if (cmdBuffer && vkImage) {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        auto it = m_layoutByCmdBuffer.find(cmdBuffer);
        if (it != m_layoutByCmdBuffer.end()) {
            auto iit = it->second.find(vkImage);
            if (iit != it->second.end()) return iit->second;
        }
    }
    return GetVulkanImageLayout(vkImage);
}

uint32_t RenderTargetManager::GetVulkanImageLayout(void* vkImage) const {
    if (!vkImage) return 0;
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    const VulkanTextureResource* const targets[] = {
        &m_vkResources.quarterColor,
        &m_vkResources.quarterDepth,
        &m_vkResources.velocity,
        &m_vkResources.historyColor[0],
        &m_vkResources.historyColor[1],
        &m_vkResources.historyDepth[0],
        &m_vkResources.historyDepth[1],
        &m_vkResources.outputColor,
        &m_vkResources.outputDepth,
        &m_vkResources.swapchainGuide,
        &m_vkResources.presentOut
    };
    for (const VulkanTextureResource* tex : targets) {
        if (tex->image == vkImage) {
            return tex->currentLayout;
        }
    }
    return 0;
}

bool RenderTargetManager::CreateDX12Resources(void* d3d12Device) {
    if (!d3d12Device) {
        return false;
    }
    // Defect #72 (DX12 mirror): refuse stale/default/zero extents before
    // destroying anything or touching the device (fail-open).
    if (!m_initialized.load(std::memory_order_acquire)) {
        CBR_LOG_ERROR("CreateDX12Resources called before RenderTargetManager::Initialize; refusing (fail-open).");
        return false;
    }
    {
        const TargetDimensions dimsNow = GetDimensions();
        if (dimsNow.fullWidth == 0u || dimsNow.fullHeight == 0u) {
            CBR_LOG_ERROR("CreateDX12Resources: zero target extent (%ux%u); refusing (fail-open).",
                          dimsNow.fullWidth, dimsNow.fullHeight);
            return false;
        }
    }

#if defined(_WIN32)
    DestroyDX12Resources();
    m_dx12Device = d3d12Device;

    void** vmt = *reinterpret_cast<void***>(d3d12Device);
    if (!vmt) {
        m_dx12Device = nullptr;
        return false;
    }

    // Verified ID3D12Device COM vtable indices (Item H-02)
    typedef long     (__stdcall *PFN_CreateDescriptorHeap)(void*, const MinimalD3D12DescriptorHeapDesc*, const GUID*, void**);
    typedef uint32_t (__stdcall *PFN_GetDescriptorHandleIncrementSize)(void*, uint32_t);
    typedef void     (__stdcall *PFN_CreateShaderResourceView)(void*, void*, const void*, MinimalD3D12CpuDescriptorHandle);
    typedef void     (__stdcall *PFN_CreateUnorderedAccessView)(void*, void*, void*, const void*, MinimalD3D12CpuDescriptorHandle);
    typedef void     (__stdcall *PFN_CreateSampler)(void*, const MinimalD3D12SamplerDesc*, MinimalD3D12CpuDescriptorHandle);
    typedef long     (__stdcall *PFN_CreateCommittedResource)(void*, const MinimalD3D12HeapProperties*, uint32_t,
                                                              const MinimalD3D12ResourceDesc*, uint32_t, const void*,
                                                              const GUID*, void**);

    auto pfnCreateHeap      = reinterpret_cast<PFN_CreateDescriptorHeap>(vmt[14]);
    auto pfnGetIncSize      = reinterpret_cast<PFN_GetDescriptorHandleIncrementSize>(vmt[15]);
    auto pfnCreateSRV       = reinterpret_cast<PFN_CreateShaderResourceView>(vmt[18]);
    auto pfnCreateUAV       = reinterpret_cast<PFN_CreateUnorderedAccessView>(vmt[19]);
    auto pfnCreateSampler   = reinterpret_cast<PFN_CreateSampler>(vmt[22]);
    auto pfnCreateCommitted = reinterpret_cast<PFN_CreateCommittedResource>(vmt[27]);

    if (!pfnCreateHeap || !pfnGetIncSize || !pfnCreateSRV || !pfnCreateUAV || !pfnCreateSampler || !pfnCreateCommitted) {
        CBR_LOG_ERROR("CreateDX12Resources: missing ID3D12Device vtable entries.");
        m_dx12Device = nullptr;
        return false;
    }

    static const GUID kIID_ID3D12Resource =
        { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
    static const GUID kIID_ID3D12DescriptorHeap =
        { 0x8efb471d, 0x616c, 0x4f49, { 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51 } };

    const TargetDimensions dims = GetDimensions();
    if (dims.quarterWidth == 0u || dims.quarterHeight == 0u || dims.fullWidth == 0u || dims.fullHeight == 0u) {
        m_dx12Device = nullptr;
        return false;
    }

    // Defect #62: publish under the writer lock for the whole field-assign
    // sequence below so snapshot readers (GetDX12Resources) never observe a
    // half-built set. Dims were fetched above (GetDimensions takes the
    // shared lock); nothing below re-acquires m_mutex.
    std::unique_lock<std::shared_mutex> publishLock(m_mutex);

    auto createTex = [&](uint32_t width, uint32_t height, uint32_t format,
                         uint32_t samples, uint32_t flags, uint32_t initialState,
                         DX12TextureResource& outTex) -> bool {
        MinimalD3D12HeapProperties heapProps{};
        heapProps.Type = kD3D12HeapTypeDefault;
        heapProps.CreationNodeMask = 1;
        heapProps.VisibleNodeMask = 1;

        MinimalD3D12ResourceDesc desc{};
        desc.Dimension = kD3D12ResourceDimensionTexture2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc = { samples, 0 };
        desc.Layout = kD3D12TextureLayoutUnknown;
        desc.Flags = flags;

        void* resource = nullptr;
        const long hr = pfnCreateCommitted(d3d12Device, &heapProps, 0, &desc, initialState,
                                           nullptr, &kIID_ID3D12Resource, &resource);
        if (hr < 0 || !resource) {
            return false;
        }
        outTex.resource = resource;
        outTex.width = width;
        outTex.height = height;
        outTex.format = format;
        outTex.samples = samples;
        outTex.currentState = initialState;
        m_dx12StateTracker.RecordCreate(resource, initialState);
        return true;
    };

    const uint32_t quarterSamples = (dims.msaaSamples == 1u) ? 1u : 2u;
    // Multisampled resources may only be created in (and sampled from via
    // resolve) the COMMON state; NON_PIXEL_SHADER_RESOURCE is invalid for
    // MSAA textures and CreateCommittedResource fails with E_INVALIDARG.
    const uint32_t quarterState = (quarterSamples > 1u) ? kD3D12ResourceStateCommon
                                                        : kD3D12ResourceStateNonPixelSRV;
    if (!createTex(dims.quarterWidth, dims.quarterHeight, kDxgiFormatR16G16B16A16Float,
                   quarterSamples, kD3D12ResourceFlagNone, quarterState,
                   m_dx12Resources.quarterColor) ||
        !createTex(dims.quarterWidth, dims.quarterHeight, kDxgiFormatR32Float,
                   quarterSamples, kD3D12ResourceFlagNone, quarterState,
                   m_dx12Resources.quarterDepth) ||
        !createTex(dims.quarterWidth, dims.quarterHeight, kDxgiFormatR16G16Float,
                   1, kD3D12ResourceFlagNone, kD3D12ResourceStateNonPixelSRV,
                   m_dx12Resources.velocity) ||
        !createTex(dims.fullWidth, dims.fullHeight, kDxgiFormatR16G16B16A16Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateNonPixelSRV,
                   m_dx12Resources.historyColor[0]) ||
        !createTex(dims.fullWidth, dims.fullHeight, kDxgiFormatR16G16B16A16Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateUAV,
                   m_dx12Resources.historyColor[1]) ||
        !createTex(dims.fullWidth, dims.fullHeight, kDxgiFormatR32Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateNonPixelSRV,
                   m_dx12Resources.historyDepth[0]) ||
        !createTex(dims.fullWidth, dims.fullHeight, kDxgiFormatR32Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateUAV,
                   m_dx12Resources.historyDepth[1]) ||
        !createTex(1, 1, kDxgiFormatR32Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateNonPixelSRV,
                   m_dx12Resources.dummyFloat) ||
        !createTex(1, 1, kDxgiFormatR16G16Float,
                   1, kD3D12ResourceFlagAllowUAV, kD3D12ResourceStateNonPixelSRV,
                   m_dx12Resources.dummyFloat2)) {
        // Item M-06: Auxiliary output storage color and depth omitted; direct ping-pong to history saves ~95 MiB at 4K.
        CBR_LOG_ERROR("CreateDX12Resources: failed to allocate one or more D3D12 textures.");
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }

    // Create shader-visible CBV/SRV/UAV heap (2 ping-pong sets x (5 SRVs + 2 UAVs) = 14 descriptors)
    MinimalD3D12DescriptorHeapDesc srvHeapDesc{};
    srvHeapDesc.Type = kD3D12DescriptorHeapTypeCbvSrvUav;
    srvHeapDesc.NumDescriptors = 14;
    srvHeapDesc.Flags = kD3D12DescriptorHeapFlagShaderVisible;

    if (pfnCreateHeap(d3d12Device, &srvHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.srvUavHeap) < 0 ||
        !m_dx12Resources.srvUavHeap) {
        CBR_LOG_ERROR("CreateDX12Resources: failed to create CBV_SRV_UAV descriptor heap.");
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }

    // Create shader-visible Sampler heap (s0 = LinearClamp, s1 = PointClamp)
    MinimalD3D12DescriptorHeapDesc samplerHeapDesc{};
    samplerHeapDesc.Type = kD3D12DescriptorHeapTypeSampler;
    samplerHeapDesc.NumDescriptors = 2;
    samplerHeapDesc.Flags = kD3D12DescriptorHeapFlagShaderVisible;

    if (pfnCreateHeap(d3d12Device, &samplerHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.samplerHeap) < 0 ||
        !m_dx12Resources.samplerHeap) {
        CBR_LOG_ERROR("CreateDX12Resources: failed to create SAMPLER descriptor heap.");
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }

    // RTV heap for the P0-4 MSAA blit target (one per frame slot).
    MinimalD3D12DescriptorHeapDesc rtvHeapDesc{};
    rtvHeapDesc.Type = 1; // D3D12_DESCRIPTOR_HEAP_TYPE_RTV
    rtvHeapDesc.NumDescriptors = kDx12FramesInFlight;
    rtvHeapDesc.Flags = 0;
    if (pfnCreateHeap(d3d12Device, &rtvHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.rtvHeap) < 0 ||
        !m_dx12Resources.rtvHeap) {
        CBR_LOG_ERROR("CreateDX12Resources: failed to create RTV descriptor heap.");
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }
    {
        void** rtvHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.rtvHeap);
        if (!rtvHeapVmt || !rtvHeapVmt[9]) {
            publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
            DestroyDX12Resources();
            return false;
        }
        MinimalD3D12CpuDescriptorHandle rtvCpuStart{};
        typedef MinimalD3D12CpuDescriptorHandle* (__stdcall *PFN_GetCpuStartRtv)(void*, MinimalD3D12CpuDescriptorHandle*);
        reinterpret_cast<PFN_GetCpuStartRtv>(rtvHeapVmt[9])(m_dx12Resources.rtvHeap, &rtvCpuStart);
        m_dx12Resources.rtvCpuBase = rtvCpuStart.ptr;
        m_dx12Resources.rtvDescriptorIncrement = pfnGetIncSize(d3d12Device, 1u);
    }

    // Per-frame scratch CBV/SRV/UAV heap for zero-copy game-resource views
    // (FSR 2 temporal inputs/output history and MSAA captured attachments).
    // Slices are rewritten only after their fence slot retires; see
    // ReconstructionPass::IsDX12SlotRetired.
    MinimalD3D12DescriptorHeapDesc scratchHeapDesc{};
    scratchHeapDesc.Type = kD3D12DescriptorHeapTypeCbvSrvUav;
    scratchHeapDesc.NumDescriptors = kDx12FramesInFlight * kDx12ScratchDescriptorsPerFrame;
    scratchHeapDesc.Flags = kD3D12DescriptorHeapFlagShaderVisible;
    if (pfnCreateHeap(d3d12Device, &scratchHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.scratchHeap) < 0 ||
        !m_dx12Resources.scratchHeap) {
        CBR_LOG_ERROR("CreateDX12Resources: failed to create scratch CBV/SRV/UAV descriptor heap.");
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }

    // MSVC x64 C++ COM ABI: struct-returning GetCPUDescriptorHandleForHeapStart/GPU use explicit out-pointer in rdx
    typedef MinimalD3D12CpuDescriptorHandle* (__stdcall *PFN_GetCpuStart)(void*, MinimalD3D12CpuDescriptorHandle*);
    typedef MinimalD3D12GpuDescriptorHandle* (__stdcall *PFN_GetGpuStart)(void*, MinimalD3D12GpuDescriptorHandle*);

    void** srvHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.srvUavHeap);
    void** sampHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.samplerHeap);
    if (!srvHeapVmt || !sampHeapVmt || !srvHeapVmt[9] || !srvHeapVmt[10] || !sampHeapVmt[9] || !sampHeapVmt[10]) {
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }

    MinimalD3D12CpuDescriptorHandle srvCpuStart{};
    MinimalD3D12GpuDescriptorHandle srvGpuStart{};
    reinterpret_cast<PFN_GetCpuStart>(srvHeapVmt[9])(m_dx12Resources.srvUavHeap, &srvCpuStart);
    reinterpret_cast<PFN_GetGpuStart>(srvHeapVmt[10])(m_dx12Resources.srvUavHeap, &srvGpuStart);

    MinimalD3D12CpuDescriptorHandle sampCpuStart{};
    MinimalD3D12GpuDescriptorHandle sampGpuStart{};
    reinterpret_cast<PFN_GetCpuStart>(sampHeapVmt[9])(m_dx12Resources.samplerHeap, &sampCpuStart);
    reinterpret_cast<PFN_GetGpuStart>(sampHeapVmt[10])(m_dx12Resources.samplerHeap, &sampGpuStart);

    void** scratchHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.scratchHeap);
    if (!scratchHeapVmt || !scratchHeapVmt[9] || !scratchHeapVmt[10]) {
        publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
        DestroyDX12Resources();
        return false;
    }
    MinimalD3D12CpuDescriptorHandle scratchCpuStart{};
    MinimalD3D12GpuDescriptorHandle scratchGpuStart{};
    reinterpret_cast<PFN_GetCpuStart>(scratchHeapVmt[9])(m_dx12Resources.scratchHeap, &scratchCpuStart);
    reinterpret_cast<PFN_GetGpuStart>(scratchHeapVmt[10])(m_dx12Resources.scratchHeap, &scratchGpuStart);
    m_dx12Resources.scratchCpuBase = scratchCpuStart.ptr;
    m_dx12Resources.scratchGpuBase = scratchGpuStart.ptr;
    m_dx12Resources.scratchDescriptorIncrement = pfnGetIncSize(d3d12Device, kD3D12DescriptorHeapTypeCbvSrvUav);

    const uint32_t srvInc  = pfnGetIncSize(d3d12Device, kD3D12DescriptorHeapTypeCbvSrvUav);
    const uint32_t sampInc = pfnGetIncSize(d3d12Device, kD3D12DescriptorHeapTypeSampler);

    auto cpuAt = [&](uint32_t slot) -> MinimalD3D12CpuDescriptorHandle {
        return { srvCpuStart.ptr + static_cast<size_t>(slot) * srvInc };
    };

    // Populate ping-pong sets: setIdx=0 reads A(0)/writes B(1); setIdx=1 reads B(1)/writes A(0)
    for (uint32_t setIdx = 0; setIdx < 2; ++setIdx) {
        const uint32_t readIdx = setIdx;
        const uint32_t writeIdx = 1u - setIdx;
        const uint32_t baseSlot = setIdx * 7u;

        pfnCreateSRV(d3d12Device, m_dx12Resources.quarterColor.resource, nullptr, cpuAt(baseSlot + 0u));
        pfnCreateSRV(d3d12Device, m_dx12Resources.quarterDepth.resource, nullptr, cpuAt(baseSlot + 1u));
        pfnCreateSRV(d3d12Device, m_dx12Resources.historyColor[readIdx].resource, nullptr, cpuAt(baseSlot + 2u));
        pfnCreateSRV(d3d12Device, m_dx12Resources.historyDepth[readIdx].resource, nullptr, cpuAt(baseSlot + 3u));
        pfnCreateSRV(d3d12Device, m_dx12Resources.velocity.resource, nullptr, cpuAt(baseSlot + 4u));
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyColor[writeIdx].resource, nullptr, nullptr, cpuAt(baseSlot + 5u));
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyDepth[writeIdx].resource, nullptr, nullptr, cpuAt(baseSlot + 6u));

        m_dx12Resources.srvGpuHandle[setIdx] = srvGpuStart.ptr + static_cast<uint64_t>(baseSlot) * srvInc;
        m_dx12Resources.uavGpuHandle[setIdx] = srvGpuStart.ptr + static_cast<uint64_t>(baseSlot + 5u) * srvInc;
    }

    // Populate LinearClamp (s0) & PointClamp (s1) samplers
    MinimalD3D12SamplerDesc linearSamp{};
    linearSamp.Filter = kD3D12FilterMinMagMipLinear;
    linearSamp.AddressU = kD3D12TextureAddressClamp;
    linearSamp.AddressV = kD3D12TextureAddressClamp;
    linearSamp.AddressW = kD3D12TextureAddressClamp;
    linearSamp.MaxAnisotropy = 1;
    linearSamp.ComparisonFunc = kD3D12ComparisonNever;
    linearSamp.MaxLOD = 1.0f;
    pfnCreateSampler(d3d12Device, &linearSamp, { sampCpuStart.ptr });

    MinimalD3D12SamplerDesc pointSamp = linearSamp;
    pointSamp.Filter = kD3D12FilterMinMagMipPoint;
    pfnCreateSampler(d3d12Device, &pointSamp, { sampCpuStart.ptr + sampInc });

    m_dx12Resources.samplerGpuHandle = sampGpuStart.ptr;

    // Shader-visible UAV heap dedicated to ClearUnorderedAccessViewFloat
    // (history/dummy zeroing; cleared depth 0.0 linearizes safely downstream).
    {
        MinimalD3D12DescriptorHeapDesc clearHeapDesc{};
        clearHeapDesc.Type = kD3D12DescriptorHeapTypeCbvSrvUav;
        clearHeapDesc.NumDescriptors = 6;
        clearHeapDesc.Flags = kD3D12DescriptorHeapFlagShaderVisible;
        if (pfnCreateHeap(d3d12Device, &clearHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.clearHeap) < 0 ||
            !m_dx12Resources.clearHeap) {
            CBR_LOG_ERROR("CreateDX12Resources: failed to create clear UAV heap.");
            publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
            DestroyDX12Resources();
            return false;
        }
        void** clearHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.clearHeap);
        if (!clearHeapVmt || !clearHeapVmt[9]) {
            publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
            DestroyDX12Resources();
            return false;
        }
        MinimalD3D12CpuDescriptorHandle clearCpuStart{};
        MinimalD3D12GpuDescriptorHandle clearGpuStart{};
        reinterpret_cast<PFN_GetCpuStart>(clearHeapVmt[9])(m_dx12Resources.clearHeap, &clearCpuStart);
        reinterpret_cast<PFN_GetGpuStart>(clearHeapVmt[10])(m_dx12Resources.clearHeap, &clearGpuStart);
        m_dx12Resources.clearCpuBase = clearCpuStart.ptr;
        m_dx12Resources.clearGpuBase = clearGpuStart.ptr;
        m_dx12Resources.clearDescriptorIncrement = pfnGetIncSize(d3d12Device, kD3D12DescriptorHeapTypeCbvSrvUav);
        auto clearCpuAt = [&clearCpuStart, this](uint32_t slot) -> MinimalD3D12CpuDescriptorHandle {
            return { clearCpuStart.ptr + static_cast<size_t>(slot) *
                      m_dx12Resources.clearDescriptorIncrement };
        };
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyColor[0].resource, nullptr, nullptr, clearCpuAt(0));
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyColor[1].resource, nullptr, nullptr, clearCpuAt(1));
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyDepth[0].resource, nullptr, nullptr, clearCpuAt(2));
        pfnCreateUAV(d3d12Device, m_dx12Resources.historyDepth[1].resource, nullptr, nullptr, clearCpuAt(3));
        pfnCreateUAV(d3d12Device, m_dx12Resources.dummyFloat.resource, nullptr, nullptr, clearCpuAt(4));
        pfnCreateUAV(d3d12Device, m_dx12Resources.dummyFloat2.resource, nullptr, nullptr, clearCpuAt(5));

        // Mirror heap (non-shader-visible) supplying the CPU handles.
        {
            MinimalD3D12DescriptorHeapDesc cpuHeapDesc{};
            cpuHeapDesc.Type = kD3D12DescriptorHeapTypeCbvSrvUav;
            cpuHeapDesc.NumDescriptors = 6;
            cpuHeapDesc.Flags = kD3D12DescriptorHeapFlagNone;
            if (pfnCreateHeap(d3d12Device, &cpuHeapDesc, &kIID_ID3D12DescriptorHeap, &m_dx12Resources.clearCpuHeap) < 0 ||
                !m_dx12Resources.clearCpuHeap) {
                CBR_LOG_ERROR("CreateDX12Resources: failed to create clear CPU UAV heap.");
                publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
                DestroyDX12Resources();
                return false;
            }
            void** cpuHeapVmt = *reinterpret_cast<void***>(m_dx12Resources.clearCpuHeap);
            if (!cpuHeapVmt || !cpuHeapVmt[9]) {
                publishLock.unlock(); // DestroyDX12Resources re-acquires m_mutex to publish
                DestroyDX12Resources();
                return false;
            }
            MinimalD3D12CpuDescriptorHandle cpuHeapStart{};
            reinterpret_cast<PFN_GetCpuStart>(cpuHeapVmt[9])(m_dx12Resources.clearCpuHeap, &cpuHeapStart);
            m_dx12Resources.clearCpuBase = cpuHeapStart.ptr;
            auto cpuMirrorAt = [&cpuHeapStart, this](uint32_t slot) -> MinimalD3D12CpuDescriptorHandle {
                return { cpuHeapStart.ptr + static_cast<size_t>(slot) *
                          m_dx12Resources.clearDescriptorIncrement };
            };
            pfnCreateUAV(d3d12Device, m_dx12Resources.historyColor[0].resource, nullptr, nullptr, cpuMirrorAt(0));
            pfnCreateUAV(d3d12Device, m_dx12Resources.historyColor[1].resource, nullptr, nullptr, cpuMirrorAt(1));
            pfnCreateUAV(d3d12Device, m_dx12Resources.historyDepth[0].resource, nullptr, nullptr, cpuMirrorAt(2));
            pfnCreateUAV(d3d12Device, m_dx12Resources.historyDepth[1].resource, nullptr, nullptr, cpuMirrorAt(3));
            pfnCreateUAV(d3d12Device, m_dx12Resources.dummyFloat.resource, nullptr, nullptr, cpuMirrorAt(4));
            pfnCreateUAV(d3d12Device, m_dx12Resources.dummyFloat2.resource, nullptr, nullptr, cpuMirrorAt(5));
        }
        m_dx12Resources.historyNeedsClear = true;
    }

    m_dx12ResourcesCreated.store(true);
    CBR_LOG_INFO("DX12 device-local render targets & ping-pong descriptor heaps created (%ux%u).", dims.fullWidth, dims.fullHeight);
    return true;
#else
    (void)d3d12Device;
    return false;
#endif
}

void RenderTargetManager::DestroyDX12Resources() {
    // Defect #62: capture + publish the empty set under the writer lock
    // FIRST, then release COM pointers from locals. Snapshot readers can
    // therefore never copy a pointer that is being released underneath
    // them. (Tracker entries for own resources are erased after publish;
    // game-resource entries intentionally survive — they outlive our
    // allocations and remain valid StateBefore sources.)
    void* ownResources[] = {
        m_dx12Resources.quarterColor.resource,
        m_dx12Resources.quarterDepth.resource,
        m_dx12Resources.velocity.resource,
        m_dx12Resources.historyColor[0].resource,
        m_dx12Resources.historyColor[1].resource,
        m_dx12Resources.historyDepth[0].resource,
        m_dx12Resources.historyDepth[1].resource,
        m_dx12Resources.outputColor.resource,
        m_dx12Resources.outputDepth.resource,
        m_dx12Resources.dummyFloat.resource,
        m_dx12Resources.dummyFloat2.resource
    };
    void* heapPtrs[] = {
        m_dx12Resources.srvUavHeap,
        m_dx12Resources.samplerHeap,
        m_dx12Resources.scratchHeap,
        m_dx12Resources.rtvHeap
    };
    {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        m_dx12Resources = {};
        m_dx12ResourcesCreated.store(false);
        m_dx12Device = nullptr;
    }
    for (void* res : ownResources) {
        if (res) m_dx12StateTracker.Erase(res);
    }
#if defined(_WIN32)
    for (void*& res : ownResources) {
        ReleaseD3D12Com(res);
    }
    for (void*& heap : heapPtrs) {
        ReleaseD3D12Com(heap);
    }
#endif
}

void RenderTargetManager::SetDX12ResourceState(void* d3d12Resource, uint32_t newState) {
    if (!d3d12Resource) return;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    DX12TextureResource* const targets[] = {
        &m_dx12Resources.quarterColor,
        &m_dx12Resources.quarterDepth,
        &m_dx12Resources.velocity,
        &m_dx12Resources.historyColor[0],
        &m_dx12Resources.historyColor[1],
        &m_dx12Resources.historyDepth[0],
        &m_dx12Resources.historyDepth[1],
        &m_dx12Resources.outputColor,
        &m_dx12Resources.outputDepth,
        &m_dx12Resources.dummyFloat,
        &m_dx12Resources.dummyFloat2
    };
    for (DX12TextureResource* tex : targets) {
        if (tex->resource == d3d12Resource) {
            tex->currentState = newState;
            m_dx12StateTracker.RecordState(d3d12Resource, newState);
        }
    }
}

uint32_t RenderTargetManager::GetDX12ResourceState(void* d3d12Resource) const {
    if (!d3d12Resource) return 0;
    std::shared_lock<std::shared_mutex> lock(m_mutex);
    const DX12TextureResource* const targets[] = {
        &m_dx12Resources.quarterColor,
        &m_dx12Resources.quarterDepth,
        &m_dx12Resources.velocity,
        &m_dx12Resources.historyColor[0],
        &m_dx12Resources.historyColor[1],
        &m_dx12Resources.historyDepth[0],
        &m_dx12Resources.historyDepth[1],
        &m_dx12Resources.outputColor,
        &m_dx12Resources.outputDepth,
        &m_dx12Resources.dummyFloat,
        &m_dx12Resources.dummyFloat2
    };
    for (const DX12TextureResource* tex : targets) {
        if (tex->resource == d3d12Resource) {
            return tex->currentState;
        }
    }
    return 0;
}

void RenderTargetManager::RecordDX12ResourceCreate(void* resource, uint32_t initialState) {
    m_dx12StateTracker.RecordCreate(resource, initialState);
}

void RenderTargetManager::RecordDX12ResourceBarrier(void* resource, uint32_t subresource, uint32_t stateAfter, uint32_t barrierFlags) {
    m_dx12StateTracker.RecordTransition(resource, subresource, stateAfter, barrierFlags);
    // Keep own-resource currentState mirrors in sync for game-barrier hooks that
    // touch our allocations (defensive; normally only game resources arrive here).
    if (resource) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        DX12TextureResource* const targets[] = {
            &m_dx12Resources.quarterColor,
            &m_dx12Resources.quarterDepth,
            &m_dx12Resources.velocity,
            &m_dx12Resources.historyColor[0],
            &m_dx12Resources.historyColor[1],
            &m_dx12Resources.historyDepth[0],
            &m_dx12Resources.historyDepth[1],
            &m_dx12Resources.outputColor,
            &m_dx12Resources.outputDepth,
            &m_dx12Resources.dummyFloat,
            &m_dx12Resources.dummyFloat2
        };
        for (DX12TextureResource* tex : targets) {
            if (tex->resource == resource && subresource == kDx12AllSubresources &&
                (barrierFlags & kDx12BarrierFlagBeginOnly) == 0u) {
                tex->currentState = stateAfter;
            }
        }
    }
}

bool RenderTargetManager::HasDX12TrackedState(void* resource) const {
    return m_dx12StateTracker.Has(resource);
}

uint32_t RenderTargetManager::GetDX12TrackedState(void* resource, uint32_t subresource) const {
    return m_dx12StateTracker.GetState(resource, subresource);
}

void RenderTargetManager::EraseDX12TrackedState(void* resource) {
    m_dx12StateTracker.Erase(resource);
}

void RenderTargetManager::RecordDX12ResourceMetadata(void* resource, const DX12ResourceMeta& meta) {
    if (!resource) return;
    std::unique_lock<std::shared_mutex> lock(m_dx12MetaMutex);
    m_dx12ResourceMeta[resource] = meta;
}

bool RenderTargetManager::LookupDX12ResourceMetadata(void* resource, DX12ResourceMeta& outMeta) const {
    if (!resource) return false;
    std::shared_lock<std::shared_mutex> lock(m_dx12MetaMutex);
    const auto it = m_dx12ResourceMeta.find(resource);
    if (it == m_dx12ResourceMeta.end()) return false;
    outMeta = it->second;
    return true;
}

void RenderTargetManager::EraseDX12ResourceMetadata(void* resource) {
    if (!resource) return;
    std::unique_lock<std::shared_mutex> lock(m_dx12MetaMutex);
    m_dx12ResourceMeta.erase(resource);
}

void RenderTargetManager::SetDX12CapturedAttachments(const DX12CapturedAttachments& captured) {
    std::unique_lock<std::shared_mutex> lock(m_dx12CapturedMutex);
    m_dx12Captured = captured;
}

void RenderTargetManager::ClearDX12CapturedAttachments() {
    std::unique_lock<std::shared_mutex> lock(m_dx12CapturedMutex);
    m_dx12Captured = {};
}

DX12CapturedAttachments RenderTargetManager::GetDX12CapturedAttachments() const {
    std::shared_lock<std::shared_mutex> lock(m_dx12CapturedMutex);
    return m_dx12Captured;
}

bool RenderTargetManager::IsTargetInterceptCandidate(uint32_t width, uint32_t height, uint32_t format) const {
    if (!m_initialized.load()) return false;
    (void)format;
    const TargetDimensions dims = GetDimensions();
    return (width == dims.fullWidth) && (height == dims.fullHeight);
}

bool RenderTargetManager::IsQuarterPassCandidate(uint32_t width, uint32_t height) const {
    if (!m_initialized.load()) return false;
    const TargetDimensions dims = GetDimensions();
    return (width == dims.quarterWidth && height == dims.quarterHeight);
}

bool RenderTargetManager::IsVulkanDepthFormat(int32_t format) {
    // VK_FORMAT_D16_UNORM (124)..X8_D24 (125)..D32 (126), D16_S8 (128)..D32_S8 (130); exclude 127 = S8_UINT (stencil-only)
    return (format >= 124 && format <= 126) || (format >= 128 && format <= 130);
}

bool RenderTargetManager::IsDepthCopyFormatCompatible(uint32_t srcFormat, uint32_t dstFormat) {
    if (srcFormat == 0u || dstFormat == 0u) return false;
    if (srcFormat == dstFormat) return true;
    // Vulkan VUID-vkCmdCopyImage-srcImage-01548: depth/stencil image copies require identical formats.
    if (IsVulkanDepthFormat(static_cast<int32_t>(srcFormat)) ||
        IsVulkanDepthFormat(static_cast<int32_t>(dstFormat))) {
        return false;
    }
    return false;
}

bool RenderTargetManager::IsColorCopyFormatCompatible(uint32_t srcFormat, uint32_t dstFormat) {
    if (srcFormat == 0u || dstFormat == 0u) return false;
    if (IsVulkanDepthFormat(static_cast<int32_t>(srcFormat)) ||
        IsVulkanDepthFormat(static_cast<int32_t>(dstFormat))) {
        return false;
    }
    // vkCmdCopyImage performs raw bitwise transfer without numeric conversion; require exact format match (C-05).
    return srcFormat == dstFormat;
}

bool RenderTargetManager::ValidateImageTransfer(const VulkanImageMetadata& srcMeta,
                                                const VulkanImageMetadata& dstMeta,
                                                bool isBlit) {
    // Defect #63: on the COPY path, unknown-format metadata (untracked/
    // pre-hook images) must fail closed — format==0 previously skipped every
    // class/sample check and the copy proceeded illegally. The BLIT path
    // keeps its documented tolerance for unknown dst metadata (hardware
    // format conversion; ShouldBlit... relies on it for untracked scene
    // targets), with known-value checks still applied below.
    if (!isBlit && (srcMeta.format == 0u || dstMeta.format == 0u)) {
        return false;
    }
    // 1. Usage flags (Item H-07): verify TRANSFER_SRC_BIT and TRANSFER_DST_BIT when usage is known
    if (srcMeta.usage != 0u && (srcMeta.usage & kVkImageUsageTransferSrcBit) == 0u) {
        return false;
    }
    if (dstMeta.usage != 0u && (dstMeta.usage & kVkImageUsageTransferDstBit) == 0u) {
        return false;
    }

    const bool srcIsDepth = (srcMeta.format != 0u) && IsVulkanDepthFormat(static_cast<int32_t>(srcMeta.format));
    const bool dstIsDepth = (dstMeta.format != 0u) && IsVulkanDepthFormat(static_cast<int32_t>(dstMeta.format));

    if (isBlit) {
        // vkCmdBlitImage converts color formats in hardware, but forbids multisampled or depth images (C-06).
        if (srcMeta.samples > kVkSampleCount1Bit || dstMeta.samples > kVkSampleCount1Bit) {
            return false;
        }
        if (srcIsDepth || dstIsDepth) {
            return false;
        }
        // Source extent must cover the blit region [0..dstWidth, 0..dstHeight] (F-02 / VUID-vkCmdBlitImage-srcOffset-00244).
        if (srcMeta.width > 0u && dstMeta.width > 0u && srcMeta.width < dstMeta.width) {
            return false;
        }
        if (srcMeta.height > 0u && dstMeta.height > 0u && srcMeta.height < dstMeta.height) {
            return false;
        }
        return true;
    } else {
        // vkCmdCopyImage:
        // Matching sample count (VUID-vkCmdCopyImage-samples-00140)
        if (srcMeta.samples != 0u && dstMeta.samples != 0u && srcMeta.samples != dstMeta.samples) {
            return false;
        }
        // Dimensions check: src bounds must satisfy required destination bounds
        if (srcMeta.width > 0u && dstMeta.width > 0u && srcMeta.width < dstMeta.width) {
            return false;
        }
        if (srcMeta.height > 0u && dstMeta.height > 0u && srcMeta.height < dstMeta.height) {
            return false;
        }
        // Format compatibility across depth or color classes
        if (srcIsDepth || dstIsDepth) {
            if (srcMeta.format != 0u && dstMeta.format != 0u) {
                return IsDepthCopyFormatCompatible(srcMeta.format, dstMeta.format);
            }
            return srcIsDepth == dstIsDepth;
        }
        if (srcMeta.format != 0u && dstMeta.format != 0u) {
            return IsColorCopyFormatCompatible(srcMeta.format, dstMeta.format);
        }
        return true;
    }
}

bool RenderTargetManager::CanCopyToQuarterColor(const VulkanImageMetadata& srcMeta) const {
    if (!m_initialized.load()) return false;
    const TargetDimensions dims = GetDimensions();
    if (dims.quarterWidth == 0u || dims.quarterHeight == 0u) return false;

    VulkanImageMetadata dstMeta{};
    dstMeta.width = dims.quarterWidth;
    dstMeta.height = dims.quarterHeight;
    dstMeta.samples = dims.msaaSamples;
    dstMeta.format = kVkFormatR16G16B16A16Sfloat;
    dstMeta.usage = kVkImageUsageTransferDstBit;

    const bool useBlit = (dims.msaaSamples == 1u && srcMeta.format != 0u && srcMeta.format != kVkFormatR16G16B16A16Sfloat);
    return ValidateImageTransfer(srcMeta, dstMeta, useBlit);
}

bool RenderTargetManager::CanCopyToQuarterDepth(const VulkanImageMetadata& srcMeta) const {
    if (!m_initialized.load()) return false;
    const TargetDimensions dims = GetDimensions();
    if (dims.quarterWidth == 0u || dims.quarterHeight == 0u) return false;

    const uint32_t allocatedDepthFmt = (m_vkResources.quarterDepth.format != 0u)
        ? m_vkResources.quarterDepth.format
        : m_preferredVulkanDepthFormat.load(std::memory_order_acquire);

    VulkanImageMetadata dstMeta{};
    dstMeta.width = dims.quarterWidth;
    dstMeta.height = dims.quarterHeight;
    dstMeta.samples = dims.msaaSamples;
    dstMeta.format = allocatedDepthFmt;
    dstMeta.usage = kVkImageUsageTransferDstBit;

    return ValidateImageTransfer(srcMeta, dstMeta, false /* isBlit */);
}

bool RenderTargetManager::CanCopyToVelocity(const VulkanImageMetadata& srcMeta) const {
    if (!m_initialized.load()) return false;
    const TargetDimensions dims = GetDimensions();
    if (dims.quarterWidth == 0u || dims.quarterHeight == 0u) return false;

    // The allocated velocity target mirrors the quarter-res sample count
    // (dims.msaaSamples), not 1x — validate against the real allocation.
    VulkanImageMetadata dstMeta{};
    dstMeta.width = dims.quarterWidth;
    dstMeta.height = dims.quarterHeight;
    dstMeta.samples = dims.msaaSamples;
    dstMeta.format = kVkFormatR16G16Sfloat;
    dstMeta.usage = kVkImageUsageTransferDstBit;

    const bool useBlit = (dims.msaaSamples == 1u && srcMeta.samples <= kVkSampleCount1Bit && srcMeta.format != 0u && srcMeta.format != kVkFormatR16G16Sfloat);
    return ValidateImageTransfer(srcMeta, dstMeta, useBlit);
}

bool RenderTargetManager::CanResolveToVelocity(const VulkanImageMetadata& srcMeta) const {
    if (!m_initialized.load()) return false;
    const TargetDimensions dims = GetDimensions();
    if (dims.quarterWidth == 0u || dims.quarterHeight == 0u) return false;
    if (srcMeta.usage != 0u && (srcMeta.usage & kVkImageUsageTransferSrcBit) == 0u) {
        return false;
    }
    if (srcMeta.samples <= kVkSampleCount1Bit) {
        return false;
    }
    // vkCmdResolveImage requires a single-sample destination; the allocated velocity
    // target mirrors dims.msaaSamples, so resolve is only valid in 1x mode.
    if (dims.msaaSamples != 1u) {
        return false;
    }
    if (srcMeta.width > 0u && srcMeta.width < dims.quarterWidth) {
        return false;
    }
    if (srcMeta.height > 0u && srcMeta.height < dims.quarterHeight) {
        return false;
    }
    // vkCmdResolveImage requires matching format with the 1x R16G16_SFLOAT velocity target
    return (srcMeta.format == 0u || srcMeta.format == kVkFormatR16G16Sfloat);
}

bool RenderTargetManager::ShouldBlitReconstructionToSceneColor(const void* gameColorImage,
                                                               bool isSwapchainBackbuffer,
                                                               uint32_t passWidth,
                                                               uint32_t passHeight,
                                                               const VulkanImageMetadata& dstMeta) const {
    if (!m_initialized.load() || !gameColorImage || isSwapchainBackbuffer) {
        return false;
    }
    const TargetDimensions dims = GetDimensions();
    if (passWidth < dims.fullWidth || passHeight < dims.fullHeight) {
        return false;
    }
    if (dstMeta.width > 0u && dstMeta.height > 0u) {
        if (dstMeta.width < dims.fullWidth || dstMeta.height < dims.fullHeight) {
            return false;
        }
    }

    VulkanImageMetadata srcMeta{};
    srcMeta.width = dims.fullWidth;
    srcMeta.height = dims.fullHeight;
    srcMeta.samples = kVkSampleCount1Bit;
    srcMeta.format = kVkFormatB10G11R11UfloatPack32;
    srcMeta.usage = kVkImageUsageTransferSrcBit;

    return ValidateImageTransfer(srcMeta, dstMeta, true /* isBlit */);
}

} // namespace cbr
