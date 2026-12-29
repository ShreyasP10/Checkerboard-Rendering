#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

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

// No-throw path formatting for log calls: std::filesystem::path::string()
// can throw (or mangle) on non-ASCII paths on Windows; format as UTF-8.
inline std::string PathToLogString(const std::filesystem::path& p) {
#if defined(_WIN32)
    const std::wstring wide = p.wstring();
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), len, nullptr, nullptr);
    return out;
#else
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#endif
}

enum class LogLevel {
    Debug,
    Info,
    Warning,
    Error
};

class Logger {
public:
    static Logger& Get();

    // Opens the log file, starts the asynchronous writer worker, and flushes pre-buffered messages.
    void Initialize(const std::filesystem::path& logFilePath);
    // Discards buffered messages and stops buffering (used when LogToFile = false).
    void Disable();
    void Shutdown();

    void SetMinLevel(LogLevel level);
    void Flush();

    void Log(LogLevel level, const std::string& message);

    void LogFmt(LogLevel level, const char* message) {
        Log(level, std::string(message));
    }

    template<typename... Args>
    void LogFmt(LogLevel level, const char* format, Args... args) {
        // std::string / std::wstring passed through C varargs is undefined behaviour.
        static_assert((!std::is_same_v<std::decay_t<Args>, std::string> && ...),
                      "Pass std::string arguments as .c_str() to CBR_LOG_* macros");
        static_assert((!std::is_same_v<std::decay_t<Args>, std::wstring> && ...),
                      "Wide strings are not supported by CBR_LOG_* macros");
        char buffer[1024];
        const int n = std::snprintf(buffer, sizeof(buffer), format, args...);
        if (n < 0) return; // encoding error: drop rather than log garbage
        if (static_cast<size_t>(n) >= sizeof(buffer)) {
            // Truncation would mislead diagnostics; mark it explicitly.
            constexpr char kTrunc[] = "...<truncated>";
            std::memcpy(buffer + sizeof(buffer) - sizeof(kTrunc), kTrunc, sizeof(kTrunc));
            buffer[sizeof(buffer) - 1] = '\0';
        }
        Log(level, std::string(buffer));
    }

private:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // P0-6: all worker-touched state lives in a heap State captured BY VALUE
    // (shared_ptr) by the worker thread. Teardown signals stop + detaches;
    // the mutex/CVs/queue/file stay alive until the worker actually exits,
    // even if the Logger object itself is destroyed first.
    struct State {
        std::ofstream            logFile;
        std::mutex               mutex;
        std::condition_variable  cv;
        std::condition_variable  flushCv;
        std::atomic<bool>        running{ false };
        std::atomic<bool>        flushRequested{ false };
        uint64_t                 flushSeq{ 0 };
        uint64_t                 flushCompletedSeq{ 0 };
        bool                     initialized{ false };
        bool                     disabled{ false };
        std::vector<std::string> pending;
        std::vector<std::string> queue;
        size_t                   droppedPending{ 0 };
        size_t                   droppedQueue{ 0 };
    };

    static void WorkerLoop(std::shared_ptr<State> state);

    static constexpr size_t kMaxPendingMessages = 256;
    static constexpr size_t kMaxQueueMessages = 2048;

    std::shared_ptr<State>   m_state{ std::make_shared<State>() };
    std::thread              m_workerThread;
    std::atomic<LogLevel>    m_minLevel{ LogLevel::Info }; // M-10: lock-free level check on hot path
};

} // namespace cbr

#define CBR_LOG_DEBUG(fmt, ...) cbr::Logger::Get().LogFmt(cbr::LogLevel::Debug, fmt, ##__VA_ARGS__)
#define CBR_LOG_INFO(fmt, ...)  cbr::Logger::Get().LogFmt(cbr::LogLevel::Info, fmt, ##__VA_ARGS__)
#define CBR_LOG_WARN(fmt, ...)  cbr::Logger::Get().LogFmt(cbr::LogLevel::Warning, fmt, ##__VA_ARGS__)
#define CBR_LOG_ERROR(fmt, ...) cbr::Logger::Get().LogFmt(cbr::LogLevel::Error, fmt, ##__VA_ARGS__)
#define CBR_LOG_FLUSH()         cbr::Logger::Get().Flush()
