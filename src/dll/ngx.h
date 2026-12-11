// SPDX-License-Identifier: GPL-3.0-or-later
// Q2/Q3 DLSS backend: NVIDIA's NGX runtime (_nvngx.dll, installed with the
// driver) loaded at run time, only when a game's settings ask for DLSS. No
// NVIDIA library is linked; the few calls it needs are declared here.
#pragma once

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;

namespace tessera::ngx {
struct Inputs {
    ID3D11Resource* color;   // render size, linear HDR
    ID3D11Resource* depth;   // render size, reversed Z (or standard: prepare's depth_inverted false)
    ID3D11Resource* motion;  // render size, R16G16_FLOAT pixels from this pixel to its previous position
    ID3D11Resource* output;  // output size, needs UNORDERED_ACCESS
    unsigned render_w, render_h;
    float jitter_x, jitter_y;  // pixels
    bool reset;                // history is unrelated (first frame, size change, camera cut)
    ID3D11ShaderResourceView* depth_srv;  // the depth as the game reads it (the D3D12 bridge copies it as R32_FLOAT)
};

// Loads the runtime and initialises it for dev (once; false when DLSS is unavailable, logged).
bool init(ID3D11Device* dev);
// Super resolution for these sizes; a feature for other sizes (or the other depth direction) is released
// and remade. depth_inverted: reversed Z (Unreal 4 and most engines); false: a standard depth buffer.
bool prepare(ID3D11DeviceContext* ctx, unsigned render_w, unsigned render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted = true);
// Records the upscale on ctx. The caller keeps the game's pipeline state safe around it.
bool evaluate(ID3D11DeviceContext* ctx, const Inputs& in);
// The device is going away: features and parameters are released.
void release();
// A settings change while the game runs: the feature goes, NGX stays initialised for this device.
void reset();
}  // namespace tessera::ngx
