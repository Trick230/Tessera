// SPDX-License-Identifier: GPL-3.0-or-later
// D6 figures: see sysstats.h. Each reading is one cheap call: GetSystemTimes,
// D3DKMTQueryVideoMemoryInfo and the NVIDIA driver's utilization counter.
#include "sysstats.h"

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include <atomic>

#include "log.h"
#include "nvapi.h"

namespace tessera {
namespace sysstats {
namespace {
using PFN_Enum = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS2*);
using PFN_Close = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
using PFN_Vram = NTSTATUS(APIENTRY*)(D3DKMT_QUERYVIDEOMEMORYINFO*);

std::atomic<int> g_gpu{-1}, g_cpu{-1};
std::atomic<uint32_t> g_vram{0}, g_budget{0};
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

constexpr int kMaxAdapters = 16;
constexpr DWORD kPeriodMs = 1000;

struct Kmt {
    PFN_Enum enumerate;
    PFN_Close close;
    PFN_Vram vram;
};

void close_adapter(const Kmt& k, D3DKMT_HANDLE h) {
    if (!h) return;
    D3DKMT_CLOSEADAPTER c = {};
    c.hAdapter = h;
    k.close(&c);
}

// The game's local video memory on `h`, 0 on failure.
uint64_t usage(const Kmt& k, D3DKMT_HANDLE h, uint64_t* budget) {
    D3DKMT_QUERYVIDEOMEMORYINFO q = {};
    q.hAdapter = h;
    q.MemorySegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL;
    if (k.vram(&q) < 0) return 0;
    if (budget) *budget = q.Budget;
    return q.CurrentUsage;
}

// The adapter the game uses most local memory on (the one it renders with);
// keeps its handle, closes the others. `cur` stays if no adapter has any.
void pick(const Kmt& k, D3DKMT_HANDLE& cur, LUID& luid) {
    D3DKMT_ADAPTERINFO a[kMaxAdapters] = {};
    D3DKMT_ENUMADAPTERS2 e = {};
    e.NumAdapters = kMaxAdapters;
    e.pAdapters = a;
    if (k.enumerate(&e) < 0) return;
    int best = -1;
    uint64_t most = 0;
    for (ULONG i = 0; i < e.NumAdapters && i < kMaxAdapters; ++i) {
        const uint64_t u = usage(k, a[i].hAdapter, nullptr);
        if (u > most) {
            most = u;
            best = static_cast<int>(i);
        }
    }
    for (ULONG i = 0; i < e.NumAdapters && i < kMaxAdapters; ++i)
        if (static_cast<int>(i) != best) close_adapter(k, a[i].hAdapter);
    if (best < 0) return;
    close_adapter(k, cur);
    cur = a[best].hAdapter;
    luid = a[best].AdapterLuid;
}

uint64_t ft(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

DWORD WINAPI stats_main(void*) {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    Kmt k = {};
    if (gdi) {
        k.enumerate = reinterpret_cast<PFN_Enum>(GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
        k.close = reinterpret_cast<PFN_Close>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        k.vram = reinterpret_cast<PFN_Vram>(GetProcAddress(gdi, "D3DKMTQueryVideoMemoryInfo"));
    }
    const bool kmt = k.enumerate && k.close && k.vram;
    if (!kmt) logf("osd: no D3DKMT video memory figures; VRAM off");
    D3DKMT_HANDLE adapter = 0;
    LUID luid = {};
    uint64_t prev_idle = 0, prev_total = 0;
    for (;;) {
        // CPU: busy share of all cores since the last tick (one call).
        FILETIME idle, kern, user;
        if (GetSystemTimes(&idle, &kern, &user)) {
            const uint64_t i = ft(idle), t = ft(kern) + ft(user);  // kernel time includes idle
            if (prev_total && t > prev_total) {
                const uint64_t dt = t - prev_total, di = i - prev_idle;
                g_cpu.store(static_cast<int>((dt - (di < dt ? di : dt)) * 100 / dt), std::memory_order_relaxed);
            }
            prev_idle = i;
            prev_total = t;
        }
        // VRAM: one query on the game's adapter, picked again only while none
        // is known or the query fails (the game's adapter does not change).
        uint64_t used = 0, budget = 0;
        if (kmt && adapter) used = usage(k, adapter, &budget);
        if (kmt && !used) {
            pick(k, adapter, luid);
            if (adapter) used = usage(k, adapter, &budget);
        }
        g_vram.store(static_cast<uint32_t>(used >> 20), std::memory_order_relaxed);
        g_budget.store(static_cast<uint32_t>(budget >> 20), std::memory_order_relaxed);
        // GPU: the driver's own counter (NVIDIA), once the adapter is known.
        // Per-engine D3DKMTQueryStatistics, as Task Manager reads it, is not
        // used: dozens of kernel calls per reading delayed the game's GPU work
        // by 15-35 ms at a 60 FPS cap.
        if (adapter || !kmt)
            g_gpu.store(nvidia_gpu_busy(adapter ? &luid : nullptr), std::memory_order_relaxed);
        Sleep(kPeriodMs);
    }
}

BOOL CALLBACK start_once(PINIT_ONCE, void*, void**) {
    HANDLE th = CreateThread(nullptr, 64 * 1024, stats_main, nullptr, 0, nullptr);
    if (!th) {
        logf("osd: statistics thread not started");
        return TRUE;
    }
    SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(th);
    return TRUE;
}
}  // namespace

void start() { InitOnceExecuteOnce(&g_once, start_once, nullptr, nullptr); }

Stats get() {
    Stats s;
    s.gpu = g_gpu.load(std::memory_order_relaxed);
    s.cpu = g_cpu.load(std::memory_order_relaxed);
    s.vram_mb = g_vram.load(std::memory_order_relaxed);
    s.budget_mb = g_budget.load(std::memory_order_relaxed);
    return s;
}
}  // namespace sysstats
}  // namespace tessera
