#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include "cbr/cbr_engine.h"
#include "cbr/config.h"
#include "cbr/logger.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#include <MinHook.h> // Defect #55: MinHook headers are Windows-only; keep the TU portable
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

// AMD FidelityFX FSR 2.x C ABI definitions (matches ffx_types.h / ffx_fsr2.h on Win64)
struct FfxResourceDescription {
    uint32_t type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipCount;
    uint32_t flags;
};

struct FfxResource {
    void*                  resource;
    wchar_t                name[64];
    FfxResourceDescription description;
    uint32_t               state;
    bool                   isDepth;
    uint64_t               descriptorData;
};

#if defined(_WIN32)
static_assert(sizeof(FfxResourceDescription) == 28, "FfxResourceDescription ABI size mismatch");
static_assert(sizeof(FfxResource) == 184, "FfxResource Win64 ABI size mismatch");
#endif

struct FfxFloatCoords2D {
    float x;
    float y;
};

struct FfxDimensions2D {
    uint32_t width;
    uint32_t height;
};

struct FfxFsr2DispatchDescription {
    void*            commandList;
    FfxResource      color;
    FfxResource      depth;
    FfxResource      motionVectors;
    FfxResource      exposure;
    FfxResource      reactive;
    FfxResource      transparencyAndComposition;
    FfxResource      output;
    FfxFloatCoords2D jitterOffset;
    FfxFloatCoords2D motionVectorScale;
    FfxDimensions2D  renderSize;
    bool             enableSharpening;
    float            sharpness;
    float            frameTimeDelta;
    float            preExposure;
    bool             reset;
    float            cameraNear;
    float            cameraFar;
    float            cameraFovAngleVertical;
    float            viewSpaceToMetersFactor;
};

// Map FfxResourceStates bitmask to VkImageLayout
uint32_t FfxStateToVkLayout(uint32_t ffxState) {
    // FFX_RESOURCE_STATE_UNORDERED_ACCESS (1<<0)=1 -> GENERAL (1)
    // FFX_RESOURCE_STATE_COMPUTE_READ     (1<<1)=2 -> SHADER_READ_ONLY_OPTIMAL (5)
    // FFX_RESOURCE_STATE_COPY_SRC         (1<<2)=4 -> TRANSFER_SRC_OPTIMAL (6)
    // FFX_RESOURCE_STATE_COPY_DEST        (1<<3)=8 -> TRANSFER_DST_OPTIMAL (7)
    // FFX_RESOURCE_STATE_GENERIC_READ     (2|4)   -> SHADER_READ_ONLY_OPTIMAL (5)
    if (ffxState == 1u) return 1u;              // VK_IMAGE_LAYOUT_GENERAL
    if (ffxState == 4u) return 6u;              // VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    if (ffxState == 8u) return 7u;              // VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
    if (ffxState == 32u) return 2u;             // VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL (RENDER_TARGET)
    if (ffxState == 64u) return 1000001002u;    // VK_IMAGE_LAYOUT_PRESENT_SRC_KHR (PRESENT)
    if (ffxState == 0u) return 0u;              // VK_IMAGE_LAYOUT_UNDEFINED
    return 5u;                                  // VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
}

// Map FfxSurfaceFormat to VkFormat. Indices below are the AMD FSR 2.2.x
// ffx_types.h enum (v2.2.0/v2.2.1; note v2.1.x lacks the R16G16B16A16_UNORM
// entry at index 4, shifting everything after it by one -- the tracked-image
// lookup in resolveVkFormat is preferred precisely because of that ambiguity,
// and this table is only the untracked fallback). VkFormat numerics verified
// against the Khronos vulkan_core.h enum. UNKNOWN/TYPELESS return 0, which
// ExecuteFsr2PreTonemapTemporal replaces with per-role defaults.
uint32_t FfxFormatToVkFormat(uint32_t ffxFormat) {
    switch (ffxFormat) {
        case 2u:  return 109u; // R32G32B32A32_FLOAT  -> R32G32B32A32_SFLOAT
        case 3u:  return 97u;  // R16G16B16A16_FLOAT  -> R16G16B16A16_SFLOAT
        case 4u:  return 91u;  // R16G16B16A16_UNORM  -> R16G16B16A16_UNORM
        case 5u:  return 103u; // R32G32_FLOAT        -> R32G32_SFLOAT
        case 6u:  return 98u;  // R32_UINT            -> R32_UINT
        case 8u:  return 37u;  // R8G8B8A8_UNORM      -> R8G8B8A8_UNORM
        case 9u:  return 122u; // R11G11B10_FLOAT     -> B10G11R11_UFLOAT_PACK32
        case 10u: return 83u;  // R16G16_FLOAT        -> R16G16_SFLOAT
        case 11u: return 81u;  // R16G16_UINT         -> R16G16_UINT
        case 12u: return 76u;  // R16_FLOAT           -> R16_SFLOAT
        case 13u: return 74u;  // R16_UINT            -> R16_UINT
        case 14u: return 70u;  // R16_UNORM           -> R16_UNORM
        case 15u: return 71u;  // R16_SNORM           -> R16_SNORM
        case 16u: return 9u;   // R8_UNORM            -> R8_UNORM
        case 17u: return 13u;  // R8_UINT             -> R8_UINT
        case 18u: return 16u;  // R8G8_UNORM          -> R8G8_UNORM
        case 19u: return 100u; // R32_FLOAT           -> R32_SFLOAT (depth handled by caller)
        default:  return 0u;   // UNKNOWN / TYPELESS
    }
}

using PFN_ffxFsr2ContextDispatch = int32_t (*)(void* context, const FfxFsr2DispatchDescription* desc);
std::atomic<PFN_ffxFsr2ContextDispatch> g_Original_ffxFsr2ContextDispatch{ nullptr };
void* g_fsr2DispatchTarget = nullptr;
std::atomic<bool> g_fsr2HookInstalled{ false };
// Defect #54 residual: once removed, never reinstall — closes the window
// where a late InstallFsr2Hooks (queue/present retry threads) races
// MH_Uninitialize in HookManager::Shutdown.
std::atomic<bool> g_fsr2Removed{ false };
std::atomic<uint32_t> g_fsr2InFlight{ 0u };
std::mutex g_fsr2HookMutex;
std::mutex g_fsr2DispatchMutex;

struct ScopedFsr2InFlight {
    ScopedFsr2InFlight() { g_fsr2InFlight.fetch_add(1u, std::memory_order_acq_rel); }
    ~ScopedFsr2InFlight() { g_fsr2InFlight.fetch_sub(1u, std::memory_order_acq_rel); }
};

int32_t Hooked_ffxFsr2ContextDispatch(void* context, const FfxFsr2DispatchDescription* desc) {
    ScopedFsr2InFlight inFlightGuard;
    PFN_ffxFsr2ContextDispatch origFn = g_Original_ffxFsr2ContextDispatch.load(std::memory_order_acquire);
    if (!origFn) {
        return -1;
    }
    const auto cfg = ConfigManager::Get().GetConfig();
    // Entry instrumentation (one-shot, BEFORE every early return): proves whether
    // the detour is entered at all and prints the raw dispatch fields plus the
    // guard inputs, so a missing post-guard ABI log can be attributed to a
    // specific guard -- CBR disabled, InterceptFsr2 off, a null resource, or a
    // target-size mismatch (e.g. stock TargetWidth=3840 vs a 1080p output) --
    // rather than to the game never calling through the detoured export.
    {
        static std::atomic<bool> s_loggedEntry{ false };
        if (!s_loggedEntry.exchange(true, std::memory_order_relaxed)) {
            const auto entryDims = RenderTargetManager::Get().GetDimensions();
            const int enabledFlag = CBREngine::Get().IsEnabled() ? 1 : 0;
            const int interceptFlag = cfg.interceptFsr2 ? 1 : 0;
            if (!desc) {
                CBR_LOG_INFO("FSR2 dispatch entered (first call): desc=null ctx=%p enabled=%d interceptFsr2=%d target=%ux%u",
                             context, enabledFlag, interceptFlag,
                             entryDims.fullWidth, entryDims.fullHeight);
            } else {
                CBR_LOG_INFO("FSR2 dispatch entered (first call): ctx=%p cmd=%p enabled=%d interceptFsr2=%d "
                             "color=%p(fmt=%u,%ux%u) depth=%p(fmt=%u) mv=%p(fmt=%u) "
                             "reactive=%p(fmt=%u) trans=%p(fmt=%u) output=%p(fmt=%u,%ux%u) "
                             "render=%ux%u target=%ux%u jitter=(%.6f,%.6f) mvScale=(%.4f,%.4f) near=%.4f far=%.4f reset=%d",
                             context, desc->commandList, enabledFlag, interceptFlag,
                             desc->color.resource, desc->color.description.format,
                             desc->color.description.width, desc->color.description.height,
                             desc->depth.resource, desc->depth.description.format,
                             desc->motionVectors.resource, desc->motionVectors.description.format,
                             desc->reactive.resource, desc->reactive.description.format,
                             desc->transparencyAndComposition.resource, desc->transparencyAndComposition.description.format,
                             desc->output.resource, desc->output.description.format,
                             desc->output.description.width, desc->output.description.height,
                             desc->renderSize.width, desc->renderSize.height,
                             entryDims.fullWidth, entryDims.fullHeight,
                             desc->jitterOffset.x, desc->jitterOffset.y,
                             desc->motionVectorScale.x, desc->motionVectorScale.y,
                             desc->cameraNear, desc->cameraFar, desc->reset ? 1 : 0);
            }
        }
    }
    if (!CBREngine::Get().IsEnabled() || !cfg.interceptFsr2 || !desc ||
        !desc->commandList || !desc->color.resource || !desc->depth.resource || !desc->output.resource ||
        CBREngine::Get().HasDispatchedThisFrame()) {
        return origFn(context, desc);
    }

    const uint32_t renderW = desc->renderSize.width;
    const uint32_t renderH = desc->renderSize.height;
    const uint32_t outW = desc->output.description.width;
    const uint32_t outH = desc->output.description.height;
    if (renderW == 0u || renderH == 0u || outW == 0u || outH == 0u) {
        return origFn(context, desc);
    }

    // DirectX 12 backend path (Phase 3): same entry instrumentation/guards as
    // Vulkan, then the DX12 temporal dispatch. Any failed validation falls
    // through to the game's own FSR 2 dispatch (fail-open).
    if (CBREngine::Get().GetActiveApi() == GraphicsApi::D3D12) {
        const auto dx12Dims = RenderTargetManager::Get().GetDimensions();
        if (dx12Dims.fullWidth != outW || dx12Dims.fullHeight != outH ||
            !ReconstructionPass::Get().IsDX12TemporalReady()) {
            return origFn(context, desc);
        }
        auto resolveDxgiFormat = [](const void* res, uint32_t ffxFmt) -> uint32_t {
            DX12ResourceMeta meta{};
            if (res && RenderTargetManager::Get().LookupDX12ResourceMetadata(const_cast<void*>(res), meta) && meta.format != 0u) {
                return meta.format;
            }
            return DxgiFormatForFfxSurfaceFormat(ffxFmt);
        };
        const uint32_t dx12ColorFmt = resolveDxgiFormat(desc->color.resource, desc->color.description.format);
        const uint32_t dx12DepthFmt = resolveDxgiFormat(desc->depth.resource, desc->depth.description.format);
        const uint32_t dx12VelFmt = desc->motionVectors.resource
            ? resolveDxgiFormat(desc->motionVectors.resource, desc->motionVectors.description.format) : 0u;
        const uint32_t dx12ReactiveFmt = desc->reactive.resource
            ? resolveDxgiFormat(desc->reactive.resource, desc->reactive.description.format) : 0u;
        const uint32_t dx12TransFmt = desc->transparencyAndComposition.resource
            ? resolveDxgiFormat(desc->transparencyAndComposition.resource, desc->transparencyAndComposition.description.format) : 0u;
        const uint32_t dx12OutFmt = resolveDxgiFormat(desc->output.resource, desc->output.description.format);

        bool dx12Dispatched = false;
        {
            std::lock_guard<std::mutex> dispatchLock(g_fsr2DispatchMutex);
            if (CBREngine::Get().HasDispatchedThisFrame()) {
                return origFn(context, desc);
            }
            dx12Dispatched = ReconstructionPass::Get().ExecuteFsr2Dx12PreTonemapTemporal(
                    desc->commandList, CBREngine::Get().GetCurrentFrameIndex(),
                    desc->color.resource, dx12ColorFmt, renderW, renderH,
                    desc->depth.resource, dx12DepthFmt,
                    desc->motionVectors.resource, dx12VelFmt,
                    desc->reactive.resource, dx12ReactiveFmt,
                    desc->transparencyAndComposition.resource, dx12TransFmt,
                    desc->output.resource, dx12OutFmt, outW, outH,
                    desc->jitterOffset.x, desc->jitterOffset.y,
                    desc->motionVectorScale.x, desc->motionVectorScale.y,
                    desc->cameraNear, desc->cameraFar, desc->reset);
            if (dx12Dispatched) {
                // P1-03: restore the game's tracked heaps/root state the same
                // way the OMSet/Close interception paths do after dispatch.
                HookManager::Get().RestoreDX12CmdListState(desc->commandList);
                CBREngine::Get().TryClaimFrameDispatch();
                CBREngine::Get().SetLastStageDurationsMs(
                    ReconstructionPass::Get().GetLastDispatchDurationMs(), 0.0f);
            }
        }
        if (dx12Dispatched) {
            static std::atomic<bool> s_loggedDx12Fsr2{ false };
            if (!s_loggedDx12Fsr2.exchange(true, std::memory_order_relaxed)) {
                CBR_LOG_INFO("Pre-Tonemap FSR 2 Temporal active on DX12! %ux%u -> %ux%u (1x, zero MSAA, no Stage 2, fp16=%d)",
                             renderW, renderH, outW, outH,
                             ReconstructionPass::Get().IsDX12Fp16Enabled() ? 1 : 0);
            }
            return 0; // FFX_OK (native FSR 2 dispatch bypassed, Stage 2 = 0.00 ms)
        }
        return origFn(context, desc);
    }

    // Only intercept when Vulkan backend is active and resources match target output dimensions
    if (CBREngine::Get().GetActiveApi() != GraphicsApi::Vulkan) {
        return origFn(context, desc);
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth != outW || dims.fullHeight != outH) {
        static std::atomic<bool> s_loggedSizeMismatch{ false };
        if (!s_loggedSizeMismatch.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("FSR2 dispatch rejected (first): output=%ux%u target=%ux%u -- set TargetWidth/TargetHeight in cbr.ini to the output size to intercept.",
                         outW, outH, dims.fullWidth, dims.fullHeight);
        }
        return origFn(context, desc);
    }

    // Prefer the true tracked VkFormat (FfxSurfaceFormat has no depth formats:
    // a depth resource reports R32_FLOAT, so the untracked depth fallback maps
    // that one index to D32_SFLOAT instead of R32_SFLOAT).
    auto resolveVkFormat = [](const void* img, uint32_t ffxFmt, bool isDepth) -> uint32_t {
        uint32_t trackedFmt = 0u, trackedSamples = 0u, trackedUsage = 0u;
        if (img && LookupTrackedVulkanImageMetadata(img, trackedFmt, trackedSamples, trackedUsage) && trackedFmt != 0u) {
            return trackedFmt;
        }
        if (isDepth && ffxFmt == 19u /* FFX_SURFACE_FORMAT_R32_FLOAT */) {
            return 126u; // VK_FORMAT_D32_SFLOAT
        }
        return FfxFormatToVkFormat(ffxFmt);
    };
    const uint32_t colorFmt = resolveVkFormat(desc->color.resource, desc->color.description.format, false);
    const uint32_t depthFmt = resolveVkFormat(desc->depth.resource, desc->depth.description.format, true);
    const uint32_t velFmt   = resolveVkFormat(desc->motionVectors.resource, desc->motionVectors.description.format, false);
    const uint32_t outFmt   = resolveVkFormat(desc->output.resource, desc->output.description.format, false);
    uint32_t outTrackedFmt = 0u, outTrackedSamples = 0u, outUsage = 0u;
    if (desc->output.resource) {
        LookupTrackedVulkanImageMetadata(desc->output.resource, outTrackedFmt, outTrackedSamples, outUsage);
    }
    const uint32_t reactiveFmt = desc->reactive.resource
        ? resolveVkFormat(desc->reactive.resource, desc->reactive.description.format, false)
        : 0u;
    const uint32_t transFmt = desc->transparencyAndComposition.resource
        ? resolveVkFormat(desc->transparencyAndComposition.resource, desc->transparencyAndComposition.description.format, false)
        : 0u;
    uint32_t reactTrackedFmt = 0u, reactTrackedSamples = 0u, reactiveUsage = 0u;
    if (desc->reactive.resource) {
        LookupTrackedVulkanImageMetadata(desc->reactive.resource, reactTrackedFmt, reactTrackedSamples, reactiveUsage);
    }
    uint32_t transTrackedFmt = 0u, transTrackedSamples = 0u, transUsage = 0u;
    if (desc->transparencyAndComposition.resource) {
        LookupTrackedVulkanImageMetadata(desc->transparencyAndComposition.resource, transTrackedFmt, transTrackedSamples, transUsage);
    }

    // (The first-call ABI values are logged at detour entry, before the guards.)
    const uint32_t colorLayout    = FfxStateToVkLayout(desc->color.state);
    const uint32_t depthLayout    = FfxStateToVkLayout(desc->depth.state);
    const uint32_t velLayout      = FfxStateToVkLayout(desc->motionVectors.state);
    const uint32_t outLayout      = FfxStateToVkLayout(desc->output.state);
    const uint32_t reactiveLayout = desc->reactive.resource ? FfxStateToVkLayout(desc->reactive.state) : 0u;
    const uint32_t transLayout    = desc->transparencyAndComposition.resource ? FfxStateToVkLayout(desc->transparencyAndComposition.state) : 0u;

    const uint32_t frameIdx = CBREngine::Get().GetCurrentFrameIndex();
    bool dispatched = false;
    {
        std::lock_guard<std::mutex> dispatchLock(g_fsr2DispatchMutex);
        if (CBREngine::Get().HasDispatchedThisFrame()) {
            return origFn(context, desc);
        }
        dispatched = ReconstructionPass::Get().ExecuteFsr2PreTonemapTemporal(
                desc->commandList,
                frameIdx,
                desc->color.resource, colorFmt, colorLayout, renderW, renderH,
                desc->depth.resource, depthFmt, depthLayout,
                desc->motionVectors.resource, velFmt, velLayout,
                desc->output.resource, outFmt, outLayout, outW, outH,
                desc->jitterOffset.x, desc->jitterOffset.y,
                desc->motionVectorScale.x, desc->motionVectorScale.y,
                desc->cameraNear, desc->cameraFar, desc->reset, outUsage,
                desc->reactive.resource, reactiveFmt, reactiveLayout, reactiveUsage,
                desc->transparencyAndComposition.resource, transFmt, transLayout, transUsage);
        if (dispatched) {
            CBREngine::Get().TryClaimFrameDispatch();
            CBREngine::Get().SetLastStageDurationsMs(
                ReconstructionPass::Get().GetLastDispatchDurationMs(), 0.0f);
        }
    }
    if (dispatched) {
        static std::atomic<bool> s_loggedFsr2{ false };
        if (!s_loggedFsr2.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("Pre-Tonemap FSR 2 Temporal active! %ux%u -> %ux%u (1x, zero MSAA, no Stage 2, fp16=%d)",
                         renderW, renderH, outW, outH,
                         ReconstructionPass::Get().IsVulkanFloat16Enabled() ? 1 : 0);
        }
        return 0; // FFX_OK
    }

    return origFn(context, desc);
}

} // namespace

bool InstallFsr2Hooks() {
    std::lock_guard<std::mutex> lock(g_fsr2HookMutex);
    if (g_fsr2HookInstalled.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_fsr2Removed.load(std::memory_order_acquire)) {
        return false; // Defect #54: teardown already ran; do not recreate hooks
    }
#if defined(_WIN32)
    HMODULE fsr2Core  = GetModuleHandleA("ffx_fsr2_api_x64.dll");
    HMODULE fsr2Vk    = GetModuleHandleA("ffx_fsr2_api_vk_x64.dll");
    HMODULE fsr2Dx12  = GetModuleHandleA("ffx_fsr2_api_dx12_x64.dll");
    if (!fsr2Core || (!fsr2Vk && !fsr2Dx12)) {
        static std::atomic<bool> s_loggedMissingFsr2{ false };
        if (!s_loggedMissingFsr2.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("InstallFsr2Hooks: FSR2 DLLs not loaded yet (core=%p vk=%p).",
                         static_cast<const void*>(fsr2Core),
                         static_cast<const void*>(fsr2Vk));
        }
        return false;
    }
    void* dispatchAddr = reinterpret_cast<void*>(GetProcAddress(fsr2Core, "ffxFsr2ContextDispatch"));
    if (!dispatchAddr) {
        CBR_LOG_WARN("InstallFsr2Hooks: ffx_fsr2_api_x64.dll loaded without ffxFsr2ContextDispatch export.");
        return false;
    }
    void* origPtr = nullptr;
    const MH_STATUS createStatus = MH_CreateHook(dispatchAddr,
                      reinterpret_cast<void*>(&Hooked_ffxFsr2ContextDispatch),
                      &origPtr);
    // ALREADY_CREATED on retry means a previous attempt created (but failed
    // to enable/remove) the hook: re-enable it instead of dying forever.
    if (createStatus == MH_OK || createStatus == MH_ERROR_ALREADY_CREATED) {
        if (createStatus == MH_OK && origPtr) {
            // Store trampoline BEFORE MH_EnableHook so concurrent callers never observe nullptr.
            g_Original_ffxFsr2ContextDispatch.store(
                reinterpret_cast<PFN_ffxFsr2ContextDispatch>(origPtr), std::memory_order_release);
        }
        g_fsr2DispatchTarget = dispatchAddr; // remember before enable for retryability
        if (MH_EnableHook(dispatchAddr) == MH_OK) {
            g_fsr2HookInstalled.store(true, std::memory_order_release);
            CBR_LOG_INFO("MinHook: Detoured ffxFsr2ContextDispatch at %p (Pre-Tonemap 1x Temporal ready).", dispatchAddr);
            return true;
        }
        if (MH_RemoveHook(dispatchAddr) == MH_OK) {
            g_Original_ffxFsr2ContextDispatch.store(nullptr, std::memory_order_release);
            g_fsr2DispatchTarget = nullptr;
        } else {
            CBR_LOG_WARN("InstallFsr2Hooks: enable failed and remove failed; hook stays created-but-disabled for retry.");
        }
    }
#endif
    return false;
}

void RemoveFsr2Hooks() {
    std::lock_guard<std::mutex> lock(g_fsr2HookMutex);
    g_fsr2Removed.store(true, std::memory_order_release); // Defect #54 latch (under the same mutex as install)
#if defined(_WIN32)
    if (g_fsr2HookInstalled.exchange(false, std::memory_order_acq_rel) && g_fsr2DispatchTarget) {
        void* target = g_fsr2DispatchTarget;
        g_fsr2DispatchTarget = nullptr;
        // P0-6 order: disable first (no new detour entries), drain in-flight
        // detours, and only then remove the trampoline / null the original.
        // Nulling the original BEFORE the drain let a thread that loaded it
        // afterwards drop the game's FSR 2 call (returned -1).
        MH_DisableHook(target);
        bool drained = false;
        for (int spin = 0; spin < 2000; ++spin) {
            if (g_fsr2InFlight.load(std::memory_order_acquire) == 0u) { drained = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (drained) {
            MH_RemoveHook(target);
            g_Original_ffxFsr2ContextDispatch.store(nullptr, std::memory_order_release);
        } else {
            // Forced-exit path: leave the (disabled) trampoline and original
            // intact rather than freeing them under a live detour thread.
            CBR_LOG_WARN("RemoveFsr2Hooks: drain timed out (inFlight=%u); leaving disabled trampoline intact.",
                         g_fsr2InFlight.load(std::memory_order_acquire));
        }
    }
#endif
}

} // namespace cbr
