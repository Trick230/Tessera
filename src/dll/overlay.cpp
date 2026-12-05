// SPDX-License-Identifier: GPL-3.0-or-later
// D6 on-screen display: see overlay.h.
#include "overlay.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "config.h"
#include "log.h"
#include "pacing.h"

namespace tessera {
namespace overlay {
namespace {
// The box at scale 1; scaled by whole steps with the back buffer's height.
constexpr int kW = 160, kH = 50;
constexpr int kPad = 4;
constexpr int kGraphX = kPad, kGraphY = 15, kGraphW = kW - 2 * kPad, kGraphH = kH - kGraphY - kPad;

enum Ink : uint8_t { kBack, kText, kLine, kSpike, kGrid, kInks };
// sRGB 8-bit colours: near black, near white, green, orange, dark grey.
constexpr uint8_t kRgb[kInks][3] = {{16, 16, 16}, {236, 236, 236}, {120, 208, 120}, {255, 120, 64}, {56, 56, 56}};

// 5x7 glyphs, one byte a row, bit 4 the left column.
struct Glyph {
    char c;
    uint8_t rows[7];
};
constexpr Glyph kFont[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}}, {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}}, {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}}, {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}}, {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}}, {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'.', {0, 0, 0, 0, 0, 0x0C, 0x0C}},                {'-', {0, 0, 0, 0x1F, 0, 0, 0}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}}, {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}}, {'m', {0, 0, 0x1A, 0x15, 0x15, 0x11, 0x11}},
    {'s', {0, 0, 0x0E, 0x10, 0x0E, 0x01, 0x1E}},
};

uint8_t g_img[kH][kW];  // ink per pixel at scale 1
int g_scale = 1;

// Frame times of the main chain, in microseconds.
constexpr int kRing = 256;
uint32_t g_ring[kRing];
int g_count = 0, g_at = 0;
int64_t g_last = 0;
int64_t g_freq = 0;
// Text, refreshed twice a second from the frames since the last refresh.
int64_t g_text_at = 0;
int g_text_frames = 0;
char g_fps[16] = "-", g_ms[16] = "-";
uint32_t g_avg_us = 16667;
bool g_visible = true;
bool g_key_down = false;

void put_text(int x, int y, const char* s) {
    for (; *s; ++s, x += 6) {
        for (const Glyph& g : kFont) {
            if (g.c != *s) continue;
            for (int r = 0; r < 7; ++r)
                for (int c = 0; c < 5; ++c)
                    if (g.rows[r] & (0x10 >> c) && x + c < kW && y + r < kH) g_img[y + r][x + c] = kText;
            break;
        }
    }
}

void compose() {
    for (auto& row : g_img)
        for (uint8_t& p : row) p = kBack;
    put_text(kPad, kPad, g_fps);
    const int len = static_cast<int>(strlen(g_ms));
    put_text(kW - kPad - len * 6 + 1, kPad, g_ms);
    // Scale: two and a half average frames tall; frames over twice the
    // average are spikes (the stutters a player notices).
    const double top = (g_avg_us * 2.5 > 10000.0 ? g_avg_us * 2.5 : 10000.0);
    const int mid = kGraphY + kGraphH - 1 - static_cast<int>(g_avg_us / top * (kGraphH - 1));
    for (int x = 0; x < kGraphW; ++x) g_img[mid][kGraphX + x] = kGrid;
    const int n = g_count < kGraphW ? g_count : kGraphW;
    int prev = -1;
    for (int i = 0; i < n; ++i) {
        const uint32_t v = g_ring[(g_at - n + i + kRing) % kRing];
        const double f = v >= top ? 1.0 : v / top;
        const int y = kGraphY + kGraphH - 1 - static_cast<int>(f * (kGraphH - 1));
        const int x = kGraphX + kGraphW - n + i;
        const uint8_t ink = v > 2u * g_avg_us ? kSpike : kLine;
        int a = prev < 0 ? y : prev, b = y;
        if (a > b) {
            const int t = a;
            a = b;
            b = t;
        }
        for (int yy = a; yy <= b; ++yy) g_img[yy][x] = ink;
        prev = y;
    }
}

uint16_t to_half(float f) {  // 0..1, positive only
    if (f <= 0.0f) return 0;
    uint32_t u;
    memcpy(&u, &f, 4);
    const int e = static_cast<int>((u >> 23) & 0xFF) - 127 + 15;
    if (e <= 0) return 0;
    return static_cast<uint16_t>((e << 10) | ((u >> 13) & 0x3FF));
}

float linear(uint8_t v) {
    const float c = v / 255.0f;
    return c <= 0.04045f ? c / 12.92f : static_cast<float>(pow((c + 0.055) / 1.055, 2.4));
}

// SMPTE ST.2084 code (0..1023) for an sRGB value shown at up to 200 nits.
uint32_t pq10(uint8_t v) {
    const double y = linear(v) * 200.0 / 10000.0;
    const double p = pow(y, 0.1593017578125);
    const double e = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
    return static_cast<uint32_t>(e * 1023.0 + 0.5);
}

bool hotkey_pressed() {
    const int key = config().osd_key;
    if (!key) return false;
    const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
    const bool rising = down && !g_key_down;
    g_key_down = down;
    if (!rising) return false;
    const int mods = config().osd_mods;
    auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (((mods & 1) != 0) != held(VK_SHIFT) || ((mods & 2) != 0) != held(VK_CONTROL) ||
        ((mods & 4) != 0) != held(VK_MENU))
        return false;
    // Only while the game has the keyboard.
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
}  // namespace

bool frame(int width, int height, Box& box) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
        g_text_at = now.QuadPart;
    }
    if (g_last) {
        const int64_t d = now.QuadPart - g_last;
        if (d > 0 && d < g_freq) {  // a longer gap (loading, alt-tab) is not a frame
            g_ring[g_at] = static_cast<uint32_t>(d * 1000000 / g_freq);
            g_at = (g_at + 1) % kRing;
            if (g_count < kRing) ++g_count;
            ++g_text_frames;
        }
    }
    g_last = now.QuadPart;
    const int64_t since = now.QuadPart - g_text_at;
    if (since >= g_freq / 2) {
        if (g_text_frames > 0) {
            const double s = static_cast<double>(since) / g_freq;
            g_avg_us = static_cast<uint32_t>(s * 1e6 / g_text_frames);
            snprintf(g_fps, sizeof g_fps, "%d FPS", static_cast<int>(g_text_frames / s + 0.5));
            snprintf(g_ms, sizeof g_ms, "%.1f ms", g_avg_us / 1000.0);
        } else {
            snprintf(g_fps, sizeof g_fps, "-");
            snprintf(g_ms, sizeof g_ms, "-");
        }
        g_text_at = now.QuadPart;
        g_text_frames = 0;
    }
    if (hotkey_pressed()) g_visible = !g_visible;
    if (!g_visible) return false;
    int s = height / 1080;
    s = s < 1 ? 1 : s > 4 ? 4 : s;
    const int w = kW * s, h = kH * s, m = 8 * s;
    if (width < w + 2 * m || height < h + 2 * m) return false;
    const int corner = config().osd_corner;
    box.w = w;
    box.h = h;
    box.x = (corner & 1) ? width - w - m : m;
    box.y = (corner & 2) ? height - h - m : m;
    g_scale = s;
    compose();
    return true;
}

void write(PixelKind kind, void* dst, size_t pitch, bool pq) {
    // The inks change only with the format: kept between frames.
    static uint64_t ink[kInks];
    static int ink_kind = -1;
    const int key = kind * 2 + (pq ? 1 : 0);
    if (ink_kind != key) {
        for (int i = 0; i < kInks; ++i) {
            const uint8_t r = kRgb[i][0], g = kRgb[i][1], b = kRgb[i][2];
            switch (kind) {
                case kRGBA8: ink[i] = r | g << 8 | b << 16 | 0xFFu << 24; break;
                case kBGRA8: ink[i] = b | g << 8 | r << 16 | 0xFFu << 24; break;
                case kRGB10A2:
                    ink[i] = pq ? pq10(r) | pq10(g) << 10 | pq10(b) << 20 | 3u << 30
                                : (r * 1023u / 255u) | (g * 1023u / 255u) << 10 | (b * 1023u / 255u) << 20 | 3u << 30;
                    break;
                case kRGBA16F:
                    ink[i] = static_cast<uint64_t>(to_half(linear(r))) | static_cast<uint64_t>(to_half(linear(g))) << 16 |
                             static_cast<uint64_t>(to_half(linear(b))) << 32 | static_cast<uint64_t>(0x3C00) << 48;
                    break;
                default: return;
            }
        }
        ink_kind = key;
    }
    // Each source row is widened once into `line`, then copied to its `s`
    // rows (no division per pixel, no reads from write-combined memory).
    const int s = g_scale;
    const size_t bpp = kind == kRGBA16F ? 8 : 4;
    const size_t bytes = static_cast<size_t>(kW) * s * bpp;
    uint64_t line[kW * 4];  // kW * scale 4, 8 bytes a pixel at most
    for (int y = 0; y < kH; ++y) {
        const uint8_t* src = g_img[y];
        if (bpp == 8) {
            uint64_t* o = line;
            for (int x = 0; x < kW; ++x)
                for (int k = 0; k < s; ++k) *o++ = ink[src[x]];
        } else {
            uint32_t* o = reinterpret_cast<uint32_t*>(line);
            for (int x = 0; x < kW; ++x)
                for (int k = 0; k < s; ++k) *o++ = static_cast<uint32_t>(ink[src[x]]);
        }
        for (int k = 0; k < s; ++k) memcpy(static_cast<uint8_t*>(dst) + pitch * (static_cast<size_t>(y) * s + k), line, bytes);
    }
}
}  // namespace overlay

namespace {
using overlay::PixelKind;

PixelKind kind_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return overlay::kRGBA8;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return overlay::kBGRA8;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return overlay::kRGB10A2;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return overlay::kRGBA16F;
        default: return overlay::kNone;
    }
}

uint8_t g_buf[overlay::kMaxBytes];  // D3D11 upload source (one presenting thread at a time)
std::atomic<bool> g_logged{false};

constexpr int kSlots = 3;  // D3D12 uploads in flight
constexpr UINT kUpPitch = 640 * 8;
constexpr UINT64 kUpSize = static_cast<UINT64>(kUpPitch) * 208;

// {8f2c4a17-5d3e-4b61-a0c9-7e1b3d6f2a58}
constexpr GUID kOverlayGuid = {0x8f2c4a17, 0x5d3e, 0x4b61, {0xa0, 0xc9, 0x7e, 0x1b, 0x3d, 0x6f, 0x2a, 0x58}};

// The box's GPU objects for one swap chain, in its private data: freed with it.
struct OverlayRes final : IUnknown {
    std::atomic<long> refs{1};
    bool bad = false;  // could not make them: no box on this chain
    int pq = -1;       // 10-bit chain on an HDR10 output: 1; checked once
    // D3D11
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* tex = nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    int w = 0, h = 0;
    // D3D12
    bool made12 = false;
    ID3D12CommandAllocator* alloc[kSlots] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* up[kSlots] = {};
    uint8_t* map[kSlots] = {};
    ID3D12Fence* fence = nullptr;
    uint64_t val[kSlots] = {};
    uint64_t next = 0;
    HANDLE event = nullptr;

    ~OverlayRes() {
        // Our copies must be done before their allocators and buffers go.
        if (fence && next && fence->GetCompletedValue() < next && event &&
            SUCCEEDED(fence->SetEventOnCompletion(next, event)))
            WaitForSingleObject(event, 1000);
        if (tex) tex->Release();
        if (ctx) ctx->Release();
        for (int i = 0; i < kSlots; ++i) {
            if (up[i]) up[i]->Release();
            if (alloc[i]) alloc[i]->Release();
        }
        if (list) list->Release();
        if (fence) fence->Release();
        if (event) CloseHandle(event);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id != __uuidof(IUnknown)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        *out = static_cast<IUnknown*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long n = --refs;
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    bool make12(ID3D12CommandQueue* q) {
        made12 = true;
        ID3D12Device* dev = nullptr;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kUpSize;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bool ok = SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        for (int i = 0; ok && i < kSlots; ++i) {
            D3D12_RANGE none = {0, 0};
            void* p = nullptr;
            ok = SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc[i]))) &&
                 SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&up[i]))) &&
                 SUCCEEDED(up[i]->Map(0, &none, &p));
            map[i] = static_cast<uint8_t*>(p);
        }
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, type, alloc[0], nullptr, IID_PPV_ARGS(&list))) &&
             SUCCEEDED(list->Close());
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        dev->Release();
        return ok && event;
    }
};

OverlayRes* res_of(IDXGISwapChain* sc) {
    IUnknown* u = nullptr;
    UINT size = sizeof(u);
    if (SUCCEEDED(sc->GetPrivateData(kOverlayGuid, &size, &u)) && u) return static_cast<OverlayRes*>(u);
    auto* r = new (std::nothrow) OverlayRes;
    if (!r) return nullptr;
    if (FAILED(sc->SetPrivateDataInterface(kOverlayGuid, r))) {
        r->Release();
        return nullptr;
    }
    return r;  // our reference; the swap chain holds another
}

void log_once(const char* api, DXGI_FORMAT f, bool ok) {
    if (g_logged.exchange(true)) return;
    logf("osd: %s (%s, back buffer format %d)", ok ? "drawing" : "not drawn, unsupported back buffer", api,
         static_cast<int>(f));
}

// A 10-bit swap chain on an output in HDR10 mode is taken as ST.2084 (the
// game's SetColorSpace1 is not tracked). Once per chain.
bool pq_of(IDXGISwapChain* sc, OverlayRes& r, PixelKind kind) {
    if (kind != overlay::kRGB10A2) return false;
    if (r.pq < 0) {
        r.pq = 0;
        IDXGIOutput* o = nullptr;
        if (SUCCEEDED(sc->GetContainingOutput(&o)) && o) {
            IDXGIOutput6* o6 = nullptr;
            DXGI_OUTPUT_DESC1 d;
            if (SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(&o6))) && o6) {
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) r.pq = 1;
                o6->Release();
            }
            o->Release();
        }
    }
    return r.pq == 1;
}

void draw11(IDXGISwapChain* sc, ID3D11Device* dev, OverlayRes& r) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    overlay::Box b;
    const PixelKind kind = kind_of(d.Format);
    const bool fits = overlay::frame(static_cast<int>(d.Width), static_cast<int>(d.Height), b);
    if (fits && (kind == overlay::kNone || d.SampleDesc.Count != 1)) log_once("D3D11", d.Format, false);
    if (fits && kind != overlay::kNone && d.SampleDesc.Count == 1) {
        if (!r.tex || r.fmt != d.Format || r.w != b.w || r.h != b.h) {
            if (r.tex) r.tex->Release();
            r.tex = nullptr;
            D3D11_TEXTURE2D_DESC t = {};
            t.Width = static_cast<UINT>(b.w);
            t.Height = static_cast<UINT>(b.h);
            t.MipLevels = t.ArraySize = 1;
            t.Format = d.Format;
            t.SampleDesc.Count = 1;
            t.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(dev->CreateTexture2D(&t, nullptr, &r.tex))) r.tex = nullptr;
            r.fmt = d.Format;
            r.w = b.w;
            r.h = b.h;
        }
        if (!r.ctx) dev->GetImmediateContext(&r.ctx);
        if (r.tex && r.ctx) {
            const UINT pitch = static_cast<UINT>(b.w) * (kind == overlay::kRGBA16F ? 8 : 4);
            overlay::write(kind, g_buf, pitch, pq_of(sc, r, kind));
            r.ctx->UpdateSubresource(r.tex, 0, nullptr, g_buf, pitch, 0);
            r.ctx->CopySubresourceRegion(bb, 0, static_cast<UINT>(b.x), static_cast<UINT>(b.y), 0, r.tex, 0, nullptr);
            log_once("D3D11", d.Format, true);
        }
    }
    bb->Release();
}

void draw12(IDXGISwapChain* sc, ID3D12CommandQueue* q, OverlayRes& r) {
    IDXGISwapChain3* s3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&s3)))) return;
    ID3D12Resource* bb = nullptr;
    const HRESULT hr = sc->GetBuffer(s3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
    s3->Release();
    if (FAILED(hr)) return;
    const D3D12_RESOURCE_DESC d = bb->GetDesc();
    overlay::Box b;
    const PixelKind kind = kind_of(d.Format);
    const bool fits = overlay::frame(static_cast<int>(d.Width), static_cast<int>(d.Height), b);
    const bool usable = kind != overlay::kNone && d.SampleDesc.Count == 1 &&
                        d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    if (fits && !usable) log_once("D3D12", d.Format, false);
    if (fits && usable && !r.made12 && !r.make12(q)) {
        r.bad = true;
        logf("osd: D3D12 objects could not be made, no box on this swap chain");
    }
    const int slot = static_cast<int>(r.next % kSlots);
    // Never wait: an upload slot still in use (GPU far behind) skips the box.
    if (fits && usable && !r.bad && r.fence->GetCompletedValue() >= r.val[slot]) {
        const UINT bpp = kind == overlay::kRGBA16F ? 8 : 4;
        const UINT pitch = (static_cast<UINT>(b.w) * bpp + 255) & ~255u;
        overlay::write(kind, r.map[slot], pitch, pq_of(sc, r, kind));
        if (SUCCEEDED(r.alloc[slot]->Reset()) && SUCCEEDED(r.list->Reset(r.alloc[slot], nullptr))) {
            D3D12_RESOURCE_BARRIER bar = {};
            bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar.Transition.pResource = bb;
            bar.Transition.Subresource = 0;
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            r.list->ResourceBarrier(1, &bar);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = bb;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = r.up[slot];
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Footprint.Format = d.Format;
            src.PlacedFootprint.Footprint.Width = static_cast<UINT>(b.w);
            src.PlacedFootprint.Footprint.Height = static_cast<UINT>(b.h);
            src.PlacedFootprint.Footprint.Depth = 1;
            src.PlacedFootprint.Footprint.RowPitch = pitch;
            r.list->CopyTextureRegion(&dst, static_cast<UINT>(b.x), static_cast<UINT>(b.y), 0, &src, nullptr);
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            r.list->ResourceBarrier(1, &bar);
            if (SUCCEEDED(r.list->Close())) {
                ID3D12CommandList* lists[] = {r.list};
                q->ExecuteCommandLists(1, lists);
                if (SUCCEEDED(q->Signal(r.fence, r.next + 1))) {
                    ++r.next;
                    r.val[slot] = r.next;
                } else {
                    r.bad = true;  // the slot's allocator can't be known free again
                    logf("osd: D3D12 Signal failed, no box on this swap chain");
                }
                log_once("D3D12", d.Format, true);
            }
        }
    }
    bb->Release();
}
}  // namespace

void overlay_present_dxgi(IDXGISwapChain* sc) {
    OverlayRes* r = res_of(sc);
    if (!r) return;
    if (!r->bad) {
        // D3D12: the queue the chain was made for (GetDevice does not give it).
        ID3D11Device* dev = nullptr;
        if (ID3D12CommandQueue* q = pacing_queue(sc)) {
            draw12(sc, q, *r);
        } else if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {
            draw11(sc, dev, *r);
            dev->Release();
        }
    }
    r->Release();
}
}  // namespace tessera
