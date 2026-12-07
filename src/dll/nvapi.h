// SPDX-License-Identifier: GPL-3.0-or-later
// M1 through NVAPI: memory reported by NvAPI_GPU_GetMemoryInfo.
#pragma once

struct IUnknown;
struct _LUID;

namespace tessera {
// From DllMain (attach), unless safe mode is on: points the GetProcAddress
// imports of the game exe and of the DLLs in its folder at ours, now and as
// more load (loader notifications); also their imports memory.cpp wants
// (memory_import_hook). Only memory writes and VirtualProtect,
// safe under the loader lock. NVAPI resolved from modules outside the game
// folder (overlays, SDKs) is left alone.
void nvapi_patch_imports();
// Writer thread: game DLLs whose imports were not bound when the loader
// announced them, and no DLL loaded since, are patched here.
void nvapi_background_tick();
void activate_stream_imports();
// P7 console clock: QueryPerformanceCounter imports of the game modules
// (clock_import_hook), now and in DLLs loaded later.
void activate_clock_imports();

// P1 (limiter_reflex): NVIDIA Reflex for a game that does not use it. Turns
// on the driver's low latency mode and boost on `device` (ID3D11Device or
// ID3D12Device) through NVAPI (the game's, or nvapi64.dll loaded here),
// with no interval of its own: the limiter keeps the cap. False when NVAPI
// is missing, refuses the device (not NVIDIA) or the game uses Reflex.
bool reflex_inject(IUnknown* device);
// NvAPI_D3D_Sleep on `device`, at the frame start: the driver holds it
// until the frame can reach the GPU just in time.
void reflex_sleep(IUnknown* device);
// The game set its own sleep mode or called NvAPI_D3D_Sleep: Reflex is its
// own (on or off in its menu), and injection stops for good.
bool reflex_game_owned();
// The NVIDIA control panel forces Vertical sync for this game (on, Fast Sync or a
// flip interval): 1 yes, 0 no (off or the application's), -1 unknown or not read
// yet (the first call starts the read, on a thread of its own).
int nvidia_driver_vsync();
// GPU busy percent (graphics engine) of the NVIDIA GPU behind adapter `luid`, or
// of the only NVIDIA GPU; -1 without one. One driver call per reading; for the
// on-screen display's statistics thread alone (not thread-safe).
int nvidia_gpu_busy(const _LUID* luid);
}  // namespace tessera
