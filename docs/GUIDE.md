# Tessera guide

The full reference behind the [README](../README.md): building, every `tessera.ini` key, the frame
limiter, the command line, pipeline recording, environment variables and the tests. Design, catalogue
and status are in [PLAN.md](PLAN.md).

- [Building](#building)
- [Per-game settings](#per-game-settings)
- [Frame limiter](#frame-limiter)
- [Streaming and texture previews](#streaming-and-texture-previews)
- [Command line](#command-line)
- [Shader discovery](#shader-discovery)
- [Pipeline recording](#pipeline-recording)
- [Environment variables](#environment-variables)
- [Testing](#testing)

## Building

Everything the build needs lives in `.toolchain/<host>/` inside the repository folder (not committed),
so the folder builds on another PC with nothing installed: pinned LLVM (clang-cl, lld-link, llvm-ml),
CMake, Ninja, Rust (`RUSTUP_HOME`/`CARGO_HOME` in the folder) and the MSVC CRT and Windows SDK fetched
by [xwin](https://github.com/Jake-Shadle/xwin); on Windows also DXC and WARP from NuGet, for the tests only; and the DXVK the app bundles (dxvk-gplasync, pinned with its SHA-256).
Each host gets its own toolchain and build folders
(`build/<host>/`), so one copy of the repository can move between machines; a build tree configured in
another folder is reconfigured on the next build. C++ Release builds use ThinLTO (CPU texture encoder:
about 23% faster than MSVC `/O2`). No Visual Studio or system SDK is used.

```powershell
powershell -File tools/toolchain.ps1 -AcceptLicense   # Windows x64/ARM64 host, ~2.7 GB
powershell -File build.ps1                            # app, D3D11/DXGI/Vulkan layers, warm-up, D3D12 recorder (x64 and x86)
powershell -File build.ps1 -Test                      # also Rust unit tests, the x64/x86 smoke tests and the upscaler tests
powershell -File build.ps1 -Quality                   # adds tessera_texcomp.exe (BC7/BC6H on the high-performance GPU, CPU fallback, FLIP)
powershell -File build.ps1 -Vulkan                    # adds the Vulkan recording layer and tessera_vulkan_replay.exe
```

The app ends up in `build\windows-<arch>\cargo\release\tessera.exe`.

```sh
sh tools/toolchain.sh --accept-license   # Linux x64/ARM64 host
sh build.sh                              # Windows binaries in build/linux-<arch>/cargo/x86_64-pc-windows-msvc/release/
```

`-AcceptLicense` / `--accept-license` accepts the Microsoft license of the CRT and SDK files, and on
Windows of the DXC and WARP packages (they stay local and are never redistributed). Linux only builds: the tests need Windows. The Rust build scripts
there also need the system C compiler (gcc or clang). To call `cargo` or `cmake` by hand, dot-source
`tools/env.ps1` first; `tools/paths.ps1` gives the build folders.

`tessera.exe` needs the Visual C++ Redistributable (x64): it links the C++ runtime dynamically because
the prebuilt Skia library it uses does.

## Per-game settings

The app writes `tessera.ini` next to the game executable when it installs the layer, and most options
have a switch in the app. Everything below is **off by default**, except the two the app sets for Unreal games
(`rt_recycle`, `ue_streaming`).

| Key | What it does |
|---|---|
| `residency=1` | M2 residency priorities. Never enable on NVIDIA driver 621.14 (hangs or crashes the GPU). |
| `mip_residency=1` | Tiled mip residency. Needs tiled resources tier 2. |
| `rt_recycle=1` | Keeps released large render targets and hands them back on an identical create. Set by the app when it installs the layer in an Unreal game. |
| `flip_model=1` | Flip presentation for blit-model swap chains in borderless windows. |
| `present_cpu_sets=0` | On by default: puts the presenting thread on performance cores (hybrid CPUs only; does nothing elsewhere). `0` turns it off. |
| `core_partition=1` | Gives the presenting thread and the busiest game threads (a third of the performance cores at most) a physical core each, which the rest of the process keeps off (P8). Replaces `present_cpu_sets` when on. |
| `texture_dedup=1` | Shares byte-identical immutable textures on the same device. The game gets the same object for each copy, so a game that stores its own data on a texture object (private data) or expects distinct pointers can misbehave. |
| `stream_io=1` / `2` | Learn file reads / replay them as low-priority prefetch on the next launch. `stream_root` overrides the asset folder. |
| `mip_prediction=1` | Learns which textures are bound together; with `stream_io`, prefetches matching file ranges. |
| `mip_streaming=1` | With `mip_residency=1`: split uploads, smallest mips first, throttled by a GPU fence. |
| `mip_feedback=1` | Samples one instrumented draw per 60 frames to record the mip the shader asked for. |
| `texture_quality=1` / `2` | Capture candidates for recompression / apply FLIP-approved replacements. |
| `d3d11_prefer_11_1=1` | Requests D3D11 feature level 11_1 (some GPUs only report tiled tier 2 there), with the game's own request as fallback. |
| `d3d11_call_diagnostics=1` | Records game calls to `Map`, `GetData`, `Flush[1]` and `UpdateSubresource[1]` taking at least 1 ms. |
| `gpu_pass_profile=1` | Diagnostics: GPU time of each pass of the D3D11 immediate context (a timestamp per render target, compute shader or copy run); a frame whose GPU time jumps is logged with the passes that grew, their target size and format, and call count. Adds GPU timestamps and per-draw work: off for play. |
| `taa_ps=<hex,...>` | The store hashes of the engine's TAA pixel shaders (`FPostProcessTemporalAAPS*`), up to 15. With an upscaler chosen in the app, it writes this from the shader scan, where each Unreal 4 global shader is matched by its type name; otherwise lines written by hand stay. Read by `upscaler` and `taa_probe`. |
| `upscaler=<0-4>` | `1` DLSS in place of the game's TAA pass (Unreal 4, D3D11; NVIDIA driver with DLSS). The layer loads the driver's NGX runtime, reads the jitter from the view uniform buffer as the game writes it, builds motion vectors from Unreal's velocity and depth, and runs DLSS on the TAA pass's inputs. At full render size the output is the TAA pass's (DLAA). Below it (`upscaler_scale`), DLSS writes the output size, a scaled-down copy feeds the game's post chain at render size, the tone mapping pass (`upscaler_tonemap_ps`) is repeated at output size on DLSS's image plus the post chain's changes, and the device mapping pass reads that image. The DLSS feature is made for the largest render size, so dynamic resolution does not remake it. A TAA pass whose inputs are not the expected ones, or a frame without jitter, stays the game's; the log counts both every 600 frames. `2` FSR 3.1 and `3` XeSS run the same way through a D3D12 device the layer makes on the game's adapter: the colour, motion vectors and depth (as R32_FLOAT) are copied into textures both APIs share, the upscaler runs on the layer's D3D12 queue from the official DLLs in `%LOCALAPPDATA%\Tessera\upscalers` (`amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll`, or `libxess.dll`), and the game's D3D11 queue waits for it on the GPU through a shared fence (the CPU never waits; with the layer's queue six frames behind, that frame stays the game's). `4` FSR 4 runs the same way from the same loader: the layer asks it for the upscaler versions it offers on the device and picks the newest 4.x (the official DLL has FSR 4 on Radeon RX 9000 cards). On other cards a player may put an FSR 4 upscaler DLL of their own (such as an INT8 build, which Tessera neither downloads nor ships) as `%LOCALAPPDATA%\Tessera\upscalers\fsr4\amd_fidelityfx_upscaler_dx12.dll`; the layer loads it in place of the official one. Without an FSR 4 version, or when the card cannot create it, FSR 3.1 runs, and under DXVK FSR 4 runs as FSR 3.1 (no Vulkan FSR 4); the log names the versions offered and the one used. XeSS builds its shaders in the background first; until then the game's TAA runs. Under DXVK all three run through their Vulkan backends on DXVK's own device: the layer copies the inputs as on D3D11, and the Vulkan layer (`tessera_vklayer.dll`) records the upscaler in its own command buffer, submitted on DXVK's queue right after the submission that holds the TAA draw. FSR there uses `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll`. With DLSS the Vulkan layer enables the device extensions NGX needs and, on NVIDIA GPUs, hides `VK_EXT_descriptor_heap` from DXVK (NGX's output is all zero on a device that uses it). Frames the Vulkan layer cannot upscale keep the last output; after 8 in a row the game keeps its TAA. 64-bit games only. Default 0. |
| `upscaler_scale=<25-100>` | The render scale in percent the app sets with `r.ScreenPercentage` (Native 100, Quality 67, Balanced 58, Performance 50), with `r.TemporalAASamples` 16 (32 at 50%) so DLSS gets enough jitter phases. Below 100 the layer gives the game's mipmapped texture samplers a LOD bias of log2(scale/100) (-0.58 at 67), so textures keep the output's detail. Default 100. |
| `upscaler_preset=<0-26>` | The DLSS model for every quality mode: 10 = J, 11 = K, 12 = L, 13 = M; 0 lets the runtime choose. Default 0. |
| `upscaler_sharpness=<0-100>` | Sharpening of the upscaler's image, the same for every upscaler and path (D3D11 and DXVK): AMD FidelityFX RCAS (contrast-adaptive sharpening) as a compute pass of the layer, on luminance (each pixel's colour scaled alike, so edges between colours get no fringes), with RCAS's noise term (a pixel that stands out from all four neighbours alike, such as grain or dithering, is sharpened half as much as an edge), on an invertible tone map of the HDR image as FSR does for HDR (kept within the five pixels' range widened by half, so lone highlights do not blow up), before the game's later passes read it. 0 is off (no pass); 1-100 map to RCAS's 2 to 0 stops of attenuation (100 = its strongest, FSR's sharpness 1). FSR's own sharpening stays off, and DLSS has none of its own, so the result looks alike across them. Its GPU time is counted with the scale-down copy in the 600-frame log. Default 0. |
| `upscaler_debug=1` | Diagnostics for upscaling: the full-size image is DLSS's alone, without the changes the render-size passes (motion blur) made. `2`: also without bloom in the full-size tone mapping. The log says once which texture the tone mapping reads and which shader and inputs the device mapping pass has. Off for play. |
| `upscaler_tonemap_ps=<hex,...>` | The tone mapping pixel shader hashes (`FPostProcessTonemapPS*`, up to 15) repeated at output size when upscaling; written by the app from the shader scan. |
| `taa_probe=1` | Diagnostics for upscaler work: from 300 frames after the first `taa_ps` draw, a pair of frames every 1800 (10 pairs) logs that draw's textures, render targets, viewport and constant buffers (read back with a CPU wait), then every later draw of the frame with its shader hash, viewport, target and inputs. Off for play. |
| `taa_probe_dump=<hex,...>` | With `taa_probe=1`: pixel shader hashes of passes after the TAA whose constant buffers are logged in full. |
| `taa_find=1` | Diagnostics for anti-aliasing in any engine (Q5 step 1): from frame 600, 20 windows of 4 consecutive frames, one every 300 frames, in which every draw and compute dispatch that writes a large texture is described and copies are followed; a shader that reads, before anything writes it in that frame, a texture it wrote itself the frame before (its history, directly or through a copy) is logged with its targets, inputs (slot, size, format; the history marked) and constant buffer sizes (`taa find:` lines). Passes recorded in deferred contexts (a game that records its frame on worker threads) are followed too: from the frame before a window, each context's passes and copies are kept with its command list and given to the search in the order the lists are executed (up to 32 contexts and 32 lists in flight of 512 entries each, 11 MB made once the game makes a deferred context; the finder's hooks go on each deferred context as it is made; a `deferred contexts:` line counts the lists followed and the entries with no room). Steps 2-4 run on the immediate context only. Step 2: once a pass seen in 2+ frames writes a target of its history's size and format, its constant buffers are read back for 128 frames in a row and searched for the jitter: a pair under a pixel (in pixels, UV or clip space) that changes every frame, averages near zero and, for a camera jitter, repeats with the sample count; a pair that repeats another one frame late is the last frame's jitter (`taa jitter:` lines, with buffer, floats, unit, size and period). Step 3: once the pass is found, it also probes the motion vector encoding: while the probe runs (until 120 frames with motion or 3600 frames), a small compute pass per frame on the pass's colour, history and velocity warps the history onto the colour with each candidate encoding, and `taa motion:` lines log the best four encodings and a verdict. In Unreal 4 a character or object must move (the camera alone writes no velocity). Needs no TAA shader list; changes nothing in the image. Default 0. |
| `taa_any=1` | Anti-aliasing in any engine (Q5 step 4), in a game without `taa_ps` hashes (with them it is ignored and the Unreal 4 path runs), at the start only. Runs `taa_find`'s search and steps 2-3 (their log lines included); once step 3 found a clear velocity encoding and step 2 a jitter pair in the pass's constants, a probe of its own runs on the pass's inputs (until 240 frames with a jitter of 0.15 px or more, or 3600 frames): it warps the history with the decoded velocity and this frame's jitter in each sign and scale, counts depth values under and over 0.5, and compares where the velocity is 0 with where it is written. The pass is replaced only when it runs once a frame, has a depth buffer of the colour's size among its inputs, the depth's direction is clear (reversed Z, or a standard depth buffer, for which the upscaler is made without its inverted-depth flag and, for FSR, with a finite far plane), the velocity also covers the camera's motion (not 0 where only the camera moved, as in Unreal 4) and one jitter convention is clearly ahead; otherwise `taa any: not replaced:` says why and the game's TAA stays. Then, with `upscaler` set (live), at the pass the jitter is read from its constant buffer as the game writes it (Map or a whole UpdateSubresource), the velocity is converted to pixels, the upscaler runs at native size (DLAA, FSR or XeSS; `upscaler_sharpness` on FP16 targets) and its image is copied into each of the pass's targets; the game's draw or dispatch is skipped. A frame whose inputs, targets (whole single-mip textures of the colour's size and one writable format; full viewport) or jitter are not as found stays the game's (`taa any: frame ... left to the game`, 20 lines at most); the 600-frame upscaler line counts both. Default 0. |
| `ue_streaming=1` | Unreal texture streaming profile: pool from the VRAM budget (2850 MB on 6-8 GB cards, 2300 MB there when the app's DXVK is on, since DXVK holds ~0.6 GB more; 5700 MB from 9 GB, 5150 MB there with DXVK below 13 GB), `MaxNumTexturesToStreamPerFrame=3` as in the common community fix (the engine applies that cap only with `r.Streaming.AmortizeCPUToGPUCopy=1`, which is left off: it makes sharp textures arrive late enough to see). Set by the app when it installs the layer in a 64-bit Unreal game. |
| `ue_drs_off`, `ue_rt_grow`, `ue_pool_vram`, `ue_shaders_on_load`, `ue_load_limits`, `ue_async_ticks`, `ue_parallel_anim` | Unreal test variants under measurement (`ue_async_ticks`: tick dispatch and cleanup on worker threads, `tick.AllowAsyncTickDispatch` and `tick.AllowAsyncTickCleanup`; `ue_parallel_anim`: `a.ForceParallelAnimUpdate`). |

Always on unless set to 0: `process` (timer resolution, EcoQoS off) and `workset` (working-set meter).
Other values: `fps_limit`, `limiter_mode`, `max_frame_latency`, `vram_budget_mb`, `mip_ram_mb`, `next`
(the chained DLL). The app turns the `ue_*` keys into `cvar.*` lines: one value slot per variable, found
offline in the executable and checked by the layer before each write.

### Changing settings while the game runs

The layer watches `tessera.ini` and takes these keys at once, within about a quarter of a second of a save
(the app writes a new file and renames it over the old one): `fps_limit` (also `auto`), `limiter_mode`,
`limiter_gpu`, `limiter_vblank` and its lead and tear line, `limiter_game_sleep`, `rtss_osd`, `osd`,
`osd_key`, `osd_corner`, `upscaler`, `upscaler_preset`, `upscaler_sharpness`, and the `cvar.*` lines
(so the render scale and the Unreal streaming profile change too; a line removed gives the variable the
game's own value back). Another upscaler is made at the next Present, with the game's TAA for those
frames. Everything else applies at the next start, and the log says which keys wait for it
(`config: tessera.ini changed; now: ...; at the next start: ...`). Limits: the texture LOD bias follows a
new render scale only from the next start; under DXVK, DLSS can be switched to only when the game started
with it (its Vulkan device extensions), and the OSD and the refresh lock start only on a swap chain made
while they were on; a lower render scale is written only while an upscaler runs (else the game would only
blur); switching between FSR 3.1 and FSR 4 from your own DLL keeps the DLL loaded first. The
app says "Applied to the running game" for these and "Applies the next time the game starts" for the rest.

### DXVK (app switch)

For a game Tessera runs in as `d3d11.dll`, the **DXVK** switch in the settings card puts the bundled
DXVK (dxvk-gplasync, `third_party/dxvk`) in the game folder and Tessera's Vulkan layer beside it:
`dxvk_d3d11.dll` (chained after the layer, `next=dxvk_d3d11.dll`), `dxgi.dll`, `tessera_vklayer.dll`
+ `tessera_vklayer.json`, and a `dxvk.conf` (`dxvk.enableAsync = True`, `dxgi.syncInterval = 1`,
`dxgi.maxFrameLatency = 1`, the settings the pacing was measured with) only when the folder has none.
The x86 build is used for 32-bit games. The switch is off by default and refused while the game runs,
while another DLL is chained (ReShade, a mod) or when the folder already has a `dxgi.dll`. Its help warns
when the last session used more than 85% of the game's VRAM budget: DXVK needs more VRAM than D3D11
(FF7R: 97-99%). The layer points DXVK at that `dxvk.conf` (`DXVK_CONFIG_FILE`, so a launcher that starts the
game from another working directory changes nothing) and turns DXVK's log files off (`DXVK_LOG_PATH=none`),
unless either variable is already set. Turning it off, or uninstalling Tessera, removes those files (and `dxvk.conf` only if the
app wrote it); an app update refreshes them and keeps an edited `dxvk.conf`. The layer under DXVK is described under
[Frame limiter](#frame-limiter) (`layer_margin_us`, `vk_present_thread`).

`dxvk_query_flush=1` (on by default; only when the next `d3d11.dll` is DXVK): D3D11 defines `GetData`
without `D3D11_ASYNC_GETDATA_DONOTFLUSH` as a flush of the immediate context, but DXVK only flushes there
while fewer than 2 of its submissions are pending. During a burst of resource creations (their uploads in
flight) a game waiting for a query then spins with the query's commands unsent and the GPU idle (FF7R:
~40 ms when the world appears after a loading screen). When the game's code polls the same query "not
ready" twice in a row (a spin), the layer calls `Flush` once; polls of many different queries, polls
asking `DONOTFLUSH` and calls from other modules (overlays) never flush. The log says `DXVK query flush: on`.
`d3d11_smoke --query-spin` measures it (through the layer, over DXVK): an occlusion query during a
creation burst waited 4.3-4.9 ms on average without it, 0.2-0.3 ms with it; without a burst, no difference.

### Upscalers (app group)

**Update upscalers** swaps the DLSS (`nvngx_dlss*.dll`), XeSS (`libxess*.dll`, `libxell.dll`) and
FidelityFX FSR 3.1+ (`amd_fidelityfx_*.dll`) DLLs a game ships for the current official ones: DLSS 310.9.16
(NVIDIA/DLSS), XeSS SDK 3.0.2 (intel/xess) and FidelityFX SDK 2.4.0 (AMD signed binaries; an FSR 3.1
`amd_fidelityfx_dx12.dll`/`_vk.dll` becomes the SDK 2 loader with the upscaler and frame generation DLLs
beside it). The app downloads them once into `%LOCALAPPDATA%\Tessera\upscalers` with Windows' `curl.exe`
and checks each against a pinned SHA-256; a DLL already as new is left alone. Each original stays beside
it as `<name>.tessera-orig`, and files added beside it are listed in `tessera-upscalers.txt`; switching
off puts the folder back exactly. Not offered in anti-cheat games. FSR 2.x and 3.0 are compiled into the
executable and cannot be swapped.

**Upscaler in place of TAA** (64-bit Unreal Engine games on the D3D11 layer that ship no upscaler DLL of their own; a game that does gets only **Update upscalers**, and the row stays while one is already chosen so it can be turned off) writes `upscaler`,
`upscaler_scale`, `upscaler_preset` and `upscaler_sharpness` with its four rows (upscaler; mode Native, Quality,
Balanced or Performance; DLSS preset; sharpening, a 0-100 % slider), and with any upscaler also `r.ScreenPercentage`, `r.TemporalAASamples` and the TAA
and tone mapping shader lists from the game's shader scan. Without a scan it writes no render scale, so the
game is never left blurred at a lower resolution with its own TAA. Choosing FSR or XeSS downloads the
official DLLs (FidelityFX SDK 2.4.0, XeSS SDK 3.0.2) into the cache the layer loads them from. FSR 4
uses the same FidelityFX DLLs; the status line says whether an FSR 4 DLL of the player's own is in the
`fsr4` folder.

What works where: the backends (DLSS, FSR 3.1, FSR 4, XeSS; D3D11 and DXVK), the sharpening, the texture
LOD bias and the DLSS preset are the same in every game. Finding the TAA pass and its inputs is per engine
(Unreal Engine 4, from the shader scan and the engine's binding layout) and needs no setting per game. The
view buffer rows the layer reads (ClipToPrevClip, jitter, view rect and size) are found in the game's own
buffer during the first frames, while the game's TAA still draws: a view size within the TAA target after
its origin and the field of view angles, a jitter under a pixel four rows before it that moves each frame and, away from
Unreal 4.18's rows, carries the last frame's jitter as Unreal writes it. The log names the rows found
(`upscaler: view buffer rows found ...`); where none fit, the game's TAA stays. The camera cut row is known
for 4.18 only, and taken only where it holds a flag (elsewhere the history is not reset at cuts). A search
that finds nothing in 240 frames is not tried again until the game restarts. Played in FF7 Remake (4.18)
only; in a game where the TAA pass's inputs are not the expected ones the layer leaves it to the game.
Unreal 5, other engines, D3D12 and native Vulkan games are not covered yet.

**DLSS preset (NVIDIA driver)** writes the game's driver profile (`NGX_DLSS_SR_OVERRIDE` and its render
preset: Latest, J, K, L or M), like the NVIDIA app's DLSS override; nothing enters the game and it
applies at the next start. Game default puts the profile back (backup in
`%LOCALAPPDATA%\Tessera\nvidia\<exe>.dlss.json`; the frame limit keeps its own, and a profile Tessera
created is deleted only when neither uses it).

Command line: `cargo run --release -p tessera-core --example upscalers -- [--swap | --restore] [<game root>...]`
lists (or swaps, restores) them; `-- --dlss-preset <exe> <A..O | latest | off>` sets the preset.

## Frame limiter

`fps_limit` caps the frame rate on every API the layer covers: a rate with up to three decimals
(`fps_limit=59.94`), or `fps_limit=auto` for a variable refresh rate display: refresh - refresh²/3600 of the
monitor showing the game (144 Hz -> 138.2 fps, 60 Hz -> 59 fps), so frames stay inside the VRR range instead
of reaching V-Sync or tearing. The exact refresh rate comes from the display configuration; the monitor is
checked every 120 frames (window moved, mode changed) and the cap is logged (`limiter: auto cap`). On a
fixed-refresh display set the refresh rate itself instead. Values below 20 or above 1000 turn it off.
The monitor is the one holding the swap chain's window (Vulkan: the game's focused window; until it has the
focus, the primary monitor).

- `limiter_mode=0` (default, "Before present") waits just before the present: the most even pace, up to one
  interval of added latency. The frame's commands are flushed before the wait, so the GPU works during it.
  It trades latency for cadence, as a console does: with `limiter_vblank` locked to 2-4 refreshes a frame
  (D3D11/D3D12, presents shown at a blank), each frame is presented with that sync interval from the start, so
  the display's queue absorbs a GPU finishing early or late, and one frame may wait in the V-Sync queue before
  a drain repeats a frame (see `limiter_vblank`).
- `limiter_mode=1` ("Low latency") holds the start of each frame for the time its work is predicted not to need
  (p90 of the last 32 frames plus an adaptive margin of at most 1/16 of the interval), then aligns the present to the cadence, so input is
  sampled shortly before the frame is shown. A late frame (stutter) is presented at once and the cadence
  restarts from it, without a burst of short frames.
- `limiter_gpu=1` (on by default; used in mode 1 on D3D11, D3D12 and Vulkan): when the GPU cannot reach the cap, frames
  would otherwise queue in the swap chain and each one waits a full GPU frame there. The layer signals a
  fence of its own on the present queue once per frame and holds the next frame's start until its
  submission is predicted to reach the GPU just as it finishes the frame before (like Reflex, without the
  game's help). The hold backs off when the GPU is found idle, never exceeds one interval, and is paused
  for 600 frames after repeated 100 ms fence timeouts (loading screens). On D3D11 the frame's commands are
  also flushed before the present waits for its target, so the GPU works during that wait. The fence is
  freed with its swap chain. Needs D3D11.4 (Windows 10 1703) for D3D11; `limiter_gpu=0` turns it off.
- `limiter_reflex=1` (off by default; D3D11, D3D12 and Vulkan on NVIDIA, any limiter mode, also without `fps_limit`):
  for a game that does not use NVIDIA Reflex, the layer turns on the driver's Reflex low latency mode and boost
  (`NvAPI_D3D_SetSleepMode` on the game's device, through the game's NVAPI or the driver's `nvapi64.dll` from
  System32) and calls `NvAPI_D3D_Sleep` at each frame start, right after the present and before the limiter's
  own hold. One swap chain sleeps at a time: the one the limiter paces, or another once it has not presented
  for a second. `limiter_gpu`'s hold stays on with it: in a GPU-bound bench injected Reflex alone left
  about a second of frames queued, the hold about 27 ms;
  the cap stays the limiter's (no Reflex interval). A game seen setting its own sleep mode or calling
  `NvAPI_D3D_Sleep` owns Reflex (on or off in its menu) and injection stops. The log shows `reflex: injected`,
  `reflex: not available (...)` or `reflex: the game sets its own sleep mode`. Only Reflex calls from modules in
  the game's folder are seen: a game calling Reflex from a module elsewhere would sleep twice per frame, so
  leave `limiter_reflex` off there.
  Measured (FF7R, 60 FPS on 240 Hz with the lock, PresentMon, one 30 s run each): frame start to display p50
  18.6 ms either way, p90 22.8 ms on against 18.7 off, p99 31.1 against 26.9, frames off cadence 7.5% against
  5.8%. The limiter already holds the frame start, so Reflex has nothing left to gain there; hence off.
  Vulkan (Vulkan 1.1 instance or newer): when a device with swap chains offers `VK_NV_low_latency2` and the game does not
  enable it itself, the layer adds it at device creation (with `VK_KHR_present_id` and timeline semaphores), creates swap chains with latency mode
  on, calls `vkSetLatencySleepModeNV` (low latency + boost) and, at each frame start, `vkLatencySleepNV` and waits
  on its semaphore (100 ms at most; three sleeps in a row that do not signal turn Reflex off for that device).
  A swap chain the driver refuses with latency mode on is made again without it. A game that
  enables the extension itself owns Reflex. If the device cannot be made with the additions, it is made again as
  the game asked. The log shows `vulkan: device with ... reflex` and `vulkan: reflex injected`. Unmeasured: compare with
  `limiter_reflex=0` in `tools/global_test.ps1`.
- Waits sleep on a high-resolution waitable timer and spin only for the last stretch, sized from the
  timer's measured wake-up lateness (97th percentile + 0.1 ms, between 0.2 and 4 ms). Between clock polls
  that stretch waits in a light state, about a microsecond at a time: `TPAUSE` on Intel CPUs with WAITPKG,
  `MWAITX` on AMD, `PAUSE` otherwise; it frees the core's other hardware thread and draws less power.
- `limiter_vblank=1` (on by default, `0` turns it off; D3D11, D3D12 and Vulkan, limiter modes 0 and 1): on a fixed-refresh display with
  V-Sync and the cap within 0.5% of the refresh rate or of a whole fraction of it (`fps_limit=59.94` on a
  59.94 Hz display, 60 also locks; 60 on 240 Hz, every fourth blank), presents are locked to the display's
  vertical blanks, read from the scan line (D3DKMT) by a thread of the layer's own every 100 ms and carried
  forward by whole refresh periods: the call can block for tens of milliseconds, so the present never makes it
  (nor the display mode and configuration reads, done on the same thread). The interval becomes that whole number of refresh periods
  and each present lands a lead before a blank (`limiter_vblank_lead_us`, default
  2000, then adapted: +0.5 ms after a missed blank, -0.1 ms per 120 clean frames, 0.5 ms to 3/4 of a refresh),
  so a frame neither waits most of a refresh in the queue nor misses its blank. A GPU tail after the present
  longer than the widest lead (three drains there in a row) ends the lock until the timing restarts; in D3D11/D3D12
  at 2-4 refreshes a frame the layer instead presents with that sync interval (dropping ALLOW_TEARING and
  RESTART), so each frame holds its refreshes and the queue absorbs the tail, at about a frame of latency
  (`limiter: presenting with sync interval N`; mode 1 tries without it again after 60 s, mode 0 holds from the
  start with the widest lead). Skate 3 recomp at 80 FPS on 240 Hz: frames off the 12.5 ms cadence 47% -> 2.2%,
  frames with an animation error over 2 ms 49% -> 10%, latency p50 18.7 -> 26.4 ms. A missed blank leaves the
  V-Sync queue a refresh behind for good; seen through the swap chain's frame statistics, the next present
  waits one more refresh so the queue drains (mode 1 at any frame waiting; mode 0 lets one wait). Without frame statistics (blit model windowed, borderless flip windows) a missed blank cannot be seen: a cap at the refresh rate does not lock, a whole fraction of it locks with the lead fixed (a miss costs that one frame only). Vulkan has no frame statistics: the
  layer adds `VK_KHR_present_id` + `VK_KHR_present_wait` at device creation (Vulkan 1.1 instance, device that
  offers both, game not turning them off), numbers the paced chain's presents (only reads the game's ids when
  the game enables `VK_KHR_present_id` itself) and counts the ones not yet on
  screen with `vkWaitForPresentKHR` without a timeout; FIFO present modes lock, mailbox does not (a per-present mode from
  `VK_KHR_swapchain_maintenance1` counts). Without present wait only scan line sync works there. The log shows `vulkan: device with present wait`.
  Simulator (bench load, 59.94 Hz, V-Sync): latency 20.3 -> 13.8 ms mean, 30.0 -> 16.4 ms p99, missed
  blanks 0.26% -> 0.02%; with a GPU tail of 60-68% of a refresh, 26.4 -> 19.3 ms mean at the same 59.5 FPS
  (a tail of 80-88% unlocks and matches mode 1). At a whole fraction of the refresh (60 on 240 Hz) it locks too; the simulator once measured 72 on 144 Hz worse, while FF7R at 60 on 240 Hz with the lock held had 1.3% of frames off the cadence against 3.6% for RTSS.
  The log shows `limiter: vblank clock ok|unavailable`, and every 10 s how many frames were locked and why the others were not (`limiter: vblank last 10 s: ...`).
  Without V-Sync (the game presents with sync interval 0 and the present tears: tearing allowed in a
  borderless window covering its monitor, or exclusive full screen; Vulkan: immediate present mode in a window
  covering its monitor; a smaller window is composed by the desktop and does not tear; D3D: unless the NVIDIA control
  panel forces Vertical sync for the game, on, Fast Sync or a flip interval but not Adaptive, read from its driver profile at start and
  logged as `nvidia: vertical sync ...`: then the present waits for a blank and locks like V-Sync, a lead before it), the same clock gives scan line sync instead: each present lands
  at a fixed point of the refresh, `limiter_tearline_us` after the vertical blank starts (default 0; negative:
  before it, near the bottom of the picture), so the tear sits in the blank or at an edge instead of wandering
  over the picture, with no V-Sync queue. In mode 1 with `limiter_gpu` the layer waits for the GPU to finish
  the frame before that point (a flip happens only once the frame is done) and counts the GPU time in the
  frame's work, so the start hold leaves room for it. A late frame, as a console's flip threshold: while the scan is
  in the blank, the top ~15% or the bottom 5% of the picture it is presented at once (the tear at an edge); mid-picture it waits
  for the next tear point, at most a refresh (logged as `late tears deferred` every 10 s; FF7R, 60 FPS at 240 Hz: frames off
  the cadence 1.2% -> 0.4%, same latency). Frames that do not fit a refresh (over a quarter of 32 late) stop it for 10 s, then it is tried again (a
  load that passes does not end it for the session; a late frame only tears or waits a refresh). After a stutter the next targets go back to the refresh grid, so a few frames can be shorter than
  the interval (simulator, 60 Hz: 78 in 40 s, all after stutters). Simulator, 60 Hz, 1080p signal timing: frames with the tear in the picture 96% -> 4.5% at the
  same latency (11.9 ms) and 0.08% missed intervals; 144 Hz: 95% -> 1.9%. Where the tear lands depends on
  the time from the present to the flip on each system: move it with `limiter_tearline_us`. The RTSS OSD
  shows `scan line` while it holds.
- Under DXVK (the layer's `d3d11.dll` with DXVK's chained behind it and `tessera_vklayer.dll` +
  `tessera_vklayer.json` beside them, which the layer enables for its own process), the D3D11 limiter paces
  the game's presenting thread and the Vulkan layer only snaps DXVK's presents to the refresh grid, with the
  limiter's rule: a cap at the refresh rate or a whole fraction of it, within 0.5% (others, and Auto, go out
  as they come). The game's present reaches the layer `layer_margin_us` before its point (default 8000;
  1000-12000; at most 2/3 of the frame interval, so 5.6 ms at 120 FPS), so a frame DXVK hands over a few
  milliseconds late still makes its refresh. `vk_present_thread=1` (on by default): the layer copies DXVK's
  present and returns at once; a thread of its own waits for the point and presents on a queue of its own
  (one more queue in the game's graphics family), with one more swap chain image, so DXVK's thread never
  waits and no present queues behind the next frame's work. When the family has no queue to spare (common on
  AMD) the wait stays inside DXVK's present: on DXVK's own queue the presents waited behind the next frame.
  With `vk_present_thread=0` the wait happens inside DXVK's present and the margin defaults to 4000. The log
  shows `vulkan layer: own present queue` and `vulkan layer: presents from its own thread`. FF7R at 80 FPS on
  240 Hz, 2 runs each: refreshes missed in play 8/min (wait inside DXVK, 4 ms) -> 1.4-3/min (own thread and
  queue, 8 ms).
- `limiter_game_sleep=1` (off by default; mode 1, games with a latency SDK): the game calls its SDK's frame
  start on its game thread, before it samples input: NVIDIA Reflex (`NvAPI_D3D_Sleep`, D3D11 and D3D12;
  `vkLatencySleepNV`, Vulkan), AMD Anti-Lag 2 (64-bit, D3D11 and D3D12) or Intel XeLL (`xellSleep`). A game that
  sends the SDK's latency markers without the sleep call (latency mode off in its menu) is held at its
  simulation-start marker instead (`NvAPI_D3D_SetLatencyMarker`, `vkSetLatencyMarkerNV`, `xellAddMarkerData`). A
  game with AMD FidelityFX frame generation (FSR 3.1 or later) and none of these is held at its per-frame prepare
  dispatch (`ffxDispatch`) instead,
  later in the frame (the closed-loop lead below adapts to it). The layer holds
  the frame there (after the driver's own sleep) until a lead before the next free present target, instead
  of after the present. The lead (frame start to present: simulation, render thread, frames in flight) is
  found in closed loop, as LatencyFleX does: an early present shrinks it by an eighth of the excess over the
  margin, a late one grows it by the lateness plus the margin. While a game calls it, the start hold after
  the present is off; 30 presents without a call bring it back. Simulator, engine with a game and a render
  thread (one frame in flight): latency 40.3 -> 17.3 ms mean (p99 59 -> 25.5) at 60 FPS, 16.9 -> 7.5 ms at
  144 FPS (missed intervals 0.34% -> 0.69%), same frame rate. With frame generation the cap counts displayed
  frames: the layer counts the presents per game frame start (2x, 3x or 4x, over 32 frames) and gives each
  game frame that many present slots. Each game frame is given its target and paired with its group's first
  present; when a group lands on another slot (frames queued in the generator, a late frame), the targets
  given since move with it, so a frame does not start early and wait in the generator's queue. Simulator,
  generator presenting on its own thread (as the runtimes do): latency 75.9 -> 26.3 ms at a 120 cap (2x, game
  at 60), 38.3 -> 13.4 ms at 240, 78.6 -> 29.4 ms at 180 (3x), cadence p99 under 0.6 ms; generated frames
  presented on the game's render thread: 48.6 -> 26.0 ms at 120, 51.3 -> 33.3 ms at 180 (3x). The
  generated frames are assumed to come before the real one in each group. The vendor's own delay runs first (Vulkan: the
  hold comes before `vkLatencySleepNV`, whose delay the game waits for afterwards); when one SDK calls
  another, only the outermost call holds. The log shows `low latency: <entry point> found` and, for
  Anti-Lag 2, `... frame start hooked`.
- `console_clock=1` (off by default; with a cap, modes 0 and 1): the game's own clock advances by the
  cadence, as on a console with a locked frame rate. The `QueryPerformanceCounter` imports of the game exe
  and its engine module (`UnityPlayer.dll`, `GameAssembly.dll`; not middleware such as frame generation,
  upscalers or chained layers, which compare their clock with the display's) go through the layer, which
  adds an offset set at each frame start it releases
  (the present returned in mode 0, the start hold ended in mode 1, the game's SDK frame start with
  `limiter_game_sleep`): that start reads its present target minus two intervals (on every path). The game's frame time then
  equals the interval between its presents instead of the jitter of when the frame happened to start (the
  start hold, a present that blocked). Between frame starts the clock runs at the real rate; it never goes
  backwards on a thread (two threads' reads can differ by at most the last drop of the offset) and the
  offset is kept within three intervals (a pause, a stall). Not in mode 2. When another tool already wraps the
  game's `QueryPerformanceCounter`, it stays off (`... wrapped by another module, console clock off`).
  Bench, 60 FPS, a worker thread reading the clock all along, presents on the cadence: animation error
  0.031-0.036 -> 0.002 ms mean in mode 1, 0.012 -> 0.002 ms in mode 0; late frames are not changed. Games
  that time frames with `timeGetTime`, `GetTickCount` or their own `rdtsc` are not covered. The log shows
  `console clock: QueryPerformanceCounter hooked` and, once the session is stable (60 s), the frame starts
  seen and the offset.
- `rtss_osd=1` (off by default): while RivaTuner Statistics Server runs, the limiter's numbers appear in its
  on-screen display, twice a second: cap, frame rate, mean wait, predicted work, margin, and whether the GPU
  is the limit or presents are locked to vertical blanks. It uses one OSD slot of RTSS's public shared memory
  (owner "Tessera", freed when the game exits; after a crash the slot keeps its last text until the next
  session reuses it or RTSS restarts).
- `limiter_mode=2` waits only at the frame start: lowest latency, uneven cadence.

The app's Settings tab sets these keys for an installed game: Limiter mode, Follow the GPU (`limiter_gpu`), Hold
the game thread (`limiter_game_sleep`), Lock to refresh (`limiter_vblank`, with its lead and tear line), NVIDIA
Reflex (`limiter_reflex`); most show only while an FPS limit is set. `rtss_osd` has no switch in the app.
Its FPS limit offers the whole divisors of the current display refresh rate (from 30 fps up; 240 Hz: 30, 40,
48, 60, 80, 120 and 240) plus Auto; a value set by hand in `tessera.ini` stays listed.

When the limiter is on it is in charge: it never yields to Reflex, NVAPI or Vulkan low-latency modes,
frame generation (Smooth Motion, XeSS-FG, FidelityFX), RTSS or the NVIDIA limiter.

Which DLL the app installs:

| Game uses | Layer | Covers |
|---|---|---|
| Direct3D 11 only | `d3d11.dll` (`tessera.dll`) | every module |
| Direct3D 12 (also when it offers D3D11) | `dxgi.dll` (`tessera_dxgi.dll`), hooks swap chains from DXGI factories | limiter, process settings, session recording |
| Vulkan only | `vulkan-1.dll` (`tessera_vulkan.dll`), wraps `vkQueuePresentKHR` (export and `vkGet*ProcAddr`) | limiter, process settings, session recording |

On D3D12 and Vulkan the memory, residency, presentation and texture modules stay idle and the app hides
their options. A game that offers both D3D12 and D3D11 gets the D3D12 layer and lists D3D12 first for
shader preparation; to run it in D3D11 with every module, pick D3D11 under **Layer loads with** in the
game's Settings tab.

### Anti-cheat games (NVIDIA driver profile)

The layer never goes into a game with anti-cheat. On NVIDIA GPUs the app's Settings tab offers
**FPS limit (NVIDIA driver)** instead: it writes the game's driver profile, with the game closed, the way
the NVIDIA Control Panel does, so nothing enters the game. It sets Max Frame Rate to the chosen limit,
Vertical sync to On and Low Latency Mode to On (one frame queued). The choices are the limits that divide
the primary display's refresh rate, so every frame shows for the same number of refreshes. A game with no
driver profile gets one named `Tessera - <exe>`. What the profile held before is kept in
`%LOCALAPPDATA%\Tessera\nvidia\<exe>.json`; Off puts it back (or deletes the profile Tessera created).
There is no lock to the refresh and no on-screen display here. In games with Reflex, turn Reflex on in the
game: it uses the driver's limit. `cargo run -p tessera-core --example nvidia_limit -- <exe> [status | <fps> | off]`
does the same from the command line.

### Frame times (`frame_trace`)

A CPU-side frame time graph (RTSS's) measures the time between presents. What reaches the screen can differ:
a CPU spike is hidden when frames were queued, and a GPU-late frame, a missed refresh or uneven game timing
stutter on screen while the presents stay even. With `frame_trace=1` (default) the session records per
frame: the frame start (the presenting thread released after the previous present and the limiter's
hold), the present call, the GPU finishing the frame's work (D3D11 and D3D12: a fence of the layer's own,
signalled before each present and timestamped by a waiter thread, logged as `frame trace GPU: D3D11
fence`) and the monitor's refresh rate.

The app's Session tab draws three lines over the session (each point the worst frame of its time slice, so
no spike is averaged away):
- On screen: estimated from the GPU finish, the present and V-Sync (no sooner than its sync interval of
  refreshes after the frame before). Exact with VRR or without V-Sync; on a fixed refresh display the real
  flip can be up to one refresh later.
- CPU: present to present, what a CPU-side frame time graph shows.
- Animation error: frame start interval minus on-screen interval; motion is uneven when it is off zero.

Stutters on screen count intervals over twice their median, with how many a CPU graph would miss and how many
CPU spikes never reached the screen. Vulkan records the frame start and the present only (no GPU times). With
administrator rights, PresentMon's display times (`MsBetweenDisplayChange`) are the reference to check it.
`cargo run -p tessera-core --example session -- <file.tsess> --trace` prints the numbers.

### On-screen display (`osd`)

`osd=1` (off by default) shows rows like RivaTuner's: CPU, GPU and VRAM, then the graphics API the game
presents with (D3D11, D3D12 or Vulkan) with the frame rate and frame time, and under them a graph of the
recent frame times, one pixel each. The line is the time on screen. On D3D11 and D3D12 in full screen or
independent flip it is the display's own, from DXGI's frame statistics (the refresh each present came on, what
PresentMon reads). Elsewhere (composed windows, Vulkan) it is estimated, as the Session tab draws it: a frame shows once the GPU
finished it (timed by the frame trace on D3D11 and D3D12; Vulkan uses the present) and, with V-Sync, no sooner
than its sync interval of refreshes after the frame before; the graph runs a frame or two behind for it. Spikes
over twice the average are orange, the area under the line is filled, and a faint grey line under it is
present to present (what a CPU-side graph shows), taken after the limiter's wait in a small dark box with rounded corners in a corner of the game. It
works on D3D11, D3D12 and Vulkan, on the game's main swap chain only, and with or without an FPS limit.

The CPU, GPU and VRAM rows show:
- CPU: the whole system's CPU use.
- GPU: the graphics engine's use on the NVIDIA GPU the game renders on (all processes), from the driver's own
  counter, as MSI Afterburner reads it. Other GPUs show `-`.
- VRAM: the game's own local video memory use.

These are read once a second, one cheap call each (NVAPI, `D3DKMTQueryVideoMemoryInfo` and `GetSystemTimes`), on
a thread of the layer's own, started when the box first shows, never on the frame's path. Task Manager's way of reading GPU use (the
running time of every engine, D3DKMT statistics) is not used: in a game capped at 60 FPS its dozens of kernel
calls per reading delayed the GPU by 15-35 ms about once a second.

- `osd_key` (default `shift+f12`) shows or hides it while the game window has focus: `shift`, `ctrl` and
  `alt` joined with `+` to one key (`f1`-`f24`, `a`-`z`, `0`-`9`, `insert`, `home`, `end`, `pageup`,
  `pagedown`, `scrolllock`, `pause`); `none` turns the key off.
- `osd_corner`: 0 top left (default), 1 top right, 2 bottom left, 3 bottom right.

Cost: the box (about 276x100 pixels at 1080p, drawn at the size the height asks for, up to 2.5x) is drawn on
the CPU and copied into the frame right before the present: a few GPU copies (one per band of the rounded
outline), no shaders and no change to the game's pipeline state. The text uses Bahnschrift glyphs (Segoe UI
where it is missing), made once with GDI when the box first shows or the resolution changes, with digits of
one width so numbers stay put as they change. Measured CPU per frame: D3D11 15-25 us, D3D12 78-86 us,
Vulkan 14-16 us. The picture is redone only when it changes: text and scale twice a second, the graph scrolled at most 60
times a second; other frames copy the last one again. D3D11 copies from a texture of its own; D3D12 and Vulkan
submit one copy on the present queue, recorded once per back buffer and reused (Vulkan:
the swap chain is made with transfer destination usage, and the present waits on the copy instead of the
game's semaphores). A frame whose copy slot is still in use goes without the box instead of waiting. Formats:
8-bit RGBA/BGRA, 10-bit RGB (on an output in HDR10 mode, or a Vulkan HDR10 colour space, encoded as ST.2084 at about 200 nits) and 16-bit float; others log `osd: not drawn` and show nothing. The log shows
`osd: drawing (...)` once.

The app's Settings tab has On-screen display and its corner.

Benches: `d3d11_smoke --limiter-bench <fps> <csv> [d3d12]` measures the three modes on a D3D11 (or D3D12
flip) swap chain with a noisy synthetic load; `tessera_vulkan_present <fps> <csv>` (built with `-Vulkan`)
does the same on Vulkan, with the layer copied next to it as `vulkan-1.dll`.

## Streaming and texture previews

These are D3D11 previews, off by default, in the app's Textures tab; P4 (performance cores, in Settings) is on by default.

- **P4** `present_cpu_sets=1` (default) selects performance cores for the presenting thread on a hybrid CPU, unless
  the game already set CPU sets.
- **P8** `core_partition=1` (off by default; replaces P4 when on): the game's critical threads each get a
  physical performance core that no other thread of the process uses (both logical processors, so nothing of
  the game shares it through hyper-threading), as a console gives its game dedicated cores. The process
  default CPU sets become every CPU but the reserved cores (this moves every thread of the process without
  sets of its own, overlays' and the driver's included, off those cores); a reserved thread runs on its core
  and, when work from outside the game holds that core, on any CPU not reserved for another thread.
  Critical: the thread that presents (always; the least busy other reservation gives way), then the busiest
  threads of the game's own code (started in the exe, its engine module or the C runtime, as `std::thread`
  does; not middleware in its folder) that keep a core 35% busy two seconds in a row. At most a third of the
  performance cores (two on an 8-core CPU, up to three). Found while the game runs, checked every second; a
  reserved thread keeps its core while 15% busy (the presenter while it presents) or until a thread 20
  points busier takes it. The most favoured cores (highest boost) go first, core 0 last; parked cores are
  skipped. Off on CPUs with fewer than six physical performance cores, with more than one processor group, or
  with the performance cores under more than one last-level cache (dual-die CPUs such as dual-CCD X3D parts,
  whose driver picks the die); stops for good when the game sets CPU sets, pins two or more of its threads
  itself, or another tool changes the process default, undoing only what is still its own. Bench, 60 FPS,
  mode 1, i7-13700F, a busy thread on each of the 24 CPUs: intervals missed 135-150 -> 2-6 of 475, cadence
  rms 3.5-3.6 -> 0.28-0.42 ms, latency p99 22-23 -> 12.5-12.9 ms; no load: the same (3 rounds, rms 0.25).
  The log shows `core partition: thread <id> (present|game, <busy>%) has core <n> to itself`.
- **M8** `texture_dedup=1` verifies every pixel or compressed block (row padding excluded) before sharing.
  It covers single-slice BC and 8-bit RGBA/BGRA textures up to 2 MiB. The session counts eligible textures,
  avoided creates and bytes avoided.
- **I1-I3** `stream_io=1` records file ranges in a learning session; `stream_io=2` replays the trace as
  bounded startup prefetch at low I/O priority. With `mip_prediction=1` in both sessions, reads are tied to
  sampled materials and matching ranges are prefetched during play, starting with a limited share of the
  budget. Replay skips ranges covered by a recent read and favours ranges followed by real demand in earlier
  replays. The trace is keyed by executable path and version; playback checks each asset's size and write
  time. The app sets the install folder; `stream_root` overrides it.
- **M7** `mip_prediction=1` learns which textures are bound together. With `mip_residency=1` on tier 2 it
  restores likely partners in advance when VRAM has room.
- **I4-I5** `mip_streaming=1` with `mip_residency=1` uploads the smallest mips first, up to 2 MiB of
  speculative copies and one split upload or predicted restore per Present. A D3D11 fence tracks copies
  still in flight; an 8 MiB window throttles them. First use still queues the rest before the draw.
- **M6** `mip_feedback=1` samples up to one compatible immediate-context draw per 60 Presents. Preparation
  instruments the first supported sample per statically indexed 2D texture slot in recorded `ps_5_0`
  shaders (up to eight slots). The layer skips draws with UAVs or an occupied output slot 7, restores the
  shader and bindings afterwards and reads the result without waiting.
- **M9** `texture_quality=1` records up to 32 eligible immutable textures within 32 MiB. With the game
  closed, **Prepare quality** converts opaque RGBA8 or nonnegative RGBA16F to BC7 or BC6H and checks every
  mip with FLIP and channel bounds. `texture_quality=2` applies a replacement only when the input pixels
  match the capture; texture and view descriptions keep the original format, and copies from the resource
  return the original pixels. Needs `build.ps1 -Quality`.

## Command line

- `tessera.exe --scan <game-exe> <install-folder>` writes a `*.scan.zip` shader export under
  `%LOCALAPPDATA%\Tessera\shaders`: DXBC under `d3d11/`, DXIL and DXBC under `d3d12/` (a D3D12 scan also
  keeps shader model 5.0), SPIR-V under `vulkan/`, GLSL under `opengl/`.
- `tessera.exe --prepare-quality "<game-exe>"` runs the offline recompression check.
- `tessera.exe --prepare-d3d12-capture <game-exe> <capture>` imports a D3D12 pipeline recording.
- `cargo run -p tessera-core --example session -- <file.tsess> [--mips | --trace]` prints a session.
- `cargo run -p tessera-core --example layer -- calls <session.tsess>` exports slow D3D11 context calls and
  creates as CSV, to match against a PresentMon capture taken with `--v1_metrics --qpc_time`.
- `cargo run -p tessera-core --example layer -- ue <dir> <exe>` rewrites the Unreal cvar lines of a `tessera.ini`.
- Stutter autopsy: `cargo run --release -p tessera-core --example etw -- <trace.etl> <presentmon.csv> [slow ms]`.
  Record both in an elevated shell while the game runs: `wpr -start CPU -filemode`, PresentMon with
  `--qpc_time`, then `wpr -stop <trace.etl>` (a few GB for a few minutes). For each frame over the slow
  threshold it lists the game's threads: CPU time, leaf modules, the most common call chains (the game
  executable's functions from its unwind table, named by the strings they reference), time waiting and who
  woke them. `ETW_ROLES=<tid>=game,<tid>=render` labels threads (the layer's log names the presenting one);
  `ETW_FULL=<tid>` keeps system frames in that thread's chains.
- `tools/global_test.ps1` runs interleaved A/B launches through Steam with PresentMon (elevated); `-Api d3d12|vulkan` installs the layer as
  `dxgi.dll` or `vulkan-1.dll`, `ext:<name>` variants are runs with another limiter set up by hand (RTSS,
  NVIDIA, AMD, framepacer), and the summary adds display cadence, present-to-screen and PC latency;
  `tools/measure_overhead.ps1` measures the layer's cost. Limiter comparison: `-FpsLimit 60 -NoWarmup -Variants
  "limiter_mode=1;ext:rtss-front;ext:nvcp;ext:sk;limiter_mode=1;ext:rtss-front;ext:nvcp;ext:sk"`; an
  `ext:<name>` run goes without the layer and waits for Enter while you set that limiter up (and turn the
  others off). The summary adds display cadence (p99 deviation of `MsBetweenDisplayChange`), present-to-screen
  time and input-to-photon latency (`MsAllInputToPhotonLatency`, PresentMon 2.x, needs input during the route).
  For the GPU-bound case pick settings where the GPU cannot reach the cap and add `limiter_gpu=0` runs.

## Shader discovery

- Unreal: PAK (legacy and modern indexes), IoStore (table versions 1 to 10, including encrypted blocks), shader
  libraries up to 5.8. The AES key is detected from the executable; containers it cannot open stay locked.
  An executable that hides its imports (packed or encrypted) takes the graphics API from the game's own log.
  When the containers use Oodle and the game ships no decoder (it is linked into the executable), the scan
  uses the newest `oo2core_*_win64.dll` another installed Steam or Epic game ships; `TESSERA_OODLE_DLL`
  names a trusted, compatible 64-bit Oodle DLL instead.
- Unity: asset bundles, WebGL data archives (gzip, Brotli), APK assets, Vulkan modules (SMOL-V).
- Godot: `.pck` packs beside the executable, embedded in it or appended to it (formats 1 to 4, Godot 3 and 4).
  Encrypted packs and files are opened with the key found in the executable. The renderer the project
  selects (`project.binary`: Forward+/Mobile on Vulkan or D3D12, Compatibility on OpenGL, or Direct3D 11
  through ANGLE when the project allows its fallback) sets the game's API. Precompiled shaders exist only when the game was exported with the shader baker (Godot 4.5+,
  `.godot/shader_cache`): their SPIR-V and DXIL are exported. Without it the game compiles from source while
  playing, and the app says so.
- Recompiled games: shaders embedded in the executable and disk caches, such as Unleashed Recompiled's
  Zstandard/SMOL-V libraries, Savage Wind's `SPZ1` files and Skate 3's per-user `nrhi_shaders` cache.
  For Unleashed Recompiled 1.0.3 (Windows x64),
  `cargo run -p tessera-core --example unleashed_inventory -- <game-exe>` lists the embedded pipelines and
  decodes their DXIL and SPIR-V without launching the game.

## Preparing shaders without a recording

**Prepare shaders** compiles what the scan found before the first play, per API:

- D3D11: every shader is created and used in a draw or dispatch that draws nothing (`tessera_warm.exe`,
  copied under the game's executable name because the driver cache is keyed by it). A game that runs on
  DXVK (its `d3d11.dll`, or the one the layer chains as `d3d11.next.dll`, plus its `dxgi.dll`) is warmed
  through that DXVK, copied beside the tool, so DXVK's own cache and the driver's Vulkan cache fill; the
  tool then waits until DXVK's compiler threads go idle (1 s under 10% of a core, at most 10 minutes).
- D3D12: vertex, pixel, geometry, hull, domain, mesh, amplification and compute shaders (DXIL and DXBC) are built into pipelines on several threads
  (`--threads N`, default every hardware thread, at below-normal priority; the tool opts out of EcoQoS, which would keep a window-less process on efficiency cores). The root signature is the shader's own,
  else one of the game's (embedded in its shaders or serialized in its files; the runtime rejects one that
  does not cover the shader), else one made from the shader's bindings (its reflection, or its declarations when the reflection was
  stripped). A pixel shader is paired with a
  game vertex shader that feeds its inputs (a generated one for DXBC), with RGBA8 targets for float
  outputs and a 32-bit depth buffer; a vertex shader no pair used is built alone. A geometry shader is
  built with a game vertex shader that feeds its inputs (or a generated one), the topology of its input
  primitive and depth only; one the scan marks for stream output, or that writes no position, is built
  with a stream output declaration of all its stream 0 outputs in one buffer and no rasterized stream. A domain shader that writes the position is built with a hull shader of the
  same domain and control point count whose outputs and patch constants feed it, the vertex shader (or a
  generated one) feeding that hull shader and patch topology. On a GPU with mesh shaders, a
  mesh shader is built alone or, when it reads a payload, with an amplification shader writing one of the
  same size. Domain and mesh shaders take the first pixel shader they feed (its targets as above); with
  none, or when the driver refuses the pair, they are built depth only. On a GPU with ray tracing, a DXIL
  library becomes a complete collection, so the driver compiles its shaders now: a hit group per closest
  hit, any hit and intersection shader, the largest payload and attribute sizes its runtime data names,
  recursion depth 1, and the game's root signatures (global, then global with a local one, the 16 most used
  of each) until one is accepted; a library that declares its own configuration is tried alone first.
- Vulkan: compute shaders become pipelines whose descriptor and push constant layout is read from the
  SPIR-V itself. Each fragment shader is paired with a vertex shader whose outputs feed its inputs (same
  location and type), else with a generated one; a vertex shader no pair used is built alone, depth only.
  Each geometry shader (with its input primitive's topology), each tessellation evaluation shader with a
  control shader of the same domain whose per-vertex and per-patch outputs feed it (patches of its output
  vertex count) and each mesh shader (with a task shader writing a payload of the size it reads, when it
  reads one) is fed the same way and takes the first fragment shader its outputs feed, else depth only.
  Graphics pipelines get the layout of all their stages, vertex attributes packed in one binding, RGBA8
  targets for float outputs (32-bit integer formats otherwise), the input attachments a fragment shader
  reads (RGBA8, or 32-bit integer for integer subpass inputs), a 32-bit depth target, triangle lists and
  dynamic viewport and scissor. Specialization constants keep their default values. They join the pipeline
  recording (or start one) and are replayed into the prepared cache; mesh pipelines need a GPU with
  `VK_EXT_mesh_shader`, which the replay enables only for them.

The pipeline state is inferred, so a game that builds a shader with another state compiles it again. A
recording is exact; **Play and verify cache** (Vulkan) counts how many of the game's pipelines hit.

## Pipeline recording

### D3D12

`tessera_d3d12_capture.dll` records compute, graphics (pipeline state streams, including mesh, view
instancing and stream output) and ray tracing pipelines (`CreateStateObject`, `AddToStateObject`), for
devices created through `D3D12CreateDevice` or an Agility SDK factory from `D3D12GetInterface`.

Not in the app: a recording helps only from the second session, and the app keeps to what works on the
first play. By hand: copy the DLL next to the game as `d3d12.dll`, set `TESSERA_D3D12_CAPTURE`
to a new file, play, then run `--prepare-d3d12-capture`. Legacy graphics stream-output declarations are not
captured. This is a recording tool, not the D3D12 optimization layer (phase 6).

### Vulkan

Build with `-Vulkan`. For the game process, set `VK_LAYER_PATH` to the folder with the layer DLL and
manifest and add `VK_LAYER_TESSERA_telemetry` to `VK_INSTANCE_LAYERS`. The app does this for **Record
pipelines** and **Play and verify cache**; the variables it reads are listed below.

`tessera_vulkan_replay <recording> <new-cache>` rebuilds the pipelines on the same driver and adapter.
Preparation saves checkpoints scoped to the recording, game, driver and configuration, and resumes from
them; only a complete replay becomes the prepared cache. Dynamic rendering, graphics pipeline libraries
and extension-specific state are not captured yet. Cache hits prove reuse, not a stutter reduction; that
still needs frame-time measurements.

## Environment variables

| Variable | Read by | Effect |
|---|---|---|
| `TESSERA_DATA_DIR` | app, layer | Data folder instead of `%LOCALAPPDATA%\Tessera` (paths under 260 characters). |
| `TESSERA_OODLE_DLL` | app | Oodle DLL for Unreal builds that ship without a decoder. |
| `TESSERA_UNREAL_PAK_KEY_FILE` | app | AES key file for encrypted Unreal archives, instead of the key found in the executable. |
| `TESSERA_D3D12_CAPTURE` | D3D12 recorder | Output file of a D3D12 pipeline recording. |
| `TESSERA_VULKAN_TELEMETRY` | Vulkan layer | CSV with pipeline creation times, application-cache feedback and present intervals (QPC). |
| `TESSERA_VULKAN_PIPELINE_CAPTURE` | Vulkan layer | Records compute and graphics pipelines (SPIR-V, layouts, push and specialization constants, core state, render passes, Vulkan 1.2 binding flags, immutable samplers). |
| `TESSERA_VULKAN_COMPUTE_CAPTURE` | Vulkan layer | Same, compute pipelines only. |
| `TESSERA_VULKAN_CACHE_OUTPUT` | Vulkan layer | Saves a pipeline-cache snapshot at the first present, or at `TESSERA_VULKAN_CACHE_FRAME`; device teardown saves it if the checkpoint was missed. |
| `TESSERA_VULKAN_CACHE_INPUT` | Vulkan layer | Seeds that cache on a later launch, only for calls where the game passes no cache of its own. |
| `TESSERA_NO_STORES` | app | Lists only the added game folders, not Steam or Epic games. |
| `TESSERA_SELECT` | app | Preselects the first game whose name contains this text. |
| `TESSERA_TAB` | app | With `TESSERA_SELECT`: opens tab 0-4 (4 = Textures). |
| `TESSERA_SNAPSHOT` | app | Renders the window to this BMP after 6 s and quits (works with the screen locked). |
| `TESSERA_SNAPSHOT_H` | app | Window height for the snapshot (default 1400). |

The last four are for scripted screenshots: the README hero is a real limiter session of `d3d11_smoke`
in a sample library made of synthetic game folders.

## Testing

`build.ps1 -Test` runs the Rust unit tests (`cargo test`), the x64/x86 D3D11 smoke tests and the upscaler tests (each backend on D3D11 and under DXVK).
Focused scripts (they do not build; run `build.ps1` first):

| Script | Covers |
|---|---|
| `tests/run_smoke.ps1` | D3D11, DXGI and Vulkan layers (x64 and x86): hooks, budget, residency, limiter, warm-up |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe 1` (or `2`, `3`, `4`) | DLSS through NGX on D3D11 (1), FSR 3.1 (2), XeSS (3) or FSR 4 (4; FSR 3.1 where the card and DLLs have none, and it prints which ran) through the D3D12 bridge on this GPU, synthetic 1288x724 to 1920x1080 frames: every frame upscaled, mean colour kept, the last frame brighter so a late upscale fails (under DXVK also every request submitted by the Vulkan layer); exit 2 when the backend or its DLLs are not here. With `dxvk` after the number, the same through the Vulkan layer under DXVK; `build.ps1 -Test` runs it in `build\<host>\upvk-test` with DXVK's DLLs, the layer and a `tessera.ini` |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe layout` | The Unreal 4 view buffer rows (`src/dll/view_layout.h`) found in two synthetic frames: at the 4.18 rows with the camera cut row, shifted by 8 rows without it, and not found where the jitter stands still, where its zw is not the last frame's xy, or from an earlier size pair with no jitter. Run by `build.ps1 -Test`. |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe find` | Any engine's TAA pass by its history loop (`src/dll/taa_find.h`) in 4 synthetic frames of 3000+ draws: ping-pong history, a history copied at the pass's end or early in the next frame, and not a pooled target written before its read or a texture another shader wrote. Run by `build.ps1 -Test`. |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe jitter` | The jitter in a pass's constants (`src/dll/jitter_find.h`) over 128 synthetic frames: a Halton 16 jitter in clip space, its last-frame copy, a Halton 8 jitter in UV, and a random dither (found, not periodic) among time, camera and constant values. Run by `build.ps1 -Test`. |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe motion` | The velocity encoding (`src/dll/motion_find.h`) on synthetic frames: the vote and three encodings (Unreal-like UNORM 2x UV, float UV, float NDC). Run by `build.ps1 -Test`. |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe any` | Q5 step 4 (`src/dll/any_find.h`): the vote on synthetic sums, then the probe on synthetic frames (a Unity-like case: float UV velocity, jitter in UV with y flipped, reversed Z, which must give that jitter sign and replace; an Unreal-like case: UNORM velocity written only in a block while the camera moves, standard depth, which must not) and the velocity's conversion to pixels for both. On WARP where there is no GPU. Run by `build.ps1 -Test`. |
| `build\<host>\x64\tests\upscale12\upscale12_test.exe rcas` | The sharpening after the upscalers (`src/dll/rcas.h`) on a synthetic FP16 HDR image, at 1 % and 100 %: a flat area stays as it was, a step (0.2 to 4.0) gains contrast, no pixel goes past its five pixels' range by more than half of it (tone-mapped), lone highlights (2 and 10 over 1) stay below twice their value plus one, a red-blue edge keeps each pixel's colour, 1 % changes less than 100 %, nothing is NaN or infinite. Run by `build.ps1 -Test`. |
| `tests/run_phase4.ps1` | Prediction, dedup and I/O prefetch |
| `tests/run_quality.ps1` | Mip feedback and BC7/BC6H recompression (needs `-Quality`) |
| `tests/run_vulkan_replay.ps1` | Vulkan recording and replay (needs `-Vulkan`) |
| `tests/limiter_sim/run.sh` | Limiter core on a virtual clock against synthetic loads; any host with clang (`sh tests/limiter_sim/run.sh [limiter.cpp] [frames] [seeds]`) |

CI builds and tests every push on Windows Server 2022 and cross-builds on Ubuntu 24.04, with the toolchain
and build trees cached. Its GPU is the Microsoft Basic Render Driver (no dedicated VRAM), so the smoke test
skips the VRAM checks there and the Vulkan parts are not built.

The D3D12 warm-up test loads the toolchain's WARP (copied to `WARP\` next to it) for mesh shaders; with
the system WARP and no mesh shader (or ray tracing) support it skips the mesh pipelines (or the ray
tracing collections). Its DXIL shaders
(`tests/shaders/*.hlsl`) are compiled ahead into `tests/dxil_shaders.h` by
`powershell -File tools/dxil_shaders.ps1` (the toolchain's DXC); the build needs no DXC.
