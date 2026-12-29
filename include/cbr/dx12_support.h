#pragma once

// Portable (SDK-free) DirectX 12 helpers shared by the DX12 backend, the
// FSR 2 DX12 interception path, and host-side unit tests.
//
// Everything in this header is pure C++ with no Windows/DXGI headers so the
// format/state logic can be verified on any host (see tests/test_core.cpp).
// Numeric constants are the documented DXGI_FORMAT / D3D12_RESOURCE_STATES
// values (verified against the Windows SDK headers' enum order).

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "cbr/limits.h"

namespace cbr {

// ---------------------------------------------------------------------------
// DXGI_FORMAT values (subset used by the CBR DX12 backend)
// ---------------------------------------------------------------------------
namespace dxgi_format {
constexpr uint32_t kUnknown              = 0;
constexpr uint32_t kR16G16B16A16Float    = 10;
constexpr uint32_t kR32FloatX8X24Typeless = 21; // SRV format for R32G8X24 depth
constexpr uint32_t kR11G11B10Float       = 26;  // B10G11R11 packed HDR
constexpr uint32_t kR8G8B8A8Unorm        = 28;
constexpr uint32_t kR8G8B8A8UnormSrgb    = 29;
constexpr uint32_t kR16G16Typeless       = 33;
constexpr uint32_t kR16G16Float          = 34;
constexpr uint32_t kR24UnormX8Typeless   = 46;  // SRV format for R24G8 depth (DXGI_FORMAT_R24_UNORM_X8_TYPELESS)
constexpr uint32_t kR32Typeless          = 39;
constexpr uint32_t kD32Float             = 40;
constexpr uint32_t kR32Float             = 41;
constexpr uint32_t kR24G8Typeless        = 44;
constexpr uint32_t kD24UnormS8Uint       = 45;
constexpr uint32_t kR32G8X24Typeless     = 19;
constexpr uint32_t kD32FloatS8X24Uint    = 20;
constexpr uint32_t kR16TypeLess          = 53;
constexpr uint32_t kR16Float             = 54;
constexpr uint32_t kR10G10B10A2Unorm     = 24;
constexpr uint32_t kB8G8R8A8Unorm        = 87;
constexpr uint32_t kB8G8R8A8UnormSrgb    = 91;
constexpr uint32_t kR16G16B16A16Typeless = 9;
constexpr uint32_t kR32G32B32A32Float    = 2;
constexpr uint32_t kR16G16B16A16Unorm    = 11;
constexpr uint32_t kR32G32Float          = 16;
constexpr uint32_t kR32Uint              = 42;
constexpr uint32_t kR16G16Uint           = 36;
constexpr uint32_t kR16Uint              = 57;
constexpr uint32_t kR16Unorm             = 56;
constexpr uint32_t kR16Sorm              = 58;
constexpr uint32_t kR8Unorm              = 61;
constexpr uint32_t kR8Uint               = 62;
constexpr uint32_t kR8G8Unorm            = 49;
} // namespace dxgi_format

// ---------------------------------------------------------------------------
// D3D12_RESOURCE_STATES values (subset)
// ---------------------------------------------------------------------------
namespace dx12_state {
constexpr uint32_t kCommon          = 0x0;
constexpr uint32_t kRenderTarget    = 0x4;
constexpr uint32_t kUnorderedAccess = 0x8;
constexpr uint32_t kDepthWrite      = 0x10;
constexpr uint32_t kDepthRead       = 0x20;
constexpr uint32_t kNonPixelSrv     = 0x40;
constexpr uint32_t kPixelSrv        = 0x80;
constexpr uint32_t kCopyDest        = 0x400;
constexpr uint32_t kCopySource      = 0x800;
constexpr uint32_t kResolveDest     = 0x1000;
constexpr uint32_t kResolveSource   = 0x2000;
constexpr uint32_t kGenericRead     = 0xAC3; // VERTEX|INDEX|NON_PIXEL|PIXEL|INDIRECT|COPY_SOURCE
} // namespace dx12_state

// D3D12_RESOURCE_FLAGS: ALLOW_UNORDERED_ACCESS
constexpr uint32_t kDx12ResourceFlagAllowUav = 0x4;
// D3D12_RESOURCE_BARRIER_FLAGS
constexpr uint32_t kDx12BarrierFlagNone      = 0x0;
constexpr uint32_t kDx12BarrierFlagBeginOnly = 0x1;
constexpr uint32_t kDx12BarrierFlagEndOnly   = 0x2;
// D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
constexpr uint32_t kDx12AllSubresources = 0xFFFFFFFFu;
// Frames in flight for DX12 descriptor/query/compute rings (Phase 1 safety ring)
constexpr uint32_t kDx12FramesInFlight = 3;
// D3D12_FEATURE_D3D12_OPTIONS4 (CheckFeatureSupport feature id)
constexpr uint32_t kDx12FeatureOptions4 = 23;

// ---------------------------------------------------------------------------
// Format mapping helpers
// ---------------------------------------------------------------------------

// Maps a typeless depth resource format to a valid SRV format.
// Returns 0 (DXGI_FORMAT_UNKNOWN) when the format is not a known depth
// typeless/depth format; callers must then fail open.
inline uint32_t DxgiSrvFormatForDepth(uint32_t resourceFormat) noexcept {
    switch (resourceFormat) {
        case dxgi_format::kR32G8X24Typeless:   // R32G8X24_TYPELESS
        case dxgi_format::kD32FloatS8X24Uint:  // D32_FLOAT_S8X24_UINT
            return dxgi_format::kR32FloatX8X24Typeless;
        case dxgi_format::kR32Typeless:        // R32_TYPELESS
        case dxgi_format::kD32Float:           // D32_FLOAT
            return dxgi_format::kR32Float;
        case dxgi_format::kR24G8Typeless:      // R24G8_TYPELESS
        case dxgi_format::kD24UnormS8Uint:     // D24_UNORM_S8_UINT
            return dxgi_format::kR24UnormX8Typeless;
        default:
            return 0;
    }
}

// True when fmt is one of the typeless/depth formats handled above.
inline bool DxgiFormatIsDepthTypeless(uint32_t fmt) noexcept {
    return DxgiSrvFormatForDepth(fmt) != 0;
}

// Maps a typeless color/velocity format to a typed SRV/UAV format.
// Returns fmt unchanged when already typed/unknown for the common HDR and
// velocity formats; returns 0 for unsupported typeless formats.
inline uint32_t DxgiTypedFormatForTypeless(uint32_t fmt) noexcept {
    switch (fmt) {
        case dxgi_format::kR16G16B16A16Typeless:
            return dxgi_format::kR16G16B16A16Float;
        case dxgi_format::kR16G16Typeless:
            return dxgi_format::kR16G16Float;
        case dxgi_format::kR16TypeLess:
            return dxgi_format::kR16Float;
        case dxgi_format::kR32Typeless:
            return dxgi_format::kR32Float;
        case dxgi_format::kR32G8X24Typeless:
        case dxgi_format::kR24G8Typeless:
        case dxgi_format::kR32FloatX8X24Typeless:
        case dxgi_format::kR24UnormX8Typeless:
            // Depth-typeless/X8 formats are never valid color/velocity SRV
            // formats here (depth reads go through DxgiSrvFormatForDepth):
            // fail closed instead of passing the typeless value through.
            return 0;
        default:
            return fmt;
    }
}

// AMD FidelityFX FfxSurfaceFormat -> DXGI_FORMAT (DX12 FSR 2 path).
// Mirrors FfxFormatToVkFormat in src/hooks_fsr2.cpp for the Vulkan backend.
// Depth entry (12 = R32_FLOAT) is ambiguous (texture vs D32) exactly like the
// Vulkan side; callers prefer tracked resource metadata when available.
inline uint32_t DxgiFormatForFfxSurfaceFormat(uint32_t ffxFormat) noexcept {
    // FSR 2.2.x ffx_types.h enum (mirrors FfxFormatToVkFormat in
    // src/hooks_fsr2.cpp; tracked resource metadata is preferred by callers
    // because depth typeless variants remain ambiguous here).
    switch (ffxFormat) {
        case 2u:  return dxgi_format::kR32G32B32A32Float;
        case 3u:  return dxgi_format::kR16G16B16A16Float;
        case 4u:  return dxgi_format::kR16G16B16A16Unorm;
        case 5u:  return dxgi_format::kR32G32Float;
        case 6u:  return dxgi_format::kR32Uint;
        case 8u:  return dxgi_format::kR8G8B8A8Unorm;
        case 9u:  return dxgi_format::kR11G11B10Float;
        case 10u: return dxgi_format::kR16G16Float;
        case 11u: return dxgi_format::kR16G16Uint;
        case 12u: return dxgi_format::kR16Float;
        case 13u: return dxgi_format::kR16Uint;
        case 14u: return dxgi_format::kR16Unorm;
        case 15u: return dxgi_format::kR16Sorm;
        case 16u: return dxgi_format::kR8Unorm;
        case 17u: return dxgi_format::kR8Uint;
        case 18u: return dxgi_format::kR8G8Unorm;
        case 19u: return dxgi_format::kR32Float; // depth handled by caller via metadata
        default:  return 0;
    }
}

// Swapchain backbuffers formatted *_SRGB (or created without
// ALLOW_UNORDERED_ACCESS) cannot be bound as UAVs in D3D12. The DX12 backend
// therefore never binds a swapchain resource as UAV; FSR 2 output targets are
// validated through their resource desc instead (see reconstruction_pass.cpp).
inline bool DxgiFormatIsSrgb(uint32_t fmt) noexcept {
    return fmt == dxgi_format::kR8G8B8A8UnormSrgb ||
           fmt == dxgi_format::kB8G8R8A8UnormSrgb;
}

// Quarter-resolution 2x MSAA attachment candidate test (Phase 4 capture):
// samples == 2 and the resource covers at least the quarter extent of the
// active target while staying inside the global dimension bounds.
// `resourceW/resourceH` are the created resource extents (game attachments
// may be full-size with a quarter viewport, mirroring the Vulkan capture).
inline bool IsDx12MsaaAttachmentCandidate(uint32_t resourceW, uint32_t resourceH,
                                          uint32_t sampleCount,
                                          uint32_t fullWidth, uint32_t fullHeight) noexcept {
    if (sampleCount != 2u || fullWidth < 2u || fullHeight < 2u) {
        return false;
    }
    if (fullWidth < kMinTargetWidth || fullWidth > kMaxTargetWidth ||
        fullHeight < kMinTargetHeight || fullHeight > kMaxTargetHeight) {
        return false;
    }
    const uint32_t quarterW = fullWidth >> 1;
    const uint32_t quarterH = fullHeight >> 1;
    return resourceW >= quarterW && resourceH >= quarterH &&
           resourceW <= fullWidth && resourceH <= fullHeight;
}

// ---------------------------------------------------------------------------
// Timestamp helpers (ID3D12QueryHeap TIMESTAMP + GetTimestampFrequency)
// ---------------------------------------------------------------------------

// Converts a timestamp pair to milliseconds. Returns 0 for invalid input
// (zero frequency, reversed/non-finite range); timestamps are unsigned and
// monotonic per queue, and callers validate end >= start before publishing.
inline float Dx12TimestampDeltaMs(uint64_t startTick, uint64_t endTick, uint64_t frequencyHz) noexcept {
    if (frequencyHz == 0u || endTick < startTick) {
        return 0.0f;
    }
    const uint64_t delta = endTick - startTick;
    return static_cast<float>(delta) * 1000.0f / static_cast<float>(frequencyHz);
}

// Ring slot for DX12 per-frame resources (descriptor slice, CBV, query pair).
inline uint32_t Dx12FrameSlot(uint32_t frameIndex) noexcept {
    return frameIndex % kDx12FramesInFlight;
}

// ---------------------------------------------------------------------------
// Thread-safe per-resource D3D12_RESOURCE_STATES tracker.
//
// Updated from the CreateCommittedResource / CreatePlacedResource hooks and
// the ResourceBarrier hook. Supports:
//  - whole-resource states (D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES),
//  - per-subresource states (split barriers on single subresources),
//  - split barriers: BEGIN_ONLY records a pending state without changing the
//    tracked current state; END_ONLY applies the pending/after state.
// Unknown resources report Has()==false so callers can fail open instead of
// emitting a barrier with a guessed StateBefore (debug-layer corruption).
// ---------------------------------------------------------------------------
class Dx12ResourceStateTracker {
public:
    // Records a freshly created resource with its initial state.
    void RecordCreate(void* resource, uint32_t initialState) {
        if (!resource) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_states[resource] = initialState;
        ErasePendingLocked(resource);
        EraseSubresourcesLocked(resource);
    }

    // Records a transition barrier. `flags` is D3D12_RESOURCE_BARRIER_FLAGS.
    void RecordTransition(void* resource, uint32_t subresource,
                          uint32_t stateAfter, uint32_t flags) {
        if (!resource) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if ((flags & kDx12BarrierFlagBeginOnly) != 0u) {
            // First half of a split barrier: state has not transitioned yet.
            m_pending[{resource, subresource}] = stateAfter;
            return;
        }
        if (subresource == kDx12AllSubresources) {
            m_states[resource] = stateAfter;
            EraseSubresourcesLocked(resource);
            ErasePendingLocked(resource);
        } else {
            m_subStates[{resource, subresource}] = stateAfter;
            if ((flags & kDx12BarrierFlagEndOnly) != 0u) {
                m_pending.erase({resource, subresource});
            }
        }
    }

    // Records a state change performed by our own dispatch (own resources).
    // Equivalent to an unsplit ALL_SUBRESOURCES transition.
    void RecordState(void* resource, uint32_t state) {
        RecordTransition(resource, kDx12AllSubresources, state, kDx12BarrierFlagNone);
    }

    [[nodiscard]] bool Has(const void* resource) const {
        if (!resource) return false;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_states.find(const_cast<void*>(resource)) != m_states.end() ||
               HasSubresourceLocked(const_cast<void*>(resource));
    }

    // Tracked state for `resource` (whole-resource when subresource is
    // kDx12AllSubresources). Returns kCommon (0) when untracked; callers
    // that require a known StateBefore must check Has() first.
    [[nodiscard]] uint32_t GetState(const void* resource,
                                    uint32_t subresource = kDx12AllSubresources) const {
        if (!resource) return dx12_state::kCommon;
        std::lock_guard<std::mutex> lock(m_mutex);
        void* key = const_cast<void*>(resource);
        if (subresource != kDx12AllSubresources) {
            const auto it = m_subStates.find({key, subresource});
            if (it != m_subStates.end()) return it->second;
        }
        const auto it = m_states.find(key);
        return (it != m_states.end()) ? it->second : dx12_state::kCommon;
    }

    // Pending state from a BEGIN_ONLY split barrier, if any.
    [[nodiscard]] bool GetPendingState(const void* resource, uint32_t subresource,
                                       uint32_t& outState) const {
        if (!resource) return false;
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_pending.find({const_cast<void*>(resource), subresource});
        if (it == m_pending.end()) return false;
        outState = it->second;
        return true;
    }

    void Erase(void* resource) {
        if (!resource) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_states.erase(resource);
        EraseSubresourcesLocked(resource);
        ErasePendingLocked(resource);
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_states.clear();
        m_subStates.clear();
        m_pending.clear();
    }

    [[nodiscard]] size_t Size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_states.size();
    }

private:
    using SubKey = std::pair<void*, uint32_t>;

    bool HasSubresourceLocked(void* resource) const {
        for (const auto& entry : m_subStates) {
            if (entry.first.first == resource) return true;
        }
        return false;
    }

    void EraseSubresourcesLocked(void* resource) {
        for (auto it = m_subStates.begin(); it != m_subStates.end();) {
            if (it->first.first == resource) it = m_subStates.erase(it);
            else ++it;
        }
    }

    void ErasePendingLocked(void* resource) {
        for (auto it = m_pending.begin(); it != m_pending.end();) {
            if (it->first.first == resource) it = m_pending.erase(it);
            else ++it;
        }
    }

    struct SubKeyHash {
        size_t operator()(const SubKey& k) const noexcept {
            const size_t a = reinterpret_cast<size_t>(k.first);
            const size_t b = static_cast<size_t>(k.second);
            return a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2));
        }
    };

    mutable std::mutex                          m_mutex;
    std::unordered_map<void*, uint32_t>         m_states;
    std::unordered_map<SubKey, uint32_t, SubKeyHash> m_subStates;
    std::unordered_map<SubKey, uint32_t, SubKeyHash> m_pending;
};

} // namespace cbr
