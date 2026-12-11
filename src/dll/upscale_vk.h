// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 under DXVK, the D3D11 layer's side: DLSS, FSR and XeSS through their
// Vulkan backends on DXVK's own device, recorded by Tessera's Vulkan layer
// (vk_upscale.h). Same calls as ngx.h and upscale12.h.
#pragma once
#include "ngx.h"

namespace tessera::upvk {
// DXVK's interop and Tessera's Vulkan layer are both there (once; false when not, logged).
bool init(ID3D11Device* dev, int backend);
// The upscaler for these sizes (made by the Vulkan layer before its first use).
// depth_inverted: as ngx::prepare's (a change remakes the upscaler).
bool prepare(ID3D11DeviceContext* ctx, unsigned max_render_w, unsigned max_render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted = true);
// Queues the upscale: input copies, the marker copy and a flush on ctx. Changes the compute
// stage's shader, t0 and u0 (the caller keeps the game's state safe).
bool evaluate(ID3D11DeviceContext* ctx, const ngx::Inputs& in);
// Upscales the Vulkan layer recorded and submitted so far (tests: a request can still be dropped there).
unsigned runs();
void release();
// A settings change while the game runs: our textures go, and init may run again (another backend).
void reset();
}  // namespace tessera::upvk
