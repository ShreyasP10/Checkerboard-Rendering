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
Because `vulkan-1.dll` exports entry points while RAGE also resolves device dispatch functions via `vkGetDeviceProcAddr`, `hooks_vulkan.cpp` installs MinHook detours across loader exports (`vkQueuePresentKHR`, `vkCreateSwapchainKHR`, `vkCreateDevice`, `vkAcquireNextImageKHR`/`2KHR`, `vkCreateRenderPass`/`2`, `vkCreateGraphicsPipelines`, `vkCreateSampler`, `vkCreateImage`/`View`, `vkCreateFramebuffer`, `vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdBeginRenderPass`/`2`, `vkCmdEndRenderPass`/`2`, `vkCmdResolveImage`, `vkCmdSetSampleLocationsEXT`) and wraps `vkGetDeviceProcAddr` / `vkGetInstanceProcAddr` cleanly.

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

1. **Geometry Pass & Native-Quarter Detection:** `HandleBeginRenderPassCommon` / `PrepareCandidatePassBegin` tracks full-resolution candidate passes (`rpCandidateGeometryPass`) as well as native quarter-resolution (`quarterWidth × quarterHeight`) 2× MSAA geometry passes.
2. **Strategy A (Odd-Frame +0.5 px Viewport Shift) & `ShiftOnlyGeometryPasses`:** For `SamplingStrategy::StrategyA`, odd frames apply `+0.5f * shiftSign` (`BuildQuarterViewport`) while even frames stay at integer coordinates. When `ShiftOnlyGeometryPasses = true`, per-`VkRenderPass` `maxDrawsSeen` is tracked and single-target (`rpColorCount == 1`) fullscreen passes with `maxDrawsSeen <= 2` are excluded from the +0.5 px shift to prevent deferred post-FX edge clipping and UV drift.
3. **Strategy B (Stationary Viewport):** Keeps viewport stationary and configures `vkCmdSetSampleLocationsEXT` (`VK_EXT_sample_locations`); auto-falls back to Strategy A when unsupported (e.g., Vega APUs).
4. **Pipeline Sample-Rate Shading (`vkCreateGraphicsPipelines`):** In 2× MSAA mode with `ScopeSampleRateShading = true`, forced `sampleShadingEnable = VK_TRUE, minSampleShading = 1.0f` is applied only to 2× MSAA pipelines with `depthWriteEnable != 0`, MRT (`attachmentCount >= 2` / `colorCount >= 2`), or `alphaToCoverageEnable != 0`, keeping single-target deferred fullscreen passes at 1× shading.
5. **UI/HUD Pass Passthrough:** Swapchain and non-matching utility passes remain untouched at full native resolution.

---

### Step 3.4: Mid-Frame & Pre-Present Two-Stage Execution (`vkCmdEndRenderPass` & `vkQueuePresentKHR`)
CBR supports two paths depending on whether RDR2 renders natively at full resolution or `1/2` (`960×540`) quarter resolution:

1. **Full-Res Interception (`OnScenePassEnd`):** Copies quarter color/depth/velocity (`ValidateImageTransfer` gated), dispatches `cbr_reconstruct.comp` / `cbr_reconstruct_quad.comp`, and blits back to the offscreen 1× scene target before UI.
2. **Native-Quarter 2× MSAA Two-Stage Composite (`ExecuteNativeQuarter2xCbrComposite`):** Captures 2× MSAA HDR color + depth (`D32S8` / `D32F`) + MSAA-resolved velocity (`R16G16_SFLOAT`, `vkCmdResolveImage`), runs **Stage 1** (`cbr_reconstruct.spv`, RCAS suppressed, `kEnableICtCp` specialization constant), transitions `historyColor` to `SHADER_READ_ONLY_OPTIMAL`, and runs **Stage 2** (`cbr_guided_present.spv`) over `swapchainGuide` (HDR-to-SDR luminance ratio + high-frequency chroma delta + seam-free `18×18` RCAS, with `DebugView = 1..6` passthrough) before blitting to the swapchain. Target timings for `Stage 1` (`0..1`) and `Stage 2` (`2..3`) are recorded via `VkQueryPool`.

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

### Descriptor Set Layout (Bindings 0–7)
* Binding 0: `u_QuarterColorMSAA` (`sampler2DMS` / `sampler2D`)
* Binding 1: `u_QuarterDepthMSAA` (`sampler2DMS` / `sampler2D`)
* Binding 2: `u_HistoryColor` (`sampler2D`, Linear Clamp; Stage 1 reconstructed HDR in Stage 2)
* Binding 3: `u_HistoryDepth` (`sampler2D`, Point Clamp)
* Binding 4: `u_Velocity` (`sampler2D`, Point Clamp; graded quarter-res `swapchainGuide` in Stage 2)
* Binding 5: `u_OutputImage` (`image2D rgba16f`, write-only storage; `presentOut` in Stage 2)
* Binding 6: `u_OutputDepth` (`image2D r32f`, write-only storage)
* Binding 7: `CBRCameraData` (`UNIFORM_BUFFER`, std140 matrices, sharpening, and present flags)

### Execution Barriers (Two-Stage Native-Quarter Flow)
```
[RDR2 Geometry + PostFX + Swapchain Guide Captured]
          │
          ▼  (Batched Transfer + Layout Barriers)
  [Stage 1 Compute: cbr_reconstruct.spv (10x10 LDS, kEnableICtCp spec)]
          │
          ▼  (Compute -> Compute Read/Write Barrier on historyColor/Depth)
  [Stage 2 Compute: cbr_guided_present.spv (12x12 EASU + 18x18 RCAS)]
          │
          ▼  (Compute Write -> Transfer Src -> Final Swapchain Blit)
  [vkQueuePresentKHR Presentation]
```

---

## 5. Fallback & Anti-Crash Invariants

1. **Loader Lock Isolation:** Hook installation must never execute inside `DllMain`. It must run on the dedicated `CBRInitThread`.
2. **Device Lost Handling:** If `VK_ERROR_DEVICE_LOST` or `VK_SUBOPTIMAL_KHR` occurs, tear down intermediate buffers immediately and defer reconstruction until the swapchain is re-established.
3. **SEH Safe Memory Scanning:** Memory signature scans for camera matrices use structured exception handling and `VirtualQuery` bounds verification to prevent access violations.
4. **Strict Exception Suppression:** Graphics APIs expect pure C calling conventions (`VKAPI_CALL`). Never leak a C++ exception into RDR2's render thread.

