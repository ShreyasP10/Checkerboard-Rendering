# System Requirements Document (SRD)

**Project Name:** RDR2 Checkerboard Rendering Mod (CBR)  
**Document ID:** SRD-RDR2CBR-001  
**Version:** 1.0  
**Parent Document:** [PRD-RDR2CBR-001](PRD.md)  
**Author & Co-Owner:** Shreyas Pawar  
**Date:** September 2026  

---

## 1. System Overview

The **RDR2 Checkerboard Rendering Mod** is a low-level graphics interception subsystem packaged as a Windows dynamic link library (`rdr2-cbr.asi`). It operates as an intermediary translation and dispatch layer between the Rockstar Advanced Game Engine (RAGE) and the target Graphics API runtime (Vulkan 1.2+ / DirectX 12).

The system intercepts render target allocations, alters viewport and projection transforms to introduce subpixel checkerboard jitter, injects texture sampler MIP LOD biases, and executes an asynchronous compute pass immediately prior to UI composition and post-processing.

```
+--------------------------------------------------------------+
|                    RDR2.exe (Process Space)                  |
|                                                              |
|   +---------------------+        +-----------------------+   |
|   |  RAGE Render Graph  |        |  Game Camera / Engine |   |
|   +----------+----------+        +-----------+-----------+   |
|              |                               |               |
|              v                               v               |
|   +------------------------------------------------------+   |
|   |             rdr2-cbr.asi (CBR Interceptor)           |   |
|   |                                                      |   |
|   |  [Target Interceptor]  [Jitter Injector]  [LOD Bias] |   |
|   |          |                     |               |     |   |
|   |          +----------+----------+---------------+     |   |
|   |                     |                                |   |
|   |                     v                                |   |
|   |          [CBR Reconstruction Compute Pass]           |   |
|   |          (Sample 2x MSAA, History, Motion Vectors)   |   |
|   +---------------------+--------------------------------+   |
|                         |                                    |
|                         v                                    |
|   +------------------------------------------------------+   |
|   |          Graphics Driver Runtime (Vulkan / DX12)     |   |
|   +---------------------+--------------------------------+   |
|                         |                                    |
+-------------------------+------------------------------------+
                          |
                          v
        +-----------------------------------+
        |  NVIDIA Pascal GPU (GTX 1070 Ti)  |
        +-----------------------------------+
```

---

## 2. External System Interfaces

### 2.1 Graphics API Interface
- **Vulkan ICD:** Hooks into core Vulkan dispatch tables via `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr`. Intercepts:
  - `vkCreateImage`, `vkCreateImageView`
  - `vkCmdBeginRenderPass`, `vkCmdEndRenderPass`
  - `vkCmdDrawIndexed`, `vkCmdDraw`
  - `vkQueueSubmit`, `vkQueuePresentKHR`
- **DirectX 12 (D3D12):** Hooks virtual method tables (VMT) of `IDXGISwapChain3`, `ID3D12Device`, and `ID3D12GraphicsCommandList`.

### 2.2 Game Engine Hook Interface
- **ASI Loader Interface:** Standard entry point export (`DllMain`) matching ASI specifications for `dinput8.dll` / `version.dll` loaders.
- **Pattern Scanner / Signature Engine:** Scans RAGE memory space at startup to identify view/projection matrix addresses and camera uniform buffers.

### 2.3 User & Config Interface
- **Configuration File:** UTF-8 text file `cbr.ini` loaded at initial injection, with file-watcher hot reload.
- **In-Game Overlay:** ImGui rendering pipeline embedded into the active swapchain render pass.

---

## 3. High-Level Functional Requirements

| ID | Requirement Description | Priority | Status |
|---|---|---|---|
| **SRD-F-01** | **Target Interception & Viewport Redirection:** The system shall detect and intercept full-resolution (3840×2160) scene geometry passes via `vkCmdSetViewport` and `vkCmdSetScissor`, dynamically downscaling them to quarter resolution (1920×1080 2× MSAA) while leaving UI/HUD passes at native 4K. | High | **COMPLETE** |
| **SRD-F-02** | **Sampling Strategy Selection:** Supports mutually exclusive modes: **Strategy A** (`-0.5f * shiftDir` odd-frame horizontal viewport shift across primary & secondary CBs) and **Strategy B** (hardware `VK_EXT_sample_locations` with dynamic pipeline state & stationary viewport) with automatic Strategy A fallback when unsupported. | High | **COMPLETE** |
| **SRD-F-03** | **Texture MIP LOD Bias:** Applies `MipLodBias` (`-1.0f`) selectively to tiling (`REPEAT` / `MIRRORED_REPEAT`) mipmapped samplers (`Hooked_vkCreateSampler`), excluding shadow compare & `CLAMP_TO_EDGE` LUT/bloom chains. | High | **COMPLETE** |
| **SRD-F-04** | **Two-Stage, Zero-Copy & FP16 Reconstruction Pass:** Dispatches Stage 1 (`cbr_reconstruct[_fp16].comp` / `_quad.comp` with `kEnableICtCp` specialization, Zero-Copy `SAMPLED_BIT` direct binding, and Step-1 cached `cardinalLinear`) and standalone Stage 2 Guided Present (`cbr_guided_present[_fp16].comp` with luminance ratio + bounded `chromaDelta` + `addContrast` + fast Mode-0 barrier / `18×18` RCAS), supporting `8` debug modes (`0..7`). | High | **COMPLETE** |
| **SRD-F-05** | **Double-Buffered History Management:** The system shall maintain ping-pong full-resolution history buffers (Color, Depth, Motion Vectors) without causing GPU pipeline stalls. | High | **COMPLETE** |
| **SRD-F-06** | **Disocclusion Rejection & Safe Fallback:** The system shall detect disoccluded pixels via linearized depth delta testing (`depth_convention.h`) and extrapolate color from adjacent current-frame samples rather than reprojecting invalid history, preserving native sample values for active pixels. | High | **COMPLETE** |
| **SRD-F-07** | **AOB Camera Pattern Scanner:** Automated IDA-style signature scanner with RIP-relative address resolution and SEH memory protection to discover camera projection matrices dynamically. | High | **COMPLETE** |
| **SRD-F-08** | **Runtime Toggling, Hotkeys & Scoping:** Supports `F11`/`Insert` HUD telemetry (even when bypassed), `F9` live `DebugView` cycling (`0..7`, resetting history on return to `Normal`), `VelocityScaleX`/`Y`, `SetCbrEnabled()`, `ScopeSampleRateShading`, and `ShiftOnlyGeometryPasses`. | Medium | **COMPLETE** |
| **SRD-F-09** | **ABI Hardening, Barriers & Concurrency Safety:** Enforces compile-time ABI assertions (`imageExtent`, `ReconstructionPushConstants` `80` B, `CBRCameraUniforms` `160` B), `D24S8`/`D32S8` `0x6` transition barriers, ring-buffered UBOs (`4` slots), loader-lock-safe init (`DllMain`), and deadlock-free mutex acquisition. | High | **COMPLETE** |

---

## 4. Non-Functional System Requirements

### 4.1 Performance (SRD-NF-01)
- Reconstruction compute dispatch time must not exceed **2.0 ms** on a GTX 1070 Ti at 4K resolution.
- Target frame time reduction across the complete frame pipeline: **≥ 15%** in GPU-bound scenarios.

### 4.2 Memory Budget (SRD-NF-02)
- Core CBR VRAM allocation remains strictly **under 300 MB** (`237.30 MiB / 248.83 MB` at 4K via Item M-06 elimination of redundant auxiliary output targets):
  - History Buffer 0 & 1 (`3840×2160`, `RGBA16F`): $126.56\,\text{MiB}$ ($132.71\,\text{MB}$)
  - Depth History A & B (`3840×2160`, `R32F`): $63.28\,\text{MiB}$ ($66.36\,\text{MB}$)
  - Quarter-res 2× MSAA Color/Depth (`1920×1080`): $47.46\,\text{MiB}$ ($49.77\,\text{MB}$)
  - **Total Tracked 4K Core Footprint:** **$237.30\,\text{MiB}$ ($248.83\,\text{MB}$)** ($\le 300\,\text{MB}$ ceiling).

### 4.3 Reliability & Compatibility (SRD-NF-03)
- No crashes during resolution switching, window resizing, alt-tabbing, or display mode changes (Fullscreen, Borderless, Windowed).
- Graceful fallback: If hook initialization fails, the mod must unhook safely and allow RDR2 to run normally.

---

## 5. Hardware & Platform Baseline

### 5.1 Primary Discrete Baseline (4K Reconstruction)
- **Reference GPU:** NVIDIA GeForce GTX 1070 Ti (8 GB GDDR5, 256-bit bus, 256.3 GB/s bandwidth, Pascal GP104).
- **Driver Baseline:** NVIDIA Game Ready Driver 512.15 or newer.
- **Target Resolution:** 4K (3840×2160) reconstructed from 1080p quarter-resolution 2× MSAA.
- **Memory Overhead:** `237.30 MiB` (`248.83 MB`) core tracked 4K footprint.

### 5.2 Primary Integrated / APU Baseline (1080p Reconstruction)
- **Reference APU:** AMD Radeon Vega 7 (Ryzen 5 4600G / 5600G / 5600H / 5700U, GCN 5.0 Architecture, 7 CUs, 448 Stream Processors).
- **Memory Architecture:** Unified Memory Architecture (UMA) on Dual-Channel DDR4-3200 (~45–51.2 GB/s bandwidth).
- **Target Resolution:** 1080p (1920×1080) reconstructed from 540p ($960 \times 540$) quarter-resolution 2× MSAA (or `1×` spatial fallback).
- **Memory Overhead:** `59.33 MiB` (`62.21 MB`) core `2×` footprint (`73.17 MiB / 76.72 MB` tracked in `1×` mode with guide/present buffers).
- **Optimizations:** Stage 2 split into `cbr_guided_present[_fp16].comp` (with single-barrier Mode-0 fast path & `18×18` RCAS), `#ifdef CBR_USE_FP16` Rapid Packed Math, Zero-Copy `VkImageView` binding (`SAMPLED_BIT`), `kEnableICtCp` specialization dead-stripping, `cardinalLinear` depth caching, `ScopeSampleRateShading`, and `ShiftOnlyGeometryPasses`. Detailed in [`docs/AMD_VEGA_OPTIMIZATION.md`](AMD_VEGA_OPTIMIZATION.md).

### 5.3 System & Software
- **Operating System:** Windows 10 (64-bit, Build 19041+) / Windows 11.
- **Target Game Build:** *Red Dead Redemption 2* version 1436.28 and later.
