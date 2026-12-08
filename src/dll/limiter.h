// SPDX-License-Identifier: GPL-3.0-or-later
// Frame limiter core shared by every presentation hook (DXGI for D3D11/D3D12,
// vkQueuePresentKHR for Vulkan). No graphics API dependency, no allocation.
#pragma once
#include <cstdint>

namespace tessera::limiter {
enum Mode : int {
    // Waits just before the present: steady cadence, the frame waits after the
    // game sampled input (latency up to one interval).
    kPresentEdge = 0,
    // Waits at the start of the next frame for the time its work is predicted
    // not to need, then aligns the present to the cadence: steady cadence
    // with input sampled as late as the frame allows.
    kLowLatency = 1,
    // Waits only at the start of the frame, on a fixed cadence; presents
    // whenever the frame is done (comparison mode).
    kFrameStart = 2,
};

// GPU completion of presented frames, implemented per API (a D3D11/D3D12
// fence or a Vulkan fence on the present queue). `value` is the value
// signalled for the last submitted frame, 0 when none yet.
struct GpuFence {
    void* self;
    uint64_t value;
    bool (*done)(void* self, uint64_t value);
    // Blocks until `value` completed or `timeout_ms` passed; false on timeout.
    bool (*wait)(void* self, uint64_t value, uint32_t timeout_ms);
    // Signals value + 1 after the frame's work on the queue and sends that
    // work to the GPU now (D3D11: Flush), so the GPU runs while the present
    // waits for its target. Raises `value` on success. Called by the limiter,
    // under its lock, once per frame of the paced chain only, before the wait.
    void (*submit)(void* self);
};

// The outermost present call of `chain`, before the real present. Only the
// primary chain (the first presenting, replaced after a second of silence) is
// paced; another chain presenting concurrently is never blocked.
// `rate_mhz`: the cap in millihertz (59.94 fps = 59940).
// Returns the time waited in microseconds.
// `gpu` (optional, kLowLatency): fence of `chain`; submitted here when `chain`
// is the paced one. `vblank` (optional): the vertical blank clock of `chain`'s
// display (see VblankClock); only for chains it can query.
struct VblankClock;
uint32_t before_present(const void* chain, int rate_mhz, int mode, const GpuFence* gpu = nullptr,
                        const VblankClock* vblank = nullptr);

// After the real present of `chain` returned. Returns the time waited in
// microseconds (the start of the next frame was held). With `gpu`
// (kLowLatency), when the GPU is the bottleneck the start is also held until
// the frame's submission is predicted to reach the GPU just as it finishes
// the one before, so frames do not queue up (latency of one GPU frame
// instead of the swap chain's queue).
uint32_t after_present(const void* chain, int rate_mhz, int mode, const GpuFence* gpu = nullptr);

// Vertical blanks of the paced chain's display (fixed refresh with V-Sync):
// `sample` returns the start of the last vertical blank and the refresh
// period, in QPC ticks; false when unknown right now. `pending` (optional)
// returns how many presents of the chain still wait for a blank, -1 unknown.
struct VblankClock {
    void* self;
    bool (*sample)(void* self, int64_t* vblank, int64_t* period);
    int (*pending)(void* self, const void* chain);
    // This present tears (sync interval 0 with tearing allowed, or exclusive
    // full screen): scan line sync instead of the V-Sync lock (see below).
    bool tearing = false;
    // The caller presents with a sync interval it picks (pace_present_sync,
    // DXGI): a tail too long for the lead holds frames n blanks instead.
    bool can_hold = false;
};

// A clock passed to before_present locks the present cadence (modes 0 and 1)
// to the display's vertical blanks when the cap is within 0.5% of the refresh rate: the interval becomes the
// refresh period and each present target sits a lead (from `lead_us`,
// adapted: wider after a missed blank, narrower while none) before a blank,
// so a frame neither waits in the queue for most of a refresh nor misses its
// blank (judder). A GPU tail after the present too long for the widest lead
// (3/4 of a refresh) ends the lock until the timing restarts. A frame that
// missed its blank leaves the queue one refresh behind for good; when the
// previous present is still pending at a target, the present waits one more
// refresh, so the queue drains (the repeat already happened). The clock is
// read only inside the before_present call it is passed to.
void set_vblank_lead(int lead_us);
// Waits until the QPC time `deadline` (high-resolution timer, then a spin).
void hold_until(int64_t deadline);
// Moves the present grid by `qpc` ticks at the next paced frame (any thread).
void shift_grid(int64_t qpc);
// The cap's frame interval in microseconds (0: no cap yet), any thread.
int64_t interval_us();

// Scan line sync (a clock with `tearing`): without V-Sync a present flips at
// once, wherever the scan out is, and the tear sits there. With the cap
// within 0.5% of the refresh rate, each present target sits at a fixed point
// of the refresh: `tearline_us` after the start of the vertical blank
// (negative: before it, near the bottom of the picture), so the tear stays in
// the blank or at an edge instead of wandering over the picture. Mode 1 with
// a fence waits for the GPU to finish the frame before that point, since the
// flip happens only once the frame is done. A frame not done by then is
// presented at once (one tear in the picture) and the cadence restarts.
void set_tearline(int tearline_us);

// Whether limiter_vblank held the last target on the vblank grid, or why not.
enum class VblankWhy : uint8_t {
    kUnknown,      // not known (limiter busy)
    kLocked,
    kNoClock,      // no scan line clock (or limiter_vblank off)
    kTearOff,      // scan line sync stopped: frames late (tried again later)
    kVsyncOff,     // the GPU tail outgrew the widest lead
    kNoSample,     // the scan line read failed this frame
    kNotFraction,  // the cap is not the refresh rate or a whole fraction of it
    kBlind,        // a cap at the refresh rate without frame statistics
};

// The paced chain's state, for display (RTSS OSD); zeros while the limiter
// is busy. Never blocks.
struct Stats {
    int rate_mhz;
    uint32_t work_us;    // predicted work of a frame (mode 1)
    uint32_t margin_us;  // safety margin before the target (mode 1)
    bool gpu_bound;      // the last frame start waited for the GPU
    bool vblank_locked;  // presents locked to the display's blanks
    bool tearline;       // ... with scan line sync (tearing presents)
    int vblank_refreshes;  // refreshes per locked frame (0 not locked)
    bool vblank_hold;      // ... and the GPU tail needs each frame held that many blanks (sync interval)
    VblankWhy vblank_why;
    uint32_t tear_deferred;  // late tearing presents moved to the next tear line, so far
};
Stats stats();

// The game's own frame start on its game thread, before it samples input
// (Reflex: NvAPI_D3D_Sleep), kLowLatency only. Holds the start so that the
// frame, after its start -> present lead (learned in closed loop from how
// early or late its present arrives), reaches the next free present target just in time; while a game calls it,
// the start hold after the present (after_present) is off. Never holds more
// than one interval (one game frame: with frame generation, the M presents
// counted per game frame start each take a target). Returns the time waited
// in microseconds.
uint32_t game_frame_start(int rate_mhz, int mode);

// The chain being paced (null before any). Never blocks.
const void* primary();

// P7 console clock: called at each frame start the limiter releases (the
// present returned in kPresentEdge, the start hold ended in kLowLatency, or
// game_frame_start) with the time that start should read, in QPC ticks (the
// frame's present target minus two intervals, on every path), the real time
// now, and the largest offset between them to keep (three intervals). Not
// called in kFrameStart.
using FrameClock = void (*)(int64_t want, int64_t now, int64_t bound);
void set_frame_clock(FrameClock fn);

// Forgets the cadence and prediction (another pacer took over, or resumed).
void reset();
}  // namespace tessera::limiter
