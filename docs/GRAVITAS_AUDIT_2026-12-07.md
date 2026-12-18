# GRAVITAS Full Codebase Audit & Verdict Report

> [!NOTE]
> **Historical Audit Snapshot (`e9b54bc`):** This report preserves the exact findings identified against commit `e9b54bc`. All P0 and high-impact P1 defects below were resolved across commits `dd6206b`, `1d6fff8`, and `a231f34..438657a` and verified under `VK_LAYER_KHRONOS_validation` on CI. For line-by-line fix status and intentionally deferred items, see [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md).

- **Date:** 2026-12-07
- **Repository Commit Audited:** `e9b54bcfb9b283a6c232ec1fb2a7bfc8e5608e6b` (`e9b54bc`)
- **Mode:** Read-only whole-codebase review under GRAVITAS invariants
- **VERDICT:** `FAIL` — Multiple verified defects confirmed directly in source and mathematical reproducers across Strategy A `(x, y)` odd-frame coordinate mapping (`-2.0` target px error), Vulkan aspect/barrier/descriptor validity, secondary command-buffer & depth-only pass tracking, skybox disocclusion, UI on-screen rendering, DX12 gating, `DllMain`/`~Logger` loader-lock calls, and test/CI blind spots.

---

## 1. End-to-End CBR Working Status

| Subsystem | Current Status | Blocking / Quality Impact |
| :--- | :--- | :--- |
| **Vulkan 2× MSAA (`cbr_reconstruct.spv` + `cbr_guided_present.spv`)** | **Compiles & dispatches, but geometrically misaligned** | Strategy A `JitterDirection = 1` shifts odd frames `-2.0` target px horizontally relative to true rendered samples; `S8` stencil aspect is stripped in barriers (`VUID-VkImageMemoryBarrier-image-03320`); Stage 2 binds 2× MSAA `quarterColor`/`quarterDepth` views to `sampler2D` (`MS = 0`); FP16 scRGB swapchains clip >1.0 HDR values; non-HDR secondary G-Buffer/Depth CBs are skipped; skybox pixels never disocclude. |
| **Vulkan 1× Single-Sample (`cbr_reconstruct_1x.spv`)** | **Spatial EASU + RCAS active** | `DebugView` modes `1, 2, 3, 5, 7` fall through to EASU upscaling in Stage 2 (`hasCbrHistory == false`). |
| **In-Game Telemetry HUD Overlay (`F11` / `Insert`)** | **No on-screen visual output** | `UIOverlay::Initialize()` registers `DefaultTelemetryHudCallback`, which only writes to `cbr.log` and `OutputDebugStringA`. No Vulkan or DX12 draw callback renders pixels on screen. |
| **DirectX 12 Pipeline** | **Hard-disabled (`kDx12AttachmentCaptureReady = false`)** | Allocates VRAM heaps/textures/PSO/root signature via `Hooked_D3D12ExecuteCommandLists`, but has no RT capture, `CopyTextureRegion` input copy, blit-back, Stage-2 HLSL present pass, or `ResizeBuffers` resource recreation. |

---

## 2. Frame-Generation, Parity, & `(X, Y)` Axis Coordinate Defects

### 2.1 [Critical] Strategy A viewport shift sign is inverted relative to `MapPixelToSample` (`-2.0` px horizontal error)
- **Locations:**
  - [`include/cbr/checkerboard_mapping.h#L77-L114`](../include/cbr/checkerboard_mapping.h#L77-L114) (`GetQuarterViewportShiftX`, `MapPixelToSample`)
  - [`src/jitter_manager.cpp#L117-L123`](../src/jitter_manager.cpp#L117-L123) (`JitterManager::GetQuarterViewportShiftX`)
  - [`src/hooks_vulkan.cpp#L2184`](../src/hooks_vulkan.cpp#L2184) (`BuildQuarterViewport`)
  - [`src/hooks_dx12.cpp#L406`](../src/hooks_dx12.cpp#L406) (`Hooked_D3D12RSSetViewports`)
  - [`shaders/cbr_reconstruct.comp#L169-L193`](../shaders/cbr_reconstruct.comp#L169-L193) (`MapPixelToSample`)
  - [`shaders/cbr_resolve_simple.comp#L23-L41`](../shaders/cbr_resolve_simple.comp#L23-L41) (`FetchMapped`)
  - [`shaders/cbr_reconstruct.hlsl#L156-L180`](../shaders/cbr_reconstruct.hlsl#L156-L180) (`MapPixelToSample`)
- **Root Cause:**
  `GetQuarterViewportShiftX(frameIndex, +1)` returns `+0.5f` on odd frames, and both `BuildQuarterViewport` (`redirected.x += shiftX`) and `Hooked_D3D12RSSetViewports` (`firstVp.TopLeftX += ...`) add `+0.5f` directly to the viewport origin. Under the standard Vulkan/D3D12 viewport equation:
  $$x_{\text{fb}} = \frac{1}{2} u_{\text{target}} + \text{vp.x}$$
  shifting `vp.x` by `+0.5f` moves rendered geometry **right** by $+1.0$ full-resolution pixel, so fixed 2× MSAA sample $(q_x + s_x)$ evaluates the unshifted scene at:
  $$u_{\text{target}} = 2(q_x + s_x) - 1.0$$
  For `sample 1` ($s_x = 0.25$, `yBit = 0`), $q_x = (x + 1) \gg 1$; for `sample 0` ($s_x = 0.75$, `yBit = 1`), $q_x = x \gg 1$. Together that exact inverse is **`(x + 1 - yBit) >> 1`** (the `shiftDir < 0` branch), NOT `(x < yBit) ? -1 : ((x - yBit) >> 1)` (`shiftDir > 0`).
- **Observed Impact:** With default `SamplingStrategy = StrategyA` and `JitterDirection = 1`, every odd-frame active pixel fetches 1 quarter-texel (`-2.0` target pixels) left of the true rendered sample (`errs = 1080/1080` interior points in our `64×36` simulation; `shiftDir = -1` against `vp.x = +0.5` yields `0.0` px error).

### 2.2 [High] Odd-frame history reset forces `pc.frameIndex = 0u`, inverting checkerboard parity
- **Locations:**
  - [`src/reconstruction_pass.cpp#L2324-L2325`](../src/reconstruction_pass.cpp#L2324-L2325) (`BuildReconstructionPushConstants`)
  - [`src/reconstruction_pass.cpp#L3082-L3113`](../src/reconstruction_pass.cpp#L3082-L3113) (`ExecuteNativeQuarter2xCbrComposite`)
  - [`shaders/cbr_reconstruct.comp#L291`](../shaders/cbr_reconstruct.comp#L291), [`#L446`](../shaders/cbr_reconstruct.comp#L446)
- **Root Cause:** When `ResetHistory()` / FOV reset triggers on an odd frame (`frameIndex & 1 == 1`), geometry was already rasterized with odd-frame viewport shift / sample locations, yet `BuildReconstructionPushConstants` overwrites `pc.frameIndex = 0u`. Stage 1 then executes with `frameParity = 0u`, swapping active/reconstructed pixels and reading unshifted `(x >> 1)` texels. Furthermore, in `ExecuteNativeQuarter2xCbrComposite`, Stage 1 consumes the one-shot flag (`pc.frameIndex = 0`) while Stage 2 rebuilds push constants with the original odd `frameIndex`.

### 2.3 [High] Projection vs. `ViewProj` mismatch & Y-axis unprojection inversion
- **Locations:**
  - [`src/pattern_scanner.cpp#L455-L458`](../src/pattern_scanner.cpp#L455-L458) (`InitializeCameraScanner`)
  - [`src/jitter_manager.cpp#L15-L26`](../src/jitter_manager.cpp#L15-L26) (`ComputeOffsetWithSign`), [`#L162-L197`](../src/jitter_manager.cpp#L162-L197) (`ApplyJitterToProjection`)
  - [`src/hooks_vulkan.cpp#L2760-L2765`](../src/hooks_vulkan.cpp#L2760-L2765) (`PrepareCandidatePassBegin`)
  - [`src/hooks_dx12.cpp#L389-L394`](../src/hooks_dx12.cpp#L389-L394) (`Hooked_D3D12RSSetViewports`)
  - [`shaders/cbr_reconstruct.comp#L410-L420`](../shaders/cbr_reconstruct.comp#L410-L420)
- **Root Cause & Impact:**
  - `InitializeCameraScanner()` accepts `m14 == -1.0f` (row-major perspective indicator), while `ApplyJitterToProjection()` always mutates column-major elements `[8]`/`[9]` and zeroes any pre-existing small frustum offset `< 0.015f`.
  - Both hooks pass `PatternScanner::GetCameraProjectionMatrix()` (projection-only) into `ReconstructionPass::SetCameraMatrices(camProj, nullptr)` as `currViewProj`.
  - `clipPos = vec4(uv * 2.0 - 1.0, ...)` and `prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5` omit Y-flip handling for D3D12 (`uv.y = 0` is clip `+1`) and `VK_KHR_maintenance1` negative-height Vulkan viewports (`orig.height < 0.0f` preserved in [`src/hooks_vulkan.cpp#L2176-L2180`](../src/hooks_vulkan.cpp#L2176-L2180)).

### 2.4 [High] Reversed-Z skybox `dynamicTolerance` disables disocclusion & `999.0` depth sentinel collisions
- **Locations:** [`shaders/cbr_reconstruct.comp#L238`](../shaders/cbr_reconstruct.comp#L238), [`#L307`](../shaders/cbr_reconstruct.comp#L307), [`#L353-L362`](../shaders/cbr_reconstruct.comp#L353-L362), [`#L454-L463`](../shaders/cbr_reconstruct.comp#L454-L463)
- **Root Cause & Impact:**
  - Under default Reversed-Z infinite far (`u_DepthNear = 0.1`, `u_DepthFar = 0.0`), skybox `d = 0.0` linearizes to `currentLinear = 1,000,000.0`, producing `dynamicTolerance = 0.010 * (1.0 + 0.0005 * 1e6) = 5.01`. Any foreground disocclusion revealing skybox (`prevLin = 5.0`) yields `deltaAvg = 0.999995 <= 5.01`, so `isDisoccluded` never triggers over skybox.
  - `cardinalLinear[i] >= 999.0` acts as an invalid sentinel, overwriting genuine far geometry / skybox values $\ge 999\text{ m}$ with the neighbor average, while `validCount == 0` assigns finite `1000.0` to `currentLinear`, defeating `isnan(currentLinear)` checks in Step 3.

### 2.5 [Medium] Pre-NaN velocity clamp, active-NaN re-fetch, RCAS compounding, `velCoord` shift, & `StrategyB` fallback zeroing
- [`shaders/cbr_reconstruct.comp#L404-L407`](../shaders/cbr_reconstruct.comp#L404-L407): `clamp(velocity, -0.5, 0.5)` executes *before* `isnan`/`isinf`, converting `+/-Inf` to `+/-0.5` and `NaN` to finite clamped values instead of marking `velocityBad`.
- [`shaders/cbr_reconstruct.comp#L312-L348`](../shaders/cbr_reconstruct.comp#L312-L348), [`#L502-L520`](../shaders/cbr_reconstruct.comp#L502-L520), [`#L565-L619`](../shaders/cbr_reconstruct.comp#L565-L619): When an active sample is `NaN`/`Inf`, clearing `isCurrentSampleActive` causes Step 1 to look up an inactive cardinal neighbor that can map back to the same `(quarter, sampleIdx)` and re-fetch the same `NaN`; Step 1 also never checks finiteness of `cardinalColor[i]` before Step 4/5.
- [`shaders/cbr_reconstruct.comp#L623-L669`](../shaders/cbr_reconstruct.comp#L623-L669): When Stage 1 runs with `suppressRcas = false` (`DispatchVulkan` / `DispatchDX12`) and `SharpeningStrength > 0`, RCAS writes sharpened color into `historyColor[writeIdx]`, compounding across frames and mixing current/previous frame taps.
- [`shaders/cbr_reconstruct.comp#L399`](../shaders/cbr_reconstruct.comp#L399): `velCoord = motionCoord >> 1` uses unshifted quarter coordinates instead of `MapPixelToSample(motionCoord, frameParity).quarter` when velocity is rendered inside a Strategy-A shifted MRT pass.
- [`src/jitter_manager.cpp#L87-L95`](../src/jitter_manager.cpp#L87-L95): `JitterManager::Update()` zeros jitter whenever `config.samplingStrategy == SamplingStrategy::StrategyB` without checking `!ReconstructionPass::Get().IsForcingStrategyA()`.
- [`shaders/cbr_guided_present.comp#L239-L261`](../shaders/cbr_guided_present.comp#L239-L261): The 3×3 Gaussian blur in `s_auxTile[324]` clamps `[0, 17]` at workgroup apron borders instead of sampling outside the 18×18 tile, causing minor RCAS luminance-ratio asymmetry across 16×16 workgroup seams.
- [`shaders/cbr_reconstruct.comp#L183-L190`](../shaders/cbr_reconstruct.comp#L183-L190) and [`shaders/cbr_resolve_simple.comp#L35-L65`](../shaders/cbr_resolve_simple.comp#L35-L65): `MapPixelToSample` omits `max(..., 0)` around `qMax` (unlike lines `266, 690` and `checkerboard_mapping.h:108`), and `cbr_resolve_simple.comp` lacks the second border `InBounds` guard.
- [`shaders/cbr_reconstruct.comp#L82-L146`](../shaders/cbr_reconstruct.comp#L82-L146) and [`src/reconstruction_pass.cpp#L921-L923`](../src/reconstruction_pass.cpp#L921-L923): `kEnableICtCp` is baked at pipeline creation, so switching `ColorSpace` to `ICtCp` live leaves `RGB` active while `hdrWeight` still reads `.x` as luma; `RGBtoYCoCg`/`YCoCgtoRGB` use `mediump` (FP16 overflow risk $> 65504$).

---

## 3. UI Overlay & `DebugView 0..7` Defects

### 3.1 [High] Zero on-screen HUD rendering
- **Locations:** [`include/cbr/ui_overlay.h#L37`](../include/cbr/ui_overlay.h#L37), [`#L58`](../include/cbr/ui_overlay.h#L58), [`src/ui_overlay.cpp#L25-L85`](../src/ui_overlay.cpp#L25-L85), [`#L272-L298`](../src/ui_overlay.cpp#L272-L298), [`src/cbr_engine.cpp#L390`](../src/cbr_engine.cpp#L390)
- `UIOverlay::Initialize()` registers `&DefaultTelemetryHudCallback`, which emits `OutputDebugStringA` and `CBR_LOG_INFO` every 60 frames. No hook (`hooks_vulkan.cpp` or `hooks_dx12.cpp`) calls `RegisterHudRenderCallback`, and `UIOverlay::Render()` takes no swapchain/command-buffer parameters. `SetHistoryWeight` and sibling runtime setters have no UI widgets.

### 3.2 [Medium] Hotkeys, focus guard, torn telemetry, & status label bugs
- [`src/cbr_engine.cpp#L382-L383`](../src/cbr_engine.cpp#L382-L383): `OnPrePresent()` returns early when `!m_enabled`, disabling `F11`/`Insert`/`F9` hotkeys while CBR is disabled.
- [`src/ui_overlay.cpp#L110-L140`](../src/ui_overlay.cpp#L110-L140): `if (fg)` skips PID filtering when `GetForegroundWindow()` returns `nullptr`; `f11Down || insertDown` shares a single `m_lastHotkeyDown` edge state; `m_lastDebugHotkeyDown` is not cleared in `Initialize()`; `F9` reads `GetConfig().debugView` then calls `SetDebugView()` in two separate lock acquisitions.
- [`src/ui_overlay.cpp#L25-L66`](../src/ui_overlay.cpp#L25-L66), [`#L232-L270`](../src/ui_overlay.cpp#L232-L270), [`src/cbr_engine.cpp#L404-L407`](../src/cbr_engine.cpp#L404-L407): `DefaultTelemetryHudCallback` uses unreset static atomics and calls `GetFormattedTelemetry()` after `metrics` was already snapshotted (header vs. body tear); `Status:` prints `"ACTIVE (...)"` on DX12 or unintercepted Vulkan scenes; `OnPrePresent` prints stale durations on the first paused/menu frame because reset occurs in `OnPostPresent`.

### 3.3 [Medium] `DebugView 0..7` defects
- [`shaders/cbr_reconstruct.comp#L675-L737`](../shaders/cbr_reconstruct.comp#L675-L737): Modes `1..5, 7` overwrite `u_OutputImage` (`historyColor[writeIdx]`), poisoning subsequent temporal reprojection frames when cycling back to Mode `0`.
- [`shaders/cbr_reconstruct.comp#L694`](../shaders/cbr_reconstruct.comp#L694): Mode `4` hardcodes `sampleIdx = 0`, discarding sample `1` in 2× MSAA.
- [`shaders/cbr_guided_present.comp#L186-L212`](../shaders/cbr_guided_present.comp#L186-L212): Mode `5` (`SpatialUpscaleBaseline`) is not passed through `FilmicLuminanceToneMap` (clips HDR $> 1.0$ to white); Mode `6` (`RawStage1Hdr`) is absent from Stage-1 shaders and identical to Mode `4` in 1× mode; modes `1, 2, 3, 5, 7` fall through to normal EASU when `!hasCbrHistory`.

---

## 4. Vulkan Pipeline, Synchronization, Descriptor & Hook Defects

1. **[Critical] Depth+stencil barriers strip `VK_IMAGE_ASPECT_STENCIL_BIT` (`0x4`):**
   - [`src/render_target_manager.cpp#L481-L485`](../src/render_target_manager.cpp#L481-L485), [`src/hooks_vulkan.cpp#L2488-L2489`](../src/hooks_vulkan.cpp#L2488-L2489), [`src/reconstruction_pass.cpp#L2254-L2257`](../src/reconstruction_pass.cpp#L2254-L2257), [`#L2461-L2475`](../src/reconstruction_pass.cpp#L2461-L2475), [`#L2900-L2956`](../src/reconstruction_pass.cpp#L2900-L2956).
   - Combined formats `129` (`D24_UNORM_S8_UINT`) and `130` (`D32_SFLOAT_S8_UINT`, default) transition only `DEPTH_BIT` (`2u`) across `VkImageMemoryBarrier`, violating `VUID-VkImageMemoryBarrier-image-03320` without `separateDepthStencilLayouts`.
2. **[High] Stage-2 descriptor type mismatch & missing `| 8u` flag:**
   - [`shaders/cbr_guided_present.comp#L15-L16`](../shaders/cbr_guided_present.comp#L15-L16), [`src/reconstruction_pass.cpp#L1875-L1888`](../src/reconstruction_pass.cpp#L1875-L1888), [`#L3196`](../src/reconstruction_pass.cpp#L3196).
   - Stage 2 declares `sampler2D u_QuarterColorMSAA`/`u_QuarterDepthMSAA` (`MS = 0`) while `UpdateVulkanPingPongDescriptors` binds 2× MSAA views in 2× MSAA mode (`VUID-vkCmdDispatch-OpTypeImage-07027` / `00343`); `DispatchVulkanTonemapPresent` omits `| 8u` (`hasCbrHistory`).
3. **[High] Missing barrier stages & broken `StageAccessForLayout` mappings:**
   - [`src/reconstruction_pass.cpp#L121-L157`](../src/reconstruction_pass.cpp#L121-L157), [`#L3036-L3070`](../src/reconstruction_pass.cpp#L3036-L3070).
   - `StageAccessForLayout(PRESENT_SRC_KHR)` returns `BOTTOM_OF_PIPE / 0` right before a `LOAD` render pass (`postFinal`); Sync2/separate-depth layouts accepted by `IsAcceptedDepthFinalLayout` (`hooks_vulkan.cpp:1907-1912`) fall into `default: outAccess = 0`; `ExecuteNativeQuarter2xCbrComposite` omits `COLOR_ATTACHMENT_OUTPUT_BIT` from `srcStageMask` when `!hasGuide` (line `3068`, unlike line `2757`) and omits block-local `restoreVelStage` from `dstStageMask` (line `3069`).
4. **[High] Secondary command buffer (`vkBeginCommandBuffer`), `RecordTrackedRenderPass` depth-MSAA, & `PassSlot` reclamation bugs:**
   - [`src/hooks_vulkan.cpp#L1933-L1958`](../src/hooks_vulkan.cpp#L1933-L1958): `RecordTrackedRenderPass` sets `hasMsaa2x` only inside the non-depth `else` branch, so depth-only pre-passes (`colorCount == 0`) with `inh.framebuffer == nullptr` leave `rpHasMsaa2x = false`.
   - [`src/hooks_vulkan.cpp#L3047-L3096`](../src/hooks_vulkan.cpp#L3047-L3096): `Hooked_vkBeginCommandBuffer` requires `rpHasHdrColor` when `fbW == 0u` and for `isSecGeo`, excluding RDR2 non-HDR secondary G-Buffer / Depth Pre-Passes; ignores dynamic-rendering secondary CBs (`inh.renderPass == nullptr`); and omits `hasMatchingExtent` / full-res tracking for secondary buffers.
   - [`src/hooks_vulkan.cpp#L1233-L1262`](../src/hooks_vulkan.cpp#L1233-L1262), [`#L2768-L2820`](../src/hooks_vulkan.cpp#L2768-L2820), [`#L3421-L3442`](../src/hooks_vulkan.cpp#L3421-L3442): `GetOrCreatePassSlot` updates `lastFrame` only in `vkBeginCommandBuffer` and reclaims slots without clearing prior flags; `HandleEndRenderPassCommon` releases primary slots and clears `hasSavedViewport`/`hasSavedScissor` across back-to-back passes.
5. **[High] Single-buffered UBOs, mid-recording `vkDeviceWaitIdle` + descriptor writes, and unsynchronized query pools:**
   - [`src/reconstruction_pass.cpp#L1822-L1930`](../src/reconstruction_pass.cpp#L1822-L1930), [`#L2421-L2427`](../src/reconstruction_pass.cpp#L2421-L2427), [`#L2565-L2593`](../src/reconstruction_pass.cpp#L2565-L2593): `m_cameraUboMapped` / `m_presentCameraUboMapped` are single-buffered (CPU writes race GPU reads across frames in flight); `m_vkQueryPools[2]` assumes at most 2 frames in flight and `m_vkQueryRecorded` is not reset on swapchain recreate.
   - [`src/hooks_vulkan.cpp#L2409-L2437`](../src/hooks_vulkan.cpp#L2409-L2437), [`#L3623-L3662`](../src/hooks_vulkan.cpp#L3623-L3662): `PrepareAndCopyQuarterInputs` calls `DestroyVulkanResources` (`vkDeviceWaitIdle`) + `vkUpdateDescriptorSets` mid-recording on depth format mismatch, copies inputs before `TryClaimFrameDispatch()`, and `BlitToImage` runs unconditionally even when `OnScenePassEnd` drops a duplicate pass.
   - [`src/reconstruction_pass.cpp#L2417`](../src/reconstruction_pass.cpp#L2417): `DispatchVulkan` forgets to check `pfnCmdBindDescriptorSets` before binding.
6. **[High] Wrong `VkFormat` IDs in `IsVelocityCandidateFormat`, `127` in `IsVulkanDepthFormat`, HDR sRGB clipping, & `ResolveAttachmentViews` attachment stealing:**
   - [`src/hooks_vulkan.cpp#L906-L909`](../src/hooks_vulkan.cpp#L906-L909): Checks `84` (`VK_FORMAT_R16G16B16_UNORM`) and `104` (`VK_FORMAT_R32G32B32_UINT` — illegal `UINT->SFLOAT` blit at line `2515`) instead of `82` (`VK_FORMAT_R16G16_SINT`) and `102` (`VK_FORMAT_R32G32_SINT`).
   - [`src/render_target_manager.cpp#L1038-L1041`](../src/render_target_manager.cpp#L1038-L1041): `124..130` includes stencil-only `127` (`S8_UINT`), while copy checks accept only `{124, 126, 129, 130}` (`125`/`128` rejected).
   - [`src/hooks_vulkan.cpp#L770-L775`](../src/hooks_vulkan.cpp#L770-L775): `IsSrgbSwapchainFormat(97)` treats linear `R16G16B16A16_SFLOAT` scRGB swapchains as sRGB, clipping HDR highlights > `1.0` in Stage 2 (`cbr_guided_present.comp:247-278, 376`).
   - [`src/hooks_vulkan.cpp#L1026-L1055`](../src/hooks_vulkan.cpp#L1026-L1055): A 2× velocity attachment can steal `resolved.colorImage`, and 1× G-Buffer MRT targets can steal `resolved.resolveColorImage` / `resolved.velocityImage`.
7. **[Medium/High] Dynamic rendering, Strategy B PSO wiring, scissors, swapchain/device teardown:**
   - [`src/hooks_vulkan.cpp#L2976-L3004`](../src/hooks_vulkan.cpp#L2976-L3004): `HandleBeginRenderingCommon` discards `imageLayout`/`loadOp` (preventing `TryConsumeNativeQuarterComposite` and `rpHdr2x`).
   - [`src/hooks_vulkan.cpp#L3943-L3990`](../src/hooks_vulkan.cpp#L3943-L3990): Strategy B never enables `sampleLocationsEnable` / `VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT` in `vkCreateGraphicsPipelines`; `VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE` & static-viewport PSOs aren't handled; `rpHdr2x` applies sample shading to all subpasses in an HDR 2× RP.
   - [`src/hooks_vulkan.cpp#L2309`](../src/hooks_vulkan.cpp#L2309): `HandleSetScissorCommon` ignores non-exact full scissors and doesn't verify `firstScissor == 0`.
   - [`src/hooks_vulkan.cpp#L1364-L1370`](../src/hooks_vulkan.cpp#L1364-L1370), [`#L1440-L1706`](../src/hooks_vulkan.cpp#L1440-L1706), [`#L4336-L4390`](../src/hooks_vulkan.cpp#L4336-L4390): Swapchain `VkImage`s leak in `g_images`; standard swapchain recreation (`destroy(old)` after `create(new)`) wipes new-swapchain state; failed `vkQueuePresentKHR` advances frame parity; multi-device create/destroy wipes global maps; `UninstallVulkanHooks` nulls `g_Original_vk*` while cached proc pointers still point to `Hooked_vk*`.

---

## 5. DirectX 12 Pipeline Defects

- **Locations:** [`src/hooks_dx12.cpp#L57`](../src/hooks_dx12.cpp#L57), [`#L194-L210`](../src/hooks_dx12.cpp#L194-L210), [`#L329-L365`](../src/hooks_dx12.cpp#L329-L365), [`#L370-L419`](../src/hooks_dx12.cpp#L370-L419), [`#L505-L548`](../src/hooks_dx12.cpp#L505-L548), [`#L758-L785`](../src/hooks_dx12.cpp#L758-L785); [`src/render_target_manager.cpp#L838-L859`](../src/render_target_manager.cpp#L838-L859); [`src/reconstruction_pass.cpp#L1345-L1627`](../src/reconstruction_pass.cpp#L1345-L1627), [`#L3229-L3343`](../src/reconstruction_pass.cpp#L3229-L3343).
- `kDx12AttachmentCaptureReady = false` permanently disables `DispatchDX12()`, yet `Hooked_D3D12ExecuteCommandLists` allocates textures (64-bpp `RGBA16F` for `velocity`, `R32_FLOAT` `quarterDepth` incompatible with `D32_FLOAT` `CopyTextureRegion`, un-cleared history targets, no Stage-2 HLSL present pass, and `m_totalAllocatedVramBytes` not updated).
- Missing `ResizeBuffers` resource recreation (and `(0, 0)` client-size handling), unhooked `ID3D12GraphicsCommandList::Reset`, missing viewport/scissor restore + root-argument invalidation from re-binding root signatures in `OMSetRenderTargets`, unchecked `liveDev` / `cbvRes` lifetime, leaked resources/slots in `UninstallDX12Hooks`, unguarded float->uint casts in `RSSetViewports`, and missing `SetForceStrategyA` on DX12.

---

## 6. Core Plumbing, Threading, `RenderTargetManager`, Build/CI & Test Defects

1. **Loader-lock hazards in `DllMain` & static `Logger::~Logger`:**
   - [`src/main.cpp#L90-L98`](../src/main.cpp#L90-L98) invokes `CrashHandler::Install()` inside `DllMain(DLL_PROCESS_ATTACH)`, which calls `LoadLibraryExA("dbghelp.dll", ...)` and `CreateToolhelp32Snapshot` ([`src/crash_handler.cpp#L68`](../src/crash_handler.cpp#L68), [`#L392`](../src/crash_handler.cpp#L392)) under the OS loader lock.
   - [`src/logger.cpp#L15-L73`](../src/logger.cpp#L15-L73) joins `m_workerThread` from static `~Logger()` during process teardown under loader lock; `Logger::Flush()` (`99-101, 126-140`) wakes before `m_logFile.flush()` finishes on disk; `CrashHandler` and `Logger` write concurrently to `cbr.log` via separate handles; module cache truncates at `256` entries (`crash_handler.cpp:56, 74`).
2. **Concurrency, odd extents, `system.xml`, & frame overlap:**
   - [`src/render_target_manager.cpp#L309-L322`](../src/render_target_manager.cpp#L309-L322), [`#L364-L640`](../src/render_target_manager.cpp#L364-L640), [`src/cbr_engine.cpp#L430-L442`](../src/cbr_engine.cpp#L430-L442): `Initialize()` doesn't call `MakeEvenUp` while `OnSwapchainRecreated()` rounds odd swapchain extents up (breaking target matching); `CreateVulkanResources`/`DestroyVulkanResources`/`GetVulkanResources` mutate `m_vkResources` without locking `m_mutex` (`SetVulkanImageLayout` locks `m_mutex`); `EnsureInitialLayoutsTransitioned` reads `tex->currentLayout` directly.
   - [`src/cbr_engine.cpp#L60-L111`](../src/cbr_engine.cpp#L60-L111): `extractAttrVal` matches up to 64 bytes past `<tag ` without stopping at `>`/`/>`; [`include/cbr/cbr_engine.h#L100`](../include/cbr/cbr_engine.h#L100) uses one global `m_activeCandidateCmdBuffer` across concurrent CBs; [`src/cbr_engine.cpp#L404`](../src/cbr_engine.cpp#L404) advances `m_frameIndex` in `OnPostPresent`, dropping pipelined Frame `N+1` recording.
   - [`include/cbr/config.h#L129-L140`](../include/cbr/config.h#L129-L140), [`src/config.cpp#L276-L307`](../src/config.cpp#L276-L307): `Modify()` releases `m_mutex` between copy and write; invalid `ColorSpace`/`JitterPattern` strings reset silently without warnings.
3. **Test & CI blind spots that hid these bugs:**
   - [`tests/test_core.cpp#L340`](../tests/test_core.cpp#L340): `TestCheckerboardGeometry` applies `+shiftPx` to the sample coordinate rather than `-2 * vpShiftX` for a viewport transform, passing cleanly despite the 2-pixel Strategy A sign bug.
   - [`tests/test_core.cpp#L532-L534`](../tests/test_core.cpp#L532-L534): Explicitly asserts the buggy `pcReset.frameIndex == 0` behavior on odd frame `7`.
   - [`tests/test_vulkan_headless.cpp#L816-L848`](../tests/test_vulkan_headless.cpp#L816-L848), [`#L1048`](../tests/test_vulkan_headless.cpp#L1048): Uploads identical unshifted 4×4 `vkCmdClearAttachments` tile colors across Frames 0–2 and only runs `DispatchVulkanTonemapPresent` on the 1× path (missing Stage-2's 2× MSAA `sampler2D` mismatch).
   - [`.github/workflows/build.yml#L37-L42`](../.github/workflows/build.yml#L37-L42), [`#L68-L71`](../.github/workflows/build.yml#L68-L71), [`#L117`](../.github/workflows/build.yml#L117): `dxc` skipped on Ubuntu CI (`glslang` front-end only), MinGW job runs `-fsyntax-only` without linking, and `README_INSTALL.txt` generator still prints `DebugView (0..6)`.

---

## 7. Prioritized Fix Roadmap

- **P0 (Restore true Strategy A geometry, Vulkan legality, and secondary CB parity):**
  1. Align `BuildQuarterViewport` / `Hooked_D3D12RSSetViewports` shift sign with `MapPixelToSample` (`shiftDir`) and replace `TestCheckerboardGeometry`'s sample offset with actual viewport transform math.
  2. Preserve odd-frame parity across history resets (`forceReset` bit or matching parity `pc.frameIndex` + update `TestPushConstantBuilder`).
  3. Cap skybox `dynamicTolerance` / handle `d == 0.0` infinite far cleanly in `LinearizeDepth` and replace the `>= 999.0` invalid sentinel.
  4. Fix `RecordTrackedRenderPass` depth-only `hasMsaa2x`, remove `rpHasHdrColor` from secondary CB matching (`Hooked_vkBeginCommandBuffer`), and fix `GetOrCreatePassSlot` `lastFrame` / stale flag reset.
  5. Include `STENCIL_BIT` on `D24_S8` / `D32_SFLOAT_S8` barriers (`0x6`), fix Stage-2 2× MSAA `sampler2DMS` or resolve views + `| 8u` in `DispatchVulkanTonemapPresent`, fix `StageAccessForLayout` / `postXfer` stage masks, and fix `IsSrgbSwapchainFormat(97)` / `IsVelocityCandidateFormat` (`82`, `102`) / `IsVulkanDepthFormat` (`127`).
- **P1 (Stability, UI, & Fidelity):**
  6. Ring-buffer camera UBOs (`kMaxFramesInFlight`), prevent mid-recording `vkDeviceWaitIdle`/descriptor writes, gate `PrepareAndCopyQuarterInputs` & `BlitToImage` on `TryClaimFrameDispatch()`, fix `ResolveAttachmentViews` velocity/MRT precedence, and fix `JitterManager::Update` `IsForcingStrategyA()` check.
  7. Isolate DebugView `1..7` from polluting temporal `historyColor`, handle Stage-1 Mode `6` and Mode `5` tonemapping, fix `F9`/`F11` hotkey gating/edge state, and add a lightweight swapchain/HUD overlay renderer if visual HUD is desired.
  8. Move `CrashHandler::Install` & `Logger::Shutdown` thread join out of `DllMain` / static loader-lock paths.
- **P2 (DX12 & CI Hardening):**
  9. Either implement real DX12 capture/blit-back + `ResizeBuffers` resource recreation + `Reset` hook, or skip allocating DX12 VRAM resources while `kDx12AttachmentCaptureReady == false`.
  10. Extend `cbr_vulkan_headless` with an actual shifted-rasterization geometry pass and 2× MSAA Stage-2 test case.

---

## 8. Verification Evidence Recorded During Audit

- `python tests/check_shader_mapping.py`: **passed** (`55296` mapping combinations, `196` Strategy B points, `272` quarter-res velocity cases, GLSL/HLSL/C++ consistency checks).
- `python scripts/audit_verify.py`: **passed** (`AUDIT_EXIT=0`).
- Executable Python reproducers:
  - Strategy A `shiftDir=+1` against `viewport.x = +0.5`: `error_px: [-2.0]` on `1080/1080` interior odd-frame pixels (`[0.0]` when `shiftDir=-1`).
  - Reversed-Z skybox (`zNear=0.1`, `zFar=0.0`, `d=0.0`, `prevLin=5.0`, `u_DepthTolerance=0.010`): `curLin=1000000.0`, `dynTol=5.010`, `delta=0.999995`, `triggers=False`.
- **Environment constraints noted honestly:** `cmake`, `ctest`, `cl`, `glslangValidator`, and `dxc` were absent from `PATH` on this Windows host and `C:\MinGW\bin\g++.exe` was GCC `6.3.0` (no C++20), so C++ compilation and `cbr_vulkan_headless` Lavapipe execution did not run locally during this turn; runtime `cbr.log` was absent (`CBR_LOG_EXISTS=False`).
