# Software Requirements Specification (SRS)

**Project Name:** RDR2 Checkerboard Rendering Mod (CBR)  
**Document ID:** SRS-RDR2CBR-001  
**Version:** 1.0  
**Standard:** IEEE Std 830-1998  
**Author & Co-Owner:** Shreyas Pawar  
**Date:** September 2026  

---

## 1. Introduction

### 1.1 Purpose
This Software Requirements Specification (SRS) describes the detailed functional, mathematical, and non-functional requirements for the *Red Dead Redemption 2 Checkerboard Rendering Mod* (`rdr2-cbr.asi`).

### 1.2 Scope
The software package provides a real-time graphics interception and compute reconstruction pipeline for RDR2, delivering a 4K checkerboard-reconstructed image on Windows systems running Vulkan or DirectX 12.

### 1.3 Definitions and Acronyms
- **CBR:** Checkerboard Rendering.
- **MSAA:** Multi-Sample Anti-Aliasing.
- **MV:** Motion Vectors (screen-space velocity buffer).
- **RAGE:** Rockstar Advanced Game Engine.
- **ASI:** A renamed dynamic link library (`.asi`) loaded automatically by game loaders into the process address space.
- **Disocclusion:** The reveal of geometry in the current frame that was occluded in the previous frame, rendering temporal history invalid.

---

## 2. System Architecture & Detailed Functional Requirements

### 2.1 FR-01: Injection & Hook Lifecycle
- **FR-01.1:** The module must initialize from `DllMain` upon `DLL_PROCESS_ATTACH` in a dedicated background worker thread to prevent blocking game initialization.
- **FR-01.2:** The module must verify the host process name (`RDR2.exe`). If running in an unsupported process, it must cleanly detach without throwing exceptions.
- **FR-01.3:** Process exit retains a dead-by-design hook policy to prevent multi-threaded teardown hazards (`CBRInitThread` safely aborts without races), while `Shutdown()` frees allocated Vulkan/DX12 resources on explicit teardown.

### 2.2 FR-02: Render Target Interception & Resolution Scaling
- **FR-02.1:** The system shall hook Vulkan image creation (`vkCreateImage`), command buffer viewports (`vkCmdSetViewport`), and scissors (`vkCmdSetScissor`).
- **FR-02.2:** When a candidate 3D scene geometry viewport matching output dimensions ($W \times H$, e.g., $3840 \times 2160$) is detected, the dimensions shall be dynamically downscaled to quarter resolution:
  $$W_{\text{render}} = \frac{W}{2}, \quad H_{\text{render}} = \frac{H}{2}$$
- **FR-02.3:** The intercepted render target shall be configured with `VK_SAMPLE_COUNT_2_BIT` (2× MSAA) in Vulkan, or `SampleDesc.Count = 2` in DirectX 12.
- **FR-02.4:** UI, HUD, and minimap rendering passes must be detected and preserved at native full resolution (3840×2160) without downscaling.

### 2.3 FR-03: Subpixel Jitter & Sampling Strategy
- **FR-03.1 (Strategy A - Viewport Shift Jitter):** On odd frames (`frameIndex & 1u`), primary and secondary CB geometry viewports are offset horizontally by **`-0.5 * shiftDir`** quarter-res texels (`JitterManager::GetQuarterViewportShiftX` / `BuildQuarterViewport`), aligning fixed 2× MSAA sample evaluation at $u_{\text{target}} = 2(q_x + s_x) + \text{shiftDir}$; even frames remain unshifted, and `ShiftOnlyGeometryPasses` excludes single-target fullscreen quads (`maxDrawsSeen <= 2`).
- **FR-03.2 (Strategy B - Programmable Sample Locations):** For hardware supporting `VK_EXT_sample_locations`, the viewport is kept stationary at integer pixels while sample positions alternate per frame:
  - Even Frames: Sample 0 at $(0.75, 0.75)$, Sample 1 at $(0.25, 0.25)$
  - Odd Frames: Sample 0 at $(0.25, 0.75)$, Sample 1 at $(0.75, 0.25)$
- **FR-03.3 (Mutual Exclusivity):** Strategy A and Strategy B must remain strictly mutually exclusive to prevent destructive sample cancellation.
- **FR-03.4 (AOB Camera Pattern Scanner):** The system shall scan game memory using wildcard byte signatures to automatically locate camera projection matrix pointers with RIP-relative address resolution.

### 2.4 FR-04: Reconstruction Compute Pass
- **FR-04.1:** Reconstruction runs as Stage 1 compute (`cbr_reconstruct[_fp16].spv` / `_quad.spv`, using Zero-Copy direct `VkImageView`s when `VK_IMAGE_USAGE_SAMPLED_BIT` is present) + standalone Stage 2 (`cbr_guided_present[_fp16].comp` in native-quarter `1/2` mode), timed independently via `VkQueryPool`. Odd-frame resets signal bit `4` (`16u`) in `CBRCameraUniforms` (`u_CameraReserved`) so `u_FrameIndex & 1u` parity never inverts.
- **FR-04.2 (Single-Pixel Pipeline):** Standard single-pixel compute pipeline (`cbr_reconstruct.comp`, `cbr_reconstruct.hlsl`) with $16 \times 16 \times 1$ thread group dimensions.
  - Dispatch dimension for $3840 \times 2160$:
    $$\text{Groups}_X = \lceil 3840 / 16 \rceil = 240, \quad \text{Groups}_Y = \lceil 2160 / 16 \rceil = 135$$
- **FR-04.3 (Quad-Based Pipeline):** Quad-based compute pipeline (`cbr_reconstruct_quad.comp`) processing 1 Quad ($2 \times 2 = 4$ pixels) per thread with $8 \times 8 \times 1$ thread group dimensions (64 threads = 256 pixels total per workgroup).
  - Maximizes L1/L2 texture cache spatial locality matching Wave64 (AMD Vega) and dual Wave32 (NVIDIA Pascal).
  - Dispatch dimension for $3840 \times 2160$:
    $$\text{Groups}_X = \lceil 3840 / 16 \rceil = 240, \quad \text{Groups}_Y = \lceil 2160 / 16 \rceil = 135$$
- **FR-04.4:** For each full-resolution pixel $(x, y)$, the shader evaluates its checkerboard phase parity:
  $$\text{PixelParity} = (x + y) \pmod 2$$
  - If $\text{PixelParity} == (\text{FrameIndex} \pmod 2)$, the pixel is **Active Current Sample** and resolved directly from the 2× MSAA buffer.
  - If $\text{PixelParity} \neq (\text{FrameIndex} \pmod 2)$, the pixel is **Missing Sample** and must be reconstructed from temporal history.

### 2.5 FR-05: Temporal History Reprojection & Linearized Depth Validation
- **FR-05.1:** For missing samples, velocity is point-fetched from Strategy A aligned quarter coordinates (`velCoord = MapPixelToSample(motionCoord, frameParity).quarter`), scaled by `(VelocityScaleX, VelocityScaleY)`, checked for NaN/Inf prior to `clamp(-0.5, 0.5)`, and used to compute:
  $$\mathbf{UV}_{\text{prev}} = \mathbf{UV}_{\text{curr}} - \mathbf{V}(x, y) - \mathbf{\Delta Jitter} \times \text{JitterCompensation}$$
- **FR-05.2:** The shader performs a linearized depth validation test supporting standard and Reversed-Z with infinite far plane (`depth_convention.h`, `cardinalValid[4]`, explicit `currIsSky != prevIsSky` skybox check, and capped `dynamicTolerance` scaling):
  $$\Delta Z_{\text{lin}} = \frac{|Z_{\text{lin,curr}}(x, y) - Z_{\text{lin,prev}}(\mathbf{UV}_{\text{prev}})|}{\max(Z_{\text{lin,curr}}, 10^{-5}) \cdot \max(\text{DepthTolerance}, 10^{-4})}$$
  - If $\Delta Z_{\text{lin}} \le 1.0$, reprojection is deemed **Valid**, and the color is sampled bilinearly from History Buffer $N-1$.
  - If $\Delta Z_{\text{lin}} > 1.0$, the pixel is deemed **Disoccluded**, and the color is reconstructed via spatial cross-bilateral filter from the current frame's 4 adjacent active checkerboard samples.
  - Active samples that trigger fallback safely preserve their native sample color and depth.

### 2.6 FR-06: Neighborhood Variance Color Clipping
- **FR-06.1:** To suppress temporal ghosting on dynamic objects and dynamic lighting across static surfaces, reprojected history color $C_{\text{prev}}$ must be clamped within the statistical variance bounding box of current frame neighbors:
  $$\mu = \frac{1}{N}\sum_{i \in \text{Kernel}} C_{\text{curr}}(i), \quad \sigma = \sqrt{\frac{1}{N}\sum_{i \in \text{Kernel}} (C_{\text{curr}}(i) - \mu)^2}$$
  $$C_{\min} = \mu - \gamma \sigma, \quad C_{\max} = \mu + \gamma \sigma \quad (\gamma = 1.25\text{ via } \texttt{kVarianceClipGamma})$$
  $$C_{\text{final}} = \text{clamp}(C_{\text{prev}}, C_{\min}, C_{\max})$$
- **FR-06.2:** Variance clipping is applied unconditionally (without `isMoving` guards) to prevent checkerboard crawl on static geometry while suppressing ghosting from dynamic shadows.
- **FR-06.3:** Clamping is performed in the YCoCg color space (or RGB when configured) to prevent chroma fringing and color bleeding.

### 2.7 FR-07: Motion Vector Acquisition & Depth Unprojection Fallback
- **FR-07.1:** The primary motion vector source shall be intercepted from the RAGE engine's internal velocity buffer.
- **FR-07.2:** If the engine velocity buffer is unavailable, the fallback module must compute camera-only velocity vectors using:
  $$\mathbf{P}_{\text{world}} = \text{InverseProjectionMatrix}_{\text{curr}} \times \mathbf{P}_{\text{ndc}}$$
  $$\mathbf{P}_{\text{prev\_ndc}} = \text{ViewProjectionMatrix}_{\text{prev}} \times \mathbf{P}_{\text{world}}$$
  $$\mathbf{V}_{\text{fallback}} = \mathbf{P}_{\text{ndc}} - \mathbf{P}_{\text{prev\_ndc}}$$

### 2.8 FR-08: MIP LOD Bias Injection & Centralized Limits
- **FR-08.1:** Intercept sampler creation and descriptor updates (`vkCreateSampler`, `CreateSampler`) to inject a constant `mipLodBias = -1.0f`.
- **FR-08.2:** The $-1.0\text{f}$ bias guarantees full 4K Nyquist frequency detail during quarter-resolution shading passes.
- **FR-08.3:** All dimension, configuration, buffer, and clipping limits are centralized in `include/cbr/limits.h` (`kVarianceClipGamma = 1.25f`, `kMinSwapchainExtent = 320`, `kMaxSwapchainExtent = 16384`).

### 2.9 FR-09: Telemetry Overlay, Hotkeys & Diagnostic Modes
- **FR-09.1:** Toggleable telemetry OSD activated via `F11` or `Insert` (active even when bypassed), plus live `DebugView` cycler on `F9` (`0 -> 1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7 -> 0`, flushing temporal history when returning to `Normal`).
- **FR-09.2:** Supported debug visualizers (`0..7` implemented across Stage 1/2 shaders):
  - Mode 0: Normal CBR Output (+ Stage 2 Guided Present chroma/contrast + optional RCAS)
  - Mode 1: Checkerboard Sample Pattern (visualizing alternating subpixel grid)
  - Mode 2: Disocclusion Heatmap (Green = Valid Reprojection, Red = Disoccluded Fallback)
  - Mode 3: Motion Vector Field
  - Mode 4: Quarter-Resolution Raw Color
  - Mode 5: Spatial Baseline Resolve (average of 4 cardinal samples)
  - Mode 6: Raw Stage 1 HDR Reconstruction (Filmic tonemapped, bypasses Stage 2 guide)
  - Mode 7: `SampleDiff` 2× MSAA Sub-Pixel Delta Map (Green = Sample 0 vs Sample 1 color delta, Red = depth delta, Dark Blue = 1× shading)

### 2.10 FR-10: Configuration File
- **FR-10.1:** Settings read from `cbr.ini` placed alongside `RDR2.exe`:
  ```ini
  [General]
  Enabled = true
  TargetWidth = 3840
  TargetHeight = 2160
  MsaaSamples = 2
  PreferredApi = Vulkan
  SamplingStrategy = StrategyA
  MipLodBias = -1.0

  [Reconstruction]
  DepthTolerance = 0.010
  EnableColorClamping = true
  ColorSpace = YCoCg
  HistoryWeight = 0.90
  EnableSpatialFallback = true
  EnableMotionDilation = true
  VelocityScaleX = 1.0
  VelocityScaleY = 1.0

  [Jitter]
  ScopeSampleRateShading = true
  ShiftOnlyGeometryPasses = true

  [Debug]
  ShowOverlay = false
  DebugView = 0
  LogToFile = true

---

## 3. Non-Functional Software Requirements

### 3.1 Performance Requirements
- GPU compute time for the resolve pass must be $\le 1.8\,\text{ms}$ on GTX 1070 Ti at 4K.
- CPU hook overhead per draw call $\le 0.05\,\mu\text{s}$.

### 3.2 Threading & Safety
- All hook callbacks must be reentrant and thread-safe across multiple command recording threads.
- History ping-pong buffer transitions must include appropriate execution and memory barriers (`VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT`).

---

## 4. Requirements Traceability Matrix

| Requirement | Description | Status | Implementation Component |
|---|---|---|---|
| **FR-01** | Injection & Lifecycle | **VERIFIED & AUDITED** | `main.cpp`, `hooks.cpp`, `crash_handler.cpp` |
| **FR-02** | Render Target & Viewport Interception | **COMPLETE & AUDITED** | `hooks_vulkan.cpp`, `render_target_manager.cpp` |
| **FR-03** | Subpixel Jitter & Sampling Strategy | **COMPLETE & AUDITED** | `jitter_manager.cpp`, `hooks_vulkan.cpp`, `pattern_scanner.cpp` |
| **FR-04** | Reconstruction Pass (`Stage 1` + `Stage 2`, Zero-Copy & FP16) | **COMPLETE & CI-VERIFIED** | `reconstruction_pass.cpp`, `cbr_reconstruct[_fp16].comp`, `cbr_guided_present[_fp16].comp`, `cbr_reconstruct_quad.comp`, `cbr_reconstruct.hlsl` |
| **FR-05** | Temporal Reprojection, Skybox & Linear Depth Test | **COMPLETE & CI-VERIFIED** | `cbr_reconstruct.comp`, `cbr_reconstruct_quad.comp`, `cbr_reconstruct.hlsl`, `depth_convention.h` |
| **FR-06** | YCoCg/RGB/ICtCp Variance Clipping (`kEnableICtCp`) | **COMPLETE & CI-VERIFIED** | `cbr_reconstruct.comp`, `cbr_reconstruct_quad.comp`, `cbr_reconstruct.hlsl`, `limits.h` |
| **FR-07** | Shifted Motion Vectors (`velCoord`, `VelocityScaleX/Y`) & Camera Fallback | **COMPLETE (CAMERA GATED)** | Per-sample MSAA `R16G16_SFLOAT` velocity (`sampler2DMS`, `texelFetch` at `sampleIdx`; 1× resolve on spatial path) + `MapPixelToSample` `velCoord` + `binding = 7` / `b1` unprojection (`CameraMatrixVerified`) |
| **FR-08** | MIP LOD Bias (-1.0f) & Centralized Limits | **COMPLETE & CI-VERIFIED** | `config.h`, `limits.h`, `cbr.ini`, selective `vkCreateSampler` |
| **FR-09** | Telemetry OSD (`F11`), `F9` Cycler & Modes (`0..7`) | **OSD + HOTKEYS COMPLETE** | `ui_overlay.cpp`, `cbr_guided_present.comp`, shaders (visual ImGui draw layer open) |
| **FR-10** | Configuration Management | **COMPLETE & CI-VERIFIED** | `config.cpp`, `cbr.ini`, `limits.h` |

