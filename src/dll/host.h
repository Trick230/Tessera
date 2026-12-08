// SPDX-License-Identifier: GPL-3.0-or-later
// Host and satellite. Under DXVK one process holds two Tessera layers: the
// d3d11.dll (or dxgi.dll) proxy in front of DXVK, and the vulkan-1.dll proxy
// DXVK loads for itself. The first is the host: session, log, safe mode,
// memory, U1, streaming. The second finds the host through the exported
// TesseraHost and becomes its satellite: it runs only the frame limiter and
// the OSD at vkQueuePresentKHR, where DXVK presents, and writes its records
// into the host's session. Once it paces, the host's limiter, OSD and frame
// records step aside (one limiter only). Without a host, vulkan-1.dll works
// alone as before.
#pragma once
#include <cstdint>

#include "tessera/session_format.h"

namespace tessera {
struct HostApi {
    uint32_t size;     // sizeof(HostApi)
    uint32_t version;  // kHostApiVersion; both layers ship together, so they must match exactly
    void (*push)(TesseraRecord* r);         // a record into the host's session (lock-free)
    void (*log)(const char* line, int n);  // one finished log line, CRLF included
    // The satellite asks to pace the frames from now on; true when the host agreed
    // (its next layer is DXVK), and then it steps aside.
    bool (*hand_off)();
    uint64_t (*frame_index)();  // the next traced frame index of the session (one sequence)
    // Under DXVK: how long before its due point on the refresh grid a present
    // reached the Vulkan layer (negative: late); the host keeps the margin.
    void (*layer_wait)(int32_t margin_us);
};
constexpr uint32_t kHostApiVersion = 3;

// Host: the satellite took over pacing (limiter, OSD, frame records).
bool session_handed_off();
// Satellite: its first present. True when it paces: alone, or the host stepped
// aside; false when the host keeps pacing (the satellite then passes through).
bool session_take_frames();
// Satellite: a host took this process (it paces the game thread; host.h).
bool session_has_host();
// Satellite: a present reached the snap `margin_us` before its point (to the host).
void session_layer_wait(int32_t margin_us);
// Host: the chained next layer (next= in tessera.ini) is DXVK.
bool next_is_dxvk();
// DllMain of the vulkan-1.dll proxy: a Tessera host is loaded in this process
// (export lookup only, safe under the loader lock).
bool session_host_loaded();
// DllMain of the d3d11.dll and dxgi.dll proxies: with tessera_vklayer.json next to the
// DLL, enables Tessera's Vulkan layer for this process (environment only).
void session_enable_vk_layer();
}  // namespace tessera

// Exported by the d3d11.dll and dxgi.dll builds; null when the host's session is off.
extern "C" __declspec(dllexport) const tessera::HostApi* TesseraHost();
