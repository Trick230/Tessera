// SPDX-License-Identifier: GPL-3.0-or-later
// Frame limiter benchmark: a synthetic game whose CPU work varies, with
// heavier frames, stutters and a sustained load step. The app writes when
// each frame started (input sampled: its previous Present returned) and when
// its work ended; the layer's session log has when each Present was released.
//   d3d11_smoke --limiter-bench <fps> <csv> [d3d12]   (d3d12: run with the layer as dxgi.dll)
//   d3d11_smoke --limiter-report <sessions dir> <csv> <fps>
//   d3d11_smoke --limiter-gpubench <fps>   GPU-bound game: latency to GPU completion and frame rate
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

#include "tessera/session_format.h"

namespace {
int bench_fail(const char* what) {
    std::printf("FAIL: %s\n", what);
    return 1;
}

enum Kind : int { kNormal = 0, kHeavy = 1, kStutter = 2, kStep = 3 };
constexpr int kFrames = 480;

int64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Deterministic load in fractions of the frame interval.
Kind frame_kind(int i) {
    if (i % 120 == 60) return kStutter;
    if (i >= 240 && i < 300) return kStep;
    if (i % 25 == 7) return kHeavy;
    return kNormal;
}
double frame_work(int i, uint32_t& rng) {
    rng = rng * 1664525u + 1013904223u;
    const double noise = (rng >> 8) / double(1u << 24);  // [0, 1)
    switch (frame_kind(i)) {
        case kStutter: return 2.7;
        case kStep: return 0.60 + 0.10 * noise;
        case kHeavy: return 0.66;
        default: return 0.42 + 0.12 * noise;
    }
}

struct Row {
    int64_t start, end;
    int kind;
};

// Keeps a CPU busy until stopped.
DWORD WINAPI load_main(void* p) {
    auto& stop = *static_cast<std::atomic<bool>*>(p);
    while (!stop.load(std::memory_order_relaxed)) YieldProcessor();
    return 0;
}

// Reads the clock about every `step` ticks until stopped.
struct ClockWorker {
    std::atomic<bool> stop{false};
    int64_t step = 0;
};
DWORD WINAPI clock_worker_main(void* p) {
    auto& w = *static_cast<ClockWorker*>(p);
    int64_t next = qpc();
    while (!w.stop.load(std::memory_order_relaxed)) {
        const int64_t now = qpc();
        if (now < next) {
            YieldProcessor();
            continue;
        }
        next = now + w.step;
        Sleep(0);
    }
    return 0;
}

// D3D12: a queue and a flip swap chain from a DXGI factory, the path a D3D12
// game takes (the layer sees it as dxgi.dll). Nothing is rendered: the back
// buffers stay in the present state.
IDXGISwapChain* d3d12_swapchain(HWND wnd, IUnknown** keep) {
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return nullptr;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    ID3D12CommandQueue* queue = nullptr;
    const HRESULT qhr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    dev->Release();
    if (FAILED(qhr)) return nullptr;
    IDXGIFactory2* factory = nullptr;
    IDXGISwapChain1* sc = nullptr;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        DXGI_SWAP_CHAIN_DESC1 d = {};
        d.Width = d.Height = 64;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        factory->CreateSwapChainForHwnd(queue, wnd, &d, nullptr, nullptr, &sc);
        factory->Release();
    }
    if (!sc) {
        queue->Release();
        return nullptr;
    }
    *keep = queue;
    return sc;
}

IDXGISwapChain* d3d11_swapchain(HWND wnd, IUnknown** keep) {
    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferDesc = {64, 64, {0, 1}, DXGI_FORMAT_R8G8B8A8_UNORM};
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = wnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &desc, &sc, &dev, nullptr, nullptr)))
        return nullptr;
    *keep = dev;
    return sc;
}

// --limiter-gpubench: records each frame's GPU completion time.
struct GpuWaiter {
    ID3D11Fence* fence;
    uint64_t base;
    int64_t* done;
    int frames;
    std::atomic<int> submitted{0};
    std::atomic<bool> stop{false};
};

DWORD WINAPI gpu_waiter_main(void* p) {
    GpuWaiter& w = *static_cast<GpuWaiter*>(p);
    const HANDLE wev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (int i = 0; i < w.frames; ++i) {
        while (w.submitted.load(std::memory_order_acquire) <= i && !w.stop.load()) Sleep(0);
        if (w.stop.load()) break;
        w.fence->SetEventOnCompletion(w.base + i + 1, wev);
        WaitForSingleObject(wev, 10000);
        w.done[i] = qpc();
    }
    CloseHandle(wev);
    return 0;
}
}  // namespace

int limiter_bench(int fps, const wchar_t* csv, bool d3d12) {
    if (fps < 20) return bench_fail("fps");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_limiter_bench";
    RegisterClassW(&wc);
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"limiter bench", WS_OVERLAPPEDWINDOW, 0, 0, 320, 180,
                                     nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    IUnknown* keep = nullptr;
    IDXGISwapChain* sc = d3d12 ? d3d12_swapchain(wnd, &keep) : d3d11_swapchain(wnd, &keep);
    if (!sc) return bench_fail("device");
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double interval = double(freq.QuadPart) / fps;
    std::vector<Row> rows;
    rows.reserve(kFrames);
    uint32_t rng = 12345;
    // A worker thread reading the clock all frame long (engines' job systems,
    // audio): the console clock must not hold the frame start for its reads.
    // Only with TESSERA_BENCH_WORKER=1 (the console clock checks): the other
    // checks' bounds were set without a busy core.
    ClockWorker worker;
    worker.step = static_cast<int64_t>(interval / 32);
    wchar_t want_worker[4] = {};
    HANDLE wth = nullptr;
    if (GetEnvironmentVariableW(L"TESSERA_BENCH_WORKER", want_worker, 4) && want_worker[0] == L'1') {
        wth = CreateThread(nullptr, 0, clock_worker_main, &worker, 0, nullptr);
        if (!wth) return bench_fail("worker thread");
    }
    // TESSERA_BENCH_LOAD=<n>: n threads keeping a CPU busy all along (a loaded
    // job system), and TESSERA_BENCH_WARMUP=<frames> presented first and not
    // measured (the core partition finds its threads in a few seconds).
    wchar_t env[16] = {};
    const int load = GetEnvironmentVariableW(L"TESSERA_BENCH_LOAD", env, 16) ? std::clamp(_wtoi(env), 0, 64) : 0;
    const int warmup = GetEnvironmentVariableW(L"TESSERA_BENCH_WARMUP", env, 16) ? std::clamp(_wtoi(env), 0, 3600) : 0;
    static std::atomic<bool> load_stop;  // static: loaders outlive an early return (the process ends then)
    load_stop.store(false);
    HANDLE loaders[64] = {};
    for (int i = 0; i < load; ++i)
        loaders[i] = CreateThread(nullptr, 0, load_main, &load_stop, 0, nullptr);
    bool warm_ok = true;
    for (int i = 0; i < warmup && warm_ok; ++i) {
        const int64_t end = qpc() + static_cast<int64_t>(0.45 * interval);
        while (qpc() < end) YieldProcessor();
        warm_ok = SUCCEEDED(sc->Present(0, 0));
    }
    if (!warm_ok) {
        load_stop.store(true);
        worker.stop.store(true);
        for (int i = 0; i < load; ++i)
            if (loaders[i]) WaitForSingleObject(loaders[i], INFINITE);
        if (wth) WaitForSingleObject(wth, INFINITE);
        return bench_fail("present");
    }
    if (FAILED(sc->Present(0, 0))) return bench_fail("initial present");
    for (int i = 0; i < kFrames; ++i) {
        const int64_t start = qpc();
        const int64_t end = start + static_cast<int64_t>(frame_work(i, rng) * interval);
        while (qpc() < end) YieldProcessor();
        rows.push_back({start, qpc(), frame_kind(i)});
        if (FAILED(sc->Present(0, 0))) return bench_fail("present");
    }
    if (wth) {
        worker.stop.store(true);
        WaitForSingleObject(wth, INFINITE);
        CloseHandle(wth);
    }
    load_stop.store(true);
    for (int i = 0; i < load; ++i)
        if (loaders[i]) {
            WaitForSingleObject(loaders[i], INFINITE);
            CloseHandle(loaders[i]);
        }
    sc->Release();
    keep->Release();
    DestroyWindow(wnd);
    FILE* f = nullptr;
    if (_wfopen_s(&f, csv, L"w") || !f) return bench_fail("open csv");
    std::fprintf(f, "start_qpc,work_end_qpc,kind\n");
    for (const auto& r : rows) std::fprintf(f, "%lld,%lld,%d\n", r.start, r.end, r.kind);
    std::fclose(f);
    return 0;
}

int limiter_report(const wchar_t* dir, const wchar_t* csv, int fps) {
    std::vector<Row> rows;
    FILE* f = nullptr;
    if (_wfopen_s(&f, csv, L"r") || !f) return bench_fail("open csv");
    char line[128];
    std::fgets(line, sizeof line, f);
    Row r{};
    while (fscanf_s(f, "%lld,%lld,%d", &r.start, &r.end, &r.kind) == 3) rows.push_back(r);
    std::fclose(f);

    wchar_t pattern[MAX_PATH], path[MAX_PATH] = {};
    swprintf_s(pattern, L"%s\\*.tsess", dir);
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return bench_fail("no session file");
    FILETIME newest = {};
    do {
        if (CompareFileTime(&fd.ftLastWriteTime, &newest) > 0) {
            newest = fd.ftLastWriteTime;
            swprintf_s(path, L"%s\\%s", dir, fd.cFileName);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (_wfopen_s(&f, path, L"rb") || !f) return bench_fail("open session");
    TesseraSessionHeader hdr;
    if (std::fread(&hdr, sizeof hdr, 1, f) != 1 || std::memcmp(hdr.magic, TESSERA_SESSION_MAGIC, 8) != 0)
        return bench_fail("session header");
    std::vector<int64_t> released;
    TesseraRecord rec;
    while (std::fread(&rec, sizeof rec, 1, f) == 1)
        if (rec.kind == TESSERA_REC_FRAME) released.push_back(static_cast<int64_t>(rec.qpc));
    std::fclose(f);
    if (rows.size() < 100 || released.size() < rows.size()) return bench_fail("frame count");
    released.erase(released.begin(), released.end() - rows.size());  // drop the initial Present

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double ms = 1000.0 / freq.QuadPart, interval = 1000.0 / fps;
    std::vector<double> latency, after_stutter, deviation, anim, anim_steady;
    int short_after = 0, misses = 0, anim_over = 0;
    double latency_sum = 0, anim_sum = 0;
    for (size_t i = 1; i < rows.size(); ++i) {
        const double lat = (released[i] - rows[i].start) * ms;
        const double gap = (released[i] - released[i - 1]) * ms;
        // Animation error: the game's frame time (its clock at frame start,
        // the console clock's when on) against the interval its present got.
        const double err = std::fabs((rows[i].start - rows[i - 1].start) * ms - gap);
        anim.push_back(err);
        anim_sum += err;
        anim_over += err > 1.0;
        // Presents on the cadence (this one and the one before): what is left
        // is when the frame started (the start hold, the present's own time).
        if (i >= 2 && std::fabs(gap - interval) < 0.2 &&
            std::fabs((released[i - 1] - released[i - 2]) * ms - interval) < 0.2)
            anim_steady.push_back(err);
        const bool stutter = rows[i].kind == kStutter;
        const bool recovering = rows[i - 1].kind == kStutter || (i >= 2 && rows[i - 2].kind == kStutter) ||
                                (i >= 3 && rows[i - 3].kind == kStutter);
        if (!stutter) {
            latency.push_back(lat);
            latency_sum += lat;
            deviation.push_back(std::fabs(gap - interval));
            if (gap > interval * 1.1) ++misses;
        }
        if (recovering) {
            after_stutter.push_back(lat);
            if (gap < interval * 0.9) ++short_after;
        }
    }
    const auto pct = [](std::vector<double> v, double p) {
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
    };
    double sd = 0, mean_dev = 0;
    for (double d : deviation) mean_dev += d;
    mean_dev /= deviation.size();
    for (double d : deviation) sd += d * d;
    sd = std::sqrt(sd / deviation.size());
    std::printf("limiter: latency mean=%.2f p50=%.2f p99=%.2f ms, after stutter max=%.2f ms, "
                "cadence rms=%.3f p99=%.3f ms, short after stutter=%d, misses=%d/%zu\n",
                latency_sum / latency.size(), pct(latency, 0.5), pct(latency, 0.99),
                *std::max_element(after_stutter.begin(), after_stutter.end()), sd, pct(deviation, 0.99),
                short_after, misses, deviation.size());
    double steady_sum = 0;
    for (double e : anim_steady) steady_sum += e;
    std::printf("animation error: mean=%.3f p99=%.3f ms, over 1 ms=%d/%zu; on cadence mean=%.3f p99=%.3f ms (%zu)\n",
                anim_sum / anim.size(), pct(anim, 0.99), anim_over, anim.size(),
                anim_steady.empty() ? 0.0 : steady_sum / anim_steady.size(),
                anim_steady.empty() ? 0.0 : pct(anim_steady, 0.99), anim_steady.size());
    return 0;
}

// --limiter-display <fps> [frames]: the bench's load in a borderless window
// covering the primary monitor (independent flip, so the display's frame
// statistics are real), flip model with 4 buffers. Each present's time on
// screen comes from DXGI's frame statistics; the game's clock is
// QueryPerformanceCounter through the import table (the console clock's when
// on), latency is measured with the real clock. Prints the display's cadence:
// frames shown more than 1.5 intervals after the one before (a hitch), the
// animation error (the game's frame time against its time on screen) and the
// latency from frame start to screen.
int limiter_display(int fps, int frames) {
    if (fps < 20 || frames < 120) return bench_fail("fps or frames");
    using Qpc = BOOL(WINAPI*)(LARGE_INTEGER*);
    const auto real_qpc_fn = reinterpret_cast<Qpc>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryPerformanceCounter"));
    if (!real_qpc_fn) return bench_fail("real clock");
    const auto real_qpc = [&] {
        LARGE_INTEGER t;
        real_qpc_fn(&t);
        return t.QuadPart;
    };
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_limiter_display";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&wc);
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    const HWND wnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"limiter display", WS_POPUP | WS_VISIBLE, 0, 0,
                                     w, h, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGIFactory2* factory = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return bench_fail("device");
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = static_cast<UINT>(w);
    d.Height = static_cast<UINT>(h);
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 4;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = nullptr;
    if (FAILED(factory->CreateSwapChainForHwnd(dev, wnd, &d, nullptr, nullptr, &sc))) return bench_fail("swap chain");
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double interval = double(freq.QuadPart) / fps, ms = 1000.0 / freq.QuadPart;
    struct Frame {
        int64_t start, real_start;
        UINT id;
        int kind;
    };
    std::vector<Frame> fr;
    fr.reserve(frames);
    std::vector<std::pair<UINT, int64_t>> shown;  // present id -> first time seen on screen
    shown.reserve(frames * 2);
    const auto poll = [&] {
        DXGI_FRAME_STATISTICS st;
        if (SUCCEEDED(sc->GetFrameStatistics(&st)) && st.PresentCount &&
            (shown.empty() || shown.back().first != st.PresentCount))
            shown.push_back({st.PresentCount, st.SyncQPCTime.QuadPart});
    };
    uint32_t rng = 12345;
    const float grey[4] = {0.02f, 0.02f, 0.02f, 1.0f};
    // TESSERA_DISPLAY_SYNC=<n>: present with that sync interval (DXGI's own behaviour, without a cap).
    wchar_t sync_text[8] = {};
    const UINT sync = GetEnvironmentVariableW(L"TESSERA_DISPLAY_SYNC", sync_text, 8) ? _wtoi(sync_text) : 0;
    for (int i = 0; i < 60; ++i) sc->Present(0, 0);  // settle into independent flip
    for (int i = 0; i < frames; ++i) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        const int64_t start = qpc(), real_start = real_qpc();
        const int64_t end = start + static_cast<int64_t>(frame_work(i, rng) * interval);
        while (qpc() < end) YieldProcessor();
        ID3D11Texture2D* bb = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        sc->GetBuffer(0, IID_PPV_ARGS(&bb));
        dev->CreateRenderTargetView(bb, nullptr, &rtv);
        ctx->ClearRenderTargetView(rtv, grey);
        rtv->Release();
        bb->Release();
        if (FAILED(sc->Present(sync, 0))) return bench_fail("present");
        UINT id = 0;
        sc->GetLastPresentCount(&id);
        fr.push_back({start, real_start, id, frame_kind(i)});
        poll();
    }
    const int64_t until = real_qpc() + freq.QuadPart / 4;
    while (real_qpc() < until) {
        poll();
        Sleep(1);
    }
    sc->Release();
    factory->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(wnd);

    std::vector<double> anim, lat;
    int hitches = 0, pairs = 0, mapped = 0;
    size_t s = 0;
    std::vector<int64_t> disp(fr.size(), 0);
    for (size_t i = 0; i < fr.size(); ++i) {
        while (s < shown.size() && shown[s].first < fr[i].id) ++s;
        if (s < shown.size() && shown[s].first == fr[i].id) {
            disp[i] = shown[s].second;
            ++mapped;
        }
    }
    for (size_t i = 1; i < fr.size(); ++i) {
        if (!disp[i]) continue;
        lat.push_back((disp[i] - fr[i].real_start) * ms);
        if (!disp[i - 1]) continue;
        const double gap = (disp[i] - disp[i - 1]) * ms;
        ++pairs;
        hitches += gap > 1500.0 / fps;
        anim.push_back(std::fabs((fr[i].start - fr[i - 1].start) * ms - gap));
    }
    if (anim.empty()) return bench_fail("no frame statistics (composed, not independent flip?)");
    // TESSERA_DISPLAY_CSV=<path>: the frames, for a closer look.
    wchar_t csv[MAX_PATH];
    FILE* f = nullptr;
    if (GetEnvironmentVariableW(L"TESSERA_DISPLAY_CSV", csv, MAX_PATH) && !_wfopen_s(&f, csv, L"w") && f) {
        std::fprintf(f, "i,kind,start_ms,real_start_ms,shown_ms\n");
        const int64_t t0 = fr[0].real_start;
        for (size_t i = 0; i < fr.size(); ++i)
            std::fprintf(f, "%zu,%d,%.3f,%.3f,%.3f\n", i, fr[i].kind, (fr[i].start - fr[0].start) * ms,
                         (fr[i].real_start - t0) * ms, disp[i] ? (disp[i] - t0) * ms : -1.0);
        std::fclose(f);
    }
    const auto pct = [](std::vector<double> v, double p) {
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
    };
    double asum = 0, lsum = 0;
    int over = 0;
    for (double a : anim) asum += a, over += a > 1.0;
    for (double l : lat) lsum += l;
    std::printf("display: %d/%zu frames seen, hitches %d/%d, animation error mean=%.3f p99=%.3f ms over 1 ms=%d, "
                "latency mean=%.2f p99=%.2f ms\n",
                mapped, fr.size(), hitches, pairs, asum / anim.size(), pct(anim, 0.99), over, lsum / lat.size(),
                pct(lat, 0.99));
    return 0;
}

// A game the GPU cannot keep at the cap: light CPU work, GPU work (texture
// copies) calibrated to 1.3 intervals. Latency = frame start -> GPU done with
// the frame, timed by a thread waiting on the app's own fence. Prints
// "SKIP" when the device has no D3D11 fences.
int limiter_gpubench(int fps) {
    if (fps < 20) return bench_fail("fps");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_limiter_gpubench";
    RegisterClassW(&wc);
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"limiter gpu bench", WS_OVERLAPPEDWINDOW, 0, 0, 320,
                                     180, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    IUnknown* keep = nullptr;
    IDXGISwapChain* sc = d3d11_swapchain(wnd, &keep);
    if (!sc) return bench_fail("device");
    ID3D11Device5* dev = nullptr;
    ID3D11DeviceContext* ctx0 = nullptr;
    ID3D11DeviceContext4* ctx = nullptr;
    ID3D11Fence* fence = nullptr;
    if (FAILED(keep->QueryInterface(IID_PPV_ARGS(&dev))) || (dev->GetImmediateContext(&ctx0), false) ||
        FAILED(ctx0->QueryInterface(IID_PPV_ARGS(&ctx))) ||
        FAILED(dev->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::printf("SKIP gpubench: no D3D11 fence\n");
        return 0;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 2048;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex[2] = {};
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex[0])) || FAILED(dev->CreateTexture2D(&td, nullptr, &tex[1])))
        return bench_fail("textures");
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double interval = double(freq.QuadPart) / fps;
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t value = 0;
    const auto gpu_work = [&](int copies) {
        for (int c = 0; c < copies; ++c) ctx->CopyResource(tex[c & 1], tex[(c + 1) & 1]);
    };
    const auto timed = [&](int copies) {  // GPU time of `copies`, qpc ticks
        const int64_t t0 = qpc();
        gpu_work(copies);
        ctx->Signal(fence, ++value);
        ctx->Flush();
        fence->SetEventOnCompletion(value, ev);
        WaitForSingleObject(ev, 10000);
        return static_cast<double>(qpc() - t0);
    };
    timed(4);  // warm-up
    int copies = 1;
    while (copies < 8192 && timed(copies) < 0.3 * interval) copies *= 2;
    copies = std::max(1, static_cast<int>(copies * 1.3 * interval / timed(copies)));
    const double gpu_ms = timed(copies) * 1000.0 / freq.QuadPart;

    constexpr int kGpuFrames = 360;
    const uint64_t base = value;
    std::vector<int64_t> start(kGpuFrames), done(kGpuFrames, 0);
    // Completion times on a thread of their own.
    GpuWaiter w{fence, base, done.data(), kGpuFrames};
    const HANDLE waiter = CreateThread(nullptr, 0, gpu_waiter_main, &w, 0, nullptr);
    if (!waiter) return bench_fail("waiter thread");
    const auto stop_waiter = [&] {
        w.stop.store(true);
        WaitForSingleObject(waiter, INFINITE);
        CloseHandle(waiter);
    };
    if (FAILED(sc->Present(0, 0))) {
        stop_waiter();
        return bench_fail("initial present");
    }
    for (int i = 0; i < kGpuFrames; ++i) {
        start[i] = qpc();
        const int64_t end = start[i] + static_cast<int64_t>(0.3 * interval);
        while (qpc() < end) YieldProcessor();
        gpu_work(copies);
        ctx->Signal(fence, base + i + 1);
        w.submitted.store(i + 1, std::memory_order_release);
        if (FAILED(sc->Present(0, 0))) {
            stop_waiter();
            return bench_fail("present");
        }
    }
    WaitForSingleObject(waiter, INFINITE);
    CloseHandle(waiter);
    CloseHandle(ev);
    std::vector<double> lat;
    for (int i = 60; i < kGpuFrames; ++i) lat.push_back((done[i] - start[i]) * 1000.0 / freq.QuadPart);
    double sum = 0;
    for (double l : lat) sum += l;
    std::sort(lat.begin(), lat.end());
    const double rate = (kGpuFrames - 61) * double(freq.QuadPart) / (done[kGpuFrames - 1] - done[60]);
    std::printf("gpubench: gpu %.1f ms (%d copies), latency mean=%.2f p99=%.2f ms, fps=%.1f\n", gpu_ms, copies,
                sum / lat.size(), lat[lat.size() * 99 / 100], rate);
    tex[0]->Release();
    tex[1]->Release();
    fence->Release();
    ctx->Release();
    ctx0->Release();
    dev->Release();
    sc->Release();
    keep->Release();
    DestroyWindow(wnd);
    return 0;
}

// The layer must not keep a game's device alive: create, present, destroy and
// recreate on the same window; D3D12 also recovers from a removed device.
//   d3d11_smoke --limiter-lifetime [d3d12]   (d3d12: run with the layer as dxgi.dll)
int limiter_lifetime(bool d3d12) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_limiter_lifetime";
    RegisterClassW(&wc);
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"limiter lifetime", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0,
                                     320, 180, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    for (int round = 0; round < 4; ++round) {
        if (round) Sleep(1100);  // the limiter takes a new chain after a second of silence
        IUnknown* keep = nullptr;
        IDXGISwapChain* sc = d3d12 ? d3d12_swapchain(wnd, &keep) : d3d11_swapchain(wnd, &keep);
        if (!sc) {
            std::printf("round %d: ", round);
            return bench_fail("recreate on the same window");
        }
        ID3D12Device* dev12 = nullptr;
        if (d3d12) static_cast<ID3D12CommandQueue*>(keep)->GetDevice(IID_PPV_ARGS(&dev12));
        for (int i = 0; i < 30; ++i)
            if (FAILED(sc->Present(0, 0))) return bench_fail("present");
        if (d3d12 && round % 2) {
            ID3D12Device5* dev5 = nullptr;
            if (!dev12 || FAILED(dev12->QueryInterface(IID_PPV_ARGS(&dev5)))) return bench_fail("ID3D12Device5");
            dev5->RemoveDevice();
            dev5->Release();
            HRESULT hr = S_OK;
            for (int i = 0; i < 10 && SUCCEEDED(hr); ++i) hr = sc->Present(0, 0);
            std::printf("round %d: present after RemoveDevice 0x%08lx\n", round, static_cast<unsigned long>(hr));
        }
        sc->Release();
        const ULONG keep_refs = keep->Release();
        const ULONG dev_refs = dev12 ? dev12->Release() : 0;
        std::printf("round %d: references left: %s %lu, device %lu\n", round, d3d12 ? "queue" : "device", keep_refs,
                    d3d12 ? dev_refs : keep_refs);
        if (keep_refs || dev_refs) return bench_fail("device kept alive");
    }
    DestroyWindow(wnd);
    std::printf("OK: devices released and recreated\n");
    return 0;
}

// D6 on-screen display (osd=1 in tessera.ini): after a few presents a
// sequential flip swap chain's back buffer holds an earlier frame with the
// box copied in: its background colour at the top left corner, the rest as
// the app left it.
//   d3d11_smoke --osd [d3d12]   (d3d12: run with the layer as dxgi.dll)
namespace {
constexpr UINT kOsdW = 320, kOsdH = 180;

bool osd_pixels_ok(const uint8_t* px, UINT pitch, const uint8_t outside[4]) {
    // The box at margin 12 (1080p scale and below): its background 6 pixels
    // in; its top left corner pixel, cut by the rounding, keeps the game's.
    const uint8_t* in = px + pitch * 18 + 4 * 18;
    const uint8_t* corner = px + pitch * 12 + 4 * 12;
    const uint8_t* out = px + pitch * (kOsdH - 2) + 4 * (kOsdW - 2);
    std::printf("box pixel %u %u %u %u, corner %u %u %u %u, outside %u %u %u %u\n", in[0], in[1], in[2], in[3],
                corner[0], corner[1], corner[2], corner[3], out[0], out[1], out[2], out[3]);
    return in[0] == 13 && in[1] == 15 && in[2] == 20 && in[3] == 255 && std::memcmp(out, outside, 4) == 0 &&
           std::memcmp(corner, outside, 4) == 0;
}

// Saves the readback as a 24-bit BMP (RGBA rows), for a look at the box.
void save_bmp(const wchar_t* path, const uint8_t* px, UINT pitch) {
    FILE* f = nullptr;
    if (!path || _wfopen_s(&f, path, L"wb") || !f) return;
    const uint32_t row = (kOsdW * 3 + 3) & 0xFFFFFFFCu, size = 54 + row * kOsdH;
    uint8_t h[54] = {'B', 'M'};
    std::memcpy(h + 2, &size, 4);
    h[10] = 54;
    h[14] = 40;
    std::memcpy(h + 18, &kOsdW, 4);
    std::memcpy(h + 22, &kOsdH, 4);
    h[26] = 1;
    h[28] = 24;
    std::fwrite(h, 1, 54, f);
    std::vector<uint8_t> line(row, 0);
    for (int y = static_cast<int>(kOsdH) - 1; y >= 0; --y) {
        for (UINT x = 0; x < kOsdW; ++x) {
            const uint8_t* p = px + pitch * y + 4 * x;
            line[x * 3] = p[2];
            line[x * 3 + 1] = p[1];
            line[x * 3 + 2] = p[0];
        }
        std::fwrite(line.data(), 1, row, f);
    }
    std::fclose(f);
}

int osd_d3d11(HWND wnd, const wchar_t* bmp) {
    IDXGIFactory2* factory = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return bench_fail("device");
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = kOsdW;
    d.Height = kOsdH;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    IDXGISwapChain1* sc = nullptr;
    if (FAILED(factory->CreateSwapChainForHwnd(dev, wnd, &d, nullptr, nullptr, &sc))) return bench_fail("swap chain");
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    // With a picture asked for: two seconds of uneven frames, for the text and graph.
    const int frames = bmp ? 120 : 6;
    for (int i = 0; i < frames; ++i) {
        if (bmp) Sleep(i % 30 == 29 ? 45 : 14);
        ID3D11Texture2D* bb = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        sc->GetBuffer(0, IID_PPV_ARGS(&bb));
        dev->CreateRenderTargetView(bb, nullptr, &rtv);
        ctx->ClearRenderTargetView(rtv, blue);
        rtv->Release();
        bb->Release();
        if (FAILED(sc->Present(0, 0))) return bench_fail("present");
    }
    // Buffer 0 is now the frame presented two presents ago.
    ID3D11Texture2D* bb = nullptr;
    sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    D3D11_TEXTURE2D_DESC t;
    bb->GetDesc(&t);
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    t.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    dev->CreateTexture2D(&t, nullptr, &st);
    ctx->CopyResource(st, bb);
    D3D11_MAPPED_SUBRESOURCE m;
    if (!st || FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) return bench_fail("readback");
    const uint8_t outside[4] = {0, 0, 255, 255};
    const bool ok = osd_pixels_ok(static_cast<const uint8_t*>(m.pData), m.RowPitch, outside);
    save_bmp(bmp, static_cast<const uint8_t*>(m.pData), m.RowPitch);
    ctx->Unmap(st, 0);
    st->Release();
    bb->Release();
    sc->Release();
    ctx->Release();
    dev->Release();
    factory->Release();
    return ok ? (std::printf("OK: box drawn\n"), 0) : bench_fail("box not in the back buffer");
}

int osd_d3d12(HWND wnd) {
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return bench_fail("device");
    D3D12_COMMAND_QUEUE_DESC qd = {};
    ID3D12CommandQueue* queue = nullptr;
    IDXGIFactory2* factory = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return bench_fail("queue");
    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Width = kOsdW;
    d.Height = kOsdH;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    IDXGISwapChain1* sc1 = nullptr;
    IDXGISwapChain3* sc = nullptr;
    if (FAILED(factory->CreateSwapChainForHwnd(queue, wnd, &d, nullptr, nullptr, &sc1)) ||
        FAILED(sc1->QueryInterface(IID_PPV_ARGS(&sc))))
        return bench_fail("swap chain");
    UINT last = 0;
    auto present = [&](int n) {
        for (int i = 0; i < n; ++i) {
            last = sc->GetCurrentBackBufferIndex();
            if (FAILED(sc->Present(0, 0))) return false;
        }
        return true;
    };
    // Resized twice (another size, then the same one) between presents: the
    // layer's recorded copy lists must follow the new back buffers.
    ID3D12Fence* flush = nullptr;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&flush)))) return bench_fail("fence");
    UINT64 flushed = 0;
    auto idle = [&] {
        queue->Signal(flush, ++flushed);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        flush->SetEventOnCompletion(flushed, e);
        WaitForSingleObject(e, 5000);
        CloseHandle(e);
    };
    if (!present(6)) return bench_fail("present");
    for (UINT w : {kOsdW - 16, kOsdW}) {
        idle();
        if (FAILED(sc->ResizeBuffers(0, w, kOsdH, DXGI_FORMAT_UNKNOWN, 0))) return bench_fail("resize");
        if (!present(6)) return bench_fail("present after resize");
    }
    idle();
    flush->Release();
    // Copy the buffer presented last to a readback buffer.
    ID3D12Resource* bb = nullptr;
    sc->GetBuffer(last, IID_PPV_ARGS(&bb));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total = 0;
    const D3D12_RESOURCE_DESC bd = bb->GetDesc();
    dev->GetCopyableFootprints(&bd, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&rb))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return bench_fail("readback objects");
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = bb;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
    list->ResourceBarrier(1, &bar);
    list->Close();
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);
    void* p = nullptr;
    D3D12_RANGE all = {0, static_cast<SIZE_T>(total)};
    if (FAILED(rb->Map(0, &all, &p))) return bench_fail("map");
    // The back buffers were never rendered: zero outside the box.
    const uint8_t outside[4] = {0, 0, 0, 0};
    const bool ok = osd_pixels_ok(static_cast<const uint8_t*>(p), fp.Footprint.RowPitch, outside);
    rb->Unmap(0, nullptr);
    fence->Release();
    list->Release();
    alloc->Release();
    rb->Release();
    bb->Release();
    sc->Release();
    sc1->Release();
    factory->Release();
    queue->Release();
    dev->Release();
    return ok ? (std::printf("OK: box drawn\n"), 0) : bench_fail("box not in the back buffer");
}
}  // namespace

int osd_mode(bool d3d12, const wchar_t* bmp) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_osd";
    RegisterClassW(&wc);
    RECT r = {0, 0, static_cast<LONG>(kOsdW), static_cast<LONG>(kOsdH)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"osd", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0,
                                     r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    const int rc = d3d12 ? osd_d3d12(wnd) : osd_d3d11(wnd, bmp);
    DestroyWindow(wnd);
    return rc;
}

// D7 pass profiler check (--pass-profile): light frames of a clear, a draw-free
// copy pass and a compute-free render target pass, and every 60th frame a run
// of large copies into a 2048x2048 RGBA32F texture. The layer
// (gpu_pass_profile=1) should log that copy pass as the one that grew.
int pass_profile_mode() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"tessera_pass_profile";
    RegisterClassW(&wc);
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"pass profile", WS_OVERLAPPEDWINDOW, 0, 0, 320, 180,
                                     nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return bench_fail("window");
    IUnknown* keep = nullptr;
    IDXGISwapChain* sc = d3d11_swapchain(wnd, &keep);
    if (!sc) return bench_fail("device");
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(keep->QueryInterface(IID_PPV_ARGS(&dev)))) return bench_fail("device");
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 2048;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* big[2] = {};
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &big[0])) || FAILED(dev->CreateTexture2D(&td, nullptr, &big[1])))
        return bench_fail("textures");
    td.Width = td.Height = 256;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* target_tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &target_tex)) || FAILED(dev->CreateRenderTargetView(target_tex, nullptr, &rtv)))
        return bench_fail("target");
    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* back_rtv = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&back))) || FAILED(dev->CreateRenderTargetView(back, nullptr, &back_rtv)))
        return bench_fail("back buffer");
    static const char kSrc[] =
        "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
        "  float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
        "float4 ps(float4 pos : SV_Position) : SV_Target { return float4(0.2, 0.3, 0.4, 1); }\n";
    ID3DBlob* vb = nullptr;
    ID3DBlob* pb = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    if (FAILED(D3DCompile(kSrc, sizeof kSrc - 1, "pass", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vb, nullptr)) ||
        FAILED(D3DCompile(kSrc, sizeof kSrc - 1, "pass", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pb, nullptr)) ||
        FAILED(dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps)))
        return bench_fail("shaders");
    vb->Release();
    pb->Release();
    const D3D11_VIEWPORT vp = {0, 0, 320, 180, 0, 1};
    const float color[4] = {0.1f, 0.2f, 0.3f, 1.0f};
    for (int f = 0; f < 300; ++f) {
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, color);
        ctx->CopyResource(big[f & 1], big[(f + 1) & 1]);  // the usual copy pass: one copy
        if (f % 60 == 59)
            for (int c = 0; c < 200; ++c) ctx->CopyResource(big[c & 1], big[(c + 1) & 1]);
        ctx->OMSetRenderTargets(1, &back_rtv, nullptr);
        ctx->ClearRenderTargetView(back_rtv, color);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(3, 0);  // a light draw pass into the back buffer
        sc->Present(0, 0);
        Sleep(4);  // a game's pace: the GPU keeps up, so the timestamps come back
    }
    const HRESULT removed = dev->GetDeviceRemovedReason();
    vs->Release();
    ps->Release();
    back_rtv->Release();
    back->Release();
    rtv->Release();
    target_tex->Release();
    big[0]->Release();
    big[1]->Release();
    ctx->Release();
    dev->Release();
    sc->Release();
    keep->Release();
    DestroyWindow(wnd);
    if (FAILED(removed)) {
        std::printf("FAIL pass profile: device removed (0x%08lx)\n", static_cast<unsigned long>(removed));
        return 1;
    }
    std::puts("PASS pass profile frames presented");
    return 0;
}
