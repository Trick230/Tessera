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
#include "nvapi.h"
#include "osd.h"
#include "session.h"
#include "host.h"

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

// limiter_reflex: the chain whose presents call NvAPI_D3D_Sleep on its
// device (Reflex injected there); cleared when that chain is destroyed.
std::atomic<IDXGISwapChain*> g_reflex_sc{nullptr};
std::atomic<uint64_t> g_reflex_seen{0};  // GetTickCount64 of its last sleep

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
    bool reflex_tried = false;      // limiter_reflex: injection tried on this chain's device
    IUnknown* reflex_dev = nullptr;  // the device it runs on (not owned: the chain holds it)
    limiter::GpuFence api{};
    // D5 frame tracing: a second fence, signalled before every present of
    // this chain (the limiter's is signalled only when it paces, and its
    // values mean frames of the paced chain). Made on the first traced present.
    ID3D11DeviceContext4* tctx = nullptr;
    ID3D11Fence* t11 = nullptr;
    ID3D12Fence* t12 = nullptr;
    uint64_t tvalue = 0;
    bool tmade = false;
    bool tbad = false;  // no fence: frames of this chain have no GPU time

    // The limiter's fence only (it failed to make one; the trace's stays).
    void free_limiter() {
        if (ctx) ctx->Release();
        if (f11) f11->Release();
        if (f12) f12->Release();
        if (event) CloseHandle(event);
        ctx = nullptr;
        f11 = nullptr;
        f12 = nullptr;
        event = nullptr;
    }
    void free_fence() {
        free_limiter();
        if (tctx) tctx->Release();
        if (t11) t11->Release();
        if (t12) t12->Release();
        tctx = nullptr;
        t11 = nullptr;
        t12 = nullptr;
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
            IDXGISwapChain* self = sc.load(std::memory_order_relaxed);
            g_reflex_sc.compare_exchange_strong(self, nullptr);
            sc.store(nullptr, std::memory_order_release);
        }
        return static_cast<ULONG>(n);
    }
};
constexpr int kChains = 16;  // live swap chains with a fence; more run without GPU feedback
ChainFence g_chains[kChains];
SRWLOCK g_chains_lock = SRWLOCK_INIT;  // claims only; lookups are lock-free

// The tracked state of `sc`, with or without a fence.
ChainFence* chain_of(IDXGISwapChain* sc) {
    for (ChainFence& c : g_chains)
        if (c.sc.load(std::memory_order_acquire) == sc) return &c;
    return nullptr;
}
ChainFence* chain_fence(IDXGISwapChain* sc) {
    ChainFence* c = chain_of(sc);
    return c && !c->unsupported ? c : nullptr;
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
        f.free_limiter();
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

// The chain's trace fence (D5), made once; the same rules as fence_make.
bool trace_make(ChainFence& f) {
    f.tmade = true;
    if (f.queue) {
        ID3D12Device* d = nullptr;
        if (SUCCEEDED(f.queue->GetDevice(IID_PPV_ARGS(&d)))) {
            if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.t12)))) f.t12 = nullptr;
            d->Release();
        }
    } else if (f.dev11) {
        ID3D11Device5* d5 = nullptr;
        if (SUCCEEDED(f.dev11->QueryInterface(IID_PPV_ARGS(&d5)))) {
            ID3D11DeviceContext* ctx = nullptr;
            d5->GetImmediateContext(&ctx);
            if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&f.tctx))) &&
                FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.t11))))
                f.t11 = nullptr;
            if (ctx) ctx->Release();
            d5->Release();
        }
    }
    f.tbad = !f.t11 && !f.t12;
    if (f.tbad) {
        if (f.tctx) f.tctx->Release();
        f.tctx = nullptr;
    }
    logf("frame trace GPU: %s", f.tbad ? "unavailable" : f.t12 ? "D3D12 fence" : "D3D11 fence");
    return !f.tbad;
}

bool gpu_feedback() { return config().limiter_gpu && config().limiter_mode == limiter::kLowLatency; }
// limiter_vblank diagnostics: how often the paced frames were locked to the
// grid, and why not, logged every 10 s (present thread only).
void vblank_report() {
    static uint32_t counts[8];
    static ULONGLONG since = 0;
    const limiter::Stats st = limiter::stats();
    ++counts[static_cast<int>(st.vblank_why) & 7];
    static uint32_t deferred_at = 0;  // tear_deferred at the last report
    const ULONGLONG now = GetTickCount64();
    if (!since) since = now;
    if (now - since < 10000) return;
    logf("limiter: vblank last 10 s: locked %u, tear off %u, vsync off %u, no scan line %u, cap not a fraction %u, "
         "blind %u, no clock %u, busy %u, late tears deferred %u",
         counts[1], counts[3], counts[4], counts[5], counts[6], counts[7], counts[2], counts[0],
         st.tear_deferred - deferred_at);
    deferred_at = st.tear_deferred;
    for (uint32_t& c : counts) c = 0;
    since = now;
}


// ---- The paced chain's display: refresh rate (fps_limit=auto) and vertical
// blank clock (limiter_vblank). Looked up for the paced chain only, every
// kDisplayCheck presents (window moved to another monitor); the display mode
// every fifth time (refresh rate changed). The exact rate and the signal
// timing come from the display configuration, which can take milliseconds:
// only read when the monitor or its mode changed.
constexpr int kDisplayCheck = 120;

// gdi32's D3DKMT calls (d3dkmthk.h is not part of the plain SDK headers).
struct KmtOpenFromHdc {
    HDC hdc;
    UINT adapter;
    LUID luid;
    UINT source;
};
struct KmtGetScanLine {
    UINT adapter;
    UINT source;
    BOOLEAN in_vblank;
    UINT scan_line;
};
struct KmtClose {
    UINT adapter;
};
using PFN_KmtOpen = LONG(APIENTRY*)(KmtOpenFromHdc*);
using PFN_KmtScanLine = LONG(APIENTRY*)(KmtGetScanLine*);
using PFN_KmtClose = LONG(APIENTRY*)(KmtClose*);
std::atomic<PFN_KmtScanLine> g_kmt_scan{nullptr};

struct DisplayInfo {
    HMONITOR mon = nullptr;
    int refresh_mhz = 0;  // exact when from the display configuration, 0 unknown
    DWORD mode_hz = 0;    // dmDisplayFrequency last read (Windows truncates 59.94 to 59)
    int total_lines = 0, active_lines = 0;  // video signal, 0 unknown
    UINT adapter = 0, source = 0;           // D3DKMT adapter and VidPN source, 0 none
};
// Published by the one thread that wins g_display_busy; readers copy a slot.
// Four slots: a reader never sees one rewritten under it (monitor changes are rare).
DisplayInfo g_display[4];
std::atomic<int> g_display_at{-1};
std::atomic<bool> g_display_busy{false};
std::atomic<int> g_display_count{0};
// The paced window's client area covers its monitor (checked with the
// display): only then can a windowed tearing present skip the compositor
// (independent flip) and tear. True until a window was checked.
std::atomic<bool> g_window_covers{true};
std::atomic<int> g_auto_rate{0};

DWORD mode_hz(const MONITORINFOEXW& mi) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    return EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmDisplayFrequency : 0;
}

// Refresh rate and signal timing of `mon` from the display configuration,
// else the whole hertz of its display mode.
void read_display(HMONITOR mon, const MONITORINFOEXW& mi, DisplayInfo& d) {
    d.mon = mon;
    d.mode_hz = mode_hz(mi);
    d.refresh_mhz = d.mode_hz > 1 ? static_cast<int>(d.mode_hz) * 1000 : 0;
    UINT32 np = 0, nm = 0;
    DISPLAYCONFIG_PATH_INFO paths[16];
    DISPLAYCONFIG_MODE_INFO modes[32];
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || np > 16 || nm > 32 ||
        QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, nullptr) != ERROR_SUCCESS)
        return;
    for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, mi.szDevice))
            continue;
        DISPLAYCONFIG_RATIONAL r = paths[i].targetInfo.refreshRate;
        const UINT32 m = paths[i].targetInfo.modeInfoIdx;
        if (m < nm && modes[m].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = modes[m].targetMode.targetVideoSignalInfo;
            if (v.vSyncFreq.Numerator && v.vSyncFreq.Denominator) r = v.vSyncFreq;
            d.total_lines = static_cast<int>(v.totalSize.cy);
            d.active_lines = static_cast<int>(v.activeSize.cy);
        }
        if (r.Numerator && r.Denominator) {
            const uint64_t mhz = static_cast<uint64_t>(r.Numerator) * 1000 / r.Denominator;
            if (mhz >= 20000 && mhz <= 1000000) d.refresh_mhz = static_cast<int>(mhz);
        }
        return;
    }
}

// The D3DKMT adapter and VidPN source of `mi`'s display, for scan line reads.
void open_scanout(const MONITORINFOEXW& mi, DisplayInfo& d) {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    const auto open = gdi ? reinterpret_cast<PFN_KmtOpen>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc")) : nullptr;
    const auto scan = gdi ? reinterpret_cast<PFN_KmtScanLine>(GetProcAddress(gdi, "D3DKMTGetScanLine")) : nullptr;
    if (!open || !scan) return;
    HDC dc = CreateDCW(nullptr, mi.szDevice, nullptr, nullptr);
    if (!dc) return;
    KmtOpenFromHdc o{};
    o.hdc = dc;
    if (open(&o) == 0) {
        d.adapter = o.adapter;
        d.source = o.source;
        g_kmt_scan.store(scan, std::memory_order_release);
    }
    DeleteDC(dc);
}

void close_scanout(DisplayInfo& d) {
    if (!d.adapter) return;
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    const auto close = gdi ? reinterpret_cast<PFN_KmtClose>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
    KmtClose c{d.adapter};
    if (close) close(&c);
    d.adapter = 0;
}

// The settings generation the display was last read for: a change (fps_limit=auto, limiter_vblank
// turned on while the game runs) reads it again, so the cap and the scan line clock follow.
std::atomic<unsigned> g_display_gen{0};

void display_update(HWND hwnd, bool full) {
    if (g_display_busy.exchange(true, std::memory_order_acquire)) return;
    const unsigned gen = config_generation();
    const bool settings_changed = full && gen != g_display_gen.load(std::memory_order_relaxed);
    if (full) g_display_gen.store(gen, std::memory_order_relaxed);
    if (!hwnd) {  // Vulkan: the game's window when it has the focus
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        if (fg) GetWindowThreadProcessId(fg, &pid);
        hwnd = pid == GetCurrentProcessId() ? fg : nullptr;
    }
    const int at = g_display_at.load(std::memory_order_relaxed);
    const DisplayInfo* cur = at >= 0 ? &g_display[at] : nullptr;
    HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY)
                        : cur ? cur->mon : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    // Same monitor: re-read only when its mode changed (compared with the
    // mode's own whole hertz, as Windows reports it).
    if (mon && GetMonitorInfoW(mon, &mi) && (!cur || mon != cur->mon || settings_changed || (full && mode_hz(mi) != cur->mode_hz))) {
        const int next = (at + 1) % 4;
        DisplayInfo& d = g_display[next];
        close_scanout(d);  // the slot written four changes ago
        d = DisplayInfo{};
        read_display(mon, mi, d);
        if (config().limiter_vblank) open_scanout(mi, d);
        g_display_at.store(next, std::memory_order_release);
        if (config().frame_trace) session_display(d.refresh_mhz);
        const int64_t r = d.refresh_mhz > 0 ? d.refresh_mhz : 60000;  // unknown: 60 Hz
        const int rate = static_cast<int>(std::max<int64_t>(20000, r - r * r / 3600000));
        if (config().fps_auto) {
            g_auto_rate.store(rate, std::memory_order_relaxed);
            logf("limiter: auto cap %d.%03d fps (refresh %d.%03d Hz%s)", rate / 1000, rate % 1000,
                 static_cast<int>(r / 1000), static_cast<int>(r % 1000), d.refresh_mhz > 0 ? "" : ", unknown");
        }
        if (config().limiter_vblank)
            logf("limiter: vblank clock %s (refresh %d.%03d Hz, %d of %d lines)",
                 d.adapter && d.total_lines > d.active_lines && d.active_lines > 0 ? "ok" : "unavailable",
                 static_cast<int>(r / 1000), static_cast<int>(r % 1000), d.active_lines, d.total_lines);
    } else if (!cur && config().fps_auto && !g_auto_rate.load(std::memory_order_relaxed)) {
        // No monitor yet: cap as for 60 Hz until one is found.
        g_auto_rate.store(59000, std::memory_order_relaxed);
        logf("limiter: auto cap 59.000 fps (no monitor info yet)");
    }
    RECT rc;
    POINT tl{0, 0};
    if (config().limiter_vblank && hwnd && mi.rcMonitor.right > mi.rcMonitor.left && GetClientRect(hwnd, &rc) &&
        ClientToScreen(hwnd, &tl)) {
        const bool covers = tl.x <= mi.rcMonitor.left && tl.y <= mi.rcMonitor.top &&
                            tl.x + rc.right >= mi.rcMonitor.right && tl.y + rc.bottom >= mi.rcMonitor.bottom;
        g_window_covers.store(covers, std::memory_order_relaxed);
    }
    g_display_busy.store(false, std::memory_order_release);
}

// Display look-ups asked by the present, done by the display thread (see
// sampler_main): EnumDisplaySettingsW, QueryDisplayConfig and the D3DKMT calls
// can block, so the present only leaves its window and a request.
std::atomic<HWND> g_req_hwnd{nullptr};
std::atomic<int> g_req{0};  // 0 none, 1 look up, 2 also re-read the display mode
INIT_ONCE g_display_thread_once = INIT_ONCE_STATIC_INIT;
BOOL CALLBACK start_display_thread(PINIT_ONCE, void*, void**);

// Called for every present; asks for a display look-up only for the paced
// chain (or before any), every kDisplayCheck presents.
void track_display(const void* chain, HWND hwnd_or_null, IDXGISwapChain* sc) {
    if (!config().fps_auto && !config().limiter_vblank && !config().frame_trace) return;
    const void* p = limiter::primary();
    if (p && p != chain) return;
    const int n = g_display_count.fetch_add(1, std::memory_order_relaxed);
    // Settings changed while the game runs: a full look-up now, not at the next check.
    const bool changed = config_generation() != g_display_gen.load(std::memory_order_relaxed);
    // No display yet (monitor info failed): retry more often, not every present.
    if (!changed && n % (g_display_at.load(std::memory_order_relaxed) >= 0 ? kDisplayCheck : 30)) return;
    HWND hwnd = hwnd_or_null;
    DXGI_SWAP_CHAIN_DESC d;
    if (!hwnd && sc && SUCCEEDED(sc->GetDesc(&d))) hwnd = d.OutputWindow;
    InitOnceExecuteOnce(&g_display_thread_once, start_display_thread, nullptr, nullptr);
    g_req_hwnd.store(hwnd, std::memory_order_relaxed);
    const int want = changed || n % (5 * kDisplayCheck) == 0 ? 2 : 1;
    int cur = g_req.load(std::memory_order_relaxed);
    while (cur < want && !g_req.compare_exchange_weak(cur, want, std::memory_order_release)) {
    }
}

// limiter::VblankClock over the scan line: the start of the last vertical
// blank is the sample's time minus the lines scanned since, at total lines
// per refresh. D3DKMTGetScanLine can block for tens of milliseconds (10-38 ms
// about once a second in a D3D11 game on an RTX 4060), so it is never called
// on the game's threads: a thread of the layer's own samples it every 100 ms
// and publishes the last blank, and the present extrapolates it by whole
// refresh periods (exact, from the display configuration).
const int64_t g_qpc_freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}();
constexpr DWORD kScanEveryMs = 100;
// Seqlock: odd while the sampler writes.
std::atomic<uint32_t> g_vbs_seq{0};
std::atomic<int64_t> g_vbs_blank{0}, g_vbs_period{0};
std::atomic<int> g_vbs_at{-1};

// One read of slot `at`'s scan line; false when it is unusable or the call
// took over 0.3 ms (the instant it describes is not known well enough).
bool scan_once(int at, int64_t* vblank, int64_t* period) {
    const PFN_KmtScanLine scan = g_kmt_scan.load(std::memory_order_acquire);
    if (at < 0 || !scan) return false;
    const DisplayInfo d = g_display[at];
    if (!d.adapter || d.refresh_mhz <= 0 || d.active_lines <= 0 || d.total_lines <= d.active_lines) return false;
    KmtGetScanLine s{d.adapter, d.source, 0, 0};
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    if (scan(&s) != 0) return false;
    QueryPerformanceCounter(&t1);
    if ((t1.QuadPart - t0.QuadPart) * 10000 > g_qpc_freq * 3) return false;
    const int64_t per = g_qpc_freq * 1000 / d.refresh_mhz;
    int64_t lines;  // since the blank started (the line after the last active one)
    if (s.in_vblank) {
        if (s.scan_line < static_cast<UINT>(d.active_lines)) return false;  // some drivers report 0 in the blank
        lines = s.scan_line - d.active_lines;
    } else {
        if (s.scan_line >= static_cast<UINT>(d.active_lines)) return false;
        lines = s.scan_line + (d.total_lines - d.active_lines);
    }
    *vblank = (t0.QuadPart + t1.QuadPart) / 2 - lines * per / d.total_lines;
    *period = per;
    return true;
}

// The display thread: the look-ups the present asked for, then a scan line
// sample, every 100 ms.
DWORD WINAPI sampler_main(void*) {
    for (;;) {
        if (const int req = g_req.exchange(0, std::memory_order_acquire))
            display_update(g_req_hwnd.load(std::memory_order_relaxed), req == 2);
        const int at = g_display_at.load(std::memory_order_acquire);
        int64_t vb = 0, per = 0;
        if (scan_once(at, &vb, &per)) {
            g_vbs_seq.fetch_add(1, std::memory_order_acq_rel);
            g_vbs_blank.store(vb, std::memory_order_relaxed);
            g_vbs_period.store(per, std::memory_order_relaxed);
            g_vbs_at.store(at, std::memory_order_relaxed);
            g_vbs_seq.fetch_add(1, std::memory_order_release);
        }
        Sleep(kScanEveryMs);
    }
}

BOOL CALLBACK start_display_thread(PINIT_ONCE, void*, void**) {
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, sampler_main, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}

bool vb_sample(void*, int64_t* vblank, int64_t* period) {
    const int at = g_display_at.load(std::memory_order_acquire);
    if (at < 0 || !g_kmt_scan.load(std::memory_order_relaxed)) return false;
    InitOnceExecuteOnce(&g_display_thread_once, start_display_thread, nullptr, nullptr);
    int64_t vb, per;
    int from;
    uint32_t s1, s2;
    int tries = 0;
    do {
        if (++tries > 64) return false;  // the writer is stuck mid-update: no clock this frame
        s1 = g_vbs_seq.load(std::memory_order_acquire);
        vb = g_vbs_blank.load(std::memory_order_relaxed);
        per = g_vbs_period.load(std::memory_order_relaxed);
        from = g_vbs_at.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        s2 = g_vbs_seq.load(std::memory_order_relaxed);
    } while ((s1 & 1) || s1 != s2);
    if (from != at || per <= 0) return false;  // none yet, or of another display
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - vb > 2 * g_qpc_freq) return false;  // the sampler stopped (or is stuck in the call)
    if (now.QuadPart > vb) vb += (now.QuadPart - vb) / per * per;  // the last blank at or before now
    *vblank = vb;
    *period = per;
    return true;
}
// Presents of the DXGI chain still waiting for a blank (frame statistics:
// flip model or full screen), -1 unknown. Only DXGI chains get this clock.
// Statistics that stopped moving (a composed window can keep answering with
// those of an earlier flip: the count then grows a present a frame) or a
// queue deeper than DXGI keeps are unknown, not a queue to drain.
int vb_pending(void*, const void* chain) {
    auto* sc = static_cast<IDXGISwapChain*>(const_cast<void*>(chain));
    UINT last = 0;
    DXGI_FRAME_STATISTICS st{};
    if (FAILED(sc->GetLastPresentCount(&last)) || FAILED(sc->GetFrameStatistics(&st))) return -1;
    if (last <= st.PresentCount) return 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (last - st.PresentCount > 16 || now.QuadPart - st.SyncQPCTime.QuadPart > g_qpc_freq / 4) return -1;
    return static_cast<int>(last - st.PresentCount);
}
const limiter::VblankClock g_vblank_clock{nullptr, vb_sample, vb_pending};

// The cap in millihertz (0 = off).
int cap_mhz() { return config().fps_auto ? g_auto_rate.load(std::memory_order_relaxed) : config().fps_limit_mhz; }
}  // namespace

namespace {
std::atomic<uint64_t> g_frame_start_ms{0};  // GetTickCount64 of the last vendor frame start
std::atomic<uint64_t> g_marker_ms{0};       // ... of the last marker standing in for one
}  // namespace

void pace_game_frame_start() {
    if (!config().limiter_game_sleep) return;
    g_frame_start_ms.store(GetTickCount64(), std::memory_order_relaxed);
    const int rate = cap_mhz();
    if (rate > 0) limiter::game_frame_start(rate, config().limiter_mode);
}

void pace_marker_frame_start() {
    if (!config().limiter_game_sleep) return;
    const uint64_t now = GetTickCount64();
    if (now - g_frame_start_ms.load(std::memory_order_relaxed) < 1000) return;
    g_marker_ms.store(now, std::memory_order_relaxed);
    const int rate = cap_mhz();
    if (rate > 0) limiter::game_frame_start(rate, config().limiter_mode);
}

void pace_fg_prepare() {
    if (!config().limiter_game_sleep) return;
    const uint64_t now = GetTickCount64();
    if (now - g_frame_start_ms.load(std::memory_order_relaxed) < 1000 ||
        now - g_marker_ms.load(std::memory_order_relaxed) < 1000)
        return;
    const int rate = cap_mhz();
    if (rate > 0) limiter::game_frame_start(rate, config().limiter_mode);
}

// Vulkan: the vblank clock with the chain's own pending count (present
// wait), when the layer could give it one.
uint32_t pace_before_present_any(const void* chain, const limiter::GpuFence* gpu, const VkPacing* vk) {
    track_display(chain, nullptr, nullptr);
    const int rate = cap_mhz();
    if (rate <= 0) return 0;
    if (!gpu_feedback()) gpu = nullptr;
    limiter::VblankClock clock = g_vblank_clock;
    const limiter::VblankClock* vb = nullptr;
    if (config().limiter_vblank && vk && (vk->tearing || vk->pending)) {
        limiter::set_vblank_lead(config().limiter_vblank_lead_us);
        limiter::set_tearline(config().limiter_tearline_us);
        clock.self = vk->self;
        clock.pending = vk->pending;
        // An immediate present tears only in a window covering its monitor
        // (independent flip); else the compositor shows it at a blank.
        clock.tearing = vk->tearing && g_window_covers.load(std::memory_order_relaxed);
        if (vk->tearing && !clock.tearing) clock.pending = nullptr;  // composed: no queue it can see
        vb = &clock;
    }
    const uint32_t waited = limiter::before_present(chain, rate, config().limiter_mode, gpu, vb);
    if (vb) vblank_report();
    osd_present(chain, waited);
    return waited;
}


// Under DXVK (host.h): the D3D11 layer paces the game thread; DXVK presents
// later on its own thread, a varying time after. Here each present only
// snaps to the display: it waits for the next point of the refresh grid (the
// blank for a tearing present, a lead before it otherwise) and never shows a
// frame fewer refreshes after the last than the cap gives (n refreshes per
// frame). A frame that comes late goes at the next point. So the wait is at
// most a refresh, or what keeps the frames n refreshes apart: DXVK's thread is
// not held a whole frame (that queued every frame a frame behind the input).
namespace {
int64_t g_snap_last = 0;                // the last release point (g_ring_lock held by the caller)
int64_t g_snap_expect = 0;              // the blank the last released frame is due on
std::atomic<int64_t> g_snap_per{0};     // the refresh period at the last snap
}  // namespace

int64_t pace_snap_plan(const void* chain, const VkPacing* vk, int64_t now) {
    track_display(chain, nullptr, nullptr);
    const int rate = cap_mhz();
    if (rate <= 0 || !config().limiter_vblank || !pacing_main_chain(chain)) return 0;
    int64_t vt = 0, per = 0;
    if (!vb_sample(nullptr, &vt, &per) || per <= 0) return 0;
    const int64_t interval = g_qpc_freq * 1000 / rate;  // rate in mHz
    const int64_t n = std::max<int64_t>(1, (interval + per / 2) / per);
    // As the limiter's lock: only a cap at the refresh rate or a whole fraction
    // of it, within 0.5% (144 on 240 Hz would be held to 120, Auto below a VRR
    // refresh to every blank); otherwise DXVK's presents go out as they come.
    if (std::abs(interval - n * per) * 200 > interval) return 0;
    const bool tearing = vk && vk->tearing && g_window_covers.load(std::memory_order_relaxed);
    // A V-Sync present shows at the first blank after the GPU finished the
    // frame: the widest lead (3/4 of a refresh, as the limiter's) leaves the GPU
    // the most time; a frame it misses shows a refresh late and the next one
    // early (4 + 2 refreshes instead of 3 + 3).
    const int64_t off = tearing ? config().limiter_tearline_us * g_qpc_freq / 1000000
                                : -std::max<int64_t>(config().limiter_vblank_lead_us * g_qpc_freq / 1000000, per * 3 / 4);
    // The first grid point at or after now.
    int64_t t = vt + off;
    t += ((now - t) / per) * per;
    while (t < now) t += per;
    while (t - per >= now) t -= per;
    // n refreshes after the last (on the same grid, re-snapped against drift).
    if (g_snap_last && now - g_snap_last < 4 * n * per) {
        int64_t due = g_snap_last + n * per;
        due = vt + off + ((due - (vt + off) + per / 2) / per) * per;
        // To the host: the margin this frame had before the point it was due on
        // (negative: late), host.h.
        session_layer_wait(static_cast<int32_t>(std::clamp<int64_t>((due - now) * 1000000 / g_qpc_freq, -50000, 50000)));
        if (due > t) t = due;
    }
    g_snap_last = t;
    g_snap_expect = tearing ? t : t - off;  // V-Sync: the blank its lead is before
    g_snap_per.store(per, std::memory_order_relaxed);
    return t;
}

uint32_t pace_snap_wait(int64_t t, int64_t arrived) {
    if (!t) return 0;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    if (t > q.QuadPart) {
        limiter::hold_until(t);
        QueryPerformanceCounter(&q);
    }
    return static_cast<uint32_t>((q.QuadPart - arrived) * 1000000 / g_qpc_freq);
}

void pace_snap_osd(const void* chain, int64_t t, uint32_t waited) {
    if (t) osd_present(chain, waited);
}

uint32_t pace_snap_any(const void* chain, const VkPacing* vk) {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const int64_t t = pace_snap_plan(chain, vk, q.QuadPart);
    const uint32_t waited = pace_snap_wait(t, q.QuadPart);
    pace_snap_osd(chain, t, waited);
    return waited;
}

int64_t pace_snap_expected() { return g_snap_expect; }

uint32_t pace_snap_shown(int64_t shown, int64_t expected, int64_t* blank) {
    const int64_t per = g_snap_per.load(std::memory_order_relaxed);
    if (per <= 0) return 0;
    const int64_t late = shown - expected;
    // (Present wait completes before the blank on NVIDIA's driver, FF7R under
    // DXVK: 99% of frames "shown" before the blank they were due on, none a
    // refresh after. So a frame the GPU finished late cannot be told from
    // here, and nothing holds the next one for it.)
    // The flip happened at a blank, the waiter wakes a varying moment after it
    // (up to about half a refresh): a frame's blank is the one it was due on,
    // or as many refreshes after as it came late, and the time between two
    // frames a whole number of refreshes. (Waiter thread only.)
    static int64_t s_prev = 0, s_time = 0;
    static uint32_t s_refresh = 0;
    const int64_t k_late = expected && late > per / 2 ? (late + per / 2) / per : 0;
    const int64_t at = (expected ? expected : shown) + k_late * per;
    int64_t steps = s_prev ? (at - s_prev + per / 2) / per : 0;
    if (steps < 1 || steps > 240) steps = 1;  // a stall or a restart: the graph starts over anyway
    s_prev = at;
    s_time = s_time ? s_time + steps * per : shown;
    s_refresh += static_cast<uint32_t>(steps);
    if (blank) *blank = s_time;
    return s_refresh;
}

uint32_t pace_after_present_any(const void* chain, const limiter::GpuFence* gpu) {
    const int rate = cap_mhz();
    if (!gpu_feedback()) gpu = nullptr;
    return rate > 0 ? limiter::after_present(chain, rate, config().limiter_mode, gpu) : 0;
}

UINT pace_present_sync(const void* chain, UINT sync, UINT* flags) {
    // The limiter paces one chain: others (a second window, overlays, SDKs)
    // keep their presents untouched.
    if (chain != limiter::primary()) return sync;
    if (!config().limiter_vblank || cap_mhz() <= 0) return sync;
    // When the limiter holds (kPresentEdge from the start; low latency once
    // the GPU tail outgrew its lead). Tearing presents (scan line sync) keep
    // the game's choice; any other is shown at a blank anyway (V-Sync, forced V-Sync, flip model without
    // ALLOW_TEARING, the compositor), so holding n blanks only evens it out.
    const limiter::Stats s = limiter::stats();
    const int n = s.vblank_refreshes;
    // DO_NOT_WAIT: a held queue would refuse it far more often.
    const bool hold = s.vblank_hold && !s.tearline && n >= 2 && n <= 4 && sync < static_cast<UINT>(n) &&
                      !(*flags & DXGI_PRESENT_DO_NOT_WAIT);
    static int logged = -1;  // present thread only
    if ((hold ? n : 0) != logged) {
        logged = hold ? n : 0;
        if (hold) logf("limiter: presenting with sync interval %d (V-Sync, %d refreshes a frame)", n, n);
        else logf("limiter: game's sync interval %u", sync);
    }
    if (!hold) return sync;
    // ALLOW_TEARING is invalid with a sync interval; RESTART would discard the
    // frame waiting for its blanks whenever the next one comes (recompiled
    // games present with it): the held queue is the point.
    *flags &= ~(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_RESTART);
    return static_cast<UINT>(n);
}

// D3D11/D3D12: with the swap chain's GPU fence (limiter mode 1) and, with
// limiter_vblank, the display's vblank clock.
uint32_t pace_before_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    track_display(sc, nullptr, sc);
    const int rate = cap_mhz();
    if (rate <= 0) return 0;
    limiter::VblankClock clock = g_vblank_clock;
    const limiter::VblankClock* vb = nullptr;
    // Handed off (host.h): DXVK presents later on its own thread, where the
    // Vulkan layer snaps the frame to the display (pace_snap_any): the cadence
    // here, the blanks there.
    if (config().limiter_vblank && !session_handed_off()) {
        limiter::set_vblank_lead(config().limiter_vblank_lead_us);
        limiter::set_tearline(config().limiter_tearline_us);
        clock.can_hold = true;  // pace_present_sync picks the sync interval
        // Without V-Sync a flip model present tears only with ALLOW_TEARING in
        // a window covering its monitor (independent flip; else the compositor
        // shows it at a blank); exclusive full screen always.
        if (sync == 0) {
            BOOL fs = FALSE;
            clock.tearing = ((flags & DXGI_PRESENT_ALLOW_TEARING) && g_window_covers.load(std::memory_order_relaxed)) ||
                            (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr)) && fs);
            // V-Sync forced by the NVIDIA driver (on, Fast Sync) shows a tearing present at a blank: no
            // tear to place, so lock like V-Sync (a lead before the blank).
            // (Read for any sync 0 present, so it is known by the time it tears.)
            // Its frame statistics are not the queue the driver keeps (they
            // read as frames left pending, and the lock drained and gave up),
            // so lock as without them: a fraction of the refresh only.
            if (nvidia_driver_vsync() == 1 && clock.tearing) {
                clock.tearing = false;
                clock.pending = nullptr;
            }
            // (No sync interval hold for tearing presents: on a chain made for
            // tearing (FF7R) the frame statistics stop moving while it presents
            // with an interval, the hold then turns off and on every ~250 ms.)
        }
        vb = &clock;
    }
    // Waiting right before the present: D3D11 holds the frame's last commands
    // until the present, so the GPU would idle through the wait and finish
    // the frame after it, unevenly. Send them now (mode 1 does it in submit).
    if (config().limiter_mode == limiter::kPresentEdge) {
        ChainFence* c = chain_fence(sc);
        if (c && !c->made) fence_make(*c);
        if (c && c->ctx) c->ctx->Flush();
    }
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    const uint32_t waited = limiter::before_present(sc, rate, config().limiter_mode, f ? &f->api : nullptr, vb);
    if (vb) vblank_report();
    osd_present(sc, waited);
    return waited;
}

// limiter_reflex, at the frame start (after the present): one chain at a
// time sleeps in the driver; its device gets Reflex the first time. The
// chain the limiter paces takes it over, and so does any chain once the
// current one has been silent for a second (the same rule as the limiter's
// primary, which also covers games without a cap). True when this present
// slept.
static bool reflex_frame_start(IDXGISwapChain* sc) {
    if (!config().limiter_reflex || reflex_game_owned()) return false;
    const uint64_t now = GetTickCount64();
    IDXGISwapChain* cur = g_reflex_sc.load(std::memory_order_acquire);
    if (cur != sc) {
        const void* paced = limiter::primary();
        const bool take = !cur || (paced == sc && paced != cur) ||
                          now - g_reflex_seen.load(std::memory_order_relaxed) > 1000;
        if (!take) return false;
    }
    ChainFence* f = chain_of(sc);
    if (!f) return false;
    if (!f->reflex_tried) {
        f->reflex_tried = true;
        IUnknown* dev = f->dev11;
        ID3D12Device* d12 = nullptr;
        if (!dev && f->queue && SUCCEEDED(f->queue->GetDevice(IID_PPV_ARGS(&d12)))) {
            d12->Release();  // the queue holds it
            dev = d12;
        }
        if (dev && reflex_inject(dev)) f->reflex_dev = dev;
    }
    if (!f->reflex_dev) return false;
    if (cur != sc && !g_reflex_sc.compare_exchange_strong(cur, sc)) return false;
    g_reflex_seen.store(now, std::memory_order_relaxed);
    reflex_sleep(f->reflex_dev);
    return true;
}

uint32_t pace_after_present(IDXGISwapChain* sc) {
    // The driver's sleep comes first. The limiter's own GPU hold stays on with
    // it: in a GPU-bound bench injected Reflex alone left ~1 s of frames queued
    // (the hold: ~27 ms), and with Reflex working the hold finds nothing to wait for.
    reflex_frame_start(sc);
    const int rate = cap_mhz();
    if (rate <= 0) return 0;
    ChainFence* f = gpu_feedback() ? chain_fence(sc) : nullptr;
    return limiter::after_present(sc, rate, config().limiter_mode, f ? &f->api : nullptr);
}

namespace {
std::atomic<const void*> g_trace_chain{nullptr};
std::atomic<uint64_t> g_trace_seen{0};  // GetTickCount64 of its last present
}  // namespace

ID3D12CommandQueue* pacing_queue(IDXGISwapChain* sc) {
    ChainFence* f = chain_of(sc);
    return f ? f->queue : nullptr;
}

bool pacing_trace_chain(const void* chain) { return config().frame_trace && pacing_main_chain(chain); }

bool pacing_main_chain(const void* chain) {
    if (const void* p = limiter::primary()) return p == chain;
    const uint64_t now = GetTickCount64();
    const void* cur = g_trace_chain.load(std::memory_order_relaxed);
    if (cur != chain) {
        if (cur && now - g_trace_seen.load(std::memory_order_relaxed) <= 1000) return false;
        if (!g_trace_chain.compare_exchange_strong(cur, chain)) return false;
    }
    g_trace_seen.store(now, std::memory_order_relaxed);
    return true;
}

bool pacing_trace_gpu(IDXGISwapChain* sc, uint64_t index) {
    if (!index || !config().frame_trace) return false;
    ChainFence* f = chain_of(sc);
    if (!f || f->tbad || (!f->tmade && !trace_make(*f))) return false;
    const uint64_t v = f->tvalue + 1;
    if (FAILED(f->t12 ? f->queue->Signal(f->t12, v) : f->tctx->Signal(f->t11, v))) return false;
    f->tvalue = v;
    void* ev = trace_gpu_begin(index);
    if (!ev) return false;
    const HRESULT hr = f->t12 ? f->t12->SetEventOnCompletion(v, ev) : f->t11->SetEventOnCompletion(v, ev);
    if (FAILED(hr)) {
        trace_gpu_cancel();
        return false;
    }
    trace_gpu_commit();
    return true;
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
        c.made = c.unsupported = c.reflex_tried = false;
        c.tvalue = 0;
        c.tmade = c.tbad = false;
        c.reflex_dev = nullptr;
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
