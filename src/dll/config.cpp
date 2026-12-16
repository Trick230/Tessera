// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace tessera {
namespace {
Config g_config;
Config g_start;  // as read at the start
wchar_t g_ini[MAX_PATH];

int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// osd_key: modifiers and a key joined by '+' ("shift+f12", "ctrl+alt+o",
// "insert"); "none" or nothing known leaves no key. Returns false on a typo.
bool parse_key(const wchar_t* text, int& key, int& mods) {
    key = 0;
    mods = 0;
    wchar_t buf[64];
    wcsncpy_s(buf, text, _TRUNCATE);
    wchar_t* ctx = nullptr;
    for (wchar_t* t = wcstok_s(buf, L"+ ", &ctx); t; t = wcstok_s(nullptr, L"+ ", &ctx)) {
        if (_wcsicmp(t, L"shift") == 0) mods |= 1;
        else if (_wcsicmp(t, L"ctrl") == 0 || _wcsicmp(t, L"control") == 0) mods |= 2;
        else if (_wcsicmp(t, L"alt") == 0) mods |= 4;
        else if (_wcsicmp(t, L"none") == 0) key = 0;
        else if ((t[0] == L'f' || t[0] == L'F') && t[1] >= L'1' && t[1] <= L'9') {
            const int n = _wtoi(t + 1);
            if (n < 1 || n > 24) return false;
            key = VK_F1 + n - 1;
        } else if (!t[1] && ((t[0] >= L'a' && t[0] <= L'z') || (t[0] >= L'A' && t[0] <= L'Z')))
            key = towupper(t[0]);
        else if (!t[1] && t[0] >= L'0' && t[0] <= L'9')
            key = t[0];
        else if (_wcsicmp(t, L"insert") == 0) key = VK_INSERT;
        else if (_wcsicmp(t, L"home") == 0) key = VK_HOME;
        else if (_wcsicmp(t, L"end") == 0) key = VK_END;
        else if (_wcsicmp(t, L"pageup") == 0) key = VK_PRIOR;
        else if (_wcsicmp(t, L"pagedown") == 0) key = VK_NEXT;
        else if (_wcsicmp(t, L"scrolllock") == 0) key = VK_SCROLL;
        else if (_wcsicmp(t, L"pause") == 0) key = VK_PAUSE;
        else return false;
    }
    return true;
}
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

// Every key of [tessera] into c (defaults for missing ones).
void read_ini(const wchar_t* ini, Config& c) {
    auto get = [&](const wchar_t* key, int def) {
        return static_cast<int>(GetPrivateProfileIntW(L"tessera", key, def, ini));
    };
    c.process = get(L"process", 1) != 0;
    c.priority = get(L"priority", 1) != 0;
    c.present_cpu_sets = get(L"present_cpu_sets", 1) != 0;
    c.core_partition = get(L"core_partition", 0) != 0;
    // M2 off by default: in FF7R (NVIDIA 621.14) it crashed the driver (AV in
    // nvwgf2umx, render thread hang, device removed) in 7 of 7 runs.
    c.residency = get(L"residency", 0) != 0;
    // fps_limit: a rate with up to three decimals (59.94), or "auto".
    wchar_t fps[32];
    GetPrivateProfileStringW(L"tessera", L"fps_limit", L"0", fps, 32, ini);
    if (_wcsicmp(fps, L"auto") == 0) {
        c.fps_auto = true;
    } else {
        const double v = wcstod(fps, nullptr);
        c.fps_limit_mhz = v >= 20.0 && v <= 1000.0 ? static_cast<int>(v * 1000.0 + 0.5) : 0;  // nonsense: off
    }
    c.limiter_mode = clamp_int(get(L"limiter_mode", 0), 0, 2);
    c.limiter_gpu = get(L"limiter_gpu", 1) != 0;
    c.frame_trace = get(L"frame_trace", 1) != 0;
    c.osd = get(L"osd", 0) != 0;
    c.osd_corner = clamp_int(get(L"osd_corner", 0), 0, 3);
    wchar_t key[64];
    GetPrivateProfileStringW(L"tessera", L"osd_key", L"shift+f12", key, 64, ini);
    if (!parse_key(key, c.osd_key, c.osd_mods)) {
        c.osd_key = 0x7B;  // a typo: the default
        c.osd_mods = 1;
    }
    c.limiter_reflex = get(L"limiter_reflex", 0) != 0;
    c.limiter_vblank = get(L"limiter_vblank", 1) != 0;
    c.rtss_osd = get(L"rtss_osd", 0) != 0;
    c.limiter_game_sleep = get(L"limiter_game_sleep", 0) != 0;
    c.console_clock = get(L"console_clock", 0) != 0;
    c.limiter_vblank_lead_us = clamp_int(get(L"limiter_vblank_lead_us", 2000), 300, 8000);
    c.vk_present_thread = get(L"vk_present_thread", 1) != 0;
    c.dxvk_query_flush = get(L"dxvk_query_flush", 1) != 0;
    // 8 ms only from the layer's own thread: a wait inside DXVK's present held its submits back.
    c.layer_margin_us = clamp_int(get(L"layer_margin_us", c.vk_present_thread ? 8000 : 4000), 1000, 12000);
    // Signed: GetPrivateProfileInt is not documented for negative values.
    wchar_t tear[16];
    GetPrivateProfileStringW(L"tessera", L"limiter_tearline_us", L"0", tear, 16, ini);
    c.limiter_tearline_us = clamp_int(static_cast<int>(wcstol(tear, nullptr, 10)), -8000, 8000);
    c.max_frame_latency = clamp_int(get(L"max_frame_latency", 0), 0, 16);
    c.d3d11_call_diagnostics = get(L"d3d11_call_diagnostics", 0) != 0;
    c.gpu_pass_profile = get(L"gpu_pass_profile", 0) != 0;
    c.taa_probe = get(L"taa_probe", 0) != 0;
    c.taa_find = get(L"taa_find", 0) != 0;
    c.taa_any = get(L"taa_any", 0) != 0;
    c.upscaler = clamp_int(get(L"upscaler", 0), 0, 4);  // 1 DLSS, 2 FSR 3.1, 3 XeSS, 4 FSR 4
    c.upscaler_scale = clamp_int(get(L"upscaler_scale", 100), 25, 100);
    c.upscaler_preset = clamp_int(get(L"upscaler_preset", 0), 0, 26);
    c.upscaler_sharpness = clamp_int(get(L"upscaler_sharpness", 0), 0, 100);
    c.upscaler_debug = clamp_int(get(L"upscaler_debug", 0), 0, 2);
    {
        wchar_t ps[256];
        GetPrivateProfileStringW(L"tessera", L"taa_ps", L"", ps, 256, ini);
        for (int i = 0; i < 255 && ps[i]; ++i) c.taa_ps[i] = ps[i] < 128 ? static_cast<char>(ps[i]) : ' ';
        GetPrivateProfileStringW(L"tessera", L"taa_probe_dump", L"", ps, 256, ini);
        for (int i = 0; i < 255 && ps[i]; ++i) c.taa_probe_dump[i] = ps[i] < 128 ? static_cast<char>(ps[i]) : ' ';
        GetPrivateProfileStringW(L"tessera", L"upscaler_tonemap_ps", L"", ps, 256, ini);
        for (int i = 0; i < 255 && ps[i]; ++i) c.upscaler_tonemap_ps[i] = ps[i] < 128 ? static_cast<char>(ps[i]) : ' ';
    }
    c.vram_budget_mb = clamp_int(get(L"vram_budget_mb", 0), 0, 1 << 20);
    if (c.vram_budget_mb && c.vram_budget_mb < 1024) c.vram_budget_mb = 0;  // below 1 GB: a typo, off
    c.flip_model = get(L"flip_model", 0) != 0;
    c.d3d11_prefer_11_1 = get(L"d3d11_prefer_11_1", 0) != 0;
    c.workset = get(L"workset", 1) != 0;
    c.mip_residency = get(L"mip_residency", 0) != 0;
    c.mip_ram_mb = clamp_int(get(L"mip_ram_mb", 0), 0, 1 << 20);
    c.mip_force_evict = get(L"mip_force_evict", 0) != 0;
    c.texture_dedup = get(L"texture_dedup", 0) != 0;
    c.stream_io = clamp_int(get(L"stream_io", 0), 0, 2);
    c.stream_io_diagnostics = get(L"stream_io_diagnostics", 0) != 0;
    c.mip_prediction = get(L"mip_prediction", 0) != 0;
    c.mip_feedback = get(L"mip_feedback", 0) != 0;
    c.mip_feedback_diagnostics = get(L"mip_feedback_diagnostics", 0) != 0;
    c.texture_quality = clamp_int(get(L"texture_quality", 0), 0, 2);
    c.mip_streaming = get(L"mip_streaming", 0) != 0;
    c.rt_recycle = get(L"rt_recycle", 0) != 0;
    c.ue_cvars = get(L"ue_cvars", 1) != 0;
}

BOOL CALLBACK load_once(PINIT_ONCE, void*, void**) {
    wchar_t ini[MAX_PATH];
    const DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), ini, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return TRUE;
    wchar_t* s = wcsrchr(ini, L'\\');
    if (!s || static_cast<size_t>(s - ini) + 13 >= MAX_PATH) return TRUE;
    wcscpy_s(s + 1, MAX_PATH - (s + 1 - ini), L"tessera.ini");
    Config c;
    read_ini(ini, c);
    g_config = c;
    g_start = c;
    wcscpy_s(g_ini, ini);
    return TRUE;
}

// ---- Live settings: the app rewrites tessera.ini (write and rename) while the game runs ----
std::atomic<uint32_t> g_generation{0};
std::atomic<void (*)()> g_on_reload{nullptr};
FILETIME g_ini_time = {};

bool ini_time(FILETIME& t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(g_ini, GetFileExInfoStandard, &a)) return false;
    t = a.ftLastWriteTime;
    return true;
}

// One field: stored whole (aligned int or bool), so a reader on another thread sees the old value or the
// new one; the hooks read them with plain loads, as before.
template <class T>
bool put(T& field, T value) {
    if (field == value) return false;
    std::atomic_ref<T>(field).store(value, std::memory_order_relaxed);
    return true;
}

// The settings the layer can take while the game runs (each consumer reads them per frame, or rebuilds
// at a Present when config_generation() changes); the others apply at the next start.
void reload() {
    FILETIME t;
    if (!ini_time(t) || CompareFileTime(&t, &g_ini_time) == 0) return;
    g_ini_time = t;
    Config n;
    read_ini(g_ini, n);
    Config& c = g_config;
    char changed[512] = "";
    size_t at = 0;
    auto note = [&](bool did, const char* name) {
        if (did && at + strlen(name) + 2 < sizeof changed) at += static_cast<size_t>(sprintf_s(changed + at, sizeof changed - at, " %s", name));
        return did;
    };
    bool any = false;
#define TESSERA_LIVE(f) any |= note(put(c.f, n.f), #f)
    TESSERA_LIVE(fps_limit_mhz);
    TESSERA_LIVE(fps_auto);
    TESSERA_LIVE(limiter_mode);
    TESSERA_LIVE(limiter_gpu);
    TESSERA_LIVE(limiter_vblank);
    TESSERA_LIVE(limiter_vblank_lead_us);
    TESSERA_LIVE(limiter_tearline_us);
    TESSERA_LIVE(limiter_game_sleep);
    TESSERA_LIVE(rtss_osd);
    TESSERA_LIVE(osd);
    TESSERA_LIVE(osd_key);
    TESSERA_LIVE(osd_mods);
    TESSERA_LIVE(osd_corner);
    TESSERA_LIVE(upscaler);
    TESSERA_LIVE(upscaler_preset);
    TESSERA_LIVE(upscaler_sharpness);
    TESSERA_LIVE(upscaler_debug);
#undef TESSERA_LIVE
    // Read only at the start: logged, so a player sees why a change waits for the next one.
    char later[512] = "";
    size_t lat = 0;
    auto wait = [&](bool differs, const char* name) {
        if (differs && lat + strlen(name) + 2 < sizeof later) lat += static_cast<size_t>(sprintf_s(later + lat, sizeof later - lat, " %s", name));
    };
#define TESSERA_START(f) wait(c.f != n.f, #f)
    TESSERA_START(process);
    TESSERA_START(priority);
    TESSERA_START(present_cpu_sets);
    TESSERA_START(core_partition);
    TESSERA_START(console_clock);
    TESSERA_START(limiter_reflex);
    TESSERA_START(max_frame_latency);
    TESSERA_START(upscaler_scale);
    TESSERA_START(vram_budget_mb);
    TESSERA_START(flip_model);
    TESSERA_START(residency);
    TESSERA_START(rt_recycle);
    TESSERA_START(mip_residency);
    TESSERA_START(texture_dedup);
    TESSERA_START(stream_io);
#undef TESSERA_START
    g_generation.fetch_add(1, std::memory_order_release);
    logf("config: tessera.ini changed; now:%s%s%s", any ? changed : " (no live setting)", lat ? "; at the next start:" : "",
         lat ? later : "");
    // Unreal variables (cvar.* lines): re-read by uecvars here, on this thread.
    if (void (*fn)() = g_on_reload.load(std::memory_order_acquire)) fn();
}

DWORD WINAPI watch_main(void*) {
    wchar_t dir[MAX_PATH];
    wcscpy_s(dir, g_ini);
    if (wchar_t* s = wcsrchr(dir, L'\\')) *s = 0;
    // The app writes a new file and renames it over the old one: a name change in the folder.
    HANDLE h = FindFirstChangeNotificationW(dir, FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (h == INVALID_HANDLE_VALUE) {
        logf("config: tessera.ini not watched (%lu); changes apply at the next start", GetLastError());
        return 0;
    }
    for (;;) {
        if (WaitForSingleObject(h, INFINITE) != WAIT_OBJECT_0) break;
        Sleep(150);  // the writer's rename and any other file of the folder settle
        reload();
        if (!FindNextChangeNotification(h)) break;
    }
    FindCloseChangeNotification(h);
    return 0;
}

INIT_ONCE g_watch_once = INIT_ONCE_STATIC_INIT;
BOOL CALLBACK start_watch(PINIT_ONCE, void*, void**) {
    if (!g_ini[0] || !ini_time(g_ini_time)) return TRUE;
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, watch_main, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) {
        SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(t);
    }
    return TRUE;
}
}  // namespace

// Hooks read the settings concurrently: written once here, then only the live
// fields again, whole, by the watcher (reload).
void config_load() { InitOnceExecuteOnce(&g_once, load_once, nullptr, nullptr); }
void config_watch() { InitOnceExecuteOnce(&g_watch_once, start_watch, nullptr, nullptr); }
unsigned config_generation() { return g_generation.load(std::memory_order_acquire); }
void config_on_reload(void (*fn)()) { g_on_reload.store(fn, std::memory_order_release); }

void config_log() {
    const Config& c = g_config;
    logf("config: process %d priority %d residency %d fps_limit %d.%03d%s limiter_mode %d limiter_gpu %d limiter_reflex %d limiter_vblank %d (lead %d us, tear line %d us) rtss_osd %d limiter_game_sleep %d console_clock %d max_frame_latency %d frame_trace %d osd %d (key 0x%x mods %d corner %d) "
         "vram_budget_mb %d "
         "flip_model %d workset %d mip_residency %d mip_ram_mb %d mip_force_evict %d rt_recycle %d ue_cvars %d "
         "present_cpu_sets %d core_partition %d texture_dedup %d stream_io %d mip_prediction %d mip_streaming %d mip_feedback %d texture_quality %d layer_margin_us %d vk_present_thread %d dxvk_query_flush %d",
         c.process, c.priority, c.residency, c.fps_limit_mhz / 1000, c.fps_limit_mhz % 1000, c.fps_auto ? " (auto)" : "", c.limiter_mode, c.limiter_gpu, c.limiter_reflex, c.limiter_vblank, c.limiter_vblank_lead_us, c.limiter_tearline_us, c.rtss_osd, c.limiter_game_sleep, c.console_clock, c.max_frame_latency, c.frame_trace, c.osd, c.osd_key, c.osd_mods, c.osd_corner, c.vram_budget_mb,
         c.flip_model, c.workset, c.mip_residency, c.mip_ram_mb, c.mip_force_evict, c.rt_recycle, c.ue_cvars,
         c.present_cpu_sets, c.core_partition, c.texture_dedup, c.stream_io, c.mip_prediction, c.mip_streaming, c.mip_feedback, c.texture_quality, c.layer_margin_us, c.vk_present_thread ? 1 : 0, c.dxvk_query_flush ? 1 : 0);
}

const Config& config() { return g_config; }
const Config& config_at_start() { return g_start; }
const wchar_t* config_ini_path() { return g_ini; }
}  // namespace tessera
