// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacing for DXGI and Vulkan: precise low-latency limiter (P1, timing in
// limiter.cpp) and frame latency (P3). When the user sets a cap, it is in charge:
// it never steps aside for Reflex, a driver cap, another limiter or frame generation.
#include "pacing.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cwchar>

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

// The refresh rate of a monitor in millihertz, exact (59.94, 143.856) from the
// display configuration, else the whole hertz of its display mode; 0 unknown.
int monitor_refresh_mhz(HMONITOR mon) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return 0;
    UINT32 np = 0, nm = 0;
    DISPLAYCONFIG_PATH_INFO paths[16];
    DISPLAYCONFIG_MODE_INFO modes[32];
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS && np <= 16 && nm <= 32 &&
        QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, nullptr) == ERROR_SUCCESS) {
        for (UINT32 i = 0; i < np; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof(src);
            src.header.adapterId = paths[i].sourceInfo.adapterId;
            src.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, mi.szDevice))
                continue;
            const DISPLAYCONFIG_RATIONAL r = paths[i].targetInfo.refreshRate;
            if (r.Numerator && r.Denominator)
                return static_cast<int>(static_cast<uint64_t>(r.Numerator) * 1000 / r.Denominator);
        }
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        return static_cast<int>(dm.dmDisplayFrequency) * 1000;
    return 0;
}

// fps_limit=auto: a VRR cap kept inside the monitor's range so frames never
// reach its refresh rate (where V-Sync or tearing take over): refresh -
// refresh^2 / 3600, e.g. 144 Hz -> 138.2 fps, 60 Hz -> 59 fps. The monitor is
// looked up every kAutoCheck presents, its rate only when it changed (or its
// mode did), so the present path pays almost nothing.
constexpr int kAutoCheck = 120;
std::atomic<int> g_auto_rate{0};
std::atomic<int> g_auto_count{0};
HMONITOR g_auto_mon = nullptr;  // only the thread that wins g_auto_busy touches these
int g_auto_refresh = 0;
std::atomic<bool> g_auto_busy{false};

void auto_update(HWND hwnd) {
    if (g_auto_busy.exchange(true, std::memory_order_acquire)) return;
    if (!hwnd) {  // Vulkan: the game's window when it has the focus
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        if (fg) GetWindowThreadProcessId(fg, &pid);
        hwnd = pid == GetCurrentProcessId() ? fg : nullptr;
    }
    HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY)
                        : g_auto_mon ? g_auto_mon : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    int refresh = g_auto_refresh;
    if (mon != g_auto_mon || !refresh) {
        refresh = monitor_refresh_mhz(mon);
    } else {  // a mode change: whole hertz differ
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency > 1 && static_cast<int>(dm.dmDisplayFrequency) != (refresh + 500) / 1000)
            refresh = monitor_refresh_mhz(mon);
    }
    g_auto_mon = mon;
    if (refresh != g_auto_refresh || !g_auto_rate.load(std::memory_order_relaxed)) {
        g_auto_refresh = refresh;
        const int64_t r = refresh > 0 ? refresh : 60000;  // unknown: 60 Hz
        const int rate = static_cast<int>(std::max<int64_t>(20000, r - r * r / 3600000));
        g_auto_rate.store(rate, std::memory_order_relaxed);
        logf("limiter: auto cap %d.%03d fps (refresh %d.%03d Hz)", rate / 1000, rate % 1000,
             static_cast<int>(r / 1000), static_cast<int>(r % 1000));
    }
    g_auto_busy.store(false, std::memory_order_release);
}

// The cap in millihertz for a present (0 = off). For fps_limit=auto, `sc`'s
// window locates the monitor (null, Vulkan: the focused window of the game).
int cap_mhz(IDXGISwapChain* sc) {
    if (!config().fps_auto) return config().fps_limit_mhz;
    if (g_auto_count.fetch_add(1, std::memory_order_relaxed) % kAutoCheck == 0 ||
        !g_auto_rate.load(std::memory_order_relaxed)) {
        HWND hwnd = nullptr;
        DXGI_SWAP_CHAIN_DESC d;
        if (sc && SUCCEEDED(sc->GetDesc(&d))) hwnd = d.OutputWindow;
        auto_update(hwnd);
    }
    return g_auto_rate.load(std::memory_order_relaxed);
}
// After the present: the rate the matching before_present used.
int cap_mhz_now() { return config().fps_auto ? g_auto_rate.load(std::memory_order_relaxed) : config().fps_limit_mhz; }
}  // namespace

uint32_t pace_before_present_any(const void* chain, const limiter::GpuFence* gpu) {
    const int rate = cap_mhz(nullptr);
    if (!gpu_feedback()) gpu = nullptr;
    return rate > 0 ? limiter::before_present(chain, rate, config().limiter_mode, gpu) : 0;
}

uint32_t pace_after_present_any(const void* chain, const limiter::GpuFence* gpu) {
    const int rate = cap_mhz_now();
    if (!gpu_feedback()) gpu = nullptr;
    return rate > 0 ? limiter::after_present(chain, rate, config().limiter_mode, gpu) : 0;
}


// D3D11/D3D12: with the swap chain's GPU fence (limiter mode 1).
uint32_t pace_before_present(IDXGISwapChain* sc) {
    const int rate = cap_mhz(sc);
    if (rate <= 0) return 0;
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    return limiter::before_present(sc, rate, config().limiter_mode, f ? &f->api : nullptr);
}

uint32_t pace_after_present(IDXGISwapChain* sc) {
    const int rate = cap_mhz_now();
    if (rate <= 0) return 0;
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    return limiter::after_present(sc, rate, config().limiter_mode, f ? &f->api : nullptr);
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
