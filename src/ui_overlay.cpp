#include "cbr/ui_overlay.h"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include "cbr/config.h"
#include "cbr/cbr_engine.h"
#include "cbr/render_target_manager.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/hooks.h"
#include "cbr/logger.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace cbr {

namespace {

void DefaultTelemetryHudCallback(const OverlayMetrics& metrics) {
    static std::atomic<uint32_t> s_lastOutputFrame{ ~0u };
    const uint32_t lastFrame = s_lastOutputFrame.load(std::memory_order_relaxed);
    if (lastFrame == ~0u || metrics.currentFrame < lastFrame || (metrics.currentFrame - lastFrame) >= 60u) {
        s_lastOutputFrame.store(metrics.currentFrame, std::memory_order_relaxed);
        const double frameMs = static_cast<double>(metrics.frameTimeMs);
        const double fps = static_cast<double>(metrics.fps);
        const std::string text = UIOverlay::Get().FormatTelemetry(metrics);
#if defined(_WIN32)
        char perfLine[192];
        std::snprintf(perfLine, sizeof(perfLine),
                      "FrameTime: %.2f ms (%.1f FPS) | Recon: %.3f ms (S1: %.3f + S2: %.3f) | JitterPhase: %u\n",
                      frameMs, fps,
                      static_cast<double>(metrics.lastReconDurationMs),
                      static_cast<double>(metrics.lastStage1DurationMs),
                      static_cast<double>(metrics.lastStage2DurationMs),
                      metrics.jitterPhase);
        OutputDebugStringA(perfLine);
        OutputDebugStringA(text.c_str());
#endif
        CBR_LOG_INFO("HUD OSD (%.1f FPS / %.2f ms, Recon %.3f ms [S1=%.3f S2=%.3f], Phase %u):\n%s",
                     fps, frameMs,
                     static_cast<double>(metrics.lastReconDurationMs),
                     static_cast<double>(metrics.lastStage1DurationMs),
                     static_cast<double>(metrics.lastStage2DurationMs),
                     metrics.jitterPhase, text.c_str());
    }
}

} // namespace

UIOverlay& UIOverlay::Get() {
    static UIOverlay instance;
    return instance;
}

void UIOverlay::Initialize() {
    const bool show = ConfigManager::Get().GetConfig().showOverlay;
    m_visible.store(show, std::memory_order_release);
    m_lastHotkeyDown.store(false, std::memory_order_relaxed);
    m_lastInsertHotkeyDown.store(false, std::memory_order_relaxed);
    m_lastDebugHotkeyDown.store(false, std::memory_order_relaxed);
    m_lastStampNs.store(0u, std::memory_order_relaxed);
    m_smoothedFrameMs.store(16.667, std::memory_order_relaxed);
    if (m_hudCallback.load(std::memory_order_acquire) == nullptr) {
        RegisterHudRenderCallback(&DefaultTelemetryHudCallback);
    }
    ReconstructionPass::Get().SetHudPayloadProvider([](ReconstructionPass::HudOverlayPayload& out) -> bool {
        auto& ui = UIOverlay::Get();
        if (!ui.IsVisible()) {
            out.visible = false;
            return false;
        }
        out.visible = true;
        ui.BuildHudLines(ui.GetCurrentMetrics(), out.lines, out.lineCount, out.accentRgba);
        return true;
    });
    m_initialized.store(true, std::memory_order_release);
    CBR_LOG_INFO("UIOverlay initialized (Visible: %s)", show ? "true" : "false");
}

void UIOverlay::Shutdown() {
    ReconstructionPass::Get().SetHudPayloadProvider(nullptr);
    m_initialized.store(false, std::memory_order_release);
    m_visible.store(false, std::memory_order_release);
    CBR_LOG_INFO("UIOverlay shut down.");
}

void UIOverlay::SetVisible(bool visible) {
    // Serialize flip+persist: unlocked, a concurrent toggle could persist
    // its value after this call's Save while this call's store lands last,
    // diverging atomic vs persisted state.
    std::lock_guard<std::mutex> lock(m_visibilityMutex);
    m_visible.store(visible, std::memory_order_release);
    ConfigManager::Get().Modify([visible](CBRConfig& c) {
        c.showOverlay = visible;
    });
    ConfigManager::Get().Save(); // persist visibility across restarts
}

void UIOverlay::ToggleVisibility() {
    // Defect #53 (residual): the old CAS-then-SetVisible still raced —
    // two toggles could CAS in one order and Save in the other. One mutex
    // around flip+Modify+Save makes atomic and persisted state agree.
    std::lock_guard<std::mutex> lock(m_visibilityMutex);
    const bool next = !m_visible.load(std::memory_order_acquire);
    m_visible.store(next, std::memory_order_release);
    ConfigManager::Get().Modify([next](CBRConfig& c) {
        c.showOverlay = next;
    });
    ConfigManager::Get().Save();
}

void UIOverlay::CheckHotkeys() {
#if defined(_WIN32)
    // Only poll when the game process owns the foreground window, to avoid
    // toggling while the user types in another app and to reduce AV/anti-cheat
    // heuristics around global GetAsyncKeyState polling.
    // While unfocused, keep the edge trackers synced to the physical key
    // state so a press made in another app does not fire on refocus.
    auto syncKeyTrackers = [&]() {
        m_lastHotkeyDown.store((GetAsyncKeyState(VK_F11) & 0x8000) != 0, std::memory_order_relaxed);
        m_lastInsertHotkeyDown.store((GetAsyncKeyState(VK_INSERT) & 0x8000) != 0, std::memory_order_relaxed);
        m_lastDebugHotkeyDown.store((GetAsyncKeyState(VK_F9) & 0x8000) != 0, std::memory_order_relaxed);
    };
    HWND fg = GetForegroundWindow();
    if (!fg) { syncKeyTrackers(); return; }
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId()) { syncKeyTrackers(); return; }

    // Non-intrusive async key state polling for F11 and Insert (independent edge trackers)
    const bool f11Down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
    const bool insertDown = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;

    const bool wasF11Down = m_lastHotkeyDown.load(std::memory_order_relaxed);
    const bool wasInsertDown = m_lastInsertHotkeyDown.load(std::memory_order_relaxed);
    if ((f11Down && !wasF11Down) || (insertDown && !wasInsertDown)) {
        ToggleVisibility();
        CBR_LOG_INFO("UIOverlay hotkey pressed. Visibility is now %s", IsVisible() ? "ON" : "OFF");
    }
    m_lastHotkeyDown.store(f11Down, std::memory_order_relaxed);
    m_lastInsertHotkeyDown.store(insertDown, std::memory_order_relaxed);

    // Cycle DebugView (0 -> 1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7 -> 0) on F9 keypress
    const bool f9Down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    const bool wasF9Down = m_lastDebugHotkeyDown.load(std::memory_order_relaxed);
    if (f9Down && !wasF9Down && CBREngine::Get().IsEnabled()) { // DebugView cycling is inert while CBR is disabled
        uint32_t nextMode = 0u;
        ConfigManager::Get().Modify([&nextMode](CBRConfig& c) {
            nextMode = (c.debugView + 1u) % 8u;
            c.debugView = nextMode;
        });
        if (nextMode == 0u) {
            RenderTargetManager::Get().ResetHistory();
        }
        static constexpr const char* kModeNames[8] = {
            "Normal", "CheckerboardMask", "DisocclusionHeatmap",
            "MotionVectors", "QuarterResRaw", "SpatialUpscaleBaseline", "RawStage1Hdr", "SampleDiff"
        };
        CBR_LOG_INFO("DebugView hotkey (F9) pressed -> %u (%s)", nextMode, kModeNames[nextMode]);
    }
    m_lastDebugHotkeyDown.store(f9Down, std::memory_order_relaxed);
#endif
}

OverlayMetrics UIOverlay::GetCurrentMetrics() const {
    OverlayMetrics metrics{};
    const auto& config = ConfigManager::Get().GetConfig();
    const auto& dims = RenderTargetManager::Get().GetDimensions();

    metrics.currentFrame = CBREngine::Get().GetCurrentFrameIndex();
    metrics.cbrEnabled = CBREngine::Get().IsEnabled();
    metrics.debugView = config.debugView;
    metrics.targetWidth = dims.fullWidth;
    metrics.targetHeight = dims.fullHeight;
    metrics.quarterWidth = dims.quarterWidth;
    metrics.quarterHeight = dims.quarterHeight;

    const size_t vramBytes = RenderTargetManager::Get().GetTotalAllocatedVramBytes();
    metrics.vramFootprintMiB = static_cast<double>(vramBytes) / (1024.0 * 1024.0);
    metrics.vramFootprintMB = static_cast<double>(vramBytes) / 1000000.0;

    const auto api = CBREngine::Get().GetActiveApi();
    metrics.isHooked = (api == GraphicsApi::Vulkan)
        ? HookManager::Get().IsVulkanHooked()
        : HookManager::Get().IsDX12Hooked();
    {
        const auto& cfg = ConfigManager::Get().GetConfig();
        const uint32_t msaaNow = RenderTargetManager::Get().GetDimensions().msaaSamples;
        if (api == GraphicsApi::D3D12) {
            metrics.apiName = "DX12";
            metrics.fp16Enabled = ReconstructionPass::Get().IsDX12Fp16Enabled();
            metrics.zeroCopyActive = ReconstructionPass::Get().IsDX12ZeroCopyActive();
            metrics.activeMode = cfg.interceptFsr2 ? "FSR2 1X TEMP" : (msaaNow == 1u ? "1X TEMP" : "2X MSAA CBR");
        } else {
            metrics.apiName = "Vulkan";
            metrics.fp16Enabled = ReconstructionPass::Get().IsVulkanFloat16Enabled();
            metrics.zeroCopyActive = msaaNow == 2u;
            metrics.activeMode = cfg.interceptFsr2 ? "FSR2 1X TEMP" : (msaaNow == 1u ? "1X TEMP" : "2X MSAA CBR");
        }
    }
    metrics.lastReconDurationMs = CBREngine::Get().GetLastReconstructionDurationMs();
    metrics.lastStage1DurationMs = CBREngine::Get().GetLastStage1DurationMs();
    metrics.lastStage2DurationMs = CBREngine::Get().GetLastStage2DurationMs();
    metrics.jitterPhase = metrics.currentFrame & 1u;
    const double frameMs = m_smoothedFrameMs.load(std::memory_order_relaxed);
    metrics.frameTimeMs = static_cast<float>(frameMs);
    metrics.fps = (frameMs > 0.01) ? static_cast<float>(1000.0 / frameMs) : 0.0f;
    metrics.fp16Active = ReconstructionPass::Get().IsVulkanFloat16Enabled();
    metrics.zeroCopyActive = ReconstructionPass::Get().IsLastZeroCopyActive();
    metrics.fsr2Active = ReconstructionPass::Get().IsLastFsr2Active();
    if (api == GraphicsApi::D3D12) {
        // DX12 telemetry overrides (Vulkan trackers above are inert on DX12).
        metrics.fp16Active = ReconstructionPass::Get().IsDX12Fp16Enabled();
        metrics.zeroCopyActive = ReconstructionPass::Get().IsDX12ZeroCopyActive();
        metrics.fsr2Active = ReconstructionPass::Get().IsDX12Fsr2Active();
        if (metrics.fsr2Active) {
            metrics.activeMode = "FSR2 1X TEMP";
        }
    }
    metrics.fp16Enabled = metrics.fp16Active;
    if (metrics.fsr2Active) {
        const uint32_t fw = ReconstructionPass::Get().GetLastFsr2RenderWidth();
        const uint32_t fh = ReconstructionPass::Get().GetLastFsr2RenderHeight();
        if (fw > 0u && fh > 0u) {
            metrics.quarterWidth = fw;
            metrics.quarterHeight = fh;
        }
    }
    metrics.msaaSamples = dims.msaaSamples;
    metrics.strategyA = ReconstructionPass::Get().IsForcingStrategyA() ||
                        (config.samplingStrategy == SamplingStrategy::StrategyA);

    return metrics;
}

void UIOverlay::SetHistoryWeight(float weight) {
    if (!std::isfinite(weight)) return; // Defect #52: std::clamp(NaN) propagates NaN
    const float clamped = std::clamp(weight, 0.0f, 1.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.historyWeight = clamped;
    });
}

void UIOverlay::SetDepthTolerance(float tolerance) {
    if (!std::isfinite(tolerance)) return; // Defect #52
    const float clamped = std::clamp(tolerance, 1e-5f, 1.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.depthTolerance = clamped;
    });
}

void UIOverlay::SetMipLodBias(float bias) {
    if (!std::isfinite(bias)) return; // Defect #52
    const float clamped = std::clamp(bias, -4.0f, 4.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.mipLodBias = clamped;
    });
}

void UIOverlay::SetDebugView(DebugViewMode mode) {
    // Defect #52: clamp arbitrary casts into the valid 0..7 debug range.
    const uint32_t clampedMode = (static_cast<uint32_t>(mode) > 7u) ? 7u : static_cast<uint32_t>(mode);
    const DebugViewMode safeMode = static_cast<DebugViewMode>(clampedMode);
    ConfigManager::Get().Modify([clampedMode](CBRConfig& c) {
        c.debugView = clampedMode;
    });
    mode = safeMode;
    if (mode == DebugViewMode::Normal) {
        RenderTargetManager::Get().ResetHistory();
    }
}

void UIOverlay::SetColorSpace(ColorSpace colorSpace) {
    ConfigManager::Get().Modify([colorSpace](CBRConfig& c) {
        c.colorSpace = colorSpace;
    });
}

void UIOverlay::SetColorClamping(bool enable) {
    ConfigManager::Get().Modify([enable](CBRConfig& c) {
        c.enableColorClamping = enable;
    });
}

void UIOverlay::SetSpatialFallback(bool enable) {
    ConfigManager::Get().Modify([enable](CBRConfig& c) {
        c.enableSpatialFallback = enable;
    });
}

void UIOverlay::SetMotionDilation(bool enable) {
    ConfigManager::Get().Modify([enable](CBRConfig& c) {
        c.enableMotionDilation = enable;
    });
}

void UIOverlay::SetCbrEnabled(bool enable) {
    CBREngine::Get().SetEnabled(enable);
}

void UIOverlay::RegisterHudRenderCallback(HudRenderCallback callback) {
    m_hudCallback.store(callback, std::memory_order_release);
}

std::string UIOverlay::FormatTelemetry(const OverlayMetrics& m) const {
    const auto config = ConfigManager::Get().GetConfig();
    const uint32_t msaa = RenderTargetManager::Get().GetDimensions().msaaSamples;
    const char* activeLabel = !m.isHooked
        ? "STANDBY (Awaiting graphics hook)"
        : (m.fsr2Active
               ? "ACTIVE (Pre-Tonemap FSR2 1x Temporal)"
               : ((msaa == 1u) ? "ACTIVE (1x Spatial EASU+RCAS; No CBR)" : "ACTIVE (Checkerboard 2x MSAA)"));
    static constexpr const char* kModeNames[8] = {
        "Normal", "CheckerboardMask", "DisocclusionHeatmap",
        "MotionVectors", "QuarterResRaw", "SpatialUpscaleBaseline", "RawStage1Hdr", "SampleDiff"
    };
    const char* modeName = (m.debugView < 8u) ? kModeNames[m.debugView] : "Unknown";
    char buf[640];
    std::snprintf(buf, sizeof(buf),
                  "=== CBR Telemetry Overlay ===\n"
                  "Status:          %s\n"
                  "Frame:           %u (Jitter Phase: %u)\n"
                  "Recon Duration:  %.3f ms (Stage1: %.3f ms, Stage2: %.3f ms)\n"
                  "Resolution:      %ux%u (Quarter: %ux%u)\n"
                  "VRAM Allocated:  %.2f MiB\n"
                  "API Hooked:      %s\n"
                  "API / Mode:      %s | %s (FP16:%s ZC:%s)\n"
                  "Debug View:      %u (%s)\n"
                  "History Weight:  %.2f\n"
                  "Depth Tolerance: %.4f\n"
                  "Mip LOD Bias:    %.2f\n"
                  "Color Space:     %s\n",
                  m.cbrEnabled ? activeLabel : "BYPASS",
                  m.currentFrame, m.jitterPhase,
                  static_cast<double>(m.lastReconDurationMs),
                  static_cast<double>(m.lastStage1DurationMs),
                  static_cast<double>(m.lastStage2DurationMs),
                  m.targetWidth, m.targetHeight, m.quarterWidth, m.quarterHeight,
                  m.vramFootprintMiB,
                  m.isHooked ? "YES" : "NO",
                  m.apiName.empty() ? "Unknown" : m.apiName.c_str(),
                  m.activeMode.empty() ? "Unknown" : m.activeMode.c_str(),
                  m.fp16Enabled ? "ON" : "OFF",
                  m.zeroCopyActive ? "ON" : "OFF",
                  m.debugView, modeName,
                  config.historyWeight,
                  config.depthTolerance,
                  config.mipLodBias,
                  (config.colorSpace == ColorSpace::RGB) ? "RGB" : ((config.colorSpace == ColorSpace::ICtCp) ? "ICtCp" : "YCoCg"));
    return std::string(buf);
}

std::string UIOverlay::GetFormattedTelemetry() const {
    return FormatTelemetry(GetCurrentMetrics());
}

void UIOverlay::BuildHudLines(const OverlayMetrics& m,
                              char outLines[10][33],
                              uint32_t& outLineCount,
                              uint32_t& outAccentRgba) const {
    const auto cfg = ConfigManager::Get().GetConfig();
    static constexpr const char* kShortModes[8] = {
        "NORMAL", "MASK", "DISOCCL", "MOTION", "QRAW", "SPATIAL", "STAGE1", "SMPDIFF"
    };
    const char* dbgName = (m.debugView < 8u) ? kShortModes[m.debugView] : "UNK";

    const char* modeLabel = "STANDBY";
    // Packed ABGR little-endian for shader R=bits 0..7, G=8..15, B=16..23, A=24..31
    outAccentRgba = 0xFF33B8FFu; // amber (standby / bypass)
    if (!m.cbrEnabled) {
        modeLabel = "BYPASS";
    } else if (m.fsr2Active) {
        modeLabel = "FSR2 1X TEMP";
        outAccentRgba = 0xFFFFD840u; // cyan
    } else if (m.isHooked && m.msaaSamples == 1u) {
        modeLabel = "1X EASU+RCAS";
        outAccentRgba = 0xFFFFD840u; // cyan
    } else if (m.isHooked) {
        modeLabel = "2X MSAA CBR";
        outAccentRgba = 0xFF70E840u; // emerald green
    }

    const char* apiStr = (CBREngine::Get().GetActiveApi() == GraphicsApi::Vulkan)
        ? (m.isHooked ? "VK" : "VK?")
        : (m.isHooked ? "DX12" : "WAIT");

    std::snprintf(outLines[0], 33, "%-30s", "CBR HUD [F11/INS]");
    std::snprintf(outLines[1], 33, "MODE: %-24s", modeLabel);
    std::snprintf(outLines[2], 33, "API : %-4s FP16:%d ZC:%d", apiStr, m.fp16Active ? 1 : 0, m.zeroCopyActive ? 1 : 0);
    std::snprintf(outLines[3], 33, "RES : %ux%u->%ux%u", m.quarterWidth, m.quarterHeight, m.targetWidth, m.targetHeight);
    std::snprintf(outLines[4], 33, "FPS : %.1f (%.1f MS)", static_cast<double>(m.fps), static_cast<double>(m.frameTimeMs));
    std::snprintf(outLines[5], 33, "GPU : S1 %.2f S2 %.2f MS",
                  static_cast<double>(m.lastStage1DurationMs), static_cast<double>(m.lastStage2DurationMs));
    std::snprintf(outLines[6], 33, "PH  : %u  DBG:%u %s", m.jitterPhase, m.debugView, dbgName);
    std::snprintf(outLines[7], 33, "VRAM: %.1f MIB HW:%.2f", m.vramFootprintMiB, static_cast<double>(cfg.historyWeight));
    std::snprintf(outLines[8], 33, "STR : %s  DT:%.3f SH:%.2f",
                  m.strategyA ? "A" : "B", static_cast<double>(cfg.depthTolerance), static_cast<double>(cfg.sharpeningStrength));
    std::snprintf(outLines[9], 33, "%-30s", "F9:VIEW  F11/INS:HUD");
    outLineCount = 10u;
}

void UIOverlay::Render() {
    // Check toggle hotkeys every presentation interval regardless of current visibility
    CheckHotkeys();

    const auto nowNs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t prevNs = m_lastStampNs.exchange(nowNs, std::memory_order_acq_rel);
    if (prevNs != 0u && nowNs > prevNs) {
        const double instMs = static_cast<double>(nowNs - prevNs) * 1e-6;
        if (instMs > 0.05 && instMs < 100.0) { // ignore pause/load spikes (EMA pollution)
            double prevMs = m_smoothedFrameMs.load(std::memory_order_relaxed);
            while (!m_smoothedFrameMs.compare_exchange_weak(prevMs, prevMs * 0.9 + instMs * 0.1, std::memory_order_relaxed)) {
            }
        }
    }

    if (!m_initialized.load(std::memory_order_acquire) || !m_visible.load(std::memory_order_acquire)) {
        return;
    }

    auto cb = m_hudCallback.load(std::memory_order_acquire);
    if (cb) {
        cb(GetCurrentMetrics());
    } else {
        // Built-in Telemetry HUD fallback (Item H-04):
        // When no external ImGui callback is hooked, periodically emit OSD telemetry
        static std::atomic<uint32_t> s_lastOutputFrame{ ~0u };
        const uint32_t curFrame = CBREngine::Get().GetCurrentFrameIndex();
        const uint32_t last = s_lastOutputFrame.load(std::memory_order_relaxed);
        if (last == ~0u || curFrame < last || (curFrame - last) >= 60u) {
            s_lastOutputFrame.store(curFrame, std::memory_order_relaxed);
            std::string text = GetFormattedTelemetry();
#if defined(_WIN32)
            OutputDebugStringA(text.c_str());
#endif
            CBR_LOG_INFO("HUD OSD:\n%s", text.c_str());
        }
    }
}

} // namespace cbr
