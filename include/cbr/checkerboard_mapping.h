#pragma once

#include <cstdint>

namespace cbr {

// -----------------------------------------------------------------------------------------------
// Checkerboard sample geometry for 2x MSAA at half resolution per axis ("quarter" resolution).
//
// Standard 2x MSAA sample locations in [0,1] pixel coordinates, y DOWN (the Vulkan "standard
// sample locations", also used by D3D's standard pattern and by Metal):
//   sample 0 = (0.75, 0.75) bottom-right
//   sample 1 = (0.25, 0.25) top-left
// Sources: Mesa src/intel/common/intel_sample_positions.* ("standard multisample positions used
// by both GL and Vulkan") and Apple's MTLDevice.getDefaultSamplePositions(2). Confirm against the
// sample locations the game actually uses (VK_EXT_sample_locations / D3D12 programmable positions).
//
// One render pixel covers a 2x2 block of output ("target") pixels, so the two samples land on the
// centres of the top-left and bottom-right target pixels of that block.
//
// frameParity 0 (unjittered): samples shade target pixels with (x&1) == (y&1).
// frameParity 1 (sampling grid shifted by shiftDir full-resolution pixels in +x):
//   samples shade target pixels with (x&1) != (y&1).
//
// Across the two frames every target pixel is shaded exactly once (verified by simulation in
// tests/test_core.cpp). The jitter is a whole-pixel coverage shift, NOT sub-pixel TAA jitter: the
// mapping below already assigns each sample to the output pixel it belongs to, so history
// reprojection needs no jitter compensation.
// -----------------------------------------------------------------------------------------------

struct SampleOffset {
    float x;
    float y;
};

// Standard 2x MSAA sample locations in [0,1] pixel coordinates, y DOWN:
//   sample 0 = (0.75, 0.75) bottom-right
//   sample 1 = (0.25, 0.25) top-left
inline constexpr SampleOffset kStandardSample2x[2] = {
    { 0.75f, 0.75f },
    { 0.25f, 0.25f }
};

// -----------------------------------------------------------------------------------------------
// MUTUAL EXCLUSIVITY NOTICE (Sampling Strategies):
// There are two valid, mutually exclusive strategies to alternate checkerboard coverage:
//
// Strategy A (Standard Jittering / Viewport Shift):
//   Keep standard 2x MSAA sample locations (kStandardSample2x) in both frames and shift the
//   viewport horizontally by 0.5 quarter-res pixel (1.0 target pixel) on odd frames via
//   GetQuarterViewportShiftX() or JitterManager. MapPixelToSample() implements this mapping.
//   Coverage: 0 uncovered, 0 doubly covered.
//
// Strategy B (Hardware Programmable Sample Locations - VK_EXT_sample_locations):
//   Keep the viewport stationary (0 shift) and alternate the 2x MSAA sample locations dynamically
//   per frame (kCheckerboardSampleLocations): frame 0 uses (0.75, 0.75)/(0.25, 0.25), frame 1
//   uses (0.25, 0.75)/(0.75, 0.25).
//   Coverage: 0 uncovered, 0 doubly covered.
//
// CRITICAL: Strategy A and Strategy B MUST NEVER be combined simultaneously!
// Applying both simultaneously inverts the diagonal relationship and causes sample cancellation:
// 50% of pixels become doubly covered and 50% remain unshaded. Choose EITHER Strategy A OR Strategy B.
// -----------------------------------------------------------------------------------------------

// Alternating frame sample positions when using VK_EXT_sample_locations programmable
// hardware sample locations (Strategy B: Sample Location Jittering):
// Frame 0: sample 0 = (0.75, 0.75), sample 1 = (0.25, 0.25)
// Frame 1: sample 0 = (0.25, 0.75), sample 1 = (0.75, 0.25)
inline constexpr SampleOffset kCheckerboardSampleLocations[2][2] = {
    { { 0.75f, 0.75f }, { 0.25f, 0.25f } }, // Frame 0 (even)
    { { 0.25f, 0.75f }, { 0.75f, 0.25f } }  // Frame 1 (odd)
};

// In a quarter-resolution (half-width, half-height) 2x MSAA target, shifting the viewport
// horizontally by half a pixel corresponds to exactly 1.0 target-resolution pixel shift across frames
// (Strategy A: Viewport Half-Pixel Offset):
constexpr float GetQuarterViewportShiftX(uint32_t frameIndex, int32_t shiftDir = 1) noexcept {
    return (frameIndex & 1u) ? (0.5f * static_cast<float>(shiftDir >= 0 ? 1 : -1)) : 0.0f;
}

struct CheckerboardSample {
    bool     active;   // true if a native sample exists for this target pixel this frame
    int32_t  quarterX; // render-target (quarter-res) texel
    int32_t  quarterY;
    uint32_t sample;   // MSAA sample index within that texel
};

// Maps a target pixel (x, y >= 0) to the MSAA sample that shaded it.
// For inactive pixels the returned location is the (meaningless) sample that would be there if
// the pixel were active; callers must check `active`.
// quarterX may fall outside the render target at the left/right screen edge; callers must clamp.
// If targetWidth > 0, boundary pixels with unclamped qx outside [0, (targetWidth >> 1) - 1] are marked inactive (Item M-17).
constexpr CheckerboardSample MapPixelToSample(int32_t x, int32_t y, uint32_t frameParity, int32_t shiftDir = 1, int32_t targetWidth = 0) noexcept {
    const int32_t yBit = y & 1;
    bool active = ((static_cast<uint32_t>(x ^ y) & 1u) == (frameParity & 1u));
    // Strategy B branch (P-05 / H-01): hardware sample locations (u_StrategyB / u_SamplingStrategyB / strategyB)
    const bool strategyB = (shiftDir == 0);
    int32_t qx = 0;
    if ((frameParity & 1u) == 0u || strategyB) {
        qx = x >> 1;
    } else if (shiftDir > 0) {
        // +1 px shift: the bottom-right sample of the neighbouring render pixel lands here (H-08: preserve -1 for left-edge)
        qx = (x < yBit) ? -1 : ((x - yBit) >> 1);
    } else {
        // -1 px shift
        qx = (x + 1 - yBit) >> 1;
    }
    // Item M-17 & Section 6: When targetWidth is specified, unclamped qx outside [0, (targetWidth >> 1) - 1]
    // has no hardware sample; mark inactive so callers know it's not natively shaded,
    // and clamp qx to [0, qMaxX] to match GPU compute shader texelFetch clamp.
    if (targetWidth > 0) {
        const int32_t qMaxX = (targetWidth >> 1) - 1;
        if (qx < 0 || qx > qMaxX) {
            active = false;
        }
        qx = (qx < 0) ? 0 : ((qx > qMaxX) ? qMaxX : qx);
    }
    return { active, qx, y >> 1, static_cast<uint32_t>(1 - yBit) };
}

} // namespace cbr
