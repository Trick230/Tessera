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
// is the paced one.
uint32_t before_present(const void* chain, int rate_mhz, int mode, const GpuFence* gpu = nullptr);

// After the real present of `chain` returned. Returns the time waited in
// microseconds (the start of the next frame was held). With `gpu`
// (kLowLatency), when the GPU is the bottleneck the start is also held until
// the frame's submission is predicted to reach the GPU just as it finishes
// the one before, so frames do not queue up (latency of one GPU frame
// instead of the swap chain's queue).
uint32_t after_present(const void* chain, int rate_mhz, int mode, const GpuFence* gpu = nullptr);

// The chain being paced (null before any). Never blocks.
const void* primary();

// Forgets the cadence and prediction (another pacer took over, or resumed).
void reset();
}  // namespace tessera::limiter
