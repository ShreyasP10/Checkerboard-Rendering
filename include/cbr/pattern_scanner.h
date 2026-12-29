#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace cbr {

class PatternScanner {
public:
    // Core scan method across any raw memory buffer.
    // 'signature' is raw bytes, 'mask' contains 'x' for exact match and '?' for wildcard.
    // The length-explicit overload is the safe entry point (Defect #44):
    // signatureLength < mask length returns nullptr instead of reading past
    // the signature buffer (which may contain embedded 0x00 bytes).
    static const uint8_t* FindPattern(const uint8_t* base, size_t size, const char* signature, const char* mask, size_t signatureLength);
    static const uint8_t* FindPattern(const uint8_t* base, size_t size, const char* signature, const char* mask);

    // Parses IDA-style pattern string (e.g. "48 8B 05 ? ? ? ? 48 8B 48 08")
    // into raw signature bytes and mask string ('x' / '?').
    static bool ParseIdaPattern(std::string_view idaPattern, std::vector<uint8_t>& outBytes, std::string& outMask);

    // Convenience method scanning memory with an IDA-style pattern string.
    static const uint8_t* FindIdaPattern(const uint8_t* base, size_t size, std::string_view idaPattern);

    // Resolves standard x64 RIP-relative offset:
    // instruction at `instructionAddress` of `instructionLength` bytes with 32-bit displacement at `displacementOffset`
    // Target = instructionAddress + instructionLength + *(int32_t*)(instructionAddress + displacementOffset)
    static const uint8_t* ResolveRipRelative(const uint8_t* instructionAddress, size_t instructionLength, size_t displacementOffset = 3);

#if defined(_WIN32)
    // Scans an entire loaded module (e.g. the host executable name or nullptr for current process executable)
    static const uint8_t* ScanModule(const char* moduleName, const char* signature, const char* mask);
    static const uint8_t* ScanModuleIda(const char* moduleName, std::string_view idaPattern);

    // Attempts to locate and cache the host camera projection matrix pointer
    static bool InitializeCameraScanner();
    static float* GetCameraProjectionMatrix();
    // Idempotent per frame: applies current frame's projection jitter without duplicate accumulation.
    static bool UpdateCameraJitter(uint32_t frameIndex, bool isVulkan);
#else
    static float* GetCameraProjectionMatrix() { return nullptr; }
    static bool UpdateCameraJitter(uint32_t /*frameIndex*/, bool /*isVulkan*/) { return false; }
#endif
};

} // namespace cbr
