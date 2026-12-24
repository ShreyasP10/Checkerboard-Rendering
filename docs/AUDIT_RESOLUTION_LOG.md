# Audit Resolution Log & Traceability Matrix

**Baseline Audit:** [`GRAVITAS_AUDIT_2026-12-07.md`](GRAVITAS_AUDIT_2026-12-07.md) (conducted against `e9b54bc`) + follow-up secondary command buffer review  
**Resolved Across Commits:** `dd6206b`, `537ab62`, `cf6a683`, `4543010`, `1774007`, `e38b011`, `bcc629b`, `7c68879`, `1d6fff8`, `a231f34..438657a`, `04f37c2`  
**Verified By:** CI Run `#48334582853` (`tests-and-shaders`, `windows-syntax-check`, `windows-release`)

This ledger records the status and exact code resolution for every defect identified in the GRAVITAS full codebase audit and subsequent secondary-CB code review.

---

## 1. Critical & High-Severity Fixes (P0 / P1 Resolved)

| Audit Ref | Original Finding | Fix Summary & Where Implemented | Commit(s) | Verification |
|---|---|---|---|---|
| **§2.1 (P0)** | Strategy A viewport shift sign (`+0.5f * dir`) inverted rasterizer transform `x_fb = 0.5 * u_target + vp.x`, creating a `-2.0` target-pixel offset & edge doubling on odd frames | Negated viewport shift to **`-0.5f * dir`** in `GetQuarterViewportShiftX` ([`include/cbr/checkerboard_mapping.h`](../include/cbr/checkerboard_mapping.h)) and `JitterManager::GetQuarterViewportShiftX` ([`src/jitter_manager.cpp`](../src/jitter_manager.cpp)) | `dd6206b` | `cbr_core` (`TestCheckerboardGeometry`), `check_shader_mapping.py` (`test_strategy_a_viewport_sign`), `cbr_vulkan_headless` (Odd-frame edge test) |
| **§2.2 (P0)** | `BuildReconstructionPushConstants` overwrote `pc.frameIndex = 0u` on `ConsumeForceHistoryReset()`, corrupting odd-frame parity after GPU rasterization | Preserved `pc.frameIndex` parity intact; moved one-shot history reset into `CBRCameraUniforms::reservedPad` **bit 4 (`16u`)** (`(cam.u_CameraReserved & 16u) != 0u` in all shaders) | `dd6206b` | `cbr_core` (`TestPushConstantBuilder`: asserts `frameIndex == 7` on odd reset) |
| **§2.3 (Info)** | Camera ViewProj unprojection `camVel` subtraction convention flagged if ever un-gated | Left safely disabled behind `CameraMatrixVerified = false` until RAGE matrix offsets/projection layout are empirically verified in-engine | — *(Gated)* | `TestPushConstantBuilder`, `CBRConfig` default `false` |
| **§2.4 & §2.5 (P0)** | Infinite Reversed-Z skybox (`d = 0.0 -> 1e6`) inflated `dynamicTolerance` to `5.01` (blocking sky/foreground disocclusion), `cardinalLinear >= 999.0` clobbered far geometry, and velocity clamped `±Inf` before finiteness check | Added explicit `currIsSky != prevIsSky` check, capped `linScale` at `5.0`, replaced `999.0` sentinel with `bool cardinalValid[4]` + `NaN` fallback when `validCount == 0`, checked `velFinite` before `clamp(-0.5, 0.5)`, and added NaN guard on `cardinalColor` across GLSL/Quad/HLSL | `dd6206b` | `cbr_vulkan_headless` (Skybox `DebugView = 2`: `28/28` fg green, `28/28` sky red; `+Inf/NaN` velocity: `2048/2048` red) |
| **§2.5 (P1)** | `JitterManager::Update` zeroed jitter when `SamplingStrategy = StrategyB` even after fallback forced Strategy A (`SetForceStrategyA(true)`) | Guarded with `!ReconstructionPass::Get().IsForcingStrategyA()` before clearing jitter in `src/jitter_manager.cpp` | `e38b011` | `cbr_core` (`TestJitter`) & `cbr_shader_mapping` |
| **§4.1 (P0)** | `VK_FORMAT_D24_UNORM_S8_UINT` (`129`) / `D32_SFLOAT_S8_UINT` (`130`) memory barriers lacked `VK_IMAGE_ASPECT_STENCIL_BIT` (`0x4`) (`VUID-VkImageMemoryBarrier-image-03320`) | Added `GetBarrierDepthAspect()` returning `0x6` (`DEPTH \| STENCIL`) for formats `129`/`130` while keeping `0x2` (`DEPTH_BIT`) for views and image copies across [`src/render_target_manager.cpp`](../src/render_target_manager.cpp) & [`src/reconstruction_pass.cpp`](../src/reconstruction_pass.cpp) | `dd6206b` | `cbr_core` (`TestRenderTargets`), `cbr_vulkan_headless` (`VK_LAYER_KHRONOS_validation` `0` errors) |
| **§4.2 (P0)** | Stage 2 declared `sampler2D` on bindings `0..1` while receiving `2×` MSAA views (`VUID-vkCmdDispatch-OpTypeImage-07027`), and `DispatchVulkanTonemapPresent` omitted `\| 8u` (`hasCbrHistory`) | Bound valid 1× views to Stage-2 bindings `0..1` when `dims.msaaSamples == 2u`; added `\| 8u` to `ExecuteNativeQuarter2xCbrComposite` Stage-2 UBO (`reservedPad`); tested explicitly | `dd6206b`, `4543010`, `e38b011` | `cbr_vulkan_headless` (`VK_LAYER_KHRONOS_validation` `0` errors on 2× + Stage 2) |
| **§4.3 (P0)** | Missing barrier src/dst stages in `ExecuteNativeQuarter2xCbrComposite` & `StageAccessForLayout` (`PRESENT_SRC_KHR`, Sync2 depth layouts `1000117000`, `1000241000`, `1000314000`, `restoreVelStage`) | Updated `StageAccessForLayout` for Sync2/separate depth & present layouts and added missing `COLOR_ATTACHMENT_OUTPUT` / `restoreVelStage` masks in [`src/reconstruction_pass.cpp`](../src/reconstruction_pass.cpp) | `dd6206b` | `cbr_vulkan_headless` (`VK_LAYER_KHRONOS_validation` `0` errors) |
| **§4.4 (P0) + Review Bug 1 & 2** | `RecordTrackedRenderPass` skipped `hasMsaa2x` on depth-only passes; `Hooked_vkBeginCommandBuffer` gated secondary CBs on `rpHasHdrColor` (excluding non-HDR G-Buffer / Depth Pre-Passes); `GetOrCreatePassSlot` did not refresh `lastFrame` or clear stale flags | Enabled `hasMsaa2x` on depth attachments too, aligned `Hooked_vkBeginCommandBuffer` (`rpHasDepth && (rpHasMsaa2x \|\| rpColorCount >= 2u)`), and refreshed `lastFrame` + reset booleans in `GetOrCreatePassSlot` & `PrepareCandidatePassBegin` | `dd6206b` | MinGW/MSVC build + pass tracking inspection |
| **§4.5 (P1)** | Single-buffered camera UBOs raced frames-in-flight; `m_vkQueryPools[2]` vs >2 frames in flight; `PrepareAndCopyQuarterInputs` risked mid-recording `vkDeviceWaitIdle` | Ring-buffered camera UBOs (`kMaxInFlightFrames = 4u`, `kUboSlotStride = 256u`) and per-slot descriptor sets (`m_descriptorSets[2][4]`, `m_presentDescriptorSets[2][4]`), gated `PrepareAndCopyQuarterInputs`/`BlitToImage` on `TryClaimFrameDispatch()`, eliminated mid-recording `DestroyVulkanResources` | `e38b011`, `1d6fff8` | `cbr_engine`, `tests/check_shader_mapping.py` (`test_ring_buffer_and_depth_invariants`), `cbr_vulkan_headless` |
| **§4.6 (P0)** | `IsVelocityCandidateFormat` checked `84`/`104` instead of `82`/`102`; `IsVulkanDepthFormat` included stencil-only `127`; `IsSrgbSwapchainFormat(97)` clipped linear FP16 scRGB; `ResolveAttachmentViews` velocity attachment could steal `colorImage` | Corrected `82`/`102`, excluded `127`, removed `97` from `IsSrgbSwapchainFormat`, prevented velocity formats from overwriting `resolved.colorImage` | `dd6206b` | `cbr_core` (`TestRenderTargets`), `audit_verify.py` (`verify_format_table`) |
| **§4.7 (P1/P2)** | Strategy B PSO `VK_EXT_sample_locations` dynamic state wiring, `ValidateImageTransfer` bounds checks, `VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE`, device/swapchain teardown hygiene | Wired `VkPipelineSampleLocationsStateCreateInfoEXT` + `VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT` in `Hooked_vkCreateGraphicsPipelines`, strengthened `ValidateImageTransfer` `isBlit` extent checks, preserved persistent `VkRenderPass` maps across swapchain recreation | `dd6206b`, `bcc629b`, `e38b011` | `cbr_core`, `windows-syntax-check`, `cbr_vulkan_headless` |
| **§3.2 & §3.3 (P1)** | Leaving `DebugView` back to `Normal` didn't flush history; hotkeys stopped working when `!Enabled`; shared `m_lastDebugHotkeyDown` / `fg == nullptr` check | Added `ResetHistory()` inside `UIOverlay::SetDebugView(Normal)` and `F9` wrap to `0`, kept `CheckHotkeys()` active in `OnPrePresent` while bypassed, checked `if (!fg) return;`, separated F11/Insert edge flags | `dd6206b`, `e38b011`, `cf6a683` | `cbr_engine` (`SetDebugView` & bypassed `OnPrePresent` tests in `tests/test_engine.cpp`) |
| **§5 (P1)** | DX12 hooks allocated GPU resources permanently unused behind `kDx12AttachmentCaptureReady = false` | Skipped DX12 VRAM creation / dispatch while `kDx12AttachmentCaptureReady == false`, fixed `MinimalDxgiSwapChainDesc` ordering in `hooks_dx12.cpp` | `e38b011`, `7c68879` | Zero wasted DX12 VRAM; clean MinGW + MSVC compiles |
| **§6.1 (P0)** | `DllMain(DLL_PROCESS_ATTACH)` called `CrashHandler::Install()` (loader lock hazard calling `LoadLibraryExA`/`CreateToolhelp32Snapshot`); `~Logger()` joined thread during static exit | Removed `CrashHandler::Install()` from `DllMain` (safely runs on `CBREngine::Initialize()`), handled process exit thread cleanup safely in `Logger` | `dd6206b`, `e38b011` | `cbr_core`, `cbr_engine`, safe Windows DLL load/teardown |
| **§6.2 & §6.3 (P1)** | Blind spots in `test_core.cpp`, `test_vulkan_headless.cpp`, `scripts/audit_verify.py`, and `.github/workflows/build.yml` (`dxc` omitted on Windows, no validation layers, outdated `README_INSTALL.txt`) | Added `vulkan-validationlayers` on Ubuntu, Windows SDK `dxc.exe` SM 6.0 compilation, `audit_verify.py` in CI, `VK_LAYER_KHRONOS_validation` `0`-error gate + 2× Stage-2/Skybox/NaN/Odd-edge tests | `537ab62`..`1d6fff8` | CI Run `#48334582853` (`5/5` tests + green MinGW & MSVC builds) |

---

## 2. Phase-2 Efficiency & Quality Upgrades (`a231f34..438657a`)

Beyond the audit fixes above, four performance and 1080p fidelity upgrades were implemented and CI-verified on `feature/zero-copy-fp16-velocity`:

| Upgrade | Implementation Summary | Verification |
|---|---|---|
| **Strategy A Shifted `velCoord` & Live Axis Scaling** | Changed velocity lookup from `motionCoord >> 1` to `MapPixelToSample(motionCoord, frameParity).quarter` across GLSL/Quad/HLSL; added `VelocityScaleX`/`Y` (`cbr.ini`, `CBRConfig`, `CBRCameraUniforms` `160`-byte UBO) | `check_shader_mapping.py` (`272` `velCoord` cases), `cbr_core`, `cbr_vulkan_headless` |
| **Zero-Copy Stage-1 Direct View Binding** | Cached `VkImageView`s keyed by `(VkImage, format, aspectMask)` via `GetOrCreateCachedVulkanImageView` (purged on `Hooked_vkDestroyImage` / `vkDestroyDevice`), binding game `hdrColor`/`depth` directly when `VK_IMAGE_USAGE_SAMPLED_BIT` is present without `CopyImageRegion` | `cbr_vulkan_headless` Zero-Copy subtest (omits `TRANSFER_SRC_BIT` and executes `ExecuteNativeQuarter2xCbrComposite` with `0` validation errors) |
| **Explicit FP16 Arithmetic (`#ifdef CBR_USE_FP16`)** | Added `CBR_F16*` half-precision paths (`GL_EXT_shader_explicit_arithmetic_types_float16`, `<= 65000.0` clamp) keeping depth/UV/matrix/moment sums in FP32; compiled `_fp16.spv` targets; probed/enabled `shaderFloat16` in `Hooked_vkCreateDevice` | `tests-and-shaders` compiled all 3 `_fp16.spv` targets; `cbr_vulkan_headless` executed `_fp16.spv` pipeline on Lavapipe `shaderFloat16` |
| **Stage-2 High-Frequency Chroma & Edge Contrast** | Mode `0` `ComputeGuidedSrgbAt()` transfers bounded Stage-1 `chromaDelta` (`±0.28`) + shadow `addContrast` alongside luminance ratio, plus single-barrier fast path when `SharpeningStrength <= 0` | `cbr_vulkan_headless` (`dc31be7` / `438657a` interleaved edge chroma & contrast assertions pass on Lavapipe) |

---

## 3. Intentionally Gated / Deferred Items (Open Scope)

1. **In-Game Visual Dear ImGui Swapchain Render Pass:** `UIOverlay` currently operates via `F11`/`Insert`/`F9` hotkeys and `DefaultTelemetryHudCallback` (`cbr.log` + `OutputDebugStringA`). Visual swapchain drawing remains deferred to avoid unnecessary Vulkan/DX12 render-pass hook risk alongside ScriptHookRDR2/ReShade while live pipeline validation is underway.
2. **DirectX 12 Live Attachment Capture:** **RESOLVED (implementation)** — capture hooks, state tracker, FSR 2 temporal + zero-copy MSAA paths, resize drain, and WARP CI gate implemented; the gate is now runtime (`IsDx12AttachmentCaptureReady()` arms only after matching 2× MSAA color+depth are captured). Live in-game validation remains open — see §5 addendum and [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md). (Historical note below preserved as written.)
3. **Live RDR2 Camera ViewProj Matrix Memory Offsets (`CameraMatrixVerified = false`):** Safely gated off; engine velocity (per-sample `fmt=83` `R16G16_SFLOAT` via `sampler2DMS`) drives motion reprojection.

4. **Live In-Game RDR2 Verification of `04f37c2`:** Pending user Story Mode run (`zeroCopy=1`, `fp16=1`, Strategy A `-0.5f * shiftDir` clarity check, first-call FSR 2 ABI log, `S1`/`S2` timings on Vega 7).

---

## 4. P0/P1 Hardening Pass (`04f37c2`)

| Area | Fix |
|---|---|
| MSVC build | `__cpuid` -> `__cpuidex` in `pattern_scanner.cpp` (`DetectAVX2`). |
| H-01 scene-pass gate | Confirmation restricted to `isScenePass && !nativeQuarter`, same-frame streak dedupe, and `ResetScenePassConfirmation()` on renderpass/device/swapchain teardown. |
| In-flight fencing | Query slots and camera UBO ring polled before reuse; fail open when busy; query-result flag corrected (`WAIT` -> `0x2`). |
| Velocity | `res.velocity` allocated at `dims.msaaSamples` and `sampler2DMS`-sampled; `STORAGE_BIT` removed (VUID-02258); bound velocity views cleared on image invalidation/destroy. |
| FSR 2 forwarding | `InterceptFsr2` default `false`; `jitterOffset`, `motionVectorScale`, near/far, and `reset` forwarded; tracked `VkFormat` lookup; exact-2× ratio guard; first-call ABI log. |
| FP16 extension | Append no longer bounded by `physApiVersion < 1.2`; keys on missing Vulkan-1.2/`VK_KHR_shader_float16_int8` node + advertised `shaderFloat16`. |
| Layout cache | Per-command-buffer layout map evicted on CB begin and image destroy. |
| Shaders | `u_JitterOffset` history term, H-02 valid-history fast path, Mode-6 double-tonemap gate, `sampler2DMS` quad parity, `cbr_resolve_simple` border clamp. |
| DX12 / logging | Present gated on `result >= 0`; `std::isfinite` viewport check; logger destructor no longer touches `m_logFile` after `detach()`. |

---

## 5. Addendum — DirectX 12 Backend Resolution (post-`04f37c2`)

| Area | Resolution |
|---|---|
| Capture gate | Compile-time `kDx12AttachmentCaptureReady = false` replaced by runtime `IsDx12AttachmentCaptureReady()` (arms only after RTV/DSV creation hooks identify matching full-size 2× MSAA color+depth; quarter-sized color stays fail-open). |
| Hooks | Added `ResizeBuffers1[39]`, `ResourceBarrier[26]` (state tracker feed), `Close[9]` (dispatch trigger + heap/root-signature restore), device creation capture (`CreateCommittedResource[27]`, `CreatePlacedResource[29]`, `CreateRenderTargetView[20]`, `CreateDepthStencilView[21]`), observation-only `CreateGraphicsPipelineState[10]`, and `IUnknown::Release[2]` lifetime cleanup (tracker/metadata/capture eviction at refcount 0). |
| State safety | Thread-safe `Dx12ResourceStateTracker` (whole-resource, per-subresource, split BEGIN/END barriers); unknown `StateBefore` fails open before any barrier. Internal fence + 3-frame CBV/scratch/timestamp rings; bounded fence drain before `ResizeBuffers[1]` teardown; zero COM leaks (AddRef-owned captures/device/queue). |
| FSR 2 (DX12) | Core-dispatch interception with reactive/transparency masks (`CBR_FSR2_TEMPORAL`), typeless-depth SRV mapping, 1×1 dummies, exact-2× guard, desc-validated `R16G16B16A16_FLOAT` output copy, Stage 2 = 0 on success. |
| Shaders/CI | Six DXIL variants (SM 6.0 / SM 6.2 FP16 / temporal) selected via `Native16BitShaderOpsSupported`; new `cbr_engine_dx12` + `TestDx12Support` portable tests and `cbr_dx12_warp` WARP suite (0 `ID3D12InfoQueue` errors) in `windows-latest` CI. Linux suite 6/6, zero Vulkan regressions. |
| Still open | Live in-game DX12 validation (velocity sign via F9 2/3, RAGE 8 DX12 states, FSR 2 output format, Alt+Tab/resize) and the visual ImGui draw layer. Checklist: [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md). |
