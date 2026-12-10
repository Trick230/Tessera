// SPDX-License-Identifier: GPL-3.0-or-later
// Where an Unreal 4 game keeps the rows the upscaler reads in its view uniform buffer
// (FViewUniformShaderParameters), found from the buffer's contents instead of fixed numbers: the
// rows move between engine versions as members are added before them. Used by taa.cpp at the TAA
// pass and by the upscaler test (upscale12_test layout).
//
// The members keep their order in Unreal 4: ClipToPrevClip (4 rows), TemporalAAJitter,
// GlobalClippingPlane, FieldOfViewWideAngles with PrevFieldOfViewWideAngles (one row), ViewRectMin,
// ViewSizeAndInvSize (in 4.18 ScreenPositionScaleBias follows, not the buffer size). So the layout is
// found by ViewSizeAndInvSize (a size within the TAA target, with its inverse) after ViewRectMin (a
// whole-pixel origin inside the target) and the field of view angles (four angles in (0, pi)); the
// jitter four rows before the size must be under a pixel and move between frames, and away from the
// 4.18 rows its zw must also repeat the previous frame's xy (Unreal writes the last frame's jitter there).
#pragma once

#include <cmath>

namespace tessera {

struct ViewLayout {
    int clip_to_prev;  // first of 4 rows
    int jitter;        // xy this frame, zw the last frame's (clip space)
    int rect_min;      // xy the view's origin in the buffer
    int view_size;     // w, h, 1/w, 1/h
    int cut;           // y non-zero at a camera cut, or -1 where not known
};

// Unreal 4.18 (FF7 Remake), where the camera cut row is known too.
constexpr ViewLayout kViewLayout418 = {114, 118, 121, 122, 140};

namespace view_layout_detail {
inline bool finite4(const float* v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) && std::isfinite(v[3]);
}
inline bool whole(float v) { return v == std::floor(v); }
// (w, h, 1/w, 1/h) with whole w, h in [8, max].
inline bool size_row(const float* v, float max_w, float max_h) {
    return finite4(v) && whole(v[0]) && whole(v[1]) && v[0] >= 8 && v[1] >= 8 && v[0] <= max_w && v[1] <= max_h &&
           std::fabs(v[2] * v[0] - 1) < 1e-4f && std::fabs(v[3] * v[1] - 1) < 1e-4f;
}
// Under 0.75 pixel (an Unreal jitter is within half a pixel) in clip space for a w x h view.
inline bool jitter_pair(float x, float y, float w, float h) {
    return std::isfinite(x) && std::isfinite(y) && std::fabs(x) * w <= 1.5f && std::fabs(y) * h <= 1.5f;
}
// Row r as the view size with the rows around it; the jitter alone (no previous frame).
inline bool shape_at(const float (*rows)[4], int n, int r, float tw, float th) {
    if (r < 8 || r >= n) return false;
    const float* size = rows[r];
    const float* rect = rows[r - 1];
    const float* fov = rows[r - 2];
    const float* jit = rows[r - 4];
    if (!size_row(size, tw, th)) return false;
    for (int i = 0; i < 4; ++i)
        if (!(fov[i] > 0.0f && fov[i] < 3.1416f)) return false;  // also false for NaN
    if (!finite4(rect) || !whole(rect[0]) || !whole(rect[1]) || rect[0] < 0 || rect[1] < 0 ||
        rect[0] + size[0] > tw || rect[1] + size[1] > th)
        return false;
    if (!jitter_pair(jit[0], jit[1], size[0], size[1]) || !jitter_pair(jit[2], jit[3], size[0], size[1])) return false;
    for (int i = r - 8; i < r - 4; ++i)
        if (!finite4(rows[i]) || std::fabs(rows[i][0]) > 1e7f || std::fabs(rows[i][1]) > 1e7f ||
            std::fabs(rows[i][2]) > 1e7f || std::fabs(rows[i][3]) > 1e7f)
            return false;
    return true;
}
}  // namespace view_layout_detail

// cur and prev: the whole view buffer (n rows) at two consecutive frames' TAA passes, tw x th the TAA
// target. 1: *out set (the row Unreal 4.18 uses first, else the lowest); 0: no row fits both frames.
inline int find_view_layout(const float (*cur)[4], const float (*prev)[4], int n, unsigned tw, unsigned th,
                            ViewLayout* out) {
    using namespace view_layout_detail;
    const float w = static_cast<float>(tw), h = static_cast<float>(th);
    const auto fits = [&](int r, bool known) {
        if (!shape_at(cur, n, r, w, h) || !shape_at(prev, n, r, w, h)) return false;
        const float* j = cur[r - 4];
        const float* pj = prev[r - 4];
        // The jitter moves; elsewhere Unreal's last-frame jitter in zw must confirm the row too.
        return (j[0] != pj[0] || j[1] != pj[1]) && (known || (j[2] == pj[0] && j[3] == pj[1]));
    };
    // The 4.18 rows (played in FF7 Remake) need only the shape and a moving jitter.
    int found = fits(kViewLayout418.view_size, true) ? kViewLayout418.view_size : -1;
    for (int r = 8; found < 0 && r < n; ++r)
        if (fits(r, false)) found = r;
    if (found < 0) return 0;
    // The camera cut row only at the 4.18 rows, and only where it holds a flag (0 or 1) in both frames:
    // another version with the same rows up to here may keep something else there.
    const int c = kViewLayout418.cut;
    const auto flag = [](float v) { return v == 0.0f || v == 1.0f; };
    const bool cut = found == kViewLayout418.view_size && c < n && flag(cur[c][1]) && flag(prev[c][1]);
    *out = {found - 8, found - 4, found - 1, found, cut ? c : -1};
    return 1;
}

}  // namespace tessera
