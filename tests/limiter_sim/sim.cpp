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
//
// Metrics match tests/d3d11_smoke/limiter_bench.cpp (--limiter-report):
// latency = release - frame start; cadence = |present gap - interval|;
// miss = gap > 1.1 interval; short = gap < 0.9 interval within 3 frames of a
// stutter. Stutter frames are excluded from latency and cadence.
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
    int fps;
    // Work of frame i as a fraction of the interval; sets the kind.
    double (*work)(int i, Kind& kind, double& state);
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

struct Result {
    double lat_mean, lat_p99, cad_rms, cad_p99;
    int misses, shorts, n;
};

double pct(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
}

Result run(const Scenario& sc, int mode, int frames, uint64_t seed, const void* chain) {
    g_rng = seed * 0x9E3779B97F4A7C15ull + 7;
    tessera::limiter::reset();
    g_now += 2 * kFreq;  // > 1 s of silence: the new chain becomes primary
    const double interval_ms = 1000.0 / sc.fps;
    std::vector<int64_t> start(frames), released(frames);
    std::vector<Kind> kind(frames);
    double state = 0.55;
    int64_t t_start = g_now;
    for (int i = 0; i < frames; ++i) {
        start[i] = t_start;
        const double w = sc.work(i, kind[i], state);
        g_now += static_cast<int64_t>(w * kFreq / sc.fps);
        tessera::limiter::before_present(chain, sc.fps, mode);
        released[i] = g_now;
        g_now += us(150 + 100 * urand());  // the present call itself
        tessera::limiter::after_present(chain, sc.fps, mode);
        t_start = g_now;
    }
    std::vector<double> lat, dev;
    int misses = 0, shorts = 0;
    const int warm = 60;
    for (int i = warm; i < frames; ++i) {
        const double l = (released[i] - start[i]) * 1000.0 / kFreq;
        const double gap = (released[i] - released[i - 1]) * 1000.0 / kFreq;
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
            static_cast<int>(dev.size())};
}
}  // namespace

int main(int argc, char** argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 4800;
    const int seeds = argc > 2 ? std::atoi(argv[2]) : 5;
    const Scenario scenarios[] = {
        {"bench60", 60, bench_work},   {"bench120", 120, bench_work}, {"wander60", 60, wander_work},
        {"wander144", 144, wander_work}, {"tight60", 60, tight_work},
    };
    const char* names[] = {"present-edge", "low-latency", "front-edge"};
    static char chains[64];
    int c = 0;
    std::printf("%-10s %-13s %9s %8s %8s %8s %7s %6s\n", "scenario", "mode", "lat mean", "lat p99", "cad rms",
                "cad p99", "miss%", "short");
    for (const Scenario& sc : scenarios) {
        for (int mode = 0; mode < 3; ++mode) {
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
                n += r.n;
            }
            std::printf("%-10s %-13s %9.2f %8.2f %8.3f %8.3f %7.2f %6d\n", sc.name, names[mode], a.lat_mean,
                        a.lat_p99, a.cad_rms, a.cad_p99, 100.0 * a.misses / n, a.shorts);
        }
    }
    return 0;
}
