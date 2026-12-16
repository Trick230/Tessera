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
#include "overlay.h"
#include "pacing.h"
#include "session.h"
#include "host.h"
#include "vk_upscale.h"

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
    uint32_t family;  // UINT32_MAX unknown
};
constexpr int kMaxQueues = 64;
QueueOwner g_queues[kMaxQueues];
SRWLOCK g_queue_lock = SRWLOCK_INIT;

void queue_record(VkHandle device, VkHandle queue, uint32_t family) {
    if (!device || !queue) return;
    AcquireSRWLockExclusive(&g_queue_lock);
    QueueOwner* free_slot = nullptr;
    bool known = false;
    for (QueueOwner& q : g_queues) {
        if (q.queue == queue) {
            q.device = device;
            q.family = family;
            known = true;
            break;
        }
        if (!q.queue && !free_slot) free_slot = &q;
    }
    if (!known && free_slot) *free_slot = {queue, device, family};
    ReleaseSRWLockExclusive(&g_queue_lock);
}

#ifdef TESSERA_VULKAN_LAYER
uint32_t queue_family(VkHandle queue) {
    uint32_t f = UINT32_MAX;
    AcquireSRWLockShared(&g_queue_lock);
    for (const QueueOwner& q : g_queues)
        if (q.queue == queue) {
            f = q.family;
            break;
        }
    ReleaseSRWLockShared(&g_queue_lock);
    return f;
}
#endif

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
std::atomic<bool> g_game_sleep{false};  // the game (or DXVK for it) calls vkLatencySleepNV: its own Reflex
[[maybe_unused]] std::atomic<uint32_t> g_paced_vendor{0};  // PCI vendor of the paced device (layer), 0 unknown
std::atomic<int> g_pace{0};  // 0 not asked, 1 we pace, 2 pass through (host.h)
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
    uint32_t extra = 0;      // images added for the layer's present thread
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


// Under DXVK (the snap, pacing.h): when each present of the paced chain
// reached the screen, from present wait, on a thread of its own (the wait
// blocks; never on DXVK's). It tells the snap of a frame shown late and gives
// the OSD the display's own times. A V-Sync (FIFO) chain with present ids only.
struct ShowItem {
    VkSwapchainKHR sc;
    uint64_t id;
    uint32_t count;   // our running present count of the chain
    int64_t expect;   // the blank it was due on
};
constexpr uint32_t kShow = 16;
ShowItem g_show[kShow];
std::atomic<uint32_t> g_show_put{0};
HANDLE g_show_sem = nullptr;
INIT_ONCE g_show_once = INIT_ONCE_STATIC_INIT;
uint32_t g_show_count = 0;                 // present thread (g_ring_lock)
std::atomic<uint32_t> g_shown_count{0};    // the last present seen on screen
std::atomic<int64_t> g_shown_qpc{0};       // when
std::atomic<uint32_t> g_shown_refresh{0};  // on which refresh

DWORD WINAPI show_main(void*) {
    uint32_t get = 0;
    for (;;) {
        WaitForSingleObject(g_show_sem, INFINITE);
        const uint32_t put = g_show_put.load(std::memory_order_acquire);
        if (put - get > kShow) get = put - kShow;  // fell behind: the newest only
        for (; get != put; ++get) {
            const ShowItem it = g_show[get % kShow];
            // The chain cannot be destroyed while it is waited on (the destroy
            // takes the lock exclusively); a wait is bounded to 50 ms.
            AcquireSRWLockShared(&g_vk_lock);
            const VkChain* c = vk_chain(it.sc);
            const VkResult r = c && c->dev && c->dev->wait_present
                                   ? c->dev->wait_present(c->dev->device, it.sc, it.id, 50000000ull)
                                   : kTimeout;
            ReleaseSRWLockShared(&g_vk_lock);
            if (r != kSuccess) continue;
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            int64_t blank = q.QuadPart;
            const uint32_t refresh = tessera::pace_snap_shown(q.QuadPart, it.expect, &blank);
            g_shown_qpc.store(blank, std::memory_order_relaxed);
            g_shown_refresh.store(refresh, std::memory_order_relaxed);
            g_shown_count.store(it.count, std::memory_order_release);
        }
    }
}

BOOL CALLBACK show_start(PINIT_ONCE, void*, void**) {
    g_show_sem = CreateSemaphoreW(nullptr, 0, 0x7fffffff, nullptr);
    if (!g_show_sem) return TRUE;
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, show_main, nullptr, 0, nullptr)) {
        CloseHandle(t);
    } else {
        CloseHandle(g_show_sem);
        g_show_sem = nullptr;
    }
    return TRUE;
}

// After a successful present of the paced chain (g_ring_lock held): queue it
// for the waiter and give the OSD what reached the screen so far. `expect`:
// the blank it is due on (pace_snap_expected right after its plan).
void show_after_present(VkSwapchainKHR sc, uint64_t id, bool osd, int64_t expect) {
    InitOnceExecuteOnce(&g_show_once, show_start, nullptr, nullptr);
    if (!g_show_sem) return;
    const uint32_t count = ++g_show_count;
    const uint32_t put = g_show_put.load(std::memory_order_relaxed);
    g_show[put % kShow] = {sc, id, count, expect};
    g_show_put.store(put + 1, std::memory_order_release);
    ReleaseSemaphore(g_show_sem, 1, nullptr);
    if (osd) {
        const uint32_t shown = g_shown_count.load(std::memory_order_acquire);
        tessera::overlay::display_stats(count, shown, g_shown_qpc.load(std::memory_order_relaxed),
                                        g_shown_refresh.load(std::memory_order_relaxed), false);
    }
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

// ---------------------------------------------------------------------------
// Under DXVK (vk_present_thread): the paced chain's present goes to a thread
// of ours that waits for its point on the refresh grid and presents, so
// DXVK's submit thread never waits inside vkQueuePresentKHR (a wait there held
// back the next frame's submissions for as long as it lasted, so a wider
// margin bought nothing; FF7R 2026-12-08). The queue is then used from two
// threads: the layer's submits, wait-idles and presents all take
// g_submit_lock. A present's result reaches the game with its next present;
// swap chain and device teardown and the wait-idle calls first let the queued
// presents go. Only plain presents are queued: one swap chain, known pNext
// structures (present id, present mode, present fence), few semaphores.
constexpr int32_t kStPresentInfo = 1000001001, kStPresentFenceInfo = 1000275001;
struct VkPresentFenceInfo {  // VkSwapchainPresentFenceInfoKHR
    int32_t sType;
    const void* pNext;
    uint32_t swapchainCount;
    const VkFence* pFences;
};
SRWLOCK g_submit_lock = SRWLOCK_INIT;
constexpr uint32_t kAsyncSems = 8, kAsyncSlots = 4, kAsyncQueued = 2;
struct AsyncPresent {
    VkHandle queue;
    VkSwapchainKHR sc;
    uint32_t image;
    uint32_t sem_count;
    uint64_t sems[kAsyncSems];
    uint64_t id;  // present id to attach, 0 none
    int32_t mode;
    VkFence fence;
    bool has_mode, has_fence;
    bool traced, osd, show;
    uint32_t fflags;
    int64_t target, arrived;  // release point (0: none) and when the present came
    int64_t expect;           // the blank it is due on (pace_snap_expected after its plan)
    const void* chain;
    VkChain* vc;
};
AsyncPresent g_async[kAsyncSlots];
uint32_t g_async_put = 0, g_async_done = 0;  // under g_async_lock
SRWLOCK g_async_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_async_cv = CONDITION_VARIABLE_INIT;
std::atomic<VkResult> g_async_result{kSuccess};  // first unreported non-success
[[maybe_unused]] INIT_ONCE g_async_once = INIT_ONCE_STATIC_INIT;
[[maybe_unused]] bool g_async_ok = false;
// The layer's own queue for its presents (vkCreateDevice adds it to the game's
// graphics family when the family has one to spare): on DXVK's queue a present
// waits behind the next frame's work DXVK already submitted, and for DXVK's
// submits to finish (queue access is externally synchronized).
std::atomic<VkHandle> g_own_queue{nullptr};
uint32_t g_own_family = UINT32_MAX;

// The present thread needs the own queue in the family `queue` presents from:
// on the game's queue its presents wait behind the next frame (measured worse
// than waiting in DXVK's present). A family with one queue (common on AMD)
// keeps the synchronous path.
[[maybe_unused]] bool own_queue_for(VkHandle queue) {
    if (!g_own_queue.load(std::memory_order_acquire)) return false;
    uint32_t family = UINT32_MAX;
    AcquireSRWLockShared(&g_queue_lock);
    for (const QueueOwner& q : g_queues)
        if (q.queue == queue) family = q.family;
    ReleaseSRWLockShared(&g_queue_lock);
    return family == g_own_family;
}
// The game's present copied, or false when it is not a plain one.
[[maybe_unused]] bool async_copy(const VkPresentInfoKHR* info, uint64_t osd_sem, AsyncPresent& a) {
    if (info->swapchainCount != 1 || !info->pImageIndices) return false;
    if (info->waitSemaphoreCount + (osd_sem ? 1 : 0) > kAsyncSems) return false;
    for (auto* p = static_cast<const VkIn*>(info->pNext); p; p = static_cast<const VkIn*>(p->pNext)) {
        if (p->sType == kStPresentId) {
            const auto* g = reinterpret_cast<const VkPresentIdKHR*>(p);
            if (g->swapchainCount != 1) return false;
            a.id = g->pPresentIds ? g->pPresentIds[0] : 0;
        } else if (p->sType == kStPresentModeInfo) {
            const auto* m = reinterpret_cast<const VkPresentModeInfo*>(p);
            if (m->swapchainCount != 1 || !m->pPresentModes) return false;
            a.has_mode = true;
            a.mode = m->pPresentModes[0];
        } else if (p->sType == kStPresentFenceInfo) {
            const auto* f = reinterpret_cast<const VkPresentFenceInfo*>(p);
            if (f->swapchainCount != 1 || !f->pFences) return false;
            a.has_fence = true;
            a.fence = f->pFences[0];
        } else {
            return false;
        }
    }
    a.sc = info->pSwapchains[0];
    a.image = info->pImageIndices[0];
    // With the box, the present waits for our copy instead of the game's semaphores.
    a.sem_count = osd_sem ? 1 : info->waitSemaphoreCount;
    if (osd_sem) a.sems[0] = osd_sem;
    else
        for (uint32_t i = 0; i < info->waitSemaphoreCount; ++i) a.sems[i] = info->pWaitSemaphores[i];
    return true;
}

void async_run(const AsyncPresent& a) {
    const uint32_t waited = tessera::pace_snap_wait(a.target, a.arrived);
    AcquireSRWLockExclusive(&g_ring_lock);
    tessera::pace_snap_osd(a.chain, a.target, waited);
    ReleaseSRWLockExclusive(&g_ring_lock);
    const uint64_t index =
        tessera::session_frame(waited, g_start_wait.exchange(0, std::memory_order_relaxed), a.fflags, a.traced);
    if (a.osd) {
        // The overlay's state is shared with the OSD draw on DXVK's thread (vk_osd_draw).
        AcquireSRWLockExclusive(&g_ring_lock);
        tessera::overlay::present_mark(index, a.fflags, false);
        ReleaseSRWLockExclusive(&g_ring_lock);
    }
    const void* next = nullptr;
    VkPresentFenceInfo pf;
    VkPresentModeInfo pm;
    VkPresentIdKHR pid;
    if (a.has_fence) {
        pf = {kStPresentFenceInfo, next, 1, &a.fence};
        next = &pf;
    }
    if (a.has_mode) {
        pm = {kStPresentModeInfo, next, 1, &a.mode};
        next = &pm;
    }
    if (a.id) {
        pid = {kStPresentId, next, 1, &a.id};
        next = &pid;
    }
    VkResult one = kSuccess;
    const VkPresentInfoKHR pi{kStPresentInfo, next, a.sem_count, a.sems, 1, &a.sc, &a.image, &one};
    const PFN_QueuePresent fn = present_target();
    VkHandle own = g_own_queue.load(std::memory_order_acquire);
    if (own) {
        uint32_t family = UINT32_MAX;
        AcquireSRWLockShared(&g_queue_lock);
        for (const QueueOwner& q : g_queues)
            if (q.queue == a.queue) family = q.family;
        ReleaseSRWLockShared(&g_queue_lock);
        if (family != g_own_family) own = nullptr;
    }
    if (!own) AcquireSRWLockExclusive(&g_submit_lock);
    ++t_depth;
    const VkResult r = fn ? fn(own ? own : a.queue, &pi) : kDeviceLost;
    --t_depth;
    if (!own) ReleaseSRWLockExclusive(&g_submit_lock);
    if (r == kSuccess || r == kSuboptimal) {
        if (a.id) a.vc->last_id = a.id;
        AcquireSRWLockExclusive(&g_ring_lock);
        if (a.show) show_after_present(a.sc, a.id, a.osd, a.expect);
        g_start_wait.store(tessera::pace_after_present_any(a.chain, ring_for(a.queue)), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_ring_lock);
        if (a.traced) tessera::session_frame_start();
    }
    if (r != kSuccess) {
        VkResult none = kSuccess;
        g_async_result.compare_exchange_strong(none, r, std::memory_order_relaxed);
    }
}

DWORD WINAPI async_main(void*) {
    // On time at the grid point: the wait ends in a spin, the wake-up must not queue behind the game.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        AcquireSRWLockExclusive(&g_async_lock);
        while (g_async_done == g_async_put) SleepConditionVariableSRW(&g_async_cv, &g_async_lock, INFINITE, 0);
        const AsyncPresent a = g_async[g_async_done % kAsyncSlots];
        ReleaseSRWLockExclusive(&g_async_lock);
        async_run(a);
        AcquireSRWLockExclusive(&g_async_lock);
        ++g_async_done;
        ReleaseSRWLockExclusive(&g_async_lock);
        WakeAllConditionVariable(&g_async_cv);
    }
}

[[maybe_unused]] BOOL CALLBACK async_start(PINIT_ONCE, void*, void**) {
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, async_main, nullptr, 0, nullptr)) {
        CloseHandle(t);
        g_async_ok = true;
        tessera::logf("vulkan layer: presents from its own thread (DXVK's submit thread never waits)");
    }
    return TRUE;
}

// A call that needs `sc`'s queued presents made: the driver serializes calls
// on a swap chain, so a vkWaitForPresentKHR for a queued present, or an
// acquire with no free image (the one it needs waits in our queue), would hold
// our present until it timed out (DXVK's frame thread: ~110 ms a frame).
// Waits here until at most `allowed` of them (all up to `id`; UINT64_MAX: any)
// are left, within `timeout` (ns; updated to what is left). False: timed out.
[[maybe_unused]] bool async_wait_queued(VkSwapchainKHR sc, uint64_t id, uint32_t allowed, uint64_t& timeout) {
    const ULONGLONG start = GetTickCount64();
    AcquireSRWLockExclusive(&g_async_lock);
    bool ok = true;
    for (;;) {
        uint32_t pending = 0;
        for (uint32_t i = g_async_done; i != g_async_put; ++i) {
            const AsyncPresent& a = g_async[i % kAsyncSlots];
            if (a.sc == sc && (id == UINT64_MAX || (a.id && a.id <= id))) ++pending;
        }
        if (pending <= allowed) break;
        const uint64_t spent_ns = (GetTickCount64() - start) * 1000000ull;
        if (spent_ns >= timeout) {
            ok = false;
            break;
        }
        const uint64_t left_ms = (timeout - spent_ns) / 1000000ull + 1;
        SleepConditionVariableSRW(&g_async_cv, &g_async_lock, left_ms > 0xFFFFFFF0ull ? INFINITE : static_cast<DWORD>(left_ms), 0);
    }
    ReleaseSRWLockExclusive(&g_async_lock);
    if (ok && timeout != UINT64_MAX) {
        const uint64_t spent_ns = (GetTickCount64() - start) * 1000000ull;
        timeout = spent_ns >= timeout ? 0 : timeout - spent_ns;
    }
    return ok;
}

// Until every queued present was made. Never on the present thread itself.
void async_flush() {
    AcquireSRWLockExclusive(&g_async_lock);
    while (g_async_done != g_async_put) SleepConditionVariableSRW(&g_async_cv, &g_async_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_async_lock);
}

[[maybe_unused]] void async_queue(const AsyncPresent& a) {
    AcquireSRWLockExclusive(&g_async_lock);
    // A frame or two ahead at most: beyond that the game waits, as it would in the driver.
    while (g_async_put - g_async_done >= kAsyncQueued) SleepConditionVariableSRW(&g_async_cv, &g_async_lock, INFINITE, 0);
    g_async[g_async_put % kAsyncSlots] = a;
    ++g_async_put;
    ReleaseSRWLockExclusive(&g_async_lock);
    WakeAllConditionVariable(&g_async_cv);
}
}  // namespace

extern "C" VkResult VKAPI Tessera_vkQueuePresentKHR(VkHandle queue, const VkPresentInfoKHR* info);
static uint64_t vk_osd_draw(VkHandle queue, const VkPresentInfoKHR* info);
static void vk_osd_forget_device(VkHandle device);
extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetDeviceProcAddr(VkHandle device, const char* name);
extern "C" void VKAPI Tessera_vkGetDeviceQueue(VkHandle device, uint32_t family, uint32_t index, VkHandle* queue);
extern "C" void VKAPI Tessera_vkGetDeviceQueue2(VkHandle device, const void* info, VkHandle* queue);
extern "C" void VKAPI Tessera_vkDestroyDevice(VkHandle device, const void* allocator);
#ifdef TESSERA_VULKAN_LAYER
static void layer_device_gone(VkHandle device);
#endif

extern "C" VkResult VKAPI Tessera_vkQueuePresentKHR(VkHandle queue, const VkPresentInfoKHR* info) {
    const PFN_QueuePresent fn = present_target();
    if (!fn) return kDeviceLost;  // a valid vkQueuePresentKHR error
    const bool frame = t_depth == 0 && info && info->swapchainCount && info->pSwapchains && layer_on();
    if (!frame) return fn(queue, info);
    // Under DXVK the Tessera D3D11 layer steps aside; elsewhere in its process it
    // keeps pacing and we pass through (host.h). Its answer never changes.
    int pace = g_pace.load(std::memory_order_acquire);
    if (!pace) {
        pace = tessera::session_take_frames() ? 1 : 2;
        g_pace.store(pace, std::memory_order_release);
    }
    if (!g_logged.exchange(true, std::memory_order_relaxed))
        tessera::logf("vulkan: present hooked%s", pace == 2 ? " (passing through: the D3D11 layer paces)" : "");
    if (pace == 2) return fn(queue, info);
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
    // D6: the box goes into the image before the limiter's wait; the present
    // then waits for our copy instead of the game's semaphores.
    const bool osd = tessera::config().osd && tessera::pacing_main_chain(chain);
    AcquireSRWLockExclusive(&g_submit_lock);
    const uint64_t osd_sem = osd ? vk_osd_draw(queue, info) : 0;
    ReleaseSRWLockExclusive(&g_submit_lock);
    // Under DXVK the D3D11 layer paces the game thread; here only the snap to the display.
    const bool snap = tessera::session_has_host();
#ifdef TESSERA_VULKAN_LAYER
    // Not with injected Reflex: its sleep follows a present already made. Not with the game's own
    // Reflex either (it owns that timing), nor off NVIDIA (the thread relies on its driver
    // serializing calls on a swap chain).
    bool async = snap && vc && !vc->reflex && tessera::config().vk_present_thread && tessera::pacing_main_chain(chain) &&
                 own_queue_for(queue);
    if (async && g_game_sleep.load(std::memory_order_relaxed)) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.load(std::memory_order_relaxed) && !s_logged.exchange(true))
            tessera::logf("vulkan layer: the game has its own Reflex; presents stay on its thread");
        async = false;
    }
    if (async && g_paced_vendor.load(std::memory_order_relaxed) != 0x10DE) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.load(std::memory_order_relaxed) && !s_logged.exchange(true))
            tessera::logf("vulkan layer: GPU vendor 0x%x is not NVIDIA; presents stay on the game's thread",
                          g_paced_vendor.load(std::memory_order_relaxed));
        async = false;
    }
    if (async) {
        InitOnceExecuteOnce(&g_async_once, async_start, nullptr, nullptr);
        AsyncPresent a{};
        if (g_async_ok && async_copy(info, osd_sem, a)) {
            if (ids) {
                if (a.id && a.id > vc->next_id) vc->next_id = a.id;
                else if (!a.id && !vc->dev->game_ids) a.id = ++vc->next_id;
            }
            a.queue = queue;
            a.traced = tessera::pacing_trace_chain(chain);
            a.osd = osd;
            a.show = a.id && vp.pending;
            a.fflags = fflags;
            a.chain = chain;
            a.vc = vc;
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            a.arrived = q.QuadPart;
            AcquireSRWLockExclusive(&g_ring_lock);
            a.target = tessera::pace_snap_plan(chain, &vp, q.QuadPart);
            a.expect = tessera::pace_snap_expected();
            ReleaseSRWLockExclusive(&g_ring_lock);
            async_queue(a);
            const VkResult r = g_async_result.exchange(kSuccess, std::memory_order_relaxed);
            if (info->pResults) info->pResults[0] = r;
            --t_depth;
            return r;
        }
    }
    // A present that could not be queued goes after the queued ones.
    if (g_async_ok) async_flush();
#endif
    AcquireSRWLockExclusive(&g_ring_lock);
    const uint32_t waited = snap
                                ? tessera::pace_snap_any(chain, vc ? &vp : nullptr)
                                : tessera::pace_before_present_any(chain, ring_for(queue), vc ? &vp : nullptr);
    ReleaseSRWLockExclusive(&g_ring_lock);
    const bool traced = tessera::pacing_trace_chain(chain);
    const uint64_t index = tessera::session_frame(waited, g_start_wait.exchange(0, std::memory_order_relaxed), fflags, traced);
    if (osd) tessera::overlay::present_mark(index, fflags, false);  // after the limiter; no GPU finish on Vulkan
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
    VkPresentInfoKHR with_osd;
    if (osd_sem) {
        with_osd = *use;
        with_osd.waitSemaphoreCount = 1;
        with_osd.pWaitSemaphores = &osd_sem;
        use = &with_osd;
    }
    AcquireSRWLockExclusive(&g_submit_lock);
    const VkResult r = fn(queue, use);
    ReleaseSRWLockExclusive(&g_submit_lock);
    if (r == kSuccess || r == kSuboptimal) {
        if (id) vc->last_id = id;
        vk_reflex_frame_start(vc);  // the GPU hold stays: injected Reflex alone did not stop frames queueing
        AcquireSRWLockExclusive(&g_ring_lock);
        // The snap's V-Sync chain: when this present reaches the screen.
        if (snap && id && vp.pending && tessera::pacing_main_chain(chain)) show_after_present(sc0, id, osd, tessera::pace_snap_expected());
        g_start_wait.store(tessera::pace_after_present_any(chain, ring_for(queue)),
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
    if (queue) queue_record(device, *queue, family);
}

extern "C" void VKAPI Tessera_vkGetDeviceQueue2(VkHandle device, const void* info, VkHandle* queue) {
    const auto fn = real<PFN_GetDeviceQueue2>(tessera::exports::kvkGetDeviceQueue2);
    if (!fn) return;
    fn(device, info, queue);
    // VkDeviceQueueInfo2: sType, pNext, flags, queueFamilyIndex, queueIndex.
    struct Info2 {
        int32_t sType;
        const void* pNext;
        uint32_t flags, family, index;
    };
    if (queue) queue_record(device, *queue, info ? static_cast<const Info2*>(info)->family : UINT32_MAX);
}

static void forget_sleep_device(VkHandle device);

// Frees our fences and forgets the device's queues before the device goes.
// The game has waited for its queues to go idle, which covers our submits.
extern "C" void VKAPI Tessera_vkDestroyDevice(VkHandle device, const void* allocator) {
    async_flush();
#ifdef TESSERA_VULKAN_LAYER
    if (device) tessera::vkup::layer_device_gone(device);  // our pool, fences and upscaler first
#endif
    g_own_queue.store(nullptr, std::memory_order_release);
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
        vk_osd_forget_device(device);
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
#ifdef TESSERA_VULKAN_LAYER
    if (device) layer_device_gone(device);
#endif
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


// ---------------------------------------------------------------------------
// D6 on-screen display (osd=1) on Vulkan. Swap chains are made with transfer
// destination usage added; at the present of the main chain the box is
// copied from a host-visible buffer into the image, in a submission on the
// present queue that waits for the game's semaphores and signals one of
// ours, which the present then waits for instead. Everything is kept per
// swap chain image: an image is handed back to the game only after it was
// shown, so its semaphore and command buffer are free again by then (a
// fence still pending skips the box rather than wait).
namespace {
using VkBufferH = uint64_t;
using VkMemory = uint64_t;
using VkPool = uint64_t;
using VkImage = uint64_t;
struct VkCmdPoolInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t family;
};
struct VkCmdAllocInfo {
    int32_t sType;
    const void* pNext;
    VkPool pool;
    int32_t level;
    uint32_t count;
};
struct VkCmdBeginInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    const void* inheritance;
};
struct VkBufferInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    uint64_t size;
    uint32_t usage;
    int32_t sharing;
    uint32_t family_count;
    const uint32_t* families;
};
struct VkMemReqs {
    uint64_t size, alignment;
    uint32_t types;
};
struct VkMemAllocInfo {
    int32_t sType;
    const void* pNext;
    uint64_t size;
    uint32_t type;
};
struct VkMemProps {
    uint32_t type_count;
    struct {
        uint32_t flags, heap;
    } types[32];
    uint32_t heap_count;
    struct {
        uint64_t size;
        uint32_t flags;
    } heaps[16];
};
struct VkQueueFamily {
    uint32_t flags, count, timestamp_bits, gran_w, gran_h, gran_d;
};
struct VkSubmitInfo {
    int32_t sType;
    const void* pNext;
    uint32_t wait_count;
    const uint64_t* waits;
    const uint32_t* wait_stages;
    uint32_t cb_count;
    const VkHandle* cbs;
    uint32_t signal_count;
    const uint64_t* signals;
};
struct VkImageBarrier {
    int32_t sType;
    const void* pNext;
    uint32_t src_access, dst_access;
    int32_t old_layout, new_layout;
    uint32_t src_family, dst_family;
    VkImage image;
    uint32_t aspect, base_mip, mips, base_layer, layers;
};
struct VkBufferImageCopy {
    uint64_t offset;
    uint32_t row_length, image_height;
    uint32_t aspect, mip, base_layer, layers;
    int32_t x, y, z;
    uint32_t w, h, d;
};
#ifdef _WIN64
static_assert(sizeof(VkSubmitInfo) == 72 && sizeof(VkImageBarrier) == 72 && sizeof(VkBufferImageCopy) == 56 &&
                  sizeof(VkMemProps) == 520 && sizeof(VkBufferInfo) == 56,
              "Vulkan layout");
#endif
constexpr int32_t kStSubmit = 4, kStMemAlloc = 5, kStBuffer = 12, kStCmdPool = 39, kStCmdAlloc = 40,
                  kStCmdBegin = 42, kStImageBarrier = 45;
constexpr uint32_t kStageTransfer = 0x1000, kStageBottom = 0x2000, kStageAll = 0x10000, kAccessTransferWrite = 0x1000,
                   kAccessMemoryWrite = 0x10000;
constexpr int32_t kColorSpaceHdr10 = 1000104002;  // VK_COLOR_SPACE_HDR10_ST2084_EXT
constexpr int32_t kLayoutTransferDst = 7, kLayoutPresent = 1000001002;
constexpr uint32_t kUsageTransferDst = 2;

using PFN_GetSwapImages = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, uint32_t*, VkImage*);
using PFN_MemProps = void(VKAPI*)(VkHandle, VkMemProps*);
using PFN_QueueFamilies = void(VKAPI*)(VkHandle, uint32_t*, VkQueueFamily*);
using PFN_CreatePool = VkResult(VKAPI*)(VkHandle, const VkCmdPoolInfo*, const void*, VkPool*);
using PFN_DestroyPool = void(VKAPI*)(VkHandle, VkPool, const void*);
using PFN_AllocCmd = VkResult(VKAPI*)(VkHandle, const VkCmdAllocInfo*, VkHandle*);
using PFN_BeginCmd = VkResult(VKAPI*)(VkHandle, const VkCmdBeginInfo*);
using PFN_EndCmd = VkResult(VKAPI*)(VkHandle);
using PFN_ResetCmd = VkResult(VKAPI*)(VkHandle, uint32_t);
using PFN_CmdBarrier = void(VKAPI*)(VkHandle, uint32_t, uint32_t, uint32_t, uint32_t, const void*, uint32_t,
                                    const void*, uint32_t, const VkImageBarrier*);
using PFN_CmdCopy = void(VKAPI*)(VkHandle, VkBufferH, VkImage, int32_t, uint32_t, const VkBufferImageCopy*);
using PFN_CreateBuffer = VkResult(VKAPI*)(VkHandle, const VkBufferInfo*, const void*, VkBufferH*);
using PFN_DestroyBuffer = void(VKAPI*)(VkHandle, VkBufferH, const void*);
using PFN_BufferReqs = void(VKAPI*)(VkHandle, VkBufferH, VkMemReqs*);
using PFN_AllocMem = VkResult(VKAPI*)(VkHandle, const VkMemAllocInfo*, const void*, VkMemory*);
using PFN_FreeMem = void(VKAPI*)(VkHandle, VkMemory, const void*);
using PFN_BindBuffer = VkResult(VKAPI*)(VkHandle, VkBufferH, VkMemory, uint64_t);
using PFN_MapMem = VkResult(VKAPI*)(VkHandle, VkMemory, uint64_t, uint64_t, uint32_t, void**);
using PFN_Submit = VkResult(VKAPI*)(VkHandle, uint32_t, const VkSubmitInfo*, VkFence);
struct VkSurfaceCaps {
    uint32_t min_images, max_images;
    uint32_t cur_w, cur_h, min_w, min_h, max_w, max_h;
    uint32_t max_layers, transforms, cur_transform, alpha, usage;
};
using PFN_SurfaceCaps = VkResult(VKAPI*)(VkHandle, uint64_t, VkSurfaceCaps*);

// The physical device of each device (memory types, queue families).
struct DevPhys {
    VkHandle device, phys;
};
DevPhys g_dev_phys[8];
SRWLOCK g_osd_lock = SRWLOCK_INIT;  // the tables below; the present path holds it while drawing

void record_phys(VkHandle device, VkHandle phys) {
    AcquireSRWLockExclusive(&g_osd_lock);
    DevPhys* free_slot = nullptr;
    for (DevPhys& d : g_dev_phys) {
        if (d.device == device) free_slot = &d;
        if (!free_slot && !d.device) free_slot = &d;
    }
    if (free_slot) *free_slot = {device, phys};
    ReleaseSRWLockExclusive(&g_osd_lock);
}

struct OsdFns {
    PFN_GetSwapImages images;
    PFN_CreatePool create_pool;
    PFN_DestroyPool destroy_pool;
    PFN_AllocCmd alloc_cmd;
    PFN_BeginCmd begin;
    PFN_EndCmd end;
    PFN_ResetCmd reset_cmd;
    PFN_CmdBarrier barrier;
    PFN_CmdCopy copy;
    PFN_CreateBuffer create_buffer;
    PFN_DestroyBuffer destroy_buffer;
    PFN_BufferReqs buffer_reqs;
    PFN_AllocMem alloc_mem;
    PFN_FreeMem free_mem;
    PFN_BindBuffer bind;
    PFN_MapMem map;
    PFN_CreateFence create_fence;
    PFN_DestroyFence destroy_fence;
    PFN_ResetFences reset_fences;
    PFN_GetFenceStatus fence_status;
    PFN_WaitForFences wait_fences;
    PFN_CreateSemaphore create_sem;
    PFN_DestroySemaphore destroy_sem;
    PFN_Submit submit;
    bool load(VkHandle device) {
        const auto gdpa = real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr);
        if (!gdpa) return false;
        auto get = [&](const char* n) { return gdpa(device, n); };
        images = reinterpret_cast<PFN_GetSwapImages>(get("vkGetSwapchainImagesKHR"));
        create_pool = reinterpret_cast<PFN_CreatePool>(get("vkCreateCommandPool"));
        destroy_pool = reinterpret_cast<PFN_DestroyPool>(get("vkDestroyCommandPool"));
        alloc_cmd = reinterpret_cast<PFN_AllocCmd>(get("vkAllocateCommandBuffers"));
        begin = reinterpret_cast<PFN_BeginCmd>(get("vkBeginCommandBuffer"));
        end = reinterpret_cast<PFN_EndCmd>(get("vkEndCommandBuffer"));
        reset_cmd = reinterpret_cast<PFN_ResetCmd>(get("vkResetCommandBuffer"));
        barrier = reinterpret_cast<PFN_CmdBarrier>(get("vkCmdPipelineBarrier"));
        copy = reinterpret_cast<PFN_CmdCopy>(get("vkCmdCopyBufferToImage"));
        create_buffer = reinterpret_cast<PFN_CreateBuffer>(get("vkCreateBuffer"));
        destroy_buffer = reinterpret_cast<PFN_DestroyBuffer>(get("vkDestroyBuffer"));
        buffer_reqs = reinterpret_cast<PFN_BufferReqs>(get("vkGetBufferMemoryRequirements"));
        alloc_mem = reinterpret_cast<PFN_AllocMem>(get("vkAllocateMemory"));
        free_mem = reinterpret_cast<PFN_FreeMem>(get("vkFreeMemory"));
        bind = reinterpret_cast<PFN_BindBuffer>(get("vkBindBufferMemory"));
        map = reinterpret_cast<PFN_MapMem>(get("vkMapMemory"));
        create_fence = reinterpret_cast<PFN_CreateFence>(get("vkCreateFence"));
        destroy_fence = reinterpret_cast<PFN_DestroyFence>(get("vkDestroyFence"));
        reset_fences = reinterpret_cast<PFN_ResetFences>(get("vkResetFences"));
        fence_status = reinterpret_cast<PFN_GetFenceStatus>(get("vkGetFenceStatus"));
        wait_fences = reinterpret_cast<PFN_WaitForFences>(get("vkWaitForFences"));
        create_sem = reinterpret_cast<PFN_CreateSemaphore>(get("vkCreateSemaphore"));
        destroy_sem = reinterpret_cast<PFN_DestroySemaphore>(get("vkDestroySemaphore"));
        submit = reinterpret_cast<PFN_Submit>(get("vkQueueSubmit"));
        return images && create_pool && destroy_pool && alloc_cmd && begin && end && reset_cmd && barrier && copy &&
               create_buffer && destroy_buffer && buffer_reqs && alloc_mem && free_mem && bind && map &&
               create_fence && destroy_fence && reset_fences && fence_status && wait_fences && create_sem &&
               destroy_sem && submit;
    }
};

// Semaphores of freed chains: the present engine may still wait on one, so
// they are kept for the device's next chain and destroyed with the device.
struct SpareSem {
    VkHandle device;
    uint64_t sem;
};
SpareSem g_spare[64];

constexpr int kOsdImages = 8;
constexpr int kOsdBufs = 3;
struct OsdChain {
    VkSwapchainKHR sc = 0;  // 0: free slot
    VkHandle device = nullptr;
    OsdFns fn = {};  // the device's own functions
    int32_t format = 0;
    bool pq = false;  // HDR10 (ST.2084) colour space
    uint32_t width = 0, height = 0;
    bool made = false, bad = false;
    uint32_t family = 0;
    uint32_t mem_type = 0;
    uint32_t n_images = 0;
    VkImage image[kOsdImages] = {};
    VkPool pool = 0;
    // One command buffer per image and staging buffer, recorded once and
    // submitted again while the box and the buffer stay the same.
    VkHandle cb[kOsdImages * kOsdBufs] = {};
    uint64_t cb_key[kOsdImages * kOsdBufs] = {};  // box when recorded (0: not recorded)
    VkBufferH cb_buf[kOsdImages * kOsdBufs] = {};
    VkFence fence[kOsdImages] = {};
    uint64_t sem[kOsdImages] = {};
    bool pending[kOsdImages] = {};  // a submission of ours will signal fence[i]
    // Staging buffers: a new picture goes into one that no pending copy
    // reads (readers[j]: images whose submission copies from buffer j).
    VkBufferH buf[kOsdBufs] = {};
    VkMemory mem[kOsdBufs] = {};
    void* map[kOsdBufs] = {};
    uint64_t buf_size[kOsdBufs] = {};
    uint32_t readers[kOsdBufs] = {};
    int cur = -1;       // buffer holding the picture
    int cur_w = 0;      // its width in pixels
    uint32_t ver = 0;   // its overlay::version()
};
OsdChain g_osd[4];


tessera::overlay::PixelKind vk_kind(int32_t f) {
    switch (f) {
        case 37:
        case 43: return tessera::overlay::kRGBA8;    // R8G8B8A8 UNORM / SRGB
        case 44:
        case 50: return tessera::overlay::kBGRA8;    // B8G8R8A8 UNORM / SRGB
        case 64: return tessera::overlay::kRGB10A2;  // A2B10G10R10_UNORM_PACK32: R in the low bits
        case 97: return tessera::overlay::kRGBA16F;  // R16G16B16A16_SFLOAT
        default: return tessera::overlay::kNone;
    }
}

OsdChain* osd_chain(VkSwapchainKHR sc) {  // under g_osd_lock
    for (OsdChain& c : g_osd)
        if (sc && c.sc == sc) return &c;
    return nullptr;
}

// Frees a chain's objects (its device still alive); waits up to a second
// for copies still running.
void osd_free(OsdChain& c, bool device_gone) {
    if (c.made && c.fn.destroy_pool) {
        const OsdFns& f = c.fn;
        for (uint32_t i = 0; i < kOsdImages; ++i) {
            if (c.fence[i]) {
                if (c.pending[i]) f.wait_fences(c.device, 1, &c.fence[i], 1, 1000000000ull);
                f.destroy_fence(c.device, c.fence[i], nullptr);
            }
            if (c.sem[i]) {
                SpareSem* slot = nullptr;
                if (!device_gone)
                    for (SpareSem& sp : g_spare)
                        if (!sp.sem) {
                            slot = &sp;
                            break;
                        }
                if (slot) *slot = {c.device, c.sem[i]};
                else f.destroy_sem(c.device, c.sem[i], nullptr);
            }
        }
        for (int j = 0; j < kOsdBufs; ++j) {
            if (c.buf[j]) f.destroy_buffer(c.device, c.buf[j], nullptr);
            if (c.mem[j]) f.free_mem(c.device, c.mem[j], nullptr);
        }
        if (c.pool) f.destroy_pool(c.device, c.pool, nullptr);
    }
    c = OsdChain{};
}

// The chain's objects for presenting from `queue` (family from vkGetDeviceQueue).
bool osd_make(OsdChain& c, uint32_t family) {
    c.made = true;
    if (!c.fn.load(c.device)) {
        c.fn = OsdFns{};
        return false;
    }
    const OsdFns& g_fn = c.fn;
    VkHandle phys = nullptr;
    for (const DevPhys& d : g_dev_phys)
        if (d.device == c.device) phys = d.phys;
    const auto mem_props = real<PFN_MemProps>(tessera::exports::kvkGetPhysicalDeviceMemoryProperties);
    const auto families = real<PFN_QueueFamilies>(tessera::exports::kvkGetPhysicalDeviceQueueFamilyProperties);
    if (!phys || !mem_props || !families) return false;
    // Copies at any offset need a queue with graphics or compute (granularity 1).
    VkQueueFamily fam[16];
    uint32_t n = 16;
    families(phys, &n, fam);
    if (family >= n || !(fam[family].flags & 3) || fam[family].gran_w != 1 || fam[family].gran_h != 1) return false;
    VkMemProps mp;
    mem_props(phys, &mp);
    c.mem_type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.type_count && c.mem_type == UINT32_MAX; ++i)
        if ((mp.types[i].flags & 6) == 6) c.mem_type = i;  // host visible and coherent
    if (c.mem_type == UINT32_MAX) return false;
    c.n_images = kOsdImages;
    if (g_fn.images(c.device, c.sc, &c.n_images, c.image) < 0 || !c.n_images) return false;  // more: incomplete, fine
    c.family = family;
    const VkCmdPoolInfo pi{kStCmdPool, nullptr, 2, family};  // RESET_COMMAND_BUFFER
    if (g_fn.create_pool(c.device, &pi, nullptr, &c.pool) != kSuccess) return false;
    const VkCmdAllocInfo ai{kStCmdAlloc, nullptr, c.pool, 0, c.n_images * kOsdBufs};
    if (g_fn.alloc_cmd(c.device, &ai, c.cb) != kSuccess) return false;
    // Dispatchable command buffers take the device's dispatch pointer from the loader.
    for (uint32_t i = 0; i < c.n_images * kOsdBufs; ++i)
        *reinterpret_cast<void**>(c.cb[i]) = *reinterpret_cast<void**>(c.device);
    const VkFenceCreateInfo fi{kFenceCreateInfo, nullptr, 1};  // signalled: the first use does not wait
    const VkSemaphoreCreateInfo si{kStSemaphoreCreate, nullptr, 0};
    for (uint32_t i = 0; i < c.n_images; ++i) {
        if (g_fn.create_fence(c.device, &fi, nullptr, &c.fence[i]) != kSuccess) return false;
        for (SpareSem& sp : g_spare)
            if (sp.sem && sp.device == c.device) {
                c.sem[i] = sp.sem;
                sp = {};
                break;
            }
        if (!c.sem[i] && g_fn.create_sem(c.device, &si, nullptr, &c.sem[i]) != kSuccess) return false;
    }
    return true;
}

// The staging buffer of image `i`, at least `size` bytes.
bool osd_buffer(OsdChain& c, uint32_t i, uint64_t size) {
    if (c.buf_size[i] >= size) return true;
    const OsdFns& g_fn = c.fn;
    // Command buffers recorded with the old buffer: recorded again (a new
    // buffer may get the same handle).
    for (uint32_t k = 0; k < kOsdImages * kOsdBufs; ++k)
        if (c.buf[i] && c.cb_buf[k] == c.buf[i]) c.cb_key[k] = 0;
    if (c.buf[i]) g_fn.destroy_buffer(c.device, c.buf[i], nullptr);
    if (c.mem[i]) g_fn.free_mem(c.device, c.mem[i], nullptr);
    c.buf[i] = c.mem[i] = 0;
    c.map[i] = nullptr;
    c.buf_size[i] = 0;
    const VkBufferInfo bi{kStBuffer, nullptr, 0, size, 1, 0, 0, nullptr};  // TRANSFER_SRC, exclusive
    VkMemReqs req;
    if (g_fn.create_buffer(c.device, &bi, nullptr, &c.buf[i]) != kSuccess) return false;
    g_fn.buffer_reqs(c.device, c.buf[i], &req);
    if (!(req.types & (1u << c.mem_type))) return false;
    const VkMemAllocInfo mi{kStMemAlloc, nullptr, req.size, c.mem_type};
    if (g_fn.alloc_mem(c.device, &mi, nullptr, &c.mem[i]) != kSuccess ||
        g_fn.bind(c.device, c.buf[i], c.mem[i], 0) != kSuccess ||
        g_fn.map(c.device, c.mem[i], 0, size, 0, &c.map[i]) != kSuccess)
        return false;
    c.buf_size[i] = size;
    return true;
}
}  // namespace

// The present of the main chain: draws the box into its image and returns
// the semaphore the present must wait for instead of the game's (0: not
// drawn, present as the game asked).
static uint64_t vk_osd_draw(VkHandle queue, const VkPresentInfoKHR* info) {
    const VkSwapchainKHR sc = info->pSwapchains[0];
    const uint32_t idx = info->pImageIndices ? info->pImageIndices[0] : UINT32_MAX;
    uint32_t family = UINT32_MAX;
    AcquireSRWLockShared(&g_queue_lock);
    for (const QueueOwner& q : g_queues)
        if (q.queue == queue) family = q.family;
    ReleaseSRWLockShared(&g_queue_lock);
    uint64_t sem = 0;
    AcquireSRWLockExclusive(&g_osd_lock);
    OsdChain* c = osd_chain(sc);
    tessera::overlay::Box b;
    const tessera::overlay::PixelKind kind = c ? vk_kind(c->format) : tessera::overlay::kNone;
    // The frame is counted even when the box cannot be drawn (it keeps the graph).
    // g_ring_lock: the layer's present thread marks frames in the same overlay state.
    AcquireSRWLockExclusive(&g_ring_lock);
    const bool fits = c && tessera::overlay::frame(static_cast<int>(c->width), static_cast<int>(c->height), "Vulkan", b);
    ReleaseSRWLockExclusive(&g_ring_lock);
    static bool logged = false;
    if (fits && !c->made && !c->bad && family != UINT32_MAX) {
        c->bad = kind == tessera::overlay::kNone || !osd_make(*c, family);
        if (!logged) {
            logged = true;
            tessera::logf(c->bad ? "osd: not drawn (Vulkan, format %d, queue family %u)"
                                 : "osd: drawing (Vulkan, format %d)",
                          c->format, family);
        }
    }
    if (fits && c->made && !c->bad && family == c->family && idx < c->n_images &&
        info->waitSemaphoreCount <= 8 && c->fn.fence_status(c->device, c->fence[idx]) == kSuccess) {
        const OsdFns& g_fn = c->fn;
        c->pending[idx] = false;
        // Image idx's last copy is done: it reads no buffer any more.
        for (uint32_t& r : c->readers) r &= ~(1u << idx);
        const uint32_t bpp = kind == tessera::overlay::kRGBA16F ? 8 : 4;
        const uint64_t size = static_cast<uint64_t>(b.w) * b.h * bpp;
        int src = c->cur_w == b.w ? c->cur : -1;
        if (c->cur < 0 || c->ver != tessera::overlay::version()) {
            // A buffer whose readers have all finished; none: the last picture.
            const int j = (c->cur + 1) % kOsdBufs;
            for (uint32_t i = 0; i < c->n_images; ++i)
                if ((c->readers[j] & (1u << i)) && (!c->pending[i] || g_fn.fence_status(c->device, c->fence[i]) == kSuccess))
                    c->readers[j] &= ~(1u << i);
            if (!c->readers[j] && osd_buffer(*c, static_cast<uint32_t>(j), size)) {
                tessera::overlay::write(kind, c->map[j], static_cast<size_t>(b.w) * bpp, c->pq);
                c->cur = src = j;
                c->cur_w = b.w;
                c->ver = tessera::overlay::version();
            }
        }
        if (src >= 0) {
            // Image idx's fence is signalled: none of its command buffers is in use.
            const uint32_t k = idx * kOsdBufs + static_cast<uint32_t>(src);
            const VkHandle cb = c->cb[k];
            const uint64_t key = 1ull | static_cast<uint64_t>(b.x & 0xFFFF) << 1 | static_cast<uint64_t>(b.y & 0xFFFF) << 17 |
                                 static_cast<uint64_t>(b.w & 0xFFF) << 33 | static_cast<uint64_t>(b.h & 0xFFF) << 45;
            bool ready = c->cb_key[k] == key && c->cb_buf[k] == c->buf[src];
            if (!ready) {
                c->cb_key[k] = 0;
                const VkCmdBeginInfo bi{kStCmdBegin, nullptr, 0, nullptr};  // submitted many times
                // From every earlier command on the queue: a game may present without
                // semaphores, its render pass ordered only by submission order.
                VkImageBarrier bar{kStImageBarrier, nullptr, kAccessMemoryWrite, kAccessTransferWrite, kLayoutPresent,
                                   kLayoutTransferDst,
                                   UINT32_MAX, UINT32_MAX, c->image[idx], 1, 0, 1, 0, 1};
                // The box's rectangles (rounded corners stay the game's), rows b.w texels apart.
                tessera::overlay::Rect rc[tessera::overlay::kMaxRects];
                const int nr = tessera::overlay::rects(rc);
                VkBufferImageCopy region[tessera::overlay::kMaxRects];
                for (int i = 0; i < nr; ++i)
                    region[i] = {(static_cast<uint64_t>(rc[i].y) * b.w + rc[i].x) * bpp,
                                 static_cast<uint32_t>(b.w), 0, 1, 0, 0, 1, b.x + rc[i].x, b.y + rc[i].y, 0,
                                 static_cast<uint32_t>(rc[i].w), static_cast<uint32_t>(rc[i].h), 1};
                if (g_fn.reset_cmd(cb, 0) == kSuccess && g_fn.begin(cb, &bi) == kSuccess) {
                    g_fn.barrier(cb, kStageAll, kStageTransfer, 0, 0, nullptr, 0, nullptr, 1, &bar);
                    g_fn.copy(cb, c->buf[src], c->image[idx], kLayoutTransferDst, static_cast<uint32_t>(nr), region);
                    bar.src_access = kAccessTransferWrite;
                    bar.dst_access = 0;
                    bar.old_layout = kLayoutTransferDst;
                    bar.new_layout = kLayoutPresent;
                    g_fn.barrier(cb, kStageTransfer, kStageBottom, 0, 0, nullptr, 0, nullptr, 1, &bar);
                    if (g_fn.end(cb) == kSuccess) {
                        c->cb_key[k] = key;
                        c->cb_buf[k] = c->buf[src];
                        ready = true;
                    }
                }
            }
            if (ready) {
                uint32_t stages[8];
                for (uint32_t i = 0; i < info->waitSemaphoreCount; ++i) stages[i] = kStageAll;
                const VkSubmitInfo si{kStSubmit, nullptr, info->waitSemaphoreCount, info->pWaitSemaphores, stages,
                                      1, &cb, 1, &c->sem[idx]};
                if (g_fn.reset_fences(c->device, 1, &c->fence[idx]) == kSuccess) {
                    if (g_fn.submit(queue, 1, &si, c->fence[idx]) == kSuccess) {
                        sem = c->sem[idx];
                        c->pending[idx] = true;
                        c->readers[src] |= 1u << idx;
                    } else {
                        c->bad = true;
                        tessera::logf("osd: vkQueueSubmit failed, off for this swap chain");
                    }
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_osd_lock);
    return sem;
}

// vkDestroyDevice: the device's chains go (the game waited for its queues).
static void vk_osd_forget_device(VkHandle device) {
    AcquireSRWLockExclusive(&g_osd_lock);
    OsdFns fns = {};
    for (OsdChain& c : g_osd)
        if (c.sc && c.device == device) {
            if (c.fn.destroy_sem) fns = c.fn;
            osd_free(c, true);
        }
    // Spare semaphores: the game made its device idle before destroying it.
    if (!fns.destroy_sem) fns.destroy_sem = reinterpret_cast<PFN_DestroySemaphore>(
        real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr)
            ? real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr)(device, "vkDestroySemaphore")
            : nullptr);
    for (SpareSem& sp : g_spare)
        if (sp.sem && sp.device == device) {
            if (fns.destroy_sem) fns.destroy_sem(device, sp.sem, nullptr);
            sp = {};
        }
    for (DevPhys& d : g_dev_phys)
        if (d.device == device) d = {};
    ReleaseSRWLockExclusive(&g_osd_lock);
}

extern "C" VkResult VKAPI Tessera_vkCreateDevice(VkHandle phys, const VkDeviceCreateInfo* ci, const void* alloc,
                                                 VkHandle* out) {
    const auto fn = real<PFN_CreateDevice>(tessera::exports::kvkCreateDevice);
    if (!fn) return kDeviceLost;
    if (!ci || !out || !wanted()) {
        const VkResult r = fn(phys, ci, alloc, out);
        if (r == kSuccess && out) record_phys(*out, phys);
        return r;
    }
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
        r = fn(phys, ci, alloc, out);
        if (r == kSuccess) record_phys(*out, phys);
        return r;
    }
    track_device(*out, p);
    record_phys(*out, phys);
    return r;
}

// Every swap chain is recorded with limiter_vblank (its present mode tells
// scan line sync apart), with present wait and Reflex when its device has
// them. A swap chain the driver refuses with latency mode on is made again
// without it.
extern "C" VkResult VKAPI Tessera_vkCreateSwapchainKHR(VkHandle device, const VkSwapchainCreateInfoKHR* ci,
                                                       const void* alloc, VkSwapchainKHR* out) {
    const auto real_fn = real<PFN_CreateSwapchain>(tessera::exports::kvkCreateSwapchainKHR);
    if (!real_fn) return kDeviceLost;
    // The old swap chain's queued presents first; their result was for it, not the new one.
    async_flush();
    g_async_result.store(kSuccess, std::memory_order_relaxed);
    // D6: transfer destination usage for the box's copy; refused, made as asked.
    tessera::config_load();
    bool osd = ci && out && tessera::config().osd && layer_on();
    if (osd && !(ci->imageUsage & kUsageTransferDst)) {
        // Only when the surface allows it: a failed creation retires the old
        // swap chain, so there is no second try.
        VkHandle phys = nullptr;
        AcquireSRWLockShared(&g_osd_lock);
        for (const DevPhys& dp : g_dev_phys)
            if (dp.device == device) phys = dp.phys;
        ReleaseSRWLockShared(&g_osd_lock);
        const auto caps_fn = real<PFN_SurfaceCaps>(tessera::exports::kvkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        VkSurfaceCaps caps{};
        osd = phys && caps_fn && caps_fn(phys, ci->surface, &caps) == kSuccess && (caps.usage & kUsageTransferDst);
        if (!osd) tessera::logf("osd: the surface does not take transfer usage; no box on this swap chain");
    }
    // One more image than asked while the present thread may hold one: DXVK
    // acquires the next image on the thread that presents, right after; with
    // none free it would wait for ours and that thread would not be spared.
    uint32_t extra = 0;  // set below, once the chain is one the layer records
    auto add_extra = [&] {
#ifdef TESSERA_VULKAN_LAYER
    if (tessera::config().vk_present_thread && g_paced_vendor.load(std::memory_order_relaxed) == 0x10DE &&
        tessera::session_has_host() && g_own_queue.load(std::memory_order_acquire)) {
        VkHandle phys = nullptr;
        AcquireSRWLockShared(&g_osd_lock);
        for (const DevPhys& dp : g_dev_phys)
            if (dp.device == device) phys = dp.phys;
        ReleaseSRWLockShared(&g_osd_lock);
        const auto caps_fn = real<PFN_SurfaceCaps>(tessera::exports::kvkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        VkSurfaceCaps caps{};
        if (phys && caps_fn && caps_fn(phys, ci->surface, &caps) == kSuccess &&
            (!caps.max_images || ci->minImageCount + 1 <= caps.max_images))
            extra = 1;
    }
#endif
    };
    auto fn = [&](VkHandle dev, const VkSwapchainCreateInfoKHR* info, const void* a, VkSwapchainKHR* o) {
        if ((osd && !(info->imageUsage & kUsageTransferDst)) || extra) {
            VkSwapchainCreateInfoKHR with = *info;
            if (osd) with.imageUsage |= kUsageTransferDst;
            with.minImageCount += extra;
            return real_fn(dev, &with, a, o);
        }
        return real_fn(dev, info, a, o);
    };
    auto record_osd = [&](VkResult r) {
        if (r != kSuccess || !osd) return r;
        AcquireSRWLockExclusive(&g_osd_lock);
        for (OsdChain& oc : g_osd)
            if (!oc.sc) {
                oc.device = device;
                oc.format = ci->imageFormat;
                oc.pq = ci->imageColorSpace == kColorSpaceHdr10;
                oc.width = ci->width;
                oc.height = ci->height;
                oc.sc = *out;
                break;
            }
        ReleaseSRWLockExclusive(&g_osd_lock);
        return r;
    };
    if (!ci || !out || !wanted()) return record_osd(fn(device, ci, alloc, out));
    AcquireSRWLockShared(&g_vk_lock);
    VkDev* d = vk_dev(device);
    ReleaseSRWLockShared(&g_vk_lock);
    if (!d && !tessera::config().limiter_vblank) return record_osd(fn(device, ci, alloc, out));
    add_extra();
    bool reflex = d && d->set_sleep && !find_in(ci->pNext, kStSwapchainLatency);
    VkSwapchainLatencyCreateInfoNV latency{kStSwapchainLatency, ci->pNext, 1};
    VkSwapchainCreateInfoKHR mine = *ci;
    if (reflex) mine.pNext = &latency;
    VkResult r = fn(device, &mine, alloc, out);
    if (r != kSuccess && reflex) {
        tessera::logf("vulkan: swap chain refused with latency mode on (%d); made without reflex", r);
        reflex = false;
        // The failed creation retired the old swap chain: not passed again.
        VkSwapchainCreateInfoKHR again = *ci;
        again.oldSwapchain = 0;
        r = fn(device, &again, alloc, out);
    }
    if (r != kSuccess) return r;
    record_osd(r);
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
            c.extra = extra;
            c.sc = *out;
            break;
        }
    ReleaseSRWLockExclusive(&g_vk_lock);
    return r;
}

extern "C" void VKAPI Tessera_vkDestroySwapchainKHR(VkHandle device, VkSwapchainKHR sc, const void* alloc) {
    async_flush();  // no queued present may outlive its swap chain
    if (sc) {
        AcquireSRWLockExclusive(&g_vk_lock);
        if (VkChain* c = vk_chain(sc)) *c = VkChain{};
        ReleaseSRWLockExclusive(&g_vk_lock);
        AcquireSRWLockExclusive(&g_osd_lock);
        if (OsdChain* oc = osd_chain(sc)) osd_free(*oc, false);
        ReleaseSRWLockExclusive(&g_osd_lock);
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
    if (!g_game_sleep.load(std::memory_order_relaxed)) g_game_sleep.store(true, std::memory_order_relaxed);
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

#ifdef TESSERA_VULKAN_LAYER
// ---------------------------------------------------------------------------
// The same code as a Vulkan layer (tessera_vklayer.dll), for DXVK: the D3D11
// host enables it for its process (host.h), so it sits in DXVK's chain
// whichever vulkan-1.dll the process loaded first. The "real" functions are
// the next layer's, from the loader's link info, instead of vulkan-1.dll's
// exports; resolve_export never loads a system DLL in this build.
//
// One device at a time is ours: the first made with VK_KHR_swapchain, until
// it is destroyed. tessera_real then holds that device's entry points and
// its instance's (the next layer's functions are per chain and per driver:
// another GPU's device, or an instance with other layers, must never reach
// them). Every other device gets the next layer's functions untouched.
extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetInstanceProcAddr(VkHandle instance, const char* name);
namespace {
constexpr int32_t kStLoaderInstanceInfo = 47, kStLoaderDeviceInfo = 48;  // VK_STRUCTURE_TYPE_LOADER_*_CREATE_INFO
constexpr int32_t kLayerLinkInfo = 0;                                    // VK_LAYER_LINK_INFO
struct LayerInstanceLink {
    LayerInstanceLink* pNext;
    PFN_GetInstanceProcAddr next_gipa;
    void* next_gpdpa;
};
struct LayerDeviceLink {
    LayerDeviceLink* pNext;
    PFN_GetInstanceProcAddr next_gipa;
    PFN_GetDeviceProcAddr next_gdpa;
};
template <class Link>
struct LayerCreateInfo {  // VkLayerInstanceCreateInfo / VkLayerDeviceCreateInfo (the union's first member)
    int32_t sType;
    const void* pNext;
    int32_t function;
    Link* link;
};
struct InBase {
    int32_t sType;
    const InBase* pNext;
};

template <class Link>
LayerCreateInfo<Link>* link_info(const void* chain, int32_t st) {
    for (auto* p = static_cast<const InBase*>(chain); p; p = p->pNext)
        if (p->sType == st && reinterpret_cast<const LayerCreateInfo<Link>*>(p)->function == kLayerLinkInfo)
            return const_cast<LayerCreateInfo<Link>*>(reinterpret_cast<const LayerCreateInfo<Link>*>(p));
    return nullptr;
}

// The loader's dispatch key: a physical device shares its instance's.
void* dispatch_key(VkHandle h) { return h ? *static_cast<void**>(h) : nullptr; }

constexpr int kSlots = 16;
struct InstanceSlot {
    void* key;
    VkHandle instance;
    PFN_GetInstanceProcAddr gipa;
    uint32_t api;
};
struct DeviceSlot {
    void* key;
    PFN_GetDeviceProcAddr gdpa;
};
SRWLOCK g_layer_lock = SRWLOCK_INIT;
InstanceSlot g_instances[kSlots];  // by dispatch key; a reused key is overwritten
DeviceSlot g_devices[kSlots];
void* g_owned = nullptr;  // dispatch key of our device (under g_layer_lock)

template <class Slot>
Slot* slot_for(Slot (&slots)[kSlots], void* key, bool add) {
    Slot* free_slot = nullptr;
    for (Slot& s : slots) {
        if (s.key == key) return &s;
        if (!s.key && !free_slot) free_slot = &s;
    }
    return add ? free_slot : nullptr;
}

constexpr int kInstanceFns[] = {
    tessera::exports::kvkGetPhysicalDeviceProperties,
    tessera::exports::kvkGetPhysicalDeviceFeatures2,
    tessera::exports::kvkEnumerateDeviceExtensionProperties,
    tessera::exports::kvkGetPhysicalDeviceMemoryProperties,
    tessera::exports::kvkGetPhysicalDeviceQueueFamilyProperties,
    tessera::exports::kvkGetPhysicalDeviceSurfaceCapabilitiesKHR,
};
constexpr int kDeviceFns[] = {
    tessera::exports::kvkGetDeviceQueue,      tessera::exports::kvkGetDeviceQueue2,
    tessera::exports::kvkDestroyDevice,       tessera::exports::kvkCreateSwapchainKHR,
    tessera::exports::kvkDestroySwapchainKHR, tessera::exports::kvkQueuePresentKHR,
};

void set_real(int idx, PFN_vkVoidFunction p) {
    InterlockedExchangePointer(&tessera_real[idx], reinterpret_cast<void*>(p));
}

// Each call's own next layer (a game's instance may have layers DXVK's has not).
thread_local PFN_CreateInstance t_next_instance = nullptr;
VkResult VKAPI layer_next_create_instance(const VkInstanceCreateInfo* ci, const void* alloc, VkHandle* out) {
    return t_next_instance ? t_next_instance(ci, alloc, out) : -3;  // VK_ERROR_INITIALIZATION_FAILED
}

// Tessera_vkCreateDevice may call the next vkCreateDevice twice (again
// without its additions when the driver refuses them): each call starts the
// next layer from its own link.
thread_local LayerCreateInfo<LayerDeviceLink>* t_dev_link = nullptr;
thread_local LayerDeviceLink* t_dev_next = nullptr;
thread_local PFN_CreateDevice t_next_create = nullptr;
thread_local PFN_GetDeviceProcAddr t_next_gdpa = nullptr;

VkResult VKAPI layer_next_create_device(VkHandle phys, const VkDeviceCreateInfo* ci, const void* alloc, VkHandle* out) {
    if (!t_dev_link || !t_next_create) return -3;
    t_dev_link->link = t_dev_next;
    const VkResult r = t_next_create(phys, ci, alloc, out);
    // Our device's entry points before Tessera_vkCreateDevice tracks it.
    if (r == kSuccess && out && *out)
        for (const int idx : kDeviceFns) set_real(idx, t_next_gdpa(*out, tessera::exports::kNames[idx]));
    return r;
}

bool has_swapchain(const VkDeviceCreateInfo* ci) {
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        if (ci->ppEnabledExtensionNames[i] && !strcmp(ci->ppEnabledExtensionNames[i], "VK_KHR_swapchain")) return true;
    return false;
}
}  // namespace

extern "C" VkResult VKAPI Layer_vkCreateInstance(const VkInstanceCreateInfo* ci, const void* alloc, VkHandle* out) {
    auto* li = ci ? link_info<LayerInstanceLink>(ci->pNext, kStLoaderInstanceInfo) : nullptr;
    if (!li || !li->link) return -3;
    const PFN_GetInstanceProcAddr gipa = li->link->next_gipa;
    const auto next = reinterpret_cast<PFN_CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    if (!next) return -3;
    li->link = li->link->pNext;
    set_real(tessera::exports::kvkCreateInstance, reinterpret_cast<PFN_vkVoidFunction>(&layer_next_create_instance));
    t_next_instance = next;
    const VkResult r = Tessera_vkCreateInstance(ci, alloc, out);
    t_next_instance = nullptr;
    if (r == kSuccess && out && *out) {
        const uint32_t api = ci->pApplicationInfo ? ci->pApplicationInfo->apiVersion : 0;
        AcquireSRWLockExclusive(&g_layer_lock);
        if (InstanceSlot* s = slot_for(g_instances, dispatch_key(*out), true))
            *s = {dispatch_key(*out), *out, gipa, api ? api : (1u << 22)};
        ReleaseSRWLockExclusive(&g_layer_lock);
    }
    return r;
}

// Q3, DLSS on DXVK: NGX's kernels read and write nothing through image views on a device that uses
// VK_EXT_descriptor_heap (all-zero output), so with DLSS chosen DXVK is not offered that extension
// and keeps its descriptor sets (as with dxvk.enableDescriptorHeap = False).
extern "C" VkResult VKAPI Layer_vkEnumerateDeviceExtensionProperties(VkHandle phys, const char* layer, uint32_t* count,
                                                                     VkExtensionProperties* props) {
    AcquireSRWLockShared(&g_layer_lock);
    const InstanceSlot* s = slot_for(g_instances, dispatch_key(phys), false);
    const PFN_GetInstanceProcAddr gipa = s ? s->gipa : nullptr;
    const VkHandle instance = s ? s->instance : nullptr;
    ReleaseSRWLockShared(&g_layer_lock);
    using PFN_EnumExt = VkResult(VKAPI*)(VkHandle, const char*, uint32_t*, VkExtensionProperties*);
    const auto next = gipa ? reinterpret_cast<PFN_EnumExt>(gipa(instance, "vkEnumerateDeviceExtensionProperties")) : nullptr;
    if (!next) return -3;  // VK_ERROR_INITIALIZATION_FAILED
    if (tessera::session_vk_foreign_child()) return next(phys, layer, count, props);  // child of a host: untouched
    tessera::config_load();
    if (layer || !count || tessera::config_at_start().upscaler != 1) return next(phys, layer, count, props);
    // Only on NVIDIA's GPUs, where DLSS can run.
    const auto props_fn = reinterpret_cast<PFN_GetPhysProps>(gipa(instance, "vkGetPhysicalDeviceProperties"));
    alignas(8) uint8_t dev_props[1024] = {};  // VkPhysicalDeviceProperties (824 bytes): vendorID at byte 8
    if (props_fn) props_fn(phys, dev_props);
    uint32_t vendor = 0;
    memcpy(&vendor, dev_props + 8, sizeof vendor);
    if (vendor != 0x10DE) return next(phys, layer, count, props);
    uint32_t n = 0;
    VkResult r = next(phys, nullptr, &n, nullptr);
    if (r != kSuccess) return r;
    auto* all = n ? static_cast<VkExtensionProperties*>(HeapAlloc(GetProcessHeap(), 0, n * sizeof(VkExtensionProperties))) : nullptr;
    if (n && !all) return -1;  // VK_ERROR_OUT_OF_HOST_MEMORY
    if (n && (r = next(phys, nullptr, &n, all)) < 0) {
        HeapFree(GetProcessHeap(), 0, all);
        return r;
    }
    r = kSuccess;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (strcmp(all[i].extensionName, "VK_EXT_descriptor_heap")) all[kept++] = all[i];
    if (!props) {
        *count = kept;
    } else {
        const uint32_t out = *count < kept ? *count : kept;
        for (uint32_t i = 0; i < out; ++i) props[i] = all[i];
        *count = out;
        if (out < kept) r = 5;  // VK_INCOMPLETE
    }
    if (all) HeapFree(GetProcessHeap(), 0, all);
    return r;
}

extern "C" VkResult VKAPI Layer_vkCreateDevice(VkHandle phys, const VkDeviceCreateInfo* ci, const void* alloc,
                                                VkHandle* out) {
    auto* li = ci ? link_info<LayerDeviceLink>(ci->pNext, kStLoaderDeviceInfo) : nullptr;
    if (!li || !li->link || !out) return -3;
    const PFN_GetInstanceProcAddr gipa = li->link->next_gipa;
    const PFN_GetDeviceProcAddr gdpa = li->link->next_gdpa;
    const auto next = reinterpret_cast<PFN_CreateDevice>(gipa(nullptr, "vkCreateDevice"));
    if (!next || !gdpa) return -3;
    LayerDeviceLink* const after = li->link->pNext;
    // Ours: the first device that can present while none is; its instance known.
    AcquireSRWLockExclusive(&g_layer_lock);
    const InstanceSlot* inst = slot_for(g_instances, dispatch_key(phys), false);
    // Never in a child process of a host game: there the layer passes the device through untouched.
    const bool mine = !g_owned && inst && has_swapchain(ci) && !tessera::session_vk_foreign_child();
    if (mine) g_owned = reinterpret_cast<void*>(1);  // reserved until the device exists
    const InstanceSlot owner = inst ? *inst : InstanceSlot{};
    ReleaseSRWLockExclusive(&g_layer_lock);
    VkResult r;
    if (!mine) {
        li->link = after;
        r = next(phys, ci, alloc, out);
    } else {
        g_inst_api.store(owner.api, std::memory_order_relaxed);
        for (const int idx : kInstanceFns) set_real(idx, gipa(owner.instance, tessera::exports::kNames[idx]));
        set_real(tessera::exports::kvkGetInstanceProcAddr, reinterpret_cast<PFN_vkVoidFunction>(gipa));
        set_real(tessera::exports::kvkGetDeviceProcAddr, reinterpret_cast<PFN_vkVoidFunction>(gdpa));
        set_real(tessera::exports::kvkCreateDevice, reinterpret_cast<PFN_vkVoidFunction>(&layer_next_create_device));
        t_dev_link = li;
        t_dev_next = after;
        t_next_create = next;
        t_next_gdpa = gdpa;
        // One more queue in the graphics family for the present thread.
        struct QueueInfo {  // VkDeviceQueueCreateInfo
            int32_t sType;
            const void* pNext;
            uint32_t flags, family, count;
            const float* priorities;
        };
        struct FamilyProps {  // VkQueueFamilyProperties
            uint32_t flags, count, timestamp_bits, granularity[3];
        };
        using PFN_FamilyProps = void(VKAPI*)(VkHandle, uint32_t*, FamilyProps*);
        constexpr uint32_t kMaxInfos = 16, kMaxPriorities = 64, kGraphics = 1;
        QueueInfo infos[kMaxInfos];
        float priorities[kMaxPriorities];
        FamilyProps fams[kMaxInfos] = {};
        uint32_t n_fam = kMaxInfos;
        int add = -1;
        const auto fam_fn = reinterpret_cast<PFN_FamilyProps>(gipa(owner.instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        const auto* given = static_cast<const QueueInfo*>(ci->pQueueCreateInfos);
        tessera::config_load();
        // The present thread runs only on NVIDIA (vendorID at byte 8 of VkPhysicalDeviceProperties).
        if (const auto props_fn = reinterpret_cast<PFN_GetPhysProps>(gipa(owner.instance, "vkGetPhysicalDeviceProperties"))) {
            alignas(8) uint8_t dev_props[1024] = {};
            props_fn(phys, dev_props);
            uint32_t vendor = 0;
            memcpy(&vendor, dev_props + 8, sizeof vendor);
            g_paced_vendor.store(vendor, std::memory_order_relaxed);
        }
        if (tessera::config().vk_present_thread && g_paced_vendor.load(std::memory_order_relaxed) == 0x10DE && fam_fn &&
            given && ci->queueCreateInfoCount <= kMaxInfos) {
            fam_fn(phys, &n_fam, fams);
            for (uint32_t i = 0; i < ci->queueCreateInfoCount && add < 0; ++i) {
                const QueueInfo& q = given[i];
                if (!q.flags && q.family < n_fam && (fams[q.family].flags & kGraphics) && q.count < fams[q.family].count &&
                    q.count + 1 <= kMaxPriorities && q.priorities)
                    add = static_cast<int>(i);
            }
        }
        VkDeviceCreateInfo with = *ci;
        if (add >= 0) {
            for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i) infos[i] = given[i];
            QueueInfo& q = infos[add];
            for (uint32_t i = 0; i < q.count; ++i) priorities[i] = q.priorities[i];
            priorities[q.count] = 1.0f;
            q.priorities = priorities;
            ++q.count;
            with.pQueueCreateInfos = infos;
        }
        // Q3, DLSS on DXVK: NGX's Vulkan path needs these device extensions, which DXVK does not
        // enable by itself; added when the device has them (vk_upscale.h).
        const char* ext_names[256];
        if (tessera::config_at_start().upscaler == 1 && with.enabledExtensionCount + 3 <= 256) {
            using PFN_EnumExt = VkResult(VKAPI*)(VkHandle, const char*, uint32_t*, VkExtensionProperties*);
            const auto enum_fn = reinterpret_cast<PFN_EnumExt>(gipa(owner.instance, "vkEnumerateDeviceExtensionProperties"));
            uint32_t n_ext = 0;
            VkExtensionProperties* props = nullptr;
            if (enum_fn && enum_fn(phys, nullptr, &n_ext, nullptr) == kSuccess && n_ext &&
                (props = static_cast<VkExtensionProperties*>(HeapAlloc(GetProcessHeap(), 0, n_ext * sizeof *props))) &&
                enum_fn(phys, nullptr, &n_ext, props) >= 0) {
                uint32_t count = 0;
                for (uint32_t i = 0; i < with.enabledExtensionCount; ++i) ext_names[count++] = with.ppEnabledExtensionNames[i];
                static const char* const kNgxExt[] = {"VK_NVX_binary_import", "VK_NVX_image_view_handle", "VK_KHR_push_descriptor"};
                for (const char* e : kNgxExt) {
                    bool has = false, on = false;
                    for (uint32_t i = 0; i < n_ext; ++i) has = has || !strcmp(props[i].extensionName, e);
                    for (uint32_t i = 0; i < count; ++i) on = on || !strcmp(ext_names[i], e);
                    if (has && !on) ext_names[count++] = e;
                }
                if (count != with.enabledExtensionCount) {
                    tessera::logf("vulkan layer: %u device extensions added for DLSS", count - with.enabledExtensionCount);
                    with.enabledExtensionCount = count;
                    with.ppEnabledExtensionNames = ext_names;
                }
            }
            if (props) HeapFree(GetProcessHeap(), 0, props);
        }
        r = Tessera_vkCreateDevice(phys, &with, alloc, out);
        if (r == kSuccess && add >= 0) {
            // A queue the layer gets itself: the loader's dispatch pointer is set
            // through its callback (VK_LOADER_DATA_CALLBACK), else copied from the device.
            const auto get_queue = reinterpret_cast<PFN_GetDeviceQueue>(gdpa(*out, "vkGetDeviceQueue"));
            VkHandle q = nullptr;
            if (get_queue) get_queue(*out, infos[add].family, infos[add].count - 1, &q);
            if (q) {
                using PFN_SetLoaderData = VkResult(VKAPI*)(VkHandle, void*);
                PFN_SetLoaderData set_data = nullptr;
                for (auto* s = static_cast<const InBase*>(ci->pNext); s; s = s->pNext)
                    if (s->sType == kStLoaderDeviceInfo && reinterpret_cast<const LayerCreateInfo<LayerDeviceLink>*>(s)->function == 1)
                        set_data = reinterpret_cast<PFN_SetLoaderData>(reinterpret_cast<const LayerCreateInfo<LayerDeviceLink>*>(s)->link);
                if (!set_data || set_data(*out, q) != kSuccess) *static_cast<void**>(q) = *static_cast<void**>(*out);
                g_own_family = infos[add].family;
                g_own_queue.store(q, std::memory_order_release);
                tessera::logf("vulkan layer: own present queue (family %u, index %u)", g_own_family, infos[add].count - 1);
            }
        }
        t_dev_link = nullptr;
        t_dev_next = nullptr;
        t_next_create = nullptr;
        t_next_gdpa = nullptr;
    }
    AcquireSRWLockExclusive(&g_layer_lock);
    if (r == kSuccess && *out)
        if (DeviceSlot* s = slot_for(g_devices, dispatch_key(*out), true)) *s = {dispatch_key(*out), gdpa};
    if (mine) g_owned = r == kSuccess && *out ? dispatch_key(*out) : nullptr;
    ReleaseSRWLockExclusive(&g_layer_lock);
    if (mine && r == kSuccess) tessera::logf("vulkan layer: device %p paced", *out);
    // With an upscaler chosen, or one that may be chosen while the game runs (the TAA shaders are known).
    if (mine && r == kSuccess && (tessera::config_at_start().upscaler || tessera::config_at_start().taa_ps[0]))
        tessera::vkup::layer_device(owner.instance, phys, *out, reinterpret_cast<tessera::vkup::Fn>(gipa),
                                    reinterpret_cast<tessera::vkup::Fn>(gdpa));
    return r;
}

// Device lookups for a device that is not ours: the next layer's, untouched.
// Null when the device is ours (or unknown: a lookup without a device).
static PFN_GetDeviceProcAddr layer_foreign_gdpa(VkHandle device) {
    if (!device) return nullptr;
    void* const key = dispatch_key(device);
    AcquireSRWLockShared(&g_layer_lock);
    const DeviceSlot* s = key == g_owned ? nullptr : slot_for(g_devices, key, false);
    const PFN_GetDeviceProcAddr gdpa = s ? s->gdpa : nullptr;
    ReleaseSRWLockShared(&g_layer_lock);
    return gdpa;
}

// Our device destroyed: the next device that can present may be ours.
static void layer_device_gone(VkHandle device) {
    void* const key = dispatch_key(device);
    AcquireSRWLockExclusive(&g_layer_lock);
    if (DeviceSlot* s = slot_for(g_devices, key, false)) *s = {};
    if (key && key == g_owned) {
        g_owned = nullptr;
        for (const int idx : kDeviceFns) set_real(idx, nullptr);
        g_present.store(nullptr, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_layer_lock);
}

struct NegotiateLayerInterface {  // VkNegotiateLayerInterface
    int32_t sType;                // LAYER_NEGOTIATE_INTERFACE_STRUCT (1)
    void* pNext;
    uint32_t loaderLayerInterfaceVersion;
    PFN_GetInstanceProcAddr gipa;
    PFN_GetDeviceProcAddr gdpa;
    void* gpdpa;
};
// Only with a host in the process: the environment that enables the layer
// is inherited by child processes, which must not get it.
extern "C" VkResult VKAPI Tessera_vkNegotiateLoaderLayerInterfaceVersion(NegotiateLayerInterface* info) {
    if (!info || info->sType != 1 || info->loaderLayerInterfaceVersion < 2) return -3;
    if (!tessera::session_host_loaded()) return -3;
    info->loaderLayerInterfaceVersion = 2;
    info->gipa = &Tessera_vkGetInstanceProcAddr;
    info->gdpa = &Tessera_vkGetDeviceProcAddr;
    info->gpdpa = nullptr;
    return kSuccess;
}
#endif

#ifdef TESSERA_VULKAN_LAYER
// vk_present_thread: the device's queues are shared with the present thread,
// so the game's queue calls take g_submit_lock (uncontended but for a present
// in progress); the wait-idles first let the queued presents go. Next layer's
// functions of the layer's one device, set when the game looks them up.
namespace {
using PFN_QueueSubmitAny = VkResult(VKAPI*)(VkHandle, uint32_t, const void*, VkFence);  // also vkQueueBindSparse
using PFN_WaitIdle = VkResult(VKAPI*)(VkHandle);                                        // queue or device
std::atomic<PFN_QueueSubmitAny> g_next_submit{nullptr}, g_next_submit2{nullptr}, g_next_submit2khr{nullptr},
    g_next_bind_sparse{nullptr};
std::atomic<PFN_WaitIdle> g_next_queue_idle{nullptr}, g_next_device_idle{nullptr};

VkResult locked_submit(const std::atomic<PFN_QueueSubmitAny>& next, VkHandle queue, uint32_t n, const void* s,
                       VkFence fence, int kind = 0) {
    const PFN_QueueSubmitAny fn = next.load(std::memory_order_acquire);
    if (!fn) return kDeviceLost;
    AcquireSRWLockExclusive(&g_submit_lock);
    const VkResult r = fn(queue, n, s, fence);
    // Q3 under DXVK: the upscaler right after the submit that holds its inputs (vk_upscale.h).
    if (r == kSuccess && kind && tessera::vkup::layer_pending())
        tessera::vkup::layer_after_submit(queue, queue_family(queue), kind, n, s);
    ReleaseSRWLockExclusive(&g_submit_lock);
    return r;
}
VkResult locked_idle(const std::atomic<PFN_WaitIdle>& next, VkHandle h) {
    const PFN_WaitIdle fn = next.load(std::memory_order_acquire);
    if (!fn) return kDeviceLost;
    async_flush();
    AcquireSRWLockExclusive(&g_submit_lock);
    const VkResult r = fn(h);
    ReleaseSRWLockExclusive(&g_submit_lock);
    return r;
}
VkResult VKAPI Layer_vkQueueSubmit(VkHandle q, uint32_t n, const void* s, VkFence f) {
    return locked_submit(g_next_submit, q, n, s, f, 1);
}
VkResult VKAPI Layer_vkQueueSubmit2(VkHandle q, uint32_t n, const void* s, VkFence f) {
    return locked_submit(g_next_submit2, q, n, s, f, 2);
}
VkResult VKAPI Layer_vkQueueSubmit2KHR(VkHandle q, uint32_t n, const void* s, VkFence f) {
    return locked_submit(g_next_submit2khr, q, n, s, f, 2);
}
VkResult VKAPI Layer_vkQueueBindSparse(VkHandle q, uint32_t n, const void* s, VkFence f) {
    return locked_submit(g_next_bind_sparse, q, n, s, f);
}
VkResult VKAPI Layer_vkQueueWaitIdle(VkHandle q) { return locked_idle(g_next_queue_idle, q); }
VkResult VKAPI Layer_vkDeviceWaitIdle(VkHandle d) { return locked_idle(g_next_device_idle, d); }
std::atomic<PFN_WaitForPresent> g_next_wait_present{nullptr};
VkResult VKAPI Layer_vkWaitForPresentKHR(VkHandle d, VkSwapchainKHR sc, uint64_t id, uint64_t timeout) {
    const PFN_WaitForPresent fn = g_next_wait_present.load(std::memory_order_acquire);
    if (!fn) return kDeviceLost;
    if (!async_wait_queued(sc, id, 0, timeout)) return kTimeout;
    return fn(d, sc, id, timeout);
}
// vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index):
// the driver would hold it, and our present behind it, while the image it
// needs waits in our queue: the swap chain's queued presents go first.
using PFN_AcquireNext = VkResult(VKAPI*)(VkHandle, VkSwapchainKHR, uint64_t, uint64_t, uint64_t, uint32_t*);
// The images added for the present thread (VkChain::extra) stay free for it.
bool acquire_wait(VkSwapchainKHR sc, uint64_t& timeout) {
    uint32_t extra = 0;
    AcquireSRWLockShared(&g_vk_lock);
    if (const VkChain* c = vk_chain(sc)) extra = c->extra;
    ReleaseSRWLockShared(&g_vk_lock);
    return async_wait_queued(sc, UINT64_MAX, extra, timeout);
}
std::atomic<PFN_AcquireNext> g_next_acquire{nullptr};
VkResult VKAPI Layer_vkAcquireNextImageKHR(VkHandle d, VkSwapchainKHR sc, uint64_t timeout, uint64_t sem, uint64_t fence,
                                           uint32_t* index) {
    const PFN_AcquireNext fn = g_next_acquire.load(std::memory_order_acquire);
    if (!fn) return kDeviceLost;
    if (!acquire_wait(sc, timeout)) return timeout ? kTimeout : kNotReady;
    return fn(d, sc, timeout, sem, fence, index);
}
struct AcquireInfo {  // VkAcquireNextImageInfoKHR
    int32_t sType;
    const void* pNext;
    VkSwapchainKHR swapchain;
    uint64_t timeout, semaphore, fence;
    uint32_t deviceMask;
};
using PFN_AcquireNext2 = VkResult(VKAPI*)(VkHandle, const AcquireInfo*, uint32_t*);
std::atomic<PFN_AcquireNext2> g_next_acquire2{nullptr};
VkResult VKAPI Layer_vkAcquireNextImage2KHR(VkHandle d, const AcquireInfo* info, uint32_t* index) {
    const PFN_AcquireNext2 fn = g_next_acquire2.load(std::memory_order_acquire);
    if (!fn) return kDeviceLost;
    if (!info) return fn(d, info, index);
    AcquireInfo mine = *info;
    if (!acquire_wait(mine.swapchain, mine.timeout)) return mine.timeout ? kTimeout : kNotReady;
    return fn(d, &mine, index);
}

template <class F>
PFN_vkVoidFunction wrap_queue_call(std::atomic<F>& next, PFN_vkVoidFunction p, F mine) {
    next.store(reinterpret_cast<F>(p), std::memory_order_release);
    return reinterpret_cast<PFN_vkVoidFunction>(mine);
}
PFN_vkVoidFunction queue_function(const char* name, PFN_vkVoidFunction p) {
    if (!strcmp(name, "vkQueueSubmit")) return wrap_queue_call(g_next_submit, p, &Layer_vkQueueSubmit);
    if (!strcmp(name, "vkQueueSubmit2")) return wrap_queue_call(g_next_submit2, p, &Layer_vkQueueSubmit2);
    if (!strcmp(name, "vkQueueSubmit2KHR")) return wrap_queue_call(g_next_submit2khr, p, &Layer_vkQueueSubmit2KHR);
    if (!strcmp(name, "vkQueueBindSparse")) return wrap_queue_call(g_next_bind_sparse, p, &Layer_vkQueueBindSparse);
    if (!strcmp(name, "vkQueueWaitIdle")) return wrap_queue_call(g_next_queue_idle, p, &Layer_vkQueueWaitIdle);
    if (!strcmp(name, "vkDeviceWaitIdle")) return wrap_queue_call(g_next_device_idle, p, &Layer_vkDeviceWaitIdle);
    if (!strcmp(name, "vkWaitForPresentKHR")) return wrap_queue_call(g_next_wait_present, p, &Layer_vkWaitForPresentKHR);
    if (!strcmp(name, "vkAcquireNextImageKHR")) return wrap_queue_call(g_next_acquire, p, &Layer_vkAcquireNextImageKHR);
    if (!strcmp(name, "vkAcquireNextImage2KHR")) return wrap_queue_call(g_next_acquire2, p, &Layer_vkAcquireNextImage2KHR);
    return nullptr;
}
}  // namespace
#endif

PFN_vkVoidFunction own_device_function(const char* name, PFN_vkVoidFunction p) {
    if (!strcmp(name, "vkGetDeviceQueue")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceQueue);
    if (!strcmp(name, "vkGetDeviceQueue2")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceQueue2);
    if (!strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkDestroyDevice);
#ifdef TESSERA_VULKAN_LAYER
    if (!strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&Layer_vkCreateInstance);
    if (!strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Layer_vkCreateDevice);
#else
    if (!strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateInstance);
    if (!strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateDevice);
#endif
    if (!strcmp(name, "vkCreateSwapchainKHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkCreateSwapchainKHR);
    if (!strcmp(name, "vkDestroySwapchainKHR"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkDestroySwapchainKHR);
    return p;
}

// Device-level lookups: present gets the wrapper.
extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetDeviceProcAddr(VkHandle device, const char* name) {
#ifdef TESSERA_VULKAN_LAYER
    if (const PFN_GetDeviceProcAddr foreign = layer_foreign_gdpa(device)) return foreign(device, name);
#endif
    const auto gdpa = real<PFN_GetDeviceProcAddr>(tessera::exports::kvkGetDeviceProcAddr);
    if (!gdpa) return nullptr;
    const PFN_vkVoidFunction p = gdpa(device, name);
    if (!p || !name) return p;
    if (!strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkQueuePresentKHR);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceProcAddr);
    if (!strncmp(name, "vkLatency", 9) || !strcmp(name, "vkSetLatencyMarkerNV"))
        return latency_function(device, name, p);
#ifdef TESSERA_VULKAN_LAYER
    if (device)
        if (const PFN_vkVoidFunction w = queue_function(name, p)) return w;
    if (device && (tessera::config_at_start().upscaler || tessera::config_at_start().taa_ps[0]))
        if (const auto w = tessera::vkup::layer_function(name, reinterpret_cast<tessera::vkup::Fn>(p)))
            return reinterpret_cast<PFN_vkVoidFunction>(w);
#endif
    return own_device_function(name, p);
}

extern "C" PFN_vkVoidFunction VKAPI Tessera_vkGetInstanceProcAddr(VkHandle instance, const char* name) {
#ifdef TESSERA_VULKAN_LAYER
    // The layer's own creation entry points; everything else is this
    // instance's next layer, untouched (device functions are given per device).
    if (!name) return nullptr;
    if (!strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&Layer_vkCreateInstance);
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetInstanceProcAddr);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&Tessera_vkGetDeviceProcAddr);
    if (!strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&Layer_vkCreateDevice);
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties"))
        return reinterpret_cast<PFN_vkVoidFunction>(&Layer_vkEnumerateDeviceExtensionProperties);
    if (!instance) return nullptr;
    AcquireSRWLockShared(&g_layer_lock);
    const InstanceSlot* s = slot_for(g_instances, dispatch_key(instance), false);
    const PFN_GetInstanceProcAddr next = s ? s->gipa : nullptr;
    ReleaseSRWLockShared(&g_layer_lock);
    return next ? next(instance, name) : nullptr;
#endif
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
