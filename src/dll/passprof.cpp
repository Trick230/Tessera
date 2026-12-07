// SPDX-License-Identifier: GPL-3.0-or-later
// D7 GPU pass profiler. Diagnostics only (gpu_pass_profile=1): it adds a
// timestamp query per pass and a few calls per draw, so it is never on by
// default. Everything runs on the thread that owns the immediate context;
// calls from another thread or a deferred context pass straight through.
#include "passprof.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <initializer_list>

#include "config.h"
#include "log.h"
#include "vtable.h"

namespace tessera {
namespace {
// ID3D11DeviceContext vtable slots (SDK declaration order).
constexpr int kDrawIndexed = 12, kDraw = 13, kDrawIndexedInstanced = 20, kDrawInstanced = 21;
constexpr int kSetTargets = 33, kSetTargetsUav = 34;
constexpr int kDrawIndexedIndirect = 39, kDrawIndirect = 40, kDispatch = 41, kDispatchIndirect = 42;
constexpr int kCopyRegion = 46, kCopyResource = 47, kUpdate = 48, kGenMips = 54, kResolve = 57, kCsSetShader = 69;

constexpr int kFrames = 8;    // frames in flight before a read is given up (DXGI queues up to 3)
constexpr int kMaxSeg = 192;  // passes timed per frame; later work joins the last one
constexpr int kSigs = 2048;   // pass signatures with a usual duration
constexpr int kWarmup = 30;   // frames before a frame can count as slow
constexpr int kMaxSlowLogs = 400;

enum Kind : uint8_t { kNone, kDrawKind, kCompute, kCopy, kMips };
const char* const kKindName[] = {"?", "draw", "compute", "copy", "mips"};

struct Seg {
    uint64_t cpu;  // QPC when the pass began on the CPU
    uint32_t w, h, d, calls;
    uint16_t fmt;
    uint8_t kind, dim;  // dim: D3D11_RESOURCE_DIMENSION of what it writes (0 none)
    bool depth;         // a draw pass with only a depth target
};

struct Frame {
    ID3D11Query* disjoint;
    ID3D11Query* ts[kMaxSeg + 1];
    Seg seg[kMaxSeg];
    int n;
    bool open, pending, overflow;
    uint64_t index, cpu_end;
};

struct Sig {
    uint64_t key;
    float usual;  // ms, moving average over normal frames
    uint32_t seen;
};

ID3D11DeviceContext* g_imm = nullptr;
DWORD g_tid = 0;  // the presenting thread: work on other threads goes unmeasured
bool g_active = false, g_failed = false;
Frame g_fr[kFrames];
int g_cur = 0;
uint64_t g_frames = 0, g_read = 0, g_skipped = 0, g_slow = 0;
bool g_skip = false;  // this frame goes unmeasured
double g_base = 0;  // usual frame GPU time, ms
Sig g_sig[kSigs];
uint8_t g_kind = kNone;
uintptr_t g_key = 0, g_rtv = 0, g_dsv = 0, g_cs = 0;
uint64_t g_freq = 0;

uint64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(t.QuadPart);
}

void describe(ID3D11Resource* r, Seg& s) {
    if (!r) return;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    s.dim = static_cast<uint8_t>(dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d;
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        s.w = d.Width, s.h = d.Height, s.d = d.ArraySize, s.fmt = static_cast<uint16_t>(d.Format);
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d;
        static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
        s.w = d.Width, s.h = d.Height, s.d = d.Depth, s.fmt = static_cast<uint16_t>(d.Format);
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d;
        static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        s.w = d.ByteWidth;
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
        D3D11_TEXTURE1D_DESC d;
        static_cast<ID3D11Texture1D*>(r)->GetDesc(&d);
        s.w = d.Width, s.d = d.ArraySize, s.fmt = static_cast<uint16_t>(d.Format);
    }
}

void describe_view(ID3D11View* v, Seg& s) {
    if (!v) return;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    describe(r, s);
    if (r) r->Release();
}

void label(ID3D11DeviceContext* ctx, uint8_t kind, ID3D11Resource* dst, Seg& s) {
    if (kind == kDrawKind) {
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        ctx->OMGetRenderTargets(1, &rtv, &dsv);
        describe_view(rtv ? static_cast<ID3D11View*>(rtv) : dsv, s);
        s.depth = !rtv && dsv;
        if (rtv) rtv->Release();
        if (dsv) dsv->Release();
    } else if (kind == kCompute) {
        ID3D11UnorderedAccessView* uav = nullptr;
        ctx->CSGetUnorderedAccessViews(0, 1, &uav);
        describe_view(uav, s);
        if (uav) uav->Release();
    } else {
        describe(dst, s);
    }
}

bool try_read(Frame& f);

// Before a call that does GPU work: a new pass starts when the kind or the
// bound target changes. False when the call is not profiled.
void work(ID3D11DeviceContext* ctx, uint8_t kind, uintptr_t key, ID3D11Resource* dst = nullptr) {
    if (!g_active || ctx != g_imm) return;
    const DWORD tid = GetCurrentThreadId();
    if (tid != g_tid) return;
    Frame& f = g_fr[g_cur];
    if (!f.open) {
        if (g_skip) return;
        // The oldest frame's times are not back yet (a slow GPU frame is the
        // one worth keeping): this frame goes unmeasured instead.
        if (f.pending && !try_read(f)) {
            g_skip = true;
            ++g_skipped;
            return;
        }
        f.overflow = false;
        f.n = 0;
        ctx->Begin(f.disjoint);
        f.open = true;
        g_kind = kNone;
    }
    if (f.n > 0 && (f.n == kMaxSeg || (kind == g_kind && key == g_key))) {
        f.overflow |= f.n == kMaxSeg && !(kind == g_kind && key == g_key);
        ++f.seg[f.n - 1].calls;
        return;
    }
    ctx->End(f.ts[f.n]);
    Seg& s = f.seg[f.n++];
    s = {};
    s.cpu = qpc();
    s.kind = kind;
    s.calls = 1;
    label(ctx, kind, dst, s);
    g_kind = kind;
    g_key = key;
}

uintptr_t draw_key() { return g_rtv ^ (g_dsv << 1); }

uint64_t sig_key(const Seg& s, uint32_t nth) {
    uint64_t k = 1469598103934665603ull;
    for (const uint64_t v : {uint64_t{s.kind}, uint64_t{s.w}, uint64_t{s.h}, uint64_t{s.d}, uint64_t{s.fmt},
                             uint64_t{s.dim}, uint64_t{s.depth}, uint64_t{nth}})
        k = (k ^ v) * 1099511628211ull;
    return k | 1;
}

Sig* sig_find(uint64_t key) {
    for (uint32_t i = static_cast<uint32_t>(key) % kSigs, n = 0; n < kSigs; ++n, i = (i + 1) % kSigs) {
        if (g_sig[i].key == key) return &g_sig[i];
        if (!g_sig[i].key) {
            g_sig[i].key = key;
            return &g_sig[i];
        }
    }
    return nullptr;  // table full: the pass has no usual time
}

void describe_text(const Seg& s, char* out, size_t size) {
    if (s.dim == D3D11_RESOURCE_DIMENSION_BUFFER)
        wsprintfA(out, "%s buffer %u bytes", kKindName[s.kind], s.w);
    else if (s.dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
        wsprintfA(out, "%s 3D %ux%ux%u fmt %u", kKindName[s.kind], s.w, s.h, s.d, s.fmt);
    else if (s.dim)
        wsprintfA(out, "%s %s%ux%u%s fmt %u", kKindName[s.kind], s.depth ? "depth " : "", s.w, s.h,
                  s.d > 1 ? " array" : "", s.fmt);
    else
        wsprintfA(out, "%s (no target)", kKindName[s.kind]);
    (void)size;
}

// One frame's timestamps came back: compare each pass with its usual time.
void analyze(const Frame& f, const double* ms) {
    double total = 0;
    for (int i = 0; i < f.n; ++i) total += ms[i];
    ++g_read;
    const bool warm = g_read > kWarmup;
    const bool slow = warm && total > g_base * 1.6 && total > g_base + 6.0;
    // Excess over the usual time per pass; the nth pass of the same shape in
    // the frame is its own signature.
    struct Top {
        int i;
        double excess;
        float usual;
        bool fresh;
    } top[6] = {};
    int ntop = 0;
    uint32_t nth[64] = {};
    for (int i = 0; i < f.n; ++i) {
        const Seg& s = f.seg[i];
        const uint32_t h = static_cast<uint32_t>(sig_key(s, 0)) % 64;
        Sig* g = sig_find(sig_key(s, nth[h]++));
        if (!g) continue;
        if (slow) {
            const bool fresh = g->seen < 10;
            const double excess = ms[i] - (fresh ? 0.0 : g->usual);
            if (ntop == 6 && excess <= top[5].excess) continue;
            int at = ntop < 6 ? ntop++ : 5;
            while (at > 0 && top[at - 1].excess < excess) {
                top[at] = top[at - 1];
                --at;
            }
            top[at] = {i, excess, g->usual, fresh};
        } else {
            g->usual = g->seen ? g->usual * 0.9f + static_cast<float>(ms[i]) * 0.1f : static_cast<float>(ms[i]);
            ++g->seen;
        }
    }
    if (!slow) {
        g_base = g_read == 1 ? total : g_base * 0.95 + total * 0.05;
        return;
    }
    g_base = g_base * 0.99 + total * 0.01;  // a scene that stays heavier becomes the usual
    if (++g_slow > kMaxSlowLogs) return;
    logf("pass profile: frame %llu gpu %.1f ms (usual %.1f), %d passes%s", static_cast<unsigned long long>(f.index),
         total, g_base, f.n, f.overflow ? " (more joined the last)" : "");
    for (int t = 0; t < ntop && (t == 0 || top[t].excess >= 0.1); ++t) {
        const Seg& s = f.seg[top[t].i];
        const uint64_t next = top[t].i + 1 < f.n ? f.seg[top[t].i + 1].cpu : f.cpu_end;
        char what[96];
        describe_text(s, what, sizeof what);
        logf("pass profile:   +%.1f ms  pass %d %s, %.2f ms (usual %s%.2f), %u calls, cpu %.2f ms", top[t].excess,
             top[t].i, what, ms[top[t].i], top[t].fresh ? "new " : "", top[t].fresh ? 0.0 : top[t].usual, s.calls,
             static_cast<double>(next - s.cpu) * 1000.0 / static_cast<double>(g_freq));
    }
}

bool try_read(Frame& f) {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    if (g_imm->GetData(f.disjoint, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    f.pending = false;
    if (dj.Disjoint || !dj.Frequency) return true;
    uint64_t t[kMaxSeg + 1];
    for (int i = 0; i <= f.n; ++i)
        if (g_imm->GetData(f.ts[i], &t[i], sizeof t[i], D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return true;
    double ms[kMaxSeg];
    for (int i = 0; i < f.n; ++i)
        ms[i] = t[i + 1] >= t[i] ? static_cast<double>(t[i + 1] - t[i]) * 1000.0 / static_cast<double>(dj.Frequency) : 0;
    analyze(f, ms);
    return true;
}

template <class F>
F orig(const VtHook& h, void* self) {
    return reinterpret_cast<F>(vt_orig(h, self));
}

void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext*, UINT, UINT, INT);
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext*, UINT, UINT);
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
void STDMETHODCALLTYPE hk_SetTargets(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
void STDMETHODCALLTYPE hk_SetTargetsUav(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                        ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*,
                                        const UINT*);
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext*, UINT, UINT, UINT);
void STDMETHODCALLTYPE hk_DispatchIndirect(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
void STDMETHODCALLTYPE hk_CopyRegion(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*,
                                     UINT, const D3D11_BOX*);
void STDMETHODCALLTYPE hk_CopyResource(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
void STDMETHODCALLTYPE hk_Update(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT,
                                 UINT);
void STDMETHODCALLTYPE hk_GenMips(ID3D11DeviceContext*, ID3D11ShaderResourceView*);
void STDMETHODCALLTYPE hk_Resolve(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
void STDMETHODCALLTYPE hk_CsSetShader(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT);

VtHook g_h_draw_indexed = {kDrawIndexed, reinterpret_cast<void*>(&hk_DrawIndexed), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw = {kDraw, reinterpret_cast<void*>(&hk_Draw), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_inst = {kDrawIndexedInstanced, reinterpret_cast<void*>(&hk_DrawIndexedInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_inst = {kDrawInstanced, reinterpret_cast<void*>(&hk_DrawInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_targets = {kSetTargets, reinterpret_cast<void*>(&hk_SetTargets), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_targets_uav = {kSetTargetsUav, reinterpret_cast<void*>(&hk_SetTargetsUav), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_ind = {kDrawIndexedIndirect, reinterpret_cast<void*>(&hk_DrawIndexedIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_ind = {kDrawIndirect, reinterpret_cast<void*>(&hk_DrawIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_dispatch = {kDispatch, reinterpret_cast<void*>(&hk_Dispatch), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_dispatch_ind = {kDispatchIndirect, reinterpret_cast<void*>(&hk_DispatchIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_copy_region = {kCopyRegion, reinterpret_cast<void*>(&hk_CopyRegion), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_copy_res = {kCopyResource, reinterpret_cast<void*>(&hk_CopyResource), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_update = {kUpdate, reinterpret_cast<void*>(&hk_Update), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_gen_mips = {kGenMips, reinterpret_cast<void*>(&hk_GenMips), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_resolve = {kResolve, reinterpret_cast<void*>(&hk_Resolve), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_cs = {kCsSetShader, reinterpret_cast<void*>(&hk_CsSetShader), 0, {}, {}, nullptr, nullptr, false};

void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_DrawIndexed)>(g_h_draw_indexed, c)(c, a, b, d);
}
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* c, UINT a, UINT b) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_Draw)>(g_h_draw, c)(c, a, b);
}
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_DrawIndexedInstanced)>(g_h_draw_indexed_inst, c)(c, a, b, d, e, f);
}
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_DrawInstanced)>(g_h_draw_inst, c)(c, a, b, d, e);
}
void STDMETHODCALLTYPE hk_SetTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                                     ID3D11DepthStencilView* dsv) {
    if (c == g_imm) {
        g_rtv = n && rtv ? reinterpret_cast<uintptr_t>(rtv[0]) : 0;
        g_dsv = reinterpret_cast<uintptr_t>(dsv);
    }
    orig<decltype(&hk_SetTargets)>(g_h_targets, c)(c, n, rtv, dsv);
}
void STDMETHODCALLTYPE hk_SetTargetsUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                                        ID3D11DepthStencilView* dsv, UINT us, UINT un,
                                        ID3D11UnorderedAccessView* const* uav, const UINT* counts) {
    if (c == g_imm && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        g_rtv = n && rtv ? reinterpret_cast<uintptr_t>(rtv[0]) : 0;
        g_dsv = reinterpret_cast<uintptr_t>(dsv);
    }
    orig<decltype(&hk_SetTargetsUav)>(g_h_targets_uav, c)(c, n, rtv, dsv, us, un, uav, counts);
}
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_DrawIndexedIndirect)>(g_h_draw_indexed_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    work(c, kDrawKind, draw_key());
    orig<decltype(&hk_DrawIndirect)>(g_h_draw_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    work(c, kCompute, g_cs);
    orig<decltype(&hk_Dispatch)>(g_h_dispatch, c)(c, x, y, z);
}
void STDMETHODCALLTYPE hk_DispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    work(c, kCompute, g_cs);
    orig<decltype(&hk_DispatchIndirect)>(g_h_dispatch_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_CopyRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z,
                                     ID3D11Resource* src, UINT ss, const D3D11_BOX* box) {
    work(c, kCopy, 0, dst);
    orig<decltype(&hk_CopyRegion)>(g_h_copy_region, c)(c, dst, ds, x, y, z, src, ss, box);
}
void STDMETHODCALLTYPE hk_CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    work(c, kCopy, 0, dst);
    orig<decltype(&hk_CopyResource)>(g_h_copy_res, c)(c, dst, src);
}
void STDMETHODCALLTYPE hk_Update(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box,
                                 const void* data, UINT rp, UINT dp) {
    work(c, kCopy, 0, dst);
    orig<decltype(&hk_Update)>(g_h_update, c)(c, dst, sub, box, data, rp, dp);
}
void STDMETHODCALLTYPE hk_GenMips(ID3D11DeviceContext* c, ID3D11ShaderResourceView* srv) {
    if (c == g_imm && srv) {
        ID3D11Resource* r = nullptr;
        srv->GetResource(&r);
        work(c, kMips, reinterpret_cast<uintptr_t>(srv), r);
        if (r) r->Release();
    }
    orig<decltype(&hk_GenMips)>(g_h_gen_mips, c)(c, srv);
}
void STDMETHODCALLTYPE hk_Resolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss,
                                  DXGI_FORMAT fmt) {
    work(c, kCopy, 0, dst);
    orig<decltype(&hk_Resolve)>(g_h_resolve, c)(c, dst, ds, src, ss, fmt);
}
void STDMETHODCALLTYPE hk_CsSetShader(ID3D11DeviceContext* c, ID3D11ComputeShader* cs, ID3D11ClassInstance* const* ci,
                                      UINT n) {
    if (c == g_imm) g_cs = reinterpret_cast<uintptr_t>(cs);
    orig<decltype(&hk_CsSetShader)>(g_h_cs, c)(c, cs, ci, n);
}

VtHook* const kHooks[] = {&g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst, &g_h_targets,
                          &g_h_targets_uav, &g_h_draw_indexed_ind, &g_h_draw_ind, &g_h_dispatch, &g_h_dispatch_ind,
                          &g_h_copy_region, &g_h_copy_res, &g_h_update, &g_h_gen_mips, &g_h_resolve, &g_h_cs};

bool setup(IDXGISwapChain* chain) {
    ID3D11Device* dev = nullptr;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    bool ok = true;
    for (Frame& f : g_fr) {
        D3D11_QUERY_DESC q = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        ok = ok && SUCCEEDED(dev->CreateQuery(&q, &f.disjoint));
        q.Query = D3D11_QUERY_TIMESTAMP;
        for (ID3D11Query*& t : f.ts) ok = ok && SUCCEEDED(dev->CreateQuery(&q, &t));
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    dev->Release();
    if (!ok || !ctx) {
        if (ctx) ctx->Release();
        return false;
    }
    for (VtHook* h : kHooks) ok = vt_hook(*h, ctx, true) && ok;
    g_imm = ctx;
    ctx->Release();  // the device keeps it; only compared and used on its own thread
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    g_freq = static_cast<uint64_t>(fq.QuadPart);
    return ok;
}
}  // namespace

void passprof_after_present() {
    if (!g_active || !g_imm) return;
    // DXGI's Present may write the runtime's own methods back into the
    // immediate context's vtable.
    bool ok = true;
    for (VtHook* h : kHooks) ok = vt_rehook(*h, g_imm) && ok;
    static bool s_logged = false;
    if (!ok && !s_logged) {
        s_logged = true;
        logf("pass profile: some context methods are hooked over by another module; their work joins the pass before");
    }
}

void passprof_present(IDXGISwapChain* chain) {
    if (!config().gpu_pass_profile || g_failed) return;
    if (!g_active) {
        g_failed = !setup(chain);
        g_active = !g_failed;
        logf("pass profile: %s", g_active ? "on (diagnostics: a GPU timestamp per pass)" : "off, no D3D11 device or hooks");
        return;
    }
    Frame& f = g_fr[g_cur];
    const DWORD tid = GetCurrentThreadId();
    if (tid != g_tid) {
        // Presents moved to another thread (a loading screen's, say): the open
        // frame is closed unread and measuring follows the new thread.
        static int s_moves = 0;
        if (g_tid && ++s_moves <= 5) logf("pass profile: presents moved to thread %lu", tid);
        if (f.open) {
            g_imm->End(f.ts[f.n]);
            g_imm->End(f.disjoint);
            f.open = f.pending = false;
        }
        g_skip = false;
        g_tid = tid;
        return;
    }
    if (g_skip) {
        g_skip = false;
    } else if (f.open) {
        g_imm->End(f.ts[f.n]);
        g_imm->End(f.disjoint);
        f.open = false;
        f.pending = true;
        f.index = ++g_frames;
        f.cpu_end = qpc();
        g_cur = (g_cur + 1) % kFrames;
        if (g_frames % 3600 == 0)
            logf("pass profile: %llu frames measured, %llu read, %llu left unmeasured, %llu slow, usual %.1f ms",
                 static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(g_read),
                 static_cast<unsigned long long>(g_skipped), static_cast<unsigned long long>(g_slow), g_base);
    }
    // Oldest first; stop at the first frame the GPU has not finished.
    for (int i = 0; i < kFrames; ++i) {
        Frame& r = g_fr[(g_cur + i) % kFrames];
        if (r.pending && !r.open && !try_read(r)) break;
    }
}
}  // namespace tessera
