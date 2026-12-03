// SPDX-License-Identifier: GPL-3.0-or-later
// Limiter simulator: runs the limiter core (src/dll/limiter.cpp, unchanged)
// on a virtual clock against synthetic games, so modes and changes can be
// compared deterministically on any host, without a GPU or Windows.
//
// Model: the game samples input when its previous present returned (frame
// start), works for a scenario-defined time, then presents. The present is
// "released" when before_present returns (the moment the layer's session log
// records); the call itself costs ~0.2 ms before after_present runs. Waitable
// timers wake late by a random amount, as on Windows; spinning is exact.
// GPU: each frame's GPU work starts when it is presented and the previous one
// finished; Present blocks while 3 frames are in flight (the DXGI default);
// a VRR display shows a frame when its GPU work is done. Mode "low-lat+gpu"
// passes a fence signalled before each present, as the hooks do.
//
// Metrics match tests/d3d11_smoke/limiter_bench.cpp (--limiter-report), on
// display times: latency = shown - frame start; cadence = |shown gap -
// interval|; miss = gap > 1.1 interval; short = gap < 0.9 interval within 3
// frames of a stutter. Stutter frames are excluded from latency and cadence.
// Without GPU work, shown = release, as in the bench.
// Fixed-refresh scenarios: V-Sync on, a frame is shown at the first vertical
// blank after it is ready (one per blank); the display clock runs 30 ppm off
// the refresh rate the system reports. Mode "low-lat+vblank" passes a vblank
// clock (as the scanline sampler does) with a 2 ms lead.
// Tearing scenarios: V-Sync off on a fixed-refresh display; a frame flips
// 50-150 us after its present once its GPU work is done, and its tear is in
// the picture unless the flip falls in the vertical blank (4% of a refresh).
// There "low-lat+vblank" is scan line sync: the clock marks presents as
// tearing and a fence is passed (the GPU starts at the submission).
//
//   limiter_sim [frames] [seeds]
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "limiter.h"

namespace {
constexpr int64_t kFreq = 10000000;  // 100 ns ticks, like QPC on modern Windows
int64_t g_now = 0;
int64_t g_timer_due = 0;
uint64_t g_rng = 1;

double urand() {  // [0, 1)
    g_rng = g_rng * 6364136223846793005ull + 1442695040888963407ull;
    return (g_rng >> 11) * (1.0 / 9007199254740992.0);
}
double nrand() {  // standard normal
    const double u = std::max(urand(), 1e-12), v = urand();
    return std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v);
}
int64_t us(double v) { return static_cast<int64_t>(v * kFreq / 1e6); }

// Wake-up lateness of a high-resolution waitable timer (typical desktop).
int64_t timer_late() {
    const double r = urand();
    if (r < 0.80) return us(20 + 130 * urand());
    if (r < 0.98) return us(150 + 450 * urand());
    return us(600 + 1400 * urand());
}
}  // namespace

BOOL QueryPerformanceFrequency(LARGE_INTEGER* f) {
    f->QuadPart = kFreq;
    return TRUE;
}
BOOL QueryPerformanceCounter(LARGE_INTEGER* t) {
    t->QuadPart = g_now;
    return TRUE;
}
HANDLE CreateWaitableTimerExW(void*, const wchar_t*, DWORD, DWORD) { return reinterpret_cast<HANDLE>(1); }
BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER* due, long, void*, void*, BOOL) {
    g_timer_due = g_now + (-due->QuadPart) * kFreq / 10000000;
    return TRUE;
}
DWORD WaitForSingleObject(HANDLE, DWORD) {
    g_now = std::max(g_now, g_timer_due) + timer_late();
    return 0;
}
void YieldProcessor() { g_now += 1; }

namespace {
enum Kind { kNormal, kHeavy, kStutter, kStep };

struct Scenario {
    const char* name;
    double fps;
    // Work of frame i as a fraction of the interval; sets the kind.
    double (*work)(int i, Kind& kind, double& state);
    double (*gpu)(int i);  // GPU work of frame i, fraction of the interval; null: none
    double refresh = 0;    // fixed-refresh display (Hz, reported), V-Sync on; 0: VRR or none
    bool tear = false;     // ... V-Sync off instead: a frame flips once presented and done, mid-scan
};

// tests/d3d11_smoke/limiter_bench.cpp, repeated every 480 frames.
double bench_work(int i, Kind& k, double&) {
    const int j = i % 480;
    const double noise = urand();
    if (j % 120 == 60) return k = kStutter, 2.7;
    if (j >= 240 && j < 300) return k = kStep, 0.60 + 0.10 * noise;
    if (j % 25 == 7) return k = kHeavy, 0.66;
    return k = kNormal, 0.42 + 0.12 * noise;
}
// Game-like: slowly wandering load (AR(1)), per-frame noise, rare spikes.
double wander_work(int i, Kind& k, double& s) {
    s = 0.97 * s + 0.03 * 0.55 + 0.012 * nrand();
    const double w = std::max(0.2, s + 0.03 * nrand());
    if (i % 200 == 133) return k = kStutter, 2.0 + urand();
    if (urand() < 0.03) return k = kHeavy, w + 0.08 + 0.10 * urand();
    return k = kNormal, w;
}
// Close to the cap: little room between work and interval.
double tight_work(int i, Kind& k, double&) {
    if (i % 300 == 150) return k = kStutter, 2.5;
    return k = kNormal, 0.78 + 0.10 * urand();
}

// GPU-bound: the GPU cannot reach the cap.
double gpu_slow(int) { return 1.15 + 0.08 * urand(); }
// Around the cap: the GPU is the limit only part of the time.
double gpu_near(int i) { return (i / 200) % 2 ? 1.05 + 0.08 * urand() : 0.85 + 0.08 * urand(); }
double cpu_light(int i, Kind& k, double&) {
    if (i % 300 == 150) return k = kStutter, 2.5;
    return k = kNormal, 0.30 + 0.10 * urand();
}

// A short GPU tail after the present (fixed-refresh scenarios).
double gpu_tail(int) { return 0.06 + 0.04 * urand(); }
// A GPU tail longer than half a refresh (GPU-heavy game at the refresh rate).
double gpu_tail_big(int) { return 0.60 + 0.08 * urand(); }

// Vertical blanks of the simulated display.
int64_t g_vb_phase = 0, g_vb_true = 0, g_vb_reported = 0;  // true period runs 30 ppm long
constexpr double kBlank = 45.0 / 1125;  // vertical blank, share of a refresh (1080p signal timing)
int64_t vblank_at_or_after(int64_t t) {
    const int64_t n = (t - g_vb_phase + g_vb_true - 1) / g_vb_true;
    return g_vb_phase + std::max<int64_t>(0, n) * g_vb_true;
}
std::vector<int64_t>* g_shown = nullptr;
int g_presented = 0;
int vb_pending(void*, const void*) {  // like DXGI frame statistics: presents not shown yet
    int n = 0;
    for (int j = std::max(0, g_presented - 3); j < g_presented; ++j) n += (*g_shown)[j] > g_now;
    return n;
}
bool vb_sample(void*, int64_t* vblank, int64_t* period) {
    *vblank = g_vb_phase + (g_now - g_vb_phase) / g_vb_true * g_vb_true;
    *period = g_vb_reported;
    return true;
}

// Fence over the simulated GPU: value v = frame v-1 done.
std::vector<int64_t>* g_done = nullptr;
bool fence_done(void*, uint64_t v) { return v == 0 || (*g_done)[v - 1] <= g_now; }
bool fence_wait(void*, uint64_t v, uint32_t) {
    if (v) g_now = std::max(g_now, (*g_done)[v - 1]) + us(15);  // event wake-up
    return true;
}
// The submission of frame i (in before_present) signals value i + 1.
tessera::limiter::GpuFence* g_fence = nullptr;
void fence_submit(void*) { ++g_fence->value; }

struct Result {
    double lat_mean, lat_p99, cad_rms, cad_p99;
    int misses, shorts, n;
    double fps;
    int tears = 0;  // tearing display: frames whose tear lies in the picture
};

double pct(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
}

Result run(const Scenario& sc, int mode, int frames, uint64_t seed, const void* chain) {
    const bool use_fence = mode == 3 || (sc.tear && mode == 4);
    const bool use_vblank = mode == 4;
    if (use_fence || use_vblank) mode = tessera::limiter::kLowLatency;
    const tessera::limiter::VblankClock clock{nullptr, vb_sample, vb_pending, sc.tear};
    tessera::limiter::set_vblank_lead(2000);
    tessera::limiter::set_tearline(0);
    if (sc.refresh > 0) {
        g_vb_reported = static_cast<int64_t>(kFreq / sc.refresh);
        g_vb_true = static_cast<int64_t>(kFreq / sc.refresh * (1 + 30e-6));
        g_vb_phase = g_now + us(4321);
    }
    g_rng = seed * 0x9E3779B97F4A7C15ull + 7;
    tessera::limiter::reset();
    g_now += 2 * kFreq;  // > 1 s of silence: the new chain becomes primary
    const double interval_ms = 1000.0 / sc.fps;
    std::vector<int64_t> start(frames), released(frames), done(frames), shown(frames);
    g_done = &done;
    g_shown = &shown;
    tessera::limiter::GpuFence fence{nullptr, 0, fence_done, fence_wait, fence_submit};
    g_fence = &fence;
    const tessera::limiter::GpuFence* f = use_fence ? &fence : nullptr;
    const int64_t interval = static_cast<int64_t>(kFreq / sc.fps), refresh_min = kFreq / 240;
    const int rate = static_cast<int>(std::lround(sc.fps * 1000));
    std::vector<Kind> kind(frames);
    double state = 0.55;
    int64_t t_start = g_now;
    int tears = 0;
    for (int i = 0; i < frames; ++i) {
        start[i] = t_start;
        const double w = sc.work(i, kind[i], state);
        g_now += static_cast<int64_t>(w * kFreq / sc.fps);
        g_presented = i;
        // Tearing with a fence: the GPU starts at the submission (arrival), so
        // the limiter can wait for it before the present.
        const bool early_gpu = sc.tear && f;
        if (early_gpu) done[i] = std::max(g_now, i ? done[i - 1] : 0) + static_cast<int64_t>(sc.gpu(i) * interval);
        tessera::limiter::before_present(chain, rate, mode, f, use_vblank ? &clock : nullptr);
        released[i] = g_now;
        if (!early_gpu) {
            const double g = sc.gpu ? sc.gpu(i) : 0;
            done[i] = std::max(released[i], i ? done[i - 1] : 0) + static_cast<int64_t>(g * interval);
        }
        if (sc.tear) {  // flips 50-150 us after the present, once the GPU is done
            shown[i] = std::max(released[i] + us(50 + 100 * urand()), done[i]);
            int64_t ph = (shown[i] - g_vb_phase) % g_vb_true;
            if (ph < 0) ph += g_vb_true;
            if (kind[i] != kStutter && i >= 60 && ph >= static_cast<int64_t>(kBlank * g_vb_true)) ++tears;
        } else if (sc.refresh > 0) {  // V-Sync: the first blank after it is ready, one frame per blank
            shown[i] = vblank_at_or_after(std::max(done[i], i ? shown[i - 1] + 1 : 0));
        } else {
            shown[i] = sc.gpu ? std::max(done[i], i ? shown[i - 1] + refresh_min : 0) : released[i];
        }
        if (i >= 3) g_now = std::max(g_now, sc.refresh > 0 && !sc.tear ? shown[i - 3] : done[i - 3]);  // queue full
        g_now += us(150 + 100 * urand());                   // the present call itself
        tessera::limiter::after_present(chain, rate, mode, f);
        t_start = g_now;
    }
    std::vector<double> lat, dev;
    int misses = 0, shorts = 0;
    const int warm = 60;
    for (int i = warm; i < frames; ++i) {
        const double l = (shown[i] - start[i]) * 1000.0 / kFreq;
        const double gap = (shown[i] - shown[i - 1]) * 1000.0 / kFreq;
        const bool recovering = kind[i - 1] == kStutter || kind[i - 2] == kStutter || kind[i - 3] == kStutter;
        if (kind[i] != kStutter) {
            lat.push_back(l);
            dev.push_back(std::fabs(gap - interval_ms));
            if (gap > interval_ms * 1.1) ++misses;
        }
        if (recovering && gap < interval_ms * 0.9) ++shorts;
    }
    double sum = 0, sq = 0;
    for (double l : lat) sum += l;
    for (double d : dev) sq += d * d;
    return {sum / lat.size(), pct(lat, 0.99), std::sqrt(sq / dev.size()), pct(dev, 0.99), misses, shorts,
            static_cast<int>(dev.size()),
            (frames - warm - 1) * double(kFreq) / (shown[frames - 1] - shown[warm]), tears};
}
// Two-thread engine (game thread + render thread, one frame in flight): the
// game thread starts frame F (input) once it pushed F-1, simulates, and
// pushes F when the render thread took F-1; the render thread renders F and
// presents it. "game-sleep" calls game_frame_start at each game frame start,
// as a Reflex game's NvAPI_D3D_Sleep does. Latency = shown - input.
// Frame generation (`fg` > 1, the cap is on displayed frames): each rendered
// frame becomes `fg` presents in a row, fg - 1 generated ones (0.5 ms each to
// make) before the real one; the game runs at cap / fg. Latency counts to the
// real frame's present; cadence is over every present.
Result run_pipe(const Scenario& sc, bool sleep, int frames, uint64_t seed, const void* chain, int fg = 1) {
    const int mode = tessera::limiter::kLowLatency;
    g_rng = seed * 0x9E3779B97F4A7C15ull + 11;
    tessera::limiter::reset();
    g_now += 2 * kFreq;
    const double interval_ms = 1000.0 / sc.fps;
    const int rate = static_cast<int>(std::lround(sc.fps * 1000));
    std::vector<int64_t> input(frames), simdone(frames), push(frames), take(frames), shown(frames);
    std::vector<int64_t> render(frames), out;
    out.reserve(static_cast<size_t>(frames) * fg);
    std::vector<Kind> kind(frames);
    double state = 0.55;
    const int64_t t_begin = g_now;
    int64_t free_r = t_begin;
    int gF = 0, rF = 0;
    while (rF < frames) {
        // Game frame gF can start at push[gF - 1], known once R(gF - 2) took its frame.
        const bool g_ok = gF < frames && gF <= rF + 1 && (gF == 0 || gF - 1 <= rF);
        int64_t tg = INT64_MAX;
        if (g_ok) tg = gF == 0 ? t_begin : std::max(simdone[gF - 1], gF >= 2 ? take[gF - 2] : t_begin);
        int64_t tr = INT64_MAX;
        if (rF < gF) {
            push[rF] = std::max(simdone[rF], rF ? take[rF - 1] : t_begin);
            take[rF] = std::max(free_r, push[rF]);
            tr = take[rF] + render[rF];
        }
        if (tg <= tr) {
            g_now = tg;
            if (sleep) tessera::limiter::game_frame_start(rate, mode);
            input[gF] = g_now;
            // Simulation 40% of the work, rendering 60%.
            const double w = sc.work(gF, kind[gF], state) * fg;
            simdone[gF] = g_now + static_cast<int64_t>(0.4 * w * kFreq / sc.fps);
            render[gF] = static_cast<int64_t>(0.6 * w * kFreq / sc.fps);
            ++gF;
        } else {
            g_now = tr;
            for (int k = 0; k < fg; ++k) {
                if (k + 1 < fg) g_now += us(500);  // the generated frame
                tessera::limiter::before_present(chain, rate, mode, nullptr);
                out.push_back(g_now);
                g_now += us(150 + 100 * urand());
                tessera::limiter::after_present(chain, rate, mode, nullptr);
            }
            shown[rF] = out.back();  // the real frame's present
            free_r = g_now;
            ++rF;
        }
    }
    std::vector<double> lat, dev;
    int misses = 0, shorts = 0;
    const int warm = 60;
    for (int i = warm; i < frames; ++i) {
        const double l = (shown[i] - input[i]) * 1000.0 / kFreq;
        const bool recovering = kind[i - 1] == kStutter || kind[i - 2] == kStutter || kind[i - 3] == kStutter;
        if (kind[i] != kStutter) lat.push_back(l);
        // Every present of frame i (generated ones first), against the one before.
        for (int k = 0; k < fg; ++k) {
            const size_t o = static_cast<size_t>(i) * fg + k;
            const double gap = (out[o] - out[o - 1]) * 1000.0 / kFreq;
            if (kind[i] != kStutter) {
                dev.push_back(std::fabs(gap - interval_ms));
                if (gap > interval_ms * 1.1) ++misses;
            }
            if (recovering && gap < interval_ms * 0.9) ++shorts;
        }
    }
    double sum = 0, sq = 0;
    for (double l : lat) sum += l;
    for (double d : dev) sq += d * d;
    const size_t first = static_cast<size_t>(warm) * fg, last = out.size() - 1;
    return {sum / lat.size(), pct(lat, 0.99), std::sqrt(sq / dev.size()), pct(dev, 0.99), misses, shorts,
            static_cast<int>(dev.size()), (last - first) * double(kFreq) / (out[last] - out[first])};
}
// Frame generation as the runtimes run it: the render thread hands each real
// frame to the generator's own present thread (one frame queued at most) and
// goes on; that thread makes fg - 1 generated frames (0.5 ms each) and
// presents them, then the real one. So the limiter's holds block the present
// thread, not the render thread. The game runs at cap / fg; latency counts to
// the real frame's present; cadence is over every present.
Result run_fg(const Scenario& sc, bool sleep, int frames, uint64_t seed, const void* chain, int fg) {
    const int mode = tessera::limiter::kLowLatency;
    g_rng = seed * 0x9E3779B97F4A7C15ull + 13;
    tessera::limiter::reset();
    g_now += 2 * kFreq;
    const double interval_ms = 1000.0 / sc.fps;
    const int rate = static_cast<int>(std::lround(sc.fps * 1000));
    constexpr int64_t kNever = INT64_MAX;
    std::vector<int64_t> input(frames), simdone(frames), take(frames), hand(frames), pick(frames, kNever),
        shown(frames), render(frames), out;
    out.reserve(static_cast<size_t>(frames) * fg);
    std::vector<Kind> kind(frames);
    double state = 0.55;
    const int64_t t_begin = g_now;
    int64_t free_r = t_begin, free_p = t_begin, tp_next = kNever;
    int gF = 0, rF = 0, pF = 0, k = 0;  // next game frame, next frame to render, group being presented, its present
    while (pF < frames) {
        // Game thread: frame gF starts once gF - 1 is simulated and the render thread took gF - 2.
        int64_t tg = kNever;
        if (gF < frames && gF <= rF + 1)
            tg = gF == 0 ? t_begin : std::max(simdone[gF - 1], gF >= 2 ? take[gF - 2] : t_begin);
        // Render thread: takes rF once simulated, renders it, hands it over once
        // the present thread picked the group before (one queued at most).
        int64_t tr = kNever;
        if (rF < gF && (rF == 0 || pick[rF - 1] != kNever)) {
            take[rF] = std::max(free_r, simdone[rF]);
            tr = std::max(take[rF] + render[rF], rF ? pick[rF - 1] : t_begin);
        }
        // Present thread: the next present of group pF once it is handed over.
        int64_t tp = kNever;
        if (pF < rF) {
            if (k == 0) {
                pick[pF] = std::max(free_p, hand[pF]);
                tp = pick[pF] + (fg > 1 ? us(500) : 0);
            } else {
                tp = tp_next;
            }
        }
        const int64_t t = std::min({tg, tr, tp});
        if (t == tg) {
            g_now = tg;
            if (sleep) tessera::limiter::game_frame_start(rate, mode);
            input[gF] = g_now;
            const double w = sc.work(gF, kind[gF], state) * fg;  // simulation 40%, rendering 60%
            simdone[gF] = g_now + static_cast<int64_t>(0.4 * w * kFreq / sc.fps);
            render[gF] = static_cast<int64_t>(0.6 * w * kFreq / sc.fps);
            ++gF;
        } else if (t == tr) {
            hand[rF] = tr;
            free_r = tr;
            ++rF;
        } else {
            g_now = tp;
            tessera::limiter::before_present(chain, rate, mode, nullptr);
            out.push_back(g_now);
            g_now += us(150 + 100 * urand());
            tessera::limiter::after_present(chain, rate, mode, nullptr);
            if (++k == fg) {
                shown[pF] = out.back();
                free_p = g_now;
                ++pF;
                k = 0;
            } else {
                tp_next = g_now + (k + 1 < fg ? us(500) : 0);  // the next generated frame, or the real one
            }
        }
    }
    std::vector<double> lat, dev;
    int misses = 0, shorts = 0;
    const int warm = 60;
    for (int i = warm; i < frames; ++i) {
        const double l = (shown[i] - input[i]) * 1000.0 / kFreq;
        const bool recovering = kind[i - 1] == kStutter || kind[i - 2] == kStutter || kind[i - 3] == kStutter;
        if (kind[i] != kStutter) lat.push_back(l);
        for (int j = 0; j < fg; ++j) {
            const size_t o = static_cast<size_t>(i) * fg + j;
            const double gap = (out[o] - out[o - 1]) * 1000.0 / kFreq;
            if (kind[i] != kStutter) {
                dev.push_back(std::fabs(gap - interval_ms));
                if (gap > interval_ms * 1.1) ++misses;
            }
            if (recovering && gap < interval_ms * 0.9) ++shorts;
        }
    }
    double sum = 0, sq = 0;
    for (double l : lat) sum += l;
    for (double d : dev) sq += d * d;
    const size_t first = static_cast<size_t>(warm) * fg, last = out.size() - 1;
    return {sum / lat.size(), pct(lat, 0.99), std::sqrt(sq / dev.size()), pct(dev, 0.99), misses, shorts,
            static_cast<int>(dev.size()), (last - first) * double(kFreq) / (out[last] - out[first])};
}
}  // namespace

int main(int argc, char** argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 4800;
    const int seeds = argc > 2 ? std::atoi(argv[2]) : 5;
    const Scenario scenarios[] = {
        {"bench60", 60, bench_work, nullptr},     {"bench120", 120, bench_work, nullptr},
        {"wander60", 60, wander_work, nullptr},   {"wander144", 144, wander_work, nullptr},
        {"tight60", 60, tight_work, nullptr},     {"gpubound60", 60, cpu_light, gpu_slow},
        {"gpubound144", 144, cpu_light, gpu_slow}, {"gpunear60", 60, cpu_light, gpu_near},
        {"fix59.94c60", 60, bench_work, gpu_tail, 59.94},  {"fix59.94", 59.94, bench_work, gpu_tail, 59.94},
        {"fix144c72", 72, wander_work, gpu_tail, 144},     {"fix60tail", 60, cpu_light, gpu_tail_big, 60},
        {"tear60", 60, bench_work, gpu_tail, 60, true},    {"tear144", 144, wander_work, gpu_tail, 144, true},
        {"tear60tail", 60, cpu_light, gpu_tail_big, 60, true},
    };
    // On a tearing display, "low-lat+vblank" is scan line sync (with the fence).
    const char* names[] = {"present-edge", "low-latency", "front-edge", "low-lat+gpu", "low-lat+vblank"};
    static char chains[64];
    int c = 0;
    std::printf("%-11s %-13s %9s %8s %8s %8s %7s %6s %7s %6s\n", "scenario", "mode", "lat mean", "lat p99",
                "cad rms", "cad p99", "miss%", "short", "fps", "tear%");
    for (const Scenario& sc : scenarios) {
        for (int mode = 0; mode < (sc.refresh > 0 ? 5 : 4); ++mode) {
            Result a{};
            int n = 0;
            for (int s = 0; s < seeds; ++s) {
                const Result r = run(sc, mode, frames, s + 1, &chains[c++ % 64]);
                a.lat_mean += r.lat_mean / seeds;
                a.lat_p99 += r.lat_p99 / seeds;
                a.cad_rms += r.cad_rms / seeds;
                a.cad_p99 += r.cad_p99 / seeds;
                a.misses += r.misses;
                a.shorts += r.shorts;
                a.fps += r.fps / seeds;
                a.tears += r.tears;
                n += r.n;
            }
            std::printf("%-11s %-13s %9.2f %8.2f %8.3f %8.3f %7.2f %6d %7.1f", sc.name,
                        sc.tear && mode == 4 ? "scanline" : names[mode], a.lat_mean, a.lat_p99, a.cad_rms, a.cad_p99,
                        100.0 * a.misses / n, a.shorts, a.fps);
            if (sc.tear) std::printf(" %6.1f", 100.0 * a.tears / n);
            std::printf("\n");
        }
    }
    // Two-thread engines: present-side hold only, then the game thread's own start hold.
    const Scenario pipes[] = {{"pipe60", 60, bench_work, nullptr},
                              {"pipe144", 144, wander_work, nullptr},
                              {"pipetight60", 60, tight_work, nullptr},
                              {"fg120", 120, bench_work, nullptr},
                              {"fg240", 240, wander_work, nullptr},
                              {"fg3x180", 180, bench_work, nullptr},
                              {"fgq120", 120, bench_work, nullptr},
                              {"fgq240", 240, wander_work, nullptr},
                              {"fgq3x180", 180, bench_work, nullptr}};
    for (const Scenario& sc : pipes) {
        const bool queued = sc.name[0] == 'f' && sc.name[2] == 'q';  // generator's own present thread
        const int fg = sc.name[0] != 'f' ? 1 : sc.name[queued ? 3 : 2] == '3' ? 3 : 2;
        for (int v = 0; v < 2; ++v) {
            Result a{};
            int n = 0;
            for (int s = 0; s < seeds; ++s) {
                const Result r = queued ? run_fg(sc, v == 1, frames, s + 1, &chains[c++ % 64], fg)
                                        : run_pipe(sc, v == 1, frames, s + 1, &chains[c++ % 64], fg);
                a.lat_mean += r.lat_mean / seeds;
                a.lat_p99 += r.lat_p99 / seeds;
                a.cad_rms += r.cad_rms / seeds;
                a.cad_p99 += r.cad_p99 / seeds;
                a.misses += r.misses;
                a.shorts += r.shorts;
                a.fps += r.fps / seeds;
                n += r.n;
            }
            std::printf("%-11s %-13s %9.2f %8.2f %8.3f %8.3f %7.2f %6d %7.1f\n", sc.name,
                        v ? "game-sleep" : "low-latency", a.lat_mean, a.lat_p99, a.cad_rms, a.cad_p99,
                        100.0 * a.misses / n, a.shorts, a.fps);
        }
    }
    return 0;
}
