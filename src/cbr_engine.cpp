#include "cbr/cbr_engine.h"
#include "cbr/config.h"
#include "cbr/logger.h"
#include "cbr/jitter_manager.h"
#include "cbr/render_target_manager.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/ui_overlay.h"
#include "cbr/hooks.h"
#include "cbr/crash_handler.h"
#include "cbr/pattern_scanner.h"
#include <cctype>
#include <chrono>
#include <cwchar>
#include <fstream>
#include <string>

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

LogLevel ParseLogLevel(const std::string& name) {
    std::string s;
    s.reserve(name.size());
    for (unsigned char c : name) s.push_back(static_cast<char>(std::tolower(c)));
    if (s == "debug")                   return LogLevel::Debug;
    if (s == "warn" || s == "warning")  return LogLevel::Warning;
    if (s == "error")                   return LogLevel::Error;
    return LogLevel::Info;
}

#if defined(_WIN32)
void LogRageSettingsDiagnostics(const CBRConfig& cfg) {
    std::filesystem::path xmlPath;
    auto checkCandidate = [&](const std::filesystem::path& docsDir) {
        if (!xmlPath.empty() || docsDir.empty()) return;
        const std::filesystem::path p = docsDir / L"Rockstar Games" / L"Red Dead Redemption 2" / L"Settings" / L"system.xml";
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            xmlPath = p;
        }
    };

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t rawPath[MAX_PATH]{};
        DWORD type = 0;
        DWORD size = sizeof(rawPath) - sizeof(wchar_t);
        if (RegQueryValueExW(hKey, L"Personal", nullptr, &type, reinterpret_cast<LPBYTE>(rawPath), &size) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            rawPath[MAX_PATH - 1] = L'\0';
            wchar_t expanded[MAX_PATH]{};
            const DWORD expLen = ExpandEnvironmentStringsW(rawPath, expanded, MAX_PATH);
            if (expLen > 0 && expLen <= MAX_PATH) {
                checkCandidate(std::filesystem::path(expanded));
            } else {
                checkCandidate(std::filesystem::path(rawPath));
            }
        }
        RegCloseKey(hKey);
    }

    if (xmlPath.empty()) {
        wchar_t userProf[MAX_PATH]{};
        const DWORD profLen = GetEnvironmentVariableW(L"USERPROFILE", userProf, MAX_PATH);
        if (profLen > 0 && profLen < MAX_PATH) {
            const std::filesystem::path base(userProf);
            checkCandidate(base / L"OneDrive" / L"Documents");
            checkCandidate(base / L"Documents");
        }
    }

    if (xmlPath.empty()) return;

    std::ifstream in(xmlPath, std::ios::binary);
    if (!in.is_open()) return;
    std::string xml(65536u, '\0');
    in.read(xml.data(), static_cast<std::streamsize>(xml.size()));
    xml.resize(static_cast<size_t>(in.gcount()));
    if (xml.empty()) return;

    auto extractTagText = [&](const std::string& tag) -> std::string {
        const std::string open = "<" + tag + ">";
        const std::string close = "</" + tag + ">";
        const size_t p0 = xml.find(open);
        if (p0 == std::string::npos) return {};
        const size_t start = p0 + open.size();
        const size_t p1 = xml.find(close, start);
        if (p1 == std::string::npos) return {};
        return xml.substr(start, p1 - start);
    };
    auto extractAttrVal = [&](const std::string& tag) -> std::string {
        const std::string prefix = "<" + tag + " ";
        const size_t p0 = xml.find(prefix);
        if (p0 == std::string::npos) return {};
        const size_t tagEnd = xml.find('>', p0);
        if (tagEnd == std::string::npos) return {};
        const size_t valPos = xml.find("value=\"", p0);
        if (valPos == std::string::npos || valPos >= tagEnd) return {};
        const size_t start = valPos + 7u;
        const size_t end = xml.find('"', start);
        if (end == std::string::npos || end >= tagEnd) return {};
        return xml.substr(start, end - start);
    };

    const std::string taa = extractTagText("taa");
    if (!taa.empty() && taa != "kSettingLevel_Off") {
        CBR_LOG_WARN("Host system.xml has TAA enabled (%s): engine TAA blurs sub-pixel detail before CBR runs. Set TAA = Off in-game for sharpest reconstruction.",
                     taa.c_str());
    }

    // Host system.xml <msaa value="N"/> mapping (reference adapter): 0=Off, 1=2x MSAA, 2=4x MSAA, 3=8x MSAA
    const std::string msaaStr = extractAttrVal("msaa");
    if (!msaaStr.empty()) {
        if (msaaStr == "0" && cfg.msaaSamples == 2u) {
            CBR_LOG_WARN("Config mismatch: cbr.ini has MsaaSamples=2, but host system.xml has msaa=0 (Off). Enable 2x MSAA in-game or set MsaaSamples=1.");
        } else if (msaaStr == "1" && cfg.msaaSamples == 1u) {
            CBR_LOG_WARN("Config mismatch: cbr.ini has MsaaSamples=1, but host system.xml has msaa=1 (2x MSAA). Set MsaaSamples=2 in cbr.ini for true Sony 2x CBR.");
        } else if (msaaStr != "0" && msaaStr != "1") {
            CBR_LOG_WARN("Host system.xml has msaa=%s (4x/8x MSAA), which exceeds CBR's 2x sample budget and bypasses quarter capture.",
                         msaaStr.c_str());
        }
    }

    const std::string hdrStr = extractAttrVal("hdr");
    if (hdrStr == "true") {
        CBR_LOG_INFO("Host system.xml has HDR enabled (<hdr value=\"true\"/>); ensure Windows HDR is on or turn host HDR Off to avoid SDR fade/tonemap mismatches.");
    }
}
#endif

} // namespace

CBREngine& CBREngine::Get() {
    static CBREngine instance;
    return instance;
}

bool CBREngine::Initialize() {
    // Defect #22: mutex+flag instead of call_once so Shutdown() can reset
    // and a later Initialize() genuinely re-runs setup.
    std::lock_guard<std::mutex> initLock(m_initMutex);
    if (m_initDone) {
        return m_initialized.load();
    }
    {
        [&]() {
        // 1. Load configuration first. Messages logged while loading are buffered by the
        //    Logger and flushed (or discarded) once the log destination is known.
        std::filesystem::path baseDir = m_moduleDirectory; // empty => recover below
        if (baseDir.empty()) {
            // Defect #30 residual: DllMain records the module dir, but if
            // that failed (pin failure path / late SetModuleDirectory race),
            // recover the host EXE directory (the game dir, where the ASI
            // and cbr.ini live) instead of silently using the process CWD,
            // which may be anywhere. CWD remains the last-resort fallback.
#if defined(_WIN32)
            wchar_t exePathW[MAX_PATH]{};
            const DWORD exeLen = GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
            if (exeLen > 0u && exeLen < MAX_PATH) {
                baseDir = std::filesystem::path(exePathW).parent_path();
                if (!baseDir.empty()) {
                    CBR_LOG_WARN("CBREngine: module directory unknown; recovered host exe directory '%s' for cbr.ini/cbr.log (Defect #30).", PathToLogString(baseDir).c_str());
                }
            }
#endif
            if (baseDir.empty()) {
                CBR_LOG_WARN("CBREngine: module directory unknown; resolving cbr.ini/cbr.log against the process CWD (Defect #30 fallback).");
            }
        }
        ConfigManager::Get().Load(baseDir / "cbr.ini");
        const auto config = ConfigManager::Get().GetConfig();

        // 2. Configure logging from the loaded settings
        Logger::Get().SetMinLevel(ParseLogLevel(config.logLevel));
        if (config.logToFile) {
            Logger::Get().Initialize(baseDir / "cbr.log");
        } else {
            Logger::Get().Disable();
        }

        CBR_LOG_INFO("Initializing CBREngine...");

        // 2a. Anti-Cheat & Online Safety Verification: refuse execution if anti-cheat or online DLLs are detected
        const bool blocked = CheckAntiCheatModules();
        m_antiCheatBlocked.store(blocked, std::memory_order_release);
        m_startupAntiCheatChecked.store(true, std::memory_order_release);
        if (blocked) {
            CBR_LOG_ERROR("CRITICAL: CBREngine initialization refused due to detected anti-cheat / online security modules.");
            // Defect #23: leave no threads/state behind on the refused path.
            m_enabled.store(false, std::memory_order_release);
            Logger::Get().Shutdown();
            m_initialized.store(false);
            return;
        }

        CrashHandler::Get().Install(baseDir);
        CrashHandler::Get().LogSystemTelemetry();
        m_enabled.store(config.enabled);
        GraphicsApi api = config.preferredApi;
        if (api == GraphicsApi::Auto) {
            const GraphicsApi detected = HookManager::Get().DetectLoadedApi();
            if (detected == GraphicsApi::Auto) {
                // No runtime loaded yet: default to Vulkan for now and re-detect on every hook attempt
                api = GraphicsApi::Vulkan;
                m_apiPending.store(true);
                CBR_LOG_INFO("PreferredApi=Auto: no graphics runtime loaded yet; will re-detect.");
            } else {
                api = detected;
                CBR_LOG_INFO("PreferredApi=Auto resolved to %s.", api == GraphicsApi::Vulkan ? "Vulkan" : "D3D12");
            }
        }
        m_activeApi.store(api);

        {
            std::lock_guard<std::mutex> lock(m_frameConfigMutex);
            m_cachedFrameConfig = config;
        }

        // 3. Initialize Render Target & Jitter Managers
        RenderTargetManager::Get().Initialize(config.targetWidth, config.targetHeight);
        JitterManager::Get().Initialize(config.targetWidth, config.targetHeight);

        // 4. Initialize Overlay
        UIOverlay::Get().Initialize();

        // 5. Prepare the reconstruction pass for the active API
        if (!baseDir.empty()) {
            ReconstructionPass::Get().SetShaderDirectory(baseDir / "shaders");
        }
        // Defect #24: surface subsystem init failures instead of discarding them.
        if (!HookManager::Get().Initialize()) {
            CBR_LOG_ERROR("CBREngine: HookManager::Initialize failed; hook installation will retry/fail visibly.");
        }
        if (api == GraphicsApi::Vulkan) {
            if (!ReconstructionPass::Get().InitializeVulkan(nullptr, nullptr)) {
                CBR_LOG_WARN("CBREngine: ReconstructionPass::InitializeVulkan deferred (device not yet available).");
            }
        } else {
            // DX12 backend: hooks arm fail-open and the FSR 2 temporal /
            // 2x MSAA capture paths activate at runtime once resources are
            // identified. Until then the game renders natively.
            CBR_LOG_INFO("PreferredApi=D3D12 selected; DX12 backend hooks will arm fail-open (FSR 2 temporal + 2x MSAA capture pending resource identification).");
            if (!ReconstructionPass::Get().InitializeDX12(nullptr)) {
                CBR_LOG_WARN("CBREngine: ReconstructionPass::InitializeDX12 deferred (device not yet available).");
            }
        }

        if (config.msaaSamples == 1u && !config.interceptFsr2) {
            CBR_LOG_WARN("MsaaSamples = 1 configured: active path is single-sample 1x spatial upscale (EASU+RCAS); alternating even/odd checkerboard reconstruction is inactive. Set MsaaSamples = 2 (with in-game 2x MSAA) for true Sony CBR.");
        }
#if defined(_WIN32)
        LogRageSettingsDiagnostics(config);
#endif

        m_initialized.store(true);
        m_initDone = true;
        CBR_LOG_INFO("CBREngine initialized successfully. Waiting for graphics hooks.");
    }();
    }

    return m_initialized.load();
}

bool CBREngine::TryInstallHooks() {
    if (!m_initialized.load()) return false;
    if (m_shuttingDown.load(std::memory_order_acquire)) return false; // P0-6: no installs during teardown

    const uint32_t attempt = m_pollAttempt.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (m_antiCheatBlocked.load(std::memory_order_acquire)) {
        MarkAntiCheatBlocked(); // P0-7: keep the one-way latch enforced
        return false;
    }

    // Refuse hook installation if anti-cheat or online multiplayer modules/arguments appear (M-09: avoid walking
    // all loaded modules on every 250ms retry; Initialize() already checked once, re-verify every 40 attempts).
    if (!m_startupAntiCheatChecked.exchange(true, std::memory_order_acq_rel) || (attempt % 40u) == 0u) {
        if (CheckAntiCheatModules()) {
            CBR_LOG_ERROR("CRITICAL: Refusing to install graphics hooks due to detected anti-cheat / online security modules.");
            MarkAntiCheatBlocked(); // P0-7: latch + disable together
            return false;
        }
    }

    if (attempt == 1 || attempt % 40 == 0) {
        CBR_LOG_INFO("Polling graphics hooks (attempt %u)... Vulkan loaded: %s, D3D12 loaded: %s",
            attempt,
            HookManager::Get().DetectLoadedApi() == GraphicsApi::Vulkan ? "Yes" : "No",
            HookManager::Get().DetectLoadedApi() == GraphicsApi::D3D12 ? "Yes" : "No");
    }

    std::lock_guard<std::mutex> lock(m_hookMutex);

    // Auto mode with no runtime at init time: pick whichever runtime has appeared since
    if (m_apiPending.load()) {
        const GraphicsApi detected = HookManager::Get().DetectLoadedApi();
        if (detected == GraphicsApi::Auto) return false; // still nothing to hook
        if (detected != m_activeApi.load()) {
            m_activeApi.store(detected);
            if (detected == GraphicsApi::Vulkan) ReconstructionPass::Get().InitializeVulkan(nullptr, nullptr);
            else {
                CBR_LOG_INFO("Auto-detected D3D12; DX12 backend hooks will arm fail-open.");
                ReconstructionPass::Get().InitializeDX12(nullptr);
            }
        }
        m_apiPending.store(false);
        CBR_LOG_INFO("PreferredApi=Auto resolved to %s.", detected == GraphicsApi::Vulkan ? "Vulkan" : "D3D12");
    }

    if (m_activeApi.load() == GraphicsApi::Vulkan) {
        if (HookManager::Get().IsVulkanHooked()) return true;
        if (HookManager::Get().InstallVulkanHooks()) {
            CrashHandler::RefreshModuleCache();
            return true;
        }
        return false;
    }
    if (HookManager::Get().IsDX12Hooked()) return true;
    if (HookManager::Get().InstallDX12Hooks()) {
        CrashHandler::RefreshModuleCache();
        return true;
    }
    return false;
}

void CBREngine::Shutdown(bool isProcessExit) {
    if (!m_initialized.exchange(false, std::memory_order_acq_rel)) return;
    m_shuttingDown.store(true, std::memory_order_release);

    if (!isProcessExit) {
        // P0-6: drain render callbacks before destroying passes/GPU state.
        // The unique lock waits for every shared-lock holder
        // (OnPrePresent/OnPostPresent/OnScenePassEnd) to exit.
        std::unique_lock<std::shared_mutex> drainLock(m_renderMutex);
        CBR_LOG_INFO("Shutting down CBREngine cleanly (render callbacks drained)...");
        CrashHandler::Get().Uninstall();
        HookManager::Get().Shutdown();
        if (m_activeApi.load(std::memory_order_acquire) == GraphicsApi::D3D12) {
            ReconstructionPass::Get().WaitForDX12Idle(2000u);
        }
        ReconstructionPass::Get().Shutdown();
        UIOverlay::Get().Shutdown();
        RenderTargetManager::Get().Shutdown();
        Logger::Get().Shutdown();
        {
            std::lock_guard<std::mutex> initLock(m_initMutex);
            m_initDone = false; // Defect #22: allow a later Initialize() to re-run
        }
    }
}

bool CBREngine::ConsumeCandidatePassActive(void* cmdBuffer) {
    if (!cmdBuffer) return true; // allow manual/null calls (e.g. tests)
    void* active = m_activeCandidateCmdBuffer.load();
    if (active == cmdBuffer) {
        return m_activeCandidateCmdBuffer.compare_exchange_strong(active, nullptr);
    }
    return false;
}

void CBREngine::OnBeginFrame() {
    if (!m_enabled.load()) return;

    {
        std::lock_guard<std::mutex> lock(m_frameConfigMutex);
        m_cachedFrameConfig = ConfigManager::Get().GetConfig();
    }

    uint32_t currentFrame = m_frameIndex.load();
    JitterManager::Get().Update(currentFrame);

#if defined(_WIN32)
    const auto config = GetCachedFrameConfig();
    if (config.samplingStrategy == SamplingStrategy::StrategyA && config.jitterDirection != 0) {
        PatternScanner::UpdateCameraJitter(currentFrame, m_activeApi.load() == GraphicsApi::Vulkan);
    }
#endif
}

void CBREngine::OnPreRender() {
    if (!m_enabled.load()) return;
    // Jitter is active for projection matrix during scene geometry pass
    // (Camera projection jitter is applied in OnBeginFrame; avoid duplicate application here)
}

void CBREngine::OnPostRender() {
    if (!m_enabled.load()) return;
    // Geometry pass complete, intermediate quarter-res 2x MSAA buffer ready for resolve
}

bool CBREngine::OnScenePassEnd(void* cmdBufferOrContext) {
    std::shared_lock<std::shared_mutex> renderLock(m_renderMutex); // P0-6 drain coordination
    if (m_shuttingDown.load(std::memory_order_acquire)) return false;
    if (!m_enabled.load()) return false;

    // At most one reconstruction attempt per frame (TryClaimFrameDispatch prevents duplicate dispatches).
    if (!TryClaimFrameDispatch()) return false;

    const uint32_t currentFrame = m_frameIndex.load();

    // Mid-frame dispatch: reconstruct immediately when the quarter-resolution 2x MSAA
    // geometry pass finishes, before post-processing and UI are composited.
    const auto dispatchStart = std::chrono::steady_clock::now();
    bool dispatched = false;
    if (m_activeApi.load() == GraphicsApi::Vulkan) {
        dispatched = ReconstructionPass::Get().DispatchVulkan(cmdBufferOrContext, currentFrame);
    } else {
        dispatched = ReconstructionPass::Get().DispatchDX12(cmdBufferOrContext, currentFrame);
    }
    const auto dispatchEnd = std::chrono::steady_clock::now();

    if (!dispatched) {
        return false;
    }

    static std::atomic<bool> s_firstPassLogged{ false };
    if (!s_firstPassLogged.exchange(true)) {
        CBR_LOG_INFO("First scene render pass intercepted mid-frame (%p). Ready for reconstruction dispatch.", cmdBufferOrContext);
    }

    const float passDurationMs = ReconstructionPass::Get().GetLastDispatchDurationMs();
    if (passDurationMs > 0.0f) {
        SetLastStageDurationsMs(passDurationMs, 0.0f);
    } else {
        const float cpuElapsedMs = std::chrono::duration<float, std::milli>(dispatchEnd - dispatchStart).count();
        SetLastStageDurationsMs(cpuElapsedMs > 0.001f ? cpuElapsedMs : 0.001f, 0.0f);
    }

    // Swap history buffers only when reconstruction actually dispatched (M-NEW-06)
    RenderTargetManager::Get().SwapHistoryBuffers();
    return true;
}

void CBREngine::OnPrePresent(void* queueOrSwapchain, const void* /*presentInfo*/) {
    std::shared_lock<std::shared_mutex> renderLock(m_renderMutex); // P0-6 drain coordination
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (!queueOrSwapchain) return; // Defect #26 (null-target guard, mirrors OnPostPresent)
    // Only the main output may handle presentation callbacks
    void* mainTarget = m_mainPresentTarget.load();
    if (mainTarget != nullptr && queueOrSwapchain != mainTarget) return;

    // Keep hotkeys responsive even when CBR is disabled / bypassed so users can toggle OSD or debug views
    if (!m_enabled.load()) {
        UIOverlay::Get().CheckHotkeys();
        return;
    }

    // Render ImGui overlay if toggled on (Present is the correct timing for overlay drawing)
    UIOverlay::Get().Render();
}

void CBREngine::OnPostPresent(void* presentTarget) {
    std::shared_lock<std::shared_mutex> renderLock(m_renderMutex); // P0-6 drain coordination
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    if (!presentTarget) return; // Defect #26: a null target must never become "main" via CAS(nullptr)
    // Intentional: frame parity advances even while disabled so that re-enabling
    // resumes on a fresh frame (OnScenePassEnd is gated on m_enabled and will
    // dispatch exactly once for the new frame). Do not gate this on m_enabled.
    // The first present seen after start-up / swapchain recreation defines the main target.
    void* expected = nullptr;
    if (m_mainPresentTarget.compare_exchange_strong(expected, presentTarget)) {
        CBR_LOG_INFO("Primary swapchain present target acquired: %p. Active output established.", presentTarget);
    }

    if (m_mainPresentTarget.load() == presentTarget) {
        const uint32_t currentFrame = m_frameIndex.fetch_add(1);
        if (m_lastDispatchedFrame.load(std::memory_order_acquire) != currentFrame) {
            SetLastStageDurationsMs(0.0f, 0.0f);
        }

        // Section 4: Periodic late-loaded anti-cheat check (cheap GetModuleHandle probes every 300 frames).
        // H-09: the Toolhelp snapshot behind RefreshModuleCache is NOT run here — it hitch­es the
        // present thread. The crash cache is refreshed at init and on swapchain recreation instead.
        if ((currentFrame % 300u) == 0u && m_enabled.load()) {
            if (CheckAntiCheatModules()) {
                CBR_LOG_ERROR("CRITICAL: Late-loaded anti-cheat / online security module detected during gameplay! Self-disabling CBR immediately to protect account standing.");
                MarkAntiCheatBlocked(); // P0-7: one-way latch (SetEnabled(true) can no longer bypass)
                RenderTargetManager::Get().ResetHistory();
                return;
            }
        }

        OnBeginFrame();
    }
}

void CBREngine::OnSwapchainRecreated(uint32_t width, uint32_t height) {
    // Defect #27: recreation is rare, so take the render mutex EXCLUSIVELY.
    // In-flight OnScenePassEnd dispatches (shared holders) drain first, so
    // RTM/Jitter re-initialization can never resize buffers under a live
    // dispatch. If shutdown already ran, do not resurrect subsystems.
    std::unique_lock<std::shared_mutex> renderLock(m_renderMutex);
    if (m_shuttingDown.load(std::memory_order_acquire)) return;
    CrashHandler::RefreshModuleCache(); // H-09: snapshot here (rare), not on the present path
    m_mainPresentTarget.store(nullptr);
    m_activeCandidateCmdBuffer.store(nullptr);
    m_frameIndex.store(0);
    m_lastDispatchedFrame.store(kNoFrame);

    // Swapchain extents are untrusted: odd sizes round up to even for 2x MSAA symmetry (Item 91)
    if (width >= kMinSwapchainExtent && width <= kMaxSwapchainExtent &&
        height >= kMinSwapchainExtent && height <= kMaxSwapchainExtent) {
        const uint32_t evenW = MakeEvenUp(width);
        const uint32_t evenH = MakeEvenUp(height);
        if (evenW != width || evenH != height) {
            CBR_LOG_INFO("Swapchain odd extent (%ux%u) rounded up to even (%ux%u) for 2x MSAA symmetry (Item 91).",
                         width, height, evenW, evenH);
        }
        width = evenW;
        height = evenH;
        RenderTargetManager::Get().Initialize(width, height);
        JitterManager::Get().Initialize(width, height);
        ReconstructionPass::Get().ClearCameraMatrices();
        CBR_LOG_INFO("Swapchain recreated with new resolution %ux%u: frame parity and history reset.", width, height);
        OnBeginFrame();
    } else {
        RenderTargetManager::Get().ResetHistory();
        ReconstructionPass::Get().ClearCameraMatrices();
        CBR_LOG_INFO("Swapchain recreated: frame parity and history reset.");
    }
}

bool CBREngine::HasDisallowedCommandLineArgs(const wchar_t* commandLine) {
    if (!commandLine) return false;

    std::wstring lower;
    for (const wchar_t* p = commandLine; *p != L'\0'; ++p) {
        wchar_t ch = *p;
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        }
        lower.push_back(ch);
    }

    // Cover the spellings launchers/users actually write: -rdo, --rdo and
    // the Windows-style /rdo. Boundary checks below keep substrings inside
    // longer tokens (paths, words) from false-positiving.
    static constexpr const wchar_t* kOnlineFlags[] = {
        L"-rdo", L"--rdo", L"/rdo",
        L"-sconlineonly", L"--sconlineonly", L"/sconlineonly",
        L"-multiplayer", L"--multiplayer", L"/multiplayer"
    };

    auto isArgBoundaryLeft = [&](size_t pos) -> bool {
        if (pos == 0) return true;
        const wchar_t prev = lower[pos - 1];
        return prev == L' ' || prev == L'\t' || prev == L'\r' || prev == L'\n' ||
               prev == L'"' || prev == L'\'';
    };
    auto isArgBoundaryRight = [&](size_t pos) -> bool {
        if (pos >= lower.size()) return true;
        const wchar_t next = lower[pos];
        return next == L' ' || next == L'\t' || next == L'\r' || next == L'\n' ||
               next == L'"' || next == L'\'' || next == L'=' || next == L':';
    };

    for (const wchar_t* flag : kOnlineFlags) {
        const size_t flagLen = std::wcslen(flag);
        size_t pos = lower.find(flag);
        while (pos != std::wstring::npos) {
            if (isArgBoundaryLeft(pos) && isArgBoundaryRight(pos + flagLen)) {
                return true;
            }
            pos = lower.find(flag, pos + 1);
        }
    }
    return false;
}

bool CBREngine::CheckAntiCheatModules() const {
#if defined(_WIN32)
    if (HasDisallowedCommandLineArgs(GetCommandLineW())) {
        CBR_LOG_ERROR("CRITICAL: Detected online / multiplayer launch argument (-rdo / -scOnlineOnly / -Multiplayer) in command line! Aborting CBREngine initialization.");
        return true;
    }

    // Security: RDR2 also reads <exe-dir>/commandline.txt. Scan it (bounded)
    // with the same matcher so online flags cannot bypass via that file.
    {
        std::filesystem::path exeDir;
        wchar_t exePathW[MAX_PATH]{};
        const DWORD exeLen = GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
        if (exeLen > 0 && exeLen < MAX_PATH) {
            exeDir = std::filesystem::path(exePathW).parent_path();
        }
        const std::filesystem::path candidates[2] = {
            exeDir / L"commandline.txt",
            m_moduleDirectory / L"commandline.txt"
        };
        for (const auto& candidate : candidates) {
            if (candidate.empty()) continue;
            std::ifstream in(candidate, std::ios::binary);
            if (!in.is_open()) continue;
            std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (bytes.size() > 65536u) bytes.resize(65536u);
            std::wstring wide;
            wide.reserve(bytes.size());
            for (unsigned char c : bytes) wide.push_back(static_cast<wchar_t>(c));
            if (HasDisallowedCommandLineArgs(wide.c_str())) {
                CBR_LOG_ERROR("CRITICAL: Detected online / multiplayer launch argument in commandline.txt! Aborting CBREngine initialization.");
                return true;
            }
        }
    }

    static const char* const kKnownAntiCheatModules[] = {
        "BEClient_x64.dll",
        "BEClient.dll",
        "BattlEye.dll",
        "EasyAntiCheat_x64.dll",
        "EasyAntiCheat.dll",
        "eac_server64.dll",
        "eac_server.dll",
        "EOSOVH-Win64-Shipping.dll",
        "EOSSDK-Win64-Shipping.dll",
        "vanguard.dll",
        "Denuvo.dll"
    };

    for (const char* modName : kKnownAntiCheatModules) {
        if (GetModuleHandleA(modName) != nullptr) {
            CBR_LOG_ERROR("CRITICAL: Detected active anti-cheat / online security module '%s' in host process! Aborting CBREngine initialization to protect account standing.", modName);
            return true;
        }
    }
#endif
    return false;
}

} // namespace cbr
