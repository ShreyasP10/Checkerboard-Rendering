# RDR2 CBR Mod: Detailed Improvements & Roadmap

Companion to `REVIEW.md`. Part 1 lists what was implemented and verified in this pass. Parts 2 to 6 are prioritized suggestions with enough detail to act on. Code in Parts 2 to 6 is **illustrative sketches, not tested**.

---

## Part 1: Implemented and verified in this pass

| Area | Change | Verified by |
|---|---|---|
| Shaders | `cbr_reconstruct.{comp,hlsl}` now **write a full-res history-depth target** (`u_OutputDepth` / `g_OutputDepth`). Before, nothing produced the depth that the disocclusion test reads. | glslang (GLSL + HLSL front-end) |
| Shaders | History depth is read with an exact `texelFetch` (GLSL), so a linear sampler can no longer blend depth across edges | glslang |
| Shaders | `ColorSpace` (YCoCg/RGB) and `EnableSpatialFallback` now actually control the shader (push constants / cbuffer) | glslang |
| C++ | Push-constant struct is `static_assert`ed to 80 bytes so C++ and shader layouts cannot silently drift | compile |
| Config | `PreferredApi = Auto` is parsed and resolved from the loaded runtime (`vulkan-1.dll` / `d3d12.dll`) | compile, MinGW |
| Config | `JitterPattern = Halton` now warns and falls back instead of silently doing nothing | unit test |
| Jitter | `JitterScale` is parsed/clamped to `[0.1, 4.0]` but **ignored** for 2× checkerboard geometry (`config.cpp` warns when `!= 1.0`); coverage is fixed at one target pixel | unit test + warning path |
| Engine | **Frame-parity drift fixed:** only presents from the main output advance the frame counter; other swapchains (overlays, loading screens) are ignored | compile; logic review |
| Engine | `OnSwapchainRecreated()` resets parity and history; wired into the Vulkan swapchain hook | compile |
| Tests | New `tests/test_core.cpp` (config hardening, logger buffering and level, jitter, Apply/Remove inverse, VRAM = 268.95 MB, push-constant size). `-DCBR_BUILD_TESTS=ON` | passes in Release and Debug; **fails when code is deliberately broken**; clean under ASan + UBSan and `-Wall -Wextra -Wpedantic -Wshadow -Wconversion` |
| CI | `.github/workflows/build.yml`: unit tests, shader validation, MSVC Release build, SHA-256 file | **CI verified (runs passed 100%)** |
| Docs | README, architecture specs, and `CODEBASE.md` synchronized (`93` tracked files) | extraction & mapping check |
| Vulkan Hooks | **Phase 2.1 - 2.4 Detours:** MinHook detours on `vkQueuePresentKHR`, `vkCreateSwapchainKHR`, `vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdBeginRenderPass`, `vkCmdEndRenderPass`, `vkCmdSetSampleLocationsEXT` | In-game tested & CI verified |
| Mid-Frame Pass | **Phase 2.4 Mid-Frame Execution:** Intercepted `vkCmdEndRenderPass` to trigger compute reconstruction before post-processing and UI compositing | Architecture & CI verified |
| Resolution | **Phase 2.4 Dynamic Redirection:** Viewport/scissor downscaled from 4K to 1080p 2× MSAA while keeping UI/HUD at native 4K | Code review & CI verified |
| Sampling | **Phase 2.5 Sampling Strategy:** Implemented `SamplingStrategy::StrategyA` (viewport shift) vs `StrategyB` (`VK_EXT_sample_locations`) with strict mutual exclusivity | Unit test & CI verified |
| Camera Scanner | **Phase 2.5 AOB Scanner:** Pattern scanner (`pattern_scanner.cpp`) with IDA wildcard signatures, RIP-relative resolution, and SEH bounds checking | Unit test & CI verified |
| Descriptors & Sync | **Phase 2.6 Descriptors & Barriers:** 8-descriptor layout allocation (bindings 0–6 images/storage, binding 7 camera UBO) via internal `VkDescriptorPool` and execution sync via `vkCmdPipelineBarrier` | CI build verified |
| Quad Compute Shader | **Phase 2.7 Quad Reconstruction (`cbr_reconstruct_quad.comp`):** 1 Quad (2×2 = 4 pixels) per thread, 8×8×1 workgroup (256 pixels/group) optimizing texture cache hit rates; Wave64 / dual Wave32 alignment | Validated via `check_shader_mapping.py` + glslang |
| Shaders (Ghosting Fix) | **Phase 2.8 Unconditional Variance Clipping & History Blend:** Removed `&& isMoving` gate that caused static geometry ghosting and TAA checkerboard shimmer | In-engine visual stability + shader tests |
| Shaders (Debug Modes) | **Phase 2.9 Complete Debug Modes (0–5):** Implemented all 6 visualization modes (Normal, Mask, Disocclusion, Motion, Raw, Spatial Baseline) across GLSL, Quad GLSL, and HLSL | CI & test suite verified |
| Limits Centralization | **`include/cbr/limits.h`:** Unified all dimension, configuration, buffer, and variance clipping constants (`kVarianceClipGamma = 1.25f`, `kMinSwapchainExtent = 320`, `kMaxSwapchainExtent = 16384`) | Unit tests (`test_core.cpp`) |
| Depth & Reversed-Z | **`depth_convention.h`:** Linearized depth disocclusion testing (`LinearizeDepth()`, `RelativeDepthDelta()`, `SanitizeDepthRange()`) supporting Reversed-Z with infinite far plane | Unit tests & shader parity tests |
| Comprehensive Audit | **19-Finding Reliability & Thread-Safety Resolution (Commit `80382d5`):** Fixed uninitialized quad depth, active fallback `(0,0)` read, Vulkan ABI `imageExtent` offset assert + `sType` validation, `RenderTargetManager` memory visibility race, `JitterManager` lock-order inversion deadlock, render-thread per-message disk I/O stall, and NaN depth history poisoning | 36,864 coordinate tests + static analysis + clean build |
| Advanced Reconstruction | **Decima / DLSS 2.0 Architectural Enhancements (Branch `feature/cbr-advanced-reconstruction`):**<br>• **Upgrade A (Karis Inverse-Luma Weighting):** Inverse-luma weighted neighborhood statistics ($w_i = \frac{1}{1 + \text{luma}}$) in Step 4 variance clipping, preventing specular highlights ($L > 10.0$) on wet jackets/rocks from exploding the standard deviation bounding box.<br>• **Upgrade B (Decima Gradient Spatial Fallback):** Directional gradient weighting across opposite cardinal pairs (Left/Right vs Up/Down) in Step 5 spatial fallback, resolving along geometric contours to eliminate diagonal wire/seam stair-stepping.<br>• **Upgrade C (Alpha-to-Coverage Hair & Moss Disocclusion Fix):** Dual-metric linear depth delta testing ($\min(\Delta_{\text{avg}}, \Delta_{\text{closest}})$) for inactive pixels, preventing dithered alpha hair cards, beards, and foliage from falsely disoccluding against sky backgrounds.<br>• **Upgrade D (Fused 5-Tap RCAS Contrast Sharpening):** Fused 5-tap RCAS filter restoring crisp small text and saddle gear decals without extra texture passes. | Verified via glslang, HLSL front-end, 55,296 coordinate tests & CI |
| Two-Stage Guided Present & Scoping | **Stage 2 Split, Quality Redesign & Pipeline Scoping (`beb8fe5`..`0e31e10`):**<br>• Split `RunGuidedTonemapPresent()` into standalone [`shaders/cbr_guided_present.comp`](../shaders/cbr_guided_present.comp) with seam-free `18×18` RCAS shared tile (`s_rcasTile[324]`), bandwidth-matched HDR-to-SDR luminance ratio fusion, `DebugView 1..6` passthrough, and **`DebugView = 7` (`SampleDiff`)**.<br>• Added `kEnableICtCp` specialization dead-stripping, secondary CB hooks (`vkBeginCommandBuffer`/`vkCmdExecuteCommands`), broad sampler LOD bias, `S1`+`S2` `VkQueryPool` GPU timestamps, `<msaa value="0/1/2/3"/>` diagnostics, `VK_F9` `DebugView` cycler (`0..7`), `ScopeSampleRateShading`, and `ShiftOnlyGeometryPasses`. | Verified live (`e9b54bc` RDR2 log: 0 warnings) & CI |
| GRAVITAS P0/P1 Resolution & Validation Gate | **Correctness, Spec Legality & CI Coverage (`dd6206b`..`1d6fff8`):**<br>• Fixed Strategy A **`-0.5f * shiftDir`** sign (`-2.0 px` bug), moved history reset to `reservedPad` bit `16u` (preserving odd parity), fixed Reversed-Z skybox `currIsSky != prevIsSky` & pre-NaN velocity clamp, added `D24S8`/`D32S8` `0x6` barrier aspect, decoupled Stage-2 1× bindings & `\| 8u`, ring-buffered 4-slot UBOs, aligned secondary CB geometry matching, removed `DllMain` loader-lock hazard, and skipped unused DX12 VRAM.<br>• Enabled `vulkan-validationlayers` on Lavapipe (`cbr_vulkan_headless`), Windows SDK `dxc.exe` SM 6.0 DXIL compilation, and expanded `test_core` / `test_engine` / `audit_verify.py` / `check_shader_mapping.py`. | See [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md); `0` VUID errors in CI |
| DirectX 12 Backend (Phases 1–5) | **Complete DX12 backend, fail-open at every layer:**<br>• Hooks: `ResizeBuffers1[39]`, `ResourceBarrier[26]` tracking, `Close[9]` trigger, device creation capture (`27/29/20/21`), observation-only `CreateGraphicsPipelineState[10]`, `IUnknown::Release[2]` lifetime cleanup; DIRECT-only device capture; internal fence + bounded resize drain.<br>• Paths: FSR 2 pre-tonemap temporal with reactive/transparency dampening (`CBR_FSR2_TEMPORAL`, typeless-depth SRV mapping, dummy masks) and zero-copy `Texture2DMS` 2× MSAA reconstruction (MSAA-velocity resolve, history copy-back); 3-frame CBV/scratch/timestamp rings; SM 6.0/SM 6.2 DXIL selection via `Native16BitShaderOpsSupported`.<br>• Gates: `TestDx12Support` portable tests, `cbr_engine_dx12` mode, `cbr_dx12_warp` WARP suite (0 debug-layer errors) in `windows-latest` CI; Linux suite 6/6 with zero Vulkan regressions. | See [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md); live in-game DX12 validation pending |
| Zero-Copy, Explicit FP16 & Chroma Stage 2 | **Phase-2 Efficiency & 1080p Quality Upgrades (`a231f34`..`438657a`):**<br>• Aligned `velCoord = MapPixelToSample(motionCoord, frameParity).quarter` + runtime `VelocityScaleX`/`Y` (`160`-byte `CBRCameraUniforms`).<br>• Added Zero-Copy Stage-1 `VkImageView` cache (`GetOrCreateCachedVulkanImageView`, `Hooked_vkDestroyImage` purge) when `SAMPLED_BIT` is present.<br>• Added `#ifdef CBR_USE_FP16` (`_fp16.spv`, `--target-env vulkan1.1`) + `Hooked_vkCreateDevice` `shaderFloat16` probe.<br>• Preserved bounded Stage-1 `chromaDelta` + `addContrast` with single-barrier Mode-0 fast path in `cbr_guided_present.comp`. | CI Run `#48334582853` (`5/5` CTest, Lavapipe Zero-Copy + FP16, MinGW, MSVC Release + DXIL) |

---

> [!NOTE]
> **Historical Backlog (superseded):** Parts 2–6 below are early architectural notes written before the Vulkan hooks existed. They are retained for design traceability only; current status lives in Part 1, [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md), and [`README.md`](README.md).

## Part 2: P0, required before the mod can do anything in-game

### 2.1 Reconstruction cannot happen at Present time

This is the most important architectural point. The `OnPrePresent` hook runs when the frame is **already finished**: post-processing and UI are already applied. The reconstruction pass needs the **quarter-res 2×MSAA scene color/depth before tonemapping and UI**. Hooking Present is therefore suitable only for (a) frame counting, (b) overlay drawing and (c) swapchain-lifetime events.

Required instead:

1. Find the pass boundary mid-frame. Options: intercept render-target binding (`OMSetRenderTargets` / `vkCmdBeginRenderPass` / `vkCmdBeginRendering`), identify the scene HDR target by size, format and sample count (`RenderTargetManager::IsTargetInterceptCandidate` is the seed of this), and insert the compute pass at the end of that pass.
2. Alternatively research the engine's existing checkerboard path (`PostFX::g_CheckerBoardEnable`, referenced in CONTRIBUTING). Enabling or redirecting an existing engine path is far more robust than rebuilding the pass externally. This needs reverse-engineering, and no claim about its behavior is made here.

### 2.2 Real hooks (replace the honest stubs)

**Vulkan.** Hooking the *exported* `vkQueuePresentKHR` in `vulkan-1.dll` is not enough: games usually call device-level functions fetched through `vkGetDeviceProcAddr`, which can bypass the export. Hook the proc-address getters and hand back your own wrappers, or ship an implicit Vulkan layer (the sturdiest option; it coexists best with other tools).

```cpp
// Sketch only. MinHook API shown; verify against the version you vendor.
#include <MinHook.h>

static PFN_vkGetDeviceProcAddr g_origGetDeviceProcAddr = nullptr;

static PFN_vkVoidFunction VKAPI_CALL Hooked_vkGetDeviceProcAddr(VkDevice dev, const char* name) {
    PFN_vkVoidFunction real = g_origGetDeviceProcAddr(dev, name);
    if (!real) return nullptr;
    if (strcmp(name, "vkQueuePresentKHR") == 0) {
        g_realQueuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(real);
        return reinterpret_cast<PFN_vkVoidFunction>(&Hooked_vkQueuePresentKHR);
    }
    if (strcmp(name, "vkCreateSwapchainKHR") == 0) { /* same pattern */ }
    return real;
}

bool HookManager::InstallVulkanHooks() {
    HMODULE vk = GetModuleHandleA("vulkan-1.dll");
    if (!vk) return false;                       // caller must retry later (see 2.3)
    auto target = GetProcAddress(vk, "vkGetDeviceProcAddr");
    if (MH_CreateHook(target, &Hooked_vkGetDeviceProcAddr,
                      reinterpret_cast<void**>(&g_origGetDeviceProcAddr)) != MH_OK) return false;
    if (MH_EnableHook(target) != MH_OK) return false;
    m_vulkanHooked.store(true);
    return true;
}
```

**DX12/DXGI.** Create a throwaway device and swapchain to read the swapchain vtable, then detour `Present` (index 8), `ResizeBuffers` (13) and, for flip-model games, `Present1` (22). Hook `ResizeBuffers` to call `OnSwapchainRecreated()` and release any buffers you hold, or the resize fails.

### 2.3 Deferred installation

`vulkan-1.dll` / `d3d12.dll` may load after the plugin's 1.5 s delay. Replace the fixed `Sleep(1500)` with a bounded retry loop (for example every 250 ms for 60 s) that stops once a hook installs. Log a single clear message if it times out.

### 2.4 Own your GPU resources

Nothing allocates GPU memory yet. Needed:

- Full-res **history color A/B** (`RGBA16F`), **history depth A/B** (`R32F`) and **output** (`RGBA16F`). Ping-pong both color *and* depth: the new depth output must become next frame's `u_HistoryDepth`.
- **Clear history to alpha = 0** on creation, resize, camera cut and swapchain recreation. The shader already treats `alpha <= 0` as "no history".
- Two descriptor sets (one per ping-pong index) so no descriptor updates happen mid-frame.
- Recreate everything on resolution change. Read the **actual** swapchain size, not `TargetWidth/Height` from the ini; a 1440p user with default config otherwise gets mismatched buffers.
- Vulkan barriers: `COLOR_ATTACHMENT_OUTPUT → COMPUTE_SHADER` before reading the MSAA target; `GENERAL` layout for storage images; `COMPUTE → FRAGMENT/TRANSFER` after. DX12: state transitions plus UAV barriers.
- Fence-protect anything the GPU may still be reading before you free or recreate it.

### 2.5 Don't crash on unknown game versions

RDR2 updates change addresses. Fingerprint the exe (version resource or hash), pattern-scan with fallbacks, and **refuse to inject** (log and exit cleanly) when anything fails to match. A mod that quietly does nothing is better than one that crashes the game.

---

## Part 3: P1, correctness of the algorithm

### 3.1 Jitter compensation (currently unused)

`JitterManager::GetJitterDelta()` is computed but never reaches the shader. For a static scene, derive the offset like this: if the current pixel `p` samples the scene point at `p + jc·s` and the history pixel `q` sampled it at `q + jp·s` (where `s = ±1` is the convention of how your projection jitter moves the sampled point), then matching the same scene point gives:

```
historyUV = uv + (jc - jp) * s - velocity
```

`s` depends on how the engine's matrix and clip-space Y convention are laid out, so determine it **empirically**: freeze the camera, set `DebugView` to the history-difference view, and flip `s` until static geometry stops shimmering. Add `jitterDelta` to the push constants (the struct is already `static_assert`-guarded, so add it deliberately) and ship a unit-testable function for the offset.

Also fix `Apply/RemoveJitterFromProjection`: they use `+=`/`-=`, so calling `Apply` twice in one frame doubles the jitter. Prefer `SetProjectionJitter(matrix, unjitteredMatrix)` or keep a per-matrix applied flag.

### 3.2 MSAA sample ↔ pixel mapping derivation (Resolved via Intel 2018 White Paper)

The standard 2× MSAA sample positions (D3D12 and Vulkan standard diagonal locations: `(-4/16, -4/16)` [Sample 0, top-left] and `(+4/16, +4/16)` [Sample 1, bottom-right]) and their temporal tiling geometry are formally derived in the Intel white paper (*Mcferron & Lake, 2018*, detailed in [`docs/INTEL_CBR_REFERENCE.md`](INTEL_CBR_REFERENCE.md)):

1. **Unjittered Frame (N-1):**
   - Sample 0 covers Quadrant $(0, 0)$ (top-left full-res pixel).
   - Sample 1 covers Quadrant $(1, 1)$ (bottom-right full-res pixel).
   - Quadrants $(1, 0)$ and $(0, 1)$ are left unshaded.
2. **Horizontal 1-Pixel Target Shift (`vp.x += -0.5f * shiftDir`):**
   - Under Vulkan/D3D12 `x_fb = 0.5 * u_target + vp.x`, shifting `vp.x` by `-0.5 * shiftDir` quarter texels moves geometry so Sample 0 (`0.75`) and Sample 1 (`0.25`) evaluate at $u_{\text{target}} = 2(q_x + s_x) + \text{shiftDir}$, cleanly filling Quadrants `(1, 0)` and `(0, 1)` on odd frames (reconciling Intel's viewport-relative diagram; fixed in `dd6206b`).
3. Together across two alternating frames, this 1D horizontal shift achieves 100% full-resolution geometric coverage with exact sample locations.

See [`docs/INTEL_CBR_REFERENCE.md`](INTEL_CBR_REFERENCE.md) and [`docs/SHADER_PIPELINE_AND_MATH.md`](SHADER_PIPELINE_AND_MATH.md) for the complete mathematical proof, quadrant lookup tables, and Shade Resolve Target (SRT) format.

### 3.3 Quality upgrades status

| Idea | Status | Impact / Notes |
|---|---|---|
| **Variance clipping** (μ ± γσ, γ = 1.25) | **IMPLEMENTED** | Centralized in `limits.h`, unconditional in YCoCg space; eliminates ghosting without over-clamping |
| **Closest-depth motion vector** from active neighbors | **IMPLEMENTED** | Configurable via `EnableMotionDilation`; dilation over active/cardinal samples |
| **Relative linear depth weight** (`exp(-|Δz| / (z_lin * tol))`) | **IMPLEMENTED** | Replaced rigid ×100 scaling; works consistently across standard and Reversed-Z |
| **Honor `MipLodBias`** (-1.0f) | **IMPLEMENTED** | Configured to `-1.0f` to compensate for quarter-res 2× MSAA sharpness |
| **Catmull-Rom (bicubic) history sampling** | Planned | Reduces progressive bilinear history blur |
| **Blend in tonemapped/perceptual space**, un-tonemap after | Planned | HDR highlights otherwise dominate blends and flicker |
| **Motion-dependent history weight** | Planned | Lower `HistoryWeight` when velocity is large; fewer smear trails |
| **Optional sharpening pass** (RCAS-style) | **IMPLEMENTED** | Standalone Stage 2 `18×18` shared-memory RCAS (`cbr_guided_present.comp`) + Stage 1 RCAS (`SharpeningStrength`) |
| **Guided HDR-to-SDR luminance + chroma transfer** | **IMPLEMENTED** | Replaces 540p EASU blur & Laplacian halos in `cbr_guided_present.comp` while preserving RAGE LUT/bloom |

### 3.4 Pascal performance

- **Shared-memory tiling** for the 3×3 neighborhood: load an 18×18 tile for each 16×16 group once. That cuts ~9 fetches per pixel to ≈1.3 and is the real win on a GTX 1070 Ti, whose bandwidth is the bottleneck. Remember the MSAA `texelFetch` cannot be shared directly; tile the resolved `YCoCg` values, not the MSAA texture.
- Pre-compute `1/targetResolution` (already done) and keep the early `isDisoccluded` exit before the clamp (already done).
- **IMPLEMENTED:** `RecordDispatchWithGpuTimer()` now records Stage 1 (`0..1`) and Stage 2 (`2..3`) GPU timestamp queries into `m_vkQueryPools`, surfacing `S1`, `S2`, and total `Recon Duration` in `UIOverlay` & `cbr.log`.
- **IMPLEMENTED:** Splitting `cbr_guided_present.comp` out of `cbr_reconstruct.comp` and dead-stripping `ICtCp` via `VkSpecializationInfo` (`kEnableICtCp`) trims Stage 1 LDS back to 10×10 tiles and slashes VGPR pressure.

---

## Part 4: P1, robustness

- **Device loss / swapchain out-of-date** (`VK_ERROR_OUT_OF_DATE_KHR`, `DXGI_ERROR_DEVICE_REMOVED`): detect, disable CBR for the session, free resources, log once.
- **Alt-tab, minimize, fullscreen toggle, HDR, resolution change**: all trigger swapchain recreation; `OnSwapchainRecreated()` is the entry point, but resource recreation (2.4) must hang off it.
- **Fail-safe**: if any step fails, set `SetEnabled(false)` and let the game render normally. Never leave the game in a half-hooked state.
- **Crash visibility**: an optional unhandled-exception filter that writes a minidump next to the log, only when `LogToFile` is on.
- **Mod co-existence** (ScriptHookRDR2, ReShade, overlays): MinHook detours chain badly if two tools hook the same function. Prefer the Vulkan implicit-layer route and test with ReShade installed.

---

## Part 5: P2, security & supply chain

The risk surface is small (no network, no untrusted binary parsing). The remaining items are about distribution and process hygiene:

1. **Pin dependencies.** Vendor MinHook and ImGui as submodules at a **commit hash**, not a branch; record versions and licenses in `THIRD_PARTY_NOTICES.md` (MinHook is BSD-2, ImGui is MIT; confirm current terms).
2. **Release integrity.** CI now emits `SHA256SUMS.txt`. Next: Authenticode-sign the `.asi` if you can, and publish hashes on the release page. Name the exact `dinput8.dll` loader you recommend and link its official page with its hash.
3. **CFG / CET interplay.** The build enables `/guard:cf` and `/CETCOMPAT`. Inline-hook trampolines are not CFG-valid call targets and can fault under strict CET shadow-stack enforcement. Test on a CET-enabled machine, and be ready to drop `/CETCOMPAT` if hooks fault.
4. **Anti-cheat safety.** The policy is offline-only; enforce it. Before hooking, refuse to initialize if known online-service or anti-cheat modules are loaded. Build the module list from your own testing; none are asserted here.
5. **DLL search-order.** Any later `LoadLibrary` should use a full path or `LOAD_LIBRARY_SEARCH_SYSTEM32` so a planted DLL in the game folder cannot be loaded.
6. **Fuzz the ini parser.** A 30-line libFuzzer harness over `ConfigManager::Load` is cheap insurance; the parser already survives bad input in tests.
7. **Thread safety of config.** **RESOLVED:** `GetMutableConfig()` was removed. `ConfigManager` now returns thread-safe copies (`GetConfig()`) protected by `std::mutex`, and mutations occur exclusively via `Modify(fn)` under unique lock. Deadlock lock-order inversion between `JitterManager` and `ConfigManager` has also been eliminated.

---

## Part 6: P2/P3, engineering hygiene & docs

- **CI hardening:** MinGW cross-syntax checks in `.github/workflows/build.yml` enforce `-Wall -Wextra -Wpedantic -Wshadow -Werror -Wno-error=cast-function-type`, Windows Release compiles real HLSL SM 6.0 `.dxil` via Windows SDK `dxc.exe` alongside MSVC `/W4 /sdl /guard:cf`, and Lavapipe CI executes Stage 1 (`2x`, `1x`, `_fp16`, Zero-Copy) + Stage 2 (`cbr_guided_present[_fp16].spv`) with live `VK_LAYER_KHRONOS_validation` (`0` errors). Next: ASan/UBSan & `clang-tidy`.
- **Warnings policy:** C++ translation units are kept warning-free under `-Wall -Wextra -Wpedantic -Wshadow -Werror`.
- **Docs & `CODEBASE.md`:** Keep `[x]/[ ]` status honest (Dear ImGui visual draw layer & live in-game DX12 validation remain open; DX12 implementation complete — see [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md)) and keep [`CODEBASE.md`](../CODEBASE.md) and [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md) synchronized with repo updates.

---

## Suggested order of work

1. **3.2** (sample mapping derivation) and **2.1** (where to inject), because they decide the whole design
2. **2.4** resources + **2.2** hooks, in a tiny "inject a debug color" proof-of-life
3. **3.1** jitter compensation, validated with the debug views
4. Quality (3.3) and Pascal tuning (3.4)
5. Release/security items (Part 5) before any public build
