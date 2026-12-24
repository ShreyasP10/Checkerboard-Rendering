# Contributing to RDR2 Checkerboard Rendering Mod (CBR)

Thank you for your interest in contributing to the **RDR2 Checkerboard Rendering Mod** project! This project aims to recreate the PlayStation 4 Pro checkerboard rendering pipeline in *Red Dead Redemption 2* for PC, with a special focus on Pascal GPUs such as the NVIDIA GeForce GTX 1070 Ti.

---

## 🛠️ Areas Needing Contribution

1. **RAGE Engine Reverse Engineering:**
   - Identifying view-projection matrix uniform buffer addresses across RDR2 game versions.
   - Tracing velocity/motion vector render targets or vertex/pixel shader outputs.
   - Verifying the status and function of `PostFX::g_CheckerBoardEnable` in game memory.
2. **Graphics API Hooking (Vulkan & DX12):**
   - Hooking swapchain presentation, render passes, and sub-allocated memory targets.
   - Robust MinHook integration that co-exists peacefully with other popular mods (ScriptHookRDR2, LML, ReShade).
3. **Compute Shader Optimization:**
   - Tuning the reconstruction compute shader for Pascal GP104 hardware (optimizing shared memory tiling, register pressure, wave occupancy).
   - Refining temporal disocclusion detection and YCoCg neighborhood color clamping to eliminate ghosting on moving edges.
4. **Testing & Validation:**
   - Benchmarking frame-time deltas and VRAM utilization on different GPU architectures.

---

## 📋 Code Guidelines & Style

- **Language Standard:** C++20 (`-std=c++20`, warnings clean under MinGW `-Wall -Wextra -Wpedantic -Wshadow -Werror`).
- **Shaders:** GLSL 4.50 / `#version 450` (`#ifdef CBR_USE_FP16` targeting `--target-env vulkan1.1` when enabled) and HLSL (Shader Model 6.0, plus SM 6.2 FP16 `cs_6_2 -enable-16bit-types` variants and the `CBR_FSR2_TEMPORAL` reactive-mask compile).
- **Testing & CI Standards:** All PRs must satisfy [`docs/TESTING_AND_CI_GUIDE.md`](docs/TESTING_AND_CI_GUIDE.md) (`cbr_tests`, `cbr_engine_tests`, `cbr_vulkan_headless` on Lavapipe + `VK_LAYER_KHRONOS_validation`, `cbr_dx12_warp` on Microsoft WARP with 0 `ID3D12InfoQueue` ERROR/CORRUPTION messages, `check_shader_mapping.py`, `audit_verify.py`, MinGW syntax check, and Windows SDK `dxc.exe` SM 6.0/SM 6.2 compiles) and the 7-point checklist in [`docs/ENGINEERING_STANDARDS.md`](docs/ENGINEERING_STANDARDS.md).
- **Naming Conventions:**
  - Classes and Structs: `PascalCase` (e.g., `RenderTargetManager`)
  - Functions and Methods: `PascalCase` or `camelCase` (consistent within modules)
  - Member Variables: `m_camelCase` (e.g., `m_frameIndex`)
  - Constants and Macros: `UPPER_SNAKE_CASE` (e.g., `CBR_MAX_HISTORY_BUFFERS`)
- **Documentation:** Maintain clear comments explaining non-trivial rendering mathematics, matrix operations, and hooking logic.

---

## 🔒 Safety and Anti-Cheat Policy

- **Strictly Offline:** All code and hooks developed in this repository are strictly intended for single-player / story mode.
- Any pull requests, code, or features designed to bypass anti-cheat systems or facilitate online multiplayer injection will be immediately rejected and closed.

---

## 🤝 Collaborators & Maintainers

- **Shreyas Pawar** – Project Lead & Co-Owner
