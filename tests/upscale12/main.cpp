// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 upscaler test: FSR 3.1, FSR 4 or XeSS through upscale12.cpp (D3D12 bridge), or any upscaler through
// upscale_vk.cpp under DXVK, on this machine's GPU and synthetic inputs (a gradient, moving jitter).
//   upscale12_test.exe 1|2|3|4 [inplace|dxvk]   (1 DLSS, 2 FSR 3.1, 3 XeSS, 4 FSR 4: bridge only, FSR 3.1 where this
//   card and DLLs have no FSR 4; the DLLs come from Tessera's download cache;
//   inplace: the output is the bridge's own texture, as the layer reads it, with no copy;
//   dxvk: the Vulkan backends through Tessera's Vulkan layer, run beside DXVK's d3d11.dll by build.ps1)
//   upscale12_test.exe rcas: the sharpening after the upscalers (rcas.h) on a synthetic image
//   upscale12_test.exe layout: the Unreal 4 view buffer rows (view_layout.h) found in synthetic frames
//   upscale12_test.exe find: any engine's TAA pass by its history loop (taa_find.h) in synthetic frames
//   upscale12_test.exe jitter: the jitter in a pass's constants (jitter_find.h) in synthetic series
//   upscale12_test.exe motion: the velocity encoding probe (motion_find.h) on synthetic sums and images
//   upscale12_test.exe any: Q5 step 4's probe and velocity conversion (any_find.h) on synthetic sums and images
// Exit 0: the output is the input's size x1.5 and its mean colour matches the
// input's; 2: the backend is not available here (skipped); 1: failure.
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "log.h"
#include "upscale12.h"
#include "upscale_vk.h"
#include "ngx.h"
#include "rcas.h"
#include "view_layout.h"
#include "taa_find.h"
#include "jitter_find.h"
#include "motion_find.h"
#include "any_find.h"

#include <d3dcompiler.h>

namespace {
constexpr UINT kRw = 1288, kRh = 724, kOw = 1920, kOh = 1080;  // FF7 Remake at 67%

void print_line(const char* line, int n) { fwrite(line, 1, static_cast<size_t>(n), stdout); }

// R16G16B16A16_FLOAT from float (no denormals, no NaN in the test data).
uint16_t half(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int e = static_cast<int>((x >> 23) & 0xff) - 127 + 15;
    if (e <= 0) return static_cast<uint16_t>(sign);
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e) << 10) | ((x >> 13) & 0x3ffu));
}
float from_half(uint16_t h) {
    const uint32_t e = (h >> 10) & 0x1f, m = h & 0x3ff;
    float v = e ? ldexpf(1.0f + static_cast<float>(m) / 1024.0f, static_cast<int>(e) - 15) : ldexpf(static_cast<float>(m) / 1024.0f, -14);
    return (h & 0x8000) ? -v : v;
}

ID3D11Texture2D* tex(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT f, UINT bind, const void* data, UINT pitch) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.Format = f, d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind;
    D3D11_SUBRESOURCE_DATA s = {data, pitch, 0};
    ID3D11Texture2D* t = nullptr;
    return SUCCEEDED(dev->CreateTexture2D(&d, data ? &s : nullptr, &t)) ? t : nullptr;
}

// `rcas`: the sharpening every upscaler's image gets (rcas.h) on a synthetic FP16 HDR image, at 1 % and
// 100 %: a flat half stays as it was, a step (0.2 to 4.0) gains contrast, no pixel goes past its five
// pixels' range by more than half of it (tone-mapped), lone highlights (2 and 10 over 1) stay below twice
// their value plus one, a red-blue edge keeps each pixel's colour (no fringes), 1 % changes less than
// 100 %, and nothing is NaN or infinite.
int rcas_test() {
    constexpr UINT kW = 256, kH = 192, kSpikes = 128, kColour = 160;  // rows: lone highlights, then colours
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("SKIP no hardware D3D11 device\n");
        return 2;
    }
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    if (!compile || FAILED(compile(tessera::kRcasCs, sizeof tessera::kRcasCs - 1, "rcas", nullptr, nullptr, "main", "cs_5_0",
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)) ||
        FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs))) {
        printf("FAIL rcas shader: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
        return 1;
    }
    // Rows 0-127: left half flat 0.5; right half: columns 128-191 at 0.2, 192-255 at 4.0 (HDR), with a
    // 1-pixel noise pattern. Rows 128-159: 1.0 with a lone pixel every 4, at 2.0 (left half) or 10.0.
    // Rows 160-191: red (0.8, 0.2, 0.2) on the left, blue (0.2, 0.2, 3.0) on the right.
    static float src[kW * kH * 3];
    static uint16_t img[kW * kH * 4];
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const float v = y >= kSpikes ? (x % 4 == 2 && y % 4 == 2 ? (x < 128 ? 2.0f : 10.0f) : 1.0f)
                            : x < 128 ? 0.5f : (x < 192 ? 0.2f : 4.0f) * ((x + y) % 7 == 0 ? 1.1f : 1.0f);
            const float red[3] = {0.8f, 0.2f, 0.2f}, blue[3] = {0.2f, 0.2f, 3.0f};
            uint16_t* p = img + (y * kW + x) * 4;
            for (int ch = 0; ch < 3; ++ch) {
                const float c = y < kColour ? v : x < 128 ? red[ch] : blue[ch];
                src[(y * kW + x) * 3 + ch] = c;
                p[ch] = half(c);
            }
            p[3] = half(1.0f);
        }
    ID3D11Texture2D* in = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, img, kW * 8);
    ID3D11Texture2D* out = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ID3D11Buffer* cb = nullptr;
    D3D11_TEXTURE2D_DESC sd = {kW, kH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    ID3D11Texture2D* st = nullptr;
    if (!in || !out || FAILED(dev->CreateShaderResourceView(in, nullptr, &srv)) ||
        FAILED(dev->CreateUnorderedAccessView(out, nullptr, &uav)) || FAILED(dev->CreateBuffer(&bd, nullptr, &cb)) ||
        FAILED(dev->CreateTexture2D(&sd, nullptr, &st))) {
        printf("FAIL rcas textures\n");
        return 1;
    }
    double change[2] = {};  // |out - in| summed on the step's two columns, at 1 % and 100 %
    bool pass = true;
    for (int run = 0; run < 2; ++run) {
        const int percent = run ? 100 : 1;
        const float p[4] = {tessera::rcas_amount(percent), static_cast<float>(kW), static_cast<float>(kH), 0};
        ctx->UpdateSubresource(cb, 0, nullptr, p, 0, 0);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 1, &srv);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
        ctx->CopyResource(st, out);
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) return printf("FAIL rcas readback\n"), 1;
        int bad = 0, flat = 0, halo = 0, blown = 0, hue = 0;
        float worst = 0;  // overshoot past the five pixels' range, as a share of that range (tone-mapped)
        double dark = 0, bright = 0;
        auto at = [&](int x, int y) {
            x = x < 0 ? 0 : x >= static_cast<int>(kW) ? kW - 1 : x, y = y < 0 ? 0 : y >= static_cast<int>(kH) ? kH - 1 : y;
            return src[(y * kW + x) * 3];
        };
        for (UINT y = 0; y < kH; ++y) {
            const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const char*>(map.pData) + y * map.RowPitch);
            for (UINT x = 0; x < kW; ++x) {
                const float o = from_half(row[x * 4]), s = at(x, y);
                if (y >= kColour) {
                    // Luminance sharpening: each channel scaled alike, so the pixel keeps its colour.
                    const float* in_c = src + (y * kW + x) * 3;
                    const float k = o / in_c[0];
                    for (int ch = 1; ch < 3; ++ch)
                        if (fabsf(from_half(row[x * 4 + ch]) / in_c[ch] - k) > 0.004f * k + 0.002f) ++hue;
                    if (!(o >= 0 && o < 100)) ++bad;
                    continue;
                }
                if (!(o >= 0 && o < 100)) ++bad;
                if (y + 1 < kSpikes && x > 0 && x < 127 && fabsf(o - s) > 0.002f) ++flat;  // row 127 borders the highlights
                float lo = s, hi = s;
                for (float n : {at(x - 1, y), at(x + 1, y), at(x, y - 1), at(x, y + 1)}) lo = n < lo ? n : lo, hi = n > hi ? n : hi;
                // The limits rcas.h keeps in the tone-mapped space it works in (v / (v + 1)): at most half
                // the five pixels' range past them, and never past twice the brightest plus one.
                auto tm = [](float v) { return v / (v + 1.0f); };
                const float to = tm(o), tlo = tm(lo), thi = tm(hi);
                const float past = to < tlo ? tlo - to : to > thi ? to - thi : 0.0f;
                if (y + 1 < kColour && thi > tlo && past / (thi - tlo) > worst) worst = past / (thi - tlo);
                if (y + 1 < kColour && past > 0.5f * (thi - tlo) + 0.002f) ++halo;  // row 159 borders the colours
                if (o > 2.0f * hi + 1.0f + 0.01f * hi) ++blown;
                if (y < kSpikes && x == 191 && (x + y) % 7) dark += o, change[run] += fabsf(o - s);
                if (y < kSpikes && x == 192 && (x + y) % 7) bright += o, change[run] += fabsf(o - s);
            }
        }
        ctx->Unmap(st, 0);
        // The step's dark side darker, bright side brighter, at 100 %.
        const bool contrast = !run || (dark < 0.2 * 0.99 * kSpikes * 6 / 7 && bright > 4.0 * kSpikes * 6 / 7);
        printf("rcas %d%%: %d bad, %d flat pixels changed, %d past their range by over half of it (worst %.2f), %d highlights blown, %d colours changed, step change %.4f%s\n",
               percent, bad, flat, halo, worst, blown, hue, change[run], contrast ? "" : " (no added contrast)");
        pass = pass && !bad && !flat && !halo && !blown && !hue && contrast;
    }
    pass = pass && change[0] < change[1];
    printf("%s Q3 sharpening (RCAS)\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

// `layout`: the view buffer rows (view_layout.h) found in two synthetic frames of an Unreal 4 view
// buffer: at the 4.18 rows (with the camera cut row where it holds a flag), shifted by 8 rows (no cut row), and not found
// where the jitter's zw is not the last frame's xy, where the jitter stands still, or where an earlier
// size pair has no jitter before it (it must not be taken).
int layout_test() {
    constexpr int kN = 240;
    // FF7 Remake at 67%: a 1288x724 TAA target, a 1287x724 view; the rows as its log showed them.
    constexpr unsigned kTw = 1288, kTh = 724;
    static float a[kN][4], b[kN][4];
    const auto fill = [](float (*f)[4], int size_row, float jx, float jy, float px, float py, bool decoy, float cut) {
        for (int i = 0; i < kN; ++i)
            for (int c = 0; c < 4; ++c) f[i][c] = 1000.0f + static_cast<float>(i * 4 + c) * 0.37f;  // no pattern
        for (int i = 0; i < 4; ++i)
            for (int c = 0; c < 4; ++c) f[size_row - 8 + i][c] = i == c ? 1.0f : 0.0f;  // ClipToPrevClip
        const float w = 1287, h = 724;
        const float jit[4] = {jx / w, jy / h, px / w, py / h};
        memcpy(f[size_row - 4], jit, sizeof jit);
        const float clip[4] = {0, 0, 0, 0}, fov[4] = {1.5708f, 1.02478f, 1.5708f, 1.02478f};
        const float rect[4] = {0, 0, 0, 0}, size[4] = {w, h, 1 / w, 1 / h};
        const float scale_bias[4] = {0.499612f, -0.5f, 0.5f, 0.499612f};  // ScreenPositionScaleBias
        memcpy(f[size_row - 3], clip, sizeof clip);
        memcpy(f[size_row - 2], fov, sizeof fov);
        memcpy(f[size_row - 1], rect, sizeof rect);
        memcpy(f[size_row], size, sizeof size);
        memcpy(f[size_row + 1], scale_bias, sizeof scale_bias);
        f[size_row + 18][1] = cut;  // 4.18: the camera cut flag
        if (decoy) {  // field of view, origin and size with no jitter before them
            memcpy(f[39], fov, sizeof fov);
            memcpy(f[40], rect, sizeof rect);
            memcpy(f[41], size, sizeof size);
        }
    };
    struct Case {
        const char* name;
        int row;
        float pzw;  // offset added to the second frame's zw (0: Unreal's last-frame jitter)
        bool still, decoy;
        float cut_value;  // what the 4.18 camera cut row holds
        int want;   // expected view size row, -1 none
        int cut;
    } cases[] = {
        {"4.18 rows", 122, 0, false, false, 0, 122, 140},
        {"4.18 rows, no flag in the cut row", 122, 0, false, false, 7.5f, 122, -1},
        {"shifted 8 rows", 130, 0, false, true, 0, 130, -1},
        {"zw not the last jitter", 130, 0.25f, false, false, 0, -1, -1},
        {"jitter standing still", 130, 0, true, false, 0, -1, -1},
        {"4.18 rows, zw unused", 122, 0.25f, false, false, 0, 122, 140},
    };
    int bad = 0;
    for (const Case& c : cases) {
        fill(b, c.row, 0.25f, -0.125f, -0.375f, 0.0625f, c.decoy, c.cut_value);  // the earlier frame
        const float jx = c.still ? 0.25f : -0.3125f, jy = c.still ? -0.125f : 0.4375f;
        fill(a, c.row, jx, jy, 0.25f + c.pzw, -0.125f, c.decoy, c.cut_value);
        tessera::ViewLayout l = {};
        const int got = tessera::find_view_layout(a, b, kN, kTw, kTh, &l) ? l.view_size : -1;
        const bool ok = got == c.want && (got < 0 || (l.clip_to_prev == got - 8 && l.jitter == got - 4 &&
                                                       l.rect_min == got - 1 && l.cut == c.cut));
        printf("layout %s: %s (view size row %d, cut %d)\n", c.name, ok ? "ok" : "WRONG", got, got < 0 ? -1 : l.cut);
        bad += !ok;
    }
    printf("%s layout: %d of %d cases wrong\n", bad ? "FAIL" : "PASS", bad, static_cast<int>(sizeof cases / sizeof *cases));
    return bad ? 1 : 0;
}

// `find`: the history loop (taa_find.h) over 4 synthetic frames: a TAA pass with ping-pong history
// (as Unity's), one whose history is a copy of its output made at its end, one whose copy is made early
// in the next frame, all after 3000 scene draws, and passes that must not be taken: a pooled
// target written before it is read in the same frame, and a texture read by another shader than the
// one that wrote it the frame before.
int find_test() {
    static tessera::TaaFinder f;
    int tex[16];
    const auto t = [&](int i) { return tessera::FindTex{&tex[i], 1920, 1080, 10}; };
    enum { kColour, kDepth, kVelocity, kHistA, kHistB, kOut, kOut2, kHist2, kPool, kOther, kOut3, kHist3 };
    const auto pass = [&](uint64_t shader, std::initializer_list<int> outs, std::initializer_list<int> ins) {
        tessera::FindPass p = {};
        p.shader = shader;
        for (int o : outs) p.out[p.nout++] = t(o);
        uint8_t slot = 0;
        for (int i : ins) p.in_slot[p.nin] = slot++, p.in[p.nin++] = t(i);
        f.on_pass(p);
    };
    f.reset_frames();
    for (int frame = 0; frame < 4; ++frame) {
        f.begin_frame();
        const int cur = frame % 2 ? kHistB : kHistA, prev = frame % 2 ? kHistA : kHistB;
        f.on_copy(&tex[kHist3], &tex[kOut3]);  // last frame's output copied as the history first
        pass(0xCC, {kColour}, {kOther});  // reads, before 0x70 writes it, the texture 0x70 wrote last frame
        for (int d = 0; d < 3000; ++d) pass(0x60, {kColour, kVelocity, kDepth}, {});  // scene, many draws
        pass(0x70, {kPool}, {});                                   // pooled target written first ...
        pass(0x70, {kOther}, {kPool});                             // ... then read: same frame
        pass(0xAA, {kOut, cur}, {kColour, prev, kDepth, kVelocity});  // TAA, ping-pong
        pass(0xBB, {kOut2}, {kColour, kHist2});                    // TAA whose history is a copy
        f.on_copy(&tex[kHist2], &tex[kOut2]);
        pass(0xDD, {kOut3}, {kColour, kHist3});                    // TAA reading the early copy
    }
    int bad = 0;
    const auto expect = [&](uint64_t shader, int hits, int slot) {
        for (int i = 0; i < f.count(); ++i)
            if (f.candidate(i).shader == shader) {
                const bool ok = f.candidate(i).hits == hits && f.candidate(i).history_slot == slot;
                printf("find %llx: %s (%d frames, history t%d)\n", static_cast<unsigned long long>(shader),
                       ok ? "ok" : "WRONG", f.candidate(i).hits, f.candidate(i).history_slot);
                bad += !ok;
                return;
            }
        printf("find %llx: %s\n", static_cast<unsigned long long>(shader), hits ? "WRONG (not found)" : "ok (not taken)");
        bad += hits != 0;
    };
    expect(0xAA, 3, 1);
    expect(0xBB, 3, 1);
    expect(0xDD, 3, 1);
    expect(0x70, 0, 0);
    expect(0xCC, 0, 0);
    expect(0x60, 0, 0);
    bad += f.count() != 3;
    printf("%s find: %d candidates (3 expected), %d wrong\n", bad ? "FAIL" : "PASS", f.count(), bad);
    return bad ? 1 : 0;
}

// `jitter`: the jitter search (jitter_find.h) over 128 synthetic frames of a 64-float buffer: a Halton
// 16 jitter in clip space (as Unreal's), its last-frame copy, a Halton 8 jitter in UV (as Unity's) and
// a random dither offset under half a pixel (reported, but not periodic) among a frame time, a moving
// camera position and constants, which must not be taken.
float halton(int i, int b) {
    float f = 1, r = 0;
    for (; i > 0; i /= b) f /= static_cast<float>(b), r += f * static_cast<float>(i % b);
    return r;
}
int jitter_test() {
    constexpr int kN = 128, kF = 64;
    constexpr float kW = 1920, kH = 1080;
    static float s[kN][kF];
    uint64_t frames[kN];
    unsigned rnd = 12345;
    const auto next = [&] { return (rnd = rnd * 1664525u + 1013904223u) / 4294967296.0f; };
    for (int t = 0; t < kN; ++t) {
        frames[t] = 1000 + static_cast<uint64_t>(t);
        float* f = s[t];
        for (int i = 0; i < kF; ++i) f[i] = 3.0f;                       // constants
        const auto clip = [&](int k, float* out) {
            out[0] = (halton(k % 16 + 1, 2) - 0.5f) * 2 / kW, out[1] = (halton(k % 16 + 1, 3) - 0.5f) * 2 / kH;
        };
        clip(t, f + 8);
        clip(t + 15, f + 10);                                            // the frame before (period 16)
        f[16] = next() - 0.5f, f[17] = next() - 0.5f;                    // dither, pixels
        f[20] = 0.016f * static_cast<float>(t);                          // time
        f[24] = 100 + 0.3f * static_cast<float>(t), f[25] = 2, f[26] = -40 + 0.1f * static_cast<float>(t);  // camera
        f[32] = (halton(t % 8 + 1, 2) - 0.5f) / kW, f[33] = (halton(t % 8 + 1, 3) - 0.5f) / kH;  // UV
    }
    tessera::JitterHit hits[8];
    const int n = tessera::find_jitter(&s[0][0], frames, kN, kF, kW, kH, hits, 8);
    struct Want {
        int index;
        tessera::JitterUnit unit;
        int period, lags;
    } want[] = {{8, tessera::kJitterClip, 16, -1}, {10, tessera::kJitterClip, 16, 8}, {32, tessera::kJitterUv, 8, -1},
                {16, tessera::kJitterPixels, 0, -1}};
    int bad = n != 4;
    for (int i = 0; i < n; ++i) {
        const tessera::JitterHit& h = hits[i];
        const bool ok = i < 4 && h.index == want[i].index && h.unit == want[i].unit && h.period == want[i].period &&
                        h.lags == want[i].lags;
        printf("jitter floats %d-%d: unit %d, %.2f px, period %d, lags %d: %s\n", h.index, h.index + 1, h.unit, h.max_px,
               h.period, h.lags, ok ? "ok" : "WRONG");
        bad += !ok;
    }
    printf("%s jitter: %d hits (4 expected), %d wrong\n", bad ? "FAIL" : "PASS", n, bad);
    return bad ? 1 : 0;
}

// `motion`: the velocity encoding probe (motion_find.h). First the vote on synthetic sums: the candidate
// lowest in most frames ranked first and clear, frames with too few samples or no candidate under no
// motion not counted, two candidates tied not clear. Then the shader on a 256x192 FP16 history with a
// smooth detailed pattern and this frame's colour moved by a known motion (last frame's position = pixel
// + motion), its velocity written in a known encoding: R16G16_UNORM "2x UV x- y+" (as Unreal 4's, with a
// 32x32 block of raw 0, not written, which must be skipped), R16G16_FLOAT "UV x+ y+" and "NDC x+ y-";
// 8 frames each, with different motions: the encoding must come out first and clear.
float motion_pattern(float x, float y) {
    return 1 + 0.5f * sinf(x * 0.37f) * cosf(y * 0.29f) + 0.3f * sinf((x + 2 * y) * 0.11f);
}
int motion_test() {
    using tessera::MotionVote;
    using tessera::kMotionCandidates;
    char name[32], other[32], third[32];
    int bad = 0;
    // The vote.
    {
        const auto frame = [](MotionVote& v, uint32_t samples, int low, double low_err, int next, double next_err,
                              double rest) {
            uint32_t s[kMotionCandidates + 1];
            s[0] = 100000;
            for (int c = 1; c < kMotionCandidates; ++c) s[c] = static_cast<uint32_t>(rest * s[0]);
            s[low] = static_cast<uint32_t>(low_err * s[0]);
            s[next] = static_cast<uint32_t>(next_err * s[0]);
            s[kMotionCandidates] = samples;
            v.add(s);
        };
        MotionVote a = {};
        for (int i = 0; i < 8; ++i) frame(a, 3000, 7, 0.3, 3, 0.5, 0.9);
        for (int i = 0; i < 2; ++i) frame(a, 3000, 3, 0.25, 7, 0.3, 0.9);  // the other one wins a few
        for (int i = 0; i < 3; ++i) frame(a, 100, 7, 0.1, 3, 0.5, 0.9);    // too few samples
        for (int i = 0; i < 2; ++i) frame(a, 3000, 7, 0.9, 3, 0.95, 1.0);  // nothing under no motion
        int order[kMotionCandidates - 1];
        a.ranked(order);
        const bool ok_a = a.seen == 15 && a.moving == 10 && order[0] == 7 && order[1] == 3 && a.wins[7] == 8 &&
                          a.wins[3] == 2 && a.clear();
        printf("motion vote: %d of %d frames counted, first %s %.2f, second %s %.2f, %s: %s\n", a.moving, a.seen,
               tessera::motion_name(order[0], name, sizeof name), a.mean(order[0]),
               tessera::motion_name(order[1], other, sizeof other), a.mean(order[1]), a.clear() ? "clear" : "not clear",
               ok_a ? "ok" : "WRONG");
        MotionVote b = {};
        for (int i = 0; i < 10; ++i) frame(b, 3000, 5, 0.4, 9, 0.4, 0.9);
        b.ranked(order);
        const bool ok_b = b.moving == 10 && !b.clear();
        printf("motion vote, two tied: %s and %s, %s: %s\n", tessera::motion_name(order[0], name, sizeof name),
               tessera::motion_name(order[1], other, sizeof other), b.clear() ? "clear" : "not clear",
               ok_b ? "ok" : "WRONG");
        bad += !ok_a + !ok_b;
    }
    if (bad) {
        printf("FAIL motion: the vote\n");
        return 1;
    }
    // The shader.
    constexpr UINT kW = 256, kH = 192, kFrames = 8;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("SKIP no hardware D3D11 device\n");
        return 2;
    }
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3DBlob *code = nullptr, *errors = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    if (!compile || FAILED(compile(tessera::kMotionFindCs, sizeof tessera::kMotionFindCs - 1, "motion_find", nullptr, nullptr,
                                   "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)) ||
        FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs))) {
        printf("FAIL motion shader: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
        return 1;
    }
    static uint16_t hist[kW * kH * 4], colour[kW * kH * 4], vel[kW * kH * 2];
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x)
            for (int ch = 0; ch < 4; ++ch)
                hist[(y * kW + x) * 4 + ch] = half(ch < 3 ? motion_pattern(static_cast<float>(x), static_cast<float>(y)) : 1.0f);
    ID3D11Texture2D* hist_tex = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, hist, kW * 8);
    ID3D11Texture2D* colour_tex = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* vel_unorm = tex(dev, kW, kH, DXGI_FORMAT_R16G16_UNORM, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* vel_float = tex(dev, kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11ShaderResourceView *hist_srv = nullptr, *colour_srv = nullptr, *unorm_srv = nullptr, *float_srv = nullptr;
    D3D11_SAMPLER_DESC smp = {};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* linear = nullptr;
    D3D11_BUFFER_DESC pd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC bd = {(kMotionCandidates + 1) * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                            D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    D3D11_BUFFER_DESC rd = {(kMotionCandidates + 1) * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kMotionCandidates + 1;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    ID3D11Buffer *params = nullptr, *sums = nullptr, *st = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    if (!hist_tex || !colour_tex || !vel_unorm || !vel_float ||
        FAILED(dev->CreateShaderResourceView(hist_tex, nullptr, &hist_srv)) ||
        FAILED(dev->CreateShaderResourceView(colour_tex, nullptr, &colour_srv)) ||
        FAILED(dev->CreateShaderResourceView(vel_unorm, nullptr, &unorm_srv)) ||
        FAILED(dev->CreateShaderResourceView(vel_float, nullptr, &float_srv)) ||
        FAILED(dev->CreateSamplerState(&smp, &linear)) || FAILED(dev->CreateBuffer(&pd, nullptr, &params)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &sums)) || FAILED(dev->CreateUnorderedAccessView(sums, &ud, &uav)) ||
        FAILED(dev->CreateBuffer(&rd, nullptr, &st))) {
        printf("FAIL motion textures\n");
        return 1;
    }
    const float motions[kFrames][2] = {{3.2f, -1.7f}, {-2.5f, 2.1f}, {4.0f, 1.3f}, {-1.8f, -3.1f},
                                       {2.7f, 2.9f},  {-3.6f, 1.2f}, {1.4f, -2.6f}, {-1.3f, 3.4f}};
    struct Case {
        const char* what;
        bool unorm;
        int encoding;  // the candidate it is written in
        bool zero_block;
    } cases[] = {{"R16G16_UNORM", true, 14, true}, {"R16G16_FLOAT", false, 9, false}, {"R16G16_FLOAT", false, 7, false}};
    for (const Case& k : cases) {
        // The candidate's scale and signs, as the shader decodes them: motion = sign * scale * (v - bias).
        const int e = k.encoding - 1, scale = e / 4;
        const float mul[2] = {scale == 0 ? 1.0f : scale == 1 ? kW * 0.5f : scale == 2 ? kW * 1.0f : kW * 2.0f,
                              scale == 0 ? 1.0f : scale == 1 ? kH * 0.5f : scale == 2 ? kH * 1.0f : kH * 2.0f};
        const float sgn[2] = {(e & 1) ? -1.0f : 1.0f, (e & 2) ? -1.0f : 1.0f};
        const float bias = k.unorm ? 0.5f : 0.0f;
        MotionVote v = {};
        const uint32_t want_samples = (kW / 4) * (kH / 4) - (k.zero_block ? 8 * 8 : 0);
        int wrong_samples = 0;
        for (UINT f = 0; f < kFrames; ++f) {
            const float mx = motions[f][0], my = motions[f][1];
            for (UINT y = 0; y < kH; ++y)
                for (UINT x = 0; x < kW; ++x) {
                    const float c = motion_pattern(static_cast<float>(x) + mx, static_cast<float>(y) + my);
                    for (int ch = 0; ch < 4; ++ch) colour[(y * kW + x) * 4 + ch] = half(ch < 3 ? c : 1.0f);
                    const bool zero = k.zero_block && x >= 64 && x < 96 && y >= 64 && y < 96;
                    const float enc[2] = {bias + mx / mul[0] * sgn[0], bias + my / mul[1] * sgn[1]};
                    for (int ch = 0; ch < 2; ++ch)
                        vel[(y * kW + x) * 2 + ch] = zero ? 0 : k.unorm ? static_cast<uint16_t>(enc[ch] * 65535.0f + 0.5f) : half(enc[ch]);
                }
            ctx->UpdateSubresource(colour_tex, 0, nullptr, colour, kW * 8, 0);
            ctx->UpdateSubresource(k.unorm ? vel_unorm : vel_float, 0, nullptr, vel, kW * 4, 0);
            const float p[8] = {kW, kH, 1.0f / kW, 1.0f / kH, kW, kH, bias, 4};
            ctx->UpdateSubresource(params, 0, nullptr, p, 0, 0);
            ID3D11ShaderResourceView* in[3] = {colour_srv, hist_srv, k.unorm ? unorm_srv : float_srv};
            ctx->CSSetShader(cs, nullptr, 0);
            ctx->CSSetShaderResources(0, 3, in);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            ctx->CSSetSamplers(0, 1, &linear);
            ctx->CSSetConstantBuffers(0, 1, &params);
            const UINT zero[4] = {};
            ctx->ClearUnorderedAccessViewUint(uav, zero);
            ctx->Dispatch((kW + 31) / 32, (kH + 31) / 32, 1);
            ctx->CopyResource(st, sums);
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) return printf("FAIL motion readback\n"), 1;
            uint32_t s[kMotionCandidates + 1];
            memcpy(s, map.pData, sizeof s);
            ctx->Unmap(st, 0);
            wrong_samples += s[kMotionCandidates] != want_samples;
            v.add(s);
        }
        int order[kMotionCandidates - 1];
        v.ranked(order);
        const bool ok = order[0] == k.encoding && v.clear() && v.moving == static_cast<int>(kFrames) && !wrong_samples;
        printf("motion %s %s: %d of %d frames with motion, first %s %.3f (best in %d), second %s %.3f, %s, %d frames with other than %u samples: %s\n",
               k.what, tessera::motion_name(k.encoding, name, sizeof name), v.moving, v.seen,
               tessera::motion_name(order[0], other, sizeof other), v.mean(order[0]), v.wins[order[0]],
               tessera::motion_name(order[1], third, sizeof third), v.mean(order[1]), v.clear() ? "clear" : "not clear",
               wrong_samples, want_samples, ok ? "ok" : "WRONG");
        bad += !ok;
    }
    printf("%s motion: %d wrong\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}

// `any`: Q5 step 4 (any_find.h). First the vote on synthetic sums: a jitter convention ahead of the rest is
// clear, reversed Z and a complete velocity pass, an Unreal-like frame (standard depth here, velocity 0
// where the camera alone moved) fails both. Then the probe shader on a 256x192 FP16 history (the pattern
// unjittered) and this frame's colour moved by a known motion and shifted by a known jitter J (colour at p
// = history at p + motion - J), with its R32 depth: a Unity-like case (R16G16_FLOAT "UV x+ y+", jitter in
// UV with J = (x w, -y h), reversed Z) must give "x+ y-", reversed Z and no partial velocity; an Unreal-like
// one (R16G16_UNORM "2x UV x- y+" written only in a block, the camera moving everywhere, standard depth)
// must give a standard depth and partial velocity. Last, the conversion for the upscaler
// (kAnyMotionCs) of both encodings, in pixels. A hardware device, else WARP (the CI runner has no GPU).
int any_test() {
    using tessera::AnyVote;
    using tessera::kAnySums;
    char name[32], other[32];
    int bad = 0;
    {
        uint32_t s[kAnySums];
        AnyVote a = {};
        for (int f = 0; f < 40; ++f) {
            for (int c = 0; c < 9; ++c) s[c] = 50000;
            s[3] = 20000, s[1] = 40000, s[7] = 30000;
            s[9] = 3000, s[10] = 2900, s[11] = 100, s[12] = 3000, s[13] = 500, s[14] = 9000, s[15] = 40000, s[16] = 2500;
            a.add(s, f % 2 ? 0.3f : -0.3f, 0.2f);
        }
        int x, y;
        a.best(false, &x, &y);
        const bool ok_a = x == 3 && a.jitter_clear(false) && a.depth() == 1 && !a.velocity_partial();
        printf("any vote: %d counted, first %s %.2f, next %s %.2f, depth %d, partial %d: %s\n", a.counted,
               tessera::jitter_name(x, name, sizeof name), a.mean(x), tessera::jitter_name(y, other, sizeof other), a.mean(y),
               a.depth(), a.velocity_partial(), ok_a ? "ok" : "WRONG");
        AnyVote b = {};
        for (int f = 0; f < 40; ++f) {
            for (int c = 0; c < 9; ++c) s[c] = 50000;
            s[9] = 4500, s[10] = 100, s[11] = 4400, s[12] = 200000, s[13] = 2000, s[14] = 9000, s[15] = 40000, s[16] = 2500;
            b.add(s, 0.3f, 0.3f);
        }
        const bool ok_b = !b.jitter_clear(false) && b.depth() == -1 && b.velocity_partial();
        printf("any vote, Unreal-like: clear %d, depth %d, partial %d: %s\n", b.jitter_clear(false), b.depth(),
               b.velocity_partial(), ok_b ? "ok" : "WRONG");
        bad += !ok_a + !ok_b;
    }
    if (bad) {
        printf("FAIL any: the vote\n");
        return 1;
    }
    constexpr UINT kW = 256, kH = 192, kFrames = 12;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("SKIP no D3D11 device\n");
        return 2;
    }
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3D11ComputeShader *cs = nullptr, *conv = nullptr;
    for (int i = 0; i < 2; ++i) {
        ID3DBlob *code = nullptr, *errors = nullptr;
        const char* src = i ? tessera::kAnyMotionCs : tessera::kAnyProbeCs;
        const size_t n = i ? sizeof tessera::kAnyMotionCs - 1 : sizeof tessera::kAnyProbeCs - 1;
        if (!compile || FAILED(compile(src, n, "any", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                       &code, &errors)) ||
            FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, i ? &conv : &cs))) {
            printf("FAIL any shader: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
            return 1;
        }
        code->Release();
    }
    static uint16_t hist[kW * kH * 4], colour[kW * kH * 4], vel[kW * kH * 2];
    static float depth[kW * kH];
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x)
            for (int ch = 0; ch < 4; ++ch)
                hist[(y * kW + x) * 4 + ch] = half(ch < 3 ? motion_pattern(static_cast<float>(x), static_cast<float>(y)) : 1.0f);
    ID3D11Texture2D* hist_tex = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, hist, kW * 8);
    ID3D11Texture2D* colour_tex = tex(dev, kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* vel_unorm = tex(dev, kW, kH, DXGI_FORMAT_R16G16_UNORM, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* vel_float = tex(dev, kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* depth_tex = tex(dev, kW, kH, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* motion = tex(dev, kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    D3D11_TEXTURE2D_DESC md = {};
    if (motion) motion->GetDesc(&md);
    md.Usage = D3D11_USAGE_STAGING, md.BindFlags = 0, md.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* motion_st = nullptr;
    ID3D11ShaderResourceView *hist_srv = nullptr, *colour_srv = nullptr, *unorm_srv = nullptr, *float_srv = nullptr, *depth_srv = nullptr;
    ID3D11UnorderedAccessView* motion_uav = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC dv = {};
    dv.Format = DXGI_FORMAT_R32_FLOAT;
    dv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    dv.Texture2D.MipLevels = 1;
    D3D11_SAMPLER_DESC smp = {};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* linear = nullptr;
    D3D11_BUFFER_DESC pd = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC bd = {kAnySums * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                            D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    D3D11_BUFFER_DESC rd = {kAnySums * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kAnySums;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    ID3D11Buffer *params = nullptr, *sums = nullptr, *st = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    if (!hist_tex || !colour_tex || !vel_unorm || !vel_float || !depth_tex || !motion ||
        FAILED(dev->CreateTexture2D(&md, nullptr, &motion_st)) ||
        FAILED(dev->CreateUnorderedAccessView(motion, nullptr, &motion_uav)) ||
        FAILED(dev->CreateShaderResourceView(hist_tex, nullptr, &hist_srv)) ||
        FAILED(dev->CreateShaderResourceView(colour_tex, nullptr, &colour_srv)) ||
        FAILED(dev->CreateShaderResourceView(vel_unorm, nullptr, &unorm_srv)) ||
        FAILED(dev->CreateShaderResourceView(vel_float, nullptr, &float_srv)) ||
        FAILED(dev->CreateShaderResourceView(depth_tex, &dv, &depth_srv)) ||
        FAILED(dev->CreateSamplerState(&smp, &linear)) || FAILED(dev->CreateBuffer(&pd, nullptr, &params)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &sums)) || FAILED(dev->CreateUnorderedAccessView(sums, &ud, &uav)) ||
        FAILED(dev->CreateBuffer(&rd, nullptr, &st))) {
        printf("FAIL any textures\n");
        return 1;
    }
    struct Case {
        const char* what;
        bool unorm;
        int encoding;       // motion_find.h's candidate the velocity is written in
        bool block_only;    // velocity written only in a block (the rest 0 though the camera moves)
        bool reversed;
        float unit[2];      // raw jitter to J in pixels, with the engine's sign
        float unit_px[2];   // what the layer multiplies the raw jitter by before the probe (positive)
        int want_jitter;    // candidate expected, 0 = not checked
        bool want_partial;
    } cases[] = {{"Unity-like", false, 9, false, true, {kW * 1.0f, -1.0f * kH}, {kW * 1.0f, kH * 1.0f}, 3, false},
                 {"Unreal-like", true, 14, true, false, {kW * 0.5f, kH * 0.5f}, {kW * 0.5f, kH * 0.5f}, 0, true}};
    const float motions[kFrames][2] = {{3.2f, -1.7f}, {-2.5f, 2.1f}, {4.0f, 1.3f}, {-1.8f, -3.1f}, {2.7f, 2.9f}, {-3.6f, 1.2f},
                                       {1.4f, -2.6f}, {-1.3f, 3.4f}, {2.2f, 1.9f}, {-2.9f, -1.1f}, {3.3f, 2.4f}, {-1.6f, 2.8f}};
    const float jitter_px[8][2] = {{0.25f, -0.17f}, {-0.31f, 0.28f}, {0.38f, 0.05f}, {-0.12f, -0.36f},
                                   {0.19f, 0.33f}, {-0.42f, -0.21f}, {0.06f, 0.41f}, {-0.27f, 0.14f}};
    for (const Case& k : cases) {
        const int e = k.encoding - 1, scale = e / 4;
        const float mul[2] = {(scale == 0 ? 1.0f : scale == 1 ? kW * 0.5f : scale == 2 ? kW * 1.0f : kW * 2.0f) * ((e & 1) ? -1.0f : 1.0f),
                              (scale == 0 ? 1.0f : scale == 1 ? kH * 0.5f : scale == 2 ? kH * 1.0f : kH * 2.0f) * ((e & 2) ? -1.0f : 1.0f)};
        const float bias = k.unorm ? 0.5f : 0.0f;
        for (UINT i = 0; i < kW * kH; ++i) depth[i] = k.reversed ? 0.02f + 0.001f * (i % 7) : 0.97f + 0.001f * (i % 7);
        ctx->UpdateSubresource(depth_tex, 0, nullptr, depth, kW * 4, 0);
        AnyVote v = {};
        for (int round = 0; round < 4; ++round)
            for (UINT f = 0; f < kFrames; ++f) {
                const float mx = motions[f][0], my = motions[f][1];
                const float* j = jitter_px[(f + round * 3) % 8];  // J in pixels
                const float raw[2] = {j[0] / k.unit[0], j[1] / k.unit[1]};
                for (UINT y = 0; y < kH; ++y)
                    for (UINT x = 0; x < kW; ++x) {
                        const float c = motion_pattern(static_cast<float>(x) + mx - j[0], static_cast<float>(y) + my - j[1]);
                        for (int ch = 0; ch < 4; ++ch) colour[(y * kW + x) * 4 + ch] = half(ch < 3 ? c : 1.0f);
                        const bool written = !k.block_only || (x >= 64 && x < 160 && y >= 48 && y < 144);
                        const float enc[2] = {bias + mx / mul[0], bias + my / mul[1]};
                        for (int ch = 0; ch < 2; ++ch)
                            vel[(y * kW + x) * 2 + ch] =
                                !written ? 0 : k.unorm ? static_cast<uint16_t>(enc[ch] * 65535.0f + 0.5f) : half(enc[ch]);
                    }
                ctx->UpdateSubresource(colour_tex, 0, nullptr, colour, kW * 8, 0);
                ctx->UpdateSubresource(k.unorm ? vel_unorm : vel_float, 0, nullptr, vel, kW * 4, 0);
                const float jx = raw[0] * k.unit_px[0], jy = raw[1] * k.unit_px[1];
                const float p[12] = {kW, kH, 1.0f / kW, 1.0f / kH, kW, kH, bias, 4, mul[0], mul[1], jx, jy};
                ctx->UpdateSubresource(params, 0, nullptr, p, 0, 0);
                ID3D11ShaderResourceView* in[4] = {colour_srv, hist_srv, k.unorm ? unorm_srv : float_srv, depth_srv};
                ctx->CSSetShader(cs, nullptr, 0);
                ctx->CSSetShaderResources(0, 4, in);
                ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
                ctx->CSSetSamplers(0, 1, &linear);
                ctx->CSSetConstantBuffers(0, 1, &params);
                const UINT zero[4] = {};
                ctx->ClearUnorderedAccessViewUint(uav, zero);
                ctx->Dispatch((kW + 31) / 32, (kH + 31) / 32, 1);
                ctx->CopyResource(st, sums);
                D3D11_MAPPED_SUBRESOURCE map = {};
                if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) return printf("FAIL any readback\n"), 1;
                uint32_t s[kAnySums];
                memcpy(s, map.pData, sizeof s);
                ctx->Unmap(st, 0);
                v.add(s, jx, jy);
            }
        int a, b;
        v.best(false, &a, &b);
        // Unreal-like: the unwritten velocity spoils most samples, so the jitter is not required there.
        const bool ok = (!k.want_jitter || (a == k.want_jitter && v.jitter_clear(false))) && v.depth() == (k.reversed ? 1 : -1) &&
                        v.velocity_partial() == k.want_partial;
        printf("any %s: %d counted, jitter first %s %.3f, next %s %.3f, %s; depth %d; %d with motion, velocity 0 at %llu (error %.1f), written at %llu (error %.1f), partial %d: %s\n",
               k.what, v.counted, tessera::jitter_name(a, name, sizeof name), v.mean(a), tessera::jitter_name(b, other, sizeof other),
               v.mean(b), v.jitter_clear(false) ? "clear" : "not clear", v.depth(), v.moving,
               static_cast<unsigned long long>(v.zero_n), v.zero_n ? static_cast<double>(v.zero_err) / v.zero_n : 0.0,
               static_cast<unsigned long long>(v.move_n), v.move_n ? static_cast<double>(v.move_err) / v.move_n : 0.0,
               v.velocity_partial(), ok ? "ok" : "WRONG");
        bad += !ok;
        // The conversion for the upscaler, from the last frame's velocity: pixels to the last position, 0 where unwritten.
        const float cp[8] = {kW, kH, 1, 1, mul[0], mul[1], bias, 0};
        ctx->UpdateSubresource(params, 0, nullptr, cp, 0, 0);
        ID3D11ShaderResourceView* vin = k.unorm ? unorm_srv : float_srv;
        ctx->CSSetShader(conv, nullptr, 0);
        ctx->CSSetShaderResources(0, 1, &vin);
        ctx->CSSetUnorderedAccessViews(0, 1, &motion_uav, nullptr);
        ctx->CSSetConstantBuffers(0, 1, &params);
        ctx->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);
        ctx->CopyResource(motion_st, motion);
        D3D11_MAPPED_SUBRESOURCE mm = {};
        if (FAILED(ctx->Map(motion_st, 0, D3D11_MAP_READ, 0, &mm))) return printf("FAIL any motion readback\n"), 1;
        int wrong = 0;
        float worst = 0;
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const uint16_t* m = reinterpret_cast<const uint16_t*>(static_cast<const char*>(mm.pData) + y * mm.RowPitch) + x * 2;
                const bool written = !k.block_only || (x >= 64 && x < 160 && y >= 48 && y < 144);
                const float want[2] = {written ? motions[kFrames - 1][0] : 0.0f, written ? motions[kFrames - 1][1] : 0.0f};
                for (int ch = 0; ch < 2; ++ch) {
                    const float d = fabsf(from_half(m[ch]) - want[ch]);
                    worst = d > worst ? d : worst;
                    wrong += d > 0.05f;
                }
            }
        ctx->Unmap(motion_st, 0);
        printf("any %s motion conversion: largest error %.4f px, %d values off: %s\n", k.what, worst, wrong, wrong ? "WRONG" : "ok");
        bad += wrong != 0;
    }
    printf("%s any: %d wrong\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "rcas") == 0) return rcas_test();
    if (argc > 1 && strcmp(argv[1], "layout") == 0) return layout_test();
    if (argc > 1 && strcmp(argv[1], "find") == 0) return find_test();
    if (argc > 1 && strcmp(argv[1], "jitter") == 0) return jitter_test();
    if (argc > 1 && strcmp(argv[1], "motion") == 0) return motion_test();
    if (argc > 1 && strcmp(argv[1], "any") == 0) return any_test();
    const int backend = argc > 1 ? atoi(argv[1]) : 2;
    const bool inplace = argc > 2 && strcmp(argv[2], "inplace") == 0;
    const bool dxvk = argc > 2 && strcmp(argv[2], "dxvk") == 0;
    namespace up12 = tessera::up12;
    namespace upvk = tessera::upvk;
    // DLSS without dxvk: NGX on D3D11 (ngx.cpp), as the layer runs it on a game's own D3D11.
    const bool native_dlss = backend == 1 && !dxvk;
    auto ngx_init = [](ID3D11Device* d, int) { return tessera::ngx::init(d); };
    const auto init = dxvk ? &upvk::init : native_dlss ? static_cast<bool (*)(ID3D11Device*, int)>(ngx_init) : &up12::init;
    const auto prepare = dxvk ? &upvk::prepare : native_dlss ? &tessera::ngx::prepare : &up12::prepare;
    const auto evaluate = dxvk ? &upvk::evaluate : native_dlss ? &tessera::ngx::evaluate : &up12::evaluate;
    const auto release = dxvk ? &upvk::release : native_dlss ? &tessera::ngx::release : &up12::release;
    tessera::log_sink(&print_line);
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("SKIP no hardware D3D11 device\n");
        return 2;
    }
    // Inputs as Unreal 4 hands them to its TAA: FP16 colour, R32G8X24 depth (reversed Z), FP16 motion.
    static uint16_t color[kRw * kRh * 4];  // static: too large for the stack
    // The last frame: 1.5x brighter, with a reset, so an upscale that ran a frame late (or not at all) shows.
    static uint16_t last[kRw * kRh * 4];
    double in_mean = 0;
    for (UINT y = 0; y < kRh; ++y)
        for (UINT x = 0; x < kRw; ++x) {
            const float r = 0.2f + 0.6f * static_cast<float>(x) / kRw, g = 0.2f + 0.6f * static_cast<float>(y) / kRh, b = 0.5f;
            uint16_t* p = color + (y * kRw + x) * 4;
            p[0] = half(r), p[1] = half(g), p[2] = half(b), p[3] = half(1.0f);
            uint16_t* l = last + (y * kRw + x) * 4;
            l[0] = half(1.5f * r), l[1] = half(1.5f * g), l[2] = half(1.5f * b), l[3] = half(1.0f);
            in_mean += (r + g + b) / 3.0;
        }
    in_mean /= kRw * kRh;
    static uint32_t depth[kRw * kRh * 2];
    for (UINT i = 0; i < kRw * kRh; ++i) {
        const float z = 0.01f;
        memcpy(&depth[i * 2], &z, 4);
        depth[i * 2 + 1] = 0;
    }
    static uint16_t motion[kRw * kRh * 2] = {};
    ID3D11Texture2D* c = tex(dev, kRw, kRh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, color, kRw * 8);
    ID3D11Texture2D* d = tex(dev, kRw, kRh, DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_SHADER_RESOURCE, depth, kRw * 8);
    ID3D11Texture2D* m = tex(dev, kRw, kRh, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, motion, kRw * 4);
    ID3D11Texture2D* o = tex(dev, kOw, kOh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* dsrv = nullptr;
    if (!c || !d || !m || !o || FAILED(dev->CreateShaderResourceView(d, &sd, &dsrv))) {
        printf("FAIL test textures\n");
        return 1;
    }
    // FSR 4 has no Vulkan backend: under DXVK the layer runs FSR 3.1 (taa.cpp), and so does this test.
    if (!init(dev, dxvk && backend == up12::kFsr4 ? up12::kFsr : backend)) {
        printf("SKIP backend %d not available on this machine\n", backend);
        return 2;
    }
    // XeSS builds its shaders in the background: prepare is retried until they are ready.
    bool ready = false;
    for (int i = 0; i < 600 && !ready; ++i) {
        ready = prepare(ctx, kRw, kRh, kOw, kOh, true);
        if (!ready) Sleep(50);
    }
    if (!ready) {
        printf("FAIL prepare\n");
        return 1;
    }
    // A 16-phase Halton jitter, as a game would send it.
    auto halton = [](int i, int b) {
        float f = 1, r = 0;
        for (; i > 0; i /= b) f /= static_cast<float>(b), r += f * static_cast<float>(i % b);
        return r;
    };
    int ok_frames = 0;
    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceFrequency(&fq);
    constexpr int kFrames = 200;
    if (inplace) {
        ID3D11Texture2D* shared = tessera::up12::shared_output(kOw, kOh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!shared) {
            printf("FAIL shared output\n");
            return 1;
        }
        o->Release();
        o = shared;
        o->AddRef();
    }
    QueryPerformanceCounter(&t0);
    // Frames paced as a swap chain paces them: at most 3 in flight (an event query per frame).
    ID3D11Query* done[3] = {};
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    for (ID3D11Query*& q : done) dev->CreateQuery(&qd, &q);
    for (int f = 0; f < kFrames; ++f) {
        ID3D11Query* q = done[f % 3];
        if (f >= 3)
            while (ctx->GetData(q, nullptr, 0, 0) == S_FALSE) Sleep(0);
        const bool final_frame = f == kFrames - 1;
        if (final_frame) ctx->UpdateSubresource(c, 0, nullptr, last, kRw * 8, 0);
        tessera::ngx::Inputs in = {c, d, m, o, kRw, kRh, halton(f % 16 + 1, 2) - 0.5f, halton(f % 16 + 1, 3) - 0.5f,
                                   f == 0 || final_frame, dsrv};
        ok_frames += evaluate(ctx, in) ? 1 : 0;
        ctx->End(q);
        ctx->Flush();
    }
    for (ID3D11Query* q : done)
        if (q) q->Release();
    // Read back after the last frame.
    D3D11_TEXTURE2D_DESC od;
    o->GetDesc(&od);
    od.BindFlags = 0, od.Usage = D3D11_USAGE_STAGING, od.CPUAccessFlags = D3D11_CPU_ACCESS_READ, od.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    dev->CreateTexture2D(&od, nullptr, &st);
    ctx->CopyResource(st, o);
    D3D11_MAPPED_SUBRESOURCE map = {};
    if (!st || FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &map))) {
        printf("FAIL readback\n");
        return 1;
    }
    QueryPerformanceCounter(&t1);
    double out_mean = 0;
    int bad = 0;
    for (UINT y = 0; y < kOh; ++y) {
        const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const char*>(map.pData) + y * map.RowPitch);
        for (UINT x = 0; x < kOw; ++x) {
            const float r = from_half(row[x * 4]), g = from_half(row[x * 4 + 1]), b = from_half(row[x * 4 + 2]);
            if (!(r >= 0 && g >= 0 && b >= 0 && r < 10 && g < 10 && b < 10)) ++bad;
            else out_mean += (r + g + b) / 3.0;
        }
    }
    ctx->Unmap(st, 0);
    out_mean /= kOw * kOh;
    in_mean *= 1.5;  // the last frame's
    // DXVK: the Vulkan layer records each request after DXVK's submit (its count may trail the readback briefly).
    unsigned ran = kFrames;
    if (dxvk)
        for (int i = 0; i < 100 && (ran = upvk::runs()) < kFrames; ++i) Sleep(10);
    const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    printf("backend %d%s: %d/%d frames, input mean %.4f, output mean %.4f, %d bad pixels, %.1f ms for %d frames (CPU+GPU)\n",
           backend, inplace ? " (in place)" : dxvk ? " (DXVK)" : "", ok_frames, kFrames, in_mean, out_mean, bad, ms, kFrames);
    release();
    if (dxvk) printf("Vulkan layer: %u/%d upscales submitted\n", ran, kFrames);
    const bool pass = ok_frames == kFrames && ran == kFrames && bad == 0 && fabs(out_mean - in_mean) < 0.05 * in_mean;
    if (backend == 4 && !dxvk) printf("FSR 4: %s\n", *up12::ffx_version() ? up12::ffx_version() : "not on this card with these DLLs, FSR 3.1 ran");
    printf("%s Q3 %s, backend %d\n", pass ? "PASS" : "FAIL", dxvk ? "DXVK" : native_dlss ? "D3D11" : "bridge", backend);
    return pass ? 0 : 1;
}
