// SPDX-License-Identifier: GPL-3.0-or-later
// Q2 engine TAA replacement. Step 1, diagnostics only (taa_probe=1): the
// pixel shaders listed in taa_probe_ps (DXBC checksum hashes, from the
// engine's shader map) are recognised at creation; in a few sampled frames
// the TAA draw is logged with its inputs, target, viewport and constants,
// followed by every later draw of the frame, to map the passes after it.
#pragma once

struct ID3D11Device;
struct ID3D11PixelShader;
struct IDXGISwapChain;

#include <cstdint>

namespace tessera {
// From the pixel and vertex shader creation hooks: remembers which object is which shader.
void taa_on_shader(const void* shader, uint64_t hash);
// Before the game's Present on the main chain: the first call hooks the
// device's immediate context; then ends the frame.
void taa_present(IDXGISwapChain* chain);
// After the game's Present: puts back hooks DXGI wrote over.
void taa_after_present();
}  // namespace tessera
