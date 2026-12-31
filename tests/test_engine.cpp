// Engine-level tests: hook-install retry, once-per-frame dispatch, frame-parity gating.
// The real hook installers are Windows-only, so this file supplies fakes for them.
//
//   cbr_engine_tests            -> PreferredApi = Vulkan
//   cbr_engine_tests auto       -> PreferredApi = Auto (no graphics runtime present on the host)
//
// The engine is a process-wide singleton with a one-shot Initialize(), hence one mode per process.
#include "cbr/cbr_engine.h"
#include "cbr/config.h"
#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include "cbr/logger.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"
#include "cbr/ui_overlay.h"

#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>

using namespace cbr;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #cond "\n"; \
        }                                                                        \
    } while (0)

// ---- Fake hook installers (replace hooks_vulkan.cpp / hooks_dx12.cpp for host tests) ----
static std::atomic<int> g_vulkanAttempts{ 0 };
static std::atomic<int> g_dx12Attempts{ 0 };
static std::atomic<int> g_vulkanFailuresRemaining{ 0 };

namespace cbr {
bool HookManager::InstallVulkanHooks() {
    ++g_vulkanAttempts;
    // Atomic consume-one-failure: fetch_sub returns the previous value.
    int prev = g_vulkanFailuresRemaining.fetch_sub(1);
    if (prev > 0) {
        return false;
    }
    // No failures left: restore the counter (fetch_sub went to -1) and succeed.
    g_vulkanFailuresRemaining.fetch_add(1);
    m_vulkanHooked.store(true);
    return true;
}
bool HookManager::InstallDX12Hooks() { ++g_dx12Attempts; m_dx12Hooked.store(true); return true; }
void HookManager::UninstallVulkanHooks() { m_vulkanHooked.store(false); }
void HookManager::UninstallDX12Hooks()   { m_dx12Hooked.store(false); }
bool InstallFsr2Hooks()                  { return true; }
void RemoveFsr2Hooks()                   {}
void RestoreDX12GameCommandListState(void*) {}
} // namespace cbr

static int g_a = 0, g_b = 0; // distinct addresses used as fake present targets

static void RunVulkanTests() {
    auto& e = CBREngine::Get();
    auto& rt = RenderTargetManager::Get();

    std::fprintf(stderr, "[engine] vulkan: before Initialize\n");
    CHECK(e.Initialize());
    std::fprintf(stderr, "[engine] vulkan: after Initialize\n");
    CHECK(!e.CheckAntiCheatModules());
    CHECK(e.GetActiveApi() == GraphicsApi::Vulkan);
    CHECK(g_vulkanAttempts.load() == 0);                  // Initialize() must not install hooks itself

    // Hook install is retried until it succeeds, then never repeated
    g_vulkanFailuresRemaining = 3;
    CHECK(!e.TryInstallHooks());
    CHECK(!e.TryInstallHooks());
    CHECK(!e.TryInstallHooks());
    CHECK(e.TryInstallHooks());
    CHECK(g_vulkanAttempts.load() == 4);
    CHECK(e.TryInstallHooks());
    CHECK(g_vulkanAttempts.load() == 4);                  // already hooked: no further attempts
    CHECK(g_dx12Attempts.load() == 0);
    std::fprintf(stderr, "[engine] vulkan: after hook retries\n");

    // Reconstruction claim happens at most once per frame; failed/null dispatch must NOT swap history (M-NEW-06 / M-NEW-07)
    CHECK(e.GetCurrentFrameIndex() == 0);
    CHECK(rt.GetCurrentHistoryIndex() == 0);
    CHECK(!e.HasDispatchedThisFrame());
    e.OnScenePassEnd(nullptr);
    CHECK(e.HasDispatchedThisFrame());
    CHECK(!e.TryClaimFrameDispatch());                     // already claimed for frame 0
    CHECK(rt.GetCurrentHistoryIndex() == 0);               // null dispatch returned false -> history unchanged
    // Calling again on the same frame remains a no-op
    e.OnScenePassEnd(nullptr);                            // second matching pass in the same frame
    CHECK(rt.GetCurrentHistoryIndex() == 0);
    CHECK(e.HasDispatchedThisFrame());

    // Parity only advances for the main present target
    e.OnPostPresent(&g_a);                                // first present defines the main target
    CHECK(e.GetCurrentFrameIndex() == 1);
    CHECK(!e.HasDispatchedThisFrame());
    e.OnPostPresent(&g_b);                                // overlay / secondary swapchain
    CHECK(e.GetCurrentFrameIndex() == 1);
    CHECK(!e.HasDispatchedThisFrame());
    e.OnPostPresent(&g_a);
    CHECK(e.GetCurrentFrameIndex() == 2);
    CHECK(!e.HasDispatchedThisFrame());

    // New frame -> claim allowed once again
    CHECK(!e.HasDispatchedThisFrame());
    e.OnScenePassEnd(nullptr);
    CHECK(e.HasDispatchedThisFrame());
    CHECK(rt.GetCurrentHistoryIndex() == 0);
    e.OnScenePassEnd(nullptr);
    CHECK(rt.GetCurrentHistoryIndex() == 0);
    CHECK(e.HasDispatchedThisFrame());

    // Disabled engine does nothing
    e.SetEnabled(false);
    e.OnPostPresent(&g_a);                                // frame advances, but...
    CHECK(!e.HasDispatchedThisFrame());
    e.OnScenePassEnd(nullptr);
    CHECK(rt.GetCurrentHistoryIndex() == 0);              // ...no swap while disabled
    CHECK(!e.HasDispatchedThisFrame());
    e.SetEnabled(true);

    // Swapchain recreation resets parity, history and the once-per-frame guard
    e.OnSwapchainRecreated();
    CHECK(e.GetCurrentFrameIndex() == 0);
    CHECK(rt.GetCurrentHistoryIndex() == 0);
    CHECK(!e.HasDispatchedThisFrame());
    CHECK(e.TryClaimFrameDispatch());
    CHECK(e.HasDispatchedThisFrame());
    e.SetLastReconstructionDurationMs(1.25f);
    CHECK(e.GetLastReconstructionDurationMs() > 0.0f);    // frame 0 was dispatchable again after reset
    e.OnPostPresent(&g_b);                                // a different target may become the main one
    CHECK(e.GetCurrentFrameIndex() == 1);
    CHECK(!e.HasDispatchedThisFrame());
    e.OnPostPresent(&g_a);
    CHECK(e.GetCurrentFrameIndex() == 1);

    // Swapchain extents are untrusted: odd sizes round up to even, implausible ones are ignored
    e.OnSwapchainRecreated(1921, 1081);
    CHECK(rt.GetDimensions().fullWidth == 1922 && rt.GetDimensions().fullHeight == 1082);
    CHECK(rt.GetDimensions().quarterWidth == 961 && rt.GetDimensions().quarterHeight == 541);

    e.OnSwapchainRecreated(0, 0); // minimised window
    CHECK(rt.GetDimensions().fullWidth == 1922);

    e.OnSwapchainRecreated(5, 5); // too small
    CHECK(rt.GetDimensions().fullWidth == 1922);

    e.OnSwapchainRecreated(100000, 100000); // absurd
    CHECK(rt.GetDimensions().fullWidth == 1922 && rt.GetDimensions().fullHeight == 1082);

    e.OnSwapchainRecreated(3840, 2160);
    CHECK(rt.GetDimensions().fullWidth == 3840 && rt.GetDimensions().fullHeight == 2160);

    std::fprintf(stderr, "[engine] vulkan: before UI overlay\n");
    // UIOverlay state and telemetry verification
    auto& ui = UIOverlay::Get();
    CHECK(ui.IsInitialized());
    const bool initialVis = ui.IsVisible();
    ui.ToggleVisibility();
    CHECK(ui.IsVisible() == !initialVis);
    ui.SetVisible(true);
    CHECK(ui.IsVisible());
    ui.SetVisible(false);
    CHECK(!ui.IsVisible());

    const OverlayMetrics metrics = ui.GetCurrentMetrics();
    CHECK(metrics.targetWidth == 3840 && metrics.targetHeight == 2160);
    CHECK(metrics.cbrEnabled == true);
    // VRAM footprint at 4K (B10G11R11 history + RGBA8 presentOut) is exactly
    // 248,832,000 B = 237.30 MiB / 248.83 MB. Defect #15: exact-range assert.
    CHECK(std::fabs(metrics.vramFootprintMiB - 237.30) < 0.05);
    CHECK(std::fabs(metrics.vramFootprintMB - 248.83) < 0.05);
    CHECK(metrics.lastReconDurationMs > 0.0f);

    // Default HUD callback runs cleanly when visible before custom override (Item H-04)
    ui.SetVisible(true);
    ui.Render();
    {
        uint32_t px = 0u, py = 0u, pw = 0u, ph = 0u, sc = 0u;
        const uint32_t testRes[4][2] = { { 1280u, 720u }, { 1920u, 1080u }, { 2560u, 1440u }, { 3840u, 2160u } };
        for (const auto& r : testRes) {
            ReconstructionPass::ComputeHudPanelRect(r[0], r[1], px, py, pw, ph, sc);
            CHECK(px > r[0] / 2u); // Right-side anchored (leaves left side clear for MSI Afterburner)
            CHECK(px + pw <= r[0]);
            CHECK(py >= 100u);     // Clears RDR2 top-right clock/bounty icon
            CHECK(py + ph <= r[1]);
            CHECK(sc >= 1u);
        }
        char hudLines[10][33]{};
        uint32_t hudCount = 0u, hudAccent = 0u;
        ui.BuildHudLines(metrics, hudLines, hudCount, hudAccent);
        CHECK(hudCount == 10u);
        CHECK(std::string(hudLines[0]).find("CBR HUD") != std::string::npos);
        CHECK(hudAccent != 0u);
    }
    ui.SetVisible(false);

    // Interactive HUD control testing (Item 96)
    ui.SetHistoryWeight(0.75f);
    CHECK(ConfigManager::Get().GetConfig().historyWeight == 0.75f);
    ui.SetDepthTolerance(0.025f);
    CHECK(ConfigManager::Get().GetConfig().depthTolerance == 0.025f);
    ui.SetMipLodBias(-1.5f);
    CHECK(ConfigManager::Get().GetConfig().mipLodBias == -1.5f);
    ui.SetDebugView(DebugViewMode::DisocclusionHeatmap);
    CHECK(ConfigManager::Get().GetConfig().debugView == 2u);
    ui.SetColorSpace(ColorSpace::ICtCp);
    CHECK(ConfigManager::Get().GetConfig().colorSpace == ColorSpace::ICtCp);

    static bool s_customHudRendered = false;
    ui.RegisterHudRenderCallback([](const OverlayMetrics& m) {
        if (m.targetWidth == 3840) s_customHudRendered = true;
    });
    ui.SetVisible(true);
    ui.Render();
    CHECK(s_customHudRendered);

    // Online launch argument safety check (Section 4.1)
    CHECK(!CBREngine::HasDisallowedCommandLineArgs(nullptr));
    CHECK(!CBREngine::HasDisallowedCommandLineArgs(L""));
    CHECK(!CBREngine::HasDisallowedCommandLineArgs(L"\"C:\\Games\\Multiplayer\\RDR2.exe\" -vulkan"));
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"\"C:\\Program Files\\RDR2\\RDR2.exe\" -rdo"));
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"RDR2.exe -scOnlineOnly"));
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"RDR2.exe \"-multiplayer\""));
    // Slash/double-dash spellings (commandline.txt style bypasses)
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"RDR2.exe /rdo"));
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"RDR2.exe --sconlineonly"));
    CHECK(CBREngine::HasDisallowedCommandLineArgs(L"-scOnlineOnly\n-vulkan"));
    // Substrings inside paths/words must not false-positive
    CHECK(!CBREngine::HasDisallowedCommandLineArgs(L"\"C:\\my-rdo-game\\RDR2.exe\" -vulkan"));
    CHECK(!CBREngine::HasDisallowedCommandLineArgs(L"RDR2.exe -rdosomething"));

    // Single-dispatch TryClaimFrameDispatch & idle-frame duration reset verification
    e.OnSwapchainRecreated(3840, 2160);
    CHECK(!e.HasDispatchedThisFrame());
    CHECK(e.TryClaimFrameDispatch());
    CHECK(e.HasDispatchedThisFrame());
    CHECK(!e.TryClaimFrameDispatch()); // duplicate claim on same frame fails
    e.SetLastReconstructionDurationMs(2.5f);
    e.OnPostPresent(&g_b);             // Frame 0 dispatched -> advances to Frame 1
    CHECK(!e.HasDispatchedThisFrame());
    CHECK(e.TryClaimFrameDispatch());   // new frame is claimable once again
    CHECK(!e.TryClaimFrameDispatch());
    e.OnPostPresent(&g_b);             // advances to Frame 2
    // Frame 2 had NO dispatch: OnPostPresent must reset stale reconstruction duration to 0.0f
    e.SetLastReconstructionDurationMs(3.25f);
    CHECK(e.GetLastReconstructionDurationMs() > 0.0f);
    e.OnPostPresent(&g_b);
    CHECK(e.GetLastReconstructionDurationMs() == 0.0f);

    // Returning DebugView back to Normal must flush temporal history (ConsumeForceHistoryReset)
    (void)rt.ConsumeForceHistoryReset();
    ui.SetDebugView(DebugViewMode::DisocclusionHeatmap);
    CHECK(ConfigManager::Get().GetConfig().debugView == 2u);
    CHECK(!rt.ConsumeForceHistoryReset());
    ui.SetDebugView(DebugViewMode::Normal);
    CHECK(ConfigManager::Get().GetConfig().debugView == 0u);
    CHECK(rt.ConsumeForceHistoryReset());
    CHECK(!rt.ConsumeForceHistoryReset());

    // OnPrePresent still polls hotkeys while engine is bypassed without invoking full Render()
    s_customHudRendered = false;
    ui.SetVisible(true);
    e.SetEnabled(false);
    e.OnPrePresent(&g_a, nullptr); // secondary target ignored cleanly
    CHECK(!s_customHudRendered);
    e.OnPrePresent(&g_b, nullptr); // main target calls CheckHotkeys() and skips Render() while bypassed
    CHECK(!s_customHudRendered);
    e.SetEnabled(true);
    e.OnPrePresent(&g_b, nullptr); // re-enabled main target runs full Render()
    CHECK(s_customHudRendered);
    ui.SetVisible(false);

    // FormatTelemetry must honor passed-in metrics snapshot & differentiate STANDBY vs ACTIVE hook state
    OverlayMetrics standbyM{};
    standbyM.cbrEnabled = true;
    standbyM.isHooked = false;
    standbyM.lastReconDurationMs = 1.25f;
    CHECK(ui.FormatTelemetry(standbyM).find("STANDBY") != std::string::npos);
    OverlayMetrics activeM = standbyM;
    activeM.isHooked = true;
    CHECK(ui.FormatTelemetry(activeM).find("ACTIVE (Checkerboard 2x MSAA)") != std::string::npos);

    // Candidate pass arbitration (MarkCandidatePassActive / IsCandidatePassActive / ConsumeCandidatePassActive)
    int fakeCmdA = 1, fakeCmdB = 2;
    e.MarkCandidatePassActive(&fakeCmdA);
    CHECK(!e.IsCandidatePassActive(nullptr));
    CHECK(!e.IsCandidatePassActive(&fakeCmdB));
    CHECK(e.IsCandidatePassActive(&fakeCmdA));
    CHECK(!e.ConsumeCandidatePassActive(&fakeCmdB));
    CHECK(e.IsCandidatePassActive(&fakeCmdA));
    CHECK(e.ConsumeCandidatePassActive(&fakeCmdA));
    CHECK(!e.ConsumeCandidatePassActive(&fakeCmdA));
    CHECK(e.ConsumeCandidatePassActive(nullptr));

    // Dual-stage GPU timing propagation & idle-frame reset on empty frame
    e.SetLastStageDurationsMs(3.75f, 2.40f);
    CHECK(e.GetLastStage1DurationMs() == 3.75f);
    CHECK(e.GetLastStage2DurationMs() == 2.40f);
    CHECK(e.GetLastReconstructionDurationMs() > 6.14f && e.GetLastReconstructionDurationMs() < 6.16f);
    e.OnPostPresent(&g_b); // frame had no TryClaimFrameDispatch -> clears all stage durations
    CHECK(e.GetLastStage1DurationMs() == 0.0f);
    CHECK(e.GetLastStage2DurationMs() == 0.0f);
    CHECK(e.GetLastReconstructionDurationMs() == 0.0f);

    // Interactive HUD boolean/clamped setters + 1x Spatial/BYPASS/DebugView 0..8 FormatTelemetry labels
    ui.SetColorClamping(false);
    ui.SetSpatialFallback(false);
    ui.SetMotionDilation(false);
    ui.SetHistoryWeight(-5.0f);
    ui.SetDepthTolerance(0.0f);
    ui.SetMipLodBias(-99.0f);
    CHECK(!ConfigManager::Get().GetConfig().enableColorClamping);
    CHECK(!ConfigManager::Get().GetConfig().enableSpatialFallback);
    CHECK(!ConfigManager::Get().GetConfig().enableMotionDilation);
    CHECK(ConfigManager::Get().GetConfig().historyWeight == 0.0f);
    CHECK(ConfigManager::Get().GetConfig().depthTolerance == 1e-5f);
    CHECK(ConfigManager::Get().GetConfig().mipLodBias == -4.0f);

    // Defect #52 fuzz-lite: NaN/Inf inputs must leave config untouched
    // (std::clamp propagates NaN); high-side clamps saturate at the bound.
    ui.SetHistoryWeight(0.5f);
    ui.SetDepthTolerance(0.05f);
    ui.SetMipLodBias(1.0f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    ui.SetHistoryWeight(nan);
    ui.SetDepthTolerance(inf);
    ui.SetMipLodBias(-inf);
    CHECK(ConfigManager::Get().GetConfig().historyWeight == 0.5f);
    CHECK(ConfigManager::Get().GetConfig().depthTolerance == 0.05f);
    CHECK(ConfigManager::Get().GetConfig().mipLodBias == 1.0f);
    ui.SetHistoryWeight(99.0f);
    ui.SetDepthTolerance(99.0f);
    ui.SetMipLodBias(99.0f);
    CHECK(ConfigManager::Get().GetConfig().historyWeight == 1.0f);
    CHECK(ConfigManager::Get().GetConfig().depthTolerance == 1.0f);
    CHECK(ConfigManager::Get().GetConfig().mipLodBias == 4.0f);
    // Arbitrary DebugView casts clamp into 0..7 instead of propagating.
    ui.SetDebugView(static_cast<DebugViewMode>(99u));
    CHECK(ConfigManager::Get().GetConfig().debugView == 7u);
    ui.SetDebugView(DebugViewMode::Normal);

    // Visibility flip+persist agree after toggles (serialized path).
    const bool visBefore = ui.IsVisible();
    ui.ToggleVisibility();
    CHECK(ui.IsVisible() == !visBefore);
    CHECK(ConfigManager::Get().GetConfig().showOverlay == ui.IsVisible());
    ui.ToggleVisibility();
    CHECK(ui.IsVisible() == visBefore);
    CHECK(ConfigManager::Get().GetConfig().showOverlay == ui.IsVisible());

    OverlayMetrics bypassM = activeM;
    bypassM.cbrEnabled = false;
    CHECK(ui.FormatTelemetry(bypassM).find("BYPASS") != std::string::npos);

    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 1; });
    rt.Initialize(3840, 2160);
    CHECK(ui.FormatTelemetry(activeM).find("ACTIVE (1x Spatial EASU+RCAS; No CBR)") != std::string::npos);
    static constexpr const char* kExpectedModeLabels[9] = {
        "0 (Normal)", "1 (CheckerboardMask)", "2 (DisocclusionHeatmap)",
        "3 (MotionVectors)", "4 (QuarterResRaw)", "5 (SpatialUpscaleBaseline)",
        "6 (RawStage1Hdr)", "7 (SampleDiff)", "8 (Unknown)"
    };
    for (uint32_t mIdx = 0; mIdx < 9u; ++mIdx) {
        OverlayMetrics modeM = activeM;
        modeM.debugView = mIdx;
        CHECK(ui.FormatTelemetry(modeM).find(kExpectedModeLabels[mIdx]) != std::string::npos);
    }

    // Restore default engine & target config
    ui.SetColorClamping(true);
    ui.SetSpatialFallback(true);
    ui.SetMotionDilation(true);
    ui.SetHistoryWeight(0.90f);
    ui.SetDepthTolerance(0.010f);
    ui.SetMipLodBias(-1.0f);
    ui.SetCbrEnabled(false);
    CHECK(!e.IsEnabled());
    ui.SetCbrEnabled(true);
    CHECK(e.IsEnabled());
    ConfigManager::Get().Modify([](CBRConfig& cfg) { cfg.msaaSamples = 2; });
    rt.Initialize(3840, 2160);
}

static void RunDx12Tests() {
    auto& e = CBREngine::Get();
    CHECK(e.Initialize());
    CHECK(e.GetActiveApi() == GraphicsApi::D3D12);
    CHECK(g_vulkanAttempts.load() == 0); // DX12 mode must never touch Vulkan hooks

    g_dx12Attempts.store(0);
    CHECK(e.TryInstallHooks());
    CHECK(g_dx12Attempts.load() == 1);
    CHECK(e.TryInstallHooks());
    CHECK(g_dx12Attempts.load() == 1); // already hooked: no repeated installs

    // DX12 HUD telemetry: API/mode/FP16/ZC fields populated from the DX12 backend.
    const OverlayMetrics metrics = UIOverlay::Get().GetCurrentMetrics();
    CHECK(metrics.apiName == "DX12");
    CHECK(metrics.activeMode == "2X MSAA CBR");
    CHECK(metrics.isHooked);
    const std::string text = UIOverlay::Get().FormatTelemetry(metrics);
    CHECK(text.find("DX12") != std::string::npos);
    CHECK(text.find("2X MSAA CBR") != std::string::npos);
    CHECK(text.find("FP16:") != std::string::npos);
    CHECK(text.find("ZC:") != std::string::npos);

    // P0-7: anti-cheat latch is one-way. Placed last because the latch is
    // process-lifetime by design (nothing after this may re-enable CBR).
    e.MarkAntiCheatBlocked();
    e.SetEnabled(true);
    CHECK(!e.IsEnabled());
}

static void RunAutoTests() {
    auto& e = CBREngine::Get();
    CHECK(e.Initialize());
    // No graphics runtime is loaded on the host: Auto must stay pending and attempt NO installs
    CHECK(!e.TryInstallHooks());
    CHECK(!e.TryInstallHooks());
    CHECK(g_vulkanAttempts.load() == 0);
    CHECK(g_dx12Attempts.load() == 0);
}

int main(int argc, char** argv) {
    const bool autoMode = (argc > 1 && std::strcmp(argv[1], "auto") == 0);
    const bool dx12Mode = (argc > 1 && std::strcmp(argv[1], "dx12") == 0);

    // Defect #16: unique temp dir per run.
    const auto runSuffix = std::to_string(static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path dir = fs::temp_directory_path() / (std::string(autoMode ? "cbr_engine_tests_auto" : (dx12Mode ? "cbr_engine_tests_dx12" : "cbr_engine_tests")) + "_" + runSuffix);
    fs::create_directories(dir);
    {
        std::ofstream f(dir / "cbr.ini");
        f << "[General]\nEnabled = true\nTargetWidth = 3840\nTargetHeight = 2160\n"
          << "PreferredApi = " << (autoMode ? "Auto" : (dx12Mode ? "D3D12" : "Vulkan")) << "\n[Debug]\nLogToFile = false\n";
    }
    CBREngine::Get().SetModuleDirectory(dir);

    // Unbuffered step markers: localize silent CI deaths to a subtest.
    const auto step = [](const char* name) { std::fprintf(stderr, "[engine] %s\n", name); };
    step(autoMode ? "auto" : (dx12Mode ? "dx12" : "vulkan"));
    if (autoMode) RunAutoTests(); else if (dx12Mode) RunDx12Tests(); else RunVulkanTests();
    step("done");

    // Close the logger file handle inside dir first (Windows refuses to
    // delete open files; throwing remove_all would terminate silently).
    Logger::Get().Shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (g_failures == 0) {
        std::cout << (autoMode ? "Engine (auto) tests passed.\n" : (dx12Mode ? "Engine (dx12) tests passed.\n" : "Engine tests passed.\n"));
        return 0;
    }
    std::cerr << g_failures << " check(s) failed.\n";
    return 1;
}
