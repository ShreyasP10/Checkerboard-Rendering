#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "cbr/render_target_manager.h"

namespace cbr {

struct ReconstructionPushConstants {
    float    targetResolution[2];
    float    invTargetResolution[2];
    uint32_t frameIndex;
    float    depthTolerance;
    float    historyWeight;
    uint32_t debugView;
    uint32_t enableColorClamping;
    float    mipLodBias;            // Retained for 80-byte push-constant ABI parity; enforced CPU-side in Hooked_vkCreateSampler (Item M-01)
    uint32_t colorSpace;            // 0 = YCoCg, 1 = RGB, 2 = ICtCp (HDR10 / BT.2100)
    uint32_t enableSpatialFallback; // 1 = on
    float    jitterDelta[2];        // subpixel projection jitter delta (jc - jp)
    uint32_t enableMotionDilation;  // 1 = 3x3 closest-depth motion dilation
    float    jitterCompensation;    // multiplier on jitterDelta (default 0: not needed, see checkerboard_mapping.h)
    int32_t  shiftDirection;        // odd-frame sampling-grid shift: +1 / -1 (see checkerboard_mapping.h)
    uint32_t depthMode;             // 0 = Standard, 1 = Reversed
    float    depthNear;
    float    depthFar;              // 0 = infinite (Reversed only)
};

// Must match the push-constant block / cbuffer in shaders/cbr_reconstruct.{comp,hlsl}
static_assert(sizeof(ReconstructionPushConstants) == 80, "push constant layout drifted from the shaders");
static_assert(sizeof(ReconstructionPushConstants) % 16 == 0, "cbuffer size must be a multiple of 16 bytes");

// Builds the push-constant / cbuffer payload from the current config, jitter state and target size.
// Shared by the Vulkan and DX12 dispatch paths so they cannot diverge.
ReconstructionPushConstants BuildReconstructionPushConstants(uint32_t frameIndex);

// Camera matrices & post-resolve controls bound via binding = 7 (Vulkan std140 UBO) / register(b1) (DX12 CBV)
struct alignas(16) CBRCameraUniforms {
    float    currViewProjInv[16];
    float    prevViewProj[16];
    float    sharpeningStrength;
    uint32_t enableCameraFallback;
    uint32_t hasCameraMatrices;
    uint32_t reservedPad;
    float    velocityScaleX{ 1.0f };
    float    velocityScaleY{ 1.0f };
    float    jitterOffsetX{ 0.0f }; // FSR2 sub-pixel jitter X in render-space px (scaled to UV for m_pipeline1x fallback)
    float    jitterOffsetY{ 0.0f }; // FSR2 sub-pixel jitter Y in render-space px (scaled to UV for m_pipeline1x fallback)
};
static_assert(sizeof(CBRCameraUniforms) == 160, "CBRCameraUniforms layout drifted from shader UBO/cbuffer");

class ReconstructionPass {
public:
    static ReconstructionPass& Get();

    bool InitializeVulkan(void* vkDevice, void* vkPhysicalDevice);
    bool InitializeDX12(void* d3d12Device);
    void Shutdown();

    using RawVkDeviceProcFn = void* (*)(void* device, const char* name);
    void SetRawVulkanDeviceProcResolver(RawVkDeviceProcFn fn) {
        m_rawVkDeviceProcFn.store(fn, std::memory_order_release);
    }

    // Dispatch compute shader (returns true only when work was actually submitted)
    bool DispatchVulkan(void* vkCommandBuffer, uint32_t frameIndex, bool suppressRcas = false);
    void DispatchVulkanTonemapPresent(void* vkCommandBuffer, uint32_t frameIndex,
                                      uint32_t justWrittenHistoryIdx,
                                      bool hasGuide, bool encodeSrgb);
    bool ExecuteNativeQuarterEasuComposite(void* vkCommandBuffer, uint32_t frameIndex,
                                           void* gameColorImage, uint32_t colorAspect,
                                           uint32_t colorLayout, bool colorNeedsFormatBlit,
                                           void* swapchainImage, uint32_t swapchainInitialLayout,
                                           bool hasGuide, bool encodeSrgb);
    bool ExecuteNativeQuarter2xCbrComposite(void* vkCommandBuffer, uint32_t frameIndex,
                                            void* gameColorImage, uint32_t colorAspect,
                                            uint32_t colorLayout,
                                            void* gameDepthImage, uint32_t depthAspect,
                                            uint32_t depthLayout,
                                            void* gameVelocityImage, uint32_t velocityAspect,
                                            uint32_t velocityLayout,
                                            void* swapchainImage, uint32_t swapchainInitialLayout,
                                            bool hasGuide, bool encodeSrgb,
                                            bool velocityNeedsResolve = false,
                                            bool velocityNeedsBlit = false,
                                            uint32_t gameDepthBarrierAspect = 0u,
                                            uint32_t gameColorFormat = 0u,
                                            uint32_t gameDepthFormat = 0u,
                                            bool allowZeroCopy = false,
                                            uint32_t gameVelocityFormat = 0u,
                                            bool allowZeroCopyVelocity = false);
    bool ExecuteFsr2PreTonemapTemporal(void* vkCommandBuffer, uint32_t frameIndex,
                                       void* colorImage, uint32_t colorFormat, uint32_t colorLayout,
                                       uint32_t renderWidth, uint32_t renderHeight,
                                       void* depthImage, uint32_t depthFormat, uint32_t depthLayout,
                                       void* velocityImage, uint32_t velocityFormat, uint32_t velocityLayout,
                                       void* outputImage, uint32_t outputFormat, uint32_t outputLayout,
                                       uint32_t outputWidth, uint32_t outputHeight,
                                       float jitterOffsetX = 0.0f, float jitterOffsetY = 0.0f,
                                       float motionVectorScaleX = 0.0f, float motionVectorScaleY = 0.0f,
                                       float cameraNear = 0.0f, float cameraFar = 0.0f,
                                       bool reset = false,
                                       uint32_t outputUsage = 0u,
                                       void* reactiveImage = nullptr, uint32_t reactiveFormat = 0u,
                                       uint32_t reactiveLayout = 0u, uint32_t reactiveUsage = 0u,
                                       void* transCompImage = nullptr, uint32_t transCompFormat = 0u,
                                       uint32_t transCompLayout = 0u, uint32_t transCompUsage = 0u);
    bool DispatchDX12(void* d3d12GraphicsCommandList, uint32_t frameIndex);

    // DX12 pre-tonemap FSR 2 temporal dispatch (Phase 3). Mirrors the Vulkan
    // ExecuteFsr2PreTonemapTemporal contract: exact-2x ratios only, typeless
    // depth mapped to a valid SRV format, missing velocity/reactive masks
    // bound to 1x1 dummies, history ping-pong updated internally, and a
    // CopyTextureRegion of the just-written history into the FSR 2 output
    // (formats must match; otherwise fails open before any barrier).
    // Returns true only when work was recorded; caller then bypasses the
    // game's own ffxFsr2ContextDispatch (Stage 2 = 0 ms on DX12).
    bool ExecuteFsr2Dx12PreTonemapTemporal(void* d3d12CommandList, uint32_t frameIndex,
                                           void* colorResource, uint32_t colorDxgiFormat,
                                           uint32_t renderWidth, uint32_t renderHeight,
                                           void* depthResource, uint32_t depthDxgiFormat,
                                           void* velocityResource, uint32_t velocityDxgiFormat,
                                           void* reactiveResource, uint32_t reactiveDxgiFormat,
                                           void* transparencyResource, uint32_t transparencyDxgiFormat,
                                           void* outputResource, uint32_t outputDxgiFormat,
                                           uint32_t outputWidth, uint32_t outputHeight,
                                           float jitterOffsetX = 0.0f, float jitterOffsetY = 0.0f,
                                           float motionVectorScaleX = 0.0f, float motionVectorScaleY = 0.0f,
                                           float cameraNear = 0.0f, float cameraFar = 0.0f,
                                           bool reset = false);

    // Updates descriptor set with active Vulkan image views and samplers
    bool UpdateVulkanDescriptors(void* quarterColorView, void* quarterDepthView,
                                void* historyColorView, void* historyDepthView,
                                void* velocityView,
                                void* outputImageView, void* outputDepthView,
                                void* linearSampler, void* pointSampler);

    // Updates both ping-pong descriptor sets (set 0: read A/write B, set 1: read B/write A)
    bool UpdateVulkanPingPongDescriptors(void* quarterColorView, void* quarterDepthView,
                                        void* historyColorViewA, void* historyDepthViewA,
                                        void* historyColorViewB, void* historyDepthViewB,
                                        void* velocityView,
                                        void* outputImageView, void* outputDepthView,
                                        void* linearSampler, void* pointSampler);

    struct VulkanImageTransition {
        void*    image{ nullptr };
        uint32_t oldLayout{ 0 };
        uint32_t newLayout{ 0 };
        uint32_t srcAccess{ 0 };
        uint32_t dstAccess{ 0 };
        uint32_t aspectMask{ 1 };
    };

    // Helper function to batch multiple image layout transitions into one vkCmdPipelineBarrier
    static void TransitionImageBarriers(void* vkCommandBuffer,
                                        uint32_t srcStage, uint32_t dstStage,
                                        const VulkanImageTransition* transitions, size_t count);

    // Helper function to transition image layouts and insert memory barriers with correct stage/access masks
    static void TransitionImageLayout(void* vkCommandBuffer, void* vkImage,
                                      uint32_t oldLayout, uint32_t newLayout,
                                      uint32_t srcStage, uint32_t dstStage,
                                      uint32_t srcAccess, uint32_t dstAccess,
                                      uint32_t aspectMask = 1);

    // Helper function to blit reconstructed color image to a destination image (e.g. swapchain backbuffer)
    static void BlitToImage(void* vkCommandBuffer, void* srcImage, void* dstImage,
                            uint32_t srcWidth, uint32_t srcHeight,
                            uint32_t dstWidth, uint32_t dstHeight,
                            uint32_t targetDstLayout = 1000001002 /* VK_IMAGE_LAYOUT_PRESENT_SRC_KHR */,
                            uint32_t srcOldLayout = 1 /* VK_IMAGE_LAYOUT_GENERAL */,
                            uint32_t dstOldLayout = 2 /* VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL */,
                            uint32_t filter = 1 /* VK_FILTER_LINEAR */);

    // Helper function to copy an image region (e.g. game attachments to mod intermediate buffers, Item C-01)
    static void CopyImageRegion(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                uint32_t srcX, uint32_t srcY,
                                uint32_t dstX, uint32_t dstY,
                                uint32_t width, uint32_t height,
                                uint32_t aspectMask = 1,
                                uint32_t srcOldLayout = 2 /* VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL */,
                                uint32_t dstOldLayout = 5 /* VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL */,
                                uint32_t srcFinalLayout = 2 /* VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL */,
                                uint32_t dstFinalLayout = 5 /* VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL */,
                                uint32_t dstAspectMask = 0 /* 0 => match aspectMask */,
                                uint32_t srcBarrierAspectMask = 0 /* 0 => match aspectMask */,
                                uint32_t dstBarrierAspectMask = 0 /* 0 => match effectiveDstAspect */);

    // Helper function to resolve an MSAA color image into a 1x destination image (e.g. 2x/4x MSAA velocity -> 1x R16G16_SFLOAT)
    static void ResolveImageRegion(void* vkCommandBuffer, void* srcImage, void* dstImage,
                                   uint32_t srcX, uint32_t srcY,
                                   uint32_t dstX, uint32_t dstY,
                                   uint32_t width, uint32_t height,
                                   uint32_t aspectMask = 1,
                                   uint32_t srcOldLayout = 2 /* VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL */,
                                   uint32_t dstOldLayout = 5 /* VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL */,
                                   uint32_t srcFinalLayout = 2 /* VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL */,
                                   uint32_t dstFinalLayout = 5 /* VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL */,
                                   uint32_t dstAspectMask = 0 /* 0 => match aspectMask */,
                                   uint32_t srcBarrierAspectMask = 0 /* 0 => match aspectMask */,
                                   uint32_t dstBarrierAspectMask = 0 /* 0 => match effectiveDstAspect */);

    void EnsureInitialLayoutsTransitioned(void* vkCommandBuffer);
    void ResetLayoutTransitions() { m_initialLayoutsTransitioned.store(false, std::memory_order_release); }
    void InvalidateDescriptorBindings() {
        m_descriptorsBound.store(false, std::memory_order_release);
        m_presentDescriptorsBound.store(false, std::memory_order_release);
        m_hudDescriptorsBound.store(false, std::memory_order_release);
    }

    bool AreDescriptorsBound() const { return m_descriptorsBound.load(); }
    bool ArePresentDescriptorsBound() const { return m_presentDescriptorsBound.load(); }

    void SetShaderDirectory(const std::filesystem::path& dir) { m_shaderDir = dir; }
    const std::filesystem::path& GetShaderDirectory() const { return m_shaderDir; }
    void SetForceStrategyA(bool force) { m_forceStrategyA.store(force, std::memory_order_release); }
    bool IsForcingStrategyA() const { return m_forceStrategyA.load(std::memory_order_acquire); }
    void SetVulkanFloat16Enabled(bool enabled) { m_vulkanFloat16Enabled.store(enabled, std::memory_order_release); }
    [[nodiscard]] bool IsVulkanFloat16Enabled() const { return m_vulkanFloat16Enabled.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsHudReady() const {
        return m_hudPipeline != nullptr && m_hudDescriptorsBound.load(std::memory_order_acquire) && m_hudUboMapped != nullptr;
    }
    [[nodiscard]] bool IsLastZeroCopyActive() const { return m_lastZeroCopyActive.load(std::memory_order_relaxed); }
    [[nodiscard]] bool IsLastFsr2Active() const { return m_lastFsr2Active.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t GetLastFsr2RenderWidth() const { return m_lastFsr2RenderWidth.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t GetLastFsr2RenderHeight() const { return m_lastFsr2RenderHeight.load(std::memory_order_relaxed); }

    static constexpr uint32_t kHudMaxLines = 10u;
    static constexpr uint32_t kHudMaxCols  = 30u;
    static constexpr size_t   kHudUboSlotStride = 512u;

    struct HudOverlayPayload {
        bool     visible{ false };
        uint32_t lineCount{ 0u };
        uint32_t accentRgba{ 0xFF70E840u };
        char     lines[10][33]{};
    };
    using HudPayloadProviderFn = bool (*)(HudOverlayPayload& outPayload);
    void SetHudPayloadProvider(HudPayloadProviderFn fn) { m_hudProvider.store(fn, std::memory_order_release); }

    static void ComputeHudPanelRect(uint32_t targetWidth, uint32_t targetHeight,
                                    uint32_t& outX, uint32_t& outY,
                                    uint32_t& outW, uint32_t& outH,
                                    uint32_t& outScale);
    bool RecordHudOverlayOnPresentOut(void* vkCommandBuffer, uint32_t frameIndex,
                                      bool linearTarget = false);
    bool ExecuteHudOverlayOnSwapchain(void* vkCommandBuffer, uint32_t frameIndex,
                                      void* swapchainImage, uint32_t swapchainInitialLayout,
                                      uint32_t swapchainWidth, uint32_t swapchainHeight,
                                      bool linearTarget = false);

    void InvalidateCachedVulkanImageViews(void* vkImage);

    // Camera-only depth unprojection matrices (Section 5.4).
    // CONTRACT: arguments must be full ViewProj matrices. A projection-only matrix
    // (e.g. PatternScanner's) must NEVER be passed here (H-03).
    bool SetCameraMatrices(const float* currViewProj4x4, const float* prevViewProj4x4 = nullptr);
    void ClearCameraMatrices();
    static bool InvertMatrix4x4(const float* m, float* outInv);
    CBRCameraUniforms BuildCameraUniforms(bool consumeHistoryReset = true) const;

    bool IsInitialized() const { return m_initialized.load(); }
    [[nodiscard]] float GetLastDispatchDurationMs() const { return m_lastDispatchDurationMs.load(std::memory_order_acquire); }
    [[nodiscard]] float GetLastPresentDurationMs() const { return m_lastPresentDurationMs.load(std::memory_order_acquire); }
    void* GetPipeline() const { return m_pipeline; }
    void* GetPipelineLayout() const { return m_pipelineLayout; }
    void* GetDescriptorSetLayout() const { return m_descriptorSetLayout; }
    void* GetDescriptorPool() const { return m_descriptorPool; }
    void* GetDescriptorSet(uint32_t index = 0) const {
        // Defect #60: out-of-range in release previously aliased set 0
        // silently (assert-only guard). Return nullptr instead.
        if (index >= 2u) return nullptr;
        return m_descriptorSets[index][0];
    }
    void* GetDX12RootSignature() const { return m_d3d12RootSignature; }
    void* GetDX12PipelineState() const { return m_d3d12PipelineState; }

    // DX12 Phase 1/3/5 state (fail-open gates for hooks_dx12 / hooks_fsr2).
    [[nodiscard]] bool IsDX12TemporalReady() const {
        return m_d3d12TemporalPipelineState.load(std::memory_order_acquire) != nullptr &&
               RenderTargetManager::Get().AreDX12ResourcesCreated();
    }
    [[nodiscard]] bool IsDX12Fp16Enabled() const { return m_dx12Fp16Enabled.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsDX12Fsr2Active() const { return m_dx12Fsr2Active.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsDX12ZeroCopyActive() const { return m_dx12ZeroCopyActive.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsDX12ProfilerReady() const { return m_d3d12Fence.load(std::memory_order_acquire) != nullptr; }
    // Called by the ExecuteCommandLists hook after a DIRECT queue submission:
    // signals the internal fence and records per-slot completion values.
    void NoteDX12QueueSubmission(void* d3d12CommandQueue, uint32_t frameIndex);
    // Waits (bounded) for the internal fence to drain; used before ResizeBuffers
    // teardown so in-flight scratch/CBV/query slots are never freed under the GPU.
    bool WaitForDX12Idle(uint32_t timeoutMs = 2000u);
    // Publishes the most recent retired timestamp pair (frame N-2 pattern).
    bool PollDX12Timestamps();

    // Helper to load SPIR-V bytecode from disk
    static std::vector<uint32_t> LoadSpvFile(const std::filesystem::path& path);

private:
    ReconstructionPass() = default;
    ~ReconstructionPass() = default;

    bool CreateVulkanPipeline();
    void DestroyVulkanPipeline();
    void* ResolveVulkanDeviceProc(const char* name) const;
    void* GetOrCreateCachedVulkanImageView(void* image, uint32_t format, uint32_t aspectMask);
    void  ClearCachedVulkanImageViews();
    bool  BindStage1QuarterViewsForSlot(uint32_t readIdx, uint32_t uboSlot,
                                        void* quarterColorView, void* quarterDepthView,
                                        void* velocityView = nullptr);
    bool  DispatchVulkanInternal(void* vkCommandBuffer, uint32_t frameIndex, bool suppressRcas,
                                 void* overrideQuarterColorView, void* overrideQuarterDepthView,
                                 void* overrideVelocityView = nullptr);
    void RecordDispatchWithGpuTimer(void* vkCommandBuffer, uint32_t frameIndex,
                                    uint32_t groupCountX, uint32_t groupCountY,
                                    uint32_t stageIndex = 0u);
    // C-02: true when no previously recorded queries for this in-flight slot are still pending
    // on the GPU (or no query infrastructure exists). Descriptor/UBO slot reuse requires this.
    bool IsInFlightSlotRetired(uint32_t slot, uint32_t currentFrameIndex);
    bool QueryRangeAvailable(void* queryPool, uint32_t firstQuery, uint32_t count);
    bool CreateDX12Pipeline();
    void DestroyDX12Pipeline();
    bool CreateDX12TemporalPipeline();
    bool CreateDX12BlitPipeline();
    void* GetOrCreateDX12BlitPso(uint32_t rtvFormat, uint32_t samples);
    bool CreateDX12Profiler();
    void DestroyDX12Profiler();
    bool IsDX12SlotRetired(uint32_t frameIndex);
    bool IsDX12SlotRetiredForFrame(uint32_t frameIndex, uint32_t slot);
    void Dx12BeginTimestampQuery(void* cmdList, uint32_t frameIndex);
    void Dx12EndTimestampQueryAndResolve(void* cmdList, uint32_t frameIndex);
    [[nodiscard]] uint64_t GetDX12CameraCbvGpuVaForFrame(uint32_t frameIndex) const;
    [[nodiscard]] void* GetDX12CameraCbvMappedForFrame(uint32_t frameIndex) const;
    // Loads the first matching precompiled DXIL/CSO candidate; falls back to
    // runtime D3DCompile (cs_5_1) of the HLSL source with `d3dCompileMacros`.
    bool LoadDX12ShaderBytecode(const std::vector<std::string>& candidateNames,
                                const char* hlslFileName,
                                const std::vector<std::pair<std::string, std::string>>& d3dCompileMacros,
                                std::vector<uint8_t>& outFileBytes, void*& outCompiledBlob,
                                std::string* outUsedCandidate = nullptr);
    // Shared zero-copy DX12 dispatch core for the MSAA capture path
    // (temporal=false) and the FSR 2 pre-tonemap path (temporal=true).
    bool DispatchDX12Internal(void* d3d12CommandList, uint32_t frameIndex, bool temporal,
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
                              float cameraNear, float cameraFar, bool reset);

    std::atomic<bool>     m_initialized{ false };
    std::atomic<bool>     m_descriptorsBound{ false };
    std::atomic<bool>     m_presentDescriptorsBound{ false };
    std::atomic<bool>     m_isVulkan{ true };
    std::atomic<bool>     m_initialLayoutsTransitioned{ false };
    std::atomic<bool>     m_forceStrategyA{ false };
    std::atomic<bool>     m_vulkanFloat16Enabled{ false };
    std::filesystem::path m_shaderDir;

    static constexpr uint32_t kMaxInFlightFrames = 4u;
    static constexpr size_t   kUboSlotStride = 256u;

    void* m_device{ nullptr };
    void* m_pipeline{ nullptr };
    int   m_pipelineColorSpace{ -1 }; // Defect #100: colorSpace baked into the pipeline via specialization
    void* m_pipeline1x{ nullptr };
    bool  m_ownsPipeline1x{ false };
    void* m_temporal1xPipeline{ nullptr };
    bool  m_ownsTemporal1xPipeline{ false };
    void* m_temporal1xNoLdsPipeline{ nullptr };
    bool  m_ownsTemporal1xNoLdsPipeline{ false };
    void* m_temporal1xDirectPipeline{ nullptr };
    bool  m_ownsTemporal1xDirectPipeline{ false };
    std::atomic<int> m_lastTemporal1xMode{ -1 };
    struct Fsr2PrevDepthState {
        void*    image{ nullptr };
        void*    memory{ nullptr };
        void*    view{ nullptr };
        uint32_t width{ 0u };
        uint32_t height{ 0u };
        uint32_t format{ 0u };
        uint32_t barrierAspect{ 2u };
        bool     initialized{ false };
    };
    Fsr2PrevDepthState m_fsr2PrevDepth{};
    bool EnsureFsr2PrevDepth(uint32_t width, uint32_t height, uint32_t format);
    void DestroyFsr2PrevDepth();
    struct Fsr2DummyMaskState {
        void* image{ nullptr };
        void* memory{ nullptr };
        void* view{ nullptr };
        bool  initialized{ false };
    };
    Fsr2DummyMaskState m_fsr2DummyMask{};
    bool EnsureFsr2DummyMask();
    void DestroyFsr2DummyMask();
    void* m_presentPipeline{ nullptr };
    bool  m_ownsPresentPipeline{ false };
    void* m_hudPipeline{ nullptr };
    bool  m_ownsHudPipeline{ false };
    void* m_hudPipelineLayout{ nullptr };
    void* m_hudDescriptorSetLayout{ nullptr };
    void* m_hudDescriptorPool{ nullptr };
    void* m_hudDescriptorSets[kMaxInFlightFrames]{};
    void* m_hudUboBuffer{ nullptr };
    void* m_hudUboMemory{ nullptr };
    void* m_hudUboMapped{ nullptr };
    std::atomic<bool> m_hudDescriptorsBound{ false };
    std::atomic<HudPayloadProviderFn> m_hudProvider{ nullptr };
    std::atomic<bool> m_lastZeroCopyActive{ false };
    std::atomic<bool> m_lastFsr2Active{ false };
    std::atomic<uint32_t> m_lastFsr2RenderWidth{ 0u };
    std::atomic<uint32_t> m_lastFsr2RenderHeight{ 0u };
    void* m_pipelineLayout{ nullptr };
    void* m_descriptorSetLayout{ nullptr };
    void* m_descriptorPool{ nullptr };
    void* m_fsr2PipelineLayout{ nullptr };
    void* m_fsr2DescriptorSetLayout{ nullptr };
    void* m_fsr2DescriptorPool{ nullptr };
    void* m_descriptorSets[2][kMaxInFlightFrames]{};
    void* m_presentDescriptorSets[2][kMaxInFlightFrames]{};
    void* m_fsr2DescriptorSets[2][kMaxInFlightFrames]{};
    void* m_boundStage1QuarterColorView[2][kMaxInFlightFrames]{};
    void* m_boundStage1QuarterDepthView[2][kMaxInFlightFrames]{};
    void* m_boundStage1VelocityView[2][kMaxInFlightFrames]{};

    struct CachedZeroCopyImageView {
        void*    image{ nullptr };
        uint32_t format{ 0u };
        uint32_t aspectMask{ 0u };
        void*    view{ nullptr };
    };
    mutable std::mutex                   m_zeroCopyViewMutex;
    std::vector<CachedZeroCopyImageView> m_zeroCopyViews;

    // Cached Vulkan device function pointers to avoid GetProcAddress overhead in render hot loop
    using PFN_CmdPipelineBarrier = void (*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, const void*, uint32_t, const void*, uint32_t, const void*);
    using PFN_CmdBlitImage = void (*)(void*, void*, uint32_t, void*, uint32_t, uint32_t, const void*, uint32_t);
    using PFN_CmdBindPipeline = void (*)(void*, uint32_t, void*);
    using PFN_CmdBindDescriptorSets = void (*)(void*, uint32_t, void*, uint32_t, uint32_t, const void* const*, uint32_t, const uint32_t*);
    using PFN_CmdPushConstants = void (*)(void*, void*, uint32_t, uint32_t, uint32_t, const void*);
    using PFN_CmdDispatch = void (*)(void*, uint32_t, uint32_t, uint32_t);
    using PFN_CmdResetQueryPool = void (*)(void*, void*, uint32_t, uint32_t);
    using PFN_CmdWriteTimestamp = void (*)(void*, uint32_t, void*, uint32_t);
    using PFN_GetQueryPoolResults = int (*)(void*, void*, uint32_t, uint32_t, size_t, void*, uint64_t, uint32_t);
    using PFN_CreateImageView = int (*)(void*, const void*, const void*, void**);
    using PFN_DestroyImageView = void (*)(void*, void*, const void*);
    using PFN_UpdateDescriptorSets = void (*)(void*, uint32_t, const void*, uint32_t, const void*);

    PFN_CmdPipelineBarrier    m_pfnCmdPipelineBarrier{ nullptr };
    PFN_CmdBlitImage          m_pfnCmdBlitImage{ nullptr };
    using PFN_CmdCopyImage = void (*)(void*, void*, uint32_t, void*, uint32_t, uint32_t, const void*);
    using PFN_CmdResolveImage = void (*)(void*, void*, uint32_t, void*, uint32_t, uint32_t, const void*);
    using PFN_CmdClearColorImage = void (*)(void*, void*, uint32_t, const void*, uint32_t, const void*);
    PFN_CmdCopyImage          m_pfnCmdCopyImage{ nullptr };
    PFN_CmdResolveImage       m_pfnCmdResolveImage{ nullptr };
    PFN_CmdClearColorImage    m_pfnCmdClearColorImage{ nullptr };
    PFN_CmdBindPipeline       m_pfnCmdBindPipeline{ nullptr };
    PFN_CmdBindDescriptorSets m_pfnCmdBindDescriptorSets{ nullptr };
    PFN_CmdPushConstants      m_pfnCmdPushConstants{ nullptr };
    PFN_CmdDispatch           m_pfnCmdDispatch{ nullptr };
    PFN_CmdResetQueryPool     m_pfnCmdResetQueryPool{ nullptr };
    PFN_CmdWriteTimestamp     m_pfnCmdWriteTimestamp{ nullptr };
    PFN_GetQueryPoolResults   m_pfnGetQueryPoolResults{ nullptr };
    PFN_CreateImageView       m_pfnCreateImageView{ nullptr };
    PFN_DestroyImageView      m_pfnDestroyImageView{ nullptr };
    PFN_UpdateDescriptorSets  m_pfnUpdateDescriptorSets{ nullptr };
    std::atomic<RawVkDeviceProcFn> m_rawVkDeviceProcFn{ nullptr };

    // Vulkan camera uniform buffer (binding = 7, persistent coherent mapping)
    void*                     m_cameraUboBuffer{ nullptr };
    void*                     m_cameraUboMemory{ nullptr };
    void*                     m_cameraUboMapped{ nullptr };
    void*                     m_presentCameraUboBuffer{ nullptr };
    void*                     m_presentCameraUboMemory{ nullptr };
    void*                     m_presentCameraUboMapped{ nullptr };

    // DirectX 12 Pipeline State (Item H-02)
    void*                     m_d3d12Device{ nullptr };
    void*                     m_d3d12RootSignature{ nullptr };
    void*                     m_d3d12PipelineState{ nullptr };
    void*                     m_d3d12CameraCbvResource{ nullptr };
    void*                     m_d3d12CameraCbvMapped{ nullptr };
    uint64_t                  m_d3d12CameraCbvGpuVa{ 0 };
    // Phase 2/3: FSR 2 temporal PSO (SRV range t0..t6 incl. reactive masks).
    std::atomic<void*>        m_d3d12TemporalRootSignature{ nullptr };
    std::atomic<void*>        m_d3d12TemporalPipelineState{ nullptr };
    std::atomic<bool>         m_dx12Fp16Enabled{ false };
    std::atomic<bool>         m_dx12Fsr2Active{ false };
    // P0-4 blit pipeline (1x history -> MSAA target via graphics PSO).
    void*                     m_d3d12BlitRootSignature{ nullptr };
    struct Dx12BlitPsoEntry { uint32_t format{ 0 }; uint32_t samples{ 0 }; void* pso{ nullptr }; };
    Dx12BlitPsoEntry          m_dx12BlitPsos[8]{}; // P1-01: never evicted/released (in-flight cmdlists may reference them)
    std::mutex                m_dx12BlitMutex;
    std::atomic<bool>         m_dx12ZeroCopyActive{ false };
    // Phase 1/5: internal fence + DIRECT queue + timestamp query ring.
    // CBV upload resource is now a 3-frame ring (256-byte stride per slot).
    std::atomic<void*>        m_d3d12Fence{ nullptr };
    void*                     m_d3d12Queue{ nullptr };
    std::mutex                m_dx12FenceMutex;
    uint64_t                  m_dx12FenceNextValue{ 0 };
    uint32_t                  m_dx12SlotFrame[kDx12FramesInFlight]{};
    uint64_t                  m_dx12SlotFenceValue[kDx12FramesInFlight]{};
    bool                      m_dx12SlotUsed[kDx12FramesInFlight]{};
    void*                     m_d3d12FenceEvent{ nullptr };
    uint32_t                  m_dx12LastFrame{ 0 };
    void*                     m_d3d12QueryHeap{ nullptr };
    void*                     m_d3d12TimestampBuffer{ nullptr };
    uint64_t*                 m_d3d12TimestampMapped{ nullptr };
    uint64_t                  m_d3d12TimestampFreq{ 0 };

    // Camera unprojection matrix tracking state (Section 5.4)
    mutable std::mutex        m_cameraMutex;
    float                     m_currViewProj[16]{};
    float                     m_currViewProjInv[16]{};
    float                     m_prevViewProj[16]{};
    bool                      m_hasCameraMatrices{ false };
    bool                      m_hasPrevMatrix{ false };

    // Vulkan & CPU reconstruction duration telemetry (Item M-05)
    void*                     m_vkPhysicalDevice{ nullptr };
    void*                     m_vkQueryPools[kMaxInFlightFrames]{};
    bool                      m_vkQueryRecorded[2][kMaxInFlightFrames]{};
    uint32_t                  m_vkQueryLastFrame[2][kMaxInFlightFrames]{};
    float                     m_vkTimestampPeriodNs{ 0.0f };
    std::atomic<float>        m_lastDispatchDurationMs{ 0.0f };
    std::atomic<float>        m_lastPresentDurationMs{ 0.0f };
};

} // namespace cbr
