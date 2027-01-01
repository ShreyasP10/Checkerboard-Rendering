#include "cbr/config.h"
#include "cbr/depth_convention.h"
#include "cbr/logger.h"
#include <fstream>
#include <iomanip>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <charconv>
#include <cctype>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace cbr {

namespace {

std::string Trim(const std::string& str) {
    auto first = str.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    auto last = str.find_last_not_of(" \t\r\n");
    return str.substr(first, (last - first + 1));
}

// Strip inline comments starting with ';' or '#' unless escaped or inside quotes
std::string StripComment(const std::string& str) {
    std::string result;
    result.reserve(str.size());
    bool inQuotes = false;
    char quoteChar = '\0';
    for (size_t i = 0; i < str.size(); ++i) {
        char c = str[i];
        if (c == '\\' && i + 1 < str.size() &&
            (str[i + 1] == ';' || str[i + 1] == '#' || str[i + 1] == '"' || str[i + 1] == '\'')) {
            result += str[++i];
            continue;
        }
        if ((c == '"' || c == '\'') && !inQuotes) {
            inQuotes = true;
            quoteChar = c;
            result += c;
            continue;
        } else if (inQuotes && c == quoteChar) {
            inQuotes = false;
            quoteChar = '\0';
            result += c;
            continue;
        }
        if (!inQuotes && (c == ';' || c == '#')) {
            break;
        }
        result += c;
    }
    std::string trimmed = Trim(result);
    if (trimmed.size() >= 2 && ((trimmed.front() == '"' && trimmed.back() == '"') ||
                                (trimmed.front() == '\'' && trimmed.back() == '\''))) {
        return trimmed.substr(1, trimmed.size() - 2);
    }
    return result;
}

bool ParseBool(const std::string& val, bool defaultVal) {
    std::string s = val;
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
    if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    CBR_LOG_WARN("Invalid boolean value '%s'; keeping previous.", val.c_str());
    return defaultVal;
}

uint32_t ParseUInt(const std::string& val, uint32_t defaultVal, uint32_t minVal, uint32_t maxVal, bool* outClamped = nullptr) {
    if (outClamped) *outClamped = false;
    if (val.empty()) return defaultVal;
    try {
        // Reject leading '-' (avoid unsigned wrap-around) and trailing text ("4k" -> rejected)
        if (val.front() == '-') return defaultVal;
        size_t idx = 0;
        // Use unsigned long long (64-bit on both Windows LLP64 and Linux LP64) to prevent platform divergence
        unsigned long long result = std::stoull(val, &idx);
        if (idx == 0 || idx != val.size()) return defaultVal;
        if (result > static_cast<unsigned long long>(UINT32_MAX)) {
            result = UINT32_MAX;
            if (outClamped) *outClamped = true;
        }
        if (result < minVal) {
            result = minVal;
            if (outClamped) *outClamped = true;
        }
        if (result > maxVal) {
            result = maxVal;
            if (outClamped) *outClamped = true;
        }
        return static_cast<uint32_t>(result);
    } catch (...) {
        return defaultVal;
    }
}

uint64_t ParseUInt64(const std::string& val, uint64_t defaultVal) {
    if (val.empty()) return defaultVal;
    try {
        if (val.front() == '-') return defaultVal;
        size_t idx = 0;
        int base = (val.size() > 2 && (val[1] == 'x' || val[1] == 'X')) ? 16 : 10;
        unsigned long long result = std::stoull(val, &idx, base);
        if (idx == 0 || idx != val.size()) return defaultVal;
        return static_cast<uint64_t>(result);
    } catch (...) {
        return defaultVal;
    }
}

float ParseFloat(const std::string& val, float defaultVal, float minVal, float maxVal, bool* outClamped = nullptr) {
    if (outClamped) *outClamped = false;
    if (val.empty()) return defaultVal;
    float result = defaultVal;
    // Locale-independent float parsing (Item 71)
    auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), result);
    if (ec == std::errc() && ptr == val.data() + val.size()) {
        if (std::isnan(result) || std::isinf(result)) return defaultVal;
        if (result < minVal) {
            result = minVal;
            if (outClamped) *outClamped = true;
        }
        if (result > maxVal) {
            result = maxVal;
            if (outClamped) *outClamped = true;
        }
        return result;
    }
    try {
        size_t idx = 0;
        result = std::stof(val, &idx);
        if (idx == 0 || idx != val.size() || std::isnan(result) || std::isinf(result)) return defaultVal;
        if (result < minVal) {
            result = minVal;
            if (outClamped) *outClamped = true;
        }
        if (result > maxVal) {
            result = maxVal;
            if (outClamped) *outClamped = true;
        }
        return result;
    } catch (...) {
        return defaultVal;
    }
}

std::string ToUpper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool TryParseIntStrict(const std::string& val, int& out) {
    if (val.empty()) return false;
    try {
        size_t pos = 0;
        int v = std::stoi(val, &pos);
        if (pos != val.size()) return false; // reject trailing garbage ("1xyz")
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

std::string SanitizeLogLevel(const std::string& val, const std::string& fallback) {
    std::string v = Trim(val);
    if (v.size() > 16) v.resize(16);
    // Strip CR/LF to prevent log injection via Save().
    v.erase(std::remove(v.begin(), v.end(), '\n'), v.end());
    v.erase(std::remove(v.begin(), v.end(), '\r'), v.end());
    std::string u = ToUpper(v);
    if (u == "DEBUG" || u == "INFO" || u == "WARN" || u == "WARNING" || u == "ERROR") return v;
    return fallback;
}

} // namespace

ConfigManager& ConfigManager::Get() {
    static ConfigManager instance;
    return instance;
}

bool ConfigManager::Load(const std::filesystem::path& configPath) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_configPath = configPath; // remembered for Save()
    }
    // Stat first: reject absurd files before reading (DoS guard). Do not hold
    // m_mutex during I/O or logging (lock-order: config -> logger would deadlock
    // if a log callback ever touched config; Modify() callbacks have same rule).
    {
        std::error_code ec;
        const auto sz = std::filesystem::file_size(configPath, ec);
        if (!ec && sz > kMaxConfigFileBytes) {
            CBR_LOG_ERROR("Config file %s too large (%llu bytes, cap %zu); using defaults.",
                PathToLogString(configPath.filename()).c_str(),
                static_cast<unsigned long long>(sz), kMaxConfigFileBytes);
            return false;
        }
    }
    std::ifstream file(configPath);
    if (!file.is_open()) {
        CBR_LOG_WARN("Configuration file %s not found. Using default settings.",
            PathToLogString(configPath.filename()).c_str());
        return false;
    }

    CBRConfig parsed = GetConfig(); // start from current settings
    std::vector<std::string> warnings;
    auto parseClampedUInt = [&](const std::string& k, const std::string& v, uint32_t defVal, uint32_t minVal, uint32_t maxVal) -> uint32_t {
        unsigned long long probe = 0;
        const auto fc = std::from_chars(v.data(), v.data() + v.size(), probe);
        if (fc.ec != std::errc() || fc.ptr != v.data() + v.size()) {
            warnings.emplace_back("Invalid numeric value for " + k + " '" + v + "'; keeping previous.");
            return defVal;
        }
        bool clamped = false;
        const uint32_t res = ParseUInt(v, defVal, minVal, maxVal, &clamped);
        if (clamped) {
            warnings.emplace_back("Clamped " + k + " '" + v + "' to range [" + std::to_string(minVal) + ", " + std::to_string(maxVal) + "].");
        }
        return res;
    };
    auto parseClampedFloat = [&](const std::string& k, const std::string& v, float defVal, float minVal, float maxVal) -> float {
        double probe = 0.0;
        const auto fc = std::from_chars(v.data(), v.data() + v.size(), probe);
        if (fc.ec != std::errc() || fc.ptr != v.data() + v.size()) {
            warnings.emplace_back("Invalid numeric value for " + k + " '" + v + "'; keeping previous.");
            return defVal;
        }
        bool clamped = false;
        const float res = ParseFloat(v, defVal, minVal, maxVal, &clamped);
        if (clamped) {
            warnings.emplace_back("Clamped " + k + " '" + v + "' to valid range.");
        }
        return res;
    };
    std::string line;
    std::string currentSection;
    size_t lineCount = 0;

    // Defect #49: bounded line reader (never allocates more than the cap,
    // even for a newline-less oversized line; file-size pre-check is TOCTOU).
    auto readBoundedLine = [&]() -> bool {
        line.clear();
        char ch = '\0';
        bool any = false;
        while (file.get(ch)) {
            any = true;
            if (ch == '\n') break;
            if (line.size() <= kMaxConfigLineChars) line.push_back(ch);
        }
        return any;
    };
    while (readBoundedLine()) {
        if (++lineCount > kMaxConfigLines) {
            warnings.emplace_back("cbr.ini truncated: too many lines");
            break;
        }
        if (line.size() > kMaxConfigLineChars) {
            warnings.emplace_back("oversized line ignored");
            continue;
        }
        std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            continue;
        }

        if (trimmed.front() == '[' && trimmed.back() == ']') {
            currentSection = ToUpper(Trim(trimmed.substr(1, trimmed.size() - 2)));
            if (currentSection != "GENERAL" && currentSection != "RECONSTRUCTION" &&
                currentSection != "JITTER" && currentSection != "DEBUG") {
                warnings.emplace_back("Unknown section '[" + currentSection + "]'; keys still parsed.");
            }
            continue;
        }

        auto eqPos = trimmed.find('=');
        if (eqPos != std::string::npos) {
            std::string key = Trim(trimmed.substr(0, eqPos));
            std::string val = Trim(StripComment(trimmed.substr(eqPos + 1)));

            if (key == "Enabled") {
                parsed.enabled = ParseBool(val, parsed.enabled);
            } else if (key == "TargetWidth") {
                parsed.targetWidth = MakeEvenUp(parseClampedUInt(key, val, parsed.targetWidth, kMinTargetWidth, kMaxTargetWidth));
            } else if (key == "TargetHeight") {
                parsed.targetHeight = MakeEvenUp(parseClampedUInt(key, val, parsed.targetHeight, kMinTargetHeight, kMaxTargetHeight));
            } else if (key == "PreferredApi") {
                std::string apiUpper = ToUpper(val);
                if (apiUpper == "VULKAN") parsed.preferredApi = GraphicsApi::Vulkan;
                else if (apiUpper == "D3D12") parsed.preferredApi = GraphicsApi::D3D12;
                else if (apiUpper == "AUTO")  parsed.preferredApi = GraphicsApi::Auto;
                else warnings.emplace_back("Unknown PreferredApi '" + val + "'; keeping previous.");
            } else if (key == "MsaaSamples") {
                int samples = 0;
                if (TryParseIntStrict(val, samples) && (samples == 1 || samples == 2)) {
                    parsed.msaaSamples = static_cast<uint32_t>(samples);
                } else {
                    warnings.emplace_back("Invalid MsaaSamples '" + val + "' (must be 1 or 2); keeping previous.");
                }
            } else if (key == "MipLodBias") {
                parsed.mipLodBias = parseClampedFloat(key, val, parsed.mipLodBias, -4.0f, 4.0f);
            } else if (key == "DepthTolerance") {
                parsed.depthTolerance = parseClampedFloat(key, val, parsed.depthTolerance, 0.00001f, 1.0f);
            } else if (key == "EnableColorClamping") {
                parsed.enableColorClamping = ParseBool(val, parsed.enableColorClamping);
            } else if (key == "ColorSpace") {
                const std::string cs = ToUpper(val);
                if (cs == "RGB") {
                    parsed.colorSpace = ColorSpace::RGB;
                } else if (cs == "ICTCP" || cs == "HDR" || cs == "BT2020") {
                    parsed.colorSpace = ColorSpace::ICtCp;
                } else if (cs == "YCOCG") {
                    parsed.colorSpace = ColorSpace::YCoCg;
                } else {
                    // Defect #50: warn + keep previous (was a silent YCoCg reset on typos).
                    warnings.emplace_back("Unknown ColorSpace '" + val + "'; keeping previous.");
                }
            } else if (key == "HistoryWeight") {
                parsed.historyWeight = parseClampedFloat(key, val, parsed.historyWeight, 0.0f, 1.0f);
            } else if (key == "EnableSpatialFallback") {
                parsed.enableSpatialFallback = ParseBool(val, parsed.enableSpatialFallback);
            } else if (key == "EnableMotionDilation") {
                parsed.enableMotionDilation = ParseBool(val, parsed.enableMotionDilation);
            } else if (key == "DepthConvention") {
                std::string dc = ToUpper(val);
                if (dc == "STANDARD") parsed.depthConvention = DepthConvention::Standard;
                else if (dc == "REVERSED") parsed.depthConvention = DepthConvention::Reversed;
                else warnings.emplace_back("Unknown DepthConvention '" + val + "'; keeping previous.");
            } else if (key == "DepthNear") {
                parsed.depthNear = parseClampedFloat(key, val, parsed.depthNear, 0.001f, 100.0f);
            } else if (key == "DepthFar") {
                parsed.depthFar = parseClampedFloat(key, val, parsed.depthFar, 0.0f, 1000000.0f);
            } else if (key == "SharpeningStrength") {
                parsed.sharpeningStrength = parseClampedFloat(key, val, parsed.sharpeningStrength, 0.0f, 1.0f);
            } else if (key == "VelocityScaleX") {
                parsed.velocityScaleX = parseClampedFloat(key, val, parsed.velocityScaleX, -4.0f, 4.0f);
            } else if (key == "VelocityScaleY") {
                parsed.velocityScaleY = parseClampedFloat(key, val, parsed.velocityScaleY, -4.0f, 4.0f);
            } else if (key == "EnableCameraMotionFallback") {
                parsed.enableCameraMotionFallback = ParseBool(val, parsed.enableCameraMotionFallback);
            } else if (key == "InterceptFsr2") {
                parsed.interceptFsr2 = ParseBool(val, parsed.interceptFsr2);
            } else if (key == "SkipStage2Guide") {
                parsed.skipStage2Guide = ParseBool(val, parsed.skipStage2Guide);
            } else if (key == "Temporal1xNoLds") {
                parsed.temporal1xNoLds = ParseBool(val, parsed.temporal1xNoLds);
            } else if (key == "JitterPattern") {
                if (ToUpper(val) == "HALTON") {
                    warnings.emplace_back("JitterPattern=Halton is not implemented yet; using Checkerboard.");
                } else if (ToUpper(val) != "CHECKERBOARD") {
                    // Defect #50: unknown patterns warn instead of silently mapping.
                    warnings.emplace_back("Unknown JitterPattern '" + val + "'; using Checkerboard.");
                }
                parsed.jitterPattern = JitterPattern::Checkerboard;
            } else if (key == "JitterScale") {
                parsed.jitterScale = parseClampedFloat(key, val, parsed.jitterScale, 0.1f, 4.0f);
                if (parsed.jitterScale != 1.0f) {
                    warnings.emplace_back("JitterScale != 1.0 is ignored for 2x MSAA checkerboard geometry.");
                }
            } else if (key == "JitterDirection") {
                int d = 0;
                if (TryParseIntStrict(val, d) && (d == 1 || d == -1)) {
                    parsed.jitterDirection = d;
                } else {
                    warnings.emplace_back("Invalid JitterDirection '" + val + "'; keeping previous.");
                }
            } else if (key == "ProjectionJitterSign") {
                int s = 0;
                if (TryParseIntStrict(val, s) && (s == 1 || s == -1)) {
                    parsed.projectionJitterSign = s;
                } else {
                    warnings.emplace_back("Invalid ProjectionJitterSign '" + val + "'; keeping previous.");
                }
            } else if (key == "JitterCompensation") {
                parsed.jitterCompensation = parseClampedFloat(key, val, parsed.jitterCompensation, -1.0f, 1.0f);
            } else if (key == "CameraMatrixVerified") {
                parsed.cameraMatrixVerified = ParseBool(val, parsed.cameraMatrixVerified);
            } else if (key == "EnableProjectionJitterWrite") {
                parsed.enableProjectionJitterWrite = ParseBool(val, parsed.enableProjectionJitterWrite);
            } else if (key == "ForcedSceneRenderPassHandle") {
                parsed.forcedSceneRenderPassHandle = ParseUInt64(val, parsed.forcedSceneRenderPassHandle);
            } else if (key == "ScopeSampleRateShading") {
                parsed.scopeSampleRateShading = ParseBool(val, parsed.scopeSampleRateShading);
            } else if (key == "ShiftOnlyGeometryPasses") {
                parsed.shiftOnlyGeometryPasses = ParseBool(val, parsed.shiftOnlyGeometryPasses);
            } else if (key == "SamplingStrategy") {
                const std::string s = ToUpper(Trim(val));
                if (s == "STRATEGYA" || s == "VIEWPORTSHIFT" || s == "STRATEGY_A") {
                    parsed.samplingStrategy = SamplingStrategy::StrategyA;
                } else if (s == "STRATEGYB" || s == "PROGRAMMABLESAMPLELOCATIONS" || s == "STRATEGY_B" || s == "SAMPLELOCATIONS") {
                    parsed.samplingStrategy = SamplingStrategy::StrategyB;
                } else {
                    warnings.emplace_back("Invalid SamplingStrategy '" + val + "'; keeping previous.");
                }
            } else if (key == "DebugView") {
                parsed.debugView = parseClampedUInt(key, val, parsed.debugView, 0, 7);
            } else if (key == "ShowOverlay") {
                parsed.showOverlay = ParseBool(val, parsed.showOverlay);
            } else if (key == "LogToFile") {
                parsed.logToFile = ParseBool(val, parsed.logToFile);
            } else if (key == "LogLevel") {
                const std::string trimmedVal = Trim(val);
                const std::string clean = SanitizeLogLevel(trimmedVal, parsed.logLevel);
                if (clean != trimmedVal) warnings.emplace_back("Invalid LogLevel sanitized.");
                parsed.logLevel = clean;
            } else {
                warnings.emplace_back("Unknown key '" + key + "' in [" + currentSection + "]; ignored.");
            }
        }
    }

    {
        // P2: cap total target area (128 MP) so single-dimension maxima
        // (e.g. 16384x16384) cannot force multi-GB allocations.
        constexpr uint64_t kMaxTargetArea = 128ull * 1024ull * 1024ull;
        const uint64_t area = static_cast<uint64_t>(parsed.targetWidth) * parsed.targetHeight;
        if (area > kMaxTargetArea && parsed.targetWidth > 0u) {
            const uint32_t cappedH = static_cast<uint32_t>(kMaxTargetArea / parsed.targetWidth);
            warnings.emplace_back("Target area " + std::to_string(area) + " exceeds cap; height clamped to " + std::to_string(cappedH) + ".");
            parsed.targetHeight = MakeEvenUp(parsed.targetHeight > cappedH ? cappedH : parsed.targetHeight);
            if (parsed.targetHeight < kMinTargetHeight) parsed.targetHeight = kMinTargetHeight;
        }
    }
    UpdateConfig(parsed);
    for (const auto& w : warnings) CBR_LOG_WARN("%s", w.c_str());

    const CBRConfig applied = GetConfig();
    CBR_LOG_INFO("Configuration loaded from %s (Target: %ux%u, API: %s, CBR Enabled: %s)",
        PathToLogString(configPath.filename()).c_str(),
        applied.targetWidth,
        applied.targetHeight,
        applied.preferredApi == GraphicsApi::Vulkan ? "Vulkan"
            : applied.preferredApi == GraphicsApi::D3D12 ? "D3D12" : "Auto",
        applied.enabled ? "true" : "false");

    return true;
}

bool ConfigManager::Save() {
    std::filesystem::path p;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        p = m_configPath;
    }
    if (p.empty()) return false;
    return Save(p);
}

bool ConfigManager::Save(const std::filesystem::path& configPath) {
    const CBRConfig snapshot = GetConfig(); // copy under lock; do I/O outside
    // Defect #51: write to a temp file and rename, so a crash mid-save can
    // never truncate/corrupt the live config.
    std::filesystem::path tmpPath = configPath;
    tmpPath += ".tmp";
    std::ofstream file(tmpPath);
    if (!file.is_open()) {
        CBR_LOG_ERROR("Failed to open %s for saving configuration.", PathToLogString(tmpPath.filename()).c_str());
        return false;
    }
    file << std::setprecision(9); // Defect #51: float round-trip precision

    file << "; Checkerboard Rendering (CBR) Configuration\n";
    file << "[General]\n";
    file << "Enabled = " << (snapshot.enabled ? "true" : "false") << "\n";
    file << "TargetWidth = " << snapshot.targetWidth << "\n";
    file << "TargetHeight = " << snapshot.targetHeight << "\n";
    file << "PreferredApi = "
         << (snapshot.preferredApi == GraphicsApi::Vulkan ? "Vulkan"
           : snapshot.preferredApi == GraphicsApi::D3D12 ? "D3D12" : "Auto") << "\n";
    file << "MsaaSamples = " << snapshot.msaaSamples << "\n";
    file << "MipLodBias = " << snapshot.mipLodBias << "\n";
    file << "InterceptFsr2 = " << (snapshot.interceptFsr2 ? "true" : "false") << "\n\n";

    file << "[Reconstruction]\n";
    file << "DepthTolerance = " << snapshot.depthTolerance << "\n";
    file << "EnableColorClamping = " << (snapshot.enableColorClamping ? "true" : "false") << "\n";
    const char* csStr = (snapshot.colorSpace == ColorSpace::RGB) ? "RGB" : ((snapshot.colorSpace == ColorSpace::ICtCp) ? "ICtCp" : "YCoCg");
    file << "ColorSpace = " << csStr << "\n";
    file << "HistoryWeight = " << snapshot.historyWeight << "\n";
    file << "EnableSpatialFallback = " << (snapshot.enableSpatialFallback ? "true" : "false") << "\n";
    file << "EnableMotionDilation = " << (snapshot.enableMotionDilation ? "true" : "false") << "\n";
    file << "DepthConvention = " << (snapshot.depthConvention == DepthConvention::Standard ? "Standard" : "Reversed") << "\n";
    file << "DepthNear = " << snapshot.depthNear << "\n";
    file << "DepthFar = " << snapshot.depthFar << "\n";
    file << "SharpeningStrength = " << snapshot.sharpeningStrength << "\n";
    file << "VelocityScaleX = " << snapshot.velocityScaleX << "\n";
    file << "VelocityScaleY = " << snapshot.velocityScaleY << "\n";
    file << "EnableCameraMotionFallback = " << (snapshot.enableCameraMotionFallback ? "true" : "false") << "\n";
    file << "SkipStage2Guide = " << (snapshot.skipStage2Guide ? "true" : "false") << "\n";
    file << "Temporal1xNoLds = " << (snapshot.temporal1xNoLds ? "true" : "false") << "\n\n";

    file << "[Jitter]\n";
    // Halton is reserved/not implemented: always persist Checkerboard so a
    // round-trip never claims Halton support.
    file << "JitterPattern = Checkerboard ; Halton reserved, not implemented\n";
    file << "JitterScale = " << snapshot.jitterScale << "\n";
    file << "JitterDirection = " << snapshot.jitterDirection << "\n";
    file << "ProjectionJitterSign = " << snapshot.projectionJitterSign << "\n";
    file << "JitterCompensation = " << snapshot.jitterCompensation << "\n";
    file << "CameraMatrixVerified = " << (snapshot.cameraMatrixVerified ? "true" : "false") << "\n";
    file << "EnableProjectionJitterWrite = " << (snapshot.enableProjectionJitterWrite ? "true" : "false") << "\n";
    file << "ForcedSceneRenderPassHandle = " << snapshot.forcedSceneRenderPassHandle << "\n";
    file << "ScopeSampleRateShading = " << (snapshot.scopeSampleRateShading ? "true" : "false") << "\n";
    file << "ShiftOnlyGeometryPasses = " << (snapshot.shiftOnlyGeometryPasses ? "true" : "false") << "\n";
    file << "SamplingStrategy = "
         << (snapshot.samplingStrategy == SamplingStrategy::StrategyB ? "StrategyB" : "StrategyA") << "\n\n";

    file << "[Debug]\n";
    file << "ShowOverlay = " << (snapshot.showOverlay ? "true" : "false") << "\n";
    file << "DebugView = " << snapshot.debugView << "\n";
    file << "LogToFile = " << (snapshot.logToFile ? "true" : "false") << "\n";
    file << "LogLevel = " << SanitizeLogLevel(snapshot.logLevel, "Info") << "\n";

    file.flush();
    if (!file.good()) {
        CBR_LOG_ERROR("Failed to write %s (disk full or I/O error); live config left untouched.",
            PathToLogString(tmpPath.filename()).c_str());
        file.close();
        std::error_code ec;
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    file.close();
    // Flush to physical media before the rename so a power loss cannot
    // leave an empty/partial live config behind the success return.
    {
        bool flushed = true;
#if defined(_WIN32)
        HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            flushed = false;
        } else {
            flushed = FlushFileBuffers(h) != FALSE;
            CloseHandle(h);
        }
#elif defined(__unix__) || defined(__APPLE__)
        const int fd = ::open(tmpPath.c_str(), O_RDONLY);
        if (fd >= 0) {
            flushed = ::fsync(fd) == 0;
            ::close(fd);
        } else {
            flushed = false;
        }
#endif
        if (!flushed) {
            CBR_LOG_ERROR("Failed to flush %s to disk; live config left untouched.",
                PathToLogString(tmpPath.filename()).c_str());
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    {
        std::error_code ec;
        std::filesystem::rename(tmpPath, configPath, ec);
        if (ec) {
            // Windows rename cannot overwrite: remove destination and retry once.
            std::filesystem::remove(configPath, ec);
            ec.clear();
            std::filesystem::rename(tmpPath, configPath, ec);
            if (ec) {
                CBR_LOG_ERROR("Failed to replace %s with saved config (%s).",
                    PathToLogString(configPath.filename()).c_str(), ec.message().c_str());
                std::error_code ec2;
                std::filesystem::remove(tmpPath, ec2);
                return false;
            }
        }
    }
    return true;
}

} // namespace cbr
