// SPDX-License-Identifier: GPL-3.0-or-later
// P7 console clock (see clock.h). The game's QueryPerformanceCounter imports
// return real time plus an offset the limiter sets at each frame start, so
// that start reads its frame's place on the present cadence.
//
// Monotonic per thread: a thread never reads a value below one it read
// before (an offset that drops holds that thread's clock until real time
// catches up). Threads are not held for each other's reads: a shared
// "largest value returned" would be written by every call from every thread
// (a cache line bouncing between cores) and, with worker threads reading the
// clock all frame long, would hold the frame start at real time whenever the
// offset drops, undoing the correction. Two threads' reads can therefore be
// out of order by at most the offset's last drop (the frame start jitter
// removed, bounded by two intervals).
#include "clock.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "limiter.h"
#include "log.h"
#include "nvapi.h"

namespace tessera {
namespace {
using Qpc = BOOL(WINAPI*)(LARGE_INTEGER*);
// Read by every hooked call: a line of their own, apart from the writers' state.
struct alignas(64) Hot {
    std::atomic<Qpc> real{nullptr};  // the system's QueryPerformanceCounter
    std::atomic<int64_t> off{0};     // virtual - real, QPC ticks
};
Hot g_hot;
std::atomic<bool> g_active{false};
std::atomic<bool> g_refused{false};  // another tool wraps the clock: never offset
std::atomic<uint32_t> g_rebases{0}, g_clamped{0};
thread_local int64_t t_last = INT64_MIN;

BOOL WINAPI hk_qpc(LARGE_INTEGER* out) {
    const BOOL r = g_hot.real.load(std::memory_order_relaxed)(out);
    if (!r || !out) return r;
    int64_t v = out->QuadPart + g_hot.off.load(std::memory_order_relaxed);
    if (v < t_last) v = t_last;
    t_last = v;
    out->QuadPart = v;
    return r;
}

// Limiter callback, once per frame start it releases.
void frame_start(int64_t want, int64_t now, int64_t bound) {
    if (g_refused.load(std::memory_order_relaxed)) return;
    int64_t off = want - now;
    // Far off the cadence (a pause, a stall, a long game-thread lead): as
    // close as the bound allows, never a jump back to real time (a jump down
    // would hold every thread's clock for its size).
    if (off > bound || off < -bound) {
        off = off > 0 ? bound : -bound;
        g_clamped.fetch_add(1, std::memory_order_relaxed);
    }
    g_hot.off.store(off, std::memory_order_seq_cst);
    // Refused meanwhile (clock_import_hook stores 0 after setting it): undo.
    if (g_refused.load(std::memory_order_seq_cst)) g_hot.off.store(0, std::memory_order_relaxed);
    g_rebases.fetch_add(1, std::memory_order_relaxed);
}

// ntdll, kernel32 and kernelbase images, found once at activation: the import
// patcher asks while holding its own lock, where no loader call may run.
uintptr_t g_sys_lo[3], g_sys_hi[3];
void find_system_images() {
    const wchar_t* const names[3] = {L"ntdll.dll", L"kernel32.dll", L"kernelbase.dll"};
    for (int i = 0; i < 3; ++i) {
        const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(names[i]));
        if (!base) continue;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
            base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        g_sys_lo[i] = reinterpret_cast<uintptr_t>(base);
        g_sys_hi[i] = g_sys_lo[i] + nt->OptionalHeader.SizeOfImage;
    }
    std::atomic_thread_fence(std::memory_order_release);
}

// ntdll, kernel32 or kernelbase: the same real clock whichever a module bound.
bool is_system(void* p) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    for (int i = 0; i < 3; ++i)
        if (a >= g_sys_lo[i] && a < g_sys_hi[i]) return true;
    return false;
}
}  // namespace

bool clock_import_wanted(const char* name) {
    return g_active.load(std::memory_order_acquire) && name[0] == 'Q' &&
           std::strcmp(name, "QueryPerformanceCounter") == 0;
}

void* clock_import_hook(const char* name, void* p) {
    if (!p || !clock_import_wanted(name) || p == reinterpret_cast<void*>(&hk_qpc)) return nullptr;
    // Another tool's wrapper: the game's modules would read two clocks (ours
    // where the system's was bound, theirs elsewhere). Never offset then.
    if (!is_system(p)) {
        if (!g_refused.exchange(true, std::memory_order_seq_cst)) {
            g_hot.off.store(0, std::memory_order_seq_cst);
            logf("console clock: QueryPerformanceCounter is wrapped by another module, console clock off");
        }
        return nullptr;
    }
    Qpc expected = nullptr;
    if (g_hot.real.compare_exchange_strong(expected, reinterpret_cast<Qpc>(p)))
        logf("console clock: QueryPerformanceCounter hooked");
    return reinterpret_cast<void*>(&hk_qpc);
}

void clock_activate() {
    if (g_active.load(std::memory_order_relaxed)) return;
    find_system_images();  // before any import is hooked
    if (g_active.exchange(true, std::memory_order_relaxed)) return;
    // Before the imports: a game module hooked later (loaded after this) gets
    // its offsets too.
    limiter::set_frame_clock(&frame_start);
    activate_clock_imports();
    if (!g_hot.real.load(std::memory_order_relaxed))
        logf("console clock: no QueryPerformanceCounter import in the game's modules yet");
}

void clock_report() {
    if (!g_hot.real.load(std::memory_order_relaxed) || g_refused.load(std::memory_order_relaxed)) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    logf("console clock: %u frame starts, offset now %.2f ms, %u clamped", g_rebases.load(std::memory_order_relaxed),
         g_hot.off.load(std::memory_order_relaxed) * 1000.0 / f.QuadPart, g_clamped.load(std::memory_order_relaxed));
}
}  // namespace tessera
