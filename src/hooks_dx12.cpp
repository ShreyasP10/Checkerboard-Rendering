#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <MinHook.h>
#include "cbr/cbr_engine.h"
#include "cbr/jitter_manager.h"
#include "cbr/logger.h"
#include "cbr/pattern_scanner.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace cbr {

namespace {

typedef long (__stdcall *PFN_D3D12Present)(void* swapChain, unsigned int syncInterval, unsigned int flags);
typedef long (__stdcall *PFN_D3D12Present1)(void* swapChain, unsigned int syncInterval, unsigned int flags, const void* pPresentParameters);
typedef long (__stdcall *PFN_D3D12ResizeBuffers)(void* swapChain, unsigned int bufferCount, unsigned int width, unsigned int height, unsigned int newFormat, unsigned int swapChainFlags);
typedef void (__stdcall *PFN_D3D12ExecuteCommandLists)(void* commandQueue, unsigned int numCommandLists, void* const* ppCommandLists);
typedef void (__stdcall *PFN_D3D12RSSetViewports)(void* commandList, unsigned int numViewports, const void* pViewports);
typedef void (__stdcall *PFN_D3D12RSSetScissorRects)(void* commandList, unsigned int numRects, const void* pRects);
typedef void (__stdcall *PFN_D3D12OMSetRenderTargets)(void* commandList, unsigned int numRTDescriptors, const void* pRTDescriptors, int rtsSingleHandleToRange, const void* pDepthDescriptor);
typedef void (__stdcall *PFN_D3D12DrawInstanced)(void* commandList, unsigned int vertexCount, unsigned int instanceCount, unsigned int startVertex, unsigned int startInstance);
typedef void (__stdcall *PFN_D3D12DrawIndexedInstanced)(void* commandList, unsigned int indexCount, unsigned int instanceCount, unsigned int startIndex, int baseVertex, unsigned int startInstance);
typedef void (__stdcall *PFN_D3D12SetPipelineState)(void* commandList, void* pPipelineState);
typedef void (__stdcall *PFN_D3D12SetDescriptorHeaps)(void* commandList, unsigned int numDescriptorHeaps, void* const* ppDescriptorHeaps);
typedef void (__stdcall *PFN_D3D12SetComputeRootSignature)(void* commandList, void* pRootSignature);
typedef void (__stdcall *PFN_D3D12SetGraphicsRootSignature)(void* commandList, void* pRootSignature);
typedef void (__stdcall *PFN_D3D12SetComputeRootDescriptorTable)(void* commandList, uint32_t rootParameterIndex, uint64_t descriptorHandle);
typedef void (__stdcall *PFN_D3D12SetComputeRoot32BitConstants)(void* commandList, uint32_t rootParameterIndex, uint32_t num32BitValuesToSet, const void* pSrcData, uint32_t destOffsetIn32BitValues);
typedef void (__stdcall *PFN_D3D12SetComputeRootConstantBufferView)(void* commandList, uint32_t rootParameterIndex, uint64_t bufferLocation);
typedef long (__stdcall *PFN_D3D12CommandListReset)(void* commandList, void* pAllocator, void* pInitialState);
typedef void (__stdcall *PFN_D3D12ResourceBarrier)(void* commandList, unsigned int numBarriers, const void* pBarriers);
typedef long (__stdcall *PFN_D3D12Close)(void* commandList);
typedef long (__stdcall *PFN_D3D12ResizeBuffers1)(void* swapChain, unsigned int bufferCount, unsigned int width, unsigned int height, unsigned int newFormat, unsigned int swapChainFlags, const void* pColorSpace, const void* pCreationFlags);
typedef long (__stdcall *PFN_D3D12CreateCommittedResource)(void* device, const void* pHeapProperties, unsigned int heapFlags, const void* pDesc, unsigned int initialState, const void* pOptimizedClearValue, const GUID* riid, void** ppvObject);
typedef long (__stdcall *PFN_D3D12CreatePlacedResource)(void* device, void* pHeap, uint64_t heapOffset, const void* pDesc, unsigned int initialState, const void* pOptimizedClearValue, const GUID* riid, void** ppvObject);
typedef void (__stdcall *PFN_D3D12CreateView)(void* device, void* pResource, const void* pDesc, uint64_t destDescriptor);
typedef long (__stdcall *PFN_D3D12CreateGraphicsPipelineState)(void* device, const void* pDesc, const GUID* riid, void** ppvObject);
typedef unsigned long (__stdcall *PFN_IUnknownRelease)(void* obj);

PFN_D3D12Present              g_Original_D3D12Present = nullptr;
PFN_D3D12Present1             g_Original_D3D12Present1 = nullptr;
PFN_D3D12ResizeBuffers        g_Original_D3D12ResizeBuffers = nullptr;
PFN_D3D12ExecuteCommandLists  g_Original_D3D12ExecuteCommandLists = nullptr;
PFN_D3D12RSSetViewports       g_Original_D3D12RSSetViewports = nullptr;
PFN_D3D12RSSetScissorRects    g_Original_D3D12RSSetScissorRects = nullptr;
PFN_D3D12OMSetRenderTargets   g_Original_D3D12OMSetRenderTargets = nullptr;
PFN_D3D12DrawInstanced        g_Original_D3D12DrawInstanced = nullptr;
PFN_D3D12DrawIndexedInstanced g_Original_D3D12DrawIndexedInstanced = nullptr;
PFN_D3D12SetPipelineState    g_Original_D3D12SetPipelineState = nullptr;
PFN_D3D12SetDescriptorHeaps  g_Original_D3D12SetDescriptorHeaps = nullptr;
PFN_D3D12SetComputeRootSignature g_Original_D3D12SetComputeRootSignature = nullptr;
PFN_D3D12SetGraphicsRootSignature g_Original_D3D12SetGraphicsRootSignature = nullptr;
PFN_D3D12SetComputeRootDescriptorTable g_Original_D3D12SetComputeRootDescriptorTable = nullptr;
PFN_D3D12SetComputeRoot32BitConstants g_Original_D3D12SetComputeRoot32BitConstants = nullptr;
PFN_D3D12SetComputeRootConstantBufferView g_Original_D3D12SetComputeRootConstantBufferView = nullptr;
PFN_D3D12CommandListReset    g_Original_D3D12CommandListReset = nullptr;
PFN_D3D12ResourceBarrier      g_Original_D3D12ResourceBarrier = nullptr;
PFN_D3D12Close                g_Original_D3D12Close = nullptr;
PFN_D3D12ResizeBuffers1       g_Original_D3D12ResizeBuffers1 = nullptr;
PFN_D3D12CreateCommittedResource g_Original_D3D12CreateCommittedResource = nullptr;
PFN_D3D12CreatePlacedResource g_Original_D3D12CreatePlacedResource = nullptr;
PFN_D3D12CreateView           g_Original_D3D12CreateRenderTargetView = nullptr;
PFN_D3D12CreateView           g_Original_D3D12CreateDepthStencilView = nullptr;
PFN_D3D12CreateGraphicsPipelineState g_Original_D3D12CreateGraphicsPipelineState = nullptr;
PFN_IUnknownRelease           g_Original_IUnknownRelease = nullptr;
std::atomic<uint64_t>         g_dx12GraphicsPsoCount{ 0 };

std::mutex         g_dx12HookMutex;
// P0-6: in-flight detour tracking for drain-before-remove teardown.
std::atomic<bool>     g_dx12ShuttingDown{ false };
std::atomic<uint64_t> g_dx12InFlight{ 0 };
struct ScopedDx12HookGuard {
    ScopedDx12HookGuard() { g_dx12InFlight.fetch_add(1, std::memory_order_acq_rel); }
    ~ScopedDx12HookGuard() { g_dx12InFlight.fetch_sub(1, std::memory_order_acq_rel); }
    ScopedDx12HookGuard(const ScopedDx12HookGuard&) = delete;
    ScopedDx12HookGuard& operator=(const ScopedDx12HookGuard&) = delete;
};
bool DrainDx12HookInFlight(uint32_t timeoutMs) {
    for (uint32_t spin = 0; spin < timeoutMs; ++spin) {
        if (g_dx12InFlight.load(std::memory_order_acquire) == 0u) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return g_dx12InFlight.load(std::memory_order_acquire) == 0u;
}
std::mutex         g_dx12InitMutex;
std::vector<void*> g_HookedDX12Targets;
std::atomic<void*> g_liveD3D12Device{ nullptr };

// Runtime fail-open gate for D3D12 attachment capture (Phase 4): becomes true
// only after the device creation hooks identify matching 2x MSAA color+depth
// attachments for the active target. Until then every DX12 detour is a pure
// pass-through and DispatchDX12 declines, so the game always renders natively.
std::atomic<bool> g_dx12AttachmentCaptureReady{ false };
inline bool IsDx12AttachmentCaptureReady() {
    return g_dx12AttachmentCaptureReady.load(std::memory_order_acquire);
}

// Captured game attachments (hooks own the COM references; see
// DX12CapturedAttachments in render_target_manager.h).
std::mutex          g_dx12CaptureMutex;
void*               g_capturedColor{ nullptr };
DX12ResourceMeta    g_capturedColorMeta{};
void*               g_capturedDepth{ nullptr };
DX12ResourceMeta    g_capturedDepthMeta{};
void*               g_capturedVelocity{ nullptr };
DX12ResourceMeta    g_capturedVelocityMeta{};
#if defined(_WIN32)
void ClearCapturedAttachments();
#endif

constexpr long kHResultFail = static_cast<long>(0x80004005u); // E_FAIL

#if defined(_WIN32)
struct MinimalD3D12Viewport {
    float TopLeftX;
    float TopLeftY;
    float Width;
    float Height;
    float MinDepth;
    float MaxDepth;
};
static_assert(sizeof(MinimalD3D12Viewport) == 24, "D3D12_VIEWPORT size mismatch");

struct MinimalD3D12Rect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};
static_assert(sizeof(MinimalD3D12Rect) == 16, "D3D12_RECT size mismatch");

struct DX12CmdListSlot {
    std::atomic<void*>    cmdList{ nullptr };
    std::atomic<bool>     viewportDownscaled{ false };
    std::atomic<uint32_t> drawCount{ 0 };
    std::atomic<void*>    lastPipelineState{ nullptr };
    std::atomic<void*>    lastGraphicsRootSig{ nullptr };
    std::atomic<void*>    lastComputeRootSig{ nullptr };
    std::atomic<bool>     hasHeapState{ false };
    std::atomic<uint64_t> lastUseTick{ 0 }; // Defect #89: steal-oldest when the pool is full
    std::mutex            heapMutex;
    uint32_t              lastNumDescriptorHeaps{ 0 };
    void*                 lastDescriptorHeaps[8]{ nullptr };
    // Full compute-root state for post-dispatch restore (guard heapMutex).
    uint64_t              lastComputeRootTables[4]{ 0, 0, 0, 0 };
    uint64_t              lastComputeRootCbv[4]{ 0, 0, 0, 0 };
    uint32_t              lastComputeRootConstants[32]{};
    uint32_t              lastComputeRootConstantsCount{ 0 };
    uint32_t              lastComputeRootConstantsSrcOffset{ 0 };
    bool                  hasComputeRootState{ false };
    // Last game viewport/scissor (guard heapMutex; restored after dispatch).
    MinimalD3D12Viewport  lastViewports[4]{};
    uint32_t              lastNumViewports{ 0 };
    MinimalD3D12Rect      lastScissors[4]{};
    uint32_t              lastNumScissors{ 0 };
    bool                  hasViewportState{ false };
};

constexpr size_t kMaxDX12Slots = 64;
static DX12CmdListSlot g_dx12Slots[kMaxDX12Slots];
static std::atomic<uint64_t> g_dx12SlotTick{ 0 };
// Defect #90: sentinel published BEFORE field reset; readers spin (bounded)
// while a slot is mid-initialization instead of seeing the last owner's state.
inline void* Dx12SlotInitializingSentinel() {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(1));
}

inline void ResetDX12SlotFields(DX12CmdListSlot* slot) {
    slot->viewportDownscaled.store(false, std::memory_order_relaxed);
    slot->drawCount.store(0, std::memory_order_relaxed);
    slot->lastPipelineState.store(nullptr, std::memory_order_relaxed);
    slot->lastGraphicsRootSig.store(nullptr, std::memory_order_relaxed);
    slot->lastComputeRootSig.store(nullptr, std::memory_order_relaxed);
    if (slot->hasHeapState.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(slot->heapMutex);
        slot->lastNumDescriptorHeaps = 0;
        for (size_t j = 0; j < 8; ++j) slot->lastDescriptorHeaps[j] = nullptr;
    }
    slot->lastUseTick.store(g_dx12SlotTick.fetch_add(1, std::memory_order_relaxed) + 1u,
                            std::memory_order_relaxed);
}

inline DX12CmdListSlot* GetOrCreateDX12Slot(void* cmdList) {
    if (!cmdList) return nullptr;
    const size_t start = (reinterpret_cast<uintptr_t>(cmdList) >> 4) % kMaxDX12Slots;
    for (size_t i = 0; i < kMaxDX12Slots; ++i) {
        size_t idx = (start + i) % kMaxDX12Slots;
        void* cur = g_dx12Slots[idx].cmdList.load(std::memory_order_acquire);
        if (cur == Dx12SlotInitializingSentinel()) {
            // Publisher is resetting this slot; spin briefly until it publishes.
            for (int spin = 0; spin < 10000 && cur == Dx12SlotInitializingSentinel(); ++spin) {
                std::this_thread::yield();
                cur = g_dx12Slots[idx].cmdList.load(std::memory_order_acquire);
            }
        }
        if (cur == cmdList) {
            g_dx12Slots[idx].lastUseTick.store(
                g_dx12SlotTick.fetch_add(1, std::memory_order_relaxed) + 1u,
                std::memory_order_relaxed);
            return &g_dx12Slots[idx];
        }
    }
    for (size_t i = 0; i < kMaxDX12Slots; ++i) {
        size_t idx = (start + i) % kMaxDX12Slots;
        void* expected = nullptr;
        // Defect #90: claim with sentinel, reset, THEN publish the real pointer.
        if (g_dx12Slots[idx].cmdList.compare_exchange_strong(expected, Dx12SlotInitializingSentinel(),
                                                             std::memory_order_acq_rel)) {
            ResetDX12SlotFields(&g_dx12Slots[idx]);
            g_dx12Slots[idx].cmdList.store(cmdList, std::memory_order_release);
            return &g_dx12Slots[idx];
        }
    }
    // Defect #89: pool full — steal the least-recently-used slot instead of
    // silently stopping tracking (which disabled scene-pass detection).
    size_t victimIdx = start;
    uint64_t oldestTick = g_dx12Slots[start].lastUseTick.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kMaxDX12Slots; ++i) {
        size_t idx = (start + i) % kMaxDX12Slots;
        void* cur = g_dx12Slots[idx].cmdList.load(std::memory_order_acquire);
        if (cur == cmdList) {
            return &g_dx12Slots[idx];
        }
        if (cur == Dx12SlotInitializingSentinel()) continue;
        const uint64_t tick = g_dx12Slots[idx].lastUseTick.load(std::memory_order_relaxed);
        if (tick < oldestTick) {
            oldestTick = tick;
            victimIdx = idx;
        }
    }
    DX12CmdListSlot* victim = &g_dx12Slots[victimIdx];
    void* prev = victim->cmdList.exchange(Dx12SlotInitializingSentinel(), std::memory_order_acq_rel);
    if (prev == Dx12SlotInitializingSentinel()) {
        return nullptr; // another thread is initializing the victim; give up this call
    }
    ResetDX12SlotFields(victim);
    victim->cmdList.store(cmdList, std::memory_order_release);
    return victim;
}

inline DX12CmdListSlot* FindDX12Slot(void* cmdList) {
    if (!cmdList) return nullptr;
    const size_t start = (reinterpret_cast<uintptr_t>(cmdList) >> 4) % kMaxDX12Slots;
    for (size_t i = 0; i < kMaxDX12Slots; ++i) {
        size_t idx = (start + i) % kMaxDX12Slots;
        void* cur = g_dx12Slots[idx].cmdList.load(std::memory_order_acquire);
        if (cur == Dx12SlotInitializingSentinel()) {
            for (int spin = 0; spin < 10000 && cur == Dx12SlotInitializingSentinel(); ++spin) {
                std::this_thread::yield();
                cur = g_dx12Slots[idx].cmdList.load(std::memory_order_acquire);
            }
        }
        if (cur == cmdList) {
            return &g_dx12Slots[idx];
        }
    }
    return nullptr;
}

inline void ReleaseDX12Slot(void* cmdList) {
    DX12CmdListSlot* slot = FindDX12Slot(cmdList);
    if (slot) {
        slot->viewportDownscaled.store(false, std::memory_order_relaxed);
        slot->drawCount.store(0, std::memory_order_relaxed);
        slot->lastPipelineState.store(nullptr, std::memory_order_relaxed);
        slot->lastGraphicsRootSig.store(nullptr, std::memory_order_relaxed);
        slot->lastComputeRootSig.store(nullptr, std::memory_order_relaxed);
        if (slot->hasHeapState.exchange(false, std::memory_order_acq_rel) || true) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            slot->lastNumDescriptorHeaps = 0;
            for (size_t i = 0; i < 8; ++i) slot->lastDescriptorHeaps[i] = nullptr;
            for (size_t i = 0; i < 4; ++i) {
                slot->lastComputeRootTables[i] = 0;
                slot->lastComputeRootCbv[i] = 0;
            }
            slot->lastComputeRootConstantsCount = 0;
            slot->lastComputeRootConstantsSrcOffset = 0;
            slot->hasComputeRootState = false;
            slot->lastNumViewports = 0;
            slot->lastNumScissors = 0;
            slot->hasViewportState = false;
        }
        slot->cmdList.store(nullptr, std::memory_order_release);
    }
}
#endif

long __stdcall Hooked_D3D12Present(void* swapChain, unsigned int syncInterval, unsigned int flags) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12Present) {
        return kHResultFail;
    }

    // Exceptions must never propagate into the game's render thread.
    try {
        CBREngine::Get().OnPrePresent(swapChain, nullptr);
    } catch (...) {
    }

    long result = g_Original_D3D12Present(swapChain, syncInterval, flags);

    if (result >= 0) {
        try {
            CBREngine::Get().OnPostPresent(swapChain);
        } catch (...) {
        }
    }
    return result;
}

long __stdcall Hooked_D3D12Present1(void* swapChain, unsigned int syncInterval, unsigned int flags, const void* pPresentParameters) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12Present1) {
        return kHResultFail;
    }

    try {
        CBREngine::Get().OnPrePresent(swapChain, nullptr);
    } catch (...) {
    }

    long result = g_Original_D3D12Present1(swapChain, syncInterval, flags, pPresentParameters);

    if (result >= 0) {
        try {
            CBREngine::Get().OnPostPresent(swapChain);
        } catch (...) {
        }
    }
    return result;
}

#if defined(_WIN32)
struct MinimalDxgiRational {
    unsigned int Numerator;
    unsigned int Denominator;
};

struct MinimalDxgiModeDesc {
    unsigned int        Width;
    unsigned int        Height;
    MinimalDxgiRational RefreshRate;
    unsigned int        Format;
    unsigned int        ScanlineOrdering;
    unsigned int        Scaling;
};

struct MinimalDxgiSampleDesc {
    unsigned int Count;
    unsigned int Quality;
};

struct MinimalDxgiSwapChainDesc {
    MinimalDxgiModeDesc   BufferDesc;
    MinimalDxgiSampleDesc SampleDesc;
    unsigned int          BufferUsage;
    unsigned int          BufferCount;
    HWND                  OutputWindow;
    BOOL                  Windowed;
    unsigned int          SwapEffect;
    unsigned int          Flags;
};

long __stdcall Hooked_D3D12CommandListReset(void* commandList, void* pAllocator, void* pInitialState) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (commandList) {
        ReleaseDX12Slot(commandList);
    }
    return g_Original_D3D12CommandListReset
        ? g_Original_D3D12CommandListReset(commandList, pAllocator, pInitialState)
        : kHResultFail;
}
#endif

long __stdcall Hooked_D3D12ResizeBuffers(void* swapChain, unsigned int bufferCount, unsigned int width, unsigned int height, unsigned int newFormat, unsigned int swapChainFlags) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12ResizeBuffers) {
        return kHResultFail;
    }

    CBR_LOG_INFO("DXGI SwapChain ResizeBuffers intercepted (%ux%u).", width, height);
    {
        // Exclusive render lock across drain+destroy: dispatch callbacks
        // hold the shared lock while recording, so this closes the window
        // where a new dispatch could record against resources being freed.
        auto renderLock = CBREngine::Get().LockRenderExclusive();
        if (RenderTargetManager::Get().AreDX12ResourcesCreated()) {
            try {
                // Drain our fence before releasing DX12 resources the GPU may
                // still reference (bounded wait; see ReconstructionPass).
                ReconstructionPass::Get().WaitForDX12Idle(2000u);
            } catch (...) {
            }
            RenderTargetManager::Get().DestroyDX12Resources();
        }
#if defined(_WIN32)
        ClearCapturedAttachments();
#endif
    }

    long result = g_Original_D3D12ResizeBuffers(swapChain, bufferCount, width, height, newFormat, swapChainFlags);

    if (result >= 0) { // S_OK
        try {
            unsigned int resolvedW = width;
            unsigned int resolvedH = height;
#if defined(_WIN32)
            if ((resolvedW == 0u || resolvedH == 0u) && swapChain) {
                MinimalDxgiSwapChainDesc desc{};
                typedef long (__stdcall *PFN_GetDesc)(void*, MinimalDxgiSwapChainDesc*);
                void** scVmt = *reinterpret_cast<void***>(swapChain);
                if (scVmt && scVmt[12] && reinterpret_cast<PFN_GetDesc>(scVmt[12])(swapChain, &desc) >= 0) {
                    if (desc.BufferDesc.Width > 0u) resolvedW = desc.BufferDesc.Width;
                    if (desc.BufferDesc.Height > 0u) resolvedH = desc.BufferDesc.Height;
                }
            }
#endif
            // 0x0 (minimized): resources already destroyed above; recreating
            // at zero extent would poison dims (inv-extent inf). Next
            // non-zero resize recreates.
            if (resolvedW > 0u && resolvedH > 0u) {
                CBREngine::Get().OnSwapchainRecreated(resolvedW, resolvedH);
            }
        } catch (...) {
        }
    }
    return result;
}

long __stdcall Hooked_D3D12ResizeBuffers1(void* swapChain, unsigned int bufferCount, unsigned int width, unsigned int height, unsigned int newFormat, unsigned int swapChainFlags, const void* pColorSpace, const void* pCreationFlags) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12ResizeBuffers1) {
        return kHResultFail;
    }

    CBR_LOG_INFO("DXGI SwapChain ResizeBuffers1 intercepted (%ux%u).", width, height);
    {
        // Exclusive render lock across drain+destroy (see ResizeBuffers).
        auto renderLock = CBREngine::Get().LockRenderExclusive();
        if (RenderTargetManager::Get().AreDX12ResourcesCreated()) {
            try {
                ReconstructionPass::Get().WaitForDX12Idle(2000u);
            } catch (...) {
            }
            RenderTargetManager::Get().DestroyDX12Resources();
        }
#if defined(_WIN32)
        ClearCapturedAttachments();
#endif
    }

    long result = g_Original_D3D12ResizeBuffers1(swapChain, bufferCount, width, height, newFormat, swapChainFlags, pColorSpace, pCreationFlags);

    if (result >= 0) {
        try {
            // 0x0 (minimized): skip recreate (see ResizeBuffers); the next
            // non-zero resize rebuilds resources.
            if (width > 0u && height > 0u) {
                CBREngine::Get().OnSwapchainRecreated(width, height);
            }
        } catch (...) {
        }
    }
    return result;
}

#if defined(_WIN32)
struct MinimalD3D12CommandQueueDesc {
    unsigned int Type;
    int          Priority;
    unsigned int Flags;
    unsigned int NodeMask;
};

// Direct3D 12 COM Interface VMT Index Constants (from official Microsoft d3d12.h / d3d12.idl)
namespace D3D12Vmt {
    namespace Device {
        constexpr size_t GetNodeCount                     = 7;
        constexpr size_t CreateCommandQueue               = 8;
        constexpr size_t CreateCommandAllocator           = 9;
        constexpr size_t CreateGraphicsPipelineState      = 10;
        constexpr size_t CreateComputePipelineState       = 11;
        constexpr size_t CreateCommandList                = 12;
        constexpr size_t CheckFeatureSupport              = 13;
        constexpr size_t CreateDescriptorHeap             = 14;
        constexpr size_t GetDescriptorHandleIncrementSize = 15;
        constexpr size_t CreateRootSignature              = 16;
        constexpr size_t CreateShaderResourceView         = 18;
        constexpr size_t CreateUnorderedAccessView        = 19;
        constexpr size_t CreateSampler                    = 22;
        constexpr size_t CreateCommittedResource          = 27;
        constexpr size_t CreatePlacedResource             = 29;
        constexpr size_t CreateRenderTargetView           = 20;
        constexpr size_t CreateDepthStencilView           = 21;
        constexpr size_t CreateFence                      = 36;
        constexpr size_t CreateQueryHeap                  = 39;
    }

    namespace CommandList {
        constexpr size_t Close                            = 9;
        constexpr size_t Reset                            = 10;
        constexpr size_t ClearState                       = 11;
        constexpr size_t DrawInstanced                    = 12;
        constexpr size_t DrawIndexedInstanced             = 13;
        constexpr size_t Dispatch                         = 14;
        constexpr size_t RSSetViewports                   = 21;
        constexpr size_t RSSetScissorRects                = 22;
        constexpr size_t SetPipelineState                 = 25;
        constexpr size_t ResourceBarrier                  = 26;
        constexpr size_t SetDescriptorHeaps               = 28;
        constexpr size_t SetComputeRootSignature          = 29;
        constexpr size_t SetGraphicsRootSignature         = 30;
        constexpr size_t SetComputeRootDescriptorTable    = 31;
        // Invoked by ReconstructionPass::DispatchDX12 (vmt[35]); not detoured while kDx12AttachmentCaptureReady is false (M-03).
        constexpr size_t SetComputeRoot32BitConstants     = 35;
        constexpr size_t SetComputeRootConstantBufferView = 37;
        constexpr size_t OMSetRenderTargets               = 46;
    }

    namespace SwapChain {
        constexpr size_t Present                          = 8;
        constexpr size_t ResizeBuffers                    = 13;
        constexpr size_t Present1                         = 22;
        constexpr size_t ResizeBuffers1                   = 39; // IDXGISwapChain3
    }

    namespace CommandQueue {
        constexpr size_t GetDevice                        = 7;
        constexpr size_t ExecuteCommandLists              = 10;
    }

    namespace Factory {
        constexpr size_t CreateSwapChain                  = 10;
    }
}

// Type-safe and null-checked COM VMT invocation helper
template <typename T, typename... Args>
inline HRESULT CallVmt(void* obj, size_t index, Args... args) {
    if (!obj) return E_POINTER;
    void** vmt = *reinterpret_cast<void***>(obj);
    if (!vmt) return E_POINTER;
    auto func = reinterpret_cast<T>(vmt[index]);
    if (!func) return E_UNEXPECTED;
    HRESULT hr = func(obj, args...);
    if (FAILED(hr)) {
        CBR_LOG_WARN("CallVmt failed at index %zu: HRESULT = 0x%08lX", index, static_cast<unsigned long>(hr));
    }
    return hr;
}

inline ULONG ReleaseCom(void* obj) {
    if (!obj) return 0;
    typedef ULONG (__stdcall *PFN_Release)(void*);
    void** vmt = *reinterpret_cast<void***>(obj);
    if (!vmt || !vmt[2]) return 0;
    return reinterpret_cast<PFN_Release>(vmt[2])(obj);
}

inline ULONG AddRefCom(void* obj) {
    if (!obj) return 0;
    typedef ULONG (__stdcall *PFN_AddRef)(void*);
    void** vmt = *reinterpret_cast<void***>(obj);
    if (!vmt || !vmt[1]) return 0;
    return reinterpret_cast<PFN_AddRef>(vmt[1])(obj);
}

struct MinimalDx12Barrier {
    uint32_t Type;
    uint32_t Flags;
    void*    pResource;
    uint32_t Subresource;
    uint32_t StateBefore;
    uint32_t StateAfter;
};
static_assert(sizeof(MinimalDx12Barrier) == 32, "D3D12_RESOURCE_BARRIER size mismatch");

struct MinimalDx12ResourceDesc {
    uint32_t Dimension;
    uint32_t _pad0;
    uint64_t Alignment;
    uint64_t Width;
    uint32_t Height;
    uint16_t DepthOrArraySize;
    uint16_t MipLevels;
    uint32_t Format;
    uint32_t SampleCount;
    uint32_t SampleQuality;
    uint32_t Layout;
    uint32_t Flags;
};
static_assert(sizeof(MinimalDx12ResourceDesc) == 56, "D3D12_RESOURCE_DESC size mismatch");

// Publishes captured attachments to RenderTargetManager. Caller holds
// g_dx12CaptureMutex. Lock order: capture mutex -> RTM captured mutex.
inline void PublishCapturedAttachmentsLocked() {
    DX12CapturedAttachments captured{};
    captured.color = g_capturedColor;
    captured.colorMeta = g_capturedColorMeta;
    captured.depth = g_capturedDepth;
    captured.depthMeta = g_capturedDepthMeta;
    captured.velocity = g_capturedVelocity;
    captured.velocityMeta = g_capturedVelocityMeta;
    captured.valid = (g_capturedColor != nullptr && g_capturedDepth != nullptr);
    RenderTargetManager::Get().SetDX12CapturedAttachments(captured);
    g_dx12AttachmentCaptureReady.store(captured.valid, std::memory_order_release);
}

inline void SetCapturedAttachment(void*& slot, DX12ResourceMeta& slotMeta, void* resource, const DX12ResourceMeta& meta) {
    void* old = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_dx12CaptureMutex);
        old = slot;
        slot = resource;
        slotMeta = meta;
        if (resource) AddRefCom(resource);
        PublishCapturedAttachmentsLocked();
    }
    if (old && old != resource) {
        ReleaseCom(old);
    }
}

void ClearCapturedAttachments() {
    void* oldColor = nullptr;
    void* oldDepth = nullptr;
    void* oldVelocity = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_dx12CaptureMutex);
        oldColor = g_capturedColor;
        oldDepth = g_capturedDepth;
        oldVelocity = g_capturedVelocity;
        g_capturedColor = nullptr;
        g_capturedDepth = nullptr;
        g_capturedVelocity = nullptr;
        g_capturedColorMeta = {};
        g_capturedDepthMeta = {};
        g_capturedVelocityMeta = {};
        PublishCapturedAttachmentsLocked();
    }
    if (oldColor) ReleaseCom(oldColor);
    if (oldDepth) ReleaseCom(oldDepth);
    if (oldVelocity) ReleaseCom(oldVelocity);
}

// Called from the IUnknown::Release detour when a refcount reaches zero.
// Uses try_lock: detours can re-enter while SetCapturedAttachment holds the
// mutex (its ReleaseCom of the replaced pointer), in which case the pending
// publish already reflects the new state and clearing is unnecessary.
inline void OnResourceFullyReleased(void* obj) {
    if (!obj) return;
    RenderTargetManager::Get().EraseDX12ResourceMetadata(obj);
    RenderTargetManager::Get().EraseDX12TrackedState(obj);
    std::unique_lock<std::mutex> lock(g_dx12CaptureMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    bool changed = false;
    if (g_capturedColor == obj) { g_capturedColor = nullptr; g_capturedColorMeta = {}; changed = true; }
    if (g_capturedDepth == obj) { g_capturedDepth = nullptr; g_capturedDepthMeta = {}; changed = true; }
    if (g_capturedVelocity == obj) { g_capturedVelocity = nullptr; g_capturedVelocityMeta = {}; changed = true; }
    if (changed) PublishCapturedAttachmentsLocked();
}

inline void RestoreDX12GameState(DX12CmdListSlot* slot, void* commandList); // fwd (defined below)

inline void RestoreDX12GameState(DX12CmdListSlot* slot, void* commandList) {
    if (!slot || !commandList) return;
    {
        std::lock_guard<std::mutex> lock(slot->heapMutex);
        if (g_Original_D3D12SetDescriptorHeaps && slot->lastNumDescriptorHeaps > 0) {
            g_Original_D3D12SetDescriptorHeaps(commandList, slot->lastNumDescriptorHeaps, slot->lastDescriptorHeaps);
        }
        if (slot->hasComputeRootState) {
            if (g_Original_D3D12SetComputeRoot32BitConstants && slot->lastComputeRootConstantsCount > 0) {
                g_Original_D3D12SetComputeRoot32BitConstants(commandList, 0u,
                    slot->lastComputeRootConstantsCount, slot->lastComputeRootConstants,
                    slot->lastComputeRootConstantsSrcOffset);
            }
            if (g_Original_D3D12SetComputeRootDescriptorTable) {
                for (uint32_t i = 0; i < 4u; ++i) {
                    if (slot->lastComputeRootTables[i] != 0) {
                        g_Original_D3D12SetComputeRootDescriptorTable(commandList, i, slot->lastComputeRootTables[i]);
                    }
                }
            }
            if (g_Original_D3D12SetComputeRootConstantBufferView) {
                for (uint32_t i = 0; i < 4u; ++i) {
                    if (slot->lastComputeRootCbv[i] != 0) {
                        g_Original_D3D12SetComputeRootConstantBufferView(commandList, i, slot->lastComputeRootCbv[i]);
                    }
                }
            }
        }
        if (slot->hasViewportState) {
            if (g_Original_D3D12RSSetViewports && slot->lastNumViewports > 0) {
                g_Original_D3D12RSSetViewports(commandList, slot->lastNumViewports, slot->lastViewports);
            }
            if (g_Original_D3D12RSSetScissorRects && slot->lastNumScissors > 0) {
                g_Original_D3D12RSSetScissorRects(commandList, slot->lastNumScissors, slot->lastScissors);
            }
        }
    }
    void* pso = slot->lastPipelineState.load(std::memory_order_acquire);
    if (pso && g_Original_D3D12SetPipelineState) {
        g_Original_D3D12SetPipelineState(commandList, pso);
    }
    void* gfxSig = slot->lastGraphicsRootSig.load(std::memory_order_acquire);
    if (gfxSig && g_Original_D3D12SetGraphicsRootSignature) {
        g_Original_D3D12SetGraphicsRootSignature(commandList, gfxSig);
    }
    void* compSig = slot->lastComputeRootSig.load(std::memory_order_acquire);
    if (compSig && g_Original_D3D12SetComputeRootSignature) {
        g_Original_D3D12SetComputeRootSignature(commandList, compSig);
    }
}

} // namespace

void RestoreDX12GameCommandListState(void* commandList) {
#if defined(_WIN32)
    if (!commandList) return;
    DX12CmdListSlot* slot = FindDX12Slot(commandList);
    if (slot) {
        RestoreDX12GameState(slot, commandList);
    }
#else
    (void)commandList;
#endif
}

namespace {

ULONG __stdcall Hooked_IUnknownRelease(void* obj) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_IUnknownRelease) return 0;
    const unsigned long result = g_Original_IUnknownRelease(obj);
    if (result == 0u && obj) {
        try {
            OnResourceFullyReleased(obj);
        } catch (...) {
        }
    }
    return result;
}

long __stdcall Hooked_D3D12CreateCommittedResource(void* device, const void* pHeapProperties, unsigned int heapFlags,
                                                    const void* pDesc, unsigned int initialState,
                                                    const void* pOptimizedClearValue, const GUID* riid, void** ppvObject) {
    if (!g_Original_D3D12CreateCommittedResource) return kHResultFail;
    const long result = g_Original_D3D12CreateCommittedResource(device, pHeapProperties, heapFlags, pDesc,
                                                                initialState, pOptimizedClearValue, riid, ppvObject);
    if (result >= 0 && ppvObject && *ppvObject && pDesc) {
        try {
            const auto* desc = static_cast<const MinimalDx12ResourceDesc*>(pDesc);
            DX12ResourceMeta meta{};
            meta.width = static_cast<uint32_t>(desc->Width);
            meta.height = desc->Height;
            meta.format = desc->Format;
            meta.samples = desc->SampleCount;
            meta.flags = desc->Flags;
            auto& rtm = RenderTargetManager::Get();
            rtm.RecordDX12ResourceMetadata(*ppvObject, meta);
            rtm.RecordDX12ResourceCreate(*ppvObject, initialState);
        } catch (...) {
        }
    }
    return result;
}

long __stdcall Hooked_D3D12CreatePlacedResource(void* device, void* pHeap, uint64_t heapOffset, const void* pDesc,
                                                 unsigned int initialState, const void* pOptimizedClearValue,
                                                 const GUID* riid, void** ppvObject) {
    if (!g_Original_D3D12CreatePlacedResource) return kHResultFail;
    const long result = g_Original_D3D12CreatePlacedResource(device, pHeap, heapOffset, pDesc, initialState,
                                                             pOptimizedClearValue, riid, ppvObject);
    if (result >= 0 && ppvObject && *ppvObject && pDesc) {
        try {
            const auto* desc = static_cast<const MinimalDx12ResourceDesc*>(pDesc);
            DX12ResourceMeta meta{};
            meta.width = static_cast<uint32_t>(desc->Width);
            meta.height = desc->Height;
            meta.format = desc->Format;
            meta.samples = desc->SampleCount;
            meta.flags = desc->Flags;
            auto& rtm = RenderTargetManager::Get();
            rtm.RecordDX12ResourceMetadata(*ppvObject, meta);
            rtm.RecordDX12ResourceCreate(*ppvObject, initialState);
        } catch (...) {
        }
    }
    return result;
}

namespace {
inline bool Dx12IsHdrColorFormat(uint32_t fmt) {
    switch (fmt) {
        case dxgi_format::kR16G16B16A16Typeless:
        case dxgi_format::kR16G16B16A16Float:
        case dxgi_format::kR11G11B10Float:
        case dxgi_format::kR8G8B8A8Unorm:
        case dxgi_format::kR8G8B8A8UnormSrgb:
        case dxgi_format::kB8G8R8A8Unorm:
        case dxgi_format::kB8G8R8A8UnormSrgb:
        case dxgi_format::kR10G10B10A2Unorm:
            return true;
        default:
            return false;
    }
}

inline void TryCaptureRenderTarget(void* resource, bool isDepth) {
    if (!resource) return;
    auto& rtm = RenderTargetManager::Get();
    DX12ResourceMeta meta{};
    if (!rtm.LookupDX12ResourceMetadata(resource, meta)) return;
    const auto dims = rtm.GetDimensions();
    if (!IsDx12MsaaAttachmentCandidate(meta.width, meta.height, meta.samples, dims.fullWidth, dims.fullHeight)) {
        return;
    }
    if (isDepth) {
        if (DxgiFormatIsDepthTypeless(meta.format)) {
            SetCapturedAttachment(g_capturedDepth, g_capturedDepthMeta, resource, meta);
            static std::atomic<bool> s_loggedDepth{ false };
            if (!s_loggedDepth.exchange(true, std::memory_order_relaxed)) {
                CBR_LOG_INFO("DX12 captured 2x MSAA depth attachment %p (%ux%u fmt %u samples %u).",
                             resource, meta.width, meta.height, meta.format, meta.samples);
            }
        }
        return;
    }
    if (meta.format == dxgi_format::kR16G16Float || meta.format == dxgi_format::kR16G16Typeless) {
        SetCapturedAttachment(g_capturedVelocity, g_capturedVelocityMeta, resource, meta);
        return;
    }
    if (Dx12IsHdrColorFormat(meta.format)) {
        SetCapturedAttachment(g_capturedColor, g_capturedColorMeta, resource, meta);
        static std::atomic<bool> s_loggedColor{ false };
        if (!s_loggedColor.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_INFO("DX12 captured 2x MSAA color attachment %p (%ux%u fmt %u samples %u).",
                         resource, meta.width, meta.height, meta.format, meta.samples);
        }
        if (IsDx12AttachmentCaptureReady()) {
            static std::atomic<bool> s_loggedReady{ false };
            if (!s_loggedReady.exchange(true, std::memory_order_relaxed)) {
                CBR_LOG_INFO("DX12 attachment capture READY (color+depth identified); reconstruction dispatch armed (fail-open still applies).");
            }
        }
    }
}
} // namespace

void __stdcall Hooked_D3D12CreateRenderTargetView(void* device, void* pResource, const void* pDesc, uint64_t destDescriptor) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (g_Original_D3D12CreateRenderTargetView) {
        g_Original_D3D12CreateRenderTargetView(device, pResource, pDesc, destDescriptor);
    }
    try {
        TryCaptureRenderTarget(pResource, false);
    } catch (...) {
    }
}

void __stdcall Hooked_D3D12CreateDepthStencilView(void* device, void* pResource, const void* pDesc, uint64_t destDescriptor) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (g_Original_D3D12CreateDepthStencilView) {
        g_Original_D3D12CreateDepthStencilView(device, pResource, pDesc, destDescriptor);
    }
    try {
        TryCaptureRenderTarget(pResource, true);
    } catch (...) {
    }
}

long __stdcall Hooked_D3D12CreateGraphicsPipelineState(void* device, const void* pDesc, const GUID* riid, void** ppvObject) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12CreateGraphicsPipelineState) return kHResultFail;
    const long result = g_Original_D3D12CreateGraphicsPipelineState(device, pDesc, riid, ppvObject);
    if (result >= 0) {
        const uint64_t count = g_dx12GraphicsPsoCount.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (count == 1u) {
            CBR_LOG_INFO("DX12 CreateGraphicsPipelineState observed (observation-only hook; sample-count forcing deferred, Strategy A viewport shift is the active jitter path).");
        }
    }
    return result;
}

void __stdcall Hooked_D3D12ResourceBarrier(void* commandList, unsigned int numBarriers, const void* pBarriers) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (pBarriers && numBarriers > 0u && CBREngine::Get().IsEnabled()) {
        try {
            const auto* barriers = static_cast<const MinimalDx12Barrier*>(pBarriers);
            auto& rtm = RenderTargetManager::Get();
            for (unsigned int i = 0; i < numBarriers; ++i) {
                if (barriers[i].Type == 0u && barriers[i].pResource) { // TRANSITION
                    rtm.RecordDX12ResourceBarrier(barriers[i].pResource, barriers[i].Subresource,
                                                  barriers[i].StateAfter, barriers[i].Flags);
                }
            }
        } catch (...) {
        }
    }
    if (g_Original_D3D12ResourceBarrier) {
        g_Original_D3D12ResourceBarrier(commandList, numBarriers, pBarriers);
    }
}

long __stdcall Hooked_D3D12Close(void* commandList) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (commandList && CBREngine::Get().IsEnabled() && IsDx12AttachmentCaptureReady()) {
        try {
            DX12CmdListSlot* slot = FindDX12Slot(commandList);
            const bool capturedActive = RenderTargetManager::Get().GetDX12CapturedAttachments().valid;
            if (slot && (slot->viewportDownscaled.load(std::memory_order_acquire) || capturedActive) &&
                slot->drawCount.load(std::memory_order_acquire) >= 250u) {
                CBREngine::Get().OnScenePassEnd(commandList);
                RestoreDX12GameState(slot, commandList);
                ReleaseDX12Slot(commandList);
            }
        } catch (...) {
        }
    }
    return g_Original_D3D12Close ? g_Original_D3D12Close(commandList) : kHResultFail;
}

void __stdcall Hooked_D3D12ExecuteCommandLists(void* commandQueue, unsigned int numCommandLists, void* const* ppCommandLists) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    bool isDirectQueue = false;
    if (commandQueue && CBREngine::Get().IsEnabled()) {
        try {
            // Only the DIRECT queue owns scene command lists; COPY/COMPUTE
            // queues are ignored for device capture and fence signalling.
            {
                typedef MinimalD3D12CommandQueueDesc* (__stdcall *PFN_GetDesc)(void*, MinimalD3D12CommandQueueDesc*);
                MinimalD3D12CommandQueueDesc queueDesc{};
                void** queueVmt = *reinterpret_cast<void***>(commandQueue);
                if (queueVmt && queueVmt[18]) {
                    reinterpret_cast<PFN_GetDesc>(queueVmt[18])(commandQueue, &queueDesc);
                    isDirectQueue = (queueDesc.Type == 0u); // D3D12_COMMAND_LIST_TYPE_DIRECT
                }
            }
            if (isDirectQueue) {
                // Capture the live ID3D12Device from the game's command queue on first execution (Item H-02 / H-03)
                if (!g_liveD3D12Device.load(std::memory_order_acquire) || !RenderTargetManager::Get().AreDX12ResourcesCreated()) {
                    std::lock_guard<std::mutex> initLock(g_dx12InitMutex);
                    if (!g_liveD3D12Device.load(std::memory_order_acquire) || !RenderTargetManager::Get().AreDX12ResourcesCreated()) {
                        static const GUID kIID_ID3D12Device =
                            { 0x189819f1, 0x1db6, 0x4b57, { 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7 } };
                        void* liveDev = nullptr;
                        typedef HRESULT (__stdcall *PFN_GetDevice)(void*, const GUID&, void**);
                        if (SUCCEEDED(CallVmt<PFN_GetDevice>(commandQueue, D3D12Vmt::CommandQueue::GetDevice, kIID_ID3D12Device, &liveDev)) && liveDev) {
                            void* prevDev = g_liveD3D12Device.load(std::memory_order_acquire);
                            if (prevDev != liveDev || !RenderTargetManager::Get().AreDX12ResourcesCreated()) {
                                if (prevDev != liveDev) {
                                    g_liveD3D12Device.store(liveDev, std::memory_order_release);
                                    if (prevDev) {
                                        ReleaseCom(prevDev);
                                    }
                                } else {
                                    ReleaseCom(liveDev);
                                }
                                if (RenderTargetManager::Get().CreateDX12Resources(liveDev)) {
                                    ReconstructionPass::Get().InitializeDX12(liveDev);
                                }
                            } else {
                                ReleaseCom(liveDev);
                            }
                        }
                    }
                }

                // Retry FSR 2 DX12 hook installation (throttled): the FSR 2
                // runtime DLL loads after the plugin/queue in many titles.
                static std::atomic<uint32_t> s_fsr2RetryCounter{ 0 };
                if ((s_fsr2RetryCounter.fetch_add(1, std::memory_order_relaxed) % 180u) == 0u) {
                    InstallFsr2Hooks();
                }
            }

            if (ppCommandLists && numCommandLists > 0) {
                for (unsigned int i = 0; i < numCommandLists; ++i) {
                    ReleaseDX12Slot(ppCommandLists[i]);
                }
            }
        } catch (...) {
        }
    }

    if (g_Original_D3D12ExecuteCommandLists) {
        g_Original_D3D12ExecuteCommandLists(commandQueue, numCommandLists, ppCommandLists);
    }

    if (isDirectQueue && commandQueue && CBREngine::Get().IsEnabled()) {
        try {
            ReconstructionPass::Get().NoteDX12QueueSubmission(commandQueue, CBREngine::Get().GetCurrentFrameIndex());
        } catch (...) {
        }
    }
}

void __stdcall Hooked_D3D12RSSetViewports(void* commandList, unsigned int numViewports, const void* pViewports) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12RSSetViewports) return;

    if (!IsDx12AttachmentCaptureReady() || !pViewports || numViewports == 0 || !CBREngine::Get().IsEnabled()) {
        g_Original_D3D12RSSetViewports(commandList, numViewports, pViewports);
        return;
    }

    MinimalD3D12Viewport firstVp{};
    std::memcpy(&firstVp, pViewports, sizeof(firstVp));
    // Track the GAME viewport before any rewrite (restored after dispatch).
    {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            const uint32_t count = (numViewports > 4u) ? 4u : numViewports;
            slot->lastNumViewports = count;
            const auto* src = static_cast<const MinimalD3D12Viewport*>(pViewports);
            for (uint32_t i = 0; i < count; ++i) slot->lastViewports[i] = src[i];
            slot->hasViewportState = true;
        }
    }
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (numViewports == 1 &&
        std::isfinite(firstVp.Width) && std::isfinite(firstVp.Height) &&
        firstVp.Width > 0.0f && firstVp.Height > 0.0f &&
        !CBREngine::Get().HasDispatchedThisFrame() &&
        RenderTargetManager::Get().IsTargetInterceptCandidate(
            static_cast<uint32_t>(firstVp.Width),
            static_cast<uint32_t>(firstVp.Height),
            0)) {
        const auto config = CBREngine::Get().GetCachedFrameConfig();
        const uint32_t currentFrame = CBREngine::Get().GetCurrentFrameIndex();
        if (config.samplingStrategy == SamplingStrategy::StrategyA && config.jitterDirection != 0) {
            PatternScanner::UpdateCameraJitter(currentFrame, false);
        }
        // H-03: projection-only matrix must not be fed to the shader as ViewProj (see hooks_vulkan.cpp).

        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            slot->viewportDownscaled.store(true, std::memory_order_release);
        }

        firstVp.Width = static_cast<float>(dims.quarterWidth);
        firstVp.Height = static_cast<float>(dims.quarterHeight);
        if (config.samplingStrategy == SamplingStrategy::StrategyA &&
            config.jitterDirection != 0 &&
            PatternScanner::GetCameraProjectionMatrix() == nullptr) {
            firstVp.TopLeftX += JitterManager::Get().GetQuarterViewportShiftX(currentFrame);
        }

        g_Original_D3D12RSSetViewports(commandList, 1, &firstVp);
        return;
    } else if (numViewports > 1) {
        static std::atomic<bool> s_warnedMultiVp{ false };
        if (!s_warnedMultiVp.exchange(true, std::memory_order_relaxed)) {
            CBR_LOG_WARN("HooksDX12: multi-viewport RSSetViewports(%u) skipped (M-04).", numViewports);
        }
    }

    g_Original_D3D12RSSetViewports(commandList, numViewports, pViewports);
}

void __stdcall Hooked_D3D12RSSetScissorRects(void* commandList, unsigned int numRects, const void* pRects) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (!g_Original_D3D12RSSetScissorRects) return;

    if (!IsDx12AttachmentCaptureReady() || !pRects || numRects == 0 || !CBREngine::Get().IsEnabled()) {
        g_Original_D3D12RSSetScissorRects(commandList, numRects, pRects);
        return;
    }

    MinimalD3D12Rect firstRect{};
    std::memcpy(&firstRect, pRects, sizeof(firstRect));
    // Track the GAME scissor before any rewrite (restored after dispatch).
    {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            const uint32_t count = (numRects > 4u) ? 4u : numRects;
            slot->lastNumScissors = count;
            const auto* src = static_cast<const MinimalD3D12Rect*>(pRects);
            for (uint32_t i = 0; i < count; ++i) slot->lastScissors[i] = src[i];
            slot->hasViewportState = true;
        }
    }
    const uint32_t width = (firstRect.right > firstRect.left) ? static_cast<uint32_t>(firstRect.right - firstRect.left) : 0u;
    const uint32_t height = (firstRect.bottom > firstRect.top) ? static_cast<uint32_t>(firstRect.bottom - firstRect.top) : 0u;
    const auto dims = RenderTargetManager::Get().GetDimensions();
    if (numRects == 1 &&
        !CBREngine::Get().HasDispatchedThisFrame() &&
        RenderTargetManager::Get().IsTargetInterceptCandidate(width, height, 0)) {
        firstRect.right = firstRect.left + static_cast<int32_t>(dims.quarterWidth);
        firstRect.bottom = firstRect.top + static_cast<int32_t>(dims.quarterHeight);
        g_Original_D3D12RSSetScissorRects(commandList, 1, &firstRect);
        return;
    }

    g_Original_D3D12RSSetScissorRects(commandList, numRects, pRects);
}

void __stdcall Hooked_D3D12SetPipelineState(void* commandList, void* pPipelineState) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled() && commandList) {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            slot->lastPipelineState.store(pPipelineState, std::memory_order_release);
        }
    }
    if (g_Original_D3D12SetPipelineState) {
        g_Original_D3D12SetPipelineState(commandList, pPipelineState);
    }
}

void __stdcall Hooked_D3D12SetDescriptorHeaps(void* commandList, unsigned int numDescriptorHeaps, void* const* ppDescriptorHeaps) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled() && commandList) {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            const uint32_t count = (numDescriptorHeaps > 8u) ? 8u : numDescriptorHeaps;
            slot->lastNumDescriptorHeaps = count;
            for (uint32_t i = 0; i < count; ++i) {
                slot->lastDescriptorHeaps[i] = ppDescriptorHeaps ? ppDescriptorHeaps[i] : nullptr;
            }
            slot->hasHeapState.store(count > 0u, std::memory_order_release);
        }
    }
    if (g_Original_D3D12SetDescriptorHeaps) {
        g_Original_D3D12SetDescriptorHeaps(commandList, numDescriptorHeaps, ppDescriptorHeaps);
    }
}

void __stdcall Hooked_D3D12SetComputeRootSignature(void* commandList, void* pRootSignature) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled() && commandList) {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            slot->lastComputeRootSig.store(pRootSignature, std::memory_order_release);
        }
    }
    if (g_Original_D3D12SetComputeRootSignature) {
        g_Original_D3D12SetComputeRootSignature(commandList, pRootSignature);
    }
}

void __stdcall Hooked_D3D12SetComputeRootDescriptorTable(void* commandList, uint32_t rootParameterIndex, uint64_t descriptorHandle) {
    if (CBREngine::Get().IsEnabled() && commandList && rootParameterIndex < 4u) {
        if (DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList)) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            slot->lastComputeRootTables[rootParameterIndex] = descriptorHandle;
            slot->hasComputeRootState = true;
        }
    }
    if (g_Original_D3D12SetComputeRootDescriptorTable) {
        g_Original_D3D12SetComputeRootDescriptorTable(commandList, rootParameterIndex, descriptorHandle);
    }
}

void __stdcall Hooked_D3D12SetComputeRoot32BitConstants(void* commandList, uint32_t rootParameterIndex, uint32_t num32BitValuesToSet, const void* pSrcData, uint32_t destOffsetIn32BitValues) {
    if (CBREngine::Get().IsEnabled() && commandList && rootParameterIndex == 0u && pSrcData) {
        if (DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList)) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            const uint32_t count = (num32BitValuesToSet > 32u) ? 32u : num32BitValuesToSet;
            slot->lastComputeRootConstantsCount = count;
            slot->lastComputeRootConstantsSrcOffset = destOffsetIn32BitValues;
            std::memcpy(slot->lastComputeRootConstants, pSrcData, static_cast<size_t>(count) * sizeof(uint32_t));
            slot->hasComputeRootState = true;
        }
    }
    if (g_Original_D3D12SetComputeRoot32BitConstants) {
        g_Original_D3D12SetComputeRoot32BitConstants(commandList, rootParameterIndex, num32BitValuesToSet, pSrcData, destOffsetIn32BitValues);
    }
}

void __stdcall Hooked_D3D12SetComputeRootConstantBufferView(void* commandList, uint32_t rootParameterIndex, uint64_t bufferLocation) {
    if (CBREngine::Get().IsEnabled() && commandList && rootParameterIndex < 4u) {
        if (DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList)) {
            std::lock_guard<std::mutex> lock(slot->heapMutex);
            slot->lastComputeRootCbv[rootParameterIndex] = bufferLocation;
            slot->hasComputeRootState = true;
        }
    }
    if (g_Original_D3D12SetComputeRootConstantBufferView) {
        g_Original_D3D12SetComputeRootConstantBufferView(commandList, rootParameterIndex, bufferLocation);
    }
}

void __stdcall Hooked_D3D12SetGraphicsRootSignature(void* commandList, void* pRootSignature) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled() && commandList) {
        DX12CmdListSlot* slot = GetOrCreateDX12Slot(commandList);
        if (slot) {
            slot->lastGraphicsRootSig.store(pRootSignature, std::memory_order_release);
        }
    }
    if (g_Original_D3D12SetGraphicsRootSignature) {
        g_Original_D3D12SetGraphicsRootSignature(commandList, pRootSignature);
    }
}

void __stdcall Hooked_D3D12OMSetRenderTargets(void* commandList, unsigned int numRTDescriptors, const void* pRTDescriptors, int rtsSingleHandleToRange, const void* pDepthDescriptor) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled() && commandList) {
        try {
            // If an intercepted scene pass just finished drawing on this open command list and is now switching targets,
            // inject CBR compute reconstruction before downstream post-processing / UI targets bind (Item H-02).
            DX12CmdListSlot* slot = FindDX12Slot(commandList);
            const bool capturedActive = RenderTargetManager::Get().GetDX12CapturedAttachments().valid;
            if (slot && (slot->viewportDownscaled.load(std::memory_order_acquire) || capturedActive) &&
                slot->drawCount.load(std::memory_order_acquire) >= 250u) {

                if (IsDx12AttachmentCaptureReady()) {
                    try {
                        CBREngine::Get().OnScenePassEnd(commandList);
                        RestoreDX12GameState(slot, commandList);
                    } catch (...) {
                    }
                }

                ReleaseDX12Slot(commandList);
            }
        } catch (...) {
        }
    }

    if (g_Original_D3D12OMSetRenderTargets) {
        g_Original_D3D12OMSetRenderTargets(commandList, numRTDescriptors, pRTDescriptors, rtsSingleHandleToRange, pDepthDescriptor);
    }
}

void __stdcall Hooked_D3D12DrawInstanced(void* commandList, unsigned int vertexCount, unsigned int instanceCount, unsigned int startVertex, unsigned int startInstance) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled()) {
        DX12CmdListSlot* slot = FindDX12Slot(commandList);
        if (slot) {
            slot->drawCount.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (g_Original_D3D12DrawInstanced) {
        g_Original_D3D12DrawInstanced(commandList, vertexCount, instanceCount, startVertex, startInstance);
    }
}

void __stdcall Hooked_D3D12DrawIndexedInstanced(void* commandList, unsigned int indexCount, unsigned int instanceCount, unsigned int startIndex, int baseVertex, unsigned int startInstance) {
    ScopedDx12HookGuard hookGuard; // P0-6 in-flight tracking
    if (CBREngine::Get().IsEnabled()) {
        DX12CmdListSlot* slot = FindDX12Slot(commandList);
        if (slot) {
            slot->drawCount.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (g_Original_D3D12DrawIndexedInstanced) {
        g_Original_D3D12DrawIndexedInstanced(commandList, indexCount, instanceCount, startIndex, baseVertex, startInstance);
    }
}
#endif

} // namespace

bool HookManager::InstallDX12Hooks() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex); // P0-6/#54: serialize vs Shutdown/MH_Uninitialize
#if defined(_WIN32)
    HMODULE d3d12Module = GetModuleHandleA("d3d12.dll");
    HMODULE dxgiModule  = GetModuleHandleA("dxgi.dll");

    if (!d3d12Module || !dxgiModule) {
        static std::atomic<bool> s_warnedMissing{ false };
        if (!s_warnedMissing.exchange(true)) {
            CBR_LOG_WARN("d3d12.dll or dxgi.dll not yet loaded. Deferring DX12 hooks.");
        }
        return false;
    }

    MH_STATUS mhStatus = MH_OK;

    typedef HRESULT (WINAPI *PFN_D3D12CreateDevice)(IUnknown*, int, REFIID, void**);
    typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void**);

    auto pfnD3D12CreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(
        reinterpret_cast<void*>(GetProcAddress(d3d12Module, "D3D12CreateDevice")));
    auto pfnCreateDXGIFactory1 = reinterpret_cast<PFN_CreateDXGIFactory1>(
        reinterpret_cast<void*>(GetProcAddress(dxgiModule, "CreateDXGIFactory1")));

    if (!pfnD3D12CreateDevice || !pfnCreateDXGIFactory1) {
        CBR_LOG_WARN("Failed to resolve D3D12CreateDevice or CreateDXGIFactory1.");
        return false;
    }

    // Create a temporary hidden dummy window to create dummy swapchain
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "CBR_DX12DummyWindow";
    WNDCLASSA existingClass{};
    if (!GetClassInfoA(wc.hInstance, wc.lpszClassName, &existingClass)) {
        RegisterClassA(&wc);
    }

    HWND dummyHwnd = CreateWindowExA(0, wc.lpszClassName, "CBR_DX12Dummy", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyHwnd) {
        UnregisterClassA(wc.lpszClassName, wc.hInstance);
        return false;
    }

    static const GUID kIID_ID3D12Device =
        { 0x189819f1, 0x1db6, 0x4b57, { 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7 } };
    static const GUID kIID_ID3D12CommandQueue =
        { 0x0ec870a6, 0x5d7e, 0x4c22, { 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed } };
    static const GUID kIID_ID3D12CommandAllocator =
        { 0x6102dee4, 0xaf59, 0x4b09, { 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24 } };
    static const GUID kIID_ID3D12GraphicsCommandList =
        { 0x5b160d0f, 0xac1b, 0x4185, { 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55 } };
    static const GUID kIID_IDXGIFactory1 =
        { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };

    void* d3d12Device = nullptr;
    HRESULT hr = pfnD3D12CreateDevice(nullptr, 0xb000 /* D3D_FEATURE_LEVEL_11_0 */, kIID_ID3D12Device, &d3d12Device);
    if (FAILED(hr) || !d3d12Device) {
        DestroyWindow(dummyHwnd);
        UnregisterClassA(wc.lpszClassName, wc.hInstance);
        return false;
    }

    // VMT index 8 on ID3D12Device: CreateCommandQueue
    typedef HRESULT (__stdcall *PFN_CreateCommandQueue)(void*, const MinimalD3D12CommandQueueDesc*, const GUID&, void**);
    MinimalD3D12CommandQueueDesc queueDesc{};
    queueDesc.Type = 0; // D3D12_COMMAND_LIST_TYPE_DIRECT
    void* cmdQueue = nullptr;
    hr = CallVmt<PFN_CreateCommandQueue>(d3d12Device, D3D12Vmt::Device::CreateCommandQueue, &queueDesc, kIID_ID3D12CommandQueue, &cmdQueue);

    // Create temporary allocator & graphics command list for VMT hooking (Item H-02)
    typedef HRESULT (__stdcall *PFN_CreateCommandAllocator)(void*, unsigned int, const GUID&, void**);
    typedef HRESULT (__stdcall *PFN_CreateCommandList)(void*, unsigned int, unsigned int, void*, void*, const GUID&, void**);
    void* cmdAllocator = nullptr;
    void* cmdList = nullptr;
    if (SUCCEEDED(CallVmt<PFN_CreateCommandAllocator>(d3d12Device, D3D12Vmt::Device::CreateCommandAllocator, 0u, kIID_ID3D12CommandAllocator, &cmdAllocator)) && cmdAllocator) {
        if (SUCCEEDED(CallVmt<PFN_CreateCommandList>(d3d12Device, D3D12Vmt::Device::CreateCommandList, 0u, 0u, cmdAllocator, nullptr, kIID_ID3D12GraphicsCommandList, &cmdList)) && cmdList) {
            typedef HRESULT (__stdcall *PFN_CloseCmdList)(void*);
            CallVmt<PFN_CloseCmdList>(cmdList, D3D12Vmt::CommandList::Close);
        }
    }

    void* dxgiFactory = nullptr;
    hr = pfnCreateDXGIFactory1(kIID_IDXGIFactory1, &dxgiFactory);

    void* swapChain = nullptr;
    if (SUCCEEDED(hr) && dxgiFactory && cmdQueue) {
        MinimalDxgiSwapChainDesc scDesc{};
        scDesc.BufferDesc.Width = 100;
        scDesc.BufferDesc.Height = 100;
        scDesc.BufferDesc.Format = 28; // DXGI_FORMAT_R8G8B8A8_UNORM
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = 0x00000020; // DXGI_USAGE_RENDER_TARGET_OUTPUT
        scDesc.BufferCount = 2;
        scDesc.OutputWindow = dummyHwnd;
        scDesc.Windowed = TRUE;
        scDesc.SwapEffect = 4; // DXGI_SWAP_EFFECT_FLIP_DISCARD

        // VMT index 10 on IDXGIFactory1: CreateSwapChain
        typedef HRESULT (__stdcall *PFN_CreateSwapChain)(void*, void*, const MinimalDxgiSwapChainDesc*, void**);
        hr = CallVmt<PFN_CreateSwapChain>(dxgiFactory, D3D12Vmt::Factory::CreateSwapChain, cmdQueue, &scDesc, &swapChain);
    }

    auto installVmtHook = [&](void* target, void* detour, void** original, const char* name) -> bool {
        if (!target) return false;
        {
            // Retry guard (mirrors Vulkan): if WE already installed this
            // target, ALREADY_CREATED would leave *original pointing at the
            // bare target and our detour would call itself. Re-enable only.
            std::lock_guard<std::mutex> trackedLock(g_dx12HookMutex);
            for (void* existing : g_HookedDX12Targets) {
                if (existing == target) {
                    MH_EnableHook(target);
                    return true;
                }
            }
        }
        mhStatus = MH_CreateHook(target, detour, original);
        if (mhStatus == MH_OK || mhStatus == MH_ERROR_ALREADY_CREATED) {
            // Defect #88 (mirrors Vulkan M-13): another overlay may have
            // created the hook first; MH_CreateHook then does not write
            // ppOriginal. Fall back to the bare target so wrappers call the
            // real function instead of dereferencing null and dropping game
            // calls (Present returning E_FAIL, dropped Draw/RSSet calls).
            if (original && !*original) *original = target;
            MH_EnableHook(target);
            {
                std::lock_guard<std::mutex> lock(g_dx12HookMutex);
                bool alreadyTracked = false;
                for (void* existing : g_HookedDX12Targets) {
                    if (existing == target) { alreadyTracked = true; break; }
                }
                if (!alreadyTracked) {
                    g_HookedDX12Targets.push_back(target);
                }
            }
            CBR_LOG_INFO("MinHook: Successfully detoured %s (at 0x%p).", name, target);
            return true;
        }
        return false;
    };

    bool hooked = false;
    if (SUCCEEDED(hr) && swapChain) {
        void** swapChainVmt = *reinterpret_cast<void***>(swapChain);
        hooked |= installVmtHook(swapChainVmt[D3D12Vmt::SwapChain::Present],       reinterpret_cast<LPVOID>(&Hooked_D3D12Present),       reinterpret_cast<LPVOID*>(&g_Original_D3D12Present),       "IDXGISwapChain::Present[8]");
        hooked |= installVmtHook(swapChainVmt[D3D12Vmt::SwapChain::Present1],      reinterpret_cast<LPVOID>(&Hooked_D3D12Present1),      reinterpret_cast<LPVOID*>(&g_Original_D3D12Present1),      "IDXGISwapChain1::Present1[22]");
        installVmtHook(swapChainVmt[D3D12Vmt::SwapChain::ResizeBuffers],           reinterpret_cast<LPVOID>(&Hooked_D3D12ResizeBuffers), reinterpret_cast<LPVOID*>(&g_Original_D3D12ResizeBuffers), "IDXGISwapChain::ResizeBuffers[13]");
        if (swapChainVmt[D3D12Vmt::SwapChain::ResizeBuffers1]) {
            installVmtHook(swapChainVmt[D3D12Vmt::SwapChain::ResizeBuffers1],       reinterpret_cast<LPVOID>(&Hooked_D3D12ResizeBuffers1), reinterpret_cast<LPVOID*>(&g_Original_D3D12ResizeBuffers1), "IDXGISwapChain3::ResizeBuffers1[39]");
        }
    }

    if (hooked && cmdQueue) {
        void** queueVmt = *reinterpret_cast<void***>(cmdQueue);
        if (queueVmt) {
            installVmtHook(queueVmt[D3D12Vmt::CommandQueue::ExecuteCommandLists], reinterpret_cast<LPVOID>(&Hooked_D3D12ExecuteCommandLists), reinterpret_cast<LPVOID*>(&g_Original_D3D12ExecuteCommandLists), "ID3D12CommandQueue::ExecuteCommandLists[10]");
        }
    }

    if (hooked && cmdList) {
        void** listVmt = *reinterpret_cast<void***>(cmdList);
        if (listVmt) {
            installVmtHook(listVmt[D3D12Vmt::CommandList::Reset],                         reinterpret_cast<LPVOID>(&Hooked_D3D12CommandListReset),         reinterpret_cast<LPVOID*>(&g_Original_D3D12CommandListReset),         "ID3D12GraphicsCommandList::Reset[10]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::DrawInstanced],                reinterpret_cast<LPVOID>(&Hooked_D3D12DrawInstanced),                reinterpret_cast<LPVOID*>(&g_Original_D3D12DrawInstanced),                "ID3D12GraphicsCommandList::DrawInstanced[12]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::DrawIndexedInstanced],         reinterpret_cast<LPVOID>(&Hooked_D3D12DrawIndexedInstanced),         reinterpret_cast<LPVOID*>(&g_Original_D3D12DrawIndexedInstanced),         "ID3D12GraphicsCommandList::DrawIndexedInstanced[13]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::RSSetViewports],               reinterpret_cast<LPVOID>(&Hooked_D3D12RSSetViewports),               reinterpret_cast<LPVOID*>(&g_Original_D3D12RSSetViewports),               "ID3D12GraphicsCommandList::RSSetViewports[21]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::RSSetScissorRects],            reinterpret_cast<LPVOID>(&Hooked_D3D12RSSetScissorRects),            reinterpret_cast<LPVOID*>(&g_Original_D3D12RSSetScissorRects),            "ID3D12GraphicsCommandList::RSSetScissorRects[22]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetPipelineState],            reinterpret_cast<LPVOID>(&Hooked_D3D12SetPipelineState),            reinterpret_cast<LPVOID*>(&g_Original_D3D12SetPipelineState),            "ID3D12GraphicsCommandList::SetPipelineState[25]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetDescriptorHeaps],          reinterpret_cast<LPVOID>(&Hooked_D3D12SetDescriptorHeaps),          reinterpret_cast<LPVOID*>(&g_Original_D3D12SetDescriptorHeaps),          "ID3D12GraphicsCommandList::SetDescriptorHeaps[28]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetComputeRootSignature],      reinterpret_cast<LPVOID>(&Hooked_D3D12SetComputeRootSignature),      reinterpret_cast<LPVOID*>(&g_Original_D3D12SetComputeRootSignature),      "ID3D12GraphicsCommandList::SetComputeRootSignature[29]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetGraphicsRootSignature],     reinterpret_cast<LPVOID>(&Hooked_D3D12SetGraphicsRootSignature),     reinterpret_cast<LPVOID*>(&g_Original_D3D12SetGraphicsRootSignature),     "ID3D12GraphicsCommandList::SetGraphicsRootSignature[30]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetComputeRootDescriptorTable], reinterpret_cast<LPVOID>(&Hooked_D3D12SetComputeRootDescriptorTable), reinterpret_cast<LPVOID*>(&g_Original_D3D12SetComputeRootDescriptorTable), "ID3D12GraphicsCommandList::SetComputeRootDescriptorTable[31]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetComputeRoot32BitConstants],  reinterpret_cast<LPVOID>(&Hooked_D3D12SetComputeRoot32BitConstants),  reinterpret_cast<LPVOID*>(&g_Original_D3D12SetComputeRoot32BitConstants),  "ID3D12GraphicsCommandList::SetComputeRoot32BitConstants[35]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::SetComputeRootConstantBufferView], reinterpret_cast<LPVOID>(&Hooked_D3D12SetComputeRootConstantBufferView), reinterpret_cast<LPVOID*>(&g_Original_D3D12SetComputeRootConstantBufferView), "ID3D12GraphicsCommandList::SetComputeRootConstantBufferView[37]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::OMSetRenderTargets],           reinterpret_cast<LPVOID>(&Hooked_D3D12OMSetRenderTargets),           reinterpret_cast<LPVOID*>(&g_Original_D3D12OMSetRenderTargets),           "ID3D12GraphicsCommandList::OMSetRenderTargets[46]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::Close],                         reinterpret_cast<LPVOID>(&Hooked_D3D12Close),                         reinterpret_cast<LPVOID*>(&g_Original_D3D12Close),                         "ID3D12GraphicsCommandList::Close[9]");
            installVmtHook(listVmt[D3D12Vmt::CommandList::ResourceBarrier],               reinterpret_cast<LPVOID>(&Hooked_D3D12ResourceBarrier),               reinterpret_cast<LPVOID*>(&g_Original_D3D12ResourceBarrier),               "ID3D12GraphicsCommandList::ResourceBarrier[26]");
        }
    }

    // Device creation hooks (Phase 4 capture + Phase 1 state tracking).
    // Verified ID3D12Device vtable indices: RTV=20, DSV=21, GPS=10,
    // CreateCommittedResource=27, CreatePlacedResource=29.
    if (d3d12Device) {
        void** deviceVmt = *reinterpret_cast<void***>(d3d12Device);
        if (deviceVmt) {
            if (deviceVmt[D3D12Vmt::Device::CreateCommittedResource]) {
                installVmtHook(deviceVmt[D3D12Vmt::Device::CreateCommittedResource], reinterpret_cast<LPVOID>(&Hooked_D3D12CreateCommittedResource), reinterpret_cast<LPVOID*>(&g_Original_D3D12CreateCommittedResource), "ID3D12Device::CreateCommittedResource[27]");
            }
            if (deviceVmt[D3D12Vmt::Device::CreatePlacedResource]) {
                installVmtHook(deviceVmt[D3D12Vmt::Device::CreatePlacedResource], reinterpret_cast<LPVOID>(&Hooked_D3D12CreatePlacedResource), reinterpret_cast<LPVOID*>(&g_Original_D3D12CreatePlacedResource), "ID3D12Device::CreatePlacedResource[29]");
            }
            if (deviceVmt[D3D12Vmt::Device::CreateRenderTargetView]) {
                installVmtHook(deviceVmt[D3D12Vmt::Device::CreateRenderTargetView], reinterpret_cast<LPVOID>(&Hooked_D3D12CreateRenderTargetView), reinterpret_cast<LPVOID*>(&g_Original_D3D12CreateRenderTargetView), "ID3D12Device::CreateRenderTargetView[20]");
            }
            if (deviceVmt[D3D12Vmt::Device::CreateDepthStencilView]) {
                installVmtHook(deviceVmt[D3D12Vmt::Device::CreateDepthStencilView], reinterpret_cast<LPVOID>(&Hooked_D3D12CreateDepthStencilView), reinterpret_cast<LPVOID*>(&g_Original_D3D12CreateDepthStencilView), "ID3D12Device::CreateDepthStencilView[21]");
            }
            if (deviceVmt[D3D12Vmt::Device::CreateGraphicsPipelineState]) {
                installVmtHook(deviceVmt[D3D12Vmt::Device::CreateGraphicsPipelineState], reinterpret_cast<LPVOID>(&Hooked_D3D12CreateGraphicsPipelineState), reinterpret_cast<LPVOID*>(&g_Original_D3D12CreateGraphicsPipelineState), "ID3D12Device::CreateGraphicsPipelineState[10]");
            }

            // IUnknown::Release observation (slot 2) via a 1x1 dummy resource:
            // cleans tracker/metadata/capture entries when a resource dies.
            typedef HRESULT (__stdcall *PFN_CreateCommitted)(void*, const void*, unsigned int, const MinimalDx12ResourceDesc*, unsigned int, const void*, const GUID&, void**);
            struct MinimalHeapProps { uint32_t Type; uint32_t CPUPageProperty; uint32_t MemoryPoolPreference; uint32_t CreationNodeMask; uint32_t VisibleNodeMask; };
            MinimalHeapProps heapProps{};
            heapProps.Type = 1; // DEFAULT
            heapProps.CreationNodeMask = 1;
            heapProps.VisibleNodeMask = 1;
            MinimalDx12ResourceDesc resDesc{};
            resDesc.Dimension = 3; // TEXTURE2D
            resDesc.Width = 1;
            resDesc.Height = 1;
            resDesc.DepthOrArraySize = 1;
            resDesc.MipLevels = 1;
            resDesc.Format = 41; // R32_FLOAT
            resDesc.SampleCount = 1;
            resDesc.Layout = 0;
            static const GUID kIID_ID3D12ResourceDummy =
                { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
            void* dummyResource = nullptr;
            if (deviceVmt[D3D12Vmt::Device::CreateCommittedResource] &&
                SUCCEEDED(CallVmt<PFN_CreateCommitted>(d3d12Device, D3D12Vmt::Device::CreateCommittedResource,
                                                       &heapProps, 0u, &resDesc, 0x40u /* NON_PIXEL_SR */, nullptr,
                                                       kIID_ID3D12ResourceDummy, &dummyResource)) && dummyResource) {
                void** resourceVmt = *reinterpret_cast<void***>(dummyResource);
                if (resourceVmt && resourceVmt[2]) {
                    installVmtHook(resourceVmt[2], reinterpret_cast<LPVOID>(&Hooked_IUnknownRelease), reinterpret_cast<LPVOID*>(&g_Original_IUnknownRelease), "IUnknown::Release[2] (DX12 resource lifetime)");
                }
                ReleaseCom(dummyResource);
            }
        }
    }

    // Clean up temporary dummy objects
    if (cmdList)      ReleaseCom(cmdList);
    if (cmdAllocator) ReleaseCom(cmdAllocator);
    if (swapChain)    ReleaseCom(swapChain);
    if (dxgiFactory)  ReleaseCom(dxgiFactory);
    if (cmdQueue)     ReleaseCom(cmdQueue);
    if (d3d12Device)  ReleaseCom(d3d12Device);
    if (dummyHwnd) {
        if (!DestroyWindow(dummyHwnd)) {
            CBR_LOG_WARN("HooksDX12: DestroyWindow on dummy window returned error: %lu (Item 92)", GetLastError());
        }
        dummyHwnd = nullptr;
    }
    if (!UnregisterClassA(wc.lpszClassName, wc.hInstance)) {
        CBR_LOG_WARN("HooksDX12: UnregisterClassA returned error: %lu", GetLastError());
    }

    if (hooked) {
        m_dx12Hooked.store(true);
        const bool wantStrategyB = (ConfigManager::Get().GetConfig().samplingStrategy == SamplingStrategy::StrategyB);
        ReconstructionPass::Get().SetForceStrategyA(wantStrategyB);
        if (wantStrategyB) {
            CBR_LOG_WARN("D3D12 does not expose VK_EXT_sample_locations; Strategy B falling back to Strategy A viewport shift.");
        }
        CBR_LOG_INFO("D3D12 interception installed. Attachment capture arms at runtime once matching 2x MSAA color+depth attachments are identified (fail-open until then).");
        return true;
    }

    CBR_LOG_ERROR("Failed to establish D3D12 detour hooks via dummy swapchain.");
    return false;
#else
    return false;
#endif
}

void HookManager::RestoreDX12CmdListState(void* commandList) {
#if defined(_WIN32)
    if (!commandList) return;
    DX12CmdListSlot* slot = FindDX12Slot(commandList);
    if (slot) {
        RestoreDX12GameState(slot, commandList);
    }
#else
    (void)commandList;
#endif
}

void HookManager::UninstallDX12Hooks() {
    // P0-6: disable first, drain in-flight detours, only then remove
    // trampolines and null originals. On timeout, leave disabled
    // trampolines intact (retryable) instead of freeing under live threads.
    g_dx12ShuttingDown.store(true, std::memory_order_release);
    std::vector<void*> targetsCopy;
    {
        std::lock_guard<std::mutex> lock(g_dx12HookMutex);
        targetsCopy = g_HookedDX12Targets;
    }
    if (m_dx12Hooked.load() || !targetsCopy.empty()) {
        for (void* target : targetsCopy) {
            if (target) MH_DisableHook(target);
        }
        if (!DrainDx12HookInFlight(2000u)) {
            CBR_LOG_WARN("UninstallDX12Hooks: in-flight detours did not drain (count=%llu); leaving disabled trampolines intact for retry.",
                         static_cast<unsigned long long>(g_dx12InFlight.load(std::memory_order_acquire)));
            return;
        }
        std::lock_guard<std::mutex> lock(g_dx12HookMutex);
        CBR_LOG_INFO("Restoring original DXGI/DX12 VMT hooks.");
        bool allRemoved = true;
        for (void* target : g_HookedDX12Targets) {
            if (target && MH_RemoveHook(target) != MH_OK) {
                allRemoved = false;
            }
        }
        if (!allRemoved) {
            // Keep targets + originals intact: hooks stay disabled and a
            // later retry (install guard re-enables) remains consistent
            // instead of pointing detours at nulled originals (E_FAIL drops).
            CBR_LOG_WARN("UninstallDX12Hooks: MH_RemoveHook failed for some target(s); leaving disabled trampolines tracked for retry.");
            return;
        }
        g_HookedDX12Targets.clear();
        m_dx12Hooked.store(false);
#if defined(_WIN32)
        ClearCapturedAttachments();
#endif
        {
            std::lock_guard<std::mutex> initLock(g_dx12InitMutex);
            void* prevDev = g_liveD3D12Device.exchange(nullptr, std::memory_order_acq_rel);
            if (prevDev) {
#if defined(_WIN32)
                ReleaseCom(prevDev);
#endif
            }
        }
        g_Original_D3D12Present = nullptr;
        g_Original_D3D12Present1 = nullptr;
        g_Original_D3D12ResizeBuffers = nullptr;
        g_Original_D3D12ExecuteCommandLists = nullptr;
        g_Original_D3D12RSSetViewports = nullptr;
        g_Original_D3D12RSSetScissorRects = nullptr;
        g_Original_D3D12OMSetRenderTargets = nullptr;
        g_Original_D3D12DrawInstanced = nullptr;
        g_Original_D3D12DrawIndexedInstanced = nullptr;
        g_Original_D3D12SetPipelineState = nullptr;
        g_Original_D3D12SetDescriptorHeaps = nullptr;
        g_Original_D3D12SetComputeRootSignature = nullptr;
        g_Original_D3D12SetGraphicsRootSignature = nullptr;
        g_Original_D3D12CommandListReset = nullptr;
        g_Original_D3D12ResourceBarrier = nullptr;
        g_Original_D3D12Close = nullptr;
        g_Original_D3D12ResizeBuffers1 = nullptr;
        g_Original_D3D12CreateCommittedResource = nullptr;
        g_Original_D3D12CreatePlacedResource = nullptr;
        g_Original_D3D12CreateRenderTargetView = nullptr;
        g_Original_D3D12CreateDepthStencilView = nullptr;
        g_Original_D3D12CreateGraphicsPipelineState = nullptr;
        g_Original_IUnknownRelease = nullptr;
    }
}

} // namespace cbr
