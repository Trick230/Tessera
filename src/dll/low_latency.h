// SPDX-License-Identifier: GPL-3.0-or-later
// P1 (limiter_game_sleep): the game's frame-start calls of other vendors'
// latency SDKs hold the frame start for the limiter, as NvAPI_D3D_Sleep
// does (nvapi.cpp): AMD Anti-Lag 2 (D3D12 through amdxc64.dll, D3D11
// through amdxx64.dll), Intel XeLL (libxell.dll) and, without those, AMD
// FidelityFX frame generation's prepare dispatch (ffxDispatch), and the
// simulation-start markers of Reflex (nvapi.cpp), XeLL (xellAddMarkerData)
// and VK_NV_low_latency2 when the game sends markers without sleeping. Vulkan's
// VK_NV_low_latency2 is in vk_present.cpp.
#pragma once

namespace tessera {
// For an import resolved by name (GetProcAddress or a game module's import
// table): our wrapper when `name` is one of the SDK entry points above and
// `p` is the first such pointer seen, else nullptr.
void* latency_import_hook(const char* name, void* p);
// Whether a game module's import of `name` should go through
// latency_import_hook (static imports of libxell.dll, ffxDispatch).
bool latency_import_wanted(const char* name);
// Wraps a vendor SDK call that may hold the frame start: the limiter holds
// it only at the outermost one on the thread (an SDK calling another).
struct VendorSleep {
    VendorSleep();
    ~VendorSleep();
    bool outermost() const { return outer_; }

private:
    bool outer_;
};
}  // namespace tessera
