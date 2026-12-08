// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

#include <dxgi.h>

struct ID3D12CommandQueue;

namespace tessera {
namespace limiter {
struct GpuFence;
}
// P1: called by the outermost Present hook before the real Present. Waits
// until the next frame deadline when fps_limit is set, the swap chain is the
// primary one. Nothing else (Reflex, driver caps, other tools) takes precedence.
// Returns the time waited in microseconds. The timer is created once per thread.
// `sync` and `flags` are the game's (before pace_present_sync): a present that
// tears (scan line sync with limiter_vblank) is told apart by them.
uint32_t pace_before_present(IDXGISwapChain* sc, UINT sync, UINT flags);
// limiter_vblank locked to a fraction of the refresh (n refreshes a frame)
// with presents shown at a blank (no tearing): the sync interval
// to present with, n, so that each frame holds n refreshes and the display's
// queue absorbs a GPU finishing early or late (ALLOW_TEARING dropped from
// `flags`). Otherwise `sync` unchanged.
UINT pace_present_sync(const void* chain, UINT sync, UINT* flags);
// P1: called by the outermost Present hook after the real Present. In the
// low-latency mode, holds the start of the next frame until its predicted
// work fits before the next deadline. Returns the time waited in microseconds.
// With limiter_reflex, also the frame start of injected NVIDIA Reflex (even
// without a cap).
uint32_t pace_after_present(IDXGISwapChain* sc);
// Vulkan swap chain facts for the vblank clock (limiter_vblank): `pending`
// (optional) counts the chain's presents not yet on screen (-1 unknown;
// called with `self`); `tearing`: immediate present mode.
struct VkPacing {
    void* self;
    int (*pending)(void* self, const void* chain);
    bool tearing;
};
// The same for a present path without DXGI (Vulkan): `chain` identifies the
// swap chain; `gpu` is its GPU fence (used in limiter mode 1 with limiter_gpu).
uint32_t pace_before_present_any(const void* chain, const limiter::GpuFence* gpu = nullptr,
                                 const VkPacing* vk = nullptr);
uint32_t pace_after_present_any(const void* chain, const limiter::GpuFence* gpu = nullptr);
// Under DXVK (host.h), the Vulkan layer's present: snaps to the refresh grid
// only (at most a refresh, or what keeps n refreshes per frame); the D3D11
// layer paces the game thread. Returns the wait in microseconds.
uint32_t pace_snap_any(const void* chain, const VkPacing* vk);
// pace_snap_any in parts, for a present released from another thread: the
// release point for a present that arrived at `now` (0: no snap; under the
// caller's present lock), the wait until it (any thread, no lock; returns the
// time from `arrived` to release in microseconds), then the OSD's note (under
// the present lock again).
int64_t pace_snap_plan(const void* chain, const VkPacing* vk, int64_t now);
uint32_t pace_snap_wait(int64_t t, int64_t arrived);
void pace_snap_osd(const void* chain, int64_t t, uint32_t waited);
// After pace_snap_any (its thread): the blank the frame it released is due on.
int64_t pace_snap_expected();
// The shown-time waiter: a frame due on `expected` reached the screen at
// `shown` (present wait). Returns the refresh it showed on (a running count).
// `blank`: the time of that refresh (the waiter wakes after it, unevenly).
uint32_t pace_snap_shown(int64_t shown, int64_t expected, int64_t* blank = nullptr);
// P1 (limiter_game_sleep): the game's own frame start on its game thread
// (Reflex, Anti-Lag 2, XeLL, VK_NV_low_latency2): holds it for the limiter
// (limiter::game_frame_start).
void pace_game_frame_start();
// P1: FSR 3.1 frame generation's per-frame prepare dispatch (no frame start
// of its own): the same hold, only while none of the calls above was seen
// in the last second (they mark the frame start better; both would count
// each frame twice).
void pace_fg_prepare();
// P1: a latency SDK's simulation-start marker (Reflex, VK_NV_low_latency2,
// XeLL), which games send even with the latency mode off in their menu: the
// same hold, only while no sleep call above came in the last second.
void pace_marker_frame_start();
// P1: a new swap chain and the device (D3D11) or queue (D3D12) it was made
// for: gives it a GPU fence for the limiter, freed with the swap chain.
void pacing_track(IDXGISwapChain* sc, IUnknown* dev);
// D5 (frame_trace): whether this present's chain is the one traced: the
// limiter's paced chain, else the first presenting one (replaced after a
// second of silence). Other chains (overlays, SDKs) get no fence and no index.
bool pacing_trace_chain(const void* chain);
// The game's main swap chain by the same rule (frame_trace or not): D6 draws on it.
bool pacing_main_chain(const void* chain);
// The D3D12 queue `sc` was made for (it presents there), null for D3D11 or
// an untracked chain. Not owned: the swap chain holds it.
ID3D12CommandQueue* pacing_queue(IDXGISwapChain* sc);
// D5 (frame_trace): right before the real Present of `sc`, after the
// limiter's wait: marks the end of the frame's GPU work with a fence of the
// chain's own, timestamped by the session's trace thread as frame `index`.
bool pacing_trace_gpu(IDXGISwapChain* sc, uint64_t index);  // true: its GPU finish will be timed
// P3: applies max_frame_latency to a new swap chain's device, unless the
// game manages latency itself with a waitable swap chain.
void pacing_on_swapchain(IDXGISwapChain* sc);
}  // namespace tessera
