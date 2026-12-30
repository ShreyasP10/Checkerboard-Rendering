#include "cbr/crash_handler.h"
#include "cbr/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <thread>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

namespace cbr {

namespace {

std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_previousFilter{ nullptr };
// P0-6: changed while a crash report is being written; Uninstall drains it
// before releasing pfn/handle state. Manual incr/decr (MSVC __try forbids
// RAII destructors inside the guarded region).
std::atomic<uint32_t> g_filterInFlight{ 0 };
std::filesystem::path        g_crashLogDirectory;
std::atomic<HANDLE>          g_hCrashLogFile{ INVALID_HANDLE_VALUE };
HANDLE                       g_hMainLogFile  = INVALID_HANDLE_VALUE;
constexpr size_t             kMaxCrashDumpPathLength = 4096;
wchar_t                      g_dumpPathW[kMaxCrashDumpPathLength] = { 0 };

typedef BOOL(WINAPI* PFN_MiniDumpWriteDump)(
    HANDLE                            hProcess,
    DWORD                             ProcessId,
    HANDLE                            hFile,
    DWORD                             DumpType,
    const void*                       ExceptionParam,
    const void*                       UserStreamParam,
    const void*                       CallbackParam
);

HMODULE                      g_hDbgHelp = nullptr;
std::atomic<PFN_MiniDumpWriteDump>        g_pfnMiniDumpWriteDump{ nullptr };

struct CachedModuleEntry {
    uintptr_t base{ 0 };
    uintptr_t end{ 0 };
    char      name[64]{};
};
constexpr size_t             kMaxCachedModules = 1024;
std::mutex                   g_moduleCacheMutex;
CachedModuleEntry            g_moduleCache[2][kMaxCachedModules]{};
std::atomic<size_t>          g_moduleCacheCount[2]{};
std::atomic<uint32_t>        g_activeModuleCacheIdx{ 0 };
// Defect #37: per-buffer sequence locks. Writer increments to odd before
// filling and back to even after publishing; crash-path readers copy an
// entry then re-validate the sequence (retry on change) so a second
// refresh can never tear the entry being formatted.
std::atomic<uint64_t>        g_moduleCacheSeq[2]{};

void PopulateModuleCacheSafe() {
    std::lock_guard<std::mutex> lock(g_moduleCacheMutex);
    const uint32_t curIdx = g_activeModuleCacheIdx.load(std::memory_order_acquire) & 1u;
    const uint32_t nextIdx = 1u - curIdx;
    g_moduleCacheSeq[nextIdx].fetch_add(1, std::memory_order_acq_rel); // odd: write in progress
    size_t count = 0;

    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (hSnap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(hSnap, &me)) {
            do {
                if (count >= kMaxCachedModules) break;
                auto& dst = g_moduleCache[nextIdx][count];
                dst.base = reinterpret_cast<uintptr_t>(me.modBaseAddr);
                dst.end = dst.base + static_cast<uintptr_t>(me.modBaseSize);
                dst.name[0] = '\0';
                const int written = WideCharToMultiByte(
                    CP_UTF8, 0, me.szModule, -1, dst.name,
                    static_cast<int>(sizeof(dst.name)), nullptr, nullptr);
                if (written <= 0) {
                    // Manual copy (no CRT formatting anywhere in this TU's
                    // crash-adjacent paths; defect #38).
                    const char fallback[] = "module";
                    for (size_t fi = 0; fi < sizeof(dst.name) - 1 && fallback[fi] != '\0'; ++fi) {
                        dst.name[fi] = fallback[fi];
                        dst.name[fi + 1] = '\0';
                    }
                }
                ++count;
            } while (Module32NextW(hSnap, &me));
        }
        CloseHandle(hSnap);
    }

    g_moduleCacheCount[nextIdx].store(count, std::memory_order_release);
    g_moduleCacheSeq[nextIdx].fetch_add(1, std::memory_order_release); // even: stable snapshot ready
    g_activeModuleCacheIdx.store(nextIdx, std::memory_order_release);
}

const char* GetExceptionCodeString(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:         return "EXCEPTION_ACCESS_VIOLATION (Memory Access Violation)";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED (Array Out of Bounds)";
        case EXCEPTION_BREAKPOINT:               return "EXCEPTION_BREAKPOINT (Hardcoded Breakpoint)";
        case EXCEPTION_DATATYPE_MISALIGNMENT:    return "EXCEPTION_DATATYPE_MISALIGNMENT (Unaligned Data Access)";
        case EXCEPTION_FLT_DENORMAL_OPERAND:     return "EXCEPTION_FLT_DENORMAL_OPERAND (Floating-point Denormal)";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:       return "EXCEPTION_FLT_DIVIDE_BY_ZERO (Float Division by Zero)";
        case EXCEPTION_FLT_INEXACT_RESULT:       return "EXCEPTION_FLT_INEXACT_RESULT (Float Inexact Result)";
        case EXCEPTION_FLT_INVALID_OPERATION:    return "EXCEPTION_FLT_INVALID_OPERATION (Float Invalid Operation)";
        case EXCEPTION_FLT_OVERFLOW:             return "EXCEPTION_FLT_OVERFLOW (Float Overflow)";
        case EXCEPTION_FLT_STACK_CHECK:          return "EXCEPTION_FLT_STACK_CHECK (Float Stack Check)";
        case EXCEPTION_FLT_UNDERFLOW:            return "EXCEPTION_FLT_UNDERFLOW (Float Underflow)";
        case EXCEPTION_ILLEGAL_INSTRUCTION:      return "EXCEPTION_ILLEGAL_INSTRUCTION (Invalid CPU Instruction)";
        case EXCEPTION_IN_PAGE_ERROR:            return "EXCEPTION_IN_PAGE_ERROR (Paging I/O Error)";
        case EXCEPTION_INT_DIVIDE_BY_ZERO:       return "EXCEPTION_INT_DIVIDE_BY_ZERO (Integer Division by Zero)";
        case EXCEPTION_INT_OVERFLOW:             return "EXCEPTION_INT_OVERFLOW (Integer Overflow)";
        case EXCEPTION_INVALID_DISPOSITION:      return "EXCEPTION_INVALID_DISPOSITION (Invalid Exception Disposition)";
        case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION (Cannot Continue)";
        case EXCEPTION_PRIV_INSTRUCTION:         return "EXCEPTION_PRIV_INSTRUCTION (Privileged Instruction)";
        case EXCEPTION_SINGLE_STEP:              return "EXCEPTION_SINGLE_STEP (Single Step)";
        case EXCEPTION_STACK_OVERFLOW:           return "EXCEPTION_STACK_OVERFLOW (Stack Exhaustion)";
        default:                                 return "UNKNOWN_OR_CUSTOM_EXCEPTION";
    }
}

// Defect #38: manual crash-path appenders (defined below, before the filter).
void AppendCh(char* buf, size_t bufSize, size_t& offset, char c);
void AppendStrC(char* buf, size_t bufSize, size_t& offset, const char* s);
void AppendHexC(char* buf, size_t bufSize, size_t& offset, uint64_t value, int minWidth);

// Low-level, stack-only address resolver (async-signal-safe & loader-lock-free: pure range scan, H-04)
void FormatModuleAndOffset(void* address, char* outBuf, size_t outSize) {
    if (!outBuf || outSize == 0) return;
    outBuf[0] = '\0';
    size_t outOff = 0;
    if (!address) {
        AppendStrC(outBuf, outSize, outOff, "null");
        return;
    }

    const uintptr_t targetAddr = reinterpret_cast<uintptr_t>(address);
    // Defect #37: seqlock-guarded snapshot copy (bounded retries, then fall through).
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t idx = g_activeModuleCacheIdx.load(std::memory_order_acquire) & 1u;
        const uint64_t seqBefore = g_moduleCacheSeq[idx].load(std::memory_order_acquire);
        if ((seqBefore & 1ull) != 0ull) continue; // writer mid-refresh
        const size_t count = g_moduleCacheCount[idx].load(std::memory_order_acquire);
        bool found = false;
        CachedModuleEntry copy{};
        for (size_t i = 0; i < count && i < kMaxCachedModules; ++i) {
            const CachedModuleEntry& mod = g_moduleCache[idx][i];
            if (targetAddr >= mod.base && targetAddr < mod.end) {
                copy = mod;
                found = true;
                break;
            }
        }
        const uint64_t seqAfter = g_moduleCacheSeq[idx].load(std::memory_order_acquire);
        if (seqBefore != seqAfter) continue; // torn snapshot: retry
        if (found) {
            const uintptr_t offset = targetAddr - copy.base;
            AppendStrC(outBuf, outSize, outOff, copy.name);
            AppendStrC(outBuf, outSize, outOff, " + 0x");
            AppendHexC(outBuf, outSize, outOff, static_cast<uint64_t>(offset), 0);
            AppendStrC(outBuf, outSize, outOff, " [Base: 0x");
            AppendHexC(outBuf, outSize, outOff, static_cast<uint64_t>(copy.base), 0);
            AppendStrC(outBuf, outSize, outOff, "]");
            return;
        }
        break; // stable snapshot: genuinely unmapped
    }

    AppendStrC(outBuf, outSize, outOff, "0x");
    AppendHexC(outBuf, outSize, outOff, static_cast<uint64_t>(targetAddr), 0);
    AppendStrC(outBuf, outSize, outOff, " (unmapped)");
}

void WriteMinidump(EXCEPTION_POINTERS* pEx, const wchar_t* dumpPath) {
    // Use preloaded MiniDumpWriteDump pointer cached during CrashHandler::Install()
    // so the unhandled exception filter never acquires the PEB loader lock (Section 4.2).
    PFN_MiniDumpWriteDump pfnDump = g_pfnMiniDumpWriteDump.load(std::memory_order_acquire);
    if (!pfnDump) return;

    {
        HANDLE hFile = CreateFileW(
            dumpPath,
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);

        if (hFile != INVALID_HANDLE_VALUE) {
            // Struct for MiniDumpWriteDump MINIDUMP_EXCEPTION_INFORMATION
            // Packed with 4-byte alignment according to Microsoft dbghelp ABI (pshpack4.h / Item 89)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif
#pragma pack(push, 4)
            struct MinimalMiniDumpExceptionInformation {
                DWORD ThreadId;
                PEXCEPTION_POINTERS ExceptionPointers;
                BOOL ClientPointers;
            } expInfo{};
#pragma pack(pop)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
            static_assert(sizeof(expInfo) == (sizeof(void*) == 8 ? 16 : 12),
                          "MINIDUMP_EXCEPTION_INFORMATION packing ABI drift");

            expInfo.ThreadId = GetCurrentThreadId();
            expInfo.ExceptionPointers = pEx;
            expInfo.ClientPointers = FALSE;

            constexpr DWORD kMiniDumpNormal = 0x00000000;
            constexpr DWORD kMiniDumpWithDataSegs = 0x00000001;
            // Security (minidump over-collection): deliberately NOT
            // MiniDumpWithIndirectlyReferencedMemory (0x40) — it walks every
            // handle/thread-referenced region and dumps effectively arbitrary
            // process memory (keys, tokens, personal data) into a plaintext
            // file in the game directory. Normal + data segments keep the
            // dump useful for crash triage without bulk memory capture.
            pfnDump(
                GetCurrentProcess(),
                GetCurrentProcessId(),
                hFile,
                kMiniDumpNormal | kMiniDumpWithDataSegs,
                &expInfo,
                nullptr,
                nullptr);

            CloseHandle(hFile);
        }
    }
}

// Defect #38: manual bounded appenders for the crash path — no CRT
// formatting (snprintf/vsnprintf may take CRT locks held at fault time).
// Pure stack arithmetic only; every write is bounds-checked.
void AppendCh(char* buf, size_t bufSize, size_t& offset, char c) {
    if (offset < bufSize - 1) {
        buf[offset++] = c;
        buf[offset] = '\0';
    }
}
void AppendStrC(char* buf, size_t bufSize, size_t& offset, const char* s) {
    if (!s) return;
    while (*s) AppendCh(buf, bufSize, offset, *s++);
}
void AppendHexC(char* buf, size_t bufSize, size_t& offset, uint64_t value, int minWidth) {
    char tmp[17];
    int n = 0;
    if (value == 0) tmp[n++] = '0';
    while (value != 0 && n < 16) {
        const unsigned digit = static_cast<unsigned>(value & 0xFull);
        tmp[n++] = static_cast<char>(digit < 10 ? ('0' + digit) : ('a' + digit - 10));
        value >>= 4;
    }
    while (n < minWidth) tmp[n++] = '0';
    while (n > 0) AppendCh(buf, bufSize, offset, tmp[--n]);
}
void AppendDecC(char* buf, size_t bufSize, size_t& offset, uint64_t value) {
    char tmp[21];
    int n = 0;
    if (value == 0) tmp[n++] = '0';
    while (value != 0 && n < 20) {
        tmp[n++] = static_cast<char>('0' + (value % 10));
        value /= 10;
    }
    while (n > 0) AppendCh(buf, bufSize, offset, tmp[--n]);
}
void AppendDecPaddedC(char* buf, size_t bufSize, size_t& offset, uint64_t value, int minWidth) {
    char tmp[21];
    int n = 0;
    if (value == 0) tmp[n++] = '0';
    while (value != 0 && n < 20) {
        tmp[n++] = static_cast<char>('0' + (value % 10));
        value /= 10;
    }
    while (n < minWidth) tmp[n++] = '0';
    while (n > 0) AppendCh(buf, bufSize, offset, tmp[--n]);
}

LONG WINAPI CBRUnhandledExceptionFilter(EXCEPTION_POINTERS* pEx) {
    const long filterDepth = g_filterInFlight.fetch_add(1, std::memory_order_acq_rel);
    if (filterDepth > 0) {
        // Recursive/concurrent re-entry (nested fault inside reporting, or a
        // fastfail during the stack walk): chain out immediately instead of
        // recursing into formatting/minidump a second time.
        LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = g_previousFilter.load(std::memory_order_acquire);
        g_filterInFlight.fetch_sub(1, std::memory_order_acq_rel);
        return prevFilter ? prevFilter(pEx) : EXCEPTION_CONTINUE_SEARCH;
    }
    if (!pEx || !pEx->ExceptionRecord) {
        LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = g_previousFilter.load(std::memory_order_acquire);
        g_filterInFlight.fetch_sub(1, std::memory_order_acq_rel);
        return prevFilter ? prevFilter(pEx) : EXCEPTION_CONTINUE_SEARCH;
    }

#if defined(_MSC_VER)
    __try {
#endif
    const DWORD code = pEx->ExceptionRecord->ExceptionCode;
    void* faultAddress = pEx->ExceptionRecord->ExceptionAddress;

    // Pre-allocated stack buffer: completely async-signal-safe, 0 heap allocations
    char reportBuf[8192];
    size_t offset = 0;
    reportBuf[0] = '\0';

    AppendStrC(reportBuf, sizeof(reportBuf), offset,
        "\n=================================================================\n"
        " [FATAL] UNHANDLED EXCEPTION / GAME CRASH DETECTED\n"
        "=================================================================\n");

    char faultModBuf[256] = { 0 };
    FormatModuleAndOffset(faultAddress, faultModBuf, sizeof(faultModBuf));

    AppendStrC(reportBuf, sizeof(reportBuf), offset, "Exception Code:    0x");
    AppendHexC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(code), 8);
    AppendStrC(reportBuf, sizeof(reportBuf), offset, " (");
    AppendStrC(reportBuf, sizeof(reportBuf), offset, GetExceptionCodeString(code));
    AppendStrC(reportBuf, sizeof(reportBuf), offset, ")\nFault Address:     0x");
    AppendHexC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(faultAddress)), 0);
    AppendStrC(reportBuf, sizeof(reportBuf), offset, " in ");
    AppendStrC(reportBuf, sizeof(reportBuf), offset, faultModBuf);
    AppendStrC(reportBuf, sizeof(reportBuf), offset, "\n");

    // Access violation details: Read, Write, or Execute
    if (code == EXCEPTION_ACCESS_VIOLATION && pEx->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR accessType = pEx->ExceptionRecord->ExceptionInformation[0];
        const ULONG_PTR targetAddr = pEx->ExceptionRecord->ExceptionInformation[1];
        const char* typeStr = "access";
        if (accessType == 0) typeStr = "read from";
        else if (accessType == 1) typeStr = "write to";
        else if (accessType == 8) typeStr = "execute at";

        AppendStrC(reportBuf, sizeof(reportBuf), offset, "Violation Details: The thread attempted to ");
        AppendStrC(reportBuf, sizeof(reportBuf), offset, typeStr);
        AppendStrC(reportBuf, sizeof(reportBuf), offset, " invalid virtual address 0x");
        AppendHexC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(targetAddr), 0);
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "\n");
    }

#if defined(_M_X64) || defined(__x86_64__)
    if (pEx->ContextRecord) {
        const auto& ctx = *pEx->ContextRecord;
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "\nCPU Register Dump (x64):\n");
        {
            const char* labels[15] = { "RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP",
                                       "RIP", "R8", "R9", "R10", "R11", "R12", "R13" };
            const uint64_t values[15] = { ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi,
                                          ctx.Rbp, ctx.Rsp, ctx.Rip, ctx.R8, ctx.R9, ctx.R10,
                                          ctx.R11, ctx.R12, ctx.R13 };
            for (int ri = 0; ri < 15; ++ri) {
                AppendStrC(reportBuf, sizeof(reportBuf), offset, "  ");
                AppendStrC(reportBuf, sizeof(reportBuf), offset, labels[ri]);
                AppendStrC(reportBuf, sizeof(reportBuf), offset, ": 0x");
                AppendHexC(reportBuf, sizeof(reportBuf), offset, values[ri], 16);
                if ((ri % 3) == 2) AppendCh(reportBuf, sizeof(reportBuf), offset, '\n');
                else AppendStrC(reportBuf, sizeof(reportBuf), offset, "  ");
            }
            AppendStrC(reportBuf, sizeof(reportBuf), offset, "  R14: 0x");
            AppendHexC(reportBuf, sizeof(reportBuf), offset, ctx.R14, 16);
            AppendStrC(reportBuf, sizeof(reportBuf), offset, "  R15: 0x");
            AppendHexC(reportBuf, sizeof(reportBuf), offset, ctx.R15, 16);
            AppendStrC(reportBuf, sizeof(reportBuf), offset, "  EFL: 0x");
            AppendHexC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(ctx.EFlags), 8);
            AppendCh(reportBuf, sizeof(reportBuf), offset, '\n');
        }
    }
#endif

    // Call stack backtrace (return addresses)
    AppendStrC(reportBuf, sizeof(reportBuf), offset, "\nCall Stack Backtrace (Return Addresses):\n");
    void* stackFrames[32] = { 0 };
    // Defect #38: on a stack-overflow fault the stack is nearly exhausted;
    // walking it again can re-fault. Skip the backtrace for
    // STATUS_STACK_OVERFLOW (0xC00000FD) and keep header/registers only.
    const bool stackOverflowFault = (code == 0xC00000FDu);
    USHORT captured = stackOverflowFault ? 0 : CaptureStackBackTrace(0, 32, stackFrames, nullptr);
    for (USHORT i = 0; i < captured; ++i) {
        char frameModBuf[256] = { 0 };
        FormatModuleAndOffset(stackFrames[i], frameModBuf, sizeof(frameModBuf));
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "  [");
        AppendDecPaddedC(reportBuf, sizeof(reportBuf), offset, i, 2);
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "] ");
        AppendStrC(reportBuf, sizeof(reportBuf), offset, frameModBuf);
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "\n");
    }

    // Memory status
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "\nSystem Memory at Crash:\n  Memory Load:     ");
        AppendDecC(reportBuf, sizeof(reportBuf), offset, mem.dwMemoryLoad);
        AppendStrC(reportBuf, sizeof(reportBuf), offset, "%\n  Available RAM:   ");
        AppendDecC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(mem.ullAvailPhys / (1024 * 1024)));
        AppendStrC(reportBuf, sizeof(reportBuf), offset, " MB / ");
        AppendDecC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(mem.ullTotalPhys / (1024 * 1024)));
        AppendStrC(reportBuf, sizeof(reportBuf), offset, " MB\n  Available Page:  ");
        AppendDecC(reportBuf, sizeof(reportBuf), offset, static_cast<uint64_t>(mem.ullAvailPageFile / (1024 * 1024)));
        AppendStrC(reportBuf, sizeof(reportBuf), offset, " MB\n");
    }

    AppendStrC(reportBuf, sizeof(reportBuf), offset, "=================================================================\n");

    // 1. Output to dedicated cbr_crash.log via pre-opened handle (or fallback direct handle)
    {
        // Defect #36: load atomically; uninstall detaches (INVALID) before closing.
        HANDLE crashLog = g_hCrashLogFile.load(std::memory_order_acquire);
        if (crashLog != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(crashLog, reportBuf, static_cast<DWORD>(offset), &written, nullptr);
            FlushFileBuffers(crashLog);
        }
    }

    // 2. Output to cbr.log via pre-opened handle without touching Logger mutex or heap
    if (g_hMainLogFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(g_hMainLogFile, reportBuf, static_cast<DWORD>(offset), &written, nullptr);
        FlushFileBuffers(g_hMainLogFile);
    }

    // 3. Write minidump (.dmp) for Visual Studio / WinDbg debugging
    // Skip minidump if ExceptionCode indicates heap corruption (0xC0000374 / STATUS_HEAP_CORRUPTION)
    // because MiniDumpWriteDump allocates and can recurse or deadlock on corrupted heaps (Section 4.1).
    constexpr DWORD kStatusHeapCorruption = 0xC0000374;
    if (code != kStatusHeapCorruption && g_dumpPathW[0] != L'\0') {
        WriteMinidump(pEx, g_dumpPathW);
    }
#if defined(_MSC_VER)
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        // Emergency fallback: secondary fault occurred inside crash reporting; avoid recursion
    }
#endif

    LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = g_previousFilter.load(std::memory_order_acquire);
    g_filterInFlight.fetch_sub(1, std::memory_order_acq_rel);
    if (prevFilter) {
        return prevFilter(pEx);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

CrashHandler& CrashHandler::Get() {
    static CrashHandler instance;
    return instance;
}

void CrashHandler::Install(const std::filesystem::path& logDirectory) {
    if (m_installed.exchange(true, std::memory_order_acq_rel)) return;
    m_logDirectory = logDirectory;
    g_crashLogDirectory = logDirectory;

    // Pre-open handles to cbr_crash.log and cbr.log for zero-allocation, deadlock-free crash writing.
    // Security: never follow a symlink at these paths (mirror of the Logger
    // symlink refusal) — a planted link would redirect crash writes (and the
    // dump probe below) into an arbitrary file.
    std::error_code fsEc;
    const std::filesystem::path crashLog = logDirectory / "cbr_crash.log";
    if (std::filesystem::is_symlink(crashLog, fsEc)) {
        CBR_LOG_WARN("CrashHandler: refusing to pre-open symlinked crash log '%s'.", PathToLogString(crashLog).c_str());
        g_hCrashLogFile.store(INVALID_HANDLE_VALUE, std::memory_order_release);
    } else {
        g_hCrashLogFile.store(CreateFileW(crashLog.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr), std::memory_order_release);
        if (g_hCrashLogFile.load(std::memory_order_acquire) == INVALID_HANDLE_VALUE) {
            CBR_LOG_WARN("CrashHandler: could not pre-open cbr_crash.log in %s (err=%lu).",
                         PathToLogString(logDirectory).c_str(), GetLastError());
        }
    }

    const std::filesystem::path mainLog = logDirectory / "cbr.log";
    if (std::filesystem::is_symlink(mainLog, fsEc)) {
        CBR_LOG_WARN("CrashHandler: refusing to pre-open symlinked main log mirror '%s'.", PathToLogString(mainLog).c_str());
        g_hMainLogFile = INVALID_HANDLE_VALUE;
    } else {
        g_hMainLogFile = CreateFileW(mainLog.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_hMainLogFile == INVALID_HANDLE_VALUE) {
            CBR_LOG_WARN("CrashHandler: could not pre-open cbr.log mirror handle (err=%lu).", GetLastError());
        }
    }

    std::filesystem::path dumpPath = logDirectory / "cbr_crash.dmp";
    const std::filesystem::path probePath = logDirectory / ".cbr_dump_probe";
    HANDLE hProbe = INVALID_HANDLE_VALUE;
    if (std::filesystem::is_symlink(probePath, fsEc) || std::filesystem::is_symlink(dumpPath, fsEc)) {
        CBR_LOG_WARN("CrashHandler: symlinked dump/probe path in log directory; falling back to temp dir for minidumps.");
    } else {
        hProbe = CreateFileW(probePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    }
    if (hProbe == INVALID_HANDLE_VALUE) {
        wchar_t tempDirW[MAX_PATH]{};
        const DWORD tempLen = GetTempPathW(MAX_PATH, tempDirW);
        if (tempLen > 0 && tempLen < MAX_PATH) {
            dumpPath = std::filesystem::path(tempDirW) / "cbr_crash.dmp";
            CBR_LOG_WARN("CrashHandler: log directory not writable for minidumps (err=%lu); falling back to %s.",
                         GetLastError(), PathToLogString(dumpPath).c_str());
        }
    } else {
        CloseHandle(hProbe);
    }

    const auto& nativeDump = dumpPath.native();
    const size_t copyLen = (std::min)(nativeDump.size(), kMaxCrashDumpPathLength - 1);
    std::copy_n(nativeDump.c_str(), copyLen, g_dumpPathW);
    g_dumpPathW[copyLen] = L'\0';

    // Preload dbghelp.dll and cache MiniDumpWriteDump once during Install() so exception
    // handling never acquires the PEB loader lock inside CBRUnhandledExceptionFilter (Section 4.2).
    if (!g_hDbgHelp) {
        g_hDbgHelp = LoadLibraryExA("dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (g_hDbgHelp && !g_pfnMiniDumpWriteDump.load(std::memory_order_acquire)) {
        g_pfnMiniDumpWriteDump.store(reinterpret_cast<PFN_MiniDumpWriteDump>(
            reinterpret_cast<void*>(GetProcAddress(g_hDbgHelp, "MiniDumpWriteDump"))), std::memory_order_release);
    }

    PopulateModuleCacheSafe();

    g_previousFilter.store(SetUnhandledExceptionFilter(CBRUnhandledExceptionFilter), std::memory_order_release);
    CBR_LOG_INFO("CrashHandler installed. Unhandled exceptions & crash telemetry will be logged to cbr_crash.log.");
}

void CrashHandler::RefreshModuleCache() {
    PopulateModuleCacheSafe();
}

void CrashHandler::Uninstall() {
    if (!m_installed.exchange(false, std::memory_order_acq_rel)) return;
    // Defect #35: only restore the previous filter if OUR filter is still the
    // active one; if another handler was installed after us, leave it alone
    // (restoring ours would silently unlink their handler).
    {
        // Portable chain check (GetUnhandledExceptionFilter is not declared
        // by all MinGW header configurations): reinstalling our own filter
        // returns the previously active one, telling us whether we are still
        // current without a window where another handler is unlinked.
        LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = g_previousFilter.exchange(nullptr, std::memory_order_acq_rel);
        LPTOP_LEVEL_EXCEPTION_FILTER before = SetUnhandledExceptionFilter(&CBRUnhandledExceptionFilter);
        if (before == &CBRUnhandledExceptionFilter) {
            SetUnhandledExceptionFilter(prevFilter); // we were current: restore predecessor
        } else {
            // Another handler was installed after us: put THEIRS back.
            SetUnhandledExceptionFilter(before ? before : prevFilter);
            CBR_LOG_WARN("CrashHandler: another exception filter was installed after CBR; leaving it active.");
        }
    }
    // P0-6: drain any in-flight crash report before releasing state it uses
    // (module cache, dbghelp, log handles). Bounded wait; on timeout the
    // library/handles are intentionally leaked rather than freed under a
    // live filter invocation.
    bool filterDrained = false;
    for (int spin = 0; spin < 2000; ++spin) {
        if (g_filterInFlight.load(std::memory_order_acquire) == 0u) { filterDrained = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!filterDrained) {
        CBR_LOG_WARN("CrashHandler uninstall: crash filter still in flight (count=%u); leaving dbghelp/handles intact.",
                     g_filterInFlight.load(std::memory_order_acquire));
    }

    // Defect #36: atomically detach the crash-log handle before closing it so
    // a racing crash filter drops its write instead of using a closed handle.
    g_hCrashLogFile.store(INVALID_HANDLE_VALUE, std::memory_order_release);
    g_pfnMiniDumpWriteDump.store(nullptr, std::memory_order_release);

    if (filterDrained) {
        std::lock_guard<std::mutex> lock(g_moduleCacheMutex);
        g_moduleCacheCount[0].store(0, std::memory_order_release);
        g_moduleCacheCount[1].store(0, std::memory_order_release);
    }

    if (filterDrained && g_hDbgHelp) {
        FreeLibrary(g_hDbgHelp);
        g_hDbgHelp = nullptr;
    }

    if (filterDrained) {
        HANDLE crashLog = g_hCrashLogFile.exchange(INVALID_HANDLE_VALUE, std::memory_order_acq_rel);
        if (crashLog != INVALID_HANDLE_VALUE) {
            CloseHandle(crashLog);
        }
        if (g_hMainLogFile != INVALID_HANDLE_VALUE) {
            CloseHandle(g_hMainLogFile);
            g_hMainLogFile = INVALID_HANDLE_VALUE;
        }
    }
    g_dumpPathW[0] = L'\0';

    CBR_LOG_INFO("CrashHandler uninstalled.");
}

void CrashHandler::LogSystemTelemetry() {
    char exePath[MAX_PATH] = { 0 };
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);

    const DWORD pid = GetCurrentProcessId();

    CBR_LOG_INFO("--- Environment & System Telemetry ---");
    CBR_LOG_INFO("Host Process:        %s (PID: %lu)", exePath, pid);

    SYSTEM_INFO sysInfo{};
    GetNativeSystemInfo(&sysInfo);
    CBR_LOG_INFO("CPU Architecture:    %s (%u logical processor cores)",
        sysInfo.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64 (AMD64)" : "x86/Other",
        sysInfo.dwNumberOfProcessors);

    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        CBR_LOG_INFO("Physical Memory:     %llu MB Total, %llu MB Free (%u%% in use)",
            static_cast<unsigned long long>(mem.ullTotalPhys / (1024 * 1024)),
            static_cast<unsigned long long>(mem.ullAvailPhys / (1024 * 1024)),
            mem.dwMemoryLoad);
    }

    // Detect graphic runtimes & relevant hooks
    HMODULE hVk    = GetModuleHandleA("vulkan-1.dll");
    HMODULE hD3D12 = GetModuleHandleA("d3d12.dll");
    HMODULE hDXGI  = GetModuleHandleA("dxgi.dll");
    HMODULE hNvApi = GetModuleHandleA("nvapi64.dll");
    HMODULE hAmdAgs= GetModuleHandleA("amd_ags_x64.dll");
    HMODULE hAsi   = GetModuleHandleA("dinput8.dll");
    HMODULE hScript= GetModuleHandleA("ScriptHookRDR2.dll");

    CBR_LOG_INFO("Vulkan Runtime:      %s", hVk ? "Loaded (vulkan-1.dll present)" : "Not Loaded");
    CBR_LOG_INFO("DirectX 12 Runtime:  %s", hD3D12 ? "Loaded (d3d12.dll present)" : "Not Loaded");
    CBR_LOG_INFO("DXGI Runtime:        %s", hDXGI ? "Loaded (dxgi.dll present)" : "Not Loaded");
    CBR_LOG_INFO("NVIDIA API:          %s", hNvApi ? "Loaded (nvapi64.dll)" : "Not Present");
    CBR_LOG_INFO("AMD AGS:             %s", hAmdAgs ? "Loaded (amd_ags_x64.dll)" : "Not Present");
    CBR_LOG_INFO("ASI Loader:          %s", hAsi ? "Detected (dinput8.dll)" : "Not Detected");
    CBR_LOG_INFO("ScriptHook:          %s", hScript ? "Detected (ScriptHookRDR2.dll)" : "Not Detected");
    CBR_LOG_INFO("--------------------------------------");
    Logger::Get().Flush();
}

} // namespace cbr

#else

// Non-Windows stub for portable builds & tests
namespace cbr {

CrashHandler& CrashHandler::Get() {
    static CrashHandler instance;
    return instance;
}

void CrashHandler::Install(const std::filesystem::path& logDirectory) {
    m_logDirectory = logDirectory;
    m_installed = true;
}

void CrashHandler::RefreshModuleCache() {
}

void CrashHandler::Uninstall() {
    m_installed = false;
}

void CrashHandler::LogSystemTelemetry() {
    CBR_LOG_INFO("CrashHandler: portable non-Windows build telemetry.");
}

} // namespace cbr

#endif
