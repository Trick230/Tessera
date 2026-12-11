// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS super resolution through the driver's NGX runtime. The runtime is
// found through the driver's registry entry and loaded from the driver store
// only; the DLSS model DLL (nvngx_dlss.dll) is looked up by the runtime in the
// game folder, then in Tessera's download cache.
#include "ngx.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cwchar>

#include "config.h"
#include "log.h"

struct ID3D12Resource;

namespace tessera::ngx {
namespace {
// The runtime's ABI, as the driver's exports take it.
using Result = unsigned int;
constexpr Result kSuccess = 0x1;
bool failed(Result r) { return (r & 0xFFF00000u) == 0xBAD00000u; }

constexpr int kApiVersion = 0x15;
constexpr int kFeatureSuperSampling = 1;
constexpr int kEngineCustom = 0;
constexpr int kQualityMaxQuality = 2, kQualityDlaa = 5;
// Feature creation flags.
constexpr int kFlagHdr = 1 << 0, kFlagMvLowRes = 1 << 1, kFlagDepthInverted = 1 << 3, kFlagAutoExposure = 1 << 6;

// The runtime's parameter block: a C++ interface. The declaration order of
// the overloads fixes the vtable layout (MSVC ABI), so it matches the runtime's.
struct Parameter {
    virtual void Set(const char* name, unsigned long long v) = 0;
    virtual void Set(const char* name, float v) = 0;
    virtual void Set(const char* name, double v) = 0;
    virtual void Set(const char* name, unsigned int v) = 0;
    virtual void Set(const char* name, int v) = 0;
    virtual void Set(const char* name, ID3D11Resource* v) = 0;
    virtual void Set(const char* name, ID3D12Resource* v) = 0;
    virtual void Set(const char* name, void* v) = 0;
    virtual Result Get(const char* name, unsigned long long* v) const = 0;
    virtual Result Get(const char* name, float* v) const = 0;
    virtual Result Get(const char* name, double* v) const = 0;
    virtual Result Get(const char* name, unsigned int* v) const = 0;
    virtual Result Get(const char* name, int* v) const = 0;
    virtual Result Get(const char* name, ID3D11Resource** v) const = 0;
    virtual Result Get(const char* name, ID3D12Resource** v) const = 0;
    virtual Result Get(const char* name, void** v) const = 0;
    virtual void Reset() = 0;
};
struct Handle;

using LogCallback = void(__cdecl*)(const char* message, int level, int source);
struct PathList {
    const wchar_t* const* path;
    unsigned int length;
};
struct LoggingInfo {
    LogCallback callback;
    int minimum_level;  // 0 off, 1 on, 2 verbose
    bool disable_other_sinks;
};
struct FeatureCommonInfo {
    PathList paths;
    void* internal;
    LoggingInfo logging;
};

using InitProjectIdFn = Result(__cdecl*)(const char* project_id, int engine, const char* engine_version,
                                         const wchar_t* data_path, ID3D11Device* dev, int version,
                                         const FeatureCommonInfo* info);
using ParamsFn = Result(__cdecl*)(Parameter** out);
using DestroyParamsFn = Result(__cdecl*)(Parameter* p);
using CreateFn = Result(__cdecl*)(ID3D11DeviceContext* ctx, int feature, Parameter* p, Handle** out);
using ReleaseFn = Result(__cdecl*)(Handle* h);
using EvaluateFn = Result(__cdecl*)(ID3D11DeviceContext* ctx, const Handle* h, const Parameter* p, void* progress);

// Tessera's own project id (NGX asks one of every program that is not registered with NVIDIA).
constexpr char kProjectId[] = "6f1c2a7e-3b5d-4e8a-9c21-7d4b0e5f3a19";

HMODULE g_rt = nullptr;
InitProjectIdFn g_init = nullptr;
ParamsFn g_alloc = nullptr, g_caps = nullptr;
DestroyParamsFn g_destroy = nullptr;
CreateFn g_create = nullptr;
ReleaseFn g_release = nullptr;
EvaluateFn g_evaluate = nullptr;

ID3D11Device* g_dev = nullptr;  // the device NGX was initialised for (not owned)
bool g_tried = false, g_ok = false;
Parameter* g_params = nullptr;
Handle* g_feature = nullptr;
unsigned g_rw = 0, g_rh = 0, g_ow = 0, g_oh = 0;
bool g_inverted = true;  // the depth direction the feature was made for
unsigned g_fail_w = 0, g_fail_h = 0;  // the last size whose feature was not created
int g_preset = 0;  // upscaler_preset the feature was made with (a change while the game runs makes it again)
int g_failures = 0;
wchar_t g_data[MAX_PATH], g_cache[MAX_PATH];
const wchar_t* g_path_list[1];

std::atomic<int> g_log_lines{0};
void __cdecl on_log(const char* message, int, int) {
    if (g_log_lines.fetch_add(1, std::memory_order_relaxed) >= 200 || !message) return;
    // Lines from the runtime end with their own newline.
    char line[512];
    size_t n = strnlen(message, sizeof line - 1);
    memcpy(line, message, n);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) --n;
    line[n] = 0;
    logf("ngx: %s", line);
}

// The runtime's folder, from the driver's registry entry.
bool runtime_path(wchar_t* out, DWORD size) {
    DWORD bytes = size * sizeof(wchar_t);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath",
                     RRF_RT_REG_SZ, nullptr, out, &bytes) != ERROR_SUCCESS)
        return false;
    const size_t n = wcslen(out);
    return n && n + 12 < size && wcscat_s(out, size, L"\\_nvngx.dll") == 0;
}

bool data_dirs() {
    DWORD n = GetEnvironmentVariableW(L"TESSERA_DATA_DIR", g_data, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        wchar_t base[MAX_PATH];
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        if (swprintf_s(g_data, L"%s\\Tessera", base) < 0) return false;
    }
    if (swprintf_s(g_cache, L"%s\\upscalers", g_data) < 0) return false;
    if (wcscat_s(g_data, L"\\ngx") != 0) return false;
    CreateDirectoryW(g_data, nullptr);
    return true;
}

bool load() {
    wchar_t path[MAX_PATH];
    if (!runtime_path(path, MAX_PATH)) {
        logf("ngx: no NVIDIA NGX runtime registered (not an NVIDIA driver?)");
        return false;
    }
    g_rt = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_rt) {
        logf("ngx: %ls did not load (%lu)", path, GetLastError());
        return false;
    }
    g_init = reinterpret_cast<InitProjectIdFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_Init_ProjectID"));
    g_alloc = reinterpret_cast<ParamsFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_AllocateParameters"));
    g_caps = reinterpret_cast<ParamsFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_GetCapabilityParameters"));
    g_destroy = reinterpret_cast<DestroyParamsFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_DestroyParameters"));
    g_create = reinterpret_cast<CreateFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_CreateFeature"));
    g_release = reinterpret_cast<ReleaseFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_ReleaseFeature"));
    g_evaluate = reinterpret_cast<EvaluateFn>(GetProcAddress(g_rt, "NVSDK_NGX_D3D11_EvaluateFeature"));
    if (!g_init || !g_alloc || !g_caps || !g_destroy || !g_create || !g_release || !g_evaluate) {
        logf("ngx: %ls lacks the D3D11 entry points", path);
        return false;
    }
    return true;
}
}  // namespace

bool init(ID3D11Device* dev) {
    if (g_tried) {
        if (dev != g_dev && g_dev) {
            // NGX stays tied to the device it was initialised for.
            static bool s_logged = false;
            if (!s_logged) logf("ngx: the game made a new device; DLSS stays off for it");
            s_logged = true;
        }
        return g_ok && dev == g_dev;
    }
    g_tried = true;
    if (!data_dirs() || !load()) return false;
    g_path_list[0] = g_cache;
    FeatureCommonInfo info = {};
    info.paths = {g_path_list, 1};
    info.logging = {&on_log, 1, false};
    Result r = g_init(kProjectId, kEngineCustom, "1.0", g_data, dev, kApiVersion, &info);
    if (failed(r)) {
        logf("ngx: init failed (0x%08x)", r);
        return false;
    }
    Parameter* caps = nullptr;
    int available = 0, needs_driver = 0;
    if (!failed(g_caps(&caps)) && caps) {
        caps->Get("SuperSampling.Available", &available);
        caps->Get("SuperSampling.NeedsUpdatedDriver", &needs_driver);
        g_destroy(caps);
    }
    if (!available) {
        logf("ngx: DLSS super resolution not available%s", needs_driver ? " (needs a newer driver)" : "");
        return false;
    }
    if (failed(g_alloc(&g_params)) || !g_params) {
        logf("ngx: no parameter block");
        return false;
    }
    g_dev = dev;
    g_ok = true;
    logf("ngx: DLSS super resolution ready");
    return true;
}

bool prepare(ID3D11DeviceContext* ctx, unsigned render_w, unsigned render_h, unsigned out_w, unsigned out_h,
             bool depth_inverted) {
    if (!g_ok) return false;
    if (g_feature && render_w == g_rw && render_h == g_rh && out_w == g_ow && out_h == g_oh && depth_inverted == g_inverted &&
        config().upscaler_preset == g_preset)
        return true;
    // A size that failed is not retried every frame; after a few failures DLSS stays off.
    if (!g_feature && render_w == g_fail_w && render_h == g_fail_h) return false;
    if (g_feature) {
        g_release(g_feature);
        g_feature = nullptr;
    }
    const bool dlaa = render_w == out_w && render_h == out_h;
    g_params->Reset();
    g_params->Set("Width", render_w);
    g_params->Set("Height", render_h);
    g_params->Set("OutWidth", out_w);
    g_params->Set("OutHeight", out_h);
    g_params->Set("PerfQualityValue", dlaa ? kQualityDlaa : kQualityMaxQuality);
    // Motion vectors at render size (also with dynamic resolution, as a sub-rectangle), not jittered;
    // reversed Z; HDR colour before tone mapping.
    const int flags = kFlagHdr | (depth_inverted ? kFlagDepthInverted : 0) | kFlagAutoExposure | kFlagMvLowRes;
    g_params->Set("DLSS.Feature.Create.Flags", flags);
    g_params->Set("DLSS.Enable.Output.Subrects", 0);
    // upscaler_preset: the model for every quality mode (1 = A ... 13 = M); 0 = the runtime's choice.
    if (const unsigned p = static_cast<unsigned>(config().upscaler_preset)) {
        static const char* const kModes[] = {"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"};
        for (const char* q : kModes) {
            char name[48];
            wsprintfA(name, "DLSS.Hint.Render.Preset.%s", q);
            g_params->Set(name, p);
        }
    }
    g_params->Set("CreationNodeMask", 1u);
    g_params->Set("VisibilityNodeMask", 1u);
    const Result r = g_create(ctx, kFeatureSuperSampling, g_params, &g_feature);
    if (failed(r) || !g_feature) {
        logf("ngx: DLSS %ux%u -> %ux%u not created (0x%08x)", render_w, render_h, out_w, out_h, r);
        g_feature = nullptr;
        g_fail_w = render_w, g_fail_h = render_h;
        if (++g_failures >= 3) {
            logf("ngx: DLSS off after %d failed creations", g_failures);
            g_ok = false;
        }
        return false;
    }
    g_rw = render_w, g_rh = render_h, g_ow = out_w, g_oh = out_h;
    g_inverted = depth_inverted;
    g_preset = config().upscaler_preset;
    logf("ngx: DLSS %ux%u -> %ux%u%s", render_w, render_h, out_w, out_h, dlaa ? " (DLAA)" : "");
    return true;
}

bool evaluate(ID3D11DeviceContext* ctx, const Inputs& in) {
    if (!g_feature) return false;
    g_params->Set("Color", in.color);
    g_params->Set("Depth", in.depth);
    g_params->Set("MotionVectors", in.motion);
    g_params->Set("Output", in.output);
    g_params->Set("Jitter.Offset.X", in.jitter_x);
    g_params->Set("Jitter.Offset.Y", in.jitter_y);
    g_params->Set("MV.Scale.X", 1.0f);
    g_params->Set("MV.Scale.Y", 1.0f);
    g_params->Set("Reset", in.reset ? 1 : 0);
    g_params->Set("DLSS.Render.Subrect.Dimensions.Width", in.render_w);
    g_params->Set("DLSS.Render.Subrect.Dimensions.Height", in.render_h);
    g_params->Set("DLSS.Pre.Exposure", 1.0f);
    g_params->Set("DLSS.Exposure.Scale", 1.0f);
    const Result r = g_evaluate(ctx, g_feature, g_params, nullptr);
    if (failed(r)) {
        static int s_logged = 0;
        if (s_logged++ < 5) logf("ngx: DLSS evaluation failed (0x%08x)", r);
        return false;
    }
    return r == kSuccess || !failed(r);
}

void release() {
    if (g_feature && g_release) g_release(g_feature);
    g_feature = nullptr;
    if (g_params && g_destroy) g_destroy(g_params);
    g_params = nullptr;
    g_rw = g_rh = g_ow = g_oh = 0;
    // NGX stays initialised for the old device; a new device would need a new init.
    g_ok = false;
}

void reset() {
    if (g_feature && g_release) g_release(g_feature);
    g_feature = nullptr;
    g_rw = g_rh = g_ow = g_oh = 0;
    g_fail_w = g_fail_h = 0;
}
}  // namespace tessera::ngx
