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
* **Baseline Challenge in RDR2:** On the Ryzen 5 5600H + Radeon Vega 7 laptop (`ASUS M1603QA`), vanilla 1080p renders near **~17–21 FPS** (`~50 ms/frame`, `SYSTEM_AND_GAME_STATS.md`) because full-resolution deferred lighting, volumetrics, and 512 MB UMA spills saturate the shared DDR4 memory controller.
* **CBR Opportunity & Bandwidth Trade-Off:** Rendering at quarter-resolution ($960 \times 540$) cuts shaded fragments by 50% (2× MSAA) or 75% (1× spatial), which is a large net speedup on high-bandwidth discrete GPUs (GTX 1070 Ti at 4K) or in 1× spatial mode (`cbr_reconstruct_1x.spv`). Under **2× MSAA deferred CBR at 1080p on Vega 7**, RAGE 8 still pays 2× MSAA G-Buffer/D32S8/velocity bandwidth across shared ~51.2 GB/s DDR4 (~17.2–22.5 FPS measured live on historical commit `e9b54bc`), so Stage-1 Zero-Copy (`zeroCopy=1`) and explicit FP16 (`fp16=1`) focus on minimizing extra DDR4 copies and shader ALU pressure while preserving clean 2× checkerboard visual fidelity.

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

### 3.2 Rapid Packed Math (`#ifdef CBR_USE_FP16`, Implemented in `a231f34`)
Pascal GP104 lacks native fast FP16 throughput (1:64 rate), whereas GCN 5.0 features **Rapid Packed Math (RPM)**, executing two 16-bit operations per ALU cycle (`v_pk_fma_f16`):
* **Explicit Mixed-Precision Shaders (`cbr_reconstruct_fp16.spv`, `cbr_reconstruct_1x_fp16.spv`, `cbr_guided_present_fp16.spv`):** Compiled with `--target-env vulkan1.1 -DCBR_USE_FP16=1` (`GL_EXT_shader_explicit_arithmetic_types_float16`) and loaded dynamically whenever `Hooked_vkCreateDevice` verifies physical device `shaderFloat16` support (with automatic fallback to FP32 `.spv` on GPUs like Pascal).
* **FP16 vs. FP32 Split:** Color transforms (`YCoCg`, `ICtCp`, sRGB curve approximations), variance clamping, Decima gradient weights, `s_auxTile[324]` / `s_rcasTile[324]` LDS storage (`packHalf2x16`), and Stage-2 luminance/chroma ratio math run in packed `float16_t` (inputs clamped `<= 65000.0` to prevent HDR overflow), while screen UVs, `LinearizeDepth`, Reversed-Z disocclusion ratios, `m1`/`m2` moment sums, and ViewProj matrix unprojection stay in full 32-bit `float`.

### 3.3 Memory Bandwidth Conservation & Zero-Copy Binding
Because DDR4 memory bandwidth (~50 GB/s) is shared between the CPU and GPU, eliminating redundant copies and texture reads directly governs Vega 7 frame times:
* **Zero-Copy Stage-1 Direct View Binding (`zeroCopy=1`):** Because RDR2's 540p `hdrColor` (`0x1F`) and `D32S8` depth (`0x27`) already carry `VK_IMAGE_USAGE_SAMPLED_BIT` (`0x4`), Stage 1 caches `VkImageView`s keyed by `(VkImage, format, aspectMask)` via `GetOrCreateCachedVulkanImageView`, transitions game images directly around Stage 1, and skips both full-frame 2× `CopyImageRegion` DDR4 transfers (`CopyImageRegion` stays active as an automatic fallback if `SAMPLED_BIT` is missing).
* **Step-1 Depth Caching & Cardinal Reuse:** Inactive pixels already fetch their 4 cardinal depths in Step 1 (`cardinalLinear[4]` with `bool cardinalValid[4]`); Step 5 spatial fallback reuses `cardinalLinear[i]` directly (zero redundant `LinearizeDepth` calls).
* **`kEnableICtCp` Specialization Dead-Stripping:** Stage 1 declares `layout(constant_id = 0) const uint kEnableICtCp = 0u;`, bound via `VkSpecializationInfo` only when `ColorSpace = ICtCp`, so the driver strips heavy `pow(..., 0.25)` transforms out of the 3×3 neighborhood clamp loop when using `YCoCg` (recommended for Vega 7).
* **Scoped `minSampleShading = 1.0f`:** `ScopeSampleRateShading = true` limits forced per-sample shading to depth-writing / MRT / A2C / HDR-2× pipelines, keeping single-target non-depth fullscreen quads at `1×`.
* **Optional ASO Mode (`EnableMotionDilation = false`):** Bypasses diagonal dilation reads over active pixels when ultra-low bandwidth overhead is desired in `1×` or constrained scenarios.

### 3.4 Two-Stage Native-Quarter Split & Quad Alignment
* **Stage 1 (`cbr_reconstruct[_fp16].comp`) + Standalone Stage 2 (`cbr_guided_present[_fp16].comp`):** Splitting Stage 2 out of Stage 1 trims Stage-1 LDS back to `10×10` tiles and cuts VGPR spills on GCN 5.0 CUs (`Stage 1` + `Stage 2` measured independently via 4-timestamp `VkQueryPool`).
* **Single-Barrier Stage-2 Mode-0 Fast Path:** When `SharpeningStrength <= 0.0`, `cbr_guided_present.comp` preloads only `s_auxTile[324]` (`toneH`) and writes directly to `presentOut` with 1 barrier (skipping apron guide fetches, `s_rcasTile[324]`, and the second barrier), while preserving Stage-1 high-frequency chroma (`chromaDelta`) and shadow contrast (`addContrast`).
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

*Note:* Native-Quarter composite also allocates `swapchainGuide` (4.15 MB @ 540p) + `presentOut` (16.59 MB @ 1080p) and velocity (`RG16_SFLOAT` × `dims.msaaSamples`, sampled per-sample via `sampler2DMS`: 2.07 MB/sample @ 540p → 2.07 MB at 1×, 4.15 MB at 2×) when active (`73.17 MiB / 76.72 MB` tracked total in `MsaaSamples = 1`; `75.14 MiB / 78.79 MB` at `MsaaSamples = 2`). Live `e9b54bc` Vega 7 testing measured `S1 = 3.70–6.13 ms` and `S2 = 2.38–2.61 ms` (~17.2–22.5 FPS vs native ~20 FPS, `samplersBiased = 16/49`, `pso2x = 408(shaded=395,excl=13,staticVp=0)`). Live capture of commit `04f37c2` (`zeroCopy=1`, `fp16=1`, Strategy A `-0.5f * shiftDir` sign fix, Stage-2 chroma/contrast transfer, and per-sample `sampler2DMS` velocity) is the next measurement gate; on ~51.2 GB/s Vega 7 DDR4, `MsaaSamples = 1` spatial EASU+RCAS or in-game AMD FSR 2 remains higher-FPS than 2× MSAA deferred CBR at 1080p.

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
MipLodBias = -1.0            ; Compensates 540p derivatives on repeating tiling scene samplers
InterceptFsr2 = false        ; Keep RDR2's native FSR 2 unless testing CBR-in-place-of-FSR2

[Reconstruction]
DepthTolerance = 0.010
EnableColorClamping = true
ColorSpace = YCoCg           ; Keeps kEnableICtCp=0 so driver dead-strips heavy ICtCp transforms
HistoryWeight = 0.90
EnableSpatialFallback = true
EnableMotionDilation = true  ; Set false if minimizing bandwidth on 1x spatial tests
SkipStage2Guide = false      ; true = composite reconstructed output without the RAGE swapchain guide
SharpeningStrength = 0.20    ; Stage 2 18x18 RCAS (set 0.0 for fastest single-barrier Mode-0 composite)
VelocityScaleX = 1.0         ; Live axis sign/scale override without shader rebuild
VelocityScaleY = 1.0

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
DebugView = 0                ; Cycle 0..7 live via F9 (6 = RawStage1Hdr, 7 = SampleDiff)
LogToFile = true
LogLevel = Info
```

---

## 6. Implementation Checklist for Vega Support

1. [x] **Wave64 Compatibility & Shader Split:** `16×16 = 256` threads (4 Wave64 wavefronts), standalone `cbr_guided_present[_fp16].spv`, and `kEnableICtCp` specialization dead-stripping.
2. [x] **Explicit FP16 & Zero-Copy (`a231f34`..`438657a`):** Mixed-precision `#ifdef CBR_USE_FP16` (`float16_t` color/RCAS paths + `packHalf2x16` LDS tiles) and Zero-Copy `SAMPLED_BIT` Stage-1 `VkImageView` binding (`zeroCopy=1`).
3. [x] **Pipeline & Pass Scoping:** `ScopeSampleRateShading`, `ShiftOnlyGeometryPasses`, secondary CB support, and selective `Hooked_vkCreateSampler` LOD bias.
4. [x] **Synchronous Vulkan Queue Safety:** `<asyncComputeEnabled value="false"/>` keeps shared scene attachments coherent without cross-queue semaphore hazards.
5. [x] **Compact UMA Footprint:** `59.33 MiB` (2× core) / `73.17 MiB` (`1×` with guide/present buffers) fits inside a 512 MB–2 GB UMA carve-out.
6. [x] **Live Diagnostics:** `F11` / `Insert` HUD telemetry reports Stage 1 + Stage 2 GPU durations (`S1`/`S2`) and `F9` cycles `DebugView 0..7` (including Mode `7` `SampleDiff` verification).
