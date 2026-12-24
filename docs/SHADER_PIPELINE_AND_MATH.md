# Shader Pipeline, Coordinate Geometry & Uniform ABI Specification

**Codebase Baseline:** Commit `04f37c2` (`shaders/`, `include/cbr/checkerboard_mapping.h`, `include/cbr/reconstruction_pass.h`, `src/reconstruction_pass.cpp`)

This document specifies the exact mathematical coordinate derivation, buffer/descriptor bindings, Stage-1 & Stage-2 compute pipelines, FP16 precision policy, and debug visualization paths implemented by `rdr2-cbr`.

---

## 1. Shader Artifact Inventory (`shaders/` & `shaders/spv/`)

Five shader source files live under [`shaders/`](../shaders/) and compile into ten SPIR-V / DXIL build targets across [`.github/workflows/build.yml`](../.github/workflows/build.yml) and [`CMakeLists.txt`](../CMakeLists.txt):

| Source File | Output Artifact(s) | Workgroup | Role |
|---|---|---|---|
| [`shaders/cbr_reconstruct.comp`](../shaders/cbr_reconstruct.comp) | `cbr_reconstruct.spv` | `16×16×1` | Stage-1 Vulkan 2× MSAA temporal checkerboard reconstruction (FP32 fallback) |
| `shaders/cbr_reconstruct.comp` | `cbr_reconstruct_fp16.spv` | `16×16×1` | Stage-1 Vulkan 2× MSAA with `#ifdef CBR_USE_FP16` (`--target-env vulkan1.1`) |
| `shaders/cbr_reconstruct.comp` | `cbr_reconstruct_1x.spv` | `16×16×1` | Stage-1 Vulkan 1× single-sample spatial fallback (`-DCBR_SINGLE_SAMPLE=1`) |
| `shaders/cbr_reconstruct.comp` | `cbr_reconstruct_1x_fp16.spv` | `16×16×1` | Stage-1 Vulkan 1× single-sample with explicit FP16 math |
| [`shaders/cbr_guided_present.comp`](../shaders/cbr_guided_present.comp) | `cbr_guided_present.spv` | `16×16×1` | Stage-2 Guided Present (luminance ratio + chroma delta + `18×18` RCAS + 1× EASU) |
| `shaders/cbr_guided_present.comp` | `cbr_guided_present_fp16.spv` | `16×16×1` | Stage-2 Guided Present with explicit FP16 (`#ifdef CBR_USE_FP16`) |
| [`shaders/cbr_reconstruct_quad.comp`](../shaders/cbr_reconstruct_quad.comp) | `cbr_reconstruct_quad.spv` | `8×8×1` | Quad-per-thread (`2×2` pixels/thread) GLSL reconstruction variant (shared active-sample math) |
| [`shaders/cbr_resolve_simple.comp`](../shaders/cbr_resolve_simple.comp) | `cbr_resolve_simple.spv` | `16×16×1` | Spatial-only diagnostic resolve shader |
| [`shaders/cbr_reconstruct.hlsl`](../shaders/cbr_reconstruct.hlsl) | `cbr_reconstruct.dxil`, `cbr_reconstruct_1x.dxil`, `cbr_reconstruct_fp16.dxil`, `cbr_reconstruct_1x_fp16.dxil`, `cbr_temporal_1x.dxil`, `cbr_temporal_1x_fp16.dxil` | `16×16×1` | DirectX 12 compute mirror of Stage 1: SM 6.0 + SM 6.2 FP16 (`-enable-16bit-types`, selected via `Native16BitShaderOpsSupported`) and the `CBR_FSR2_TEMPORAL` variant adding reactive `t5` / transparency `t6` mask-dampened history weighting (also front-end validated via `glslangValidator`) |

Runtime selection in [`src/reconstruction_pass.cpp`](../src/reconstruction_pass.cpp) prefers `cbr_reconstruct[_1x]_fp16.spv` and `cbr_guided_present_fp16.spv` whenever `m_vulkanFloat16Enabled` is true (`vkCreateDevice` reported `shaderFloat16` enabled), falling back to FP32 `.spv` if FP16 pipeline creation fails or the extension is unavailable.

---

## 2. Checkerboard Coordinate Geometry & Strategy A Sign Proof

### 2.1 Standard 2× MSAA Subpixel Layout
In Vulkan and DirectX 12, standard 2× MSAA sample coordinates within a quarter-resolution texel $(q_x, q_y)$ are fixed in normalized texel coordinates (`y`-down):

$$s_0 = (0.75, 0.75) \quad \text{(Bottom-Right quadrant)}, \qquad s_1 = (0.25, 0.25) \quad \text{(Top-Left quadrant)}$$

Matching [`include/cbr/checkerboard_mapping.h`](../include/cbr/checkerboard_mapping.h) (`kStandardSample2x`), mapping to target pixel space $(x, y) = 2(q + s)$ on **Even frames (`frameParity == 0`)** yields:
- Sample `1` (`0.25, 0.25`) lands at $(2q_x + 0.5, 2q_y + 0.5) \implies (2q_x, 2q_y)$ (`yBit = 0`, `(x ^ y) & 1 == 0`)
- Sample `0` (`0.75, 0.75`) lands at $(2q_x + 1.5, 2q_y + 1.5) \implies (2q_x + 1, 2q_y + 1)$ (`yBit = 1`, `(x ^ y) & 1 == 0`)

Hence `sampleIdx = 1 - (y & 1)` selects Sample `1` on even scanlines and Sample `0` on odd scanlines.

### 2.2 Strategy A Viewport Shift Equation (`vp.x += -0.5f * dir`)
Under the Vulkan/D3D12 rasterizer viewport transform along X:

$$x_{\text{fb}} = \frac{1}{2} u_{\text{target}} + \text{vp.x}$$

a hardware sample at $x_{\text{fb}} = q_x + s_x$ evaluates the scene at full-resolution target coordinate:

$$u_{\text{target}} = 2 (q_x + s_x - \text{vp.x})$$

Prior to commit `dd6206b`, Strategy A shifted odd-frame viewports by `+0.5f * dir`, which pushed geometry right and evaluated the fixed MSAA sample at `u_target = 2*(qx + sx) - 1.0`, contradicting `MapPixelToSample`'s assumption of `+1.0` (`-2.0` target-pixel systematic error). Since `dd6206b`, [`GetQuarterViewportShiftX`](../include/cbr/checkerboard_mapping.h) and [`JitterManager::GetQuarterViewportShiftX`](../src/jitter_manager.cpp) return:

$$\text{vpShiftX} = \begin{cases} 0.0 & \text{if } (\text{frameIndex} \bmod 2) = 0 \text{ or Strategy B} \\ -0.5 \cdot \text{dir} & \text{if } (\text{frameIndex} \bmod 2) = 1 \quad (\text{dir} \in \{+1, -1\}) \end{cases}$$

Substituting $\text{vpShiftX} = -0.5 \cdot \text{dir}$ yields exact alignment:

$$u_{\text{target}} = 2(q_x + s_x - (-0.5 \cdot \text{dir})) = 2(q_x + s_x) + \text{dir}$$

- For **`dir = +1`** on odd frames: Sample `1` (`0.25`) lands at $2q_x + 1.5 \implies x = 2q_x + 1, y = 2q_y$ (`yBit = 0`); Sample `0` (`0.75`) shifts into the next cell $2q_x + 2.5 \implies x = 2(q_x + 1), y = 2q_y + 1$ (`yBit = 1`), inverting cleanly to:
  $$q_x = \begin{cases} -1 & \text{if } x < y_{\text{bit}} \\ (x - y_{\text{bit}}) \gg 1 & \text{otherwise} \end{cases}$$
- For **`dir = -1`** on odd frames: shifts left by $1$ target pixel, inverting to $q_x = (x + 1 - y_{\text{bit}}) \gg 1$.
- **Boundary Inactivity Guard (Item H-08 & M-17):** Whenever unclamped $q_x < 0$ (e.g., `x = 0, y = 1, shiftDir = +1`) or $q_x > q_{\max,x}$ (e.g., `x = targetW - 1, y = 0, shiftDir = -1`), no hardware MSAA sample exists for that column, so `MapPixelToSample` sets `isActive = false` and clamps `quarter.x` to `[0, qMax.x]` before falling back to spatial/temporal reconstruction.

### 2.3 Strategy B (`VK_EXT_sample_locations`)
When supported on the physical device (`extSampleLocations == true`) and configured via `SamplingStrategy = StrategyB`, the viewport remains unshifted (`u_ShiftDirection = 0`, `GetQuarterViewportShiftX = 0.0`) and `vkCmdSetSampleLocationsEXT` alternates hardware sample positions per frame:
- **Even (`parity == 0`):** `[(0.75, 0.75), (0.25, 0.25)]`
- **Odd (`parity == 1`):** `[(0.25, 0.75), (0.75, 0.25)]`

If `VK_EXT_sample_locations` is absent (`extSampleLocations = 0`), `Hooked_vkCreateDevice` invokes `ReconstructionPass::SetForceStrategyA(true)`, keeping `u_ShiftDirection = ±1` and non-zero Strategy A viewport shift active (`JitterManager::Update` honors `!IsForcingStrategyA()` before zeroing).

---

## 3. Descriptor Set 0 & Constant Buffer Layouts

### 3.1 Descriptor Bindings (`set = 0`)
Both Stage 1 and Stage 2 share one unified `VkPipelineLayout` (`8` bindings + `80`-byte push constants):

| Binding | Descriptor Type | Stage 1 (`2× MSAA` / `1×`) | Stage 2 (`cbr_guided_present.comp`) |
|---|---|---|---|
| `0` | `COMBINED_IMAGE_SAMPLER` | `u_QuarterColorMSAA` (`sampler2DMS` or `sampler2D`, point) | 1× `historyColor` or `quarterColor` (`sampler2D` — never `2×` MSAA view per `VUID-vkCmdDispatch-OpTypeImage-07027`) |
| `1` | `COMBINED_IMAGE_SAMPLER` | `u_QuarterDepthMSAA` (`sampler2DMS` or `sampler2D`, point) | 1× `historyDepth` or `quarterDepth` (`sampler2D` — safe `1×` binding) |
| `2` | `COMBINED_IMAGE_SAMPLER` | `u_HistoryColor` (read slot `readIdx`, `LINEAR + CLAMP_TO_EDGE`) | `u_HistoryColor` (Stage-1 `historyColor[justWrittenIdx]`, `LINEAR + CLAMP`) |
| `3` | `COMBINED_IMAGE_SAMPLER` | `u_HistoryDepth` (read slot `readIdx`, `NEAREST + CLAMP_TO_EDGE`) | `u_HistoryDepth` (`NEAREST + CLAMP_TO_EDGE`) |
| `4` | `COMBINED_IMAGE_SAMPLER` | `u_Velocity` (2× `R16G16_SFLOAT` `sampler2DMS`, fetched per `sampleIdx`; 1× `sampler2D`, `NEAREST + CLAMP_TO_EDGE`) | `u_Velocity` alias bound to quarter-res `swapchainGuide` (`LINEAR + CLAMP`) |
| `5` | `STORAGE_IMAGE` (`rgba16f`) | `u_OutputImage` (`historyColor[1 - readIdx]`) | `u_OutputImage` (`presentOut`, `GENERAL`) |
| `6` | `STORAGE_IMAGE` (`r32f`) | `u_OutputDepth` (`historyDepth[1 - readIdx]`) | `u_OutputDepth` (`historyDepth[1 - justWrittenIdx]` unused write slot) |
| `7` | `UNIFORM_BUFFER` (`std140`) | `CBRCameraData` (`uboSlot = frameIndex % 4`, stride `256` B) | `CBRCameraData` (`present` UBO slot `frameIndex % 4`, stride `256` B) |

- **Specialization Constant (Stage 1):** `constant_id = 0` (`kEnableICtCp`, `uint`) is passed via `VkSpecializationInfo` so BT.2100 `ICtCp` `pow(..., 0.25)` matrix code is dead-stripped by the Vulkan driver when `ColorSpace != ICtCp`.

### 3.2 `ReconstructionPushConstants` (`80` Bytes)
`static_assert(sizeof(ReconstructionPushConstants) == 80)` and `16`-byte alignment enforced in [`include/cbr/reconstruction_pass.h`](../include/cbr/reconstruction_pass.h):

| Offset | Field (`C++` / GLSL) | Type | Semantics |
|---|---|---|---|
| `0..7` | `targetResolution[2]` | `vec2` | Output presentation width/height (e.g., `1920, 1080` or `3840, 2160`) |
| `8..15` | `invTargetResolution[2]` | `vec2` | `1.0 / targetResolution` |
| `16..19` | `frameIndex` | `uint` | **Never overwritten on reset** (bit 0 always preserves true even/odd sample parity) |
| `20..23` | `depthTolerance` | `float` | Relative linearized depth disocclusion threshold (default `0.010`) |
| `24..27` | `historyWeight` | `float` | Reprojected history blend factor (`0.0..1.0`, default `0.90`) |
| `28..31` | `debugView` | `uint` | Visualization mode `0..7` |
| `32..35` | `enableColorClamping` | `uint` | Non-zero enables Karis 3×3 neighborhood variance clipping |
| `36..39` | `mipLodBias` | `float` | Preserved for 80-byte ABI parity; bias applied CPU-side in `Hooked_vkCreateSampler` |
| `40..43` | `colorSpace` | `uint` | `0 = YCoCg`, `1 = RGB`, `2 = ICtCp` |
| `44..47` | `enableSpatialFallback` | `uint` | Non-zero enables Decima gradient cross-bilateral spatial resolve |
| `48..55` | `jitterDelta[2]` | `vec2` | Projection matrix delta `(jc - jp)` |
| `56..59` | `enableMotionDilation` | `uint` | Non-zero enables nearest-depth neighbor scan for velocity selection |
| `60..63` | `jitterCompensation` | `float` | Multiplier on `u_JitterDelta` (default `0.0`) |
| `64..67` | `shiftDirection` | `int` | `+1` / `-1` for Strategy A; `0` for Strategy B (`VK_EXT_sample_locations`) |
| `68..71` | `depthMode` | `uint` | `0 = Standard`, `1 = Reversed` |
| `72..75` | `depthNear` | `float` | Near clip plane in metres (`0.1`) |
| `76..79` | `depthFar` | `float` | Far clip plane in metres (`0.0` = infinite far under Reversed-Z) |

### 3.3 `CBRCameraUniforms` (`160` Bytes, `std140`)
Ring-buffered across `kMaxInFlightFrames = 4` with `kUboSlotStride = 256` bytes:

| Offset | Field (`C++` / GLSL) | Semantics |
|---|---|---|
| `0..63` | `currViewProjInv[16]` / `u_CurrViewProjInv` | Current inverse View-Projection matrix (`Identity` if `u_HasCameraMatrices == 0`) |
| `64..127` | `prevViewProj[16]` / `u_PrevViewProj` | Previous frame View-Projection matrix |
| `128..131` | `sharpeningStrength` | RCAS strength clamped to `[0.0, 1.0]` |
| `132..135` | `enableCameraFallback` | Enables camera depth unprojection motion fallback |
| `136..139` | `hasCameraMatrices` | `1` only when `CameraMatrixVerified = true` and matrices validated |
| `140..143` | `reservedPad` / `u_CameraReserved` | Bitflags (see below) |
| `144..151` | `velocityScaleX`, `velocityScaleY` (`u_VelocityScale`) | Clamped `[-4.0, 4.0]` (default `1.0, 1.0`) for live velocity axis sign/scale tuning |
| `152..159` | `jitterOffsetX`, `jitterOffsetY` (`u_JitterOffset`) | Sub-pixel jitter forwarded from FSR 2 / projection, added to `rawHistoryUV` (`0.0, 0.0` when unused) |

**`u_CameraReserved` Bitmask Flags:**
- **Bit `0` (`1u`):** Active composite flag (Stage 2)
- **Bit `1` (`2u`):** `hasGuide` — `swapchainGuide` contains RAGE graded SDR output
- **Bit `2` (`4u`):** `encodeSrgb` — output requires sRGB gamma encoding (non-sRGB swapchain format)
- **Bit `3` (`8u`):** `hasCbrHistory` — Stage-1 reconstructed HDR buffer is bound in `u_HistoryColor` (set only on 2× CBR path, omitted on 1× EASU)
- **Bit `4` (`16u`):** `forceHistoryReset` — consumed one-shot per frame to mark all pixels disoccluded without mutating `u_FrameIndex & 1u`
- **Bit `5` (`32u`):** `suppressStage1Rcas` — disables Stage-1 RCAS when Stage 2 runs RCAS on display-space output

---

## 4. Stage-1 Reconstruction Algorithm (`cbr_reconstruct.comp`)

Dispatched at $\lceil W_{\text{target}} / 16 \rceil \times \lceil H_{\text{target}} / 16 \rceil$ workgroups:

1. **Pre-Barrier Cooperative `10×10` Quarter-Res LDS Preload:**
   - First `100` threads load `s_qColorDepth0[100]` (Sample 0 color + depth), `s_qColorDepth1[100]` (Sample 1 color + depth in 2× mode), and `s_qVel[100]` across the `8×8` tile + 1-texel apron **before** any bounds-check `return` so edge workgroups (e.g., `1920×1080` bottom edge) never diverge at `barrier()`.
2. **Step 1 — Active Sample & Cardinal Linearized Depths:**
   - Evaluates `MapPixelToSample(pixelCoord, frameParity)`. Active pixels with non-finite color route to inactive spatial reconstruction instead of producing black NaNs.
   - Inactive pixels fetch the 4 natively shaded cardinal neighbors (`(-1,0), (+1,0), (0,-1), (0,+1)` mirrored at screen edges), track `bool cardinalValid[4]` and `bool cardinalColValid[4]`, compute average `currentDepth` / `currentLinear` (`LinearizeDepth`), and capture `closestCardinalLin = min(minCardLin)` to protect stippled alpha hair/foliage. If all 4 depths are invalid (`validCount == 0.0`), `currentLinear` becomes quiet `NaN` (`0x7fc00000u`) to force disocclusion cleanly (no magic `999.0` cutoff).
3. **Step 2 — Dilated & Shifted Velocity Lookup + Pre-Clamp Fineness Guard:**
   - When `EnableMotionDilation != 0`, active pixels scan the 4 active diagonals; inactive pixels reuse `cardinalDepth[4]` (0 extra texture reads) to pick the nearest-depth coordinate `motionCoord`.
   - Fetches velocity from `velCoord = MapPixelToSample(motionCoord, frameParity).quarter`, keeping velocity lookups aligned to Strategy A's shifted rasterization grid.
   - Multiplies by `cam.u_VelocityScale` and checks `velFinite = !isnan && !isinf` **before** `clamp(scaledVel, -0.5, 0.5)`, so infinite velocities force disocclusion cleanly rather than silently clamping to `±0.5`.
   - Computes `rawHistoryUV = uv - velocity - (u_JitterDelta * u_JitterCompensation * jitterDampener) + cam.u_JitterOffset` and detects `offScreen` prior to clamping `historyUV` into `[minUV, maxUV]`.
4. **Step 3 — Reversed-Z Skybox & Scale-Invariant Disocclusion Test:**
   - Resets history immediately if `historyUVBad || u_FrameIndex == 0u || (cam.u_CameraReserved & 16u) != 0u`.
   - Compares `prevLin = LinearizeDepth(previousDepth)` using the minimum of `deltaAvg`, `deltaClosest`, and `deltaCoplanar` on inactive pixels.
   - Explicit skybox boundary check: `currIsSky = (u_DepthMode == 1u) ? (d <= 1e-6) : (d >= 1.0 - 1e-6)`. Any skybox <-> foreground transition (`currIsSky != prevIsSky`) triggers `isDisoccluded = true`, preventing massive `1e6` linearized sky depths from inflating `dynamicTolerance` (`dynamicTolerance = pc.u_DepthTolerance * clamp(1.0 + 0.0005 * currentLinear, 1.0, 5.0)`).
5. **Step 4 — Karis Inverse-Luma Neighborhood Variance Clipping:**
   - Samples the 5 active (cross-X) or 4 active cardinal neighbors in the chosen color space (`YCoCg`, `RGB`, or `ICtCp` under `CBR_USE_FP16` with `<= 65000.0` clamp), accumulating moments in FP32 weighted by $w_i = 1 / (1 + \max(0, \text{luma}_i))$ (suppresses specular highlight blowup).
   - Computes dynamic variance floor $\max(\sigma_{\text{raw}}, \max(0.005, |\mu| \cdot 0.01))$ and clamps history inside $[\mu - \gamma\sigma, \mu + \gamma\sigma] \cap [C_{\min}, C_{\max}]$ with $\gamma = 2.0$ when `isStatic`, $\gamma = 1.25$ otherwise.
6. **Step 5 — Final Pixel Blending, Decima Contour Resolve & Debug Outputs:**
   - **Active pixels:** Preserved sharp (`currentColor` when moving; subtle `<= 0.15` static blend to damp 30 Hz shimmer).
   - **Reconstructed valid pixels:** Take clipped `historyColor.rgb`.
   - **Disoccluded pixels:** Decima directional gradient spatial resolve combining luminance difference and depth boundary slope across horizontal vs. vertical cardinal pairs (`dirBias`), weighted by scale-invariant relative depth `exp2(...)`.
   - **Optional 5-tap RCAS:** Bypassed whenever `(cam.u_CameraReserved & 32u) != 0u` so Stage 2 runs sharpening once without recursive temporal feedback ringing.
   - **Outputs:** `u_OutputImage` receives `(finalColor, alpha = 1.0)`; `u_OutputDepth` stores native depth on active pixels and `isDisoccluded ? spatialDepth : previousDepth` on reconstructed pixels.

---

## 5. Explicit FP16 Precision Policy (`#ifdef CBR_USE_FP16`)

Both `cbr_reconstruct.comp` and `cbr_guided_present.comp` define `CBR_F16` / `CBR_F16V3` / `CBR_F16V4` macros:
- **Kept Strictly in FP32:** Screen UVs, pixel coordinates, `LinearizeDepth`, `dynamicTolerance`, depth ratios, View-Projection matrix unprojection, EASU Lanczos2 accumulation `dir`/`len`, and variance moment accumulators `m1`/`m2` (preventing variance squaring overflow or near-infinity depth underflow).
- **Accelerated in Packed FP16 (`float16_t` when `CBR_USE_FP16` is defined):** YCoCg/ICtCp color transforms, variance min/max clamping, Decima gradient weights, sRGB piecewise-fast approximations (`SrgbFastToLinear`, `LinearToSrgbFast`), Stage-2 luminance/chroma ratio math, `s_auxTile[324]` / `s_rcasTile[324]` LDS storage via `packHalf2x16`, and 5-tap RCAS filtering. Inputs are clamped to `<= 65000.0` prior to `float16_t` conversion.

---

## 6. Stage-2 Guided Present (`cbr_guided_present.comp`)

When executing native-quarter `1/2` mode on RAGE 8 (`ExecuteNativeQuarter2xCbrComposite` or `ExecuteNativeQuarterEasuComposite`), RDR2 still performs its own bloom, filmic tonemapping, exposure LUT, and UI preparation on the swapchain image. Stage 2 transfers Stage 1's 1080p/4K detail onto RDR2's graded SDR `swapchainGuide`:

1. **Fast Mode-0 Path (`hasCbrHistory && hasGuide && !useRcas`):**
   - Loads `18×18` `toneH = sqrt(clamp(hdr / (1 + hdr), 0, 1))` into packed FP16 `s_auxTile[324]` (`2,592` B) using a single workgroup barrier, avoiding `s_rcasTile` and a second barrier.
   - `ComputeGuidedSrgbAt()` computes `toneL` using a 9-tap `[1,2,1; 2,4,2; 1,2,1] / 16` low-pass over `s_auxTile`, derives `lumH`, `lumL`, `curL`, attenuates atmospheric fog lift via `veilWeight` and clipped sun highlights via `highlightKnee`, preserves shadow detail (`addContrast`), and injects high-frequency chromatic edge detail:
     $$\Delta C = \text{clamp}\big((\text{toneH} - \text{lumH}) - (\text{toneL} - \text{lumL}),\; -0.28,\; +0.28\big)$$
     scaled by `chromaFade = 0.88 * veilWeight * highlightKnee * smoothstep(0.008, 0.05, curL)`, renormalizing luminance cleanly back to `guidedL`.
2. **RCAS Path (`useRcas = SharpeningStrength > 0.0 && DebugView == 0u`):**
   - Populates `s_rcasTile[324]` (`18×18` packed FP16 sRGB with 1-texel apron) before a second barrier and evaluates seam-free 5-tap display-space RCAS clamped against negative headroom.
3. **1× Spatial Fallback (`!hasCbrHistory`):**
   - Loads a `12×12` quarter-res `s_auxTile[144]` holding graded guide RGB + normalized HDR luma in `.a`, then runs `EvalEasu1xAt()` (12-tap anisotropic Lanczos2 filter `EasuFilter12` + gated HDR Laplacian detail transfer) and optional `18×18` RCAS.

---

## 7. Live `DebugView` Modes (`0..7`, Cycled via `F9`)

| Mode | Enum Name | Stage Handling | Visual Interpretation |
|---|---|---|---|
| `0` | `Normal` | Stage 1 + Stage 2 Guided Present | Full reconstructed image (returning to `0` triggers `ResetHistory()` via `u_CameraReserved |= 16u` to flush debug frames from temporal history). |
| `1` | `CheckerboardMask` | Stage 1 (`1.0` vs `0.05`) -> Stage 2 passthrough | White = natively shaded this frame; dark grey = temporally reconstructed. |
| `2` | `DisocclusionHeatmap` | Stage 1 -> Stage 2 passthrough | Green (`0` delta) -> Yellow -> **Red** (`isDisoccluded = true` / skybox edge / bad velocity / frame reset). |
| `3` | `MotionVectors` | Stage 1 -> Stage 2 passthrough | `RG` = scaled motion vector direction around `0.5`, `B` = speed (`clamp(length(v*20), 0, 1)`). |
| `4` | `QuarterResRaw` | Stage 1 / Stage 2 filmic tonemapped | Nearest-upsampled raw quarter-resolution color without temporal blending or spatial filtering. |
| `5` | `SpatialUpscaleBaseline` | Stage 1 -> Stage 2 filmic tonemap | Raw 4-cardinal spatial average baseline (direct A/B reference against Mode `0`). |
| `6` | `RawStage1Hdr` | Stage 2 `FilmicLuminanceToneMap(history * 1.15)` | Stage-1 1080p/4K reconstructed HDR tonemapped directly without Stage-2 `swapchainGuide` blending. |
| `7` | `SampleDiff` | Stage 1 -> Stage 2 passthrough | Compares 2× MSAA Sample 0 vs Sample 1 at `qCoord`: **Green** = color delta (`|s0 - s1| * 8`), **Red** = depth delta (`|d0 - d1| * 500`), **Dark Blue `(0,0,0.08)`** = both samples identical (1× pixel shading rate). |
