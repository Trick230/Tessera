// SPDX-License-Identifier: GPL-3.0-or-later
// Q5 step 3 (taa_find=1, diagnostics): the encoding of a TAA pass's velocity texture, found from the
// images, with no engine knowledge. Before the pass runs, a compute shader takes a sparse grid of pixels
// (every 4th in x and y) and, for each candidate encoding (none; pixels, NDC, UV or twice UV; either sign
// on each axis), warps last frame's output (the pass's history) onto this frame's colour with the
// decoded motion, and sums the luminance error. In frames with motion the right encoding gives a clearly
// lower error than no motion, and than every other candidate. Pixels with a velocity of exactly 0 are
// skipped: Unreal writes velocity only where objects moved and leaves 0 as "not written". The sums are
// read back by taa.cpp; MotionVote ranks the candidates over many frames. Pure and preallocated: also
// run by upscale12_test motion, the shader on synthetic images.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace tessera {

// t0 this frame's colour, t1 the history (last frame's output), t2 the velocity, s0 linear clamp,
// u0 18 uints: the error sums of the 17 candidates (each sample adds up to 1024), then the sample count.
// S: the history's size w, h, 1/w, 1/h; V: the velocity's size w, h, the UNORM bias, the grid's stride.
// A candidate c > 0 is c - 1 = scale * 4 + signs: scale 0 pixels (x1), 1 NDC (x size/2), 2 UV (x size),
// 3 twice UV (x 2 size), all in the history's pixels (a velocity texture of another size in its own pixels
// would be scaled wrong; the colour must have the history's size anyway); bit 0 of signs flips x, bit 1 flips y. Last frame's position is the pixel plus
// sign * scale * (velocity - bias). At 4K with stride 4 a sum stays under 2^32 (1024 x 518400).
constexpr char kMotionFindCs[] = R"(
Texture2D<float4> Colour : register(t0);
Texture2D<float4> History : register(t1);
Texture2D<float4> Velocity : register(t2);
SamplerState Linear : register(s0);
RWByteAddressBuffer Sums : register(u0);
cbuffer P : register(b0) { float4 S; float4 V; };
groupshared uint gs[18];
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// Finite: NaN fails every comparison (written out, as the compiler may drop isfinite).
bool isfin(float x) { return abs(x) <= 3.0e38; }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 18) gs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint stride = (uint)V.w;
    const uint2 p = id.xy * stride + stride / 2;
    if (p.x < (uint)S.x && p.y < (uint)S.y) {
        const float2 raw = Velocity.Load(int3(uint2((float2(p) + 0.5) * V.xy * S.zw), 0)).xy;
        const float cur = luma(max(Colour.Load(int3(p, 0)).rgb, 0));
        if (any(raw != 0) && isfin(raw.x) && isfin(raw.y) && isfin(cur)) {
            const float2 v = raw - V.z;
            uint e0 = 1024;  // no motion's error (c = 0 is always on screen)
            [unroll] for (uint c = 0; c < 17; ++c) {
                float2 m = 0;
                if (c > 0) {
                    const uint k = c - 1, scale = k / 4;
                    const float2 mul = scale == 0 ? float2(1, 1) : scale == 1 ? S.xy * 0.5 : scale == 2 ? S.xy : S.xy * 2;
                    const float2 sgn = float2((k & 1) ? -1 : 1, (k & 2) ? -1 : 1);
                    m = v * mul * sgn;
                }
                const float2 q = (float2(p) + 0.5 + m) * S.zw;
                // Off screen: no motion's error, neither credit nor penalty (a penalty would cost the right
                // encoding most in the frames with the most motion, where pixels come in at the edges).
                uint e = c > 0 ? e0 : 1024;
                if (all(q >= 0) && all(q <= 1)) {
                    const float h = luma(max(History.SampleLevel(Linear, q, 0).rgb, 0));
                    const float err = abs(cur - h) / (cur + h + 0.01);
                    e = err >= 0 && err <= 1 ? (uint)(err * 1024) : 1024;
                }
                if (c == 0) e0 = e;
                InterlockedAdd(gs[c], e);
            }
            InterlockedAdd(gs[17], 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 18) Sums.InterlockedAdd(gi * 4, gs[gi]);
}
)";

constexpr int kMotionCandidates = 17;

// A candidate's name: "none", or the scale and the sign each axis is multiplied by ("UV x- y+").
inline const char* motion_name(int c, char* buf, size_t n) {
    static const char* const kScale[] = {"pixels", "NDC", "UV", "2x UV"};
    if (c <= 0 || c >= kMotionCandidates) {
        snprintf(buf, n, "none");
    } else {
        const int k = c - 1;
        snprintf(buf, n, "%s x%c y%c", kScale[k / 4], (k & 1) ? '-' : '+', (k & 2) ? '-' : '+');
    }
    return buf;
}

// The candidates over many frames. A frame counts when it has enough samples and some candidate fits
// clearly better than no motion (the camera or something on screen moved); each such frame adds every
// candidate's error relative to no motion's, and a win for the lowest.
struct MotionVote {
    int seen, moving;
    double norm[kMotionCandidates];
    int wins[kMotionCandidates];

    void add(const uint32_t sums[kMotionCandidates + 1]) {
        ++seen;
        if (sums[kMotionCandidates] < 256 || sums[0] == 0) return;
        int best = 1;
        for (int c = 2; c < kMotionCandidates; ++c)
            if (sums[c] < sums[best]) best = c;
        if (static_cast<double>(sums[best]) > 0.85 * static_cast<double>(sums[0])) return;  // no motion, or nothing fits
        ++moving;
        for (int c = 0; c < kMotionCandidates; ++c) norm[c] += static_cast<double>(sums[c]) / static_cast<double>(sums[0]);
        ++wins[best];
    }
    // A candidate's mean error relative to no motion's over the frames with motion.
    double mean(int c) const { return moving ? norm[c] / moving : 0; }
    // Candidates 1-16 by mean error, lowest first; returns how many (16).
    int ranked(int* order) const {
        int n = 0;
        for (int c = 1; c < kMotionCandidates; ++c) {
            int i = n++;
            for (; i > 0 && mean(order[i - 1]) > mean(c); --i) order[i] = order[i - 1];
            order[i] = c;
        }
        return n;
    }
    // One encoding clearly ahead: enough frames, well under no motion and well under the next one.
    bool clear() const {
        int order[kMotionCandidates - 1];
        ranked(order);
        return moving >= 8 && mean(order[0]) < 0.8 && mean(order[1]) >= 1.15 * mean(order[0]);
    }
};

}  // namespace tessera
