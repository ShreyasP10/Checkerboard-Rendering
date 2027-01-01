#pragma once

#include <cstdint>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include "cbr/config.h"

namespace cbr {

class CBREngine {
public:
    static CBREngine& Get();

    // One-time setup (config, logging, buffers, overlay). Does NOT depend on the graphics runtime being loaded.
    bool Initialize();
    // Attempts to install the graphics hooks for the active API. Safe to call repeatedly (e.g. from a
    // retry loop while the game loads its graphics runtime); returns true once hooks are installed.
    bool TryInstallHooks();
    void Shutdown(bool isProcessExit = false);

    void SetModuleDirectory(const std::filesystem::path& dir) {
        std::lock_guard<std::mutex> lock(m_moduleDirMutex);
        m_moduleDirectory = dir;
    }
    // Returns by value (Defect #61): a reference would race with a concurrent
    // SetModuleDirectory from the plugin-init thread.
    std::filesystem::path GetModuleDirectory() const {
        std::lock_guard<std::mutex> lock(m_moduleDirMutex);
        return m_moduleDirectory;
    }

    // Frame lifecycle callbacks
    void OnBeginFrame();
    void OnPreRender();
    void OnPostRender();
    // Mid-frame pass interception: called when the main geometry pass completes, before post-processing / UI.
    // Runs the reconstruction AT MOST ONCE per frame: extra matching passes in the same frame
    // (reflections, mirrors, cubemaps) are ignored, so history ping-pong cannot desynchronize.
    // Returns true only when a reconstruction dispatch was actually recorded this call (H-06).
    bool OnScenePassEnd(void* cmdBufferOrContext);
    void OnPrePresent(void* queueOrContext, const void* presentInfo);
    void OnPostPresent(void* presentTarget);
    // Call when the game (re)creates its swapchain: resets frame parity, history, and updates dimensions if provided
    void OnSwapchainRecreated(uint32_t width = 0, uint32_t height = 0);

    // Exclusive render lock for the DX12 resize path: held across the
    // fence drain + RTM resource destroy so no dispatch can record against
    // resources being released (render callbacks hold the shared lock).
    std::unique_lock<std::shared_mutex> LockRenderExclusive() {
        return std::unique_lock<std::shared_mutex>(m_renderMutex);
    }

    // Candidate scene pass tracking to prevent premature dispatch on shadow/SSAO passes
    void MarkCandidatePassActive(void* cmdBuffer) { m_activeCandidateCmdBuffer.store(cmdBuffer); }
    bool ConsumeCandidatePassActive(void* cmdBuffer);
    bool IsCandidatePassActive(void* cmdBuffer) const {
        return cmdBuffer != nullptr && m_activeCandidateCmdBuffer.load() == cmdBuffer;
    }

    // Scans loaded process modules and launch command line for known anti-cheat or online multiplayer binaries/flags
    bool CheckAntiCheatModules() const;
    static bool HasDisallowedCommandLineArgs(const wchar_t* commandLine);

    uint32_t    GetCurrentFrameIndex() const { return m_frameIndex.load(); }
    bool        IsEnabled() const { return m_enabled.load(); }
    // P0-7: m_antiCheatBlocked is a one-way latch for the process lifetime.
    // Once latched, SetEnabled(true) is refused so a hotkey/config reload
    // can never re-enable CBR while anti-cheat/online modules are present.
    void        SetEnabled(bool enabled) {
        if (enabled && m_antiCheatBlocked.load(std::memory_order_acquire)) {
            m_enabled.store(false, std::memory_order_release);
            return;
        }
        m_enabled.store(enabled, std::memory_order_release);
    }
    void        MarkAntiCheatBlocked() {
        m_antiCheatBlocked.store(true, std::memory_order_release);
        m_enabled.store(false, std::memory_order_release);
    }
    GraphicsApi GetActiveApi() const { return m_activeApi.load(); }
    void        SetActiveApi(GraphicsApi api) { m_activeApi.store(api); }

    [[nodiscard]] bool HasDispatchedThisFrame() const {
        return m_lastDispatchedFrame.load(std::memory_order_acquire) ==
               m_frameIndex.load(std::memory_order_acquire);
    }
    bool TryClaimFrameDispatch() {
        // CAS loop (Defect #21): a plain load+exchange could overwrite a
        // concurrent claim/frame advance with a stale frame value.
        while (true) {
            const uint32_t cur = m_frameIndex.load(std::memory_order_acquire);
            uint32_t expected = m_lastDispatchedFrame.load(std::memory_order_acquire);
            if (expected == cur) return false; // already claimed for this frame
            if (m_lastDispatchedFrame.compare_exchange_weak(expected, cur,
                                                            std::memory_order_acq_rel,
                                                            std::memory_order_acquire)) {
                return true;
            }
        }
    }

    // Performance metrics
    float GetLastReconstructionDurationMs() const { return m_lastReconDurationMs.load(); }
    float GetLastStage1DurationMs() const { return m_lastStage1DurationMs.load(std::memory_order_acquire); }
    float GetLastStage2DurationMs() const { return m_lastStage2DurationMs.load(std::memory_order_acquire); }
    void  SetLastReconstructionDurationMs(float durationMs) { m_lastReconDurationMs.store(durationMs); }
    void  SetLastStageDurationsMs(float stage1Ms, float stage2Ms) {
        m_lastStage1DurationMs.store(stage1Ms, std::memory_order_release);
        m_lastStage2DurationMs.store(stage2Ms, std::memory_order_release);
        m_lastReconDurationMs.store(stage1Ms + stage2Ms, std::memory_order_release);
    }

    CBRConfig GetCachedFrameConfig() const {
        std::lock_guard<std::mutex> lock(m_frameConfigMutex);
        return m_cachedFrameConfig;
    }

private:
    CBREngine() = default;
    ~CBREngine() = default;

    std::mutex                 m_initMutex; // Defect #22: resettable init guard (call_once could never re-init)
    bool                       m_initDone{ false };
    std::mutex                 m_hookMutex; // serializes TryInstallHooks (init thread vs CBR_PluginInit)
    // P0-6: render callbacks hold a shared lock; Shutdown() takes it
    // exclusively so teardown never destroys passes/GPU state mid-callback.
    mutable std::shared_mutex  m_renderMutex;
    std::atomic<bool>          m_shuttingDown{ false };
    std::atomic<bool>          m_initialized{ false };
    std::atomic<bool>          m_enabled{ true };
    std::atomic<uint32_t>      m_frameIndex{ 0 };
    // The present target (VkQueue / IDXGISwapChain) of the game's main output. Presents from any
    // other target (overlays, loading screens, secondary windows) must not advance checkerboard parity.
    std::atomic<void*>         m_mainPresentTarget{ nullptr };
    // Frame index for which the reconstruction last ran (kNoFrame = none yet)
    static constexpr uint32_t  kNoFrame = 0xFFFFFFFFu;
    std::atomic<uint32_t>      m_lastDispatchedFrame{ kNoFrame };
    // PreferredApi = Auto and no runtime was loaded yet: re-detect on each hook attempt
    std::atomic<bool>          m_apiPending{ false };
    std::atomic<uint32_t>      m_pollAttempt{ 0 };
    std::atomic<bool>          m_startupAntiCheatChecked{ false };
    std::atomic<bool>          m_antiCheatBlocked{ false };
    std::atomic<void*>         m_activeCandidateCmdBuffer{ nullptr };
    std::atomic<float>         m_lastReconDurationMs{ 0.0f };
    std::atomic<float>         m_lastStage1DurationMs{ 0.0f };
    std::atomic<float>         m_lastStage2DurationMs{ 0.0f };
    std::atomic<GraphicsApi>   m_activeApi{ GraphicsApi::Vulkan };
    mutable std::mutex         m_moduleDirMutex;
    std::filesystem::path      m_moduleDirectory;
    mutable std::mutex         m_frameConfigMutex;
    CBRConfig                  m_cachedFrameConfig;
};

} // namespace cbr
