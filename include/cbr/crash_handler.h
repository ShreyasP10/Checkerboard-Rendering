#pragma once

#include <atomic>
#include <filesystem>
#include <string>

namespace cbr {

class CrashHandler {
public:
    static CrashHandler& Get();

    // Installs top-level unhandled exception filter and crash telemetry interceptor
    void Install(const std::filesystem::path& logDirectory);
    void Uninstall();

    // Refreshes lock-free module address table outside exception handling so crashes
    // under the PEB loader lock resolve modules via pure address range scan (H-04).
    static void RefreshModuleCache();

    bool IsInstalled() const { return m_installed.load(std::memory_order_acquire); }

    // Logs detailed system and game runtime telemetry to cbr.log
    void LogSystemTelemetry();

private:
    CrashHandler() = default;
    ~CrashHandler() = default;
    CrashHandler(const CrashHandler&) = delete;
    CrashHandler& operator=(const CrashHandler&) = delete;

    std::atomic<bool> m_installed{ false };
    std::filesystem::path m_logDirectory;
};

} // namespace cbr
