// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacing for DXGI and Vulkan: precise low-latency limiter (P1, timing in
// limiter.cpp) and frame latency (P3). When the user sets a cap, it is in charge:
// it never steps aside for Reflex, a driver cap, another limiter or frame generation.
#include "pacing.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include <atomic>

#include "config.h"
#include "limiter.h"
#include "log.h"

namespace tessera {
namespace {
// GPU completion per swap chain (limiter mode 1): a fence of our own,
// signalled on the game's queue once per frame of the paced chain, before the
// alignment wait (D3D11 also flushes there, so the GPU starts the frame while
// the present waits). The state lives in private data the swap chain holds:
// its last Release (swap chain destroyed) frees the fence, so a removed or
// recreated device is never kept alive past its swap chain.
// {3b8e6d21-7c4f-4a95-9e0d-1f6a2c8b5e73}
constexpr GUID kPacingGuid = {0x3b8e6d21, 0x7c4f, 0x4a95, {0x9e, 0x0d, 0x1f, 0x6a, 0x2c, 0x8b, 0x5e, 0x73}};

struct ChainFence : IUnknown {
    std::atomic<IDXGISwapChain*> sc{nullptr};  // owner; null when the slot is free
    std::atomic<long> refs{0};
    // Not owned: the swap chain holds its device (D3D11) or queue (D3D12).
    ID3D11Device* dev11 = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    // Owned, made on the first submit (only for the paced chain).
    ID3D11DeviceContext4* ctx = nullptr;
    ID3D11Fence* f11 = nullptr;
    ID3D12Fence* f12 = nullptr;
    HANDLE event = nullptr;
    uint64_t value = 0;
    bool made = false;
    bool unsupported = false;  // no fence: the limiter runs without GPU feedback
    limiter::GpuFence api{};

    void free_fence() {
        if (ctx) ctx->Release();
        if (f11) f11->Release();
        if (f12) f12->Release();
        if (event) CloseHandle(event);
        ctx = nullptr;
        f11 = nullptr;
        f12 = nullptr;
        event = nullptr;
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
        if (n == 0) {
            free_fence();
            sc.store(nullptr, std::memory_order_release);
        }
        return static_cast<ULONG>(n);
    }
};
constexpr int kChains = 16;  // live swap chains with a fence; more run without GPU feedback
ChainFence g_chains[kChains];
SRWLOCK g_chains_lock = SRWLOCK_INIT;  // claims only; lookups are lock-free

ChainFence* chain_fence(IDXGISwapChain* sc) {
    for (ChainFence& c : g_chains)
        if (c.sc.load(std::memory_order_acquire) == sc) return c.unsupported ? nullptr : &c;
    return nullptr;
}

uint64_t completed(const ChainFence& f) {
    return f.f11 ? f.f11->GetCompletedValue() : f.f12 ? f.f12->GetCompletedValue() : UINT64_MAX;
}
// A removed device reports UINT64_MAX: always done, the limiter stops holding.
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

// The fence of the chain, made once (D3D11 needs Windows 10 1703+).
bool fence_make(ChainFence& f) {
    f.made = true;
    f.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (f.event && f.queue) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(f.queue->GetDevice(IID_PPV_ARGS(&d)))) {
            if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.f12)))) f.f12 = nullptr;
            d->Release();
        }
    } else if (f.event && f.dev11) {
        ID3D11Device5* d5 = nullptr;
        if (SUCCEEDED(f.dev11->QueryInterface(IID_PPV_ARGS(&d5)))) {
            ID3D11DeviceContext* ctx = nullptr;
            d5->GetImmediateContext(&ctx);
            if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&f.ctx))) &&
                FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.f11))))
                f.f11 = nullptr;
            if (ctx) ctx->Release();
            d5->Release();
        }
    }
    const bool ok = f.f11 || f.f12;
    if (!ok) {
        f.free_fence();
        f.unsupported = true;
    }
    logf("limiter GPU feedback: %s", !ok ? "unavailable" : f.f12 ? "D3D12 fence" : "D3D11 fence");
    return ok;
}

// limiter::GpuFence::submit, under the limiter's lock on the presenting thread.
void fence_submit(void* self) {
    ChainFence& f = *static_cast<ChainFence*>(self);
    if (!f.made && !fence_make(f)) return;
    if (f.unsupported) return;
    const uint64_t v = f.value + 1;
    const HRESULT hr = f.f12 ? f.queue->Signal(f.f12, v) : f.ctx->Signal(f.f11, v);
    if (SUCCEEDED(hr)) {
        f.value = v;
        f.api.value = v;
    }
    if (f.ctx) f.ctx->Flush();  // the frame's commands to the GPU now, not after the wait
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


// D3D11/D3D12: with the swap chain's GPU fence (limiter mode 1).
uint32_t pace_before_present(IDXGISwapChain* sc) {
    const int fps = config().fps_limit;
    if (fps <= 0) return 0;
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    return limiter::before_present(sc, fps, config().limiter_mode, f ? &f->api : nullptr);
}

uint32_t pace_after_present(IDXGISwapChain* sc) {
    const int fps = config().fps_limit;
    if (fps <= 0) return 0;
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    return limiter::after_present(sc, fps, config().limiter_mode, f ? &f->api : nullptr);
}

void pacing_track(IDXGISwapChain* sc, IUnknown* dev) {
    if (!sc || !dev) return;
    ID3D12CommandQueue* q = nullptr;
    ID3D11Device* d = nullptr;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q)))) q->Release();  // kept raw: the swap chain holds it
    else if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d)))) d->Release();
    if (!q && !d) return;  // D3D10 and others: no fence
    // A new swap chain at the address of the paced one: its GPU history is not ours.
    if (limiter::primary() == sc) limiter::reset();
    AcquireSRWLockExclusive(&g_chains_lock);
    bool tracked = false;  // nested creation (one factory call inside another)
    for (const ChainFence& c : g_chains) tracked = tracked || c.sc.load(std::memory_order_acquire) == sc;
    for (ChainFence& c : g_chains) {
        if (tracked) break;
        if (c.sc.load(std::memory_order_acquire) || c.refs.load()) continue;
        c.dev11 = d;
        c.queue = q;
        c.value = 0;
        c.made = c.unsupported = false;
        c.api = {&c, 0, fence_done, fence_wait, fence_submit};
        c.sc.store(sc, std::memory_order_release);
        if (FAILED(sc->SetPrivateDataInterface(kPacingGuid, &c))) c.sc.store(nullptr, std::memory_order_release);
        break;
    }
    ReleaseSRWLockExclusive(&g_chains_lock);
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
