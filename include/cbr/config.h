#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include <cmath>
#include <mutex>
#include "cbr/limits.h"

namespace cbr {

enum class GraphicsApi {
    Vulkan,
    D3D12,
    Auto
};

enum class JitterPattern {
    Checkerboard,
    Halton
};

enum class DepthConvention {
    Standard,
    Reversed
};

enum class ColorSpace {
    YCoCg,
    RGB,
    ICtCp // HDR10 / BT.2100 Wide Color Gamut (Rec.2020) with perceptual quantization
};

enum class SamplingStrategy {
    StrategyA, // ViewportShift (standard 2x MSAA sample locations + horizontal viewport half-pixel jitter on odd frames)
    StrategyB  // ProgrammableSampleLocations (VK_EXT_sample_locations 2x MSAA alternation per frame, stationary viewport)
};

enum class DebugViewMode : uint32_t {
    Normal = 0,
    CheckerboardMask = 1,
    DisocclusionHeatmap = 2,
    MotionVectors = 3,
    QuarterResRaw = 4,
    SpatialUpscaleBaseline = 5,
    RawStage1Hdr = 6,
    SampleDiff = 7
};

struct CBRConfig {
    // General
    bool             enabled{ true };
    uint32_t         targetWidth{ 3840 };
    uint32_t         targetHeight{ 2160 };
    GraphicsApi      preferredApi{ GraphicsApi::Vulkan };
    SamplingStrategy samplingStrategy{ SamplingStrategy::StrategyA };
    // MSAA sample count for quarter-resolution pass:
    //   2 = 2x MSAA (default for discrete GPUs / 4K PS4 Pro CBR)
    //   1 = 1x Single-Sample ASO mode (for Vega 7 APUs / 720p & 1080p with in-game MSAA Off)
    uint32_t         msaaSamples{ 2 };
    // MIP LOD Bias: -1.0f mathematically compensates for the 2x larger texture coordinate
    // derivatives in quarter-resolution (half-width, half-height) 2x MSAA rendering
    // (CHECKERBOARD.md lines 365-425 / El Mansouri 2016: LOD' = -1 + LOD).
    float            mipLodBias{ -1.0f };

    // Reconstruction
    float           depthTolerance{ 0.010f };
    bool            enableColorClamping{ true };
    ColorSpace      colorSpace{ ColorSpace::YCoCg };
    float           historyWeight{ 0.90f };
    bool            enableSpatialFallback{ true };
    // 3x3 closest-depth motion-vector dilation over active samples.
    bool            enableMotionDilation{ true };
    DepthConvention depthConvention{ DepthConvention::Reversed };
    float           depthNear{ 0.1f };
    float           depthFar{ 0.0f }; // 0.0 = infinite far plane (Reversed only)
    // 5-tap RCAS contrast-adaptive sharpening strength (0.0 = disabled, 1.0 = max).
    float           sharpeningStrength{ 0.0f };
    // Optional X/Y motion vector multiplier (1.0 = identity; -1.0 = invert axis without recompiling shaders).
    float           velocityScaleX{ 1.0f };
    float           velocityScaleY{ 1.0f };
    // Camera-only depth unprojection fallback when sampled velocity is zeroed/unbound.
    bool            enableCameraMotionFallback{ false };
    // Pre-tonemap FSR 2 interception mode (1x temporal upscaling when in-game FSR 2 is enabled).
    // Default OFF until the variable-ratio FSR2 temporal path is verified live:
    // intercepting with the checkerboard 1x shader at non-2x ratios corrupts output.
    bool            interceptFsr2{ false };
    // Bypass swapchainGuide downsample/blend in Stage 2 (faster, avoids 540p guide blur).
    bool            skipStage2Guide{ false };
    // Use direct texelFetch variant (cbr_temporal_1x_nolds[_fp16].spv) without LDS preload for A/B benchmarking.
    bool            temporal1xNoLds{ false };

    // Jitter
    JitterPattern jitterPattern{ JitterPattern::Checkerboard };
    float         jitterScale{ 1.0f };
    int32_t       jitterDirection{ 1 }; // +1 or -1
    // Independent sign applied when writing jitter offsets into the projection matrix
    // (proj[8] / proj[9]). Accounts for engine projection-matrix handedness / column-major vs
    // row-major conventions independently of reconstruction sample parity (+1 or -1).
    int32_t       projectionJitterSign{ 1 };
    // Multiplier applied to the jitter delta when reprojecting history: default 0.0 (C-01).
    // MapPixelToSample already stores reconstructed frames in unjittered full-res coordinates;
    // keep 0.0 unless a game's velocity buffer explicitly includes sub-pixel jitter offsets.
    float         jitterCompensation{ 0.0f };

    // Safety & Overrides (Items H-03, H-05, H-06)
    uint64_t      forcedSceneRenderPassHandle{ 0 }; // 0 = auto-detect; nonzero = force exact VkRenderPass handle (Item H-03)
    bool          cameraMatrixVerified{ false }; // false = untrusted; true = verified ViewProj matrix (Item H-05)
    bool          enableProjectionJitterWrite{ false }; // false = safe viewport shift only; true = opt-in game memory writes (Item H-06)
    bool          scopeSampleRateShading{ true }; // Scope 2x forced sample shading to geometry/MRT/A2C pipelines (skip fullscreen deferred lighting)
    bool          shiftOnlyGeometryPasses{ true }; // Exclude single-target <=2-draw fullscreen passes from Strategy A viewport shift

    // Debug
    bool        showOverlay{ false };
    uint32_t    debugView{ 0 }; // 0=Normal, 1=Mask, 2=Disocclusion, 3=Motion, 4=Raw, 5=SpatialUpscaleBaseline, 6=RawStage1Hdr, 7=SampleDiff
    bool        logToFile{ true };
    std::string logLevel{ "Info" };
};

// Defect #52 + P2 (Modify bypass): single sanitize used by both
// UpdateConfig() and Modify() so no write path skips invariants.
inline void SanitizeCBRConfig(CBRConfig& c) {
    auto sanitizeFloat = [](float v, float fallback) {
        return std::isfinite(v) ? v : fallback;
    };
    c.historyWeight = sanitizeFloat(c.historyWeight, 0.90f);
    c.depthTolerance = sanitizeFloat(c.depthTolerance, 0.010f);
    if (c.depthTolerance < 0.00001f) c.depthTolerance = 0.00001f; // matches UI setter (1e-5) and config parser
    if (c.depthTolerance > 1.0f) c.depthTolerance = 1.0f;
    c.mipLodBias = sanitizeFloat(c.mipLodBias, -1.0f);
    c.velocityScaleX = sanitizeFloat(c.velocityScaleX, 1.0f);
    c.velocityScaleY = sanitizeFloat(c.velocityScaleY, 1.0f);
    c.depthNear = sanitizeFloat(c.depthNear, 0.1f);
    c.depthFar = sanitizeFloat(c.depthFar, 0.0f);
    c.sharpeningStrength = sanitizeFloat(c.sharpeningStrength, 0.0f);
    c.jitterCompensation = sanitizeFloat(c.jitterCompensation, 0.0f);
    if (c.debugView > 7u) c.debugView = 7u;
}

class ConfigManager {
public:
    static ConfigManager& Get();

    bool Load(const std::filesystem::path& configPath);
    bool Save(const std::filesystem::path& configPath);
    bool Save(); // saves to the path remembered by Load() (used by UI persistence)

    [[nodiscard]] CBRConfig GetConfig() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_config;
    }
    // NOTE: GetMutableConfig() was removed: it returned CBRConfig& after the
    // lock_guard was destroyed, exposing an unprotected reference (data race).
    // Mutate via Modify() or UpdateConfig() which hold the lock for the write.
    void UpdateConfig(const CBRConfig& config) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = config;
        // Defect #52: sanitize invariants that shader consumers assume
        // (finite floats, debugView in [0,7]) regardless of the caller.
        SanitizeCBRConfig(m_config);
    }
    template<typename Fn>
    void Modify(Fn&& fn) {
        // M-03: hold the lock across copy-modify-write (no lost updates).
        // Callback must not call GetConfig()/Modify() re-entrantly; it may log
        // (lock order Config -> Logger matches the documented hierarchy).
        std::lock_guard<std::mutex> lock(m_mutex);
        CBRConfig cfg = m_config;
        fn(cfg);
        SanitizeCBRConfig(cfg); // P2: Modify must not bypass UpdateConfig's clamping
        m_config = cfg;
    }

private:
    ConfigManager() = default;
    ~ConfigManager() = default;

    mutable std::mutex m_mutex;
    CBRConfig m_config;
    std::filesystem::path m_configPath; // remembered by Load() for Save()
};

} // namespace cbr
