// SPDX-License-Identifier: GPL-3.0-or-later
// Low-latency frame limiter.
//
// Every frame has a target present time on a fixed cadence. In kLowLatency
// mode the hook holds the start of the next frame (right after the present
// returns, before the game samples input) until target - predicted work -
// margin, then aligns the present itself to the target. Input is therefore
// sampled about `margin` before the frame is presented, instead of up to a
// full interval as with a wait just before the present.
//
// Stutter: a frame that arrives late is presented at once and the cadence
// restarts from it, so nothing is caught up (no burst of short frames) and no
// latency builds up. A single long frame does not enter the work prediction;
// a sustained heavier load does after a few frames. The margin grows on small
// misses (prediction error) and shrinks back while frames are on time.
//
// GPU-bound (with a fence from the hook): when the GPU cannot keep up with the
// cap, a CPU-side limiter alone lets frames queue in the swap chain (each one
// waits there a full GPU frame). At the start of frame n+1 the hook waits
// until the GPU finished frame n-1 (that instant gives the GPU frame time),
// then holds the start until the frame's submission is predicted to reach the
// GPU just as it finishes frame n: GPU completion + GPU frame time - predicted
// CPU work - a margin. The margin grows when a submission finds the GPU
// already idle (throughput lost) and shrinks back while it does not.
#include "limiter.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#if defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#define TESSERA_USER_WAIT 1  // not in the host simulator (tests/limiter_sim)
#endif

namespace tessera::limiter {
namespace {
const int64_t g_freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);  // never fails since Windows XP
    return f.QuadPart;
}();
int64_t us_to_qpc(int64_t us) { return us * g_freq / 1000000; }
uint32_t qpc_to_us(int64_t t) { return t > 0 ? static_cast<uint32_t>(t * 1000000 / g_freq) : 0; }

int64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

std::atomic<FrameClock> g_frame_clock{nullptr};  // P7 console clock (set_frame_clock)
int64_t g_clock_next = 0;  // kPresentEdge: target of the frame about to start, once (g_lock)

thread_local HANDLE t_timer = nullptr;

// Timer wake-up lateness, measured on every sleep. The spin before a deadline
// covers its high percentile, so a slow wake-up (loaded CPU, coarse timer)
// does not make the present late, and a precise timer spins little. Only the
// thread holding g_lock sleeps, so these need no other guard.
constexpr int kLateWindow = 64;
uint32_t g_late[kLateWindow];
int g_late_n = 0, g_late_at = 0;
std::atomic<int64_t> g_spin{0};  // 0 = not set yet; also read by the game thread (game_frame_start)

void note_late(int64_t late) {
    g_late[g_late_at] = static_cast<uint32_t>(std::clamp<int64_t>(late, 0, 0x7FFFFFFF));
    g_late_at = (g_late_at + 1) % kLateWindow;
    if (g_late_n < kLateWindow) ++g_late_n;
    if (g_late_n < 16) return;
    uint32_t copy[kLateWindow];
    std::copy(g_late, g_late + g_late_n, copy);
    const int at = (g_late_n * 97) / 100;  // 97th percentile: one slow wake-up in ~30 left to chance
    std::nth_element(copy, copy + at, copy + g_late_n);
    g_spin.store(std::clamp<int64_t>(copy[at] + g_freq / 10000, g_freq / 5000, g_freq / 250),  // +0.1 ms, 0.2..4 ms
                 std::memory_order_relaxed);
}

// The last stretch of a wait polls the clock. Between polls the core waits
// in a light state instead of spinning: TPAUSE (Intel, WAITPKG; C0.1, the
// fastest wake-up) or MWAITX with C-states off (AMD), about a microsecond at a
// time, so the overshoot stays far below the clock's resolution. It frees
// the core's other hardware thread and draws less power than PAUSE in a
// loop. Without either (or under a hypervisor that hides them) it is PAUSE.
#ifdef TESSERA_USER_WAIT
constexpr unsigned kPauseCycles = 2000;  // TSC cycles: ~0.5-1 us
alignas(64) volatile int g_pause_line = 0;  // MWAITX needs an address to monitor; nothing writes it

enum PauseKind { kPausePlain, kPauseTpause, kPauseMwaitx };

__attribute__((target("waitpkg"))) void pause_tpause() { _tpause(1, __rdtsc() + kPauseCycles); }
__attribute__((target("mwaitx"))) void pause_mwaitx() {
    _mm_monitorx(const_cast<int*>(&g_pause_line), 0, 0);
    _mm_mwaitx(2, 0xF0, kPauseCycles);  // ECX bit 1: timer; EAX 0xF0: no C-state
}

// A hypervisor can report WAITPKG or MONITORX and still fault on the
// instruction (#UD): one guarded try before the first use.
bool pause_works(PauseKind k) {
    __try {
        if (k == kPauseTpause) pause_tpause();
        else pause_mwaitx();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

PauseKind pause_detect() {
    int r[4];
    __cpuidex(r, 0, 0);
    PauseKind k = kPausePlain;
    if (r[0] >= 7) {
        __cpuidex(r, 7, 0);
        if (r[2] & (1 << 5)) k = kPauseTpause;  // CPUID.7.0:ECX.WAITPKG
    }
    if (k == kPausePlain) {
        __cpuid(r, static_cast<int>(0x80000000));
        if (static_cast<unsigned>(r[0]) >= 0x80000001u) {
            __cpuid(r, static_cast<int>(0x80000001));
            if (r[2] & (1 << 29)) k = kPauseMwaitx;  // CPUID.80000001:ECX.MONITORX
        }
    }
    return k != kPausePlain && pause_works(k) ? k : kPausePlain;
}
const PauseKind g_pause_kind = pause_detect();

void cpu_pause() {
    if (g_pause_kind == kPauseTpause) pause_tpause();
    else if (g_pause_kind == kPauseMwaitx) pause_mwaitx();
    else YieldProcessor();
}
#else
void cpu_pause() { YieldProcessor(); }
#endif

// Sleeps on a waitable timer until the expected wake-up lateness before the
// deadline, then spins. The high-resolution timer (Windows 10 1803+) wakes
// within a fraction of a millisecond; without it the plain timer's lateness
// is measured the same way and the spin grows to cover it.
// `learn`: the caller holds g_lock and may update the lateness statistics.
void wait_until(int64_t deadline, bool learn = true) {
    int64_t spin = g_spin.load(std::memory_order_relaxed);
    if (!spin) spin = g_freq / 2000;  // 0.5 ms until measured
    const int64_t now = qpc();
    if (deadline - now > spin) {
        if (!t_timer)
            t_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
        if (!t_timer) t_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (t_timer) {
            const int64_t wake = deadline - spin;
            LARGE_INTEGER due;
            due.QuadPart = -((wake - now) * 10000000 / g_freq);  // relative, 100 ns units
            if (SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE) &&
                WaitForSingleObject(t_timer, INFINITE) == WAIT_OBJECT_0 && learn)
                note_late(qpc() - wake);
        }
    }
    while (qpc() < deadline) cpu_pause();
}

constexpr int kWindow = 32;     // frames of work history
constexpr int kMinSamples = 8;  // before this, no start-of-frame wait
constexpr int kHeavyRun = 3;    // consecutive long frames that count as a new load

SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<int64_t> g_shift{0};  // shift_grid, applied by the next paced frame
std::atomic<int64_t> g_interval_us{0};  // interval_us()
std::atomic<bool> g_reset{false};  // applied by the next paced frame
std::atomic<const void*> g_primary{nullptr};  // written under g_lock, read anywhere
std::atomic<int> g_vblank_lead{0};  // microseconds, the starting lead
std::atomic<int> g_tearline{0};     // microseconds after the blank's start (scan line sync)
bool g_vb_tear = false;             // the last target was for a tearing present
int g_tear_n = 0, g_tear_late = 0;  // locked tearing presents in the window, and those late
uint32_t g_tear_deferred = 0;        // late tearing presents moved to the next tear line (mid-picture)
bool g_tear_off = false;            // frames do not fit a refresh: no scan line sync
int64_t g_tear_off_at = 0;          // when it stopped: tried again after kTearRetry
VblankWhy g_vb_why = VblankWhy::kUnknown;  // why the last target was or was not locked
constexpr int64_t kTearRetry = 10;  // seconds before scan line sync is tried again
int64_t g_vb_lead = 0;              // adaptive lead, qpc ticks (0 = from g_vblank_lead)
int g_vb_clean = 0;                 // frames since the last drain
bool g_vb_blind = false;            // the chain's pending presents are unknown
bool g_vb_off = false;              // the GPU tail outgrew the widest lead: no lock
int g_vb_maxed = 0;                 // consecutive drains with the lead at its widest
bool g_vb_hold = false;              // the tail outgrew the lead at 2+ refreshes a frame: hold each frame n blanks (sync interval n) instead
int64_t g_vb_hold_at = 0;           // when it started: the lock is tried again after kHoldRetry
constexpr int64_t kHoldRetry = 60;  // seconds (a retry costs up to 3 repeated frames)
bool g_vb_locked = false;           // the last target was on the vblank grid
int64_t g_vb_per = 0;               // the display's refresh period
int64_t g_vb_step = 0;              // the locked interval: a whole number of refreshes
int64_t g_primary_last = 0;  // last release of the primary chain
int g_rate = 0;  // millihertz
int g_mode = -1;
int64_t g_interval = 0;
int64_t g_target = 0;       // next present target, 0 = none yet
int64_t g_start = 0;        // start of the current frame, 0 = unknown
int64_t g_next_start = 0;   // kFrameStart: next frame start
bool g_in_frame = false;    // before_present ran for the primary chain
uint32_t g_work[kWindow];   // work of recent frames, qpc ticks (clamped)
int g_work_n = 0, g_work_at = 0, g_heavy = 0;
int64_t g_predicted = 0;    // high percentile of g_work
int64_t g_margin = 0;
int g_clean = 0;            // on-time frames since the last margin change

constexpr int kGpuWindow = 16;  // GPU frame times kept
constexpr int kGpuStale = 8;    // frames the GPU keeps up before its frame times are forgotten
constexpr int kGpuRetry = 600;  // frames before GPU feedback is tried again after timeouts
bool g_gpu_off = false;         // fence waits kept timing out: no GPU feedback for kGpuRetry frames
int g_gpu_off_frames = 0;
int g_gpu_timeouts = 0;         // consecutive fence wait timeouts
int g_gpu_free = 0;             // consecutive frame starts the GPU had kept up
bool g_gpu_bound = false;       // the last frame start waited for the GPU
bool g_gpu_held = false;        // and was then held for the GPU prediction
bool g_idle_last = false;       // the last submission found the GPU idle
bool g_idle_prev = false;       // the one before it
uint64_t g_gpu_seen = 0;        // last fence value with a known completion time
int64_t g_gpu_seen_at = 0;
uint32_t g_gpu_gap[kGpuWindow];  // GPU frame times (busy GPU), qpc ticks
int g_gpu_n = 0, g_gpu_at = 0;
int64_t g_gpu_margin = 0;
int g_gpu_clean = 0;

// ---- Game-thread frame start (Reflex's NvAPI_D3D_Sleep, game_frame_start).
// The render thread publishes its cadence; the game thread holds the start
// of a frame until a lead before a free present target. The lead is the
// time a frame needs from its start to its present (simulation, render
// thread, pipelining), found in closed loop as LatencyFleX does: measuring
// that time directly would include the queueing the hold is there to remove.
// Each paced present compares its arrival with its target: early by more
// than the margin, the lead shrinks by an eighth of the excess; late, it
// grows by the lateness plus the margin at once.
SRWLOCK g_sleep_lock = SRWLOCK_INIT;  // never held across a wait
std::atomic<int64_t> g_pub_target{0}, g_pub_interval{0};
std::atomic<int> g_pub_rate{0};
std::atomic<int> g_sleep_quiet{1 << 20};  // presents since the last game sleep
constexpr int kSleepActive = 30;  // presents without a game sleep before the present-side hold is back
int64_t g_sleep_lead = 0;    // 0 = start from two intervals (no hold)
int64_t g_sleep_last_t = 0;  // target given to the last held frame

// Frame generation: each game frame becomes M presents (M - 1 generated, then
// the real one), so a game frame start owns M present targets, not one. M is
// the number of paced presents per game frame start, counted over windows of
// kFgWindow starts and accepted only when within kFgSlack of a whole multiple
// (a stutter leaves it unchanged; a menu without generation brings it back
// to 1 at the next window).
constexpr int kFgWindow = 32, kFgSlack = 4, kFgMax = 4;
std::atomic<uint32_t> g_fg_presents{0};  // paced presents, ever (wraps)
std::atomic<int> g_fg_mult{1};
int g_fg_starts = 0;         // game frame starts in the current window (g_sleep_lock)
uint32_t g_fg_base = 0;      // g_fg_presents at the window's start

// Each held game frame is given a present target, paired with its group's
// first present (oldest first). Frame generation runtimes present on a thread
// of their own with one handed-over frame queued: the next free target on the
// grid is then not the one this frame's group gets (queued groups take theirs
// first), and frames start early and wait in that queue. When a group is
// presented on another slot than its frame was given, the targets given since
// (and the next ones) move by the same whole intervals, so the assignments
// follow the groups actually presented. Simulator, generator presenting on
// its own thread: latency 38.1 -> 26.3 ms at 120 (2x), 45.6 -> 29.4 ms at 180 (3x).
// A group's later presents arrive in a burst behind its first: a follower is
// within M - 1 presents of the group's first and arrives less than half an
// interval after the release before it. (g_sleep_lock, except g_fg_follow
// and g_last_release: g_lock.)
constexpr int kAssigned = 8;
int64_t g_assigned[kAssigned];
int g_assigned_at = 0, g_assigned_n = 0;
int g_fg_follow = 0;         // followers seen since the group's first present
int64_t g_last_release = 0;  // release of the paced chain's last present

bool game_sleep_active() { return g_sleep_quiet.load(std::memory_order_relaxed) < kSleepActive; }

int64_t margin_floor() { return std::min(us_to_qpc(250), g_interval / 8); }
// The margin is latency paid on every frame to keep rare heavier frames on
// the cadence. Capped at 1/16 of the interval (1.04 ms at 60 FPS): the same
// relative cadence error at any rate; a larger cap bought little smoothness
// for its latency (tests/limiter_sim).
int64_t margin_cap() { return std::max(margin_floor(), std::min(us_to_qpc(2000), g_interval / 16)); }

void clear_timing() {
    g_target = g_start = g_next_start = 0;
    g_in_frame = false;
    g_vb_locked = false;
    g_vb_tear = false;
    g_tear_n = g_tear_late = 0;
    g_tear_off = false;
    g_vb_lead = 0;
    g_vb_clean = 0;
    g_vb_blind = false;
    g_vb_off = false;
    g_vb_maxed = 0;
    g_vb_hold = false;
    g_work_n = g_work_at = g_heavy = 0;
    g_predicted = 0;
    g_margin = std::min(us_to_qpc(500), margin_cap());
    g_clean = 0;
    g_gpu_off = g_gpu_bound = g_gpu_held = g_idle_last = g_idle_prev = false;
    g_gpu_off_frames = g_gpu_free = 0;
    g_gpu_seen = 0;
    g_gpu_seen_at = 0;
    g_gpu_timeouts = 0;
    g_gpu_n = g_gpu_at = 0;
    g_gpu_margin = us_to_qpc(1000);
    g_gpu_clean = 0;
    // Frame generation is counted again (g_lock, then g_sleep_lock).
    AcquireSRWLockExclusive(&g_sleep_lock);
    g_fg_mult.store(1, std::memory_order_relaxed);
    g_fg_starts = 0;
    g_fg_base = g_fg_presents.load(std::memory_order_relaxed);
    g_assigned_n = 0;
    g_sleep_last_t = 0;
    ReleaseSRWLockExclusive(&g_sleep_lock);
    g_fg_follow = 0;
    g_last_release = 0;
}

int64_t gpu_frame_time() {
    uint32_t copy[kGpuWindow];
    std::copy(g_gpu_gap, g_gpu_gap + g_gpu_n, copy);
    std::nth_element(copy, copy + g_gpu_n / 2, copy + g_gpu_n);
    return copy[g_gpu_n / 2];
}

// Start of the next frame, after the present of the frame signalled
// `gpu->value`: waits for the GPU to finish the frame before it. Returns the
// earliest start the GPU prediction allows, 0 when the GPU is not the limit.
int64_t gpu_start(const GpuFence* gpu) {
    g_gpu_bound = g_gpu_held = false;
    const bool idle_gap = g_idle_prev;  // the GPU idled before the frame below
    g_idle_prev = g_idle_last;
    if (g_gpu_off && ++g_gpu_off_frames >= kGpuRetry) {
        g_gpu_off = false;  // a loading screen or a device reset is over: try again
        g_gpu_off_frames = g_gpu_timeouts = 0;
    }
    if (!gpu || g_gpu_off || gpu->value < 2) return 0;
    const uint64_t v = gpu->value - 1;
    if (gpu->done(gpu->self, v)) {  // the GPU keeps up
        if (++g_gpu_free >= kGpuStale) g_gpu_n = 0;  // its old frame times no longer hold
        return 0;
    }
    g_gpu_free = 0;
    if (!gpu->wait(gpu->self, v, 100)) {
        // A very slow GPU frame (loading) or a hung device: no timing from
        // this one; pause the feedback if it keeps happening.
        g_gpu_off = ++g_gpu_timeouts >= 3;
        g_gpu_seen = 0;
        return 0;
    }
    g_gpu_timeouts = 0;
    const int64_t t = qpc();
    // A GPU frame time needs the frame before to have been waited for too
    // (the GPU busy across both) and no idle gap in between.
    const bool fresh = g_gpu_seen == v - 1 && !idle_gap;
    if (fresh) {
        g_gpu_gap[g_gpu_at] = static_cast<uint32_t>(std::min<int64_t>(t - g_gpu_seen_at, 0x7FFFFFFF));
        g_gpu_at = (g_gpu_at + 1) % kGpuWindow;
        if (g_gpu_n < kGpuWindow) ++g_gpu_n;
    }
    g_gpu_seen = v;
    g_gpu_seen_at = t;
    g_gpu_bound = true;
    // The frame times are recent (forgotten after kGpuStale frames the GPU
    // kept up); the hold never exceeds one interval.
    if (g_gpu_n < 4 || g_work_n < kMinSamples) return 0;
    g_gpu_held = true;
    return t + std::min(g_interval, gpu_frame_time() - g_predicted - g_gpu_margin);
}

// At a submission: did the GPU run out of work (the hold was too long)?
void gpu_check_idle(const GpuFence* gpu) {
    g_idle_last = false;
    if (!gpu || g_gpu_off || !g_gpu_held) return;
    g_idle_last = gpu->done(gpu->self, gpu->value);
    const int64_t cap = std::min<int64_t>(us_to_qpc(4000), gpu_frame_time() / 2);
    if (g_idle_last) {
        g_gpu_margin = std::min(cap, g_gpu_margin + us_to_qpc(200));
        g_gpu_clean = 0;
    } else if (++g_gpu_clean >= 30) {
        g_gpu_margin = std::max(us_to_qpc(250), g_gpu_margin - us_to_qpc(50));
        g_gpu_clean = 0;
    }
}

void add_work(int64_t work) {
    // One long frame is a stutter, not the load: keep it out of the
    // prediction unless the load stays that heavy.
    if (g_work_n >= kMinSamples && work > 2 * g_predicted + us_to_qpc(2000)) {
        if (++g_heavy < kHeavyRun) return;
    } else {
        g_heavy = 0;
    }
    g_work[g_work_at] = static_cast<uint32_t>(std::min<int64_t>(work, 0x7FFFFFFF));
    g_work_at = (g_work_at + 1) % kWindow;
    if (g_work_n < kWindow) ++g_work_n;
}

void predict() {
    if (g_work_n < kMinSamples) {
        g_predicted = g_interval;  // unknown load: start at once
        return;
    }
    uint32_t copy[kWindow];
    std::copy(g_work, g_work + g_work_n, copy);
    const int at = (g_work_n * 9) / 10;  // 90th percentile
    std::nth_element(copy, copy + at, copy + g_work_n);
    g_predicted = std::min<int64_t>(copy[at], g_interval);
}

// Late arrival by a small amount: the prediction was short, widen the margin.
// A long stutter says nothing about the prediction.
void adapt_margin(int64_t now) {
    if (!g_target) return;
    const int64_t late = now - g_target;
    if (late > 0 && late < g_interval / 2) {
        g_margin = std::min(margin_cap(), g_margin + us_to_qpc(100));
        g_clean = 0;
    } else if (late <= 0 && ++g_clean >= 120) {
        g_margin = std::max(margin_floor(), g_margin - us_to_qpc(50));
        g_clean = 0;
    }
}

// The present target one step after `base` on the display's vblank grid, in
// `target`; false when no clock or the cap is not within 0.5% of the
// refresh rate. A target that just restarted (late frame, first lock)
// moves to the nearest aligned instant, at most half a refresh either way:
// the display shows one frame per blank, so this keeps the late frame's
// successor on the next free blank instead of skipping one. Otherwise the
// phase is corrected a quarter of its error per frame, at most 1/32 of a
// refresh.
bool vblank_target(const VblankClock* vb, int64_t base, bool restart, int64_t& target) {
    int64_t vt = 0, per = 0;
    // Tearing: no V-Sync queue, so pending presents and GPU tails do not apply.
    const bool tear = vb && vb->tearing;
    // Scan line sync stopped for late frames: a passing load (streaming,
    // a heavy scene) must not end it for the session, so try again later.
    if (tear && g_tear_off && base - g_tear_off_at > kTearRetry * g_freq) {
        g_tear_off = false;
        g_tear_n = g_tear_late = 0;
    }
    // Holding n blanks costs a frame of latency and hides whether the tail
    // still needs it (nothing drains): after a while lock without it again
    // (low latency mode; kPresentEdge trades that latency for cadence).
    if (g_vb_hold && g_mode == kLowLatency && base - g_vb_hold_at > kHoldRetry * g_freq) {
        g_vb_hold = false;
        g_vb_maxed = 0;
    }
    using W = VblankWhy;
    if (!vb) return g_vb_why = W::kNoClock, false;
    if (tear ? g_tear_off : g_vb_off) return g_vb_why = tear ? W::kTearOff : W::kVsyncOff, false;
    if (!vb->sample(vb->self, &vt, &per) || per <= 0) return g_vb_why = W::kNoSample, false;
    g_vb_per = per;
    // A cap at the refresh rate or a whole fraction of it (60 on 240 Hz:
    // every fourth blank), within 0.5%.
    const int64_t n = std::max<int64_t>(1, (g_interval + per / 2) / per);
    if (std::abs(g_interval - n * per) * 200 > g_interval) return g_vb_why = W::kNotFraction, false;
    // Without frame statistics (borderless windows report DXGI_ERROR_UNSUPPORTED)
    // a missed blank cannot be seen. At the refresh rate it would leave the
    // queue a refresh behind for good: no lock. At a fraction the next present
    // comes refreshes later, so a miss costs that one frame only.
    if (!tear && g_vb_blind && n == 1) return g_vb_why = W::kBlind, false;
    g_vb_why = W::kLocked;
    g_vb_step = n * per;
    // kPresentEdge is the cadence-first mode: like a console's flip rate,
    // each frame is held n blanks from the start (the display's queue
    // absorbs the GPU finishing early or late), not after missed blanks.
    // With the widest lead, as a hold reached through missed blanks has: each
    // frame then has the most time before the blank it is due on.
    if (g_mode == kPresentEdge && !tear && vb->can_hold && n >= 2 && n <= 4 && !g_vb_hold) {
        g_vb_hold = true;
        g_vb_hold_at = base;
        g_vb_lead = per * 3 / 4;
    }
    int64_t t = base + g_vb_step;
    if (!g_vb_lead) g_vb_lead = us_to_qpc(g_vblank_lead.load(std::memory_order_relaxed));
    const int64_t want = tear ? vt + std::clamp<int64_t>(us_to_qpc(g_tearline.load(std::memory_order_relaxed)), -per / 2, per / 2)
                              : vt - g_vb_lead;
    int64_t err = (t - want) % per;  // how far t lies after the wanted phase
    if (err < 0) err += per;
    if (err > per / 2) err -= per;  // (-per/2, per/2]
    t -= restart ? err : std::clamp(err / 4, -per / 32, per / 32);
    target = t;
    return true;
}

// A present of the paced chain arriving at `now` (g_lock held): steers the
// game thread's lead (see above) and realigns the given targets with the
// first present of each group. A stutter (later than half an interval) says
// nothing about the lead.
void note_game_sleep_present(int64_t now) {
    g_fg_presents.fetch_add(1, std::memory_order_relaxed);
    const int mult = g_fg_mult.load(std::memory_order_relaxed);
    const bool follower = mult > 1 && g_fg_follow < mult - 1 && g_last_release && now - g_last_release < g_interval / 2;
    g_fg_follow = follower ? g_fg_follow + 1 : 0;
    // Count only up to the threshold (a game that never sleeps would overflow).
    const int quiet = g_sleep_quiet.load(std::memory_order_relaxed);
    if (quiet >= kSleepActive) return;
    g_sleep_quiet.store(quiet + 1, std::memory_order_relaxed);  // a game_frame_start reset in between is lost: harmless
    if (!g_target) return;
    AcquireSRWLockExclusive(&g_sleep_lock);
    const int64_t slack = g_target - now;  // > 0: early
    if (g_sleep_lead) {
        if (slack < 0 && -slack < g_interval / 2) g_sleep_lead += -slack + g_margin;
        else if (slack > g_margin) g_sleep_lead -= (slack - g_margin) / 8;
        g_sleep_lead = std::clamp(g_sleep_lead, us_to_qpc(500), 4 * g_interval * mult);
    }
    if (!follower && g_assigned_n > 0) {
        const int64_t given = g_assigned[(g_assigned_at - g_assigned_n + kAssigned) % kAssigned];
        --g_assigned_n;
        // The slot the group gets: its target, or now when it arrives late
        // (the cadence restarts from it). Another slot than given: move the
        // later assignments by the same whole intervals.
        const int64_t got = std::max(g_target, now);
        const int64_t shift = (got - given + (got > given ? g_interval / 2 : -g_interval / 2)) / g_interval;
        if (shift && std::abs(shift) <= 4 * mult) {
            for (int i = 0; i < g_assigned_n; ++i) g_assigned[(g_assigned_at - 1 - i + kAssigned) % kAssigned] += shift * g_interval;
            if (g_sleep_last_t) g_sleep_last_t += shift * g_interval;
        } else if (shift) {
            g_assigned_n = 0;  // lost track (a long stall): start over from the grid
            g_sleep_last_t = 0;
        }
    }
    ReleaseSRWLockExclusive(&g_sleep_lock);
}

// The caller holds g_lock. False when `chain` is not the one to pace.
bool select(const void* chain, int rate, int mode, int64_t now) {
    const void* primary = g_primary.load(std::memory_order_relaxed);
    if (primary != chain) {
        if (primary && now - g_primary_last < g_freq) return false;
        g_primary.store(chain, std::memory_order_release);
        clear_timing();
    }
    if (rate != g_rate || mode != g_mode) {
        g_rate = rate;
        g_mode = mode;
        g_interval = g_freq * 1000 / rate;
        g_interval_us.store(1000000000LL / rate, std::memory_order_relaxed);  // rate in mHz
        clear_timing();
    }
    if (g_reset.exchange(false, std::memory_order_acquire)) clear_timing();
    return true;
}
}  // namespace

uint32_t before_present(const void* chain, int rate, int mode, const GpuFence* gpu, const VblankClock* vb) {
    if (rate <= 0 || !TryAcquireSRWLockExclusive(&g_lock)) return 0;
    const int64_t now = qpc();
    uint32_t waited = 0;
    if (select(chain, rate, mode, now)) {
        // shift_grid: moved by another thread (the Vulkan layer's feedback, host.h).
        if (const int64_t s = g_shift.exchange(0, std::memory_order_relaxed); s && g_target) g_target += s;
        int64_t release = now;
        if (mode == kFrameStart) {
            // Cadence is held at the start of the frame; present when done.
        } else {
            // Once per frame: a present retried without an after_present
            // (DXGI_ERROR_WAS_STILL_DRAWING) is the same frame.
            const bool tear = vb && vb->tearing;
            if (mode == kLowLatency && !g_in_frame) {
                note_game_sleep_present(now);
                gpu_check_idle(gpu);
                // The frame's work reaches the GPU before the alignment wait,
                // not when the real present runs after it.
                if (gpu && !g_gpu_off) gpu->submit(gpu->self);
                // Locked to the vblank grid (scan line sync or V-Sync): the
                // flip happens once the GPU is done, so the frame is ready when
                // its GPU work is (waited for, at most one interval past the
                // target), and its work counts to then: the start hold leaves
                // room for the GPU too. Without it a GPU tail longer than the
                // lead misses its blank (V-Sync: the lock then gives up).
                int64_t ready = now;
                if (g_vb_locked && g_target && gpu && !g_gpu_off && gpu->value) {
                    const int64_t left = g_target + g_interval - now;
                    if (left > 0 && !gpu->done(gpu->self, gpu->value))
                        gpu->wait(gpu->self, gpu->value, static_cast<uint32_t>(left * 1000 / g_freq + 1));
                    release = ready = qpc();
                }
                if (g_start) add_work(ready - g_start);
                if (!g_gpu_bound) adapt_margin(ready);  // late because of the GPU: not a prediction error
            }
            if (g_target && release < g_target) {
                wait_until(g_target);
                release = qpc();
            }
            // On the vblank grid, the previous frame should be on screen by
            // now; still pending: the queue is a refresh behind, drain it.
            // Unknown (no frame statistics): a missed blank could not be seen
            // and drained, so no lock.
            // Frame statistics only for a cap the grid can take (last period seen).
            const bool vb_fit = g_vb_step && std::abs(g_interval - g_vb_step) * 200 <= g_interval;
            if (vb && !tear && vb_fit && g_target && release - g_target <= us_to_qpc(200)) {
                const int pending = vb->pending ? vb->pending(vb->self, chain) : -1;
                g_vb_blind = pending < 0;
                // kPresentEdge keeps one frame queued (a console's triple
                // buffering): a refresh of latency, no frame repeated to
                // drain it. Low latency drains any.
                // Held n blanks, the statistics count the frame waiting for its
                // blanks and the one presented after it (2 pending is the steady
                // state; draining at it costs a blank a frame: 48 instead of 60 FPS
                // on 240 Hz). A third means the queue filled after a slip: drain.
                // (Low latency holds with no drain, as before: its retry ends it.)
                if (g_vb_locked && g_vb_hold && g_mode == kPresentEdge && pending > 2) {
                    g_target += g_vb_per;
                    wait_until(g_target);
                    release = qpc();
                } else if (g_vb_locked && !g_vb_hold && pending > (g_mode == kLowLatency ? 0 : 1)) {
                    // The lead did not cover the GPU's tail after the present:
                    // widen it; narrow it back while no frame misses. Still
                    // draining at the widest lead: the tail is longer than
                    // the grid can absorb, and every drain repeats a frame,
                    // so stop locking to the grid. With 2+ refreshes a frame
                    // the display's queue can absorb it instead: each frame
                    // is presented to be held n blanks (sync interval n),
                    // a frame of latency for an even cadence.
                    const int64_t widest = g_vb_per * 3 / 4;
                    g_vb_maxed = g_vb_lead >= widest ? g_vb_maxed + 1 : 0;
                    if (g_vb_maxed >= 3) {
                        const int64_t n = g_vb_per > 0 ? (g_vb_step + g_vb_per / 2) / g_vb_per : 0;
                        if (n >= 2 && n <= 4 && vb->can_hold) {
                            g_vb_hold = true;
                            g_vb_hold_at = release;
                        } else {
                            g_vb_off = true;
                        }
                    }
                    g_vb_lead = std::min(g_vb_lead + us_to_qpc(500), widest);
                    g_vb_clean = 0;
                    g_target += g_vb_per;
                    wait_until(g_target);
                    release = qpc();
                } else if (g_vb_locked && !g_vb_hold && pending == 0 && ++g_vb_clean >= 120) {  // blind or held: the lead stays
                    g_vb_lead = std::max(us_to_qpc(500), g_vb_lead - us_to_qpc(100));
                    g_vb_clean = 0;
                }
            }
            // On the grid (early or within the spin overshoot): keep it, so
            // the cadence does not drift. Late: restart from this present,
            // never squeezing the next interval to catch up.
            bool on_grid = g_target && release - g_target <= us_to_qpc(200);
            // A late tearing present tears where the scan is now. As a
            // console's flip threshold: near the top of the picture (the
            // blank and the first ~10% of lines) or the last 5% it goes at
            // once, the tear hidden at an edge; mid-picture it waits for the
            // next tear line (at most a refresh later, no visible tear).
            if (tear && g_vb_locked && g_target && !on_grid) {
                int64_t vt = 0, per = 0;
                if (vb->sample(vb->self, &vt, &per) && per > 0) {
                    int64_t phase = (release - vt) % per;
                    if (phase < 0) phase += per;
                    if (phase > per * 15 / 100 && phase < per * 95 / 100) {
                        const int64_t tl = std::clamp<int64_t>(us_to_qpc(g_tearline.load(std::memory_order_relaxed)),
                                                               -per / 2, per / 2);
                        int64_t at = vt + tl;
                        while (at <= release) at += per;
                        wait_until(at);
                        release = qpc();
                        ++g_tear_deferred;
                    }
                }
            }
            // Scan line sync needs each frame done (CPU, then GPU) within a
            // refresh: over a quarter of 32 locked frames late, and it stops
            // until the timing restarts (each late one tears in the picture).
            if (tear && g_vb_locked && g_target) {
                g_tear_late += !on_grid;
                if (++g_tear_n == 32) {
                    g_tear_off = g_tear_late > 8;
                    if (g_tear_off) g_tear_off_at = release;
                    g_tear_n = g_tear_late = 0;
                }
            }
            int64_t next = on_grid ? g_target + g_interval : release + g_interval;
            // Switching between tearing and V-Sync moves the wanted phase: restart.
            const bool locked =
                vblank_target(vb, on_grid ? g_target : release, !on_grid || !g_vb_locked || tear != g_vb_tear, next);
            g_vb_locked = locked;
            g_vb_tear = locked && tear;
            g_target = next;
            g_clock_next = next;
        }
        waited = qpc_to_us(release - now);
        g_primary_last = g_last_release = release;
        g_in_frame = true;
        if (mode == kLowLatency) {  // for game_frame_start
            g_pub_interval.store(g_vb_locked && g_vb_step ? g_vb_step : g_interval, std::memory_order_relaxed);
            g_pub_rate.store(g_rate, std::memory_order_relaxed);
            g_pub_target.store(g_target, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return waited;
}

uint32_t after_present(const void* chain, int rate, int mode, const GpuFence* gpu) {
    const FrameClock clock = g_frame_clock.load(std::memory_order_acquire);
    if (rate <= 0) return 0;
    if (mode == kPresentEdge) {
        // The next frame starts now: it reads its present target's time
        // (set by this frame's before_present; none when that one was busy).
        if (!clock || chain != g_primary.load(std::memory_order_relaxed) || !TryAcquireSRWLockExclusive(&g_lock))
            return 0;
        if (chain == g_primary.load(std::memory_order_relaxed) && mode == g_mode && g_clock_next)
            clock(g_clock_next - 2 * g_interval, qpc(), 3 * g_interval);
        g_clock_next = 0;
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    if (!TryAcquireSRWLockExclusive(&g_lock)) return 0;
    uint32_t waited = 0;
    if (chain == g_primary.load(std::memory_order_relaxed) && g_in_frame && mode == g_mode) {
        g_in_frame = false;
        const int64_t now = qpc();
        int64_t start = now;
        const bool game_sleep = game_sleep_active();  // read once: it or game_frame_start sets the clock
        if (mode == kLowLatency && game_sleep) {
            // The game holds its frame start itself (game_frame_start).
        } else if (mode == kLowLatency) {
            predict();
            int64_t at = g_target ? g_target - g_predicted - g_margin : 0;
            at = std::max(at, gpu_start(gpu));  // may wait for the GPU
            start = qpc();
            if (at && start < at) {
                wait_until(at);
                start = qpc();
            }
        } else if (g_next_start && now < g_next_start) {  // kFrameStart
            wait_until(g_next_start);
            start = qpc();
        }
        if (mode == kFrameStart)
            g_next_start = g_next_start && start - g_next_start <= us_to_qpc(200) ? g_next_start + g_interval
                                                                                   : start + g_interval;
        g_start = start;
        g_primary_last = start;
        waited = qpc_to_us(start - now);
        if (clock && mode == kLowLatency && !game_sleep && g_target)
            clock(g_target - 2 * g_interval, start, 3 * g_interval);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return waited;
}

uint32_t game_frame_start(int rate, int mode) {
    if (rate <= 0 || mode != kLowLatency) return 0;
    const int64_t now = qpc();
    int64_t at = 0, want = 0, bound = 0;
    AcquireSRWLockExclusive(&g_sleep_lock);
    g_sleep_quiet.store(0, std::memory_order_relaxed);
    const int64_t t0 = g_pub_target.load(std::memory_order_acquire);
    const int64_t iv = g_pub_interval.load(std::memory_order_relaxed);
    const uint32_t presents = g_fg_presents.load(std::memory_order_relaxed);
    if (++g_fg_starts >= kFgWindow) {
        const int d = static_cast<int>(presents - g_fg_base);
        for (int m = 1; m <= kFgMax; ++m)
            if (std::abs(d - kFgWindow * m) <= kFgSlack) g_fg_mult.store(m, std::memory_order_relaxed);
        g_fg_starts = 0;
        g_fg_base = presents;
    }
    if (t0 && iv > 0 && g_pub_rate.load(std::memory_order_relaxed) == rate) {
        // A game frame's span: M present intervals with frame generation.
        const int64_t step = iv * g_fg_mult.load(std::memory_order_relaxed);
        if (!g_sleep_lead) g_sleep_lead = 2 * step;
        const int64_t lead = g_sleep_lead;
        // The next free target: after those owned by the frame before
        // (frames in flight keep theirs), and late enough to be reachable.
        // Targets stay on the present grid.
        int64_t t = t0;
        if (g_sleep_last_t && g_sleep_last_t - t0 < 4 * step && g_sleep_last_t + step > t)
            t += (g_sleep_last_t + step - t + iv / 2) / iv * iv;
        if (now + lead > t) t += (now + lead - t + iv - 1) / iv * iv;
        g_sleep_last_t = t;
        g_assigned[g_assigned_at] = t;  // paired with the group's first present
        g_assigned_at = (g_assigned_at + 1) % kAssigned;
        g_assigned_n = std::min(g_assigned_n + 1, kAssigned);
        at = std::min(t - lead, now + step);  // never more than one game frame
        // Two steps before the target, as the other paths (no jump when the
        // game's sleep calls start or stop); the start leads its target by
        // `lead` (up to 4 steps), so the offset stays within two steps.
        want = t - 2 * step;
        bound = 3 * step;
    }
    ReleaseSRWLockExclusive(&g_sleep_lock);
    if (at > now) wait_until(at, false);
    if (want)
        if (const FrameClock clock = g_frame_clock.load(std::memory_order_acquire)) clock(want, qpc(), bound);
    return qpc_to_us(qpc() - now);
}

Stats stats() {
    Stats s{};
    if (!TryAcquireSRWLockShared(&g_lock)) return s;
    s.rate_mhz = g_rate;
    s.work_us = g_mode == kLowLatency ? qpc_to_us(g_predicted) : 0;
    s.margin_us = g_mode == kLowLatency ? qpc_to_us(g_margin) : 0;
    s.gpu_bound = g_gpu_bound;
    s.vblank_locked = g_vb_locked;
    s.vblank_why = g_vb_why;
    s.tear_deferred = g_tear_deferred;
    s.tearline = g_vb_locked && g_vb_tear;
    s.vblank_refreshes = g_vb_locked && g_vb_per > 0 ? static_cast<int>((g_vb_step + g_vb_per / 2) / g_vb_per) : 0;
    // Only while the display's statistics are read (direct flip, full screen):
    // composed (an overlay, a notification, a capture tool on top), the
    // compositor's own queue turns a held interval into a ragged cadence.
    s.vblank_hold = g_vb_locked && g_vb_hold && !g_vb_blind;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

void set_vblank_lead(int lead_us) { g_vblank_lead.store(lead_us, std::memory_order_relaxed); }
void hold_until(int64_t deadline) { wait_until(deadline, false); }
void shift_grid(int64_t qpc) { g_shift.fetch_add(qpc, std::memory_order_relaxed); }

int64_t interval_us() { return g_interval_us.load(std::memory_order_relaxed); }

void set_tearline(int tearline_us) { g_tearline.store(tearline_us, std::memory_order_relaxed); }

const void* primary() { return g_primary.load(std::memory_order_acquire); }

void reset() { g_reset.store(true, std::memory_order_release); }

void set_frame_clock(FrameClock fn) { g_frame_clock.store(fn, std::memory_order_release); }
}  // namespace tessera::limiter
