# Documentation Hub — RDR2 Checkerboard Rendering Mod (`rdr2-cbr.asi`)

**Codebase Baseline Documented:** Commit `04f37c2` (`feature/zero-copy-fp16-velocity`) + DirectX 12 backend (`docs/DX12_IMPLEMENTATION.md`) · **Project Lead:** Shreyas Pawar  
**Status Legend:**  
- **Current Reference:** Reflects the active `dd6206b` → `1d6fff8` → `438657a` → `04f37c2` codebase (Stage-1/Stage-2 Vulkan two-stage compute, `-0.5f * shiftDir` Strategy A fix, Zero-Copy `VkImageView` binding, explicit FP16 SPIR-V variants, optional FSR 2 pre-tonemap interception, per-sample MSAA velocity, layout-cache eviction, Lavapipe CI validation) **plus the DirectX 12 backend** (capture-gated fail-open hooks, FSR 2 reactive temporal + zero-copy 2× MSAA paths, typeless-depth SRV mapping, fence/timestamp rings, SM 6.0/SM 6.2 DXIL variants, WARP CI gate — see [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md)).  
- **Historical Snapshot:** Point-in-time test logs, devlogs, and code reviews preserved for audit traceability; earlier captures predate subsequent fixes.  
- **Open / Deferred:** Tracked roadmap items not active in the current build (e.g., Dear ImGui visual swapchain draw layer, live in-game DX12 validation — implementation complete, see [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md) §Runtime-unverified).

---

## 1. Quick Navigation by Role

| Goal / Reader | Start Here | Companion References |
|---|---|---|
| **Install, Configure, or Tune in RDR2** | [`CONFIGURATION_AND_TROUBLESHOOTING.md`](CONFIGURATION_AND_TROUBLESHOOTING.md) | [`../readme.md`](../readme.md#install), [`../HARDWARE.md`](../HARDWARE.md), [`../cbr.ini`](../cbr.ini) |
| **Understand the Shaders & Checkerboard Math** | [`SHADER_PIPELINE_AND_MATH.md`](SHADER_PIPELINE_AND_MATH.md) | [`INTEL_CBR_REFERENCE.md`](INTEL_CBR_REFERENCE.md), [`../CHECKERBOARD.md`](../CHECKERBOARD.md) |
| **Understand Vulkan Detours, Barriers & Scoping** | [`VULKAN_HOOKING_GUIDE.md`](VULKAN_HOOKING_GUIDE.md) | [`RAGE_ENGINE_ARCHITECTURE.md`](RAGE_ENGINE_ARCHITECTURE.md) |
| **Understand the DX12 Backend (Capture, FSR 2, WARP CI)** | [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md) | [`TRD.md`](TRD.md) §2.4, [`TESTING_AND_CI_GUIDE.md`](TESTING_AND_CI_GUIDE.md) Tier 3b |
| **Optimize for AMD Vega 7 / Low-Bandwidth APUs** | [`AMD_VEGA_OPTIMIZATION.md`](AMD_VEGA_OPTIMIZATION.md) | [`../HARDWARE.md`](../HARDWARE.md), [`../SYSTEM_AND_GAME_STATS.md`](../SYSTEM_AND_GAME_STATS.md) |
| **Run Tests, Lavapipe Validation & CI Locally** | [`TESTING_AND_CI_GUIDE.md`](TESTING_AND_CI_GUIDE.md) | [`ENGINEERING_STANDARDS.md`](ENGINEERING_STANDARDS.md) |
| **Trace Audit Findings & Code Fixes (`dd6206b..438657a`)** | [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md) | [`GRAVITAS_AUDIT_2026-12-07.md`](GRAVITAS_AUDIT_2026-12-07.md), [`IMPROVEMENTS.md`](IMPROVEMENTS.md) |
| **Review Formal Specifications & Roadmap** | [`PRD.md`](PRD.md), [`SRD.md`](SRD.md), [`SRS.md`](SRS.md), [`TRD.md`](TRD.md) | [`DEV_PLAN.md`](DEV_PLAN.md), [`RISK_REGISTER.md`](RISK_REGISTER.md), [`../REPORT.md`](../REPORT.md) |

---

## 2. Complete Document Directory (`docs/` and Root)

### A. Core Architecture, Shaders & Operations (Current Reference)

| Document | Scope & Highlights |
|---|---|
| [`SHADER_PIPELINE_AND_MATH.md`](SHADER_PIPELINE_AND_MATH.md) | Mathematical proof of Strategy A (`vp.x += -0.5f * shiftDir`) & Strategy B (`VK_EXT_sample_locations`), `MapPixelToSample`, `160`-byte `CBRCameraUniforms`, `80`-byte push constants, Stage-1 6-step pipeline (`cbr_reconstruct.comp` / `_quad.comp` / `.hlsl`), explicit FP16 (`#ifdef CBR_USE_FP16`), Stage-2 Guided Present (`cbr_guided_present.comp`), and `DebugView 0..7`. |
| [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md) | DirectX 12 backend report: capture/creation hooks + state tracker, fence/CBV/descriptor/timestamp rings, typeless-depth SRV mapping, reactive FSR 2 temporal path, zero-copy `Texture2DMS` MSAA path, SM 6.0/SM 6.2 DXIL matrix, WARP CI gate, deviations, and the live-validation checklist. |
| [`VULKAN_HOOKING_GUIDE.md`](VULKAN_HOOKING_GUIDE.md) | MinHook Vulkan loader/device detours, `Hooked_vkCreateDevice` feature/extension chaining (`sampleRateShading`, `shaderFloat16`, `VK_EXT_sample_locations`), primary & secondary command buffer tracking (`vkBeginCommandBuffer`, `vkCmdExecuteCommands`), `ScopeSampleRateShading`, `ShiftOnlyGeometryPasses`, Zero-Copy Stage-1 `VkImageView` cache, `D32S8` `0x6` transition aspects, and Stage-2 execution flow. |
| [`CONFIGURATION_AND_TROUBLESHOOTING.md`](CONFIGURATION_AND_TROUBLESHOOTING.md) | Exhaustive `cbr.ini` key reference, `system.xml` `<msaa value="0\|1\|2\|3"/>` & diagnostic rules, discrete 4K vs. Vega 7 1080p profiles, `F11`/`Insert`/`F9` hotkeys, live `cbr.log` field decoder (`zeroCopy=`, `fp16=`, `pso2x`, `secBegin`, `[DIAG-2X]`, `S1`/`S2`), and symptom triage. |
| [`AMD_VEGA_OPTIMIZATION.md`](AMD_VEGA_OPTIMIZATION.md) | GCN 5.0 Wave64 threadgroup alignment, `#ifdef CBR_USE_FP16` Rapid Packed Math, Zero-Copy `vkCmdCopyImage` elimination, `cbr_guided_present.comp` single-barrier composite path, `ScopeSampleRateShading`, and honest DDR4 bandwidth ceiling analysis on Radeon Vega 7. |
| [`TESTING_AND_CI_GUIDE.md`](TESTING_AND_CI_GUIDE.md) | Five verification tiers (`cbr_tests`, `cbr_engine_tests`, `cbr_vulkan_headless` on Lavapipe with `VK_LAYER_KHRONOS_validation`, `cbr_dx12_warp` on Microsoft WARP with the D3D12 debug layer, Python proofs), full C++ & GPU test catalog, `.github/workflows/build.yml` 3-job matrix, MinGW `-Werror`, and Windows SDK `dxc.exe` SM 6.0/SM 6.2 builds. |
| [`RAGE_ENGINE_ARCHITECTURE.md`](RAGE_ENGINE_ARCHITECTURE.md) | RAGE 1–9 evolution, RAGE 8 Reversed-Z infinite far plane, `D32_SFLOAT_S8_UINT` material stencil IDs (`0x89`, `0x82`, `0x01`, `0x03`, `0x07`), Vulkan 8-stage frame anatomy, and Decima/DLSS 2.0 inspired algorithmic upgrades. |
| [`INTEL_CBR_REFERENCE.md`](INTEL_CBR_REFERENCE.md) | Technical mapping from Intel's 2018 white paper (Mcferron & Lake) to RDR2 PC CBR, including Strategy A viewport sign reconciliation (`-0.5f * shiftDir`) and CSO/ASO depth disocclusion. |
| [`ENGINEERING_STANDARDS.md`](ENGINEERING_STANDARDS.md) | Modularity, lock hierarchy (`ConfigManager -> JitterManager -> Logger`), compile-time ABI `static_assert`s, zero-trust INI/SEH hardening, and the 7-point pre-merge checklist. |

### B. Formal Specifications, Planning & Audits

| Document | Scope | Status Note |
|---|---|---|
| [`PRD.md`](PRD.md) | Product goals, user personas, KPIs, and feature boundaries | Current (`04f37c2`) |
| [`SRD.md`](SRD.md) | System interfaces, functional matrix (`SRD-F-01..09`), and memory budgets | Current (`04f37c2`) |
| [`SRS.md`](SRS.md) | IEEE 830 functional, math, and non-functional requirements (`FR-01..10`) | Current (`04f37c2`) |
| [`TRD.md`](TRD.md) | Technical design, hook layout, push constant & UBO ABIs, shader architecture | Current (`04f37c2`) |
| [`DEV_PLAN.md`](DEV_PLAN.md) | Phase 1–7 engineering schedule and deliverables | Current (`04f37c2`) |
| [`RISK_REGISTER.md`](RISK_REGISTER.md) | Probability × Impact risk register (`RSK-01..RSK-13`) and active mitigations | Current (`04f37c2`) |
| [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md) | Complete commit-level traceability from `GRAVITAS_AUDIT_2026-12-07.md` through `dd6206b`, `1d6fff8`, and `438657a` | Current (`04f37c2`) |
| [`IMPROVEMENTS.md`](IMPROVEMENTS.md) | Chronological verified implementation changelog and remaining P2/P3 backlog | Current (`04f37c2`) |

### C. Historical Snapshots & Reference Material

| Document | Historical Context |
|---|---|
| [`GRAVITAS_AUDIT_2026-12-07.md`](GRAVITAS_AUDIT_2026-12-07.md) | Point-in-time codebase audit conducted on `e9b54bc`; findings reconciled in [`AUDIT_RESOLUTION_LOG.md`](AUDIT_RESOLUTION_LOG.md). |
| [`DEVLOG_2026-12-01.md`](DEVLOG_2026-12-01.md) | Chronological engineering devlog from initial Vulkan detour bringup (`e004236`) through native-quarter 1× EASU (`95f6b2a`). |
| [`IN_GAME_TEST_REPORT_v1491.md`](IN_GAME_TEST_REPORT_v1491.md) | Phase 1 dormant-stub load & LML coexistence report on RDR2 `1.0.1491.50` (`v0.1.0-alpha`). |
| [`REVIEW.md`](REVIEW.md) · [`REVIEW_v4.md`](REVIEW_v4.md) | Early-stage architecture, threading, and static analysis reviews (preserved intact for history). |
| [`checkerboard-rendering-for-real-time-upscaling-on-intel-integrated-graphics.pdf`](checkerboard-rendering-for-real-time-upscaling-on-intel-integrated-graphics.pdf) | Intel reference white paper (Mcferron & Lake, 2018). |

### D. Repository Root Guides

| Root File | Purpose |
|---|---|
| [`../readme.md`](../readme.md) | Main project overview, quickstart install, repository map, shader equations, config table, testing, and changelog. |
| [`../CHECKERBOARD.md`](../CHECKERBOARD.md) | Upstream checkerboard theory & PS4/Xbox sample-mapping derivation with Strategy A sign errata note for Vulkan/D3D12. |
| [`../HARDWARE.md`](../HARDWARE.md) | ASUS VivoBook 16X (Ryzen 5 5600H / Vega 7) hardware standing, live `2×` telemetry, BIOS UMA tuning, and `1×`/`2×` profiles. |
| [`../REPORT.md`](../REPORT.md) | Executive architectural & verification report summarizing PRD/SRS/TRD/SRD/CI/audit compliance. |
| [`../nextImplementationPhase.md`](../nextImplementationPhase.md) | Detailed Phase 2 hook design record and empirical RAGE 8 runtime rendering gotchas (`5.1..5.18`). |
| [`../SYSTEM_AND_GAME_STATS.md`](../SYSTEM_AND_GAME_STATS.md) | Clean vanilla 1080p baseline hardware/Afterburner telemetry captured on `2026-11-29` before CBR deployment. |
| [`../CONTRIBUTING.md`](../CONTRIBUTING.md) | C++20, GLSL 450, HLSL SM 6.0 guidelines and offline-only single-player policy. |

---

## 3. Verification Reality Check (`04f37c2`)

- **Last Green CI Run (`#48334582853`, commit `438657a`):** All `8` SPIR-V targets (`cbr_reconstruct`, `cbr_reconstruct_1x`, `cbr_reconstruct_fp16`, `cbr_reconstruct_1x_fp16`, `cbr_reconstruct_quad`, `cbr_guided_present`, `cbr_guided_present_fp16`, `cbr_resolve_simple`), `2` HLSL->SPIR-V syntax checks, `2` SM 6.0 DXIL compiles via Windows SDK `dxc.exe` (`10.0.26100.0`), `5/5` CTest suites including `cbr_vulkan_headless` on Mesa Lavapipe with `VK_LAYER_KHRONOS_validation` (`0` validation errors), MinGW C++20 strict `-Werror` syntax compilation across all `13` `.cpp` files present at that commit, and MSVC Release `/guard:cf /sdl` build (`rdr2-cbr.asi`, `847,360` bytes).
- **`04f37c2` Fix Pass (local gate):** `python tests/check_shader_mapping.py` (`55,296` mapping combinations) and `python scripts/audit_verify.py` pass. The MSVC/MinGW/CTest `src/` build (`14` `.cpp` files incl. `hooks_fsr2.cpp`) is pending the next CI run.
- **Historical Live RDR2 Vulkan Logs:** Recorded earlier at `e9b54bc` (`S1=3.70–6.13 ms`, `S2=2.38–2.61 ms`, `samplersBiased=16/49`, `pso2x=408(shaded=395,excl=13,staticVp=0)`, zero `[WARN]`/`[ERROR]` entries across `1,693` lines) prior to `dd6206b..438657a`.
- **Live RDR2 Validation Pending:** In-game Story Mode capture verifying `04f37c2` runtime behavior (`zeroCopy=1`, `fp16=1`, Strategy A `-0.5f * shiftDir` clarity fix, Stage-2 chroma/contrast transfer, first-call FSR 2 ABI log, and live Vega 7 `S1`/`S2` frame times) has not yet been recorded.
- **DX12 Backend Local Gate:** Linux host suite **6/6** (`cbr_core`, `cbr_engine`, `cbr_engine_auto`, `cbr_engine_dx12`, `cbr_vulkan_headless`, `cbr_shader_mapping`), glslang HLSL gate clean for all variants, Windows-target syntax clean for all `src/*.cpp`; DXC DXIL compilation + `cbr_dx12_warp` execution run in the `windows-latest` CI step (0 `ID3D12InfoQueue` errors required). Live RDR2 DX12 checks remain in [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md).
