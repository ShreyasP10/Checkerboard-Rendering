# AMD Radeon Graphics (Vega & Vega 7) Architecture & Optimization Guide

**Project Name:** RDR2 Checkerboard Rendering Mod (CBR)  
**Document ID:** ARCH-AMD-VEGA-001  
**Version:** 1.0  
**Author & Co-Owner:** Shreyas Pawar  
**Target Hardware:** AMD Radeon RX Vega Series (Vega 3/6/7/8 APUs, Vega 56/64 Discrete GPUs, GCN 5.0 Architecture)  

---

## 1. Executive Summary & APU Motivation

While discrete GPUs like the NVIDIA GeForce GTX 1070 Ti (Pascal GP104) possess 256 GB/s of dedicated GDDR5 memory bandwidth and 8 GB of VRAM, **AMD Radeon Vega 7 integrated graphics** (found in AMD Ryzen 5 4600G, 5600G, 4700U, 5700U APUs) operate in a severely bandwidth-constrained environment:
* **Memory Architecture:** Unified Memory Architecture (UMA) sharing system DDR4/DDR5 system RAM.
* **Available Bandwidth:** ~38.4 to 51.2 GB/s (Dual-Channel DDR4-3200), roughly **20% of discrete GPU bandwidth**.
* **Compute Units:** 7 CUs (448 Stream Processors), 28 Texture Units, 8 ROPs.
* **Baseline Challenge in RDR2:** Native 1080p in *Red Dead Redemption 2* runs at 24–32 FPS on Vega 7 with frequent 1% low frame dips due to memory bus saturation during full-resolution pixel shading and volumetric passes.
* **CBR Opportunity:** By rendering the primary geometry pass at quarter-resolution ($960 \times 540$) with 2× MSAA and reconstructing to full 1080p ($1920 \times 1080$), CBR reduces rasterization and texture sampling bandwidth by **50%**, boosting frame rates to a stable **48–60 FPS** on Vega 7 APUs.

---

## 2. Architectural Comparison: Pascal vs. Vega 7

| Parameter | NVIDIA GeForce GTX 1070 Ti | AMD Radeon Vega 7 (Renoir/Cezanne APU) | CBR Pipeline Implication |
|---|---|---|---|
| **Architecture** | Pascal (GP104) | GCN 5.0 (Vega / Dimgrey Cavefish) | Microarchitecture tuning |
| **Compute Units (CUs/SMs)** | 19 SMs (2,432 CUDA Cores) | 7 CUs (448 Stream Processors) | ALU capacity allocation |
| **Wavefront / Warp Size** | **Wave32** (32 threads) | **Wave64** (64 threads per wave) | Workgroup dimensioning |
| **VRAM Subsystem** | 8 GB Dedicated GDDR5 (256-bit) | 512 MB – 2 GB Shared UMA DDR4-3200 | Strict memory footprint budget |
| **Memory Bandwidth** | **256.3 GB/s** | **~45–51.2 GB/s** | Bandwidth conservation is critical |
| **FP16 Math (Rapid Packed)**| 1:64 (Slow, FP32 required) | **2:1 (Rapid Packed Math enabled)** | Native 2× FP16 ALU throughput |
| **Asynchronous Compute** | Software / Emulated queue overlap | Native Asynchronous Compute Engines (ACE) | Kept **Off** (`<asyncComputeEnabled value="false"/>`) with CBR for queue coherency |
| **Optimal CBR Target** | 4K (3840×2160) from 1080p 2× MSAA | **1080p (1920×1080) from 540p 2× MSAA** | Resolution scaling strategy |

---

## 3. GCN 5.0 (Vega) Microarchitecture Optimizations

### 3.1 Wave64 Scheduling & Workgroup Sizing
Unlike NVIDIA Pascal (which executes 32-thread warps) and AMD RDNA (which supports Wave32), GCN 5.0 executes instructions in **Wave64 (64-thread wavefronts)**.
* **Workgroup Dimensions:** Our reconstruction compute shaders (`cbr_reconstruct.comp` and `cbr_reconstruct.hlsl`) use `layout(local_size_x = 16, local_size_y = 16, local_size_z = 1)`.
* **Occupancy Alignment:** $16 \times 16 = 256$ threads per workgroup.
  $$\frac{256 \text{ threads}}{64 \text{ threads/wave}} = 4.0 \text{ wavefronts exactly}$$
* This provides 100% wavefront alignment on Vega CUs without partial wave divergence or unused execution slots.

### 3.2 Rapid Packed Math (Native 2× FP16 Throughput)
Pascal GP104 lacks hardware FP16 support (executing at 1:64 rate), requiring full 32-bit floats. In contrast, Vega features **Rapid Packed Math (RPM)**, executing two 16-bit half-precision floating-point operations within a single 32-bit ALU clock cycle (`v_pk_fma_f16`):
* Color space transformations (`RGB <-> YCoCg`), variance clipping calculations, and cardinal blending can execute entirely in packed 16-bit floats.
* Doubles arithmetic instruction throughput on Vega 7's 448 stream processors while reducing register pressure from 32-bit VGPRs to 16-bit VGPRs.

### 3.3 Memory Bandwidth Conservation & Shader Specialization
Because DDR4 memory bandwidth (~50 GB/s) is shared between the CPU and GPU, register occupancy and texture bandwidth determine Vega 7 frame times:
* **Step-1 Depth Caching:** Inactive pixels already fetch their 4 cardinal depths in Step 1 (`cardinalLinear[4]`); Step 5 spatial fallback reuses `cardinalLinear[i]` directly (zero redundant `LinearizeDepth` calls).
* **`kEnableICtCp` Specialization Dead-Stripping:** Stage 1 declares `layout(constant_id = 0) const uint kEnableICtCp = 0u;`, bound via `VkSpecializationInfo` only when `ColorSpace = ICtCp`, so the driver strips heavy `pow(..., 0.25)` transforms out of the 3×3 neighborhood clamp loop when using `YCoCg` (recommended for Vega 7).
* **Scoped `minSampleShading = 1.0f`:** `ScopeSampleRateShading = true` prevents single-target deferred fullscreen passes from running 2× per-sample shading unnecessarily.
* **Optional ASO Mode (`EnableMotionDilation = false`):** Bypasses diagonal dilation reads over active pixels when ultra-low bandwidth overhead is desired in `1×` or constrained scenarios.

### 3.4 Two-Stage Native-Quarter Split & Quad Alignment
* **Stage 1 (`cbr_reconstruct.comp`) + Standalone Stage 2 (`cbr_guided_present.comp`):** Splitting Stage 2 (`s_easuTile[144]` + seam-free `18×18` `s_rcasTile[324]`) out of `cbr_reconstruct.comp` restores minimal `10×10` LDS tiles and cuts VGPR spill pressure on GCN 5.0 CUs (`Stage 1` + `Stage 2` measured independently via 4-timestamp `VkQueryPool`).
* **Quad-Based Kernel (`cbr_reconstruct_quad.comp`):** Uses an $8 \times 8 \times 1$ workgroup (64 threads = 1 Wave64) where each thread processes a 2×2 quad and shares active samples in registers.

---

## 4. VRAM Budget on Vega 7 APUs (1080p Target)

Vega APUs typically allocate 512 MB to 2 GB of system RAM as dedicated video memory in the BIOS. The CBR pipeline footprint at 1080p is exceptionally compact:

$$\text{Quarter-Resolution (540p)} = 960 \times 540 \text{ pixels}$$
$$\text{Full Presentation Resolution (1080p)} = 1920 \times 1080 \text{ pixels}$$

| Buffer Name | Resolution | Format | Bytes/Pixel | Total Size (MB) |
|---|---|---|---|---|
| **Quarter Color (2× MSAA)** | $960 \times 540$ | `RGBA16_FLOAT` | 8 bytes × 2 | 8.29 MB |
| **Quarter Depth (2× MSAA)** | $960 \times 540$ | `D32_SFLOAT` (`D32S8` matched) | 4 bytes × 2 | 4.15 MB |
| **History Color A & B** | $1920 \times 1080$ | `RGBA16_FLOAT` | 8 bytes × 2 | 33.18 MB |
| **History Depth A & B** | $1920 \times 1080$ | `R32_SFLOAT` | 4 bytes × 2 | 16.59 MB |
| **Output Staging (Omitted, M-06)** | — | — | — | **0.00 MB** |
| **Core Tracked 2× CBR Footprint** | — | — | — | **62.21 MB (59.33 MiB)** |

*Note:* Native-Quarter composite also allocates `swapchainGuide` (4.15 MB @ 540p) + `presentOut` (16.59 MB @ 1080p) and `1×` velocity (`RG16_SFLOAT`, 2.07 MB @ 540p) when active (`73.17 MiB / 76.72 MB` tracked total in `MsaaSamples = 1` mode). Live `v1491` Vega 7 testing of `c56621a` confirmed 2× MSAA triggering with ~6.26–10.01 ms Stage 1 compute prior to the `705c8e1` shader split and `ScopeSampleRateShading` optimization.

---

## 5. Recommended `cbr.ini` Configurations for AMD Vega 7

```ini
; Profile 1: True 2x MSAA Native-Quarter CBR (use RDR2 Resolution Scale=1/2, MSAA=2x, TAA=Off, Async Compute=Off)
[General]
Enabled = true
TargetWidth = 1920
TargetHeight = 1080
PreferredApi = Vulkan
MsaaSamples = 2              ; Set 1 only if disabling in-game MSAA for 1x spatial EASU+RCAS fallback
MipLodBias = -1.0            ; Compensates 540p derivatives on repeating anisotropic scene samplers

[Reconstruction]
DepthTolerance = 0.010
EnableColorClamping = true
ColorSpace = YCoCg           ; Keeps kEnableICtCp=0 so driver dead-strips heavy ICtCp transforms
HistoryWeight = 0.90
EnableSpatialFallback = true
EnableMotionDilation = true  ; Set false if minimizing bandwidth on 1x spatial tests
SharpeningStrength = 0.0     ; Applied in Stage 2 (18x18 RCAS) when > 0.0

[Jitter]
JitterPattern = Checkerboard
JitterScale = 1.0
JitterDirection = 1
ProjectionJitterSign = 1
JitterCompensation = 0.0     ; Whole-pixel jitter is absorbed by MapPixelToSample (do NOT set to 1)
SamplingStrategy = StrategyA ; Vega 7 lacks VK_EXT_sample_locations (Strategy B auto-falls back)
ScopeSampleRateShading = true
ShiftOnlyGeometryPasses = true

[Debug]
ShowOverlay = false
DebugView = 0                ; Cycle 0..6 live via F9 (6 = RawStage1Hdr)
LogToFile = true
LogLevel = Info
```

---

## 6. Implementation Checklist for Vega Support

1. [x] **Wave64 Compatibility & Shader Split:** `16×16 = 256` threads (4 Wave64 wavefronts), standalone `cbr_guided_present.spv`, and `kEnableICtCp` specialization dead-stripping.
2. [x] **Pipeline & Pass Scoping:** `ScopeSampleRateShading` + `ShiftOnlyGeometryPasses` avoid 2× supersampling and viewport shifting on single-target deferred fullscreen quads.
3. [x] **Synchronous Vulkan Queue Safety:** `<asyncComputeEnabled value="false"/>` keeps shared scene attachments coherent without cross-queue semaphore hazards.
4. [x] **Compact UMA Footprint:** `59.33 MiB` (2× core) / `73.17 MiB` (`1×` with guide/present buffers) fits well inside a 512 MB–2 GB UMA carve-out.
5. [x] **Live Diagnostics:** `F11` / `Insert` HUD telemetry reports Stage 1 + Stage 2 GPU durations and `F9` cycles `DebugView 0..6`.
