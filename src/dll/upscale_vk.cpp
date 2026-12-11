// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 under DXVK, the D3D11 layer's side (see vk_upscale.h for the frame's path).
#include "upscale_vk.h"

#include <windows.h>
#include <d3d11_3.h>
#include <d3dcompiler.h>

#include <cstdint>

#include "config.h"
#include "log.h"
#include "vk_upscale.h"

namespace tessera::upvk {
#if defined(_WIN64)
namespace {
// DXVK's interop interface of a texture (dxgi_interfaces.h, zlib licence): the Vulkan image behind it.
MIDL_INTERFACE("5546cf8c-77e7-4341-b05d-8d4d5000e77d")
IDXGIVkInteropSurface : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDevice(IUnknown** device) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(uint64_t* image, int32_t* layout, void* info) = 0;
};

// DXVK's interop interface of the device: its Vulkan instance, physical device and device.
MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09323")
IDXGIVkInteropDevice : public IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(void** instance, void** phys, void** device) = 0;
};

template <class T>
void release_ptr(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

int g_backend = 0;
bool g_tried = false, g_ok = false;
const vkup::Api* g_api = nullptr;
ID3D11Device* g_dev = nullptr;  // not owned
ID3D11Texture2D* g_marker = nullptr;  // 1x1 R32_FLOAT, written from g_depth: DXVK can't move that copy ahead
uint64_t g_marker_image = 0;
void *g_vk_instance = nullptr, *g_vk_phys = nullptr;
ID3D11Texture2D *g_color = nullptr, *g_depth = nullptr;
ID3D11UnorderedAccessView* g_depth_uav = nullptr;
ID3D11ComputeShader* g_depth_cs = nullptr;
HANDLE g_event = nullptr;  // for Flush1, which DXVK never skips with an event; never waited on
struct Known {
    ID3D11Resource* res;  // a reference of ours: the address and the image are not reused while known
    vkup::Image img;
};
Known g_known[4];  // the last image of each input slot
uint32_t g_next_id = 0;
LARGE_INTEGER g_last = {};

// Textures we stopped using, released kHoldFrames frames later: DXVK frees an image once its own command
// lists that use it are done, and our command buffer runs after the last of them.
constexpr uint32_t kHoldFrames = 10;  // the Vulkan layer keeps at most 8 command buffers in flight
struct Held {
    ID3D11Resource* res;
    uint32_t frame;
};
Held g_held[16];
uint32_t g_frame = 0;

void hold(ID3D11Resource* r) {
    if (!r) return;
    Held* slot = &g_held[0];
    for (Held& h : g_held) {
        if (!h.res) {
            slot = &h;
            break;
        }
        if (h.frame < slot->frame) slot = &h;
    }
    if (slot->res) slot->res->Release();  // full: the oldest goes now (only after many changes within a few frames)
    *slot = {r, g_frame};
}

void release_held(bool all) {
    for (Held& h : g_held)
        if (h.res && (all || g_frame - h.frame >= kHoldFrames)) {
            h.res->Release();
            h = {};
        }
}

const char* name() { return g_backend == vkup::kDlss ? "DLSS" : g_backend == vkup::kFsr ? "FSR" : "XeSS"; }

// Asked every frame (one QueryInterface): DXVK may give a texture another image.
bool image_of(ID3D11Resource* r, Known& k) {
    if (!r) return false;
    IDXGIVkInteropSurface* s = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(IDXGIVkInteropSurface), reinterpret_cast<void**>(&s)))) return false;
    uint64_t image = 0;
    int32_t layout = 0;
    const HRESULT hr = s->GetVulkanImageInfo(&image, &layout, nullptr);
    s->Release();
    if (FAILED(hr) || !image) return false;
    if (k.res == r && k.img.image == image) {
        k.img.layout = layout;
        return true;
    }
    ID3D11Texture2D* t = nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&t)))) {
        t->GetDesc(&d);
        t->Release();
    }
    // The Vulkan formats of the DXGI formats the upscalers take here.
    int32_t fmt = 0;
    switch (d.Format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: fmt = 97; break;
        case DXGI_FORMAT_R16G16_FLOAT: fmt = 83; break;
        case DXGI_FORMAT_R32_FLOAT: fmt = 100; break;
        case DXGI_FORMAT_R11G11B10_FLOAT: fmt = 122; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: fmt = 37; break;
        default: logf("upscaler (DXVK): input format %d not taken", d.Format); return false;
    }
    r->AddRef();
    hold(k.res);
    k.res = r;
    k.img = {image, fmt, layout, d.Width, d.Height, ++g_next_id};
    return true;
}

bool make_tex(UINT w, UINT h, DXGI_FORMAT f, UINT bind, ID3D11Texture2D** out) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.Format = f;
    d.SampleDesc.Count = 1, d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = bind;
    return SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, out));
}

bool make_depth_cs() {
    static const char kSrc[] = R"(
Texture2D<float> Depth : register(t0);
RWTexture2D<float> Out : register(u0);
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) { Out[id] = Depth[id]; }
)";
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3DBlob* code = nullptr;
    const bool ok = compile &&
                    SUCCEEDED(compile(kSrc, sizeof kSrc - 1, "tessera_depth", nullptr, nullptr, "main", "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)) &&
                    SUCCEEDED(g_dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_depth_cs));
    release_ptr(code);
    return ok;
}

// The colour (copied: its layout is then ours) and the depth (R32_FLOAT) at the colour's size.
bool inputs_for(ID3D11Resource* color) {
    ID3D11Texture2D* t = nullptr;
    if (FAILED(color->QueryInterface(IID_PPV_ARGS(&t)))) return false;
    D3D11_TEXTURE2D_DESC c = {};
    t->GetDesc(&c);
    t->Release();
    D3D11_TEXTURE2D_DESC have = {};
    if (g_color) g_color->GetDesc(&have);
    if (g_color && have.Width == c.Width && have.Height == c.Height && have.Format == c.Format) return true;
    release_ptr(g_color);  // g_known keeps the old ones until hold() lets them go
    release_ptr(g_depth_uav);
    release_ptr(g_depth);
    constexpr UINT kUavSrv = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    return make_tex(c.Width, c.Height, c.Format, kUavSrv, &g_color) &&
           make_tex(c.Width, c.Height, DXGI_FORMAT_R32_FLOAT, kUavSrv, &g_depth) &&
           SUCCEEDED(g_dev->CreateUnorderedAccessView(g_depth, nullptr, &g_depth_uav));
}
}  // namespace

bool init(ID3D11Device* dev, int backend) {
    if (g_tried) {
        // Another upscaler chosen while the game runs (reset): our textures stay, the Vulkan layer remakes
        // its upscaler for the new backend at the next configure.
        if (g_ok && dev == g_dev && backend != g_backend) {
            g_backend = backend;
            logf("upscaler: %s ready (DXVK, Vulkan backend)", name());
        }
        return g_ok && dev == g_dev;
    }
    g_tried = true;
    g_backend = backend;
    g_dev = dev;
    HMODULE layer = GetModuleHandleW(L"tessera_vklayer.dll");
    using GetApi = const vkup::Api* (*)();
    const auto get = layer ? reinterpret_cast<GetApi>(GetProcAddress(layer, "TesseraVkUpscale")) : nullptr;
    g_api = get ? get() : nullptr;
    if (!g_api || g_api->size != sizeof(vkup::Api) || g_api->version != vkup::kApiVersion) {
        logf("upscaler: %s on DXVK needs Tessera's Vulkan layer (%s); the game keeps its TAA", name(),
             layer ? "a different build" : "not loaded");
        g_api = nullptr;
        return false;
    }
    if (!(g_api->state() & vkup::kDevice)) {
        logf("upscaler: Tessera's Vulkan layer has no DXVK device; the game keeps its TAA");
        return false;
    }
    constexpr UINT kSrv = D3D11_BIND_SHADER_RESOURCE;
    Known m = {};
    g_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_ok = g_event && make_tex(1, 1, DXGI_FORMAT_R32_FLOAT, kSrv, &g_marker) && image_of(g_marker, m) && make_depth_cs();
    g_marker_image = m.img.image;
    release_ptr(m.res);
    IDXGIVkInteropDevice* idev = nullptr;
    if (g_ok && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIVkInteropDevice), reinterpret_cast<void**>(&idev)))) {
        void* vk_dev = nullptr;
        idev->GetVulkanHandles(&g_vk_instance, &g_vk_phys, &vk_dev);
        idev->Release();
    }
    g_ok = g_ok && g_vk_instance && g_vk_phys;
    if (!g_ok) logf("upscaler: %s on DXVK: marker, depth shader or DXVK interop missing; the game keeps its TAA", name());
    else logf("upscaler: %s ready (DXVK, Vulkan backend)", name());
    return g_ok;
}

bool prepare(ID3D11DeviceContext*, unsigned max_render_w, unsigned max_render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted) {
    if (!g_ok) return false;
    return g_api->configure(g_backend, g_backend == vkup::kDlss ? config().upscaler_preset : 0, max_render_w, max_render_h, out_w, out_h,
                            depth_inverted ? 0u : vkup::kStandardDepth, g_marker_image, g_vk_instance, g_vk_phys) &&
           (g_api->state() & (vkup::kReady | vkup::kFailed)) == vkup::kReady;  // XeSS: false while it builds
}

bool evaluate(ID3D11DeviceContext* ctx, const ngx::Inputs& in) {
    if (!g_ok || !in.color || !in.motion || !in.output || !in.depth_srv) return false;
    if (g_api->state() & vkup::kFailed) {
        static bool s_logged = false;
        if (!s_logged) logf("upscaler: %s failed on DXVK; the game keeps its TAA", name());
        s_logged = true;
        return false;
    }
    ID3D11DeviceContext3* ctx3 = nullptr;
    if (!inputs_for(in.color) || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx3)))) return false;
    vkup::Request q = {};
    if (!image_of(g_color, g_known[0]) || !image_of(in.motion, g_known[1]) || !image_of(g_depth, g_known[2]) ||
        !image_of(in.output, g_known[3])) {
        ctx3->Release();
        return false;
    }
    q.color = g_known[0].img, q.motion = g_known[1].img, q.depth = g_known[2].img, q.output = g_known[3].img;
    q.render_w = in.render_w, q.render_h = in.render_h;
    q.jitter_x = in.jitter_x, q.jitter_y = in.jitter_y;
    q.reset = in.reset ? 1u : 0u;
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    ++g_frame;
    release_held(false);
    q.frame_ms = g_last.QuadPart ? static_cast<float>(static_cast<double>(now.QuadPart - g_last.QuadPart) * 1000.0 /
                                                      static_cast<double>(fq.QuadPart))
                                 : 16.7f;
    g_last = now;
    // Queued before the marker copy is recorded: DXVK's command thread takes it at that copy.
    if (!g_api->push(&q)) {
        ctx3->Release();
        return false;
    }
    ctx->CopyResource(g_color, in.color);
    ctx->CSSetShader(g_depth_cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &in.depth_srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &g_depth_uav, nullptr);
    ctx->Dispatch((in.render_w + 7) / 8, (in.render_h + 7) / 8, 1);
    ID3D11UnorderedAccessView* no_uav = nullptr;
    ID3D11ShaderResourceView* no_srv = nullptr;
    ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
    ctx->CSSetShaderResources(0, 1, &no_srv);
    // From the depth just written: a copy whose source this command list uses stays in it, after the inputs
    // (a copy between resources the list never touched may go to DXVK's earlier transfer submission).
    const D3D11_BOX px = {0, 0, 0, 1, 1, 1};
    ctx->CopySubresourceRegion(g_marker, 0, 0, 0, 0, g_depth, 0, &px);
    // DXVK's command buffer ends here; the Vulkan layer's upscaler follows it on the same queue.
    ctx3->Flush1(D3D11_CONTEXT_TYPE_ALL, g_event);
    ctx3->Release();
    return true;
}

unsigned runs() { return g_api ? g_api->runs() : 0; }

void release() {
    release_ptr(g_marker);
    release_ptr(g_color);
    release_ptr(g_depth_uav);
    release_ptr(g_depth);
    release_ptr(g_depth_cs);
    for (Known& k : g_known) {
        release_ptr(k.res);
        k = {};
    }
    release_held(true);
    if (g_event) CloseHandle(g_event);
    g_event = nullptr;
    g_ok = false;  // the Vulkan layer keeps its upscaler until DXVK's device goes
}

// Nothing goes: the textures the Vulkan layer may still read stay ours (they change only through
// release_held's delay), and init takes the new backend.
void reset() {}
#else
bool init(ID3D11Device*, int) {
    logf("upscaler: on DXVK the upscalers need a 64-bit game");
    return false;
}
bool prepare(ID3D11DeviceContext*, unsigned, unsigned, unsigned, unsigned, bool) { return false; }
bool evaluate(ID3D11DeviceContext*, const ngx::Inputs&) { return false; }
unsigned runs() { return 0; }
void release() {}
void reset() {}
#endif
}  // namespace tessera::upvk
