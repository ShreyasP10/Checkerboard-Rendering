#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include "cbr/config.h"

namespace cbr {

class HookManager {
public:
    static HookManager& Get();

    bool Initialize();
    void Shutdown();

    // Picks the graphics API whose runtime is already loaded in the host process (Vulkan preferred).
    // Returns GraphicsApi::Auto when neither runtime is loaded yet.
    GraphicsApi DetectLoadedApi() const;

    bool InstallVulkanHooks();
    bool InstallDX12Hooks();

    void UninstallVulkanHooks();
    void UninstallDX12Hooks();

    bool IsVulkanHooked() const { return m_vulkanHooked.load(); }
    bool IsDX12Hooked() const { return m_dx12Hooked.load(); }

private:
    HookManager() = default;
    ~HookManager() = default;

    // P0-6/#54: serializes MinHook lifecycle (Initialize/Install/Uninstall/
    // Shutdown) so MH_Uninitialize can never race MH_CreateHook/EnableHook.
    mutable std::mutex m_lifecycleMutex;
    std::atomic<bool> m_ownsMinHook{ false };
    std::atomic<bool> m_vulkanHooked{ false };
    std::atomic<bool> m_dx12Hooked{ false };
};

// Read-only lookup of tracked VkImage metadata (true VkFormat/samples/usage as
// created through the hooks). Used by hooks_fsr2.cpp to avoid guessing Vulkan
// formats from FfxSurfaceFormat (e.g. D32_SFLOAT_S8_UINT=130 vs R32_FLOAT=126).
bool LookupTrackedVulkanImageMetadata(const void* vkImage,
                                      uint32_t& outFormat,
                                      uint32_t& outSamples,
                                      uint32_t& outUsage);

} // namespace cbr
