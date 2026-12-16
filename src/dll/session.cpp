// SPDX-License-Identifier: GPL-3.0-or-later
// Session log: producers (hooks) push fixed records into a lock-free ring; a
// writer thread drains it to disk every 250 ms. Also owns the safe-mode
// crash counter: incremented at start, cleared on a clean process exit.
#include "session.h"

#include <windows.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>

#include "clock.h"
#include "limiter.h"
#include "config.h"
#include "cores.h"
#include "overlay.h"
#include "dedup.h"
#include "log.h"
#include "memory.h"
#include "mip_feedback.h"
#include "nvapi.h"
#include "pacing.h"
#include "prediction.h"
#include "process.h"
#include "shaders.h"
#include "residency.h"
#include "stream_io.h"
#include "texture_quality.h"
#include "workset.h"
#include "host.h"

namespace tessera {
namespace {
constexpr uint64_t kRing = 1u << 16;  // 64k records, 3 MB
constexpr int kSafeModeCrashes = 2;

struct Slot {
    std::atomic<uint64_t> seq;  // index + 1 once written, 0 while writing
    TesseraRecord rec;
};

Slot* g_ring = nullptr;
std::atomic<uint64_t> g_head{0};
std::atomic<int64_t> g_last_present{0};
std::atomic<uint64_t> g_frame_index{0};
std::atomic<int64_t> g_frame_start{0};  // QPC, 0 = taken or unknown
uint64_t g_tail = 0;  // writer only
uint64_t g_dropped = 0;
uint64_t g_written = 0;
int g_stuck = 0;  // consecutive flushes blocked on the same slot
std::atomic<uint64_t> g_claim_failed{0};
uint64_t g_init_qpc = 0;
TesseraRecord g_out[2048];

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_stop = nullptr;
LARGE_INTEGER g_freq;
bool g_enabled = false;
bool g_started = false;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

wchar_t g_exe_path[MAX_PATH];
const wchar_t* g_exe_name = L"unknown.exe";
wchar_t g_dir[MAX_PATH];
wchar_t g_safe_path[MAX_PATH];

// Host and satellite (host.h).
const HostApi* g_host = nullptr;          // satellite: the host's API
std::atomic<bool> g_handed_off{false};  // host: the satellite paces
bool g_vk_layer_env = false;            // host: the Vulkan layer was enabled for this process (logged at init)
bool g_reshade = false;                 // host: ReShade loaded beside DXVK (logged at init)
// ReShade, moved off dxgi.dll by the app (DXVK owns that name), under ReShade's own name.
#ifdef _WIN64
constexpr wchar_t kReShadeDll[] = L"ReShade64.dll";
#else
constexpr wchar_t kReShadeDll[] = L"ReShade32.dll";
#endif

// Host, handed off (diagnostics): the game thread's present cadence, which
// the satellite no longer paces directly. Logged every 10 s.
std::atomic<uint32_t> g_gc_n{0}, g_gc_off{0}, g_gc_max_us{0};
std::atomic<uint64_t> g_gc_dev_us{0};  // sum of |interval - cap interval|

void game_cadence(int64_t prev, int64_t now) {
    if (!prev || prev > now) return;
    const int64_t us = (now - prev) * 1000000 / g_freq.QuadPart;
    if (us > 1000000) return;  // a pause, not a frame
    const int mhz = config().fps_limit_mhz;
    const int64_t want = mhz > 0 ? 1000000000LL / mhz : 0;
    const int64_t dev = want ? (us > want ? us - want : want - us) : 0;
    g_gc_n.fetch_add(1, std::memory_order_relaxed);
    if (dev > 1500) g_gc_off.fetch_add(1, std::memory_order_relaxed);
    g_gc_dev_us.fetch_add(static_cast<uint64_t>(dev), std::memory_order_relaxed);
    uint32_t m = g_gc_max_us.load(std::memory_order_relaxed);
    while (static_cast<uint32_t>(us) > m &&
           !g_gc_max_us.compare_exchange_weak(m, static_cast<uint32_t>(us), std::memory_order_relaxed)) {
    }
}

void game_cadence_log() {
    const uint32_t n = g_gc_n.exchange(0, std::memory_order_relaxed);
    const uint32_t off = g_gc_off.exchange(0, std::memory_order_relaxed);
    const uint32_t max_us = g_gc_max_us.exchange(0, std::memory_order_relaxed);
    const uint64_t dev = g_gc_dev_us.exchange(0, std::memory_order_relaxed);
    if (!n) return;
    logf("game thread presents (handed off) last 10 s: %u, off the cap by >1.5 ms %.1f%%, mean deviation %.2f ms, "
         "longest %.1f ms", n, 100.0 * off / n, dev / 1000.0 / n, max_us / 1000.0);
}

// The Tessera layer DXVK sits behind: d3d11.dll, else dxgi.dll (export lookup only).
using PFN_TesseraHost = const HostApi*(*)();
PFN_TesseraHost host_entry() {
    for (const wchar_t* name : {L"d3d11.dll", L"dxgi.dll"}) {
        const HMODULE m = GetModuleHandleW(name);
        if (!m) continue;
        if (const auto fn = reinterpret_cast<PFN_TesseraHost>(GetProcAddress(m, "TesseraHost"))) return fn;
    }
    return nullptr;
}

[[maybe_unused]] const HostApi* find_host() {
    const PFN_TesseraHost fn = host_entry();
    const HostApi* h = fn ? fn() : nullptr;
    return h && h->size == sizeof(HostApi) && h->version == kHostApiVersion ? h : nullptr;
}

void make_dir(const wchar_t* fmt, const wchar_t* a = L"") {
    wchar_t p[MAX_PATH];
    swprintf_s(p, fmt, g_dir, a);
    CreateDirectoryW(p, nullptr);
}

bool resolve_data_dir() {
    DWORD n = GetEnvironmentVariableW(L"TESSERA_DATA_DIR", g_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        wchar_t base[MAX_PATH];
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        swprintf_s(g_dir, L"%s\\Tessera", base);
    }
    CreateDirectoryW(g_dir, nullptr);
    make_dir(L"%s\\logs");
    make_dir(L"%s\\sessions");
    make_dir(L"%s\\safemode");
    return GetFileAttributesW(g_dir) != INVALID_FILE_ATTRIBUTES;
}

// FNV-1a 64 over the exe path as UTF-16 code units, with a leading "\\?\"
// dropped, '/' read as '\' and ASCII A-Z lowercased. Keys the safe-mode
// counter so games sharing an exe name stay apart. Must match
// safe_mode_key() in crates/core/src/session.rs.
uint64_t path_key(const wchar_t* p) {
    if (wcsncmp(p, L"\\\\?\\", 4) == 0) p += 4;
    uint64_t h = 14695981039346656037ull;
    for (; *p; ++p) {
        wchar_t c = *p == L'/' ? L'\\' : *p;
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
        h = (h ^ static_cast<uint16_t>(c)) * 1099511628211ull;
    }
    return h;
}

int read_counter(const wchar_t* path = g_safe_path) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 0;
    char buf[16] = {};
    DWORD r = 0;
    ReadFile(f, buf, sizeof buf - 1, &r, nullptr);
    CloseHandle(f);
    return atoi(buf);
}

void write_counter(int v) {
    HANDLE f = CreateFileW(g_safe_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[16];
    int n = _snprintf_s(buf, sizeof buf, _TRUNCATE, "%d", v);
    DWORD w;
    WriteFile(f, buf, static_cast<DWORD>(n), &w, nullptr);
    CloseHandle(f);
}

void write_out(int n) {
    if (n <= 0) return;
    DWORD w;
    WriteFile(g_file, g_out, static_cast<DWORD>(n * sizeof(TesseraRecord)), &w, nullptr);
    g_written += static_cast<uint64_t>(n);
}

// Single consumer: the writer thread, or DllMain at exit once it is gone.
void flush(bool final) {
    const uint64_t head = g_head.load(std::memory_order_acquire);
    uint64_t t = g_tail;
    if (head - t > kRing) {
        g_dropped += head - kRing - t;
        t = head - kRing;
    }
    int n = 0;
    while (t < head) {
        Slot& s = g_ring[t & (kRing - 1)];
        const uint64_t s1 = s.seq.load(std::memory_order_acquire);
        if (s1 != t + 1) {
            // Lapped, or never completed: a producer that dropped its record
            // (claim failed) or was killed. Skip after ~1 s, or at exit.
            if (s1 > t + 1 || final || ++g_stuck > 4) {
                g_stuck = 0;
                ++g_dropped;
                ++t;
                continue;
            }
            break;  // still being written
        }
        g_stuck = 0;
        g_out[n] = s.rec;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s.seq.load(std::memory_order_relaxed) != s1) {
            ++g_dropped;
            ++t;
            continue;
        }
        ++t;
        if (++n == static_cast<int>(_countof(g_out))) {
            write_out(n);
            n = 0;
            g_tail = t;  // committed only once on disk
        }
    }
    write_out(n);
    g_tail = t;
}

// Clears the crash counter once the game has presented frames for 60 s: only
// crashes early in a session count, and games that exit with
// TerminateProcess (no DLL detach) do not trip safe mode.
DWORD WINAPI writer_main(void*) {
    bool stable = false;
    unsigned tick = 0;
    while (WaitForSingleObject(g_stop, 250) == WAIT_TIMEOUT) {
        flush(false);
        ++tick;
        if (tick % 40 == 1) game_cadence_log();  // every 10 s, once handed off
        if ((tick & 3) == 1) {  // every 1 s, first after 250 ms
            memory_background_tick();
            workset_background_tick();
            residency_background_tick();
            if (config().core_partition) core_partition_tick();
            else if (config().present_cpu_sets) present_cpu_sets_tick();
            if (config().texture_dedup) dedup_background_tick();
        }
        shaders_background_tick();
        nvapi_background_tick();
        if (config().stream_io == 1) stream_background_tick();
        if (config().texture_quality == 1) quality_background_tick();
        if (config().mip_prediction && config().mip_residency) prediction_background_tick();
        if (config().mip_streaming && config().mip_residency) residency_streaming_tick();
        if (!stable) {
            const int64_t last = g_last_present.load(std::memory_order_relaxed);
            if (last && static_cast<uint64_t>(last) - g_init_qpc > 60 * static_cast<uint64_t>(g_freq.QuadPart)) {
                write_counter(0);
                logf("session stable, crash counter cleared");
                clock_report();
                stable = true;
            }
        }
    }
    flush(false);
    return 0;
}

bool open_session_file() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%s\\sessions\\%s_%04u%02u%02u-%02u%02u%02u_%lu.tsess", g_dir, g_exe_name, t.wYear, t.wMonth,
               t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
    g_file = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) return false;

    TesseraSessionHeader h = {};
    memcpy(h.magic, TESSERA_SESSION_MAGIC, sizeof h.magic);
    h.version = TESSERA_SESSION_VERSION;
    h.header_size = sizeof h;
    h.record_size = sizeof(TesseraRecord);
    h.pid = GetCurrentProcessId();
    h.qpc_frequency = static_cast<uint64_t>(g_freq.QuadPart);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    h.start_qpc = static_cast<uint64_t>(now.QuadPart);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    h.start_filetime = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    wcsncpy_s(reinterpret_cast<wchar_t*>(h.exe_path), _countof(h.exe_path), g_exe_path, _TRUNCATE);
    DWORD w;
    WriteFile(g_file, &h, sizeof h, &w, nullptr);
    logf("session file: %ls", p);
    return true;
}

BOOL CALLBACK init_once(PINIT_ONCE, void*, void**) {
    // Pinned: the writer thread must never outlive our code (a game may
    // FreeLibrary d3d11 after probing it).
    HMODULE self;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&init_once), &self);
    QueryPerformanceFrequency(&g_freq);
    GetModuleFileNameW(nullptr, g_exe_path, MAX_PATH);
    if (const wchar_t* s = wcsrchr(g_exe_path, L'\\')) g_exe_name = s + 1;
#ifdef TESSERA_PROXY_VULKAN
    // Satellite: the host owns the log, safe mode, process tweaks, streaming
    // and the session file; we only read the ini and send records over.
    // A host whose session is off (safe mode, setup failure) or of another
    // build: stay off too, never a second session on the same counter and log.
    if (host_entry()) {
        const HostApi* h = find_host();
        if (!h) return TRUE;
        g_host = h;
        log_sink(h->log);
        config_load();
        config_watch();
        logf("vulkan: satellite of the Tessera layer in this process");
        g_enabled = true;
        return TRUE;
    }
#endif
#ifdef TESSERA_VULKAN_LAYER
    // A child process of a host game inherits the layer's variables: no host here, and no session of
    // its own either (the layer stays off).
    if (session_vk_foreign_child()) return TRUE;
#endif
    if (!resolve_data_dir()) return TRUE;

    wchar_t p[MAX_PATH];
    swprintf_s(p, L"%s\\logs\\%s.log", g_dir, g_exe_name);
    log_open(p);
    logf("tessera layer, exe %ls", g_exe_path);

    // _snwprintf_s: swprintf_s would kill the game on an over-long path.
    if (_snwprintf_s(g_safe_path, _TRUNCATE, L"%s\\safemode\\%s-%016llx.count", g_dir, g_exe_name,
                     path_key(g_exe_path)) < 0) {
        logf("data path too long, layer disabled");
        return TRUE;
    }
    const int crashes = read_counter();
    if (crashes >= kSafeModeCrashes) {
        logf("safe mode: %d unclean exits in a row, layer disabled (delete %ls to re-enable)", crashes,
             g_safe_path);
        return TRUE;
    }
    write_counter(crashes + 1);
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        g_init_qpc = static_cast<uint64_t>(now.QuadPart);
    }
    g_started = true;
    config_load();
    config_log();
    config_watch();
    if (g_vk_layer_env) logf("vulkan: environment set for Tessera's Vulkan layer (tessera_vklayer.json); a satellite line follows if the loader took it");
    if (g_reshade) logf("reshade: %ls loaded at process start; it hooks D3D11/DXGI above Tessera, DXVK runs below", kReShadeDll);
    if (config().process) apply_process_tweaks();

    g_ring = static_cast<Slot*>(VirtualAlloc(nullptr, kRing * sizeof(Slot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_ring || !g_stop || !open_session_file()) {
        logf("session setup failed (%lu), layer disabled", GetLastError());
        return TRUE;
    }
    HANDLE th = CreateThread(nullptr, 64 * 1024, writer_main, nullptr, 0, nullptr);
    if (!th) {
        logf("writer thread failed (%lu), layer disabled", GetLastError());
        return TRUE;
    }
    SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(th);
    g_enabled = true;
    stream_start(g_exe_path);
    // P7: needs the limiter's cadence and its frame starts (modes 0 and 1).
    if (config().console_clock && (config().fps_limit_mhz || config().fps_auto) && config().limiter_mode != limiter::kFrameStart)
        clock_activate();
    return TRUE;
}
}  // namespace

bool session_safe_mode() {
    // Same paths as init_once, without creating anything: no data dir means
    // no counter, so not tripped.
    wchar_t dir[MAX_PATH], exe[MAX_PATH], path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TESSERA_DATA_DIR", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        wchar_t base[MAX_PATH];
        n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH || _snwprintf_s(dir, _TRUNCATE, L"%s\\Tessera", base) < 0) return false;
    }
    n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const wchar_t* name = wcsrchr(exe, L'\\');
    name = name ? name + 1 : exe;
    if (_snwprintf_s(path, _TRUNCATE, L"%s\\safemode\\%s-%016llx.count", dir, name, path_key(exe)) < 0) return false;
    return read_counter(path) >= kSafeModeCrashes;
}

bool session_handed_off() { return g_handed_off.load(std::memory_order_relaxed); }

bool session_take_frames() { return !g_host || g_host->hand_off(); }
bool session_has_host() { return g_host != nullptr; }

void session_layer_wait(int32_t margin_us) {
    if (g_host) g_host->layer_wait(margin_us);
}

bool session_host_loaded() { return host_entry() != nullptr; }

namespace {

// Appends `value` to the process's environment variable `name` (`;` lists), once.
bool env_append(const wchar_t* name, const wchar_t* value, bool front) {
    wchar_t cur[4096], next[4096];
    DWORD n = GetEnvironmentVariableW(name, cur, _countof(cur));
    if (n >= _countof(cur)) return false;
    if (n == 0) cur[0] = 0;
    const size_t len = wcslen(value);
    for (const wchar_t* p = cur; *p;) {  // already an entry of the list (a whole one)
        const wchar_t* end = wcschr(p, L';');
        const size_t n_entry = end ? static_cast<size_t>(end - p) : wcslen(p);
        if (n_entry == len && _wcsnicmp(p, value, len) == 0) return true;
        if (!end) break;
        p = end + 1;
    }
    const int w = !cur[0] ? _snwprintf_s(next, _TRUNCATE, L"%s", value)
                  : front ? _snwprintf_s(next, _TRUNCATE, L"%s;%s", value, cur)
                          : _snwprintf_s(next, _TRUNCATE, L"%s;%s", cur, value);
    return w >= 0 && SetEnvironmentVariableW(name, next);
}
}  // namespace

// Host (host.h): with tessera_vklayer.json next to this DLL (installed with
// DXVK), the Vulkan loader of this process loads Tessera's layer into every
// instance made from now on: DXVK's among them. Kernel32 only: DllMain (ReShade is loaded the way
// an import of the game would be, so its own DllMain runs under the loader lock as it always did).
void session_enable_vk_layer() {
    wchar_t dir[MAX_PATH], json[MAX_PATH];
    const DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return;
    *slash = 0;
    if (_snwprintf_s(json, _TRUNCATE, L"%s\\tessera_vklayer.json", dir) < 0) return;
    if (GetFileAttributesW(json) == INVALID_FILE_ATTRIBUTES) return;
    g_vk_layer_env = env_append(L"VK_ADD_LAYER_PATH", dir, true) &&
                     env_append(L"VK_INSTANCE_LAYERS", L"VK_LAYER_TESSERA_limiter", false);
    // Inherited by child processes: their layer sees another process id and stays off.
    if (g_vk_layer_env) {
        wchar_t pid[16];
        swprintf_s(pid, L"%lu", GetCurrentProcessId());
        SetEnvironmentVariableW(L"TESSERA_VK_HOST_PID", pid);
    }
    // ReShade moved off dxgi.dll by the app is loaded now, when the game's imports would have
    // loaded it as dxgi.dll: it hooks D3D11/DXGI above Tessera as before (its D3D11 add-ons keep
    // working) and DXVK translates its output with the game's. Not as a Vulkan layer: ReShade then
    // also hooks D3D11 and runs twice, once per API, with different settings.
    wchar_t reshade[MAX_PATH];
    if (_snwprintf_s(reshade, _TRUNCATE, L"%s\\%s", dir, kReShadeDll) >= 0 &&
        GetFileAttributesW(reshade) != INVALID_FILE_ATTRIBUTES)
        g_reshade = LoadLibraryW(reshade) != nullptr;
    // DXVK reads dxvk.conf and writes its logs in the working directory, which a
    // launcher may set elsewhere: its config from beside the game, no log files
    // in the game folder (uninstall leaves nothing). Variables already set stay.
    wchar_t conf[MAX_PATH];
    if (!GetEnvironmentVariableW(L"DXVK_CONFIG_FILE", nullptr, 0) &&
        _snwprintf_s(conf, _TRUNCATE, L"%s\\dxvk.conf", dir) >= 0 && GetFileAttributesW(conf) != INVALID_FILE_ATTRIBUTES)
        SetEnvironmentVariableW(L"DXVK_CONFIG_FILE", conf);
    if (!GetEnvironmentVariableW(L"DXVK_LOG_PATH", nullptr, 0)) SetEnvironmentVariableW(L"DXVK_LOG_PATH", L"none");
}

bool session_data_path(const wchar_t* sub, const wchar_t* ext, wchar_t* out) {
    if (!g_started) return false;
    make_dir(L"%s\\%s", sub);
    return _snwprintf_s(out, MAX_PATH, _TRUNCATE, L"%s\\%s\\%s-%016llx.%s", g_dir, sub, g_exe_name,
                        path_key(g_exe_path), ext) >= 0;
}

bool session_vk_foreign_child() {
#ifdef TESSERA_VULKAN_LAYER
    static std::atomic<int> s_state{0};  // 0 unknown, 1 foreign child, 2 not
    int s = s_state.load(std::memory_order_acquire);
    if (!s) {
        wchar_t pid[16];
        const DWORD n = GetEnvironmentVariableW(L"TESSERA_VK_HOST_PID", pid, ARRAYSIZE(pid));
        s = n && n < ARRAYSIZE(pid) && wcstoul(pid, nullptr, 10) != GetCurrentProcessId() ? 1 : 2;
        s_state.store(s, std::memory_order_release);
    }
    return s == 1;
#else
    return false;
#endif
}

bool session_init() {
    InitOnceExecuteOnce(&g_once, init_once, nullptr, nullptr);
    return g_enabled;
}

void session_push(TesseraRecord& r) {
    if (g_host) {
        g_host->push(&r);
        return;
    }
    const uint64_t i = g_head.fetch_add(1, std::memory_order_relaxed);
    Slot& s = g_ring[i & (kRing - 1)];
    // Claim the slot from its previous lap; if another producer still owns
    // it (we lapped a preempted writer), drop rather than tear its record.
    // Any older completed lap will do: a slot whose claim failed once stays usable.
    uint64_t expected = s.seq.load(std::memory_order_relaxed);
    const bool older = i < kRing ? expected == 0 : expected != 0 && expected < i + 1;
    if (!older || !s.seq.compare_exchange_strong(expected, 0, std::memory_order_relaxed)) {
        g_claim_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    s.rec = r;
    s.seq.store(i + 1, std::memory_order_release);
}

uint64_t session_frame(uint32_t wait_us, uint32_t start_wait_us, uint32_t frame_flags, bool traced) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int64_t prev = g_last_present.exchange(now.QuadPart, std::memory_order_relaxed);
    if (g_handed_off.load(std::memory_order_relaxed)) {  // host: the satellite records the frames
        game_cadence(prev, now.QuadPart);
        // Diagnostics: when DXVK got this frame, against when the layer gets its present.
        TesseraRecord h = {};
        h.qpc = static_cast<uint64_t>(now.QuadPart);
        h.kind = TESSERA_REC_HOST_PRESENT;
        h.a = wait_us;
        h.b = GetCurrentThreadId();
        session_push(h);
        workset_frame();
        residency_frame();
        return 0;
    }
    const int64_t start = traced ? g_frame_start.exchange(0, std::memory_order_relaxed) : 0;
    // Satellite: the host's sequence, so frames it recorded before the hand-off keep their indices.
    const uint64_t index =
        !traced ? 0 : g_host ? g_host->frame_index() : g_frame_index.fetch_add(1, std::memory_order_relaxed) + 1;
    TesseraRecord r = {};
    r.qpc = static_cast<uint64_t>(now.QuadPart);
    r.kind = TESSERA_REC_FRAME;
    r.b = wait_us;
    r.c = start_wait_us;
    r.flags = frame_flags;
    r.bytes = index;
    if (start && start <= now.QuadPart) {
        const uint64_t us = static_cast<uint64_t>(now.QuadPart - start) * 1000000u / static_cast<uint64_t>(g_freq.QuadPart);
        r.d = us > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
    }
    // prev > now: two threads presenting (secondary swapchain); report 0.
    if (prev && prev <= now.QuadPart) {
        const uint64_t us = static_cast<uint64_t>(now.QuadPart - prev) * 1000000u / static_cast<uint64_t>(g_freq.QuadPart);
        r.a = us > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
    }
    session_push(r);
    workset_frame();
    residency_frame();
    return index;
}

void session_frame_start() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_frame_start.store(now.QuadPart, std::memory_order_relaxed);
}

void session_display(int refresh_mhz) {
    overlay::set_refresh(refresh_mhz);
    if (!g_enabled) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    TesseraRecord r = {};
    r.qpc = static_cast<uint64_t>(now.QuadPart);
    r.kind = TESSERA_REC_DISPLAY;
    r.a = refresh_mhz > 0 ? static_cast<uint32_t>(refresh_mhz) : 0;
    session_push(r);
}

// ---- D5 frame tracing: when the GPU finished each frame. The presenting
// thread signals a fence of its own and registers a slot's event with it
// (trace_gpu_begin/commit); one waiter thread takes the slots in order and
// timestamps each event as it fires. It never touches a D3D object, so a
// device or swap chain going away only leaves an event that never fires:
// dropped after a second, and that event is replaced (a late signal must not
// reach the slot's next frame).
namespace {
constexpr int kTraceSlots = 8;  // frames the GPU may be behind; more are not traced
struct TraceSlot {
    HANDLE ev = nullptr;          // manual reset; replaced by the waiter only while the slot is free
    uint64_t index = 0;
    int64_t begin = 0;            // QPC when the fence was signalled: the GPU finished after it
    std::atomic<int> state{0};    // 0 free, 2 armed (owned by the waiter)
};
TraceSlot g_trace[kTraceSlots];
uint64_t g_trace_put = 0;  // under g_trace_lock
SRWLOCK g_trace_lock = SRWLOCK_INIT;
HANDLE g_trace_wake = nullptr;
INIT_ONCE g_trace_once = INIT_ONCE_STATIC_INIT;
bool g_trace_on = false;

DWORD WINAPI trace_main(void*) {
    const int64_t near_ticks = g_freq.QuadPart / 5000;  // 200 us
    uint64_t get = 0;
    int64_t last_wake = 0;
    bool last_exact = false;
    for (;;) {
        TraceSlot& s = g_trace[get % kTraceSlots];
        if (s.state.load(std::memory_order_acquire) != 2) {
            WaitForSingleObject(g_trace_wake, 1000);
            continue;
        }
        // Not fired yet: the wait ends as the GPU finishes. Already fired:
        // it finished after the signal and after the frame before (in queue
        // order); exact when either bound is within 200 us of now.
        bool exact = WaitForSingleObject(s.ev, 0) != WAIT_OBJECT_0;
        const DWORD w = exact ? WaitForSingleObject(s.ev, 1000) : WAIT_OBJECT_0;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (w == WAIT_OBJECT_0) {
            if (!exact)
                exact = now.QuadPart - s.begin <= near_ticks ||
                        (last_exact && last_wake && now.QuadPart - last_wake <= near_ticks);
            last_exact = exact;
            TesseraRecord r = {};
            r.qpc = static_cast<uint64_t>(now.QuadPart);
            r.kind = TESSERA_REC_FRAME_GPU;
            r.a = exact ? 1u : 0u;
            r.bytes = s.index;
            session_push(r);
            if (config().osd) overlay::gpu_done(s.index, now.QuadPart, exact);
            last_wake = now.QuadPart;
        } else {
            HANDLE fresh = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (fresh) {
                CloseHandle(s.ev);
                s.ev = fresh;
            }  // else keep it: a stale signal costs one wrong sample, not a crash
            last_wake = 0;
            last_exact = false;
        }
        s.state.store(0, std::memory_order_release);
        ++get;
    }
}

BOOL CALLBACK trace_start(PINIT_ONCE, void*, void**) {
    if (!g_enabled || !config().frame_trace) return TRUE;
    g_trace_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_trace_wake) return TRUE;
    for (TraceSlot& t : g_trace)
        if (!(t.ev = CreateEventW(nullptr, TRUE, FALSE, nullptr))) return TRUE;
    HANDLE th = CreateThread(nullptr, 64 * 1024, trace_main, nullptr, 0, nullptr);
    if (!th) return TRUE;
    // Timestamps are taken as the thread wakes: it must not queue behind the game's threads.
    SetThreadPriority(th, THREAD_PRIORITY_HIGHEST);
    CloseHandle(th);
    g_trace_on = true;
    logf("frame trace: on");
    return TRUE;
}
}  // namespace

void* trace_gpu_begin(uint64_t index) {
    if (!index || !config().frame_trace) return nullptr;
    InitOnceExecuteOnce(&g_trace_once, trace_start, nullptr, nullptr);
    if (!g_trace_on || !TryAcquireSRWLockExclusive(&g_trace_lock)) return nullptr;
    TraceSlot& s = g_trace[g_trace_put % kTraceSlots];
    if (s.state.load(std::memory_order_acquire) != 0) {
        ReleaseSRWLockExclusive(&g_trace_lock);
        return nullptr;
    }
    ResetEvent(s.ev);
    s.index = index;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    s.begin = now.QuadPart;
    return s.ev;  // the lock is held until commit or cancel
}

void trace_gpu_commit() {
    g_trace[g_trace_put % kTraceSlots].state.store(2, std::memory_order_release);
    ++g_trace_put;
    ReleaseSRWLockExclusive(&g_trace_lock);
    SetEvent(g_trace_wake);
}

void trace_gpu_cancel() { ReleaseSRWLockExclusive(&g_trace_lock); }

void session_shutdown() {
    if (!g_started) return;
    if (g_enabled) {
        // Process exit: other threads are already gone, so we are the only consumer.
        log_exiting();
        flush(true);
        shaders_shutdown();
        if (config().stream_io == 1) stream_log_summary();
        if (config().texture_dedup) dedup_log_summary();
        if (config().mip_feedback) feedback_log_summary();
        g_dropped += g_claim_failed.load(std::memory_order_relaxed);
        TesseraRecord end = {};
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        end.qpc = static_cast<uint64_t>(now.QuadPart);
        end.kind = TESSERA_REC_END;
        end.a = static_cast<uint32_t>(g_dropped);
        end.bytes = g_written;
        DWORD w;
        WriteFile(g_file, &end, sizeof end, &w, nullptr);
        CloseHandle(g_file);
        logf("clean exit: %llu records, %llu dropped", g_written, g_dropped);
    }
    write_counter(0);
}
}  // namespace tessera

#ifndef TESSERA_PROXY_VULKAN
namespace {
void host_push(TesseraRecord* r) { tessera::session_push(*r); }
// Only under DXVK: a Vulkan present elsewhere (an overlay, a second renderer)
// must not take the limiter from the game's D3D11 swap chain.
bool host_hand_off() {
    static std::atomic<int> answer{0};  // 0 not asked, 1 agreed, 2 refused
    int a = answer.load(std::memory_order_acquire);
    if (!a) {
        int expected = 0;
        a = tessera::next_is_dxvk() ? 1 : 2;
        if (answer.compare_exchange_strong(expected, a, std::memory_order_acq_rel)) {
            if (a == 1) {
                tessera::g_handed_off.store(true, std::memory_order_relaxed);
                tessera::logf("vulkan layer snaps DXVK's presents to the display and owns the OSD and frame records; "
                              "the D3D11 limiter paces the game thread, %d us before the layer's point", tessera::config().layer_margin_us);
            } else {
                tessera::logf("vulkan layer in this process, but the next layer is not DXVK: the D3D11 limiter stays");
            }
        } else {
            a = expected;
        }
    }
    return a == 1;
}
uint64_t host_frame_index() { return tessera::g_frame_index.fetch_add(1, std::memory_order_relaxed) + 1; }
// Host, handed off: the Vulkan layer reports how long before its due point
// on the refresh grid each present came. The game thread's cadence (12.5 ms at 80) and
// the display's (n refreshes) differ slightly, so the phase drifts until frames
// reach the layer just before their point, too late for the GPU to finish
// before the blank. The grid moves a sixteenth of the error a frame (at most
// 0.2 ms) towards layer_margin_us of margin (tessera.ini, 8 ms by default, 4 ms without the layer's present thread).
constexpr int kPhaseStepUs = 200;
void host_layer_wait(int32_t margin_us) {
    // At most 2/3 of the frame: a frame cannot reach the layer more than a
    // frame early (above 120 FPS 8 ms would be out of reach and the grid
    // would drift for good).
    const int64_t interval = tessera::limiter::interval_us();
    int target = tessera::config().layer_margin_us;
    if (interval > 0) target = static_cast<int>(std::min<int64_t>(target, interval * 2 / 3));
    const int err = margin_us - target;
    const int step = std::clamp(err / 16, -kPhaseStepUs, kPhaseStepUs);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    tessera::limiter::shift_grid(static_cast<int64_t>(step) * f.QuadPart / 1000000);
}
const tessera::HostApi g_host_api = {sizeof(tessera::HostApi), tessera::kHostApiVersion, host_push, tessera::log_raw,
                                     host_hand_off, host_frame_index, host_layer_wait};
}  // namespace

extern "C" const tessera::HostApi* TesseraHost() { return tessera::session_init() ? &g_host_api : nullptr; }
#endif
