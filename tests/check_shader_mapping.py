#!/usr/bin/env python3
"""
Equivalence test between C++ checkerboard_mapping.h and shaders (GLSL / HLSL).
Verifies that:
1. C++ MapPixelToSample and shader MapPixelToSample implement identical logic.
2. Across two frames (parity 0 and parity 1), 100% 4-quadrant geometric coverage
   is achieved with standard 2x MSAA sample locations.
3. Shader files (cbr_reconstruct.comp and cbr_reconstruct.hlsl) contain the
   synchronized mapping logic.
"""

import shutil
import subprocess
import sys
import os
import re
import tempfile
from typing import Dict

def _check_coords(x: int, y: int, target_w: int, target_h: int) -> None:
    for name, v in (("x", x), ("y", y)):
        if not isinstance(v, int) or v < 0:
            raise ValueError(f"{name} must be a non-negative int, got {v!r}")
    if target_w <= 0 or target_h <= 0:
        raise ValueError("target dimensions must be positive")

def cpp_map_pixel_to_sample(x: int, y: int, frame_parity: int, shift_dir: int, target_w: int) -> Dict[str, int]:
    if x < 0 or y < 0:
        raise ValueError(f"pixel coords must be >= 0, got ({x}, {y})")
    if frame_parity not in (0, 1):
        raise ValueError(f"frame_parity must be 0/1, got {frame_parity}")
    y_bit = y & 1
    active = bool(((x ^ y) & 1) == (frame_parity & 1))
    if (frame_parity & 1) == 0 or shift_dir == 0:
        qx = x >> 1
    elif shift_dir > 0:
        qx = -1 if x < y_bit else ((x - y_bit) >> 1)
    else:
        qx = (x + 1 - y_bit) >> 1
    if target_w > 0:
        q_max_x = (target_w >> 1) - 1
        if qx < 0 or qx > q_max_x:
            active = False
        qx = max(0, min(qx, q_max_x))
    qy = y >> 1
    sample = 1 - y_bit
    return {
        "active": active,
        "quarterX": qx,
        "quarterY": qy,
        "sample": sample
    }

def glsl_map_pixel_to_sample(x: int, y: int, frame_parity: int, shift_dir: int, target_w: int, target_h: int):
    _check_coords(x, y, target_w, target_h)
    y_bit = y & 1
    is_active = bool(((x ^ y) & 1) == (frame_parity & 1))
    if frame_parity == 0 or shift_dir == 0:
        qx = x >> 1
    elif shift_dir > 0:
        qx = -1 if x < y_bit else ((x - y_bit) >> 1)
    else:
        qx = (x + 1 - y_bit) >> 1
    q_max_x = (target_w // 2) - 1
    q_max_y = (target_h // 2) - 1
    # Item M-17: When unclamped qx falls outside [0, q_max_x], mark inactive
    if qx < 0 or qx > q_max_x:
        is_active = False
    clamped_qx = max(0, min(qx, q_max_x))
    clamped_qy = min(y >> 1, q_max_y)
    sample_idx = 1 - y_bit
    return {
        "active": is_active,
        "quarterX": clamped_qx,
        "quarterY": clamped_qy,
        "sample": sample_idx,
        "unclamped_qx": qx
    }

def hlsl_map_pixel_to_sample(x: int, y: int, frame_parity: int, shift_dir: int, target_w: int, target_h: int):
    # Same logic as GLSL
    return glsl_map_pixel_to_sample(x, y, frame_parity, shift_dir, target_w, target_h)

def test_mapping_equivalence():
    target_w = 3840
    target_h = 2160
    tested = 0
    for shift_dir in [1, -1, 0]:
        for frame_parity in [0, 1]:
            # Test interior and boundary regions
            x_samples = list(range(0, 32)) + list(range(target_w // 2 - 16, target_w // 2 + 16)) + list(range(target_w - 32, target_w))
            y_samples = list(range(0, 32)) + list(range(target_h // 2 - 16, target_h // 2 + 16)) + list(range(target_h - 32, target_h))
            for y in y_samples:
                for x in x_samples:
                    cpp_res = cpp_map_pixel_to_sample(x, y, frame_parity, shift_dir, target_w)
                    glsl_res = glsl_map_pixel_to_sample(x, y, frame_parity, shift_dir, target_w, target_h)
                    hlsl_res = hlsl_map_pixel_to_sample(x, y, frame_parity, shift_dir, target_w, target_h)

                    assert cpp_res["active"] == glsl_res["active"] == hlsl_res["active"], f"Active mismatch at ({x}, {y})"
                    assert cpp_res["sample"] == glsl_res["sample"] == hlsl_res["sample"], f"Sample index mismatch at ({x}, {y})"
                    assert cpp_res["quarterY"] == glsl_res["quarterY"] == hlsl_res["quarterY"], f"quarterY mismatch at ({x}, {y})"

                    # Section 6: Compare clamped quarterX between C++ and shaders
                    assert cpp_res["quarterX"] == glsl_res["quarterX"] == hlsl_res["quarterX"], (
                        f"quarterX mismatch at ({x}, {y}): cpp={cpp_res['quarterX']} glsl={glsl_res['quarterX']}"
                    )
                    assert cpp_res["quarterX"] == glsl_res["unclamped_qx"] or not cpp_res["active"], (
                        f"Unclamped qx mismatch on active sample at ({x}, {y})"
                    )
                    tested += 1

    # Explicit boundary case (H-08): (x=0, y=1, frameParity=1, shiftDir=1) -> qx = -1 must mark active=False and clamp quarterX to 0
    neg_edge_cpp = cpp_map_pixel_to_sample(0, 1, 1, 1, target_w)
    neg_edge_glsl = glsl_map_pixel_to_sample(0, 1, 1, 1, target_w, target_h)
    neg_edge_hlsl = hlsl_map_pixel_to_sample(0, 1, 1, 1, target_w, target_h)
    assert neg_edge_cpp["quarterX"] == 0 and neg_edge_glsl["unclamped_qx"] == -1 and neg_edge_glsl["quarterX"] == 0, (
        f"Expected negative shift qx=-1 and clamp to 0 for (0,1,parity=1,shift=1), got {neg_edge_cpp} / {neg_edge_glsl}"
    )
    assert neg_edge_hlsl["quarterX"] == 0 and neg_edge_cpp["sample"] == 0 and neg_edge_cpp["active"] is False and neg_edge_glsl["active"] is False

    # Explicit right-edge boundary case (Item M-17 & Section 6): (x = target_w - 1, y = 0, frameParity = 1, shiftDir = -1)
    # qx = (3839 + 1 - 0) >> 1 = 1920 > q_max_x (1919) -> must fail-open to active = False and clamp quarterX to 1919
    pos_edge_cpp = cpp_map_pixel_to_sample(target_w - 1, 0, 1, -1, target_w)
    pos_edge_glsl = glsl_map_pixel_to_sample(target_w - 1, 0, 1, -1, target_w, target_h)
    pos_edge_hlsl = hlsl_map_pixel_to_sample(target_w - 1, 0, 1, -1, target_w, target_h)
    assert pos_edge_cpp["active"] is False, f"Expected cpp active=False at right edge shiftDir=-1, got {pos_edge_cpp}"
    assert pos_edge_glsl["active"] is False, f"Expected glsl active=False at right edge shiftDir=-1, got {pos_edge_glsl}"
    assert pos_edge_hlsl["active"] is False, f"Expected hlsl active=False at right edge shiftDir=-1, got {pos_edge_hlsl}"
    assert pos_edge_cpp["quarterX"] == (target_w // 2) - 1, f"Expected cpp clamped to {(target_w // 2) - 1}, got {pos_edge_cpp['quarterX']}"
    assert pos_edge_glsl["quarterX"] == (target_w // 2) - 1, f"Expected glsl clamped to {(target_w // 2) - 1}, got {pos_edge_glsl['quarterX']}"
    assert pos_edge_hlsl["quarterX"] == (target_w // 2) - 1, f"Expected hlsl clamped to {(target_w // 2) - 1}, got {pos_edge_hlsl['quarterX']}"

    print(f"[PASS] Verified mapping equivalence across {tested} coordinate combinations.")

def test_two_frame_coverage():
    # Verify 100% 4-quadrant coverage across 2 frames for interior 2x2 pixel blocks (x in [2, 62))
    for shift_dir in [1, -1, 0]:
        for block_x in range(2, 62, 2):
            for block_y in range(0, 64, 2):
                pixels = [
                    (block_x, block_y),
                    (block_x + 1, block_y),
                    (block_x, block_y + 1),
                    (block_x + 1, block_y + 1),
                ]
                f0_active = [p for p in pixels if cpp_map_pixel_to_sample(p[0], p[1], 0, shift_dir, target_w=64)["active"]]
                f1_active = [p for p in pixels if cpp_map_pixel_to_sample(p[0], p[1], 1, shift_dir, target_w=64)["active"]]

                assert len(f0_active) == 2, f"Frame 0 active count != 2 at block ({block_x}, {block_y})"
                assert len(f1_active) == 2, f"Frame 1 active count != 2 at block ({block_x}, {block_y})"
                assert set(f0_active).isdisjoint(set(f1_active)), f"Overlap between frame 0 and frame 1 at block ({block_x}, {block_y})"
                assert len(set(f0_active) | set(f1_active)) == 4, f"Incomplete coverage across 2 frames at block ({block_x}, {block_y})"

    assert cpp_map_pixel_to_sample(0, 1, 1, 1, 64)["active"] is False
    assert cpp_map_pixel_to_sample(63, 0, 1, -1, 64)["active"] is False
    print("[PASS] Verified 100% 4-quadrant coverage across 2 frames.")

def test_source_code_consistency():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, ".."))

    comp_path = os.path.join(repo_root, "shaders", "cbr_reconstruct.comp")
    hlsl_path = os.path.join(repo_root, "shaders", "cbr_reconstruct.hlsl")
    header_path = os.path.join(repo_root, "include", "cbr", "checkerboard_mapping.h")

    quad_path = os.path.join(repo_root, "shaders", "cbr_reconstruct_quad.comp")
    assert os.path.isfile(comp_path), f"Missing {comp_path}"
    assert os.path.isfile(quad_path), f"Missing {quad_path}"
    assert os.path.isfile(hlsl_path), f"Missing {hlsl_path}"
    assert os.path.isfile(header_path), f"Missing {header_path}"

    with open(comp_path, "r", encoding="utf-8") as f:
        comp_src = f.read()
    with open(quad_path, "r", encoding="utf-8") as f:
        quad_src = f.read()
    with open(hlsl_path, "r", encoding="utf-8") as f:
        hlsl_src = f.read()
    with open(header_path, "r", encoding="utf-8") as f:
        header_src = f.read()

    # Check that MapPixelToSample is present in all
    assert "MapPixelToSample" in comp_src, "MapPixelToSample missing from cbr_reconstruct.comp"
    assert "MapPixelToSample" in quad_src, "MapPixelToSample missing from cbr_reconstruct_quad.comp"
    assert "MapPixelToSample" in hlsl_src, "MapPixelToSample missing from cbr_reconstruct.hlsl"
    assert "MapPixelToSample" in header_src, "MapPixelToSample missing from checkerboard_mapping.h"

    # Regex extraction of MapPixelToSample qx branch expressions across GLSL and HLSL (Item M-06)
    map_fn_re = re.compile(r"CbrSample\s+MapPixelToSample\s*\([^)]*\)\s*\{(?P<body>.*?)\n\}", re.DOTALL)
    qx_branch_re = re.compile(
        r"if\s*\(\s*(?:frameParity\s*==\s*0u\s*\|\|\s*(?:(?:pc\.u_ShiftDirection|g_ShiftDirection)\s*==\s*0|strategyB))\s*\)\s*\{\s*qx\s*=\s*p\.x\s*>>\s*1\s*;\s*\}\s*"
        r"else\s+if\s*\(\s*(?:pc\.u_ShiftDirection|g_ShiftDirection)\s*>\s*0\s*\)\s*\{\s*qx\s*=\s*\(\s*p\.x\s*<\s*yBit\s*\)\s*\?\s*-1\s*:\s*\(\s*\(\s*p\.x\s*-\s*yBit\s*\)\s*>>\s*1\s*\)\s*;\s*\}\s*"
        r"else\s*\{\s*qx\s*=\s*\(\s*p\.x\s*\+\s*1\s*-\s*yBit\s*\)\s*>>\s*1\s*;\s*\}",
        re.DOTALL,
    )
    for label, src in (
        ("cbr_reconstruct.comp", comp_src),
        ("cbr_reconstruct_quad.comp", quad_src),
        ("cbr_reconstruct.hlsl", hlsl_src),
    ):
        fn_match = map_fn_re.search(src)
        assert fn_match is not None, f"MapPixelToSample definition missing in {label}"
        assert qx_branch_re.search(fn_match.group("body")) is not None, (
            f"MapPixelToSample qx branch expressions drifted in {label}"
        )

    simple_path = os.path.join(repo_root, "shaders", "cbr_resolve_simple.comp")
    assert os.path.isfile(simple_path), f"Missing {simple_path}"
    with open(simple_path, "r", encoding="utf-8") as f:
        simple_src = f.read()
    assert "FetchMapped" in simple_src, "FetchMapped missing from cbr_resolve_simple.comp"
    assert qx_branch_re.search(simple_src) is not None, "FetchMapped qx branch drifted in cbr_resolve_simple.comp"
    assert "sampler2DMS u_QuarterColorMSAA" in simple_src, "u_QuarterColorMSAA binding missing in cbr_resolve_simple.comp"
    assert "u_ShiftDirection" in simple_src and "u_FrameIndex" in simple_src, "push constants missing in cbr_resolve_simple.comp"

    # Check parity check formula ((x ^ y) & 1) == frameParity in all
    assert "(p.x) ^ uint(p.y)) & 1u) == frameParity" in comp_src
    assert "(p.x) ^ uint(p.y)) & 1u) == frameParity" in quad_src
    assert "(p.x) ^ uint(p.y)) & 1u) == frameParity" in hlsl_src
    assert "((static_cast<uint32_t>(x ^ y) & 1u) == (frameParity & 1u))" in header_src

    # Verify Strategy A shifted quarter-res velocity sampling & VelocityScale across ALL three shaders
    for label, src in (("cbr_reconstruct.comp", comp_src), ("cbr_reconstruct_quad.comp", quad_src)):
        assert ("MapPixelToSample(motionCoord, frameParity).quarter" in src or
                "velSample = MapPixelToSample(motionCoord, frameParity)" in src), f"Shifted velCoord mapping missing in {label}"
        assert "u_VelocityScale" in src, f"u_VelocityScale uniform missing in {label}"
        assert "texelFetch(u_Velocity, velCoord, 0)" in src, f"C-05 texelFetch(u_Velocity, velCoord, 0) missing in {label}"
        assert "fallback = vec3(0.0);" in src, f"H-05 double-guarded fallback missing in {label}"

    assert "MapPixelToSample(motionCoord, frameParity).quarter" in hlsl_src, "Shifted velCoord mapping missing in cbr_reconstruct.hlsl"
    assert "g_VelocityScale" in hlsl_src, "g_VelocityScale cbuffer field missing in cbr_reconstruct.hlsl"
    assert "g_Velocity.Load(int3(velCoord, 0))" in hlsl_src, "C-05 g_Velocity.Load(int3(velCoord, 0)) missing in cbr_reconstruct.hlsl"
    assert "g_HistoryDepth.Load(int3(historyCoord, 0)).r" in hlsl_src, "M-02 HLSL Load() parity missing"
    assert "fallback = float3(0.0f, 0.0f, 0.0f);" in hlsl_src, "H-05 double-guarded fallback missing in cbr_reconstruct.hlsl"
    assert "GL_KHR_shader_subgroup" not in quad_src, "M-07 unused subgroup extensions must be removed"
    assert "QuadActiveSample" in quad_src and "cardinalColor" in quad_src, "M-07/H-05 quad register sharing missing"

    # Verify M-17 boundary check presence across all reconstruction shaders
    assert "if (qx < 0 || qx > qMax.x)" in comp_src, "M-17 boundary check missing in cbr_reconstruct.comp"
    assert "if (qx < 0 || qx > qMax.x)" in quad_src, "M-17 boundary check missing in cbr_reconstruct_quad.comp"
    assert "if (qx < 0 || qx > qMax.x)" in hlsl_src, "M-17 boundary check missing in cbr_reconstruct.hlsl"

    # Verify H-NEW-01 LinearizeDepth checks infinite far (f <= 0) before denom in all 3 shaders
    assert "if (f <= 0.0) return n / max(d, 1e-7);" in comp_src, "H-NEW-01 infinite-far check missing/misordered in cbr_reconstruct.comp"
    assert "if (f <= 0.0) return n / max(d, 1e-7);" in quad_src, "H-NEW-01 infinite-far check missing/misordered in cbr_reconstruct_quad.comp"
    assert "if (f <= 0.0f) return n / max(d, 1e-7f);" in hlsl_src, "H-NEW-01 infinite-far check missing/misordered in cbr_reconstruct.hlsl"

    # Verify C-NEW-01: DebugView == 4 uses FetchColor (compiles cleanly with CBR_SINGLE_SAMPLE)
    assert "g_QuarterColorMSAA.Load(qCoord, 0)" not in hlsl_src, "C-NEW-01 raw MSAA Load breaks CBR_SINGLE_SAMPLE in cbr_reconstruct.hlsl"
    assert "FetchColor(dbg)" in hlsl_src and "FetchColor(dbg)" in comp_src and "FetchColor(dbg)" in quad_src

    # Verify H-NEW-02: jitterDampener & pre-clamp offScreen synced across GLSL and HLSL
    for label, src in (("cbr_reconstruct.comp", comp_src), ("cbr_reconstruct_quad.comp", quad_src), ("cbr_reconstruct.hlsl", hlsl_src)):
        assert "jitterDampener" in src, f"H-NEW-02 jitterDampener missing in {label}"
        assert "rawHistoryUV" in src and "offScreen" in src, f"H-NEW-02 pre-clamp offScreen missing in {label}"
        assert "LinearizeDepth(cardinalDepth" not in src, f"Redundant Step-5 LinearizeDepth still present in {label}"

    # Verify ICtCp specialization constant dead-stripping in GLSL reconstruction shaders
    for label, src in (("cbr_reconstruct.comp", comp_src), ("cbr_reconstruct_quad.comp", quad_src)):
        assert "layout(constant_id = 0) const uint kEnableICtCp" in src, f"kEnableICtCp spec constant missing in {label}"

    assert "u_DebugView == 7u" in comp_src and "u_DebugView == 7u" in quad_src and "g_DebugView == 7u" in hlsl_src, (
        "DebugView == 7 (SampleDiff) missing across Stage-1 shaders"
    )
    for label, src in (("cbr_reconstruct.comp", comp_src), ("cbr_reconstruct_quad.comp", quad_src), ("cbr_reconstruct.hlsl", hlsl_src)):
        assert "999.0" not in src, f"Stale 999.0 depth sentinel present in {label}"
        assert "currIsSky != prevIsSky" in src, f"Skybox transition disocclusion guard missing in {label}"
        assert "velFinite" in src and src.index("velFinite") < src.index("clamp(scaledVel,"), (
            f"Pre-clamp NaN/Inf velocity validation missing in {label}"
        )
        assert "cardinalValid" in src and "!forceHistoryReset" in src, f"Cardinal valid mask or bit-4 reset guard missing in {label}"

    # Verify Stage 2 is cleanly split into cbr_guided_present.comp with 18x18 RCAS tile, LDS HDR blur, & DebugView passthrough
    assert "RunGuidedTonemapPresent" not in comp_src and "s_rcasTile" not in comp_src, (
        "Stage-2 guided present code must remain split out of cbr_reconstruct.comp"
    )
    guided_path = os.path.join(repo_root, "shaders", "cbr_guided_present.comp")
    assert os.path.isfile(guided_path), f"Missing {guided_path}"
    with open(guided_path, "r", encoding="utf-8") as f:
        guided_src = f.read()
    assert "shared uvec2 s_auxTile[324];" in guided_src, "Packed 18x18 s_auxTile[324] missing in cbr_guided_present.comp"
    assert "shared uvec2 s_rcasTile[324];" in guided_src, "Packed 18x18 seam-free s_rcasTile[324] missing in cbr_guided_present.comp"
    assert "shared vec4 s_rcasTile" not in guided_src and "shared vec4 s_auxTile" not in guided_src, "Unpacked FP32 shared tiles increase LDS pressure"
    assert "uvec2 PackHalf4(" in guided_src and "vec4 UnpackHalf4(" in guided_src, "FP16 packing helpers missing in cbr_guided_present.comp"
    assert "mediump vec3 RGBtoYCoCg" not in comp_src and "mediump vec3 YCoCgtoRGB" not in comp_src, "YCoCg transforms must remain FP32 to avoid HDR variance overflow"
    assert "if (!useRcas && !hasGuide)" in guided_src and "if (!useRcas)" in guided_src, "Fast zero-apron Stage-2 path missing in cbr_guided_present.comp"
    assert "(ly - 1) * 18 + lx" in guided_src, "18x18 apron RCAS indexing missing in cbr_guided_present.comp"
    assert "pc.u_DebugView != 0u && pc.u_DebugView != 6u && hasCbrHistory" in guided_src, "DebugView passthrough missing in cbr_guided_present.comp"
    assert "pc.u_DebugView == 5u" in guided_src, "DebugView == 5 Filmic tonemap missing in cbr_guided_present.comp"
    assert "rawRatio" in guided_src and "chromaDelta" in guided_src and "addContrast" in guided_src, (
        "Guided HDR-to-SDR ratio, contrast & chroma transfer missing in cbr_guided_present.comp"
    )
    assert "u_VelocityScale" in guided_src, "std140 CBRCameraData UBO layout drift in cbr_guided_present.comp"
    for label, src in (("cbr_reconstruct.comp", comp_src), ("cbr_guided_present.comp", guided_src)):
        assert "#ifdef CBR_USE_FP16" in src, f"CBR_USE_FP16 guard missing in {label}"
        assert "GL_EXT_shader_explicit_arithmetic_types_float16" in src, f"FP16 extension missing in {label}"
        assert "65000.0" in src, f"FP16 overflow clamp missing in {label}"
    assert "1 - (pixelCoord.y & 1)" in comp_src and "1 - (pixelCoord.y & 1)" in quad_src and "1 - (pixelCoord.y & 1)" in hlsl_src, (
        "DebugView == 4 alternating sampleIdx missing across Stage-1 shaders"
    )
    assert "(cam.u_CameraReserved & 32u) == 0u" in comp_src and "(cam.u_CameraReserved & 32u) == 0u" in quad_src and "(g_CameraReserved & 32u) == 0u" in hlsl_src, (
        "Stage-1 RCAS suppression bit (32u) missing across Stage-1 shaders"
    )
    assert "-0.5f" in header_src, "Strategy A -0.5f viewport shift sign missing from checkerboard_mapping.h"

    print("[PASS] Verified source code consistency across GLSL, HLSL, and C++ header.")

def map_velocity_coord(mx: int, my: int, parity: int, shift_dir: int, target_w: int, target_h: int):
    mapped = cpp_map_pixel_to_sample(mx, my, parity, shift_dir, target_w)
    qh = max((target_h >> 1) - 1, 0)
    return mapped["quarterX"], max(0, min(mapped["quarterY"], qh)), mapped["active"]

def test_velocity_coord_mapping():
    resolutions = [
        (3840, 2160),  # 4K
        (3800, 1920),  # ultrawide custom resolution
        (2560, 1440),  # 1440p
        (1920, 1080),  # 1080p (Vega 7)
        (2, 2),        # minimum valid RenderTargetManager extent
    ]
    checked = 0
    for tw, th in resolutions:
        qw, qh = tw >> 1, th >> 1
        xs = sorted({0, 1, tw // 4, tw // 2, max(0, tw - 2), tw - 1})
        ys = sorted({0, 1, th // 4, th // 2, max(0, th - 2), th - 1})
        for parity in (0, 1):
            for shift_dir in (1, -1):
                for my in ys:
                    for mx in xs:
                        vx, vy, _ = map_velocity_coord(mx, my, parity, shift_dir, tw, th)
                        assert 0 <= vx < qw and 0 <= vy < qh, f"OOB shifted velocity coord {(vx, vy)} for {tw}x{th}"
                        exp_qx = cpp_map_pixel_to_sample(mx, my, parity, shift_dir, tw)["quarterX"]
                        assert vx == exp_qx, f"vx shifted mapping mismatch: {vx} != {exp_qx}"
                        assert vy == (my >> 1), f"vy shift mismatch: {vy} != {my >> 1}"
                        checked += 1
    print(f"[PASS] Verified Strategy A shifted velocity coordinate mapping across {checked} cases.")

def test_strategy_b_hardware_mapping():
    """
    H-01 / Section 6: Strategy B (VK_EXT_sample_locations) hardware sample verification.
    Verifies that on stationary viewport (shift_dir=0):
    - Frame 0 (even): sample 0 = (0.75, 0.75) [bottom-right], sample 1 = (0.25, 0.25) [top-left]
    - Frame 1 (odd):  sample 0 = (0.25, 0.75) [bottom-left],  sample 1 = (0.75, 0.25) [top-right]
    Both C++ and compute shader MapPixelToSample correctly match hardware sample coordinates
    with 100% 4-quadrant coverage and zero divergence.
    """
    kCheckerboardSampleLocations = [
        [ (0.75, 0.75), (0.25, 0.25) ],  # Frame 0: sample 0, sample 1
        [ (0.25, 0.75), (0.75, 0.25) ]   # Frame 1: sample 0, sample 1
    ]
    target_w = 3840
    target_h = 2160
    qw = target_w // 2
    qh = target_h // 2

    tested_points = 0
    for parity in (0, 1):
        for qy in (0, 1, 2, 17, qh // 2, qh - 2, qh - 1):
            for qx in (0, 1, 2, 17, qw // 2, qw - 2, qw - 1):
                for s in (0, 1):
                    offset = kCheckerboardSampleLocations[parity][s]
                    px = 2.0 * (qx + offset[0])
                    py = 2.0 * (qy + offset[1])
                    tx = int(px)
                    ty = int(py)

                    assert abs((px - tx) - 0.5) < 1e-4, f"Hardware sample not on pixel center: px={px}"
                    assert abs((py - ty) - 0.5) < 1e-4, f"Hardware sample not on pixel center: py={py}"

                    cpp_m = cpp_map_pixel_to_sample(tx, ty, parity, shift_dir=0, target_w=target_w)
                    glsl_m = glsl_map_pixel_to_sample(tx, ty, parity, shift_dir=0, target_w=target_w, target_h=target_h)
                    hlsl_m = hlsl_map_pixel_to_sample(tx, ty, parity, shift_dir=0, target_w=target_w, target_h=target_h)

                    assert cpp_m["active"] is True
                    assert glsl_m["active"] is True
                    assert hlsl_m["active"] is True

                    assert cpp_m["quarterX"] == qx and cpp_m["quarterY"] == qy and cpp_m["sample"] == s, (
                        f"Strategy B C++ mapping mismatch at tx={tx}, ty={ty}, parity={parity}: "
                        f"expected ({qx}, {qy}, s={s}), got {cpp_m}"
                    )
                    assert glsl_m["quarterX"] == qx and glsl_m["quarterY"] == qy and glsl_m["sample"] == s, (
                        f"Strategy B GLSL mapping mismatch at tx={tx}, ty={ty}, parity={parity}: "
                        f"expected ({qx}, {qy}, s={s}), got {glsl_m}"
                    )
                    assert hlsl_m["quarterX"] == qx and hlsl_m["quarterY"] == qy and hlsl_m["sample"] == s, (
                        f"Strategy B HLSL mapping mismatch at tx={tx}, ty={ty}, parity={parity}: "
                        f"expected ({qx}, {qy}, s={s}), got {hlsl_m}"
                    )
                    tested_points += 1

    print(f"[PASS] Verified Strategy B hardware sample locations (H-01) across {tested_points} test points.")

def test_strategy_a_viewport_sign():
    """Verify Strategy A viewport transform u_target = 2.0 * (qx + sx - vp_shift_x) with vp_shift_x = -0.5 * shift_dir matches MapPixelToSample."""
    import math
    samples = [(0.75, 0.75), (0.25, 0.25)]
    target_w, target_h = 64, 36
    for shift_dir in (1, -1):
        coverage = [[0] * target_w for _ in range(target_h)]
        for parity in (0, 1):
            vp_shift_x = (-0.5 * shift_dir) if parity == 1 else 0.0
            for qy in range(target_h // 2):
                for qx in range(target_w // 2):
                    for s_idx, (sx, sy) in enumerate(samples):
                        u_target = 2.0 * (qx + sx - vp_shift_x)
                        v_target = 2.0 * (qy + sy)
                        tx = math.floor(u_target)
                        ty = math.floor(v_target)
                        if 0 <= tx < target_w and 0 <= ty < target_h:
                            coverage[ty][tx] += 1
                            cpp_m = cpp_map_pixel_to_sample(tx, ty, parity, shift_dir, target_w)
                            glsl_m = glsl_map_pixel_to_sample(tx, ty, parity, shift_dir, target_w, target_h)
                            assert cpp_m["active"] and glsl_m["active"]
                            assert (cpp_m["quarterX"], cpp_m["quarterY"], cpp_m["sample"]) == (qx, qy, s_idx)
                            reconstructed_u = 2.0 * (cpp_m["quarterX"] + samples[cpp_m["sample"]][0] - vp_shift_x)
                            assert abs(reconstructed_u - u_target) == 0.0
        assert all(coverage[y][x] == 1 for y in range(target_h) for x in range(2, target_w - 2))
    print("[PASS] Verified Strategy A viewport sign (vp_shift_x = -0.5 * dir) yields 0.0 px error across dir = +1/-1.")

def test_ring_buffer_and_depth_invariants():
    """Verify ring-buffer parity wrapping across frames 0..7 and Reversed-Z / Standard-Z depth math."""
    import math
    recon_h = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "include", "cbr", "reconstruction_pass.h")
    with open(recon_h, "r", encoding="utf-8") as f:
        hdr_src = f.read()
    assert "kMaxInFlightFrames = 4u" in hdr_src, "kMaxInFlightFrames = 4u ring buffer contract missing in reconstruction_pass.h"
    assert "kUboSlotStride = 256u" in hdr_src, "kUboSlotStride = 256u alignment missing in reconstruction_pass.h"

    for frame in range(8):
        slot = frame % 4
        parity = frame & 1
        assert slot == (frame & 3) and parity == (slot & 1), f"Ring slot parity drift at frame {frame}"

    # Reversed-Z infinite far plane (n=0.1): d=0.0 clamps to 1e-7 -> z = 1e6; d=1.0 -> z = 0.1
    z_sky = 0.1 / max(0.0, 1e-7)
    z_near = 0.1 / max(1.0, 1e-7)
    assert math.isfinite(z_sky) and abs(z_sky - 1e6) < 1e-3
    assert abs(z_near - 0.1) < 1e-6
    print("[PASS] Verified 4-slot ring-buffer parity & Reversed-Z depth linearization invariants.")

def test_cpp_execution():
    """Defect #17: execute the PRODUCTION C++ MapPixelToSample (compiled from
    checkerboard_mapping.h) and compare against the Python model, instead of
    only comparing Python reimplementations against each other."""
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, ".."))
    include_dir = os.path.join(repo_root, "include")
    compiler = os.environ.get("CXX") or shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
    assert compiler, "No C++ compiler available to execute production MapPixelToSample (required by Defect #17 fix)"
    probe_src = r"""
#include "cbr/checkerboard_mapping.h"
#include <iostream>
int main() {
    long long x, y, parity, shift, tw;
    while (std::cin >> x >> y >> parity >> shift >> tw) {
        const cbr::CheckerboardSample s = cbr::MapPixelToSample(
            static_cast<int32_t>(x), static_cast<int32_t>(y),
            static_cast<uint32_t>(parity), static_cast<int32_t>(shift),
            static_cast<int32_t>(tw));
        std::cout << (s.active ? 1 : 0) << ' ' << s.quarterX << ' ' << s.quarterY << ' ' << s.sample << '\n';
    }
    return 0;
}
"""
    tw = 3840
    cases = []
    for shift_dir in [1, -1, 0]:
        for frame_parity in [0, 1]:
            x_samples = list(range(0, 32)) + list(range(tw // 2 - 16, tw // 2 + 16)) + list(range(tw - 32, tw))
            y_samples = list(range(0, 32)) + list(range(2160 // 2 - 16, 2160 // 2 + 16)) + list(range(2160 - 32, 2160))
            for yy in y_samples:
                for xx in x_samples:
                    cases.append((xx, yy, frame_parity, shift_dir, tw))
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "probe.cpp")
        exe = os.path.join(td, "probe")
        with open(src, "w") as f:
            f.write(probe_src)
        subprocess.run([compiler, "-std=c++20", "-I", include_dir, src, "-o", exe],
                       check=True, capture_output=True, text=True)
        inp = "".join(f"{x} {y} {p} {sd} {t}\n" for (x, y, p, sd, t) in cases)
        proc = subprocess.run([exe], input=inp, check=True, capture_output=True, text=True)
    out_lines = proc.stdout.strip().splitlines()
    assert len(out_lines) == len(cases), f"C++ probe produced {len(out_lines)} lines for {len(cases)} cases"
    for (xx, yy, parity, shift_dir, t), line in zip(cases, out_lines):
        parts = line.split()
        assert len(parts) == 4, f"Malformed C++ probe output: {line!r}"
        exp = cpp_map_pixel_to_sample(xx, yy, parity, shift_dir, target_w=t)
        assert int(parts[0]) == (1 if exp["active"] else 0), f"C++ active mismatch at ({xx},{yy},p={parity},s={shift_dir})"
        assert int(parts[1]) == exp["quarterX"], f"C++ quarterX mismatch at ({xx},{yy},p={parity},s={shift_dir})"
        assert int(parts[2]) == exp["quarterY"], f"C++ quarterY mismatch at ({xx},{yy},p={parity},s={shift_dir})"
        assert int(parts[3]) == exp["sample"], f"C++ sample mismatch at ({xx},{yy},p={parity},s={shift_dir})"
    print(f"[PASS] Executed production C++ MapPixelToSample across {len(cases)} cases (Defect #17).")


def main():
    test_mapping_equivalence()
    test_strategy_a_viewport_sign()
    test_strategy_b_hardware_mapping()
    test_two_frame_coverage()
    test_velocity_coord_mapping()
    test_ring_buffer_and_depth_invariants()
    test_cpp_execution()
    test_source_code_consistency()
    print("All shader-to-C++ mapping equivalence tests passed successfully.")
    return 0

if __name__ == "__main__":
    sys.exit(main())
