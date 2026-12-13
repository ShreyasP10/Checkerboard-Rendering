#include "cbr/ui_overlay.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include "cbr/config.h"
#include "cbr/cbr_engine.h"
#include "cbr/render_target_manager.h"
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
    static std::atomic<uint64_t> s_lastStampNs{ 0 };
    static std::atomic<uint32_t> s_lastOutputFrame{ ~0u };
    static std::atomic<double>   s_smoothedFrameMs{ 16.667 };

    const auto nowNs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t prevNs = s_lastStampNs.exchange(nowNs, std::memory_order_acq_rel);
    if (prevNs != 0u && nowNs > prevNs) {
        const double instMs = static_cast<double>(nowNs - prevNs) * 1e-6;
        if (instMs > 0.05 && instMs < 2000.0) {
            const double prevMs = s_smoothedFrameMs.load(std::memory_order_relaxed);
            s_smoothedFrameMs.store(prevMs * 0.9 + instMs * 0.1, std::memory_order_relaxed);
        }
    }

    const uint32_t lastFrame = s_lastOutputFrame.load(std::memory_order_relaxed);
    if (lastFrame == ~0u || metrics.currentFrame < lastFrame || (metrics.currentFrame - lastFrame) >= 60u) {
        s_lastOutputFrame.store(metrics.currentFrame, std::memory_order_relaxed);
        const double frameMs = s_smoothedFrameMs.load(std::memory_order_relaxed);
        const double fps = (frameMs > 0.01) ? (1000.0 / frameMs) : 0.0;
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
    if (m_hudCallback.load(std::memory_order_acquire) == nullptr) {
        RegisterHudRenderCallback(&DefaultTelemetryHudCallback);
    }
    m_initialized.store(true, std::memory_order_release);
    CBR_LOG_INFO("UIOverlay initialized (Visible: %s)", show ? "true" : "false");
}

void UIOverlay::Shutdown() {
    m_initialized.store(false, std::memory_order_release);
    m_visible.store(false, std::memory_order_release);
    CBR_LOG_INFO("UIOverlay shut down.");
}

void UIOverlay::SetVisible(bool visible) {
    m_visible.store(visible, std::memory_order_release);
    ConfigManager::Get().Modify([visible](CBRConfig& c) {
        c.showOverlay = visible;
    });
}

void UIOverlay::ToggleVisibility() {
    const bool newVis = !m_visible.load(std::memory_order_acquire);
    SetVisible(newVis);
}

void UIOverlay::CheckHotkeys() {
#if defined(_WIN32)
    // Only poll when the game process owns the foreground window, to avoid
    // toggling while the user types in another app and to reduce AV/anti-cheat
    // heuristics around global GetAsyncKeyState polling.
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId()) return;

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
    if (f9Down && !wasF9Down) {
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
    metrics.lastReconDurationMs = CBREngine::Get().GetLastReconstructionDurationMs();
    metrics.lastStage1DurationMs = CBREngine::Get().GetLastStage1DurationMs();
    metrics.lastStage2DurationMs = CBREngine::Get().GetLastStage2DurationMs();
    metrics.jitterPhase = metrics.currentFrame & 1u;

    return metrics;
}

void UIOverlay::SetHistoryWeight(float weight) {
    const float clamped = std::clamp(weight, 0.0f, 1.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.historyWeight = clamped;
    });
}

void UIOverlay::SetDepthTolerance(float tolerance) {
    const float clamped = std::clamp(tolerance, 1e-5f, 1.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.depthTolerance = clamped;
    });
}

void UIOverlay::SetMipLodBias(float bias) {
    const float clamped = std::clamp(bias, -4.0f, 4.0f);
    ConfigManager::Get().Modify([clamped](CBRConfig& c) {
        c.mipLodBias = clamped;
    });
}

void UIOverlay::SetDebugView(DebugViewMode mode) {
    ConfigManager::Get().Modify([mode](CBRConfig& c) {
        c.debugView = static_cast<uint32_t>(mode);
    });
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
        : ((msaa == 1u) ? "ACTIVE (1x Spatial EASU+RCAS; No CBR)" : "ACTIVE (Checkerboard 2x MSAA)");
    static constexpr const char* kModeNames[8] = {
        "Normal", "CheckerboardMask", "DisocclusionHeatmap",
        "MotionVectors", "QuarterResRaw", "SpatialUpscaleBaseline", "RawStage1Hdr", "SampleDiff"
    };
    const char* modeName = (m.debugView < 8u) ? kModeNames[m.debugView] : "Unknown";
    char buf[640];
    std::snprintf(buf, sizeof(buf),
                  "=== RDR2 CBR Telemetry Overlay ===\n"
                  "Status:          %s\n"
                  "Frame:           %u (Jitter Phase: %u)\n"
                  "Recon Duration:  %.3f ms (Stage1: %.3f ms, Stage2: %.3f ms)\n"
                  "Resolution:      %ux%u (Quarter: %ux%u)\n"
                  "VRAM Allocated:  %.2f MiB\n"
                  "API Hooked:      %s\n"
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

void UIOverlay::Render() {
    // Check toggle hotkeys every presentation interval regardless of current visibility
    CheckHotkeys();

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
