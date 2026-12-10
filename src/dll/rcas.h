// SPDX-License-Identifier: GPL-3.0-or-later
// Sharpening after any upscaler (upscaler_sharpness): RCAS (robust contrast-adaptive sharpening), on
// luminance, on an invertible tone map of the FP16 HDR image as FSR does for HDR. A compute shader for
// D3D11 (cs_5_0), used by taa.cpp and by the upscaler test.
//
// The RCAS filter is translated from FsrRcasF in AMD FidelityFX Super Resolution 1.0 (ffx_fsr1.h):
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
//   associated documentation files (the "Software"), to deal in the Software without restriction,
//   including without limitation the rights to use, copy, modify, merge, publish, distribute,
//   sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions: The above copyright notice and this
//   permission notice shall be included in all copies or substantial portions of the Software.
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
//   NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
//   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
//   OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
//   CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// Changes: the filter runs on luminance (Rec. 709) and the pixel's colour is scaled by the ratio, so
// edges between colours get no fringes; with RCAS's noise term (FSR_RCAS_DENOISE) a pixel that stands
// out from all four neighbours alike (grain, dithering) is sharpened half as much as an edge. For HDR:
// RCAS keeps its result inside [0, 1], where 1 is white; on the tone-mapped HDR image 1 is infinite
// brightness, so a lone highlight would blow up. The limits here also count the centre pixel, the
// result stays within the five pixels' range widened by half of it, and never goes more than halfway
// from their brightest to infinity (at most about twice the brightest, plus one).
#pragma once

#include <cmath>

namespace tessera {
// t0: the image, u0: the sharpened image (same size). b0: S.x the amount (2^-stops, 1 = strongest),
// S.yz the size to process. 8x8 groups.
constexpr char kRcasCs[] = R"(
Texture2D<float4> In : register(t0);
RWTexture2D<float4> Out : register(u0);
cbuffer P : register(b0) { float4 S; };
// NaN and negative to 0, +Inf to FP16's largest (max/min return the other operand for NaN).
float3 clean(float3 c) { return min(max(c, 0), 65504); }
// Luminance, tone-mapped into [0, 1): RCAS works there.
float lum(float3 c) { float l = dot(c, float3(0.2126, 0.7152, 0.0722)); return l / (l + 1); }
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    int2 size = int2(S.yz), p = int2(id), hi = size - 1;
    if (p.x > hi.x || p.y > hi.y) return;
    float4 ec = In[p];
    float3 rgb = clean(ec.rgb);
    float e = lum(rgb);
    float b = lum(clean(In[clamp(p + int2(0, -1), 0, hi)].rgb));
    float d = lum(clean(In[clamp(p + int2(-1, 0), 0, hi)].rgb));
    float f = lum(clean(In[clamp(p + int2(1, 0), 0, hi)].rgb));
    float h = lum(clean(In[clamp(p + int2(0, 1), 0, hi)].rgb));
    float mn = min(min(min(b, d), min(f, h)), e), mx = max(max(max(b, d), max(f, h)), e), r = mx - mn;
    float hit_min = mn / max(4 * mx, 1e-6);
    float hit_max = (1 - mx) / min(4 * mn - 4, -1e-6);
    float lobe = max(-(0.25 - 1.0 / 16), min(max(-hit_min, hit_max), 0)) * S.x;
    // Noise: how far the centre is from its four neighbours' mean, against the five pixels' range.
    float nz = saturate(abs(0.25 * (b + d + f + h) - e) / max(r, 1e-6));
    lobe *= 1 - 0.5 * nz;
    float c = (lobe * (b + d + f + h) + e) / (4 * lobe + 1);
    c = clamp(c, max(mn - 0.5 * r, 0), min(mx + 0.5 * r, 1 - 0.5 * (1 - mx)));
    // Back to linear luminance; the colour scaled by the same ratio (unchanged where there is no light).
    float le = e / (1 - e), lc = c / (1 - c);
    Out[p] = float4(le > 1e-6 ? rgb * (lc / le) : rgb, ec.a);
}
)";

// upscaler_sharpness 1-100 % as RCAS's amount: 2 stops of attenuation at 0 %, none at 100 %
// (FSR's sharpness 0..1 the same way).
inline float rcas_amount(int percent) {
    const float s = static_cast<float>(percent < 0 ? 0 : percent > 100 ? 100 : percent) / 100.0f;
    return exp2f(-2.0f * (1.0f - s));
}
}  // namespace tessera
