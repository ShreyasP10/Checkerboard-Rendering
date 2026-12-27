#include "cbr/hooks.h"
#include "cbr/hooks_fsr2.h"
#include "cbr/logger.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <MinHook.h>
#endif

namespace cbr {

HookManager& HookManager::Get() {
    static HookManager instance;
    return instance;
}

GraphicsApi HookManager::DetectLoadedApi() const {
#if defined(_WIN32)
    if (GetModuleHandleA("vulkan-1.dll")) return GraphicsApi::Vulkan;
    if (GetModuleHandleA("d3d12.dll"))    return GraphicsApi::D3D12;
#endif
    return GraphicsApi::Auto; // neither runtime is loaded (yet)
}

bool HookManager::Initialize() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex); // P0-6/#54
#if defined(_WIN32)
    MH_STATUS status = MH_Initialize();
    if (status == MH_OK) {
        m_ownsMinHook.store(true, std::memory_order_release);
    } else if (status == MH_ERROR_ALREADY_INITIALIZED) {
        if (!m_ownsMinHook.load(std::memory_order_acquire)) {
            CBR_LOG_INFO("HookManager: MinHook was previously initialized by host or companion module (Item 87; coexistence mode).");
        }
    } else {
        CBR_LOG_ERROR("HookManager: MH_Initialize failed with code: %d", status);
        return false;
    }
#endif
    CBR_LOG_INFO("HookManager initialized.");
    return true;
}

void HookManager::Shutdown() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex); // P0-6/#54
    RemoveFsr2Hooks();
    UninstallVulkanHooks();
    UninstallDX12Hooks();
#if defined(_WIN32)
    if (m_ownsMinHook.exchange(false, std::memory_order_acq_rel)) {
        MH_Uninitialize();
    }
#endif
    CBR_LOG_INFO("HookManager shut down.");
}

} // namespace cbr
