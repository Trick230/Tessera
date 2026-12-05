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
// The picture: redone in full when the text, scale or size change, else the
// graph scrolls by the frames since the last redo, at most 60 times a second.
uint32_t g_version = 1;
int64_t g_composed_at = 0;
int g_new_frames = 0;  // at most kGraphW: more redraws the whole graph anyway
bool g_full = true;
int g_mid = 0;          // grid row (the average)
double g_top = 1.0;     // graph scale, microseconds at the top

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

// Graph row of a frame time.
int graph_y(uint32_t v) {
    const double f = v >= g_top ? 1.0 : v / g_top;
    return kGraphY + kGraphH - 1 - static_cast<int>(f * (kGraphH - 1));
}

// One graph column: the frame `i` frames back from the newest (0), joined
// to the frame before it.
void draw_column(int x, int back) {
    const int n = g_count < kGraphW ? g_count : kGraphW;
    if (back >= n) return;
    const uint32_t v = g_ring[(g_at - 1 - back + 2 * kRing) % kRing];
    const int y = graph_y(v);
    int a = back + 1 < n ? graph_y(g_ring[(g_at - 2 - back + 2 * kRing) % kRing]) : y, b = y;
    if (a > b) {
        const int t = a;
        a = b;
        b = t;
    }
    const uint8_t ink = v > 2u * g_avg_us ? kSpike : kLine;
    for (int yy = a; yy <= b; ++yy) g_img[yy][x] = ink;
}

void clear_column(int x) {
    for (int y = kGraphY; y < kGraphY + kGraphH; ++y) g_img[y][x] = y == g_mid ? kGrid : kBack;
}

void compose_full() {
    for (auto& row : g_img)
        for (uint8_t& p : row) p = kBack;
    put_text(kPad, kPad, g_fps);
    const int len = static_cast<int>(strlen(g_ms));
    put_text(kW - kPad - len * 6 + 1, kPad, g_ms);
    // Scale: two and a half average frames tall; frames over twice the
    // average are spikes (the stutters a player notices).
    g_top = (g_avg_us * 2.5 > 10000.0 ? g_avg_us * 2.5 : 10000.0);
    g_mid = kGraphY + kGraphH - 1 - static_cast<int>(g_avg_us / g_top * (kGraphH - 1));
    for (int x = 0; x < kGraphW; ++x) g_img[g_mid][kGraphX + x] = kGrid;
    for (int i = 0; i < kGraphW; ++i) draw_column(kGraphX + kGraphW - 1 - i, i);
}

// The graph moves left by `k` frames; the new ones are drawn at the right.
void compose_scroll(int k) {
    if (k >= kGraphW) {
        for (int x = 0; x < kGraphW; ++x) clear_column(kGraphX + x);
    } else {
        for (int y = kGraphY; y < kGraphY + kGraphH; ++y)
            memmove(&g_img[y][kGraphX], &g_img[y][kGraphX + k], static_cast<size_t>(kGraphW - k));
        for (int x = kGraphW - k; x < kGraphW; ++x) clear_column(kGraphX + x);
    }
    const int m = k < kGraphW ? k : kGraphW;
    for (int i = 0; i < m; ++i) draw_column(kGraphX + kGraphW - 1 - i, i);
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
            if (g_new_frames < kGraphW) ++g_new_frames;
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
        g_full = true;  // new text and scale
    }
    if (hotkey_pressed()) {
        g_visible = !g_visible;
        g_full = true;
    }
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
    if (g_scale != s) g_full = true;
    g_scale = s;
    if (g_full) {
        compose_full();
    } else if (g_new_frames > 0 && now.QuadPart - g_composed_at >= g_freq / 60) {
        compose_scroll(g_new_frames);
    } else {
        return true;  // the last picture
    }
    g_full = false;
    g_new_frames = 0;
    g_composed_at = now.QuadPart;
    if (++g_version == 0) g_version = 1;
    return true;
}

uint32_t version() { return g_version; }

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

constexpr int kSlots = 3;        // D3D12 upload buffers
constexpr int kBackBuffers = 16;  // DXGI's most
// {3b9e61d2-0f47-4c8a-9d15-62a7e4c0b8f3}: our tag on a back buffer, so a new
// resource at a freed one's address is never taken for it.
constexpr GUID kBackBufferTag = {0x3b9e61d2, 0x0f47, 0x4c8a, {0x9d, 0x15, 0x62, 0xa7, 0xe4, 0xc0, 0xb8, 0xf3}};
std::atomic<uint32_t> g_tag{0};
constexpr UINT kUpPitch = 640 * 8;
constexpr UINT64 kUpSize = static_cast<UINT64>(kUpPitch) * 208;

// {8f2c4a17-5d3e-4b61-a0c9-7e1b3d6f2a58}
constexpr GUID kOverlayGuid = {0x8f2c4a17, 0x5d3e, 0x4b61, {0xa0, 0xc9, 0x7e, 0x1b, 0x3d, 0x6f, 0x2a, 0x58}};

// The box's GPU objects for one swap chain, in its private data: freed with it.
struct OverlayRes final : IUnknown {
    std::atomic<long> refs{1};
    bool bad = false;  // could not make them: no box on this chain
    int pq = -1;       // 10-bit chain on an HDR10 output: 1; checked once
    // Found once: the chain's API and, on D3D12, its queue (not owned: the
    // swap chain holds it and outlives us).
    int api = 0;  // 0 unknown, 11, 12
    ID3D12CommandQueue* q12 = nullptr;
    uint32_t ver = 0;  // picture in tex / up[cur]
    // D3D11
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* tex = nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    int w = 0, h = 0;
    // D3D12
    bool made12 = false;
    D3D12_COMMAND_LIST_TYPE type12 = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // One list per back buffer and upload buffer, recorded once and executed
    // again while the back buffer (its tag), box and format stay the same.
    struct Rec {
        ID3D12CommandAllocator* alloc;
        ID3D12GraphicsCommandList* list;
        uint32_t tag;  // the back buffer's tag when recorded
        uint64_t key;  // box and format when recorded
        uint64_t val;  // fence value of its last execution
    };
    // Two per back buffer and upload buffer: one may still run while the
    // other goes (2 back buffers, the CPU frames ahead of a busy GPU).
    Rec rec[kBackBuffers][kSlots][2] = {};
    uint32_t skipped = 0;  // frames without the box: every list or buffer in use
    ID3D12Resource* up[kSlots] = {};
    uint8_t* map[kSlots] = {};
    ID3D12Fence* fence = nullptr;
    uint64_t buf_val[kSlots] = {};  // fence value of the last copy reading up[i]
    int cur = -1;                   // upload buffer holding the picture
    int cur_w = 0;                  // its width in pixels
    DXGI_FORMAT cur_fmt = DXGI_FORMAT_UNKNOWN;  // and format
    uint64_t next = 0;
    HANDLE event = nullptr;

    ~OverlayRes() {
        // Our copies must be done before their allocators and buffers go.
        if (fence && next && fence->GetCompletedValue() < next && event &&
            SUCCEEDED(fence->SetEventOnCompletion(next, event)))
            WaitForSingleObject(event, 1000);
        if (tex) tex->Release();
        if (ctx) ctx->Release();
        for (int i = 0; i < kSlots; ++i)
            if (up[i]) up[i]->Release();
        for (auto& row : rec)
            for (auto& pair : row)
                for (Rec& c : pair) {
                    if (c.list) c.list->Release();
                    if (c.alloc) c.alloc->Release();
                }
        if (skipped) logf("osd: box left out of %u D3D12 frames (its copies still in use)", skipped);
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
        type12 = q->GetDesc().Type;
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
            ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&up[i]))) &&
                 SUCCEEDED(up[i]->Map(0, &none, &p));
            map[i] = static_cast<uint8_t*>(p);
        }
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

void draw11(IDXGISwapChain* sc, OverlayRes& r) {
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
            r.ver = 0;
            ID3D11Device* dev = nullptr;
            r.ctx->GetDevice(&dev);
            D3D11_TEXTURE2D_DESC t = {};
            t.Width = static_cast<UINT>(b.w);
            t.Height = static_cast<UINT>(b.h);
            t.MipLevels = t.ArraySize = 1;
            t.Format = d.Format;
            t.SampleDesc.Count = 1;
            t.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(dev->CreateTexture2D(&t, nullptr, &r.tex))) r.tex = nullptr;
            dev->Release();
            r.fmt = d.Format;
            r.w = b.w;
            r.h = b.h;
        }
        if (r.tex) {
            // Uploaded only when the picture changed; copied every frame.
            if (r.ver != overlay::version()) {
                const UINT pitch = static_cast<UINT>(b.w) * (kind == overlay::kRGBA16F ? 8 : 4);
                overlay::write(kind, g_buf, pitch, pq_of(sc, r, kind));
                r.ctx->UpdateSubresource(r.tex, 0, nullptr, g_buf, pitch, 0);
                r.ver = overlay::version();
            }
            r.ctx->CopySubresourceRegion(bb, 0, static_cast<UINT>(b.x), static_cast<UINT>(b.y), 0, r.tex, 0, nullptr);
            log_once("D3D11", d.Format, true);
        }
    }
    bb->Release();
}

// Records list `c`: back buffer PRESENT -> COPY_DEST, the copy, back to PRESENT.
bool record12(OverlayRes& r, OverlayRes::Rec& c, ID3D12Resource* bb, ID3D12Resource* up, DXGI_FORMAT fmt,
              const overlay::Box& b, UINT pitch) {
    if (!c.alloc) {
        ID3D12Device* dev = nullptr;
        if (FAILED(r.q12->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        const bool ok = SUCCEEDED(dev->CreateCommandAllocator(r.type12, IID_PPV_ARGS(&c.alloc))) &&
                        SUCCEEDED(dev->CreateCommandList(0, r.type12, c.alloc, nullptr, IID_PPV_ARGS(&c.list)));
        dev->Release();
        if (!ok) return false;
    } else if (FAILED(c.alloc->Reset()) || FAILED(c.list->Reset(c.alloc, nullptr))) {
        return false;
    }
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = bb;
    bar.Transition.Subresource = 0;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    c.list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format = fmt;
    src.PlacedFootprint.Footprint.Width = static_cast<UINT>(b.w);
    src.PlacedFootprint.Footprint.Height = static_cast<UINT>(b.h);
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    c.list->CopyTextureRegion(&dst, static_cast<UINT>(b.x), static_cast<UINT>(b.y), 0, &src, nullptr);
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    c.list->ResourceBarrier(1, &bar);
    return SUCCEEDED(c.list->Close());
}

void draw12(IDXGISwapChain* sc, OverlayRes& r) {
    ID3D12CommandQueue* q = r.q12;
    // Asked each frame: a wrapper of another tool may hand out a tear-off.
    IDXGISwapChain3* s3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&s3)))) return;
    const UINT bbi = s3->GetCurrentBackBufferIndex();
    s3->Release();
    ID3D12Resource* bb = nullptr;
    if (bbi >= static_cast<UINT>(kBackBuffers) || FAILED(sc->GetBuffer(bbi, IID_PPV_ARGS(&bb)))) return;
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
    // Never wait: a list or buffer still in use (GPU far behind) skips the box.
    const bool go = fits && usable && !r.bad;
    const uint64_t done = go ? r.fence->GetCompletedValue() : 0;
    const UINT bpp = kind == overlay::kRGBA16F ? 8 : 4;
    const UINT pitch = (static_cast<UINT>(b.w) * bpp + 255) & ~255u;
    // A changed picture goes into the next upload buffer that no copy still reads.
    int src_buf = r.cur;
    const bool stale = r.cur_w != b.w || r.cur_fmt != d.Format;  // the last picture's size or format
    if (go && (r.cur < 0 || r.ver != overlay::version() || stale)) {
        // All busy (GPU far behind): the last picture again, never a wait.
        const int j = (r.cur + 1) % kSlots;
        if (done >= r.buf_val[j]) {
            overlay::write(kind, r.map[j], pitch, pq_of(sc, r, kind));
            r.cur = src_buf = j;
            r.cur_w = b.w;
            r.cur_fmt = d.Format;
            r.ver = overlay::version();
        } else if (stale) {
            src_buf = -1;
        }
    }
    const uint64_t key = static_cast<uint64_t>(b.x) | static_cast<uint64_t>(b.y) << 16 |
                         static_cast<uint64_t>(b.w) << 32 | static_cast<uint64_t>(b.h) << 44 |
                         static_cast<uint64_t>(d.Format) << 56;
    uint32_t tag = 0;
    OverlayRes::Rec* c = nullptr;
    bool ready = false;
    if (go && src_buf >= 0) {
        UINT size = sizeof(tag);
        if (FAILED(bb->GetPrivateData(kBackBufferTag, &size, &tag)) || size != sizeof(tag)) tag = 0;
        // A finished list already recorded for this back buffer, else a finished one to record.
        for (OverlayRes::Rec& e : r.rec[bbi][src_buf]) {
            if (done < e.val) continue;
            if (e.list && tag && e.tag == tag && e.key == key) {
                c = &e;
                ready = true;
                break;
            }
            if (!c) c = &e;
        }
        if (!c) ++r.skipped;
    }
    if (c) {
        if (!ready) {
            if (!tag) {
                tag = ++g_tag;
                if (!tag) tag = ++g_tag;
                if (FAILED(bb->SetPrivateData(kBackBufferTag, sizeof(tag), &tag))) tag = 0;
            }
            ready = tag && record12(r, *c, bb, r.up[src_buf], d.Format, b, pitch);
            c->tag = ready ? tag : 0;
            c->key = key;
            if (!ready && !c->list) {
                r.bad = true;
                logf("osd: D3D12 command list could not be made, no box on this swap chain");
            }
        }
        if (ready) {
            ID3D12CommandList* lists[] = {c->list};
            q->ExecuteCommandLists(1, lists);
            if (SUCCEEDED(q->Signal(r.fence, r.next + 1))) {
                ++r.next;
                c->val = r.next;
                r.buf_val[src_buf] = r.next;
            } else {
                r.bad = true;  // the list can't be known free again
                logf("osd: D3D12 Signal failed, no box on this swap chain");
            }
            log_once("D3D12", d.Format, true);
        }
    }
    bb->Release();
}
}  // namespace

void overlay_present_dxgi(IDXGISwapChain* sc) {
    OverlayRes* r = res_of(sc);
    if (!r) return;
    if (!r->bad && !r->api) {
        // D3D12: the queue the chain was made for (GetDevice does not give it).
        ID3D11Device* dev = nullptr;
        if (ID3D12CommandQueue* q = pacing_queue(sc)) {
            r->q12 = q;
            r->api = 12;
        } else if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {
            dev->GetImmediateContext(&r->ctx);
            dev->Release();
            if (r->ctx) r->api = 11;
        }
        if (!r->api) r->bad = true;
    }
    if (!r->bad) {
        if (r->api == 12) draw12(sc, *r);
        else draw11(sc, *r);
    }
    r->Release();
}
}  // namespace tessera
