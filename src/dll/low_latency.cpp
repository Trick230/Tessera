// SPDX-License-Identifier: GPL-3.0-or-later
// See low_latency.h. Every hook calls the vendor's function first (its own
// delay, if the game enabled it) and then the limiter's hold, which is a
// no-op unless limiter_game_sleep is on.
#include "low_latency.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "log.h"
#include "pacing.h"
#include "vtable.h"

namespace tessera {
namespace {
thread_local int t_vendor_depth = 0;

#ifdef _WIN64
// ---- AMD Anti-Lag 2, 64-bit only: the methods are thiscall on x86, which
// a STDMETHODCALLTYPE hook would mismatch. Both SDK headers call UpdateAntiLagState(nullptr) once
// a frame, before input is sampled, to insert the driver's delay; a non-null
// argument sets the mode or marks frame generation frames. The method is the
// fourth slot in both interfaces (D3D12: IUnknown's three; D3D11: AddRef,
// Release and the virtual destructor).
constexpr int kUpdateSlot = 3;
HRESULT STDMETHODCALLTYPE hk_al2_update(void* self, void* data);
VtHook g_al2_update = {kUpdateSlot, reinterpret_cast<void*>(&hk_al2_update)};

using Al2Update = HRESULT(STDMETHODCALLTYPE*)(void*, void*);
HRESULT STDMETHODCALLTYPE hk_al2_update(void* self, void* data) {
    const auto orig = reinterpret_cast<Al2Update>(vt_orig(g_al2_update, self));
    VendorSleep call;
    const HRESULT hr = orig(self, data);
    if (!data && call.outermost()) pace_game_frame_start();
    return hr;
}

void hook_al2(void* api, const char* what) {
    if (!api) return;
    if (vt_hook(g_al2_update, api)) logf("low latency: %s Anti-Lag 2 frame start hooked", what);
}

// D3D12: AmdExtD3DCreateInterface(outer, riid, out); the SDK asks for
// IAmdExtAntiLagApi {44085fbe-e839-40c5-bf38-0ebc5ab4d0a6}.
constexpr GUID kAntiLagApi = {0x44085fbe, 0xe839, 0x40c5, {0xbf, 0x38, 0x0e, 0xbc, 0x5a, 0xb4, 0xd0, 0xa6}};
using AmdCreate12 = HRESULT(__cdecl*)(IUnknown*, REFIID, void**);
std::atomic<AmdCreate12> g_amd_create12{nullptr};
HRESULT __cdecl hk_amd_create12(IUnknown* outer, REFIID riid, void** out) {
    const HRESULT hr = g_amd_create12.load(std::memory_order_relaxed)(outer, riid, out);
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(riid, kAntiLagApi)) hook_al2(*out, "D3D12");
    return hr;
}

// D3D11 (64-bit only in the SDK): AmdDxExtCreate11(nullptr, out) with *out
// preset to the Anti-Lag request identifier.
constexpr uint64_t kAntiLagRequest11 = 0xbf380ebc5ab4d0a6ull;
using AmdCreate11 = HRESULT(__cdecl*)(void*, void**);
std::atomic<AmdCreate11> g_amd_create11{nullptr};
HRESULT __cdecl hk_amd_create11(void* device, void** out) {
    const bool anti_lag = !device && out && reinterpret_cast<uint64_t>(*out) == kAntiLagRequest11;
    const HRESULT hr = g_amd_create11.load(std::memory_order_relaxed)(device, out);
    if (hr == S_OK && anti_lag && *out) hook_al2(*out, "D3D11");
    return hr;
}
#endif

// ---- Intel XeLL: xellSleep(context, frame_id) blocks at the frame start.
using XellSleep = int32_t(__cdecl*)(void*, uint32_t);
std::atomic<XellSleep> g_xell_sleep{nullptr};
int32_t __cdecl hk_xell_sleep(void* context, uint32_t frame) {
    VendorSleep call;
    const int32_t r = g_xell_sleep.load(std::memory_order_relaxed)(context, frame);
    if (call.outermost()) pace_game_frame_start();
    return r;
}

// xellAddMarkerData(context, frame_id, marker): XELL_SIMULATION_START is 0.
using XellMarker = int32_t(__cdecl*)(void*, uint32_t, int32_t);
std::atomic<XellMarker> g_xell_marker{nullptr};
int32_t __cdecl hk_xell_marker(void* context, uint32_t frame, int32_t marker) {
    VendorSleep call;
    if (marker == 0 && call.outermost()) pace_marker_frame_start();
    return g_xell_marker.load(std::memory_order_relaxed)(context, frame, marker);
}

// ---- AMD FidelityFX API (FSR 3.1+, amd_fidelityfx_*.dll or its loader):
// ffxDispatch(context, desc). With frame generation the game dispatches its
// prepare step once per rendered frame on its render thread, after the
// frame's work is recorded: the hold goes there (the closed-loop lead adapts
// to where in the frame it is) when no vendor frame start is seen.
constexpr uint64_t kFgPrepare = 0x00020004u, kFgPrepareV2 = 0x0002000cu;  // FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE(_V2)
using FfxDispatch = uint32_t(__cdecl*)(void*, const void*);
std::atomic<FfxDispatch> g_ffx_dispatch{nullptr};
uint32_t __cdecl hk_ffx_dispatch(void* context, const void* desc) {
    const uint32_t r = g_ffx_dispatch.load(std::memory_order_relaxed)(context, desc);
    if (desc && !r) {  // ffxApiHeader: u64 type first; FFX_API_RETURN_OK = 0
        uint64_t type = 0;
        std::memcpy(&type, desc, sizeof type);
        if (type == kFgPrepare || type == kFgPrepareV2) pace_fg_prepare();
    }
    return r;
}

// The first pointer seen for an entry point is the one chained to; another
// one (a second copy of the SDK DLL) is left alone.
template <class F>
void* chain(std::atomic<F>& slot, void* p, void* hook, const char* name) {
    F expected = nullptr;
    if (slot.compare_exchange_strong(expected, reinterpret_cast<F>(p))) logf("low latency: %s found", name);
    return slot.load(std::memory_order_relaxed) == reinterpret_cast<F>(p) ? hook : nullptr;
}
}  // namespace

VendorSleep::VendorSleep() : outer_(t_vendor_depth++ == 0) {}
VendorSleep::~VendorSleep() { --t_vendor_depth; }

bool latency_import_wanted(const char* name) {
    return (name[0] == 'x' && (std::strcmp(name, "xellSleep") == 0 || std::strcmp(name, "xellAddMarkerData") == 0)) ||
           (name[0] == 'f' && std::strcmp(name, "ffxDispatch") == 0);
}

void* latency_import_hook(const char* name, void* p) {
    if (!p) return nullptr;
    switch (name[0]) {
#ifdef _WIN64
        case 'A':
            if (std::strcmp(name, "AmdExtD3DCreateInterface") == 0)
                return chain(g_amd_create12, p, reinterpret_cast<void*>(&hk_amd_create12), name);
            if (std::strcmp(name, "AmdDxExtCreate11") == 0)
                return chain(g_amd_create11, p, reinterpret_cast<void*>(&hk_amd_create11), name);
            return nullptr;
#endif
        case 'f':
            if (latency_import_wanted(name))
                return chain(g_ffx_dispatch, p, reinterpret_cast<void*>(&hk_ffx_dispatch), name);
            return nullptr;
        case 'x':
            if (std::strcmp(name, "xellSleep") == 0)
                return chain(g_xell_sleep, p, reinterpret_cast<void*>(&hk_xell_sleep), name);
            if (std::strcmp(name, "xellAddMarkerData") == 0)
                return chain(g_xell_marker, p, reinterpret_cast<void*>(&hk_xell_marker), name);
            return nullptr;
        default:
            return nullptr;
    }
}
}  // namespace tessera
