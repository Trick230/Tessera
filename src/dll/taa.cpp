// SPDX-License-Identifier: GPL-3.0-or-later
// Q2: an engine TAA pass, recognised by its pixel shader (taa_ps). The probe
// (taa_probe=1, diagnostics only; it reads constant buffers back with a CPU
// wait in the sampled frames) logs it and the passes after it; upscaler=1
// replaces it with DLSS. Everything runs on the immediate context; deferred
// contexts pass straight through.
#include "taa.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "config.h"
#include "log.h"
#include "ngx.h"
#include "vtable.h"

namespace tessera {
namespace {
// ID3D11DeviceContext vtable slots (SDK declaration order).
constexpr int kPsSetShader = 9, kDrawIndexed = 12, kDraw = 13, kDrawIndexedInstanced = 20, kDrawInstanced = 21;
constexpr int kMap = 14, kUnmap = 15, kDrawIndexedIndirect = 39, kDrawIndirect = 40;

constexpr uint32_t kPsCap = 1u << 16;  // pixel shader objects remembered (open addressing)
constexpr int kMaxTaa = 8;             // hashes from taa_ps
constexpr int kAfterLines = 160;       // draws logged after the TAA draw per sampled frame
// Frames sampled, counted from the first TAA draw: a pair (to see the jitter step) every
// kEvery frames, the first pairs on the title screen and later ones in play.
constexpr uint64_t kEvery = 1800, kPairs = 10;

struct PsEntry {
    std::atomic<uintptr_t> key;
    std::atomic<uint64_t> hash;
};
std::atomic<PsEntry*> g_ps_table{nullptr};
std::atomic<int> g_ps_full{0};  // shaders not remembered: the table region was full
uint64_t g_taa[kMaxTaa];
int g_ntaa = 0;

ID3D11DeviceContext* g_imm = nullptr;
bool g_active = false, g_failed = false;
uintptr_t g_bound_ps = 0;
uint64_t g_frame = 0, g_first_taa = 0;  // frame numbers; g_first_taa 0 = none yet
bool g_capture = false, g_after = false;
bool g_presented = false;  // taa_present ran for this Present: g_imm is its chain's context
int g_lines = 0, g_taa_draws = 0, g_draw_index = 0;
ID3D11Buffer* g_staging = nullptr;
float g_cb[4096 * 4];

uint32_t slot_of(uintptr_t p) {
    uint64_t x = static_cast<uint64_t>(p) * 0x9E3779B97F4A7C15ull;
    return static_cast<uint32_t>(x >> 40) & (kPsCap - 1);
}

uint64_t ps_hash(uintptr_t p) {
    PsEntry* const t = g_ps_table.load(std::memory_order_acquire);
    if (!t || !p) return 0;
    for (uint32_t i = slot_of(p), n = 0; n < 64; ++n, i = (i + 1) & (kPsCap - 1)) {
        const uintptr_t k = t[i].key.load(std::memory_order_acquire);
        if (k == p) return t[i].hash.load(std::memory_order_acquire);
        if (!k) return 0;
    }
    return 0;
}

bool is_taa(uint64_t h) {
    for (int i = 0; i < g_ntaa; ++i)
        if (g_taa[i] == h) return true;
    return false;
}

// Low 32 bits of a pointer: enough to follow one resource through a frame.
unsigned short_ptr(const void* p) { return static_cast<unsigned>(reinterpret_cast<uintptr_t>(p)); }

void describe_resource(ID3D11Resource* r, char* out, size_t size) {
    if (!r) {
        _snprintf_s(out, size, _TRUNCATE, "-");
        return;
    }
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d;
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        _snprintf_s(out, size, _TRUNCATE, "%08x 2D %ux%u a%u m%u fmt %u bind 0x%x usage %u", short_ptr(r), d.Width,
                    d.Height, d.ArraySize, d.MipLevels, d.Format, d.BindFlags, d.Usage);
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d;
        static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
        _snprintf_s(out, size, _TRUNCATE, "%08x 3D %ux%ux%u fmt %u", short_ptr(r), d.Width, d.Height, d.Depth,
                    d.Format);
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d;
        static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        _snprintf_s(out, size, _TRUNCATE, "%08x buffer %u bytes usage %u cpu 0x%x bind 0x%x", short_ptr(r), d.ByteWidth,
                    d.Usage, d.CPUAccessFlags, d.BindFlags);
    } else {
        _snprintf_s(out, size, _TRUNCATE, "%08x dim %d", short_ptr(r), static_cast<int>(dim));
    }
}

void describe_view(ID3D11View* v, char* out, size_t size) {
    ID3D11Resource* r = nullptr;
    if (v) v->GetResource(&r);
    describe_resource(r, out, size);
    if (r) r->Release();
}

ID3D11Resource* resource_of(ID3D11View* v) {
    ID3D11Resource* r = nullptr;
    if (v) v->GetResource(&r);
    if (r) r->Release();  // only the address is kept, for the log
    return r;
}

// Copies a constant buffer back (CPU wait: sampled frames only). Rows read, 0 on failure.
int read_cb(ID3D11DeviceContext* ctx, ID3D11Buffer* b) {
    if (!b) return 0;
    D3D11_BUFFER_DESC d;
    b->GetDesc(&d);
    const UINT bytes = d.ByteWidth < sizeof g_cb ? d.ByteWidth : static_cast<UINT>(sizeof g_cb);
    if (!g_staging) {
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        if (!dev) return 0;
        D3D11_BUFFER_DESC s = {};
        s.ByteWidth = sizeof g_cb;
        s.Usage = D3D11_USAGE_STAGING;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateBuffer(&s, nullptr, &g_staging);
        dev->Release();
        if (!g_staging) return 0;
    }
    D3D11_BOX box = {0, 0, 0, bytes, 1, 1};
    ctx->CopySubresourceRegion(g_staging, 0, 0, 0, 0, b, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(g_staging, 0, D3D11_MAP_READ, 0, &m))) return 0;
    memcpy(g_cb, m.pData, bytes);
    ctx->Unmap(g_staging, 0);
    return static_cast<int>(bytes / 16);
}

void log_rows(const char* what, int from, int to, int rows) {
    for (int i = from; i < to && i < rows; ++i) {
        const float* f = g_cb + i * 4;
        logf("taa probe:   %s[%d] %.6g %.6g %.6g %.6g", what, i, f[0], f[1], f[2], f[3]);
    }
}

void log_viewport(ID3D11DeviceContext* ctx, char* out, size_t size) {
    D3D11_VIEWPORT vp[2] = {};
    UINT n = 2;
    ctx->RSGetViewports(&n, vp);
    D3D11_RECT sc[1] = {};
    UINT ns = 1;
    ctx->RSGetScissorRects(&ns, sc);
    _snprintf_s(out, size, _TRUNCATE, "vp %u (%.0f,%.0f %.0fx%.0f) sc (%ld,%ld-%ld,%ld)", n, vp[0].TopLeftX,
                vp[0].TopLeftY, vp[0].Width, vp[0].Height, ns ? sc[0].left : 0L, ns ? sc[0].top : 0L,
                ns ? sc[0].right : 0L, ns ? sc[0].bottom : 0L);
}

void log_taa(ID3D11DeviceContext* ctx, uint64_t hash) {
    char a[160], b[160];
    log_viewport(ctx, a, sizeof a);
    logf("taa probe: frame %llu (+%llu) TAA draw %d ps %016llx %s", static_cast<unsigned long long>(g_frame),
         static_cast<unsigned long long>(g_frame - g_first_taa), g_draw_index, static_cast<unsigned long long>(hash), a);
    ID3D11RenderTargetView* rtv[8] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtv, &dsv);
    for (int i = 0; i < 8; ++i) {
        if (!rtv[i]) continue;
        D3D11_RENDER_TARGET_VIEW_DESC vd;
        rtv[i]->GetDesc(&vd);
        describe_view(rtv[i], a, sizeof a);
        logf("taa probe:   rt%d %s view fmt %u", i, a, vd.Format);
        rtv[i]->Release();
    }
    if (dsv) {
        describe_view(dsv, a, sizeof a);
        logf("taa probe:   dsv %s", a);
        dsv->Release();
    }
    ID3D11ShaderResourceView* srv[8] = {};
    ctx->PSGetShaderResources(0, 8, srv);
    for (int i = 0; i < 8; ++i) {
        if (!srv[i]) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        srv[i]->GetDesc(&vd);
        describe_view(srv[i], a, sizeof a);
        logf("taa probe:   t%d %s view fmt %u mip %u", i, a, vd.Format, vd.Texture2D.MostDetailedMip);
        srv[i]->Release();
    }
    ID3D11SamplerState* smp = nullptr;
    ctx->PSGetSamplers(0, 1, &smp);
    if (smp) {
        D3D11_SAMPLER_DESC sd;
        smp->GetDesc(&sd);
        logf("taa probe:   s0 filter 0x%x address %u bias %.3f", sd.Filter, sd.AddressU, sd.MipLODBias);
        smp->Release();
    }
    ID3D11Buffer* cb[4] = {};
    ctx->PSGetConstantBuffers(0, 4, cb);
    for (int i = 0; i < 4; ++i) {
        if (!cb[i]) continue;
        describe_resource(cb[i], b, sizeof b);
        logf("taa probe:   cb%d %s", i, b);
    }
    // cb0: the pass's own parameters; cb1: the view uniform buffer.
    int rows = read_cb(ctx, cb[0]);
    log_rows("cb0", 0, 32, rows);
    rows = read_cb(ctx, cb[1]);
    log_rows("cb1", 100, 140, rows);
    for (ID3D11Buffer* c : cb)
        if (c) c->Release();
}

void log_after(ID3D11DeviceContext* ctx, uint64_t hash) {
    if (g_lines >= kAfterLines) return;
    ++g_lines;
    char vp[96], rt[160];
    log_viewport(ctx, vp, sizeof vp);
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    describe_view(rtv, rt, sizeof rt);
    if (rtv) rtv->Release();
    ID3D11ShaderResourceView* srv[6] = {};
    ctx->PSGetShaderResources(0, 6, srv);
    unsigned t[6];
    for (int i = 0; i < 6; ++i) {
        t[i] = short_ptr(resource_of(srv[i]));
        if (srv[i]) srv[i]->Release();
    }
    logf("taa probe:  after %d ps %016llx %s rt %s t %08x %08x %08x %08x %08x %08x", g_draw_index,
         static_cast<unsigned long long>(hash), vp, rt, t[0], t[1], t[2], t[3], t[4], t[5]);
}

// ---- Upscaler in place of the TAA pass (upscaler=1) ----
// Unreal 4 TAA (FPostProcessTemporalAAPS, 4.18): t1 scene depth, t2 scene
// colour, t4 velocity, render target 0 the output; cb1 the view uniform
// buffer, whose rows 114-117 hold ClipToPrevClip, 118 the jitter (clip
// space, this frame's in xy), 121 the view rect origin, 122 its size.
constexpr int kRowFirst = 114, kRowLast = 140, kRows = kRowLast - kRowFirst + 1;
constexpr int kRowJitter = 118, kRowViewSize = 122, kRowCameraCut = 140;  // 140.y: a camera cut (FF7R, as Luma reads it)

// The view uniform buffers come from a pool (of all uniform buffers of that
// size, far larger than one per frame) and are written with
// Map(WRITE_DISCARD): the rows needed on the CPU (the jitter) are copied at
// Unmap from every buffer of the view buffer's size, learned at the first
// TAA pass, into a ring the TAA pass looks its buffer up in.
struct ViewWrite {
    ID3D11Resource* buf;  // compared only, never dereferenced
    uint64_t written;     // g_frame + 1 of the Unmap, 0 never
    float rows[kRows][4];
};
constexpr int kViewWrites = 128;
ViewWrite g_views[kViewWrites];
int g_view_next = 0;
UINT g_view_bytes = 0;  // the view buffer's size, 0 until the first TAA pass
struct PendingMap {
    ID3D11Resource* buf;
    void* data;
};
PendingMap g_pending[4];  // mapped view-sized buffers not unmapped yet

// This frame's latest write of buffer r, or null.
const ViewWrite* view_of(const void* r) {
    for (int i = 1; i <= kViewWrites; ++i) {
        const ViewWrite& v = g_views[(g_view_next - i + kViewWrites) % kViewWrites];
        if (v.buf == r) return v.written == g_frame + 1 ? &v : nullptr;
    }
    return nullptr;
}

// Motion vectors for DLSS: Unreal's velocity (clip space, this frame minus
// the last, encoded around 0.5) where an object wrote it, else the camera's
// motion from depth and ClipToPrevClip; written in pixels, from this pixel
// to where it was.
constexpr char kMotionCs[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float2> Velocity : register(t1);
RWTexture2D<float2> Motion : register(u0);
cbuffer View : register(b1) { float4 V[127]; };
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    float4 size = V[122];
    if (id.x >= (uint)size.x || id.y >= (uint)size.y) return;
    uint2 p = id + (uint2)V[121].xy;
    float2 uv = (id + 0.5) * size.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float2 enc = Velocity[p];
    float2 vel;
    if (dot(enc, enc) > 0) {
        vel = (enc - 0.499992) * 4.008016;
    } else {
        float4 prev = ndc.x * V[114] + ndc.y * V[115] + Depth[p] * V[116] + V[117];
        vel = ndc - prev.xy / prev.w;
    }
    Motion[p] = float2(-vel.x, vel.y) * 0.5 * size.xy;
}
)";

struct Upscale {
    bool tried, ok;                  // pipeline made (once per device)
    ID3D11ComputeShader* cs;
    ID3DDeviceContextState* state;   // an empty state the work runs in, the game's swapped out
    ID3D11Texture2D* motion;
    ID3D11UnorderedAccessView* motion_uav;
    ID3D11Texture2D* out;
    UINT w, h;
    DXGI_FORMAT fmt;
    bool dirty;                      // the game's TAA wrote the history since the last upscale
    int why_logged;
    int replaced, skipped, no_jitter, cuts;  // per 600 frames
};
Upscale g_up;

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

void upscale_release() {
    release(g_up.cs);
    release(g_up.state);
    release(g_up.motion_uav);
    release(g_up.motion);
    release(g_up.out);
    ngx::release();
    g_up = {};
    for (ViewWrite& v : g_views) v = {};
    for (PendingMap& p : g_pending) p = {};
    g_view_next = 0;
    g_view_bytes = 0;
}

// The compute shader and the context state, once per device.
bool upscale_pipeline(ID3D11Device* dev) {
    if (g_up.tried) return g_up.ok;
    g_up.tried = true;
    // The system compiler only: a game folder may carry an older one.
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    if (!compile || FAILED(compile(kMotionCs, sizeof kMotionCs - 1, "tessera_motion", nullptr, nullptr, "main",
                                   "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
        logf("upscaler: motion vector shader not compiled%s%s", errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        release(errors);
        return false;
    }
    release(errors);
    HRESULT hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_up.cs);
    code->Release();
    ID3D11Device1* dev1 = nullptr;
    if (SUCCEEDED(hr)) hr = dev->QueryInterface(IID_PPV_ARGS(&dev1));
    if (SUCCEEDED(hr)) {
        const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
        hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                            &g_up.state);
        dev1->Release();
    }
    if (FAILED(hr)) {
        logf("upscaler: pipeline not made (0x%08lx)", hr);
        return false;
    }
    g_up.ok = ngx::init(dev);
    if (!g_up.ok) g_view_bytes = 0;  // no more view buffer copies at Map/Unmap
    return g_up.ok;
}

// Motion and output textures for this size and format.
bool upscale_targets(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (g_up.out && g_up.w == w && g_up.h == h && g_up.fmt == fmt) return true;
    release(g_up.motion_uav);
    release(g_up.motion);
    release(g_up.out);
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_up.motion)) &&
              SUCCEEDED(dev->CreateUnorderedAccessView(g_up.motion, nullptr, &g_up.motion_uav));
    d.Format = fmt;
    ok = ok && SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_up.out));  // DLSS writes it as a UAV itself
    g_up.w = w, g_up.h = h, g_up.fmt = fmt;
    if (!ok) {
        // Not retried every frame: the upscaler stays off for this device.
        logf("upscaler: %ux%u targets not made; the game's TAA stays", w, h);
        g_up.ok = false;
        g_view_bytes = 0;
    }
    return ok;
}

bool tex_desc(ID3D11View* v, D3D11_TEXTURE2D_DESC* d, ID3D11Resource** r) {
    *r = nullptr;
    if (!v) return false;
    v->GetResource(r);
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (*r) (*r)->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    static_cast<ID3D11Texture2D*>(*r)->GetDesc(d);
    return true;
}

// At the TAA draw: the upscaler writes the pass's output instead. False
// leaves the draw to the game (inputs not as expected, no jitter this frame,
// DLSS unavailable).
bool upscale_taa(ID3D11DeviceContext* ctx) {
    if (g_up.tried && !g_up.ok) return false;  // DLSS or the pipeline is unavailable on this device
    ID3D11ShaderResourceView* srv[5] = {};
    ctx->PSGetShaderResources(0, 5, srv);
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    ID3D11Buffer* view = nullptr;
    ctx->PSGetConstantBuffers(1, 1, &view);
    ID3D11Resource *depth = nullptr, *color = nullptr, *velocity = nullptr, *target = nullptr;
    D3D11_TEXTURE2D_DESC dd = {}, cd = {}, vd = {}, td = {};
    bool ok = tex_desc(srv[1], &dd, &depth) && tex_desc(srv[2], &cd, &color) && tex_desc(srv[4], &vd, &velocity) &&
              tex_desc(rtv, &td, &target) && view;
    // Unreal 4's formats: depth R32G8X24/R24G8, colour and output FP16, velocity R16G16_UNORM.
    // The output is copied whole: one mip, one slice, no MSAA, a single render target.
    ID3D11RenderTargetView* rtv1[2] = {};
    ctx->OMGetRenderTargets(2, rtv1, nullptr);
    const bool one_rt = !rtv1[1];
    for (ID3D11RenderTargetView* v : rtv1)
        if (v) v->Release();
    ok = ok && one_rt && td.MipLevels == 1 && td.ArraySize == 1 && td.SampleDesc.Count == 1;
    ok = ok && (dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dd.Format == DXGI_FORMAT_R24G8_TYPELESS) &&
         cd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
         vd.Format == DXGI_FORMAT_R16G16_UNORM && cd.Width == td.Width && cd.Height == td.Height &&
         dd.Width == cd.Width && dd.Height == cd.Height && vd.Width == cd.Width && vd.Height == cd.Height;
    static bool s_shape_logged = false;
    if (!ok && !s_shape_logged) {
        s_shape_logged = true;
        logf("upscaler: the TAA pass's inputs are not the expected ones; the game's TAA stays");
    }
    const bool shape_ok = ok;
    if (ok && !g_view_bytes) {
        D3D11_BUFFER_DESC bd;
        view->GetDesc(&bd);
        if (bd.ByteWidth >= (kRowLast + 1) * 16) g_view_bytes = bd.ByteWidth;  // the rows copied must lie inside it
    }
    const ViewWrite* vb = ok ? view_of(view) : nullptr;
    if (ok && !vb) ++g_up.no_jitter;
    ok = ok && vb;
    const char* why = !ok ? (shape_ok ? "jitter" : "inputs") : nullptr;
    ID3D11Device* dev = nullptr;
    if (ok) ctx->GetDevice(&dev);
    ok = ok && dev && upscale_pipeline(dev) && upscale_targets(dev, td.Width, td.Height, td.Format);
    if (!ok && !why) why = "pipeline";
    const float* vs = vb ? vb->rows[kRowViewSize - kRowFirst] : nullptr;
    const UINT rw = vs ? static_cast<UINT>(vs[0]) : 0, rh = vs ? static_cast<UINT>(vs[1]) : 0;
    ok = ok && rw && rh && rw <= td.Width && rh <= td.Height && ngx::prepare(ctx, rw, rh, rw, rh);
    if (!ok && !why) why = rw && rh && rw <= td.Width && rh <= td.Height ? "feature" : "view size";
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (ok) ok = SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)));
    if (ok) {
        // The game's whole pipeline state is swapped out and back: nothing of it changes.
        ID3DDeviceContextState* game = nullptr;
        ctx1->SwapDeviceContextState(g_up.state, &game);
        ID3D11ShaderResourceView* in[2] = {srv[1], srv[4]};
        ctx->CSSetShader(g_up.cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 2, in);
        ctx->CSSetConstantBuffers(1, 1, &view);
        ctx->CSSetUnorderedAccessViews(0, 1, &g_up.motion_uav, nullptr);
        ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ID3D11ShaderResourceView* no_srv[2] = {};
        ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        ctx->CSSetShaderResources(0, 2, no_srv);
        const float* j = vb->rows[kRowJitter - kRowFirst];
        ngx::Inputs in_ngx = {color, depth, g_up.motion, g_up.out, rw, rh,
                              j[0] * static_cast<float>(rw) * 0.5f, j[1] * static_cast<float>(rh) * -0.5f,
                              // history reset after a frame of the game's own TAA, and at camera cuts
                              g_up.dirty || vb->rows[kRowCameraCut - kRowFirst][1] != 0.0f};
        ok = ngx::evaluate(ctx, in_ngx);
        if (!ok) why = "evaluate";
        if (ok && vb->rows[kRowCameraCut - kRowFirst][1] != 0.0f) ++g_up.cuts;
        if (ok) ctx->CopyResource(target, g_up.out);
        ctx1->SwapDeviceContextState(game, nullptr);
        if (game) game->Release();
        ctx1->Release();
    }
    // A TAA pass with other inputs is another pass: our history stays valid across it.
    if (ok || shape_ok) g_up.dirty = !ok;
    if (why && g_up.why_logged < 20) {
        ++g_up.why_logged;
        logf("upscaler: frame %llu left to the game (%s; view %ux%u; depth %u %ux%u, colour %u %ux%u, velocity %u %ux%u, target %u %ux%u, cb1 %s)",
             static_cast<unsigned long long>(g_frame), why, rw, rh, dd.Format, dd.Width, dd.Height, cd.Format, cd.Width,
             cd.Height, vd.Format, vd.Width, vd.Height, td.Format, td.Width, td.Height, view ? "bound" : "none");
    }
    for (ID3D11ShaderResourceView* s : srv)
        if (s) s->Release();
    for (ID3D11Resource* r : {depth, color, velocity, target})
        if (r) r->Release();
    if (rtv) rtv->Release();
    if (view) view->Release();
    if (dev) dev->Release();
    return ok;
}

int g_calls_other = 0;  // draws through the hooks from another context

// True when the draw was replaced and must not reach the game's device.
bool on_draw(ID3D11DeviceContext* ctx) {
    if (!g_active) return false;
    if (ctx != g_imm) {
        ++g_calls_other;
        return false;
    }
    ++g_draw_index;
    const uint64_t h = ps_hash(g_bound_ps);
    if (h && is_taa(h)) {
        ++g_taa_draws;
        if (!g_first_taa) {
            g_first_taa = g_frame + 1;  // 0 means none yet: counted from the next frame
            logf("taa: first TAA draw at frame %llu", static_cast<unsigned long long>(g_frame));
        }
        if (g_capture) {
            log_taa(ctx, h);
            g_after = true;
        }
        if (config().upscaler) {
            if (upscale_taa(ctx)) {
                ++g_up.replaced;
                return true;
            }
            ++g_up.skipped;
        }
    } else if (g_capture && g_after) {
        log_after(ctx, h);
    }
    return false;
}

template <class F>
F orig(const VtHook& h, void* self) {
    return reinterpret_cast<F>(vt_orig(h, self));
}

void STDMETHODCALLTYPE hk_PsSetShader(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext*, UINT, UINT, INT);
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext*, UINT, UINT);
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext*, ID3D11Resource*, UINT);

VtHook g_h_ps = {kPsSetShader, reinterpret_cast<void*>(&hk_PsSetShader), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed = {kDrawIndexed, reinterpret_cast<void*>(&hk_DrawIndexed), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw = {kDraw, reinterpret_cast<void*>(&hk_Draw), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_inst = {kDrawIndexedInstanced, reinterpret_cast<void*>(&hk_DrawIndexedInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_inst = {kDrawInstanced, reinterpret_cast<void*>(&hk_DrawInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_ind = {kDrawIndexedIndirect, reinterpret_cast<void*>(&hk_DrawIndexedIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_ind = {kDrawIndirect, reinterpret_cast<void*>(&hk_DrawIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_map = {kMap, reinterpret_cast<void*>(&hk_Map), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_unmap = {kUnmap, reinterpret_cast<void*>(&hk_Unmap), 0, {}, {}, nullptr, nullptr, false};

int g_ps_sets = 0, g_repatches = 0;  // per frame: PSSetShader calls, draw hooks put back there
bool g_repatch_failed = false;       // this frame: another hook holds the slots, stop trying
bool g_remap_failed = false;         // the same for Map/Unmap

void STDMETHODCALLTYPE hk_PsSetShader(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ClassInstance* const* ci,
                                      UINT n) {
    orig<decltype(&hk_PsSetShader)>(g_h_ps, c)(c, ps, ci, n);
    if (!g_active || c != g_imm) return;
    g_bound_ps = reinterpret_cast<uintptr_t>(ps);
    ++g_ps_sets;
    // The runtime can write its own draw methods back mid-frame: put ours back.
    void** vt = *reinterpret_cast<void***>(c);
    // At most one failed try per frame: a slot held by another hook stays as it is.
    if (!g_repatch_failed && (vt[kDraw] != g_h_draw.fn || vt[kDrawIndexed] != g_h_draw_indexed.fn)) {
        ++g_repatches;
        bool ok = true;
        for (VtHook* h : {&g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst, &g_h_draw_indexed_ind,
                          &g_h_draw_ind})
            ok = vt_rehook(*h, c) && ok;
        g_repatch_failed = !ok;
    }
    // Map/Unmap apart: another tool holding them must not stop the draw hooks coming back.
    if (!g_remap_failed && (vt[kMap] != g_h_map.fn || vt[kUnmap] != g_h_unmap.fn)) {
        const bool map_ok = vt_rehook(g_h_map, c);
        const bool unmap_ok = vt_rehook(g_h_unmap, c);
        g_remap_failed = !(map_ok && unmap_ok);
    }
}
void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    if (on_draw(c)) return;
    orig<decltype(&hk_DrawIndexed)>(g_h_draw_indexed, c)(c, a, b, d);
}
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* c, UINT a, UINT b) {
    if (on_draw(c)) return;
    orig<decltype(&hk_Draw)>(g_h_draw, c)(c, a, b);
}
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    if (on_draw(c)) return;
    orig<decltype(&hk_DrawIndexedInstanced)>(g_h_draw_indexed_inst, c)(c, a, b, d, e, f);
}
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    if (on_draw(c)) return;
    orig<decltype(&hk_DrawInstanced)>(g_h_draw_inst, c)(c, a, b, d, e);
}
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    if (on_draw(c)) return;
    orig<decltype(&hk_DrawIndexedIndirect)>(g_h_draw_indexed_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    if (on_draw(c)) return;
    orig<decltype(&hk_DrawIndirect)>(g_h_draw_ind, c)(c, b, o);
}
HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                 D3D11_MAPPED_SUBRESOURCE* out) {
    const HRESULT hr = orig<decltype(&hk_Map)>(g_h_map, c)(c, r, sub, type, flags, out);
    if (c == g_imm && g_view_bytes && type == D3D11_MAP_WRITE_DISCARD && out && SUCCEEDED(hr)) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        r->GetType(&dim);
        D3D11_BUFFER_DESC bd = {};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
        if (bd.ByteWidth == g_view_bytes) {
            // A second Map of the same buffer replaces its entry (its Unmap may have bypassed the hook).
            PendingMap* slot = nullptr;
            for (PendingMap& p : g_pending)
                if (p.buf == r || (!p.buf && !slot)) {
                    slot = &p;
                    if (p.buf == r) break;
                }
            if (slot) *slot = {r, out->pData};
        }
    }
    return hr;
}
void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    if (c == g_imm && g_view_bytes)
        for (PendingMap& p : g_pending)
            if (p.buf == r) {
                // The rows the CPU needs, read back from the mapping before the game lets it go.
                ViewWrite& v = g_views[g_view_next];
                g_view_next = (g_view_next + 1) % kViewWrites;
                v.buf = r;
                v.written = g_frame + 1;
                memcpy(v.rows, static_cast<const char*>(p.data) + kRowFirst * 16, sizeof v.rows);
                p = {};
                break;
            }
    orig<decltype(&hk_Unmap)>(g_h_unmap, c)(c, r, sub);
}

VtHook* const kHooks[] = {&g_h_ps, &g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst,
                          &g_h_draw_indexed_ind, &g_h_draw_ind, &g_h_map, &g_h_unmap};

// The chain's immediate context (no reference kept: the device holds it).
ID3D11DeviceContext* chain_context(IDXGISwapChain* chain) {
    ID3D11Device* dev = nullptr;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&dev)))) return nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    dev->Release();
    if (ctx) ctx->Release();
    return ctx;
}

// Hooks ctx; a context of an earlier device (gone or not) is dropped.
bool setup(ID3D11DeviceContext* ctx) {
    upscale_release();
    if (g_staging) {
        g_staging->Release();
        g_staging = nullptr;
    }
    bool ok = true;
    for (VtHook* h : kHooks) ok = vt_hook(*h, ctx, true) && ok;
    g_imm = ctx;
    g_bound_ps = 0;  // the shader bound before the hooks went in is unknown until the next set
    return ok;
}

void parse_hashes() {
    const char* s = config().taa_ps;
    while (*s && g_ntaa < kMaxTaa) {
        char* end = nullptr;
        const unsigned long long v = _strtoui64(s, &end, 16);
        if (end == s) {
            ++s;
            continue;
        }
        if (v) g_taa[g_ntaa++] = v;
        s = end;
    }
}
}  // namespace

void taa_on_pixel_shader(ID3D11PixelShader* ps, uint64_t hash) {
    if (!(config().taa_probe || config().upscaler) || !ps) return;
    static std::atomic<PsEntry*> s_table{nullptr};
    PsEntry* t = s_table.load(std::memory_order_acquire);
    if (!t) {
        // Shaders are created before the first Present: the table is made here.
        void* mem = VirtualAlloc(nullptr, sizeof(PsEntry) * kPsCap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!mem) return;
        PsEntry* expected = nullptr;
        if (!s_table.compare_exchange_strong(expected, static_cast<PsEntry*>(mem))) {
            VirtualFree(mem, 0, MEM_RELEASE);
        }
        t = s_table.load(std::memory_order_acquire);
        g_ps_table.store(t, std::memory_order_release);
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(ps);
    for (uint32_t i = slot_of(p), n = 0; n < 64; ++n, i = (i + 1) & (kPsCap - 1)) {
        uintptr_t k = t[i].key.load(std::memory_order_acquire);
        if (k == 0) t[i].key.compare_exchange_strong(k, p);  // k becomes p, or whoever won the slot
        // A freed shader's address can come back for a new one: overwrite.
        if (k == 0 || k == p) {
            t[i].hash.store(hash, std::memory_order_release);
            return;
        }
    }
    g_ps_full.fetch_add(1, std::memory_order_relaxed);
}

void taa_present(IDXGISwapChain* chain) {
    if (!(config().taa_probe || config().upscaler) || g_failed) return;
    g_presented = false;
    ID3D11DeviceContext* const ctx = chain_context(chain);
    if (!g_active) {
        parse_hashes();
        g_failed = g_ntaa == 0 || !ctx || !setup(ctx);
        g_active = !g_failed;
        logf("taa: %s (%d shader hashes%s%s)", g_active ? "hooks on" : "off, no hashes, device or hooks", g_ntaa,
             config().taa_probe ? ", probe" : "", config().upscaler ? ", upscaler" : "");
        g_presented = g_active;
        return;
    }
    if (!ctx) return;
    if (ctx != g_imm) {
        // Presents now come from another device (the game made a new one).
        logf("taa probe: presents from another device, hooking its context");
        setup(ctx);
    }
    if (config().upscaler && !g_up.tried) {
        // The shader compile and the DLSS start (hundreds of ms) at a Present, not in a TAA draw.
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        if (dev) {
            upscale_pipeline(dev);
            dev->Release();
        }
    }
    if (g_capture) {
        logf("taa probe: frame %llu ended, %d draws, %d TAA draws", static_cast<unsigned long long>(g_frame),
             g_draw_index, g_taa_draws);
    } else if (g_frame % 600 == 0) {
        // Where the immediate context's Draw now goes, to see who took the hooks over.
        void** vt = *reinterpret_cast<void***>(g_imm);
        HMODULE m = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char*>(vt[kDraw]), &m))
            GetModuleFileNameA(m, name, MAX_PATH);
        const char* base = strrchr(name, '\\');
        logf("taa probe: frame %llu, %d draws, %d TAA draws, %d from other contexts, %d PS sets, %d re-patches, %d shaders not remembered; vtable %08x %s, Draw %s %s",
             static_cast<unsigned long long>(g_frame), g_draw_index, g_taa_draws, g_calls_other, g_ps_sets, g_repatches,
             g_ps_full.load(std::memory_order_relaxed), short_ptr(vt),
             vt == g_h_draw.vt[0] ? "hooked one" : "another", vt[kDraw] == g_h_draw.fn ? "ours" : "not ours",
             base ? base + 1 : name);
    }
    if (config().upscaler && g_frame % 600 == 0 && (g_up.replaced || g_up.skipped)) {
        logf("upscaler: last 600 frames, %d TAA passes upscaled, %d left to the game (%d without this frame's jitter), %d camera cuts",
             g_up.replaced, g_up.skipped, g_up.no_jitter, g_up.cuts);
        g_up.replaced = g_up.skipped = g_up.no_jitter = g_up.cuts = 0;
    }
    g_calls_other = g_ps_sets = g_repatches = 0;
    g_repatch_failed = g_remap_failed = false;
    for (PendingMap& p : g_pending) p = {};  // a Map left open past Present is not trusted
    ++g_frame;
    g_capture = false;
    if (g_first_taa)
        if (g_frame >= g_first_taa + 300) {
            const uint64_t d = g_frame - g_first_taa - 300;
            g_capture = config().taa_probe && d % kEvery < 2 && d / kEvery < kPairs;
        }
    g_after = false;
    g_lines = 0;
    g_taa_draws = 0;
    g_draw_index = 0;
    g_presented = true;
}

void taa_after_present() {
    if (!g_active || !g_imm || !g_presented) return;
    g_presented = false;
    void** const vt = *reinterpret_cast<void***>(g_imm);
    bool known = false;
    for (long i = 0; i < g_h_draw.n; ++i) known |= g_h_draw.vt[i] == vt;
    if (!known) {
        // The context now runs on a vtable never patched: patch it too.
        static int s_logged = 0;
        if (s_logged++ < 5) logf("taa probe: immediate context moved to vtable %08x, hooking it", short_ptr(vt));
        for (VtHook* h : kHooks) vt_hook(*h, g_imm, true);
        return;
    }
    static int s_failed = 0;
    for (VtHook* h : kHooks) {
        if (vt_rehook(*h, g_imm) || s_failed >= 8) continue;
        ++s_failed;
        // Who holds the slot now, and what the patch chained to.
        long i = 0;
        while (i < h->n && h->vt[i] != vt) ++i;
        char now[MAX_PATH] = "?", was[MAX_PATH] = "?";
        HMODULE m = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char*>(vt[h->slot]), &m))
            GetModuleFileNameA(m, now, MAX_PATH);
        if (i < h->n &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char*>(h->orig[i]), &m))
            GetModuleFileNameA(m, was, MAX_PATH);
        logf("taa probe: slot %d not re-patched: now %p in %s, chained to %p in %s", h->slot, vt[h->slot], now,
             i < h->n ? h->orig[i] : nullptr, was);
    }
}
}  // namespace tessera
