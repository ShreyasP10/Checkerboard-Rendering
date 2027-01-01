#include "cbr/logger.h"
#include <chrono>
#include <ctime>
#include <iomanip>
#include <limits>
#include <sstream>

namespace cbr {

Logger& Logger::Get() {
    // Intentionally leaked (Defect #34): the worker may still be draining at
    // static-teardown time; a leaked instance's members are never destroyed
    // under the detached worker. Orderly teardown goes through Shutdown().
    static Logger* instance = new Logger();
    return *instance;
}

Logger::~Logger() {
    State& state = *m_state; // P0-6: worker holds its own shared_ptr copy; safe to signal+detach
#if defined(_WIN32)
    // During DLL_PROCESS_DETACH / static teardown, joining m_workerThread under the OS loader lock
    // can deadlock if background threads have already been terminated on process exit.
    if (m_workerThread.joinable()) {
        state.running.store(false);
        state.cv.notify_all();
        state.flushCv.notify_all();
        m_workerThread.detach();
        // Do NOT touch state.logFile/state.initialized here: the detached worker may still
        // be writing via state.queue/state.logFile. The OS closes handles at process exit;
        // orderly teardown must go through Logger::Shutdown() (which joins).
    } else {
        Shutdown();
    }
#else
    Shutdown();
#endif
}

void Logger::Initialize(const std::filesystem::path& logFilePath) {
    State& state = *m_state;
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.initialized) {
        // Re-enable after Disable(): previously this early-returned with
        // disabled=true forever, making Disable() a one-way kill switch.
        state.disabled = false;
        return;
    }

    state.disabled = false;
    {
        // Security: never truncate through a symlinked log path (the file
        // would silently overwrite the link target).
        std::error_code ec;
        if (std::filesystem::is_symlink(logFilePath, ec)) {
            std::fprintf(stderr, "CBR Logger: refusing to truncate symlinked log path '%s'.\n",
                         PathToLogString(logFilePath).c_str());
            return; // stay uninitialized; messages buffer (capped) instead
        }
    }
    state.logFile.open(logFilePath, std::ios::out | std::ios::trunc);
    state.initialized = state.logFile.is_open();

    if (state.initialized) {
        state.logFile << "=================================================================\n";
        state.logFile << " Checkerboard Rendering (CBR) Log Initialized           \n";
        state.logFile << " Maintainer: Shreyas Pawar                                       \n";
        state.logFile << " Target: NVIDIA GeForce GTX 1070 Ti & Vulkan / DX12              \n";
        state.logFile << "=================================================================\n";
        for (const auto& line : state.pending) {
            state.logFile << line;
        }
        if (state.droppedPending > 0) {
            state.logFile << "[WARN] " << state.droppedPending << " early log message(s) dropped (buffer cap "
                      << kMaxPendingMessages << ").\n";
        }
        state.logFile.flush();

        // Start asynchronous background writer thread (Defect #32: a throw
        // here must not escape Initialize() with state.running=true and no worker;
        // Log() falls back to direct writes when initialized && !running).
        state.running.store(true);
        try {
            m_workerThread = std::thread([statePtr = m_state]() { WorkerLoop(statePtr); });
        } catch (...) {
            state.running.store(false);
        }
    }
    state.pending.clear();
    state.droppedPending = 0;
}

void Logger::Disable() {
    State& state = *m_state;
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.droppedQueue > 0 && state.initialized && state.logFile.is_open()) {
        state.logFile << "[WARN] " << state.droppedQueue << " log message(s) dropped (queue cap).\n";
        state.logFile.flush();
    }
    state.disabled = true;
    state.pending.clear();
    state.queue.clear();
    state.droppedPending = 0;
    state.droppedQueue = 0;
}

void Logger::Shutdown() {
    State& state = *m_state;
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.initialized && !state.running.load() && !m_workerThread.joinable()) {
            return;
        }
        state.running.store(false);
        state.cv.notify_all();
        if (m_workerThread.joinable()) {
            worker = std::move(m_workerThread);
        }
    }

    if (worker.joinable()) {
        worker.join();
    }

    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.initialized && state.logFile.is_open()) {
        if (state.droppedQueue > 0) {
            state.logFile << "[WARN] " << state.droppedQueue << " log message(s) dropped (queue cap).\n";
        }
        state.logFile << "[INFO] Logger shutting down.\n";
        state.logFile.flush();
        state.logFile.close();
    }
    state.initialized = false;
    state.disabled = true;
    state.pending.clear();
    state.queue.clear();
    state.droppedPending = 0;
    state.droppedQueue = 0;
}

void Logger::SetMinLevel(LogLevel level) {
    m_minLevel.store(level, std::memory_order_release);
}

void Logger::Flush() {
    State& state = *m_state;
    if (state.running.load()) {
        std::unique_lock<std::mutex> lock(state.mutex);
        const uint64_t targetSeq = ++state.flushSeq;
        state.flushRequested.store(true);
        state.cv.notify_one();
        state.flushCv.wait_for(lock, std::chrono::milliseconds(100), [&state, targetSeq]() {
            return state.flushCompletedSeq >= targetSeq || !state.running.load();
        });
    } else {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.initialized && state.logFile.is_open()) {
            state.logFile.flush();
        }
    }
}

void Logger::WorkerLoop(std::shared_ptr<State> statePtr) {
    State& state = *statePtr;
    auto lastFlushTime = std::chrono::steady_clock::now();
    while (true) {
        std::vector<std::string> batch;
        bool doFlush = false;
        uint64_t targetFlushSeq = 0;

        {
            std::unique_lock<std::mutex> lock(state.mutex);
            state.cv.wait_for(lock, std::chrono::seconds(1), [&state]() {
                return !state.running.load() || !state.queue.empty() || state.flushRequested.load();
            });

            if (!state.running.load() && state.queue.empty()) {
                if (state.flushRequested.exchange(false)) {
                    state.flushCompletedSeq = state.flushSeq;
                    state.flushCv.notify_all();
                }
                break;
            }

            batch.swap(state.queue);
            if (state.droppedQueue > 0) {
                batch.push_back("[WARN] " + std::to_string(state.droppedQueue) + " log message(s) dropped (queue cap).\n");
                state.droppedQueue = 0;
            }
            doFlush = state.flushRequested.exchange(false);
            targetFlushSeq = state.flushSeq;
        }

        const auto now = std::chrono::steady_clock::now();
        const bool periodicFlush = (now - lastFlushTime >= std::chrono::seconds(1));

        // Perform disk I/O on background thread outside mutex lock
        if (state.logFile.is_open()) {
            for (const auto& msg : batch) {
                state.logFile << msg;
            }
            if (doFlush || periodicFlush || !state.running.load()) {
                state.logFile.flush();
                lastFlushTime = now;
            }
        }

        if (doFlush) {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (targetFlushSeq > state.flushCompletedSeq) {
                state.flushCompletedSeq = targetFlushSeq;
            }
            state.flushCv.notify_all();
        }
    }
}

void Logger::Log(LogLevel level, const std::string& message) {
    State& state = *m_state;
    if (level < m_minLevel.load(std::memory_order_acquire)) return; // M-10: no lock on the level check

    const char* levelStr = "INFO";
    switch (level) {
        case LogLevel::Debug:   levelStr = "DEBUG"; break;
        case LogLevel::Info:    levelStr = "INFO";  break;
        case LogLevel::Warning: levelStr = "WARN";  break;
        case LogLevel::Error:   levelStr = "ERROR"; break;
    }

    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

    std::tm timeInfo{};
#if defined(_WIN32)
    localtime_s(&timeInfo, &in_time_t);
#else
    localtime_r(&in_time_t, &timeInfo);
#endif

    char timeBuffer[64];
    std::snprintf(timeBuffer, sizeof(timeBuffer), "%04d-%02d-%02d %02d:%02d:%02d.%03d [%s] ",
                  timeInfo.tm_year + 1900, timeInfo.tm_mon + 1, timeInfo.tm_mday,
                  timeInfo.tm_hour, timeInfo.tm_min, timeInfo.tm_sec,
                  static_cast<int>(ms.count()), levelStr);

    // Log-injection defense: embedded CR/LF (e.g. from config values, file
    // paths, or module names) must not forge additional log lines. One
    // Log() call = one physical line; the trailing '\n' below is ours.
    std::string clean;
    clean.reserve(message.size());
    for (char c : message) {
        clean.push_back((c == '\r' || c == '\n') ? ' ' : c);
    }

    std::string formatted;
    formatted.reserve(std::strlen(timeBuffer) + clean.size() + 2);
    formatted.append(timeBuffer);
    formatted.append(clean);
    formatted.push_back('\n');

    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.disabled) {
        return; // Defect #31: Disable() must drop instead of queueing/writing.
    }
    if (state.initialized && !state.running.load()) {
        // No worker (thread-start failure fallback, Defect #32): write directly.
        state.logFile << formatted;
        if (level >= LogLevel::Warning) state.logFile.flush();
        return;
    }
    if (state.initialized && state.running.load()) {
        // Enqueue to background writer (bounded ring/queue to avoid runaway memory)
        if (state.queue.size() < kMaxQueueMessages) {
            state.queue.push_back(std::move(formatted));
        } else {
            // Saturating increment to prevent drop counter overflow (Item 88)
            if (state.droppedQueue < std::numeric_limits<size_t>::max()) {
                ++state.droppedQueue;
            }
        }

        if (level >= LogLevel::Warning) {
            state.flushRequested.store(true);
        }
        state.cv.notify_one();
    } else if (!state.initialized && !state.disabled) {
        if (state.pending.size() < kMaxPendingMessages) {
            state.pending.push_back(formatted);
        } else {
            // Saturating increment to prevent drop counter overflow (Item 88)
            if (state.droppedPending < std::numeric_limits<size_t>::max()) {
                ++state.droppedPending;
            }
        }
    }

#if defined(_DEBUG)
    std::cout << formatted;
#endif
}

} // namespace cbr
