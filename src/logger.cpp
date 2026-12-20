#include "cbr/logger.h"
#include <chrono>
#include <ctime>
#include <iomanip>
#include <limits>
#include <sstream>

namespace cbr {

Logger& Logger::Get() {
    static Logger instance;
    return instance;
}

Logger::~Logger() {
#if defined(_WIN32)
    // During DLL_PROCESS_DETACH / static teardown, joining m_workerThread under the OS loader lock
    // can deadlock if background threads have already been terminated on process exit.
    if (m_workerThread.joinable()) {
        m_running.store(false);
        m_cv.notify_all();
        m_flushCv.notify_all();
        m_workerThread.detach();
        // Do NOT touch m_logFile/m_initialized here: the detached worker may still
        // be writing via m_queue/m_logFile. The OS closes handles at process exit;
        // orderly teardown must go through Logger::Shutdown() (which joins).
    } else {
        Shutdown();
    }
#else
    Shutdown();
#endif
}

void Logger::Initialize(const std::filesystem::path& logFilePath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized) {
        return;
    }

    m_disabled = false;
    m_logFile.open(logFilePath, std::ios::out | std::ios::trunc);
    m_initialized = m_logFile.is_open();

    if (m_initialized) {
        m_logFile << "=================================================================\n";
        m_logFile << " RDR2 Checkerboard Rendering Mod (CBR) Log Initialized           \n";
        m_logFile << " Maintainer: Shreyas Pawar                                       \n";
        m_logFile << " Target: NVIDIA GeForce GTX 1070 Ti & Vulkan / DX12              \n";
        m_logFile << "=================================================================\n";
        for (const auto& line : m_pending) {
            m_logFile << line;
        }
        if (m_droppedPending > 0) {
            m_logFile << "[WARN] " << m_droppedPending << " early log message(s) dropped (buffer cap "
                      << kMaxPendingMessages << ").\n";
        }
        m_logFile.flush();

        // Start asynchronous background writer thread
        m_running.store(true);
        m_workerThread = std::thread(&Logger::WorkerThread, this);
    }
    m_pending.clear();
    m_droppedPending = 0;
}

void Logger::Disable() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_disabled = true;
    m_pending.clear();
    m_queue.clear();
    m_droppedPending = 0;
    m_droppedQueue = 0;
}

void Logger::Shutdown() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized && !m_running.load() && !m_workerThread.joinable()) {
            return;
        }
        m_running.store(false);
        m_cv.notify_all();
        if (m_workerThread.joinable()) {
            worker = std::move(m_workerThread);
        }
    }

    if (worker.joinable()) {
        worker.join();
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized && m_logFile.is_open()) {
        m_logFile << "[INFO] Logger shutting down.\n";
        m_logFile.flush();
        m_logFile.close();
    }
    m_initialized = false;
    m_disabled = true;
    m_pending.clear();
    m_queue.clear();
    m_droppedPending = 0;
    m_droppedQueue = 0;
}

void Logger::SetMinLevel(LogLevel level) {
    m_minLevel.store(level, std::memory_order_release);
}

void Logger::Flush() {
    if (m_running.load()) {
        std::unique_lock<std::mutex> lock(m_mutex);
        const uint64_t targetSeq = ++m_flushSeq;
        m_flushRequested.store(true);
        m_cv.notify_one();
        m_flushCv.wait_for(lock, std::chrono::milliseconds(100), [this, targetSeq]() {
            return m_flushCompletedSeq >= targetSeq || !m_running.load();
        });
    } else {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_initialized && m_logFile.is_open()) {
            m_logFile.flush();
        }
    }
}

void Logger::WorkerThread() {
    auto lastFlushTime = std::chrono::steady_clock::now();
    while (true) {
        std::vector<std::string> batch;
        bool doFlush = false;
        uint64_t targetFlushSeq = 0;

        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::seconds(1), [this]() {
                return !m_running.load() || !m_queue.empty() || m_flushRequested.load();
            });

            if (!m_running.load() && m_queue.empty()) {
                if (m_flushRequested.exchange(false)) {
                    m_flushCompletedSeq = m_flushSeq;
                    m_flushCv.notify_all();
                }
                break;
            }

            batch.swap(m_queue);
            doFlush = m_flushRequested.exchange(false);
            targetFlushSeq = m_flushSeq;
        }

        const auto now = std::chrono::steady_clock::now();
        const bool periodicFlush = (now - lastFlushTime >= std::chrono::seconds(1));

        // Perform disk I/O on background thread outside mutex lock
        if (m_logFile.is_open()) {
            for (const auto& msg : batch) {
                m_logFile << msg;
            }
            if (doFlush || periodicFlush || !m_running.load()) {
                m_logFile.flush();
                lastFlushTime = now;
            }
        }

        if (doFlush) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (targetFlushSeq > m_flushCompletedSeq) {
                m_flushCompletedSeq = targetFlushSeq;
            }
            m_flushCv.notify_all();
        }
    }
}

void Logger::Log(LogLevel level, const std::string& message) {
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

    std::string formatted;
    formatted.reserve(std::strlen(timeBuffer) + message.size() + 2);
    formatted.append(timeBuffer);
    formatted.append(message);
    formatted.push_back('\n');

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized && m_running.load()) {
        // Enqueue to background writer (bounded ring/queue to avoid runaway memory)
        if (m_queue.size() < kMaxQueueMessages) {
            m_queue.push_back(std::move(formatted));
        } else {
            // Saturating increment to prevent drop counter overflow (Item 88)
            if (m_droppedQueue < std::numeric_limits<size_t>::max()) {
                ++m_droppedQueue;
            }
        }

        if (level >= LogLevel::Warning) {
            m_flushRequested.store(true);
        }
        m_cv.notify_one();
    } else if (!m_initialized && !m_disabled) {
        if (m_pending.size() < kMaxPendingMessages) {
            m_pending.push_back(formatted);
        } else {
            // Saturating increment to prevent drop counter overflow (Item 88)
            if (m_droppedPending < std::numeric_limits<size_t>::max()) {
                ++m_droppedPending;
            }
        }
    }

#if defined(_DEBUG)
    std::cout << formatted;
#endif
}

} // namespace cbr
