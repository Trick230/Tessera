// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace tessera {
// Per-game settings from [tessera] in tessera.ini next to the layer. Every
// optimization has its own switch so a misbehaving one can be turned off alone.
struct Config {
    bool process = true;        // P5: EcoQoS off, 1 ms timer resolution
    bool priority = true;       // P5: above-normal priority when the game runs at normal
    bool present_cpu_sets = true;   // P4: select performance cores for the presenting thread (hybrid CPUs only)
    bool core_partition = false;    // P8: critical threads each get a physical performance core to themselves (replaces P4)
    bool residency = false;    // M2: eviction priority of render targets and buffers
    int fps_limit_mhz = 0;      // P1: frame limiter in millihertz (59.94 fps = 59940), 0 = off
    bool fps_auto = false;      // P1: fps_limit=auto, a VRR cap below the monitor's refresh rate
    int limiter_mode = 0;     // P1: 0 wait before Present, 1 low latency, 2 wait at frame start
    bool limiter_vblank = true;   // P1 modes 0/1, cap = refresh rate: lock presents to the display's vertical blanks
    int limiter_vblank_lead_us = 2000;  // starting lead of a present before its blank (adapted at run time)
    int layer_margin_us = 8000;  // under DXVK: how long before its refresh the game's present reaches the Vulkan layer (4000 without vk_present_thread)
    bool vk_present_thread = true;  // under DXVK: the Vulkan layer presents from its own thread, DXVK's never waits
    bool dxvk_query_flush = true;  // under DXVK: GetData that finds a query not done flushes once, as D3D11 defines (DXVK defers it)
    int limiter_tearline_us = 0;  // scan line sync (limiter_vblank, no V-Sync): present this long after the blank starts
    bool limiter_game_sleep = false;  // P1 mode 1: hold the game thread's frame start (Reflex, Anti-Lag 2, XeLL)
    bool console_clock = false;  // P7: the game's clock advances by the present cadence from frame start to frame start
    bool rtss_osd = false;      // D4: limiter numbers in RTSS's on-screen display (when RTSS runs)
    bool osd = false;           // D6: the layer's own on-screen display (frame rate, frame time graph)
    int osd_key = 0x7B;         // virtual key that shows and hides it (F12), 0 = none
    int osd_mods = 1;           // with: 1 Shift, 2 Ctrl, 4 Alt
    int osd_corner = 0;         // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    bool frame_trace = true;    // D5: per frame start, present, GPU done and refresh rate in the session
    bool limiter_gpu = true;    // P1 mode 1: hold frame starts on GPU completion when the GPU is the limit
    bool limiter_reflex = false;  // P1: NVIDIA Reflex low latency mode + boost for D3D11/D3D12/Vulkan games without it
    int max_frame_latency = 0;  // P3: DXGI maximum frame latency, 0 = leave the game's
    bool d3d11_call_diagnostics = false;
    bool gpu_pass_profile = false;  // D7: GPU time per pass, slow frames logged with the passes that grew (diagnostics)
    bool taa_probe = false;     // Q2 step 1: log the TAA draw and the passes after it (diagnostics)
    bool taa_find = false;      // Q5 step 1: find any engine's TAA pass by its history loop and log it (diagnostics)
    bool taa_any = false;       // Q5 step 4: with upscaler, the upscaler at native size in place of the pass taa_find finds
    char taa_ps[256] = {};      // Q2: the engine's TAA pixel shader hashes (hex, comma separated)
    int upscaler = 0;           // Q2/Q3: in place of the TAA pass, 1 = DLSS, 2 = FSR 3.1, 3 = XeSS, 4 = FSR 4
    int upscaler_scale = 100;   // Q2: render scale in percent (app: r.ScreenPercentage); below 100, a negative texture LOD bias
    int upscaler_preset = 0;    // Q2: DLSS model preset (1 = A ... 26 = Z), 0 = the runtime's choice
    int upscaler_sharpness = 0; // Q2/Q3: sharpening after any upscaler (RCAS), 0 = off, 100 = strongest
    int upscaler_debug = 0;     // Q2 diagnostics: 1 = no render-size residual on the full-size image, 2 = and no bloom
    char taa_probe_dump[256] = {};  // Q2 probe: passes after the TAA logged in full (hex, comma separated)
    char upscaler_tonemap_ps[256] = {};  // Q2: the tone mapping pass repeated at output size when upscaling (hex)
    int vram_budget_mb = 0;     // M1: highest VRAM budget reported to the game, 0 = the real one
    bool flip_model = false;    // P2: windowed blit swapchains become flip model (+ tearing)
    bool d3d11_prefer_11_1 = false;  // experiment: try feature level 11_1 before the game's 11_0 request
    bool workset = true;        // M11: texture working-set meter (bind hooks)
    bool mip_residency = false; // M3-M5: cold top mips of sampled textures move to system memory
    int mip_ram_mb = 0;         // M10: system memory for those mips, 0 = min(4 GB, RAM / 16);
                                // lower while less than RAM / 8 (at least 1 GB) is free
    bool mip_force_evict = false;  // tests: evict every texture not bound in the current frame
    bool texture_dedup = false;  // M8: share identical immutable shader textures
    int stream_io = 0;           // I1-I3: 1 learn reads, 2 prefetch a saved trace
    bool stream_io_diagnostics = false;  // Record demand and accepted prefetch ranges.
    bool mip_prediction = false;  // M7: predict texture use
    bool mip_feedback = false;    // M6: sample prepared pixel shaders at runtime
    bool mip_feedback_diagnostics = false;  // Record the pixel shaders skipped by feedback sampling.
    int texture_quality = 0;      // M9: 1 = capture textures, 2 = use prepared replacements
    bool mip_streaming = false;   // I4-I5: spare tile pool and split background uploads
    bool rt_recycle = false;    // R1: released big render targets handed back on the next matching create
    bool ue_cvars = true;       // U1: Unreal console variables from cvar.* lines (written by the app)
};

// Reads tessera.ini once, whoever calls first (session init or the early
// factory hook, never DllMain); later calls do nothing.
void config_load();
// Starts, once, a thread that re-reads tessera.ini when it changes (the app
// saving while the game runs) and updates the live settings in place: the
// limiter, the OSD and the upscaler (config.cpp, reload). Never from DllMain.
void config_watch();
// Bumped after each reload: consumers that build something from a setting
// (the upscaler, the display clock) rebuild at a Present.
unsigned config_generation();
// One function the watcher thread calls after each reload (the Unreal
// variables re-read their lines there, not at a Present). Last one wins.
void config_on_reload(void (*fn)());
// Writes the settings to the log (after log_open).
void config_log();
// Valid after config_load; defaults before.
const Config& config();
// The settings as read at the start (never changed by a reload): for what is
// decided once, such as a Vulkan device's extensions.
const Config& config_at_start();
// Full path of tessera.ini (empty before config_load).
const wchar_t* config_ini_path();
}  // namespace tessera
