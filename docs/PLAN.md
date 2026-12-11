# Tessera — full plan

Design document: goal, architecture, the optimization catalogue, the roadmap with its current status and
what is left. Usage of each option is in [GUIDE.md](GUIDE.md). Whenever something is measured and turns
out different from what is written here, update this file.

---

## 1. Goal

Let GPUs with limited VRAM run games that are heavy on video memory, and remove stutter in general:

- **Memory:** bring VRAM use down close to the real *working set* (e.g. FF7 Remake in the sewers, from
  ~11 GB to a realistic 7–8 GB; 6 GB in the best case), with no perceptible quality loss.
- **Zero stutters** from: running out of VRAM, shader/PSO compilation and (as far as possible) traversal.
- **Zero pop-in** (guaranteed in D3D11; imperceptible in D3D12).
- Everything generic: **no manual per-game work**. At most, per-engine rules (UE, Unity, …).

### Physical limit to keep in mind

The minimum "invisible" VRAM is the working set: textures actually seen + render targets + geometry/BVH.
Below that there is either quality loss or pop-in. Tessera must **measure and show** that minimum per game/area.

The savings come from memory that is **resident but unused** (streaming pools full of off-screen textures),
VRAM taken by other processes, duplicates and uncompressed textures.

---

## 2. Architecture

```
┌──────────────────────────┐    files     ┌───────────────────────────────┐
│ tessera.exe (preparation)│ ───────────▶ │ tessera layer (inside game)   │
│ - detects game/API/engine│   caches     │ - d3d11/d3d12/dxgi proxy      │
│ - processes session logs │ ◀─────────── │ - vtable patching             │
│ - runs the helper tools  │   logs       │ - memory, pacing, prefetch    │
└──────────┬───────────────┘              └───────────────────────────────┘
           │ separate processes
           ▼
  tessera_warm.exe (shader warming, copied under the game's exe name)
  DXBC instrumentation in the preparation app
  tessera_texcomp.exe (BC7/BC6H + FLIP)         [optional]
  tessera_d3d12_capture.dll (pipeline recorder + offline replay)
  Vulkan recording layer + tessera_vulkan_replay [optional, recording and replay only]
```

Stack: the layer and the GPU tools are C++20 (CMake + Ninja, clang-cl with ThinLTO, toolchain in `.toolchain/`). The preparation app is Rust
(`crates/core` for the logic, `crates/app` with a Slint UI). Binary formats: the C headers in
`include/tessera` are the source of truth, mirrored in Rust.

### Usage cycle

1. The user opens Tessera → "Prepare". The app:
   - detects the API (exe imports), engine, anti-cheat (refuses), exe hash and driver version (invalidates caches);
   - processes the previous session's logs (shaders, textures, co-occurrence, I/O);
   - warms shaders out of process; installs the DLL (chaining any existing one). From here on the app does not act on the game: it may stay open (or launch a recording session with its layer set up beforehand and wait for it to exit), but it never touches the running process, and installs or removes the layer only while the game is closed.
2. The user launches the game normally (Steam, etc.).
3. The DLL: opens caches by memory-mapping → creates the real device and patches vtables → detects features
   and components (Reflex, frame gen, own streaming, other layers) → preallocates the tile pool.
4. During play: hooks only do work on resource creation; per-frame work in `Present`;
   prefetch thread with low I/O priority.
5. On exit: writes the logs. Nothing stays running.

### DLL installation and chaining

- D3D11 → `d3d11.dll` proxy (or `dxgi.dll`). D3D12 → `d3d12.dll` proxy (a `dxgi.dll` only sees the device through
  the swapchain and may miss resources created earlier).
- If a DLL with the same name already exists (ReShade, DXVK, Special K, OptiScaler):
  rename it to `<name>.next.dll` and load it as the next layer (`next=` in `tessera.ini`).
  Uninstalling restores the original name.
- Patch the vtables of the **real implementation** (obtained when the proxy creates the device), not of wrappers
  such as Streamline (`sl.interposer.dll`).
- Agility SDK: vtable patching works; confirm that the objects patched are the ones the game actually receives.

---

## 3. Optimization catalogue

Format: **realistic** (first version) → **potential** (full version).

### Memory (M)

- **M1 Adjusted budget** — hooks on `DXGI_ADAPTER_DESC::DedicatedVideoMemory` and `QueryVideoMemoryInfo`
  → also NVAPI/AGS; automatic honest mode for games with good streaming (reports the real figure minus what
  Tessera uses).
- **M2 Residency priorities** — D3D11 `SetEvictionPriority`, D3D12 `SetResidencyPriority`: render targets
  and buffers at maximum → dynamic LRU priorities. Off by default (`residency=0`): on NVIDIA driver 621.14
  `SetEvictionPriority` hangs the GPU or crashes FF7R (7/7 runs) — never call it on that driver.
- **M3 Tile pool + tiled/reserved textures** — D3D11.2 tiled resources for read-only textures
  (requested as `IMMUTABLE` → created `DEFAULT`, upload done by Tessera); D3D12 reserved resources
  for committed textures → D3D12 heaps holding only textures, backed virtually. Aliased heaps
  or render targets: never touch.
- **M4 LRU residency under pressure** — while everything fits the budget, do nothing; when it gets tight,
  `SetResourceMinLOD`/`ResourceMinLODClamp` first and only then free the tiles of the largest mip of the
  coldest textures → gradual removal, one mip at a time, with hysteresis.
- **M5 Pop-in-free restore** — removed mips kept in STAGING textures (GPU-readable RAM);
  D3D11: in the bind hook (`*SetShaderResources`), copy the mip **before the draw** (the GPU executes in order);
  cap of synchronous MB per frame (e.g. 32 MB); deferred contexts: restore before `ExecuteCommandList`.
  D3D12: own copy queue + `ID3D12CommandQueue::Wait` before the game's `ExecuteCommandLists`.
  Game writes to managed textures (`UpdateSubresource`, `CopySubresourceRegion`, `GenerateMips`)
  require mapping the tiles first (Tier 2 drops writes to unmapped tiles).
- **M6 Mip feedback** — instrument shaders to record (texture index, requested mip):
  DXBC in D3D11 (simple format, known checksum) → DXIL in D3D12 (DXC, re-sign with `dxil.dll`),
  aggregated per wave. Done during preparation; new shaders pass through uninstrumented.
- **M7 Prediction** — material sets (textures bound together) → learned co-occurrence graph
  + mip margin self-tuned by "late updates".
- **M8 Deduplication** — `IMMUTABLE` textures with the same hash share the object (`AddRef`)
  → copy-on-write for `DEFAULT`.
- **M9 Quality-checked recompression** — RGBA8 → BC7, RGBA16F → BC6H, read-only textures only,
  only if FLIP confirms it is imperceptible; done offline in the app, applied by hash at creation; hooks on `GetDesc`
  and `CreateShaderResourceView` to lie about the format (incl. sRGB) → D3D12 with descriptor swapping.
  Never recompress NTC outputs or unrecognised formats.
- **M10 RAM budget** — removed mips go to RAM: fixed cap → dynamic + LZ4 of the mips in RAM.
- **M11 Working-set meter** — measures the invisible minimum per area → suggests the ideal budget per game.
- **R1 Render target reuse** — big render targets the game releases are kept (fixed cap) and handed back
  on the next create with the same descriptor; avoids free+alloc close to the budget. On by default in Unreal games, set by the app at install
  (`rt_recycle`). Runs below tiled tier 2; no `SetEvictionPriority`. FF7R at 4K: hitches
  >50 ms/min 8.0 → 1.5.

### Shaders (S) — goal: full coverage without the player having to record

Measure cache reuse per shader stage and pipeline on the tested GPU and driver. Verify which root signature and render state changes require compilation.

- **S1 Exhaustive bytecode search** — every file of the install, including the exe and DLLs;
  try zlib, zstd, LZ4, Oodle, Brotli on compressed blocks; validate DXBC/DXIL containers. Encrypted
  archives need a key: Unreal AES keys are found in the executable; the app no longer asks for a key file.
- **S2 Engine PSO caches** — Unreal: `.stable.upipelinecache` (packed inside IoStore containers),
  with full PSO descriptions recorded by the developers. Tessera's own format aligned with
  **SODB** (Advanced Shader Delivery, SQLite, public Microsoft specification).
- **S3 Root signatures** — embedded (RTS0) → exact; serialised blobs in files/exe; per-engine rules
  **automatic capture at startup**: the app launches the game up to the
  menu, the DLL records root signatures and global PSOs, the app closes it. Bindless engines have few root
  signatures → cross them with every shader.
- **S4 Valid pipelines** — NVIDIA: each stage in any valid pipeline (pair by signatures,
  "per-stage coverage"). AMD: VS compiled according to the PS and the state → generate likely format variants.
- **S5 Out-of-process warming** — `tessera_warm.exe` copied under the game's exe name (the cache is
  keyed by the exe name). In-process fallback at startup when the key does not match
  (AMD profiles that swap the key, devices created through AGS). D3D11 (NVIDIA): draw into a 1×1 target with
  zero-count indirect arguments. Never kill the warming process midway; never run it at the
  same time as the game; relaunch isolating suspect items if the device is removed.
- **S6 Self-correction** — the DLL passively records the leftover compilations during normal play;
  the next preparation compiles them. **Coverage meter** in the app (found / compiled / failed).
- **S7 Driver cache** — check that it is set to unlimited (NVIDIA); respect the 16 GiB limit on AMD;
  recompile after a driver update.
- Impossible without running the game: shaders compiled at runtime from HLSL, ray tracing on AMD (only
  exact repeats), encrypted archives without a key, view instancing on NVIDIA.

### Streaming and I/O (I)

- **I1 Read log** — hooks on `CreateFileW`/`ReadFile`, only in the learning session.
- **I2 List prefetch** — thread in the DLL with low I/O priority → bounded by available RAM.
- **I3 Predictive prefetch** — link reads to the texture graph.
- **I4 Instant allocations** — creating a texture = virtual resource + tiles from the preallocated pool.
- **I5 Split upload** — small mips first; full mip in parts.

### Engine (U) — Unreal console variables without calling the engine

- **U1 UE4/UE5 cvars** — the app finds offline, in the executable, the value slot of each cvar (decoded
  registration, int/float/bool type) and writes `ue_image` + `cvar.<name>=<value> <type> <form> <rva>` into
  `tessera.ini`. The DLL checks the build and every slot (VirtualQuery, vtable, pointer), only writes values and
  restores them once a second in `Present`. Rule: writes only, never calls into the engine, scan always
  offline. Cvars read only at startup do not work (the write happens after the first device). Profile
  `ue_streaming` (pool from the VRAM budget, 3 textures/frame) and test variants in the ini
  (`ue_drs_off`, `ue_rt_grow`, `ue_pool_vram`, `ue_shaders_on_load`, `ue_load_limits`), all off by
  default until an A/B shows a gain.

### Pacing and system (P) — all at process level only

- **P1 Precise limiter** — high-resolution timer + final busy-wait. The core (`limiter.cpp`) has no graphics
  API dependency. Default low-latency mode: after a present, hold the next frame's start until the target
  minus the predicted work (p90 of the last 32 frames, stutters excluded) minus an adaptive margin, then align
  the present to the target. After a late frame the cadence restarts from its release (no catch-up burst).
  Modes 0 (wait before `Present`) and 2 (front edge only) stay selectable. When the user sets a cap, it is in
  charge: no other limiter takes precedence (see P6).
- **P2 Flip model + tearing** for D3D11 in borderless windows: convert blit swapchains (`DISCARD` →
  `FLIP_DISCARD`, `SEQUENTIAL` → `FLIP_SEQUENTIAL`, at least 2 buffers) and, with VRR, `ALLOW_TEARING` at
  `SyncInterval 0`. Windowed only, game swapchains only (C3). Exclude: MSAA back buffers,
  sRGB/flip-unsupported formats, child/GDI windows. Keep the flag on `ResizeBuffers`; no tearing in exclusive
  fullscreen. Flip unbinds the back buffer from the OM on every `Present`: restore the game's render targets
  after `Present`. Off by default until validated in real games.
- **P3 Frame latency** — `SetMaximumFrameLatency`, waitable object.
- **P4 CPU sets** — the thread that calls `Present` on P-cores (hybrid CPUs).
- **P8 Core partition** — a console's dedicated cores inside the game process: the presenting thread and
  up to two busy threads of the game's own modules (found at run time by their CPU time) each get a physical
  performance core with its hyper-threading sibling, the rest of the process the other CPUs. Off by default
  (`core_partition`); bench under full CPU load: missed intervals 135-150 -> 2-6 of 475, unchanged without load.
- **P5 Process** — timer resolution, EcoQoS off (`SetProcessInformation`), moderate priority.
- **P7 Console clock** — a console's locked frame rate on PC: (a) the game's `QueryPerformanceCounter`
  (import table of the exe and its engine module, never middleware) gets an offset set at each frame start
  the limiter releases, so that start reads its present target minus two intervals: the game's frame time
  equals its time on screen, not the jitter of when it started. Monotonic per thread, within three intervals
  of real time; off when another tool wraps the clock.
  (b) An elastic queue (frames running one or two ahead of a fixed-cadence present queue, each given the
  clock of its blank) was built and dropped on 2026-12-07: DXGI's queue cannot hold it at a cap below the
  refresh rate. On the author's PC (RTX 4060, 240 Hz, independent flip) a present with sync interval 1, 2
  or 4 every ~8.5 ms is shown every 8.33 ms, ~2.5 ms after the present (`--limiter-display` with
  `TESSERA_DISPLAY_SYNC`): the interval does not hold a frame n blanks, the screen follows the presents.
  Running ahead would need the layer's own frame queue and present thread (copies of the game's back
  buffers, presents from another thread): not done (cost, other modules' swap chain use). At a cap equal
  to the refresh rate the plain V-Sync queue already behaves this way.
- **P6 No back-off** — by the author's decision, a cap the user turned on never yields: not to Reflex or
  NVAPI sleep intervals, `VK_NV_low_latency2`, frame generation runtimes, RTSS or the NVIDIA limiter.

### Diagnostics (D)

- **D1** Frame times (QPC per outermost `Present`) + API events, always on and cheap.
- **D2** Stutter report by cause, built in the app: shaders, resource creation, VRAM over budget,
  I/O, pacing, game logic.
- **D3** Optional system test, in the app, outside the game: DPC, disk, throttling.
- **D4** Stats in the RTSS OSD (`rtss_osd`, optional).
- **D5** Frame trace (`frame_trace`, on): per frame the frame start, present, GPU finish (D3D11/D3D12
  fence) and refresh rate; the app draws on-screen (estimated), CPU (what RTSS shows) and animation
  error lines and counts the stutters a CPU graph misses. Built 2026-12-05; the screen estimate is not
  yet checked against PresentMon on a game.
- **D6** Own on-screen display (`osd`, off; the author asked for one cheaper than RTSS's): FPS, frame
  time and a frame time graph drawn on the CPU and copied into the frame before the present (one GPU
  copy, no shaders, never a wait), D3D11/D3D12/Vulkan, Shift+F12 toggle. Built 2026-12-05; smoke checks
  the box in the presented image on all three APIs; not yet tried in a game.

### Upscalers (Q) — added 2026-12-08 at the author's request

DLSS 4, FSR 3.1, FSR 4 and current XeSS in every game that can take them, chosen per game **in the app before
launch** (no in-game menu, no ReShade, no add-on framework). Opt-in per game: it changes the image by
design, the one exception to "invisible". Never in anti-cheat games (the app only reads files there).

- **Q1 Games that ship an upscaler:** the app swaps the game's own DLLs for the bundled current ones
  (`nvngx_dlss.dll`; FSR 3.1's `amd_fidelityfx_dx12.dll`/`amd_fidelityfx_vk.dll`; `libxess.dll`,
  `libxess_dx11.dll`), keeping the originals beside them (`*.tessera-orig`) and restoring them on
  uninstall. FSR 2.x/3.0 are linked into the executable and cannot be swapped (shown, not touched).
  DLSS preset (K, M, …) and scaling from the game's NVIDIA driver profile (DRS
  `NGX_DLSS_SR_OVERRIDE*`), written by the app like the frame limit already is. Bundled DLLs are
  pinned downloads in `tools/toolchain.*` (DLSS and XeSS SDK licenses allow redistribution).
- **Q2 Games with TAA only:** the layer replaces the engine's TAA resolve with the chosen upscaler.
  Per engine, never per game: the TAA pass is recognised by the hashes of the engine's TAA shaders,
  which the app takes from the game's shader scan by their type name (`FPostProcessTemporalAAPS*`), and
  checked by its bindings and formats before each use; its inputs (scene colour, depth, velocity, jitter from the view constants)
  feed the upscaler, which writes the TAA output and the TAA draw is skipped. Unreal 4/5 first (FF7
  Remake): the render resolution comes from a cvar the U1 machinery already writes (`r.ScreenPercentage`);
  from UE 4.19 the upsampling TAA path (`r.TemporalAA.Upsampling`) gives the full-size output, while
  4.18 (FF7 Remake) runs TAA at render size and upscales in a later pass, which the layer then reduces
  to a copy of the upscaler's output. Other engines later, each with its own rule.
- **Q3 Backends:** NGX (D3D11, D3D12, Vulkan; under DXVK the Vulkan path on DXVK's own device through
  its interop interfaces, since NGX D3D11 does not accept DXVK's device on Windows), XeSS SDK
  (D3D12/Vulkan) and FidelityFX FSR 3.1 (D3D12/Vulkan). D3D11 games reach both through a D3D12 bridge
  (a D3D12 device on the game's adapter, shared textures, a shared fence, GPU waits only): XeSS's own
  D3D11 path runs on Intel Arc only, and FSR 3.1 has none. Loaded at runtime only when the game's
  setting asks for them. Wrapper code is reused from OptiScaler
  (GPL-3.0, compatible) where it fits; Luma (no licence file) is studied, not copied. FSR 4 (`upscaler=4`) through the same
  loader: the newest 4.x version it offers on the device (official FP8 on Radeon RX 9000), or a
  player's own upscaler DLL (INT8, never shipped) in the cache's `fsr4` folder; FSR 3.1 otherwise.
- **Q4 Sharpening:** one RCAS pass of the layer after any upscaler (`upscaler_sharpness`), on
  luminance with RCAS's noise term and HDR-safe limits, so it looks alike across DLSS (which has none of
  its own), FSR (its own left off) and XeSS.
- **Q5 Anti-aliasing in any engine (planned 2026-12-10):** DLAA, FSR and XeSS at native resolution in
  place of any D3D11 game's TAA, with no per-engine rule; upscaling below native stays per engine (Q2)
  and comes after Q5 is as general as it gets. At native size nothing after the TAA pass changes, so
  only the pass and its inputs must be understood. Each step is diagnostics first (a probe that logs,
  changes nothing), then the replacement, which backs off wherever a check fails:
  1. *The pass:* a TAA resolve is the one full-screen pass that reads, as an SRV, the target it wrote in
     an earlier frame (history ping-pong, or a copy of its output); found by that loop across frames,
     for draws and compute dispatches, at the swap chain's aspect. Its inputs: the current colour (the
     same size, written this frame), depth (a depth format), velocity (two channels, render size).
  2. *The jitter:* in the pass's constant buffers (read back like the view rows, view_layout.h): a pair
     under half a pixel that changes every frame with a mean near zero, alone or as a projection
     matrix's offset terms; checked over 32+ frames.
  3. *Motion vectors:* the velocity texture's encoding (UV, NDC or pixels; sign; Y flip; UNORM bias)
     found from the images, not the engine: each candidate warps the previous frame's colour onto this
     one, and the one with the clearly lowest error, against no motion, wins (a compute pass during the
     first frames with movement). Camera cuts: a jump of that error resets the history. Without a
     velocity texture the game keeps its TAA (camera-only motion ghosts moving objects).
  4. *Replacement:* the upscaler at 1:1 writes the pass's target; the game's TAA draw is skipped.
  Needs non-Unreal-4 D3D11 games with TAA and no upscaler of their own (Unity, own engines).
  Status 2026-12-11: steps 1-2 built as `taa_find=1` (`taa_find.h`, `jitter_find.h`) and checked.
  FF7 Remake (Unreal 4.18): the known TAA shader found with its inputs, the jitter at b1 row 118 xy (clip
  space, period 16) with its last-frame copy in zw; two other temporal passes found, which the output-
  equals-history-format rule leaves out. Sonic P-06 (Unity, under DXVK): the TAA pass (output and history
  as two targets; colour, history, depth, R16G16 velocity) and its jitter at b0 floats 120-121 (UV, period
  8). Sekiro records its whole frame in deferred contexts (no draw on the immediate one): Q5 needs
  deferred-context support there, the replacement a split of the command list at the TAA draw. Step 1
  now follows deferred contexts (2026-12-11, built, not yet run in Sekiro): each context's passes are
  kept with its command list and fed to the finder in execution order; steps 2-4 stay immediate-only.
  Step 3 built as the motion probe (`motion_find.h`, logs `taa motion:`) and checked on synthetic frames
  (`upscale12_test motion`): the correct encoding's error is about 0.04 of no motion's, the next best 0.55
  or more. Not yet run in a game: expected FF7 Remake "2x UV x- y+" (Unreal 4's (enc - 0.5) * 4 clip
  space); P-06 unknown. Step 4 built as `taa_any=1` (`any_find.h`, in a game without TAA hashes): after
  steps 2-3, a probe of its own settles from the images the jitter's sign and scale (J such that the colour
  at p shows the history at p + motion - J, the convention the Unreal 4 path passes), the depth's direction
  (reversed Z, or standard: the upscalers are then made without their inverted-depth flag) and whether the velocity covers the camera (Unreal 4's does not: it stays on
  its own path); the pass is replaced only when all hold and it runs once a frame. The jitter is read on
  the CPU as the game writes its buffer (Map or UpdateSubresource), the velocity converted to pixels, the
  upscaler run at native size and copied into every target of the pass. Built and checked on synthetic
  frames (`upscale12_test any`: the vote, a Unity-like and an Unreal-like probe, the velocity
  conversion); not yet run in a game. Next: step 3 in FF7 Remake and P-06, then `taa_any` in P-06; camera cuts (an error jump) once a
  game shows the ghosting they leave.

### Infrastructure and coexistence (C)

- **C1** Proxy DLL, API detection, clean install/uninstall.
- **C2** Chaining of existing DLLs.
- **C3** Per-module exclusion (return address + `GetModuleHandleEx` at resource creation).
- **C4** Feature detection (`CheckFeatureSupport`) and per-module degradation.
- **C5** Safe mode (crash counter).
- **C6** Cache invalidation by exe hash and driver version.
- **C7** Anti-cheat detection → refuse.
- **C8** Detection of the game's own streaming / NTC → back off on those resources and on the budget.

---

## 4. Out-of-reach problems (warn only)

Antivirus scanning files, third-party overlays, background tasks, exhausted system RAM and pagefile,
driver DPCs, throttling, unstable overclocks/XMP, slow SSD, very high mouse polling,
garbage collection, game logic spikes, DRM, the CPU side of traversal.

---

## 5. Roadmap

| Phase | Includes | Exit criterion |
|---|---|---|
| 0. Foundations | C1, C2, C5, C6, C7, D1 (D3D11) | Game runs the same, cost < 1% |
| 1. Safe wins | M1, M2, P1–P3, P5, P6, S7, basic D2 | Better pacing, no regressions |
| 2. Shaders | S1, S2, S5 (D3D11 NVIDIA + D3D12), S6 + meter | Already in the 1st session: compilation stutters and pop-in from uncompiled PSOs at or near zero (only the impossible cases of section S); zero in the 2nd |
| 3. D3D11 memory | M3, M4, M5, M10, M11, C3, C4 | VRAM going down, zero late restores |
| 4. Prediction and I/O | M7, M8, I1–I5, P4 | Fewer traversal stutters, pop-in ~0 |
| 5. Fine quality | M6 (DXBC), M9 | Extra savings with no FLIP difference |
| 6. D3D12 | M1/M2/P/S → M3/M4 committed → C8 → M6 (DXIL) → M7; S3 startup capture | FF7 Remake: VRAM going down, zero PSO stutters |
| 7. Expansion | D3, D4, M9 in D3D12, virtual heaps, AMD (S4) | Works with popular mods/overlays |
| Q. Upscalers | Q1 (DLL swap + DLSS preset), then Q2 Unreal + Q3 DLSS, FSR 3.1, FSR 4, XeSS in D3D11/DXVK, Q4 sharpening | Q1: a DLSS game runs the bundled DLSS with the preset set in the app. Q2: FF7 Remake with DLSS on D3D11 and on DXVK, no TAA, no ReShade |

Test games: a VRAM-heavy D3D11 game (phases 0–5) — FF7 Remake forced to D3D11 with `-dx11` so far;
FF7 Remake (D3D12) in phase 6.

### Status (2026-12-09)

Phases 0-5 were built side by side in D3D11 (the author asked to start the optimizations before the
phase 0 gate was formally closed), with pipeline recording for D3D12 and Vulkan and upscalers added
after. Everything below is on `master`; how to turn each preview on: [GUIDE.md](GUIDE.md).

**Done (D3D11 layer, x64 and x86):**
- Phase 0: proxy with chaining, safe mode, session recording; the app (Rust + Slint) finds games (Steam,
  Epic, folders, recompiled games), detects API, engine and anti-cheat, installs and uninstalls. 32-bit
  D3D11 games have their own layer and warm-up. Overhead: `tools/measure_overhead.ps1`.
- Phase 1: M1 budget hooks, M2 (off), P1-P3, P5, P6, S7, basic D2.
- Phase 2: S1 shader extraction across engines (Unreal PAK/IoStore up to UE 5.8 with the AES key from the
  executable, Unity, Godot 3/4, recompiled games), S5 warm-up (`tessera_warm.exe`, never kills, pairs
  pixel with vertex shaders), S6, coverage meter, NVIDIA cache status and clearing. Pregame pipelines
  without a recording: D3D12 builds every scanned shader kind with the game's root signatures, Vulkan
  builds compute, graphics, tessellation and mesh pipelines (8 of 8 kinds replayed on lavapipe); whether
  inferred state hits the driver cache needs a game test. Warm-up 78-108 -> 155-183 pipelines/s
  (i7-13700F, RTX 4060: EcoQoS off, every thread, below-normal priority).
- Phases 3-5 (off by default, except P4): mip residency (tiled tier 2), M11 working-set meter (on), C3,
  deferred contexts; P4, M8 dedup, I1-I5 prefetch and throttled uploads, M7 prediction; M6 DXBC mip
  feedback, M9 BC7/BC6H recompression checked with FLIP (`tessera_texcomp.exe`, GPU encoder: 2048² 554 s
  on the CPU -> 3.1-3.5 s).
- Extra: R1 render target reuse, U1 Unreal cvars (value writes only; test variants), A/B harness
  `tools/global_test.ps1`. Anti-cheat games: never the layer; Epic games and encrypted executables read
  from the game's own log; a large Epic Unreal game scans 349,244 shaders without its AES key; on NVIDIA
  a driver-profile frame limiter.
- App: one window (game list, header, Session / Shaders / Settings / Textures / Files tabs). D3D12 games get
  `dxgi.dll` (limiter, P5/P6, session recording), Vulkan-only games `vulkan-1.dll`; proxy exports checked
  against Windows 20348 and 26100 and the Khronos loader.
- Live settings (2026-12-10, the author's request): the app saves while the game runs (a new file renamed over
  tessera.ini) and a thread of the layer re-reads it; the limiter, the OSD, the upscaler (made again at a
  Present), its preset and sharpening, and the Unreal variables change at once, the rest at the next start.
  Smoke: a bench at 60 FPS switched to 30 by a save mid-run follows at once. The upscaler switch is not yet
  played in a game.

**Frame limiter (P1, all APIs):** mode 0 (wait before the present; default) and low-latency mode 1
(bench at 60 FPS: mean latency 16.5 -> 10.8 ms, cadence p99 1.4 ms, no misses). FF7R (D3D11, 60 FPS at
240 Hz, PresentMon, animation error over 2 ms): old limiter 25%, the game's cap 30%, RTSS 3.6%, Tessera
locked to the blanks 2.1% (present-to-display p50/p99 1.92/2.89 ms, RTSS 2.17/5.19). Defaults on:
`limiter_gpu` (GPU-completion hold) and `limiter_vblank`; injected Reflex (`limiter_reflex`) is off, as the
limiter already holds the frame start (FF7R: p90 22.8 ms on against 18.7 off). Off and simulated: VRR caps, TPAUSE/MWAITX spin, `limiter_game_sleep` with frame generation
pairing (2x at 120: 38.1 -> 26.3 ms), scan line sync (tear in the picture 96% -> 4.5% at 60 Hz).

**Pipeline recording (towards phase 6):** D3D12 capture DLL (compute, graphics, ray tracing; format v3
with the game build) and offline replay that resumes past a driver crash; optional Vulkan layer and
`tessera_vulkan_replay` for recompiled games. App: **Record pipelines**, **Import pipeline recording**,
**Play and verify cache**.

**Build and CI:** one build path (clang-cl + ThinLTO, in-repo toolchain, no Visual Studio), Windows and
Linux hosts; ThinLTO made the CPU texture encoder ~23% faster than MSVC `/O2`. CI on every push
(`build.ps1 -Test` on Windows Server 2022, `build.sh` on Ubuntu 24.04, cached: docs-only 2m45 / 36 s).
`tessera.exe` needs the Visual C++ Redistributable (Skia is `/MD`).

**Upscalers (Q):**
- Q1: the app swaps a game's DLSS/XeSS/FSR DLLs and writes the DLSS preset in the driver profile.
- Q2 + Q3 in FF7R (Unreal 4.18, D3D11, RTX 4060): DLSS, FSR 3.1 and XeSS replace the TAA pass, on D3D11
  (NGX; a D3D12 bridge with shared textures and fence, GPU waits only) and under DXVK (their Vulkan
  backends on DXVK's device, recorded by the Vulkan layer right after DXVK's submit; no per-frame CPU
  waits; 8 dropped requests in a row give the game its TAA back). Below 100% the post chain runs at
  render size on a scaled-down copy and the tone mapping is repeated at output size; textures get a LOD
  bias of log2(scale). Played 2026-12-09 at 67% (1288x724 to 1920x1080): all six work, no frame left to
  the game in steady play; GPU ms per frame D3D11 / DXVK: DLSS (K) 1.20 / 1.26, FSR 1.05 / 0.89, XeSS
  1.49 / 1.45. `upscale12_test` runs each backend on the GPU in `build.ps1 -Test`.
- FSR 4 (`upscaler=4`, built 2026-12-09): the FidelityFX loader's newest 4.x version on the device
  (official FP8 on Radeon RX 9000) or a player's own INT8 upscaler DLL, never shipped; FSR 3.1 otherwise
  and under DXVK. On the RTX 4060 the loader offers 3.1.6 and 2.3.4 only, so the test falls back and
  passes; a player's DLL is confirmed to be the one the loader uses.
- Sharpening for every upscaler (`upscaler_sharpness`, app slider, built 2026-12-09): RCAS on luminance
  with its noise term and HDR-safe limits; `upscale12_test rcas` checks flat areas, edges, lone
  highlights (no blow-up) and colour (no fringes).
- Grain on dithered hair at 67% is the same with all three upscalers (DLAA at 100% has none): it comes
  from the inputs. Preset M lessens it; 32 or 17 jitter phases and the jitter's shape (near uniform) do not.

**Stutter autopsy, FF7R (2026-12-09; DLSS M at 67%, 80 FPS cap, ETW + PresentMon):** 96-99% of frames
reach the screen on the 12.5 ms cadence. Causes of the rest:
- Load-in: the driver creating ~15,000 resources at once (D3D11 418 ms, DXVK 138 ms).
- DXVK over the VRAM budget (peak 7104 of 6986 MB): the game itself sets `r.Streaming.PoolSize` 4000
  during loads; with the app's 2300 MB pool the whole-process freezes at 33-35 s fell from 220 to 92 ms,
  no pop-in. The ini had lacked the pool line because the profile writes none below 6 GB of budget.
- ~80% of small late frames: the game thread over 12.5 ms (actor tick, animation, PhysX, async loading),
  on P-cores. `ue_load_limits` showed no measurable gain; `ue_async_ticks` and `ue_parallel_anim` are
  ready to measure. A lower cap hides them but is not a fix (author's decision).
- ~20% (D3D11 only): one refresh late with the CPU on time: the GPU is saturated there (PresentMon GPU
  busy 12.74 ms mean at a 12.5 ms interval), not the limiter. Under DXVK PresentMon reports 5.6 ms, which
  needs checking with `gpu_pass_profile` (the Vulkan layer presents from its own queue).
- Ruled out: `console_clock`, DirectInput.

**Findings that shape the next steps (FF7R, D3D11, RTX 4060, NVIDIA 621.14):**
- FF7R requests feature level 11_0 (tiled tier 1; 11_1 reports tier 2), creates `DEFAULT` textures, not
  `IMMUTABLE`, and peaked at 6044 of 6763 MiB: phases 3-5 are not proven there.
- `SetEvictionPriority` crashes or hangs the driver (M2 7/7 runs, an earlier R1 version 3/4).
- `ue_streaming` at a 60 cap: 47.8 / 51.5 -> 59.8 / 59.8 displayed FPS, p99 26.5 / 25.4 -> 23.2 / 23.1 ms.
  R1 cut >50 ms hitches from 8.0 to 1.5 per minute.

**What is left (in order):**
1. FF7R stutters: A/B `ue_async_ticks` and `ue_parallel_anim` (2 runs each); a D3D11 session with
   `gpu_pass_profile` to see how much of the saturated GPU frame is the layer's own work and DXVK's real
   GPU time; a streaming pool for 4-6 GB budgets (today the game keeps its own, 4000 MB during loads).
2. Upscalers: play the sharpening and FSR 4 (an RDNA4 card or a player's INT8 DLL); the last missed
   full-size frames (~1 in 600-1000); a second Unreal 4 game, to see the view buffer rows found from the
   buffer (built 2026-12-10, `view_layout.h`) at work away from 4.18 and learn its camera cut row; then
   Q5 (anti-aliasing in any engine, steps 1-4), and only after it upscaling per engine (Unity first);
   native Vulkan games need a game and a TAA rule per engine.
3. Shaders, towards a first session without compilation stutter: measure how many D3D12 and Vulkan
   pipelines the pregame build hits (**Play and verify cache**), per vendor, and which inferred state
   changes the driver's key; exact states from Unreal `.upipelinecache` (S2) and Unity variant
   collections. Unbuilt: OpenGL and D3D9 warm-up, Vulkan ray tracing.
4. Limiter and P8: measure `core_partition` (off) and P7 `console_clock` (mode 1) in a game; the defaults
   against the NVIDIA limiter, Steam and Special K; `limiter_game_sleep` with Reflex, Anti-Lag 2, XeLL and
   frame generation; the vblank lock on VRR; fractional refresh rates (59.94 Hz is read as 59).
5. U1 A/B in FF7R of the remaining variants (`ue_drs_off`, `ue_rt_grow`, `ue_pool_vram`,
   `ue_shaders_on_load`).
6. M1 design points: write `vram_budget_mb` only for D3D11 games; `g_other_api` is sticky; volk and
   `ID3D12DeviceFactory` are not detected.
7. Phases 3-5 need an eligible game (tier 2, `IMMUTABLE` textures, real memory pressure); phase 4 needs a
   route with reproducible traversal stutter.
8. Phase 6, native D3D12 layer: proxy and installer, PSO and root signature capture and replay, then
   residency, C8 back-off, DXIL feedback and prediction.
9. Deferred with reasons: mip-by-mip eviction (needs per-mip tile layout), LZ4 of evicted mips (decode
   would stall), AGS (AMD), safe mode before the first device, Vulkan dynamic rendering, Oodle per-thread
   scratch (no gain), steering the lead from Reflex markers (measured worse).

---

## 6. Hypotheses to validate (measure, don't assume)

- Real cost of `UpdateTileMappings` and of sampling tiled resources on each driver.
- Cost of shader instrumentation (target: a few %).
- D3D11 on AMD: can it be warmed by recording full state combinations?
- Acceptance of modified DXIL (re-signing with `dxil.dll`).
- Share of tileable textures in real D3D11 games.
- How much of the UE4 streaming pool is off screen in FF7 Remake's sewers.
- FF7R: does dynamic resolution resizing with `r.SceneRenderTargetResizeMethod=0` cause the 4K render target
  churn? Test `ue_drs_off` and `ue_rt_grow`. Caveat: the recreated targets had the same descriptor.

---

## 7. References

- **CUE4Parse** (Unreal pak/IoStore reader, C# — port the logic), **ree-pak-rs** (RE Engine).
- **Advanced Shader Delivery / SODB**: https://microsoft.github.io/DirectX-Specs/d3d/StateObjectDatabase.html
- **Unreal bundled PSO caches**: Epic's documentation on `.upipelinecache` / `.spc` / `.shk`.
- **NVIDIA RTX Neural Texture Compression** (RTX Kit): Tessera coexists, does not replace.
- **Zenardi/ff7r-pc-optimization**: FF7R Engine.ini profiles (no measurements); useful parts are
  `r.DynamicRes.OperationMode=0`, `r.Streaming.LimitPoolSizeToVRAM=1`, `r.CreateShadersOnLoad=1`.
- Libraries: Slint, DirectXTex (BC7/BC6H compute encoder), NVIDIA FLIP, Vulkan-Headers, xxHash; DXC
  for DXIL instrumentation in phase 6.
- Technique references (study only): DXVK, Special K, ReShade.
