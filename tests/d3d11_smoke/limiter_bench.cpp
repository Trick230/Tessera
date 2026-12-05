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
    if (FAILED(sc->Present(0, 0))) return bench_fail("initial present");
    for (int i = 0; i < kFrames; ++i) {
        const int64_t start = qpc();
        const int64_t end = start + static_cast<int64_t>(frame_work(i, rng) * interval);
        while (qpc() < end) YieldProcessor();
        rows.push_back({start, qpc(), frame_kind(i)});
        if (FAILED(sc->Present(0, 0))) return bench_fail("present");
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
    std::vector<double> latency, after_stutter, deviation;
    int short_after = 0, misses = 0;
    double latency_sum = 0;
    for (size_t i = 1; i < rows.size(); ++i) {
        const double lat = (released[i] - rows[i].start) * ms;
        const double gap = (released[i] - released[i - 1]) * ms;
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
