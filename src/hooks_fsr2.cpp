#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include "cbr/cbr_engine.h"
#include "cbr/config.h"
#include "cbr/logger.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"

#include <MinHook.h>
#include <atomic>
#include <cstdint>
#include <cstring>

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
    if (ffxState == 1u) return 1u;      // VK_IMAGE_LAYOUT_GENERAL
    if (ffxState == 4u) return 6u;      // VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    if (ffxState == 8u) return 7u;      // VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
    if (ffxState == 0u) return 0u;      // VK_IMAGE_LAYOUT_UNDEFINED
    return 5u;                          // VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
}

// Map FfxSurfaceFormat subset to VkFormat
uint32_t FfxFormatToVkFormat(uint32_t ffxFormat) {
    switch (ffxFormat) {
        case 2u:  return 109u; // FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT -> R32G32B32A32_SFLOAT
        case 4u:  return 97u;  // FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT -> R16G16B16A16_SFLOAT
        case 5u:  return 122u; // FFX_SURFACE_FORMAT_R11G11B10_FLOAT    -> B10G11R11_UFLOAT_PACK32
        case 6u:  return 37u;  // FFX_SURFACE_FORMAT_R8G8B8A8_UNORM     -> R8G8B8A8_UNORM
        case 7u:  return 43u;  // FFX_SURFACE_FORMAT_R8G8B8A8_SRGB      -> R8G8B8A8_SRGB
        case 8u:  return 83u;  // FFX_SURFACE_FORMAT_R16G16_FLOAT       -> R16G16_SFLOAT
        case 12u: return 126u; // FFX_SURFACE_FORMAT_R32_FLOAT          -> D32_SFLOAT / R32_SFLOAT
        case 13u: return 100u; // FFX_SURFACE_FORMAT_R32_UINT           -> R32_UINT
        case 15u: return 44u;  // FFX_SURFACE_FORMAT_B8G8R8A8_UNORM     -> B8G8R8A8_UNORM
        case 16u: return 50u;  // FFX_SURFACE_FORMAT_B8G8R8A8_SRGB      -> B8G8R8A8_SRGB
        default:  return 0u;
    }
}

using PFN_ffxFsr2ContextDispatch = int32_t (*)(void* context, const FfxFsr2DispatchDescription* desc);
PFN_ffxFsr2ContextDispatch g_Original_ffxFsr2ContextDispatch = nullptr;
void* g_fsr2DispatchTarget = nullptr;
std::atomic<bool> g_fsr2HookInstalled{ false };

int32_t Hooked_ffxFsr2ContextDispatch(void* context, const FfxFsr2DispatchDescription* desc) {
    if (!g_Original_ffxFsr2ContextDispatch) {
        return -1;
    }
    const auto cfg = ConfigManager::Get().GetConfig();
    if (!CBREngine::Get().IsEnabled() || !cfg.interceptFsr2 || !desc ||
        !desc->commandList || !desc->color.resource || !desc->depth.resource || !desc->output.resource) {
        return g_Original_ffxFsr2ContextDispatch(context, desc);
    }

    const uint32_t renderW = desc->renderSize.width;
    const uint32_t renderH = desc->renderSize.height;
    const uint32_t outW = desc->output.description.width;
    const uint32_t outH = desc->output.description.height;
    if (renderW == 0u || renderH == 0u || outW == 0u || outH == 0u) {
        return g_Original_ffxFsr2ContextDispatch(context, desc);
    }

    // Only intercept when Vulkan backend is active and resources match target output dimensions
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (dims.fullWidth != outW || dims.fullHeight != outH) {
        return g_Original_ffxFsr2ContextDispatch(context, desc);
    }

    if (desc->reset) {
        RenderTargetManager::Get().ResetHistory();
    }

    // Prefer the true tracked VkFormat (FfxSurfaceFormat cannot distinguish
    // R32_FLOAT texture vs D32_SFLOAT_S8_UINT depth: both map to 126 by guess).
    auto resolveVkFormat = [](const void* img, uint32_t ffxFmt) -> uint32_t {
        uint32_t trackedFmt = 0u, trackedSamples = 0u, trackedUsage = 0u;
        if (img && LookupTrackedVulkanImageMetadata(img, trackedFmt, trackedSamples, trackedUsage) && trackedFmt != 0u) {
            return trackedFmt;
        }
        return FfxFormatToVkFormat(ffxFmt);
    };
    const uint32_t colorFmt = resolveVkFormat(desc->color.resource, desc->color.description.format);
    const uint32_t depthFmt = resolveVkFormat(desc->depth.resource, desc->depth.description.format);
    const uint32_t velFmt   = resolveVkFormat(desc->motionVectors.resource, desc->motionVectors.description.format);
    const uint32_t outFmt   = resolveVkFormat(desc->output.resource, desc->output.description.format);

    {
        static std::atomic<bool> s_loggedDesc{ false };
        if (!s_loggedDesc.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("FSR2 dispatch ABI check (first call): render=%ux%u output=%ux%u jitter=(%.6f,%.6f) mvScale=(%.4f,%.4f) near=%.4f far=%.4f reset=%d colorFmt=%u depthFmt=%u velFmt=%u outFmt=%u",
                         renderW, renderH, outW, outH,
                         desc->jitterOffset.x, desc->jitterOffset.y,
                         desc->motionVectorScale.x, desc->motionVectorScale.y,
                         desc->cameraNear, desc->cameraFar, desc->reset ? 1 : 0,
                         colorFmt, depthFmt, velFmt, outFmt);
        }
    }
    const uint32_t colorLayout = FfxStateToVkLayout(desc->color.state);
    const uint32_t depthLayout = FfxStateToVkLayout(desc->depth.state);
    const uint32_t velLayout   = FfxStateToVkLayout(desc->motionVectors.state);
    const uint32_t outLayout   = FfxStateToVkLayout(desc->output.state);

    const uint32_t frameIdx = CBREngine::Get().GetCurrentFrameIndex();
    if (ReconstructionPass::Get().ExecuteFsr2PreTonemapTemporal(
            desc->commandList,
            frameIdx,
            desc->color.resource, colorFmt, colorLayout, renderW, renderH,
            desc->depth.resource, depthFmt, depthLayout,
            desc->motionVectors.resource, velFmt, velLayout,
            desc->output.resource, outFmt, outLayout, outW, outH,
            desc->jitterOffset.x, desc->jitterOffset.y,
            desc->motionVectorScale.x, desc->motionVectorScale.y,
            desc->cameraNear, desc->cameraFar, desc->reset)) {
        CBREngine::Get().TryClaimFrameDispatch();
        CBREngine::Get().SetLastStageDurationsMs(
            ReconstructionPass::Get().GetLastDispatchDurationMs(), 0.0f);
        static std::atomic<bool> s_loggedFsr2{ false };
        if (!s_loggedFsr2.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("Pre-Tonemap FSR 2 Temporal active! %ux%u -> %ux%u (1x, zero MSAA, no Stage 2, fp16=%d)",
                         renderW, renderH, outW, outH,
                         ReconstructionPass::Get().IsVulkanFloat16Enabled() ? 1 : 0);
        }
        return 0; // FFX_OK
    }

    return g_Original_ffxFsr2ContextDispatch(context, desc);
}

} // namespace

bool InstallFsr2Hooks() {
    if (g_fsr2HookInstalled.load(std::memory_order_acquire)) {
        return true;
    }
#if defined(_WIN32)
    HMODULE fsr2Core = GetModuleHandleA("ffx_fsr2_api_x64.dll");
    HMODULE fsr2Vk   = GetModuleHandleA("ffx_fsr2_api_vk_x64.dll");
    if (!fsr2Core || !fsr2Vk) {
        return false;
    }
    void* dispatchAddr = reinterpret_cast<void*>(GetProcAddress(fsr2Core, "ffxFsr2ContextDispatch"));
    if (!dispatchAddr) {
        CBR_LOG_WARN("InstallFsr2Hooks: ffx_fsr2_api_x64.dll loaded without ffxFsr2ContextDispatch export.");
        return false;
    }
    if (MH_CreateHook(dispatchAddr,
                      reinterpret_cast<void*>(&Hooked_ffxFsr2ContextDispatch),
                      reinterpret_cast<void**>(&g_Original_ffxFsr2ContextDispatch)) == MH_OK &&
        MH_EnableHook(dispatchAddr) == MH_OK) {
        g_fsr2DispatchTarget = dispatchAddr;
        g_fsr2HookInstalled.store(true, std::memory_order_release);
        CBR_LOG_INFO("MinHook: Detoured ffxFsr2ContextDispatch at %p (Pre-Tonemap 1x Temporal ready).", dispatchAddr);
        return true;
    }
#endif
    return false;
}

void RemoveFsr2Hooks() {
#if defined(_WIN32)
    if (g_fsr2HookInstalled.exchange(false, std::memory_order_acq_rel) && g_fsr2DispatchTarget) {
        MH_DisableHook(g_fsr2DispatchTarget);
        MH_RemoveHook(g_fsr2DispatchTarget);
        g_fsr2DispatchTarget = nullptr;
        g_Original_ffxFsr2ContextDispatch = nullptr;
    }
#endif
}

} // namespace cbr
