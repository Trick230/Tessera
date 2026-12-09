// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 upscaler test: FSR 3.1, FSR 4 or XeSS through upscale12.cpp (D3D12 bridge), or any upscaler through
// upscale_vk.cpp under DXVK, on this machine's GPU and synthetic inputs (a gradient, moving jitter).
//   upscale12_test.exe 1|2|3|4 [inplace|dxvk]   (1 DLSS, 2 FSR 3.1, 3 XeSS, 4 FSR 4: bridge only, FSR 3.1 where this
//   card and DLLs have no FSR 4; the DLLs come from Tessera's download cache;
//   inplace: the output is the bridge's own texture, as the layer reads it, with no copy;
//   dxvk: the Vulkan backends through Tessera's Vulkan layer, run beside DXVK's d3d11.dll by build.ps1)
// Exit 0: the output is the input's size x1.5 and its mean colour matches the
// input's; 2: the backend is not available here (skipped); 1: failure.
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "log.h"
#include "upscale12.h"
#include "upscale_vk.h"
#include "ngx.h"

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
}  // namespace

int main(int argc, char** argv) {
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
        ready = prepare(ctx, kRw, kRh, kOw, kOh);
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
