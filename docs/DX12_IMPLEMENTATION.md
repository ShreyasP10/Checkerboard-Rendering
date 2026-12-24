# DirectX 12 Backend — Implementation & Verification Report

**Scope:** DX12 feature/safety/CI parity with the completed Vulkan backend
(2x MSAA CBR, pre-tonemap FSR 2 1x temporal, F9 debug views, F11 HUD),
replacing the fail-open scaffolding (`kDx12AttachmentCaptureReady = false`).

All DX12 detours remain **fail-open at every layer**: any missing resource,
unsupported format, unknown tracked state, unretired fence slot, or resize
event skips CBR work and lets the game render natively (or run its own
FSR 2 dispatch). No DX12 path allocates, barriers, or dispatches until
every precondition below has been validated, and validations that can fail
run *before* the first barrier is recorded.

---

## What was implemented

### Phase 0/1 — Shared support, hooks, lifecycle

| Piece | Files |
|---|---|
| Portable DXGI/D3D12-state constants, typeless-depth SRV mapping, FFX→DXGI mapping, MSAA-candidate predicate, timestamp math, thread-safe `Dx12ResourceStateTracker` (whole-resource + per-subresource, split-barrier BEGIN/END semantics) | `include/cbr/dx12_support.h` |
| Tracker/meta/captured-attachment forwarding on the render-target manager; 1x1 dummy textures; per-frame scratch descriptor heap (3 slices × 16) | `include/cbr/render_target_manager.{h,cpp}` |
| New detours: `IDXGISwapChain3::ResizeBuffers1[39]`, `ID3D12GraphicsCommandList::ResourceBarrier[26]`, `Close[9]`, `ID3D12Device::CreateCommittedResource[27]`, `CreatePlacedResource[29]`, `CreateRenderTargetView[20]`, `CreateDepthStencilView[21]`, `CreateGraphicsPipelineState[10]` (observation), `IUnknown::Release[2]` (lifetime cleanup). All vtable indices verified against the Windows SDK headers bundled with the MinGW-w64 headers. | `src/hooks_dx12.cpp` |
| DIRECT-queue-only device capture (COPY/COMPUTE ignored), device AddRef discipline, per-list descriptor-heap/root-signature tracking (pre-existing) reused for state restore on both OMSet and Close triggers | `src/hooks_dx12.cpp` |
| Internal fence + DIRECT queue capture, signalled after every `ExecuteCommandLists`; bounded `WaitForDX12Idle` before `ResizeBuffers`/`ResizeBuffers1` teardown; captured attachments cleared and own resources released before the original resize runs | `src/reconstruction_pass.cpp`, `src/hooks_dx12.cpp` |

### Phase 2 — HLSL (DXC SM 6.2 + SM 6.0)

- `shaders/cbr_temporal_1x.hlsl` is an HLSL port of the Vulkan
  `cbr_temporal_1x.comp` (18×18 groupshared tile, 5-tap Catmull-Rom history,
  Karis perceptual blend/clip, reactive `t5` + transparency `t6` dampening,
  variable ratio, `CBR_NO_LDS` hardware-bilinear variant). Two documented
  host-contract differences: the LDS tile stores FP32 `float4` instead of
  packed FP16, and the shader writes the full-res history depth (the Vulkan
  host maintains a render-res prevDepth copy instead).
- CMake compiles eight DXIL variants: `cbr_reconstruct{,_1x}{,_fp16}` and
  `cbr_temporal_1x{,_nolds}{,_fp16}`; SM 6.2 variants use `-T cs_6_2 -enable-16bit-types`.
  Runtime selection probes `D3D12_FEATURE_D3D12_OPTIONS4::Native16BitShaderOpsSupported`
  (`CheckFeatureSupport`, device vtbl[13], feature 23) and prefers the FP16
  DXIL, falling back to SM 6.0, then to runtime `D3DCompile` (cs_5_1).
  Reconstruction math stays FP32 in both variants (HDR range safety,
  mirroring the GLSL moment accumulation); the HUD `FP16` flag reports the
  actually-loaded variant.
- The in-game HUD remains the shared log/telemetry overlay used by Vulkan
  (`API: DX12 | Mode: … (FP16:… ZC:…)`), drawn from the Present hook.
  A graphics-PSO HUD that renders into the (possibly sRGB) swapchain RTV
  was **not** built; see Deviations.

### Phase 3 — Pre-tonemap FSR 2 on DX12 (priority path)

- `src/hooks_fsr2.cpp` now hooks the FSR 2 core dispatch when either the
  Vulkan *or* DX12 backend DLL is loaded; at dispatch time the active
  backend selects the path. The DX12 branch extracts `ID3D12Resource*`
  handles (color, depth, MV, reactive, transparency/composition, output)
  plus jitter/MV-scale/near/far/reset, prefers tracked creation metadata
  for true formats, and calls
  `ReconstructionPass::ExecuteFsr2Dx12PreTonemapTemporal`.
- Typeless depth maps to SRV formats (`R32G8X24→R32_FLOAT_X8X24_TYPELESS`,
  `R32→R32_FLOAT`, `R24G8→R24_UNORM_X8_TYPELESS`); missing velocity/reactive
  masks bind 1x1 dummies. Exact-2x ratios only (Vulkan parity); the output
  is validated through its resource desc (dims + format must support the
  history `CopyTextureRegion`, i.e. `R16G16B16A16_FLOAT`); unknown tracked
  states fail open *before* any barrier. On success the native
  `ffxFsr2ContextDispatch` is bypassed (Stage 2 = 0.00 ms), exactly like
  the Vulkan path.
- Requires `InterceptFsr2 = true` in `cbr.ini` (default remains `false`).

### Phase 4 — 2x MSAA attachment capture

- Creation hooks record per-resource metadata + initial states; RTV/DSV
  hooks capture full-size 2x MSAA color (HDR formats), depth (typeless),
  and `R16G16_FLOAT` velocity attachments (AddRef-owned). The runtime gate
  `IsDx12AttachmentCaptureReady()` is true only once color+depth are
  captured. Strategy A viewport shifting reuses the existing
  `RSSetViewports` hook (`-0.5f * dir`, Vulkan sign parity).
- `DispatchDX12` zero-copy binds the captured attachments as
  `Texture2DMS` SRVs in the scratch heap (MSAA velocity is resolved into
  the single-sample own target first), dispatches `cbr_reconstruct`
  (all 8 F9 modes, shared shader), and copies the reconstructed frame
  into the full-size captured color attachment. Quarter-sized game-native
  color attachments are rejected fail-open (documented below).

### Phase 5 — GPU timestamps + WARP CI

- `ID3D12QueryHeap` (TIMESTAMP) + `GetTimestampFrequency` + READBACK ring;
  frame *N−2* is published only after its fence value completes (never
  stalls the CPU), feeding S1 (Stage 2 = 0 on DX12). CBV upload is a
  3-slot 256 B ring; scratch slices are reused only after fence retirement.
- `tests/test_dx12_pipeline.cpp` (WARP + debug layer, 0 `ID3D12InfoQueue`
  ERROR/CORRUPTION required): typeless depth SRVs + barrier round-trips;
  `cbr_temporal_1x` 5-frame moving-edge convergence with reactive masks and
  timestamp validation; `cbr_reconstruct` Texture2DMS parity 0/1 mask
  assertions and mode-7 smoke; swapchain `ResizeBuffers`/`ResizeBuffers1`
  teardown (skip-guarded when no window can be created).
- `.github/workflows/build.yml`: DXC variant matrix on `windows-latest`
  (plus glslang HLSL gate on Ubuntu) and a dedicated
  "Build & run DX12 WARP pipeline test" step.

---

## Verification already performed (this change)

| Check | Result |
|---|---|
| Linux host CTest (`cbr_tests`, `cbr_engine`, `cbr_engine_auto`, `cbr_engine_dx12`, `cbr_vulkan_headless` Lavapipe, `cbr_shader_mapping`) | **6/6 passed** (was 5/5 baseline; zero Vulkan regressions) |
| `tests/check_shader_mapping.py` + `scripts/audit_verify.py` | Passed |
| glslang HLSL front-end (CI's Ubuntu gate) for all 5 define combinations of `cbr_reconstruct.hlsl` | Passed |
| Windows-target syntax check (Zig `c++ -target x86_64-windows-gnu`) for all `src/*.cpp` in the CI MinGW list + `tests/test_dx12_pipeline.cpp` | Passed (no errors) |
| ABI probes against SDK headers (`sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)==40`, `D3D12_TEXTURE_COPY_LOCATION==48`, `D3D12_RESOURCE_DESC==56`, `D3D12_RESOURCE_BARRIER==32`, query-heap/OPTIONS4 layouts, vtable slot audits for device/command-list/queue/fence/swapchain) | Passed; caught and fixed SRV-desc (36→40) and copy-location (16→48) sizes |
| DXC DXIL compilation + WARP test execution | **CI-only** (`windows-latest` step added; no DXC/Windows/WARP on the dev host) |

Build/test commands:

```bash
# Linux portable suite (Lavapipe Vulkan must stay green)
cmake -S . -B build-tests -DCBR_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-tests --target cbr_tests cbr_engine_tests cbr_vulkan_headless
ctest --test-dir build-tests --output-on-failure

# Windows (CI): DXIL matrix + WARP suite
cmake -S . -B build-dxtest -A x64 -DCBR_BUILD_TESTS=ON
cmake --build build-dxtest --config Release --target cbr_dx12_warp
build-dxtest/bin/Release/cbr_dx12_warp.exe
```

---

## Deviations from the original prompt (transparent)

1. **Temporal shader parity via port; HUD overlay not ported.** DX12 uses
   the HLSL port of the Vulkan `cbr_temporal_1x.comp` described above
   (FP32 LDS tile and in-shader history-depth write are the two documented
   host-contract differences; no `DIRECT_OUT` variant — DX12 copies back).
   The Vulkan right-side HUD overlay (`cbr_hud_overlay.comp`, compute on a
   linear UAV) has no DX12 equivalent yet: swapchain backbuffers cannot be
   bound as UAVs when sRGB/non-UAV, so a graphics-PSO quad into the RTV is
   required; until then DX12 uses the shared log/telemetry HUD
   (`API: DX12 | Mode: … (FP16:… ZC:…)`) at parity with the Vulkan log path.
2. **FP16 = variant selection, FP32 math.** SM 6.2 DXIL is compiled and
   selected when `Native16BitShaderOpsSupported` is reported, but the
   shader source keeps FP32 types (same choice as the GLSL moments).
3. **Strategy B sample-location forcing on DX12** is not implemented
   (D3D12 has no programmable-sample-location equivalent in the base API);
   the PSO hook is observation-only and Strategy A is forced, as before.
4. **Attachment-ready is a runtime condition**, not a compile-time flip
   after WARP tests: it arms only when matching 2x MSAA color+depth are
   actually captured in-process.

## Runtime-unverified items (5-minute live pass on RDR2 DX12)

1. **Velocity sign/scale (F9 Mode 2/3):** confirm disocclusion heatmap and
   motion-vector views are coherent; flip `VelocityScaleX/Y` in `cbr.ini`
   live if a sign is inverted (same knob as Vulkan).
2. **RAGE 8 DX12 resource states:** the tracker must know every FSR 2 /
   scene attachment state before barriers are emitted (unknown ⇒ fail-open
   no-op, visible as "no dispatch" in `cbr.log`). Check the first-call ABI
   log lines (`FSR2 DX12 dispatch ABI check`, capture READY line).
3. **FSR 2 output format:** interception requires an
   `R16G16B16A16_FLOAT` output (history copy; no `DIRECT_OUT` on DX12). If
   RDR2's DX12 FSR 2 outputs `R11G11B10_FLOAT`, temporal interception stays
   bypassed until a format-converting copy pass is added. Variable ratios
   are supported (render ≤ output), mirroring the Vulkan guards.
4. **Descriptor-heap clobbering after FSR 2:** our dispatch (like native
   FSR 2) replaces the command list's heaps/root state; verify the game
   restores its own state after `ffxFsr2ContextDispatch` returns.
5. **Alt+Tab / resize stability:** `ResizeBuffers[1]` waits on our fence
   (≤2 s) before teardown; watch `cbr.log` for the wait result and confirm
   no hitch/crash across fullscreen toggles.
6. **Quarter-sized native attachments:** if RDR2 DX12 renders into
   quarter-sized MSAA resources (no full-size scene target), MSAA dispatch
   intentionally stays fail-open; the FSR 2 temporal path is unaffected.
7. **84c5894 reactive-mask behavior on Vega 7** (carried over from Vulkan):
   confirm mask dampening looks correct at `InterceptFsr2 = true`.
