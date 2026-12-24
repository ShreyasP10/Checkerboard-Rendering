# Testing, Headless Vulkan + DX12 WARP Validation & CI Pipeline Guide

**Codebase Baseline:** Commit `04f37c2` (`CMakeLists.txt`, `.github/workflows/build.yml`, `tests/`, `scripts/audit_verify.py`)

This project uses a five-tier verification suite designed so host CPU logic, link-time hook arbitration, mathematical C++/GLSL/HLSL equivalence, SPIR-V/DXIL shader legality, live GPU compute execution under Khronos Vulkan Validation Layers, and live DX12 execution on Microsoft WARP under the D3D12 debug layer can all be verified automatically in headless CI without needing a local RDR2 install.

---

## 1. Automated Verification Tiers

| Tier | Target / Script | Tooling | What It Verifies |
|---|---|---|---|
| **Tier 1: Portable Unit Tests** | `cbr_tests` ([`tests/test_core.cpp`](../tests/test_core.cpp)) | CTest (`cbr_core`) | Config security/clamping, async logger buffering/truncation, Strategy A `-0.5f * shiftDir` & Strategy B geometry, depth conventions, `160`-byte UBO & `80`-byte push constants, VRAM math, transfer validation, pattern scanner, crash handler |
| **Tier 2: Engine Lifecycle Tests** | `cbr_engine_tests` ([`tests/test_engine.cpp`](../tests/test_engine.cpp)) | CTest (`cbr_engine`, `cbr_engine_auto`, `cbr_engine_dx12`) | Hook install retry loops, `TryClaimFrameDispatch` once-per-frame guard, swapchain parity isolation, `OnPostPresent` idle duration reset, `DebugView` return-to-normal reset, bypassed hotkey polling, online CLI safety checks |
| **Tier 3: Headless GPU Compute Tests** | `cbr_vulkan_headless` ([`tests/test_vulkan_headless.cpp`](../tests/test_vulkan_headless.cpp)) | CTest (`cbr_vulkan_headless`) on Mesa Lavapipe + `VK_LAYER_KHRONOS_validation` | Multi-frame 2× MSAA ping-pong, Stage-2 Guided Present, odd-frame shifted vertical edge alignment, skybox disocclusion, `+Inf`/`NaN` velocity sanitization, `DebugView = 1` & `7`, Zero-Copy (`no TRANSFER_SRC_BIT`), 1× APU EASU, and live `shaderFloat16` FP16 pipeline |
| **Tier 3b: Headless DX12 Compute Tests** | `cbr_dx12_warp` ([`tests/test_dx12_pipeline.cpp`](../tests/test_dx12_pipeline.cpp)) | Windows-only CTest on Microsoft WARP + D3D12 debug layer (`ID3D12InfoQueue`, 0 ERROR/CORRUPTION required) | Typeless depth SRV creation + barrier round-trips, `cbr_temporal_1x` 5-frame moving-edge convergence with reactive masks + timestamp queries, `cbr_reconstruct` `Texture2DMS` parity 0/1 mask checks + `DebugView = 7` smoke, swapchain `ResizeBuffers`/`ResizeBuffers1` teardown |
| **Tier 4: Mathematical & Cross-Compiler Gates** | [`tests/check_shader_mapping.py`](../tests/check_shader_mapping.py), [`scripts/audit_verify.py`](../scripts/audit_verify.py), MinGW, `glslangValidator`, `dxc` | Python 3, `glslang-tools`, `g++-mingw-w64`, Windows SDK `dxc.exe`, MSVC | `55,296` C++/GLSL/HLSL coordinate combinations, Strategy A sign proof (`0.0 px` error), Strategy B `196` points, `272` `velCoord` cases, source sync across 5 shaders + headers, `248,832,000` B 4K VRAM proof, 10 shader targets, zero MinGW `-Werror` warnings |

---

## 2. Detailed Test Cases, Inputs & Expected Outputs

### 2.1 `tests/test_core.cpp` (`cbr_core`)
- **`TestConfigHardening` / `TestConfigClampWarnings` / `TestConfigMissingFileAndRoundTrip`:**
  - *Inputs:* Oversized lines (`> 64 KiB` / `> 500` lines), trailing garbage (`TargetWidth = 3840foo`), negative integers, `NaN`/`Inf` floats, CRLF log injection strings, out-of-range `DebugView`, `ScopeSampleRateShading`, `ShiftOnlyGeometryPasses`, `VelocityScaleX`/`Y`.
  - *Expected Outputs:* Malformed lines rejected without crashing, `DebugView` clamped to `0..7`, `VelocityScaleX/Y` preserved, missing-file fallback leaves clean defaults, save/load round-trip matches bit-for-bit.
- **`TestLoggerBufferingAndLevel` / `TestLoggerFlushAndTruncation`:**
  - *Inputs:* Early log messages emitted pre-`Initialize`, >1024-char lines, level filtering (`Warning` suppresses `Info`).
  - *Expected Outputs:* Pre-init lines buffered and flushed cleanly; over-long messages truncated safely to `kMaxLogLineChars` (`1024`).
- **`TestJitter` & `TestCheckerboardGeometry`:**
  - *Inputs:* Strategy A (`shiftDir = +1` and `-1`), Strategy B fallback (`SetForceStrategyA(true)`), `JitterManager::Update(1)` after `StrategyB` fallback, and simulated viewport transform `px = 2.0 * (qx + kStandardSample2x[s].x - vpShiftX)` over full `64×36` (and edge cases).
  - *Expected Outputs:* `0` coverage errors across all interior pixels for `dir = +1` and `-1`; `Update(1)` keeps non-zero X jitter under `IsForcingStrategyA()`; `SetProjectionJitter` writes identical values to `ApplyJitterToProjection` without mutating source matrix (`TestProjectionJitterSign`).
- **`TestDepthConvention` & `TestPushConstantBuilder` & `TestPushConstantLayout`:**
  - *Inputs:* Standard (`0` near/`1` far) and Reversed-Z (`1` near/`0` far, `far = 0.0` infinite), `ResetHistory()` called prior to odd Frame `7`, `BuildCameraUniforms(true)` called twice.
  - *Expected Outputs:* Finite linear depth matching metric formulas (`NaN`/`Inf` inputs produce `NaN`); `pc.frameIndex == 7` preserved on reset (odd parity intact); first `BuildCameraUniforms(true)` sets `reservedPad & 16u != 0`, second call clears bit `4`; `sizeof(ReconstructionPushConstants) == 80` and `sizeof(CBRCameraUniforms) == 160` compile-time `static_assert`s pass.
- **`TestDx12Support` (DX12 portable helpers):**
  - *Inputs:* DXGI format constants, typeless depth formats (`R32G8X24`/`R32`/`R24G8`), FFX surface formats, `Dx12ResourceStateTracker` (create/whole/subresource/split-barrier/erase), `RenderTargetManager` DX12 tracker + metadata + captured-attachment forwarding, timestamp-delta math.
  - *Expected Outputs:* `R32G8X24_TYPELESS -> R32_FLOAT_X8X24_TYPELESS`, `R32_TYPELESS -> R32_FLOAT` SRV mappings; `BEGIN_ONLY` leaves tracked state unchanged with a pending entry applied by `END_ONLY`; `ALL_SUBRESOURCES` barriers clear per-subresource entries; MSAA-candidate predicate accepts full/quarter 2× and rejects 1×/4×.
- **`TestRenderTargets`:**
  - *Inputs:* 4K (`3840×2160` 2× MSAA), 1080p (`1920×1080` 2×/1×), `IsVulkanDepthFormat` (`124..130` incl. stencil-only `127`), `GetBarrierDepthAspect` (`129`, `130` vs `126`), `ValidateImageTransfer` (copy vs blit, `src < dst` dimensions, format mismatches), `CanResolveToVelocity` (`83` with 2×/4× samples).
  - *Expected Outputs:* `248,832,000` B (`237.30 MiB`) at 4K; `IsVulkanDepthFormat(127) == false`; `GetBarrierDepthAspect(129/130) == 6u` (`DEPTH | STENCIL`) and `126 -> 2u`; `ValidateImageTransfer(..., isBlit=true)` rejects smaller source extents.
- **`TestPatternScanner` & `TestCrashHandler`:**
  - *Inputs:* Wildcard AOB byte arrays (AVX2 & scalar lengths) + RIP-relative extraction + crash handler log path checks.
  - *Expected Outputs:* Exact pattern offsets found without OOB reads.

### 2.2 `tests/test_engine.cpp` (`cbr_engine`, `cbr_engine_auto` & `cbr_engine_dx12`)
- Uses link-time fake `HookManager` installers so deterministic lifecycle transitions execute without Windows UI/drivers (`PreferredApi = Vulkan` and `auto` mode via `argv[1] = "auto"`).
- **Verified Behaviors:**
  1. **Retry & Idempotent Hook Install:** `TryInstallHooks()` retries `3` failed attempts cleanly and succeeds on #4; subsequent calls never re-invoke `InstallVulkanHooks()`.
  2. **Once-Per-Frame Dispatch Guard (`TryClaimFrameDispatch`):** Succeeds at most once per frame; failed/null dispatches (`OnScenePassEnd(nullptr)`) claim the frame guard without swapping history buffers.
  3. **Swapchain Parity Isolation & Recreation:** Secondary swapchain presents never advance `m_frameIndex`; `OnSwapchainRecreated` resets parity, history index, and rounds odd swapchain extents up (`1921×1081 -> 1922×1082`) while ignoring `(0,0)`, `(5,5)`, `(100000,100000)`.
  4. **Idle-Frame Duration Reset:** `OnPostPresent` clears `GetLastReconstructionDurationMs()`, `GetLastStage1DurationMs()`, and `GetLastStage2DurationMs()` to `0.0f` when no scene pass dispatched during that frame.
  5. **`DebugView` Flush & Bypassed Hotkey Polling:** `UIOverlay::SetDebugView(DebugViewMode::Normal)` triggers `ConsumeForceHistoryReset() == true`; `OnPrePresent` continues polling hotkeys cleanly while `SetEnabled(false)` skips rendering.
  6. **Candidate Pass Arbitration & CLI Safety Gate:** `MarkCandidatePassActive` / `ConsumeCandidatePassActive` enforces single-command-buffer ownership; `-rdo`, `-scOnlineOnly`, `-multiplayer` flags return `HasDisallowedCommandLineArgs == true`.
  7. **HUD Control Setters & Telemetry Labels:** Validates `STANDBY`, `ACTIVE (Checkerboard 2x MSAA)`, `ACTIVE (1x Spatial EASU+RCAS; No CBR)`, `BYPASS`, and all `DebugView` labels (`0..8`).
  8. **DX12 Mode (`argv[1] = "dx12"`):** `PreferredApi = D3D12` resolves to `GraphicsApi::D3D12`, installs hooks exactly once via the fake DX12 installer (never touching Vulkan), and populates HUD metrics with `apiName = "DX12"` / `activeMode = "2X MSAA CBR"` / `FP16:` / `ZC:` telemetry fields.

### 2.3 `tests/test_vulkan_headless.cpp` (`cbr_vulkan_headless`)
Runs a real `64×32` Vulkan compute workload against Mesa Lavapipe (or host ICD) with **`VK_LAYER_KHRONOS_validation`** auto-enabled when present and a **`VK_EXT_debug_utils` messenger** that fails the test on any `ERROR`-severity `VUID`:

| Subtest | Pipeline & Input Setup | Expected Verification Output |
|---|---|---|
| **Frames 0..2 Ping-Pong Reconstruction** | 2× MSAA `quarterColor` + `quarterDepth`, `cbr_reconstruct.spv` | All `2048/2048` pixels finite & non-zero; `1152/1152` interior matches across Frames 0, 1, 2; `0` validation errors. |
| **Skybox & Reversed-Z Disocclusion (`DebugView = 2`)** | Frame 0 depth `0.5` (foreground); Frame 1 skybox band depth `0.0` (`Reversed-Z`), static terrain `0.5` | Exact green foreground (`28/28`) & red disoccluded skybox band (`28/28`) in `DebugView = 2`. |
| **`+Inf` / `NaN` Velocity Sanitization** | Velocity buffer populated with IEEE `+Inf` / `NaN` | Pre-clamp finiteness guard forces disocclusion (`2048/2048` clean red in `DebugView = 2`), `0` `NaN`/`Inf` leaked to output. |
| **Odd-Frame Strategy A Vertical Edge Alignment** | Crisp step edge (`0.1 -> 0.9` in linear color) rendered at quarter resolution with `vpShiftX = -0.5` on Frame 1 | Monotonic crisp transition `x=28 (0.0999756) -> x=31 (0.0999756) -> x=33 (0.899902) -> x=36 (0.899902)` with no 2-pixel doubling. |
| **`DebugView = 1` & `7` (`SampleDiff`)** | Checkerboard Mask & uniform-sample 2× MSAA (`s0 == s1`) through Stage 1 + Stage 2 passthrough | Mode `1`: exact `1024/1024` white & `1024/1024` dark parity across Stage 1 & Stage 2; Mode `7`: `2048/2048` clean dark-blue baseline `(0, 0, 0.08)`. |
| **Zero-Copy Stage-1 Direct View Binding** | Creates game `VkImage`s **without `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` (`0x1`)** + sharp edge + graded guide; runs `ExecuteNativeQuarter2xCbrComposite(..., allowZeroCopy = true)` | `0` validation errors (proves `CopyImageRegion` was truly bypassed); `2048/2048` finite output; interleaved `evenEdgeChroma` & `oddEdgeNeutral` edge contrast preserved through Stage 2. |
| **1× APU (`cbr_reconstruct_1x.spv`) + Stage-2 (`cbr_guided_present.spv`)** | `MsaaSamples = 1`, `cbr_reconstruct_1x.spv` + standalone Stage 2 Guided Present (`hasGuide`) | `2048/2048` finite valid output readback on both passes. |
| **Explicit FP16 SPIR-V Device Validation** | Probes `VK_KHR_shader_float16_int8` / `shaderFloat16`; when advertised (e.g., Lavapipe in CI), creates device with `shaderFloat16 = 1`, loads `_fp16.spv`, dispatches Stage 1 + Stage 2 | Clean pipeline creation & GPU execution with `0` validation errors (`0`-warning skip message printed if host ICD omits `shaderFloat16`). |

### 2.3b `tests/test_dx12_pipeline.cpp` (`cbr_dx12_warp`, Windows/WARP)

Runs real WARP compute dispatches with the **D3D12 debug layer enabled before device creation** and fails on ANY `ID3D12InfoQueue` message of severity `ERROR` or `CORRUPTION` (0 required at every stage):

| Subtest | Pipeline & Input Setup | Expected Verification Output |
|---|---|---|
| **Typeless Depth SRV + Barriers** | `R32G8X24_TYPELESS` → SRV `R32_FLOAT_X8X24_TYPELESS`, `R32_TYPELESS` → SRV `R32_FLOAT`, UAV barrier round-trip (`SRV → UAV → COPY_SOURCE → SRV`) | Clean SRV/UAV creation, fence-completed transitions, `0` validation errors |
| **`cbr_temporal_1x` Convergence** | 5 frames of a moving vertical edge at render res + Reversed-Z depth + UV velocity + left-half reactive mask, `cbr_temporal_1x.dxil` (SM 6.0) | Frame-4 readback finite everywhere, dark/bright edge sides preserved, timestamp pair monotonic with `GetTimestampFrequency > 0`, `0` validation errors |
| **`cbr_reconstruct` 2× MSAA** | `Texture2DMS` color/depth (2 samples, resolved from 1× staging), `DebugView = 1` parity 0/1, `DebugView = 7` smoke | Checkerboard mask exact (`(0,0)=1`, `(1,0)=0.05` at parity 0, inverted at parity 1); sample-diff near zero for identical samples |
| **Swapchain Resize** | Hidden-window flip-discard swapchain, `ResizeBuffers` + `ResizeBuffers1` (skip-guarded when no window can be created) | Successful resize + teardown, `0` validation errors |

### 2.4 Python Mathematical & Audit Scripts
- **`python3 tests/check_shader_mapping.py` (`cbr_shader_mapping`):**
  - `test_mapping_equivalence`: `55,296` coordinates (`3 shift_dirs × 2 parities × 96 x × 96 y`, checking left/right clamped edge pixels).
  - `test_strategy_a_viewport_sign`: Confirms `u_target = 2.0 * (qx + sx - (-0.5 * dir))` produces `0.0 px` error for both `dir = +1` and `dir = -1`.
  - `test_strategy_b_hardware_mapping`: `196` points (`2 × 7 × 7 × 2`) verify Strategy B sample centers.
  - `test_two_frame_coverage`: 100% non-overlapping 4-quadrant coverage over `2×2` interior blocks.
  - `test_velocity_coord_mapping`: `272` quarter-res `MapPixelToSample(motionCoord, frameParity).quarter` shift/clamp checks across 5 resolutions.
  - `test_ring_buffer_and_depth_invariants`: `kMaxInFlightFrames = 4u`, `kUboSlotStride = 256u`, Reversed-Z sky depth clamping.
  - `test_source_code_consistency`: Regex checks across all 5 GLSL/HLSL shaders and `checkerboard_mapping.h`.
- **`python3 scripts/audit_verify.py`:**
  - Independent verification of 2-frame quadrant coverage, Strategy A+B cancellation proof (`50%` 2× / `50%` 0× overlap), `ValidateImageTransfer` exact-format copy & depth-blit matrix (including `(130, 126)` rejection), 4K VRAM total (`248,832,000` B = `237.30 MiB`), and test count arithmetic.

---

## 3. GitHub Actions CI Workflow (`.github/workflows/build.yml`)

Three jobs gate every release on `push` (`main`, `master`, `feature/**`, `v*`), `pull_request`, and manual `workflow_dispatch`:

1. **`tests-and-shaders` (`ubuntu-latest`):**
   - Installs `cmake`, `g++`, `glslang-tools`, `libvulkan1`, `mesa-vulkan-drivers`, and `vulkan-validationlayers`.
   - Compiles all `8` SPIR-V targets + `5` HLSL->SPIR-V front-end checks (`VK_LOADER_DEBUG=error`), runs `ctest --output-on-failure -V` (**6/6** including `cbr_engine_dx12`), executes `check_shader_mapping.py` + `audit_verify.py`, and uploads the `compiled-spirv` artifact.
2. **`windows-syntax-check` (`ubuntu-latest`):**
   - Runs `x86_64-w64-mingw32-g++ -std=c++20 -fsyntax-only -Wall -Wextra -Wpedantic -Wshadow -Werror -Wno-error=cast-function-type` across all `.cpp` files in `src/` (`14` at `04f37c2`, including `hooks_fsr2.cpp`).
3. **`windows-release` (`windows-latest`, `needs: [tests-and-shaders, windows-syntax-check]`):**
   - Downloads `compiled-spirv` into `shaders/`.
   - Locates Windows SDK `dxc.exe` (`C:\Program Files (x86)\Windows Kits\10\bin\*\x64\dxc.exe`) and compiles the eight-variant DXIL matrix (`cbr_reconstruct{,_1x}{,_fp16}.dxil` SM `cs_6_0`/`cs_6_2 -enable-16bit-types`, `cbr_temporal_1x{,_nolds}{,_fp16}.dxil` from `shaders/cbr_temporal_1x.hlsl`).
   - Builds (`-DCBR_BUILD_TESTS=ON`) and runs `cbr_dx12_warp.exe` on Microsoft WARP with the D3D12 debug layer: any `ERROR`/`CORRUPTION` validation message fails the job (0 required).
   - Configures & builds MSVC Release x64 with static CRT (`MultiThreaded`), `/W4 /O2 /GL /GS /sdl /guard:cf /DYNAMICBASE /NXCOMPAT /CETCOMPAT:NO /LTCG`.
   - Packages `rdr2-cbr-release.zip` (`rdr2-cbr.asi`, `cbr.ini`, `shaders/`, `README_INSTALL.txt`), computes `SHA256SUMS.txt`, and publishes GitHub Releases on `v*` tags.

**Latest Verified CI Run (`438657a` — Run `#48334582853`):**
- `tests-and-shaders` (`1m 29s`): **PASS** (`5/5` CTest targets, `cbr_vulkan_headless` in `9.97 s` with `0` validation errors on Lavapipe + `shaderFloat16` enabled; `cbr_shader_mapping` in `0.17 s`; `audit_verify.py` exit `0`).
- `windows-syntax-check` (`48s`): **PASS** (`0` warnings / errors across all `13` source files present at that commit).
- `windows-release` (`1m 3s`): **PASS** (`rdr2-cbr.asi` `847,360` bytes, `SHA256SUMS.txt` generated, artifacts uploaded).

**`04f37c2` Fix Pass (pending CI):** `check_shader_mapping.py` (`55,296` combinations) and `audit_verify.py` pass locally; the `src/` compile and headless CTest (`14` `.cpp` files, recalibrated velocity/chroma assertions) await the next CI run.

**DX12 Backend Pass (pending `windows-latest` CI):** Linux host gate is **6/6 CTest** (`cbr_engine_dx12` added, zero Vulkan regressions), glslang HLSL front-end clean for all 5 define combinations, and Windows-target syntax clean for all `src/*.cpp` (Zig `x86_64-windows-gnu`); DXC DXIL compilation of the six-variant matrix and `cbr_dx12_warp` execution (0 `ID3D12InfoQueue` errors) run in the `windows-release` job. See [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md).
