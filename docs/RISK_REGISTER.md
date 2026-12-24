# Risk Register (RISK_REGISTER)

**Project Name:** RDR2 Checkerboard Rendering Mod (CBR)  
**Document ID:** RISK-RDR2CBR-001  
**Version:** 1.0  
**Author & Co-Owner:** Shreyas Pawar  
**Date:** September 2026  

---

## 1. Risk Assessment Methodology

Risks are assessed using a standard $5 \times 5$ Probability versus Impact matrix:

$$\text{Risk Score} = \text{Probability (1–5)} \times \text{Impact (1–5)}$$

- **Critical (Score 16–25):** Immediate blocker; requires primary architecture fallback.
- **High (Score 10–15):** Major obstacle; requires active mitigation strategy.
- **Medium (Score 5–9):** Manageable issue; monitor and mitigate.
- **Low (Score 1–4):** Minor operational friction; address during normal polish.

---

## 2. Risk Matrix & Summary Table

| Risk ID | Category | Description | Prob (1-5) | Imp (1-5) | Score | Severity | Mitigation Status |
|---|---|---|---|---|---|---|---|
| **RSK-01** | Technical | RAGE internal motion vectors are inaccessible or require axis/alignment matching. | 4 | 5 | **20** | **Critical** | **MITIGATED (Vulkan)** (per-sample `R16G16_SFLOAT` velocity + shifted `velCoord` + `VelocityScaleX`/`Y`; camera fallback gated) |
| **RSK-02** | Technical | RAGE render target allocation calls use custom heap allocators bypassing standard API hooks. | 3 | 4 | **12** | **High** | **MITIGATED** (Detoured `vkCmdSetViewport`/`vkCmdSetScissor`/`vkCmdEndRenderPass` + primary & secondary CBs) |
| **RSK-03** | Technical | Pascal/Vega memory bandwidth overhead erases quarter-res frame-time savings. | 3 | 4 | **12** | **High** | **ACTIVE / PARTIALLY MITIGATED** (Stage-2 split, Zero-Copy `VkImageView` binding, `#ifdef CBR_USE_FP16`, `ScopeSampleRateShading`, and `1×` EASU mode; see [`AMD_VEGA_OPTIMIZATION.md`](AMD_VEGA_OPTIMIZATION.md)) |
| **RSK-04** | Technical | Hair and foliage dithering in RDR2 clashes with subpixel checkerboard patterns. | 4 | 3 | **12** | **High** | **MITIGATED** (Early pass before native TAA + YCoCg variance clipping) |
| **RSK-05** | Platform | RDR2 title updates alter memory layout, invalidating hook patterns and offsets. | 4 | 3 | **12** | **High** | **MITIGATED** (AOB pattern scanner with SEH safe bounds) |
| **RSK-06** | Legal/Policy | Accidental loading into Red Dead Online triggers BattlEye or Rockstar anti-cheat ban. | 2 | 5 | **10** | **High** | Active Warning & Offline Check |
| **RSK-07** | Quality | Temporal ghosting on rapid camera cuts or fast horse traversal. | 3 | 3 | **9** | **Medium** | **MITIGATED** (Unconditional variance clipping $\mu \pm 1.25\sigma$ + linearized depth disocclusion) |
| **RSK-08** | Performance | Compute shader register spilling degrades occupancy on Pascal GP104. | 2 | 3 | **6** | **Medium** | **MITIGATED** (≤32 VGPR design, 16×16 and 8×8 workgroups) |
| **RSK-09** | Technical | Vulkan headerless ABI struct padding mismatch on untrusted pointers. | 2 | 4 | **8** | **Medium** | **MITIGATED** (Static assert on `imageExtent` byte offset 44/28 + `sType` validation) |
| **RSK-10** | Reliability | Data race on render dimensions / singleton mutex lock inversion deadlock. | 2 | 4 | **8** | **Medium** | **MITIGATED** (`m_initialized` written in `unique_lock`, `JitterManager` acquires config before mutex) |
| **RSK-11** | Performance | Disk I/O flush on render thread causing micro-stutter / dropped frames. | 2 | 3 | **6** | **Medium** | **MITIGATED** (Logger `flush()` restricted to Warning & Error levels only) |
| **RSK-12** | Security | Windows 11 CET / CFG incompatibility with x64 MinHook dynamic trampolines. | 2 | 4 | **8** | **Medium** | **MITIGATED** (`/guard:cf` enabled, `/CETCOMPAT:NO` explicitly set, trampoline RWX safe) |
| **RSK-13** | Security | Late-loaded anti-cheat or online multiplayer modules during active session. | 2 | 5 | **10** | **High** | **MITIGATED** (Periodic present-time module check every 300 frames with auto self-disable) |
| **RSK-14** | Technical | RAGE DX12 resource states/formats differ from Vulkan assumptions (unknown `StateBefore`, non-`R16G16B16A16_FLOAT` FSR 2 output, quarter-sized attachments), corrupting barriers or the history copy. | 3 | 4 | **12** | **High** | **MITIGATED BY DESIGN, LIVE VALIDATION PENDING** (tracked-state-only barriers fail open before any barrier is recorded; output desc + format validated pre-dispatch; capture gate arms only on matching 2× MSAA attachments — see [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md)) |

---

## 3. Detailed Risk Analysis & Mitigation Strategies

### RSK-01: Inaccessible Internal Motion Vectors
- **Root Cause:** RDR2 computes motion vectors internally for its native TAA pass, but does not expose an accessible render target name or uniform buffer binding.
- **Impact:** Without accurate per-pixel velocity, moving objects (horses, NPCs, trees) will exhibit severe ghosting, smearing, and trailing artifacts.
- **Current Primary Mitigation (`R16G16_SFLOAT` Per-Sample + Aligned Lookup):** `hooks_vulkan.cpp` captures RAGE 8's 2×/4× MSAA `R16G16_SFLOAT` (`fmt=83`) velocity target into `res.velocity` allocated at `dims.msaaSamples` (sampled per-sample via `sampler2DMS` / `texelFetch(..., sampleIdx)`; `vkCmdResolveImage` only on the 1× spatial path), Stage 1 reads `velCoord = MapPixelToSample(motionCoord, frameParity).quarter`, and `VelocityScaleX`/`VelocityScaleY` allow live sign/scale tuning in `cbr.ini`.
- **Fallback Strategy (Optional Gated):** Camera ViewProj depth unprojection (`binding = 7` / `b1`) remains behind `CameraMatrixVerified = false` until exact RAGE camera matrix offsets are verified per patch.

---

### RSK-02: Bypassing Standard API Hook Calls
- **Root Cause:** RAGE engine frequently sub-allocates from large contiguous memory pools (`VkDeviceMemory` or ID3D12Heap) rather than calling `vkCreateImage` or `CreateCommittedResource` individually.
- **Impact:** Hooking standard creation functions will fail to detect individual render targets.
- **Mitigation Strategy:**
  - Hook at the render pass and descriptor set binding level (`vkCmdBeginRenderPass`, `vkCmdBindDescriptorSets`, `vkCmdSetViewport`).
  - Identify render targets by their bind slots, format descriptors, and viewport dimensions ($3840 \times 2160$) rather than initial allocation calls.

---

### RSK-03: Pascal Memory Bandwidth Saturation
- **Root Cause:** The GTX 1070 Ti features 256 GB/s memory bandwidth. Reading multiple full-resolution history buffers (Color, Depth, Motion) during the reconstruction pass could incur heavy memory bus latency.
- **Impact:** Frame-time savings from quarter-resolution rendering might be partially consumed by memory transfer overhead.
- **Mitigation Strategy:**
  - Pack history formats efficiently: Color history in `B10G11R11_UFLOAT` or `RGBA8_UNORM` instead of `RGBA16F` if precision allows.
  - Employ $18 \times 18$ threadgroup shared memory tiling to cache texture reads across warps, reducing global memory transactions by up to 72%.

---

### RSK-04: Alpha Foliage & Hair Dithering Conflicts
- **Root Cause:** RDR2 uses screen-door stippling/dithering for hair cards and leaf transparencies. Checkerboard sampling can alias with this dithering pattern, creating stippling moiré or checkerboard tooth artifacts.
- **Impact:** Visible grid artifacts on horse manes, tails, and forest canopies.
- **Mitigation Strategy:**
  - Apply a bilateral spatial resolve filter specifically to pixels marked with high depth variance or high-frequency luminance variance.
  - Apply the reconstruction pass *before* the game's native TAA pass so that TAA can smooth out remaining subpixel stipple patterns.

---

### RSK-05: Title Updates & Memory Pattern Invalidation
- **Root Cause:** Rockstar occasionally updates RDR2 game executables, changing function offsets and memory signatures.
- **Impact:** Mod fails to inject or crashes on game startup after an update.
- **Mitigation Strategy:**
  - Utilize robust wildcard byte pattern scanning (AOB scanning) rather than hardcoded static memory offsets.
  - Implement version verification on startup; if signatures fail to resolve, gracefully log the error to `cbr.log` and disable hooks without crashing the host process.

---

### RSK-06: Anti-Cheat & Red Dead Online Interference
- **Root Cause:** RDR2 includes Red Dead Online with anti-cheat monitoring. Injecting DLLs into online sessions can cause permanent account bans.
- **Impact:** User account sanctions from Rockstar Games.
- **Mitigation Strategy:**
  - Hardcode an active session state check: If network/multiplayer session flags are detected in game memory, the mod immediately self-terminates and unhooks all functions.
  - Display prominent warnings in the documentation and in-game ImGui overlay indicating the mod is strictly for Single Player / Story Mode.

---

### RSK-12: Control Flow Guard (CFG) & Shadow Stack (CET) Trampoline Incompatibility
- **Root Cause:** MinHook creates dynamic x64 machine-code trampolines in allocated pages. Windows 11 hardware-enforced CET shadow stack marks non-CET landing pad trampolines as violations if `/CETCOMPAT` is enabled.
- **Impact:** Process termination with `STATUS_GUARD_PAGE_VIOLATION` on CET-enabled Windows 11 systems.
- **Mitigation Strategy:**
  - Build configuration explicitly compiles with `/guard:cf` for compiler direct-call validation while disabling `/CETCOMPAT:NO` at the linker level.
  - Validated on Windows 11 with Kernel-mode Hardware-enforced Stack Protection: running with `/CETCOMPAT:NO` ensures the OS loader allows MinHook trampolines while retaining full CFG compiler guard integrity.

---

### RSK-13: Late-Loaded Anti-Cheat Modules Post-Session Initialization
- **Root Cause:** Rockstar Games Services or anti-cheat monitoring modules may be dynamically loaded after the game process enters an online multiplayer lobby, long after ASI initialization.
- **Impact:** Undetected online play resulting in potential account flags.
- **Mitigation Strategy:**
  - `CBREngine::OnPostPresent` executes a lightweight periodic scan (`CheckAntiCheatModules()`) every 300 frames (~5 seconds at 60 FPS).
  - If any blacklisted module (`BEClient_x64.dll`, `EasyAntiCheat_x64.dll`, `EOSOVH-Win64-Shipping.dll`, etc.) or launch argument is discovered, CBR immediately unloads history buffers and invokes `SetEnabled(false)` permanently for the remainder of the process lifetime.

### RSK-14: RAGE DX12 State/Format Divergence From Vulkan Assumptions
- **Root Cause:** D3D12 requires exact `StateBefore` values and format-identical copies, unlike Vulkan layout transitions; RAGE 8 DX12 resource creation (custom pools, FSR 2 typeless formats, possible quarter-sized MSAA targets) is not yet live-verified.
- **Impact:** Debug-layer corruption errors, a history feedback mismatch, or silent fail-open (native rendering) if validation rejects the game's actual formats/states.
- **Mitigation Strategy:**
  - Thread-safe state tracker (`Dx12ResourceStateTracker`) fed by creation + `ResourceBarrier` hooks; unknown states abort dispatch *before* any barrier is emitted.
  - FSR 2 output validated through its resource desc (dims + `R16G16B16A16_FLOAT` copy compatibility); typeless depth mapped to SRV formats; missing masks bound to 1×1 dummies.
  - Internal fence drains bounded (≤2 s) before resize teardown; per-frame descriptor/CBV/query rings are reused only after fence retirement.
  - Headless WARP suite (`cbr_dx12_warp`) gates typeless SRVs, barrier round-trips, temporal/MSAA dispatch, and resize at 0 validation errors; remaining live checks are listed in [`DX12_IMPLEMENTATION.md`](DX12_IMPLEMENTATION.md).
