# RDR2 Checkerboard Rendering (CBR)
## Final Architectural Specification & Review Report

**Date:** October 2026 (Updated December 2026 through Commit `438657a`: Zero-Copy Stage 1, Mixed FP16, GRAVITAS Audit Fixes & Khronos Validation Layers)
**Project Lead:** Shreyas Pawar
**Target Environment:** Red Dead Redemption 2 (Vulkan / DX12 ASI Mod), targeting 4K reconstruction on Pascal (e.g., GTX 1070 Ti) and 1080p Native-Quarter 2× MSAA CBR on Vega APUs.

---

## 1. Product Requirements Document (PRD)
**Objective:** Deliver a high-performance temporal checkerboard rendering upscaler (ASI plugin) to achieve 4K visual fidelity from a 1080p native render target, doubling framerates on older GPU hardware lacking tensor cores.
**Scope:** A local ASI/DLL single-player mod. No networked components, SQL, or HTTP traffic. Focus is entirely on local memory injection and GPU compute scheduling.
**Target Audience:** Users of legacy hardware wanting modern sub-pixel upscaling tech without purchasing DLSS/FSR hardware.

## 2. System Requirements Specification (SRS)
* **OS:** Windows 10/11 64-bit.
* **Graphics API:** Vulkan 1.2/1.3 or DirectX 12 Feature Level 12_0.
* **Game Engine:** RAGE Engine (RDR2 specific offsets).
* **Dependencies:** `dinput8.dll` (ASI Loader), MinHook (integrated).
* **Shader Languages:** GLSL (Compute), HLSL (Compute Shader Model 6.0).

## 3. Technical Requirements Document (TRD) & Architecture
The plugin intercepts the presentation layer and command recording passes of the RAGE Engine to downscale geometry passes and execute the GPU compute pass.
* **ConfigManager:** Thread-safe singleton parsing `cbr.ini` with strict bounds checking and sanitized input.
* **HooksManager:** MinHook inline detours on `vulkan-1.dll`:
  - `vkCreateDevice` & `vkDestroyDevice` for `sampleRateShading`, `shaderFloat16`, `VK_EXT_sample_locations` probing, and teardown cleanup.
  - `vkQueuePresentKHR` & `vkCreateSwapchainKHR`/`DestroySwapchainKHR` for frame lifecycle, linear/sRGB tracking (`97` linear scRGB fixed), hotkeys, and parity.
  - `vkAcquireNextImageKHR` / `2KHR`: Tracks the active presentation swapchain backbuffer index.
  - `vkCmdSetViewport`/`WithCount` & `vkCmdSetScissor`/`WithCount` for dynamic quarter-res downscaling or Strategy A `-0.5f * shiftDir` odd-frame viewport shift while keeping UI/HUD passes unshifted.
  - `vkCmdBeginRenderPass`/`2`, `vkCmdEndRenderPass`/`2`, `vkBeginCommandBuffer`, `vkCmdExecuteCommands`, `vkCmdBeginRendering`/`EndRendering`: Detects primary and secondary CB scene passes (`rpHasDepth && (rpHasMsaa2x || rpColorCount >= 2u)`), and via `ShiftOnlyGeometryPasses` excludes single-target fullscreen quads (`maxDrawsSeen <= 2`).
  - `vkCreateGraphicsPipelines`, `vkCreateImage`/`DestroyImage`, `vkCreateImageView`, `vkCreateSampler`, `vkCmdResolveImage`, and `vkCmdSetSampleLocationsEXT`: Scopes forced 2× per-sample shading (`ScopeSampleRateShading`), wires Strategy B `VkPipelineSampleLocationsStateCreateInfoEXT`, purges Zero-Copy cached views, resolves MSAA velocity, and biases tiling scene samplers (`-1.0f`).
* **SamplingStrategy:** Strict mutual exclusion between **Strategy A** (`-0.5f * shiftDir` horizontal viewport offset via `x_fb = 0.5 * u_target + vp.x`) and **Strategy B** (`VK_EXT_sample_locations` with stationary viewport) with automatic Strategy A fallback (`SetForceStrategyA(true)`) when unsupported.
* **PatternScanner:** IDA-style wildcard AOB scanner with RIP-relative resolution and SEH memory protection to automatically discover camera projection matrices (`CameraMatrixVerified = false` gated).
* **RenderTargetManager:** Manages Vulkan VRAM allocations (`237.30 MiB / 248.83 MB` at 4K, `59.33 MiB` core `2×` at 1080p; `D24_S8`/`D32_S8` barriers supply `0x6` `DEPTH|STENCIL` while views/copies use `0x2` `DEPTH_BIT`) and skips DX12 VRAM creation while `kDx12AttachmentCaptureReady == false`.
* **ReconstructionPass:** 
  - Manages internal `VkDescriptorPool`, ring-buffered 4-slot UBOs (`kMaxInFlightFrames = 4`, `kUboSlotStride = 256` B, `160`-byte `CBRCameraUniforms` with `VelocityScaleX`/`Y` and `u_CameraReserved` bits `0..5`), Zero-Copy cached Stage-1 `VkImageView`s (`GetOrCreateCachedVulkanImageView`), `1×`-decoupled Stage-2 bindings `0..1` (`VUID-vkCmdDispatch-OpTypeImage-07027`), and 4-timestamp `VkQueryPool` tracking (`S1` + `S2`).
  - Synchronizes execution using batched `vkCmdPipelineBarrier` memory transitions (`TransitionImageBarriers`, including Sync2 depth layouts and `restoreVelStage`).
  - Dispatches Stage 1 (`cbr_reconstruct[_fp16].spv`, `cbr_reconstruct_1x[_fp16].spv`, or `cbr_reconstruct_quad.comp` with `#ifdef CBR_USE_FP16`, `kEnableICtCp` specialization, Strategy A shifted `velCoord`, pre-clamp velocity NaN guard, and `currIsSky != prevIsSky` Reversed-Z skybox detection) followed in native-quarter mode by standalone Stage 2 (`cbr_guided_present[_fp16].comp` transferring HDR luminance ratio + bounded `chromaDelta` + `addContrast` with a single-barrier Mode-0 fast path or `18×18` packed-FP16 RCAS).

## 4. Software Requirements Document (SRD) - Security & Robustness
The latest audit (v0.1.0-alpha) identified and resolved key operational risks for ASI mods:
* **Thread Safety:** Lock-free reads and exclusive write locks across render targets and configuration singletons prevent frame-tearing and data races during rendering.
* **NaN Poisoning:** Reconstructed pixels are mathematically guarded against `NaN`/`Inf` injection. A single NaN in the velocity vector or depth buffer is gracefully discarded, preventing the history ping-pong buffer from permanently black-screening.
* **Loader-Lock Safety:** The `DllMain` entry point delegates all initialization to lazy hooks, strictly adhering to Windows API best practices and preventing startup deadlocks.

## 5. Development Plan (DEV_PLAN) & Changelog
* **Phase 1 (Complete):** Core architecture, config systems, memory allocation logic, and robust temporal reconstruction shaders (GLSL & HLSL).
* **Phase 2 (Complete):** Live Vulkan MinHook detours (`vkQueuePresentKHR`, `vkCreateSwapchainKHR`, `vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdBeginRenderPass`, `vkCmdEndRenderPass`, `vkCmdSetSampleLocationsEXT`), dynamic resolution redirection, Strategy A & B sampling, AOB pattern scanner, descriptor pool/set allocation, barrier synchronization, and GitHub CI/CD automated release packaging (`v0.1.0-alpha`).
* **Phase 2.6, Audit Resolution, Zero-Copy & FP16 (`438657a` — Current Milestone):** Strategy A `-0.5f * shiftDir` fix, Zero-Copy Stage-1 `VkImageView` binding, `#ifdef CBR_USE_FP16` (`shaderFloat16`), Strategy A shifted `velCoord` + `VelocityScaleX`/`Y`, Stage-2 `chromaDelta` + `addContrast`, secondary CB tracking, `DebugView 0..7` (`SampleDiff`), `D32S8` `0x6` barriers, Lavapipe `VK_LAYER_KHRONOS_validation`, and SM 6.0 DXIL CI builds are complete (`docs/AUDIT_RESOLUTION_LOG.md`). Live Story Mode capture of `438657a`, visual Dear ImGui swapchain rendering, and live in-game DX12 validation remain next/open (DX12 backend implemented — see `docs/DX12_IMPLEMENTATION.md`).

## 6. Risk Register
| Risk | Impact | Mitigation Status |
| :--- | :--- | :--- |
| **Data Races on Config** | High (Crash) | Replaced exposed pointers with lambda-based `Modify()` locks. |
| **NaN Shader Poisoning** | High (Visual) | Implemented strict `isinf`/`isnan` bounds in GLSL/HLSL and C++ host. |
| **DllMain Deadlock** | Critical (Crash) | Deferred `CreateThread` and hooks to lazy initialization. |
| **Config Injection (cbr.ini)** | Low (OOM/PII) | Strict bounds check (64KB limit, line count limit) and sanitization applied. |
| **Supply Chain Hijacking** | High (Malware) | Pinned GitHub actions, minimized `contents:write` scopes. |
| **RAGE Custom Suballocators** | High (Hook Miss) | Detoured command buffer viewports & render passes instead of raw image creation. |
| **Game Update Invalidation** | High (Crash) | Implemented SEH-safe wildcard AOB pattern scanner (`pattern_scanner.cpp`). |
| **CET / CFG Incompatibility** | Medium (Crash) | Configured `/guard:cf` compiler CFG and `/CETCOMPAT:NO` linker flag for x64 MinHook trampolines (RSK-12). |
| **Late-Loaded Anti-Cheat Modules** | High (Ban) | Added periodic module scanning in `OnPostPresent` every 300 frames with automatic self-disabling and history clearing (RSK-13). |

## 7. Feature Expansion Plan & Audit Resolution Status (Sections 4 & 5 Hardening)

* **Security & Hardening Suite (Section 4):**
  - *4.1 Crash Handler Async-Safety:* Wrapped filter body in MSVC SEH `__try / __except (EXCEPTION_EXECUTE_HANDLER)`. Skipped minidump creation for `0xC0000374` (`STATUS_HEAP_CORRUPTION`) to prevent deadlocks or secondary crashes when traversing a corrupted heap.
  - *4.2 Pattern Scanner Containment:* Added module boundary verification using `GetModuleHandleExA(FROM_ADDRESS)` in `PatternScanner::ResolveRipRelative` to prevent jumps outside mapped module sections; documented non-SEH fallback for GCC/MinGW.
  - *4.3 DLL Search Order Isolation:* Enforced `LOAD_LIBRARY_SEARCH_SYSTEM32` for `dbghelp.dll`, `d3d12.dll`, and `d3dcompiler_47.dll`.
  - *4.4 Anti-Cheat Coexistence:* Hardened launch check and added 300-frame periodic scan in `CBREngine::OnPostPresent` to disable CBR on late-loaded online modules (RSK-13).
  - *4.5 CET / CFG Compatibility:* Documented RSK-12 in risk register; configured `/guard:cf` and `/CETCOMPAT:NO` to support dynamic x64 MinHook trampolines on Windows 11.
  - *4.6 Supply Chain Integrity:* Documented official Alexander Blade `dinput8.dll` download hygiene and SHA-256 verification instructions in `readme.md`.
  - *4.7 Config Robustness:* Verified strict 64 KiB cap, 500 lines, 1024 characters per line, `from_chars`, NaN/Inf rejection, and CRLF injection protection in `config.cpp`.
  - *4.8 Teardown Memory Safety:* Retained dead-by-design unhooking policy to eliminate multi-threaded crash hazards during process exit.
  - *4.9 ABI Static Assertions:* Added `static_assert(sizeof(MinimalVkPresentInfoKHR) == (sizeof(void*) == 8 ? 64 : 32))` and `static_assert(offsetof(MinimalVkPresentInfoKHR, pSwapchains) == (sizeof(void*) == 8 ? 40 : 20))`.
  - *4.10 Centralized Transfer Validation:* Implemented `RenderTargetManager::ValidateImageTransfer(srcMeta, dstMeta, isBlit)` centralizing usage flags, sample counts, dimensions, and depth/color format compatibility.

* **Full Vulkan Resource Pipeline:** **Present & Hardened** — Descriptor ping-ponging (C-02 Resolved), initial layout transitions & history clearing (C-03 Resolved), framebuffer/image-view tracking (`vkCreateImage`, `vkCreateImageView`, `vkCreateFramebuffer`, `VkRenderPassAttachmentBeginInfo`), and `CopyImageRegion` / `BlitToImage` are fully implemented.
  - *C-01 Resolved:* `quarterDepth` allocated as `VK_FORMAT_D32_SFLOAT`, gating `OnScenePassEnd`/`BlitToImage` on `colorCopied && depthCopied` to fail open safely if MSAA is disabled.
  - *C-02 Resolved:* Handled 2× MSAA passes without inline 1× resolve attachments via separate blit/resolve path.
  - *1× Single-Sample ASO Mode (Vega 7 APU Support):* Added `MsaaSamples` (`1` or `2`, default `2`) to `CBRConfig` and `cbr.ini`. Enables DDR4-bound integrated APUs running at 720p/1080p with in-game MSAA Off to bind `sampler2D` (`cbr_reconstruct_1x.spv`) and single-sample `quarterColor`/`quarterDepth`, eliminating 2× MSAA bandwidth overhead.
  - *5.1 Step 3 Blit Restore Transition:* Explicit `restoreDstStage = kVkPipelineStageColorAttachmentOutputBit` with `COLOR_ATTACHMENT_WRITE_BIT | COLOR_ATTACHMENT_READ_BIT` ensures subsequent UI/post passes observe complete blit image writes.
* **Scene Pass Identification & Pipeline Scoping (Section 5.2):** **Present & Hardened** — `Hooked_vkCreateRenderPass` and `Hooked_vkCreateRenderPass2`/`KHR` inspect attachment formats and sample counts (`RecordTrackedRenderPass`), and `Hooked_vkCmdEndRenderPass` gates on `rpCandidate && drawThresholdMet && !colorIsSwapchain` (`draws >= 8u || (hasIndirectCnt && draws >= 2u)`). `ScopeSampleRateShading` limits forced 2× per-sample shading to depth-writing / MRT / alpha-to-coverage pipelines, and `ShiftOnlyGeometryPasses` excludes single-target fullscreen quads (`maxDrawsSeen <= 2`) from Strategy A viewport shift. Verified depth `finalLayout` handling and `config.forcedSceneRenderPassHandle` override.
* **DirectX 12 Parity (Section 5.3):** **Implemented & Fail-Open Hardened** — `CreateDX12Pipeline`/`CreateDX12TemporalPipeline` (RootSignatures + Compute PSOs, SM 6.0/SM 6.2 FP16 DXIL selection + runtime D3DCompile fallback, 3-frame b1 camera CBV ring), `DispatchDX12` + `ExecuteFsr2Dx12PreTonemapTemporal` (zero-copy `Texture2DMS` MSAA capture and reactive-mask FSR 2 temporal paths with tracked-state barriers and history copy-back), device/queue/command-list VMT hooks (`ResizeBuffers1` 39, `ResourceBarrier` 26, `Close` 9, creation-capture 20/21/27/29, `ExecuteCommandLists` 10, `RSSetViewports` 21, `OMSetRenderTargets` 46) with official MSVC VMT indices, internal-fence resize drain, and timestamp-query S1 telemetry. Headless `cbr_dx12_warp` (WARP + debug layer, 0 errors) gates CI; live in-game validation checklist in [`docs/DX12_IMPLEMENTATION.md`](docs/DX12_IMPLEMENTATION.md).
  - *C-03 Resolved:* Saves and restores game descriptor heaps and compute PSO before and after CBR compute dispatch.
  - *H-02 Resolved:* Gated `OnScenePassEnd` and root signature/heap restoration behind `dx12InputsCaptured` safety check so D3D12 fails open cleanly without executing compute reconstruction over uninitialized buffers or corrupting root parameters.
  - *M-03 Resolved:* Fast-path guard in `Hooked_D3D12ExecuteCommandLists` bypasses redundant COM interface queries on the hot path.
  - *M-04 Resolved:* Secure `LoadLibraryExA(..., nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)` locks DLL resolution for `d3d12.dll` and `d3dcompiler_47.dll` to System32.
* **Motion Vector Fallback & Matrix Gating (Section 5.4):** **Present & Guarded** — `CBRCameraUniforms` UBO (binding = 7 / register(b1)), `InvertMatrix4x4`, and `SetCameraMatrices` are implemented. Gated behind `cam.u_HasCameraMatrices != 0u` to prevent unvalidated ViewProj corruption.
  - *H-01 Resolved:* Removed duplicate `SetCameraMatrices` call in `CBREngine::OnBeginFrame()` and added floating-point difference check in `ReconstructionPass::SetCameraMatrices()` so intra-frame duplicate calls do not clobber `prevViewProj` to identity.
  - *M-02 Resolved:* Perspective cotangent bounds validation in `PatternScanner::GetCameraProjectionMatrix` ($0.2 \le \cot \le 5.0$) safely falls back to pure Strategy A viewport shift if camera scanning matches stale or dead memory.
* **In-Game HUD Telemetry & GPU Timing (Section 5.5):** **Complete Telemetry API (`F11`/`Insert` & `F9`)** — Telemetry state management, `VK_F11`/`Insert` OSD toggle, `VK_F9` `DebugView` cycler (`0..6`), and `GetFormattedTelemetry()` (`S1` + `S2` durations) are active; custom Dear ImGui draw backend remains planned for Phase 3.
  - *H-03 Resolved:* In `RecordDispatchWithGpuTimer()`, prevented ~0.001 ms CPU time flicker when `vkGetQueryPoolResults` returns `VK_NOT_READY` by preserving the last valid GPU dispatch measurement. Added headerless `timestampPeriod` extraction from `VkPhysicalDeviceProperties` at offset 720 on 64-bit (712 on 32-bit, `static_assert`ed against SDK headers) across Stage 1 (`0..1`) and Stage 2 (`2..3`) timestamps.
* **Two-Stage Guided Present & Seam-Free RCAS (Section 5.6 & M-02):** **Split & Upgraded** — Stage 2 runs standalone in [`shaders/cbr_guided_present.comp`](shaders/cbr_guided_present.comp) with bandwidth-matched HDR-to-SDR luminance ratio + high-frequency chroma delta fusion and a `18×18` shared-memory RCAS tile (suppressing Stage 1 RCAS when Stage 2 runs, plus `kEnableICtCp` `VkSpecializationInfo` dead-stripping and cached `cardinalLinear` reuse in Stage 1).
* **HDR / scRGB Dynamic Variance Floor (Section 5.7):** **Present & Scaled** — Dynamic std-dev floor scaling `max(rawStdDev, max(vec3(0.005), abs(mean) * 0.01))` across GLSL, Quad, and HLSL compute shaders, preserving HDR specular highlights.
* **Asynchronous Compute (Section 5.8):** **Intentionally Synchronous** — Kept on graphics queue to prevent cross-queue semaphore hazards on Pascal GP104.
* **Halton Jitter (Section 5.9):** **Intentionally Omitted** — Rejects Halton jitter with fallback warning to preserve 100% 4-quadrant checkerboard coverage.
* **Automated Headless Rendering Test (Section 5.10):** **3-Frame Multi-Frame Verification** — Expanded `tests/test_vulkan_headless.cpp` loop to 3 frames (`frame < 3`), verifying Frame 0 -> Frame 1 -> Frame 2 ping-pong feedback, layout transitions, and readback integrity on Lavapipe in CI.

## 8. Verification Checklist & Current Milestone Evaluation (Section 6)

### 8.1 Automated Test Suite & CI Baseline (`438657a`, Run `#48334582853` — Green)
The headless verification pipeline executes in GitHub Actions CI using Mesa Lavapipe with live **`VK_LAYER_KHRONOS_validation`**:
* **Execution Command:** `cmake -S . -B build-tests -DCBR_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Release && cmake --build build-tests --target cbr_tests cbr_engine_tests cbr_vulkan_headless && VK_LOADER_DEBUG=error ctest --test-dir build-tests --output-on-failure -V`
* **Test Results (`5/5` Passing, `0` Failed):**
  1. `cbr_core` — Unit tests covering configuration parsing, logger buffering, `-0.5f * shiftDir` Strategy A geometry, parity-preserving resets, `IsVulkanDepthFormat` / `GetBarrierDepthAspect`, `ValidateImageTransfer`, `VelocityScaleX`/`Y`, and VRAM footprint (`237.30 MiB` at 4K).
  2. `cbr_engine` — Lifecycle tests verifying hook retry, `TryClaimFrameDispatch` once-per-frame guard, `OnPostPresent` idle-frame duration reset, `DebugView` history flush on return to `Normal`, bypassed hotkey polling, swapchain parity transitions, and online launch-argument blocking.
  3. `cbr_engine_auto` — API autodetection tests (`auto`) verifying clean no-op behavior when neither Vulkan nor DX12 runtime is present.
  4. `cbr_vulkan_headless` — Headless Vulkan compute execution (`9.97 s` in CI `#48334582853`) on Lavapipe with **`VK_LAYER_KHRONOS_validation` (`0` validation errors)** across Frames `0..2`, 2× Stage 2 Guided Present, Zero-Copy direct view binding (`no TRANSFER_SRC_BIT`), explicit FP16 `_fp16.spv` (`shaderFloat16`), Reversed-Z skybox `DebugView = 2`, `+Inf`/`NaN` velocity disocclusion, Odd-Frame Strategy A edge alignment, `DebugView = 1` & `7` (`SampleDiff`), and `1×` APU EASU (`cbr_reconstruct_1x.spv`).
  5. `cbr_shader_mapping` & `audit_verify.py` — Mathematical verification across `55,296` coordinate combinations, Strategy A `-0.5 * dir` viewport transform (`0.0 px` error), Strategy B `196` points, `272` shifted `velCoord` cases, exact-format copy rules, 4K VRAM (`248,832,000` B), and GLSL/HLSL/C++ source consistency across all `5` shaders.
* **Compiler & Cross-Platform Verification:** Verified via `10` glslang shader builds (`8` SPIR-V incl. `_fp16.spv` + `2` HLSL front-end), MinGW `g++ -std=c++20 -Wall -Wextra -Wpedantic -Wshadow -Werror` across all `13` `.cpp` files, Windows SDK `dxc.exe` (`10.0.26100.0`) SM 6.0 DXIL compilation, and MSVC Release `/sdl /guard:cf` (`rdr2-cbr.asi` `847,360` B). See [`docs/TESTING_AND_CI_GUIDE.md`](docs/TESTING_AND_CI_GUIDE.md).

### 8.2 In-Engine Verification & Critical Defect (C-01) Guardrails
* **`quarterDepth` Format & Barrier Aspect Alignment:** `res.quarterDepth` in `RenderTargetManager::CreateVulkanResources` supports RDR2's `D32_SFLOAT` / `D32_SFLOAT_S8_UINT` (`124, 126, 129, 130`). `VkImageView`s and `vkCmdCopyImage` isolate `VK_IMAGE_ASPECT_DEPTH_BIT` (`0x2`), while `GetBarrierDepthAspect` passes `DEPTH_BIT | STENCIL_BIT` (`0x6`) on `D24_S8` / `D32_S8` barriers per `VUID-VkImageMemoryBarrier-image-03320`. When `VK_IMAGE_USAGE_SAMPLED_BIT` is exposed, Zero-Copy binds cached `VkImageView`s directly without copying into scratch targets.
* **Execution Copy Gating:** `CBREngine::OnScenePassEnd` and `ReconstructionPass::BlitToImage` are strictly gated on `if (copiedColor && copiedDepth)`.
  - When in-game MSAA is set to 2× in RDR2 graphics settings, `colorMeta.samples == 2u` and `depthMeta.samples == 2u`, allowing both `vkCmdCopyImage` calls to succeed and passing execution to the compute pass.
  - If in-game MSAA is Off (1×), the copy gates fail open, bypassing reconstruction and blitting, leaving native rendering completely intact without visual corruption or black screens.

### 8.3 RenderDoc Frame Capture Audit Protocol
When validating captured frames from RDR2 Story Mode via RenderDoc at the main geometry pass boundary (`vkCmdEndRenderPass`, $\ge 250$ draw calls):
1. **Step 1 (Copy-In Verification):**
   - Inspect the three `vkCmdCopyImage` invocations immediately following `vkCmdEndRenderPass`.
   - Confirm that `res.quarterColor` (1920×1080 2× MSAA HDR), `res.quarterDepth` (1920×1080 `D32_SFLOAT`), and `res.velocity` (1920×1080 `RG16_SFLOAT`) contain valid scene data.
2. **Step 2 (Ping-Pong Compute Dispatch Verification):**
   - Inspect `vkCmdDispatch(240, 135, 1)`.
   - Confirm that Set 0 writes to `historyColor[1]` / `historyDepth[1]` on even frames ($N \pmod 2 = 0$).
   - Confirm that Set 1 writes to `historyColor[0]` / `historyDepth[0]` on odd frames ($N \pmod 2 = 1$).
   - Verify that history layouts transition smoothly between `SHADER_READ_ONLY_OPTIMAL` and `GENERAL`.
3. **Step 3 (Blit-Out Verification):**
   - Inspect `vkCmdBlitImage` copying `historyColor[justWrittenIdx]` into the game's offscreen scene color target (`COLOR_ATTACHMENT_OPTIMAL`).
   - Confirm that subsequent full-resolution post-processing, TAA, depth of field, and 4K UI rendering passes operate seamlessly on the reconstructed 4K buffer.

### 8.4 Milestone Progress & What Was Improved
Since the initial prototype release, the CBR pipeline has undergone extensive architectural hardening:
* **Eliminated History Desynchronization (C-02 Resolved):** Proper binding of ping-pong storage descriptors closed the temporal feedback loop, preventing history freeze.
* **Eliminated Uninitialized Layout Crashes (C-03 Resolved):** All Vulkan images transition out of `UNDEFINED` on creation with history buffers explicitly cleared to zero.
* **Zero Jitter Drift (H-01 Resolved):** Projection matrix tracking ensures subpixel offsets are applied idempotently without cumulative distortion.
* **Discrete Multi-GPU Protection (M-01 Resolved):** Multi-device systems dynamically resolve physical device properties to consistently prioritize high-performance discrete GPUs over integrated chips.
* **Stale Matrix Protection (M-02 Resolved):** Cotangent sanity checks prevent uninitialized or non-perspective memory pointers from dropping jitter, seamlessly defaulting to viewport redirection.
* **Zero Hot-Path COM Overhead (M-03 Resolved):** Fast-path device caching skips redundant query interfaces on every command queue submission.
* **Hardened Security Boundaries (M-04 Resolved):** All external DLL dependencies are strictly constrained to `System32`, eliminating DLL search-order planting vectors.

## 9. Readme Accuracy Audit & Claim Reconciliation (Section 7)

| Claim in `readme.md` | Audit Verdict | Codebase Implementation Evidence & Status |
| :--- | :--- | :--- |
| *"Active MinHook detours across the Vulkan pipeline (15+ entry points)"* | **Fully Implemented; CI Verified** | `InstallVulkanHooks` creates all 15+ listed detours via MinHook on loader exports. M-11 resolved: partial failure does not report ACTIVE. Verified across 3-frame Lavapipe CI tests; live in-engine RenderDoc capture protocol scheduled per Section 6. |
| *"capturing rendered geometry into quarter-res 2× MSAA buffers"* | **Hardened via Transfer Gate** | `RenderTargetManager::ValidateImageTransfer(srcMeta, dstMeta, isBlit)` centralizes format compatibility, aspect mask, sample count (2× MSAA required), and transfer usage flags (`TRANSFER_SRC`/`DST`), failing open safely if in-game MSAA is Off (C-02 & H-07 resolved). |
| *"blitting the reconstructed output into the intermediate full-res scene color target without overwriting UI/HUD overlays"* | **Qualified via Geometry & Composite Gates** | Blit targets the tracked 1× offscreen target (never swapchain) in viewport-downscale mode, or runs `ExecuteNativeQuarter2xCbrComposite` (Zero-Copy Stage 1 + Stage 2 Guided Present) cleanly right before present. Viewport/scissor redirection is qualified by primary/secondary candidate geometry inspection (`rpCandidateGeometryPass && !colorIsSwapchain && !CBREngine::Get().HasDispatchedThisFrame()`) and `ShiftOnlyGeometryPasses`, preventing UI/HUD and single-target deferred quads from shifting (C-04 & secondary-CB resolved). |
| *"mutual-exclusive Strategy A / Strategy B sampling"* | **Hardened & Sign-Verified** | Mutual exclusivity enforced in `Hooked_vkCmdSetViewport`. Strategy A uses `-0.5f * shiftDir` (`0.0 px` error); Strategy B wires `VkPipelineSampleLocationsStateCreateInfoEXT` dynamic state `(0.75, 0.75)/(0.25, 0.25)` & `(0.25, 0.75)/(0.75, 0.25)` with stationary viewport (`shiftDir = 0`), falling back cleanly via `SetForceStrategyA(true)` when absent. |
| *"selective −1.0 MipLodBias on anisotropic mipmapped samplers"* | **True & Broadened to Trilinear Material Samplers** | `Hooked_vkCreateSampler` biases tiling (`REPEAT`/`MIRRORED_REPEAT`) mipmapped (`maxLod > 1.0`, anisotropic or trilinear) samplers while skipping shadow compare & `CLAMP_TO_EDGE` LUT/bloom chains. |
| *"verify 100% coordinate-mapping equivalence across 55,296 combinations"* | **True & Expanded** | Verified across `55,296` combinations comparing clamped C++, GLSL, and HLSL sample mappings, Strategy A `-0.5f * dir`, Strategy B `196` hardware points, `272` shifted `velCoord` cases, and C++ `TestCheckerboardGeometry` simulation. |
| *"DirectX 12 … implements DXGI swapchain + VMT detours, committed resources, descriptor heaps, root signature, compute PSO, and DispatchDX12 barrier submission"* | **Implemented, Capture-Gated Fail-Open** | MSVC VMT indices verified against SDK headers (incl. `ResizeBuffers1` 39, `ResourceBarrier` 26, `Close` 9, creation-capture slots). Runtime capture gate arms only after matching 2× MSAA color+depth are captured; FSR 2 temporal + zero-copy MSAA paths, state tracker, fence rings implemented; WARP debug-layer CI gate added; live in-game validation pending. See [`docs/DX12_IMPLEMENTATION.md`](docs/DX12_IMPLEMENTATION.md). |
| *"loader-lock-safe preloaded dbghelp.dll minidumps"* | **True & Loader-Lock-Safe** | Removed `CrashHandler::Install()` from `DllMain`; safely preloads `dbghelp.dll` via `LOAD_LIBRARY_SEARCH_SYSTEM32` on `CBREngine::Initialize()`, skips heap-corruption `0xC0000374` dumps, and uses pre-opened file handles. |
| *"CheckAntiCheatModules() so CBR remains inert outside offline Story Mode"* | **Two-Tier Defense** | Launch arguments checked at startup (`-rdo`, `-scOnlineOnly`, `-Multiplayer`) + periodic scan every 300 frames in `OnPostPresent` to disable CBR on late-loaded online modules (RSK-13). |
| *"HistoryWeight = 0.90 / SharpeningStrength = 0.0 default"* | **True (Reconciled in cbr.ini)** | Shipped `cbr.ini` lines 46 & 65 set `HistoryWeight = 0.90` and `SharpeningStrength = 0.0` (Item M-15 resolved), in 100% agreement with `CBRConfig` defaults. |
| *"headless Vulkan Lavapipe compute test (cbr_vulkan_headless) in CI"* | **True & Validation-Layer Gated** | Executes in CMake + GitHub Actions CI with `VK_LAYER_KHRONOS_validation` (`0` errors) across Frames 0..2, Stage 2, Zero-Copy, FP16 (`shaderFloat16`), Skybox, `+Inf/NaN` velocity, Odd-Frame Edge, and `1×` APU tests. |
| *"Total CBR VRAM Footprint: 237.30 MiB (248.83 MB at 4K)"* | **True (Optimized from 300.59 MiB)** | `RenderTargetManager::CalculateDimensions` eliminated auxiliary full-res output storage buffers (Item M-06), reducing active footprint from 300.59 MiB to 237.30 MiB (248.83 MB) at 4K and 59.33 MiB (62.21 MB) at 1080p. |
| *"docs/IN_GAME_TEST_REPORT_v1491.md — live test report"* | **Clarified as Phase 1 Baseline** | Clearly documented as the Phase 1 baseline load and VRAM test (dormant stubs, verifying host stability and memory allocation); active Phase 2 interception was developed subsequently and verified in CI. |
| *"Automated GitHub Actions release builds"* | **True & Green (`#48334582853`)** | Workflow (`.github/workflows/build.yml`) compiles 10 glslang targets + 2 Windows SDK `dxc.exe` SM 6.0 `.dxil` binaries, runs MinGW `-Werror`, CTest + Lavapipe validation, and packages `rdr2-cbr-release.zip` + `SHA256SUMS.txt`. |

---
*Report updated and validated for CODEBASE.md, Section 6 Verification Checklist, and Section 7 Readme Audit.*
