#pragma once

#include <atomic>
#include <deque>
#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "cbr/dx12_support.h"

namespace cbr {

struct TargetDimensions {
    uint32_t fullWidth{ 3840 };
    uint32_t fullHeight{ 2160 };
    uint32_t quarterWidth{ 1920 };
    uint32_t quarterHeight{ 1080 };
    uint32_t msaaSamples{ 2 };
    float    invFullWidth{ 1.0f / 3840.0f };
    float    invFullHeight{ 1.0f / 2160.0f };
};

struct VulkanTextureResource {
    void*    image{ nullptr };
    void*    memory{ nullptr };
    void*    view{ nullptr };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t format{ 0 };
    uint32_t samples{ 1 };
    uint32_t aspectMask{ 1 };     // VK_IMAGE_ASPECT_COLOR_BIT (used for VkImageView & vkCmdCopyImage)
    uint32_t barrierAspectMask{ 1 }; // Combined DEPTH|STENCIL for VkImageMemoryBarrier on D24_S8/D32_S8
    uint32_t currentLayout{ 0 };  // Tracked VkImageLayout (0 = VK_IMAGE_LAYOUT_UNDEFINED)
};

struct VulkanImageMetadata {
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t format{ 0 };
    uint32_t samples{ 0 }; // 0 = unknown (pre-hook image), 1 = 1x, 2 = 2x MSAA, etc.
    uint32_t usage{ 0 };
};

struct VulkanRenderTargetSet {
    VulkanTextureResource quarterColor;
    VulkanTextureResource quarterDepth;
    VulkanTextureResource velocity;
    VulkanTextureResource historyColor[2];
    VulkanTextureResource historyDepth[2];
    VulkanTextureResource outputColor;
    VulkanTextureResource outputDepth;
    VulkanTextureResource swapchainGuide;
    VulkanTextureResource presentOut;
    void*                 linearSampler{ nullptr };
    void*                 pointSampler{ nullptr };
};

struct DX12TextureResource {
    void*    resource{ nullptr };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t format{ 0 };
    uint32_t samples{ 1 };
    uint32_t currentState{ 0 }; // D3D12_RESOURCE_STATE_COMMON = 0
};

// Creation-time metadata for a game ID3D12Resource, recorded by the
// CreateCommittedResource / CreatePlacedResource hooks. Used to identify
// quarter-resolution 2x MSAA color/depth/velocity attachments (Phase 4) and
// to resolve true DXGI formats for FSR 2 DX12 resources whose FfxSurfaceFormat
// is ambiguous (e.g. R32 texture vs D32 depth).
struct DX12ResourceMeta {
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t format{ 0 }; // DXGI_FORMAT
    uint32_t samples{ 1 };
    uint32_t flags{ 0 };  // D3D12_RESOURCE_FLAGS
};

// Game-owned attachments captured by the DX12 RTV/DSV creation hooks.
// The hooks own the COM references (AddRef on capture, Release on replace);
// this manager only copies the pointers + metadata. Pointers must not be
// dereferenced after hooks_dx12 reports replacement via the Release hook.
struct DX12CapturedAttachments {
    void*            color{ nullptr };
    DX12ResourceMeta colorMeta{};
    void*            depth{ nullptr };
    DX12ResourceMeta depthMeta{};
    void*            velocity{ nullptr };
    DX12ResourceMeta velocityMeta{};
    bool             valid{ false }; // color && depth captured with matching dims
};

struct DX12RenderTargetSet {
    DX12TextureResource quarterColor;
    DX12TextureResource quarterDepth;
    DX12TextureResource velocity;
    DX12TextureResource historyColor[2];
    DX12TextureResource historyDepth[2];
    DX12TextureResource outputColor;
    DX12TextureResource outputDepth;
    // 1x1 dummy textures bound when a game omits velocity/reactive masks.
    DX12TextureResource dummyFloat;  // R32_FLOAT (reactive/transparency/depth fallback)
    DX12TextureResource dummyFloat2; // R16G16_FLOAT (velocity fallback)
    void*               srvUavHeap{ nullptr };
    void*               samplerHeap{ nullptr };
    // Per-frame scratch CBV/SRV/UAV heap for zero-copy game-resource views
    // (FSR 2 temporal + MSAA capture dispatches). kDx12FramesInFlight slices
    // of kDx12ScratchDescriptorsPerFrame descriptors each; a slice is only
    // rewritten once its fence slot has retired (see ReconstructionPass).
    void*               scratchHeap{ nullptr };
    // Non-shader-visible RTV heap (one descriptor per frame slot) for the
    // P0-4 graphics blit into MSAA targets.
    void*               rtvHeap{ nullptr };
    uint64_t            rtvCpuBase{ 0 };
    uint32_t            rtvDescriptorIncrement{ 0 };
    uint64_t            scratchGpuBase{ 0 };
    uint64_t            scratchCpuBase{ 0 };
    uint32_t            scratchDescriptorIncrement{ 0 };
    // ClearUAVFloat heaps: GPU handles from the shader-visible heap, CPU
    // handles from the mirrored non-shader-visible heap (the API rejects a
    // CPU handle read from a shader-visible/CPU-write-only heap and vice versa).
    // Slots: 0,1 historyColor UAVs; 2,3 historyDepth UAVs; 4 dummyFloat; 5 dummyFloat2.
    void*               clearHeap{ nullptr };
    void*               clearCpuHeap{ nullptr };
    uint64_t            clearCpuBase{ 0 };
    uint64_t            clearGpuBase{ 0 };
    uint32_t            clearDescriptorIncrement{ 0 };
    bool                historyNeedsClear{ true }; // cleared lazily on first dispatch / reset
    uint64_t            srvGpuHandle[2]{ 0, 0 };
    uint64_t            uavGpuHandle[2]{ 0, 0 };
    uint64_t            samplerGpuHandle{ 0 };
};

// Descriptors per scratch-heap frame slice:
//   0 color SRV, 1 depth SRV, 2 historyColor SRV, 3 historyDepth SRV,
//   4 velocity SRV, 5 reactive SRV (temporal), 6 transparency SRV (temporal),
//   7 historyColor UAV, 8 historyDepth UAV, 9..15 spare.
inline constexpr uint32_t kDx12ScratchDescriptorsPerFrame = 16;
inline constexpr uint32_t kDx12ScratchSrvCount = 7;
inline constexpr uint32_t kDx12ScratchUavOffset = 7;

class RenderTargetManager {
public:
    static RenderTargetManager& Get();

    void Initialize(uint32_t width, uint32_t height);
    void Shutdown();

    // Vulkan GPU resource management (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
    using RawVkDeviceProcFn = void* (*)(void* device, const char* name);
    void SetRawVulkanDeviceProcResolver(RawVkDeviceProcFn fn) {
        m_rawVkDeviceProcFn.store(fn, std::memory_order_release);
    }
    bool CreateVulkanResources(void* vkDevice, void* vkPhysicalDevice);
    void DestroyVulkanResources();
    [[nodiscard]] void* GetVulkanDevice() const { return m_vkDevice; }
    // Defect #62: snapshot by value under the shared lock instead of handing
    // out a bare reference that construction/destruction can tear. (Writers
    // serialize through the hook paths; the snapshot closes the torn-read
    // window for readers.)
    [[nodiscard]] VulkanRenderTargetSet GetVulkanResources() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        return m_vkResources;
    }
    [[nodiscard]] bool AreVulkanResourcesCreated() const { return m_vkResourcesCreated.load(); }
    void SetVulkanImageLayout(void* vkImage, uint32_t newLayout);
    [[nodiscard]] uint32_t GetVulkanImageLayout(void* vkImage) const;
    // M-02: per-command-buffer layout tracking ( writers go through TransitionImageBarriers).
    // Falls back to the global last-writer value when the CB has no entry.
    void SetVulkanImageLayoutForCmdBuffer(void* cmdBuffer, void* vkImage, uint32_t newLayout);
    [[nodiscard]] uint32_t GetVulkanImageLayoutForCmdBuffer(void* cmdBuffer, void* vkImage) const;
    void ResetVulkanCommandBufferLayouts(void* cmdBuffer);
    void ForgetVulkanImageLayouts(void* vkImage);

    // DirectX 12 GPU resource & descriptor heap management (Item H-02)
    bool CreateDX12Resources(void* d3d12Device);
    void DestroyDX12Resources();
    // Defect #62 (DX12 mirror of the Vulkan snapshot above): copy out under
    // the shared lock so readers never observe a torn set while
    // creation/destruction publishes. Writers serialize via the engine
    // render lock + the publish lock in Create/DestroyDX12Resources.
    [[nodiscard]] DX12RenderTargetSet GetDX12Resources() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        return m_dx12Resources;
    }
    [[nodiscard]] DX12RenderTargetSet& GetDX12ResourcesMutable() { return m_dx12Resources; }
    [[nodiscard]] bool AreDX12ResourcesCreated() const { return m_dx12ResourcesCreated.load(); }
    void SetDX12ResourceState(void* d3d12Resource, uint32_t newState);
    [[nodiscard]] uint32_t GetDX12ResourceState(void* d3d12Resource) const;

    // DX12 resource-state tracker (game + own resources; Phase 1). Own-resource
    // writes via SetDX12ResourceState are mirrored into the tracker.
    void RecordDX12ResourceCreate(void* resource, uint32_t initialState);
    void RecordDX12ResourceBarrier(void* resource, uint32_t subresource, uint32_t stateAfter, uint32_t barrierFlags);
    [[nodiscard]] bool HasDX12TrackedState(void* resource) const;
    [[nodiscard]] uint32_t GetDX12TrackedState(void* resource, uint32_t subresource = kDx12AllSubresources) const;
    void EraseDX12TrackedState(void* resource);

    // DX12 game-resource metadata recorded by the device creation hooks.
    void RecordDX12ResourceMetadata(void* resource, const DX12ResourceMeta& meta);
    [[nodiscard]] bool LookupDX12ResourceMetadata(void* resource, DX12ResourceMeta& outMeta) const;
    void EraseDX12ResourceMetadata(void* resource);

    // Captured quarter-resolution MSAA attachments (hooks_dx12 owns the COM
    // references; see DX12CapturedAttachments). Setters copy pointers/meta.
    void SetDX12CapturedAttachments(const DX12CapturedAttachments& captured);
    void ClearDX12CapturedAttachments();
    [[nodiscard]] DX12CapturedAttachments GetDX12CapturedAttachments() const;

    // GPU handle of descriptor `index` within scratch frame slice `frameSlot`.
    [[nodiscard]] uint64_t GetDX12ScratchGpuHandle(uint32_t frameSlot, uint32_t index) const {
        const uint32_t slot = Dx12FrameSlot(frameSlot);
        return m_dx12Resources.scratchGpuBase +
               static_cast<uint64_t>(slot * kDx12ScratchDescriptorsPerFrame + index) *
                   m_dx12Resources.scratchDescriptorIncrement;
    }
    [[nodiscard]] uint64_t GetDX12RtvCpuHandle(uint32_t frameSlot) const {
        return m_dx12Resources.rtvCpuBase +
               static_cast<uint64_t>(Dx12FrameSlot(frameSlot)) * m_dx12Resources.rtvDescriptorIncrement;
    }
    [[nodiscard]] uint64_t GetDX12ScratchCpuHandle(uint32_t frameSlot, uint32_t index) const {
        const uint32_t slot = Dx12FrameSlot(frameSlot);
        return m_dx12Resources.scratchCpuBase +
               static_cast<uint64_t>(slot * kDx12ScratchDescriptorsPerFrame + index) *
                   m_dx12Resources.scratchDescriptorIncrement;
    }

    [[nodiscard]] TargetDimensions GetDimensions() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        return m_dims;
    }

    bool IsTargetInterceptCandidate(uint32_t width, uint32_t height, uint32_t format) const;
    bool IsQuarterPassCandidate(uint32_t width, uint32_t height) const;

    // Vulkan attachment & blit safety checks (Items C-01 & C-04 & Section 4.10)
    [[nodiscard]] static bool IsVulkanDepthFormat(int32_t format);
    [[nodiscard]] static bool IsDepthCopyFormatCompatible(uint32_t srcFormat, uint32_t dstFormat);
    [[nodiscard]] static bool IsColorCopyFormatCompatible(uint32_t srcFormat, uint32_t dstFormat);
    [[nodiscard]] static bool ValidateImageTransfer(const VulkanImageMetadata& srcMeta,
                                                    const VulkanImageMetadata& dstMeta,
                                                    bool isBlit);
    [[nodiscard]] bool CanCopyToQuarterColor(const VulkanImageMetadata& srcMeta) const;
    [[nodiscard]] bool CanCopyToQuarterDepth(const VulkanImageMetadata& srcMeta) const;
    [[nodiscard]] bool CanCopyToVelocity(const VulkanImageMetadata& srcMeta) const;
    [[nodiscard]] bool CanResolveToVelocity(const VulkanImageMetadata& srcMeta) const;
    static constexpr uint32_t kVkFormatD16Unorm        = 124u;
    static constexpr uint32_t kVkFormatD32Sfloat       = 126u;
    static constexpr uint32_t kVkFormatD16UnormS8Uint  = 128u;
    static constexpr uint32_t kVkFormatD24UnormS8Uint  = 129u;
    static constexpr uint32_t kVkFormatD32SfloatS8Uint = 130u;

    [[nodiscard]] static constexpr uint32_t GetBarrierDepthAspect(uint32_t format, uint32_t aspectMask) noexcept {
        // Defect #78: the STENCIL aspect bit may only be set for formats that
        // actually have stencil; an empty aspectMask defaults to DEPTH.
        const bool hasStencil = (format == kVkFormatD16UnormS8Uint || format == kVkFormatD24UnormS8Uint ||
                                 format == kVkFormatD32SfloatS8Uint);
        if (format == 127u) return 4u; // VK_FORMAT_S8_UINT: stencil-only
        uint32_t result = aspectMask & 6u; // DEPTH|STENCIL bits requested
        if (result == 0u) result = 2u;     // legacy callers pass 0 expecting depth
        if (hasStencil) result |= 4u;      // S8 formats always barrier depth+stencil together
        else result &= ~4u;                // Defect #78: never set STENCIL on stencil-less formats
        return result;
    }

    void SetPreferredVulkanDepthFormat(uint32_t format) {
        if (format == kVkFormatD16Unorm || format == kVkFormatD32Sfloat ||
            format == kVkFormatD16UnormS8Uint || format == kVkFormatD24UnormS8Uint ||
            format == kVkFormatD32SfloatS8Uint) {
            m_preferredVulkanDepthFormat.store(format, std::memory_order_release);
        }
    }
    [[nodiscard]] uint32_t GetPreferredVulkanDepthFormat() const {
        return m_preferredVulkanDepthFormat.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ShouldBlitReconstructionToSceneColor(const void* gameColorImage,
                                                            bool isSwapchainBackbuffer,
                                                            uint32_t passWidth,
                                                            uint32_t passHeight,
                                                            const VulkanImageMetadata& dstMeta = {}) const;

    // Ping-pong history buffer index management
    [[nodiscard]] uint32_t GetCurrentHistoryIndex() const { return m_historyPingPong.load(); }
    [[nodiscard]] uint32_t GetPreviousHistoryIndex() const { return 1u - m_historyPingPong.load(); }
    void     SwapHistoryBuffers() { m_historyPingPong.fetch_xor(1u); }
    void     ResetHistory() {
        m_historyPingPong.store(0u);
        m_forceHistoryReset.store(true);
    }
    void     ForceHistoryReset() {
        m_historyPingPong.store(0u);
        m_forceHistoryReset.store(true);
    }
    [[nodiscard]] bool ConsumeForceHistoryReset() {
        return m_forceHistoryReset.exchange(false);
    }

    // Memory footprint tracking
    [[nodiscard]] size_t GetTotalAllocatedVramBytes() const { return m_totalAllocatedVramBytes.load(); }

private:
    RenderTargetManager() = default;
    ~RenderTargetManager() = default;

    mutable std::shared_mutex m_mutex;
    mutable std::unordered_map<void*, std::unordered_map<void*, uint32_t>> m_layoutByCmdBuffer;
    std::deque<void*> m_layoutCbOrder; // Defect #77: FIFO eviction order for m_layoutByCmdBuffer (under m_mutex)
    TargetDimensions          m_dims;
    VulkanRenderTargetSet     m_vkResources{};
    void*                     m_vkDevice{ nullptr };
    std::atomic<bool>         m_vkResourcesCreated{ false };
    DX12RenderTargetSet       m_dx12Resources{};
    void*                     m_dx12Device{ nullptr };
    std::atomic<bool>         m_dx12ResourcesCreated{ false };
    Dx12ResourceStateTracker  m_dx12StateTracker;
    mutable std::shared_mutex m_dx12MetaMutex;
    std::unordered_map<void*, DX12ResourceMeta> m_dx12ResourceMeta;
    mutable std::shared_mutex m_dx12CapturedMutex;
    DX12CapturedAttachments   m_dx12Captured{};
    std::atomic<uint32_t>     m_historyPingPong{ 0 };
    std::atomic<bool>         m_forceHistoryReset{ false };
    std::atomic<size_t>       m_totalAllocatedVramBytes{ 0 };
    std::atomic<uint32_t>     m_preferredVulkanDepthFormat{ 130u }; // Default 130 = D32_SFLOAT_S8_UINT (reference adapter); 126 = D32_SFLOAT (F-01)
    std::atomic<RawVkDeviceProcFn> m_rawVkDeviceProcFn{ nullptr };
    std::atomic<bool>         m_initialized{ false };
};

} // namespace cbr
