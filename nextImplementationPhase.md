# Next Implementation Phase: Runtime Graphics Detours & Frame Interception

**Project:** RDR2 Checkerboard Rendering Mod (CBR)  
**Target Platform:** Red Dead Redemption 2 (`1.0.1491.50`+) | PC (Windows 10/11 x64)  
**Target Hardware:** NVIDIA GeForce GTX 1070 Ti (Pascal GP104) & Vulkan / DirectX 12  
**Baseline Verification:** Passed in-game load test on 2026-10-23 (`rdr2-cbr.asi` at `0x00007FFE9ABA0000`, `vulkan-1.dll` at `0x00007FFE66510000`)

---

## 1. Executive Summary & Objective

In our initial in-game deployment, the mod successfully proved:
1. **Host Stability:** Loaded cleanly via Alexander Blade's ASI loader alongside Lenny's Mod Loader (`vfs.asi`) and Visual Redemption with **zero game crashes or memory corruption**.
2. **Subsystem Readiness:** Configuration loaded from [cbr.ini](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/cbr.ini), allocating 2× MSAA quarter-resolution buffers (1920×1080) with a 237.30 MiB (248.83 MB) VRAM footprint (optimized from the initial 300.59 MiB prototype by eliminating redundant auxiliary output storage buffers in Item M-06).
3. **Safe Fallback:** Because graphics hook stubs were protected by safety flags, the mod timed out gracefully after 60 seconds without disrupting game rendering.

### The Core Goal of This Phase
**Transition from dormant stub hooks to active function detours (via MinHook / API wrapping) that intercept RDR2's graphics pipeline, execute the checkerboard reconstruction compute pass, and blit the reconstructed 4K frame to the swapchain backbuffer prior to presentation.**

```
[RDR2 Render Thread]
        │
        ▼
   RAGE Engine (Draws to 1920x1080 2x MSAA Target + Jitter)
        │
        ▼
[vkQueuePresentKHR / IDXGISwapChain::Present Hooked]
        │
        ├──> 1. Acquire Current Backbuffer & Command Buffer
        ├──> 2. Insert Pipeline Barriers (Layout Transition)
        ├──> 3. Bind Shaders (cbr_reconstruct.comp) + Descriptors
        ├──> 4. Dispatch Compute Reconstruction (3840x2160 grid)
        ├──> 5. Blit / Resolve Reconstructed Image to Swapchain
        └──> 6. Call Original vkQueuePresentKHR / Present
```

---

## 2. Detailed Technical Breakdown & Tasks

### Task 2.1: MinHook Integration & Vulkan Detour Table

#### Problem Statement
Currently, [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp) locates `vulkan-1.dll` and resolves `vkGetInstanceProcAddr`, but returns `false` without modifying the dispatch table.

#### Implementation Steps
1. **Incorporate MinHook / Trampoline Library:**
   - Link `minhook` or vendor an in-tree x64 trampoline engine into [CMakeLists.txt](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/CMakeLists.txt).
   - Alternatively, intercept Vulkan via `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr` hook chain, replacing function pointers in the device dispatch table before RAGE engine calls them.
2. **Detour Targets:**
   - `vkCreateSwapchainKHR`: Intercept swapchain creation to capture the `VkDevice`, backbuffer count, extent (width/height), and format (`VK_FORMAT_B8G8R8A8_UNORM` / `VK_FORMAT_R16G16B16A16_SFLOAT`).
   - `vkDestroySwapchainKHR`: Release allocated compute pipelines, command buffers, and descriptor sets associated with the stale swapchain.
   - `vkQueuePresentKHR`: Intercept every frame right before presentation to execute the CBR reconstruction pass.
   - `vkAcquireNextImageKHR`: Track active backbuffer index.

```cpp
// Target MinHook Hook Structure for Vulkan
MH_STATUS status = MH_CreateHook(
    reinterpret_cast<LPVOID>(pfn_vkQueuePresentKHR),
    reinterpret_cast<LPVOID>(&Hooked_vkQueuePresentKHR),
    reinterpret_cast<LPVOID*>(&g_Original_vkQueuePresentKHR)
);
MH_EnableHook(pfn_vkQueuePresentKHR);
```

---

### Task 2.2: Swapchain Image Acquisition & Command Injection

#### Implementation Steps
1. **Swapchain Resource Tracking:**
   - Enumerate swapchain images via `vkGetSwapchainImagesKHR`.
   - Create a `VkImageView` for each swapchain image for compute write or blit destinations.
2. **Dedicated Command Infrastructure:**
   - Create a dedicated `VkCommandPool` associated with the presentation queue family (`VkQueueFamilyProperties`).
   - Allocate a `VkCommandBuffer` and `VkFence` per swapchain image to ensure non-blocking, multi-frame synchronization without stalling the GPU pipeline.
3. **Pipeline Barriers & Synchronization:**
   - Insert execution barrier transitioning the swapchain backbuffer from `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` to `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` (or `VK_IMAGE_LAYOUT_GENERAL`).
   - Synchronize with the game's render completion semaphore (`waitSemaphoreCount` in `VkPresentInfoKHR`).

---

### Task 2.3: Reconstruction Compute Pass Execution

#### Implementation Steps
1. **SPIR-V Shader Module Management:**
   - Ensure [shaders/cbr_reconstruct.comp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.comp) is compiled to SPIR-V bytecode (`cbr_reconstruct.spv`) during build time via `glslangValidator -V`.
   - Embed or load the binary at runtime via `vkCreateShaderModule`.
2. **Descriptor Set Layout (`m_descriptorSetLayout` / `m_pipelineLayout`):**
   - Binding 0: `u_QuarterColorMSAA` (`VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`)
   - Binding 1: `u_QuarterDepthMSAA` (`VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`)
   - Binding 2: `u_HistoryColor` (`VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`)
   - Binding 3: `u_HistoryDepth` (`VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`)
   - Binding 4: `u_Velocity` (`VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`; bound to `swapchainGuide` in Stage 2)
   - Binding 5: `u_OutputImage` (`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE`; `presentOut` in Stage 2)
   - Binding 6: `u_OutputDepth` (`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE`)
   - Binding 7: `CBRCameraData` (`VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`, std140 matrices & sharpening/composite flags) + 80-byte Push Constants.
3. **Dispatch Dimensions:**
   - Dispatch workgroups covering the 3840×2160 canvas:
     $$\text{Groups}_X = \lceil 3840 / 16 \rceil = 240, \quad \text{Groups}_Y = \lceil 2160 / 16 \rceil = 135$$
4. **Blit / Copy to Swapchain:**
   - Use `vkCmdBlitImage` or direct compute storage write to place the final reconstructed 4K image onto the swapchain backbuffer.
   - Transition swapchain image back to `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` prior to calling original `vkQueuePresentKHR`.

---

### Task 2.4: Camera Projection Matrix & Subpixel Jitter Injection

#### Problem Statement
For checkerboard reconstruction to resolve clean geometry, alternating pixels must be sampled across successive frames.

#### Implementation Steps
1. **Memory Pattern Scanning for RDR2 `1.0.1491.50`:**
   - Scan RAGE camera manager memory space for projection matrix updates.
   - Inject alternating horizontal/vertical subpixel jitter offsets:
     * Frame $N$: $(+0.25 / W, +0.25 / H)$
     * Frame $N+1$: $(-0.25 / W, -0.25 / H)$
2. **Programmable Sample Locations (Vulkan Alternative):**
   - If camera matrix patching is bypassed, utilize `VK_EXT_sample_locations` on the 2× MSAA render target, toggling sample locations between frames according to [CHECKERBOARD.md](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/CHECKERBOARD.md):
     * Frame 0: $(0.75, 0.75)$ and $(0.25, 0.25)$
     * Frame 1: $(0.25, 0.75)$ and $(0.75, 0.25)$

---

### Task 2.5: DirectX 12 Parity Hooking

#### Implementation Steps
1. **Dummy Device Swapchain Method:**
   - In [src/hooks_dx12.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_dx12.cpp), spawn a lightweight hidden window and create a temporary `D3D12CreateDevice` and `IDXGIFactory4::CreateSwapChain`.
   - Query the Virtual Method Table (VMT) of `IDXGISwapChain3` to retrieve the address of `Present` (VMT index 8).
   - Hook `Present` via MinHook or VMT pointer swap.
2. **DX12 Pipeline Execution:**
   - Record compute command list executing [shaders/cbr_reconstruct.hlsl](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.hlsl) on `ID3D12CommandQueue`.

---

## 3. Implementation Roadmap & Timeline

| Phase Subtask | Description | Status | Target Outcome |
|---|---|---|---|
| **Phase 2.1** | MinHook Integration & Vulkan Proc Table Detours | **COMPLETE** | Intercept `vkQueuePresentKHR` & swapchain events reliably |
| **Phase 2.2** | Swapchain Image Tracking & Hook Wiring | **COMPLETE** | Intercept `vkCreateSwapchainKHR`, wire real `VkDevice`, track extent & recreation |
| **Phase 2.3** | SPIR-V Loader & Compute Pipeline Dispatch | **COMPLETE** | Robust SPIR-V loader, `VkComputePipeline` creation, push constants (80B), and `vkCmdDispatch` |
| **Phase 2.4** | Render Target Hooking & Resolution Redirection | **COMPLETE** | Intercept `vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdEndRenderPass`, scale down to 1080p 2× MSAA |
| **Phase 2.5** | Camera Jitter Injection / Sample Locations | **COMPLETE** | Strategy A (0.5px viewport jitter) & Strategy B (`VK_EXT_sample_locations`) + AOB camera pattern scanner |
| **Phase 2.6** | Telemetry, Hotkeys, Stage-2 Split & Pipeline Scoping | **MOSTLY COMPLETE** | `F11`/`Insert` telemetry OSD (`S1`+`S2` `VkQueryPool` timers), `F9` `DebugView` (`0..6`), standalone `cbr_guided_present.comp`, `ScopeSampleRateShading`, and `ShiftOnlyGeometryPasses` complete; visual ImGui swapchain draw layer + DX12 live attachment capture remain Phase 3 |

---

## 4. Verification & Validation Criteria

1. **Safety First:** Mod must never crash RDR2 or throw Vulkan validation errors. If any device call fails, the mod must fall back to the original `vkQueuePresentKHR` immediately.
2. **Visual Fidelity:** Text, HUD, and minimap must remain razor sharp without jitter or blur.
3. **Performance Target:** Overall reconstruction compute pass frame time must execute in **< 2.0 ms** on GTX 1070 Ti at 4K UHD.

---

## 5. RAGE Engine (RDR2) Runtime Rendering Gotchas & Engineering Countermeasures

### 5.1 Dithered Effects & Temporal Accumulation (TAA Interplay)
* **The Gotcha:** RDR2 uses stippled, dithered subpixel patterns for Screen-Space Ambient Occlusion (SSAO), soft contact shadows, character hair/beard alpha cards, and foliage. Meanwhile, running RAGE TAA *before* or on top of Sony 2× MSAA checkerboard frames pre-blurs sub-pixel geometric contrast and adds ghosting/halos, whereas turning TAA Off preserves clean MSAA coverage as long as MSAA velocity (`#018`, `VK_FORMAT_R16G16_SFLOAT`, `samples=2/4`) is captured and resolved (`CanResolveToVelocity`).
* **Countermeasure:**
  1. Default `HistoryWeight` remains **`0.90`** in [cbr.ini](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/cbr.ini) (`LogRageSettingsDiagnostics` warns when `<taa>` is enabled alongside 2× CBR and recommends **TAA = Off** + **MSAA = 2×** for sharpest checkerboard reconstruction).
  2. MSAA velocity targets (`fmt=83, samples=2/4`) are resolved via `vkCmdResolveImage` into `res.velocity` (`1x`), keeping motion reprojection active even with TAA Off.
  3. Subpixel camera projection jitter is decoupled from the game's Halton sequence (see Section 5.5) when `EnableProjectionJitterWrite = true`.

### 5.2 Opaque Deferred vs. Forward Translucent & Fullscreen Render Passes
* **The Gotcha:** RDR2 separates its rendering pipeline into:
  1. Early Depth Pre-Pass (`colorCount == 0`, `draws ~248`) and multi-pass G-Buffer geometry (`LOAD` / `CLEAR` across `#006..#023`, `draws = 12..116`)
  2. Async compute passes (when `<asyncComputeEnabled value="true" />` — disabled recommended)
  3. Single-target fullscreen deferred lighting / post-FX passes (`colorCount == 1`, `draws <= 2`)
  4. Forward translucent pass and Post-processing / UI compositing.
  Applying Strategy A `+0.5 px` viewport shift or `minSampleShading = 1.0f` globally to single-target deferred fullscreen passes adds horizontal 1 px seam clipping, UV drift, and 2× fragment shader cost on Vega APUs.
* **Countermeasure:**
  1. In [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp), `HandleEndRenderPassCommon` gates full-res capture on `rpCandidate && drawThresholdMet` (`draws >= 8u || (hasIndirectCnt && draws >= 2u)`), and `OnScenePassEnd` / `TryClaimFrameDispatch` executes at most once per frame.
  2. `ScopeSampleRateShading = true` limits forced `sampleShadingEnable = VK_TRUE, minSampleShading = 1.0f` in `Hooked_vkCreateGraphicsPipelines` to depth-writing / MRT / alpha-to-coverage 2× MSAA geometry pipelines.
  3. `ShiftOnlyGeometryPasses = true` tracks per-`VkRenderPass` `maxDrawsSeen` and excludes single-target (`rpColorCount == 1`) fullscreen quads (`maxDrawsSeen <= 2`) from Strategy A viewport shift while keeping all G-buffer and depth geometry passes shifted identically.

### 5.3 Camera Cutscenes, Scope Zooms, and Lighting Transitions
* **The Gotcha:** During camera angle transitions in cutscenes, rapid sniper scope zooming, or transitions between interior and exterior spaces, $100\%$ of the temporal history buffer becomes invalid in a single frame. Previously, `ResetHistory()` merely flipped the ping-pong index to `0u` without forcing `u_FrameIndex = 0` in push constants, causing the shader to blend up to $90\%$ of the stale camera frame for 1 to 2 frames.
* **Countermeasure:**
  1. Added an atomic `m_forceHistoryReset` flag in [include/cbr/render_target_manager.h](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/include/cbr/render_target_manager.h).
  2. `ResetHistory()` and `ForceHistoryReset()` arm `m_forceHistoryReset.store(true)`.
  3. In [src/reconstruction_pass.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/reconstruction_pass.cpp), `BuildReconstructionPushConstants()` consumes the flag via `ConsumeForceHistoryReset()` and forces `pc.frameIndex = 0u` for that single dispatch. In both GLSL and HLSL compute shaders, `frameIndex == 0u` marks the entire screen as `isDisoccluded = true`, immediately flushing stale history.
  4. In `SetCameraMatrices()`, cumulative matrix deltas exceeding a cut threshold ($\Delta > 15.0$) automatically invoke `ForceHistoryReset()`.

### 5.4 Dynamic Resolution & Windowed Borderless Alt-Tabbing
* **The Gotcha:** Pressing Alt+Enter, Alt+Tab, or changing monitor displays prompts RDR2 to recreate swapchains or resize render extents. Early implementations cleared all Vulkan tracking maps (`g_images`, `g_imageViews`, `g_framebuffers`, `g_renderPasses`) inside `Hooked_vkDestroySwapchainKHR`, which broke RAGE 8 because RDR2 creates its device-owned `VkRenderPass` objects once at startup and reuses their handles across swapchain recreations—causing G-Buffer passes (`0x50EAE040`) to become untracked and bypass HDR+Depth filtering.
* **Countermeasure:**
  `Hooked_vkCreateDevice` and `UninstallVulkanHooks` clear all tracking maps (`g_images`, `g_imageViews`, `g_framebuffers`, `g_renderPasses`), while individual `Hooked_vkDestroyImage`, `Hooked_vkDestroyImageView`, `Hooked_vkDestroyFramebuffer`, and `Hooked_vkDestroyRenderPass` detours erase destroyed handles immediately. `Hooked_vkDestroySwapchainKHR` intentionally purges ONLY swapchain-specific state (`g_swapchainImages`, `g_activeSwapchain`, `g_verifiedSceneRenderPass`), preserving persistent `VkRenderPass` classification across Alt+Tab and fullscreen/borderless transitions.

### 5.5 Overwriting Halton Subpixel Jitter to Prevent Double-Jittering
* **The Gotcha:** When in-game TAA is active, RDR2 continuously injects a Halton subpixel jitter sequence into elements `proj[8]` and `proj[9]` of its camera projection matrix. In Strategy A, adding CBR's $1.0\text{ px}$ subpixel shift on top of an unknown Halton offset shifts rasterization off the exact $(0.25, 0.25)$ and $(0.75, 0.75)$ diagonal sample centers required by `MapPixelToSample`.
* **Countermeasure:**
  In [src/jitter_manager.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/jitter_manager.cpp) (`ApplyJitterToProjection` and `SetProjectionJitter`), the base offset for symmetric camera frustums ($|\text{cur8}| < 0.015\text{ and }|\text{cur9}| < 0.015$) is clamped to `0.0f`. This overwrites RDR2's native Halton jitter with the exact, deterministic CBR checkerboard subpixel offset, ensuring $100\%$ sample alignment without double-jitter artifacts.

### 5.6 Three Downstream Depth Downsample Passes (SSAO, SSR, and Volumetrics)
* **The Gotcha:** After the main geometry pass finishes, RDR2 executes three separate depth-downsample passes in a single frame: one for Screen-Space Ambient Occlusion (SSAO), one for Screen-Space Reflections (SSR) on water and wet mud, and one for volumetric fog and light-shaft occlusion. If viewport downscaling occurs during the early depth pre-pass (Z-prepass), the game's full-resolution depth buffer only contains valid depth in the top-left quarter quadrant, causing SSAO, water reflections, and sunbeams to either disappear or align to a miniaturized quarter-sized ghost.
* **Countermeasure:**
  In [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp), `rp.isCandidateGeometryPass` requires both `hasHdrColor && hasDepth`. Because the early Z-prepass contains only depth attachments and no color attachments, it is automatically excluded from viewport downscaling and executes at full resolution ($1920\times 1080$ or native swapchain extent). Downstream SSAO, SSR, and Volumetrics read this pristine, full-resolution depth buffer while only the heavy PBR shading passes run at quarter resolution.

### 5.7 B10G11R11_UFLOAT_PACK32 HDR Format vs. R16G16B16A16_SFLOAT Copy Check
* **The Gotcha:** RDR2 heavily utilizes `VK_FORMAT_B10G11R11_UFLOAT_PACK32` (format 122, 32-bit / 4 bytes per pixel) for intermediate lighting and bloom targets to save memory bandwidth. Vulkan `vkCmdCopyImage` strictly mandates identical texel block sizes (`VUID-vkCmdCopyImage-srcImage-01728`), making raw copies between 32-bit B10G11R11 and 64-bit R16G16B16A16_SFLOAT invalid.
* **Countermeasure:**
  In [src/render_target_manager.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/render_target_manager.cpp), `CanCopyToQuarterColor()` explicitly permits format 122 when operating in 1× APU single-sample mode (`msaaSamples == 1`). In [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp), `Hooked_vkCmdEndRenderPass` automatically branches to `ReconstructionPass::BlitToImage()` using hardware filtering (`VK_FILTER_NEAREST`) to convert B10G11R11 into R16G16B16A16_SFLOAT seamlessly without Vulkan validation errors.

### 5.8 Stencil-Masked Local Lighting & Double-Drawn Forward Translucency
* **The Gotcha:** RDR2 splits lighting into Global Light (sun/moon) and Local Light (lanterns, campfires), using hardware stencil bits (`D32_SFLOAT_S8_UINT`) to mask translucent surfaces. Following deferred lighting, Forward Shading draws translucent surfaces back-to-front twice (back-faces then front-faces). If viewport downscaling desynchronizes between deferred lighting and forward translucency, stencil masks and depth tests mismatch by $2\times$.
* **Countermeasure:**
  Viewport downscaling in [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp) remains active across both deferred lighting and forward translucency passes that share the scene framebuffer attachments, and `OnScenePassEnd` is triggered exactly once right before the multi-mip Bloom downsample chain begins.

### 5.9 Negative MIP LOD Bias (-1.0f) Corrupting Pre-Filtered IBL Cubemaps & Bloom
* **The Gotcha:** RDR2 convolves dynamic environment cubemap mips for Split-Sum Image-Based Lighting (IBL), where mip level encodes surface roughness (mip 0 = mirror chrome, mip 4 = rough mud/cloth). Applying `-1.0f` MIP LOD bias to all anisotropic samplers causes rough materials to sample glossy, mirror-like reflections, making muddy coats and horse fur appear artificially wet or metallic.
* **Countermeasure:**
  In [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp) (`Hooked_vkCreateSampler`), the sampler modification requires:
  `pCreateInfo->addressModeU == kVkSamplerAddressModeRepeat && pCreateInfo->addressModeV == kVkSamplerAddressModeRepeat`.
  Because geometry and terrain material textures tile with `VK_SAMPLER_ADDRESS_MODE_REPEAT` (0), while IBL cubemaps, LUTs, and bloom chains use `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` (2), this strictly confines negative LOD bias to tiling geometry textures, completely safeguarding IBL cubemaps and postfx chains.

### 5.10 Planar Mirror Reflections Running Full Deferred Passes
* **The Gotcha:** When Arthur enters saloons, hotel rooms, or tailor shops with planar mirrors, RDR2 executes a secondary deferred rendering pass from the mirror's reflected frustum. If this pass draws $\ge 250$ draw calls before the main scene pass, `Hooked_vkCmdEndRenderPass` could mistake it for the primary scene pass and corrupt temporal history with the inverted mirror view.
* **Countermeasure:**
  In [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp), `Hooked_vkCmdEndRenderPass` strictly enforces `extentMatchesMainScene`:
  `(rw == sceneDims.fullWidth && rh == sceneDims.fullHeight) || (downscaled && rw == sceneDims.quarterWidth && rh == sceneDims.quarterHeight)`.
  Planar mirrors and cubemaps render to square/off-aspect render targets (e.g. 512×512, 1024×1024) and are rejected unconditionally, preserving the primary camera view.

### 5.11 Quarter-Resolution Raymarched Volumetric Clouds & Fog Aliasing
* **The Gotcha:** RDR2 already evaluates raymarched volumetric clouds and height fog at quarter resolution, accumulating them temporally. Applying whole-frustum camera projection matrix jitter on odd frames induces "screen-door" checkerboard pixelation on clouds, hair, and horse tails.
* **Countermeasure:**
  On APUs and integrated graphics, Strategy A uses subpixel Viewport Shift ($0.5\text{ px}$ horizontal shift on the geometry pass only) rather than global projection matrix perturbation, preventing CBR's 2-phase jitter from polluting the engine's compute-based volumetric cloud raymarcher.

### 5.12 Hardware Tessellation (TS Stage) on Snow and Mud Displacement Maps
* **The Gotcha:** RDR2 writes dynamic deformation (footprints, wagon ruts) to a 2048×2048 displacement map for Parallax Occlusion Mapping and Hardware Tessellation. The hull shader computes subdivision factors from screen-space edge lengths; halving the viewport reduces tessellation density by $50\%$.
* **Impact & Guidance:**
  On the AMD Radeon Vega 7 APU, this density reduction is a major performance benefit, alleviating GCN 5.0 tessellation engine bottlenecks in Valentine and Grizzlies West. On discrete GPUs (GTX 1070 Ti), setting in-game *Tessellation Quality* to **High** or **Ultra** restores full polygon density.

### 5.13 Aggressive G-Buffer Clears & Unwritten Bottom-Right 75% Quadrant Bleed
* **The Gotcha:** RDR2 clears G-buffer targets at the start of each pass (`VK_ATTACHMENT_LOAD_OP_CLEAR`). Rendering only into $[0..\text{quarterWidth}, 0..\text{quarterHeight}]$ leaves the remaining $75\%$ filled with cleared black texels `(0, 0, 0, 0)`. Any linear sampler reading `gameColorImage` directly would bleed black texels into the right and bottom boundaries.
* **Countermeasure:**
  `Hooked_vkCmdEndRenderPass` copies strictly the $[0..\text{quarterWidth}, 0..\text{quarterHeight}]$ subregion into a tightly-sized `res.quarterColor` image using `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` (2). The compute reconstruction shader operates exclusively on the tightly bound scratch buffers and never samples unwritten regions.

### 5.14 Async Compute (`system.xml`) Queue Family Ownership & Pipeline Switches
* **The Gotcha:** When `<asyncComputeEnabled value="true" />` is configured in `system.xml`, RDR2 dispatches volumetric compute tasks to an asynchronous compute queue family. Accessing these attachments from the graphics queue without cross-queue ownership transfers creates synchronization hazards.
* **Guidance:**
  Configuring `<asyncComputeEnabled value="false" />` in `system.xml` is documented and recommended on Pascal GPUs (which lack hardware async compute scheduling) and when using the CBR mod, ensuring all scene attachments remain coherent on the primary graphics queue family.

### 5.15 Weapon Wheel, Pause Map & Photo Mode Shimmer Elimination
* **The Gotcha:** Pausing the game or opening the Weapon Wheel freezes the 3D scene while presenting frames at 60 Hz. Alternating even/odd subpixel offsets on completely static geometry can produce subtle 30 Hz edge shimmering.
* **Countermeasure:**
  In [shaders/cbr_reconstruct.comp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.comp), [shaders/cbr_reconstruct_quad.comp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct_quad.comp), and [shaders/cbr_reconstruct.hlsl](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.hlsl), the active pixel reconstruction branch checks `isStatic`:
  `float effectiveWeight = isStatic ? max(pc.u_HistoryWeight, 0.96) : pc.u_HistoryWeight;`
  `finalColor = mix(currentColor, historyColor.rgb, effectiveWeight);`
  Boosting temporal blend weight to $0.96$ on static frames completely damps 30 Hz parity shimmer to imperceptible levels.



### 5.16 Empirical RDR2 RAGE 8 Multi-Pass Deferred Architecture Telemetry
* **Observed Frame Behavior (`cbr.log` + `rdr2 video cbr issue.mp4`):**
  1. RDR2 on Vulkan splits opaque G-Buffer geometry across multiple SDR MRT `VkRenderPass` invocations (`0x50EAE040`: `candidate=0, hdr=0, depth=1(fmt=126), colors=5(firstFmt=43 R8G8B8A8_SRGB)`, recorded in `cbr.log` across batches of `40, 106, 86, 17, 288` draws per frame alongside depth/stencil `0x941E3430`, plus secondary passes `0x4EC3D880` and `0x73D7CBE0`).
  2. When swapchain recreation wiped `g_renderPasses`, `0x50EAE040` bypassed the tracked filter (`draws=288 >= 250`), shrinking only G-Buffer rasterization + depth into the top-left `960x540` quadrant while downstream deferred lighting and post-processing left native-size surrounding regions frozen (`18.9-24.6 FPS` in `cbr.log`, `19 FPS` OSD, `3.367-4.701 ms` compute overhead).
  3. Downstream lighting resolves into an offscreen `R16G16B16A16_SFLOAT` (`fmt=97`) HDR target (`0x8AB02230`), with tracked HDR+Depth pass `0x50EB0E80` executing only `36` draws (`< 250` single-pass threshold) and full-screen deferred lighting / TAA / post work heavily utilizing compute dispatches (`vkCmdDispatch`).
* **Countermeasure & Active Telemetry:**
  1. `HandleBeginRenderPassCommon` in [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp) now strictly enforces `rpCandidateGeometryPass` whenever `g_renderPasses` is populated (and requires `!colorIsSwapchain && hasHdrAndDepth` otherwise), preventing SDR MRT G-Buffer passes (`fmt=43`) from falsely triggering quarter-resolution viewport downscaling.
  2. Bounded telemetry (`[DIAG-HDR]` for unique `rpCandidate` HDR+Depth passes with `draws >= 1`, and `Hooked_vkCmdDispatch` `[DIAG-DISP]` logging up to 24 unique `(gx, gy, gz)` compute grids for `frameIndex >= 300`) identifies whether RDR2's heavy Deferred Lighting runs in a low-draw HDR graphics pass or `vkCmdDispatch` compute shaders—guiding either low-draw HDR pass tuning or full pre-TAA compute/buffer scaling in the next milestone.

---

### 5.17 RAGE 8 Native Resolution Scale (`1/2` = `960×540`) Single-Pass 12-Tap EASU + `16×16` LDS RCAS Composite
* **Problem Evolution (Observed in Live Test 2 `rdr 2 2nd test.mp4` + `cbr.log`):**
  1. Using RDR2's built-in `Resolution Scale = 1/2` (`960×540`) with `TAA = Medium` runs G-Buffers, Depth (`0x7746B810`, `fmt=130`), Velocity (`0x82C44BA0`), Deferred Lighting, and Volumetrics at `960×540` in lockstep before compositing into the `1920×1080` swapchain (`fmt=44`).
  2. The initial two-pass native-scale prototype (`ce0fa0b`, `d6e2d03`) hooked `960×540 -> 1080p` cleanly without border corruption, but running Pass-1 temporal variance-clipping + `0.90` history blend on top of already-resolved `TAA = Medium` frames kept world output blurry, while Pass-1 (`4.499 ms`) + Pass-2 + redundant `D32S8`/`RG16F` copies + ~32 unbatched `vkCmdPipelineBarrier` calls dropped frame rate to `26 FPS` in Valentine dusk.
* **Countermeasure (`95f6b2a`):**
  1. `ExecuteNativeQuarterEasuComposite(...)` in [src/reconstruction_pass.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/reconstruction_pass.cpp) and [src/hooks_vulkan.cpp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/src/hooks_vulkan.cpp) (`TryConsumeNativeQuarterComposite`) replaces the two-pass temporal loop with a single spatial dispatch (`4` batched `TransitionImageBarriers`, skipping `D32S8`/`RG16F` copies and `history*` buffers, timed via `VkQueryPool` in `RecordDispatchWithGpuTimer`).
  2. `RunGuidedTonemapPresent()` in [shaders/cbr_reconstruct.comp](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.comp) combines a `12×12` LDS preload (`s_easuFilmic[144]`, `s_easuBias[144]`), `pow()`-free sRGB/ACES approximation, 12-tap directional EASU (`EasuFilter12` Lanczos2 with anti-ringing), bounded `[-0.25, +0.25]` filmic bloom/LUT preservation, and `16×16` LDS (`s_rcasTile[256]`) 5-tap display-space RCAS (`0` global RCAS reads).
  3. Tuned `cbr.ini` (`MipLodBias = -1.0`, `SharpeningStrength = 0.55`) and `system.xml` (`anisotropicFiltering = 16`, `POMQuality = Medium`, `decalQuality = High`).

For the full chronological **Problem → Root Cause → Resolution → CI/Live Verification** record of initial CI/build milestones on `2026-12-01`, see [docs/DEVLOG_2026-12-01.md](docs/DEVLOG_2026-12-01.md).

### 5.18 Two-Stage Native-Quarter 2× MSAA Sony CBR (`cbr_guided_present.comp` & `705c8e1`)
* **Problem Evolution (Observed in Live 2× MSAA Test `c56621a` on Vega 7):**
  1. Native-quarter 2× MSAA (`960×540 -> 1920×1080`) captured `hdrColor` (`fmt=97, s=2`), `depth` (`fmt=130, s=2`), and MSAA-resolved velocity (`fmt=83, s=2, resolve=1`), but Stage 2 (`RunGuidedTonemapPresent` embedded inside `cbr_reconstruct.comp`) discarded Stage 1's 1080p color in favor of 540p EASU + clamped Laplacian (`±0.20`), overwrote `DebugView = 1..5`, caused 16×16 RCAS grid seams, inflated `cbr_reconstruct_1x.spv` to 5 shared arrays, left `ICtCp` `pow(..., 0.25)` live in VGPRs, and shifted fullscreen deferred quads while forcing `minSampleShading = 1.0f` globally.
  2. `LogRageSettingsDiagnostics` also misread RDR2's `system.xml` `<msaa value="1" />` (which encodes `0=Off, 1=2x, 2=4x, 3=8x`).
* **Countermeasure (`705c8e1`):**
  1. Split Stage 2 into standalone [`shaders/cbr_guided_present.comp`](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_guided_present.comp) with a seam-free `18×18` RCAS shared tile (`s_rcasTile[324]`), bandwidth-matched HDR-to-SDR luminance ratio + high-frequency chroma delta fusion over `swapchainGuide`, `DebugView = 1..5` passthrough, and new **`DebugView = 6` (`RawStage1Hdr`)**.
  2. Optimized Stage 1 ([`shaders/cbr_reconstruct.comp`](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.comp), [`shaders/cbr_reconstruct_quad.comp`](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct_quad.comp), [`shaders/cbr_reconstruct.hlsl`](file:///c:/Users/Dinesh%20B%20Pawar/OneDrive/Desktop/Checkerboard-Rendering/shaders/cbr_reconstruct.hlsl)): added `kEnableICtCp` specialization-constant dead-stripping via `VkSpecializationInfo`, suppressed recursive Stage 1 RCAS when Stage 2 runs, and reused Step-1 `cardinalLinear` depths in Step 5.
  3. Added 4-timestamp `VkQueryPool` tracking (`S1` + `S2`), fixed `<msaa value="0/1/2/3"/>` diagnostics, added `VK_F9` `DebugView` cycler (`0..6`), and gated `ScopeSampleRateShading` + `ShiftOnlyGeometryPasses`.
