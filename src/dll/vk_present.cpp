// SPDX-License-Identifier: GPL-3.0-or-later
// vulkan-1.dll proxy (TESSERA_PROXY_VULKAN): the frame limiter for Vulkan
// games. vkQueuePresentKHR is wrapped, whether the game calls the export or
// gets it from vkGet*ProcAddr, plus vkGetDeviceQueue(2) and vkDestroyDevice,
// which only record which device a queue belongs to (for the limiter's GPU
// fence). With limiter_vblank or limiter_reflex, instance, device and swap
// chain creation are wrapped too (see below). Every other function is the
// real loader's.
// Needs no Vulkan SDK: the few types used are declared here.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "config.h"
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

// ---------------------------------------------------------------------------
// limiter_vblank and limiter_reflex on Vulkan. Both need something only device
// creation can give, so with either switch on vkCreateDevice gets, when the
// device supports them and the game did not ask for them itself:
//   VK_KHR_present_id + VK_KHR_present_wait (limiter_vblank): each present of
//     the paced chain carries an id, and vkWaitForPresentKHR with no timeout
//     tells how many are not on screen yet (DXGI's frame statistics for
//     D3D). Immediate present mode gives scan line sync instead (no queue).
//   VK_NV_low_latency2 (limiter_reflex): the swap chain is made with latency
//     mode on, vkSetLatencySleepModeNV turns on low latency + boost, and the
//     frame start calls vkLatencySleepNV and waits on its timeline semaphore.
// The feature structures are put in front of the game's chain only when the
// chain has no structure of the same kind (one that turns the feature off,
// or VkPhysicalDeviceVulkan12Features without timeline semaphores, leaves
// that part out); a device that fails with the additions is made again as
// the game asked. A game that enables VK_NV_low_latency2 itself owns Reflex.
constexpr int32_t kStSemaphoreCreate = 9, kStFeatures2 = 1000059000, kStVulkan12Features = 51;
constexpr int32_t kStTimelineFeatures = 1000207000, kStSemaphoreType = 1000207002, kStSemaphoreWait = 1000207004;
constexpr int32_t kStPresentId = 1000294000, kStPresentIdFeatures = 1000294001, kStPresentWaitFeatures = 1000248000;
constexpr int32_t kStSleepMode = 1000505000, kStSleepInfo = 1000505001, kStSwapchainLatency = 1000505007;
constexpr int32_t kStPresentModeInfo = 1000275003;
constexpr VkResult kTimeout = 2;
constexpr int32_t kModeImmediate = 0, kModeFifo = 2, kModeFifoRelaxed = 3;
constexpr uint32_t kApi11 = (1u << 22) | (1u << 12), kApi12 = (1u << 22) | (2u << 12);

struct VkIn {
    int32_t sType;
    const void* pNext;
};
struct VkApplicationInfo {
    int32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct VkInstanceCreateInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkApplicationInfo* pApplicationInfo;
};
struct VkDeviceCreateInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const void* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};
struct VkFeatureBool {  // the timeline semaphore, present id and present wait features: one VkBool32 each
    int32_t sType;
    const void* pNext;
    uint32_t value;
};
struct VkVulkan12Features {  // up to timelineSemaphore, its 38th member
    int32_t sType;
    const void* pNext;
    uint32_t b[38];
};
struct VkFeatures2 {
    int32_t sType;
    const void* pNext;
    uint32_t features[55];  // VkPhysicalDeviceFeatures
};
struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};
struct VkSwapchainCreateInfoKHR {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint64_t surface;
    uint32_t minImageCount;
    int32_t imageFormat;
    int32_t imageColorSpace;
    uint32_t width, height;
    uint32_t imageArrayLayers;
    uint32_t imageUsage;
    int32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    int32_t preTransform;
    int32_t compositeAlpha;
    int32_t presentMode;
    uint32_t clipped;
    uint64_t oldSwapchain;
};
struct VkSwapchainLatencyCreateInfoNV {
    int32_t sType;
    const void* pNext;
    uint32_t latencyModeEnable;
};
struct VkLatencySleepModeInfoNV {
    int32_t sType;
    const void* pNext;
    uint32_t lowLatencyMode;
    uint32_t lowLatencyBoost;
    uint32_t minimumIntervalUs;
};
struct VkLatencySleepInfoNV {
    int32_t sType;
    const void* pNext;
    uint64_t signalSemaphore;
    uint64_t value;
};
struct VkSemaphoreTypeCreateInfo {
    int32_t sType;
    const void* pNext;
    int32_t semaphoreType;  // 1: timeline
    uint64_t initialValue;
};
struct VkSemaphoreCreateInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
};
struct VkSemaphoreWaitInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t semaphoreCount;
    const uint64_t* pSemaphores;
    const uint64_t* pValues;
};
struct VkPresentModeInfo {  // VkSwapchainPresentModeInfoKHR
    int32_t sType;
    const void* pNext;
    uint32_t swapchainCount;
    const int32_t* pPresentModes;
};
struct VkPresentIdKHR {
    int32_t sType;
    const void* pNext;
    uint32_t swapchainCount;
    const uint64_t* pPresentIds;
};

#ifdef _WIN64  // sizes from the Vulkan headers
static_assert(sizeof(VkDeviceCreateInfo) == 72 && sizeof(VkSwapchainCreateInfoKHR) == 104, "Vulkan layout");
static_assert(sizeof(VkLatencySleepInfoNV) == 32 && sizeof(VkSemaphoreTypeCreateInfo) == 32, "Vulkan layout");
static_assert(sizeof(VkSemaphoreWaitInfo) == 40 && sizeof(VkPresentIdKHR) == 32, "Vulkan layout");
#endif

using PFN_CreateInstance = VkResult(VKAPI*)(const VkInstanceCreateInfo*, const void*, VkHandle*);
using PFN_CreateDevice = VkResult(VKAPI*)(VkHandle, const VkDeviceCreateInfo*, const void*, VkHandle*);
using PFN_GetPhysProps = void(VKAPI*)(VkHandle, void*);
using PFN_GetFeatures2 = void(VKAPI*)(VkHandle, VkFeatures2*);
using PFN_EnumDeviceExt = VkResult(VKAPI*)(VkHandle, const char*, uint32_t*, VkExtensionProperties*);
using PFN_CreateSwapchain = VkResult(VKAPI*)(VkHandle, const VkSwapchainCreateInfoKHR*, const void*, VkSwapchainKHR*);
using PFN_DestroySwapchain = void(VKAPI*)(VkHandle, VkSwapchainKHR, const void*);
using PFN_SetSleepMode = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, const VkLatencySleepModeInfoNV*);
using PFN_OwnSleep = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, const VkLatencySleepInfoNV*);
using PFN_CreateSemaphore = VkResult(VKAPI*)(VkHandle, const VkSemaphoreCreateInfo*, const void*, uint64_t*);
using PFN_DestroySemaphore = void(VKAPI*)(VkHandle, uint64_t, const void*);
using PFN_WaitSemaphores = VkResult(VKAPI*)(VkHandle, const VkSemaphoreWaitInfo*, uint64_t);
using PFN_WaitForPresent = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, uint64_t, uint64_t);

std::atomic<uint32_t> g_inst_api{0};  // apiVersion of the last instance made, 0 unknown

// limiter_vblank or limiter_reflex on (the ini read without starting the
// session), and the layer on: creation wrappers do nothing otherwise.
bool layer_on();
bool wanted() {
    tessera::config_load();
    const tessera::Config& c = tessera::config();
    return (c.limiter_vblank || c.limiter_reflex) && layer_on();
}

// A device given present wait or Reflex (functions straight from the driver,
// never through the wrappers handed to the game).
struct VkDev {
    VkHandle device = nullptr;  // null: free slot
    PFN_WaitForPresent wait_present = nullptr;
    PFN_SetSleepMode set_sleep = nullptr;
    PFN_OwnSleep sleep = nullptr;
    PFN_WaitSemaphores wait_sem = nullptr;
    PFN_DestroySemaphore destroy_sem = nullptr;
    uint64_t sem = 0;  // timeline signalled by vkLatencySleepNV
    std::atomic<uint64_t> sem_value{0};
    std::atomic<int> reflex_timeouts{0};  // sleeps in a row that did not signal in time
    std::atomic<bool> reflex_dead{false};  // three of them: Reflex off for the device
    bool game_ids = false;                 // present ids are the game's (it enables VK_KHR_present_id)
};
// A swap chain of such a device. Only its presenting thread writes the ids.
struct VkChain {
    VkSwapchainKHR sc = 0;  // 0: free slot
    VkDev* dev = nullptr;
    int32_t mode = kModeFifo;
    bool reflex = false;     // latency mode on and sleep mode set
    uint64_t next_id = 0;    // our last present id (ours only when the game gives none)
    uint64_t last_id = 0;    // id of the chain's last present, 0 none
};
constexpr int kVkDevs = 8, kVkChains = 16;
VkDev g_vk_dev[kVkDevs];
VkChain g_vk_chain[kVkChains];
SRWLOCK g_vk_lock = SRWLOCK_INIT;
std::atomic<VkSwapchainKHR> g_vk_reflex_sc{0};  // the chain whose frame starts sleep in the driver
std::atomic<uint64_t> g_vk_reflex_seen{0};      // GetTickCount64 of its last sleep

VkDev* vk_dev(VkHandle device) {  // under g_vk_lock
    for (VkDev& d : g_vk_dev)
        if (device && d.device == device) return &d;
    return nullptr;
}
VkChain* vk_chain(VkSwapchainKHR sc) {  // under g_vk_lock
    for (VkChain& c : g_vk_chain)
        if (sc && c.sc == sc) return &c;
    return nullptr;
}

// A structure of type `st` in a pNext chain.
const VkIn* find_in(const void* chain, int32_t st) {
    for (auto* p = static_cast<const VkIn*>(chain); p; p = static_cast<const VkIn*>(p->pNext))
        if (p->sType == st) return p;
    return nullptr;
}
bool has_name(const char* const* names, uint32_t n, const char* name) {
    for (uint32_t i = 0; i < n; ++i)
        if (names && names[i] && !strcmp(names[i], name)) return true;
    return false;
}

// Pending presents of the paced chain (VkPacing::pending): ids at or below
// one already presented count as done, so the previous present's id is
// probed first, then the ones before it.
int vk_pending(void* self, const void*) {
    auto* c = static_cast<VkChain*>(self);
    if (!c->last_id || !c->dev || !c->dev->wait_present) return -1;
    for (int k = 0; k < 3; ++k) {
        if (c->last_id <= static_cast<uint64_t>(k)) return k;
        const VkResult r = c->dev->wait_present(c->dev->device, c->sc, c->last_id - k, 0);
        if (r == kSuccess) return k;
        if (r != kTimeout) return -1;
    }
    return 3;
}

// limiter_reflex at the frame start: one chain sleeps at a time, the paced
// one, or another once it has not presented for a second. True when it slept.
bool vk_reflex_frame_start(VkChain* c) {
    if (!c || !c->reflex || c->dev->reflex_dead.load(std::memory_order_relaxed)) return false;
    const uint64_t now = GetTickCount64();
    VkSwapchainKHR cur = g_vk_reflex_sc.load(std::memory_order_acquire);
    if (cur != c->sc) {
        const void* paced = tessera::limiter::primary();
        const void* self = reinterpret_cast<const void*>(static_cast<uintptr_t>(c->sc));
        const bool take = !cur || (paced == self && paced != reinterpret_cast<const void*>(static_cast<uintptr_t>(cur))) ||
                          now - g_vk_reflex_seen.load(std::memory_order_relaxed) > 1000;
        if (!take || !g_vk_reflex_sc.compare_exchange_strong(cur, c->sc)) return false;
    }
    g_vk_reflex_seen.store(now, std::memory_order_relaxed);
    VkDev* d = c->dev;
    const uint64_t v = d->sem_value.fetch_add(1, std::memory_order_relaxed) + 1;
    const VkLatencySleepInfoNV info{kStSleepInfo, nullptr, d->sem, v};
    if (d->sleep(d->device, c->sc, &info) != kSuccess) return false;
    const VkSemaphoreWaitInfo wait{kStSemaphoreWait, nullptr, 0, 1, &d->sem, &v};
    const VkResult r = d->wait_sem(d->device, &wait, 100000000ull);  // 100 ms
    if (r != kSuccess) {
        // A loading screen or a long hitch can hold one; three in a row is a
        // driver that does not signal.
        if (d->reflex_timeouts.fetch_add(1, std::memory_order_relaxed) + 1 >= 3) {
            d->reflex_dead.store(true, std::memory_order_relaxed);
            tessera::logf("vulkan: reflex sleep did not signal (%d) three times in a row; reflex off for this device", r);
        }
        return false;
    }
    d->reflex_timeouts.store(0, std::memory_order_relaxed);
    return true;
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
    const VkSwapchainKHR sc0 = info->pSwapchains[0];
    const void* chain = reinterpret_cast<const void*>(static_cast<uintptr_t>(sc0));
    // A swap chain of a device given present wait or Reflex (limiter_vblank,
    // limiter_reflex); destroying it cannot overlap its present.
    AcquireSRWLockShared(&g_vk_lock);
    VkChain* vc = vk_chain(sc0);
    ReleaseSRWLockShared(&g_vk_lock);
    const bool ids = vc && vc->dev && vc->dev->wait_present;
    tessera::VkPacing vp{vc, nullptr, false};
    uint32_t fflags = 0;  // D5: V-Sync unknown without the chain's facts
    if (vc) {
        // VK_EXT/KHR_swapchain_maintenance1 can change the mode per present.
        int32_t mode = vc->mode;
        if (const auto* pm = reinterpret_cast<const VkPresentModeInfo*>(find_in(info->pNext, kStPresentModeInfo)))
            if (pm->swapchainCount && pm->pPresentModes) mode = pm->pPresentModes[0];
        vp.tearing = mode == kModeImmediate;
        fflags = TESSERA_FRAME_SYNC_KNOWN | (mode == kModeFifo || mode == kModeFifoRelaxed ? 1u : 0u) |
                 (vp.tearing ? TESSERA_FRAME_TEARING : 0u);
        if (ids && (mode == kModeFifo || mode == kModeFifoRelaxed)) vp.pending = vk_pending;
    }
    ++t_depth;
    AcquireSRWLockExclusive(&g_ring_lock);
    const uint32_t waited = tessera::pace_before_present_any(chain, ring_for(queue), vc ? &vp : nullptr);
    ReleaseSRWLockExclusive(&g_ring_lock);
    const bool traced = tessera::pacing_trace_chain(chain);
    tessera::session_frame(waited, g_start_wait.exchange(0, std::memory_order_relaxed), fflags, traced);
    // Present ids for present wait: the game's when it gives them, else ours
    // on the first swap chain (0, no id, on the others).
    const VkPresentInfoKHR* use = info;
    VkPresentInfoKHR mine;
    VkPresentIdKHR pid;
    uint64_t id_list[8];
    uint64_t id = 0;
    if (ids) {
        if (const auto* g = reinterpret_cast<const VkPresentIdKHR*>(find_in(info->pNext, kStPresentId))) {
            id = g->swapchainCount && g->pPresentIds ? g->pPresentIds[0] : 0;
            if (id > vc->next_id) vc->next_id = id;
        } else if (!vc->dev->game_ids && info->swapchainCount <= 8) {
            for (uint32_t i = 0; i < info->swapchainCount; ++i) id_list[i] = 0;
            id = id_list[0] = ++vc->next_id;
            pid = {kStPresentId, info->pNext, info->swapchainCount, id_list};
            mine = *info;
            mine.pNext = &pid;
            use = &mine;
        }
    }
    const VkResult r = fn(queue, use);
    if (r == kSuccess || r == kSuboptimal) {
        if (id) vc->last_id = id;
        const bool slept = vk_reflex_frame_start(vc);
        AcquireSRWLockExclusive(&g_ring_lock);
        g_start_wait.store(tessera::pace_after_present_any(chain, slept ? nullptr : ring_for(queue)),
                           std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_ring_lock);
        if (traced) tessera::session_frame_start();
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
        AcquireSRWLockExclusive(&g_vk_lock);
        if (VkDev* d = vk_dev(device)) {
            for (VkChain& c : g_vk_chain)
                if (c.dev == d) {
                    VkSwapchainKHR cur = c.sc;
                    g_vk_reflex_sc.compare_exchange_strong(cur, 0);
                    c = VkChain{};
                }
            if (d->sem && d->destroy_sem) d->destroy_sem(device, d->sem, nullptr);
            d->sem = 0;
            d->device = nullptr;
        }
        ReleaseSRWLockExclusive(&g_vk_lock);
    }
    const auto fn = real<PFN_DestroyDevice>(tessera::exports::kvkDestroyDevice);
    if (fn) fn(device, allocator);
}

// ---------------------------------------------------------------------------
// Instance, device and swap chain creation (limiter_vblank, limiter_reflex).

extern "C" VkResult VKAPI Tessera_vkCreateInstance(const VkInstanceCreateInfo* ci, const void* alloc, VkHandle* out) {
    const auto fn = real<PFN_CreateInstance>(tessera::exports::kvkCreateInstance);
    if (!fn) return -3;  // VK_ERROR_INITIALIZATION_FAILED
    const VkResult r = fn(ci, alloc, out);
    if (r == kSuccess && ci) {
        const uint32_t api = ci->pApplicationInfo ? ci->pApplicationInfo->apiVersion : 0;
        g_inst_api.store(api ? api : (1u << 22), std::memory_order_relaxed);
    }
    return r;
}

namespace {
// What vkCreateDevice adds for one device.
struct DevicePlan {
    const char* ext[5];
    int n_ext = 0;
    void add(const char* name) {
        for (int i = 0; i < n_ext; ++i)
            if (!strcmp(ext[i], name)) return;
        ext[n_ext++] = name;
    }
    VkFeatureBool timeline{kStTimelineFeatures, nullptr, 1};
    VkFeatureBool present_id{kStPresentIdFeatures, nullptr, 1};
    VkFeatureBool present_wait{kStPresentWaitFeatures, nullptr, 1};
    bool add_timeline = false, add_present_id = false, add_present_wait = false;
    bool reflex = false, wait = false;
    bool game_ids = false;  // the game enables VK_KHR_present_id itself: its ids only
};

bool plan_device(VkHandle phys, const VkDeviceCreateInfo* ci, DevicePlan& p) {
    const tessera::Config& cfg = tessera::config();
    const uint32_t inst = g_inst_api.load(std::memory_order_relaxed);
    if (inst < kApi11) {
        tessera::logf("vulkan: limiter_vblank/limiter_reflex need a Vulkan 1.1 instance; left out");
        return false;
    }
    const auto props_fn = real<PFN_GetPhysProps>(tessera::exports::kvkGetPhysicalDeviceProperties);
    const auto feat_fn = real<PFN_GetFeatures2>(tessera::exports::kvkGetPhysicalDeviceFeatures2);
    const auto enum_fn = real<PFN_EnumDeviceExt>(tessera::exports::kvkEnumerateDeviceExtensionProperties);
    if (!props_fn || !feat_fn || !enum_fn) return false;
    alignas(8) uint8_t props[1024] = {};  // VkPhysicalDeviceProperties (824 bytes); apiVersion first
    props_fn(phys, props);
    uint32_t dev_api;
    memcpy(&dev_api, props, sizeof dev_api);
    const uint32_t eff = dev_api < inst ? dev_api : inst;
    uint32_t n = 0;
    if (enum_fn(phys, nullptr, &n, nullptr) != kSuccess || !n) return false;
    auto* list = static_cast<VkExtensionProperties*>(HeapAlloc(GetProcessHeap(), 0, n * sizeof(VkExtensionProperties)));
    if (!list) return false;
    if (enum_fn(phys, nullptr, &n, list) < 0) n = 0;
    auto has = [&](const char* name) {
        for (uint32_t i = 0; i < n; ++i)
            if (!strcmp(list[i].extensionName, name)) return true;
        return false;
    };
    auto on = [&](const char* name) { return has_name(ci->ppEnabledExtensionNames, ci->enabledExtensionCount, name); };
    // A device without swap chains (compute, video, a probe) presents nothing.
    if (!on("VK_KHR_swapchain")) {
        HeapFree(GetProcessHeap(), 0, list);
        return false;
    }
    const bool has_ll2 = has("VK_NV_low_latency2"), has_tl_ext = has("VK_KHR_timeline_semaphore");
    const bool has_id = has("VK_KHR_present_id"), has_wait = has("VK_KHR_present_wait");
    const bool game_ll2 = on("VK_NV_low_latency2");
    // What the device supports (only structures of extensions it has).
    VkFeatureBool tl{kStTimelineFeatures, nullptr, 0}, id{kStPresentIdFeatures, nullptr, 0}, wt{kStPresentWaitFeatures, nullptr, 0};
    VkFeatures2 f2{kStFeatures2, nullptr, {}};
    const void* head = nullptr;
    if (eff >= kApi12 || has_tl_ext) { tl.pNext = head; head = &tl; }
    if (has_id) { id.pNext = head; head = &id; }
    if (has_wait) { wt.pNext = head; head = &wt; }
    f2.pNext = head;
    feat_fn(phys, &f2);
    HeapFree(GetProcessHeap(), 0, list);

    // Reflex: the extension, and timeline semaphores turned on.
    // VK_NV_low_latency2 depends on VK_KHR_present_id as well.
    if (cfg.limiter_reflex && has_ll2 && has_id && !game_ll2 && tl.value) {
        const auto* v12 = reinterpret_cast<const VkVulkan12Features*>(find_in(ci->pNext, kStVulkan12Features));
        const auto* gtl = reinterpret_cast<const VkFeatureBool*>(find_in(ci->pNext, kStTimelineFeatures));
        bool ok = true;
        if (v12) ok = v12->b[37] != 0;
        else if (gtl) ok = gtl->value != 0;
        else p.add_timeline = true;
        if (ok && eff < kApi12 && !on("VK_KHR_timeline_semaphore")) {
            if (has_tl_ext) p.add("VK_KHR_timeline_semaphore");
            else ok = false;
        }
        if (ok) {
            if (!on("VK_KHR_present_id")) p.add("VK_KHR_present_id");
            p.add("VK_NV_low_latency2");
            p.reflex = true;
        } else {
            p.add_timeline = false;
            tessera::logf("vulkan: reflex left out (the game turns timeline semaphores off)");
        }
    } else if (cfg.limiter_reflex) {
        tessera::logf(game_ll2 ? "vulkan: the game enables VK_NV_low_latency2 itself (it owns reflex)"
                               : "vulkan: reflex not available (no VK_NV_low_latency2 with VK_KHR_present_id)");
    }
    // Present wait: both extensions and both features.
    if (cfg.limiter_vblank && has_id && has_wait && id.value && wt.value) {
        const auto* gid = reinterpret_cast<const VkFeatureBool*>(find_in(ci->pNext, kStPresentIdFeatures));
        const auto* gwt = reinterpret_cast<const VkFeatureBool*>(find_in(ci->pNext, kStPresentWaitFeatures));
        const bool id_on = on("VK_KHR_present_id"), wait_on = on("VK_KHR_present_wait");
        // A game that turns either off keeps it off; one that enables the
        // extension without the feature structure has the feature off.
        const bool ok = (!gid || gid->value) && (!gwt || gwt->value) && !(id_on && !gid) && !(wait_on && !gwt);
        if (ok) {
            if (!id_on) p.add("VK_KHR_present_id");
            if (!wait_on) p.add("VK_KHR_present_wait");
            p.game_ids = id_on;
            p.add_present_id = !gid;
            p.add_present_wait = !gwt;
            p.wait = true;
        } else {
            tessera::logf("vulkan: present wait left out (the game turns it off)");
        }
    } else if (cfg.limiter_vblank) {
        tessera::logf("vulkan: present wait not available (no vblank lock; scan line sync still works)");
    }
    return p.reflex || p.wait;
}

// Records the device and the driver functions it needs.
void track_device(VkHandle device, const DevicePlan& p) {
    const auto gdpa = real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr);
    if (!gdpa) return;
    auto get = [&](const char* name) { return gdpa(device, name); };
    VkDev* slot = nullptr;
    AcquireSRWLockExclusive(&g_vk_lock);
    for (VkDev& d : g_vk_dev)
        if (!d.device) {
            slot = &d;
            break;
        }
    if (slot) {
        slot->wait_present = p.wait ? reinterpret_cast<PFN_WaitForPresent>(get("vkWaitForPresentKHR")) : nullptr;
        slot->set_sleep = nullptr;
        slot->sleep = nullptr;
        slot->sem = 0;
        slot->sem_value.store(0, std::memory_order_relaxed);
        slot->reflex_dead.store(false, std::memory_order_relaxed);
        slot->reflex_timeouts.store(0, std::memory_order_relaxed);
        slot->game_ids = p.game_ids;
        if (p.reflex) {
            const auto create = reinterpret_cast<PFN_CreateSemaphore>(get("vkCreateSemaphore"));
            auto wait = reinterpret_cast<PFN_WaitSemaphores>(get("vkWaitSemaphores"));
            if (!wait) wait = reinterpret_cast<PFN_WaitSemaphores>(get("vkWaitSemaphoresKHR"));
            slot->destroy_sem = reinterpret_cast<PFN_DestroySemaphore>(get("vkDestroySemaphore"));
            slot->set_sleep = reinterpret_cast<PFN_SetSleepMode>(get("vkSetLatencySleepModeNV"));
            slot->sleep = reinterpret_cast<PFN_OwnSleep>(get("vkLatencySleepNV"));
            slot->wait_sem = wait;
            const VkSemaphoreTypeCreateInfo type{kStSemaphoreType, nullptr, 1, 0};
            const VkSemaphoreCreateInfo sci{kStSemaphoreCreate, &type, 0};
            if (!create || !wait || !slot->destroy_sem || !slot->set_sleep || !slot->sleep ||
                create(device, &sci, nullptr, &slot->sem) != kSuccess) {
                slot->sem = 0;
                slot->set_sleep = nullptr;
                tessera::logf("vulkan: reflex not available (driver functions or semaphore missing)");
            }
        }
        slot->device = device;
    }
    ReleaseSRWLockExclusive(&g_vk_lock);
    tessera::logf("vulkan: device with%s%s", p.wait ? " present wait" : "", slot && slot->set_sleep ? " reflex" : "");
}
}  // namespace

extern "C" VkResult VKAPI Tessera_vkCreateDevice(VkHandle phys, const VkDeviceCreateInfo* ci, const void* alloc,
                                                 VkHandle* out) {
    const auto fn = real<PFN_CreateDevice>(tessera::exports::kvkCreateDevice);
    if (!fn) return kDeviceLost;
    if (!ci || !out || !wanted()) return fn(phys, ci, alloc, out);
    DevicePlan p;
    if (!plan_device(phys, ci, p)) return fn(phys, ci, alloc, out);
    const uint32_t n = ci->enabledExtensionCount + p.n_ext;
    auto* names = static_cast<const char**>(HeapAlloc(GetProcessHeap(), 0, n * sizeof(const char*)));
    if (!names) return fn(phys, ci, alloc, out);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) names[i] = ci->ppEnabledExtensionNames[i];
    for (int i = 0; i < p.n_ext; ++i) names[ci->enabledExtensionCount + i] = p.ext[i];
    VkDeviceCreateInfo mine = *ci;
    mine.enabledExtensionCount = n;
    mine.ppEnabledExtensionNames = names;
    const void* head = ci->pNext;
    if (p.add_timeline) { p.timeline.pNext = head; head = &p.timeline; }
    if (p.add_present_id) { p.present_id.pNext = head; head = &p.present_id; }
    if (p.add_present_wait) { p.present_wait.pNext = head; head = &p.present_wait; }
    mine.pNext = head;
    VkResult r = fn(phys, &mine, alloc, out);
    HeapFree(GetProcessHeap(), 0, names);
    if (r != kSuccess) {
        tessera::logf("vulkan: device creation failed with the additions (%d); made as the game asked", r);
        return fn(phys, ci, alloc, out);
    }
    track_device(*out, p);
    return r;
}

// Every swap chain is recorded with limiter_vblank (its present mode tells
// scan line sync apart), with present wait and Reflex when its device has
// them. A swap chain the driver refuses with latency mode on is made again
// without it.
extern "C" VkResult VKAPI Tessera_vkCreateSwapchainKHR(VkHandle device, const VkSwapchainCreateInfoKHR* ci,
                                                       const void* alloc, VkSwapchainKHR* out) {
    const auto fn = real<PFN_CreateSwapchain>(tessera::exports::kvkCreateSwapchainKHR);
    if (!fn) return kDeviceLost;
    if (!ci || !out || !wanted()) return fn(device, ci, alloc, out);
    AcquireSRWLockShared(&g_vk_lock);
    VkDev* d = vk_dev(device);
    ReleaseSRWLockShared(&g_vk_lock);
    if (!d && !tessera::config().limiter_vblank) return fn(device, ci, alloc, out);
    bool reflex = d && d->set_sleep && !find_in(ci->pNext, kStSwapchainLatency);
    VkSwapchainLatencyCreateInfoNV latency{kStSwapchainLatency, ci->pNext, 1};
    VkSwapchainCreateInfoKHR mine = *ci;
    if (reflex) mine.pNext = &latency;
    VkResult r = fn(device, &mine, alloc, out);
    if (r != kSuccess && reflex) {
        tessera::logf("vulkan: swap chain refused with latency mode on (%d); made without reflex", r);
        reflex = false;
        r = fn(device, ci, alloc, out);
    }
    if (r != kSuccess) return r;
    bool slept = false;
    if (reflex) {
        const VkLatencySleepModeInfoNV mode{kStSleepMode, nullptr, 1, 1, 0};
        slept = d->set_sleep(device, *out, &mode) == kSuccess;
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed))
            tessera::logf(slept ? "vulkan: reflex injected (low latency mode and boost, no interval of its own)"
                                : "vulkan: reflex not available (vkSetLatencySleepModeNV failed)");
    }
    AcquireSRWLockExclusive(&g_vk_lock);
    for (VkChain& c : g_vk_chain)
        if (!c.sc) {
            c.dev = d;
            c.mode = ci->presentMode;
            c.reflex = slept;
            c.next_id = c.last_id = 0;
            c.sc = *out;
            break;
        }
    ReleaseSRWLockExclusive(&g_vk_lock);
    return r;
}

extern "C" void VKAPI Tessera_vkDestroySwapchainKHR(VkHandle device, VkSwapchainKHR sc, const void* alloc) {
    if (sc) {
        AcquireSRWLockExclusive(&g_vk_lock);
        if (VkChain* c = vk_chain(sc)) *c = VkChain{};
        ReleaseSRWLockExclusive(&g_vk_lock);
        VkSwapchainKHR cur = sc;
        g_vk_reflex_sc.compare_exchange_strong(cur, 0);
    }
    const auto fn = real<PFN_DestroySwapchain>(tessera::exports::kvkDestroySwapchainKHR);
    if (fn) fn(device, sc, alloc);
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
    if (!strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateInstance);
    if (!strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateDevice);
    if (!strcmp(name, "vkCreateSwapchainKHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateSwapchainKHR);
    if (!strcmp(name, "vkDestroySwapchainKHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkDestroySwapchainKHR);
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
