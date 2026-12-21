# RAGE Engine Generational Architecture & RDR2 Vulkan Hooking Analysis

This document provides a comprehensive technical reference for the internal architecture of the **Rockstar Advanced Game Engine (RAGE)**, tracking its generational evolution from RAGE 1 through RAGE 9, with deep focus on **RAGE 8** (Red Dead Redemption 2) and how its low-level Vulkan rendering pipeline is intercepted by `rdr2-cbr.asi`.

---

## 1. Generational Evolution of the RAGE Engine

While Rockstar's internal **RAGE Technology Group** (Rockstar San Diego, formerly Angel Studios) maintains the engine as a continuous, per-project branched C++ codebase (`rage::grcDevice`, `rage::fwScene`, `rage::phSimulator`) without external version branding, the graphics reverse-engineering community tracks major architectural rewrites across generations:

| Generation & Flagship Titles | Graphics APIs | Core Rendering Pipeline | Anti-Aliasing & Upscaling | Lighting, Volumetrics & Shadows | Signature Engine Leap |
|---|---|---|---|---|---|
| **RAGE 1–4: Early Era**<br>*Table Tennis (2006)*<br>*GTA IV (2008)*<br>*Midnight Club: LA (2008)* | DirectX 9.0c, Xbox 360 Xenos, PS3 LibGCM | Early Deferred Shading (3 MRT G-Buffers: Albedo, Normal+Specular, Stencil/AO); Standard $[0..1]$ Z-buffer | None (stippled alpha / hardware MSAA on 360; 640p upscale on PS3) | Radiosity-baked vertex/lightmap GI; Cascaded Shadow Maps (CSM) with stippled dither fades | Replaced Criterion's RenderWare; integrated Euphoria procedural ragdoll & Bullet physics |
| **RAGE 5–6: Late 7th Gen**<br>*Red Dead Redemption (2010)*<br>*Max Payne 3 (2012)* | DirectX 9 / DirectX 11 (MP3), PS3, Xbox 360 | Hybrid Deferred + Forward pass; hardware tessellation introduced in MP3 DX11 | MSAA + FXAA; hardware 2× MSAA on Xbox 360 | Dynamic time-of-day atmospheric scattering; Screen-Space Ambient Occlusion (SSAO) | Seamless open-world terrain streaming, skeletal muscle deformation, dynamic weather transitions |
| **RAGE 7: 8th Gen Transition**<br>*Grand Theft Auto V (2013 / 2015 PC)* | DirectX 10 / 10.1 / DirectX 11 | Multi-Pass Hybrid Deferred (4 MRT G-Buffers + Reversed-Z logarithmic depth D32S8 + Material ID Stencil) | FXAA, 2×–8× MSAA, NVIDIA TXAA (2025 Enhanced PC update added DLSS/FSR) | Low-poly 6-face dynamic camera cubemap for reflections; 4-cascade CSM; filmic tonemapping | Stencil-tagged mesh categories (`0x89` player, `0x82` vehicle, `0x03` foliage); compute-based auto-exposure |
| **RAGE 8: Modern Low-Level Era**<br>*Red Dead Redemption 2 (2018 Console / 2019 PC)* | Vulkan 1.3, DirectX 12, PS4 GNM, Xbox One | Full Physically Based Rendering (PBR) 6-target G-Buffer + Reversed-Z `D32_SFLOAT_S8_UINT` + Async Compute | PS4 Pro Hardware 2× MSAA Checkerboard Rendering (CBR), TAA, DLSS, FSR 2 | Voxel/raymarched volumetric clouds & fog, split-sum IBL cubemap convolution, 2048×2048 R16_UNORM mud/snow POM | Built from ground up for explicit low-level command buffers (`VkCommandBuffer` / `ID3D12GraphicsCommandList`) and temporal accumulation |
| **RAGE 9: Current-Gen Ray-Traced Era**<br>*GTA V Enhanced (2025 testbed)*<br>*Grand Theft Auto VI* | Native DirectX 12 Ultimate, Vulkan, PS5 GNM2 | GPU-Driven Rendering (meshlet culling / indirect draws) + Hybrid Ray-Traced Deferred PBR | Native temporal reconstruction (FSR / PSSR / DLSS) with subpixel motion vectors | Real-Time Ray-Traced Global Illumination (RTGI), RT reflections, RT ambient occlusion (RTAO) | Real-time physically simulated 3D water grids, strand-based hair/fur, multi-bounce per-pixel GI |

---

## 2. Low-Level RAGE 8 Engine Mechanics Intercepted by CBR

### A. Reversed-Z Infinite Far Plane
- **GTA IV (RAGE 4)** used a standard $[0.0\,\text{near} \dots 1.0\,\text{far}]$ depth buffer, which suffered from distant Z-fighting on buildings when flying helicopters at high altitude.
- **RAGE 7 & 8 (GTA V & RDR2)** switched to a **Reversed-Z** ($1.0\,\text{near} \dots 0.0\,\text{far}$) floating-point depth buffer (`VK_FORMAT_D32_SFLOAT_S8_UINT` = 130) with an infinite far plane ($z_{\text{far}} = 0.0$) and a near clip plane around $0.10\,\text{m}$–$0.15\,\text{m}$.
- Because IEEE-754 32-bit floating-point numbers have exponentially higher mantissa density near $0.0$, Reversed-Z allocates massive precision to distant geometry, completely eliminating Z-fighting across RDR2's 10+ kilometer landscapes.
- **CBR Mod Implementation**: In `shaders/cbr_reconstruct.comp`, the depth linearization function handles this directly (and caches cardinal linearized depths in `cardinalLinear[4]` for Step-5 spatial fallback):
  ```glsl
  float LinearizeDepth(float d) {
      if (isnan(d) || isinf(d) || d < 0.0 || pc.u_DepthNear <= 0.0) return uintBitsToFloat(0x7fc00000u); // quiet NaN
      float n = pc.u_DepthNear;
      float f = pc.u_DepthFar;
      if (pc.u_DepthMode == 1u) { // Reversed-Z: 1.0 near -> 0.0 far (0.0 = infinite far plane)
          if (f <= 0.0) return n / max(d, 1e-7);
          float denom = (n + d * (f - n));
          if (abs(denom) < 1e-7 || isnan(denom) || isinf(denom)) return uintBitsToFloat(0x7fc00000u);
          return (n * f) / denom;
      }
      float denom = (f - d * (f - n)); // Standard-Z: 0.0 near -> 1.0 far
      if (abs(denom) < 1e-7 || isinf(denom) || isnan(denom)) return uintBitsToFloat(0x7fc00000u);
      return (n * f) / denom;
  }
  ```
  And `include/cbr/depth_convention.h` sets `DepthConvention::Reversed`, ensuring bilateral depth weighting and disocclusion detection operate in true linear metric space.

### B. 8-Bit Stencil Channel (`D32_SFLOAT_S8_UINT`) as a Material Router
In RDR2, RAGE never binds a standalone depth format (`D32_SFLOAT`) for the main scene; it binds `VK_FORMAT_D32_SFLOAT_S8_UINT` (format 130). During the G-buffer pass, every rendered mesh writes an 8-bit category identifier into the stencil byte:
- `0x89`: Arthur Morgan / John Marston (activates human skin subsurface scattering and high-detail contact shadow filters)
- `0x82`: Mount (horse, carriage, or train; triggers anisotropic fur sheen and mud splatter)
- `0x01`: NPCs and wildlife
- `0x03`: Tree foliage, shrubs, and grass (triggers two-sided leaf transmission lighting)
- `0x07`: Sky dome and distant atmospheric background

Downstream lighting passes (such as local lantern light cones, foliage lighting, and skin SSS) read this stencil byte via stencil test masking to apply material-specific shaders without branching.
- **CBR Mod Implementation**: In `src/hooks_vulkan.cpp` and `src/render_target_manager.cpp`, copying depth isolates `VK_IMAGE_ASPECT_DEPTH_BIT` (`2u`) for `VkImageView`s and `vkCmdCopyImage`, while memory layout transitions (`GetBarrierDepthAspect`) supply `VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT` (`6u`) for `D24_UNORM_S8_UINT` (`129`) and `D32_SFLOAT_S8_UINT` (`130`) per Vulkan validation rules (`VUID-VkImageMemoryBarrier-image-03320` / `VUID-VkImageCopy-aspectMask-00142`), and Stage 1 Zero-Copy (`zeroCopy=1`) binds RDR2's `SAMPLED_BIT` depth image via a cached depth-only `VkImageView` without altering the stencil byte.

### C. Temporal-First Under-Sampling
RAGE 8 was engineered around the PS4 Pro's hardware 2× MSAA checkerboard pipeline and temporal accumulation:
1. **Dithered Alpha Stippling**: Hair cards, beards, horse tails, and alpha foliage are rendered using single-bit alpha tests with an $8\times 8$ blue-noise dither matrix that shifts subpixel phases every frame.
2. **Volumetric Fog & Light Shafts**: Raymarched at quarter resolution ($1/4$ screen area) and temporally accumulated over multiple frames.
3. **Screen-Space Ambient Occlusion (SSAO)**: Sampled sparsely and accumulated over time.
- **CBR Mod Implementation**: Because RAGE 8 is a temporal-first engine, feeding quarter-resolution geometry passes into the mod's compute shader (`cbr_reconstruct.comp`) with YCoCg variance box clipping and history weighting naturally reconstructs these dithered effects into smooth, anti-aliased geometry identically to the PS4 Pro hardware pipeline.

---

## 3. Anatomy of a Single RAGE 8 (RDR2) Frame on Vulkan

When `RDR2.exe` records a frame on Vulkan, it executes the following stages in strict order:

| Stage # | RAGE 8 Frame Stage | Resolution & Format | Draw Calls | How `rdr2-cbr.asi` Interacts With It |
|---|---|---|---|---|
| **1** | **Resource Streaming & Mud/Snow POM Map** | $2048\times 2048$ R16_UNORM | ~10–50 | **Ignored by CBR**: Viewport dimensions do not match full scene (`w != dims.fullWidth`) and draw count fails `drawThresholdMet`. Accumulates dynamic terrain deformation (footprints, wagon ruts). |
| **2** | **Dynamic Environment Cubemap (6 Faces)** | $128\times 128$ per face (`RGBA8_SRGB`, `RGBA8_UNORM`, `D32S8` $\to$ `R11G11B10_FLOAT`) | ~30 / face | **Ignored by CBR**: Extent filter `extentMatchesMainScene == false` rejects 128×128 / 512×512 cubemap faces, preventing probe passes from corrupting temporal history. |
| **3** | **Terrain Depth Pre-Pass & G-Buffer Pass** | Full or `1/2` Native Res (`D32S8` + 5 MRTs) | 12 – 3,000+ | **Primary Geometry Target**: `ScopeSampleRateShading` enables 2× sample shading on depth-writing / MRT / HDR-2× pipelines (and `RecordTrackedRenderPass` tracks `hasMsaa2x` on depth pre-passes); Strategy A (`-0.5f * shiftDir`) shifts primary & secondary CB geometry passes identically. |
| **4** | **Shadow Map Array Generation** | 2D Texture Arrays & Cube Arrays (`D16_UNORM` / `D32_SFLOAT`) | 200 – 1,500 | **Filtered out by CBR**: `RecordTrackedRenderPass` verifies `hasHdrColor == true` for scene capture; shadow cascades never trigger reconstruction. |
| **5** | **Deferred Lighting / Utility Quads (SSAO, SSR, Volumetrics)** | Half / Quarter Res | 1 – 5 each | **Scoped Out of Shift & 2× Shading**: `ShiftOnlyGeometryPasses` excludes single-target fullscreen passes (`maxDrawsSeen <= 2`), and `ScopeSampleRateShading` keeps non-depth-writing fullscreen lighting at 1× shader invocations (`rpHdr2x` keeps 2× deferred lighting pipelines at sample rate when active). |
| **6** | **HDR Lighting + MSAA Velocity (`#018`/`#019`, `R16G16_SFLOAT`)** | Target Res (`R16G16B16A16_SFLOAT`, `R16G16_SFLOAT`) | 10 – 150 | **Zero-Copy Captured & Per-Sample Velocity**: `res.velocity` is allocated at `dims.msaaSamples` (RG16F × samples) and sampled per-sample via `sampler2DMS` / `texelFetch(u_Velocity, velCoord, sampleIdx)`; `vkCmdResolveImage`/blit is only used on the 1× spatial path. When `VK_IMAGE_USAGE_SAMPLED_BIT` is present, HDR color + `D32S8` depth bind directly into Stage 1 via Zero-Copy `VkImageView`s (`cbr_reconstruct[_fp16].spv`). |
| **7** | **Forward Shading Stage & Mid-Frame Dispatch** | Main HDR Color + `D32S8` Depth | 8 – 400 | **Reconstruction Anchor**: `draws >= 8u` gates mid-frame compute on full-res interception; in native-quarter (`1/2`) mode, Stage 1 reconstructs pre-post-FX HDR and Stage 2 (`cbr_guided_present[_fp16].spv`) composites over the graded swapchain guide. |
| **8** | **Post-Processing, 7-Mip Bloom & UI/HUD** | Full Target Res (`R11G11B10_FLOAT` $\to$ Swapchain Backbuffer) | 20 – 200 | **Runs at Native Resolution**: Tonemapping, bloom, and UI overlay execute at unscaled display resolution ($1280\times 720$, $1920\times 1080$, or $3840\times 2160$), keeping text and HUD razor-sharp. |

---

## 4. Architectural Evolution into RAGE 9 (GTA VI & GTA V Enhanced)

Rockstar used the 2025 PC update of Grand Theft Auto V Enhanced as a production testbed for architectural rendering subsystems developed for **RAGE 9** (Grand Theft Auto VI):

1. **Hardware Ray Tracing (RTGI, RTAO, and RT Reflections)**:
   - RAGE 7 and 8 relied on 6-face dynamic camera cubemaps and Screen-Space Reflections (SSR), which could not reflect dynamic vehicles behind the camera or handle complex indoor-outdoor multi-bounce lighting.
   - RAGE 9 transitions to BVH (Bounding Volume Hierarchy) hardware acceleration structures with real-time Ray-Traced Global Illumination (RTGI), dynamic colored bounce lighting, and real-time physical reflections.
2. **GPU-Driven Geometry Pipeline (Meshlets & Indirect Submission)**:
   - In RAGE 8 (RDR2), geometry culling and LOD selection are primarily CPU-driven (`vkCmdDrawIndexed` loops alongside indirect-count draws), which `drawThresholdMet` (`draws >= 8u || (hasIndirectCnt && draws >= 2u)`) and `ShiftOnlyGeometryPasses` distinguish cleanly from single-target fullscreen quads.
   - In RAGE 9, geometry submission shifts to GPU-driven pipelines using mesh shaders (`vkCmdDrawMeshTasksEXT`) and `ExecuteIndirect` with compute-driven frustum and occlusion culling.
3. **Physically Simulated 3D Water Grids & Strand-Based Hair**:
   - RDR2's planar water displacement maps and dithered alpha-card hair are replaced with full 3D FFT/Navier-Stokes fluid surface simulations and per-strand hair/fur physics.
4. **Native Decoupled Temporal Upscaling**:
   - Rather than relying on a fixed 2× MSAA checkerboard hardware pass like the PS4 Pro build of RDR2, RAGE 9 natively decouples internal rendering resolution from target display resolution to feed modern temporal upscalers (PSSR, FSR, DLSS) directly out of the forward shading stage with subpixel motion vectors.

---

## 5. Advanced Reconstruction Upgrades (Decima & DLSS 2.0 Parity)

Based on architectural breakdowns comparing **Death Stranding (Decima Engine / PS4 Pro CBR)** with **NVIDIA DLSS 2.0**, `rdr2-cbr` implements four targeted algorithmic upgrades directly in its compute reconstruction shaders (`cbr_reconstruct.comp`, `cbr_reconstruct_quad.comp`, and `cbr_reconstruct.hlsl`):

### Upgrade A: Specular & Highlight Anti-Flicker (Karis Inverse-Luma Weighting)
- **The Issue in PS4 Pro CBR**: When high-intensity specular highlights (e.g. lantern reflections on wet river mud or Arthur's leather coat, luminance $L > 10.0$) sit next to dark surroundings, unweighted statistical accumulation expands the standard deviation $\sigma$, blowing up the variance bounding box $\mu \pm 1.25\sigma$. This allows stale bright history pixels to survive across alternating frames, creating an aggressive 30 Hz specular strobe.
- **The Solution**: Step 4 weights each neighbor sample by Brian Karis's inverse-luma factor $w_i = \frac{1}{1 + \max(0, Y_i)}$:
  ```glsl
  float luma = (pc.u_ColorSpace == 1u) ? max(0.0, dot(c, vec3(0.299, 0.587, 0.114))) : max(0.0, c.x);
  float hdrWeight = 1.0 / (1.0 + luma);
  m1 += c * hdrWeight;
  m2 += (c * c) * hdrWeight;
  n += hdrWeight;
  ```
  Super-bright specular fireflies are bounded from distorting neighborhood variance, ensuring completely stable specular highlights.

### Upgrade B: Decima Gradient Spatial Fallback (Eliminating Diagonal Stair-Stepping)
- **The Issue in PS4 Pro CBR**: Standard 4-neighbor cardinal cross sampling (Left, Right, Up, Down) is densest horizontally and vertically, but structurally sparsest along $45^\circ$ diagonals. When history disoccludes, thin diagonal geometry (Saint Denis telegraph wires, wagon wheel spokes, gun barrels) exhibits stair-step aliasing.
- **The Solution**: Step 5 calculates color gradients across opposite cardinal pairs to measure local edge orientation:
  ```glsl
  CBR_F16V3 horizDiff = abs(c0m - c1m);
  CBR_F16V3 vertDiff  = abs(c2m - c3m);
  CBR_F16V3 kDirLuma  = CBR_F16V3(CBR_F16_C(0.299), CBR_F16_C(0.587), CBR_F16_C(0.114));
  CBR_F16 horizGrad = dot(horizDiff, kDirLuma);
  CBR_F16 vertGrad  = dot(vertDiff,  kDirLuma);
  float depthGradH = abs(cardinalLinear[0] - cardinalLinear[1]) / max(min(cardinalLinear[0], cardinalLinear[1]), 1e-5);
  float depthGradV = abs(cardinalLinear[2] - cardinalLinear[3]) / max(min(cardinalLinear[2], cardinalLinear[3]), 1e-5);
  CBR_F16 horizEdge = min(horizGrad + CBR_F16(clamp(depthGradH, 0.0, 2.0)), CBR_F16_C(32.0));
  CBR_F16 vertEdge  = min(vertGrad  + CBR_F16(clamp(depthGradV, 0.0, 2.0)), CBR_F16_C(32.0));
  CBR_F16 wH = CBR_F16_C(1.0) / (CBR_F16_C(1.0) + horizEdge * horizEdge * CBR_F16_C(64.0));
  CBR_F16 wV = CBR_F16_C(1.0) / (CBR_F16_C(1.0) + vertEdge  * vertEdge  * CBR_F16_C(64.0));
  float dirBias[4] = float[](float(wH), float(wH), float(wV), float(wV));
  ```
  Interpolation weights preferentially follow the contour with lower gradient (along the edge) rather than blurring across it, preserving thin diagonal wires cleanly.

### Upgrade C: Multi-Metric Hair, Beard & Moss Disocclusion Fix (Average / Closest / Coplanar + Skybox)
- **The Issue in PS4 Pro CBR**: RDR2 renders hair cards, beards, horse manes, and moss using alpha-to-coverage / stippled dither masks where adjacent pixels intentionally alternate between foreground hair depth ($0.5\,\text{m}$) and background sky/skin depth ($50.0\,\text{m}$). On reconstructed pixels, averaging cardinal depths produces a false intermediate depth ($25.25\,\text{m}$), causing Step 3 to falsely trigger disocclusion (`depthDelta > dynamicTolerance`), discarding temporal history and leaving a raw 1-pixel checkerboard pattern on Arthur's beard and hair.
- **The Solution**: In Step 1, inactive pixels track the closest foreground cardinal linear depth (`closestCardinalLin = min(closestCardinalLin, lin)`). In Step 3, the depth disocclusion delta tests average, closest, and coplanar-cardinal-pair depth, and any skybox/foreground transition forces disocclusion:
  ```glsl
  float deltaAvg     = abs(currentLinear - prevLin) / max(currentLinear, 1e-5);
  float deltaClosest = abs(closestCardinalLin - prevLin) / max(closestCardinalLin, 1e-5);
  float coplanarLin  = (abs(cardinalLinear[0] - cardinalLinear[1]) < abs(cardinalLinear[2] - cardinalLinear[3]))
      ? (0.5 * (cardinalLinear[0] + cardinalLinear[1]))
      : (0.5 * (cardinalLinear[2] + cardinalLinear[3]));
  float deltaCoplanar = abs(coplanarLin - prevLin) / max(coplanarLin, 1e-5);
  depthDelta = isCurrentSampleActive ? deltaAvg : min(min(deltaAvg, deltaClosest), deltaCoplanar);
  bool currIsSky = (pc.u_DepthMode == 1u) ? (currentDepth <= 1e-6) : (currentDepth >= 1.0 - 1e-6);
  bool prevIsSky = (pc.u_DepthMode == 1u) ? (previousDepth <= 1e-6) : (previousDepth >= 1.0 - 1e-6);
  bool skyboxTransition = (currIsSky != prevIsSky);
  ```
  Stippled hair and foliage matching the active-sample average depth, the closest foreground strand, or the coplanar cardinal-pair depth remain temporally accumulated, eliminating checkerboard holes on hair and beards. A `currIsSky != prevIsSky` skybox/foreground transition always forces disocclusion so the infinite-far Reversed-Z sky cannot smear across geometry.

### Upgrade D: Stage-2 Guided Present (`cbr_guided_present.comp`, Mode-0 Chroma/Contrast & `18×18` RCAS)
- **The Issue in PS4 Pro / Early Single-Pass Composite:** Running RCAS recursively into Stage 1's temporal history rings/sharpens feedback across frames, while a `540p` EASU + `±0.20` Laplacian present pass discards Stage 1's full-res texture and chromatic detail and suffers 16×16 tile border clamping seams.
- **The Solution:** During two-stage native-quarter composite, Stage 1 suppresses RCAS (`u_CameraReserved |= 32u`) to keep temporal history clean, and standalone [`shaders/cbr_guided_present.comp`](../shaders/cbr_guided_present.comp) transfers Stage 1's bandwidth-matched HDR-to-SDR luminance ratio, bounded chromatic detail (`chromaDelta` in `[-0.28, +0.28]`), and shadow `addContrast` onto RAGE's graded swapchain guide via a single-barrier packed-FP16 fast path when `SharpeningStrength <= 0` or a seam-free **`18×18` `s_rcasTile[324]`** display-space RCAS pass whenever `SharpeningStrength > 0.0`.

