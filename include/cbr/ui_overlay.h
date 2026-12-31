#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include "cbr/config.h"

namespace cbr {

struct OverlayMetrics {
    uint32_t currentFrame{ 0 };
    bool     cbrEnabled{ true };
    uint32_t debugView{ 0 };
    uint32_t targetWidth{ 0 };
    uint32_t targetHeight{ 0 };
    uint32_t quarterWidth{ 0 };
    uint32_t quarterHeight{ 0 };
    double   vramFootprintMiB{ 0.0 };
    double   vramFootprintMB{ 0.0 };
    bool     isHooked{ false };
    // Backend telemetry (populated by GetCurrentMetrics; empty = unknown).
    std::string apiName{};    // "Vulkan" / "D3D12"
    std::string activeMode{}; // "2X MSAA CBR" / "FSR2 1X TEMP" / "1X TEMP"
    bool     fp16Enabled{ false };
    float    lastReconDurationMs{ 0.0f };
    float    lastStage1DurationMs{ 0.0f };
    float    lastStage2DurationMs{ 0.0f };
    uint32_t jitterPhase{ 0 };
    float    fps{ 0.0f };
    float    frameTimeMs{ 0.0f };
    bool     fp16Active{ false };
    bool     zeroCopyActive{ false };
    bool     fsr2Active{ false };
    uint32_t msaaSamples{ 2 };
    bool     strategyA{ true };
};

// Function callback signature for custom in-game HUD or Dear ImGui renderers
typedef void (*HudRenderCallback)(const OverlayMetrics& metrics);

class UIOverlay {
public:
    static UIOverlay& Get();

    void Initialize();
    void Shutdown();

    void Render();
    void CheckHotkeys();
    void ToggleVisibility();
    void SetVisible(bool visible);
    bool IsVisible() const { return m_visible.load(std::memory_order_relaxed); }
    bool IsInitialized() const { return m_initialized.load(std::memory_order_relaxed); }

    OverlayMetrics GetCurrentMetrics() const;
    std::string    FormatTelemetry(const OverlayMetrics& metrics) const;
    std::string    GetFormattedTelemetry() const;
    void           BuildHudLines(const OverlayMetrics& metrics,
                                 char outLines[10][33],
                                 uint32_t& outLineCount,
                                 uint32_t& outAccentRgba) const;

    // Interactive Control HUD API (Category 7, Item 96)
    void SetHistoryWeight(float weight);
    void SetDepthTolerance(float tolerance);
    void SetMipLodBias(float bias);
    void SetDebugView(DebugViewMode mode);
    void SetColorSpace(ColorSpace colorSpace);
    void SetColorClamping(bool enable);
    void SetSpatialFallback(bool enable);
    void SetMotionDilation(bool enable);
    void SetCbrEnabled(bool enable);

    void RegisterHudRenderCallback(HudRenderCallback callback);

private:
    UIOverlay() = default;
    ~UIOverlay() = default;

    // Serializes atomic flip + config persist so concurrent toggles can
    // never leave m_visible and the persisted showOverlay diverged.
    std::mutex                     m_visibilityMutex;
    std::atomic<bool>              m_visible{ false };
    std::atomic<bool>              m_initialized{ false };
    std::atomic<bool>              m_lastHotkeyDown{ false };
    std::atomic<bool>              m_lastInsertHotkeyDown{ false };
    std::atomic<bool>              m_lastDebugHotkeyDown{ false };
    std::atomic<uint64_t>          m_lastStampNs{ 0 };
    std::atomic<double>            m_smoothedFrameMs{ 16.667 };
    std::atomic<HudRenderCallback> m_hudCallback{ nullptr };
};

} // namespace cbr
