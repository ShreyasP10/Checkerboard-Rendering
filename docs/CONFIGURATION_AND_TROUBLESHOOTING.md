# Configuration, Game Settings & Troubleshooting Guide

**Codebase Baseline:** Commit `04f37c2` (`src/config.cpp`, `include/cbr/config.h`, `src/cbr_engine.cpp`, `src/ui_overlay.cpp`, `src/hooks_vulkan.cpp`, `src/hooks_fsr2.cpp`)

---

## 1. Complete `cbr.ini` Configuration Reference

[`ConfigManager::Load`](../src/config.cpp) reads `cbr.ini` next to `RDR2.exe` with strict defensive limits (`kMaxConfigFileBytes = 64 KiB`, `500` lines max, `1024` chars/line, numeric rejection of trailing characters / `NaN` / `Inf`).

### `[General]`
| Key | Type & Bounds | Default (`cbr.ini`) | Effect |
|---|---|---|---|
| `Enabled` | `bool` | `true` | Master runtime toggle for interception & reconstruction (`SetEnabled`). |
| `TargetWidth` | `uint32` (`720..7680`, even-aligned) | `3840` | Full target output width (`1920` for 1080p APU, `3840` for 4K discrete). |
| `TargetHeight` | `uint32` (`480..4320`, even-aligned) | `2160` | Full target output height (`1080` for 1080p APU, `2160` for 4K discrete). |
| `MsaaSamples` | `1` or `2` | `2` | `2` = True 2× MSAA Checkerboard (requires in-game MSAA = 2×); `1` = 1× Spatial EASU+RCAS (`cbr_reconstruct_1x.spv`). |
| `PreferredApi` | `Vulkan`, `D3D12`, `Auto` | `Vulkan` | Graphics backend selection (`Auto` scans loaded `vulkan-1.dll` / `d3d12.dll`; the D3D12 backend arms fail-open and activates its FSR 2 temporal / 2× MSAA capture paths at runtime — see [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md)). |
| `SamplingStrategy` | `StrategyA`, `StrategyB` | `StrategyA` | `StrategyA` shifts odd-frame geometry viewport by `-0.5f * dir`; `StrategyB` uses `VK_EXT_sample_locations` (auto-falls back to `StrategyA` when extension absent). |
| `MipLodBias` | `float` (`-4.0..4.0`) | `-1.0` | Applied selectively in `Hooked_vkCreateSampler` to tiling (`REPEAT` / `MIRRORED_REPEAT`) mipmapped (`maxLod > 1.0`, anisotropic or trilinear) samplers; excludes shadow compare & `CLAMP_TO_EDGE` LUT/bloom/IBL samplers. |
| `InterceptFsr2` | `bool` | `false` | Detours `ffxFsr2ContextDispatch` and routes a matching 2× FSR 2 dispatch to `ReconstructionPass::ExecuteFsr2PreTonemapTemporal` (Vulkan) / `ExecuteFsr2Dx12PreTonemapTemporal` (DX12, incl. reactive/transparency masks when present); `false` leaves the game's native FSR 2 path untouched (falls through on non-2× ratios, format, or size mismatch). |

### `[Reconstruction]`
| Key | Type & Bounds | Default | Effect |
|---|---|---|---|
| `DepthTolerance` | `float` (`0.0001..1.0`) | `0.010` | Base relative linear depth threshold before distance scaling (`min(1 + 0.0005*z, 5.0)`). |
| `EnableColorClamping` | `bool` | `true` | Enables Karis inverse-luma 3×3 neighborhood variance clipping (`gamma = 1.25` moving / `2.0` static). |
| `ColorSpace` | `YCoCg`, `RGB`, `ICtCp` | `YCoCg` | Variance box space; `ICtCp` specializes `kEnableICtCp = 1` in Stage 1. |
| `HistoryWeight` | `float` (`0.0..1.0`) | `0.90` | Temporal blend factor on valid reprojected pixels. |
| `EnableSpatialFallback` | `bool` | `true` | Enables Decima gradient cardinal cross-bilateral filter on disoccluded pixels. |
| `EnableMotionDilation` | `bool` | `true` | Scans active 3×3 neighbors for closest foreground depth before fetching velocity. |
| `DepthConvention` | `Reversed`, `Standard` | `Reversed` | RDR2 uses Reversed-Z (`1.0` near → `0.0` infinite far). |
| `DepthNear` / `DepthFar` | `float` | `0.1` / `0.0` | Metric near/far planes (`0.0` = infinite far under Reversed-Z). |
| `SharpeningStrength` | `float` (`0.0..1.0`) | `0.0` | Display-space 5-tap RCAS (`0.0` uses fast single-barrier Stage-2 path; `0.15–0.25` enables `18×18` LDS RCAS). |
| `VelocityScaleX` / `VelocityScaleY` | `float` (`-4.0..4.0`) | `1.0` / `1.0` | Runtime multiplier (`u_VelocityScale`) to invert X/Y velocity axes (`-1.0`) without rebuilding shaders. |
| `EnableCameraMotionFallback` | `bool` | `false` | Forces camera ViewProj unprojection motion fallback when `CameraMatrixVerified = true`. |
| `SkipStage2Guide` | `bool` | `false` | Forces `hasGuide = false`, so Stage 2 composites reconstructed output without the RAGE `swapchainGuide` (pure-CBR validation/debugging). |

### `[Jitter]` & `[Debug]`
| Key | Default | Notes |
|---|---|---|
| `JitterPattern` | `Checkerboard` | `Halton` emits a warning and falls back to `Checkerboard`. |
| `JitterScale` | `1.0` | Deprecated compatibility key (2× CBR mandates exact `1.0`). |
| `JitterDirection` | `1` | Odd-frame shift direction (`+1` or `-1`). |
| `ProjectionJitterSign` / `JitterCompensation` | `1` / `0.0` | Keep `JitterCompensation = 0.0` unless game velocity embeds sub-pixel jitter. |
| `CameraMatrixVerified` / `EnableProjectionJitterWrite` | `false` / `false` | Safety opt-in gates before touching RAGE camera memory offsets. |
| `ForcedSceneRenderPassHandle` | `0` | Optional hex/decimal `VkRenderPass` handle override. |
| `ScopeSampleRateShading` | `true` | Forces `minSampleShading = 1.0f` only on 2× geometry/MRT/A2C/HDR-2× pipelines, keeping non-depth fullscreen quads at `1×`. |
| `ShiftOnlyGeometryPasses` | `true` | Excludes single-target (`colorCount == 1`) fullscreen quads (`maxDrawsSeen <= 2`) from Strategy A viewport shifting. |
| `ShowOverlay` / `DebugView` | `false` / `0` | `ShowOverlay` toggled live by `F11`/`Insert`; `DebugView` (`0..7`) cycled live by `F9`. |
| `LogToFile` / `LogLevel` | `true` / `Info` | Async buffered log writer (`cbr.log`, `Debug`, `Info`, `Warning`, `Error`). |

---

## 2. RDR2 `Settings\system.xml` Synchronization

At initialization, [`LogRageSettingsDiagnostics`](../src/cbr_engine.cpp) locates `%USERPROFILE%\Documents\Rockstar Games\Red Dead Redemption 2\Settings\system.xml` (supporting Windows `User Shell Folders` / OneDrive Documents redirection) and checks for incompatible settings:

| `system.xml` Tag | Encoding & Required Value | Why It Matters |
|---|---|---|
| `<API>` | `kSettingAPI_Vulkan` or `kSettingAPI_DX12` | Match `PreferredApi` in `cbr.ini` (Vulkan primary/live-verified; DX12 implemented, WARP-validated, live validation pending). |
| `<screenWidth>` × `<screenHeight>` | Match `TargetWidth` × `TargetHeight` | Enables exact native-scale / viewportExtent matching. |
| `<scalingMode>` | `kSettingScale_Mode1o2` | Renders RAGE G-Buffers, `D32S8` depth, lighting & volumetrics natively at half width/height (`540p` for `1080p`, `1080p` for `4K`) for two-stage composite. |
| `<msaa value="..." />` | `1` (`2×`) for `MsaaSamples=2`; `0` (`Off`) for `MsaaSamples=1` | RAGE encodes `0 = Off, 1 = 2×, 2 = 4×, 3 = 8×`. Mismatching `msaa` vs `MsaaSamples` prevents `2×` CBR or wastes bandwidth. |
| `<taa>` | `kSettingLevel_Off` | Essential for `2×` MSAA CBR: keeps RAGE TAA from pre-blurring distinct MSAA samples before Stage 1 (while `R16G16_SFLOAT` velocity remains active for CBR). |
| `<asyncComputeEnabled value="false" />` | `false` | Avoids cross-queue family hazards on shared RAGE attachments. |
| `<fsr2Index value="0" />` · `<dlssIndex value="0" />` · `<fxaaEnabled value="false" />` | `0` / `false` | Prevents double upscaling and post-FX smearing over the checkerboard pattern. |
| `<anisotropicFiltering value="16" />` | `16` (`4..16`) | Keeps ground/terrain textures sharp alongside `MipLodBias = -1.0`. |

---

## 3. Recommended GPU Profiles

| Profile | Target Hardware | `cbr.ini` Key Settings | `system.xml` Key Settings | Performance & Bandwidth Expectation |
|---|---|---|---|---|
| **Profile 1: 4K 2× CBR** | Discrete GPUs (GTX 1070 Ti, GTX 1080, RX 590+, 8+ GB GDDR5/6) | `TargetWidth=3840`, `TargetHeight=2160`, `MsaaSamples=2`, `SharpeningStrength=0.15` | `3840×2160`, `Scale=1/2`, `msaa=1 (2×)`, `TAA=Off`, `AF=16` | High-bandwidth dedicated VRAM (`≥ 256 GB/s`) easily absorbs 2× MSAA G-Buffer + compute (`237.30 MiB` core CBR). |
| **Profile 2: 1080p 2× CBR** | AMD Radeon Vega 7 / iGPUs (diagnostic / quality evaluation) | `TargetWidth=1920`, `TargetHeight=1080`, `MsaaSamples=2`, `SharpeningStrength=0.20` | `1920×1080`, `Scale=1/2`, `msaa=1 (2×)`, `TAA=Off`, `AF=16` | Exercises full Sony 2× MSAA CBR (`59.33 MiB` core); note that shared ~50 GB/s DDR4 bandwidth limits net FPS relative to native 1080p or FSR 2. |
| **Profile 3: 1× Spatial APU** | Vega 7 / integrated laptops (higher FPS focus) | `TargetWidth=1920` (or `1280`), `TargetHeight=1080` (or `720`), `MsaaSamples=1`, `EnableMotionDilation=false` | `Scale=1/2`, `msaa=0 (Off)`, `TAA=Medium` optional | Drops 2× MSAA G-Buffer + Stage 1 temporal loop entirely (`cbr_reconstruct_1x.spv` / `cbr_guided_present.spv` 12-tap EASU + RCAS). |

---

## 4. In-Game Hotkeys, Telemetry & Live `cbr.log` Diagnostics

### 4.1 Hotkeys (`UIOverlay::CheckHotkeys`, Active Foreground Window Only)
- **`F11`** or **`Insert`:** Toggles `ShowOverlay` telemetry logging cleanly even if `Enabled = false` (`OnPrePresent` always polls hotkeys on the main swapchain). Prints smoothed frame time, FPS, and `VkQueryPool` GPU durations (`Recon`, `S1`, `S2`) to `cbr.log` and `OutputDebugStringA` every `60` frames.
- **`F9`:** Cycles `DebugView` live across `0 → 1 → 2 → 3 → 4 → 5 → 6 → 7 → 0`. Cycling back to `0` (`Normal`) automatically invokes `RenderTargetManager::Get().ResetHistory()` so debug visualization colors never leak into temporal history.

### 4.2 Decoding the `cbr.log` Status Banner
On active 2× MSAA composite startup, [`src/hooks_vulkan.cpp`](../src/hooks_vulkan.cpp) emits:
```text
[INFO] Sony 2x MSAA Checkerboard active! 960x540->1920x1080 hdrColor=... vel=...(fmt=83,s=2,resolve=0) strat=StrategyA sampleShading=1 zeroCopy=1 fp16=1 guide=1 srgb=1 samplersBiased=16/49 pso2x=408(shaded=395,excl=13,staticVp=0) secBegin=0 execCmds=0
```

| Field | Healthy Value | Meaning |
|---|---|---|
| `strat` / `sampleShading` | `StrategyA` (or `Config`) / `1` | Effective shift strategy and device `sampleRateShading` feature state. |
| `zeroCopy` | `1` | Game `hdrColor` & `depth` expose `VK_IMAGE_USAGE_SAMPLED_BIT` (`0x4`), bypassing 2× `CopyImageRegion` transfers via cached `VkImageView`s. |
| `fp16` | `1` on Vega / Turing+ | Device enabled `shaderFloat16` and loaded `_fp16.spv` shaders (`0` cleanly falls back to FP32 `.spv`, e.g., Pascal GTX 1070 Ti). |
| `vel=... (fmt=83,s=2,resolve=0)` | `fmt=83` (`RG16F`), `s=2`, `resolve=0` | Per-sample velocity: `res.velocity` is allocated at `dims.msaaSamples` and sampled with `sampler2DMS` / `texelFetch(u_Velocity, velCoord, sampleIdx)`; `resolve=1` appears only on the 1× spatial path. |
| `samplersBiased` | Non-zero `N/M` | Selective `-1.0` `mipLodBias` applied to eligible scene samplers. |
| `pso2x` | `shaded > 0, staticVp=0` | Number of 2× MSAA PSOs (`excl` = scoped-out non-geometry quads; `staticVp` = pipelines with unshiftable static viewports). |
| `secBegin` / `execCmds` | Any integer | Secondary command buffers tracked (`Hooked_vkBeginCommandBuffer` / `vkCmdExecuteCommands`). |
| `HUD OSD ... Recon [S1=... S2=...]` | `S1`, `S2 > 0` during gameplay; `0.000` in menus | GPU timestamps (`VkQueryPool`). Idle/menu frames automatically reset stale durations to `0.000 ms`. |

---

## 5. Symptom-to-Fix Troubleshooting Matrix

| Symptom Observed | Diagnostic Check (`cbr.log` / `F9`) | Probable Cause & Fix |
|---|---|---|
| **`cbr.log` is missing after launch** | Check folder containing `RDR2.exe` | Missing or blocked `dinput8.dll` ASI loader, or `rdr2-cbr.asi` / `shaders/` not alongside `RDR2.exe`. |
| **`fp16=0` on AMD Vega / RDNA GPU** | Inspect `vkCreateDevice succeeded:` line in `cbr.log` (`float16=0[sup=N]`) | The mod auto-appends `VK_KHR_shader_float16_int8` when the device advertises `shaderFloat16` and the game supplied neither a Vulkan 1.2 `VkPhysicalDeviceVulkan12Features` node nor the extension. `sup=0` means the driver does not advertise the feature; `sup=1` with `float16=0` indicates the game's pNext chain already contained a conflicting features node. |
| **`zeroCopy=0` in active summary** | Check `hdrColor(u=0x...)` & `depth(u=0x...)` | One of the game's quarter-res attachments lacked `VK_IMAGE_USAGE_SAMPLED_BIT` (`0x4`); automatically falls back to `CopyImageRegion`. |
| **Panning turns Mode `2` solid red across static scenery, or trailing ghosting** | Toggle `F9` → Mode `3` (`MotionVectors`) & Mode `2` (`DisocclusionHeatmap`) | Velocity axis inversion in RAGE: test setting `VelocityScaleX = -1.0` or `VelocityScaleY = -1.0` in `cbr.ini` (no rebuild required), or tune `DepthTolerance` (`0.008–0.015`). |
| **Mode `7` (`SampleDiff`) is completely dark blue** | Toggle `F9` → Mode `7` while standing still looking at diagonal geometry edges | Either `sampleShading=0`, in-game `MSAA = Off`, or `ScopeSampleRateShading = true` excluded a deferred shading pass needed for per-sample detail (test `ScopeSampleRateShading = false`). |
| **Menus show old non-zero `Recon ms`** | Toggle `F11` in pause menu (`e9b54bc` and newer) | Resolved in `dd6206b`/`e9b54bc`: `OnPostPresent` clears `lastStage1DurationMs`/`lastStage2DurationMs` when no dispatch ran. |
| **Excess sharpening / foliage crawl** | Compare Mode `6` vs Mode `0` (`F9`) | Lower `SharpeningStrength` (`0.10–0.20`), soften `MipLodBias` (`-0.75`), and ensure `<anisotropicFiltering value="16" />`. |
| **FPS on Vega 7 1080p 2× CBR (~17–22 FPS) trails native** | Compare `MsaaSamples = 2` vs `MsaaSamples = 1` vs native FSR 2 | Expected `51.2 GB/s` DDR4 UMA hardware limit under deferred 2× MSAA; see [`AMD_VEGA_OPTIMIZATION.md`](AMD_VEGA_OPTIMIZATION.md) Section 4. |
