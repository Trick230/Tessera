// SPDX-License-Identifier: GPL-3.0-or-later
// Q5 step 2 (taa_find=1, diagnostics): the jitter in a TAA pass's constants, found from their values over
// consecutive frames, with no engine knowledge. A camera jitter is an offset under a pixel that changes
// every frame, averages near zero and repeats with the sample count (Halton 8, 16, 32...); stored as a
// pair (x, y) in pixels, UV or clip space, or as a projection matrix's offset terms (clip space too). A
// copy one frame late is the last frame's jitter. Dithering noise is not periodic; time and camera values
// do not average zero under a pixel. Pure: also run by upscale12_test jitter on synthetic series.
#pragma once

#include <cmath>
#include <cstdint>

namespace tessera {

enum JitterUnit { kJitterPixels, kJitterUv, kJitterClip };

struct JitterHit {
    int index;      // first float of the pair in the buffer
    JitterUnit unit;
    float max_px;   // largest offset seen, in pixels
    int period;     // frames until the sequence repeats, 0 = none seen
    int lags;       // index of the hit this one repeats one frame late, -1 = none
    bool ambiguous; // another unit fits too (UV and clip space differ by 2)
};

namespace jitter_detail {
// The longest run of consecutive frames: [*first, *first + *len).
inline void longest_run(const uint64_t* frame, int n, int* first, int* len) {
    *first = 0, *len = n ? 1 : 0;
    for (int i = 0, start = 0; i < n; ++i) {
        if (i > 0 && frame[i] != frame[i - 1] + 1) start = i;
        if (i - start + 1 > *len) *first = start, *len = i - start + 1;
    }
}
inline float at(const float* s, int nfloats, int t, int i) { return s[static_cast<size_t>(t) * nfloats + i]; }

// One component over the run: changing (almost) every frame, averaging near zero. *mx: its largest size.
inline bool component(const float* s, int nfloats, int t0, int len, int i, float* mx_out) {
    float mx = 0, sum = 0;
    int changes = 0;
    for (int t = t0; t < t0 + len; ++t) {
        const float v = at(s, nfloats, t, i);
        if (!std::isfinite(v)) return false;
        mx = std::fabs(v) > mx ? std::fabs(v) : mx;
        sum += v;
        if (t > t0 && v != at(s, nfloats, t - 1, i)) ++changes;
    }
    if (mx == 0 || changes < (len - 1) * 3 / 4) return false;
    if (std::fabs(sum / static_cast<float>(len)) > 0.25f * mx) return false;
    *mx_out = mx;
    return true;
}
// The unit that puts a pair (largest sizes mx, my) within a pixel: the larger axis 0.2-0.6 px (a jitter
// spans most of [-0.5, 0.5]), the other at least 0.05 px. UV and clip space differ by 2: of the units
// that fit, the one giving the larger offset; *ambiguous when another fits too.
inline bool unit_of(float mx, float my, float w, float h, JitterUnit* unit, float* px, bool* ambiguous) {
    const float scale[3] = {1.0f, 1.0f, 0.5f};
    int best = -1, fits = 0;
    float best_px = 0;
    for (int u = 0; u < 3; ++u) {
        const float x = mx * (u ? w : 1.0f) * scale[u], y = my * (u ? h : 1.0f) * scale[u];
        const float hi = x > y ? x : y, lo = x > y ? y : x;
        if (hi < 0.2f || hi > 0.6f || lo < 0.05f) continue;
        ++fits;
        if (best < 0 || hi > best_px) best = u, best_px = hi;
    }
    if (best < 0) return false;
    *unit = static_cast<JitterUnit>(best);
    *px = best_px;
    *ambiguous = fits > 1;
    return true;
}
inline int period_of(const float* s, int nfloats, int t0, int len, int i) {
    for (int p = 2; p <= 64 && 2 * p <= len; ++p) {
        bool same = true;
        for (int t = t0; same && t + p < t0 + len; ++t)
            same = at(s, nfloats, t, i) == at(s, nfloats, t + p, i) && at(s, nfloats, t, i + 1) == at(s, nfloats, t + p, i + 1);
        if (same) return p;
    }
    return 0;
}
}  // namespace jitter_detail

// series: n frames of nfloats each (frame[] their numbers), w x h the pass's size. Pairs of floats in the
// same 16-byte row. Writes up to max hits, periodic ones first; returns how many.
inline int find_jitter(const float* series, const uint64_t* frame, int n, int nfloats, float w, float h,
                       JitterHit* out, int max) {
    using namespace jitter_detail;
    int t0 = 0, len = 0;
    longest_run(frame, n, &t0, &len);
    if (len < 16) return 0;
    JitterHit found[64];
    int nf = 0;
    for (int i = 0; i + 1 < nfloats && nf < 64; ++i) {
        if (i % 4 == 3) continue;  // x and y in one row
        float mx, my, px;
        JitterUnit unit;
        bool ambiguous;
        if (!component(series, nfloats, t0, len, i, &mx) || !component(series, nfloats, t0, len, i + 1, &my) ||
            !unit_of(mx, my, w, h, &unit, &px, &ambiguous))
            continue;
        found[nf++] = {i, unit, px, period_of(series, nfloats, t0, len, i), -1, ambiguous};
        ++i;  // y is not the x of another pair
    }
    // A pair equal to another's value of the frame before is that one's last-frame copy.
    for (int a = 0; a < nf; ++a)
        for (int b = 0; b < nf; ++b) {
            if (a == b || found[b].lags == found[a].index) continue;  // period 2: only one is the copy
            bool lag = true;
            for (int t = t0 + 1; lag && t < t0 + len; ++t)
                lag = at(series, nfloats, t, found[a].index) == at(series, nfloats, t - 1, found[b].index) &&
                      at(series, nfloats, t, found[a].index + 1) == at(series, nfloats, t - 1, found[b].index + 1);
            if (lag) found[a].lags = found[b].index;
        }
    int k = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < nf && k < max; ++i)
            if ((found[i].period != 0) == (pass == 0)) out[k++] = found[i];
    return k;
}

}  // namespace tessera
