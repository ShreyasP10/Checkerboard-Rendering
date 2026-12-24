# RDR2 Checkerboard Rendering Mod (CBR)

<p align="center">
  <strong>PS4 Pro-style 2× MSAA temporal checkerboard reconstruction &amp; pre-tonemap FSR 2 1× temporal upscaler for <em>Red Dead Redemption 2</em> (PC)</strong>
</p>

<p align="center">
  <a href="https://github.com/ShreyasP10/Checkerboard-Rendering/actions/workflows/build.yml"><img src="https://img.shields.io/github/actions/workflow/status/ShreyasP10/Checkerboard-Rendering/build.yml?branch=main&style=flat-square&label=ci" alt="CI status"></a>
  <a href="https://github.com/ShreyasP10/Checkerboard-Rendering/releases"><img src="https://img.shields.io/github/v/release/ShreyasP10/Checkerboard-Rendering?style=flat-square&color=blue&label=release" alt="Latest Release"></a>
  <img src="https://img.shields.io/badge/platform-Windows%20x64-blue?style=flat-square" alt="Platform: Windows x64">
  <img src="https://img.shields.io/badge/API-Vulkan%20%7C%20DX12-green?style=flat-square" alt="API: Vulkan | DX12">
  <img src="https://img.shields.io/badge/validation-Khronos%200%20errors-brightgreen?style=flat-square" alt="Khronos Validation: 0 errors">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-lightgrey?style=flat-square" alt="License: MIT"></a>
</p>

Native C++20 ASI graphics plugin (`rdr2-cbr.asi`) built with **MinHook**, mixed-precision **FP16/FP32 SPIR-V** compute shaders, and **zero external runtime dependencies** (static CRT, no VC++ Redistributable, zero network calls). Offline single-player Story Mode only — `CheckAntiCheatModules()` refuses execution if online/anti-cheat modules or multiplayer launch flags are detected.

<p align="center">
  <a href="docs/assets/cbr_pipeline_showcase.png">
    <img src="docs/assets/cbr_pipeline_showcase.png" alt="RDR2 CBR Pipeline Architecture Showcase" width="100%">
  </a>
</p>

### Live 4-screen gameplay demo

<p align="center">
  <a href="docs/assets/cbr_video_demo.mp4">
    <img src="docs/assets/cbr_video_demo.gif" alt="Live 4-screen CBR demo on RDR2 gameplay: current frame, Only X, Only Y, and CBR output with pixel zoom insets" width="100%">
  </a>
</p>

Real footage (GIF: train-heist 13:02–14:58 segment, brightest 4 s; MP4 below: 8:28:53–8:31:47 daylight train-top fight, full 174 s): **1** current frame, **2** Only X (this frame's parity), **3** Only Y (history parity), **4** CBR output (X now + Y history with spatial fallback). Yellow ×12 insets keep individual pixels readable after compression. Full-quality video: [`docs/assets/cbr_video_demo2.mp4`](docs/assets/cbr_video_demo2.mp4). Regenerate with:

```powershell
python scripts/video_cbr_4screen_demo.py <input.mp4> --out docs/assets/cbr_video_demo
```

---

## Features

- **Pure 2× MSAA Checkerboard Pipeline (Vulkan, discrete 1440p/4K target):**
  - Scoped MinHook detours across primary & secondary command buffers (`vkCreateDevice`, `vkCreateSwapchainKHR`, `vkCreateSampler`, `vkCreateGraphicsPipelines`, `vkBeginCommandBuffer`, `vkCmdExecuteCommands`, `vkCmdSetViewport`/`Scissor`, `vkCmdBeginRenderPass`/`2`/`BeginRendering`, `vkCmdResolveImage`, `vkCmdSetSampleLocationsEXT`).
  - Mutually exclusive `StrategyA` (`-0.5f * shiftDir` quarter-res viewport shift, `0.0 px` interior error) and `StrategyB` (`VK_EXT_sample_locations`, auto-fallback to `StrategyA`).
  - Zero-copy cached `VkImageView` binding for HDR color, `D32_SFLOAT_S8_UINT` depth (`0x6` `DEPTH|STENCIL` barrier aspect), and `sampler2DMS` velocity, plus selective `-1.0` `MipLodBias` and `ScopeSampleRateShading`.
  - **Stage 1** (`cbr_reconstruct[_fp16].comp`): parity unpack, closest-depth motion dilation, Reversed-Z skybox disocclusion, Karis-weighted 3×3 variance clipping (`YCoCg`, `RGB`, or HDR10 `ICtCp`), Decima cross-bilateral fallback, and optional `cbr_reconstruct_1x[_fp16]` path.
  - **Stage 2** (`cbr_guided_present[_fp16].comp`): HDR-to-SDR luminance ratio, bounded chroma/contrast transfer, seam-free `18×18` packed-FP16 RCAS, and `DebugView 0..7` (`SampleDiff`).
- **Pre-Tonemap FSR 2 1× Temporal Mode (`InterceptFsr2 = true`):**
  - Detours `ffxFsr2ContextDispatch` (`src/hooks_fsr2.cpp`) for variable-ratio 1× temporal reconstruction (`960×540`, `1129×635`, `1280×720` → `1080p`) with zero MSAA and **no Stage 2** (`S2 = 0.000 ms`).
  - `cbr_temporal_1x[_fp16].comp`: dynamic `18×18` 2D LDS tile (`Temporal1xNoLds = false` default) + optional `NO_LDS_DIRECT` (`rgba16f` zero-blit) A/B variant, render-res `prevDepth` copy, **10-binding** FSR 2 layout forwarding `reactive` & `transparencyAndComposition` masks (1×1 zero `R8_UNORM` dummy fallback), **5-tap bilinear-hardware Catmull-Rom** history filter, and **Karis reversible perceptual-space** clipping/blending.
- **Right-Side In-Game Vulkan HUD (`cbr_hud_overlay.comp`):**
  - Top-right anchored card (clears MSI Afterburner on the left and RDR2 clock/bounty icon on the right) with `SrgbToLinear()` handling for `*_SRGB` swapchains.
  - Live hotkeys (even while bypassed): `F11` / `Insert` toggles overlay, `F9` cycles `DebugView 0..7`.
- **Stability & Diagnostics:**
  - `VkQueryPool` dual-stage GPU timing (`S1` + `S2`), ring-buffered 160-byte camera UBOs, loader-lock-safe `CrashHandler` minidumps, async `Logger`, atomic shutdown/teardown hardening, and `system.xml` TAA/MSAA mismatch warnings.
  - **DirectX 12 Backend (`hooks_dx12.cpp`, `PreferredApi = D3D12`/`Auto`):** full VMT detour set (`Present`/`Present1`/`ResizeBuffers`/`ResizeBuffers1`, `ExecuteCommandLists`, `Close`/`ResourceBarrier`/`OMSetRenderTargets`, device creation-capture hooks, `IUnknown::Release` cleanup), thread-safe resource-state tracker, typeless-depth SRV mapping, reactive-mask FSR 2 pre-tonemap temporal path, zero-copy `Texture2DMS` 2× MSAA reconstruction, internal fence + 3-frame CBV/descriptor/timestamp rings, and SM 6.0/SM 6.2 DXIL selection — capture-gated fail-open until matching attachments are identified at runtime, WARP-validated in CI (0 debug-layer errors). Live in-game validation pending; details in [`docs/DX12_IMPLEMENTATION.md`](docs/DX12_IMPLEMENTATION.md).

---

## Hardware Reality & Live Vega 7 Postmortem

Live Story Mode captures on an **AMD Radeon Vega 7** (`15.4 GB` dual-channel DDR4-3200, `~51.2 GB/s` shared bus, `~24 W` sustained laptop cap) established where each path belongs:

| Path (1920×1080 output) | Base Res | Measured GPU Cost (`S1` / `S2`) | Live Story Mode FPS | Notes |
|---|---|---|---|---|
| **2× MSAA CBR** (`e9b54bc`, pre-sign-fix) | `960×540` 2× | `3.7–6.1 ms` / `2.4–2.6 ms` | `~16–18 FPS` | Shared DDR4 saturated by 2× MSAA G-Buffer + Stage 2 |
| **FSR 2 1× `NO_LDS_DIRECT`** (`1bd93d0`) | `960×540` 1× | `2.60–5.22 ms` (avg `3.50 ms`) / `0.00 ms` | `21.3–35.9 FPS` (med `27.8`) | 22 uncached fetches/px + dual writes hurt DDR4 |
| **FSR 2 1× LDS** (`1bd93d0`, `dilation=false`) | `960×540` 1× | **`1.85–4.01 ms`** (avg `3.22 ms`) / `0.00 ms` | `24.4–29.7 FPS` (med `26.2`) | Constant `57.28 MiB` VRAM, `0 [WARN]`/`[ERROR]`, `crash.log = 0 B` |
| **Native RDR2 FSR 2.2** (no CBR) | `1129×635` / `960×540` | Built-in | **Locked `30 FPS`** (RTSS) | Best choice for daily play on 24 W DDR4 iGPUs |

**Key takeaway:** Classic 2× MSAA CBR trades memory bandwidth and compute for ALU savings—ideal on **discrete GDDR5/6/7 GPUs** (e.g. GTX 1070 Ti, RX 590, RTX 5050) pushing **1440p/4K**, or older Vulkan titles lacking FSR 2/DLSS. On a 24 W shared-DDR4 iGPU at 1080p, native in-game FSR 2.2 with a `30 FPS` RTSS cap outperforms any external hook.

---

## Quick Start

1. Download **`rdr2-cbr-release.zip`** from [Releases](https://github.com/ShreyasP10/Checkerboard-Rendering/releases) (verify with `SHA256SUMS.txt`).
2. Install `dinput8.dll` from the official [Script Hook RDR2](https://www.dev-c.com/rdr2/scripthookrdr2/) release next to `RDR2.exe`.
3. Extract `rdr2-cbr.asi`, `cbr.ini`, and the full `shaders/` folder next to `RDR2.exe`.
4. Confirm Vulkan API, `Async Compute = Off`, `TAA = Off`, and configure `cbr.ini`:
   - **Pure 2× MSAA CBR (discrete 1440p/4K):** `InterceptFsr2 = false`, `MsaaSamples = 2`, `TargetWidth`/`TargetHeight` = display size; in-game `Resolution Scale = 1/2`, `MSAA = 2×`, `FSR 2 = Off`.
   - **Pre-Tonemap FSR 2 1× (`cbr_temporal_1x`):** `InterceptFsr2 = true`, `MsaaSamples = 1`, `Temporal1xNoLds = false`, `SharpeningStrength = 0.10`; in-game `FSR 2 = Balanced/Performance`, `MSAA = Off`.
   - **DirectX 12:** set in-game Graphics API = DirectX 12 and `PreferredApi = D3D12` (or `Auto`) in `cbr.ini`, then use either profile above; the DX12 backend arms fail-open and activates once attachments are captured (see `docs/DX12_IMPLEMENTATION.md`).
5. Launch **Story Mode** only. Press `F11` / `Insert` for HUD, `F9` to cycle `DebugView`:
   `0=Normal` · `1=Mask` · `2=Disocclusion` · `3=Motion` · `4=QuarterRaw` · `5=SpatialBaseline` · `6=RawStage1Hdr` · `7=SampleDiff`

> **Single-Player Only:** Remove `dinput8.dll` and `rdr2-cbr.asi` before launching Red Dead Online.

---

## Build from Source

**Requirements:** Visual Studio 2022 (C++20), CMake ≥ 3.20, optional Vulkan SDK (`glslangValidator` + `dxc` for shader compilation).

```powershell
git clone https://github.com/ShreyasP10/Checkerboard-Rendering.git
cd Checkerboard-Rendering
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

Outputs: `build/bin/Release/rdr2-cbr.asi`, `cbr.ini`, and `shaders/*.spv` (plus `.dxil` when `dxc` is available).

---

## Verification & CI

Every push/PR runs `.github/workflows/build.yml`:
- **`tests-and-shaders` (Ubuntu):** compiles all GLSL/HLSL SPIR-V variants (`glslangValidator`), runs `6/6` CTest suites (`cbr_tests`, `cbr_engine`, `cbr_engine_auto`, `cbr_engine_dx12`, `cbr_vulkan_headless` on Mesa Lavapipe with **`VK_LAYER_KHRONOS_validation`** = **`0` errors**, `cbr_shader_mapping` `55,296` coords), and `scripts/audit_verify.py` (`237.30 MiB` 4K VRAM accounting).
- **`windows-syntax-check`:** MinGW-w64 C++20 `-Wall -Wextra -Wpedantic -Wshadow -Werror`.
- **`windows-release`:** Windows SDK `dxc.exe` DXIL matrix (SM 6.0 / SM 6.2 FP16 / temporal variants), headless **DX12 WARP pipeline test** (`cbr_dx12_warp`, D3D12 debug layer = **`0` errors** required), MSVC Release static-CRT build, ZIP packaging + SHA-256 checksums, and auto-release on `v*` tags.

---

## Repository Layout

```text
Checkerboard-Rendering/
├── CMakeLists.txt             # Build & CTest configuration
├── cbr.ini                    # Default runtime configuration
├── include/cbr/   (14 .h)     # Engine, config, hooks, jitter, RTM, pass, HUD, scanner
├── src/           (14 .cpp)   # Vulkan/FSR2/DX12 hooks, compute dispatch, logger, crash handler
├── shaders/       (7 files)   # cbr_reconstruct{.comp,_quad.comp,.hlsl}, cbr_guided_present,
│                              # cbr_temporal_1x, cbr_hud_overlay, cbr_resolve_simple
├── tests/                     # test_core, test_engine, test_vulkan_headless, test_dx12_pipeline (WARP), check_shader_mapping.py
├── scripts/audit_verify.py    # Coverage, format legality & VRAM arithmetic verification
├── vendor/minhook/            # Vendored MinHook x64 library
├── docs/                      # Specs, architecture, hardware guides, audit logs & showcase image
└── .github/workflows/build.yml
```

## Documentation

| Topic | File |
|---|---|
| Docs Hub | [`docs/README.md`](docs/README.md) |
| Shader Math & Strategy A Proof | [`docs/SHADER_PIPELINE_AND_MATH.md`](docs/SHADER_PIPELINE_AND_MATH.md) |
| Configuration & Troubleshooting | [`docs/CONFIGURATION_AND_TROUBLESHOOTING.md`](docs/CONFIGURATION_AND_TROUBLESHOOTING.md) |
| Testing & CI Guide | [`docs/TESTING_AND_CI_GUIDE.md`](docs/TESTING_AND_CI_GUIDE.md) |
| Audit Resolution Log | [`docs/AUDIT_RESOLUTION_LOG.md`](docs/AUDIT_RESOLUTION_LOG.md) |
| DirectX 12 Backend Report | [`docs/DX12_IMPLEMENTATION.md`](docs/DX12_IMPLEMENTATION.md) |
| AMD Vega 7 Tuning | [`docs/AMD_VEGA_OPTIMIZATION.md`](docs/AMD_VEGA_OPTIMIZATION.md) |
| RAGE Engine & Vulkan Hooking | [`docs/RAGE_ENGINE_ARCHITECTURE.md`](docs/RAGE_ENGINE_ARCHITECTURE.md) · [`docs/VULKAN_HOOKING_GUIDE.md`](docs/VULKAN_HOOKING_GUIDE.md) |
| Hardware & Report | [`HARDWARE.md`](HARDWARE.md) · [`REPORT.md`](REPORT.md) · [`CHECKERBOARD.md`](CHECKERBOARD.md) |

## Contributing & License

See [`CONTRIBUTING.md`](CONTRIBUTING.md). Released under the [MIT License](LICENSE).

*Disclaimer: Fan-made, offline-only research project. Not affiliated with Rockstar Games, Take-Two Interactive, AMD, or NVIDIA.*
