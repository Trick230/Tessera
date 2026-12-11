// SPDX-License-Identifier: GPL-3.0-or-later
// Q5 step 4 (taa_any=1): what the replacement of any engine's TAA pass still needs once steps 1-3 found the
// pass, its jitter's place in the constants and its velocity's encoding, found from the images like step 3.
// Before the pass runs, a compute shader on a sparse grid (every 4th pixel in x and y) warps the pass's
// history onto this frame's colour with the decoded velocity and this frame's jitter in each candidate
// convention (either sign on each axis, at its size or half of it), and also counts:
// - the depth: reversed Z leaves most pixels under 0.5, a standard depth buffer most above;
// - the velocity: an engine that writes it only for moving objects (Unreal 4) leaves 0 where the camera
//   alone moved; there no motion fits far worse than the decoded velocity fits where it was written.
// AnyVote turns the sums of many frames into the verdict. kAnyMotionCs converts the velocity for the
// upscaler: pixels from this pixel to its position in the last frame. Pure and preallocated: also run by
// upscale12_test any, on synthetic sums and images.
#pragma once

#include <cstdint>
#include <cstdio>

namespace tessera {

// The jitter as the upscalers take it (pixels, Inputs::jitter_x/y) is J such that this frame's colour at
// pixel p shows what the last frame's output (unjittered) shows at p - J (plus the motion). Candidate c > 0:
// c - 1 = k, bit 0 flips x, bit 1 flips y, bit 2 halves it (UV and clip space differ by 2); J = the raw pair
// times its unit's pixels (pixels 1, UV the size, clip space half the size) with that sign and scale.
constexpr int kJitterCandidates = 9;
enum AnySum {
    kAnyJitter = 0,          // 9 error sums, by candidate (0 = no jitter), over the samples on screen
    kAnySamples = 9,         // those samples
    kAnyNear = 10,           // samples with depth under 0.5
    kAnyFar = 11,            // and at 0.5 or more
    kAnyZeroErr = 12,        // no motion's error where the raw velocity is 0
    kAnyZeroN = 13,          // those samples
    kAnyMoveErr = 14,        // the decoded velocity's error where it is not 0 (no jitter)
    kAnyStillErr = 15,       // no motion's error at those samples
    kAnyMoveN = 16,          // those samples
    kAnySums = 17,
};

// t0 colour, t1 history, t2 velocity, t3 depth, s0 linear clamp, u0 kAnySums uints (each sample adds up to 1024).
// S: the history's size w, h, 1/w, 1/h; V: the velocity's size w, h, the UNORM bias, the grid's stride;
// M: pixels per velocity unit with the encoding's sign (x, y), this frame's raw jitter in pixels (x, y).
constexpr char kAnyProbeCs[] = R"(
Texture2D<float4> Colour : register(t0);
Texture2D<float4> History : register(t1);
Texture2D<float4> Velocity : register(t2);
Texture2D<float4> Depth : register(t3);
SamplerState Linear : register(s0);
RWByteAddressBuffer Sums : register(u0);
cbuffer P : register(b0) { float4 S; float4 V; float4 M; };
groupshared uint gs[17];
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
bool isfin(float x) { return abs(x) <= 3.0e38; }
uint err(float cur, float2 q) {
    const float h = luma(max(History.SampleLevel(Linear, q * S.zw, 0).rgb, 0));
    const float e = abs(cur - h) / (cur + h + 0.01);
    return e >= 0 && e <= 1 ? (uint)(e * 1024) : 1024;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi < 17) gs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint stride = (uint)V.w;
    const uint2 p = id.xy * stride + stride / 2;
    if (p.x < (uint)S.x && p.y < (uint)S.y) {
        const float2 raw = Velocity.Load(int3(uint2((float2(p) + 0.5) * V.xy * S.zw), 0)).xy;
        const float cur = luma(max(Colour.Load(int3(p, 0)).rgb, 0));
        const float d = Depth.Load(int3(p, 0)).r;
        if (isfin(raw.x) && isfin(raw.y) && isfin(cur) && isfin(d)) {
            InterlockedAdd(gs[d < 0.5 ? 10 : 11], 1);
            const bool zero = all(raw == 0);
            const float2 base = float2(p) + 0.5 + (zero ? float2(0, 0) : (raw - V.z) * M.xy);
            // Two pixels in from the edges: every candidate (a pixel apart at most) samples on screen.
            if (all(base >= 2) && all(base <= S.xy - 2)) {
                uint e0 = 0;
                [unroll] for (uint c = 0; c < 9; ++c) {
                    float2 j = 0;
                    if (c > 0) {
                        const uint k = c - 1;
                        j = M.zw * float2((k & 1) ? -1 : 1, (k & 2) ? -1 : 1) * ((k & 4) ? 0.5 : 1);
                    }
                    const uint e = err(cur, base - j);
                    if (c == 0) e0 = e;
                    InterlockedAdd(gs[c], e);
                }
                InterlockedAdd(gs[9], 1);
                if (zero) {
                    InterlockedAdd(gs[12], e0);
                    InterlockedAdd(gs[13], 1);
                } else {
                    InterlockedAdd(gs[14], e0);
                    InterlockedAdd(gs[15], err(cur, float2(p) + 0.5));
                    InterlockedAdd(gs[16], 1);
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 17) Sums.InterlockedAdd(gi * 4, gs[gi]);
}
)";

// t0 the velocity, u0 the upscaler's motion (R16G16_FLOAT, the colour's size): pixels from this pixel to
// its position in the last frame; a raw 0 is no motion. S: the colour's size w, h, velocity size / colour
// size x, y; V: pixels per unit with the encoding's sign x, y, the UNORM bias.
constexpr char kAnyMotionCs[] = R"(
Texture2D<float4> Velocity : register(t0);
RWTexture2D<float2> Motion : register(u0);
cbuffer P : register(b0) { float4 S; float4 V; };
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    if (id.x >= (uint)S.x || id.y >= (uint)S.y) return;
    const float2 raw = Velocity.Load(int3(uint2((float2(id) + 0.5) * S.zw), 0)).xy;
    const float2 m = (raw - V.z) * V.xy;
    Motion[id] = all(raw == 0) || !(abs(m.x) <= 16384 && abs(m.y) <= 16384) ? float2(0, 0) : m;
}
)";

// A jitter candidate's name: "none", or each axis's sign and the scale ("x+ y- half").
inline const char* jitter_name(int c, char* buf, size_t n) {
    if (c <= 0 || c >= kJitterCandidates) {
        snprintf(buf, n, "none");
    } else {
        const int k = c - 1;
        snprintf(buf, n, "x%c y%c%s", (k & 1) ? '-' : '+', (k & 2) ? '-' : '+', (k & 4) ? " half" : "");
    }
    return buf;
}

// The probe's frames. The jitter counts in frames with enough samples and a jitter of 0.15 px or more on
// an axis; the velocity check in frames where the decoded velocity fits clearly better than no motion.
struct AnyVote {
    int seen, counted, moving;
    double jit[kJitterCandidates];  // each candidate's error relative to no jitter's, summed
    uint64_t near_n, far_n, zero_err, zero_n, move_err, move_n;

    void add(const uint32_t s[kAnySums], float jx_px, float jy_px) {
        ++seen;
        near_n += s[kAnyNear];
        far_n += s[kAnyFar];
        if (s[kAnyMoveN] >= 256 && static_cast<double>(s[kAnyMoveErr]) < 0.85 * static_cast<double>(s[kAnyStillErr])) {
            ++moving;
            zero_err += s[kAnyZeroErr], zero_n += s[kAnyZeroN];
            move_err += s[kAnyMoveErr], move_n += s[kAnyMoveN];
        }
        const float ax = jx_px < 0 ? -jx_px : jx_px, ay = jy_px < 0 ? -jy_px : jy_px;
        if (s[kAnySamples] < 256 || s[kAnyJitter] == 0 || (ax < 0.15f && ay < 0.15f)) return;
        ++counted;
        for (int c = 0; c < kJitterCandidates; ++c)
            jit[c] += static_cast<double>(s[kAnyJitter + c]) / static_cast<double>(s[kAnyJitter]);
    }
    double mean(int c) const { return counted ? jit[c] / counted : 0; }
    // The best candidate and the best one with other signs (half scale allowed or not): 0 when none.
    void best(bool half, int* first, int* other) const {
        *first = *other = 0;
        for (int c = 1; c < kJitterCandidates; ++c)
            if ((half || !((c - 1) & 4)) && (!*first || mean(c) < mean(*first))) *first = c;
        for (int c = 1; c < kJitterCandidates; ++c)
            if ((half || !((c - 1) & 4)) && c != *first && (!*other || mean(c) < mean(*other))) *other = c;
    }
    // One convention clearly ahead: enough frames, under no jitter, and the next best 3% worse at least.
    bool jitter_clear(bool half) const {
        int a, b;
        best(half, &a, &b);
        return counted >= 32 && a && b && mean(a) < 0.99 && mean(b) >= 1.03 * mean(a);
    }
    // Depth: 1 reversed Z, -1 standard, 0 not clear (too few samples, or no side twice the other).
    int depth() const {
        if (near_n + far_n < 1000) return 0;
        return near_n > 2 * far_n ? 1 : far_n > 2 * near_n ? -1 : 0;
    }
    // Velocity written only where objects moved: in frames with motion, a tenth of the samples or more
    // at 0, where no motion fits more than twice as badly as the velocity where it is written, and badly
    // (16 of 1024 more: still pixels differ by noise and jitter only).
    bool velocity_partial() const {
        if (moving < 8 || !move_n || !zero_n || zero_n * 10 < zero_n + move_n) return false;
        const double zero = static_cast<double>(zero_err) / zero_n, move = static_cast<double>(move_err) / move_n;
        return zero > 2.0 * move + 16.0;
    }
};

}  // namespace tessera
