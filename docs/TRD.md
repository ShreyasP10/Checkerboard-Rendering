# Technical Requirements Document (TRD)

**Project Name:** RDR2 Checkerboard Rendering Mod (CBR)  
**Document ID:** TRD-RDR2CBR-001  
**Version:** 1.0  
**Author & Co-Owner:** Shreyas Pawar  
**Date:** September 2026  

---

## 1. System Architecture & Component Breakdown

The architecture is composed of six modular subsystems:

```
+-------------------------------------------------------------------------+
|                              cbr_engine                                 |
|                                                                         |
|  +--------------------+   +-----------------------+   +--------------+  |
|  |    HookManager     |   | RenderTargetManager   |   | JitterManager|  |
|  | - Vulkan Hooks     |   | - 2x MSAA Targets     |   | - Matrix Calc|  |
|  | - DX12 Hooks       |   | - History Ping-Pong   |   | - Uniform Inj|  |
|  | - MinHook Core     |   | - VRAM Allocator      |   |              |  |
|  +---------+----------+   +-----------+-----------+   +-------+------+  |
|            |                          |                       |         |
|            +--------------------------+-----------------------+         |
|                                       |                                 |
|                                       v                                 |
|                     +-----------------------------------+               |
|                     |        ReconstructionPass         |               |
|                     | - Pipeline & Descriptor Sets      |               |
|                     | - Compute Shader Dispatch         |               |
|                     | - Barrier Synchronization         |               |
|                     +-----------------+-----------------+               |
|                                       |                                 |
|                                       v                                 |
|                     +-----------------------------------+               |
|                     |         UIOverlay & Config        |               |
|                     | - ImGui Overlay                   |               |
|                     | - cbr.ini Parser / Logger         |               |
|                     +-----------------------------------+               |
+-------------------------------------------------------------------------+
```

---

## 2. API Interception & Hooking Strategy

For comprehensive step-by-step guidance, refer to:
* **Engineering Master Plan:** [nextImplementationPhase.md](../nextImplementationPhase.md)
* **Vulkan Technical Guide:** [VULKAN_HOOKING_GUIDE.md](VULKAN_HOOKING_GUIDE.md)

### 2.1 Vulkan Interception Architecture
The mod intercepts the Vulkan runtime via `vulkan-1.dll` (`src/hooks_vulkan.cpp`):
1. **Dynamic DLL Hooking via MinHook:** Intercepts exported symbols and device proc tables (`vkGetDeviceProcAddr`, `vkGetInstanceProcAddr`):
   - `vkCreateDevice` & `vkDestroyDevice`: Probes physical device `sampleRateShading`, `shaderFloat16` (`VK_KHR_shader_float16_int8` / Vulkan 1.2 features), and `VK_EXT_sample_locations` (forcing Strategy A fallback when absent), and cleans up cached resources on teardown.
   - `vkQueuePresentKHR`: Coordinates frame lifecycle (`OnPrePresent`, `OnPostPresent`), tracking presentation intervals, hotkeys (even while bypassed), and swapchain parity.
   - `vkCreateSwapchainKHR` & `vkDestroySwapchainKHR`: Captures backbuffer resolution, linear/sRGB format (`VK_FORMAT_R16G16B16A16_SFLOAT` = 97 properly handled as linear scRGB), and swapchain recreation events while preserving persistent `VkRenderPass` maps.
   - `vkAcquireNextImageKHR` / `vkAcquireNextImage2KHR`: Tracks active swapchain image index.
   - `vkCmdSetViewport` / `WithCount` & `vkCmdSetScissor` / `WithCount`: Intercepts scene geometry passes for quarter-res downscaling or Strategy A **`-0.5f * shiftDir`** odd-frame viewport shifting while keeping UI/HUD passes unshifted.
   - `vkCmdBeginRenderPass` / `2`, `vkCmdEndRenderPass` / `2`, `vkCmdBeginRendering` / `KHR`, `vkCmdEndRendering` / `KHR`, `vkBeginCommandBuffer`, `vkCmdExecuteCommands`: Detects candidate scene geometry passes across primary and secondary command buffers (`rpHasDepth && (rpHasMsaa2x || rpColorCount >= 2u)`), and via `ShiftOnlyGeometryPasses` excludes single-target fullscreen quads (`maxDrawsSeen <= 2`) from Strategy A shifting.
   - `vkCreateGraphicsPipelines`: With `ScopeSampleRateShading = true`, scopes forced 2× per-sample shading (`minSampleShading = 1.0f`) to depth-writing / MRT / alpha-to-coverage / HDR-2× pipelines, and injects Strategy B `VkPipelineSampleLocationsStateCreateInfoEXT` dynamic state when active.
   - `vkCreateImage`, `vkDestroyImage`, `vkCreateImageView`, `vkDestroyImageView`, `vkCreateFramebuffer`, `vkCreateSampler`, `vkCmdResolveImage`, `vkCmdSetSampleLocationsEXT`: Tracks attachment metadata, invalidates Zero-Copy cached `VkImageView`s, resolves MSAA velocity, and biases tiling scene samplers (`-1.0f`).

```cpp
// Hook prototype for vkQueuePresentKHR with safe fallback
int Hooked_vkQueuePresentKHR(void* queue, const void* pPresentInfo) {
    if (!g_Original_vkQueuePresentKHR) return -3; // VK_ERROR_INITIALIZATION_FAILED

    try {
        CBREngine::Get().OnPrePresent(queue, pPresentInfo);
    } catch (...) {
        // Exception suppression: never let C++ exceptions spill into RDR2 render thread
    }

    int result = g_Original_vkQueuePresentKHR(queue, pPresentInfo);

    try {
        CBREngine::Get().OnPostPresent(queue);
    } catch (...) {}

    return result;
}
```

### 2.2 Sampling Strategy Differentiation
To prevent destructive sample cancellation, the mod strictly isolates two mutually exclusive sampling mechanisms:
1. **Strategy A (Viewport Shift Jitter):**
   - Applies a **`-0.5f * shiftDir`** horizontal quarter-pixel offset in `vkCmdSetViewport` on odd frames (`u_target = 2*(qx + sx - vpShiftX) = 2*(qx + sx) + shiftDir`).
   - Works universally across all Vulkan drivers without requiring extension support.
2. **Strategy B (Programmable Sample Locations):**
   - Keeps the viewport stationary at integer pixel coordinates (`u_ShiftDirection = 0`).
   - Programmatically alters 2× MSAA sample positions using `vkCmdSetSampleLocationsEXT` (`VK_EXT_sample_locations`) and dynamic state wired in `vkCreateGraphicsPipelines`, falling back to Strategy A automatically when unsupported.
   - Even frames: $(0.75, 0.75)$ and $(0.25, 0.25)$; Odd frames: $(0.25, 0.75)$ and $(0.75, 0.25)$.

### 2.3 AOB Camera Pattern Scanner
For automated camera projection matrix interception:
- `pattern_scanner.cpp` performs IDA-style byte signature scanning with wildcards across the game executable memory space.
- Resolves RIP-relative instruction offsets (`ResolveRipRelative`) to acquire camera projection matrices dynamically.
- Protected by Structured Exception Handling (`__try` / `__except`) and `VirtualQuery` memory page bounds checking.

### 2.4 DirectX 12 Interception Architecture
On DX12, [`src/hooks_dx12.cpp`](../src/hooks_dx12.cpp) resolves MSVC VMT indices via a dummy device/swapchain (`Present` 8, `Present1` 22, `ResizeBuffers` 13, `ResizeBuffers1` 39, `ExecuteCommandLists` 10, `RSSetViewports` 21, `ResourceBarrier` 26, `SetDescriptorHeaps` 28, `Close` 9, `OMSetRenderTargets` 46, device `CreateCommittedResource` 27 / `CreatePlacedResource` 29 / `CreateRenderTargetView` 20 / `CreateDepthStencilView` 21). The backend is capture-gated fail-open: a thread-safe per-resource `D3D12_RESOURCE_STATES` tracker (`include/cbr/dx12_support.h`, whole-resource + per-subresource + split barriers) plus creation-hook metadata identify quarter-resolution 2× MSAA attachments; until color+depth are captured every detour is a pass-through. Two dispatch paths then arm: (1) pre-tonemap FSR 2 temporal (`shaders/cbr_temporal_1x.hlsl` port: reactive `t5`/`t6` masks, typeless-depth SRV mapping, 1×1 dummy fallbacks, variable-ratio like Vulkan, history ping-pong + copy-back, native dispatch bypassed with Stage 2 = 0), and (2) zero-copy `Texture2DMS` 2× MSAA reconstruction with MSAA-velocity resolve and full-size copy-back. Synchronization uses an internal fence with 3-frame CBV/descriptor/timestamp rings retired by fence completion (never CPU-stalled), and `ResizeBuffers[1]` drains the fence before teardown. Eight DXIL variants (reconstruct SM 6.0/SM 6.2 FP16 + temporal SM 6.0/SM 6.2 FP16, LDS/no-LDS via `Temporal1xNoLds`) are selected via `Native16BitShaderOpsSupported`. Full report: [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md).

---

## 3. GPU Memory Management & Buffers

### 3.1 Buffer Allocation Specifications (at 3840×2160 Target)

| Resource Identifier | Dimensions | Format | Usage / Flags | Memory Size |
|---|---|---|---|---|
| `QuarterColorMSAA` | 1920×1080 | `VK_FORMAT_R16G16B16A16_SFLOAT` (2× MSAA) | Color Attachment, Transfer Dst, Sampled | ~31.64 MiB |
| `QuarterDepthMSAA` | 1920×1080 | `VK_FORMAT_D32_SFLOAT_S8_UINT` / `D32_SFLOAT` (2× MSAA) | Depth Attachment, Transfer Dst, Sampled | ~15.82 MiB |
| `HistoryColor_A` | 3840×2160 | `VK_FORMAT_R16G16B16A16_SFLOAT` | Storage Image, Sampled | ~63.28 MiB |
| `HistoryColor_B` | 3840×2160 | `VK_FORMAT_R16G16B16A16_SFLOAT` | Storage Image, Sampled | ~63.28 MiB |
| `HistoryDepth_A/B` | 3840×2160 | `VK_FORMAT_R32_SFLOAT` (ping-pong) | Storage Image, Sampled | ~63.28 MiB |
| `OutputColor/Depth` | — | *(Omitted via Item M-06; writes directly to ping-pong history)* | — | 0.00 MiB |
| **Total Core 4K CBR** | | | | **237.30 MiB (248.83 MB)** |

*All memory is allocated via `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` (`D24_UNORM_S8_UINT` / `D32_SFLOAT_S8_UINT` barriers include `VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT` = `0x6`, while views/copies isolate `DEPTH_BIT` = `0x2`). When game `hdrColor` and `depth` expose `VK_IMAGE_USAGE_SAMPLED_BIT`, Stage 1 uses cached Zero-Copy `VkImageView`s directly without copying into `QuarterColorMSAA` / `QuarterDepthMSAA`.*

---

## 4. Mathematical Formulation of the Checkerboard Reconstruction

### 4.1 Subpixel Sample & Viewport Offset
Under the quarter-resolution 2× MSAA rasterizer grid (`kStandardSample2x`), standard sample offsets are $S_0 = (0.75, 0.75)$ and $S_1 = (0.25, 0.25)$ in `[0, 1]` quarter-texel coordinates (`y`-down). On odd frames under Strategy A (`vp.x += GetQuarterViewportShiftX`), the viewport transform $x_{\text{fb}} = \frac{1}{2} u_{\text{target}} + \text{vp.x}$ maps each hardware sample to target coordinate:
$$u_{\text{target}} = 2(q_x + s_x - \text{vpShiftX}), \qquad \text{vpShiftX}(t) = \begin{cases} -0.5 \cdot \text{dir} & \text{if } t \bmod 2 = 1 \\ 0.0 & \text{if } t \bmod 2 = 0 \text{ or Strategy B} \end{cases}$$

### 4.2 Parity Test
For any full-resolution pixel coordinate $(x, y) \in [0, W-1] \times [0, H-1]$:
$$\text{Phase}(x, y) = (x + y) \pmod 2, \qquad \text{ActiveFramePhase}(t) = t \pmod 2$$
`MapPixelToSample(p, parity, shiftDir, targetW)` additionally marks left/right border columns where unclamped $q_x \notin [0, q_{\max,x}]$ as `isActive = false` (falling back cleanly rather than clamping duplicate neighbors).

### 4.3 Motion Vector Reprojection & Shifted Velocity Sampling
Motion vectors are point-fetched at the nearest-depth Strategy A shifted quarter coordinate:
$$\mathbf{q}_{\text{vel}} = \text{MapPixelToSample}(\text{motionCoord}, t \bmod 2).\text{quarter}$$
$$\mathbf{v} = \text{clamp}\big(\text{rawVel} \cdot (v_{\text{scaleX}}, v_{\text{scaleY}}),\; -0.5,\; +0.5\big)$$
$$(u_{\text{hist}}, v_{\text{hist}}) = (u, v) - \mathbf{v} - \Delta\mathbf{J} \cdot (\text{JitterCompensation} \cdot \text{jitterDampener})$$
Non-finite finiteness (`isnan` / `isinf`) is tested **before** clamping so `±Inf` velocities force disocclusion cleanly rather than saturating at `±0.5`.

### 4.4 Disocclusion, Skybox Detection & Linearized Depth Delta Validation
Let $Z_{\text{lin,curr}} = \text{LinearizeDepth}(Z_{\text{curr}})$ and $Z_{\text{lin,prev}} = \text{LinearizeDepth}(Z_{\text{prev}})$ (with `bool cardinalValid[4]` replacing magic sentinel bounds and $Z_{\text{lin}} \to \text{NaN}$ if all 4 cardinal depths are invalid). Skybox/infinite-far transitions (`currIsSky != prevIsSky`, with Reversed-Z $d \le 10^{-6}$ or Standard $d \ge 1 - 10^{-6}$) trigger disocclusion directly, and `dynamicTolerance` scales safely with capped distance (`min(1 + 0.0005 * currentLinear, 5.0)`). Odd-frame history resets carry bit `4` (`16u`) in `CBRCameraUniforms::reservedPad` so `u_FrameIndex & 1u` stays uncorrupted.

### 4.5 Karis Inverse-Luma Neighborhood Variance Color Clipping
Neighborhood moments `m1`/`m2` are accumulated in FP32 weighted by Karis inverse luma $w_i = \frac{1}{1 + \max(0, L_i)}$ in `YCoCg`, `RGB`, or specialized `ICtCp` (`kEnableICtCp`), using $\gamma = 2.0$ on static pixels and $\gamma = 1.25$ (`kVarianceClipGamma`) on moving pixels before clamping history inside $[C_{\min}, C_{\max}] \cap [\mu - \gamma\sigma, \mu + \gamma\sigma]$.

### 4.6 Debug Visualization Modes (Modes 0–7, Cycle via `F9`)
All shaders implement diagnostic modes controlled via `u_DebugView` (cycled live via `VK_F9` with passthrough in `cbr_guided_present.comp`):
- **Mode 0 (Normal):** Full reconstructed image (+ Stage 2 Guided Present luminance ratio, bounded `chromaDelta`, shadow `addContrast`, and optional `18×18` RCAS). Cycling back to `0` triggers `ResetHistory()` (`reservedPad |= 16u`).
- **Mode 1 (Checkerboard Mask):** White ($1.0$) for natively shaded samples this frame; dark grey ($0.05$) for temporally reconstructed pixels.
- **Mode 2 (Disocclusion Heatmap):** Green -> Yellow -> Red gradient (`Red` = disoccluded / skybox edge / bad velocity / frame reset).
- **Mode 3 (Motion Vectors):** Directional color wheel (`RG` = direction around `0.5`, `B` = speed).
- **Mode 4 (Raw Quarter-Resolution):** Nearest-upsampled raw quarter-resolution color (filmic tonemapped in Stage 2).
- **Mode 5 (Spatial Baseline Resolve):** Pure 4-cardinal spatial average baseline (filmic tonemapped in Stage 2 for A/B comparison).
- **Mode 6 (Raw Stage 1 HDR):** Raw Stage-1 full-resolution HDR reconstruction via `FilmicLuminanceToneMap` (bypasses Stage-2 swapchain guide).
- **Mode 7 (`SampleDiff`):** Compares 2× MSAA Sample `0` vs Sample `1` per quarter texel (**Green** = color delta `|s0-s1|*8`, **Red** = depth delta `|d0-d1|*500`, **Dark Blue** `(0,0,0.08)` = identical 1× shading rate).

---

## 5. GPU Architecture Optimizations & Compute Kernels

### 5.1 Stage 1 (`cbr_reconstruct[_fp16].comp` / `.hlsl`) & Stage 2 (`cbr_guided_present[_fp16].comp`)
1. **Warp / Wavefront Sizing:** Workgroups are $16 \times 16 = 256$ threads ($8$ warps on Pascal Wave32, $4$ full wavefronts on AMD GCN 5.0 Wave64), with cooperative `10×10` Stage-1 LDS preloading executed prior to bounds-check returns.
2. **Specialization, Explicit FP16 & Cache Optimizations:**
   - Stage 1 declares `layout(constant_id = 0) const uint kEnableICtCp = 0u;` (`VkSpecializationInfo`), keeping `pow(..., 0.25)` stripped out of VGPRs unless `ColorSpace = ICtCp`.
   - `#ifdef CBR_USE_FP16` enables `GL_EXT_shader_explicit_arithmetic_types_float16` (`_fp16.spv` targets compiled with `--target-env vulkan1.1`) for color, RCAS, and packed `uvec2` LDS tiles (`s_auxTile[324]`/`s_rcasTile[324]`) while preserving 32-bit floats for depth/UVs/moments.
   - Stage 2 lives standalone in `cbr_guided_present.comp` using a single-barrier `s_auxTile[324]` fast path when `SharpeningStrength <= 0.0`, an `18×18` packed FP16 RCAS apron when `> 0.0`, and `12×12` EASU fallback in `1×` spatial mode.

### 5.2 Quad-Based Compute Pipeline (`cbr_reconstruct_quad.comp`)
1. **1 Quad (2×2 Pixels) per Thread:**
   - Each thread resolves 4 adjacent target pixels simultaneously, using an $8 \times 8 \times 1$ workgroup (64 threads = 256 pixels).
   - Exploits spatial proximity to drastically increase L1/L2 texture cache hit rates when sampling quarter-resolution MSAA textures.
2. **Shared Subgroup Alignment:**
   - Perfectly aligns with Wave64 (AMD Vega) and dual Wave32 (NVIDIA Pascal), reducing workgroup dispatch overhead.

---

## 6. Build, Integration & ABI Hardening Requirements

- **Compiler:** MSVC v143 (Visual Studio 2022) with `/std:c++20` and `/O2 /Oi /Ot`, or MinGW-w64 with `-std=c++20`.
- **Target Platform:** `x64` Windows.
- **ABI Safety, Ring Buffering & Loader-Lock Discipline:**
  - `MinimalVkSwapchainCreateInfoKHR`, `MinimalVkPresentInfoKHR`, and `MinimalVkPipelineSampleLocationsStateCreateInfoEXT` are verified via `static_assert` on sizes and offsets.
  - `ReconstructionPushConstants` (`80` B) and `CBRCameraUniforms` (`160` B, ring-buffered across `kMaxInFlightFrames = 4` slots at stride `256` B) are `static_assert`ed against shader blocks.
  - `CrashHandler::Install()` and hook installation never execute under `DllMain`'s OS loader lock; logger teardown avoids unsafe exit-time joins.
  - Detailed math & shader contracts live in [`SHADER_PIPELINE_AND_MATH.md`](SHADER_PIPELINE_AND_MATH.md).

## 7. Industry References & Prior Art

1. **Intel Corporation (2018):** Trapper Mcferron & Adam Lake. *Checkerboard Rendering for Real-Time Upscaling on Intel® Integrated Graphics*. Whitepaper & DirectX 12 Mini-Engine sample code. Formally derives the 2× MSAA 4-quadrant sample coverage theorem, Shade Resolve Target (SRT) for deferred pipelines, Check Shading Occlusion (CSO) vs. Assume Shading Occluded (ASO), and MipLODBias = -0.5f. Detailed in [`docs/INTEL_CBR_REFERENCE.md`](INTEL_CBR_REFERENCE.md).
2. **Ubisoft (2016):** Jalal El Mansouri. *Rendering Rainbow Six Siege*. GDC 2016. Quarter-resolution 2× MSAA with temporal anti-aliasing resolve.
3. **Guerrilla Games & Kojima Productions (2017):** Giliam de Carpentier & Kohei Ishiyama. *Decima: Advances in Lighting and AA*. SIGGRAPH 2017. 45-degree rotation grid alignment for post-processing anti-aliasing.
4. **EA DICE (2017):** Graham Wihlidal. *4K Checkerboard in Battlefield 1 and Mass Effect: Andromeda (Frostbite)*. GDC 2017. G-Buffer checkerboarding with EQAA integration.
5. **Sony Interactive Entertainment (2016):** Mark Cerny. *Inside PlayStation 4 Pro*. Hardware-level checkerboard ID buffer and custom resolve units.
