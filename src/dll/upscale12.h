// SPDX-License-Identifier: GPL-3.0-or-later
// Q3: FSR 3.1, FSR 4 and XeSS for a D3D11 game, through a D3D12 device of our own on
// the game's adapter. The inputs are copied into textures both APIs share,
// the upscaler runs on our D3D12 queue, and the D3D11 queue waits for it on
// the GPU (a shared fence): the CPU never waits for the GPU. The official
// DLLs (amd_fidelityfx_*_dx12.dll, libxess.dll) come from Tessera's download
// cache and are loaded only when a game's setting asks for them. FSR 4 runs from the
// same loader: the official upscaler DLL has it on Radeon RX 9000 cards (FP8);
// elsewhere a player may put an FSR 4 upscaler DLL of their own (an INT8 build,
// which Tessera does not ship) in the cache's fsr4 folder. When no FSR 4 version is offered, or it
// cannot be created on this card, FSR 3.1 runs (a later dispatch failure is not retried as 3.1).
#pragma once

#include <dxgiformat.h>

#include "ngx.h"

struct ID3D11Texture2D;

namespace tessera::up12 {
constexpr int kFsr = 2, kXess = 3, kFsr4 = 4;  // the `upscaler` values this backend serves

// Loads the backend's DLL and makes the D3D12 device for dev's adapter (once; false when unavailable, logged).
bool init(ID3D11Device* dev, int backend);
// The upscaler for these sizes (render size up to max_render, output size out); remade when they change.
// depth_inverted: as ngx::prepare's (a change remakes the upscaler).
bool prepare(ID3D11DeviceContext* ctx, unsigned max_render_w, unsigned max_render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted = true);
// Records the upscale: D3D11 copies, the D3D12 work, the D3D11 queue's wait, the output copy.
// Changes the compute stage's shader, t0 and u0 (the caller keeps the game's state safe).
bool evaluate(ID3D11DeviceContext* ctx, const ngx::Inputs& in);
// The output texture the upscaler writes, for a caller that reads it in place (no copy); it stays
// valid while the caller passes it as Inputs::output with this size. Null when the bridge is off.
ID3D11Texture2D* shared_output(unsigned w, unsigned h, DXGI_FORMAT fmt);
// The backend's DLLs are in the download cache (a file check, no load): without them it cannot run.
bool files_present(int backend);
// The FidelityFX version FSR 4 runs ("4.0.2"), or "" when FSR 3.1 runs (the loader's default).
const char* ffx_version();
// The device is going away: waits (bounded) for our queue, then releases everything.
void release();
// A settings change while the game runs: everything goes, and init may run again (another backend).
void reset();
}  // namespace tessera::up12
