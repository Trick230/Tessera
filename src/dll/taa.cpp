// SPDX-License-Identifier: GPL-3.0-or-later
// Q2 step 1: TAA probe (taa_probe=1, diagnostics only; it reads constant
// buffers back with a CPU wait in the sampled frames). Everything runs on
// the immediate context; deferred contexts pass straight through.
#include "taa.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "config.h"
#include "log.h"
#include "vtable.h"

namespace tessera {
namespace {
// ID3D11DeviceContext vtable slots (SDK declaration order).
constexpr int kPsSetShader = 9, kDrawIndexed = 12, kDraw = 13, kDrawIndexedInstanced = 20, kDrawInstanced = 21;
constexpr int kDrawIndexedIndirect = 39, kDrawIndirect = 40;

constexpr uint32_t kPsCap = 1u << 16;  // pixel shader objects remembered (open addressing)
constexpr int kMaxTaa = 8;             // hashes from taa_probe_ps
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
        _snprintf_s(out, size, _TRUNCATE, "%08x buffer %u bytes", short_ptr(r), d.ByteWidth);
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

int g_calls_other = 0;  // draws through the hooks from another context

void on_draw(ID3D11DeviceContext* ctx) {
    if (!g_active) return;
    if (ctx != g_imm) {
        ++g_calls_other;
        return;
    }
    ++g_draw_index;
    const uint64_t h = ps_hash(g_bound_ps);
    if (h && is_taa(h)) {
        ++g_taa_draws;
        if (!g_first_taa) {
            g_first_taa = g_frame + 1;  // 0 means none yet: counted from the next frame
            logf("taa probe: first TAA draw at frame %llu", static_cast<unsigned long long>(g_frame));
        }
        if (g_capture) {
            log_taa(ctx, h);
            g_after = true;
        }
    } else if (g_capture && g_after) {
        log_after(ctx, h);
    }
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

VtHook g_h_ps = {kPsSetShader, reinterpret_cast<void*>(&hk_PsSetShader), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed = {kDrawIndexed, reinterpret_cast<void*>(&hk_DrawIndexed), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw = {kDraw, reinterpret_cast<void*>(&hk_Draw), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_inst = {kDrawIndexedInstanced, reinterpret_cast<void*>(&hk_DrawIndexedInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_inst = {kDrawInstanced, reinterpret_cast<void*>(&hk_DrawInstanced), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_indexed_ind = {kDrawIndexedIndirect, reinterpret_cast<void*>(&hk_DrawIndexedIndirect), 0, {}, {}, nullptr, nullptr, false};
VtHook g_h_draw_ind = {kDrawIndirect, reinterpret_cast<void*>(&hk_DrawIndirect), 0, {}, {}, nullptr, nullptr, false};

int g_ps_sets = 0, g_repatches = 0;  // per frame: PSSetShader calls, draw hooks put back there
bool g_repatch_failed = false;       // this frame: another hook holds the slots, stop trying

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
}
void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) {
    on_draw(c);
    orig<decltype(&hk_DrawIndexed)>(g_h_draw_indexed, c)(c, a, b, d);
}
void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* c, UINT a, UINT b) {
    on_draw(c);
    orig<decltype(&hk_Draw)>(g_h_draw, c)(c, a, b);
}
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) {
    on_draw(c);
    orig<decltype(&hk_DrawIndexedInstanced)>(g_h_draw_indexed_inst, c)(c, a, b, d, e, f);
}
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) {
    on_draw(c);
    orig<decltype(&hk_DrawInstanced)>(g_h_draw_inst, c)(c, a, b, d, e);
}
void STDMETHODCALLTYPE hk_DrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    on_draw(c);
    orig<decltype(&hk_DrawIndexedIndirect)>(g_h_draw_indexed_ind, c)(c, b, o);
}
void STDMETHODCALLTYPE hk_DrawIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o) {
    on_draw(c);
    orig<decltype(&hk_DrawIndirect)>(g_h_draw_ind, c)(c, b, o);
}

VtHook* const kHooks[] = {&g_h_ps, &g_h_draw_indexed, &g_h_draw, &g_h_draw_indexed_inst, &g_h_draw_inst,
                          &g_h_draw_indexed_ind, &g_h_draw_ind};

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
    const char* s = config().taa_probe_ps;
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
    if (!config().taa_probe || !ps) return;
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
    if (!config().taa_probe || g_failed) return;
    g_presented = false;
    ID3D11DeviceContext* const ctx = chain_context(chain);
    if (!g_active) {
        parse_hashes();
        g_failed = g_ntaa == 0 || !ctx || !setup(ctx);
        g_active = !g_failed;
        logf("taa probe: %s (%d shader hashes)", g_active ? "on (diagnostics)" : "off, no hashes, device or hooks",
             g_ntaa);
        g_presented = g_active;
        return;
    }
    if (!ctx) return;
    if (ctx != g_imm) {
        // Presents now come from another device (the game made a new one).
        logf("taa probe: presents from another device, hooking its context");
        setup(ctx);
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
    g_calls_other = g_ps_sets = g_repatches = 0;
    g_repatch_failed = false;
    ++g_frame;
    g_capture = false;
    if (g_first_taa)
        if (g_frame >= g_first_taa + 300) {
            const uint64_t d = g_frame - g_first_taa - 300;
            g_capture = d % kEvery < 2 && d / kEvery < kPairs;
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
