// SPDX-License-Identifier: GPL-3.0-or-later
// vulkan-1.dll proxy (TESSERA_PROXY_VULKAN): the frame limiter for Vulkan
// games. Only the present path is touched: vkQueuePresentKHR is wrapped,
// whether the game calls the export or gets it from vkGet*ProcAddr, plus
// vkGetDeviceQueue(2) and vkDestroyDevice, which only record which device a
// queue belongs to (for the limiter's GPU fence). Every other function is the
// real loader's.
// Needs no Vulkan SDK: the few types used are declared here.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "exports_vulkan_gen.h"
#include "limiter.h"
#include "log.h"
#include "low_latency.h"
#include "pacing.h"
#include "session.h"

extern "C" void* tessera_real[];
void* resolve_export(unsigned idx);

namespace {
#ifdef _M_IX86
#define VKAPI __stdcall
#else
#define VKAPI
#endif
using VkResult = int32_t;
using VkHandle = void*;           // dispatchable: instance, device, queue
using VkSwapchainKHR = uint64_t;  // non-dispatchable handles are 64-bit everywhere
using PFN_vkVoidFunction = void(VKAPI*)();
using PFN_GetInstanceProcAddr = PFN_vkVoidFunction(VKAPI*)(VkHandle, const char*);
using PFN_GetDeviceProcAddr = PFN_vkVoidFunction(VKAPI*)(VkHandle, const char*);
struct VkPresentInfoKHR {
    int32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t* pWaitSemaphores;
    uint32_t swapchainCount;
    const VkSwapchainKHR* pSwapchains;
    const uint32_t* pImageIndices;
    VkResult* pResults;
};
using PFN_QueuePresent = VkResult(VKAPI*)(VkHandle, const VkPresentInfoKHR*);
constexpr VkResult kSuccess = 0, kSuboptimal = 1000001003, kDeviceLost = -4;

template <class F>
F real(int idx) {
    void* p = tessera_real[idx];
    return reinterpret_cast<F>(p ? p : resolve_export(static_cast<unsigned>(idx)));
}

// The loader's vkQueuePresentKHR export dispatches on the queue, so it is the
// right target for every device, with whatever layers the game enabled.
std::atomic<PFN_QueuePresent> g_present{nullptr};
PFN_QueuePresent present_target() {
    PFN_QueuePresent p = g_present.load(std::memory_order_acquire);
    if (!p) {
        p = real<PFN_QueuePresent>(tessera::exports::kvkQueuePresentKHR);
        g_present.store(p, std::memory_order_release);
    }
    return p;
}

// Queue -> device, recorded by vkGetDeviceQueue(2). Written at device setup,
// read once per frame.
using PFN_GetDeviceQueue = void(VKAPI*)(VkHandle, uint32_t, uint32_t, VkHandle*);
using PFN_GetDeviceQueue2 = void(VKAPI*)(VkHandle, const void*, VkHandle*);
using PFN_DestroyDevice = void(VKAPI*)(VkHandle, const void*);
struct QueueOwner {
    VkHandle queue, device;
};
constexpr int kMaxQueues = 64;
QueueOwner g_queues[kMaxQueues];
SRWLOCK g_queue_lock = SRWLOCK_INIT;

void queue_record(VkHandle device, VkHandle queue) {
    if (!device || !queue) return;
    AcquireSRWLockExclusive(&g_queue_lock);
    QueueOwner* free_slot = nullptr;
    bool known = false;
    for (QueueOwner& q : g_queues) {
        if (q.queue == queue) {
            q.device = device;
            known = true;
            break;
        }
        if (!q.queue && !free_slot) free_slot = &q;
    }
    if (!known && free_slot) *free_slot = {queue, device};
    ReleaseSRWLockExclusive(&g_queue_lock);
}

VkHandle queue_device(VkHandle queue) {
    VkHandle d = nullptr;
    AcquireSRWLockShared(&g_queue_lock);
    for (const QueueOwner& q : g_queues)
        if (q.queue == queue) {
            d = q.device;
            break;
        }
    ReleaseSRWLockShared(&g_queue_lock);
    return d;
}

// GPU completion for the paced swap chain (limiter mode 1): a ring of our own
// fences, each submitted with an empty vkQueueSubmit on the present queue just
// before the present, so it signals when the frame's work on that queue is
// done. The game is inside vkQueuePresentKHR on that queue, so the queue is
// already externally synchronized. Only the presenting thread of the paced
// chain touches it; vkDestroyDevice takes the lock to free it.
using VkFence = uint64_t;
using PFN_CreateFence = VkResult(VKAPI*)(VkHandle, const void*, const void*, VkFence*);
using PFN_DestroyFence = void(VKAPI*)(VkHandle, VkFence, const void*);
using PFN_ResetFences = VkResult(VKAPI*)(VkHandle, uint32_t, const VkFence*);
using PFN_GetFenceStatus = VkResult(VKAPI*)(VkHandle, VkFence);
using PFN_WaitForFences = VkResult(VKAPI*)(VkHandle, uint32_t, const VkFence*, uint32_t, uint64_t);
using PFN_QueueSubmit = VkResult(VKAPI*)(VkHandle, uint32_t, const void*, VkFence);
struct VkFenceCreateInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
};
constexpr int32_t kFenceCreateInfo = 8;
constexpr VkResult kNotReady = 1;
constexpr int kRing = 8;

struct FenceRing {
    VkHandle device = nullptr, queue = nullptr;
    bool unsupported = false;
    PFN_DestroyFence destroy = nullptr;
    PFN_ResetFences reset = nullptr;
    PFN_GetFenceStatus status = nullptr;
    PFN_WaitForFences wait = nullptr;
    PFN_QueueSubmit submit = nullptr;
    VkFence fence[kRing] = {};
    uint64_t slot_value[kRing] = {};  // value last submitted with each fence, 0 when none
    uint64_t value = 0;
    tessera::limiter::GpuFence api{};
};
FenceRing g_ring;
SRWLOCK g_ring_lock = SRWLOCK_INIT;  // the present path and vkDestroyDevice
VkHandle g_present_queue = nullptr;  // the queue of the present in progress (under g_ring_lock)

// A value whose fence was reused has completed (a fence is reused only once signalled).
bool ring_done(void* self, uint64_t v) {
    const FenceRing& r = *static_cast<FenceRing*>(self);
    const int s = static_cast<int>(v % kRing);
    return !v || r.slot_value[s] != v || r.status(r.device, r.fence[s]) != kNotReady;
}
bool ring_wait(void* self, uint64_t v, uint32_t timeout_ms) {
    const FenceRing& r = *static_cast<FenceRing*>(self);
    const int s = static_cast<int>(v % kRing);
    if (!v || r.slot_value[s] != v) return true;
    const VkResult res = r.wait(r.device, 1, &r.fence[s], 1, uint64_t{timeout_ms} * 1000000);
    return res == kSuccess || res < 0;  // device lost: nothing left to wait for
}

// Destroys the ring's fences; a fence still pending is left alone (destroying
// it would be invalid), which only leaks a handle on a device switch.
void ring_clear() {
    for (int i = 0; i < kRing; ++i)
        if (g_ring.fence[i] && g_ring.status(g_ring.device, g_ring.fence[i]) != kNotReady)
            g_ring.destroy(g_ring.device, g_ring.fence[i], nullptr);
    g_ring = FenceRing{};
}

void ring_submit(void*);
void ring_api() { g_ring.api = {&g_ring, g_ring.value, ring_done, ring_wait, ring_submit}; }

// The ring for `queue`, made on first use; false when there is none.
bool ring_setup(VkHandle queue) {
    if (g_ring.queue == queue) return !g_ring.unsupported;
    const VkHandle device = queue_device(queue);
    if (g_ring.device) ring_clear();
    g_ring.queue = queue;
    g_ring.device = device;
    g_ring.unsupported = true;
    const auto gdpa = real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr);
    if (!device || !gdpa) {
        tessera::logf("limiter GPU feedback: unavailable (%s)", device ? "no loader" : "queue of an unknown device");
        g_ring.device = nullptr;
        return false;
    }
    const auto create = reinterpret_cast<PFN_CreateFence>(gdpa(device, "vkCreateFence"));
    g_ring.destroy = reinterpret_cast<PFN_DestroyFence>(gdpa(device, "vkDestroyFence"));
    g_ring.reset = reinterpret_cast<PFN_ResetFences>(gdpa(device, "vkResetFences"));
    g_ring.status = reinterpret_cast<PFN_GetFenceStatus>(gdpa(device, "vkGetFenceStatus"));
    g_ring.wait = reinterpret_cast<PFN_WaitForFences>(gdpa(device, "vkWaitForFences"));
    g_ring.submit = reinterpret_cast<PFN_QueueSubmit>(gdpa(device, "vkQueueSubmit"));
    bool ok = create && g_ring.destroy && g_ring.reset && g_ring.status && g_ring.wait && g_ring.submit;
    const VkFenceCreateInfo ci{kFenceCreateInfo, nullptr, 0};
    for (int i = 0; ok && i < kRing; ++i) ok = create(device, &ci, nullptr, &g_ring.fence[i]) == kSuccess;
    ring_api();
    if (!ok && g_ring.destroy)
        for (VkFence f : g_ring.fence)
            if (f) g_ring.destroy(device, f, nullptr);
    if (!ok) {
        for (VkFence& f : g_ring.fence) f = 0;
        g_ring.device = nullptr;  // nothing to free
    }
    g_ring.unsupported = !ok;
    tessera::logf("limiter GPU feedback: %s", ok ? "Vulkan fence" : "unavailable");
    tessera::limiter::reset();  // fence values restart: the GPU history is not this queue's
    return ok;
}

// limiter::GpuFence::submit, under the limiter's lock: the next fence value on
// the present queue for the frame about to be presented. A fence still
// pending from kRing frames ago is not reused: that frame gets none.
void ring_submit(void*) {
    const VkHandle queue = g_present_queue;
    if (!ring_setup(queue)) return;
    const uint64_t v = g_ring.value + 1;
    const int s = static_cast<int>(v % kRing);
    const VkFence f = g_ring.fence[s];
    if (g_ring.slot_value[s]) {
        if (g_ring.status(g_ring.device, f) == kNotReady) return;
        g_ring.slot_value[s] = 0;
        if (g_ring.reset(g_ring.device, 1, &f) != kSuccess) return;
    }
    const VkResult r = g_ring.submit(queue, 0, nullptr, f);
    if (r != kSuccess) {
        tessera::logf("limiter GPU feedback: off (vkQueueSubmit %d)", static_cast<int>(r));
        g_ring.unsupported = true;
        return;
    }
    g_ring.slot_value[s] = v;
    g_ring.value = v;
    g_ring.api.value = v;
}

// The fence for a present on `queue`: null once the ring for that queue has
// none. A ring for another queue is replaced by the paced chain's submit.
const tessera::limiter::GpuFence* ring_for(VkHandle queue) {
    if (g_ring.queue == queue && g_ring.unsupported) return nullptr;
    if (!g_ring.api.done) ring_api();
    g_present_queue = queue;
    return &g_ring.api;
}

std::atomic<uint32_t> g_start_wait{0};
std::atomic<bool> g_logged{false};
thread_local int t_depth = 0;

bool layer_on() {
    static std::atomic<int> state{0};  // 0 unknown, 1 on, 2 off (safe mode or init failure)
    int s = state.load(std::memory_order_acquire);
    if (!s) {
        s = tessera::session_init() ? 1 : 2;
        state.store(s, std::memory_order_release);
    }
    return s == 1;
}
}  // namespace

extern "C" VkResult VKAPI Tessera_vkQueuePresentKHR(VkHandle queue, const VkPresentInfoKHR* info);
extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetDeviceProcAddr(VkHandle device, const char* name);
extern "C" void VKAPI Tessera_vkGetDeviceQueue(VkHandle device, uint32_t family, uint32_t index, VkHandle* queue);
extern "C" void VKAPI Tessera_vkGetDeviceQueue2(VkHandle device, const void* info, VkHandle* queue);
extern "C" void VKAPI Tessera_vkDestroyDevice(VkHandle device, const void* allocator);

extern "C" VkResult VKAPI Tessera_vkQueuePresentKHR(VkHandle queue, const VkPresentInfoKHR* info) {
    const PFN_QueuePresent fn = present_target();
    if (!fn) return kDeviceLost;  // a valid vkQueuePresentKHR error
    const bool frame = t_depth == 0 && info && info->swapchainCount && info->pSwapchains && layer_on();
    if (!frame) return fn(queue, info);
    if (!g_logged.exchange(true, std::memory_order_relaxed)) tessera::logf("vulkan: present hooked");
    // The first swap chain of the call identifies the chain the limiter paces.
    const void* chain = reinterpret_cast<const void*>(static_cast<uintptr_t>(info->pSwapchains[0]));
    ++t_depth;
    AcquireSRWLockExclusive(&g_ring_lock);
    const uint32_t waited = tessera::pace_before_present_any(chain, ring_for(queue));
    ReleaseSRWLockExclusive(&g_ring_lock);
    tessera::session_frame(waited, g_start_wait.exchange(0, std::memory_order_relaxed));
    const VkResult r = fn(queue, info);
    if (r == kSuccess || r == kSuboptimal) {
        AcquireSRWLockExclusive(&g_ring_lock);
        g_start_wait.store(tessera::pace_after_present_any(chain, ring_for(queue)), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_ring_lock);
    }
    --t_depth;
    return r;
}

extern "C" void VKAPI Tessera_vkGetDeviceQueue(VkHandle device, uint32_t family, uint32_t index, VkHandle* queue) {
    const auto fn = real<PFN_GetDeviceQueue>(tessera::exports::kvkGetDeviceQueue);
    if (!fn) return;
    fn(device, family, index, queue);
    if (queue) queue_record(device, *queue);
}

extern "C" void VKAPI Tessera_vkGetDeviceQueue2(VkHandle device, const void* info, VkHandle* queue) {
    const auto fn = real<PFN_GetDeviceQueue2>(tessera::exports::kvkGetDeviceQueue2);
    if (!fn) return;
    fn(device, info, queue);
    if (queue) queue_record(device, *queue);
}

static void forget_sleep_device(VkHandle device);

// Frees our fences and forgets the device's queues before the device goes.
// The game has waited for its queues to go idle, which covers our submits.
extern "C" void VKAPI Tessera_vkDestroyDevice(VkHandle device, const void* allocator) {
    if (device) {
        AcquireSRWLockExclusive(&g_ring_lock);
        if (g_ring.device == device || (g_ring.queue && !g_ring.device && queue_device(g_ring.queue) == device))
            ring_clear();
        ReleaseSRWLockExclusive(&g_ring_lock);
        AcquireSRWLockExclusive(&g_queue_lock);
        for (QueueOwner& q : g_queues)
            if (q.device == device) q = {};
        ReleaseSRWLockExclusive(&g_queue_lock);
        forget_sleep_device(device);
    }
    const auto fn = real<PFN_DestroyDevice>(tessera::exports::kvkDestroyDevice);
    if (fn) fn(device, allocator);
}

// The queue-to-device wrappers, for a name the loader resolved (`p` non-null).
// VK_NV_low_latency2: vkLatencySleepNV(device, swapchain, info) is the game's
// frame start; it returns at once and the driver signals the info's semaphore
// when the frame may start (the game waits on it). The limiter's hold
// (limiter_game_sleep) runs before the call, so the driver's own delay counts
// from the held start. vkSetLatencyMarkerNV(device, swapchain, info) with
// VK_LATENCY_MARKER_SIMULATION_START_NV (0) stands in for the sleep when the
// game sends markers without sleeping. Real pointers per device, first come; a
// device beyond the table keeps the real function. An instance-level lookup
// gives the loader's trampoline, which dispatches on the device itself.
using PFN_LatencySleep = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, const void*);
using PFN_LatencyMarker = void(VKAPI*)(VkHandle, VkSwapchainKHR, const void*);
struct MarkerInfo {  // VkSetLatencyMarkerInfoNV
    int32_t type;
    const void* next;
    uint64_t present_id;
    int32_t marker;
};

template <class Fn>
struct DeviceFunctions {
    static constexpr int kDevices = 8;
    std::atomic<VkHandle> dev[kDevices];  // published after fn
    Fn fn[kDevices];
    SRWLOCK lock = SRWLOCK_INIT;  // serialises lookups that add a device
    std::atomic<Fn> trampoline{nullptr};

    Fn find(VkHandle device) {
        for (int i = 0; i < kDevices; ++i)
            if (dev[i].load(std::memory_order_acquire) == device) return fn[i];
        return trampoline.load(std::memory_order_acquire);
    }

    // True when `real` for `device` is (now) ours to wrap.
    bool add(VkHandle device, Fn real) {
        bool ours = false, known = false;
        int free_slot = -1;
        AcquireSRWLockExclusive(&lock);
        for (int i = 0; i < kDevices; ++i) {
            const VkHandle d = dev[i].load(std::memory_order_relaxed);
            if (d == device) {  // looked up again: the same function, or not ours to wrap
                ours = fn[i] == real;
                known = true;
                break;
            }
            if (!d && free_slot < 0) free_slot = i;  // slots freed by destroyed devices leave gaps
        }
        if (!known && free_slot >= 0) {
            fn[free_slot] = real;
            dev[free_slot].store(device, std::memory_order_release);
            ours = true;
        }
        ReleaseSRWLockExclusive(&lock);
        return ours;
    }

    // The first trampoline is kept; another one (a second loader) stays unwrapped.
    bool add_trampoline(Fn real) {
        Fn expected = nullptr;
        return trampoline.compare_exchange_strong(expected, real, std::memory_order_acq_rel) || expected == real;
    }

    // A destroyed device's slot is freed: a later device may get its handle.
    void forget(VkHandle device) {
        AcquireSRWLockExclusive(&lock);
        for (auto& d : dev)
            if (d.load(std::memory_order_relaxed) == device) d.store(nullptr, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock);
    }
};
static DeviceFunctions<PFN_LatencySleep> g_sleep;
static DeviceFunctions<PFN_LatencyMarker> g_marker;

static VkResult VKAPI Tessera_vkLatencySleepNV(VkHandle device, VkSwapchainKHR swapchain, const void* info) {
    const PFN_LatencySleep fn = g_sleep.find(device);
    if (!fn) return kDeviceLost;  // never handed out for this device
    tessera::VendorSleep call;
    if (call.outermost()) tessera::pace_game_frame_start();
    return fn(device, swapchain, info);
}

static void VKAPI Tessera_vkSetLatencyMarkerNV(VkHandle device, VkSwapchainKHR swapchain, const void* info) {
    const PFN_LatencyMarker fn = g_marker.find(device);
    if (!fn) return;
    tessera::VendorSleep call;
    if (info && static_cast<const MarkerInfo*>(info)->marker == 0 && call.outermost()) tessera::pace_marker_frame_start();
    fn(device, swapchain, info);
}

static void forget_sleep_device(VkHandle device) {
    g_sleep.forget(device);
    g_marker.forget(device);
}

// The wrapper for a low latency entry point (`p` the real one), or `p`.
static PFN_vkVoidFunction latency_function(VkHandle device, const char* name, PFN_vkVoidFunction p) {
    if (!strcmp(name, "vkLatencySleepNV")) {
        const auto real = reinterpret_cast<PFN_LatencySleep>(p);
        if (device ? g_sleep.add(device, real) : g_sleep.add_trampoline(real))
            return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkLatencySleepNV);
    } else if (!strcmp(name, "vkSetLatencyMarkerNV")) {
        const auto real = reinterpret_cast<PFN_LatencyMarker>(p);
        if (device ? g_marker.add(device, real) : g_marker.add_trampoline(real))
            return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkSetLatencyMarkerNV);
    }
    return p;
}

PFN_vkVoidFunction own_device_function(const char* name, PFN_vkVoidFunction p) {
    if (!strcmp(name, "vkGetDeviceQueue")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceQueue);
    if (!strcmp(name, "vkGetDeviceQueue2")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceQueue2);
    if (!strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkDestroyDevice);
    return p;
}

// Device-level lookups: present gets the wrapper.
extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetDeviceProcAddr(VkHandle device, const char* name) {
    const auto gdpa = real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr);
    if (!gdpa) return nullptr;
    const PFN_vkVoidFunction p = gdpa(device, name);
    if (!p || !name) return p;
    if (!strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkQueuePresentKHR);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceProcAddr);
    if (!strncmp(name, "vkLatency", 9) || !strcmp(name, "vkSetLatencyMarkerNV"))
        return latency_function(device, name, p);
    return own_device_function(name, p);
}

extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetInstanceProcAddr(VkHandle instance, const char* name) {
    const auto gipa = real<PFN_GetInstanceProcAddr>(tessera::exports::kvkGetInstanceProcAddr);
    if (!gipa) return nullptr;
    const PFN_vkVoidFunction p = gipa(instance, name);
    if (!p || !name) return p;
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetInstanceProcAddr);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceProcAddr);
    if (!strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkQueuePresentKHR);
    if (!strncmp(name, "vkLatency", 9) || !strcmp(name, "vkSetLatencyMarkerNV"))
        return latency_function(nullptr, name, p);
    return own_device_function(name, p);
}
