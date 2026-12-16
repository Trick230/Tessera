// SPDX-License-Identifier: GPL-3.0-or-later
// NVAPI, seen from the game's side. NVAPI has one export, nvapi_QueryInterface,
// which the game resolves with GetProcAddress, usually before it creates a
// D3D device. The GetProcAddress imports of the game (its exe and the DLLs
// in its folder, also those loaded later) are patched when the layer
// loads (chaining the previous pointer), and nvapi_QueryInterface is handed
// back wrapped; every other name and id goes to the original untouched,
// except the few memory.cpp wants (memory_import_hook), patched the same way
// in import tables and in GetProcAddress results.
//   M1: NvAPI_GPU_GetMemoryInfo(Ex) reports at most the budget the game is given.
//   P1: NvAPI_D3D_Sleep (Reflex, the game's frame start) also holds the start
//       for the limiter (limiter_game_sleep), after the driver's own sleep;
//       NvAPI_D3D_SetLatencyMarker's SIMULATION_START stands in for it when
//       the game sends markers without sleeping (Reflex off in its menu).
//       limiter_reflex: Reflex turned on for a game without it (our own calls
//       go to NVAPI directly, never through these wrappers); a game seen
//       calling NvAPI_D3D_SetSleepMode or NvAPI_D3D_Sleep owns it.
#include "nvapi.h"

#include <windows.h>
#include <psapi.h>

#include <intrin.h>

#include <atomic>
#include <cstring>

#include "clock.h"
#include "log.h"
#include "low_latency.h"
#include "memory.h"
#include "module.h"
#include "pacing.h"
#include "stream_io.h"

namespace tessera {
namespace {
using NvStatus = int;
using QueryInterface = void*(__cdecl*)(unsigned);
using GetMemoryInfo = NvStatus(__cdecl*)(void*, uint32_t*);
using GetMemoryInfoEx = NvStatus(__cdecl*)(void*, uint64_t*);
using GetProc = FARPROC(WINAPI*)(HMODULE, LPCSTR);

// Ids from the public NVAPI interface table.
constexpr unsigned kGetMemoryInfo = 0x07F9B368;
constexpr unsigned kGetMemoryInfoEx = 0xC0599498;
constexpr unsigned kD3DSleep = 0x852CD1D2;  // NvAPI_D3D_Sleep(IUnknown* device)
using D3DSleep = NvStatus(__cdecl*)(void*);
std::atomic<D3DSleep> g_d3d_sleep{nullptr};
// NvAPI_D3D_SetLatencyMarker(IUnknown* device, NV_LATENCY_MARKER_PARAMS*):
// {u32 version, u64 frameID, u32 markerType, ...}; SIMULATION_START is 0.
constexpr unsigned kD3DSetLatencyMarker = 0xD9984C05;
using D3DMarker = NvStatus(__cdecl*)(void*, void*);
std::atomic<D3DMarker> g_d3d_marker{nullptr};

// NvAPI_D3D_SetSleepMode(IUnknown* device, NV_SET_SLEEP_MODE_PARAMS*).
constexpr unsigned kD3DSetSleepMode = 0xAC1CA9E0;
constexpr unsigned kInitialize = 0x0150E828;  // NvAPI_Initialize()
using D3DSetSleepMode = NvStatus(__cdecl*)(void*, void*);
using Initialize = NvStatus(__cdecl*)();
std::atomic<D3DSetSleepMode> g_d3d_set_sleep{nullptr};  // the game's, chained
std::atomic<bool> g_game_reflex{false};
// NV_SET_SLEEP_MODE_PARAMS_V1.
struct SleepModeParams {
    uint32_t version;
    uint8_t low_latency;
    uint8_t boost;
    uint32_t min_interval_us;
    uint8_t use_markers;
    uint8_t reserved[31];
};
static_assert(sizeof(SleepModeParams) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1");
// Ours, resolved straight from NVAPI (not the wrappers handed to the game).
std::atomic<D3DSleep> g_own_sleep{nullptr};

GetProc g_get_proc = nullptr;  // written once in DllMain, before the patch
std::atomic<QueryInterface> g_qi{nullptr};
std::atomic<GetMemoryInfo> g_mem{nullptr};
std::atomic<GetMemoryInfoEx> g_mem_ex{nullptr};

constexpr uint32_t nv_version(uint32_t size, uint32_t v) { return size | (v << 16); }

// NV_DISPLAY_DRIVER_MEMORY_INFO V1-V3 (KB): version, dedicated, available
// dedicated, system, shared, [V2+] current available dedicated, ...
NvStatus __cdecl hk_get_memory_info(void* gpu, uint32_t* info) {
    const NvStatus st = g_mem.load(std::memory_order_relaxed)(gpu, info);
    // Only for the game's own calls (also before its device, as the DXGI
    // descriptions): SDKs and overlays keep the real numbers.
    if (st != 0 || !info || !is_game_code(_ReturnAddress())) return st;
    const uint32_t v = info[0];
    const bool v1 = v == nv_version(20, 1), v2 = v == nv_version(24, 2), v3 = v == nv_version(32, 3);
    if (!v1 && !v2 && !v3) return st;
    const uint64_t dedicated = static_cast<uint64_t>(info[1]) << 10;
    const uint64_t told = memory_reported_for(0x10DE, dedicated);
    if (told >= dedicated) return st;
    const uint32_t told_kb = static_cast<uint32_t>(told >> 10);
    if (!v1) {
        // Keep what the game already uses; current available is measured
        // against available dedicated: used = available - current available.
        const uint32_t used = info[2] > info[5] ? info[2] - info[5] : 0;
        const uint32_t free_kb = told_kb > used ? told_kb - used : 0;
        if (info[5] > free_kb) info[5] = free_kb;
    }
    info[1] = told_kb;
    if (info[2] > told_kb) info[2] = told_kb;
    return st;
}

// NV_GPU_MEMORY_INFO_EX V1 (bytes): version (padded to 8), dedicated,
// available dedicated, system, shared, current available dedicated, then
// eviction and promotion counters.
NvStatus __cdecl hk_get_memory_info_ex(void* gpu, uint64_t* info) {
    const NvStatus st = g_mem_ex.load(std::memory_order_relaxed)(gpu, info);
    // As hk_get_memory_info: for the game's calls only.
    if (st != 0 || !info || !is_game_code(_ReturnAddress())) return st;
    if (static_cast<uint32_t>(info[0]) != nv_version(80, 1)) return st;
    const uint64_t dedicated = info[1];
    const uint64_t told = memory_reported_for(0x10DE, dedicated);
    if (told >= dedicated) return st;
    const uint64_t used = info[2] > info[5] ? info[2] - info[5] : 0;
    const uint64_t free_bytes = told > used ? told - used : 0;
    if (info[5] > free_bytes) info[5] = free_bytes;
    info[1] = told;
    if (info[2] > told) info[2] = told;
    return st;
}

NvStatus __cdecl hk_d3d_sleep(void* dev) {
    g_game_reflex.store(true, std::memory_order_relaxed);
    VendorSleep call;
    const NvStatus st = g_d3d_sleep.load(std::memory_order_relaxed)(dev);
    if (call.outermost()) pace_game_frame_start();
    return st;
}

NvStatus __cdecl hk_d3d_set_sleep_mode(void* dev, void* params) {
    if (!g_game_reflex.exchange(true, std::memory_order_relaxed)) logf("reflex: the game sets its own sleep mode");
    return g_d3d_set_sleep.load(std::memory_order_relaxed)(dev, params);
}

NvStatus __cdecl hk_d3d_marker(void* dev, void* params) {
    uint32_t type = ~0u;
    if (params) memcpy(&type, static_cast<const uint8_t*>(params) + 16, sizeof type);
    // dxvk-nvapi forwards to vkSetLatencyMarkerNV: hold at the outermost call only.
    VendorSleep call;
    if (type == 0 && call.outermost()) pace_marker_frame_start();
    return g_d3d_marker.load(std::memory_order_relaxed)(dev, params);
}

void* __cdecl hk_query_interface(unsigned id) {
    void* const p = g_qi.load(std::memory_order_relaxed)(id);
    if (!p) return p;
    // The first pointer the game gets for each id is the one we chain to;
    // NVAPI returns the same pointer for an id every time.
    if (id == kGetMemoryInfo) {
        GetMemoryInfo expected = nullptr;
        g_mem.compare_exchange_strong(expected, reinterpret_cast<GetMemoryInfo>(p));
        return reinterpret_cast<void*>(&hk_get_memory_info);
    }
    if (id == kD3DSleep) {
        D3DSleep expected = nullptr;
        g_d3d_sleep.compare_exchange_strong(expected, reinterpret_cast<D3DSleep>(p));
        if (g_d3d_sleep.load(std::memory_order_relaxed) != reinterpret_cast<D3DSleep>(p)) return p;
        return reinterpret_cast<void*>(&hk_d3d_sleep);
    }
    if (id == kD3DSetSleepMode) {
        D3DSetSleepMode expected = nullptr;
        g_d3d_set_sleep.compare_exchange_strong(expected, reinterpret_cast<D3DSetSleepMode>(p));
        if (g_d3d_set_sleep.load(std::memory_order_relaxed) != reinterpret_cast<D3DSetSleepMode>(p)) return p;
        return reinterpret_cast<void*>(&hk_d3d_set_sleep_mode);
    }
    if (id == kD3DSetLatencyMarker) {
        D3DMarker expected = nullptr;
        g_d3d_marker.compare_exchange_strong(expected, reinterpret_cast<D3DMarker>(p));
        if (g_d3d_marker.load(std::memory_order_relaxed) != reinterpret_cast<D3DMarker>(p)) return p;
        return reinterpret_cast<void*>(&hk_d3d_marker);
    }
    if (id == kGetMemoryInfoEx) {
        GetMemoryInfoEx expected = nullptr;
        g_mem_ex.compare_exchange_strong(expected, reinterpret_cast<GetMemoryInfoEx>(p));
        return reinterpret_cast<void*>(&hk_get_memory_info_ex);
    }
    return p;
}

std::atomic<bool> g_stream_imports{false};

FARPROC WINAPI hk_get_proc_address(HMODULE m, LPCSTR name) {
    const FARPROC p = g_get_proc(m, name);
    // HIWORD 0: lookup by ordinal, no name to read.
    if (!p || !(reinterpret_cast<uintptr_t>(name) >> 16)) return p;
    if (name[0] != 'n' || std::strcmp(name, "nvapi_QueryInterface") != 0) {
        // P1: other vendors' frame-start calls (Anti-Lag 2, XeLL).
        if (void* h = latency_import_hook(name, reinterpret_cast<void*>(p))) return reinterpret_cast<FARPROC>(h);
        // M1 (also delay-load imports, whose helper resolves through here).
        if (void* h = memory_import_hook(name, reinterpret_cast<void*>(p))) return reinterpret_cast<FARPROC>(h);
        if (g_stream_imports.load(std::memory_order_relaxed))
            if (void* h = stream_import_hook(name, reinterpret_cast<void*>(p))) return reinterpret_cast<FARPROC>(h);
        return p;
    }
    QueryInterface expected = nullptr;
    if (g_qi.compare_exchange_strong(expected, reinterpret_cast<QueryInterface>(p))) {
        // Keep NVAPI loaded for the process's life: the game may free it after a
        // query, and our wrapper and Reflex injection call through this pointer.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(p), &pinned);
    }
    // A second nvapi64.dll (unlikely) would not match what we chain to.
    if (g_qi.load(std::memory_order_relaxed) != reinterpret_cast<QueryInterface>(p)) return p;
    return reinterpret_cast<FARPROC>(&hk_query_interface);
}

// kernel32's and kernelbase's GetProcAddress: an import holding either is
// unhooked (modules importing through the api set get kernelbase's).
void* g_sys[2] = {};
bool is_system(void* p) { return p && (p == g_sys[0] || p == g_sys[1]); }

wchar_t g_game_dir[MAX_PATH];  // exe folder with a trailing '\'
size_t g_game_dir_len = 0;
HMODULE g_self = nullptr;

bool in_game_dir(const wchar_t* path, size_t len) {
    return g_game_dir_len && len > g_game_dir_len && _wcsnicmp(path, g_game_dir, g_game_dir_len) == 0;
}

void write_slot(void* volatile* slot, void* value) {
    // As in vtable.cpp: write in place when writable, and never drop
    // execute rights from a page that shares code (merged sections).
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(const_cast<void**>(slot), &mi, sizeof mi)) return;
    const DWORD writable = PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
    if (mi.Protect & writable) {
        InterlockedExchangePointer(slot, value);
        return;
    }
    const DWORD rw = (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ)) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    DWORD old;
    if (!VirtualProtect(const_cast<void**>(slot), sizeof(void*), rw, &old)) return;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(const_cast<void**>(slot), sizeof(void*), old, &old);
}

// Committed image memory: where a bound import resolved by the loader points.
bool in_image(const void* p) {
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(p, &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Type == MEM_IMAGE;
}
// Points one module's GetProcAddress imports at ours. False while the
// loader has not bound them yet (it announces a DLL before binding it).
// `only`: 0 every group, else only the stream I/O (kOnlyStream) or clock
// (kOnlyClock) imports, for a group turned on after the modules loaded.
constexpr int kOnlyStream = 1, kOnlyClock = 2;
// P7: the game's own code only, the exe or an engine module (Unity's player,
// IL2CPP's game code). Middleware in the folder (frame generation, upscalers,
// chained layers, audio, store SDKs) compares its clock with the display's and
// the driver's, which the console clock does not move.
bool clock_module(uint8_t* base) {
    if (base == reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr))) return true;
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(base), path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const wchar_t* file = wcsrchr(path, L'\\');
    file = file ? file + 1 : path;
    return _wcsicmp(file, L"UnityPlayer.dll") == 0 || _wcsicmp(file, L"GameAssembly.dll") == 0;
}
// game_clock: clock_module(base) when known; -1: asked here (a loader call, so never from the writer tick).
bool patch_module(uint8_t* base, int only = 0, int game_clock = -1) {
    const bool stream_only = only != 0;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return true;
    const bool clock_here = only != kOnlyStream && clock_import_wanted("QueryPerformanceCounter") &&
                            (game_clock < 0 ? clock_module(base) : game_clock != 0);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return true;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return true;
    bool bound = true;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (!imp->OriginalFirstThunk) continue;  // no name table to match against
        // Bound imports (old or new style) hold stale addresses until the loader checks them.
        const bool prebound = imp->TimeDateStamp != 0;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            const char* const name = reinterpret_cast<const char*>(by_name->Name);
            const bool stream = only != kOnlyClock && g_stream_imports.load(std::memory_order_relaxed) &&
                                stream_import_wanted(name);
            const bool clock = clock_here && clock_import_wanted(name);
            const bool gpa = !stream_only && std::strcmp(name, "GetProcAddress") == 0;
            const bool latency = !stream_only && latency_import_wanted(name);
            if (!stream && !clock && !gpa && !latency && (stream_only || !memory_import_wanted(name))) continue;
            void* const current = reinterpret_cast<void*>(iat->u1.Function);
            if (iat->u1.Function == names->u1.AddressOfData || (prebound && !in_image(current))) {
                bound = false;  // still the name entry
                continue;
            }
            if (latency) {
                if (void* h = latency_import_hook(name, current))
                    write_slot(reinterpret_cast<void* volatile*>(&iat->u1.Function), h);
                continue;
            }
            if (clock) {
                if (void* h = clock_import_hook(name, current))
                    write_slot(reinterpret_cast<void* volatile*>(&iat->u1.Function), h);
                continue;
            }
            if (!gpa) {
                if (void* h = stream ? stream_import_hook(name, current) : memory_import_hook(name, current))
                    write_slot(reinterpret_cast<void* volatile*>(&iat->u1.Function), h);
                continue;
            }
            if (current == reinterpret_cast<void*>(&hk_get_proc_address)) continue;
            // Chain to the first one seen (the exe's, possibly another
            // tool's hook); elsewhere replace only that one or, when it is
            // the system's, the system's: any other pointer is not ours.
            if (!g_get_proc) g_get_proc = reinterpret_cast<GetProc>(current);
            void* const chained = reinterpret_cast<void*>(g_get_proc);
            if (current != chained && !(is_system(current) && is_system(chained))) continue;
            write_slot(reinterpret_cast<void* volatile*>(&iat->u1.Function),
                       reinterpret_cast<void*>(&hk_get_proc_address));
        }
    }
    return bound;
}

// Game DLLs loaded later wait here until the loader has bound their imports;
// each later load retries them, and the writer tick those it saw already
// (by then the loader is long done with their import table).
constexpr int kPending = 64;
uint8_t* g_pending[kPending];
int g_npending = 0;
uint8_t g_pending_seen[kPending];  // writer ticks that saw the entry
bool g_pending_clock[kPending];    // clock_module, asked when it was added (the tick must not call the loader)
// Notifications are serialised among themselves, not with the writer tick.
SRWLOCK g_pending_lock = SRWLOCK_INIT;
std::atomic<bool> g_any_pending{false};  // a hint for the writer tick

void remove_pending(int i) {
    --g_npending;
    g_pending[i] = g_pending[g_npending];
    g_pending_seen[i] = g_pending_seen[g_npending];
    g_pending_clock[i] = g_pending_clock[g_npending];
}
void add_pending(uint8_t* base, bool game_clock) {
    if (g_npending == kPending) return;
    g_pending_seen[g_npending] = 0;
    g_pending_clock[g_npending] = game_clock;
    g_pending[g_npending++] = base;
}
void retry_pending(bool tick) {
    for (int i = 0; i < g_npending; ++i) {
        if (tick && !g_pending_seen[i]++) continue;
        if (patch_module(g_pending[i], 0, g_pending_clock[i])) remove_pending(i--);
    }
}
void note_pending() { g_any_pending.store(g_npending != 0, std::memory_order_relaxed); }

struct Unicode {
    USHORT len, max;  // bytes
    PWSTR s;
};
struct DllNotification {
    ULONG flags;
    const Unicode* full_name;
    const Unicode* base_name;
    void* base;
    ULONG size;
};
using DllCallback = void(CALLBACK*)(ULONG, const DllNotification*, void*);
using LdrRegister = LONG(NTAPI*)(ULONG, DllCallback, void*, void**);
constexpr ULONG kDllLoaded = 1, kDllUnloaded = 2;

void CALLBACK on_dll(ULONG reason, const DllNotification* d, void*) {
    if (!d) return;
    AcquireSRWLockExclusive(&g_pending_lock);
    if (reason == kDllUnloaded) {
        for (int i = 0; i < g_npending; ++i)
            if (g_pending[i] == d->base) remove_pending(i--);
        note_pending();
        ReleaseSRWLockExclusive(&g_pending_lock);
        return;
    }
    if (reason != kDllLoaded) {
        ReleaseSRWLockExclusive(&g_pending_lock);
        return;
    }
    // Loads announced earlier are bound by now (nvapi64.dll itself, loaded
    // by a game DLL, comes through here before that DLL resolves NVAPI).
    retry_pending(false);
    const Unicode* n = d->full_name;
    if (n && n->s && in_game_dir(n->s, n->len / sizeof(wchar_t)) && d->base != g_self) {
        // Asked here, under the loader lock the loader already holds.
        const bool game_clock = clock_module(static_cast<uint8_t*>(d->base));
        if (!patch_module(static_cast<uint8_t*>(d->base), 0, game_clock))
            add_pending(static_cast<uint8_t*>(d->base), game_clock);
    }
    note_pending();
    ReleaseSRWLockExclusive(&g_pending_lock);
}
}  // namespace

void nvapi_patch_imports() {
    // The game will call into us from now on: stay loaded even if it frees
    // d3d11.dll after a probe. Safe under the loader lock.
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&hk_get_proc_address), &g_self))
        return;
    const DWORD n = GetModuleFileNameW(nullptr, g_game_dir, MAX_PATH);
    if (n && n < MAX_PATH)
        if (wchar_t* s = wcsrchr(g_game_dir, L'\\')) {
            s[1] = 0;
            g_game_dir_len = wcslen(g_game_dir);
        }
    const wchar_t* const sys[2] = {L"kernel32.dll", L"kernelbase.dll"};
    for (int k = 0; k < 2; ++k)
        if (HMODULE h = GetModuleHandleW(sys[k])) g_sys[k] = reinterpret_cast<void*>(GetProcAddress(h, "GetProcAddress"));
    // The exe first: its pointer is the one chained to.
    auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    patch_module(exe);
    // Game DLLs already loaded (static imports are bound before any DllMain).
    HMODULE mods[512];
    DWORD bytes = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) {
        const DWORD count = (bytes < sizeof mods ? bytes : sizeof mods) / sizeof(HMODULE);
        for (DWORD i = 0; i < count; ++i) {
            wchar_t path[MAX_PATH];
            const DWORD len = GetModuleFileNameW(mods[i], path, MAX_PATH);
            auto* base = reinterpret_cast<uint8_t*>(mods[i]);
            if (base == exe || mods[i] == g_self || !len || len >= MAX_PATH || !in_game_dir(path, len)) continue;
            const bool game_clock = clock_module(base);
            if (!patch_module(base, 0, game_clock)) add_pending(base, game_clock);
        }
    }
    note_pending();
    // And those loaded later. The callback stays valid: the module is pinned.
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
        void* cookie = nullptr;
        if (auto reg = reinterpret_cast<LdrRegister>(GetProcAddress(nt, "LdrRegisterDllNotification")))
            reg(0, &on_dll, nullptr, &cookie);
    }
}

void nvapi_background_tick() {
    if (!g_any_pending.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&g_pending_lock);
    retry_pending(true);
    note_pending();
    ReleaseSRWLockExclusive(&g_pending_lock);
}

// NVAPI's query function, loaded and initialized once: the game's module
// when it has one, else the driver's DLL from System32 (kept loaded: NVAPI is
// not meant to be unloaded under a device). NvAPI_Initialize is counted, so
// calling it when the game already did is harmless.
namespace {
INIT_ONCE g_own_nvapi_once = INIT_ONCE_STATIC_INIT;
QueryInterface g_own_qi = nullptr;  // written once inside g_own_nvapi_once

BOOL CALLBACK load_own_nvapi(PINIT_ONCE, void*, void**) {
    QueryInterface qi = g_qi.load(std::memory_order_relaxed);
    if (!qi) {
#ifdef _WIN64
        HMODULE m = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
        HMODULE m = LoadLibraryExW(L"nvapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#endif
        qi = m ? reinterpret_cast<QueryInterface>(GetProcAddress(m, "nvapi_QueryInterface")) : nullptr;
    }
    const auto init = qi ? reinterpret_cast<Initialize>(qi(kInitialize)) : nullptr;
    if (init && init() == 0) g_own_qi = qi;
    return TRUE;
}

}  // namespace

bool reflex_inject(IUnknown* device) {
    if (!device || g_game_reflex.load(std::memory_order_relaxed)) return false;
    InitOnceExecuteOnce(&g_own_nvapi_once, load_own_nvapi, nullptr, nullptr);
    const QueryInterface qi = g_own_qi;
    if (!qi) {
        logf("reflex: not available (no NVAPI)");
        return false;
    }
    const auto set = reinterpret_cast<D3DSetSleepMode>(qi(kD3DSetSleepMode));
    const auto sleep = reinterpret_cast<D3DSleep>(qi(kD3DSleep));
    if (!set || !sleep) {
        logf("reflex: not available (driver without NvAPI_D3D_SetSleepMode)");
        return false;
    }
    SleepModeParams p{};
    p.version = nv_version(sizeof p, 1);
    p.low_latency = 1;
    p.boost = 1;
    const NvStatus st = set(device, &p);
    if (st != 0) {
        logf("reflex: not available (status %d)", st);
        return false;
    }
    g_own_sleep.store(sleep, std::memory_order_release);
    logf("reflex: injected (low latency mode and boost, no interval of its own)");
    return true;
}

void reflex_sleep(IUnknown* device) {
    if (const D3DSleep sleep = g_own_sleep.load(std::memory_order_acquire)) sleep(device);
}

bool reflex_game_owned() { return g_game_reflex.load(std::memory_order_relaxed); }

namespace {
// Patches one import group in the game modules already loaded (later ones go
// through on_dll with every group).
void patch_loaded(int only) {
    HMODULE mods[512];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) return;
    const DWORD count = (bytes < sizeof mods ? bytes : sizeof mods) / sizeof(HMODULE);
    const HMODULE exe = GetModuleHandleW(nullptr);
    for (DWORD i = 0; i < count; ++i) {
        if (mods[i] == g_self) continue;
        HMODULE held = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(mods[i]), &held))
            continue;
        wchar_t path[MAX_PATH];
        const DWORD len = GetModuleFileNameW(held, path, MAX_PATH);
        if (held == exe || (len && len < MAX_PATH && in_game_dir(path, len)))
            patch_module(reinterpret_cast<uint8_t*>(held), only);
        FreeLibrary(held);
    }
}
}  // namespace

void activate_stream_imports() {
    g_stream_imports.store(true, std::memory_order_relaxed);
    patch_loaded(kOnlyStream);
}

void activate_clock_imports() {
    if (g_self) patch_loaded(kOnlyClock);  // not in safe mode (no import patching at all)
}

// ---- The driver's V-Sync override for this game (limiter_vblank): forced on,
// Fast Sync or a flip interval show tearing presents at a blank instead, so
// scan line sync would cost a refresh. Read-only, once, on a thread of its
// own (DRS loads the driver's profile database).
namespace {
constexpr unsigned kDrsCreateSession = 0x0694D52E;
constexpr unsigned kDrsDestroySession = 0xDAD9CFF8;
constexpr unsigned kDrsLoadSettings = 0x375DBD6B;
constexpr unsigned kDrsGetBaseProfile = 0xDA8466A0;
constexpr unsigned kDrsFindApplicationByName = 0xEEE566B2;
constexpr unsigned kDrsGetSetting = 0x73BF8338;
constexpr uint32_t kVsyncModeId = 0x00A879CF;     // VSYNCMODE_ID
constexpr uint32_t kVsyncModeOff = 0x08416747;    // VSYNCMODE_FORCEOFF
constexpr uint32_t kVsyncModeApp = 0x60925292;    // VSYNCMODE_PASSIVE (the application's)
constexpr uint32_t kVsyncTearControlId = 0x005A375C;  // VSYNCTEARCONTROL_ID
constexpr uint32_t kVsyncTearControlOn = 0x99941284;  // VSYNCTEARCONTROL_ENABLE (Adaptive)
// Any other value syncs: FORCEON 0x47814940, VIRTUAL ("Fast") 0x18888888, FLIPINTERVAL2..4.
constexpr int kSettingNotFound = -160;            // NVAPI_SETTING_NOT_FOUND
// NVDRS_SETTING_V1: version, name[2048] (u16), id, type, location,
// isCurrentPredefined, isPredefinedValid, predefined value (4100), current value (4100).
constexpr size_t kSettingSize = 12320;
constexpr size_t kSettingCurrent = 4 + 4096 + 5 * 4 + 4100;
// NVDRS_APPLICATION_V1: version, isPredefined, appName, userFriendlyName, launcher (u16[2048] each).
constexpr size_t kAppSize = 4 + 4 + 3 * 4096;
using DrsSession = NvStatus(__cdecl*)(void*);
using DrsCreate = NvStatus(__cdecl*)(void**);
using DrsBase = NvStatus(__cdecl*)(void*, void**);
using DrsFindApp = NvStatus(__cdecl*)(void*, const wchar_t*, void**, void*);
using DrsGetSetting = NvStatus(__cdecl*)(void*, void*, uint32_t, void*);
alignas(8) uint8_t g_drs_setting[kSettingSize];  // the DRS thread's only
alignas(8) uint8_t g_drs_app[kAppSize];
wchar_t g_drs_name[2048];
std::atomic<int> g_driver_vsync{-1};
INIT_ONCE g_driver_vsync_once = INIT_ONCE_STATIC_INIT;

// A DWORD setting of the profile: 1 found (value in *v), 0 not set there, -1 error.
int drs_dword(DrsGetSetting get, void* session, void* profile, uint32_t id, uint32_t* v) {
    std::memset(g_drs_setting, 0, sizeof g_drs_setting);
    const uint32_t version = static_cast<uint32_t>(kSettingSize) | (1u << 16);
    std::memcpy(g_drs_setting, &version, 4);
    const NvStatus st = get(session, profile, id, g_drs_setting);
    if (st == kSettingNotFound) return 0;
    if (st != 0) return -1;
    std::memcpy(v, g_drs_setting + kSettingCurrent, 4);
    return 1;
}

DWORD WINAPI driver_vsync_main(void*) {
    InitOnceExecuteOnce(&g_own_nvapi_once, load_own_nvapi, nullptr, nullptr);
    const QueryInterface qi = g_own_qi;
    int result = -1;
    const char* where = "no NVAPI";
    uint32_t value = 0;
    if (qi) {
        const auto create = reinterpret_cast<DrsCreate>(qi(kDrsCreateSession));
        const auto destroy = reinterpret_cast<DrsSession>(qi(kDrsDestroySession));
        const auto load = reinterpret_cast<DrsSession>(qi(kDrsLoadSettings));
        const auto base = reinterpret_cast<DrsBase>(qi(kDrsGetBaseProfile));
        const auto find = reinterpret_cast<DrsFindApp>(qi(kDrsFindApplicationByName));
        const auto get = reinterpret_cast<DrsGetSetting>(qi(kDrsGetSetting));
        void* session = nullptr;
        where = "no DRS";
        if (create && destroy && load && base && find && get && create(&session) == 0) {
            if (load(session) == 0) {
                // The game's profile first (matched by its full path, as the
                // driver applies it), then the base one.
                const DWORD n = GetModuleFileNameW(nullptr, g_drs_name, 2048);
                if (n == 0 || n >= 2048) g_drs_name[0] = 0;
                std::memset(g_drs_app, 0, sizeof g_drs_app);
                const uint32_t aversion = static_cast<uint32_t>(kAppSize) | (1u << 16);
                std::memcpy(g_drs_app, &aversion, 4);
                void* profile = nullptr;
                void* used = nullptr;
                int got = 0;
                if (g_drs_name[0] && find(session, g_drs_name, &profile, g_drs_app) == 0 && profile) {
                    got = drs_dword(get, session, profile, kVsyncModeId, &value);
                    used = profile;
                    where = "game profile";
                }
                void* global = nullptr;
                if (got == 0 && base(session, &global) == 0 && global) {
                    got = drs_dword(get, session, global, kVsyncModeId, &value);
                    used = global;
                    where = "base profile";
                }
                // Adaptive (VSYNCTEARCONTROL enabled with FORCEON or FLIPINTERVAL2)
                // turns V-Sync off below the refresh rate: those presents tear.
                uint32_t tear = 0;
                const bool adaptive = got == 1 && drs_dword(get, session, used, kVsyncTearControlId, &tear) == 1 &&
                                      tear == kVsyncTearControlOn;
                result = got < 0 ? -1
                         : got == 1 && value != kVsyncModeOff && value != kVsyncModeApp && !adaptive ? 1
                                                                                                    : 0;
                if (got == 0) where = "not set";
                if (adaptive) where = "adaptive";
            }
            destroy(session);
        }
    }
    g_driver_vsync.store(result, std::memory_order_release);
    logf("nvidia: vertical sync %s (%s, value 0x%08x)", result == 1 ? "forced by the driver" : result == 0 ? "the application's" : "unknown",
         where, value);
    return 0;
}

BOOL CALLBACK start_driver_vsync(PINIT_ONCE, void*, void**) {
    if (HANDLE t = CreateThread(nullptr, 0, driver_vsync_main, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}
}  // namespace


// D6 GPU busy for the on-screen display: the driver's own utilization counter
// (NvAPI_GPU_GetDynamicPstatesInfoEx, as MSI Afterburner reads it), one call
// per reading. The GPU is picked once: the one whose adapter LUID matches, or
// the only one. Called from the statistics thread alone.
namespace {
constexpr unsigned kEnumPhysicalGpus = 0xE5AC921F;
constexpr unsigned kAdapterIdFromGpu = 0x0FF07FDE;
constexpr unsigned kDynamicPstates = 0x60DED2ED;
using EnumGpus = NvStatus(__cdecl*)(void* handles[64], uint32_t* count);
using AdapterId = NvStatus(__cdecl*)(void* gpu, LUID* luid);
struct PstatesEx {
    uint32_t version, flags;
    struct {
        uint32_t present, percentage;
    } domain[8];  // 0 is the graphics engine
};
static_assert(sizeof(PstatesEx) == 72, "NV_GPU_DYNAMIC_PSTATES_INFO_EX");
using Pstates = NvStatus(__cdecl*)(void* gpu, PstatesEx*);

Pstates g_pstates = nullptr;
void* g_busy_gpu = nullptr;
bool g_busy_tried = false;
}  // namespace

int nvidia_gpu_busy(const _LUID* luid) {
    if (!g_busy_tried) {
        g_busy_tried = true;
        InitOnceExecuteOnce(&g_own_nvapi_once, load_own_nvapi, nullptr, nullptr);
        const QueryInterface qi = g_own_qi;
        const auto enumerate = qi ? reinterpret_cast<EnumGpus>(qi(kEnumPhysicalGpus)) : nullptr;
        const auto adapter_id = qi ? reinterpret_cast<AdapterId>(qi(kAdapterIdFromGpu)) : nullptr;
        g_pstates = qi ? reinterpret_cast<Pstates>(qi(kDynamicPstates)) : nullptr;
        void* gpus[64] = {};
        uint32_t n = 0;
        if (enumerate && g_pstates && enumerate(gpus, &n) == 0 && n > 0) {
            if (n == 1) g_busy_gpu = gpus[0];
            for (uint32_t i = 0; i < n && i < 64 && luid && adapter_id; ++i) {
                LUID l = {};
                if (adapter_id(gpus[i], &l) == 0 && l.LowPart == luid->LowPart && l.HighPart == luid->HighPart)
                    g_busy_gpu = gpus[i];
            }
        }
        logf("osd: GPU busy %s", g_busy_gpu ? "from NVAPI" : "not shown (no NVIDIA GPU for this adapter)");
    }
    if (!g_busy_gpu) return -1;
    PstatesEx p = {};
    p.version = nv_version(sizeof p, 1);
    if (g_pstates(g_busy_gpu, &p) != 0 || !(p.domain[0].present & 1)) return -1;
    return p.domain[0].percentage > 100 ? 100 : static_cast<int>(p.domain[0].percentage);
}
int nvidia_driver_vsync() {
    InitOnceExecuteOnce(&g_driver_vsync_once, start_driver_vsync, nullptr, nullptr);
    return g_driver_vsync.load(std::memory_order_acquire);
}
}  // namespace tessera
