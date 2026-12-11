// SPDX-License-Identifier: GPL-3.0-or-later
// Q3: FSR 3.1, FSR 4 and XeSS through a D3D12 bridge (see upscale12.h).
//
// Per frame, on the game's D3D11 immediate context: the colour and motion
// vectors are copied into shared textures and the depth is converted into one
// (R32_FLOAT, a compute pass), the context signals the shared fence and is
// flushed; our D3D12 queue waits for that value on the GPU, runs the upscaler
// and signals the next value; the D3D11 context waits for it on the GPU and
// copies the shared output into the caller's texture. Shared textures allow
// simultaneous access, so neither side needs barriers for the other.
//
// Only the few declarations the two runtimes need are written here, from
// their public headers: the FidelityFX API (MIT, FidelityFX SDK v2.4.0) and
// the XeSS SDK 3.0.2 (its D3D12 entry points and parameter blocks).
#include "upscale12.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <initializer_list>

#include "ffx_abi.h"
#include "log.h"

namespace tessera::up12 {
#if defined(_WIN64)
namespace {
using namespace tessera::ffx;  // FidelityFX declarations (ffx_abi.h)

// ---- XeSS (xess.h, xess_d3d12.h) ----
using XessContext = struct XessHandle*;
struct Xess2d {
    uint32_t x, y;
};
struct XessExecute {
    ID3D12Resource *color, *velocity, *depth, *exposure_tex, *responsive, *output;
    float jitter_x, jitter_y, exposure;
    uint32_t reset, input_w, input_h;
    Xess2d color_base, motion_base, depth_base, responsive_base, reserved, output_base;
    ID3D12DescriptorHeap* heap;
    uint32_t heap_offset;
};
struct XessInit {
    Xess2d output;
    int quality;
    uint32_t flags, creation_mask, visible_mask;
    ID3D12Heap* buffer_heap;
    uint64_t buffer_offset;
    ID3D12Heap* texture_heap;
    uint64_t texture_offset;
    ID3D12PipelineLibrary* library;
};
static_assert(sizeof(XessExecute) == 136 && sizeof(XessInit) == 64, "XeSS parameter blocks");
using XessCreateFn = int (*)(ID3D12Device* dev, XessContext* out);
using XessBuildFn = int (*)(XessContext ctx, ID3D12PipelineLibrary* lib, bool blocking, uint32_t flags);
using XessInitFn = int (*)(XessContext ctx, const XessInit* p);
using XessExecuteFn = int (*)(XessContext ctx, ID3D12GraphicsCommandList* list, const XessExecute* p);
using XessDestroyFn = int (*)(XessContext ctx);
using XessStatusFn = int (*)(XessContext ctx);
using XessRangeFn = int (*)(XessContext ctx, const Xess2d* out, int quality, Xess2d* optimal, Xess2d* min, Xess2d* max);
using XessLogFn = void (*)(const char* message, int level);
using XessSetLogFn = int (*)(XessContext ctx, int level, XessLogFn fn);
constexpr int kXessOk = 0, kXessInProgress = -9;
constexpr uint32_t kXessInvertedDepth = 1u << 1, kXessAutoExposure = 1u << 8;
// Quality settings and their per-axis ratios (XeSS 1.3+ scale factors).
struct XessMode {
    int quality;
    float ratio;
};
constexpr XessMode kXessModes[] = {{106, 1.0f}, {105, 1.3f}, {104, 1.5f}, {103, 1.7f},
                                   {102, 2.0f}, {101, 2.3f}, {100, 3.0f}};

// ---- State ----
constexpr int kSlots = 6;  // command allocators in flight (frames our queue may be behind)
struct Slot {
    ID3D12CommandAllocator* alloc;
    uint64_t done;  // fence value our queue signals when this slot's work is finished
};
struct Shared {
    ID3D12Resource* r12;
    ID3D11Texture2D* t11;
    UINT w, h;
    DXGI_FORMAT fmt;
};

int g_backend = 0;
bool g_tried = false, g_ok = false;
ID3D11Device* g_dev11 = nullptr;  // the device the bridge was made for (not owned)
ID3D11Device5* g_dev5 = nullptr;
ID3D12Device* g_dev12 = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
ID3D12GraphicsCommandList* g_list = nullptr;
ID3D12Fence* g_fence12 = nullptr;
ID3D11Fence* g_fence11 = nullptr;
HANDLE g_event = nullptr;
uint64_t g_value = 0;  // the last value signalled on the shared fence, by either side
Slot g_slots[kSlots];
int g_slot = 0;
Shared g_color, g_motion, g_depth, g_out;
ID3D11UnorderedAccessView* g_depth_uav = nullptr;
ID3D11ComputeShader* g_depth_cs = nullptr;

HMODULE g_ffx_dll = nullptr, g_xess_dll = nullptr;
FfxCreateFn g_ffx_create = nullptr;
FfxDestroyFn g_ffx_destroy = nullptr;
FfxDispatchFn g_ffx_dispatch = nullptr;
FfxQueryFn g_ffx_query = nullptr;
FfxContext g_ffx = nullptr;
char g_ffx_version[32] = "";  // the FidelityFX upscaler version in use (logged)
XessCreateFn g_xess_create = nullptr;
XessBuildFn g_xess_build = nullptr;
XessInitFn g_xess_init = nullptr;
XessExecuteFn g_xess_execute = nullptr;
XessDestroyFn g_xess_destroy = nullptr;
XessStatusFn g_xess_status = nullptr;
XessRangeFn g_xess_range = nullptr;
XessSetLogFn g_xess_set_log = nullptr;
XessContext g_xess = nullptr;
bool g_xess_ready = false;  // xessD3D12Init done for the current sizes

unsigned g_rw = 0, g_rh = 0, g_ow = 0, g_oh = 0;
unsigned g_fail_w = 0, g_fail_h = 0;
int g_failures = 0;
int g_run_failures = 0;           // evaluations failed in a row (the upscaler stops after kMaxRunFailures)
constexpr int kMaxRunFailures = 60;
Xess2d g_xess_lo = {}, g_xess_hi = {};  // the render sizes XeSS takes at its quality setting
uint64_t g_last_qpc = 0;

HMODULE g_ffx_upscaler = nullptr;  // the upscaler DLL we loaded (official, or the player's for FSR 4)
bool g_ffx_mine = false;  // it is the player's (FSR 4 from the fsr4 folder)

bool ffx() { return g_backend == kFsr || g_backend == kFsr4; }  // FidelityFX: FSR 3.1 or FSR 4
// "FSR" until a 4.x version is in use: with FSR 4 chosen but not available, FSR 3.1 is what runs.
const char* name() { return ffx() ? (g_ffx_version[0] ? "FSR 4" : "FSR") : "XeSS"; }

template <class T>
void release_ptr(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

void release_shared(Shared& s) {
    release_ptr(s.t11);
    release_ptr(s.r12);
    s = {};
}

void on_ffx_message(uint32_t type, const wchar_t* message) {
    static int s_lines = 0;
    if (s_lines++ < 50 && message) logf("upscaler: FSR %s: %ls", type == 0 ? "error" : "warning", message);
}
void on_xess_log(const char* message, int level) {
    static int s_lines = 0;
    if (level >= 2 && s_lines++ < 50 && message) logf("upscaler: XeSS: %s", message);
}

bool cache_dir(wchar_t* out, size_t size) {
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TESSERA_DATA_DIR", base, MAX_PATH);
    if (n && n < MAX_PATH) return swprintf_s(out, size, L"%s\\upscalers", base) >= 0;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    return n && n < MAX_PATH && swprintf_s(out, size, L"%s\\Tessera\\upscalers", base) >= 0;
}

HMODULE load_cached(const wchar_t* dir, const wchar_t* file) {
    wchar_t path[MAX_PATH];
    if (swprintf_s(path, L"%s\\%s", dir, file) < 0) return nullptr;
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) logf("upscaler: %ls did not load (%lu; the app downloads it when the upscaler is chosen)", path, GetLastError());
    return m;
}

bool files_present_in(const wchar_t* dir, int backend) {
    // The app fetches both backends (D3D12 bridge, and Vulkan for DXVK games: vk_upscale.cpp).
    static const wchar_t* const kFsrFiles[] = {L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_upscaler_dx12.dll",
                                               L"amd_fidelityfx_loader_vk.dll", L"amd_fidelityfx_upscaler_vk.dll", nullptr};
    static const wchar_t* const kXessFiles[] = {L"libxess.dll", nullptr};
    for (const wchar_t* const* f = backend == kFsr || backend == kFsr4 ? kFsrFiles : kXessFiles; *f; ++f) {
        wchar_t path[MAX_PATH];
        if (swprintf_s(path, L"%s\\%s", dir, *f) < 0 || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
    }
    return true;
}

// FSR 4: the id of the newest upscaler version with major 4 or more the loader offers on our device
// (its names read "4.0.2", "3.1.5", ...), 0 when none (logged once with what it offers).
uint64_t fsr4_version() {
    g_ffx_version[0] = 0;
    if (!g_ffx_query) {
        logf("upscaler: the FidelityFX loader cannot list its versions; FSR 3.1 in place of FSR 4");
        return 0;
    }
    constexpr int kMax = 16;
    uint64_t count = kMax, ids[kMax] = {};
    const char* names[kMax] = {};
    FfxQueryVersions q = {{kFfxQueryVersions, nullptr}, kFfxCreateUpscale, g_dev12, &count, ids, names};
    if (g_ffx_query(nullptr, &q.header) != 0) count = 0;
    if (count > kMax) count = kMax;
    uint64_t best = 0;
    int best_major = 0, best_minor = -1, best_patch = -1;
    char list[160] = "";
    for (uint64_t i = 0; i < count; ++i) {
        const char* n = names[i] ? names[i] : "?";
        size_t used = strlen(list);
        if (used + 2 < sizeof list) snprintf(list + used, sizeof list - used, "%s%s", used ? ", " : "", n);
        int major = 0, minor = 0, patch = 0;
        const char* p = n;
        while (*p && (*p < '0' || *p > '9')) ++p;
        if (sscanf_s(p, "%d.%d.%d", &major, &minor, &patch) < 1 || major < 4) continue;
        if (major > best_major || (major == best_major && (minor > best_minor || (minor == best_minor && patch > best_patch)))) {
            best = ids[i], best_major = major, best_minor = minor, best_patch = patch;
            snprintf(g_ffx_version, sizeof g_ffx_version, "%s", n);
        }
    }
    static int s_logs = 0;  // at each (re)creation; a few are enough
    if (s_logs++ >= 3) return best;
    // Which module the versions come from: the upscaler DLL we loaded, or (logged) another copy the
    // loader found by itself, in which case a player's own DLL would not be the one in use.
    HMODULE owner = nullptr;
    wchar_t owner_path[MAX_PATH] = L"?";
    if (count && names[0] &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(names[0]), &owner))
        GetModuleFileNameW(owner, owner_path, MAX_PATH);
    if (count && owner != g_ffx_upscaler) logf("upscaler: the FidelityFX versions come from %ls, not the upscaler DLL loaded", owner_path);
    if (!best) logf("upscaler: no FSR 4 on this card with these DLLs (versions: %s); FSR 3.1 runs instead", count ? list : "none listed");
    else logf("upscaler: FSR %s (versions: %s)", g_ffx_version, list);
    return best;
}

bool load_backend() {
    wchar_t dir[MAX_PATH];
    if (!cache_dir(dir, MAX_PATH)) return false;
    if (ffx()) {
        // The upscaler first, by full path: the loader then finds it loaded by name. For FSR 4 a
        // player's own upscaler DLL (an INT8 build) in the fsr4 folder goes in place of the official one.
        wchar_t own[MAX_PATH];
        wchar_t own_dll[MAX_PATH];
        const bool want_mine = g_backend == kFsr4 && swprintf_s(own, L"%s\\fsr4", dir) >= 0 &&
                          swprintf_s(own_dll, L"%s\\amd_fidelityfx_upscaler_dx12.dll", own) >= 0 &&
                          GetFileAttributesW(own_dll) != INVALID_FILE_ATTRIBUTES;
        // Loaded once per process: the loader finds the upscaler by name, so switching between the official DLL
        // and the player's while the game runs keeps the first one (until the next start).
        HMODULE up = g_ffx_upscaler;
        if (up && g_ffx_mine != want_mine)
            logf("upscaler: the %s upscaler DLL stays loaded until the next start", g_ffx_mine ? "player's" : "official");
        if (!up && want_mine) {
            up = load_cached(own, L"amd_fidelityfx_upscaler_dx12.dll");
            logf(up ? "upscaler: FSR 4 from the upscaler DLL in %ls (supplied by the player)"
                    : "upscaler: the upscaler DLL in %ls did not load; the official one instead", own);
            g_ffx_mine = up != nullptr;
        }
        if (!up && !(up = load_cached(dir, L"amd_fidelityfx_upscaler_dx12.dll"))) return false;
        g_ffx_upscaler = up;
        g_ffx_dll = load_cached(dir, L"amd_fidelityfx_loader_dx12.dll");
        if (!g_ffx_dll) return false;
        g_ffx_create = reinterpret_cast<FfxCreateFn>(GetProcAddress(g_ffx_dll, "ffxCreateContext"));
        g_ffx_destroy = reinterpret_cast<FfxDestroyFn>(GetProcAddress(g_ffx_dll, "ffxDestroyContext"));
        g_ffx_dispatch = reinterpret_cast<FfxDispatchFn>(GetProcAddress(g_ffx_dll, "ffxDispatch"));
        g_ffx_query = reinterpret_cast<FfxQueryFn>(GetProcAddress(g_ffx_dll, "ffxQuery"));
        if (!g_ffx_create || !g_ffx_destroy || !g_ffx_dispatch) {
            logf("upscaler: the FidelityFX loader lacks its entry points");
            return false;
        }
        return true;
    }
    g_xess_dll = load_cached(dir, L"libxess.dll");
    if (!g_xess_dll) return false;
    g_xess_create = reinterpret_cast<XessCreateFn>(GetProcAddress(g_xess_dll, "xessD3D12CreateContext"));
    g_xess_build = reinterpret_cast<XessBuildFn>(GetProcAddress(g_xess_dll, "xessD3D12BuildPipelines"));
    g_xess_init = reinterpret_cast<XessInitFn>(GetProcAddress(g_xess_dll, "xessD3D12Init"));
    g_xess_execute = reinterpret_cast<XessExecuteFn>(GetProcAddress(g_xess_dll, "xessD3D12Execute"));
    g_xess_destroy = reinterpret_cast<XessDestroyFn>(GetProcAddress(g_xess_dll, "xessDestroyContext"));
    g_xess_status = reinterpret_cast<XessStatusFn>(GetProcAddress(g_xess_dll, "xessGetPipelineBuildStatus"));
    g_xess_range = reinterpret_cast<XessRangeFn>(GetProcAddress(g_xess_dll, "xessGetOptimalInputResolution"));
    g_xess_set_log = reinterpret_cast<XessSetLogFn>(GetProcAddress(g_xess_dll, "xessSetLoggingCallback"));
    if (!g_xess_create || !g_xess_build || !g_xess_init || !g_xess_execute || !g_xess_destroy || !g_xess_status ||
        !g_xess_range) {
        logf("upscaler: libxess.dll lacks its D3D12 entry points");
        return false;
    }
    return true;
}

// Our D3D12 device on the D3D11 device's adapter, its queue, list, allocators and the shared fence.
bool make_device(ID3D11Device* dev) {
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    if (!create) {
        logf("upscaler: no D3D12 runtime");
        return false;
    }
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&g_dev5)))) {
        logf("upscaler: the D3D11 device has no shared fences (ID3D11Device5); %s needs Windows 10 1703+", name());
        return false;
    }
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    bool ok = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
              SUCCEEDED(create(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev12)));
    release_ptr(adapter);
    release_ptr(dxgi);
    if (!ok) {
        logf("upscaler: no D3D12 device (feature level 12_0) on the game's adapter; %s stays off", name());
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ok = SUCCEEDED(g_dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)));
    for (Slot& s : g_slots)
        ok = ok && SUCCEEDED(g_dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc)));
    ok = ok && SUCCEEDED(g_dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_slots[0].alloc, nullptr,
                                                    IID_PPV_ARGS(&g_list))) &&
         SUCCEEDED(g_list->Close());
    HANDLE h = nullptr;
    ok = ok && SUCCEEDED(g_dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_fence12))) &&
         SUCCEEDED(g_dev12->CreateSharedHandle(g_fence12, nullptr, GENERIC_ALL, nullptr, &h)) &&
         SUCCEEDED(g_dev5->OpenSharedFence(h, IID_PPV_ARGS(&g_fence11)));
    if (h) CloseHandle(h);
    g_event = ok ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
    if (!ok || !g_event) {
        logf("upscaler: the D3D12 queue or the shared fence was not made; %s stays off", name());
        return false;
    }
    return true;
}

// The compute pass that writes the game's depth as R32_FLOAT (the upscalers take no typeless depth).
bool make_depth_cs(ID3D11Device* dev) {
    static const char kSrc[] = R"(
Texture2D<float> Depth : register(t0);
RWTexture2D<float> Out : register(u0);
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) { Out[id] = Depth[id]; }
)";
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = dc ? reinterpret_cast<pD3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    ID3DBlob* code = nullptr;
    bool ok = compile && SUCCEEDED(compile(kSrc, sizeof kSrc - 1, "tessera_depth", nullptr, nullptr, "main", "cs_5_0",
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)) &&
              SUCCEEDED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_depth_cs));
    release_ptr(code);
    if (!ok) logf("upscaler: the depth copy shader was not made");
    return ok;
}

bool wait_idle(DWORD ms);

// A texture both APIs see: made in D3D12 (shared heap, simultaneous access), opened in D3D11.
bool make_shared(Shared& s, UINT w, UINT h, DXGI_FORMAT fmt, bool uav) {
    if (s.t11 && s.w == w && s.h == h && s.fmt == fmt) return true;
    // Our queue may still read the old one (frames in flight): it goes only once that work is done.
    if (s.t11 && !wait_idle(1000)) {
        g_ok = false;  // not retried every frame
        return false;
    }
    release_shared(s);
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w, rd.Height = h, rd.DepthOrArraySize = 1, rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
               (uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
    HANDLE h12 = nullptr;
    ID3D11Device1* dev1 = nullptr;
    bool ok = SUCCEEDED(g_dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                         nullptr, IID_PPV_ARGS(&s.r12))) &&
              SUCCEEDED(g_dev12->CreateSharedHandle(s.r12, nullptr, GENERIC_ALL, nullptr, &h12)) &&
              SUCCEEDED(g_dev11->QueryInterface(IID_PPV_ARGS(&dev1))) &&
              SUCCEEDED(dev1->OpenSharedResource1(h12, IID_PPV_ARGS(&s.t11)));
    if (h12) CloseHandle(h12);
    release_ptr(dev1);
    if (!ok) {
        logf("upscaler: a %ux%u shared texture (format %d) was not made", w, h, static_cast<int>(fmt));
        release_shared(s);
        return false;
    }
    s.w = w, s.h = h, s.fmt = fmt;
    return true;
}

bool tex_desc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (r) r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(d);
    return true;
}

// The shared textures for this frame's inputs and output (made again when a size or format changes).
bool shared_for(const ngx::Inputs& in) {
    D3D11_TEXTURE2D_DESC c = {}, m = {}, o = {};
    if (!tex_desc(in.color, &c) || !tex_desc(in.motion, &m) || !tex_desc(in.output, &o) || !in.depth_srv) return false;
    const bool depth_new = !g_depth.t11 || g_depth.w != c.Width || g_depth.h != c.Height;
    if (!make_shared(g_color, c.Width, c.Height, c.Format, false) ||
        !make_shared(g_motion, m.Width, m.Height, m.Format, false) ||
        !make_shared(g_depth, c.Width, c.Height, DXGI_FORMAT_R32_FLOAT, true) ||
        !make_shared(g_out, o.Width, o.Height, o.Format, true))
        return false;
    if (depth_new || !g_depth_uav) {
        release_ptr(g_depth_uav);
        if (FAILED(g_dev11->CreateUnorderedAccessView(g_depth.t11, nullptr, &g_depth_uav))) return false;
    }
    return true;
}

void destroy_upscaler() {
    if (g_ffx && g_ffx_destroy) g_ffx_destroy(&g_ffx, nullptr);
    g_ffx = nullptr;
    g_xess_ready = false;
    g_rw = g_rh = g_ow = g_oh = 0;
}

// Our queue finished everything it was given (bounded: a hung GPU must not hang the game).
// False: still busy after ms; nothing it may use can be released then.
bool wait_idle(DWORD ms) {
    if (!g_fence12 || !g_queue || !g_event) return true;
    if (g_fence12->GetCompletedValue() >= g_value) return true;
    ResetEvent(g_event);  // manual reset: a late signal from an earlier wait must not end this one
    if (SUCCEEDED(g_fence12->SetEventOnCompletion(g_value, g_event))) WaitForSingleObject(g_event, ms);
    if (g_fence12->GetCompletedValue() >= g_value) return true;
    logf("upscaler: %s queue still busy after %lu ms; its resources are kept", name(), ms);
    return false;
}

FfxResource ffx_res(const Shared& s, uint32_t format, bool uav) {
    FfxResource r = {};
    r.resource = s.r12;
    r.desc.type = kFfxTexture2d;
    r.desc.format = format;
    r.desc.width = s.w, r.desc.height = s.h, r.desc.depth = 1, r.desc.mip_count = 1;
    r.desc.usage = uav ? kFfxUsageUav : 0;
    r.state = kFfxStateCommon;
    return r;
}

uint32_t ffx_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return kFfxR16G16B16A16Float;
        case DXGI_FORMAT_R16G16_FLOAT: return kFfxR16G16Float;
        case DXGI_FORMAT_R32_FLOAT: return kFfxR32Float;
        default: return 0;
    }
}
}  // namespace

ID3D11Texture2D* shared_output(unsigned w, unsigned h, DXGI_FORMAT fmt) {
    return g_ok && make_shared(g_out, w, h, fmt, true) ? g_out.t11 : nullptr;
}

const char* ffx_version() { return g_ffx_version; }

bool files_present(int backend) {
    wchar_t dir[MAX_PATH];
    return (backend == kFsr || backend == kFsr4 || backend == kXess) && cache_dir(dir, MAX_PATH) && files_present_in(dir, backend);
}

bool init(ID3D11Device* dev, int backend) {
    if (g_tried) return g_ok && dev == g_dev11;
    g_tried = true;
    g_backend = backend;
    g_dev11 = dev;
    if (!load_backend() || !make_device(dev) || !make_depth_cs(dev)) return false;
    if (g_backend == kXess) {
        if (g_xess_create(g_dev12, &g_xess) != kXessOk || !g_xess) {
            logf("upscaler: XeSS context not made (this GPU or driver is not supported)");
            return false;
        }
        if (g_xess_set_log) g_xess_set_log(g_xess, 2, &on_xess_log);
        // Its shaders build in the background; the game keeps its TAA until they are ready.
        const uint32_t flags = kXessInvertedDepth | kXessAutoExposure;
        if (g_xess_build(g_xess, nullptr, false, flags) != kXessOk) logf("upscaler: XeSS pipelines not started");
    }
    g_ok = true;
    logf("upscaler: %s ready (D3D12 bridge)", name());
    return true;
}

static bool s_inverted = true;  // the depth direction the upscaler was made for

bool prepare(ID3D11DeviceContext*, unsigned max_render_w, unsigned max_render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted) {
    if (!g_ok) return false;
    const bool same = max_render_w == g_rw && max_render_h == g_rh && out_w == g_ow && out_h == g_oh &&
                      depth_inverted == s_inverted;
    if (same && (g_ffx || g_xess_ready)) return true;
    if (max_render_w == g_fail_w && max_render_h == g_fail_h && !g_ffx && !g_xess_ready) return false;
    if (g_backend == kXess && g_xess_status(g_xess) == kXessInProgress) return false;  // shaders still building
    // The old upscaler's work, before it goes; a queue that does not finish turns the bridge off
    // (never a one-second wait every frame).
    if (!wait_idle(1000)) {
        g_ok = false;
        return false;
    }
    destroy_upscaler();
    bool ok = false;
    const float ratio = static_cast<float>(out_w) / static_cast<float>(max_render_w);
    if (ffx()) {
        FfxBackendDx12 be = {{kFfxBackendDx12, nullptr}, g_dev12};
        // FSR 4: the newest 4.x version the loader offers on this device, else its default (FSR 3.1).
        FfxOverrideVersion ov = {{kFfxOverrideVersion, &be.header}, 0};
        const bool fsr4 = g_backend == kFsr4 && (ov.id = fsr4_version()) != 0;
        FfxCreateUpscale cd = {};
        cd.header = {kFfxCreateUpscale, fsr4 ? &ov.header : &be.header};
        // A standard depth buffer: neither inverted nor infinite (its far plane is finite).
        cd.flags = kFfxHdr | (depth_inverted ? kFfxDepthInverted | kFfxDepthInfinite : 0u) | kFfxAutoExposure |
                   kFfxDynamicResolution;
        cd.max_render = {max_render_w, max_render_h};
        cd.max_upscale = {out_w, out_h};
        cd.message = &on_ffx_message;
        uint32_t r = g_ffx_create(&g_ffx, &cd.header, nullptr);
        ok = r == 0 && g_ffx;
        if (!ok && fsr4) {
            // An FSR 4 the device cannot run (a player's DLL that does not fit this card): FSR 3.1 instead.
            logf("upscaler: FSR %s not created on this card (%u); FSR 3.1 instead", g_ffx_version, r);
            g_ffx = nullptr;
            g_ffx_version[0] = 0;
            cd.header.next = &be.header;
            r = g_ffx_create(&g_ffx, &cd.header, nullptr);
            ok = r == 0 && g_ffx;
        }
        if (!ok) {
            logf("upscaler: FSR %ux%u -> %ux%u not created (%u)", max_render_w, max_render_h, out_w, out_h, r);
            g_ffx = nullptr;
        }
    } else {
        // The quality setting whose ratio is nearest; the render size of each frame lies in its range.
        const XessMode* best = &kXessModes[0];
        for (const XessMode& m : kXessModes)
            if (fabsf(m.ratio - ratio) < fabsf(best->ratio - ratio)) best = &m;
        XessInit ip = {};
        ip.output = {out_w, out_h};
        ip.quality = best->quality;
        ip.flags = (depth_inverted ? kXessInvertedDepth : 0u) | kXessAutoExposure;
        ip.creation_mask = ip.visible_mask = 1;
        const int r = g_xess_init(g_xess, &ip);
        ok = r == kXessOk;
        if (ok) {
            Xess2d opt = {}, lo = {}, hi = {};
            g_xess_range(g_xess, &ip.output, best->quality, &opt, &lo, &hi);
            g_xess_lo = lo, g_xess_hi = hi;
            logf("upscaler: XeSS quality %d, render sizes %ux%u to %ux%u", best->quality, lo.x, lo.y, hi.x, hi.y);
        } else {
            logf("upscaler: XeSS %ux%u -> %ux%u not initialised (%d)", max_render_w, max_render_h, out_w, out_h, r);
        }
        g_xess_ready = ok;
    }
    if (!ok) {
        g_fail_w = max_render_w, g_fail_h = max_render_h;
        if (++g_failures >= 3) {
            logf("upscaler: %s off after %d failed creations", name(), g_failures);
            g_ok = false;
        }
        return false;
    }
    g_rw = max_render_w, g_rh = max_render_h, g_ow = out_w, g_oh = out_h;
    s_inverted = depth_inverted;
    logf("upscaler: %s %ux%u -> %ux%u%s", name(), max_render_w, max_render_h, out_w, out_h,
         depth_inverted ? "" : " (standard depth)");
    return true;
}

bool evaluate(ID3D11DeviceContext* ctx, const ngx::Inputs& in) {
    if (!g_ok || (!g_ffx && !g_xess_ready)) return false;
    if (!shared_for(in)) {
        static int s_logged = 0;
        if (s_logged++ < 3) logf("upscaler: %s inputs could not be shared with D3D12", name());
        return false;
    }
    Slot& slot = g_slots[g_slot];
    if (g_fence12->GetCompletedValue() < slot.done) {
        // Our queue is kSlots frames behind: this frame stays the game's rather than wait.
        static int s_busy = 0;
        if (s_busy++ < 5) logf("upscaler: %s queue %d frames behind; frame left to the game", name(), kSlots);
        return false;
    }
    if (g_backend == kXess && (in.render_w < g_xess_lo.x || in.render_h < g_xess_lo.y || in.render_w > g_xess_hi.x ||
                               in.render_h > g_xess_hi.y)) {
        // Outside the range of this quality setting: XeSS would refuse it after all the copies.
        static int s_logged = 0;
        if (s_logged++ < 5) logf("upscaler: render size %ux%u outside XeSS's range; frame left to the game", in.render_w, in.render_h);
        return false;
    }
    ID3D11DeviceContext4* ctx4 = nullptr;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4)))) return false;

    // D3D11: inputs into the shared textures.
    ctx->CopyResource(g_color.t11, in.color);
    ctx->CopyResource(g_motion.t11, in.motion);
    ctx->CSSetShader(g_depth_cs, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &in.depth_srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &g_depth_uav, nullptr);
    ctx->Dispatch((g_depth.w + 7) / 8, (g_depth.h + 7) / 8, 1);
    ID3D11UnorderedAccessView* no_uav = nullptr;
    ID3D11ShaderResourceView* no_srv = nullptr;
    ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
    ctx->CSSetShaderResources(0, 1, &no_srv);
    // Without this signal our queue would wait forever and the game's queue behind it: nothing more is sent.
    if (FAILED(ctx4->Signal(g_fence11, g_value + 1))) {
        ctx4->Release();
        logf("upscaler: the shared fence could not be signalled; %s off", name());
        g_ok = false;
        return false;
    }
    const uint64_t ready = ++g_value;
    ctx->Flush();  // our queue waits for this value: the D3D11 work must reach the GPU now

    // D3D12: the upscaler, after the inputs.
    const uint64_t now = [] {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        return static_cast<uint64_t>(q.QuadPart);
    }();
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    float frame_ms = g_last_qpc ? static_cast<float>(now - g_last_qpc) * 1000.0f / static_cast<float>(freq.QuadPart) : 16.7f;
    if (frame_ms > 100.0f) frame_ms = 100.0f;
    g_last_qpc = now;

    bool ok = SUCCEEDED(slot.alloc->Reset()) && SUCCEEDED(g_list->Reset(slot.alloc, nullptr));
    if (ok && ffx()) {
        FfxDispatchUpscale d = {};
        d.header = {kFfxDispatchUpscale, nullptr};
        d.command_list = g_list;
        d.color = ffx_res(g_color, ffx_format(g_color.fmt), false);
        d.depth = ffx_res(g_depth, kFfxR32Float, false);
        d.motion = ffx_res(g_motion, ffx_format(g_motion.fmt), false);
        d.output = ffx_res(g_out, ffx_format(g_out.fmt), true);
        d.jitter = {in.jitter_x, in.jitter_y};
        d.motion_scale = {1.0f, 1.0f};
        d.render_size = {in.render_w, in.render_h};
        d.upscale_size = {g_ow, g_oh};
        d.frame_ms = frame_ms;
        d.pre_exposure = 1.0f;
        d.reset = in.reset;
        // Unreal: reversed infinite depth in centimetres; the vertical field of view is not read (60 degrees).
        // A standard depth buffer (Q5, an engine not known): a finite far plane, in metres (a guess).
        d.camera_near = s_inverted ? 10.0f : 0.1f;
        d.camera_far = s_inverted ? 3.0e38f : 1000.0f;
        d.fov_y = 1.0472f;
        d.meters_per_unit = s_inverted ? 0.01f : 1.0f;
        const uint32_t r = g_ffx_dispatch(&g_ffx, &d.header);
        if (r != 0) {
            static int s_logged = 0;
            if (s_logged++ < 5) logf("upscaler: FSR dispatch failed (%u)", r);
            ok = false;
        }
    } else if (ok) {
        XessExecute e = {};
        e.color = g_color.r12, e.velocity = g_motion.r12, e.depth = g_depth.r12, e.output = g_out.r12;
        e.jitter_x = in.jitter_x, e.jitter_y = in.jitter_y;
        e.exposure = 1.0f;
        e.reset = in.reset ? 1u : 0u;
        e.input_w = in.render_w, e.input_h = in.render_h;
        const int r = g_xess_execute(g_xess, g_list, &e);
        if (r != kXessOk) {
            static int s_logged = 0;
            if (s_logged++ < 5) logf("upscaler: XeSS execute failed (%d)", r);
            ok = false;
        }
    }
    ok = SUCCEEDED(g_list->Close()) && ok;
    // The queue waits for the inputs even when nothing runs, so the values stay in order.
    g_queue->Wait(g_fence12, ready);
    if (ok) {
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
    }
    const uint64_t finished = ++g_value;
    g_queue->Signal(g_fence12, finished);
    slot.done = finished;
    g_slot = (g_slot + 1) % kSlots;

    // D3D11: after the upscaler (a GPU wait), its output into the caller's texture.
    ctx4->Wait(g_fence11, finished);
    if (ok && in.output != g_out.t11) ctx->CopyResource(in.output, g_out.t11);  // none when the caller reads ours
    ctx4->Release();
    // An upscaler that keeps failing costs the copies and the sync every frame for nothing: it stops.
    g_run_failures = ok ? 0 : g_run_failures + 1;
    if (g_run_failures >= kMaxRunFailures) {
        logf("upscaler: %s failed %d frames in a row; off, the game keeps its TAA", name(), g_run_failures);
        g_ok = false;
    }
    return ok;
}

void release() {
    if (!wait_idle(2000)) {
        // Released under work still running on the GPU would fault: left as they are (a leak, once).
        g_ok = false;
        return;
    }
    destroy_upscaler();
    if (g_xess && g_xess_destroy) g_xess_destroy(g_xess);
    g_xess = nullptr;
    release_ptr(g_depth_uav);
    release_ptr(g_depth_cs);
    for (Shared* s : {&g_color, &g_motion, &g_depth, &g_out}) release_shared(*s);
    release_ptr(g_list);
    for (Slot& s : g_slots) {
        release_ptr(s.alloc);
        s.done = 0;
    }
    release_ptr(g_fence11);
    release_ptr(g_fence12);
    release_ptr(g_queue);
    release_ptr(g_dev12);
    release_ptr(g_dev5);
    if (g_event) CloseHandle(g_event);
    g_event = nullptr;
    g_value = 0;
    g_ok = false;  // the libraries stay loaded; a new device is not served (as with NGX)
}

// Another upscaler chosen while the game runs: everything goes and init may run again on this device
// (the libraries stay loaded). A queue that did not finish keeps the bridge off, as release does.
void reset() {
    release();
    if (g_queue) return;
    g_tried = false;
    g_rw = g_rh = g_ow = g_oh = 0;
    g_fail_w = g_fail_h = 0;
    g_failures = 0;
    g_ffx_version[0] = 0;
}
#else
// The upscaler runtimes are 64-bit only.
bool init(ID3D11Device*, int) {
    logf("upscaler: FSR and XeSS need a 64-bit game");
    return false;
}
bool prepare(ID3D11DeviceContext*, unsigned, unsigned, unsigned, unsigned, bool) { return false; }
bool evaluate(ID3D11DeviceContext*, const ngx::Inputs&) { return false; }
bool files_present(int) { return false; }
ID3D11Texture2D* shared_output(unsigned, unsigned, DXGI_FORMAT) { return nullptr; }
void release() {}
const char* ffx_version() { return ""; }
void reset() {}
#endif
}  // namespace tessera::up12
