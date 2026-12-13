#pragma once

namespace cbr {

/// Installs MinHook detours on ffx_fsr2_api_x64.dll (ffxFsr2ContextDispatch) when loaded.
/// Safe to call repeatedly; succeeds once the FSR 2 runtime DLL is present in the process.
bool InstallFsr2Hooks();

/// Removes FSR 2 hooks during mod shutdown.
void RemoveFsr2Hooks();

} // namespace cbr
