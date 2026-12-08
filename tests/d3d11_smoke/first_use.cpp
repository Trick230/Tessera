// SPDX-License-Identifier: GPL-3.0-or-later
// Driver probe (--first-use): where does the GPU pay for a texture created
// with initial data? Textures are created on a worker thread (as an engine's
// streaming does), then used by draws on the immediate context; GPU time per
// frame from timestamp queries. A first-use frame far above the frames after it
// means the driver uploads at first use, not at creation. Variants:
//   at-use     all textures first used in one frame
//   pretouch   each texture touched earlier (a 1x1 copy out of its smallest
//              mip, a few per frame), then the same use frame
//   immediate  created on the immediate context's thread instead of a worker
// Run it without the layer (the probe measures the driver).
#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
constexpr int kSize = 2048;
constexpr int kMips = 12;  // 2048 .. 1

struct Probe {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Texture2D> rt;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Texture2D> scratch;  // 1x1 copy target for touches
    ComPtr<ID3D11Query> disjoint, t0, t1;
};

const char kSrc[] =
    "Texture2D t : register(t0); SamplerState s : register(s0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    // Mip 0 sampled across the small target: every texel row of the top mip is read.
    "float4 ps(float4 pos : SV_Position) : SV_Target { return t.SampleLevel(s, pos.xy / 64.0, 0); }\n";

bool setup(Probe& p) {
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &p.dev, nullptr, &p.ctx)))
        return false;
    ComPtr<ID3DBlob> vb, pb;
    if (FAILED(D3DCompile(kSrc, sizeof kSrc - 1, "first_use", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vb, nullptr)) ||
        FAILED(D3DCompile(kSrc, sizeof kSrc - 1, "first_use", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pb, nullptr)) ||
        FAILED(p.dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &p.vs)) ||
        FAILED(p.dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &p.ps)))
        return false;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = d.Height = 64;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(p.dev->CreateTexture2D(&d, nullptr, &p.rt)) ||
        FAILED(p.dev->CreateRenderTargetView(p.rt.Get(), nullptr, &p.rtv)))
        return false;
    d.Width = d.Height = 4;  // BC blocks: 4x4 minimum
    d.Format = DXGI_FORMAT_BC7_UNORM;
    d.BindFlags = 0;
    if (FAILED(p.dev->CreateTexture2D(&d, nullptr, &p.scratch))) return false;
    D3D11_SAMPLER_DESC s = {};
    s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(p.dev->CreateSamplerState(&s, &p.sampler))) return false;
    D3D11_QUERY_DESC q = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    if (FAILED(p.dev->CreateQuery(&q, &p.disjoint))) return false;
    q.Query = D3D11_QUERY_TIMESTAMP;
    return SUCCEEDED(p.dev->CreateQuery(&q, &p.t0)) && SUCCEEDED(p.dev->CreateQuery(&q, &p.t1));
}

struct Batch {
    std::vector<ComPtr<ID3D11Texture2D>> tex;
    std::vector<ComPtr<ID3D11ShaderResourceView>> srv;
};

// BC7 2048^2 with a full mip chain and initial data (~5.6 MB each).
bool create(ID3D11Device* dev, int count, Batch& b) {
    static std::vector<unsigned char> data;
    const size_t top = static_cast<size_t>(kSize / 4) * (kSize / 4) * 16;
    if (data.size() < top) {
        data.resize(top);
        for (size_t i = 0; i < top; ++i) data[i] = static_cast<unsigned char>(i * 2654435761u >> 13);
    }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = d.Height = kSize;
    d.MipLevels = kMips;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_BC7_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init[kMips];
    for (int m = 0; m < kMips; ++m) {
        const int w = (kSize >> m) < 4 ? 4 : kSize >> m;
        init[m] = {data.data(), static_cast<UINT>(w / 4 * 16), 0};
    }
    for (int i = 0; i < count; ++i) {
        ComPtr<ID3D11Texture2D> t;
        ComPtr<ID3D11ShaderResourceView> v;
        if (FAILED(dev->CreateTexture2D(&d, init, &t)) || FAILED(dev->CreateShaderResourceView(t.Get(), nullptr, &v)))
            return false;
        b.tex.push_back(t);
        b.srv.push_back(v);
    }
    return true;
}

struct WorkerArgs {
    ID3D11Device* dev;
    int count;
    Batch* batch;
    bool ok;
};
DWORD WINAPI worker_main(void* p) {
    auto* a = static_cast<WorkerArgs*>(p);
    a->ok = create(a->dev, a->count, *a->batch);
    return 0;
}

// One "frame": draws sampling `use` (all of them), touches `touch`; GPU ms.
double frame(Probe& p, const Batch& b, int use_from, int use_to, int touch_from, int touch_to) {
    p.ctx->Begin(p.disjoint.Get());
    p.ctx->End(p.t0.Get());
    for (int i = touch_from; i < touch_to; ++i) {
        // 4x4 block of the smallest mip (one BC7 block) into the scratch texture.
        D3D11_BOX box = {0, 0, 0, 4, 4, 1};
        p.ctx->CopySubresourceRegion(p.scratch.Get(), 0, 0, 0, 0, b.tex[i].Get(), kMips - 1, &box);
    }
    if (use_to > use_from) {
        const float clear[4] = {};
        p.ctx->ClearRenderTargetView(p.rtv.Get(), clear);
        p.ctx->OMSetRenderTargets(1, p.rtv.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
        p.ctx->RSSetViewports(1, &vp);
        p.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        p.ctx->VSSetShader(p.vs.Get(), nullptr, 0);
        p.ctx->PSSetShader(p.ps.Get(), nullptr, 0);
        p.ctx->PSSetSamplers(0, 1, p.sampler.GetAddressOf());
        for (int i = use_from; i < use_to; ++i) {
            p.ctx->PSSetShaderResources(0, 1, b.srv[i].GetAddressOf());
            p.ctx->Draw(3, 0);
        }
    }
    p.ctx->End(p.t1.Get());
    p.ctx->End(p.disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    UINT64 a = 0, c = 0;
    while (p.ctx->GetData(p.disjoint.Get(), &dj, sizeof dj, 0) != S_OK) Sleep(0);
    while (p.ctx->GetData(p.t0.Get(), &a, sizeof a, 0) != S_OK) Sleep(0);
    while (p.ctx->GetData(p.t1.Get(), &c, sizeof c, 0) != S_OK) Sleep(0);
    return dj.Disjoint || !dj.Frequency ? -1.0 : static_cast<double>(c - a) * 1000.0 / static_cast<double>(dj.Frequency);
}

double now_ms() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
}  // namespace

int first_use_probe(const wchar_t* variant, int count) {
    Probe p;
    if (!setup(p)) {
        std::puts("FAIL first-use: device or shaders");
        return 1;
    }
    Batch b;
    const bool immediate = wcscmp(variant, L"immediate") == 0;
    const bool pretouch = wcscmp(variant, L"pretouch") == 0;
    const double c0 = now_ms();
    if (immediate) {
        if (!create(p.dev.Get(), count, b)) return std::puts("FAIL first-use: create"), 1;
    } else {
        WorkerArgs a = {p.dev.Get(), count, &b, false};
        const HANDLE th = CreateThread(nullptr, 0, worker_main, &a, 0, nullptr);
        if (!th) return 1;
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
        if (!a.ok) return std::puts("FAIL first-use: create"), 1;
    }
    const double created = now_ms() - c0;
    Sleep(200);  // let driver threads settle
    std::printf("first-use %ls: %d textures (%.0f MB), created in %.1f ms\n", variant, count,
                count * 5.59, created);
    // An idle frame as the baseline.
    std::printf("  idle frame            gpu %7.2f ms\n", frame(p, b, 0, 0, 0, 0));
    if (pretouch) {
        constexpr int kPerFrame = 4;
        for (int i = 0; i < count; i += kPerFrame) {
            const double t = now_ms();
            const double g = frame(p, b, 0, 0, i, i + kPerFrame < count ? i + kPerFrame : count);
            std::printf("  touch %2d..%2d          gpu %7.2f ms  cpu %6.2f ms\n", i, i + kPerFrame - 1, g, now_ms() - t);
        }
    }
    for (int f = 0; f < 4; ++f) {
        const double t = now_ms();
        const double g = frame(p, b, 0, count, 0, 0);
        std::printf("  use all, frame %d      gpu %7.2f ms  cpu %6.2f ms\n", f + 1, g, now_ms() - t);
    }
    return 0;
}

// Driver probe (--create-burst): the CPU cost of a level's worth of resources
// created with initial data in one go (FF7R's load-in frame: ~3900 vertex
// buffers, ~4000 index buffers, ~1000 BC textures, ~600 MB). Per kind: total
// ms, us per call and GB/s, on one thread and split over 4.
namespace {
struct BurstArgs {
    ID3D11Device* dev;
    int from, to;
    double ms;
};
std::vector<unsigned char> g_burst_data;

void burst_create(ID3D11Device* dev, int i, std::vector<ComPtr<ID3D11DeviceChild>>& keep) {
    // 3 buffers (60 KB vertex, 15 KB index, 60 KB vertex) and 1 in 8 a 512^2 BC7 texture with mips.
    D3D11_SUBRESOURCE_DATA init = {g_burst_data.data(), 0, 0};
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    for (const UINT size_bind : {60u << 10 | 1u, 15u << 10 | 2u}) {
        bd.ByteWidth = size_bind & ~0x3FFu;
        bd.BindFlags = (size_bind & 1) ? D3D11_BIND_VERTEX_BUFFER : D3D11_BIND_INDEX_BUFFER;
        ComPtr<ID3D11Buffer> b;
        if (SUCCEEDED(dev->CreateBuffer(&bd, &init, &b))) keep.push_back(b);
    }
    if (i % 8 == 0) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = d.Height = 512;
        d.MipLevels = 10;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_BC7_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA m[10];
        for (int k = 0; k < 10; ++k) {
            const int w = (512 >> k) < 4 ? 4 : 512 >> k;
            m[k] = {g_burst_data.data(), static_cast<UINT>(w / 4 * 16), 0};
        }
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(dev->CreateTexture2D(&d, m, &t))) keep.push_back(t);
    }
}

DWORD WINAPI burst_main(void* p) {
    auto* a = static_cast<BurstArgs*>(p);
    std::vector<ComPtr<ID3D11DeviceChild>> keep;
    keep.reserve(static_cast<size_t>(a->to - a->from) * 3);
    const double t = now_ms();
    for (int i = a->from; i < a->to; ++i) burst_create(a->dev, i, keep);
    a->ms = now_ms() - t;
    return 0;
}

// FF7R's 66.7 ms area-change frame (DXVK, 2026-12-08): 9434 dynamic buffers, 6562 of them
// 512-byte constant buffers and most of the rest small vertex buffers with an SRV, all with
// initial data. Creating them vs refilling already existing ones (Map WRITE_DISCARD + copy, what
// recycling released buffers would cost instead).
int dynamic_burst(ID3D11Device* dev, int count) {
    ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(&ctx);
    std::vector<ComPtr<ID3D11Buffer>> bufs;
    bufs.reserve(count);
    auto desc = [](int i) {
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        const bool vb = i % 3 == 2;  // ~1 in 3 is a vertex buffer read through an SRV
        bd.ByteWidth = vb ? 4608 : 512;
        bd.BindFlags = vb ? D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_CONSTANT_BUFFER;
        if (vb) bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        return bd;
    };
    D3D11_SUBRESOURCE_DATA init = {g_burst_data.data(), 0, 0};
    double t = now_ms();
    for (int i = 0; i < count; ++i) {
        const D3D11_BUFFER_DESC bd = desc(i);
        ComPtr<ID3D11Buffer> b;
        if (FAILED(dev->CreateBuffer(&bd, &init, &b))) return std::printf("FAIL dynamic burst: create %d\n", i), 1;
        bufs.push_back(b);
    }
    const double create_ms = now_ms() - t;
    ctx->Flush();
    t = now_ms();
    for (int i = 0; i < count; ++i) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(bufs[i].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return std::puts("FAIL dynamic burst: map"), 1;
        std::memcpy(m.pData, g_burst_data.data(), desc(i).ByteWidth);
        ctx->Unmap(bufs[i].Get(), 0);
    }
    const double refill_ms = now_ms() - t;
    t = now_ms();
    bufs.clear();
    const double release_ms = now_ms() - t;
    std::printf("dynamic burst: %d creates %.1f ms (%.2f us each), refill instead %.1f ms (%.2f us each), release %.1f ms\n",
                count, create_ms, create_ms * 1000 / count, refill_ms, refill_ms * 1000 / count, release_ms);
    return 0;
}
}  // namespace

int create_burst_probe(int count) {
    ComPtr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, nullptr)))
        return std::puts("FAIL create-burst: device"), 1;
    g_burst_data.assign(512 * 512, 0x5a);  // >= the largest init (512^2 BC7 top mip, 60 KB buffer)
    for (int round = 0; round < 3; ++round)
        if (dynamic_burst(dev.Get(), 9434)) return 1;
    const double mb = count * (75.0 / 1024) + count / 8 * 0.33;
    for (int threads : {1, 4}) {
        BurstArgs a[4];
        HANDLE h[4];
        const double t = now_ms();
        for (int k = 0; k < threads; ++k) {
            a[k] = {dev.Get(), count * k / threads, count * (k + 1) / threads, 0};
            h[k] = CreateThread(nullptr, 0, burst_main, &a[k], 0, nullptr);
        }
        WaitForMultipleObjects(threads, h, TRUE, INFINITE);
        const double wall = now_ms() - t;
        for (int k = 0; k < threads; ++k) CloseHandle(h[k]);
        const int calls = count * 2 + count / 8;
        std::printf("create-burst %d thread%s: %d creates, %.0f MB in %.1f ms (%.1f us/create, %.1f GB/s)\n", threads,
                    threads > 1 ? "s" : "", calls, mb, wall, wall * 1000 / calls, mb / 1024 / (wall / 1000));
    }
    return 0;
}

// Driver probe (--query-spin): how long a query's result takes when the
// immediate context polls GetData (flags 0) right after End, the way UE4's
// D3D11 RHI waits for one, with a frame's worth of GPU work queued before it.
// "plain" polls only; "flush" calls Flush once after the first S_FALSE.
// Through the layer over DXVK, "plain" gets the layer's dxvk_query_flush:
// set it to 0 for the baseline.
// "burst": while 4 threads create resources with initial data (as a level's
// streaming does), whose uploads DXVK submits on its own: 15 rounds, then
// the time the creations took (the flush must not slow them).
int query_spin_probe() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)))
        return std::puts("FAIL query-spin: device"), 1;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 2048;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> a, b;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &a)) || FAILED(dev->CreateTexture2D(&td, nullptr, &b)) ||
        FAILED(dev->CreateRenderTargetView(a.Get(), nullptr, &rtv)))
        return std::puts("FAIL query-spin: textures"), 1;
    g_burst_data.assign(512 * 512, 0x5a);
    for (const bool burst : {false, true})
    for (const D3D11_QUERY type : {D3D11_QUERY_EVENT, D3D11_QUERY_OCCLUSION}) {
        for (const bool flush : {false, true}) {
            double total = 0, worst = 0;
            int polls = 0;
            BurstArgs args[4];
            HANDLE threads[4] = {};
            if (burst)
                for (int k = 0; k < 4; ++k) {
                    args[k] = {dev.Get(), 2000 * k, 2000 * (k + 1), 0};
                    threads[k] = CreateThread(nullptr, 0, burst_main, &args[k], 0, nullptr);
                }
            int rounds = 0, slow = 0;
            const double burst_start = now_ms();
            for (; rounds < (burst ? 15 : 20); ++rounds) {
                // Idle GPU first, as after a loading screen.
                if (!burst) {
                    ComPtr<ID3D11Query> idle;
                    D3D11_QUERY_DESC id = {D3D11_QUERY_EVENT, 0};
                    dev->CreateQuery(&id, &idle);
                    ctx->End(idle.Get());
                    ctx->Flush();
                    while (ctx->GetData(idle.Get(), nullptr, 0, 0) == S_FALSE) Sleep(0);
                    Sleep(5);
                }
                ComPtr<ID3D11Query> q;
                D3D11_QUERY_DESC qd = {type, 0};
                dev->CreateQuery(&qd, &q);
                if (type != D3D11_QUERY_EVENT) ctx->Begin(q.Get());
                const float c[4] = {0.1f, 0.2f, 0.3f, 1};
                for (int i = 0; i < 40; ++i) {  // ~a frame of copies and clears
                    ctx->ClearRenderTargetView(rtv.Get(), c);
                    ctx->CopyResource(b.Get(), a.Get());
                    ctx->CopyResource(a.Get(), b.Get());
                }
                ctx->End(q.Get());
                const double t = now_ms();
                bool flushed = false;
                uint64_t data = 0;
                for (;;) {
                    ++polls;
                    const HRESULT hr = ctx->GetData(q.Get(), &data, type == D3D11_QUERY_EVENT ? sizeof(BOOL) : sizeof data, 0);
                    if (hr != S_FALSE) break;
                    if (flush && !flushed) ctx->Flush(), flushed = true;
                    if (now_ms() - t > 2000) {
                        if (burst) WaitForMultipleObjects(4, threads, TRUE, INFINITE);  // they write args
                        return std::puts("FAIL query-spin: no result in 2 s"), 1;
                    }
                }
                const double dt = now_ms() - t;
                total += dt;
                if (dt > worst) worst = dt;
                if (dt > 16.7) ++slow;
            }
            double burst_ms = 0;
            if (burst) {
                WaitForMultipleObjects(4, threads, TRUE, INFINITE);
                for (HANDLE h : threads) CloseHandle(h);
                burst_ms = now_ms() - burst_start;
            }
            std::printf("query-spin%s %s %s: %d rounds, mean %.2f ms, worst %.2f ms, %d over 16.7 ms, %d polls/round, burst %.0f ms\n",
                        burst ? " burst" : "", type == D3D11_QUERY_EVENT ? "event" : "occlusion",
                        flush ? "flush" : "plain", rounds, total / rounds, worst, slow, polls / rounds, burst_ms);
        }
    }
    return 0;
}
