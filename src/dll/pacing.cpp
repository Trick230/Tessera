// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacing for DXGI and Vulkan: precise low-latency limiter (P1, timing in
// limiter.cpp) and frame latency (P3). When the user sets a cap, it is in charge:
// it never steps aside for Reflex, a driver cap, another limiter or frame generation.
#include "pacing.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include "config.h"
#include "limiter.h"
#include "log.h"

namespace tessera {
namespace {
// GPU completion for the paced swap chain (limiter mode 1): a fence of our
// own, signalled on the game's queue just before each present. It holds a
// reference on the device, dropped as soon as another swap chain becomes the
// paced one (a recreated device is then freed). Only the presenting thread
// of the primary chain touches it.
struct ChainFence {
    const void* chain = nullptr;
    IUnknown* device = nullptr;  // D3D11 device or D3D12 queue the fence was made for (owned)
    ID3D11DeviceContext4* ctx = nullptr;
    ID3D11Fence* f11 = nullptr;
    ID3D12Fence* f12 = nullptr;
    HANDLE event = nullptr;
    uint64_t value = 0;
    bool unsupported = false;  // no fence on this chain: limiter without GPU feedback
    limiter::GpuFence api{};
};
ChainFence g_fence;

uint64_t completed(const ChainFence& f) {
    return f.f11 ? f.f11->GetCompletedValue() : f.f12 ? f.f12->GetCompletedValue() : UINT64_MAX;
}
bool fence_done(void* self, uint64_t v) { return completed(*static_cast<ChainFence*>(self)) >= v; }
bool fence_wait(void* self, uint64_t v, uint32_t timeout_ms) {
    ChainFence& f = *static_cast<ChainFence*>(self);
    const ULONGLONG end = GetTickCount64() + timeout_ms;
    while (completed(f) < v) {  // the event may be left signalled by an earlier, timed out wait
        const ULONGLONG now = GetTickCount64();
        const HRESULT hr =
            f.f11 ? f.f11->SetEventOnCompletion(v, f.event) : f.f12->SetEventOnCompletion(v, f.event);
        if (now >= end || FAILED(hr) || WaitForSingleObject(f.event, static_cast<DWORD>(end - now)) != WAIT_OBJECT_0)
            return completed(f) >= v;
    }
    return true;
}

void fence_clear() {
    if (g_fence.ctx) g_fence.ctx->Release();
    if (g_fence.f11) g_fence.f11->Release();
    if (g_fence.f12) g_fence.f12->Release();
    if (g_fence.device) g_fence.device->Release();
    const HANDLE ev = g_fence.event;
    g_fence = ChainFence{};
    g_fence.event = ev;  // reused
}

// The fence of `sc`, created on first use; null when unavailable (D3D11
// before Windows 10 1703, or a failure). `dev` is the swap chain's device
// (D3D11 device or D3D12 queue), checked every frame: a swap chain address
// reused by a new device must not keep the old fence.
bool fence_setup(IDXGISwapChain* sc, IUnknown* dev, bool d3d12) {
    if (g_fence.chain == sc && g_fence.device == dev) return !g_fence.unsupported;
    fence_clear();
    g_fence.chain = sc;
    g_fence.device = dev;
    dev->AddRef();
    g_fence.unsupported = true;
    if (!g_fence.event) g_fence.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fence.event) return false;
    if (d3d12) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(static_cast<ID3D12CommandQueue*>(dev)->GetDevice(IID_PPV_ARGS(&d)))) {
            d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence.f12));
            d->Release();
        }
    } else {
        ID3D11Device5* d5 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d5)))) {
            ID3D11DeviceContext* ctx = nullptr;
            d5->GetImmediateContext(&ctx);
            if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&g_fence.ctx))) &&
                FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence.f11))))
                g_fence.f11 = nullptr;
            if (ctx) ctx->Release();
            d5->Release();
        }
    }
    g_fence.unsupported = !g_fence.f11 && !g_fence.f12;
    logf("limiter GPU feedback: %s", g_fence.unsupported ? "unavailable" : d3d12 ? "D3D12 fence" : "D3D11 fence");
    g_fence.api = {&g_fence, 0, fence_done, fence_wait};
    return !g_fence.unsupported;
}

// Signals the next fence value for the frame about to be presented on `sc`.
void fence_signal(IDXGISwapChain* sc) {
    IUnknown* dev = nullptr;
    bool d3d12 = false;
    ID3D12CommandQueue* q = nullptr;
    if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&q)))) {
        dev = q;
        d3d12 = true;
    } else if (FAILED(sc->GetDevice(IID_PPV_ARGS(reinterpret_cast<ID3D11Device**>(&dev))))) {
        return;
    }
    if (fence_setup(sc, dev, d3d12)) {
        const uint64_t v = g_fence.value + 1;
        const HRESULT hr = g_fence.f12 ? q->Signal(g_fence.f12, v) : g_fence.ctx->Signal(g_fence.f11, v);
        if (SUCCEEDED(hr)) {
            g_fence.value = v;
            g_fence.api.value = v;
        }
    }
    dev->Release();
}

bool gpu_feedback() { return config().limiter_gpu && config().limiter_mode == limiter::kLowLatency; }
}  // namespace

uint32_t pace_before_present_any(const void* chain, const limiter::GpuFence* gpu) {
    const int fps = config().fps_limit;
    if (!gpu_feedback()) gpu = nullptr;
    return fps > 0 ? limiter::before_present(chain, fps, config().limiter_mode, gpu) : 0;
}

uint32_t pace_after_present_any(const void* chain, const limiter::GpuFence* gpu) {
    const int fps = config().fps_limit;
    if (!gpu_feedback()) gpu = nullptr;
    return fps > 0 ? limiter::after_present(chain, fps, config().limiter_mode, gpu) : 0;
}

bool pace_gpu_signal(const void* chain) {
    return config().fps_limit > 0 && gpu_feedback() && limiter::primary() == chain;
}

// D3D11/D3D12: with the GPU fence (limiter mode 1).
uint32_t pace_before_present(IDXGISwapChain* sc) {
    const int fps = config().fps_limit;
    if (fps <= 0) return 0;
    if (!gpu_feedback()) return limiter::before_present(sc, fps, config().limiter_mode);
    const bool own = g_fence.chain == sc && !g_fence.unsupported;
    const uint32_t waited = limiter::before_present(sc, fps, config().limiter_mode, own ? &g_fence.api : nullptr);
    if (limiter::primary() == sc) fence_signal(sc);
    return waited;
}

uint32_t pace_after_present(IDXGISwapChain* sc) {
    const int fps = config().fps_limit;
    if (fps <= 0) return 0;
    const bool own = gpu_feedback() && g_fence.chain == sc && !g_fence.unsupported;
    return limiter::after_present(sc, fps, config().limiter_mode, own ? &g_fence.api : nullptr);
}

void pacing_on_swapchain(IDXGISwapChain* sc) {
    const int n = config().max_frame_latency;
    if (n <= 0) return;
    DXGI_SWAP_CHAIN_DESC d;
    if (SUCCEEDED(sc->GetDesc(&d)) && (d.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
        logf("max frame latency left alone: waitable swap chain (the game manages latency)");
        return;
    }
    IDXGIDevice1* dev = nullptr;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) return;
    const HRESULT hr = dev->SetMaximumFrameLatency(static_cast<UINT>(n));
    dev->Release();
    logf("max frame latency %d: %s", n, SUCCEEDED(hr) ? "ok" : "failed");
}
}  // namespace tessera
