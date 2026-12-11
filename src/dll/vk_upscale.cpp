// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 under DXVK, the Vulkan layer's side (see vk_upscale.h): the upscaler on
// DXVK's device, in our own command buffer submitted right after the DXVK
// submit that holds the request's marker copy.
//
// Threads: configure and push come from the game's thread (D3D11 layer), the
// copy wrappers from DXVK's command thread, layer_after_submit from DXVK's
// submit thread (under the layer's submit lock, so the queue is ours there).
// The upscaler is made, used and destroyed on the submit thread only.
#include "vk_upscale.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>

#include "config.h"
#include "ffx_abi.h"
#include "log.h"

#if defined(_WIN64)
namespace tessera::vkup {
namespace {
using namespace tessera::ffx;
using VkResult = int32_t;
using Handle = void*;      // dispatchable
using NdHandle = uint64_t;  // non-dispatchable
using PFN_Void = void (*)();
using PFN_Gdpa = PFN_Void (*)(Handle, const char*);
constexpr VkResult kSuccess = 0;

// ---- The few Vulkan declarations used (vulkan_core.h) ----
struct PoolInfo {  // VkCommandPoolCreateInfo
    int32_t sType;
    const void* pNext;
    uint32_t flags, family;
};
struct AllocInfo {  // VkCommandBufferAllocateInfo
    int32_t sType;
    const void* pNext;
    NdHandle pool;
    int32_t level;
    uint32_t count;
};
struct BeginInfo {  // VkCommandBufferBeginInfo
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    const void* inheritance;
};
struct FenceInfo {  // VkFenceCreateInfo
    int32_t sType;
    const void* pNext;
    uint32_t flags;
};
struct SubmitInfo {  // VkSubmitInfo
    int32_t sType;
    const void* pNext;
    uint32_t wait_count;
    const NdHandle* waits;
    const uint32_t* wait_stages;
    uint32_t cmd_count;
    const Handle* cmds;
    uint32_t signal_count;
    const NdHandle* signals;
};
struct CmdSubmitInfo {  // VkCommandBufferSubmitInfo
    int32_t sType;
    const void* pNext;
    Handle cmd;
    uint32_t device_mask;
};
struct SubmitInfo2 {  // VkSubmitInfo2
    int32_t sType;
    const void* pNext;
    uint32_t flags, wait_count;
    const void* waits;
    uint32_t cmd_count;
    const CmdSubmitInfo* cmds;
    uint32_t signal_count;
    const void* signals;
};
struct MemoryBarrier {  // VkMemoryBarrier
    int32_t sType;
    const void* pNext;
    uint32_t src, dst;
};
struct CopyImageInfo2 {  // VkCopyImageInfo2
    int32_t sType;
    const void* pNext;
    NdHandle src;
    int32_t src_layout;
    NdHandle dst;
    int32_t dst_layout;
    uint32_t count;
    const void* regions;
};
constexpr int32_t kStSubmit = 4, kStFence = 8, kStPool = 39, kStAlloc = 40, kStBegin = 42, kStMemoryBarrier = 46;
constexpr uint32_t kPoolReset = 2, kOneTime = 1, kFenceSignaled = 1;
constexpr uint32_t kAllCommands = 0x10000, kMemoryRead = 0x8000, kMemoryWrite = 0x10000;
constexpr int32_t kLayoutGeneral = 1, kLayoutColorAttachment = 2, kLayoutShaderRead = 5, kLayoutTransferSrc = 6,
                  kLayoutTransferDst = 7;
constexpr int32_t kFmtR8G8B8A8Unorm = 37, kFmtR16G16Float = 83, kFmtR16G16B16A16Float = 97, kFmtR32Float = 100,
                  kFmtB10G11R11Float = 122;

using PFN_CreatePool = VkResult (*)(Handle, const PoolInfo*, const void*, NdHandle*);
using PFN_DestroyPool = void (*)(Handle, NdHandle, const void*);
using PFN_AllocCmd = VkResult (*)(Handle, const AllocInfo*, Handle*);
using PFN_Begin = VkResult (*)(Handle, const BeginInfo*);
using PFN_End = VkResult (*)(Handle);
using PFN_ResetCmd = VkResult (*)(Handle, uint32_t);
using PFN_CreateFence = VkResult (*)(Handle, const FenceInfo*, const void*, NdHandle*);
using PFN_DestroyFence = void (*)(Handle, NdHandle, const void*);
using PFN_FenceStatus = VkResult (*)(Handle, NdHandle);
using PFN_ResetFences = VkResult (*)(Handle, uint32_t, const NdHandle*);
using PFN_WaitFences = VkResult (*)(Handle, uint32_t, const NdHandle*, uint32_t, uint64_t);
using PFN_Submit = VkResult (*)(Handle, uint32_t, const SubmitInfo*, NdHandle);
using PFN_Barrier = void (*)(Handle, uint32_t, uint32_t, uint32_t, uint32_t, const MemoryBarrier*, uint32_t,
                             const void*, uint32_t, const void*);
using PFN_CopyImage = void (*)(Handle, NdHandle, int32_t, NdHandle, int32_t, uint32_t, const void*);
using PFN_CopyImage2 = void (*)(Handle, const CopyImageInfo2*);

struct Vk {
    PFN_CreatePool create_pool;
    PFN_DestroyPool destroy_pool;
    PFN_AllocCmd alloc_cmd;
    PFN_Begin begin;
    PFN_End end;
    PFN_ResetCmd reset_cmd;
    PFN_CreateFence create_fence;
    PFN_DestroyFence destroy_fence;
    PFN_FenceStatus fence_status;
    PFN_ResetFences reset_fences;
    PFN_WaitFences wait_fences;
    PFN_Submit submit;
    PFN_Barrier barrier;
};

// ---- State ----
constexpr int kRing = 8;       // our command buffers in flight
constexpr int kQueued = 4;     // requests waiting for their marker copy
constexpr int kTags = 8;       // command buffers holding a marker copy, waiting for their submit
struct Slot {
    Handle cmd;
    NdHandle fence;
    uint64_t serial;  // the recording it holds (g_serial)
};
struct Tag {
    Handle cmd;  // null: free
    Request req;
};
struct Config {
    int backend, preset;
    uint32_t rw, rh, ow, oh;
    uint32_t flags;  // kStandardDepth
    uint64_t marker;
    uint32_t gen;  // bumped on every change
};

SRWLOCK g_lock = SRWLOCK_INIT;  // the device, the config, the request queue and the tags
Handle g_device = nullptr;
Handle g_app_instance = nullptr, g_app_phys = nullptr;  // DXVK's own handles (what the upscalers get)
PFN_Gdpa g_gdpa = nullptr;  // the next layer's (calls from here and from the upscalers skip ours)
Vk g_vk = {};
Config g_cfg = {};
Request g_queue[kQueued];
int g_queue_n = 0;
Tag g_tags[kTags];
std::atomic<int> g_tags_n{0};
std::atomic<uint64_t> g_marker{0};
std::atomic<uint32_t> g_state{0};
std::atomic<uint32_t> g_runs{0};   // requests submitted
std::atomic<int> g_drops{0};       // requests dropped in a row (a success resets it)
constexpr int kMaxDrops = 8;       // then the upscaler is marked failed: the game keeps its TAA
std::atomic<PFN_CopyImage> g_next_copy{nullptr};
std::atomic<PFN_CopyImage2> g_next_copy2{nullptr}, g_next_copy2khr{nullptr};

// Under g_work.
NdHandle g_pool = 0;
uint32_t g_pool_family = UINT32_MAX;
Slot g_ring[kRing];
int g_next_slot = 0;
uint64_t g_serial = 0;  // recordings started
uint32_t g_made_gen = 0;  // the config the upscaler was made for
uint32_t g_made_ow = 0, g_made_oh = 0;  // its output size (the output texture may be larger)
uint32_t g_made_flags = 0;               // its configure flags (kStandardDepth)
int g_made_backend = 0;
bool g_failed = false;
bool g_ready = false;              // the upscaler of g_made_gen can record
SRWLOCK g_work = SRWLOCK_INIT;     // the upscaler, the ring, the views: made by the game's thread, used by the submit thread

HMODULE g_ffx_dll = nullptr;
FfxCreateFn g_ffx_create = nullptr;
FfxDestroyFn g_ffx_destroy = nullptr;
FfxDispatchFn g_ffx_dispatch = nullptr;
FfxContext g_ffx = nullptr;

const char* backend_name(int b) { return b == kDlss ? "DLSS" : b == kFsr ? "FSR" : b == kXess ? "XeSS" : "?"; }

bool cache_dir(wchar_t* out, size_t size) {
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TESSERA_DATA_DIR", base, MAX_PATH);
    if (n && n < MAX_PATH) return swprintf_s(out, size, L"%s\\upscalers", base) >= 0;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    return n && n < MAX_PATH && swprintf_s(out, size, L"%s\\Tessera\\upscalers", base) >= 0;
}

HMODULE load_cached(const wchar_t* file) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    if (!cache_dir(dir, MAX_PATH) || swprintf_s(path, L"%s\\%s", dir, file) < 0) return nullptr;
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) logf("upscaler (Vulkan): %ls did not load (%lu)", path, GetLastError());
    return m;
}

void on_ffx_message(uint32_t type, const wchar_t* message) {
    static int s_lines = 0;
    if (s_lines++ < 50 && message) logf("upscaler (Vulkan): FSR %s: %ls", type == 0 ? "error" : "warning", message);
}

bool load_ffx() {
    if (g_ffx_dll) return true;
    // The upscaler first, by full path: the loader then finds it loaded by name.
    if (!load_cached(L"amd_fidelityfx_upscaler_vk.dll")) return false;
    HMODULE m = load_cached(L"amd_fidelityfx_loader_vk.dll");
    if (!m) return false;
    g_ffx_create = reinterpret_cast<FfxCreateFn>(GetProcAddress(m, "ffxCreateContext"));
    g_ffx_destroy = reinterpret_cast<FfxDestroyFn>(GetProcAddress(m, "ffxDestroyContext"));
    g_ffx_dispatch = reinterpret_cast<FfxDispatchFn>(GetProcAddress(m, "ffxDispatch"));
    if (!g_ffx_create || !g_ffx_destroy || !g_ffx_dispatch) {
        logf("upscaler (Vulkan): the FidelityFX loader lacks its entry points");
        return false;
    }
    g_ffx_dll = m;
    return true;
}

uint32_t ffx_format(int32_t f) {
    switch (f) {
        case kFmtR16G16B16A16Float: return kFfxR16G16B16A16Float;
        case kFmtR16G16Float: return kFfxR16G16Float;
        case kFmtR32Float: return kFfxR32Float;
        case kFmtB10G11R11Float: return kFfxR11G11B10Float;
        case kFmtR8G8B8A8Unorm: return kFfxR8G8B8A8Unorm;
        default: return 0;
    }
}
uint32_t ffx_state(int32_t layout) {
    switch (layout) {
        case kLayoutGeneral: return kFfxStateUav;
        case kLayoutShaderRead: return kFfxStatePixelComputeRead;
        case kLayoutColorAttachment: return kFfxStateRenderTarget;
        case kLayoutTransferSrc: return kFfxStateCopySrc;
        case kLayoutTransferDst: return kFfxStateCopyDest;
        default: return 0;
    }
}
FfxResource ffx_res(const Image& i, bool uav) {
    FfxResource r = {};
    r.resource = reinterpret_cast<void*>(i.image);
    r.desc.type = kFfxTexture2d;
    r.desc.format = ffx_format(i.format);
    r.desc.width = i.w, r.desc.height = i.h, r.desc.depth = 1, r.desc.mip_count = 1;
    r.desc.usage = uav ? kFfxUsageUav : 0;
    r.state = ffx_state(i.layout);
    return r;
}

// ---- XeSS (xess.h, xess_vk.h; pack 8) ----
using XessContext = struct XessHandle*;
struct XessCoord {
    uint32_t x, y;
};
struct SubRange {  // VkImageSubresourceRange
    uint32_t aspect, base_mip, mips, base_layer, layers;
};
struct XessView {  // xess_vk_image_view_info
    NdHandle view, image;
    SubRange range;
    int32_t format;
    uint32_t w, h;
};
struct XessExecute {  // xess_vk_execute_params_t
    XessView color, velocity, depth, exposure_tex, responsive, output;
    float jitter_x, jitter_y, exposure;
    uint32_t reset, input_w, input_h;
    XessCoord color_base, motion_base, depth_base, responsive_base, reserved, output_base;
};
struct XessInit {  // xess_vk_init_params_t
    XessCoord output;
    int quality;
    uint32_t flags, creation_mask, visible_mask;
    NdHandle buffer_heap;
    uint64_t buffer_offset;
    NdHandle texture_heap;
    uint64_t texture_offset;
    NdHandle pipeline_cache;
};
static_assert(sizeof(XessView) == 48 && sizeof(XessExecute) == 360 && sizeof(XessInit) == 64, "XeSS Vulkan parameter blocks");
using XessCreateFn = int (*)(Handle instance, Handle phys, Handle device, XessContext* out);
using XessBuildFn = int (*)(XessContext ctx, NdHandle cache, bool blocking, uint32_t flags);
using XessInitFn = int (*)(XessContext ctx, const XessInit* p);
using XessExecuteFn = int (*)(XessContext ctx, Handle cmd, const XessExecute* p);
using XessDestroyFn = int (*)(XessContext ctx);
using XessStatusFn = int (*)(XessContext ctx);
using XessRangeFn = int (*)(XessContext ctx, const XessCoord* out, int quality, XessCoord* optimal, XessCoord* min, XessCoord* max);
using XessLogFn = void (*)(const char* message, int level);
using XessSetLogFn = int (*)(XessContext ctx, int level, XessLogFn fn);
constexpr int kXessOk = 0, kXessInProgress = -9;
constexpr uint32_t kXessInvertedDepth = 1u << 1, kXessAutoExposure = 1u << 8;
struct XessMode {
    int quality;
    float ratio;
};
constexpr XessMode kXessModes[] = {{106, 1.0f}, {105, 1.3f}, {104, 1.5f}, {103, 1.7f},
                                   {102, 2.0f}, {101, 2.3f}, {100, 3.0f}};

struct ViewInfo {  // VkImageViewCreateInfo
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    NdHandle image;
    int32_t view_type, format;
    int32_t components[4];
    SubRange range;
};
struct ImageBarrier {  // VkImageMemoryBarrier
    int32_t sType;
    const void* pNext;
    uint32_t src, dst;
    int32_t old_layout, new_layout;
    uint32_t src_family, dst_family;
    NdHandle image;
    SubRange range;
};
constexpr int32_t kStViewInfo = 15, kStImageBarrier = 45;
using PFN_CreateView = VkResult (*)(Handle, const ViewInfo*, const void*, NdHandle*);
using PFN_DestroyView = void (*)(Handle, NdHandle, const void*);
PFN_CreateView g_create_view = nullptr;
PFN_DestroyView g_destroy_view = nullptr;

HMODULE g_xess_dll = nullptr;
XessCreateFn g_xess_create = nullptr;
XessBuildFn g_xess_build = nullptr;
XessInitFn g_xess_init = nullptr;
XessExecuteFn g_xess_execute = nullptr;
XessDestroyFn g_xess_destroy = nullptr;
XessStatusFn g_xess_status = nullptr;
XessRangeFn g_xess_range = nullptr;
XessSetLogFn g_xess_set_log = nullptr;
XessContext g_xess = nullptr;
XessCoord g_xess_lo = {}, g_xess_hi = {};

void on_xess_log(const char* message, int level) {
    static int s_lines = 0;
    if (level >= 2 && s_lines++ < 50 && message) logf("upscaler (Vulkan): XeSS: %s", message);
}

bool load_xess() {
    if (g_xess_dll) return true;
    HMODULE m = load_cached(L"libxess.dll");
    if (!m) return false;
    g_xess_create = reinterpret_cast<XessCreateFn>(GetProcAddress(m, "xessVKCreateContext"));
    g_xess_build = reinterpret_cast<XessBuildFn>(GetProcAddress(m, "xessVKBuildPipelines"));
    g_xess_init = reinterpret_cast<XessInitFn>(GetProcAddress(m, "xessVKInit"));
    g_xess_execute = reinterpret_cast<XessExecuteFn>(GetProcAddress(m, "xessVKExecute"));
    g_xess_destroy = reinterpret_cast<XessDestroyFn>(GetProcAddress(m, "xessDestroyContext"));
    g_xess_status = reinterpret_cast<XessStatusFn>(GetProcAddress(m, "xessGetPipelineBuildStatus"));
    g_xess_range = reinterpret_cast<XessRangeFn>(GetProcAddress(m, "xessGetOptimalInputResolution"));
    g_xess_set_log = reinterpret_cast<XessSetLogFn>(GetProcAddress(m, "xessSetLoggingCallback"));
    if (!g_xess_create || !g_xess_build || !g_xess_init || !g_xess_execute || !g_xess_destroy || !g_xess_status ||
        !g_xess_range) {
        logf("upscaler (Vulkan): libxess.dll lacks its Vulkan entry points");
        return false;
    }
    g_xess_dll = m;
    return true;
}

// Image views (the upscalers take views), by image and the D3D11 layer's id; made on the submit
// thread; one is freed only once no command buffer of ours that used it is in flight.
constexpr int kViews = 16;
struct View {
    NdHandle image, view;
    int32_t format;
    uint32_t id;
    uint64_t used;  // the last recording (g_serial) that used it
};
View g_views[kViews];

// All our command buffers done (bounded: a hung GPU must not hang the caller).
bool ring_idle(DWORD ms) {
    NdHandle f[kRing];
    uint32_t n = 0;
    for (const Slot& s : g_ring)
        if (s.fence) f[n++] = s.fence;
    return !n || g_vk.wait_fences(g_device, n, f, 1, static_cast<uint64_t>(ms) * 1000000ull) == kSuccess;
}

void clear_views() {
    for (View& v : g_views) {
        if (v.view && g_destroy_view) g_destroy_view(g_device, v.view, nullptr);
        v = {};
    }
}

NdHandle view_of(const Image& i) {
    View* free_view = nullptr;
    for (View& v : g_views) {
        if (v.image == i.image && v.id == i.id && v.format == i.format) {
            v.used = g_serial;
            return v.view;
        }
        if (!v.image && !free_view) free_view = &v;
    }
    if (!free_view) {
        // The least recently used view no command buffer in flight still holds (never one of this recording).
        uint64_t oldest_busy = UINT64_MAX;
        for (const Slot& s : g_ring)
            if (s.fence && s.serial && g_vk.fence_status(g_device, s.fence) != kSuccess && s.serial < oldest_busy)
                oldest_busy = s.serial;
        for (View& v : g_views)
            if (v.used < oldest_busy && v.used != g_serial && (!free_view || v.used < free_view->used)) free_view = &v;
        if (!free_view) return 0;  // all in use: this frame is dropped
        if (g_destroy_view) g_destroy_view(g_device, free_view->view, nullptr);
        *free_view = {};
    }
    const ViewInfo vi{kStViewInfo, nullptr, 0, i.image, 1, i.format, {0, 0, 0, 0}, {1, 0, 1, 0, 1}};
    NdHandle view = 0;
    if (!g_create_view || g_create_view(g_device, &vi, nullptr, &view) != kSuccess) return 0;
    *free_view = {i.image, view, i.format, i.id, g_serial};
    return view;
}

void ngx_release_feature();
bool make_ngx(const Config& c);

void destroy_upscaler() {
    ngx_release_feature();
    if (g_ffx && g_ffx_destroy) g_ffx_destroy(&g_ffx, nullptr);
    g_ffx = nullptr;
    if (g_xess && g_xess_destroy) g_xess_destroy(g_xess);
    g_xess = nullptr;
    g_made_backend = 0;
    g_ready = false;
}

void destroy_ring() {
    for (Slot& s : g_ring) {
        if (s.fence) g_vk.destroy_fence(g_device, s.fence, nullptr);
        s = {};
    }
    if (g_pool) g_vk.destroy_pool(g_device, g_pool, nullptr);  // frees its command buffers
    g_pool = 0;
    g_pool_family = UINT32_MAX;
}

bool make_ring(uint32_t family) {
    if (g_pool && g_pool_family == family) return true;
    if (g_pool && !ring_idle(1000)) return false;
    destroy_ring();
    const PoolInfo pi{kStPool, nullptr, kPoolReset, family};
    if (g_vk.create_pool(g_device, &pi, nullptr, &g_pool) != kSuccess) {
        g_pool = 0;
        return false;
    }
    g_pool_family = family;
    for (Slot& s : g_ring) {
        const AllocInfo ai{kStAlloc, nullptr, g_pool, 0, 1};
        const FenceInfo fi{kStFence, nullptr, kFenceSignaled};
        if (g_vk.alloc_cmd(g_device, &ai, &s.cmd) != kSuccess ||
            g_vk.create_fence(g_device, &fi, nullptr, &s.fence) != kSuccess) {
            destroy_ring();
            return false;
        }
        // Dispatchable: the loader's table pointer, as the device's (the driver keeps its own after it).
        *static_cast<void**>(s.cmd) = *static_cast<void**>(g_device);
    }
    return true;
}

void set_state() {
    uint32_t s = g_device ? kDevice : 0;
    if (g_ready) s |= kReady;
    if (g_failed) s |= kFailed;
    g_state.store(s, std::memory_order_relaxed);
}

// The upscaler for config c (on the game's thread, under g_work). XeSS builds its pipelines in the
// background: finish_upscaler makes it ready once they are built.
void make_upscaler(const Config& c) {
    g_made_gen = c.gen;
    g_made_ow = c.ow, g_made_oh = c.oh;
    g_made_flags = c.flags;
    g_drops.store(0, std::memory_order_relaxed);
    if (!ring_idle(1000)) {  // the old one's work first; never released under the GPU
        logf("upscaler (Vulkan): our queue is still busy; %s off", backend_name(c.backend));
        g_failed = true;
        return;
    }
    destroy_upscaler();
    clear_views();
    g_failed = true;
    if (c.backend == kFsr) {
        if (!load_ffx()) return;
        FfxBackendVk be = {{kFfxBackendVk, nullptr}, g_device, g_app_phys, reinterpret_cast<PFN_Void (*)(void*, const char*)>(g_gdpa)};
        FfxCreateUpscale cd = {};
        cd.header = {kFfxCreateUpscale, &be.header};
        cd.flags = kFfxHdr | ((c.flags & kStandardDepth) ? 0u : kFfxDepthInverted | kFfxDepthInfinite) | kFfxAutoExposure |
                   kFfxDynamicResolution;
        cd.max_render = {c.rw, c.rh};
        cd.max_upscale = {c.ow, c.oh};
        cd.message = &on_ffx_message;
        const uint32_t r = g_ffx_create(&g_ffx, &cd.header, nullptr);
        if (r != 0 || !g_ffx) {
            logf("upscaler (Vulkan): FSR %ux%u -> %ux%u not created (%u)", c.rw, c.rh, c.ow, c.oh, r);
            g_ffx = nullptr;
            return;
        }
        g_ready = true;
    } else if (c.backend == kXess) {
        if (!load_xess()) return;
        int r = g_xess_create(g_app_instance, g_app_phys, g_device, &g_xess);
        if (r != kXessOk || !g_xess) {
            logf("upscaler (Vulkan): XeSS context not created (%d)", r);
            g_xess = nullptr;
            return;
        }
        if (g_xess_set_log) g_xess_set_log(g_xess, 2, &on_xess_log);
        r = g_xess_build(g_xess, 0, false, ((c.flags & kStandardDepth) ? 0u : kXessInvertedDepth) | kXessAutoExposure);
        if (r != kXessOk) {
            logf("upscaler (Vulkan): XeSS pipelines not built (%d)", r);
            return;
        }
    } else if (c.backend == kDlss) {
        // NGX's device extensions and DXVK without VK_EXT_descriptor_heap were decided when the device was
        // made (vk_present.cpp): DLSS chosen only later, while the game runs, waits for the next start.
        if (config_at_start().upscaler != 1) {
            logf("upscaler (Vulkan): DLSS on DXVK needs DLSS chosen when the game starts; the game keeps its TAA");
            return;
        }
        if (!make_ngx(c)) return;
        g_ready = true;  // the feature itself is made in the first frame's command buffer
    } else {
        logf("upscaler (Vulkan): %s is not available on DXVK yet", backend_name(c.backend));
        return;
    }
    g_made_backend = c.backend;
    g_failed = false;
    logf("upscaler (Vulkan): %s %ux%u -> %ux%u on DXVK's device", backend_name(c.backend), c.rw, c.rh, c.ow, c.oh);
}

void finish_upscaler(const Config& c) {
    if (g_made_backend != kXess || !g_xess) return;
    const int st = g_xess_status(g_xess);
    if (st == kXessInProgress) return;
    XessInit ip = {};
    ip.output = {c.ow, c.oh};
    const float ratio = static_cast<float>(c.ow) / static_cast<float>(c.rw);
    const XessMode* best = &kXessModes[0];
    for (const XessMode& m : kXessModes)
        if (fabsf(m.ratio - ratio) < fabsf(best->ratio - ratio)) best = &m;
    ip.quality = best->quality;
    ip.flags = ((c.flags & kStandardDepth) ? 0u : kXessInvertedDepth) | kXessAutoExposure;
    const int r = st == kXessOk ? g_xess_init(g_xess, &ip) : st;
    if (r != kXessOk) {
        logf("upscaler (Vulkan): XeSS %ux%u not initialised (%d)", c.ow, c.oh, r);
        g_failed = true;
        return;
    }
    XessCoord opt = {};
    const int rr = g_xess_range ? g_xess_range(g_xess, &ip.output, best->quality, &opt, &g_xess_lo, &g_xess_hi) : -1;
    if (rr != kXessOk || !g_xess_hi.x || !g_xess_hi.y) {
        logf("upscaler (Vulkan): XeSS render sizes for %ux%u unknown (%d)", c.ow, c.oh, rr);
        g_failed = true;
        return;
    }
    g_ready = true;
    logf("upscaler (Vulkan): XeSS ready, quality %d, render sizes %ux%u..%ux%u", best->quality, g_xess_lo.x, g_xess_lo.y,
         g_xess_hi.x, g_xess_hi.y);
}

// Inputs in SHADER_READ_ONLY_OPTIMAL, the output in GENERAL (XeSS and NGX require it); `back` returns them.
uint32_t layout_barriers(const Image* const (&imgs)[4], ImageBarrier (&to)[4], ImageBarrier (&back)[4]) {
    uint32_t n = 0;
    for (int i = 0; i < 4; ++i) {
        const int32_t want = i < 3 ? kLayoutShaderRead : kLayoutGeneral;
        if (imgs[i]->layout == want) continue;
        to[n] = {kStImageBarrier, nullptr, kMemoryWrite, kMemoryRead | kMemoryWrite, imgs[i]->layout, want,
                 ~0u, ~0u, imgs[i]->image, {1, 0, 1, 0, 1}};
        back[n] = to[n];
        back[n].old_layout = want, back[n].new_layout = imgs[i]->layout;
        ++n;
    }
    return n;
}

bool record_xess(Handle cmd, const Request& q) {
    if (q.render_w < g_xess_lo.x || q.render_h < g_xess_lo.y || q.render_w > g_xess_hi.x || q.render_h > g_xess_hi.y) {
        static int s_logged = 0;
        if (s_logged++ < 5) logf("upscaler (Vulkan): render size %ux%u outside XeSS's range", q.render_w, q.render_h);
        return false;
    }
    const Image* imgs[4] = {&q.color, &q.motion, &q.depth, &q.output};
    NdHandle views[4];
    for (int i = 0; i < 4; ++i)
        if (!(views[i] = view_of(*imgs[i]))) return false;
    auto xv = [&](int i) {
        return XessView{views[i], imgs[i]->image, {1, 0, 1, 0, 1}, imgs[i]->format, imgs[i]->w, imgs[i]->h};
    };
    ImageBarrier to[4], back[4];
    const uint32_t n = layout_barriers(imgs, to, back);
    if (n) g_vk.barrier(cmd, kAllCommands, kAllCommands, 0, 0, nullptr, 0, nullptr, n, to);
    XessExecute e = {};
    e.color = xv(0), e.velocity = xv(1), e.depth = xv(2), e.output = xv(3);
    e.jitter_x = q.jitter_x, e.jitter_y = q.jitter_y;
    e.exposure = 1.0f;
    e.reset = q.reset;
    e.input_w = q.render_w, e.input_h = q.render_h;
    const int r = g_xess_execute(g_xess, cmd, &e);
    if (n) g_vk.barrier(cmd, kAllCommands, kAllCommands, 0, 0, nullptr, 0, nullptr, n, back);
    if (r != kXessOk) {
        static int s_logged = 0;
        if (s_logged++ < 5) logf("upscaler (Vulkan): XeSS execute failed (%d)", r);
        return false;
    }
    return true;
}

// ---- NGX: DLSS through the driver's _nvngx.dll (nvsdk_ngx_defs_vk.h, MIT; entry points as the runtime exports them) ----
struct NgxD3D11Res;
struct NgxD3D12Res;
// The runtime's parameter block (a C++ interface; the overloads' declaration order fixes the vtable, as in ngx.cpp).
struct NgxParameter {
    virtual void Set(const char* name, unsigned long long v) = 0;
    virtual void Set(const char* name, float v) = 0;
    virtual void Set(const char* name, double v) = 0;
    virtual void Set(const char* name, unsigned int v) = 0;
    virtual void Set(const char* name, int v) = 0;
    virtual void Set(const char* name, NgxD3D11Res* v) = 0;
    virtual void Set(const char* name, NgxD3D12Res* v) = 0;
    virtual void Set(const char* name, void* v) = 0;
    virtual uint32_t Get(const char* name, unsigned long long* v) const = 0;
    virtual uint32_t Get(const char* name, float* v) const = 0;
    virtual uint32_t Get(const char* name, double* v) const = 0;
    virtual uint32_t Get(const char* name, unsigned int* v) const = 0;
    virtual uint32_t Get(const char* name, int* v) const = 0;
    virtual uint32_t Get(const char* name, NgxD3D11Res** v) const = 0;
    virtual uint32_t Get(const char* name, NgxD3D12Res** v) const = 0;
    virtual uint32_t Get(const char* name, void** v) const = 0;
    virtual void Reset() = 0;
};
struct NgxHandle;
struct NgxResourceVk {  // NVSDK_NGX_Resource_VK, an image view
    XessView view;      // NVSDK_NGX_ImageViewInfo_VK has the same layout
    int32_t type;       // 0: image view
    bool read_write;
};
using NgxLogFn = void (*)(const char* message, int level, int source);
struct NgxPathList {
    const wchar_t* const* path;
    unsigned int length;
};
struct NgxLogging {
    NgxLogFn callback;
    int minimum_level;
    bool disable_other_sinks;
};
struct NgxCommonInfo {
    NgxPathList paths;
    void* internal;
    NgxLogging logging;
};
using NgxInitFn = uint32_t (*)(const char* project, int engine, const char* engine_version, const wchar_t* data,
                               Handle instance, Handle phys, Handle device, PFN_Void gipa, PFN_Void gdpa, int version,
                               const NgxCommonInfo* info);
using NgxParamsFn = uint32_t (*)(NgxParameter** out);
using NgxDestroyParamsFn = uint32_t (*)(NgxParameter* p);
using NgxCreateFn = uint32_t (*)(Handle device, Handle cmd, int feature, NgxParameter* p, NgxHandle** out);
using NgxReleaseFn = uint32_t (*)(NgxHandle* h);
using NgxEvaluateFn = uint32_t (*)(Handle cmd, const NgxHandle* h, const NgxParameter* p, void* progress);
using NgxShutdownFn = uint32_t (*)(Handle device);
bool ngx_failed(uint32_t r) { return (r & 0xFFF00000u) == 0xBAD00000u; }
constexpr char kNgxProject[] = "6f1c2a7e-3b5d-4e8a-9c21-7d4b0e5f3a19";  // Tessera's own (as ngx.cpp)
constexpr int kNgxApiVersion = 0x15, kNgxSuperSampling = 1, kNgxQualityMax = 2, kNgxQualityDlaa = 5;
constexpr int kNgxFlags = (1 << 0) | (1 << 1) | (1 << 6);  // HDR, low-res MV, auto exposure
constexpr int kNgxDepthInverted = 1 << 3;

HMODULE g_ngx_rt = nullptr;
NgxInitFn g_ngx_init = nullptr;
NgxParamsFn g_ngx_alloc = nullptr, g_ngx_caps = nullptr;
NgxDestroyParamsFn g_ngx_destroy = nullptr;
NgxCreateFn g_ngx_create = nullptr;
NgxReleaseFn g_ngx_release = nullptr;
NgxEvaluateFn g_ngx_evaluate = nullptr;
NgxShutdownFn g_ngx_shutdown = nullptr;
Handle g_ngx_device = nullptr;  // the device NGX was initialised for
NgxParameter* g_ngx_params = nullptr;
NgxHandle* g_ngx_feature = nullptr;
bool g_ngx_create_pending = false;  // the feature is made in the first frame's command buffer
wchar_t g_ngx_data[MAX_PATH], g_ngx_cache[MAX_PATH];
const wchar_t* g_ngx_paths[1];

void on_ngx_log(const char* message, int, int) {
    static int s_lines = 0;
    if (s_lines++ >= 100 || !message) return;
    char line[512];
    size_t n = strnlen(message, sizeof line - 1);
    memcpy(line, message, n);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) --n;
    line[n] = 0;
    logf("upscaler (Vulkan): ngx: %s", line);
}

bool load_ngx() {
    if (g_ngx_rt) return true;
    wchar_t path[MAX_PATH];
    DWORD bytes = sizeof path;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ,
                     nullptr, path, &bytes) != ERROR_SUCCESS ||
        wcscat_s(path, L"\\_nvngx.dll") != 0) {
        logf("upscaler (Vulkan): no NVIDIA NGX runtime registered");
        return false;
    }
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        logf("upscaler (Vulkan): %ls did not load (%lu)", path, GetLastError());
        return false;
    }
    g_ngx_init = reinterpret_cast<NgxInitFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext"));
    g_ngx_alloc = reinterpret_cast<NgxParamsFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_AllocateParameters"));
    g_ngx_caps = reinterpret_cast<NgxParamsFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_GetCapabilityParameters"));
    g_ngx_destroy = reinterpret_cast<NgxDestroyParamsFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_DestroyParameters"));
    g_ngx_create = reinterpret_cast<NgxCreateFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_CreateFeature1"));
    g_ngx_release = reinterpret_cast<NgxReleaseFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_ReleaseFeature"));
    g_ngx_evaluate = reinterpret_cast<NgxEvaluateFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_EvaluateFeature"));
    g_ngx_shutdown = reinterpret_cast<NgxShutdownFn>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Shutdown1"));
    if (!g_ngx_init || !g_ngx_alloc || !g_ngx_caps || !g_ngx_destroy || !g_ngx_create || !g_ngx_release ||
        !g_ngx_evaluate) {
        logf("upscaler (Vulkan): %ls lacks the Vulkan entry points", path);
        return false;
    }
    wchar_t base[MAX_PATH];
    if (!cache_dir(g_ngx_cache, MAX_PATH)) return false;
    wcscpy_s(base, g_ngx_cache);
    if (wchar_t* slash = wcsrchr(base, L'\\')) *slash = 0;  // ...\Tessera
    if (swprintf_s(g_ngx_data, L"%s\\ngx", base) < 0) return false;
    CreateDirectoryW(g_ngx_data, nullptr);
    g_ngx_rt = m;
    return true;
}

// NGX on DXVK's device (once per device), the parameter block, the feature's creation parameters.
bool make_ngx(const Config& c) {
    if (!load_ngx()) return false;
    if (g_ngx_device != g_device) {
        HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        const auto gipa = loader ? reinterpret_cast<PFN_Void>(GetProcAddress(loader, "vkGetInstanceProcAddr")) : nullptr;
        const auto gdpa = loader ? reinterpret_cast<PFN_Void>(GetProcAddress(loader, "vkGetDeviceProcAddr")) : nullptr;
        g_ngx_paths[0] = g_ngx_cache;
        NgxCommonInfo info = {};
        info.paths = {g_ngx_paths, 1};
        info.logging = {&on_ngx_log, 1, false};
        const uint32_t r = g_ngx_init(kNgxProject, 0, "1.0", g_ngx_data, g_app_instance, g_app_phys, g_device, gipa, gdpa,
                                      kNgxApiVersion, &info);
        if (ngx_failed(r)) {
            logf("upscaler (Vulkan): NGX init failed (0x%08x)", r);
            return false;
        }
        g_ngx_device = g_device;
        NgxParameter* caps = nullptr;
        int available = 0;
        if (!ngx_failed(g_ngx_caps(&caps)) && caps) {
            caps->Get("SuperSampling.Available", &available);
            g_ngx_destroy(caps);
        }
        if (!available) {
            logf("upscaler (Vulkan): DLSS not available on this device");
            return false;
        }
    }
    if (!g_ngx_params && (ngx_failed(g_ngx_alloc(&g_ngx_params)) || !g_ngx_params)) return false;
    const bool dlaa = c.rw == c.ow && c.rh == c.oh;
    NgxParameter* p = g_ngx_params;
    p->Reset();
    p->Set("Width", c.rw);
    p->Set("Height", c.rh);
    p->Set("OutWidth", c.ow);
    p->Set("OutHeight", c.oh);
    p->Set("PerfQualityValue", dlaa ? kNgxQualityDlaa : kNgxQualityMax);
    p->Set("DLSS.Feature.Create.Flags", kNgxFlags | ((c.flags & kStandardDepth) ? 0 : kNgxDepthInverted));
    p->Set("DLSS.Enable.Output.Subrects", 0);
    if (const unsigned preset = static_cast<unsigned>(c.preset)) {
        static const char* const kModes[] = {"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"};
        for (const char* q : kModes) {
            char name[48];
            wsprintfA(name, "DLSS.Hint.Render.Preset.%s", q);
            p->Set(name, preset);
        }
    }
    p->Set("CreationNodeMask", 1u);
    p->Set("VisibilityNodeMask", 1u);
    g_ngx_create_pending = true;
    return true;
}

bool record_ngx(Handle cmd, const Request& q) {
    if (g_ngx_create_pending) {
        g_ngx_create_pending = false;
        const uint32_t r = g_ngx_create(g_device, cmd, kNgxSuperSampling, g_ngx_params, &g_ngx_feature);
        if (ngx_failed(r) || !g_ngx_feature) {
            logf("upscaler (Vulkan): DLSS feature not created (0x%08x); off", r);
            g_ngx_feature = nullptr;
            g_failed = true;
            set_state();
            return false;
        }
    }
    if (!g_ngx_feature) return false;
    // NGX's kernels take the images in their own layouts (GENERAL for DXVK's storage images).
    const Image* imgs[4] = {&q.color, &q.motion, &q.depth, &q.output};
    NgxResourceVk res[4];
    for (int i = 0; i < 4; ++i) {
        const NdHandle v = view_of(*imgs[i]);
        if (!v) return false;
        res[i] = {{v, imgs[i]->image, {1, 0, 1, 0, 1}, imgs[i]->format, imgs[i]->w, imgs[i]->h}, 0, i == 3};
    }
    NgxParameter* p = g_ngx_params;
    p->Set("Color", static_cast<void*>(&res[0]));
    p->Set("MotionVectors", static_cast<void*>(&res[1]));
    p->Set("Depth", static_cast<void*>(&res[2]));
    p->Set("Output", static_cast<void*>(&res[3]));
    p->Set("Jitter.Offset.X", q.jitter_x);
    p->Set("Jitter.Offset.Y", q.jitter_y);
    p->Set("MV.Scale.X", 1.0f);
    p->Set("MV.Scale.Y", 1.0f);
    p->Set("Reset", q.reset ? 1 : 0);
    p->Set("DLSS.Render.Subrect.Dimensions.Width", q.render_w);
    p->Set("DLSS.Render.Subrect.Dimensions.Height", q.render_h);
    p->Set("DLSS.Pre.Exposure", 1.0f);
    p->Set("DLSS.Exposure.Scale", 1.0f);
    const uint32_t r = g_ngx_evaluate(cmd, g_ngx_feature, p, nullptr);
    if (ngx_failed(r)) {
        static int s_logged = 0;
        if (s_logged++ < 5) logf("upscaler (Vulkan): DLSS evaluation failed (0x%08x)", r);
        return false;
    }
    return true;
}

void ngx_release_feature() {
    if (g_ngx_feature && g_ngx_release) g_ngx_release(g_ngx_feature);
    g_ngx_feature = nullptr;
    g_ngx_create_pending = false;
}

void ngx_shutdown(Handle device) {
    ngx_release_feature();
    if (g_ngx_params && g_ngx_destroy) g_ngx_destroy(g_ngx_params);
    g_ngx_params = nullptr;
    if (g_ngx_device == device && g_ngx_shutdown) g_ngx_shutdown(device);
    g_ngx_device = nullptr;
}

bool record(Handle cmd, const Request& q) {
    if (g_made_backend == kDlss) return record_ngx(cmd, q);
    if (g_made_backend == kXess) return record_xess(cmd, q);
    if (g_made_backend == kFsr) {
        FfxDispatchUpscale d = {};
        d.header = {kFfxDispatchUpscale, nullptr};
        d.command_list = cmd;
        d.color = ffx_res(q.color, false);
        d.depth = ffx_res(q.depth, false);
        d.motion = ffx_res(q.motion, false);
        d.output = ffx_res(q.output, true);
        d.jitter = {q.jitter_x, q.jitter_y};
        d.motion_scale = {1.0f, 1.0f};
        d.render_size = {q.render_w, q.render_h};
        d.upscale_size = {g_made_ow, g_made_oh};
        d.frame_ms = q.frame_ms > 100.0f ? 100.0f : q.frame_ms;
        d.pre_exposure = 1.0f;
        d.reset = q.reset != 0;
        // Unreal: reversed infinite depth in centimetres; the vertical field of view is not read (60 degrees).
        // A standard depth buffer (Q5, an engine not known): a finite far plane, in metres (a guess).
        const bool standard = (g_made_flags & kStandardDepth) != 0;
        d.camera_near = standard ? 0.1f : 10.0f;
        d.camera_far = standard ? 1000.0f : 3.0e38f;
        d.fov_y = 1.0472f;
        d.meters_per_unit = standard ? 1.0f : 0.01f;
        const uint32_t r = g_ffx_dispatch(&g_ffx, &d.header);
        if (r != 0) {
            static int s_logged = 0;
            if (s_logged++ < 5) logf("upscaler (Vulkan): FSR dispatch failed (%u)", r);
            return false;
        }
        return true;
    }
    return false;
}

// One request, on the submit thread, right after the DXVK submit that holds its marker copy.
// Never waits. A request of an older configuration is dropped (its sizes are not the upscaler's);
// any other drop leaves the last frame's output, and kMaxDrops in a row mark the upscaler failed.
void run(Handle queue, uint32_t family, const Request& q) {
    // g_work is held by the game's thread only while it makes or finishes the upscaler.
    if (!TryAcquireSRWLockExclusive(&g_work)) return;
    bool done = false;
    if (g_ready && !g_failed && g_made_gen == q.gen && make_ring(family)) {
        Slot& s = g_ring[g_next_slot];
        if (g_vk.fence_status(g_device, s.fence) != kSuccess) {
            static int s_busy = 0;
            if (s_busy++ < 5) logf("upscaler (Vulkan): %d frames in flight; one frame not upscaled", kRing);
        } else {
            g_next_slot = (g_next_slot + 1) % kRing;
            s.serial = ++g_serial;
            g_vk.reset_cmd(s.cmd, 0);
            const BeginInfo bi{kStBegin, nullptr, kOneTime, nullptr};
            if (g_vk.begin(s.cmd, &bi) == kSuccess) {
                // DXVK's work before (its inputs) and after (what reads the output) is ordered by these.
                const MemoryBarrier mb{kStMemoryBarrier, nullptr, kMemoryWrite, kMemoryRead | kMemoryWrite};
                g_vk.barrier(s.cmd, kAllCommands, kAllCommands, 0, 1, &mb, 0, nullptr, 0, nullptr);
                const bool recorded = record(s.cmd, q);
                g_vk.barrier(s.cmd, kAllCommands, kAllCommands, 0, 1, &mb, 0, nullptr, 0, nullptr);
                if (g_vk.end(s.cmd) == kSuccess) {
                    g_vk.reset_fences(g_device, 1, &s.fence);
                    const SubmitInfo si{kStSubmit, nullptr, 0, nullptr, nullptr, 1, &s.cmd, 0, nullptr};
                    const VkResult r = g_vk.submit(queue, 1, &si, s.fence);
                    if (r != kSuccess) {
                        logf("upscaler (Vulkan): submit failed (%d); off", r);
                        g_failed = true;
                        // A fence never submitted stays unsignalled: made again, signalled, for the ring's checks.
                        g_vk.destroy_fence(g_device, s.fence, nullptr);
                        const FenceInfo fi{kStFence, nullptr, kFenceSignaled};
                        if (g_vk.create_fence(g_device, &fi, nullptr, &s.fence) != kSuccess) s.fence = 0;
                    } else {
                        done = recorded;
                    }
                }
            }
        }
    }
    if (g_made_gen == q.gen) {  // an older configuration's request is not a failure
        if (done) {
            g_drops.store(0, std::memory_order_relaxed);
            g_runs.fetch_add(1, std::memory_order_relaxed);
        } else if (g_drops.fetch_add(1, std::memory_order_relaxed) + 1 >= kMaxDrops && !g_failed) {
            logf("upscaler (Vulkan): %d frames in a row not upscaled; off, the game keeps its TAA", kMaxDrops);
            g_failed = true;
        }
    }
    set_state();
    ReleaseSRWLockExclusive(&g_work);
}

// A marker copy recorded into `cmd`: the oldest request goes with it.
void on_copy(Handle cmd, NdHandle dst) {
    const uint64_t marker = g_marker.load(std::memory_order_relaxed);
    if (!marker || dst != marker) return;
    AcquireSRWLockExclusive(&g_lock);
    if (g_queue_n > 0) {
        Tag* free_tag = nullptr;
        for (Tag& t : g_tags)
            if (!t.cmd || t.cmd == cmd) {  // a command buffer recorded again replaces its old tag
                free_tag = &t;
                if (t.cmd == cmd) break;
            }
        if (free_tag) {
            if (!free_tag->cmd) g_tags_n.fetch_add(1, std::memory_order_relaxed);
            free_tag->cmd = cmd;
            free_tag->req = g_queue[0];
        } else {
            g_drops.fetch_add(1, std::memory_order_relaxed);  // no tag free: this frame keeps the last output
        }
        for (int i = 1; i < g_queue_n; ++i) g_queue[i - 1] = g_queue[i];
        --g_queue_n;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void copy_image(Handle cmd, NdHandle src, int32_t sl, NdHandle dst, int32_t dl, uint32_t n, const void* r) {
    on_copy(cmd, dst);
    if (const PFN_CopyImage f = g_next_copy.load(std::memory_order_acquire)) f(cmd, src, sl, dst, dl, n, r);
}
void copy_image2(Handle cmd, const CopyImageInfo2* info) {
    if (info) on_copy(cmd, info->dst);
    if (const PFN_CopyImage2 f = g_next_copy2.load(std::memory_order_acquire)) f(cmd, info);
}
void copy_image2khr(Handle cmd, const CopyImageInfo2* info) {
    if (info) on_copy(cmd, info->dst);
    if (const PFN_CopyImage2 f = g_next_copy2khr.load(std::memory_order_acquire)) f(cmd, info);
}

// ---- The table the D3D11 layer calls ----
bool api_configure(int backend, int preset, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t flags,
                   uint64_t marker, void* instance, void* phys) {
    AcquireSRWLockExclusive(&g_lock);
    const bool have = g_device != nullptr;
    if (have && instance && phys) g_app_instance = instance, g_app_phys = phys;
    if (have && (g_cfg.backend != backend || g_cfg.preset != preset || g_cfg.rw != rw || g_cfg.rh != rh || g_cfg.ow != ow || g_cfg.oh != oh ||
                 g_cfg.flags != flags || g_cfg.marker != marker))
        g_cfg = {backend, preset, rw, rh, ow, oh, flags, marker, g_cfg.gen + 1};
    const Config c = g_cfg;
    ReleaseSRWLockExclusive(&g_lock);
    if (!have) return false;
    g_marker.store(marker, std::memory_order_relaxed);
    // Made, or finished, here on the game's thread (the only one that writes g_made_gen): the submit
    // thread only records. g_work is taken only then, so the submit thread's try-lock never misses a frame.
    if (g_made_gen == c.gen && (g_state.load(std::memory_order_relaxed) & (kReady | kFailed))) return true;
    AcquireSRWLockExclusive(&g_work);
    if (g_made_gen != c.gen) make_upscaler(c);
    else if (!g_ready && !g_failed) finish_upscaler(c);
    set_state();
    ReleaseSRWLockExclusive(&g_work);
    return true;
}
// On the game's thread, after configure: sizes the upscaler can't take are refused here, so the game keeps
// its TAA for that frame instead of a request dropped later.
bool api_push(const Request* r) {
    if (!r || (g_state.load(std::memory_order_relaxed) & (kReady | kFailed)) != kReady) return false;
    if (g_made_backend == kXess && (r->render_w < g_xess_lo.x || r->render_h < g_xess_lo.y ||
                                    r->render_w > g_xess_hi.x || r->render_h > g_xess_hi.y)) {
        static int s_logged = 0;
        if (s_logged++ < 5) logf("upscaler (Vulkan): render size %ux%u outside XeSS's range", r->render_w, r->render_h);
        return false;
    }
    AcquireSRWLockExclusive(&g_lock);
    const Config c = g_cfg;
    const bool fits = r->render_w && r->render_h && r->render_w <= c.rw && r->render_h <= c.rh &&
                      r->output.w >= c.ow && r->output.h >= c.oh;
    const bool ok = g_device && fits && c.gen == g_made_gen && g_queue_n < kQueued;
    if (ok) {
        g_queue[g_queue_n] = *r;
        g_queue[g_queue_n++].gen = c.gen;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!fits) {
        static int s_logged = 0;
        if (s_logged++ < 5)
            logf("upscaler (Vulkan): request %ux%u -> %ux%u outside the configured %ux%u -> %ux%u", r->render_w,
                 r->render_h, r->output.w, r->output.h, c.rw, c.rh, c.ow, c.oh);
    }
    return ok;
}
uint32_t api_state() { return g_state.load(std::memory_order_relaxed); }
uint32_t api_runs() { return g_runs.load(std::memory_order_relaxed); }

const Api kApi = {sizeof(Api), kApiVersion, &api_configure, &api_push, &api_state, &api_runs};
}  // namespace

void layer_device(void*, void*, void* device, Fn, Fn gdpa) {
    const auto get = reinterpret_cast<PFN_Gdpa>(gdpa);
    if (!get || !device) return;
    Vk vk = {};
    auto fn = [&](const char* name) { return get(device, name); };
    vk.create_pool = reinterpret_cast<PFN_CreatePool>(fn("vkCreateCommandPool"));
    vk.destroy_pool = reinterpret_cast<PFN_DestroyPool>(fn("vkDestroyCommandPool"));
    vk.alloc_cmd = reinterpret_cast<PFN_AllocCmd>(fn("vkAllocateCommandBuffers"));
    vk.begin = reinterpret_cast<PFN_Begin>(fn("vkBeginCommandBuffer"));
    vk.end = reinterpret_cast<PFN_End>(fn("vkEndCommandBuffer"));
    vk.reset_cmd = reinterpret_cast<PFN_ResetCmd>(fn("vkResetCommandBuffer"));
    vk.create_fence = reinterpret_cast<PFN_CreateFence>(fn("vkCreateFence"));
    vk.destroy_fence = reinterpret_cast<PFN_DestroyFence>(fn("vkDestroyFence"));
    vk.fence_status = reinterpret_cast<PFN_FenceStatus>(fn("vkGetFenceStatus"));
    vk.reset_fences = reinterpret_cast<PFN_ResetFences>(fn("vkResetFences"));
    vk.wait_fences = reinterpret_cast<PFN_WaitFences>(fn("vkWaitForFences"));
    vk.submit = reinterpret_cast<PFN_Submit>(fn("vkQueueSubmit"));
    vk.barrier = reinterpret_cast<PFN_Barrier>(fn("vkCmdPipelineBarrier"));
    g_create_view = reinterpret_cast<PFN_CreateView>(fn("vkCreateImageView"));
    g_destroy_view = reinterpret_cast<PFN_DestroyView>(fn("vkDestroyImageView"));
    if (!vk.create_pool || !vk.destroy_pool || !vk.alloc_cmd || !vk.begin || !vk.end || !vk.reset_cmd ||
        !vk.create_fence || !vk.destroy_fence || !vk.fence_status || !vk.reset_fences || !vk.wait_fences ||
        !vk.submit || !vk.barrier) {
        logf("upscaler (Vulkan): device functions missing; no upscaler on DXVK");
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    g_device = device, g_gdpa = get, g_vk = vk;
    ReleaseSRWLockExclusive(&g_lock);
    g_state.store(kDevice, std::memory_order_relaxed);
}

void layer_device_gone(void* device) {
    if (!device || device != g_device) return;
    // DXVK waited for its queues to go idle, which covers ours (same queue); bounded anyway.
    AcquireSRWLockExclusive(&g_work);
    ring_idle(1000);
    destroy_upscaler();
    ngx_shutdown(device);
    clear_views();
    destroy_ring();
    ReleaseSRWLockExclusive(&g_work);
    AcquireSRWLockExclusive(&g_lock);
    g_device = nullptr;
    g_cfg = {};
    g_queue_n = 0;
    for (Tag& t : g_tags) t = {};
    g_tags_n.store(0, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_lock);
    g_marker.store(0, std::memory_order_relaxed);
    g_state.store(0, std::memory_order_relaxed);
    g_made_gen = 0;
    g_failed = false;
}

Fn layer_function(const char* name, Fn next) {
    if (!name || !next) return nullptr;
    if (!strcmp(name, "vkCmdCopyImage")) {
        g_next_copy.store(reinterpret_cast<PFN_CopyImage>(next), std::memory_order_release);
        return reinterpret_cast<Fn>(&copy_image);
    }
    if (!strcmp(name, "vkCmdCopyImage2")) {
        g_next_copy2.store(reinterpret_cast<PFN_CopyImage2>(next), std::memory_order_release);
        return reinterpret_cast<Fn>(&copy_image2);
    }
    if (!strcmp(name, "vkCmdCopyImage2KHR")) {
        g_next_copy2khr.store(reinterpret_cast<PFN_CopyImage2>(next), std::memory_order_release);
        return reinterpret_cast<Fn>(&copy_image2khr);
    }
    return nullptr;
}

bool layer_pending() { return g_tags_n.load(std::memory_order_relaxed) > 0; }

void layer_after_submit(void* queue, uint32_t family, int kind, uint32_t n, const void* submits) {
    if (!submits || !g_device) return;
    auto take = [&](Handle cmd, Request& out) {
        bool found = false;
        AcquireSRWLockExclusive(&g_lock);
        for (Tag& t : g_tags)
            if (t.cmd == cmd) {
                out = t.req;
                t = {};
                g_tags_n.fetch_sub(1, std::memory_order_relaxed);
                found = true;
                break;
            }
        ReleaseSRWLockExclusive(&g_lock);
        return found;
    };
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t count = 0;
        if (kind == 1) count = static_cast<const SubmitInfo*>(submits)[i].cmd_count;
        else count = static_cast<const SubmitInfo2*>(submits)[i].cmd_count;
        for (uint32_t j = 0; j < count; ++j) {
            const Handle cmd = kind == 1 ? static_cast<const SubmitInfo*>(submits)[i].cmds[j]
                                         : static_cast<const SubmitInfo2*>(submits)[i].cmds[j].cmd;
            Request q;
            if (take(cmd, q)) run(queue, family, q);
        }
    }
}
}  // namespace tessera::vkup

extern "C" __declspec(dllexport) const tessera::vkup::Api* TesseraVkUpscale() { return &tessera::vkup::kApi; }
#else
namespace tessera::vkup {
void layer_device(void*, void*, void*, Fn, Fn) {}
void layer_device_gone(void*) {}
Fn layer_function(const char*, Fn) { return nullptr; }
void layer_after_submit(void*, uint32_t, int, uint32_t, const void*) {}
bool layer_pending() { return false; }
}  // namespace tessera::vkup
#endif
