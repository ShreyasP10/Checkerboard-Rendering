# Vulkan Hooking & Pipeline Interception Guide for RDR2

**Project:** RDR2 Checkerboard Rendering Mod (CBR)  
**Target API:** Vulkan 1.2 / 1.3 | Windows x64  
**Target Engine:** Rockstar Advanced Game Engine (RAGE)  
**Maintainer:** Shreyas Pawar  

---

## 1. Overview & Architecture

Vulkan uses an Explicit Multi-Layer Loader Architecture. Unlike DirectX, where interfaces expose virtual method tables (VMT), Vulkan dispatching involves:
1. **Loader (`vulkan-1.dll`):** Dispatches calls from the application to the appropriate Installable Client Driver (ICD), such as NVIDIA's `nvoglv64.dll`.
2. **Device & Instance Dispatch Tables:** The application queries function pointers using `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr`.

```
[RDR2 Executable]
       │
       ▼ calls vkQueuePresentKHR
[vulkan-1.dll Export / Trampoline]  <─── Injected MinHook Detour (Hooked_vkQueuePresentKHR)
       │
       ▼ (if unhooked)
[NVIDIA ICD (nvoglv64.dll)]
```

---

## 2. Hooking Techniques: Evaluation & Selection

| Method | Mechanism | Stability in RDR2 | Complexity | Recommendation |
|---|---|---|---|---|
| **A. Export Detour (MinHook)** | Inline detour of exported functions in `vulkan-1.dll` (`vkQueuePresentKHR`, `vkCreateSwapchainKHR`) | ⭐⭐⭐⭐⭐ Highest | Low-Medium | **Primary (Recommended)** |
| **B. GetProcAddr Interception** | Hook `vkGetInstanceProcAddr` & `vkGetDeviceProcAddr` to return custom wrapper function pointers | ⭐⭐⭐⭐ High | Medium | **Secondary / Fallback** |
| **C. Implicit Vulkan Layer** | Register custom JSON manifest layer in Windows registry (`VK_LAYER_PATH`) | ⭐⭐⭐ Medium | High | Overkill for ASI mod |

### Selected Strategy: Export Detour + ProcAddr + Pipeline/RenderPass Interception
Because `vulkan-1.dll` exports entry points while RAGE also resolves device dispatch functions via `vkGetDeviceProcAddr`, [`src/hooks_vulkan.cpp`](../src/hooks_vulkan.cpp) installs MinHook detours across loader exports (`vkQueuePresentKHR`, `vkCreateSwapchainKHR`, `vkDestroySwapchainKHR`, `vkCreateDevice`, `vkDestroyDevice`, `vkAcquireNextImageKHR`/`2KHR`, `vkCreateRenderPass`/`2`/`2KHR`, `vkCreateGraphicsPipelines`, `vkCreateSampler`, `vkCreateImage`, `vkDestroyImage`, `vkCreateImageView`, `vkDestroyImageView`, `vkCreateFramebuffer`, `vkBeginCommandBuffer`, `vkCmdExecuteCommands`, `vkCmdSetViewport`/`WithCount`, `vkCmdSetScissor`/`WithCount`, `vkCmdBeginRenderPass`/`2`, `vkCmdEndRenderPass`/`2`, `vkCmdBeginRendering`/`KHR`, `vkCmdEndRendering`/`KHR`, `vkCmdResolveImage`, `vkCmdSetSampleLocationsEXT`) and wraps `vkGetDeviceProcAddr` / `vkGetInstanceProcAddr` cleanly. Note also that internal allocations use `SetRawVulkanDeviceProcResolver` so CBR's own Vulkan calls never re-enter hooked entry points.

> **Device Feature & Extension Chaining (`Hooked_vkCreateDevice`):** When creating the logical device, CBR probes physical device support and preserves or appends `sampleRateShading` (when `MsaaSamples = 2`), checks `VK_EXT_sample_locations` (calling `SetForceStrategyA(!extSampleLocationsFound)` if Strategy B is unavailable), and checks `VK_KHR_shader_float16_int8` / `VkPhysicalDeviceVulkan12Features::shaderFloat16` to advertise FP16 compute support (`SetVulkanFloat16Enabled`).

---

## 3. Step-by-Step Implementation

### Step 3.1: Intercepting Swapchain Creation (`vkCreateSwapchainKHR`)

When RDR2 creates or resizes its window / swapchain, `vkCreateSwapchainKHR` is invoked. To avoid requiring external Vulkan SDK headers at compilation time, CBR employs headerless ABI extraction with compile-time layout assertions:

```cpp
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
};
static_assert(offsetof(MinimalVkSwapchainCreateInfoKHR, sType) == 0, "ABI drift");
static_assert(offsetof(MinimalVkSwapchainCreateInfoKHR, imageExtent) == (sizeof(void*) == 8 ? 44 : 28), "ABI drift: imageExtent offset");

int Hooked_vkCreateSwapchainKHR(
    void* device,
    const void* pCreateInfo,
    const void* pAllocator,
    void* pSwapchain)
{
    if (!g_Original_vkCreateSwapchainKHR) return -3; // VK_ERROR_INITIALIZATION_FAILED

    int result = g_Original_vkCreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
    if (result == 0) { // VK_SUCCESS
        uint32_t w = 0, h = 0;
        if (pCreateInfo) {
            uint32_t sType = 0;
            std::memcpy(&sType, pCreateInfo, sizeof(sType));
            constexpr uint32_t kVkStructureTypeSwapchainCreateInfoKHR = 1000001000;
            if (sType == kVkStructureTypeSwapchainCreateInfoKHR) {
                MinimalVkSwapchainCreateInfoKHR info{};
                std::memcpy(&info, pCreateInfo, sizeof(info));
                w = info.imageExtent.width;
                h = info.imageExtent.height;
                if (w > 16384 || h > 16384) { w = 0; h = 0; } // Bounds protection
            }
        }
        try { CBREngine::Get().OnSwapchainRecreated(w, h); } catch (...) {}
    }
    return result;
}
```

---

### Step 3.2: Frame Interception & Presentation (`vkQueuePresentKHR`)

Every rendered frame passes through `vkQueuePresentKHR` before being displayed on screen:

```cpp
int Hooked_vkQueuePresentKHR(void* queue, const void* pPresentInfo) {
    if (!g_Original_vkQueuePresentKHR) {
        return -3; // VK_ERROR_INITIALIZATION_FAILED
    }

    const auto* presentInfo = static_cast<const VkPresentInfoKHR*>(pPresentInfo);

    // 1. Notify engine frame lifecycle
    try {
        CBREngine::Get().OnPrePresent(queue, presentInfo);
    } catch (...) {
        CBR_LOG_ERROR("Exception caught during CBR OnPrePresent; proceeding to native present.");
    }

    // 2. Call original presentation
    int result = g_Original_vkQueuePresentKHR(queue, pPresentInfo);

    try {
        CBREngine::Get().OnPostPresent(queue);
    } catch (...) {
    }

    return result;
}
```

---

### Step 3.3: Dynamic Viewport/Scissor Downscaling & Pipeline Scoping
To handle both full-res interception and native quarter-resolution (`Resolution Scale = 1/2`) passes cleanly:

1. **Primary & Secondary Geometry Pass Detection:** `HandleBeginRenderPassCommon` / `PrepareCandidatePassBegin` tracks full-resolution candidate passes (`rpCandidateGeometryPass`) as well as native quarter-resolution (`quarterWidth × quarterHeight`) 2× MSAA geometry passes. `RecordTrackedRenderPass` records `hasMsaa2x` across both depth and color attachments (so depth-only pre-passes preserve 2× metadata), and `Hooked_vkBeginCommandBuffer` + `Hooked_vkCmdExecuteCommands` propagate candidate geometry classification cleanly to secondary command buffers (`rpHasDepth && (rpHasMsaa2x || rpColorCount >= 2u)`, without requiring `rpHasHdrColor`), refreshing `PassSlot::lastFrame` on acquisition/reuse.
2. **Strategy A (Odd-Frame `-0.5f * dir` Viewport Shift) & `ShiftOnlyGeometryPasses`:** Under `x_fb = 0.5 * u_target + vp.x`, shifting the 2× MSAA sampling grid right by `+1` target pixel (`shiftDir = +1`) requires shifting `vp.x` by **`-0.5f * shiftDir`** (`JitterManager::GetQuarterViewportShiftX` / `BuildQuarterViewport`) on odd frames while even frames stay unshifted (`0.0f`). When `ShiftOnlyGeometryPasses = true`, per-`VkRenderPass` `maxDrawsSeen` is tracked and single-target (`rpColorCount == 1`) fullscreen passes with `maxDrawsSeen <= 2` are excluded from the shift to prevent deferred post-FX edge clipping and UV drift.
3. **Strategy B (Stationary Viewport + Dynamic `VK_EXT_sample_locations`):** Keeps the viewport unshifted (`shiftDir = 0`), enables `VkPipelineSampleLocationsStateCreateInfoEXT` and appends `VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT` in `Hooked_vkCreateGraphicsPipelines` for geometry PSOs, and calls `vkCmdSetSampleLocationsEXT` per pass. Automatically falls back to Strategy A (`SetForceStrategyA(true)`) on hardware/drivers lacking `VK_EXT_sample_locations` (e.g., Vega 7 APUs).
4. **Pipeline Sample-Rate Shading (`vkCreateGraphicsPipelines`):** In 2× MSAA mode with `ScopeSampleRateShading = true`, forced `sampleShadingEnable = VK_TRUE, minSampleShading = 1.0f` is applied only to 2× MSAA pipelines with `depthWriteEnable != 0` (static or dynamic), MRT (`attachmentCount >= 2` / `colorCount >= 2`), `alphaToCoverageEnable != 0`, or HDR+2× render passes (`rpHdr2x`), keeping single-target non-depth deferred fullscreen quads at 1× shader rate.
5. **Selective Sampler `MipLodBias` (`Hooked_vkCreateSampler`) & UI Passthrough:** Applies `MipLodBias` (`-1.0f`) selectively to tiling (`REPEAT`/`MIRRORED_REPEAT`), mipmapped (`maxLod > 1.0`, anisotropic or trilinear) samplers while skipping shadow compare samplers and `CLAMP_TO_EDGE` LUT/bloom/IBL chains. Swapchain and utility passes remain at native resolution.

---

### Step 3.4: Mid-Frame & Pre-Present Two-Stage Execution (`vkCmdEndRenderPass` & `vkQueuePresentKHR`)
CBR supports two paths depending on whether RDR2 renders natively at full resolution or `1/2` (`960×540`) quarter resolution:

1. **Full-Res Interception (`OnScenePassEnd`):** Copies quarter color/depth/velocity (`ValidateImageTransfer` gated), dispatches `cbr_reconstruct[_fp16].spv` / `cbr_reconstruct_quad.comp`, and blits back to the offscreen 1× scene target before UI.
2. **Native-Quarter 2× MSAA Two-Stage Composite (`ExecuteNativeQuarter2xCbrComposite`):**
   - **Zero-Copy Direct View Binding (when `zeroCopyEligible`):** When game quarter `hdrColor` and `D32S8`/`D32F` depth both expose `VK_IMAGE_USAGE_SAMPLED_BIT` (`0x4`) with matching `2×` samples, CBR creates/caches `VkImageView`s (`GetOrCreateCachedVulkanImageView`, invalidated cleanly inside `Hooked_vkDestroyImage` / `vkDestroyDevice`), transitions game attachments directly to `SHADER_READ_ONLY_OPTIMAL` (including both `DEPTH | STENCIL = 0x6` aspects on `D24_S8` / `D32_S8` barriers per `VUID-VkImageMemoryBarrier-image-03320`), binds them straight into the active `uboSlot`, and restores them afterward — bypassing both 2× `CopyImageRegion` transfers (`CopyImageRegion` remains active as automatic fallback when `SAMPLED_BIT` is absent).
   - **Stage 1 (`cbr_reconstruct[_fp16].spv`):** Runs 2× temporal checkerboard reconstruction (`suppressRcas = true` via `u_CameraReserved` bit `32u`, `kEnableICtCp` specialization constant, parity-preserving `forceHistoryReset` bit `16u`), fetching velocity resolved from `R16G16_SFLOAT` MSAA (`vkCmdResolveImage`).
   - **Stage 2 (`cbr_guided_present[_fp16].spv`):** Transitions `historyColor` to `SHADER_READ_ONLY_OPTIMAL` (while keeping bindings `0..1` bound to valid `1×` views per `VUID-vkCmdDispatch-OpTypeImage-07027`), signals `hasCbrHistory` (`| 8u`), transfers HDR-to-SDR luminance ratio + bounded `chromaDelta` + shadow `addContrast` over `swapchainGuide` (with single-barrier fast path when `SharpeningStrength <= 0`, or `18×18` packed-FP16 `s_rcasTile[324]` RCAS when `> 0`), passes through `DebugView 1..7`, and blits `presentOut` to the swapchain. Independent GPU timestamps (`Stage 1: 0..1`, `Stage 2: 2..3`) are read via `VkQueryPool`.

---

### Step 3.5: Programmable Sample Locations (`vkCmdSetSampleLocationsEXT`)

When `SamplingStrategy = StrategyB` is configured in `cbr.ini`, CBR utilizes the `VK_EXT_sample_locations` extension:

1. **2× MSAA Grid Alternation:**
   - **Even Frames (Parity 0):** Sample 0 at $(0.75, 0.75)$, Sample 1 at $(0.25, 0.25)$.
   - **Odd Frames (Parity 1):** Sample 0 at $(0.25, 0.75)$, Sample 1 at $(0.75, 0.25)$.
2. **Mutual Exclusivity Enforced:** As established in `CHECKERBOARD.md`, viewport jitter is disabled when Strategy B is active to avoid sample cancellation.

---

## 4. Vulkan Descriptor Pooling & Barrier Management

In `reconstruction_pass.cpp`, CBR manages compute pipeline resources dynamically:

### Descriptor Set Layout (Bindings 0–7, Ring-Buffered `kMaxInFlightFrames = 4`)
* Binding 0: `u_QuarterColorMSAA` (`sampler2DMS` / `sampler2D` in Stage 1, Zero-Copy `VkImageView` when eligible; `1×` dummy/history view in Stage 2)
* Binding 1: `u_QuarterDepthMSAA` (`sampler2DMS` / `sampler2D` in Stage 1, Zero-Copy depth-only view when eligible; `1×` dummy/history depth view in Stage 2)
* Binding 2: `u_HistoryColor` (`sampler2D`, Linear Clamp; Stage-1 reconstructed HDR in Stage 2)
* Binding 3: `u_HistoryDepth` (`sampler2D`, Point Clamp)
* Binding 4: `u_Velocity` (`sampler2DMS` at `dims.msaaSamples` in 2× mode, point-fetched per `sampleIdx`; `sampler2D` on the 1× path; graded quarter-res `swapchainGuide` in Stage 2)
* Binding 5: `u_OutputImage` (`image2D rgba16f`, write-only storage; `presentOut` in Stage 2)
* Binding 6: `u_OutputDepth` (`image2D r32f`, write-only storage)
* Binding 7: `CBRCameraData` (`UNIFORM_BUFFER`, `160`-byte `std140` matrices, sharpening, `VelocityScaleX`/`Y`, and `u_CameraReserved` flags, ring-buffered across 4 slots at stride `256` B)

### Execution Barriers (Two-Stage Native-Quarter Flow)
```
[RDR2 Geometry + PostFX + Swapchain Guide Captured]
          │
          ▼  (Batched Transfer + Sync2/Depth|Stencil 0x6 Barriers; Zero-Copy or Copy fallback)
  [Stage 1 Compute: cbr_reconstruct[_fp16].spv (10x10 LDS, kEnableICtCp spec)]
          │
          ▼  (Compute -> Compute Read/Write Barrier + Zero-Copy Game Color/Depth Restore)
  [Stage 2 Compute: cbr_guided_present[_fp16].spv (18x18 packed-FP16 fast path or RCAS)]
          │
          ▼  (Compute Write -> Transfer Src -> Final Swapchain Blit)
  [vkQueuePresentKHR Presentation]
```

---

## 5. Fallback & Anti-Crash Invariants

1. **Loader Lock Isolation:** Neither `CrashHandler::Install()` (`LoadLibraryExA("dbghelp.dll", LOAD_LIBRARY_SEARCH_SYSTEM32)` + snapshot helpers) nor hook installation executes inside `DllMain`. `CrashHandler::Install()` and hooks execute safely on `CBREngine::Initialize()` / `CBRInitThread`.
2. **Swapchain Recreation & Teardown Integrity:** `Hooked_vkDestroySwapchainKHR` purges only swapchain handles while keeping persistent `VkRenderPass`, `VkImage`, `VkImageView`, and `VkFramebuffer` maps intact across Alt+Tab and fullscreen transitions; `Hooked_vkDestroyDevice` / `vkDestroyImage` purge cached Zero-Copy `VkImageView`s.
3. **Device Lost Handling:** If `VK_ERROR_DEVICE_LOST` or `VK_SUBOPTIMAL_KHR` occurs, tear down intermediate buffers safely and defer reconstruction until the swapchain is re-established.
4. **SEH Safe Memory Scanning:** Memory signature scans for camera matrices use structured exception handling (`__try`/`__except`) and `VirtualQuery` bounds verification to prevent access violations.
5. **Strict Exception Suppression:** Graphics APIs expect pure C calling conventions (`VKAPI_CALL`). Never leak a C++ exception into RDR2's render thread.

