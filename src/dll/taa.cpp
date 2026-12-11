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
#include "host.h"
#include "upscale12.h"
#include "rcas.h"
#include "view_layout.h"
#include "taa_find.h"
#include "jitter_find.h"
#include "motion_find.h"
#include "any_find.h"
#include "upscale_vk.h"
#include "vtable.h"

namespace tessera {
namespace {
// ID3D11DeviceContext vtable slots (SDK declaration order).
constexpr int kPsSetShader = 9, kDrawIndexed = 12, kDraw = 13, kDrawIndexedInstanced = 20, kDrawInstanced = 21;
constexpr int kMap = 14, kUnmap = 15, kUpdateSubresource = 48, kDrawIndexedIndirect = 39, kDrawIndirect = 40;

constexpr uint32_t kPsCap = 1u << 16;  // pixel shader objects remembered (open addressing)
constexpr int kMaxTaa = 16;            // hashes per list (taa_ps, upscaler_tonemap_ps: up to 15 in 256 chars)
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

uint64_t g_dump[kMaxTaa];  // taa_probe_dump: passes after the TAA logged in full
int g_ndump = 0;
bool is_dump(uint64_t h) {
    for (int i = 0; i < g_ndump; ++i)
        if (g_dump[i] == h) return true;
    return false;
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

void log_taa(ID3D11DeviceContext* ctx, uint64_t hash, const char* what = "TAA") {
    char a[160], b[160];
    log_viewport(ctx, a, sizeof a);
    logf("taa probe: frame %llu (+%llu) %s draw %d ps %016llx %s", static_cast<unsigned long long>(g_frame),
         static_cast<unsigned long long>(g_frame - g_first_taa), what, g_draw_index, static_cast<unsigned long long>(hash), a);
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
    log_rows("cb0", 0, 40, rows);
    rows = read_cb(ctx, cb[1]);
    log_rows("cb1", 100, 140, rows);
    for (ID3D11Buffer* c : cb)
        if (c) c->Release();
    // The vertex shader feeding the pass (its own constants, e.g. a full-screen rectangle's scale and bias).
    ID3D11VertexShader* vs = nullptr;
    ctx->VSGetShader(&vs, nullptr, nullptr);
    ID3D11Buffer* vcb[4] = {};
    ctx->VSGetConstantBuffers(0, 4, vcb);
    logf("taa probe:   vs %08x %016llx", short_ptr(vs), static_cast<unsigned long long>(ps_hash(reinterpret_cast<uintptr_t>(vs))));
    for (int i = 0; i < 4; ++i) {
        if (!vcb[i]) continue;
        describe_resource(vcb[i], b, sizeof b);
        logf("taa probe:   vs cb%d %s", i, b);
        char name[16];
        _snprintf_s(name, sizeof name, _TRUNCATE, "vs cb%d", i);
        if (i != 1) log_rows(name, 0, 8, read_cb(ctx, vcb[i]));
    }
    if (vs) vs->Release();
    for (ID3D11Buffer* c : vcb)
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
// Unreal 4 TAA (FPostProcessTemporalAAPS): t1 scene depth, t2 scene colour,
// t4 velocity, render target 0 the output; cb1 the view uniform buffer, with
// ClipToPrevClip, the jitter (clip space, this frame's in xy), the view rect
// origin and its size at rows found from its contents (view_layout.h; 4.18:
// 114-117, 118, 121, 122, and 140.y a camera cut, as Luma reads it in FF7R).
constexpr int kRows = 27;  // rows copied at Unmap from g_layout.clip_to_prev (4.18: up to the camera cut)
ViewLayout g_layout = {};
bool g_layout_found = false;
int g_view_rows = 0;  // rows copied, at most kRows (the buffer may end sooner)

// The search for g_layout: the view buffer copied at the first TAA pass of each frame into a staging
// ring, read back a few frames later without waiting, two consecutive frames compared.
constexpr int kLayoutSlots = 4, kLayoutReads = 240;  // readbacks before giving up (the game's TAA stays)
struct LayoutSearch {
    ID3D11Buffer* staging[kLayoutSlots];
    uint64_t frame[kLayoutSlots];  // g_frame + 1 of the copy, 0 = free
    UINT tw[kLayoutSlots], th[kLayoutSlots];
    UINT bytes;
    int next, reads;
    int copies, busy, pairs;  // diagnostics: buffers copied, readbacks not ready yet, frame pairs compared
    HRESULT last_map;
    bool rows_logged;
    float (*cur)[4];
    float (*prev)[4];
    uint64_t prev_frame;
    UINT prev_tw, prev_th;
    bool gave_up;
} g_ls = {};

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
cbuffer View : register(b1) { float4 V[ROW_SIZE + 1]; };
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    float4 size = V[ROW_SIZE];
    if (id.x >= (uint)size.x || id.y >= (uint)size.y) return;
    uint2 p = id + (uint2)V[ROW_RECT].xy;
    float2 uv = (id + 0.5) * size.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float2 enc = Velocity[p];
    float2 vel;
    if (dot(enc, enc) > 0) {
        vel = (enc - 0.499992) * 4.008016;
    } else {
        float4 prev = ndc.x * V[ROW_CLIP] + ndc.y * V[ROW_CLIP + 1] + Depth[p] * V[ROW_CLIP + 2] + V[ROW_CLIP + 3];
        vel = ndc - prev.xy / prev.w;
    }
    Motion[p] = float2(-vel.x, vel.y) * 0.5 * size.xy;
}
)";

// Upscaling (render size below the output): DLSS writes the output-size
// image; this shader scales it down into the game's TAA target, so the
// passes the game runs at render size (motion blur, bloom) keep their input.
constexpr char kDownCs[] = R"(
Texture2D<float4> Full : register(t0);
SamplerState Linear : register(s0);
RWTexture2D<float4> Low : register(u0);
cbuffer P : register(b0) { float4 S; float4 T; };  // S: render size, low texture size
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    if (id.x >= (uint)S.z || id.y >= (uint)S.w) return;
    Low[id] = Full.SampleLevel(Linear, min((id + 0.5) / S.xy, 1.0), 0);
}
)";

// Before the full-size tone mapping pass: the output-size image plus what the
// game's render-size passes between TAA and tone mapping (motion blur) changed
// in their copy of it. Where they changed nothing the full detail stays.
constexpr char kResidualCs[] = R"(
Texture2D<float4> Full : register(t0);
Texture2D<float4> Post : register(t1);
Texture2D<float4> Low : register(t2);
SamplerState Linear : register(s0);
RWTexture2D<float4> Out : register(u0);
cbuffer P : register(b0) { float4 S; float4 T; };  // S: output size, render size; T.xy: 1 / low texture size, T.z: 1 = no residual (diagnostics)
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    if (id.x >= (uint)S.x || id.y >= (uint)S.y) return;
    float2 p = clamp((id + 0.5) / S.xy * S.zw, 0.5, S.zw - 0.5);
    float3 d = Post.SampleLevel(Linear, p * T.xy, 0).rgb - Low.SampleLevel(Linear, p * T.xy, 0).rgb;
    float4 f = Full[id];
    Out[id] = float4(max(f.rgb + d * (1 - T.z), 0), f.a);
}
)";

struct Upscale {
    bool tried, ok;                  // pipeline made (once per device, or again after a settings change)
    int made_upscaler;               // config().upscaler it was made for (a change while the game runs rebuilds it)
    bool rcas_tried;                 // the sharpening shader was compiled (or failed)
    ID3D11ComputeShader* cs;
    // Sharpening (upscaler_sharpness > 0): its shader, constants and output, remade when the size changes.
    ID3D11ComputeShader* rcas_cs;
    ID3D11Buffer* rcas_params;
    ID3D11Texture2D* sharp;
    ID3D11UnorderedAccessView* sharp_uav;
    ID3D11ShaderResourceView* sharp_srv;
    UINT sharp_w, sharp_h;
    ID3D11ShaderResourceView* out_srv;    // out, read by the sharpening at native size
    ID3D11ShaderResourceView* final_srv;  // this frame's output-size image: full_srv, or sharp_srv sharpened
    ID3D11Texture2D* motion;
    ID3D11UnorderedAccessView* motion_uav;
    ID3D11Texture2D* out;
    UINT w, h;
    DXGI_FORMAT fmt;
    bool dirty;                      // the game's TAA wrote the history since the last upscale
    int why_logged;
    int replaced, skipped, no_jitter, cuts;  // per 600 frames
    // Upscaling: full-size tone mapping and device mapping (Unreal 4 post chain).
    bool up_ok;                      // shaders, partial constant updates, a tone mapping hash
    ID3D11ComputeShader* down_cs;
    ID3D11ComputeShader* resid_cs;
    ID3D11SamplerState* linear;
    ID3D11Buffer* params;            // the two compute shaders' sizes
    ID3D11Texture2D* full;           // DLSS output, output size
    ID3D11ShaderResourceView* full_srv;
    ID3D11Texture2D* low;            // its render-size copy, the game's TAA target size
    ID3D11UnorderedAccessView* low_uav;
    ID3D11ShaderResourceView* low_srv;
    ID3D11Texture2D* post;           // full + the render-size passes' changes
    ID3D11UnorderedAccessView* post_uav;
    ID3D11ShaderResourceView* post_srv;
    ID3D11Texture2D* tone;           // the tone mapping pass's output, output size
    ID3D11RenderTargetView* tone_rtv;
    ID3D11ShaderResourceView* tone_srv;
    UINT full_w, full_h, low_w, low_h;
    DXGI_FORMAT tone_fmt;
    ID3D11Buffer* view_copy;         // the view uniform buffer with the output size as the view size
    ID3D11Buffer* rect;              // full-screen rectangle (DrawRectangleParameters) at output size
    ID3D11Buffer* view_rows;         // view rect and size rows at output size, copied into view_copy
    UINT rect_w, rect_h;
    ID3D11Buffer* dm_copy;           // the device mapping pass's constants, reading the full-size image
    UINT dm_bytes;
    // Per frame (g_frame + 1 when set).
    uint64_t up_frame, tone_frame;
    UINT rw, rh;                     // this frame's render size
    const void* tone_target;         // the game's tone mapping target (compared only)
    const void* taa_target;          // the game's TAA target this frame (compared only)
    const void* taa_color;           // the TAA pass's colour input this frame (compared only)
    bool tone_logged;                // the first full-size tone mapping's inputs logged
    int tones, devicemaps, no_devicemap;  // per 600 frames
    // Diagnostics: upscaled frames whose full-size tone mapping or device mapping never came.
    uint64_t tone_set_frame, tone_done_frame, dm_frame;  // g_frame + 1 of: tone shader set, tone done, device mapping met
    int after_tone_draws;            // this frame's draws after the full-size tone mapping
    int miss_tone, miss_dm, miss_logged;  // per 600 frames; lines logged (at most 20)
};
Upscale g_up;
// config().upscaler for this frame, read once at its Present: a save mid-frame (the watcher) never splits a
// frame between the upscaled path and the game's.
int g_on = 0;
UINT g_out_w = 0, g_out_h = 0;  // the swap chain's size, from the last Present

// ---- Q5 step 4 (taa_any=1): the upscaler at native size in place of the pass steps 1-3 found ----
// Only in a game without TAA hashes (with them, the Unreal 4 path above). Steps 2 and 3 hand over the
// jitter's place and the velocity's encoding; a probe of its own (any_find.h) then settles the jitter's
// sign and scale, the depth's direction and whether the velocity covers the camera's motion; only when all
// of that holds, and the pass runs once a frame, is the pass replaced. Anything else leaves the game's TAA.
bool g_any_mode = false;  // taa_any in a game without TAA hashes (set when the hooks go in)
constexpr int kAnyRing = 4, kAnyFrames = 240, kJitWrites = 256, kJitKnown = 8;
constexpr uint64_t kAnyTimeout = 3600;
struct AnyJitter {
    uint64_t shader;
    bool compute;
    int slot, index;      // constant buffer slot, first float of the pair
    uint32_t bytes;       // that buffer's size
    JitterUnit unit;
    bool ambiguous;
};
struct AnyState {
    int state;  // 0 waiting for steps 2 and 3, 1 probing, 2 ready (replacing), 3 off (logged)
    uint64_t shader;
    bool compute;
    // Step 3's verdict and the inputs it saw.
    bool motion_clear;
    int encoding;
    int colour_slot, history_slot, velocity_slot, depth_slot;
    uint32_t colour_fmt, velocity_fmt, w, h, vel_w, vel_h;
    float mul[2], bias;   // velocity to pixels, with the encoding's sign; the UNORM bias
    bool depth_inverted;  // the probe's verdict: reversed Z (else a standard depth buffer)
    // Step 2's pairs, one per pass captured (the first not a last-frame copy), and the one used.
    int njit;
    AnyJitter jits[4];
    AnyJitter jit;
    float unit_px[2];     // the raw pair to pixels (positive), and after the probe the sign and scale too
    // The probe.
    ID3D11ComputeShader* cs;
    ID3D11SamplerState* linear;
    ID3D11Buffer* params;
    ID3D11Buffer* sums;
    ID3D11UnorderedAccessView* sums_uav;
    ID3D11Buffer* staging[kAnyRing];
    uint64_t ring_frame[kAnyRing];  // g_frame + 1 of the copy, 0 = free
    float ring_jit[kAnyRing][2];
    AnyVote vote;
    uint64_t start, last;  // the frame armed; g_frame + 1 of the last pass probed or replaced
    uint64_t count_frame;  // g_frame + 1 of the passes counted in per_frame
    int per_frame, max_per_frame, no_jitter, mismatched;
    // Replacing.
    ID3D11Buffer* motion_params;
    int why_logged;
} g_any = {};

// The jitter's buffer as the game writes it (Map WRITE_DISCARD/Unmap or a whole UpdateSubresource): the
// 16-byte row holding the pair, kept per write; the pass looks its bound buffer up (this frame's only).
struct JitWrite {
    const void* buf;      // compared only
    uint64_t written;     // g_frame + 1
    float row[4];
};
JitWrite g_jw[kJitWrites];
int g_jw_next = 0;
struct JitMap {
    const void* buf;
    const void* data;
};
JitMap g_jw_pending[4];

// The buffers seen bound at the jitter's slot at the pass (the last kJitKnown): their writes are kept apart,
// so a game writing many other buffers of the same size between them and the pass cannot push them out.
JitWrite g_jw_known[kJitKnown];
int g_jw_known_next = 0;

void jw_learn(const void* buf) {
    for (const JitWrite& k : g_jw_known)
        if (k.buf == buf) return;
    g_jw_known[g_jw_known_next] = {buf, 0, {}};
    g_jw_known_next = (g_jw_known_next + 1) % kJitKnown;
}

void jw_store(const void* buf, const void* data) {
    for (JitWrite& k : g_jw_known)
        if (k.buf == buf) {
            k.written = g_frame + 1;
            memcpy(k.row, static_cast<const char*>(data) + (g_any.jit.index / 4) * 16, 16);
            return;
        }
    JitWrite& w = g_jw[g_jw_next];
    g_jw_next = (g_jw_next + 1) % kJitWrites;
    w.buf = buf;
    w.written = g_frame + 1;
    memcpy(w.row, static_cast<const char*>(data) + (g_any.jit.index / 4) * 16, 16);
}

// This frame's jitter pair in buffer b, raw; false when the game did not write it this frame.
bool jw_lookup(const void* b, float* x, float* y) {
    for (const JitWrite& k : g_jw_known)
        if (k.buf == b) {
            if (k.written != g_frame + 1) break;  // maybe in the ring, written before it was known
            *x = k.row[g_any.jit.index % 4], *y = k.row[g_any.jit.index % 4 + 1];
            return true;
        }
    for (int i = 1; i <= kJitWrites; ++i) {
        const JitWrite& w = g_jw[(g_jw_next - i + kJitWrites) % kJitWrites];
        if (w.buf != b) continue;
        if (w.written != g_frame + 1) return false;
        *x = w.row[g_any.jit.index % 4], *y = w.row[g_any.jit.index % 4 + 1];
        return true;
    }
    return false;
}

// The device mapping pass's constants as the game last wrote them (UpdateSubresource).
const void* g_dm_src = nullptr;  // the buffer (compared only)
UINT g_dm_src_bytes = 0;         // its size (at most sizeof g_dm_data)
uint64_t g_dm_written = 0;
alignas(16) unsigned char g_dm_data[4096];

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// Which backend code runs the upscaler: NGX on D3D11, the D3D12 bridge, or the Vulkan backends under DXVK.
enum UpPath { kPathNgx, kPathD3d12, kPathVk };
UpPath g_path = kPathNgx;

void gpu_release();

// keep_backend: a settings change while the game runs (the backend stays initialised for this device
// and can be made again); otherwise the device is going.
void upscale_release(bool keep_backend = false) {
    gpu_release();
    release(g_up.cs);
    release(g_up.rcas_cs);
    release(g_up.rcas_params);
    release(g_up.sharp_uav);
    release(g_up.sharp_srv);
    release(g_up.sharp);
    release(g_up.out_srv);
    release(g_up.motion_uav);
    release(g_up.motion);
    release(g_up.out);
    release(g_up.down_cs);
    release(g_up.resid_cs);
    release(g_up.linear);
    release(g_up.params);
    release(g_up.full_srv);
    release(g_up.full);
    release(g_up.low_uav);
    release(g_up.low_srv);
    release(g_up.low);
    release(g_up.post_uav);
    release(g_up.post_srv);
    release(g_up.post);
    release(g_up.tone_rtv);
    release(g_up.tone_srv);
    release(g_up.tone);
    release(g_up.view_copy);
    release(g_up.rect);
    release(g_up.view_rows);
    release(g_up.dm_copy);
    g_dm_src = nullptr;
    g_dm_written = 0;
    // By the path that was made: the setting may have changed since.
    if (g_up.tried) {
        if (g_path == kPathVk) keep_backend ? upvk::reset() : upvk::release();
        else if (g_path == kPathNgx) keep_backend ? ngx::reset() : ngx::release();
        else keep_backend ? up12::reset() : up12::release();
    }
    g_up = {};
    for (ViewWrite& v : g_views) v = {};
    for (PendingMap& p : g_pending) p = {};
    g_view_next = 0;
    g_view_bytes = 0;
}

uint64_t g_tone[kMaxTaa];  // upscaler_tonemap_ps: the engine's tone mapping pixel shaders
int g_ntone = 0;
bool is_tone(uint64_t h) {
    for (int i = 0; i < g_ntone; ++i)
        if (g_tone[i] == h) return true;
    return false;
}

ID3D11ComputeShader* compile_cs(ID3D11Device* dev, pD3DCompile compile, const char* src, size_t n, const char* name,
                                const D3D_SHADER_MACRO* defines = nullptr) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    if (FAILED(compile(src, n, name, defines, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
                       &errors))) {
        logf("upscaler: %s not compiled%s%s", name, errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
    } else if (FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs))) {
        cs = nullptr;
    }
    release(errors);
    release(code);
    return cs;
}

// The upscaling path's shaders and buffers; without them the render size
// stays the output size's (DLAA at whatever size the game renders).
void upscale_pipeline_up(ID3D11Device* dev, pD3DCompile compile) {
    D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
    const bool partial = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o)) &&
                         o.ConstantBufferPartialUpdate;
    if (!g_ntone || !partial) {
        if (g_ntone) logf("upscaler: no partial constant buffer updates; no full-size post processing");
        return;
    }
    g_up.down_cs = compile_cs(dev, compile, kDownCs, sizeof kDownCs - 1, "tessera_down");
    g_up.resid_cs = compile_cs(dev, compile, kResidualCs, sizeof kResidualCs - 1, "tessera_residual");
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC rd = bd;
    rd.ByteWidth = 64;
    g_up.up_ok = g_up.down_cs && g_up.resid_cs && SUCCEEDED(dev->CreateSamplerState(&sd, &g_up.linear)) &&
                 SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_up.params)) &&
                 SUCCEEDED(dev->CreateBuffer(&rd, nullptr, &g_up.rect)) &&
                 SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_up.view_rows));
    if (!g_up.up_ok) logf("upscaler: full-size post processing not set up");
}

// Sharpening's shader, when upscaler_sharpness is above 0 (at the start, or once it is turned up while
// the game runs).
void rcas_pipeline(ID3D11Device* dev, pD3DCompile compile) {
    if (g_up.rcas_tried || config().upscaler_sharpness <= 0 || !compile) return;
    g_up.rcas_tried = true;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    g_up.rcas_cs = compile_cs(dev, compile, kRcasCs, sizeof kRcasCs - 1, "tessera_rcas");
    if (!g_up.rcas_cs || FAILED(dev->CreateBuffer(&bd, nullptr, &g_up.rcas_params))) {
        release(g_up.rcas_cs);
        logf("upscaler: no sharpening shader; the upscaler's image is used as it is");
    } else {
        logf("upscaler: sharpening %d%%", config().upscaler_sharpness);
    }
}

pD3DCompile system_compiler() {
    // The system compiler only: a game folder may carry an older one.
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
}

// The compute shader and the context state, once per device.
bool upscale_pipeline(ID3D11Device* dev) {
    if (g_up.tried) return g_up.ok;
    g_up.tried = true;
    g_up.made_upscaler = config().upscaler;
    const pD3DCompile compile = system_compiler();
    // The view buffer's rows as found (taa_present makes the pipeline only once they are).
    char clip[12], rect[12], size[12];
    snprintf(clip, sizeof clip, "%d", g_layout.clip_to_prev);
    snprintf(rect, sizeof rect, "%d", g_layout.rect_min);
    snprintf(size, sizeof size, "%d", g_layout.view_size);
    const D3D_SHADER_MACRO rows[] = {{"ROW_CLIP", clip}, {"ROW_RECT", rect}, {"ROW_SIZE", size}, {nullptr, nullptr}};
    // Q5 step 4: the velocity converted by the encoding step 3 found (no view buffer).
    if (!compile || !(g_up.cs = g_any_mode ? compile_cs(dev, compile, kAnyMotionCs, sizeof kAnyMotionCs - 1, "tessera_any_motion")
                                           : compile_cs(dev, compile, kMotionCs, sizeof kMotionCs - 1, "tessera_motion", rows))) {
        logf("upscaler: no motion vector shader");
        return false;
    }
    upscale_pipeline_up(dev, compile);
    rcas_pipeline(dev, compile);
    // 1 DLSS (the driver's NGX runtime), 2 FSR 3.1, 3 XeSS, 4 FSR 4 (those three through the D3D12 bridge).
    // Under DXVK every upscaler runs through its Vulkan backend on DXVK's device (upscale_vk.h); FSR 4 has
    // none, so FSR 3.1 runs there.
    g_path = next_is_dxvk() ? kPathVk : g_up.made_upscaler == 1 ? kPathNgx : kPathD3d12;
    const int vk_backend = g_up.made_upscaler == up12::kFsr4 ? up12::kFsr : g_up.made_upscaler;
    if (g_path == kPathVk && vk_backend != g_up.made_upscaler) logf("upscaler: FSR 4 has no Vulkan backend; FSR 3.1 on DXVK");
    g_up.ok = g_path == kPathVk   ? upvk::init(dev, vk_backend)
              : g_path == kPathNgx ? ngx::init(dev)
                                   : up12::init(dev, g_up.made_upscaler);
    if (!g_up.ok) g_view_bytes = 0;  // no more view buffer copies at Map/Unmap
    return g_up.ok;
}

// Motion and output textures for this size and format.
bool upscale_targets(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (g_up.out && g_up.w == w && g_up.h == h && g_up.fmt == fmt) return true;
    release(g_up.motion_uav);
    release(g_up.out_srv);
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
    ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_up.out, nullptr, &g_up.out_srv));
    g_up.w = w, g_up.h = h, g_up.fmt = fmt;
    if (!ok) {
        // Not retried every frame: the upscaler stays off for this device.
        logf("upscaler: %ux%u targets not made; the game's TAA stays", w, h);
        g_up.ok = false;
        g_view_bytes = 0;
    }
    return ok;
}

// A texture with the views asked for (null view pointers are not made).
bool make_tex(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT bind, ID3D11Texture2D** t,
              ID3D11UnorderedAccessView** uav, ID3D11ShaderResourceView** srv, ID3D11RenderTargetView** rtv) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind;
    d.Format = fmt;
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, t)) &&
           (!uav || SUCCEEDED(dev->CreateUnorderedAccessView(*t, nullptr, uav))) &&
           (!srv || SUCCEEDED(dev->CreateShaderResourceView(*t, nullptr, srv))) &&
           (!rtv || SUCCEEDED(dev->CreateRenderTargetView(*t, nullptr, rtv)));
}

// The upscaling path's output-size and render-size textures.
bool upscale_up_targets(ID3D11Device* dev, UINT low_w, UINT low_h, UINT out_w, UINT out_h) {
    if (g_up.full && g_up.full_w == out_w && g_up.full_h == out_h && g_up.low_w == low_w && g_up.low_h == low_h)
        return true;
    release(g_up.full_srv);
    release(g_up.full);
    release(g_up.low_uav);
    release(g_up.low_srv);
    release(g_up.low);
    release(g_up.post_uav);
    release(g_up.post_srv);
    release(g_up.post);
    release(g_up.tone_rtv);
    release(g_up.tone_srv);
    release(g_up.tone);
    constexpr UINT kUavSrv = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    constexpr DXGI_FORMAT kHalf = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // FSR and XeSS: the bridge's output texture is read in place (one output-size copy less per frame).
    if (ID3D11Texture2D* shared = g_path == kPathD3d12 ? up12::shared_output(out_w, out_h, kHalf) : nullptr) {
        shared->AddRef();
        g_up.full = shared;
        if (FAILED(dev->CreateShaderResourceView(shared, nullptr, &g_up.full_srv))) release(g_up.full);
    }
    const bool ok =
        (g_up.full || make_tex(dev, out_w, out_h, kHalf, kUavSrv, &g_up.full, nullptr, &g_up.full_srv, nullptr)) &&
        make_tex(dev, low_w, low_h, kHalf, kUavSrv, &g_up.low, &g_up.low_uav, &g_up.low_srv, nullptr) &&
        make_tex(dev, out_w, out_h, kHalf, kUavSrv, &g_up.post, &g_up.post_uav, &g_up.post_srv, nullptr);
    g_up.full_w = out_w, g_up.full_h = out_h, g_up.low_w = low_w, g_up.low_h = low_h;
    if (!ok) {
        logf("upscaler: %ux%u upscaling targets not made; no full-size post processing", out_w, out_h);
        g_up.up_ok = false;
    }
    return ok;
}

void set_params(ID3D11DeviceContext* ctx, float a, float b, float c, float d, float e, float f, float g = 0) {
    const float p[8] = {a, b, c, d, e, f, g, 0};
    ctx->UpdateSubresource(g_up.params, 0, nullptr, p, 0, 0);
}

// The compute stage's bindings the work changes, put back as the game had them.
struct CsState {
    ID3D11ComputeShader* cs;
    ID3D11ShaderResourceView* srv[4];
    ID3D11UnorderedAccessView* uav[2];
    ID3D11SamplerState* smp;
    ID3D11Buffer* cb[2];
};
void cs_save(ID3D11DeviceContext* ctx, CsState& s) {
    s = {};
    ctx->CSGetShader(&s.cs, nullptr, nullptr);
    ctx->CSGetShaderResources(0, 4, s.srv);
    ctx->CSGetUnorderedAccessViews(0, 2, s.uav);
    ctx->CSGetSamplers(0, 1, &s.smp);
    ctx->CSGetConstantBuffers(0, 2, s.cb);
}
void cs_restore(ID3D11DeviceContext* ctx, CsState& s) {
    ctx->CSSetShader(s.cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 4, s.srv);
    ctx->CSSetUnorderedAccessViews(0, 2, s.uav, nullptr);  // UAV counters are not kept (Unreal 4 passes use none here)
    ctx->CSSetSamplers(0, 1, &s.smp);
    ctx->CSSetConstantBuffers(0, 2, s.cb);
    if (s.cs) s.cs->Release();
    for (IUnknown* u : {static_cast<IUnknown*>(s.srv[0]), static_cast<IUnknown*>(s.srv[1]),
                        static_cast<IUnknown*>(s.srv[2]), static_cast<IUnknown*>(s.srv[3]),
                        static_cast<IUnknown*>(s.uav[0]), static_cast<IUnknown*>(s.uav[1]),
                        static_cast<IUnknown*>(s.smp), static_cast<IUnknown*>(s.cb[0]), static_cast<IUnknown*>(s.cb[1])})
        if (u) u->Release();
    s = {};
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

// ---- Q5 step 1 (taa_find=1): any engine's TAA pass, found by its history loop (taa_find.h) ----
// Windows of kFindFrames consecutive frames every kFindEvery, from frame kFindStart, kFindWindows of
// them; in those frames every pass of the immediate context that writes a large texture is described
// (its shader, outputs, inputs and constant buffer sizes) and copies between 2D textures are followed:
// those frames take longer (a COM call per bound view), a hitch every few seconds while windows last.
// Other frames cost what the TAA hooks cost (a shader lookup per draw; in a game without TAA hashes
// they are on only for this).
constexpr uint64_t kFindStart = 600, kFindEvery = 300, kFindFrames = 4, kFindWindows = 20;
TaaFinder g_find;
// The search runs for its diagnostics (taa_find) or for the replacement (taa_any, step 4).
bool find_on() { return config().taa_find || (config().taa_any && !config().taa_ps[0]); }
bool g_find_frame = false;  // this frame is in a window
// Inside a draw's own work: Tessera's dispatches and copies are not the game's. Per thread: deferred contexts
// record draws on the game's worker threads at the same time.
thread_local bool g_in_layer = false;

// A copy between 2D textures, for the finder.
bool is_tex_copy(ID3D11Resource* dst, ID3D11Resource* src) {
    D3D11_RESOURCE_DIMENSION a = D3D11_RESOURCE_DIMENSION_UNKNOWN, b = a;
    if (dst) dst->GetType(&a);
    if (src) src->GetType(&b);
    return a == D3D11_RESOURCE_DIMENSION_TEXTURE2D && b == D3D11_RESOURCE_DIMENSION_TEXTURE2D;
}
void find_copy(ID3D11Resource* dst, ID3D11Resource* src) {
    if (is_tex_copy(dst, src)) g_find.on_copy(dst, src);
}
int g_find_logged = -1;     // candidates logged at the last window's end

// A view's texture as the finder sees it; false for anything but a large 2D texture (a quarter of the
// swap chain's width at least, 64 rows): the passes that matter run at the screen's size or a scale of it.
bool find_tex(ID3D11View* v, FindTex* t) {
    if (!v) return false;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Resource* r = nullptr;
    const bool ok = tex_desc(v, &d, &r) && d.Width * 4 >= g_out_w && d.Height >= 64;
    if (ok) *t = {r, d.Width, d.Height, static_cast<uint32_t>(d.Format)};
    if (r) r->Release();  // the address is only compared
    return ok;
}

template <class V>
void find_release(V** v, int n) {
    for (int i = 0; i < n; ++i)
        if (v[i]) v[i]->Release();
}

void find_inputs(FindPass& p, ID3D11ShaderResourceView** srv, ID3D11Buffer** cb) {
    for (UINT i = 0; i < 16 && p.nin < 16; ++i)
        if (find_tex(srv[i], &p.in[p.nin])) p.in_slot[p.nin++] = static_cast<uint8_t>(i);
    p.ncb = 14;
    for (int i = 0; i < 14; ++i) {
        D3D11_BUFFER_DESC bd = {};
        if (cb[i]) cb[i]->GetDesc(&bd);
        p.cb_bytes[i] = bd.ByteWidth;
    }
    find_release(srv, 16);
    find_release(cb, 14);
}

// A draw as the finder sees it (ps: the pixel shader bound on ctx); false when it writes no large texture.
bool describe_draw(ID3D11DeviceContext* ctx, uintptr_t ps, FindPass& p) {
    p = {};
    // Render targets and the pixel shader's UAVs (a resolve may write either).
    ID3D11RenderTargetView* rtv[8] = {};
    ID3D11UnorderedAccessView* uav[8] = {};
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(8, rtv, nullptr, 0, 8, uav);
    for (int i = 0; i < 8; ++i)
        if (find_tex(rtv[i], &p.out[p.nout])) ++p.nout;
    for (int i = 0; i < 8 && p.nout < 8; ++i)
        if (find_tex(uav[i], &p.out[p.nout])) ++p.nout;
    find_release(rtv, 8);
    find_release(uav, 8);
    if (!p.nout) return false;
    const uint64_t h = ps_hash(ps);
    p.shader = h ? h : ps;
    ID3D11ShaderResourceView* srv[16] = {};
    ID3D11Buffer* cb[14] = {};
    ctx->PSGetShaderResources(0, 16, srv);
    ctx->PSGetConstantBuffers(0, 14, cb);
    find_inputs(p, srv, cb);
    return true;
}
void find_draw(ID3D11DeviceContext* ctx) {
    FindPass p;
    if (describe_draw(ctx, g_bound_ps, p)) g_find.on_pass(p);
}

bool describe_dispatch(ID3D11DeviceContext* ctx, FindPass& p) {
    p = {};
    p.compute = true;
    ID3D11UnorderedAccessView* uav[8] = {};
    ctx->CSGetUnorderedAccessViews(0, 8, uav);
    for (int i = 0; i < 8; ++i)
        if (find_tex(uav[i], &p.out[p.nout])) ++p.nout;
    find_release(uav, 8);
    if (!p.nout) return false;
    ID3D11ComputeShader* cs = nullptr;
    ctx->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t h = ps_hash(reinterpret_cast<uintptr_t>(cs));
    p.shader = h ? h : reinterpret_cast<uintptr_t>(cs);
    if (cs) cs->Release();
    ID3D11ShaderResourceView* srv[16] = {};
    ID3D11Buffer* cb[14] = {};
    ctx->CSGetShaderResources(0, 16, srv);
    ctx->CSGetConstantBuffers(0, 14, cb);
    find_inputs(p, srv, cb);
    return true;
}
void find_dispatch(ID3D11DeviceContext* ctx) {
    FindPass p;
    if (describe_dispatch(ctx, p)) g_find.on_pass(p);
}

// ---- Q5 step 1 in deferred contexts (taa_find=1): passes recorded on the game's worker threads ----
// A game may record its whole frame in deferred contexts (no draw on the immediate one). The draw,
// dispatch and copy hooks see those calls too (the contexts share the immediate one's methods); around a
// find window each context's passes and copies are described into a buffer of its own, handed to its
// command list at FinishCommandList and fed to the finder in execution order at ExecuteCommandList on the
// immediate context. A context is used by one thread at a time: its buffer needs no lock; buffers and
// contexts are claimed with atomics. Diagnostics only: nothing is replaced in a deferred context.
constexpr int kDefContexts = 32, kDefBuffers = 32, kDefEntries = 512;
struct DefEntry {
    bool copy;
    const void* dst;  // a copy's (compared only)
    const void* src;
    FindPass pass;    // a pass's
};
struct DefBuffer {
    std::atomic<int> state;  // 0 free, 1 recording (owned by a context), 2 finished (a command list's)
    const void* list;        // the command list (compared only)
    uint64_t frame;          // g_frame when finished
    int n;
    DefEntry e[kDefEntries];
};
struct DefContext {
    std::atomic<const void*> ctx;  // null = free
    int buf;                       // the buffer it records into, -1 none
    uintptr_t ps;                  // its bound pixel shader
};
// kDefBuffers, made (VirtualAlloc, 11 MB) at the first window's Present once draws from other contexts were seen;
// kept to the end (a worker thread may be inside FinishCommandList at any time).
std::atomic<DefBuffer*> g_def_atomic{nullptr};
DefBuffer* g_def_buffers() { return g_def_atomic.load(std::memory_order_acquire); }
DefContext g_def_ctx[kDefContexts];
std::atomic<bool> g_def_record{false};      // this frame or the next is in a window
std::atomic<bool> g_def_track{false};       // windows still to come: deferred contexts' pixel shaders are followed
std::atomic<bool> g_def_made{false};        // a deferred context was made (and hooked)
std::atomic<uint64_t> g_def_frame{0};       // g_frame, for the worker threads
std::atomic<int> g_def_lost{0}, g_def_lists{0}, g_def_passes{0};  // per window: entries dropped, lists and passes fed

DefContext* def_context(const void* ctx) {
    for (DefContext& d : g_def_ctx)
        if (d.ctx.load(std::memory_order_acquire) == ctx) return &d;
    // Deferred contexts only: another device's immediate context never finishes a list.
    if (static_cast<ID3D11DeviceContext*>(const_cast<void*>(ctx))->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED) return nullptr;
    for (DefContext& d : g_def_ctx) {
        const void* expected = nullptr;
        if (!d.ctx.load(std::memory_order_relaxed) && d.ctx.compare_exchange_strong(expected, ctx, std::memory_order_acq_rel)) {
            d.buf = -1, d.ps = 0;
            return &d;
        }
    }
    return nullptr;
}

// The context's buffer to record into: its own, or a free one claimed; null when none is left (counted).
DefBuffer* def_buffer(DefContext* d) {
    DefBuffer* const g_def = g_def_buffers();
    if (!g_def) return nullptr;
    if (d->buf >= 0 && g_def[d->buf].state.load(std::memory_order_relaxed) == 1) return &g_def[d->buf];
    for (int i = 0; i < kDefBuffers; ++i) {
        int expected = 0;
        if (g_def[i].state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            g_def[i].n = 0, g_def[i].list = nullptr;
            d->buf = i;
            return &g_def[i];
        }
    }
    d->buf = -1;
    g_def_lost.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

DefEntry* def_append(const void* ctx) {
    DefContext* d = def_context(ctx);
    DefBuffer* b = d ? def_buffer(d) : nullptr;
    if (!b || b->n >= kDefEntries) {
        if (b || !d) g_def_lost.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return &b->e[b->n++];
}

bool def_recording(ID3D11DeviceContext* c) { return g_def_buffers() && c != g_imm && g_def_record.load(std::memory_order_relaxed); }

void def_draw(ID3D11DeviceContext* c) {
    DefContext* d = def_context(c);
    FindPass p;
    if (!d || !describe_draw(c, d->ps, p)) return;
    if (DefEntry* e = def_append(c)) e->copy = false, e->pass = p;
}
void def_dispatch(ID3D11DeviceContext* c) {
    FindPass p;
    if (!describe_dispatch(c, p)) return;
    if (DefEntry* e = def_append(c)) e->copy = false, e->pass = p;
}
void def_copy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    if (!is_tex_copy(dst, src)) return;
    if (DefEntry* e = def_append(c)) e->copy = true, e->dst = dst, e->src = src;
}
void def_pixel_shader(ID3D11DeviceContext* c, uintptr_t ps) {
    if (DefContext* d = def_context(c)) d->ps = ps;
}

// FinishCommandList: the context's buffer becomes the list's (or is dropped outside a window); a context
// that does not keep its state starts the next list with no shader bound.
void def_finish(ID3D11DeviceContext* c, const void* list, bool restore) {
    DefBuffer* const g_def = g_def_buffers();
    if (!g_def) return;
    DefContext* d = nullptr;
    for (DefContext& x : g_def_ctx)
        if (x.ctx.load(std::memory_order_acquire) == c) d = &x;
    if (!d) return;
    const int bi = d->buf;
    d->buf = -1;
    if (!restore) {
        // Its state is reset: the slot is free again (a context made later at this address starts clean).
        d->ps = 0;
        d->ctx.store(nullptr, std::memory_order_release);
    }
    if (bi < 0) return;
    DefBuffer& b = g_def[bi];
    if (!list || !g_def_record.load(std::memory_order_relaxed)) {
        b.state.store(0, std::memory_order_release);
        return;
    }
    b.list = list;
    b.frame = g_def_frame.load(std::memory_order_relaxed);
    b.state.store(2, std::memory_order_release);
}

// ExecuteCommandList on the immediate context: the list's passes and copies, in order, to the finder.
void def_execute(const void* list) {
    DefBuffer* const g_def = g_def_buffers();
    if (!g_def) return;
    // The newest buffer of this list (an address reused by a later list); older ones are dropped.
    int newest = -1;
    for (int i = 0; i < kDefBuffers; ++i) {
        if (g_def[i].state.load(std::memory_order_acquire) != 2 || g_def[i].list != list) continue;
        if (newest >= 0 && g_def[newest].frame <= g_def[i].frame) {
            g_def[newest].state.store(0, std::memory_order_release);
        } else if (newest >= 0) {
            g_def[i].state.store(0, std::memory_order_release);
            continue;
        }
        newest = i;
    }
    for (int i = newest; i >= 0; i = -1) {
        DefBuffer& b = g_def[i];
        if (g_find_frame) {
            for (int k = 0; k < b.n; ++k) {
                const DefEntry& e = b.e[k];
                if (e.copy) g_find.on_copy(e.dst, e.src);
                else g_find.on_pass(e.pass);
            }
            g_def_lists.fetch_add(1, std::memory_order_relaxed);
            g_def_passes.fetch_add(b.n, std::memory_order_relaxed);
        }
        b.state.store(0, std::memory_order_release);
        return;
    }
}

// At Present: whether the worker threads record (this frame or the next in a window), and the buffers of
// lists never executed taken back.
void def_present(bool record, bool over) {
    g_def_frame.store(g_frame, std::memory_order_relaxed);
    g_def_track.store(!over, std::memory_order_relaxed);
    DefBuffer* g_def = g_def_buffers();
    if (record && g_def_made.load(std::memory_order_relaxed) && !g_def) {
        g_def = static_cast<DefBuffer*>(VirtualAlloc(nullptr, sizeof(DefBuffer) * kDefBuffers, MEM_COMMIT | MEM_RESERVE,
                                                     PAGE_READWRITE));  // zeroed: every buffer free
        g_def_atomic.store(g_def, std::memory_order_release);
        if (!g_def) logf("taa find: no memory for deferred contexts; their passes are not followed");
    }
    g_def_record.store(record && g_def, std::memory_order_relaxed);
    if (!g_def) return;
    for (int i = 0; i < kDefBuffers; ++i)
        if (g_def[i].state.load(std::memory_order_acquire) == 2 && g_def[i].frame + 3 < g_frame)
            g_def[i].state.store(0, std::memory_order_release);
}

// At a window's end: the candidates, when there are new ones or at the first and last window.
void find_log(uint64_t window) {
    const int n = g_find.count();
    if (n == g_find_logged && window != 0 && window + 1 != kFindWindows) return;
    g_find_logged = n;
    logf("taa find: window %llu of %llu: %d shader(s) read their own last-frame output%s",
         static_cast<unsigned long long>(window + 1), static_cast<unsigned long long>(kFindWindows), n,
         n ? "" : " (no TAA pass found yet)");
    if (const int lists = g_def_lists.exchange(0); lists || g_def_lost.load())
        logf("taa find:   deferred contexts: %d command lists with %d passes and copies followed, %d not recorded (no room)",
             lists, g_def_passes.exchange(0), g_def_lost.exchange(0));
    for (int i = 0; i < n; ++i) {
        const FindCandidate& c = g_find.candidate(i);
        char ins[640] = {}, cbs[160] = {};
        int k = 0;
        for (int j = 0; j < c.pass.nin && k < 600; ++j) {
            const FindTex& t = c.pass.in[j];
            k += snprintf(ins + k, sizeof ins - k, " t%u %ux%u f%u%s", c.pass.in_slot[j], t.w, t.h, t.fmt,
                          c.pass.in_slot[j] == c.history_slot ? " (history)" : "");
        }
        k = 0;
        for (int j = 0; j < c.pass.ncb && k < 140; ++j)
            if (c.pass.cb_bytes[j]) k += snprintf(cbs + k, sizeof cbs - k, " b%d %u", j, c.pass.cb_bytes[j]);
        const FindTex& o = c.pass.out[0];
        logf("taa find:   %s %016llx in %d frame(s): writes %d target(s), first %ux%u f%u; reads%s; constants%s",
             c.compute ? "cs" : "ps", static_cast<unsigned long long>(c.shader), c.hits, c.pass.nout, o.w, o.h, o.fmt,
             ins, cbs[0] ? cbs : " none");
    }
}

// ---- Q5 step 2 (taa_find=1): the jitter in the constants of the passes found (jitter_find.h) ----
// Once a window has found a TAA-like pass (seen in 2+ frames, its output's size and format those of its
// history), its constant buffers are copied at its first draw or dispatch of each frame into a staging
// ring, read back at Present without waiting, kJitFrames frames in a row, then searched and logged.
constexpr int kJitShaders = 4, kJitSlots = 14, kJitRing = 6, kJitFrames = 128;
constexpr SIZE_T kJitMemory = 16u << 20;  // all series together at most
constexpr uint64_t kJitTimeout = 1200;  // frames before the capture ends with what it has
struct JitCapture {
    uint64_t shader;
    bool compute;
    uint32_t w, h;
    uint32_t bytes[kJitSlots];  // each buffer's size as found, 0 = not captured
    ID3D11Buffer* staging[kJitRing][kJitSlots];
    uint64_t ring_frame[kJitRing];  // g_frame + 1 of the copy, 0 = free
    unsigned copied[kJitRing];      // the slots copied into each entry (bits); a frame counts only with all
    float* series[kJitSlots];       // kJitFrames x bytes / 4
    uint64_t frames[kJitFrames];
    int n;
    uint64_t last_copy;
};
struct JitState {
    int state;  // 0 waiting for a pass, 1 capturing, 2 done
    int nc;
    uint64_t start;
    JitCapture c[kJitShaders];
} g_jit = {};

void jit_release() {
    for (int k = 0; k < g_jit.nc; ++k) {
        JitCapture& c = g_jit.c[k];
        for (auto& ring : c.staging)
            for (ID3D11Buffer*& b : ring) release(b);
        for (float*& s : c.series)
            if (s) HeapFree(GetProcessHeap(), 0, s), s = nullptr;
    }
    g_jit.nc = 0;
}

// After a window: the passes to capture, when there are any and none were captured yet; the passes
// seen most often first (a temporal pass before the main TAA must not take its place).
void jit_arm() {
    if (g_jit.state != 0) return;
    bool taken[TaaFinder::kCandidates] = {};
    SIZE_T memory = 0;
    while (g_jit.nc < kJitShaders) {
        int best = -1;
        for (int i = 0; i < g_find.count(); ++i) {
            const FindCandidate& f = g_find.candidate(i);
            const FindTex* hist = nullptr;
            for (int j = 0; j < f.pass.nin; ++j)
                if (f.pass.in_slot[j] == f.history_slot) hist = &f.pass.in[j];
            const FindTex& o = f.pass.out[0];
            if (taken[i] || f.hits < 2 || !hist || hist->fmt != o.fmt || hist->w != o.w || hist->h != o.h) continue;
            if (best < 0 || f.hits > g_find.candidate(best).hits) best = i;
        }
        if (best < 0) break;
        taken[best] = true;
        const FindCandidate& f = g_find.candidate(best);
        JitCapture& c = g_jit.c[g_jit.nc++];
        c = {};
        c.shader = f.shader, c.compute = f.compute, c.w = f.pass.out[0].w, c.h = f.pass.out[0].h;
        for (int s = 0; s < kJitSlots; ++s) {
            const SIZE_T b = f.pass.cb_bytes[s];
            if (!b || b > 65536 || memory + b * kJitFrames > kJitMemory) continue;
            c.series[s] = static_cast<float*>(HeapAlloc(GetProcessHeap(), 0, b * kJitFrames));
            if (c.series[s]) c.bytes[s] = static_cast<uint32_t>(b), memory += b * kJitFrames;
        }
    }
    if (!g_jit.nc) return;
    g_jit.state = 1;
    g_jit.start = g_frame;
    logf("taa jitter: capturing the constants of %d pass(es) for %d frames", g_jit.nc, kJitFrames);
}

// At a draw or dispatch while capturing: this frame's constants of a pass being captured.
void jit_on_pass(ID3D11DeviceContext* ctx, uint64_t shader, bool compute) {
    JitCapture* c = nullptr;
    for (int k = 0; k < g_jit.nc; ++k)
        if (g_jit.c[k].shader == shader && g_jit.c[k].compute == compute) c = &g_jit.c[k];
    if (!c || c->last_copy == g_frame + 1 || c->n >= kJitFrames) return;
    int r = 0;
    while (r < kJitRing && c->ring_frame[r]) ++r;
    if (r == kJitRing) return;  // readbacks behind: this frame is skipped
    ID3D11Buffer* cb[kJitSlots] = {};
    if (compute) ctx->CSGetConstantBuffers(0, kJitSlots, cb);
    else ctx->PSGetConstantBuffers(0, kJitSlots, cb);
    unsigned mask = 0;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    for (int s = 0; s < kJitSlots; ++s) {
        D3D11_BUFFER_DESC bd = {};
        if (cb[s]) cb[s]->GetDesc(&bd);
        if (!c->bytes[s] || !cb[s] || bd.ByteWidth != c->bytes[s]) continue;
        if (!c->staging[r][s] && dev) {
            D3D11_BUFFER_DESC sd = {};
            sd.ByteWidth = bd.ByteWidth;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateBuffer(&sd, nullptr, &c->staging[r][s]))) c->staging[r][s] = nullptr;
        }
        if (c->staging[r][s]) {
            ctx->CopyResource(c->staging[r][s], cb[s]);
            mask |= 1u << s;
        }
    }
    release(dev);
    find_release(cb, kJitSlots);
    c->ring_frame[r] = g_frame + 1;
    c->copied[r] = mask;
    c->last_copy = g_frame + 1;
}

// One capture's buffers searched, the hits logged.
void jit_report(const JitCapture& c) {
    logf("taa jitter: %s %016llx (%ux%u): %d frames read", c.compute ? "cs" : "ps",
         static_cast<unsigned long long>(c.shader), c.w, c.h, c.n);
    static const char* const kUnit[] = {"pixels", "UV", "clip space"};
    int total = 0;
    for (int s = 0; s < kJitSlots; ++s) {
        if (!c.series[s]) continue;
        JitterHit hits[8];
        const int n = find_jitter(c.series[s], c.frames, c.n, static_cast<int>(c.bytes[s] / 4), static_cast<float>(c.w),
                                  static_cast<float>(c.h), hits, 8);
        for (int i = 0; i < n; ++i, ++total) {
            const JitterHit& h = hits[i];
            // Step 4: the pass's first pair that is not a last-frame copy (periodic ones come first; any
            // of several copies of the same sequence gives this frame's jitter).
            AnyJitter* a = nullptr;
            for (int k = 0; k < g_any.njit; ++k)
                if (g_any.jits[k].shader == c.shader && g_any.jits[k].compute == c.compute) a = &g_any.jits[k];
            if (!a && h.lags < 0 && g_any.njit < 4) {
                g_any.jits[g_any.njit++] = {c.shader, c.compute, s, h.index, c.bytes[s], h.unit, h.ambiguous};
            }
            char lag[48] = "";
            if (h.lags >= 0) snprintf(lag, sizeof lag, ", the last frame's copy of float %d", h.lags);
            logf("taa jitter:   b%d floats %d-%d (row %d %c%c): %s%s, up to %.2f px, period %d%s", s, h.index, h.index + 1,
                 h.index / 4, "xyzw"[h.index % 4], "xyzw"[(h.index + 1) % 4], kUnit[h.unit],
                 h.ambiguous ? " (or another unit: UV and clip space differ by 2)" : "", h.max_px, h.period, lag);
        }
    }
    if (!total) logf("taa jitter:   no jitter found in its constants");
}

// A dispatch while capturing: its compute shader.
void jit_dispatch(ID3D11DeviceContext* ctx) {
    ID3D11ComputeShader* cs = nullptr;
    ctx->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t h = ps_hash(reinterpret_cast<uintptr_t>(cs));
    jit_on_pass(ctx, h ? h : reinterpret_cast<uintptr_t>(cs), true);
    if (cs) cs->Release();
}

// At Present while capturing: the copies ready, in order; at the end the search.
void jit_present(ID3D11DeviceContext* ctx) {
    if (g_jit.state != 1) return;
    bool full = true;
    for (int k = 0; k < g_jit.nc; ++k) {
        JitCapture& c = g_jit.c[k];
        for (;;) {
            int r = -1;
            for (int i = 0; i < kJitRing; ++i)
                if (c.ring_frame[i] && (r < 0 || c.ring_frame[i] < c.ring_frame[r])) r = i;
            if (r < 0) break;
            unsigned want = 0;
            for (int s = 0; s < kJitSlots; ++s)
                if (c.series[s]) want |= 1u << s;
            if (c.copied[r] != want) {  // a buffer missing that frame: a gap, not stale or unset values
                c.ring_frame[r] = 0;
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE m[kJitSlots] = {};
            bool ready = true;
            int s = 0;
            for (; s < kJitSlots && ready; ++s)
                if (want & (1u << s)) ready = ctx->Map(c.staging[r][s], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[s]) == S_OK;
            if (!ready) --s;  // the one that failed is not mapped
            for (int i = 0; i < s; ++i) {
                if (!(want & (1u << i))) continue;
                if (ready && c.n < kJitFrames && c.series[i])
                    memcpy(c.series[i] + static_cast<size_t>(c.n) * (c.bytes[i] / 4), m[i].pData, c.bytes[i]);
                ctx->Unmap(c.staging[r][i], 0);
            }
            if (!ready) break;
            if (c.n < kJitFrames) c.frames[c.n++] = c.ring_frame[r] - 1;
            c.ring_frame[r] = 0;
        }
        full = full && c.n >= kJitFrames;
    }
    if (!full && g_frame - g_jit.start < kJitTimeout) return;
    for (int k = 0; k < g_jit.nc; ++k) jit_report(g_jit.c[k]);
    jit_release();
    g_jit.state = 2;
}

// ---- Q5 step 3 (taa_find=1): the velocity texture's encoding, from the images (motion_find.h) ----
// Once a window has found a TAA-like pass (the same rule as the jitter's; only the one seen most), at its
// first draw or dispatch of each frame, before it runs, a compute pass compares its colour input with its
// history warped by each candidate encoding of its velocity input; the sums go to a staging ring, read
// back at Present without waiting, until kMvMoving frames with motion or kMvTimeout frames, then logged.
constexpr int kMvRing = 4, kMvMoving = 120;
constexpr uint64_t kMvTimeout = 3600;
struct MvState {
    int state;  // 0 waiting for a pass, 1 probing, 2 done
    uint64_t shader;
    bool compute;
    int history_slot;
    uint64_t start, last;  // the frame armed; g_frame + 1 of the last pass seen
    ID3D11ComputeShader* cs;
    ID3D11SamplerState* linear;
    ID3D11Buffer* params;
    ID3D11Buffer* sums;
    ID3D11UnorderedAccessView* sums_uav;
    ID3D11Buffer* staging[kMvRing];
    uint64_t ring_frame[kMvRing];  // g_frame + 1 of the copy, 0 = free
    // The inputs as last seen, for the report.
    bool probed, moved_logged;
    int colour_slot, velocity_slot;
    uint32_t colour_fmt, velocity_fmt, w, h, vel_w, vel_h;
    float bias;
    MotionVote vote;
} g_mv = {};

void mv_release() {
    release(g_mv.cs);
    release(g_mv.linear);
    release(g_mv.params);
    release(g_mv.sums_uav);
    release(g_mv.sums);
    for (int r = 0; r < kMvRing; ++r) release(g_mv.staging[r]), g_mv.ring_frame[r] = 0;
}

// After a window: the pass to probe and the probe's pipeline, once.
void mv_arm() {
    if (g_mv.state != 0 || !g_imm) return;
    int best = -1;
    for (int i = 0; i < g_find.count(); ++i) {
        const FindCandidate& f = g_find.candidate(i);
        const FindTex* hist = nullptr;
        for (int j = 0; j < f.pass.nin; ++j)
            if (f.pass.in_slot[j] == f.history_slot) hist = &f.pass.in[j];
        const FindTex& o = f.pass.out[0];
        if (f.hits < 2 || !hist || hist->fmt != o.fmt || hist->w != o.w || hist->h != o.h) continue;
        if (best < 0 || f.hits > g_find.candidate(best).hits) best = i;
    }
    if (best < 0) return;
    const FindCandidate& f = g_find.candidate(best);
    const int state = g_mv.state;
    g_mv = {};
    g_mv.state = state;
    g_mv.shader = f.shader, g_mv.compute = f.compute, g_mv.history_slot = f.history_slot;
    ID3D11Device* dev = nullptr;
    g_imm->GetDevice(&dev);
    const pD3DCompile compile = system_compiler();
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC pd = {};
    pd.ByteWidth = 32;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (kMotionCandidates + 1) * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kMotionCandidates + 1;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_BUFFER_DESC rd = {};
    rd.ByteWidth = bd.ByteWidth;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bool ok = dev && compile &&
              (g_mv.cs = compile_cs(dev, compile, kMotionFindCs, sizeof kMotionFindCs - 1, "tessera_motion_find")) &&
              SUCCEEDED(dev->CreateSamplerState(&sd, &g_mv.linear)) &&
              SUCCEEDED(dev->CreateBuffer(&pd, nullptr, &g_mv.params)) &&
              SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_mv.sums)) &&
              SUCCEEDED(dev->CreateUnorderedAccessView(g_mv.sums, &ud, &g_mv.sums_uav));
    for (int r = 0; r < kMvRing && ok; ++r) ok = SUCCEEDED(dev->CreateBuffer(&rd, nullptr, &g_mv.staging[r]));
    release(dev);
    if (!ok) {
        mv_release();
        g_mv.state = 2;
        logf("taa motion: probe not set up (no compiler, shader or buffers); velocity not probed");
        return;
    }
    g_mv.state = 1;
    g_mv.start = g_frame;
    logf("taa motion: probing %s %016llx's velocity for up to %llu frames", g_mv.compute ? "cs" : "ps",
         static_cast<unsigned long long>(g_mv.shader), static_cast<unsigned long long>(kMvTimeout));
}

// A view's 2D texture: its view format and size; false for anything else.
bool mv_view(ID3D11ShaderResourceView* v, uint32_t* fmt, uint32_t* w, uint32_t* h) {
    if (!v) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;
    v->GetDesc(&vd);
    D3D11_TEXTURE2D_DESC d;
    ID3D11Resource* r = nullptr;
    const bool ok = vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && tex_desc(v, &d, &r);
    if (r) r->Release();
    if (ok) *fmt = static_cast<uint32_t>(vd.Format), *w = d.Width, *h = d.Height;
    return ok;
}

bool mv_two_channel(uint32_t f) {
    switch (f) {
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
            return true;
        default:
            return false;
    }
}

bool mv_colour(uint32_t f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
            return true;
        default:
            return false;
    }
}

// At the probed pass's first draw or dispatch of a frame, before it runs: its inputs found, the probe
// run on them and its sums copied for the readback. The compute stage is put back as the game had it.
void mv_on_pass(ID3D11DeviceContext* ctx, uint64_t shader, bool compute) {
    if (shader != g_mv.shader || compute != g_mv.compute || g_mv.last == g_frame + 1) return;
    g_mv.last = g_frame + 1;
    int r = 0;
    while (r < kMvRing && g_mv.ring_frame[r]) ++r;
    if (r == kMvRing) return;  // readbacks behind: this frame is skipped
    ID3D11ShaderResourceView* srv[16] = {};
    if (compute) ctx->CSGetShaderResources(0, 16, srv);
    else ctx->PSGetShaderResources(0, 16, srv);
    uint32_t fmt[16] = {}, w[16] = {}, h[16] = {};
    bool tex[16] = {};
    for (int i = 0; i < 16; ++i) tex[i] = mv_view(srv[i], &fmt[i], &w[i], &h[i]);
    const int hs = g_mv.history_slot;
    int vs = -1, cs = -1;
    if (hs >= 0 && hs < 16 && tex[hs]) {
        for (int i = 0; i < 16 && vs < 0; ++i)
            if (i != hs && tex[i] && mv_two_channel(fmt[i])) vs = i;
        for (int i = 0; i < 16 && cs < 0; ++i)
            if (i != hs && i != vs && tex[i] && w[i] == w[hs] && h[i] == h[hs] && mv_colour(fmt[i])) cs = i;
        if (vs < 0 || cs < 0) {
            char seen[320] = {};
            int k = 0;
            for (int i = 0; i < 16 && k < 300; ++i)
                if (tex[i]) k += snprintf(seen + k, sizeof seen - k, " t%d f%u %ux%u", i, fmt[i], w[i], h[i]);
            logf("taa motion: %s %016llx: no %s among its inputs: the game would keep its TAA (inputs%s)",
                 compute ? "cs" : "ps", static_cast<unsigned long long>(shader),
                 vs < 0 ? "velocity texture" : "colour texture of the history's size", seen[0] ? seen : " none");
            find_release(srv, 16);
            mv_release();
            g_mv.state = 2;
            return;
        }
        if (g_mv.probed && (cs != g_mv.colour_slot || vs != g_mv.velocity_slot) && !g_mv.moved_logged) {
            g_mv.moved_logged = true;
            logf("taa motion: inputs moved: colour t%d, velocity t%d (were t%d, t%d)", cs, vs, g_mv.colour_slot,
                 g_mv.velocity_slot);
        }
        g_mv.probed = true;
        g_mv.colour_slot = cs, g_mv.velocity_slot = vs;
        g_mv.colour_fmt = fmt[cs], g_mv.velocity_fmt = fmt[vs];
        g_mv.w = w[hs], g_mv.h = h[hs], g_mv.vel_w = w[vs], g_mv.vel_h = h[vs];
        // 8-bit UNORM: engines centre on 127/255 or 128/255, about 0.002 off 0.5 (pixels at 2x UV); a probe only.
        g_mv.bias = fmt[vs] == DXGI_FORMAT_R16G16_UNORM || fmt[vs] == DXGI_FORMAT_R8G8_UNORM ? 0.5f : 0.0f;
        // Tessera's own dispatch and copy below are not the game's (the hooks skip them).
        const bool was = g_in_layer;
        g_in_layer = true;
        CsState s;
        cs_save(ctx, s);
        const float fw = static_cast<float>(g_mv.w), fh = static_cast<float>(g_mv.h);
        const float p[8] = {fw, fh, 1 / fw, 1 / fh, static_cast<float>(g_mv.vel_w), static_cast<float>(g_mv.vel_h),
                            g_mv.bias, 4};
        ctx->UpdateSubresource(g_mv.params, 0, nullptr, p, 0, 0);
        ID3D11ShaderResourceView* in[3] = {srv[cs], srv[hs], srv[vs]};
        ID3D11UnorderedAccessView* uav[2] = {g_mv.sums_uav, nullptr};
        ctx->CSSetShader(g_mv.cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 3, in);
        ctx->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
        ctx->CSSetSamplers(0, 1, &g_mv.linear);
        ctx->CSSetConstantBuffers(0, 1, &g_mv.params);
        const UINT zero[4] = {};
        ctx->ClearUnorderedAccessViewUint(g_mv.sums_uav, zero);
        ctx->Dispatch((g_mv.w + 31) / 32, (g_mv.h + 31) / 32, 1);
        ctx->CopyResource(g_mv.staging[r], g_mv.sums);
        cs_restore(ctx, s);
        g_in_layer = was;
        g_mv.ring_frame[r] = g_frame + 1;
    }
    find_release(srv, 16);
}

// A dispatch while probing: its compute shader.
void mv_dispatch(ID3D11DeviceContext* ctx) {
    ID3D11ComputeShader* cs = nullptr;
    ctx->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t h = ps_hash(reinterpret_cast<uintptr_t>(cs));
    mv_on_pass(ctx, h ? h : reinterpret_cast<uintptr_t>(cs), true);
    if (cs) cs->Release();
}

void mv_report() {
    const MotionVote& v = g_mv.vote;
    const char* kind = g_mv.compute ? "cs" : "ps";
    if (!g_mv.probed) {
        logf("taa motion: %s %016llx: not run again in %llu frames; nothing measured", kind,
             static_cast<unsigned long long>(g_mv.shader), static_cast<unsigned long long>(g_frame - g_mv.start));
        return;
    }
    logf("taa motion: %s %016llx (%ux%u): colour t%d f%u, history t%d, velocity t%d f%u %ux%u (bias %s): %d of %d frames with motion",
         kind, static_cast<unsigned long long>(g_mv.shader), g_mv.w, g_mv.h, g_mv.colour_slot, g_mv.colour_fmt,
         g_mv.history_slot, g_mv.velocity_slot, g_mv.velocity_fmt, g_mv.vel_w, g_mv.vel_h, g_mv.bias ? "0.5" : "0",
         v.moving, v.seen);
    if (!v.moving) {
        logf("taa motion:   no frame with motion seen (move a character or object; Unreal 4 writes no velocity for the camera alone)");
        return;
    }
    int order[kMotionCandidates - 1];
    v.ranked(order);
    char name[32], other[32];
    for (int i = 0; i < 4; ++i)
        logf("taa motion:   %s: error %.2f of no motion's, best in %d frames", motion_name(order[i], name, sizeof name),
             v.mean(order[i]), v.wins[order[i]]);
    if (v.clear()) {
        logf("taa motion:   encoding: %s", motion_name(order[0], name, sizeof name));
        // Step 4: the encoding and the inputs it was found with.
        const int k = order[0] - 1, scale = k / 4;
        const float f[4] = {1.0f, 0.5f, 1.0f, 2.0f};
        g_any.motion_clear = true;
        g_any.encoding = order[0];
        g_any.shader = g_mv.shader, g_any.compute = g_mv.compute;
        g_any.colour_slot = g_mv.colour_slot, g_any.history_slot = g_mv.history_slot;
        g_any.velocity_slot = g_mv.velocity_slot;
        g_any.colour_fmt = g_mv.colour_fmt, g_any.velocity_fmt = g_mv.velocity_fmt;
        g_any.w = g_mv.w, g_any.h = g_mv.h, g_any.vel_w = g_mv.vel_w, g_any.vel_h = g_mv.vel_h;
        g_any.mul[0] = (scale ? f[scale] * static_cast<float>(g_mv.w) : 1.0f) * ((k & 1) ? -1.0f : 1.0f);
        g_any.mul[1] = (scale ? f[scale] * static_cast<float>(g_mv.h) : 1.0f) * ((k & 2) ? -1.0f : 1.0f);
        g_any.bias = g_mv.bias;
    } else
        logf("taa motion:   no clear encoding (moving frames %d; best %s vs %s)", v.moving,
             motion_name(order[0], name, sizeof name), motion_name(order[1], other, sizeof other));
}

// At Present while probing: the sums ready, in frame order; at the end the report.
void mv_present(ID3D11DeviceContext* ctx) {
    if (g_mv.state != 1) return;
    for (;;) {
        int r = -1;
        for (int i = 0; i < kMvRing; ++i)
            if (g_mv.ring_frame[i] && (r < 0 || g_mv.ring_frame[i] < g_mv.ring_frame[r])) r = i;
        if (r < 0) break;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (ctx->Map(g_mv.staging[r], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) break;
        uint32_t sums[kMotionCandidates + 1];
        memcpy(sums, m.pData, sizeof sums);
        ctx->Unmap(g_mv.staging[r], 0);
        g_mv.ring_frame[r] = 0;
        g_mv.vote.add(sums);
    }
    if (g_mv.vote.moving < kMvMoving && g_frame - g_mv.start < kMvTimeout) return;
    mv_report();
    mv_release();
    g_mv.state = 2;
}

// GPU time of the upscaling path's own work: timestamps around it, read back
// a few frames later without waiting (a result not ready by then is dropped),
// averaged in the 600-frame log line. Measures what the replacement costs.
enum GpuMark { kMarkUp, kMarkUpDone, kMarkDown, kMarkTone, kMarkToneDone, kMarks };
struct GpuTimes {
    static constexpr int kFrames = 4;
    bool tried, ok;
    ID3D11Query* disjoint[kFrames];
    ID3D11Query* ts[kFrames][kMarks];
    bool open[kFrames], pending[kFrames];
    unsigned marked[kFrames];  // marks written in that frame (bits)
    double ms[3];              // upscale (motion vectors + upscaler), scale-down copy, full-size tone mapping
    int n[3], dropped;
};
GpuTimes g_gt;

void gpu_mark(ID3D11DeviceContext* ctx, int mark) {
    if (!g_gt.tried) {
        g_gt.tried = true;
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        D3D11_QUERY_DESC dj = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts = {D3D11_QUERY_TIMESTAMP, 0};
        bool ok = dev != nullptr;
        for (int f = 0; ok && f < GpuTimes::kFrames; ++f) {
            ok = SUCCEEDED(dev->CreateQuery(&dj, &g_gt.disjoint[f]));
            for (int m = 0; ok && m < kMarks; ++m) ok = SUCCEEDED(dev->CreateQuery(&ts, &g_gt.ts[f][m]));
        }
        if (dev) dev->Release();
        g_gt.ok = ok;
    }
    if (!g_gt.ok) return;
    const int f = static_cast<int>(g_frame % GpuTimes::kFrames);
    if (!g_gt.open[f]) {
        ctx->Begin(g_gt.disjoint[f]);
        g_gt.open[f] = true;
        g_gt.marked[f] = 0;
    }
    ctx->End(g_gt.ts[f][mark]);
    g_gt.marked[f] |= 1u << mark;
}

// At Present: closes this frame's interval and reads the oldest one, if the GPU is done with it.
void gpu_frame_end(ID3D11DeviceContext* ctx) {
    if (!g_gt.ok) return;
    const int f = static_cast<int>(g_frame % GpuTimes::kFrames);
    if (g_gt.open[f]) {
        ctx->End(g_gt.disjoint[f]);
        g_gt.open[f] = false;
        g_gt.pending[f] = true;
    }
    const int r = static_cast<int>((g_frame + 1) % GpuTimes::kFrames);  // reused next frame
    if (!g_gt.pending[r]) return;
    g_gt.pending[r] = false;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    if (ctx->GetData(g_gt.disjoint[r], &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || dj.Disjoint ||
        !dj.Frequency) {
        ++g_gt.dropped;
        return;
    }
    uint64_t t[kMarks] = {};
    for (int m = 0; m < kMarks; ++m)
        if ((g_gt.marked[r] & (1u << m)) &&
            ctx->GetData(g_gt.ts[r][m], &t[m], sizeof t[m], D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
            ++g_gt.dropped;
            return;
        }
    auto add = [&](int i, int a, int b) {
        if ((g_gt.marked[r] & (1u << a)) && (g_gt.marked[r] & (1u << b)) && t[b] >= t[a]) {
            g_gt.ms[i] += static_cast<double>(t[b] - t[a]) * 1000.0 / static_cast<double>(dj.Frequency);
            ++g_gt.n[i];
        }
    };
    add(0, kMarkUp, kMarkUpDone);
    add(1, kMarkUpDone, kMarkDown);
    add(2, kMarkTone, kMarkToneDone);
}

void gpu_release() {
    for (int f = 0; f < GpuTimes::kFrames; ++f) {
        release(g_gt.disjoint[f]);
        for (ID3D11Query*& q : g_gt.ts[f]) release(q);
    }
    g_gt = {};
}

// The upscaler's image (src, w x h) sharpened into g_up.sharp; null when sharpening is off or its
// texture cannot be made (then the image is used as it is). The caller has saved the compute stage.
ID3D11ShaderResourceView* sharpen(ID3D11DeviceContext* ctx, ID3D11Device* dev, ID3D11ShaderResourceView* src,
                                  UINT w, UINT h, UINT tex_w, UINT tex_h) {
    if (!g_up.rcas_cs || !src || config().upscaler_sharpness <= 0) return nullptr;
    if (!g_up.sharp || g_up.sharp_w != tex_w || g_up.sharp_h != tex_h) {
        release(g_up.sharp_uav);
        release(g_up.sharp_srv);
        release(g_up.sharp);
        g_up.sharp_w = tex_w, g_up.sharp_h = tex_h;
        if (!make_tex(dev, tex_w, tex_h, DXGI_FORMAT_R16G16B16A16_FLOAT,
                      D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, &g_up.sharp, &g_up.sharp_uav,
                      &g_up.sharp_srv, nullptr)) {
            logf("upscaler: %ux%u sharpening texture not made; no sharpening", tex_w, tex_h);
            release(g_up.sharp_uav);
            release(g_up.sharp_srv);
            release(g_up.sharp);
            release(g_up.rcas_cs);
            return nullptr;
        }
    }
    const float amount = rcas_amount(config().upscaler_sharpness);
    const float p[4] = {amount, static_cast<float>(w), static_cast<float>(h), 0};
    ctx->UpdateSubresource(g_up.rcas_params, 0, nullptr, p, 0, 0);
    ID3D11UnorderedAccessView* no_uav = nullptr;
    ID3D11ShaderResourceView* no_srv = nullptr;
    ctx->CSSetShader(g_up.rcas_cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &src);
    ctx->CSSetConstantBuffers(0, 1, &g_up.rcas_params);
    ctx->CSSetUnorderedAccessViews(0, 1, &g_up.sharp_uav, nullptr);
    ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
    ctx->CSSetShaderResources(0, 1, &no_srv);
    return g_up.sharp_srv;
}

// A camera cut this frame, where the layout has its row (Unreal 4.18).
bool camera_cut(const ViewWrite* vb) {
    const int i = g_layout.cut - g_layout.clip_to_prev;
    return g_layout.cut >= 0 && i < g_view_rows && vb->rows[i][1] != 0.0f;
}

void layout_search_release() {
    for (ID3D11Buffer*& b : g_ls.staging) release(b);
    if (g_ls.cur) HeapFree(GetProcessHeap(), 0, g_ls.cur);
    if (g_ls.prev) HeapFree(GetProcessHeap(), 0, g_ls.prev);
    const bool gave_up = g_ls.gave_up;
    g_ls = {};
    g_ls.gave_up = gave_up;
}

// At a TAA pass: true once the view buffer's rows are known. Until then the first pass of each frame
// copies the buffer for the search and the game's TAA draws; nothing waits for the GPU.
bool layout_ready(ID3D11DeviceContext* ctx, ID3D11Buffer* view, UINT tw, UINT th) {
    if (g_layout_found) return true;
    if (g_ls.gave_up || ctx != g_imm) return false;
    if (!g_ls.bytes) {
        D3D11_BUFFER_DESC vd;
        view->GetDesc(&vd);
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = vd.ByteWidth;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bool ok = dev && vd.ByteWidth >= 16 * 16;
        for (ID3D11Buffer*& b : g_ls.staging) ok = ok && SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &b));
        release(dev);
        g_ls.cur = ok ? static_cast<float(*)[4]>(HeapAlloc(GetProcessHeap(), 0, vd.ByteWidth)) : nullptr;
        g_ls.prev = ok ? static_cast<float(*)[4]>(HeapAlloc(GetProcessHeap(), 0, vd.ByteWidth)) : nullptr;
        if (!g_ls.cur || !g_ls.prev) {
            layout_search_release();
            g_ls.gave_up = true;
            logf("upscaler: no buffers to find the view buffer's rows; the game's TAA stays");
            return false;
        }
        g_ls.bytes = vd.ByteWidth;
    }
    // Readbacks in the order they were copied, while the GPU has them ready.
    for (int k = 0; k < kLayoutSlots; ++k) {
        int oldest = -1;
        for (int i = 0; i < kLayoutSlots; ++i)
            if (g_ls.frame[i] && (oldest < 0 || g_ls.frame[i] < g_ls.frame[oldest])) oldest = i;
        if (oldest < 0) break;
        D3D11_MAPPED_SUBRESOURCE m;
        g_ls.last_map = ctx->Map(g_ls.staging[oldest], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (g_ls.last_map != S_OK) {
            ++g_ls.busy;
            break;
        }
        memcpy(g_ls.cur, m.pData, g_ls.bytes);
        ctx->Unmap(g_ls.staging[oldest], 0);
        const uint64_t f = g_ls.frame[oldest];
        const UINT ftw = g_ls.tw[oldest], fth = g_ls.th[oldest];
        g_ls.frame[oldest] = 0;
        ++g_ls.reads;
        ViewLayout l;
        const bool pair = g_ls.prev_frame && g_ls.prev_frame + 1 == f && g_ls.prev_tw == ftw && g_ls.prev_th == fth;
        g_ls.pairs += pair;
        if (pair && !g_ls.rows_logged && g_ls.bytes >= 124 * 16) {
            // Once: the 4.18 rows as read, to see why they do not fit (diagnostics).
            g_ls.rows_logged = true;
            for (int r = 117; r <= 123; ++r)
                logf("upscaler: view row %d: %g %g %g %g (target %ux%u)", r, g_ls.cur[r][0], g_ls.cur[r][1], g_ls.cur[r][2],
                     g_ls.cur[r][3], ftw, fth);
        }
        if (g_ls.prev_frame && g_ls.prev_frame + 1 == f && g_ls.prev_tw == ftw && g_ls.prev_th == fth &&
            find_view_layout(g_ls.cur, g_ls.prev, static_cast<int>(g_ls.bytes / 16), ftw, fth, &l)) {
            g_layout = l;
            g_layout_found = true;
            logf("upscaler: view buffer rows found after %d frames: ClipToPrevClip %d, jitter %d, view rect %d, "
                 "size %d, camera cut %d%s", g_ls.reads, l.clip_to_prev, l.jitter, l.rect_min, l.view_size, l.cut,
                 l.cut < 0 ? " (not known: no history reset at cuts)" : "");
            layout_search_release();
            return false;  // the view buffer's rows are copied at Unmap from the next frame
        }
        float(*t)[4] = g_ls.prev;
        g_ls.prev = g_ls.cur, g_ls.cur = t;
        g_ls.prev_frame = f, g_ls.prev_tw = ftw, g_ls.prev_th = fth;
    }
    if (g_ls.reads >= kLayoutReads) {
        logf("upscaler: the view buffer's rows were not found in %d frames (an Unreal version not known); the "
             "game's TAA stays", g_ls.reads);
        layout_search_release();
        g_ls.gave_up = true;
        return false;
    }
    // This frame's buffer, once per frame, into a free slot (a full ring skips the frame).
    bool copied = false;
    for (uint64_t f : g_ls.frame) copied = copied || f == g_frame + 1;
    if (!copied && !g_ls.frame[g_ls.next]) {
        ctx->CopyResource(g_ls.staging[g_ls.next], view);
        ++g_ls.copies;
        g_ls.frame[g_ls.next] = g_frame + 1;
        g_ls.tw[g_ls.next] = tw, g_ls.th[g_ls.next] = th;
        g_ls.next = (g_ls.next + 1) % kLayoutSlots;
    }
    return false;
}

constexpr const char* kWhyRows = "view rows";  // left to the game while the rows are searched for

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
    const bool layout_ok = shape_ok && layout_ready(ctx, view, td.Width, td.Height);
    ok = ok && layout_ok;
    if (ok && !g_view_bytes) {
        D3D11_BUFFER_DESC bd;
        view->GetDesc(&bd);
        const int n = static_cast<int>(bd.ByteWidth / 16);
        if (n >= g_layout.view_size + 2) {  // the rows copied must lie inside it
            g_view_rows = n - g_layout.clip_to_prev < kRows ? n - g_layout.clip_to_prev : kRows;
            g_view_bytes = bd.ByteWidth;
        }
    }
    const ViewWrite* vb = ok ? view_of(view) : nullptr;
    if (ok && !vb) ++g_up.no_jitter;
    ok = ok && vb;
    const char* why = !ok ? (!shape_ok ? "inputs" : !layout_ok ? kWhyRows : "jitter") : nullptr;
    ID3D11Device* dev = nullptr;
    if (ok) ctx->GetDevice(&dev);
    ok = ok && dev && upscale_pipeline(dev) && upscale_targets(dev, td.Width, td.Height, td.Format);
    if (!ok && !why) why = "pipeline";
    const float* vs = vb ? vb->rows[g_layout.view_size - g_layout.clip_to_prev] : nullptr;
    const UINT rw = vs ? static_cast<UINT>(vs[0]) : 0, rh = vs ? static_cast<UINT>(vs[1]) : 0;
    // Render size below the swap chain's: DLSS writes the output size, the post chain follows (upscale_tone).
    const bool up = ok && g_up.up_ok && rw && rh && g_out_w > rw && g_out_h > rh && rw <= td.Width &&
                    rh <= td.Height && td.Width <= g_out_w && td.Height <= g_out_h && upscale_up_targets(dev, td.Width, td.Height, g_out_w, g_out_h);
    const UINT ow = up ? g_out_w : rw, oh = up ? g_out_h : rh;
    // Upscaling: the feature is made once for the largest render size (the targets' size), the render
    // size of each frame passed as a sub-rectangle, so dynamic resolution does not remake it.
    ok = ok && rw && rh && rw <= td.Width && rh <= td.Height &&
         (g_path == kPathVk    ? upvk::prepare(ctx, up ? td.Width : rw, up ? td.Height : rh, ow, oh)
          : g_path == kPathNgx ? ngx::prepare(ctx, up ? td.Width : rw, up ? td.Height : rh, ow, oh)
                                 : up12::prepare(ctx, up ? td.Width : rw, up ? td.Height : rh, ow, oh));
    if (!ok && !why) why = rw && rh && rw <= td.Width && rh <= td.Height ? "feature" : "view size";
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (ok) ok = SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)));
    if (ok) {
        // The compute stage is all the work uses (DLSS runs as CUDA kernels): saved and put back.
        CsState cs;
        cs_save(ctx, cs);
        ID3D11ShaderResourceView* in[2] = {srv[1], srv[4]};
        gpu_mark(ctx, kMarkUp);
        ctx->CSSetShader(g_up.cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 2, in);
        ctx->CSSetConstantBuffers(1, 1, &view);
        ctx->CSSetUnorderedAccessViews(0, 1, &g_up.motion_uav, nullptr);
        ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ID3D11ShaderResourceView* no_srv[2] = {};
        ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        ctx->CSSetShaderResources(0, 2, no_srv);
        const float* j = vb->rows[g_layout.jitter - g_layout.clip_to_prev];
        ngx::Inputs in_ngx = {color, depth, g_up.motion, up ? static_cast<ID3D11Resource*>(g_up.full) : g_up.out,
                              rw, rh,
                              j[0] * static_cast<float>(rw) * 0.5f, j[1] * static_cast<float>(rh) * -0.5f,
                              // history reset after a frame of the game's own TAA, and at camera cuts
                              g_up.dirty || camera_cut(vb),
                              srv[1]};
        // Once: how the game's jitter covers a pixel (upscalers want it uniform over [-0.5, 0.5]^2;
        // uniform puts 75% of the samples outside the centre half and a mean |offset| of 0.25).
        static int s_jn = 0;
        static float s_jx[64], s_jy[64];
        if (s_jn < 64) {
            s_jx[s_jn] = in_ngx.jitter_x, s_jy[s_jn] = in_ngx.jitter_y;
            if (++s_jn == 64) {
                float mx = 0, my = 0, ax = 0, ay = 0;
                int outer = 0;
                for (int i = 0; i < 64; ++i) {
                    const float x = fabsf(s_jx[i]), y = fabsf(s_jy[i]);
                    mx = x > mx ? x : mx, my = y > my ? y : my, ax += x, ay += y;
                    outer += x > 0.25f || y > 0.25f;
                }
                logf("upscaler: jitter over 64 frames: max |x| %.3f |y| %.3f, mean |x| %.3f |y| %.3f, %d/64 outside the centre half; first 8: (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f)",
                     mx, my, ax / 64, ay / 64, outer, s_jx[0], s_jy[0], s_jx[1], s_jy[1], s_jx[2], s_jy[2], s_jx[3],
                     s_jy[3], s_jx[4], s_jy[4], s_jx[5], s_jy[5], s_jx[6], s_jy[6], s_jx[7], s_jy[7]);
            }
        }
        ok = g_path == kPathVk    ? upvk::evaluate(ctx, in_ngx)
             : g_path == kPathNgx ? ngx::evaluate(ctx, in_ngx)
                                  : up12::evaluate(ctx, in_ngx);
        gpu_mark(ctx, kMarkUpDone);
        if (!ok) why = "evaluate";
        if (ok && camera_cut(vb)) ++g_up.cuts;
        // Sharpening, the same for every upscaler: what the later passes read in place of its image.
        ID3D11ShaderResourceView* sharp = !ok ? nullptr
                                          : up ? sharpen(ctx, dev, g_up.full_srv, ow, oh, g_up.full_w, g_up.full_h)
                                               : sharpen(ctx, dev, g_up.out_srv, rw, rh, td.Width, td.Height);
        g_up.final_srv = up && sharp ? sharp : g_up.full_srv;
        if (ok && up) {
            // The render-size copy the game's later passes read, in its TAA target.
            set_params(ctx, static_cast<float>(rw), static_cast<float>(rh), static_cast<float>(td.Width),
                       static_cast<float>(td.Height), 0, 0);
            ctx->CSSetShader(g_up.down_cs, nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &g_up.final_srv);
            ctx->CSSetSamplers(0, 1, &g_up.linear);
            ctx->CSSetConstantBuffers(0, 1, &g_up.params);
            ctx->CSSetUnorderedAccessViews(0, 1, &g_up.low_uav, nullptr);
            ctx->Dispatch((td.Width + 7) / 8, (td.Height + 7) / 8, 1);
            ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
            ctx->CSSetShaderResources(0, 1, no_srv);
            ctx->CopyResource(target, g_up.low);
            gpu_mark(ctx, kMarkDown);
            g_up.taa_target = target;
            g_up.taa_color = color;
            g_up.up_frame = g_frame + 1;
            g_up.rw = rw, g_up.rh = rh;
        } else if (ok) {
            ctx->CopyResource(target, sharp ? static_cast<ID3D11Resource*>(g_up.sharp) : g_up.out);
        }
        cs_restore(ctx, cs);
        ctx1->Release();
    }
    // A TAA pass with other inputs is another pass: our history stays valid across it.
    if (ok || shape_ok) g_up.dirty = !ok;
    if (why && why != kWhyRows && g_up.why_logged < 20) {  // the frames of the row search not counted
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

// ---- Q5 step 4 (taa_any=1): the probe (any_find.h), then the replacement ----
void any_release() {
    release(g_any.cs);
    release(g_any.linear);
    release(g_any.params);
    release(g_any.sums_uav);
    release(g_any.sums);
    for (int r = 0; r < kAnyRing; ++r) release(g_any.staging[r]), g_any.ring_frame[r] = 0;
    release(g_any.motion_params);
}

// Step 4 does not apply to this game (logged once): the game's TAA stays.
void any_off(const char* why) {
    any_release();
    g_any.state = 3;
    g_any.jit.bytes = 0;  // no more jitter copies at Map/Unmap
    logf("taa any: not replaced: %s; the game's TAA stays", why);
}

// A depth buffer as a shader reads it: a typeless depth resource, read through a single-channel view.
bool any_depth_view(ID3D11ShaderResourceView* v, uint32_t w, uint32_t h) {
    uint32_t f, vw, vh;
    if (!mv_view(v, &f, &vw, &vh) || vw != w || vh != h) return false;
    if (f != DXGI_FORMAT_R24_UNORM_X8_TYPELESS && f != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS && f != DXGI_FORMAT_R32_FLOAT &&
        f != DXGI_FORMAT_R16_UNORM)
        return false;
    D3D11_TEXTURE2D_DESC d;
    ID3D11Resource* r = nullptr;
    const bool ok = tex_desc(v, &d, &r) && (d.Format == DXGI_FORMAT_R24G8_TYPELESS || d.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                            d.Format == DXGI_FORMAT_R32_TYPELESS || d.Format == DXGI_FORMAT_R16_TYPELESS);
    release(r);
    return ok;
}

// The pass's colour, history and velocity as step 3 saw them (slot, format, size), and the depth when known.
bool any_inputs_ok(ID3D11ShaderResourceView* const* srv) {
    uint32_t f, w, h;
    return mv_view(srv[g_any.colour_slot], &f, &w, &h) && f == g_any.colour_fmt && w == g_any.w && h == g_any.h &&
           mv_view(srv[g_any.history_slot], &f, &w, &h) && w == g_any.w && h == g_any.h &&
           mv_view(srv[g_any.velocity_slot], &f, &w, &h) && f == g_any.velocity_fmt && w == g_any.vel_w &&
           h == g_any.vel_h && (g_any.depth_slot < 0 || any_depth_view(srv[g_any.depth_slot], g_any.w, g_any.h));
}

// This frame's jitter in pixels (the raw pair times unit_px); false when the game did not write it this frame.
bool any_jitter(ID3D11DeviceContext* ctx, bool compute, float* x, float* y) {
    ID3D11Buffer* cb = nullptr;
    if (compute) ctx->CSGetConstantBuffers(g_any.jit.slot, 1, &cb);
    else ctx->PSGetConstantBuffers(g_any.jit.slot, 1, &cb);
    float rx = 0, ry = 0;
    if (cb) jw_learn(cb);
    const bool ok = cb && jw_lookup(cb, &rx, &ry) && fabsf(rx) <= 1.0f && fabsf(ry) <= 1.0f;
    release(cb);
    if (ok) *x = rx * g_any.unit_px[0], *y = ry * g_any.unit_px[1];
    return ok;
}

// Every run of the pass: how many in this frame (the replacement needs one).
void any_count() {
    if (g_any.count_frame != g_frame + 1) g_any.count_frame = g_frame + 1, g_any.per_frame = 0;
    if (++g_any.per_frame > g_any.max_per_frame) g_any.max_per_frame = g_any.per_frame;
}

// At Present, once steps 2 and 3 are done: the jitter to use and the probe's pipeline.
void any_arm() {
    if (g_mv.state != 2 || !g_imm) return;
    if (!g_any.motion_clear) return any_off("step 3 found no clear velocity encoding");
    if (g_jit.state != 2) return;
    const AnyJitter* j = nullptr;
    for (int k = 0; k < g_any.njit; ++k)
        if (g_any.jits[k].shader == g_any.shader && g_any.jits[k].compute == g_any.compute) j = &g_any.jits[k];
    if (!j) return any_off("step 2 found no jitter in the pass's constants");
    g_any.jit = *j;
    const float w = static_cast<float>(g_any.w), h = static_cast<float>(g_any.h);
    g_any.unit_px[0] = j->unit == kJitterPixels ? 1.0f : j->unit == kJitterUv ? w : w * 0.5f;
    g_any.unit_px[1] = j->unit == kJitterPixels ? 1.0f : j->unit == kJitterUv ? h : h * 0.5f;
    g_any.depth_slot = -1;
    g_any.vote = {};
    g_any.last = g_any.count_frame = 0;
    g_any.per_frame = g_any.max_per_frame = g_any.no_jitter = g_any.mismatched = 0;
    ID3D11Device* dev = nullptr;
    g_imm->GetDevice(&dev);
    const pD3DCompile compile = system_compiler();
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC pd = {};
    pd.ByteWidth = 48;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = kAnySums * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kAnySums;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_BUFFER_DESC rd = {};
    rd.ByteWidth = bd.ByteWidth;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bool ok = dev && compile &&
              (g_any.cs = compile_cs(dev, compile, kAnyProbeCs, sizeof kAnyProbeCs - 1, "tessera_any_probe")) &&
              SUCCEEDED(dev->CreateSamplerState(&sd, &g_any.linear)) &&
              SUCCEEDED(dev->CreateBuffer(&pd, nullptr, &g_any.params)) &&
              SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_any.sums)) &&
              SUCCEEDED(dev->CreateUnorderedAccessView(g_any.sums, &ud, &g_any.sums_uav));
    for (int r = 0; r < kAnyRing && ok; ++r) ok = SUCCEEDED(dev->CreateBuffer(&rd, nullptr, &g_any.staging[r]));
    release(dev);
    if (!ok) return any_off("probe not set up (no compiler, shader or buffers)");
    g_any.state = 1;
    g_any.start = g_frame;
    static const char* const kUnit[] = {"pixels", "UV", "clip space"};
    char enc[32];
    logf("taa any: probing %s %016llx for up to %llu frames: jitter b%d floats %d-%d (%s%s), velocity %s", g_any.compute ? "cs" : "ps",
         static_cast<unsigned long long>(g_any.shader), static_cast<unsigned long long>(kAnyTimeout), j->slot, j->index,
         j->index + 1, kUnit[j->unit], j->ambiguous ? " or half" : "", motion_name(g_any.encoding, enc, sizeof enc));
}

// At the pass while probing, before it runs: the probe on its inputs, its sums copied for the readback.
void any_probe(ID3D11DeviceContext* ctx, bool compute) {
    any_count();
    if (g_any.last == g_frame + 1) return;
    g_any.last = g_frame + 1;
    int r = 0;
    while (r < kAnyRing && g_any.ring_frame[r]) ++r;
    if (r == kAnyRing) return;  // readbacks behind: this frame is skipped
    ID3D11ShaderResourceView* srv[16] = {};
    if (compute) ctx->CSGetShaderResources(0, 16, srv);
    else ctx->PSGetShaderResources(0, 16, srv);
    if (g_any.depth_slot < 0 && any_inputs_ok(srv)) {
        for (int i = 0; i < 16 && g_any.depth_slot < 0; ++i)
            if (i != g_any.colour_slot && i != g_any.history_slot && i != g_any.velocity_slot &&
                any_depth_view(srv[i], g_any.w, g_any.h))
                g_any.depth_slot = i;
        if (g_any.depth_slot < 0) {
            find_release(srv, 16);
            return any_off("no depth buffer of the colour's size among the pass's inputs");
        }
    }
    float jx = 0, jy = 0;
    if (!any_inputs_ok(srv)) {
        ++g_any.mismatched;
    } else if (!any_jitter(ctx, compute, &jx, &jy)) {
        ++g_any.no_jitter;
    } else {
        const bool was = g_in_layer;
        g_in_layer = true;
        CsState s;
        cs_save(ctx, s);
        const float fw = static_cast<float>(g_any.w), fh = static_cast<float>(g_any.h);
        const float p[12] = {fw, fh, 1 / fw, 1 / fh, static_cast<float>(g_any.vel_w), static_cast<float>(g_any.vel_h),
                             g_any.bias, 4, g_any.mul[0], g_any.mul[1], jx, jy};
        ctx->UpdateSubresource(g_any.params, 0, nullptr, p, 0, 0);
        ID3D11ShaderResourceView* in[4] = {srv[g_any.colour_slot], srv[g_any.history_slot], srv[g_any.velocity_slot],
                                           srv[g_any.depth_slot]};
        ID3D11UnorderedAccessView* uav[2] = {g_any.sums_uav, nullptr};
        ctx->CSSetShader(g_any.cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 4, in);
        ctx->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
        ctx->CSSetSamplers(0, 1, &g_any.linear);
        ctx->CSSetConstantBuffers(0, 1, &g_any.params);
        const UINT zero[4] = {};
        ctx->ClearUnorderedAccessViewUint(g_any.sums_uav, zero);
        ctx->Dispatch((g_any.w + 31) / 32, (g_any.h + 31) / 32, 1);
        ctx->CopyResource(g_any.staging[r], g_any.sums);
        cs_restore(ctx, s);
        g_in_layer = was;
        g_any.ring_frame[r] = g_frame + 1;
        g_any.ring_jit[r][0] = jx, g_any.ring_jit[r][1] = jy;
    }
    find_release(srv, 16);
}

// The probe's frames read: replace the pass, or leave it to the game and say why.
void any_verdict() {
    const AnyVote& v = g_any.vote;
    const bool half = g_any.jit.ambiguous;
    int a = 0, b = 0;
    v.best(half, &a, &b);
    char an[24], bn[24];
    logf("taa any: %d frames read, %d with jitter counted: jitter %s %.3f of no jitter's error, next %s %.3f; depth under 0.5 "
         "at %llu samples, over at %llu; %d frames with motion: velocity 0 at %llu samples (error %.1f), written at %llu "
         "(error %.1f); the pass ran up to %d times a frame; %d frames without this frame's jitter, %d with other inputs",
         v.seen, v.counted, jitter_name(a, an, sizeof an), v.mean(a), jitter_name(b, bn, sizeof bn), v.mean(b),
         static_cast<unsigned long long>(v.near_n), static_cast<unsigned long long>(v.far_n), v.moving,
         static_cast<unsigned long long>(v.zero_n), v.zero_n ? static_cast<double>(v.zero_err) / v.zero_n : 0.0,
         static_cast<unsigned long long>(v.move_n), v.move_n ? static_cast<double>(v.move_err) / v.move_n : 0.0,
         g_any.max_per_frame, g_any.no_jitter, g_any.mismatched);
    const char* why = g_any.max_per_frame > 1       ? "the pass runs more than once a frame"
                      : v.depth() == 0              ? "the depth's direction is not clear"
                      : v.velocity_partial()        ? "the velocity is written only where objects move (no camera motion)"
                      : !v.jitter_clear(half)       ? "the jitter's sign is not clear"
                                                    : nullptr;
    if (why) return any_off(why);
    any_release();  // the probe's buffers
    const int k = a - 1;
    const float scale = (k & 4) ? 0.5f : 1.0f;
    g_any.unit_px[0] *= ((k & 1) ? -1.0f : 1.0f) * scale;
    g_any.unit_px[1] *= ((k & 2) ? -1.0f : 1.0f) * scale;
    g_any.depth_inverted = v.depth() > 0;
    g_any.state = 2;
    logf("taa any: ready: %s %016llx is replaced by the upscaler at native size (depth t%d, %s)%s", g_any.compute ? "cs" : "ps",
         static_cast<unsigned long long>(g_any.shader), g_any.depth_slot, g_any.depth_inverted ? "reversed Z" : "standard",
         g_on ? "" : "; upscaler=0, so not yet");
}

// At Present: the probe armed, its sums read in frame order, the verdict at the end.
void any_present(ID3D11DeviceContext* ctx) {
    if (g_any.state == 0) return any_arm();
    if (g_any.state != 1) return;
    for (;;) {
        int r = -1;
        for (int i = 0; i < kAnyRing; ++i)
            if (g_any.ring_frame[i] && (r < 0 || g_any.ring_frame[i] < g_any.ring_frame[r])) r = i;
        if (r < 0) break;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (ctx->Map(g_any.staging[r], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) break;
        uint32_t sums[kAnySums];
        memcpy(sums, m.pData, sizeof sums);
        ctx->Unmap(g_any.staging[r], 0);
        g_any.ring_frame[r] = 0;
        g_any.vote.add(sums, g_any.ring_jit[r][0], g_any.ring_jit[r][1]);
    }
    if (g_any.vote.counted < kAnyFrames && g_frame - g_any.start < kAnyTimeout) return;
    any_verdict();
}

// At the pass, once ready: the upscaler at native size writes its targets instead. False leaves it to the
// game (inputs or targets not as found, a second run this frame, no jitter written this frame, the upscaler
// unavailable).
bool any_replace(ID3D11DeviceContext* ctx, bool compute) {
    // The pipeline is made at a Present (shader compile and upscaler start), never inside the game's pass.
    if (!g_up.tried || !g_up.ok) return false;
    any_count();
    const UINT w = g_any.w, h = g_any.h;
    ID3D11ShaderResourceView* srv[16] = {};
    ID3D11RenderTargetView* rtv[8] = {};
    ID3D11UnorderedAccessView* uav[8] = {};
    if (compute) {
        ctx->CSGetShaderResources(0, 16, srv);
        ctx->CSGetUnorderedAccessViews(0, 8, uav);
    } else {
        ctx->PSGetShaderResources(0, 16, srv);
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(8, rtv, nullptr, 0, 8, uav);
    }
    // Its targets: whole single-mip textures of the colour's size, all of one format.
    ID3D11Resource* out[16] = {};
    int nout = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool targets_ok = true;
    for (int i = 0; i < 16; ++i) {
        ID3D11View* v = i < 8 ? static_cast<ID3D11View*>(rtv[i]) : static_cast<ID3D11View*>(uav[i - 8]);
        if (!v) continue;
        D3D11_TEXTURE2D_DESC d;
        ID3D11Resource* r = nullptr;
        const bool tex = tex_desc(v, &d, &r);
        if (!tex || d.Width != w || d.Height != h || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 ||
            (nout && d.Format != fmt)) {
            targets_ok = false;
            release(r);
            continue;
        }
        fmt = d.Format;
        out[nout++] = r;
    }
    if (!compute && targets_ok) {
        D3D11_VIEWPORT vp = {};
        UINT nvp = 1;
        ctx->RSGetViewports(&nvp, &vp);
        targets_ok = nvp >= 1 && vp.TopLeftX == 0 && vp.TopLeftY == 0 && vp.Width == static_cast<float>(w) &&
                     vp.Height == static_cast<float>(h);
    }
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    UINT support = 0;
    const bool writable = dev && fmt != DXGI_FORMAT_UNKNOWN && SUCCEEDED(dev->CheckFormatSupport(fmt, &support)) &&
                          (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW);
    float jx = 0, jy = 0;
    static const char kSecond[] = "a second run this frame";
    const char* why = g_any.per_frame > 1     ? kSecond
                      : !nout || !targets_ok  ? "targets"
                      : !any_inputs_ok(srv)   ? "inputs"
                      : !writable             ? "target format not writable"
                      : !any_jitter(ctx, compute, &jx, &jy) ? "jitter"
                                              : nullptr;
    if (!why && !g_any.motion_params) {
        D3D11_BUFFER_DESC pd = {};
        pd.ByteWidth = 32;
        pd.Usage = D3D11_USAGE_DEFAULT;
        pd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&pd, nullptr, &g_any.motion_params))) g_any.motion_params = nullptr;
    }
    if (!why && !(g_any.motion_params && upscale_pipeline(dev) && upscale_targets(dev, w, h, fmt))) why = "pipeline";
    const bool inv = g_any.depth_inverted;
    if (!why && !(g_path == kPathVk    ? upvk::prepare(ctx, w, h, w, h, inv)
                  : g_path == kPathNgx ? ngx::prepare(ctx, w, h, w, h, inv)
                                       : up12::prepare(ctx, w, h, w, h, inv)))
        why = "feature";
    bool ok = !why;
    if (ok) {
        const bool was = g_in_layer;
        g_in_layer = true;  // the layer's own dispatches and copies (a replaced dispatch is already inside one)
        CsState cs;
        cs_save(ctx, cs);
        gpu_mark(ctx, kMarkUp);
        const float p[8] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(g_any.vel_w) / w,
                            static_cast<float>(g_any.vel_h) / h, g_any.mul[0], g_any.mul[1], g_any.bias, 0};
        ctx->UpdateSubresource(g_any.motion_params, 0, nullptr, p, 0, 0);
        ctx->CSSetShader(g_up.cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 1, &srv[g_any.velocity_slot]);
        ctx->CSSetConstantBuffers(0, 1, &g_any.motion_params);
        ctx->CSSetUnorderedAccessViews(0, 1, &g_up.motion_uav, nullptr);
        ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ID3D11ShaderResourceView* no_srv = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        ctx->CSSetShaderResources(0, 1, &no_srv);
        ID3D11Resource *colour = nullptr, *depth = nullptr;
        srv[g_any.colour_slot]->GetResource(&colour);
        srv[g_any.depth_slot]->GetResource(&depth);
        const ngx::Inputs in = {colour, depth, g_up.motion, g_up.out, w, h, jx, jy, g_up.dirty, srv[g_any.depth_slot]};
        ok = g_path == kPathVk    ? upvk::evaluate(ctx, in)
             : g_path == kPathNgx ? ngx::evaluate(ctx, in)
                                  : up12::evaluate(ctx, in);
        gpu_mark(ctx, kMarkUpDone);
        if (!ok) why = "evaluate";
        // Sharpening writes FP16: only a target of that format takes it.
        ID3D11ShaderResourceView* sharp =
            ok && fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? sharpen(ctx, dev, g_up.out_srv, w, h, w, h) : nullptr;
        if (ok)
            for (int i = 0; i < nout; ++i)
                ctx->CopyResource(out[i], sharp ? static_cast<ID3D11Resource*>(g_up.sharp) : g_up.out);
        gpu_mark(ctx, kMarkDown);
        cs_restore(ctx, cs);
        release(colour);
        release(depth);
        g_in_layer = was;
    }
    // The game's TAA ran in place of ours: our history skipped a frame (a second run leaves it as it is).
    if (why != kSecond) g_up.dirty = !ok;
    if (why && g_any.why_logged < 20) {
        ++g_any.why_logged;
        logf("taa any: frame %llu left to the game (%s; %d target(s), format %u)", static_cast<unsigned long long>(g_frame), why,
             nout, static_cast<unsigned>(fmt));
    }
    for (int i = 0; i < nout; ++i) release(out[i]);
    find_release(srv, 16);
    find_release(rtv, 8);
    find_release(uav, 8);
    release(dev);
    return ok;
}

// A dispatch: the probe or the replacement when it runs the pass (true: replaced, not to reach the device).
bool any_dispatch(ID3D11DeviceContext* ctx) {
    if (!g_any.compute || (g_any.state != 1 && g_any.state != 2) || (g_any.state == 2 && !g_on)) return false;
    ID3D11ComputeShader* cs = nullptr;
    ctx->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t h = ps_hash(reinterpret_cast<uintptr_t>(cs));
    const bool match = (h ? h : reinterpret_cast<uintptr_t>(cs)) == g_any.shader;
    release(cs);
    if (!match) return false;
    if (g_any.state == 1) {
        any_probe(ctx, true);
        return false;
    }
    if (any_replace(ctx, true)) {
        ++g_up.replaced;
        return true;
    }
    ++g_up.skipped;
    return false;
}

// Bindings the full-size passes change, saved to be put back as they were.
struct Saved {
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView* dsv;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nvp;
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nsc;
    ID3D11Buffer* vs_cb2;
    ID3D11ShaderResourceView* ps_t0;
    ID3D11ShaderResourceView* ps_t1;
    ID3D11Buffer* ps_cb0;
    ID3D11Buffer* ps_cb1;
};
Saved g_saved;

// The game's tone mapping pass, just drawn at render size: prepares the same
// pass at output size into our target; draw() then repeats the game's call.
// Unreal 4's full-screen pass: the vertex shader's cb2 is the rectangle
// (DrawRectangleParameters), the pixel shader's t0 the scene colour, cb1 the
// view buffer (its view size places the bloom lookups).
bool tone_begin(ID3D11DeviceContext* ctx) {
    if (g_up.up_frame != g_frame + 1 || !g_up.up_ok) return false;
    ID3D11ShaderResourceView* scene = nullptr;
    ctx->PSGetShaderResources(0, 1, &scene);
    ID3D11RenderTargetView* rtv[2] = {};
    ctx->OMGetRenderTargets(2, rtv, nullptr);
    ID3D11Buffer* view = nullptr;
    ctx->PSGetConstantBuffers(1, 1, &view);
    ID3D11Resource *sr = nullptr, *tr = nullptr;
    D3D11_TEXTURE2D_DESC sd = {}, td = {};
    bool ok = tex_desc(scene, &sd, &sr) && tex_desc(rtv[0], &td, &tr) && !rtv[1] && view &&
              sd.Width == g_up.low_w && sd.Height == g_up.low_h && td.Width == g_up.low_w &&
              td.Height == g_up.low_h && td.MipLevels == 1 && td.ArraySize == 1 && td.SampleDesc.Count == 1;
    ID3D11Device* dev = nullptr;
    if (ok) ctx->GetDevice(&dev);
    // The render target view's format: Unreal makes its targets typeless, a view needs a typed one.
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    if (ok) rtv[0]->GetDesc(&rd);
    if (ok && (!g_up.tone || g_up.tone_fmt != rd.Format)) {
        release(g_up.tone_rtv);
        release(g_up.tone_srv);
        release(g_up.tone);
        g_up.tone_fmt = rd.Format;
        ok = make_tex(dev, g_up.full_w, g_up.full_h, rd.Format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                      &g_up.tone, nullptr, &g_up.tone_srv, &g_up.tone_rtv);
        if (!ok) {
            // Not tried again every frame: full-size post processing stays off for this device.
            release(g_up.tone);
            g_up.up_ok = false;
            logf("upscaler: full-size tone mapping target not made (format %d)", static_cast<int>(rd.Format));
        }
    }
    D3D11_BUFFER_DESC vd = {};
    if (ok) view->GetDesc(&vd);
    if (ok && (!g_up.view_copy || [&] {
            D3D11_BUFFER_DESC cd;
            g_up.view_copy->GetDesc(&cd);
            return cd.ByteWidth != vd.ByteWidth;
        }())) {
        release(g_up.view_copy);
        D3D11_BUFFER_DESC cd = {};
        cd.ByteWidth = vd.ByteWidth;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = vd.ByteWidth >= static_cast<UINT>(g_layout.view_size + 1) * 16 && SUCCEEDED(dev->CreateBuffer(&cd, nullptr, &g_up.view_copy));
    }
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (ok) ok = SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)));
    const float fw = static_cast<float>(g_up.full_w), fh = static_cast<float>(g_up.full_h);
    if (ok) {
        if (!g_up.tone_logged) {
            // What the game's passes after TAA handed the tone mapping: its own copy of our image
            // (motion blur's output, or the TAA target itself), never the TAA pass's raw input.
            g_up.tone_logged = true;
            logf("upscaler: tone mapping reads %s (%ux%u fmt %u), debug %d",
                 sr == g_up.taa_target ? "the TAA target" : sr == g_up.taa_color ? "the TAA pass's INPUT" : "another texture",
                 sd.Width, sd.Height, static_cast<unsigned>(sd.Format), config().upscaler_debug);
        }
        gpu_mark(ctx, kMarkTone);
        // The scene colour at output size: DLSS's image plus the render-size passes' changes.
        CsState cs;
        cs_save(ctx, cs);
        set_params(ctx, fw, fh, static_cast<float>(g_up.rw), static_cast<float>(g_up.rh),
                   1.0f / static_cast<float>(g_up.low_w), 1.0f / static_cast<float>(g_up.low_h),
                   config().upscaler_debug >= 1 ? 1.0f : 0.0f);
        ID3D11ShaderResourceView* in[3] = {g_up.final_srv, scene, g_up.low_srv};
        ctx->CSSetShader(g_up.resid_cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 3, in);
        ctx->CSSetSamplers(0, 1, &g_up.linear);
        ctx->CSSetConstantBuffers(0, 1, &g_up.params);
        ctx->CSSetUnorderedAccessViews(0, 1, &g_up.post_uav, nullptr);
        ctx->Dispatch((g_up.full_w + 7) / 8, (g_up.full_h + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ID3D11ShaderResourceView* no_srv[3] = {};
        ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        ctx->CSSetShaderResources(0, 3, no_srv);
        // The view buffer as the game wrote it, with the output size as the view size. The two
        // rows go in by a buffer copy: a boxed UpdateSubresource1 into the constant buffer left
        // the render size there on NVIDIA (FF7R: the bloom read at render size, a ghost at 67%).
        ctx->CopyResource(g_up.view_copy, view);
        alignas(16) const float rows[8] = {0, 0, 0, 0, fw, fh, 1.0f / fw, 1.0f / fh};
        ctx->UpdateSubresource(g_up.view_rows, 0, nullptr, rows, 0, 0);
        ctx->CopySubresourceRegion(g_up.view_copy, 0, g_layout.rect_min * 16, 0, 0, g_up.view_rows, 0, nullptr);
        if (g_up.rect_w != g_up.full_w || g_up.rect_h != g_up.full_h) {
            alignas(16) const float r[16] = {fw, fh, 0, 0, fw, fh, 0, 0, 1.0f / fw, 1.0f / fh, 1.0f / fw, 1.0f / fh,
                                             0, 0, 0, 0};
            ctx->UpdateSubresource(g_up.rect, 0, nullptr, r, 0, 0);
            g_up.rect_w = g_up.full_w, g_up.rect_h = g_up.full_h;
        }
        cs_restore(ctx, cs);
        ctx1->Release();
        // The game's bindings, then the full-size ones for the repeated draw.
        Saved& s = g_saved;
        s = {};
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.rtv, &s.dsv);
        s.nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx->RSGetViewports(&s.nvp, s.vp);
        s.nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx->RSGetScissorRects(&s.nsc, s.sc);
        ctx->VSGetConstantBuffers(2, 1, &s.vs_cb2);
        ctx->PSGetShaderResources(0, 1, &s.ps_t0);
        ctx->PSGetConstantBuffers(1, 1, &s.ps_cb1);
        const D3D11_VIEWPORT vp = {0, 0, fw, fh, 0, 1};
        const D3D11_RECT sc = {0, 0, static_cast<LONG>(g_up.full_w), static_cast<LONG>(g_up.full_h)};
        ctx->OMSetRenderTargets(1, &g_up.tone_rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetScissorRects(1, &sc);
        ctx->VSSetConstantBuffers(2, 1, &g_up.rect);
        ctx->PSSetShaderResources(0, 1, &g_up.post_srv);
        ctx->PSSetConstantBuffers(1, 1, &g_up.view_copy);
        if (config().upscaler_debug == 2) {
            // Diagnostics: the bloom input (t1) unbound, so it reads black.
            ctx->PSGetShaderResources(1, 1, &s.ps_t1);
            ID3D11ShaderResourceView* none = nullptr;
            ctx->PSSetShaderResources(1, 1, &none);
        }
        g_up.tone_target = tr;
    }
    static int s_logged = 0;
    if (!ok && s_logged < 5) {
        ++s_logged;
        logf("upscaler: full-size tone mapping not done (scene %ux%u fmt %u, target %ux%u fmt %u m%u a%u s%u, rt1 %d, view %d, low %ux%u, tone %d, view copy %d)",
             sd.Width, sd.Height, sd.Format, td.Width, td.Height, td.Format, td.MipLevels, td.ArraySize,
             td.SampleDesc.Count, rtv[1] != nullptr, view != nullptr, g_up.low_w, g_up.low_h, g_up.tone != nullptr,
             g_up.view_copy != nullptr);
    }
    if (scene) scene->Release();
    for (ID3D11RenderTargetView* v : rtv)
        if (v) v->Release();
    if (view) view->Release();
    if (sr) sr->Release();
    if (tr) tr->Release();
    if (dev) dev->Release();
    return ok;
}

void tone_end(ID3D11DeviceContext* ctx) {
    gpu_mark(ctx, kMarkToneDone);
    Saved& s = g_saved;
    ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s.rtv, s.dsv);
    ctx->RSSetViewports(s.nvp, s.vp);
    ctx->RSSetScissorRects(s.nsc, s.sc);
    ctx->VSSetConstantBuffers(2, 1, &s.vs_cb2);
    ctx->PSSetShaderResources(0, 1, &s.ps_t0);
    ctx->PSSetConstantBuffers(1, 1, &s.ps_cb1);
    if (config().upscaler_debug == 2) ctx->PSSetShaderResources(1, 1, &s.ps_t1);
    if (s.ps_t1) s.ps_t1->Release();
    for (ID3D11RenderTargetView* v : s.rtv)
        if (v) v->Release();
    for (IUnknown* u : {static_cast<IUnknown*>(s.dsv), static_cast<IUnknown*>(s.vs_cb2),
                        static_cast<IUnknown*>(s.ps_t0), static_cast<IUnknown*>(s.ps_cb1)})
        if (u) u->Release();
    s = {};
    g_up.tone_frame = g_frame + 1;
    g_up.tone_done_frame = g_frame + 1;
    ++g_up.tones;
}

// A draw after the full-size tone mapping reading the game's tone mapping
// target as t1: the device mapping pass, which scales the render-size image
// to the swap chain. It reads ours instead, with its constants' input size,
// rectangle and texel size made the output's. Its constants are checked
// against the render size first: another layout leaves the draw as it is.
bool devicemap_begin(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* t1 = nullptr;
    ctx->PSGetShaderResources(1, 1, &t1);
    ID3D11Resource* r = nullptr;
    if (t1) t1->GetResource(&r);
    const bool match = r && r == g_up.tone_target;
    if (r) r->Release();
    if (t1) t1->Release();
    if (!match) return false;
    g_up.tone_frame = 0;  // once per frame
    g_up.dm_frame = g_frame + 1;
    ID3D11Buffer* cb0 = nullptr;
    ctx->PSGetConstantBuffers(0, 1, &cb0);
    D3D11_BUFFER_DESC bd = {};
    if (cb0) cb0->GetDesc(&bd);
    bool ok = cb0 && bd.ByteWidth >= 32 * 16 && bd.ByteWidth <= sizeof g_dm_data;
    if (ok && g_dm_src != cb0) {
        // Watched from now on (its UpdateSubresource calls); this frame stays the game's.
        g_dm_src = cb0;
        g_dm_src_bytes = bd.ByteWidth;
        g_dm_written = 0;
        ok = false;
    }
    // Written this frame after the tone mapping, or (its write missed by the hooks) an earlier
    // frame: one frame of last frame's constants beats the render-size image for a frame.
    ok = ok && g_dm_written != 0;
    const float* f = reinterpret_cast<const float*>(g_dm_data);
    const float rw = static_cast<float>(g_up.rw), rh = static_cast<float>(g_up.rh);
    // Row 0: input texture size and texel size; 30: input rectangle; 31: its size and texel size.
    ok = ok && f[0] == static_cast<float>(g_up.low_w) && f[1] == static_cast<float>(g_up.low_h) &&
         f[30 * 4 + 0] == 0 && f[30 * 4 + 1] == 0 && f[30 * 4 + 2] == rw && f[30 * 4 + 3] == rh &&
         f[31 * 4 + 0] == rw && f[31 * 4 + 1] == rh;
    ID3D11Device* dev = nullptr;
    if (ok && (!g_up.dm_copy || g_up.dm_bytes != bd.ByteWidth)) {
        release(g_up.dm_copy);
        ctx->GetDevice(&dev);
        D3D11_BUFFER_DESC cd = {};
        cd.ByteWidth = bd.ByteWidth;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = dev && SUCCEEDED(dev->CreateBuffer(&cd, nullptr, &g_up.dm_copy));
        g_up.dm_bytes = ok ? bd.ByteWidth : 0;
    }
    if (ok) {
        alignas(16) static float patched[sizeof g_dm_data / 4];
        memcpy(patched, g_dm_data, bd.ByteWidth);
        const float fw = static_cast<float>(g_up.full_w), fh = static_cast<float>(g_up.full_h);
        const float r0[4] = {fw, fh, 1.0f / fw, 1.0f / fh}, r30[4] = {0, 0, fw, fh};
        memcpy(patched, r0, 16);
        memcpy(patched + 30 * 4, r30, 16);
        memcpy(patched + 31 * 4, r0, 16);
        ctx->UpdateSubresource(g_up.dm_copy, 0, nullptr, patched, 0, 0);
        Saved& s = g_saved;
        s = {};
        ctx->PSGetShaderResources(1, 1, &s.ps_t1);
        ctx->PSGetConstantBuffers(0, 1, &s.ps_cb0);
        ctx->PSSetShaderResources(1, 1, &g_up.tone_srv);
        ctx->PSSetConstantBuffers(0, 1, &g_up.dm_copy);
        ++g_up.devicemaps;
        static bool s_dm_logged = false;
        if (!s_dm_logged) {
            // Its shader and every input, once: a render-size input it samples at output size shows as a ghost.
            s_dm_logged = true;
            logf("upscaler: device mapping ps %016llx, cb0 %u bytes", static_cast<unsigned long long>(ps_hash(g_bound_ps)),
                 bd.ByteWidth);
            ID3D11ShaderResourceView* srv[8] = {};
            ctx->PSGetShaderResources(0, 8, srv);
            for (int i = 0; i < 8; ++i) {
                if (!srv[i]) continue;
                char a[160];
                describe_view(srv[i], a, sizeof a);
                logf("upscaler:   t%d %s", i, a);
                srv[i]->Release();
            }
        }
    } else {
        ++g_up.no_devicemap;
    }
    if (cb0) cb0->Release();
    if (dev) dev->Release();
    return ok;
}

void devicemap_end(ID3D11DeviceContext* ctx) {
    Saved& s = g_saved;
    ctx->PSSetShaderResources(1, 1, &s.ps_t1);
    ctx->PSSetConstantBuffers(0, 1, &s.ps_cb0);
    if (s.ps_t1) s.ps_t1->Release();
    if (s.ps_cb0) s.ps_cb0->Release();
    s = {};
}

std::atomic<int> g_calls_other{0};  // draws through the hooks from another context (worker threads too)

enum class DrawAction { kPass, kSkip, kTone, kDevicemap };

// What the hook does with this draw: pass it on, skip it (replaced), or
// repeat it at full size after it (tone mapping), or wrap it (device mapping).
DrawAction on_draw_action(ID3D11DeviceContext* ctx) {
    if (!g_active || ctx != g_imm || !g_on) return DrawAction::kPass;
    if (g_up.tone_frame == g_frame + 1) {
        ++g_up.after_tone_draws;
        return DrawAction::kDevicemap;
    }
    if (g_up.up_frame == g_frame + 1 && g_up.tone_frame != g_frame + 1) {
        const uint64_t h = ps_hash(g_bound_ps);
        if (h && is_tone(h)) return DrawAction::kTone;
    }
    return DrawAction::kPass;
}

bool on_draw(ID3D11DeviceContext* ctx);

template <class F>
void run_draw(ID3D11DeviceContext* c, F&& draw) {
    // The layer's own dispatches and copies around the game's draw are not the game's (taa_find).
    struct InLayer {
        InLayer() { g_in_layer = true; }
        ~InLayer() { g_in_layer = false; }
    } in_layer;
    if (on_draw(c)) return;
    const DrawAction a = on_draw_action(c);
    const bool wrapped = a == DrawAction::kDevicemap && devicemap_begin(c);
    draw();
    if (wrapped) devicemap_end(c);
    if (a == DrawAction::kTone && tone_begin(c)) {
        draw();
        tone_end(c);
    }
}

// True when the draw was replaced and must not reach the game's device.
bool on_draw(ID3D11DeviceContext* ctx) {
    if (!g_active) return false;
    if (ctx != g_imm) {
        g_calls_other.fetch_add(1, std::memory_order_relaxed);
        if (def_recording(ctx)) def_draw(ctx);  // a deferred context's pass, for the finder (Q5 step 1)
        return false;
    }
    ++g_draw_index;
    if (g_find_frame) find_draw(ctx);
    const uint64_t h = ps_hash(g_bound_ps);
    if (g_jit.state == 1) jit_on_pass(ctx, h ? h : g_bound_ps, false);
    if (g_mv.state == 1) mv_on_pass(ctx, h ? h : g_bound_ps, false);
    if (g_any_mode && !g_any.compute && (h ? h : g_bound_ps) == g_any.shader) {
        if (g_any.state == 1) {
            any_probe(ctx, false);
        } else if (g_any.state == 2 && g_on) {
            if (any_replace(ctx, false)) {
                ++g_up.replaced;
                return true;
            }
            ++g_up.skipped;
        }
    }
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
        if (g_on) {
            if (upscale_taa(ctx)) {
                ++g_up.replaced;
                return true;
            }
            ++g_up.skipped;
        }
    } else if (g_capture && g_after) {
        log_after(ctx, h);
        if (h && is_dump(h)) log_taa(ctx, h, "pass");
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
void STDMETHODCALLTYPE hk_Update(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);

VtHook g_h_ps = {kPsSetShader, reinterpret_cast<void*>(&hk_PsSetShader), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed = {kDrawIndexed, reinterpret_cast<void*>(&hk_DrawIndexed), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw = {kDraw, reinterpret_cast<void*>(&hk_Draw), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_inst = {kDrawIndexedInstanced, reinterpret_cast<void*>(&hk_DrawIndexedInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_inst = {kDrawInstanced, reinterpret_cast<void*>(&hk_DrawInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_ind = {kDrawIndexedIndirect, reinterpret_cast<void*>(&hk_DrawIndexedIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_ind = {kDrawIndirect, reinterpret_cast<void*>(&hk_DrawIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_map = {kMap, reinterpret_cast<void*>(&hk_Map), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_unmap = {kUnmap, reinterpret_cast<void*>(&hk_Unmap), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_update = {kUpdateSubresource, reinterpret_cast<void*>(&hk_Update), 0, {}, {}, nullptr, nullptr, false};

// Q5 only (taa_find=1 or taa_any=1): dispatches and copies, for the history loop; a TAA dispatch replaced.
void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext*, UINT, UINT, UINT);
void STDMETHODCALLTYPE hk_DispatchIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
void STDMETHODCALLTYPE hk_CopyRegion(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*,
                                     UINT, const D3D11_BOX*);
void STDMETHODCALLTYPE hk_Copy(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
VtHook g_h_dispatch = {41, reinterpret_cast<void*>(&hk_Dispatch), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_dispatch_ind = {42, reinterpret_cast<void*>(&hk_DispatchIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_copy_region = {46, reinterpret_cast<void*>(&hk_CopyRegion), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_copy = {47, reinterpret_cast<void*>(&hk_Copy), 0, {}, {}, nullptr, nullptr, false};
// Deferred contexts: a list's passes handed over when it is finished, fed to the finder when it is executed.
void STDMETHODCALLTYPE hk_Execute(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
HRESULT STDMETHODCALLTYPE hk_Finish(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
VtHook g_h_execute = {58, reinterpret_cast<void*>(&hk_Execute), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_finish = {114, reinterpret_cast<void*>(&hk_Finish), 0, {}, {}, nullptr, nullptr, false};
VtHook* const kFindHooks[] = {&g_h_dispatch, &g_h_dispatch_ind, &g_h_copy_region, &g_h_copy, &g_h_execute, &g_h_finish};

int g_ps_sets = 0, g_repatches = 0;  // per frame: PSSetShader calls, draw hooks put back there
bool g_repatch_failed = false;       // this frame: another hook holds the slots, stop trying
bool g_remap_failed = false;         // the same for Map/Unmap
int g_repatch_by[64] = {};           // per frame, by the context method (vtable slot) after which the draw hooks were put back

// "slot:count" for each method that found the draw hooks written back this frame.
const char* repatch_text() {
    static char s[256];
    int n = 0;
    s[0] = 0;
    for (int i = 0; i < 64 && n < 240; ++i)
        if (g_repatch_by[i]) n += snprintf(s + n, sizeof s - n, "%s%d:%d", n ? " " : "", i, g_repatch_by[i]);
    return s;
}

// The runtime can write its own draw methods back mid-frame, also between a
// shader set and its draw (around constant buffer writes): put ours back.
// At most one failed try per frame: a slot held by another hook stays as it is.
void repatch_draws(ID3D11DeviceContext* c, int where) {
    void** vt = *reinterpret_cast<void***>(c);
    VtHook* const draws[] = {&g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst, &g_h_draw_indexed_ind, &g_h_draw_ind};
    unsigned off = 0;  // the slots not ours, one bit each
    for (int i = 0; i < 6; ++i)
        if (vt[draws[i]->slot] != draws[i]->fn) off |= 1u << i;
    if (g_repatch_failed || !off) return;
    ++g_repatches;
    ++g_repatch_by[where];
    static int s_logged = 0;
    if (s_logged < 6) {
        // Who wrote the slot back (diagnostics, a few lines).
        ++s_logged;
        int first = 0;
        while (!(off & (1u << first))) ++first;
        HMODULE m = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char*>(vt[draws[first]->slot]), &m))
            GetModuleFileNameA(m, name, MAX_PATH);
        const char* base = strrchr(name, '\\');
        logf("taa: draw hooks written back (found at %d, slots 0x%x, now in %s, thread %lu)", where, off,
             base ? base + 1 : name, GetCurrentThreadId());
    }
    bool ok = true;
    for (VtHook* h : draws) ok = vt_rehook(*h, c) && ok;
    g_repatch_failed = !ok;
}

void STDMETHODCALLTYPE hk_PsSetShader(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ClassInstance* const* ci,
                                      UINT n) {
    orig<decltype(&hk_PsSetShader)>(g_h_ps, c)(c, ps, ci, n);
    if (g_active && c != g_imm && g_def_buffers() && g_def_track.load(std::memory_order_relaxed))
        def_pixel_shader(c, reinterpret_cast<uintptr_t>(ps));
    if (!g_active || c != g_imm) return;
    g_bound_ps = reinterpret_cast<uintptr_t>(ps);
    ++g_ps_sets;
    if (g_on && g_up.up_frame == g_frame + 1 && is_tone(ps_hash(g_bound_ps))) g_up.tone_set_frame = g_frame + 1;
    repatch_draws(c, kPsSetShader);
    void** vt = *reinterpret_cast<void***>(c);
    // Map/Unmap apart: another tool holding them must not stop the draw hooks coming back.
    if (!g_remap_failed && (vt[kMap] != g_h_map.fn || vt[kUnmap] != g_h_unmap.fn ||
                            vt[kUpdateSubresource] != g_h_update.fn)) {
        const bool map_ok = vt_rehook(g_h_map, c);
        const bool unmap_ok = vt_rehook(g_h_unmap, c);
        const bool update_ok = vt_rehook(g_h_update, c);
        g_remap_failed = !(map_ok && unmap_ok && update_ok);
    }
}
void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    run_draw(c, [&] { orig<decltype(&hk_DrawIndexed)>(g_h_draw_indexed, c)(c, a, b, d); });
}
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* c, UINT a, UINT b) {
    run_draw(c, [&] { orig<decltype(&hk_Draw)>(g_h_draw, c)(c, a, b); });
}
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    run_draw(c, [&] { orig<decltype(&hk_DrawIndexedInstanced)>(g_h_draw_indexed_inst, c)(c, a, b, d, e, f); });
}
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    run_draw(c, [&] { orig<decltype(&hk_DrawInstanced)>(g_h_draw_inst, c)(c, a, b, d, e); });
}
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    run_draw(c, [&] { orig<decltype(&hk_DrawIndexedIndirect)>(g_h_draw_indexed_ind, c)(c, b, o); });
}
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    run_draw(c, [&] { orig<decltype(&hk_DrawIndirect)>(g_h_draw_ind, c)(c, b, o); });
}
HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                 D3D11_MAPPED_SUBRESOURCE* out) {
    const HRESULT hr = orig<decltype(&hk_Map)>(g_h_map, c)(c, r, sub, type, flags, out);
    if (c == g_imm && (g_view_bytes || g_any.jit.bytes) && type == D3D11_MAP_WRITE_DISCARD && out && SUCCEEDED(hr)) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        r->GetType(&dim);
        D3D11_BUFFER_DESC bd = {};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
        if (g_view_bytes && bd.ByteWidth == g_view_bytes) {
            // A second Map of the same buffer replaces its entry (its Unmap may have bypassed the hook).
            PendingMap* slot = nullptr;
            for (PendingMap& p : g_pending)
                if (p.buf == r || (!p.buf && !slot)) {
                    slot = &p;
                    if (p.buf == r) break;
                }
            if (slot) *slot = {r, out->pData};
        }
        if (g_any.jit.bytes && bd.ByteWidth == g_any.jit.bytes) {
            // Q5 step 4: a buffer of the jitter's size; the same rule.
            JitMap* slot = nullptr;
            for (JitMap& p : g_jw_pending)
                if (p.buf == r || (!p.buf && !slot)) {
                    slot = &p;
                    if (p.buf == r) break;
                }
            if (slot) *slot = {r, out->pData};
        }
    }
    if (g_active && c == g_imm) repatch_draws(c, kMap);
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
                memcpy(v.rows, static_cast<const char*>(p.data) + g_layout.clip_to_prev * 16, g_view_rows * 16);
                p = {};
                break;
            }
    if (c == g_imm && g_any.jit.bytes)
        for (JitMap& p : g_jw_pending)
            if (p.buf == r) {
                jw_store(r, p.data);
                p = {};
                break;
            }
    orig<decltype(&hk_Unmap)>(g_h_unmap, c)(c, r, sub);
    if (g_active && c == g_imm) repatch_draws(c, kUnmap);
}
void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    if (g_find_frame && g_active && c == g_imm && !g_in_layer) find_dispatch(c);
    if (g_jit.state == 1 && g_active && c == g_imm && !g_in_layer) jit_dispatch(c);
    if (g_mv.state == 1 && g_active && c == g_imm && !g_in_layer) mv_dispatch(c);
    if (g_any_mode && g_active && c == g_imm && !g_in_layer && any_dispatch(c)) return;
    if (g_active && c != g_imm && !g_in_layer && def_recording(c)) def_dispatch(c);
    orig<decltype(&hk_Dispatch)>(g_h_dispatch, c)(c, x, y, z);
}
void STDMETHODCALLTYPE hk_DispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    if (g_find_frame && g_active && c == g_imm && !g_in_layer) find_dispatch(c);
    if (g_jit.state == 1 && g_active && c == g_imm && !g_in_layer) jit_dispatch(c);
    if (g_mv.state == 1 && g_active && c == g_imm && !g_in_layer) mv_dispatch(c);
    if (g_any_mode && g_active && c == g_imm && !g_in_layer && any_dispatch(c)) return;
    if (g_active && c != g_imm && !g_in_layer && def_recording(c)) def_dispatch(c);
    orig<decltype(&hk_DispatchIndirect)>(g_h_dispatch_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_CopyRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z,
                                     ID3D11Resource* src, UINT ss, const D3D11_BOX* box) {
    if (g_find_frame && g_active && c == g_imm && !g_in_layer) find_copy(dst, src);
    if (g_active && c != g_imm && !g_in_layer && def_recording(c)) def_copy(c, dst, src);
    orig<decltype(&hk_CopyRegion)>(g_h_copy_region, c)(c, dst, ds, x, y, z, src, ss, box);
}
void STDMETHODCALLTYPE hk_Copy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    if (g_find_frame && g_active && c == g_imm && !g_in_layer) find_copy(dst, src);
    if (g_active && c != g_imm && !g_in_layer && def_recording(c)) def_copy(c, dst, src);
    orig<decltype(&hk_Copy)>(g_h_copy, c)(c, dst, src);
}
void STDMETHODCALLTYPE hk_Execute(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
    if (g_active && c == g_imm && list) def_execute(list);
    orig<decltype(&hk_Execute)>(g_h_execute, c)(c, list, restore);
}
HRESULT STDMETHODCALLTYPE hk_Finish(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** list) {
    const HRESULT hr = orig<decltype(&hk_Finish)>(g_h_finish, c)(c, restore, list);
    if (g_active && c != g_imm) def_finish(c, SUCCEEDED(hr) && list ? *list : nullptr, restore != FALSE);
    return hr;
}
void STDMETHODCALLTYPE hk_Update(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box,
                                 const void* data, UINT row, UINT depth) {
    // The device mapping pass's constants, kept as the game writes them (whole-buffer updates only).
    if (c == g_imm && r == g_dm_src && g_dm_src && sub == 0 && !box && data && g_up.tone_frame == g_frame + 1) {
        // Its address could belong to a new buffer by now: the size must still match.
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        r->GetType(&dim);
        D3D11_BUFFER_DESC bd = {};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
        if (bd.ByteWidth != g_dm_src_bytes) {
            g_dm_src = nullptr;
            g_dm_written = 0;
        } else {
            memcpy(g_dm_data, data, g_dm_src_bytes);
            g_dm_written = g_frame + 1;
        }
    }
    // Q5 step 4: a whole update of a buffer of the jitter's size.
    if (c == g_imm && g_any.jit.bytes && sub == 0 && !box && data) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        r->GetType(&dim);
        D3D11_BUFFER_DESC bd = {};
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
        if (bd.ByteWidth == g_any.jit.bytes) jw_store(r, data);
    }
    orig<decltype(&hk_Update)>(g_h_update, c)(c, r, sub, box, data, row, depth);
    if (g_active && c == g_imm) repatch_draws(c, kUpdateSubresource);
}

// The state setters the engine calls between a shader set and its draw: the
// runtime can write its draw methods back in any of them, so each one puts
// ours back (a pointer compare when nothing changed).
template <int Slot, class... A>
struct Setter {
    static VtHook h;
    static void STDMETHODCALLTYPE fn(ID3D11DeviceContext* c, A... a) {
        reinterpret_cast<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...)>(vt_orig(h, c))(c, a...);
        if (g_active && c == g_imm) repatch_draws(c, Slot);
    }
};
template <int Slot, class... A>
VtHook Setter<Slot, A...>::h = {Slot, reinterpret_cast<void*>(&Setter<Slot, A...>::fn), 0, {}, {}, nullptr, nullptr, false};

using SetVsCb = Setter<7, UINT, UINT, ID3D11Buffer* const*>;
using SetPsSrv = Setter<8, UINT, UINT, ID3D11ShaderResourceView* const*>;
using SetPsSampler = Setter<10, UINT, UINT, ID3D11SamplerState* const*>;
using SetVs = Setter<11, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT>;
using SetPsCb = Setter<16, UINT, UINT, ID3D11Buffer* const*>;
using SetLayout = Setter<17, ID3D11InputLayout*>;
using SetVb = Setter<18, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*>;
using SetIb = Setter<19, ID3D11Buffer*, DXGI_FORMAT, UINT>;
using SetTopology = Setter<24, D3D11_PRIMITIVE_TOPOLOGY>;
using SetRt = Setter<33, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*>;
using SetBlend = Setter<35, ID3D11BlendState*, const FLOAT*, UINT>;
using SetDepth = Setter<36, ID3D11DepthStencilState*, UINT>;
using SetRs = Setter<43, ID3D11RasterizerState*>;
using SetViewports = Setter<44, UINT, const D3D11_VIEWPORT*>;
using SetScissors = Setter<45, UINT, const D3D11_RECT*>;

VtHook* const kHooks[] = {&SetVsCb::h, &SetPsSrv::h, &SetPsSampler::h, &SetVs::h, &SetPsCb::h, &SetLayout::h,
                          &SetVb::h, &SetIb::h, &SetTopology::h, &SetRt::h, &SetBlend::h, &SetDepth::h, &SetRs::h,
                          &SetViewports::h, &SetScissors::h,
                          &g_h_ps, &g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst,
                          &g_h_draw_indexed_ind, &g_h_draw_ind, &g_h_map, &g_h_unmap, &g_h_update};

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
    layout_search_release();  // its staging buffers belong to the earlier device
    jit_release();  // the same
    if (g_jit.state == 1) g_jit.state = 0;
    mv_release();  // the same
    if (g_mv.state == 1) g_mv.state = 0;
    any_release();  // the same; the probe starts over on this device, a verdict stays
    if (g_any.state == 1) g_any.state = 0;
    for (JitWrite& w : g_jw) w = {};
    for (JitWrite& w : g_jw_known) w = {};
    for (JitMap& p : g_jw_pending) p = {};
    g_find.reset_all();  // its passes belong to the earlier device too
    g_find_logged = -1;
    upscale_release();
    if (g_staging) {
        g_staging->Release();
        g_staging = nullptr;
    }
    bool ok = true;
    for (VtHook* h : kHooks) ok = vt_hook(*h, ctx, true) && ok;
    if (find_on())  // diagnostics: a hook that fails leaves the rest of the layer on
        for (VtHook* h : kFindHooks)
            if (!vt_hook(*h, ctx, true)) logf("taa find: slot %d not hooked; dispatches or copies not followed", h->slot);
    g_imm = ctx;
    g_bound_ps = 0;  // the shader bound before the hooks went in is unknown until the next set
    return ok;
}

int parse_list(const char* s, uint64_t* out) {
    int n = 0;
    while (*s && n < kMaxTaa) {
        char* end = nullptr;
        const unsigned long long v = _strtoui64(s, &end, 16);
        if (end == s) {
            ++s;
            continue;
        }
        if (v) out[n++] = v;
        s = end;
    }
    return n;
}

void parse_hashes() {
    g_ntaa = parse_list(config().taa_ps, g_taa);
    g_ndump = parse_list(config().taa_probe_dump, g_dump);
    g_ntone = parse_list(config().upscaler_tonemap_ps, g_tone);
}
}  // namespace

void taa_on_shader(const void* ps, uint64_t hash) {
    // With the TAA hashes known (an Unreal game the app scanned), shaders are remembered even with the
    // upscaler off, so it can be turned on while the game runs.
    if (!(config().taa_probe || find_on() || config().upscaler || config().taa_ps[0]) || !ps) return;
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

void taa_on_deferred(ID3D11DeviceContext* ctx) {
    // Before the game gets it, maybe before the layer's first Present: the hooks check g_active themselves.
    if (!find_on() || !ctx) return;
    g_def_made.store(true, std::memory_order_relaxed);
    bool ok = vt_hook(g_h_ps, ctx, true);
    for (VtHook* h : {&g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst, &g_h_draw_indexed_ind, &g_h_draw_ind})
        ok = vt_hook(*h, ctx, true) && ok;
    for (VtHook* h : kFindHooks) ok = vt_hook(*h, ctx, true) && ok;
    static int s_logged = 0;
    if (!ok && s_logged++ < 3) logf("taa find: a deferred context's hooks not all in; some of its passes are not followed");
}

bool taa_wanted() { return config().taa_probe || find_on() || config().upscaler || g_on || g_up.tried; }

bool taa_can_upscale() {
    const Config& c = config();
    // DLSS under DXVK needs the Vulkan device extensions chosen at the start (vk_present.cpp).
    const bool dlss_dxvk_late = c.upscaler == 1 && next_is_dxvk() && config_at_start().upscaler != 1;
    return c.upscaler && config_at_start().taa_ps[0] && !g_failed && !(g_up.tried && !g_up.ok) && !dlss_dxvk_late;
}

void taa_present(IDXGISwapChain* chain) {
    if (!taa_wanted() || g_failed) return;
    g_presented = false;
    ID3D11DeviceContext* const ctx = chain_context(chain);
    if (!g_active) {
        parse_hashes();
        g_any_mode = config().taa_any && g_ntaa == 0;
        g_failed = (g_ntaa == 0 && !find_on()) || !ctx || !setup(ctx);
        g_active = !g_failed;
        logf("taa: %s (%d shader hashes%s%s%s)", g_active ? "hooks on" : "off, no hashes, device or hooks", g_ntaa,
             config().taa_probe ? ", probe" : "", config().upscaler ? ", upscaler" : "",
             g_any_mode ? ", any engine (taa_any)" : config().taa_any ? "; taa_any ignored: the TAA hashes are known" : "");
        if (g_active && find_on())
            logf("taa find: on; %llu windows of %llu frames from frame %llu, every %llu", static_cast<unsigned long long>(kFindWindows),
                 static_cast<unsigned long long>(kFindFrames), static_cast<unsigned long long>(kFindStart),
                 static_cast<unsigned long long>(kFindEvery));
        g_presented = g_active;
        return;
    }
    if (!ctx) return;
    if (ctx != g_imm) {
        // Presents now come from another device (the game made a new one).
        logf("taa probe: presents from another device, hooking its context");
        setup(ctx);
    }
    if (config().upscaler || find_on()) {
        DXGI_SWAP_CHAIN_DESC sd;
        if (SUCCEEDED(chain->GetDesc(&sd))) g_out_w = sd.BufferDesc.Width, g_out_h = sd.BufferDesc.Height;
    }
    // Settings changed while the game runs (config_generation): another upscaler is made at this
    // Present (the old one goes first; the game keeps its TAA meanwhile), and sharpening turned up
    // compiles its shader. DLSS's preset is compared where its feature is made.
    static unsigned s_gen = 0;
    if (const unsigned gen = config_generation(); gen != s_gen) {
        s_gen = gen;
        // Another upscaler (or none), or one that failed to start (its DLLs were still downloading): made
        // again from scratch.
        if (g_up.tried && (config().upscaler != g_up.made_upscaler || !g_up.ok)) {
            logf("upscaler: changed while the game runs (%d -> %d); %s at this Present", g_up.made_upscaler,
                 config().upscaler, config().upscaler ? "made again" : "released");
            upscale_release(true);
        } else if (g_up.tried && g_up.ok && !g_up.rcas_tried && config().upscaler_sharpness > 0) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            if (dev) {
                rcas_pipeline(dev, system_compiler());
                dev->Release();
            }
        }
    }
    g_on = config().upscaler;
    if (config().upscaler && !g_up.tried && (g_any_mode ? g_any.state == 2 : g_layout_found)) {
        // Its shader needs the view buffer rows (Unreal 4) or the velocity's encoding (Q5 step 4).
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
        logf("taa probe: frame %llu, %d draws, %d TAA draws, %d from other contexts, %d PS sets, %d re-patches (after slot:count %s), %d shaders not remembered; vtable %08x %s, Draw %s %s",
             static_cast<unsigned long long>(g_frame), g_draw_index, g_taa_draws, g_calls_other.load(std::memory_order_relaxed), g_ps_sets, g_repatches,
             repatch_text(),
             g_ps_full.load(std::memory_order_relaxed), short_ptr(vt),
             vt == g_h_draw.vt[0] ? "hooked one" : "another", vt[kDraw] == g_h_draw.fn ? "ours" : "not ours",
             base ? base + 1 : name);
    }
    if (g_on && g_up.up_frame == g_frame + 1) {
        // An upscaled frame shown without our full-size tone mapping or device mapping is the
        // game's softer render-size image for one frame: a blink.
        const bool tone = g_up.tone_done_frame == g_frame + 1, dm = g_up.dm_frame == g_frame + 1;
        if (!tone) ++g_up.miss_tone;
        else if (!dm) ++g_up.miss_dm;
        if ((!tone || !dm) && g_up.miss_logged < 20) {
            ++g_up.miss_logged;
            logf("upscaler: frame %llu shown without the full-size %s (tone shader set %d, draws after tone %d, frame draws %d, PS sets %d, re-patches %d, after slot:count %s)",
                 static_cast<unsigned long long>(g_frame), !tone ? "tone mapping" : "device mapping",
                 g_up.tone_set_frame == g_frame + 1, g_up.after_tone_draws, g_draw_index, g_ps_sets, g_repatches,
                 repatch_text());
        }
    }
    g_up.after_tone_draws = 0;
    if (g_on) gpu_frame_end(g_imm);
    if (g_on && g_frame % 600 == 0 && (g_up.replaced || g_up.skipped)) {
        logf("upscaler: last 600 frames, %d TAA passes upscaled, %d left to the game (%d without this frame's jitter), %d camera cuts; %d full-size tone mappings, %d device mappings (%d not); shown without them: %d tone, %d device mapping",
             g_up.replaced, g_up.skipped, g_up.no_jitter, g_up.cuts, g_up.tones, g_up.devicemaps, g_up.no_devicemap,
             g_up.miss_tone, g_up.miss_dm);
        if (!g_layout_found)
            logf("upscaler: view rows search: %d copies, %d readbacks, %d not ready (last 0x%08lx), %d frame pairs compared%s",
                 g_ls.copies, g_ls.reads, g_ls.busy, static_cast<unsigned long>(g_ls.last_map), g_ls.pairs,
                 g_ls.gave_up ? ", given up" : g_ls.bytes ? "" : ", no buffers yet");
        g_up.replaced = g_up.skipped = g_up.no_jitter = g_up.cuts = 0;
        g_up.tones = g_up.devicemaps = g_up.no_devicemap = 0;
        g_up.miss_tone = g_up.miss_dm = 0;
        if (g_gt.n[0]) {
            auto avg = [](int i) { return g_gt.n[i] ? g_gt.ms[i] / g_gt.n[i] : 0.0; };
            logf("upscaler: GPU ms per frame: upscale %.3f (%d), sharpening and scale-down copy %.3f, full-size tone mapping %.3f (%d); %d frames not read",
                 avg(0), g_gt.n[0], avg(1), avg(2), g_gt.n[2], g_gt.dropped);
        }
        for (int i = 0; i < 3; ++i) g_gt.ms[i] = 0, g_gt.n[i] = 0;
        g_gt.dropped = 0;
    }
    g_calls_other.store(0, std::memory_order_relaxed);
    g_ps_sets = g_repatches = 0;
    for (int& n : g_repatch_by) n = 0;
    g_repatch_failed = g_remap_failed = false;
    for (PendingMap& p : g_pending) p = {};  // a Map left open past Present is not trusted
    for (JitMap& p : g_jw_pending) p = {};
    if (find_on()) jit_present(g_imm);
    if (find_on()) mv_present(g_imm);
    if (g_any_mode) any_present(g_imm);
    ++g_frame;
    g_capture = false;
    if (find_on() && g_frame >= kFindStart) {
        const uint64_t d = g_frame - kFindStart;
        const bool was = g_find_frame;
        g_find_frame = d / kFindEvery < kFindWindows && d % kFindEvery < kFindFrames;
        if (g_find_frame) {
            if (d % kFindEvery == 0) g_find.reset_frames();
            g_find.begin_frame();
        }
        if (was && !g_find_frame) {
            find_log((d - 1) / kFindEvery);
            jit_arm();
            mv_arm();
        }
        // Deferred contexts record from the frame before a window to its end (a list may be recorded a frame
        // before it is executed).
        const uint64_t n = d + 1;
        def_present(g_find_frame || (n / kFindEvery < kFindWindows && n % kFindEvery < kFindFrames), n / kFindEvery >= kFindWindows);
    } else if (find_on() && g_frame + 1 == kFindStart) {
        def_present(true, false);
    }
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
        if (find_on())
            for (VtHook* h : kFindHooks) vt_hook(*h, g_imm, true);
        return;
    }
    if (find_on() && (g_find_frame || (g_any_mode && g_any.compute && (g_any.state == 1 || g_any.state == 2))))
        for (VtHook* h : kFindHooks) vt_rehook(*h, g_imm);  // diagnostics: a slot held by another hook stays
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
