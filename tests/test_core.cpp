#include "cbr/checkerboard_mapping.h"
#include "cbr/config.h"
#include "cbr/crash_handler.h"
#include "cbr/hooks.h"
#include "cbr/depth_convention.h"
#include "cbr/jitter_manager.h"
#include "cbr/logger.h"
#include "cbr/pattern_scanner.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace cbr;

// reconstruction_pass.cpp (in CBR_TEST_CORE_SOURCES) calls this hooks_dx12
// entry point; stub it for the portable core test like other hook symbols.
namespace cbr {
void RestoreDX12GameCommandListState(void*) {}
} // namespace cbr

static int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::cerr << "FAIL: " #expr " at " << __FILE__ << ":" << __LINE__ << "\n"; \
        ++g_failures; \
    } \
} while (0)

static void WriteFile(const fs::path& p, const std::string& content) {
    std::ofstream f(p, std::ios::out | std::ios::trunc);
    f << content;
    f.flush();
    if (!f.good()) {
        std::cerr << "FAIL: WriteFile could not write " << p << "\n";
        ++g_failures;
    }
}

static std::string ReadFile(const fs::path& p) {
    std::ifstream f(p);
    if (!f.is_open()) {
        std::cerr << "FAIL: ReadFile could not open " << p << "\n";
        ++g_failures;
        return {};
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void TestConfigHardening(const fs::path& dir) {
    const fs::path ini = dir / "bad.ini";
    WriteFile(ini,
        "[General]\n"
        "TargetWidth = 4k\n"          // trailing garbage  -> default
        "TargetHeight = -1\n"         // negative          -> default
        "Enabled = true ; comment\n"  // inline comment
        "PreferredApi = Auto\n"
        "[Reconstruction]\n"
        "EnableMotionDilation = false\n"
        "DepthConvention = standard\n"   // case-insensitive
        "DepthNear = 0.5\n"
        "DepthFar = 5000\n"
        "HistoryWeight = nan\n"       // NaN               -> default
        "DepthTolerance = 99999\n"    // out of range      -> clamped
        "MipLodBias = abc\n"          // garbage           -> default
        "[Jitter]\n"
        "JitterPattern = Halton\n"    // unimplemented     -> Checkerboard
        "JitterCompensation = -5\n"   // out of range      -> clamped to -1
        "JitterDirection = -1\n"
        "ProjectionJitterSign = -1\n"
        "SamplingStrategy = StrategyB\n" // valid StrategyB
        "JitterScale = 3\n"              // accepted but ignored (warned)
        "[Debug]\n"
        "DebugView = 77\n");          // out of range      -> clamped

    CHECK(ConfigManager::Get().Load(ini));
    const auto& c = ConfigManager::Get().GetConfig();
    CHECK(c.sharpeningStrength == 0.0f);
    CHECK(!c.enableCameraMotionFallback);
    CHECK(c.targetWidth == 3840);
    CHECK(c.targetHeight == 2160);
    CHECK(c.enabled);
    CHECK(c.preferredApi == GraphicsApi::Auto);
    CHECK(c.historyWeight == 0.90f);
    CHECK(c.depthTolerance == 1.0f);
    CHECK(c.mipLodBias == -1.0f);
    CHECK(c.jitterPattern == JitterPattern::Checkerboard);
    CHECK(c.debugView == 7);
    CHECK(!c.enableMotionDilation);
    CHECK(c.jitterCompensation == -1.0f);
    CHECK(c.jitterDirection == -1);
    CHECK(c.projectionJitterSign == -1);
    CHECK(c.samplingStrategy == SamplingStrategy::StrategyB);
    CHECK(c.depthConvention == DepthConvention::Standard);
    CHECK(c.depthNear == 0.5f && c.depthFar == 5000.0f);

    // Defaults of a fresh config
    const CBRConfig fresh{};
    CHECK(fresh.jitterCompensation == 0.0f); // default 0.0: whole-pixel jitter absorbed by MapPixelToSample (C-01)
    CHECK(fresh.jitterDirection == 1);
    CHECK(fresh.projectionJitterSign == 1);
    CHECK(fresh.samplingStrategy == SamplingStrategy::StrategyA);
    CHECK(fresh.depthConvention == DepthConvention::Reversed);
    CHECK(fresh.msaaSamples == 2);

    WriteFile(dir / "msaa_test.ini", "[General]\nMsaaSamples = 1\n");
    CHECK(ConfigManager::Get().Load(dir / "msaa_test.ini"));
    CHECK(ConfigManager::Get().GetConfig().msaaSamples == 1);

    WriteFile(dir / "msaa_invalid.ini", "[General]\nMsaaSamples = 4\n");
    CHECK(ConfigManager::Get().Load(dir / "msaa_invalid.ini"));
    CHECK(ConfigManager::Get().GetConfig().msaaSamples == 1); // Invalid keeps previous (1)

    WriteFile(dir / "msaa_test2.ini", "[General]\nMsaaSamples = 2\n");
    CHECK(ConfigManager::Get().Load(dir / "msaa_test2.ini"));
    CHECK(ConfigManager::Get().GetConfig().msaaSamples == 2);

    // Invalid enum-like values keep the previous setting
    WriteFile(dir / "bad2.ini", "[Jitter]\nJitterDirection = 2\nProjectionJitterSign = 42\nSamplingStrategy = UnknownStrategy\n[Reconstruction]\nDepthConvention = sideways\n");
    CHECK(ConfigManager::Get().Load(dir / "bad2.ini"));
    CHECK(ConfigManager::Get().GetConfig().jitterDirection == -1);
    CHECK(ConfigManager::Get().GetConfig().projectionJitterSign == -1);
    CHECK(ConfigManager::Get().GetConfig().samplingStrategy == SamplingStrategy::StrategyB);
    CHECK(ConfigManager::Get().GetConfig().depthConvention == DepthConvention::Standard);

    // Hardened integer parsing (large 64-bit clamp) and quoted comment stripping
    WriteFile(dir / "hardened.ini",
        "[General]\nTargetWidth = 9999999999999999\nPreferredApi = \"Vulkan\" ; inline comment\n"
        "[Reconstruction]\nSharpeningStrength = 1.75\nEnableCameraMotionFallback = true\n"
        "[Debug]\nDebugView = 8\n");
    CHECK(ConfigManager::Get().Load(dir / "hardened.ini"));
    CHECK(ConfigManager::Get().GetConfig().targetWidth == 7680); // clamped to kMaxTargetWidth
    CHECK(ConfigManager::Get().GetConfig().preferredApi == GraphicsApi::Vulkan);
    CHECK(ConfigManager::Get().GetConfig().sharpeningStrength == 1.0f); // clamped to [0.0, 1.0]
    CHECK(ConfigManager::Get().GetConfig().enableCameraMotionFallback);
    CHECK(ConfigManager::Get().GetConfig().debugView == 7); // clamped to [0, 7]
    WriteFile(dir / "debug0.ini", "[Debug]\nDebugView = 0\n");
    CHECK(ConfigManager::Get().Load(dir / "debug0.ini"));
    CHECK(ConfigManager::Get().GetConfig().debugView == 0);
    ConfigManager::Get().Modify([](CBRConfig& cfg) {
        cfg.sharpeningStrength = 0.0f;
        cfg.enableCameraMotionFallback = false;
    });
}

static void TestConfigClampWarnings(const fs::path& dir) {
    // Section 6 #6 / M-01: Numeric out-of-range clamping must emit explicit log warnings
    const fs::path clampIni = dir / "clamp_warn.ini";
    const fs::path clampLog = dir / "clamp_warn.log";
    WriteFile(clampIni,
        "[General]\nTargetWidth = 100\n"
        "[Reconstruction]\nDepthTolerance = -5\nHistoryWeight = 999\n");
    Logger::Get().SetMinLevel(LogLevel::Warning);
    Logger::Get().Initialize(clampLog);
    CHECK(ConfigManager::Get().Load(clampIni));
    Logger::Get().Shutdown();
    const auto& clamped = ConfigManager::Get().GetConfig();
    CHECK(clamped.targetWidth == 720);
    CHECK(std::fabs(clamped.depthTolerance - 0.00001f) < 1e-6f); // P2: depth-min aligned to UI setter (1e-5)
    CHECK(clamped.historyWeight == 1.0f);
    const std::string logText = ReadFile(clampLog);
    CHECK(logText.find("Clamped TargetWidth") != std::string::npos);
    CHECK(logText.find("Clamped DepthTolerance") != std::string::npos);
    CHECK(logText.find("Clamped HistoryWeight") != std::string::npos);
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg = CBRConfig{}; });
    // Defect #15: restore the singleton logger (level + file) so later tests
    // do not inherit Warning-level/shut-down state from this test.
    Logger::Get().SetMinLevel(LogLevel::Info);
    Logger::Get().Initialize(dir / "cbr.log");
}

static void TestConfigMissingFileAndRoundTrip(const fs::path& dir) {
    CHECK(!ConfigManager::Get().Load(dir / "does_not_exist.ini"));

    const fs::path out = dir / "roundtrip.ini";
    CHECK(ConfigManager::Get().Save(out));
    const auto before = ConfigManager::Get().GetConfig();
    CHECK(ConfigManager::Get().Load(out));
    const auto& after = ConfigManager::Get().GetConfig();
    CHECK(after.targetWidth == before.targetWidth);
    CHECK(after.preferredApi == before.preferredApi);
    CHECK(after.historyWeight == before.historyWeight);
    CHECK(after.enableMotionDilation == before.enableMotionDilation);
    CHECK(after.jitterCompensation == before.jitterCompensation);
    CHECK(after.jitterDirection == before.jitterDirection);
    CHECK(after.projectionJitterSign == before.projectionJitterSign);
    CHECK(after.samplingStrategy == before.samplingStrategy);
    CHECK(after.depthConvention == before.depthConvention);
    CHECK(after.depthNear == before.depthNear && after.depthFar == before.depthFar);
    CHECK(after.sharpeningStrength == before.sharpeningStrength);
    CHECK(after.enableCameraMotionFallback == before.enableCameraMotionFallback);
    CHECK(after.forcedSceneRenderPassHandle == before.forcedSceneRenderPassHandle);
    CHECK(after.cameraMatrixVerified == before.cameraMatrixVerified);
    CHECK(after.enableProjectionJitterWrite == before.enableProjectionJitterWrite);
    CHECK(after.scopeSampleRateShading == before.scopeSampleRateShading);
    CHECK(after.shiftOnlyGeometryPasses == before.shiftOnlyGeometryPasses);

    // Verify DebugView = 7 (SampleDiff), Strategy A scoping flags & VelocityScale save/load round-trip cleanly
    const fs::path scopingIni = dir / "scoping.ini";
    WriteFile(scopingIni,
        "[General]\nInterceptFsr2 = false\n"
        "[Reconstruction]\nVelocityScaleX = -1.0\nVelocityScaleY = 0.75\nSkipStage2Guide = true\n"
        "[Jitter]\nScopeSampleRateShading = false\nShiftOnlyGeometryPasses = false\n"
        "[Debug]\nDebugView = 7\n");
    CHECK(ConfigManager::Get().Load(scopingIni));
    CHECK(!ConfigManager::Get().GetConfig().interceptFsr2);
    CHECK(ConfigManager::Get().GetConfig().skipStage2Guide);
    CHECK(!ConfigManager::Get().GetConfig().scopeSampleRateShading);
    CHECK(!ConfigManager::Get().GetConfig().shiftOnlyGeometryPasses);
    CHECK(ConfigManager::Get().GetConfig().debugView == 7);
    CHECK(std::fabs(ConfigManager::Get().GetConfig().velocityScaleX + 1.0f) < 1e-6f);
    CHECK(std::fabs(ConfigManager::Get().GetConfig().velocityScaleY - 0.75f) < 1e-6f);
    const fs::path scopingRoundtrip = dir / "scoping_roundtrip.ini";
    CHECK(ConfigManager::Get().Save(scopingRoundtrip));
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg = CBRConfig{}; });
    CHECK(!ConfigManager::Get().GetConfig().interceptFsr2); // default OFF (see config.h)
    CHECK(!ConfigManager::Get().GetConfig().skipStage2Guide);
    CHECK(ConfigManager::Get().GetConfig().velocityScaleX == 1.0f);
    CHECK(ConfigManager::Get().GetConfig().velocityScaleY == 1.0f);
    CHECK(ConfigManager::Get().Load(scopingRoundtrip));
    CHECK(!ConfigManager::Get().GetConfig().interceptFsr2);
    CHECK(ConfigManager::Get().GetConfig().skipStage2Guide);
    CHECK(!ConfigManager::Get().GetConfig().scopeSampleRateShading);
    CHECK(!ConfigManager::Get().GetConfig().shiftOnlyGeometryPasses);
    CHECK(ConfigManager::Get().GetConfig().debugView == 7);
    CHECK(std::fabs(ConfigManager::Get().GetConfig().velocityScaleX + 1.0f) < 1e-6f);
    CHECK(std::fabs(ConfigManager::Get().GetConfig().velocityScaleY - 0.75f) < 1e-6f);
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg = CBRConfig{}; });

    // Verify thread-safe Modify callback executes and commits successfully
    ConfigManager::Get().Modify([](CBRConfig& cfg) {
        cfg.targetWidth = 1920;
    });
    CHECK(ConfigManager::Get().GetConfig().targetWidth == 1920);
}

static void TestLoggerBufferingAndLevel(const fs::path& dir) {
    // Messages logged before Initialize() must be buffered and flushed, honoring the min level.
    Logger::Get().SetMinLevel(LogLevel::Info);
    CBR_LOG_INFO("early info %d", 1);
    Logger::Get().SetMinLevel(LogLevel::Warning);
    CBR_LOG_INFO("filtered info");
    CBR_LOG_WARN("late warning %d", 2);

    const fs::path log = dir / "test.log";
    Logger::Get().Initialize(log);
    Logger::Get().Shutdown();

    const std::string text = ReadFile(log);
    CHECK(text.find("early info 1") != std::string::npos);   // buffered before init
    CHECK(text.find("late warning 2") != std::string::npos);
    CHECK(text.find("filtered info") == std::string::npos);  // below min level

    // Security: embedded CR/LF in a message must not forge extra log lines.
    Logger::Get().SetMinLevel(LogLevel::Info);
    Logger::Get().Initialize(log);
    CBR_LOG_INFO("inject attempt\n[fake] forged line\r\nsecond");
    Logger::Get().Shutdown();
    const std::string text2 = ReadFile(log);
    CHECK(text2.find("inject attempt [fake] forged line  second") != std::string::npos);
    CHECK(text2.find("\n[fake] forged line") == std::string::npos);
}

static void TestLoggerFlushAndTruncation(const fs::path& dir) {
    // Async Flush() must synchronize the background writer before Shutdown(); >1023-char LogFmt emits truncation marker
    const fs::path flushLog = dir / "flush_trunc.log";
    Logger::Get().SetMinLevel(LogLevel::Info);
    Logger::Get().Initialize(flushLog);

    CBR_LOG_INFO("sync flush probe %d", 42);
    const std::string oversized(1200, 'A');
    CBR_LOG_INFO("%s", oversized.c_str());
    CBR_LOG_FLUSH();

    const std::string synced = ReadFile(flushLog);
    CHECK(synced.find("sync flush probe 42") != std::string::npos);
    CHECK(synced.find("...<truncated>") != std::string::npos);

    Logger::Get().Shutdown();
    Logger::Get().SetMinLevel(LogLevel::Info);
}

static void TestJitter() {
    ConfigManager::Get().Modify([](CBRConfig& c) { c = CBRConfig{}; });
    auto& j = JitterManager::Get();
    j.Initialize(3840, 2160);

    j.Update(0);
    const JitterOffset even = j.GetCurrentJitter();
    j.Update(1);
    const JitterOffset odd  = j.GetCurrentJitter();

    // Even frame is unjittered (samples on pixel centres); odd frame is shifted by exactly ONE full-res pixel in x.
    CHECK(even.x == 0.0f && even.y == 0.0f);
    CHECK(std::fabs(odd.x - 1.0f / 3840.0f) < 1e-12f);
    CHECK(odd.y == 0.0f); // horizontal only: a diagonal shift covers just half the pixels
    CHECK(std::fabs(j.GetJitterDelta().x - (odd.x - even.x)) < 1e-12f);

    // JitterScale must NOT change the geometry (coverage needs exactly one pixel)
    ConfigManager::Get().Modify([](CBRConfig& c) { c.jitterScale = 2.0f; });
    j.Update(1);
    CHECK(std::fabs(j.GetCurrentJitter().x - 1.0f / 3840.0f) < 1e-12f);
    ConfigManager::Get().Modify([](CBRConfig& c) { c.jitterScale = 1.0f; });

    // JitterDirection flips the shift
    ConfigManager::Get().Modify([](CBRConfig& c) { c.jitterDirection = -1; });
    j.Update(1);
    CHECK(std::fabs(j.GetCurrentJitter().x + 1.0f / 3840.0f) < 1e-12f);
    j.Update(0);
    CHECK(j.GetCurrentJitter().x == 0.0f);
    ConfigManager::Get().Modify([](CBRConfig& c) { c.jitterDirection = 1; });
    j.Update(1);

    // Apply/Remove must be exact inverses
    float m[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0.25f, 0.5f, 1, 0,  0, 0, 0, 1 };
    float orig[16];
    std::copy(m, m + 16, orig);
    j.ApplyJitterToProjection(m, true);
    j.RemoveJitterFromProjection(m, true);
    for (int i = 0; i < 16; ++i) CHECK(std::fabs(m[i] - orig[i]) < 1e-7f);

    // SetProjectionJitter must be idempotent without compounding offsets
    float out1[16];
    float out2[16];
    float snapshot[16];
    std::copy(orig, orig + 16, snapshot);
    j.SetProjectionJitter(out1, orig, true);
    j.SetProjectionJitter(out2, orig, true);
    for (int i = 0; i < 16; ++i) CHECK(std::fabs(out1[i] - out2[i]) < 1e-7f);

    // ...and must produce exactly what Apply produces from the same unjittered matrix
    float viaApply[16];
    std::copy(orig, orig + 16, viaApply);
    j.ApplyJitterToProjection(viaApply, true);
    for (int i = 0; i < 16; ++i) CHECK(std::fabs(out1[i] - viaApply[i]) < 1e-7f);

    // Non-aliased output leaves the unjittered source untouched
    for (int i = 0; i < 16; ++i) CHECK(orig[i] == snapshot[i]);

    // Item H-01 regression: repeated per-frame ApplyJitterToProjection + alternating frames must not drift
    float persistent[16];
    std::copy(orig, orig + 16, persistent);
    j.Initialize(3840, 2160);
    for (uint32_t frame = 0; frame < 200; ++frame) {
        j.Update(frame);
        const JitterOffset beforeDup = j.GetJitterDelta();
        j.ApplyJitterToProjection(persistent, true);
        // Duplicate Update/Apply in the same frame (repeated OnBeginFrame calls)
        j.Update(frame);
        CHECK(std::fabs(j.GetJitterDelta().x - beforeDup.x) < 1e-12f);
        CHECK(j.IsProjectionJitterApplied(persistent, frame, true));
        j.ApplyJitterToProjection(persistent, true);

        const float expectedDx = (frame & 1u) ? (2.0f / 3840.0f) : 0.0f;
        CHECK(std::fabs(persistent[8] - (orig[8] + expectedDx)) < 1e-7f);
        CHECK(std::fabs(persistent[9] - orig[9]) < 1e-7f);
    }

    // Engine overwriting the matrix cleanly back to unjittered values must refresh base instead of subtracting stale offset
    std::copy(orig, orig + 16, persistent);
    j.Update(2);
    j.ApplyJitterToProjection(persistent, true);
    CHECK(std::fabs(persistent[8] - orig[8]) < 1e-7f);

    // P0-5: Strategy-B sentinel shiftDir==0 must yield no viewport shift.
    CHECK(cbr::GetQuarterViewportShiftX(1u, 0) == 0.0f);
    CHECK(cbr::GetQuarterViewportShiftX(0u, 0) == 0.0f);
    CHECK(cbr::GetQuarterViewportShiftX(1u, 1) == -0.5f);
    CHECK(cbr::GetQuarterViewportShiftX(1u, -1) == 0.5f);
    CHECK(cbr::GetQuarterViewportShiftX(0u, 1) == 0.0f);
    CHECK(cbr::GetQuarterViewportShiftX(2u, -1) == 0.0f);

    // M-NEW-08: JitterManager::GetQuarterViewportShiftX must match checkerboard_mapping.h::GetQuarterViewportShiftX
    for (int dir : { 1, -1 }) {
        ConfigManager::Get().Modify([dir](CBRConfig& c) { c.jitterDirection = dir; });
        for (uint32_t frame : { 0u, 1u, 2u, 3u }) {
            CHECK(std::fabs(j.GetQuarterViewportShiftX(frame) - cbr::GetQuarterViewportShiftX(frame, dir)) < 1e-6f);
        }
    }
    // Strategy B fallback: IsForcingStrategyA() must reactivate Strategy A jitter & shift
    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.jitterDirection = 1;
        c.samplingStrategy = SamplingStrategy::StrategyB;
    });
    ReconstructionPass::Get().SetForceStrategyA(false);
    j.Update(1);
    CHECK(std::fabs(j.GetCurrentJitter().x) < 1e-7f);
    ReconstructionPass::Get().SetForceStrategyA(true);
    j.Update(1);
    CHECK(std::fabs(j.GetCurrentJitter().x) > 1e-7f);
    ReconstructionPass::Get().SetForceStrategyA(false);
    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.samplingStrategy = SamplingStrategy::StrategyA;
        c.jitterDirection = 1;
    });

    // Sudden FOV change (>8% delta in proj[0]) must trigger ForceHistoryReset
    (void)RenderTargetManager::Get().ConsumeForceHistoryReset();
    float zoomProj[16] = { 2.0f, 0, 0, 0,  0, 2.0f, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    j.Initialize(3840, 2160);
    j.Update(0);
    j.ApplyJitterToProjection(zoomProj, true);
    CHECK(!RenderTargetManager::Get().ConsumeForceHistoryReset());
    zoomProj[0] = 2.5f; // +25% FOV delta (>0.08 threshold)
    zoomProj[8] = 0.0f;
    zoomProj[9] = 0.0f;
    j.Update(1);
    j.ApplyJitterToProjection(zoomProj, true);
    CHECK(RenderTargetManager::Get().ConsumeForceHistoryReset());
    CHECK(!RenderTargetManager::Get().ConsumeForceHistoryReset());
}

// Geometric simulation of 2x MSAA checkerboard coverage, driven by the REAL JitterManager output.
// Independent of MapPixelToSample's closed form: positions come from the standard sample locations
// (sample 0 = (0.75,0.75), sample 1 = (0.25,0.25), y down) plus the jitter, and the pixel containing
// each sample position is found with floor().
static void TestCheckerboardGeometry() {
    constexpr int kW = 64, kH = 36; // target size (render target = 32 x 18)
    constexpr int kQW = kW / 2, kQH = kH / 2;

    for (int dir : { 1, -1 }) {
        ConfigManager::Get().Modify([dir](CBRConfig& c) { c.jitterDirection = dir; });
        JitterManager::Get().Initialize(kW, kH);

        int coverage[kH][kW] = {}; // how many frames natively shaded each pixel
        for (uint32_t parity = 0; parity < 2; ++parity) {
            JitterManager::Get().Update(parity);
            const double vpShiftX = static_cast<double>(JitterManager::Get().GetQuarterViewportShiftX(parity));
            for (int qy = 0; qy < kQH; ++qy) {
                for (int qx = 0; qx < kQW; ++qx) {
                    for (uint32_t s = 0; s < 2; ++s) {
                        // Real Vulkan/D3D12 Strategy A viewport equation: x_fb = 0.5 * u_target + vp.x => u_target = 2 * (qx + sx - vp.x)
                        const double px = 2.0 * (qx + kStandardSample2x[s].x - vpShiftX); // target-pixel units
                        const double py = 2.0 * (qy + kStandardSample2x[s].y);
                        const int tx = static_cast<int>(std::floor(px));
                        const int ty = static_cast<int>(std::floor(py));
                        // Every sample sits exactly on a pixel CENTRE (fractional part 0.5)
                        CHECK(std::fabs((px - std::floor(px)) - 0.5) < 1e-4);
                        CHECK(std::fabs((py - std::floor(py)) - 0.5) < 1e-4);
                        if (tx < 0 || tx >= kW || ty < 0 || ty >= kH) continue;
                        ++coverage[ty][tx];

                        const CheckerboardSample m = MapPixelToSample(tx, ty, parity, dir, kW);
                        CHECK(m.active);
                        CHECK(m.quarterX == qx && m.quarterY == qy && m.sample == s);
                    }
                }
            }
        }
        // Over two frames every interior pixel is natively shaded exactly once (the checkerboard is complete)
        int wrong = 0;
        for (int y = 0; y < kH; ++y) {
            for (int x = 2; x < kW - 2; ++x) {
                if (coverage[y][x] != 1) ++wrong;
            }
        }
        CHECK(wrong == 0);

        // Parity bookkeeping: even frames cover half of all pixels; odd frames exclude shifted out-of-bounds edge pixels (H-NEW-03)
        for (uint32_t parity = 0; parity < 2; ++parity) {
            int active = 0;
            for (int y = 0; y < kH; ++y)
                for (int x = 0; x < kW; ++x)
                    if (MapPixelToSample(x, y, parity, dir, kW).active) ++active;
            const int expectedActive = (parity == 0u) ? (kW * kH / 2) : (kW * kH / 2 - kH / 2);
            CHECK(active == expectedActive);
        }
        if (dir > 0) {
            CHECK(!MapPixelToSample(0, 1, 1, 1, kW).active);
        } else {
            CHECK(!MapPixelToSample(kW - 1, 0, 1, -1, kW).active);
        }
    }
    ConfigManager::Get().Modify([](CBRConfig& c) { c.jitterDirection = 1; });

    // Strategy B: Hardware Programmable Sample Locations (stationary viewport, shiftDir = 0)
    {
        int coverage[kH][kW] = {};
        for (uint32_t parity = 0; parity < 2; ++parity) {
            for (int qy = 0; qy < kQH; ++qy) {
                for (int qx = 0; qx < kQW; ++qx) {
                    for (uint32_t s = 0; s < 2; ++s) {
                        const double px = 2.0 * (qx + kCheckerboardSampleLocations[parity][s].x);
                        const double py = 2.0 * (qy + kCheckerboardSampleLocations[parity][s].y);
                        const int tx = static_cast<int>(std::floor(px));
                        const int ty = static_cast<int>(std::floor(py));
                        CHECK(std::fabs((px - std::floor(px)) - 0.5) < 1e-4);
                        CHECK(std::fabs((py - std::floor(py)) - 0.5) < 1e-4);
                        if (tx < 0 || tx >= kW || ty < 0 || ty >= kH) continue;
                        ++coverage[ty][tx];

                        const CheckerboardSample m = MapPixelToSample(tx, ty, parity, 0, kW);
                        CHECK(m.active);
                        CHECK(m.quarterX == qx && m.quarterY == qy && m.sample == s);
                    }
                }
            }
        }
        int wrong = 0;
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                if (coverage[y][x] != 1) ++wrong;
            }
        }
        CHECK(wrong == 0);

        for (uint32_t parity = 0; parity < 2; ++parity) {
            int active = 0;
            for (int y = 0; y < kH; ++y)
                for (int x = 0; x < kW; ++x)
                    if (MapPixelToSample(x, y, parity, 0, kW).active) ++active;
            CHECK(active == kW * kH / 2);
        }
    }

    // Negative controls: the previous schemes must be rejected by the same simulation
    auto covered = [&](double sx0, double sy0, double sx1, double sy1) {
        bool seen[kH][kW] = {};
        const double shifts[2][2] = { { sx0, sy0 }, { sx1, sy1 } };
        for (const auto& sh : shifts)
            for (int qy = 0; qy < kQH; ++qy)
                for (int qx = 0; qx < kQW; ++qx)
                    for (const auto& so : kStandardSample2x) {
                        const int tx = static_cast<int>(std::floor(2.0 * (qx + so.x) + sh[0]));
                        const int ty = static_cast<int>(std::floor(2.0 * (qy + so.y) + sh[1]));
                        if (tx >= 0 && tx < kW && ty >= 0 && ty < kH) seen[ty][tx] = true;
                    }
        int n = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 2; x < kW - 2; ++x)
                n += seen[y][x] ? 1 : 0;
        return n;
    };
    const int interior = kH * (kW - 4);
    CHECK(covered(0, 0, 1, 0) == interior);                    // Intel scheme: complete
    CHECK(covered(-0.5, 0, 0.5, 0) == interior);              // symmetric +/-0.5: complete (but samples on pixel edges)
    CHECK(covered(-0.5, -0.5, 0.5, 0.5) == interior / 2);     // old diagonal scheme: only half the pixels, ever
}

static void TestDepthConvention() {
    // Non-finite device depth must poison (NaN) and always fail the tolerance test.
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        CHECK(!std::isfinite(LinearizeDepth(nan, DepthConvention::Reversed, 0.1f, 0.0f)));
        CHECK(!std::isfinite(LinearizeDepth(inf, DepthConvention::Standard, 0.1f, 1000.0f)));
        CHECK(RelativeDepthDelta(nan, 1.0f) > 1.0f);
        CHECK(RelativeDepthDelta(1.0f, inf) > 1.0f);
        // Test near-zero denominator edge cases
        CHECK(!std::isfinite(LinearizeDepth(1.0f, DepthConvention::Standard, 0.0f, 0.0f)));
        CHECK(!std::isfinite(LinearizeDepth(0.0f, DepthConvention::Reversed, 0.0f, 0.0f)));
        // H-NEW-01: Reversed-Z infinite far plane near camera (d ~= 1.0) must yield zNear (0.1), never NaN
        const float zNearInf1 = LinearizeDepth(1.0f, DepthConvention::Reversed, 0.1f, 0.0f);
        const float zNearInfClose = LinearizeDepth(0.9999999f, DepthConvention::Reversed, 0.1f, 0.0f);
        CHECK(std::isfinite(zNearInf1) && std::fabs(zNearInf1 - 0.1f) < 1e-6f);
        CHECK(std::isfinite(zNearInfClose) && std::fabs(zNearInfClose - 0.1f) < 1e-5f);
    }
    // Round trip: project a view-space distance to device depth, linearize it back.
    for (double z : { 0.2, 1.0, 10.0, 100.0, 1000.0, 5000.0 }) {
        const double n = 0.1, f = 10000.0;
        const double dStd = f * (z - n) / (z * (f - n));  // standard: 0 near .. 1 far
        const double dRev = 1.0 - dStd;                   // reversed: 1 near .. 0 far
        const double dInf = n / z;                        // reversed, infinite far plane

        const float zStd = LinearizeDepth(static_cast<float>(dStd), DepthConvention::Standard, 0.1f, 10000.0f);
        const float zRev = LinearizeDepth(static_cast<float>(dRev), DepthConvention::Reversed, 0.1f, 10000.0f);
        const float zInf = LinearizeDepth(static_cast<float>(dInf), DepthConvention::Reversed, 0.1f, 0.0f);

        // float32 device depth limits precision (esp. standard-Z far away), so allow a tolerance
        CHECK(std::fabs(zRev - z) / z < 5e-3);
        CHECK(std::fabs(zInf - z) / z < 1e-4);
        if (z <= 100.0) CHECK(std::fabs(zStd - z) / z < 5e-3);
    }

    // Scale invariance: a 1% depth change gives the same relative delta at 1 m and at 1 km (reversed, infinite far)
    auto relDelta = [](double z) {
        const double n = 0.1;
        const float a = LinearizeDepth(static_cast<float>(n / z), DepthConvention::Reversed, 0.1f, 0.0f);
        const float b = LinearizeDepth(static_cast<float>(n / (z * 1.01)), DepthConvention::Reversed, 0.1f, 0.0f);
        return RelativeDepthDelta(a, b);
    };
    CHECK(std::fabs(relDelta(1.0) - relDelta(1000.0)) < 2e-3);
    CHECK(relDelta(1.0) > 0.008 && relDelta(1.0) < 0.012);

    // ...whereas an ABSOLUTE threshold on raw reversed-Z depth is not: the same 1% step differs by ~1000x
    const double absNear = std::fabs(0.1 / 1.0 - 0.1 / 1.01);
    const double absFar  = std::fabs(0.1 / 1000.0 - 0.1 / 1010.0);
    CHECK(absNear / absFar > 500.0);

    // Sanitisation: Standard needs a finite far plane
    const DepthRange r1 = SanitizeDepthRange(DepthConvention::Standard, 0.1f, 0.0f);
    CHECK(r1.zFar == 1000.0f && r1.zNear == 0.1f);
    const DepthRange r2 = SanitizeDepthRange(DepthConvention::Reversed, 0.1f, 0.0f);
    CHECK(r2.zFar == 0.0f); // infinite far is valid for Reversed
    const DepthRange r3 = SanitizeDepthRange(DepthConvention::Standard, 5.0f, 2.0f);
    CHECK(r3.zFar == 1000.0f); // far <= near is invalid
}

static void TestPushConstantBuilder() {
    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.depthTolerance = 0.02f;
        c.historyWeight = 0.8f;
        c.colorSpace = ColorSpace::RGB;
        c.enableSpatialFallback = false;
        c.enableMotionDilation = false;
        c.jitterCompensation = -1.0f;
        c.jitterScale = 1.0f;
        c.jitterDirection = -1;
        c.depthConvention = DepthConvention::Standard;
        c.depthNear = 0.5f;
        c.depthFar = 0.0f; // invalid for Standard -> must be sanitised
    });

    RenderTargetManager::Get().Initialize(3840, 2160);
    JitterManager::Get().Initialize(3840, 2160);
    JitterManager::Get().Update(0);
    JitterManager::Get().Update(1);

    const ReconstructionPushConstants pc = BuildReconstructionPushConstants(7);
    CHECK(pc.targetResolution[0] == 3840.0f && pc.targetResolution[1] == 2160.0f);
    CHECK(std::fabs(pc.invTargetResolution[0] - 1.0f / 3840.0f) < 1e-12f);
    CHECK(pc.frameIndex == 7);

    // Camera cut / reset verification: ResetHistory preserves pc.frameIndex parity and sets UBO reservedPad bit 4 for 1 dispatch
    RenderTargetManager::Get().ResetHistory();
    const ReconstructionPushConstants pcReset = BuildReconstructionPushConstants(7);
    CHECK(pcReset.frameIndex == 7);
    const CBRCameraUniforms uReset = ReconstructionPass::Get().BuildCameraUniforms(true);
    CHECK((uReset.reservedPad & 16u) != 0u);
    const CBRCameraUniforms uAfter = ReconstructionPass::Get().BuildCameraUniforms(true);
    CHECK((uAfter.reservedPad & 16u) == 0u);
    const ReconstructionPushConstants pcNext = BuildReconstructionPushConstants(8);
    CHECK(pcNext.frameIndex == 8);
    CHECK(pc.depthTolerance == 0.02f && pc.historyWeight == 0.8f);
    CHECK(pc.colorSpace == 1u);
    CHECK(pc.enableSpatialFallback == 0u);
    CHECK(pc.enableMotionDilation == 0u);
    CHECK(pc.jitterCompensation == -1.0f);
    CHECK(pc.shiftDirection == -1);
    CHECK(pc.depthMode == 0u);
    CHECK(pc.depthNear == 0.5f && pc.depthFar == 1000.0f);
    CHECK(std::fabs(pc.jitterDelta[0] - JitterManager::Get().GetJitterDelta().x) < 1e-12f);

    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.enableSpatialFallback = true;
        c.enableMotionDilation = true;
        c.colorSpace = ColorSpace::YCoCg;
        c.jitterCompensation = 0.0f;
        c.jitterDirection = 1;
        c.depthConvention = DepthConvention::Reversed;
    });
    const ReconstructionPushConstants pc2 = BuildReconstructionPushConstants(0);
    CHECK(pc2.enableSpatialFallback == 1u && pc2.enableMotionDilation == 1u && pc2.colorSpace == 0u);
    CHECK(pc2.shiftDirection == 1 && pc2.depthMode == 1u && pc2.depthFar == 0.0f);

    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.colorSpace = ColorSpace::ICtCp;
        c.samplingStrategy = SamplingStrategy::StrategyB;
    });
    JitterManager::Get().Update(1);
    const ReconstructionPushConstants pc3 = BuildReconstructionPushConstants(1);
    CHECK(pc3.colorSpace == 2u);
    CHECK(pc3.shiftDirection == 0);
    CHECK(pc3.jitterDelta[0] == 0.0f && pc3.jitterDelta[1] == 0.0f);

    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.samplingStrategy = SamplingStrategy::StrategyA;
    });
}

static void TestRenderTargets() {
    auto& r = RenderTargetManager::Get();
    // Invalid extents must be rejected without clobbering the last good state.
    r.Initialize(3840, 2160);
    const auto good = r.GetDimensions();
    r.Initialize(0, 0);
    CHECK(r.GetDimensions().fullWidth == good.fullWidth);
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 2; });
    r.Initialize(3840, 2160);
    // C-04/C-05/C-06 format legality checks:
    CHECK(!RenderTargetManager::IsDepthCopyFormatCompatible(130u, 126u));
    CHECK(RenderTargetManager::IsDepthCopyFormatCompatible(130u, 130u));
    CHECK(!RenderTargetManager::IsColorCopyFormatCompatible(103u, 97u));
    VulkanImageMetadata velMeta{};
    velMeta.width = 1920u;
    velMeta.height = 1080u;
    velMeta.samples = 1u;
    velMeta.format = 83u; // VK_FORMAT_R16G16_SFLOAT
    CHECK(!r.CanCopyToVelocity(velMeta)); // 1x velocity cannot vkCmdCopyImage into 2x MSAA velocity target
    VulkanImageMetadata vel2xMeta = velMeta;
    vel2xMeta.samples = 2u;
    CHECK(r.CanCopyToVelocity(vel2xMeta));
    VulkanImageMetadata hdr122{};
    hdr122.width = 3840u;
    hdr122.height = 2160u;
    hdr122.samples = 1u;
    hdr122.format = 122u; // VK_FORMAT_B10G11R11_UFLOAT_PACK32
    CHECK(r.ShouldBlitReconstructionToSceneColor(reinterpret_cast<void*>(0x1234), false, 3840u, 2160u, hdr122));
    // 4K 2x MSAA: qColor(33,177,600) + qDepth(16,588,800) + histColorB10G11R11(66,355,200) + histDepth(66,355,200)
    //           + swapchainGuide(16,588,800) + presentOutRGBA8(33,177,600) + velocity2x(16,588,800) = 248,832,000 bytes (237.30 MiB)
    CHECK(r.GetTotalAllocatedVramBytes() == 248832000u);
    const double mib = static_cast<double>(r.GetTotalAllocatedVramBytes()) / (1024.0 * 1024.0);
    CHECK(std::fabs(mib - 237.30) < 0.01);

    // 1080p 2x MSAA (the AMD Vega 7 profile): 62,208,000 bytes = 59.33 MiB
    r.Initialize(1920, 1080);
    CHECK(r.GetTotalAllocatedVramBytes() == 62208000u);

    // Single-sample 1x ASO mode (includes SwapchainGuide + PresentOut + 1x velocity):
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 1; });
    r.Initialize(3840, 2160);
    CHECK(r.GetTotalAllocatedVramBytes() == 215654400u);

    // 720p 1x ASO mode:
    r.Initialize(1280, 720);
    CHECK(r.GetTotalAllocatedVramBytes() == 23961600u);

    // Reset back to 2x MSAA for subsequent tests
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 2; });
    r.Initialize(3840, 2160);

    CHECK(r.GetDimensions().quarterWidth == (3840u >> 1) && r.GetDimensions().quarterHeight == (2160u >> 1));
    CHECK(r.IsTargetInterceptCandidate(3840, 2160, 0));
    CHECK(!r.IsTargetInterceptCandidate(1920, 1080, 0));

    CHECK(r.GetCurrentHistoryIndex() == 0 && r.GetPreviousHistoryIndex() == 1);
    {
        // Frame 0..2 ping-pong contract matching DispatchVulkan + SwapHistoryBuffers + Step 3 blit (Item C-02):
        // Before swap: readIdx = GetCurrentHistoryIndex(), writeIdx = 1 - readIdx.
        // After SwapHistoryBuffers(): GetCurrentHistoryIndex() equals the just-written writeIdx.
        for (uint32_t frame = 0; frame < 3; ++frame) {
            const uint32_t activeSetIdx = r.GetCurrentHistoryIndex() & 1u;
            const uint32_t readIdx = activeSetIdx;
            const uint32_t writeIdx = 1u - activeSetIdx;
            CHECK(readIdx != writeIdx);
            r.SwapHistoryBuffers();
            const uint32_t justWrittenAfterSwap = r.GetCurrentHistoryIndex() & 1u;
            CHECK(justWrittenAfterSwap == writeIdx);
        }
    }
    r.ResetHistory();
    CHECK(r.ConsumeForceHistoryReset());
    CHECK(!r.ConsumeForceHistoryReset()); // Verify exchange(false) consumes the flag

    // Vulkan resource lifecycle sanity checks
    CHECK(!r.AreVulkanResourcesCreated());
    CHECK(!r.CreateVulkanResources(nullptr, nullptr));
    r.DestroyVulkanResources();
    CHECK(!r.AreVulkanResourcesCreated());
    CHECK(r.GetCurrentHistoryIndex() == 0);
    CHECK(r.GetVulkanResources().historyColor[0].currentLayout == 0);
    CHECK(r.GetVulkanResources().historyDepth[0].aspectMask == 1);
    r.SetVulkanImageLayout(nullptr, 5);
    CHECK(r.GetVulkanImageLayout(nullptr) == 0);

    // C-01 / C-04 Vulkan attachment & blit safety checks
    CHECK(RenderTargetManager::IsVulkanDepthFormat(126));  // D32_SFLOAT
    CHECK(RenderTargetManager::IsVulkanDepthFormat(129));  // D24_UNORM_S8_UINT
    CHECK(!RenderTargetManager::IsVulkanDepthFormat(127)); // S8_UINT is stencil-only, not depth
    CHECK(!RenderTargetManager::IsVulkanDepthFormat(97));  // R16G16B16A16_SFLOAT
    CHECK(RenderTargetManager::GetBarrierDepthAspect(126, 2u) == 2u);
    CHECK(RenderTargetManager::GetBarrierDepthAspect(130, 2u) == 6u);
    CHECK(RenderTargetManager::GetBarrierDepthAspect(129, 2u) == 6u);
    CHECK(RenderTargetManager::IsDepthCopyFormatCompatible(100, 100));
    CHECK(!RenderTargetManager::IsDepthCopyFormatCompatible(126, 100)); // depth -> color copy disallowed
    CHECK(RenderTargetManager::IsDepthCopyFormatCompatible(126, 126));  // D32_SFLOAT -> D32_SFLOAT allowed
    CHECK(!RenderTargetManager::IsDepthCopyFormatCompatible(130, 126)); // D32_SFLOAT_S8_UINT -> D32_SFLOAT disallowed (VUID-01548, C-04)
    CHECK(!RenderTargetManager::IsDepthCopyFormatCompatible(124, 126)); // D16_UNORM -> D32_SFLOAT disallowed (16bpp vs 32bpp)

    r.Initialize(3840, 2160);
    // Default preferred depth format is 130 (D32_SFLOAT_S8_UINT for RDR2); verify 130 passes, then switch to 126 for D32_SFLOAT tests.
    const VulkanImageMetadata validDepthS8{ 3840, 2160, 130, 2, 0x21 };
    CHECK(r.CanCopyToQuarterDepth(validDepthS8));
    r.SetPreferredVulkanDepthFormat(126u);
    const VulkanImageMetadata validColor{ 3840, 2160, 97, 2, 0x11 }; // 0x10 COLOR_ATTACHMENT | 0x01 TRANSFER_SRC
    const VulkanImageMetadata color32bpp{ 3840, 2160, 37, 2, 0x11 };
    const VulkanImageMetadata singleSampleColor{ 3840, 2160, 97, 1, 0x13 }; // 0x10 COLOR_ATTACHMENT | 0x01 TRANSFER_SRC | 0x02 TRANSFER_DST
    const VulkanImageMetadata validDepth{ 3840, 2160, 126, 2, 0x21 }; // 0x20 DEPTH_ATTACHMENT | 0x01 TRANSFER_SRC
    const VulkanImageMetadata depthColorMismatch{ 3840, 2160, 100, 2, 0x11 };
    const VulkanImageMetadata singleSampleDepth{ 3840, 2160, 126, 1, 0x21 };
    const VulkanImageMetadata depthMetaDst{ 3840, 2160, 126, 1, 0x22 };
    const VulkanImageMetadata tooSmallColor{ 960, 540, 97, 2, 0x11 };
    const VulkanImageMetadata validVel{ 1920, 1080, 97, 1, 0x11 };
    CHECK(RenderTargetManager::IsColorCopyFormatCompatible(97, 97));
    CHECK(!RenderTargetManager::IsColorCopyFormatCompatible(103, 97)); // R32G32_SFLOAT -> RGBA16F raw copy disallowed (C-05)
    CHECK(!RenderTargetManager::IsColorCopyFormatCompatible(37, 97));  // 32bpp RGBA8 -> 64bpp RGBA16F disallowed
    CHECK(r.CanCopyToQuarterColor(validColor));
    CHECK(!r.CanCopyToQuarterColor(color32bpp));
    CHECK(!r.CanCopyToQuarterColor(singleSampleColor));
    CHECK(!r.CanCopyToQuarterColor(tooSmallColor));
    CHECK(r.CanCopyToQuarterDepth(validDepth));
    CHECK(!r.CanCopyToQuarterDepth(depthColorMismatch));
    CHECK(!r.CanCopyToQuarterDepth(singleSampleDepth));

    // Item H-07: Verify VK_IMAGE_USAGE_TRANSFER_SRC_BIT validation
    const VulkanImageMetadata colorNoTransferSrc{ 3840, 2160, 97, 2, 0x10 }; // Missing TRANSFER_SRC_BIT
    CHECK(!r.CanCopyToQuarterColor(colorNoTransferSrc));
    const VulkanImageMetadata depthNoTransferSrc{ 3840, 2160, 126, 2, 0x20 }; // Missing TRANSFER_SRC_BIT
    CHECK(!r.CanCopyToQuarterDepth(depthNoTransferSrc));
    const VulkanImageMetadata velNoTransferSrc{ 1920, 1080, 97, 1, 0x10 }; // Missing TRANSFER_SRC_BIT
    CHECK(!r.CanCopyToVelocity(velNoTransferSrc));

    // Verify 1x ASO single-sample copies when msaaSamples == 1
    const VulkanImageMetadata b10g11r11SingleSample{ 3840, 2160, 122, 1, 0x11 };
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 1; });
    r.Initialize(3840, 2160);
    CHECK(r.CanCopyToQuarterColor(singleSampleColor));
    CHECK(r.CanCopyToQuarterColor(b10g11r11SingleSample)); // Format 122 allowed via 1x BlitToImage conversion (C-06)
    CHECK(!r.CanCopyToQuarterColor(validColor)); // 2x rejected in 1x mode
    CHECK(r.CanCopyToQuarterDepth(singleSampleDepth));
    CHECK(!r.CanCopyToQuarterDepth(validDepth)); // 2x rejected in 1x mode
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 2; });
    r.Initialize(3840, 2160);
    CHECK(!r.CanCopyToQuarterColor(b10g11r11SingleSample)); // Format 122 rejected in 2x mode
    const VulkanImageMetadata vel32bpp{ 1920, 1080, 37, 1, 0x11 };
    const VulkanImageMetadata msaa2xVel{ 1920, 1080, 83, 2, 0x17 };
    const VulkanImageMetadata msaa4xVel{ 1920, 1080, 83, 4, 0x17 };
    const VulkanImageMetadata msaaVelNoSrc{ 1920, 1080, 83, 2, 0x10 };
    // In 2x MSAA mode, velocity target is 2x MSAA: 1x copy/blit and 2x->1x resolve are disabled
    CHECK(!r.CanCopyToVelocity(validVel));
    CHECK(!r.CanCopyToVelocity(vel32bpp));
    CHECK(!r.CanCopyToVelocity(validColor)); // 2x HDR format 97 != 83
    CHECK(r.CanCopyToVelocity(msaa2xVel));
    CHECK(!r.CanResolveToVelocity(msaa2xVel));
    // In 1x ASO mode, velocity target is 1x: 1x copy/blit and MSAA->1x resolve are enabled
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 1; });
    r.Initialize(3840, 2160);
    CHECK(r.CanCopyToVelocity(validVel));
    CHECK(r.CanCopyToVelocity(vel32bpp)); // 1x color velocity buffer converted via BlitToImage to R16G16_SFLOAT (C-05/C-06)
    CHECK(r.CanResolveToVelocity(msaa2xVel));    // C-02: MSAA G-buffer velocity resolved to 1x R16G16_SFLOAT
    CHECK(r.CanResolveToVelocity(msaa4xVel));
    CHECK(!r.CanResolveToVelocity(validVel));    // 1x source uses copy/blit, not resolve
    CHECK(!r.CanResolveToVelocity(validColor));  // mismatched format (97 != 83) rejected
    CHECK(!r.CanResolveToVelocity(msaaVelNoSrc)); // missing TRANSFER_SRC_BIT rejected
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 2; });
    r.Initialize(3840, 2160);

    const int fakeImg = 1;
    // Item H-07: Verify VK_IMAGE_USAGE_TRANSFER_DST_BIT validation
    const VulkanImageMetadata dstNoTransferDst{ 3840, 2160, 97, 1, 0x11 }; // Missing TRANSFER_DST_BIT (0x02)
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160, dstNoTransferDst));
    CHECK(r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160));
    CHECK(r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160, singleSampleColor));
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160, color32bpp));    // 2x MSAA & missing TRANSFER_DST_BIT invalid
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160, validColor));    // 2x MSAA blit dst invalid (C-04)
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 3840, 2160, depthMetaDst));  // depth dst invalid (C-04)
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, true, 3840, 2160));                 // never blit swapchain mid-frame (C-04)
    CHECK(!r.ShouldBlitReconstructionToSceneColor(&fakeImg, false, 1920, 1080));                // never downsample into quarter-res pass
    CHECK(!r.ShouldBlitReconstructionToSceneColor(nullptr, false, 3840, 2160));

    // Section 4.10: Centralized ValidateImageTransfer verification
    const VulkanImageMetadata quarterDstMeta{ 1920, 1080, 97, 2, 0x12 }; // 0x10 COLOR_ATTACHMENT | 0x02 TRANSFER_DST
    const VulkanImageMetadata smallWidthColor{ 1920, 2160, 97, 1, 0x11 };
    const VulkanImageMetadata smallHeightColor{ 3840, 1080, 97, 1, 0x11 };
    CHECK(RenderTargetManager::ValidateImageTransfer(validColor, quarterDstMeta, false));
    CHECK(!RenderTargetManager::ValidateImageTransfer(validColor, singleSampleColor, false)); // sample count mismatch
    CHECK(RenderTargetManager::ValidateImageTransfer(singleSampleColor, singleSampleColor, true)); // valid 1x color blit
    CHECK(!RenderTargetManager::ValidateImageTransfer(smallWidthColor, singleSampleColor, true));  // srcWidth < dstWidth rejected (VUID-00244)
    CHECK(!RenderTargetManager::ValidateImageTransfer(smallHeightColor, singleSampleColor, true)); // srcHeight < dstHeight rejected (VUID-00244)
    CHECK(!RenderTargetManager::ValidateImageTransfer(singleSampleColor, depthMetaDst, true)); // color -> depth blit disallowed

    // Odd extent initialization must round up to even (matching OnSwapchainRecreated)
    r.Initialize(1919, 1079);
    CHECK(r.GetDimensions().fullWidth == 1920 && r.GetDimensions().fullHeight == 1080);

    // Quarter-pass candidate dimensions, D16_S8 aspect mask, preferred depth format validation, & ForceHistoryReset
    r.Initialize(1920, 1080);
    CHECK(r.IsQuarterPassCandidate(960u, 540u));
    CHECK(!r.IsQuarterPassCandidate(961u, 540u));
    CHECK(!r.IsQuarterPassCandidate(1920u, 1080u));
    CHECK(RenderTargetManager::GetBarrierDepthAspect(128u, 2u) == 6u);
    r.SetPreferredVulkanDepthFormat(126u);
    CHECK(r.GetPreferredVulkanDepthFormat() == 126u);
    r.SetPreferredVulkanDepthFormat(999u); // Invalid format ignored without clobbering 126
    CHECK(r.GetPreferredVulkanDepthFormat() == 126u);
    r.SetPreferredVulkanDepthFormat(130u);
    r.SwapHistoryBuffers();
    CHECK(r.GetCurrentHistoryIndex() == 1u);
    r.ForceHistoryReset();
    CHECK(r.GetCurrentHistoryIndex() == 0u);
    CHECK(r.ConsumeForceHistoryReset());
    CHECK(!r.ConsumeForceHistoryReset());
    r.Initialize(3840, 2160);

    // DX12 resource lifecycle sanity checks (Item H-02)
    CHECK(!r.AreDX12ResourcesCreated());
    CHECK(!r.CreateDX12Resources(nullptr));
    r.DestroyDX12Resources();
    CHECK(!r.AreDX12ResourcesCreated());
    r.SetDX12ResourceState(nullptr, 0x40);
    CHECK(r.GetDX12ResourceState(nullptr) == 0);
}

static void TestPushConstantLayout() {
    CHECK(sizeof(ReconstructionPushConstants) == 80);
}

static void TestProjectionJitterSign() {
    auto& j = JitterManager::Get();
    j.Initialize(3840, 2160);
    j.Update(1); // odd frame has non-zero jitter in X

    const JitterOffset jitter = j.GetCurrentJitter();
    CHECK(jitter.x > 0.0f);

    // Default: projectionJitterSign = +1
    ConfigManager::Get().Modify([](CBRConfig& c) { c.projectionJitterSign = 1; });
    auto [ndcDx1, ndcDy1] = j.ComputeProjectionOffset(jitter, false);
    CHECK(ndcDx1 > 0.0f);
    CHECK(std::fabs(ndcDx1 - 2.0f * jitter.x) < 1e-7f);

    // Negated: projectionJitterSign = -1
    ConfigManager::Get().Modify([](CBRConfig& c) { c.projectionJitterSign = -1; });
    auto [ndcDx2, ndcDy2] = j.ComputeProjectionOffset(jitter, false);
    CHECK(ndcDx2 < 0.0f);
    CHECK(std::fabs(ndcDx2 + 2.0f * jitter.x) < 1e-7f);
    CHECK(std::fabs(ndcDx1 + ndcDx2) < 1e-7f);

    // Vulkan Y-flip behavior
    JitterOffset arbitraryJitter{ 0.001f, 0.002f };
    ConfigManager::Get().Modify([](CBRConfig& c) { c.projectionJitterSign = 1; });
    auto [vkX, vkY] = j.ComputeProjectionOffset(arbitraryJitter, true);
    auto [dxX, dxY] = j.ComputeProjectionOffset(arbitraryJitter, false);
    CHECK(vkX == dxX);
    CHECK(vkY == -dxY);

    // Reset default
    ConfigManager::Get().Modify([](CBRConfig& c) { c.projectionJitterSign = 1; });
}

static void TestReconstructionPass(const fs::path& dir) {
    auto& pass = ReconstructionPass::Get();

    // 1. Loading non-existent or invalid SPIR-V files returns empty
    CHECK(pass.LoadSpvFile(dir / "missing.spv").empty());

    const fs::path invalidSpv = dir / "bad_magic.spv";
    uint32_t badWords[4] = { 0x12345678, 1, 2, 3 };
    {
        std::ofstream out(invalidSpv, std::ios::binary);
        out.write(reinterpret_cast<const char*>(badWords), sizeof(badWords));
    }
    CHECK(pass.LoadSpvFile(invalidSpv).empty());

    // 2. Loading valid SPIR-V buffer starting with magic 0x07230203
    const fs::path validSpv = dir / "valid_dummy.spv";
    uint32_t goodWords[4] = { 0x07230203, 0x00010000, 0, 0 };
    {
        std::ofstream out(validSpv, std::ios::binary);
        out.write(reinterpret_cast<const char*>(goodWords), sizeof(goodWords));
    }
    const auto loaded = pass.LoadSpvFile(validSpv);
    CHECK(loaded.size() == 4);
    if (loaded.size() == 4) { // Defect #14: never index past a failed load
        CHECK(loaded[0] == 0x07230203);
    }

    // 3. Deferred Vulkan initialization with null device (mock test environment)
    pass.Shutdown();
    CHECK(!pass.IsInitialized());
    CHECK(pass.GetDescriptorSetLayout() == nullptr);
    CHECK(pass.GetDescriptorPool() == nullptr);
    CHECK(pass.GetDescriptorSet(0) == nullptr);
    CHECK(pass.GetDescriptorSet(1) == nullptr);
    CHECK(pass.InitializeVulkan(nullptr, nullptr));
    CHECK(pass.IsInitialized());

    // 4. Safe dispatch, barrier transition, copy, and blit with null command buffer
    pass.ResetLayoutTransitions();
    pass.EnsureInitialLayoutsTransitioned(nullptr);
    CHECK(!pass.DispatchVulkan(nullptr, 0));
    CHECK(!pass.DispatchDX12(nullptr, 0));
    pass.TransitionImageLayout(nullptr, nullptr, 0, 1, 0, 0, 0, 0);
    pass.CopyImageRegion(nullptr, nullptr, nullptr, 0, 0, 0, 0, 1920, 1080, 1, 2, 5, 2, 5, 1);
    pass.BlitToImage(nullptr, nullptr, nullptr, 1920, 1080, 3840, 2160, 2, 1, 2);

    // 5. Camera UBO layout, matrix inversion & RCAS/VelocityScale uniform propagation (Sections 5.4 & 5.6)
    CHECK(sizeof(CBRCameraUniforms) == 160);
    pass.ClearCameraMatrices();
    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.sharpeningStrength = 0.65f;
        c.velocityScaleX = -1.0f;
        c.velocityScaleY = 0.5f;
        c.enableCameraMotionFallback = true;
    });
    const CBRCameraUniforms uEmpty = pass.BuildCameraUniforms();
    CHECK(std::fabs(uEmpty.sharpeningStrength - 0.65f) < 1e-6f);
    CHECK(std::fabs(uEmpty.velocityScaleX + 1.0f) < 1e-6f);
    CHECK(std::fabs(uEmpty.velocityScaleY - 0.5f) < 1e-6f);
    CHECK(uEmpty.enableCameraFallback == 1u);
    CHECK(uEmpty.hasCameraMatrices == 0u);
    CHECK(!pass.IsVulkanFloat16Enabled());
    pass.SetVulkanFloat16Enabled(true);
    CHECK(pass.IsVulkanFloat16Enabled());
    pass.SetVulkanFloat16Enabled(false);
    pass.InvalidateCachedVulkanImageViews(nullptr);

    const float singularMat[16] = {};
    float singularOut[16]{};
    CHECK(!ReconstructionPass::InvertMatrix4x4(singularMat, singularOut));

    // Invertible non-trivial column-major 4x4 projection/view matrix
    const float matA[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.5f, 1.0f,
        1.0f, -0.5f, 0.25f, 1.0f
    };
    float invA[16]{};
    CHECK(ReconstructionPass::InvertMatrix4x4(matA, invA));
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float dot = 0.0f;
            for (int k = 0; k < 4; ++k) {
                dot += matA[k * 4 + row] * invA[col * 4 + k];
            }
            const float expected = (row == col) ? 1.0f : 0.0f;
            CHECK(std::fabs(dot - expected) < 1e-5f);
        }
    }

    CHECK(pass.SetCameraMatrices(matA));
    const CBRCameraUniforms uSet = pass.BuildCameraUniforms();
    CHECK(uSet.hasCameraMatrices == 1u);
    CHECK(std::fabs(uSet.currViewProjInv[0] - invA[0]) < 1e-6f);
    CHECK(std::fabs(uSet.prevViewProj[12] - matA[12]) < 1e-6f);

    // Test matrix advancing & idempotent duplicate call within same frame (Item H-01)
    float matB[16];
    std::memcpy(matB, matA, sizeof(matB));
    matB[12] += 5.0f; // Translated along X
    CHECK(pass.SetCameraMatrices(matB));
    const CBRCameraUniforms uSetB = pass.BuildCameraUniforms();
    CHECK(std::fabs(uSetB.prevViewProj[12] - matA[12]) < 1e-6f); // prevViewProj advanced to matA

    // Duplicate call with same matrix in same frame should NOT clobber prevViewProj
    CHECK(pass.SetCameraMatrices(matB));
    const CBRCameraUniforms uSetB2 = pass.BuildCameraUniforms();
    CHECK(std::fabs(uSetB2.prevViewProj[12] - matA[12]) < 1e-6f); // prevViewProj STILL matA!

    pass.ClearCameraMatrices();
    CHECK(pass.BuildCameraUniforms().hasCameraMatrices == 0u);
    ConfigManager::Get().Modify([](CBRConfig& c) {
        c.sharpeningStrength = 0.0f;
        c.velocityScaleX = 1.0f;
        c.velocityScaleY = 1.0f;
        c.enableCameraMotionFallback = false;
    });

    // 6. Clean shutdown
    pass.Shutdown();
    CHECK(!pass.IsInitialized());
    CHECK(pass.GetDescriptorSetLayout() == nullptr);
    CHECK(pass.GetDescriptorPool() == nullptr);
    CHECK(pass.GetDescriptorSet(0) == nullptr);
    CHECK(pass.GetDescriptorSet(1) == nullptr);
}

static void TestPatternScanner() {
    // 1. Parsing IDA-style patterns
    std::vector<uint8_t> bytes;
    std::string mask;
    CHECK(PatternScanner::ParseIdaPattern("48 8B 05 ? ? ? ? 48 8B 48 08", bytes, mask));
    CHECK(bytes.size() == 11);
    CHECK(mask == "xxx????xxxx");
    CHECK(bytes[0] == 0x48 && bytes[1] == 0x8B && bytes[2] == 0x05);
    CHECK(bytes[3] == 0x00 && bytes[6] == 0x00);
    CHECK(bytes[7] == 0x48 && bytes[8] == 0x8B && bytes[9] == 0x48 && bytes[10] == 0x08);

    // 2. Searching byte buffer
    const uint8_t mockMemory[] = {
        0x90, 0x90, 0xCC,
        0x48, 0x8B, 0x05, 0x12, 0x34, 0x00, 0x00, 0x48, 0x8B, 0x48, 0x08,
        0xC3, 0x90
    };
    const uint8_t* found = PatternScanner::FindIdaPattern(mockMemory, sizeof(mockMemory), "48 8B 05 ? ? ? ? 48 8B 48 08");
    CHECK(found != nullptr);
    CHECK(found == mockMemory + 3);

    // 3. Negative search (pattern not present)
    const uint8_t* notFound = PatternScanner::FindIdaPattern(mockMemory, sizeof(mockMemory), "FF 15 ? ? ? ?");
    CHECK(notFound == nullptr);

    // 3b. SIMD (SSE2/AVX2) buffer testing with large buffers and non-trivial offsets
    uint8_t largeMemory[256];
    std::memset(largeMemory, 0x90, sizeof(largeMemory));
    // Embed pattern at offset 73 (crosses 32-byte and 16-byte SIMD chunk boundaries)
    const uint8_t targetSignature[] = { 0x48, 0x8B, 0x05, 0xAA, 0xBB, 0xCC, 0xDD, 0x48, 0x8B, 0x48, 0x08 };
    std::memcpy(largeMemory + 73, targetSignature, sizeof(targetSignature));
    const uint8_t* foundSimd = PatternScanner::FindIdaPattern(largeMemory, sizeof(largeMemory), "48 8B 05 ? ? ? ? 48 8B 48 08");
    CHECK(foundSimd == largeMemory + 73);

    // 3c. SIMD false-positive prefix rejection (first byte matches multiple times, rest differs)
    largeMemory[10] = 0x48;
    largeMemory[11] = 0x00;
    largeMemory[32] = 0x48;
    largeMemory[33] = 0x8B;
    largeMemory[34] = 0x00; // mismatch
    const uint8_t* foundPrefixReject = PatternScanner::FindIdaPattern(largeMemory, sizeof(largeMemory), "48 8B 05 ? ? ? ? 48 8B 48 08");
    CHECK(foundPrefixReject == largeMemory + 73);

    // 4. RIP-relative resolution: instruction address + instruction length + displacement.
    // ResolveRipRelative requires BOTH instruction and target inside a loaded
    // module (GetModuleHandleExA containment), so use static storage inside this
    // test module with a small in-image displacement (+8) instead of stack memory.
    static const uint8_t ripBlock[32] = {
        0x48, 0x8B, 0x05, 0x08, 0x00, 0x00, 0x00, 0xC3,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
    };
    const uint8_t* ripTarget = PatternScanner::ResolveRipRelative(ripBlock, 7, 3);
    const uintptr_t expectedAddr = reinterpret_cast<uintptr_t>(ripBlock) + 7u + 8u;
    CHECK(reinterpret_cast<uintptr_t>(ripTarget) == expectedAddr);

    // 5. Malformed/empty patterns, buffer-too-short bounds, and wildcard-leading pattern fallback
    CHECK(!PatternScanner::ParseIdaPattern("", bytes, mask));
    CHECK(!PatternScanner::ParseIdaPattern("   \t ", bytes, mask));
    CHECK(!PatternScanner::ParseIdaPattern("48 8Z 05", bytes, mask));
    CHECK(!PatternScanner::ParseIdaPattern("48 8", bytes, mask));
    CHECK(PatternScanner::FindIdaPattern(nullptr, 16, "48 8B") == nullptr);
    CHECK(PatternScanner::FindIdaPattern(mockMemory, 4, "48 8B 05 ? ? ? ?") == nullptr);
    CHECK(PatternScanner::FindIdaPattern(mockMemory, sizeof(mockMemory), "? 8B 05 ? ? 00 00") == mockMemory + 3);
}

static void TestCrashHandler(const fs::path& dir) {
    // Crash handler installation and telemetry
    auto& handler = CrashHandler::Get();
    CHECK(!handler.IsInstalled());
    handler.Install(dir);
    CHECK(handler.IsInstalled());
    handler.LogSystemTelemetry();
    handler.Uninstall();
    CHECK(!handler.IsInstalled());
}

static void TestDx12Support() {
    // Typeless depth -> SRV format mapping (Phase 3).
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kR32G8X24Typeless) == dxgi_format::kR32FloatX8X24Typeless);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kD32FloatS8X24Uint) == dxgi_format::kR32FloatX8X24Typeless);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kR32Typeless) == dxgi_format::kR32Float);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kD32Float) == dxgi_format::kR32Float);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kR24G8Typeless) == dxgi_format::kR24UnormX8Typeless);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kD24UnormS8Uint) == dxgi_format::kR24UnormX8Typeless);
    CHECK(DxgiSrvFormatForDepth(dxgi_format::kR16G16B16A16Float) == 0u); // color format is not depth
    CHECK(DxgiSrvFormatForDepth(0u) == 0u);
    CHECK(DxgiFormatIsDepthTypeless(dxgi_format::kR32G8X24Typeless));
    CHECK(!DxgiFormatIsDepthTypeless(dxgi_format::kR16G16Float));

    // Typeless color/velocity mapping.
    CHECK(DxgiTypedFormatForTypeless(dxgi_format::kR16G16B16A16Typeless) == dxgi_format::kR16G16B16A16Float);
    CHECK(DxgiTypedFormatForTypeless(dxgi_format::kR16G16Typeless) == dxgi_format::kR16G16Float);
    CHECK(DxgiTypedFormatForTypeless(dxgi_format::kR32Typeless) == dxgi_format::kR32Float);
    CHECK(DxgiTypedFormatForTypeless(dxgi_format::kR16G16Float) == dxgi_format::kR16G16Float); // already typed

    // FFX surface format mapping (DX12 FSR 2 path).
    CHECK(DxgiFormatForFfxSurfaceFormat(3u) == dxgi_format::kR16G16B16A16Float);
    CHECK(DxgiFormatForFfxSurfaceFormat(9u) == dxgi_format::kR11G11B10Float);
    CHECK(DxgiFormatForFfxSurfaceFormat(10u) == dxgi_format::kR16G16Float);
    CHECK(DxgiFormatForFfxSurfaceFormat(19u) == dxgi_format::kR32Float);
    CHECK(DxgiFormatForFfxSurfaceFormat(999u) == 0u);

    // sRGB swapchain formats cannot be UAVs.
    CHECK(DxgiFormatIsSrgb(dxgi_format::kR8G8B8A8UnormSrgb));
    CHECK(DxgiFormatIsSrgb(dxgi_format::kB8G8R8A8UnormSrgb));
    CHECK(!DxgiFormatIsSrgb(dxgi_format::kR16G16B16A16Float));

    // MSAA attachment candidate predicate (Phase 4 capture).
    CHECK(IsDx12MsaaAttachmentCandidate(3840, 2160, 2, 3840, 2160));   // full-size, quarter viewport
    CHECK(IsDx12MsaaAttachmentCandidate(1920, 1080, 2, 3840, 2160));   // quarter-size resource
    CHECK(!IsDx12MsaaAttachmentCandidate(3840, 2160, 1, 3840, 2160));  // 1x is not MSAA capture
    CHECK(!IsDx12MsaaAttachmentCandidate(3840, 2160, 4, 3840, 2160));  // 4x exceeds the 2x budget
    CHECK(!IsDx12MsaaAttachmentCandidate(960, 540, 2, 3840, 2160));    // too small (below quarter)
    CHECK(!IsDx12MsaaAttachmentCandidate(1920, 1080, 2, 0, 0));        // degenerate target

    // Timestamp math.
    CHECK(Dx12TimestampDeltaMs(0, 10000000, 10000000) == 1000.0f);
    CHECK(Dx12TimestampDeltaMs(5000, 5000, 10000000) == 0.0f);
    CHECK(Dx12TimestampDeltaMs(6000, 5000, 10000000) == 0.0f); // reversed -> 0
    CHECK(Dx12TimestampDeltaMs(0, 100, 0) == 0.0f);            // zero frequency -> 0
    CHECK(Dx12FrameSlot(0) == 0u && Dx12FrameSlot(1) == 1u && Dx12FrameSlot(2) == 2u && Dx12FrameSlot(3) == 0u);

    // Resource-state tracker: create, whole-resource and subresource
    // transitions, split barriers, erase.
    Dx12ResourceStateTracker tracker;
    int resA = 0, resB = 0;
    CHECK(!tracker.Has(&resA));
    tracker.RecordCreate(&resA, dx12_state::kCommon);
    CHECK(tracker.Has(&resA));
    CHECK(tracker.GetState(&resA) == dx12_state::kCommon);
    tracker.RecordTransition(&resA, kDx12AllSubresources, dx12_state::kNonPixelSrv, kDx12BarrierFlagNone);
    CHECK(tracker.GetState(&resA) == dx12_state::kNonPixelSrv);
    tracker.RecordTransition(&resA, 2, dx12_state::kCopyDest, kDx12BarrierFlagNone);
    CHECK(tracker.GetState(&resA, 2) == dx12_state::kCopyDest);
    CHECK(tracker.GetState(&resA) == dx12_state::kNonPixelSrv); // whole-resource preserved
    CHECK(tracker.GetState(&resA, 3) == dx12_state::kNonPixelSrv); // untracked subresource falls back to whole state
    // Split barrier: BEGIN_ONLY records pending without changing current.
    tracker.RecordTransition(&resA, kDx12AllSubresources, dx12_state::kUnorderedAccess, kDx12BarrierFlagBeginOnly);
    CHECK(tracker.GetState(&resA) == dx12_state::kNonPixelSrv);
    uint32_t pending = 0;
    CHECK(tracker.GetPendingState(&resA, kDx12AllSubresources, pending) && pending == dx12_state::kUnorderedAccess);
    tracker.RecordTransition(&resA, kDx12AllSubresources, dx12_state::kUnorderedAccess, kDx12BarrierFlagEndOnly);
    CHECK(tracker.GetState(&resA) == dx12_state::kUnorderedAccess);
    // ALL_SUBRESOURCES barrier clears per-subresource entries.
    tracker.RecordTransition(&resA, 2, dx12_state::kCopySource, kDx12BarrierFlagNone);
    tracker.RecordTransition(&resA, kDx12AllSubresources, dx12_state::kNonPixelSrv, kDx12BarrierFlagNone);
    CHECK(tracker.GetState(&resA, 2) == dx12_state::kNonPixelSrv);
    tracker.Erase(&resA);
    CHECK(!tracker.Has(&resA));
    CHECK(!tracker.Has(&resB));

    // RenderTargetManager forwarding: tracker + metadata + captured attachments.
    auto& rtm = RenderTargetManager::Get();
    rtm.RecordDX12ResourceCreate(&resA, dx12_state::kRenderTarget);
    CHECK(rtm.HasDX12TrackedState(&resA));
    CHECK(rtm.GetDX12TrackedState(&resA) == dx12_state::kRenderTarget);
    rtm.RecordDX12ResourceBarrier(&resA, kDx12AllSubresources, dx12_state::kNonPixelSrv, kDx12BarrierFlagNone);
    CHECK(rtm.GetDX12TrackedState(&resA) == dx12_state::kNonPixelSrv);
    DX12ResourceMeta meta{};
    meta.width = 3840; meta.height = 2160; meta.format = dxgi_format::kR16G16B16A16Float; meta.samples = 2; meta.flags = 0;
    rtm.RecordDX12ResourceMetadata(&resA, meta);
    DX12ResourceMeta found{};
    CHECK(rtm.LookupDX12ResourceMetadata(&resA, found));
    CHECK(found.format == meta.format && found.samples == 2u && found.width == 3840u);
    DX12CapturedAttachments captured{};
    captured.color = &resA;
    captured.colorMeta = meta;
    captured.depth = &resB;
    captured.depthMeta = DX12ResourceMeta{ 3840, 2160, dxgi_format::kR32G8X24Typeless, 2, 0 };
    captured.valid = true;
    rtm.SetDX12CapturedAttachments(captured);
    const DX12CapturedAttachments round = rtm.GetDX12CapturedAttachments();
    CHECK(round.valid && round.color == &resA && round.depth == &resB);
    CHECK(IsDx12MsaaAttachmentCandidate(round.colorMeta.width, round.colorMeta.height, round.colorMeta.samples, 3840, 2160));
    CHECK(DxgiFormatIsDepthTypeless(round.depthMeta.format));
    rtm.ClearDX12CapturedAttachments();
    CHECK(!rtm.GetDX12CapturedAttachments().valid);
    rtm.EraseDX12ResourceMetadata(&resA);
    DX12ResourceMeta missing{};
    CHECK(!rtm.LookupDX12ResourceMetadata(&resA, missing));
    rtm.EraseDX12TrackedState(&resA);
    CHECK(!rtm.HasDX12TrackedState(&resA));
}

static void TestShippedConfig() {
    // Defect #20: the shipped cbr.ini must load cleanly through the real
    // parser (drift between shipped config and defaults is otherwise
    // structurally undetectable). Requires CBR_SOURCE_DIR from CMake.
#ifdef CBR_SOURCE_DIR
    const fs::path shipped = fs::path(CBR_SOURCE_DIR) / "cbr.ini";
    CHECK(fs::exists(shipped));
    if (fs::exists(shipped)) {
        CHECK(ConfigManager::Get().Load(shipped));
        const auto cfg = ConfigManager::Get().GetConfig();
        CHECK(cfg.targetWidth == 3840u);
        CHECK(cfg.targetHeight == 2160u);
        CHECK(cfg.msaaSamples == 2u);
        CHECK(cfg.depthConvention == DepthConvention::Reversed);
        // Restore defaults for later tests that assume them.
        ConfigManager::Get().Modify([](CBRConfig& c) { c = CBRConfig{}; });
    }
#endif
}

int main() {
    // Defect #16: unique temp dir per run (no collisions/stale fixtures).
    const auto runSuffix = std::to_string(static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path dir = fs::temp_directory_path() / ("cbr_tests_" + runSuffix);
    fs::create_directories(dir);

    // Unbuffered step markers: if the process dies silently in CI, the last
    // marker printed identifies the crashing subtest.
    const auto step = [](const char* name) { std::fprintf(stderr, "[core] %s\n", name); };
    step("TestConfigHardening");         TestConfigHardening(dir);
    step("TestConfigMissingFile");       TestConfigMissingFileAndRoundTrip(dir);
    step("TestLoggerBufferingAndLevel"); TestLoggerBufferingAndLevel(dir);
    step("TestLoggerFlushAndTruncation"); TestLoggerFlushAndTruncation(dir);
    step("TestConfigClampWarnings");     TestConfigClampWarnings(dir);
    step("TestJitter");                  TestJitter();
    step("TestCheckerboardGeometry");    TestCheckerboardGeometry();
    step("TestDepthConvention");         TestDepthConvention();
    step("TestPushConstantBuilder");     TestPushConstantBuilder();
    step("TestRenderTargets");           TestRenderTargets();
    step("TestPushConstantLayout");      TestPushConstantLayout();
    step("TestProjectionJitterSign");    TestProjectionJitterSign();
    step("TestReconstructionPass");      TestReconstructionPass(dir);
    step("TestPatternScanner");          TestPatternScanner();
    step("TestCrashHandler");            TestCrashHandler(dir);
    step("TestDx12Support");             TestDx12Support();
    step("TestShippedConfig");           TestShippedConfig();
    step("done");

    // Close the logger file handle inside dir first: several subtests leave
    // the singleton logger initialized on dir/cbr.log, and Windows refuses
    // to delete open files (throwing remove_all then terminates silently).
    Logger::Get().Shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (g_failures == 0) {
        std::cout << "All tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " check(s) failed.\n";
    return 1;
}
