// SPDX-License-Identifier: GPL-3.0-or-later
// D7 GPU pass profiler (gpu_pass_profile=1, diagnostics only): the immediate
// context's work split into passes (render target set, compute shader, copy
// run), each timed by GPU timestamps; for a frame whose GPU time jumps, the
// passes that grew are logged with what they draw into.
#pragma once

struct IDXGISwapChain;

namespace tessera {
// Before the game's Present on the main chain: the first call hooks the
// chain's device; then closes the frame and reads finished ones (never waits).
void passprof_present(IDXGISwapChain* chain);
// After the game's Present: puts back hooks DXGI wrote over.
void passprof_after_present();
}  // namespace tessera
