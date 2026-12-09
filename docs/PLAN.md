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

DLSS 4, FSR 3.1 and current XeSS in every game that can take them, chosen per game **in the app before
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
  Per engine, never per game: the TAA pass is recognised by its shader interface (bindings, constant
  layout), not by hashes; its inputs (scene colour, depth, velocity, jitter from the view constants)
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
| Q. Upscalers | Q1 (DLL swap + DLSS preset), then Q2 Unreal + Q3 DLSS in D3D11/DXVK, XeSS, FSR 3.1 | Q1: a DLSS game runs the bundled DLSS with the preset set in the app. Q2: FF7 Remake with DLSS on D3D11 and on DXVK, no TAA, no ReShade |

Test games: a VRAM-heavy D3D11 game (phases 0–5) — FF7 Remake forced to D3D11 with `-dx11` so far;
FF7 Remake (D3D12) in phase 6.

### Status (2026-12-08)

Phases 0-5 were built side by side in D3D11 (the author asked to start the optimizations before the
phase 0 gate was formally closed), with pipeline recording for D3D12 and Vulkan added after. Everything
below is on `master`. How to turn each preview on: [GUIDE.md](GUIDE.md).

**Done (D3D11 layer, x64 and x86):**
- Phase 0: C1, C2, C5, C6, C7, D1. Proxy with chaining, safe mode, session recording; app (Rust + Slint)
  with discovery (Steam, Epic, game and library folders, recompiled games), API/engine/anti-cheat
  detection, install/uninstall. Overhead measured with `tools/measure_overhead.ps1`. 32-bit D3D11 games
  supported (separate x86 layer and warm-up).
- Phase 1: M1 (DXGI + NVAPI budget/description hooks, also before the first device), M2 (off by default),
  P1, P2 (off by default), P3, P5, P6, S7, basic D2, optional slow D3D11 context call records.
- Phase 2: S1 across engines (Unreal PAK, IoStore incl. encrypted blocks, shader libraries up to UE 5.8,
  AES key from the executable; Unity bundles, WebGL archives, APK, SMOL-V; Godot 3/4 packs, embedded or
  appended, encrypted ones with the key from the executable, renderer from the project settings, shader
  baker caches; recompiled games' embedded shaders and disk caches), bytecode exported per API. S5 `tessera_warm.exe` (watchdog that never kills,
  incremental warm-up, geometry shaders, pixel shaders paired with compatible game vertex shaders), S6,
  coverage meter, NVIDIA cache status and per-game cache clearing.
- Pregame pipelines without a recording (2026-12-04, unmeasured on a real GPU): D3D12 builds every
  scanned vertex, pixel, geometry, hull, domain, mesh, amplification and compute shader on several threads, with the game's root
  signatures (embedded or serialized in its files) or one made from the shader's bindings (declarations when reflection is stripped), pixel and geometry
  shaders paired with a linking game vertex shader, domain shaders with a linking hull shader of the same
  domain and its vertex shader, domain and mesh shaders with a pixel shader they feed when one links;
  geometry shaders with stream output (all stream 0 outputs, one buffer) and DXIL libraries as complete
  ray tracing collections (hit groups, configs from the runtime data, game global and local root signatures).
  Vulkan: compute pipelines from the SPIR-V's own layout, and graphics pipelines pairing each fragment
  shader with a vertex shader that feeds it (or a generated one; lone vertex shaders depth only), plus
  geometry, tessellation (linking control shader, patches of its output vertices) and mesh (with the task
  shader writing its payload) pipelines with the fragment shader they feed, fragment shaders reading input
  attachments, specialization constants at their defaults; fixed state; all join the recording replay
  (8 of 8 kinds replayed on lavapipe with the validation layer).
  D3D12 verified on WARP in the smoke test; whether inferred state hits the driver cache needs a game test.
- Phase 3 (off by default): M3/M4/M5/M10 mip residency (tiled tier 2 only), M11 working-set meter (on),
  C3, deferred contexts, device replacement takeover, opt-in feature level 11_1 (`d3d11_prefer_11_1`).
- Phase 4 (off by default, except P4 since 2026-12-06): P4, M8 immutable dedup, I1-I3 file-range learning and prefetch with material
  association, M7 co-occurrence prediction, I4-I5 split uploads throttled by a GPU fence.
- Phase 5 (off by default): M6 DXBC mip feedback (offline instrumentation, one sampled draw per 60
  frames); M9 BC7/BC6H recompression checked with FLIP (`tessera_texcomp.exe`, DirectXTex DirectCompute
  encoder on the GPU, CPU fallback or `--cpu`; 2048² BC7 554 s on the CPU -> 3.1-3.5 s, RTX 4060). Its
  shaders are built by `tessera_hlsl_header` (output byte-identical to fxc 10.0.26100).
- Extra: R1 render target reuse, U1 Unreal cvars (+ test variants), SLOW_CREATE records,
  `tools/global_test.ps1` A/B harness.
- D3D12 pregame warm-up speed (2026-12-05): shader pairing at startup 12.5 -> 2.5 s; the warm-up process
  opts out of EcoQoS (a window-less process is otherwise kept on the E-cores of a hybrid CPU) and uses every
  thread at below-normal priority: 78-108 -> 155-183 pipelines/s (i7-13700F, RTX 4060).
- Anti-cheat games (2026-12-05/06): never the layer; the app finds Epic games and reads the API from the
  game's own log when the executable is encrypted. Unreal IoStore table version 10, and Oodle borrowed from
  another installed game: a large Epic Unreal game scans 349,244 shaders without its AES key. On NVIDIA the
  Settings tab writes a driver-profile limiter (Max Frame Rate at a divisor of the refresh, V-Sync on, low
  latency on; restored on Off) with the game closed.
- App (2026-12-06): one window with the game list, a header (state, API, engine, store, actions) and
  Session / Shaders / Settings / Textures / Files tabs; messages as a toast; short scale "pop" motion.
  A game offering D3D12 and D3D11 gets the D3D12 layer (`dxgi.dll`) and D3D12 first for shader preparation;
  installed layers keep their DLL. Defaults on: P4 (hybrid CPUs only), `limiter_vblank`, `limiter_reflex`
  (P5 already was). The FPS limit lists the whole divisors of the current refresh rate (from 30) plus Auto.

**Frame limiter (P1, all APIs):**
- Default: mode 0 (wait before the present, most even pace; 2026-12-06). Low-latency mode (`limiter_mode=1`). Synthetic bench (`--limiter-bench`, noisy load with
  stutters and a load step, 60 FPS): mean latency 16.5 -> 10.8 ms against waiting before `Present`,
  cadence p99 1.4 ms, no misses, no short frames after stutters; at 120 FPS -2.3 ms. Front-edge mode is
  2.3 ms lower but with 4 ms cadence p99 and ~5% missed intervals.
- D3D12 games: the layer built as `dxgi.dll` (`tessera_dxgi.dll`) hooks swap chains from DXGI factories;
  limiter, P5/P6 and session recording only (not the phase 6 layer; no M1). Vulkan-only games: built as
  `vulkan-1.dll` (`tessera_vulkan.dll`), wraps `vkQueuePresentKHR`; limiter, P5 and session recording.
  Same bench numbers on all three APIs (mean ~10.9 ms, p99 16.4 ms, 0 misses). Proxy exports checked
  against Windows builds 20348 and 26100 (none missing; the Vulkan list equals the Khronos loader's
  `vulkan-1.def`); exports a build lacks fail with an error code (x86 too, where the stack size is known).
- Measured in FF7R (D3D11, 60 FPS at 240 Hz, PresentMon, frames with animation error over 2 ms): old
  limiter 25%, the game's own cap 30%, RTSS 3.6%, Tessera locked to the blanks (tear line -2 ms) 2.1%, with
  present-to-display p50/p99 1.92/2.89 ms (RTSS 2.17/5.19). Frame start to screen: mode 0 18.5/18.6 ms,
  mode 1 16.8/21.3 ms with 4.4% off cadence, so mode 0 suits GPU-heavy games. Mode 0 flushes before it
  waits; the vblank lock works at whole fractions of the refresh and in borderless windows (no frame
  statistics: fractions only), scan line sync retries 10 s after frames were late, and the driver's forced
  V-Sync is read from its profile (NVIDIA DRS). The on-screen line matches PresentMon's GPU end within 0.1 ms.
- Defaults (2026-12-06): `limiter_gpu` (GPU-completion hold), `limiter_vblank` and `limiter_reflex` on. The
  hold stays on while injected Reflex sleeps: in the GPU-bound bench Reflex alone left about a second of
  frames queued, with the hold 27 ms. NVAPI is pinned once the game resolves it (a game freeing it left
  Reflex calling an unloaded module: access violation in the smoke test).
- Also (off by default, simulated): fractional and automatic VRR caps, TPAUSE/MWAITX spin, RTSS OSD numbers, and the game
  thread's frame start held through its latency SDK (`limiter_game_sleep`: Reflex on D3D11/D3D12/Vulkan,
  Anti-Lag 2, XeLL; without a sleep call, their simulation-start markers; without either, FSR 3.1 frame generation's prepare dispatch) with frame generation pairing: each
  game frame's target follows the group its presents actually land in (generator on its own present thread,
  simulator, generator queueing its presents: 2x at 120 38.1 -> 26.3 ms, 3x at 180 45.6 -> 29.4 ms; a generator presenting
  each group at once, 3x at 180: 30.5 -> 33.3 ms, missed intervals 8.7 -> 6.2%). Scan line sync on fixed-refresh displays without
  V-Sync (`limiter_vblank` with tearing presents; simulator: tear in the picture 96% -> 4.5% at 60 Hz, 1.9% at 144 Hz,
  same latency) and injected NVIDIA Reflex low latency mode + boost for games without it (`limiter_reflex`,
  unmeasured in games). Vulkan gets both (2026-12-03, untested on a GPU): the vblank lock through present wait and
  Reflex through `VK_NV_low_latency2`, both added at device creation.
- Compared by reading Special K, LatencyFleX, DXVK, gamescope, MangoHud and the AMD Anti-Lag 2 SDK
  (RTSS, NVIDIA, AMD and Intel limiters by their documentation). Tessera's edge today: p90 work
  prediction, adaptive margin, no catch-up after a stutter.

**Pipeline recording (towards phase 6, S2/S3):**
- D3D12: `tessera_d3d12_capture.dll` records compute, graphics (pipeline state streams) and ray tracing
  state objects, including Agility device factories; recordings (format v3) carry the game build, so a
  patched game starts a new one. Offline replay keeps partial results and relaunches past a driver crash,
  skipping the pipeline that caused it.
- Vulkan: optional layer (`-Vulkan`) records compute and core graphics pipelines and cache feedback;
  `tessera_vulkan_replay` rebuilds them into a driver cache with resumable checkpoints. Scope: recording
  and offline replay, for recompiled games that only ship Vulkan/D3D12 renderers; no other Vulkan
  optimization before D3D12.
- App: **Record pipelines**, **Import pipeline recording**, **Play and verify cache**.

**Build and CI:**
- One build path: clang-cl + ThinLTO with the in-repo toolchain (`.toolchain/<host>/`: LLVM, CMake, Ninja,
  Rust, xwin CRT/SDK); no Visual Studio. Builds on Windows and cross-builds from Linux into
  `build/<host>/`. ThinLTO made the CPU texture encoder ~23% faster than MSVC `/O2` (1024²: 135/137 s ->
  104/107 s). No `-march` for the layer (it runs inside other games).
- CI on every push: `build.ps1 -Test` on Windows Server 2022 and `build.sh` on Ubuntu 24.04, toolchain and
  build trees cached, unchanged sources back-dated so only changed ones rebuild (a docs-only commit: 2m45
  on Windows, 36 s on Linux). The runner GPU has no VRAM: VRAM checks are skipped and Vulkan is not built.
- `tessera.exe` links the C++ runtime dynamically (the prebuilt Skia is `/MD`; static linking fails), so
  it needs the Visual C++ Redistributable.

**Findings that shape the next steps (FF7R, D3D11, RTX 4060, NVIDIA 621.14):**
- FF7R requests feature level 11_0, where this GPU reports tiled tier 1 (11_1 reports tier 2); it creates
  `DEFAULT` textures, not `IMMUTABLE`, and peaked at 6044 of 6763 MiB, so neither eligibility nor memory
  pressure is proven there.
- `SetEvictionPriority` crashes or hangs the driver (M2 7/7 runs, an earlier R1 version 3/4).
- `ue_streaming` at a 60 cap: 47.8 / 51.5 -> 59.8 / 59.8 displayed FPS, p99 26.5 / 25.4 -> 23.2 / 23.1 ms.
- Remaining stutter: streaming texture creates with initial data on 4 worker threads (100-240 ms each,
  driver contention; serialising them in the layer would not help), plus 4K render target churn every
  10-12 s (R1 cut >50 ms hitches from 8.0 to 1.5 per minute).
- Phase 4: material tagging 0 -> 3039 ranges, prefetch issued 42.6 MiB; no stutter reduction shown (the
  comparison had no frame over 33.3 ms in any run).
- Phase 5: 98 pixel shaders instrumented but only 5 mip samples, all before the test route; the 12,262
  textures created in the route were all `DEFAULT` and already BC (no dedup or recompression input).

**Upscalers (Q, 2026-12-08):** Q1 done (app swaps a game's DLSS/XeSS/FSR DLLs, DLSS preset in the
driver profile). Q2 in FF7R (Unreal 4.18, D3D11): DLSS replaces the TAA pass. Step C (DLAA) checked
by the author in play: no grain, no blinks once all view buffers were tracked and the history resets
only after a fallback frame or a camera cut. Step A (render scale below 100%): DLSS writes the output
size, the post chain runs at render size on a scaled-down copy, the tone mapping is repeated at output
size on DLSS's image plus the chain's changes, the device mapping reads it. Author's play tests at 67%:
a translucent ghost of the image (bloom read at render size: the boxed UpdateSubresource1 of the view
rows was ignored; now a buffer copy) is gone; edges blinking for a frame came from the D3D11 runtime
writing its draw methods back between a shader set and its draw, so the full-size passes were missed on
~1-2% of frames: draw hooks are now put back after Map/Unmap/UpdateSubresource and 15 state setters,
leaving ~1 missed frame in 600-1000 (still visible now and then; the remaining writer is not found yet).
Grain is better with 16 jitter phases but not gone. Feature made for the largest render size (dynamic
resolution keeps it), texture LOD bias log2(scale) on the game's samplers, DLSS preset, and the app
writes the TAA/tone mapping hashes from the shader scan by type name. Q3: FSR 3.1 and XeSS through a
D3D12 bridge (our D3D12 device on the game's adapter, shared textures and a shared fence, GPU waits
only), from the official DLLs in the download cache; `upscale12_test` runs both on an RTX 4060
(640x360 to 960x540, every frame upscaled, ~0.55 ms FSR / ~0.85 ms XeSS per frame with the copies and
sync). Under DXVK all three run through their Vulkan backends on DXVK's
device from the Vulkan layer: the D3D11 layer copies the inputs, tags DXVK's command buffer with a
1x1 marker copy and flushes; the Vulkan layer submits its own command buffer (barrier, upscaler,
barrier) right after DXVK's on the same queue, with a fence ring and no CPU waits per frame (a request it has to drop keeps the last output; 8 in a row give the game its TAA back). DLSS there needs
NGX's device extensions and DXVK without `VK_EXT_descriptor_heap` (output all zero otherwise; the
layer hides it with DLSS chosen). `upscale12_test ... dxvk` passes all three on an RTX 4060 (1288x724
to 1920x1080: FSR ~0.8 ms, XeSS ~1.3 ms per frame with the copies). Played in FF7R 2026-12-09
(67%, 1288x724 to 1920x1080, RTX 4060): all six work, no frame left to the game in steady play;
upscale GPU ms per frame, D3D11 / DXVK: DLSS (preset K) 1.20 / 1.26, FSR 1.05 / 0.89, XeSS 1.49 / 1.45.
All three show the same light grain on dithered hair (Cloud), so it comes from the inputs, not one
upscaler (DLAA at 100% has none). Open: that grain; the last missed full-size frames; a check that NGX leaves the compute stage's
other slots as it found them; native Vulkan games (needs a game and a TAA rule per engine); FSR 4 on an RDNA4
card or with an INT8 DLL (built; on the RTX 4060 the test falls back to FSR 3.1 and passes, with a copied DLL in
`fsr4` loaded from there). Sharpening for every upscaler (`upscaler_sharpness`, an RCAS compute pass
of the layer; app slider): built, the shader passes its test; not yet seen in a game.

**What is left (in order):**
0. Shaders, towards a first session without compilation stutter: measure how many of a game's D3D12
   and Vulkan pipelines the pregame build hits (first-session frame times; **Play and verify cache**), per
   vendor, and which inferred state changes the driver's key (target and depth formats, input layout,
   MSAA, stream output declarations, ray tracing payload and recursion depth, specialization constant
   values); build a few state variants only where measured to matter. Exact states from the game's files:
   Unreal `.upipelinecache` (S2) and Unity variant collections. Still unbuilt without a recording: OpenGL
   (GLSL) and D3D9 warm-up, Vulkan ray tracing. A Godot game with baked shaders and one with an encrypted
   pack.
1. P8 core partition (2026-12-07, `core_partition`, off): measure in FF7R (game, render and RHI threads)
   with PresentMon, off/on, two rounds, then decide the default. Then B (D3D12 asynchronous residency,
   `EnqueueMakeResident` ahead of use when over budget) once an over-budget D3D12 case is measured.
   P7 console clock (2026-12-07: part (a) built, `console_clock`, off; bench animation error on the cadence
   0.031-0.036 -> 0.002 ms in mode 1, with a worker thread reading the clock; on screen, mode 0 locked at
   240 Hz, `--limiter-display`: 0.51 -> 0.49-0.50 ms mean, the rest is the bench's stutters): measure in a
   game with mode 1, where the start hold jitters most (PresentMon's animation error uses the present
   return, not the game's clock). Part (b) dropped (see P7). The same measurement says the limiter's
   "hold" (sync interval n) holds nothing on this PC: its cadence comes from the limiter's own wait.
   Limiter: check the new defaults in FF7R (`limiter_reflex` and `limiter_vblank` on, mode 0 after the
   flush change), then on more games and against the NVIDIA limiter, Steam and Special K;
   `limiter_game_sleep` with Reflex, Anti-Lag 2, XeLL, their markers and with frame generation; the FSR 3.1
   frame generation hold is unmeasured. Unmeasured too: the vblank lock on a VRR display with a divisor cap,
   P4 on a hybrid CPU, the NVIDIA driver-profile limiter for anti-cheat games (and whether it should use the
   global or the game profile, and the right adapter on hybrid-GPU laptops). The app reads the refresh rate
   as a whole number (59.94 Hz -> 59), so fractional displays get no exact divisor yet.
2. U1 A/B in FF7R: base `ue_streaming` vs `ue_drs_off` vs `ue_rt_grow` (2 rounds), then `ue_pool_vram`,
   `ue_shaders_on_load`, `ue_load_limits`. Both became defaults for Unreal games on 2026-12-07 (FF7R, 30 s at 60 FPS, 240 Hz,
   PresentMon: 0 frames over 25 ms and no GPU frame over 25 ms, against 2-10 and 2-6 before).
3. Open M1 design points: write `vram_budget_mb` only for D3D11 games; `g_other_api` is sticky (a D3D11
   game probing D3D12 loses M1); volk and `ID3D12DeviceFactory` are not detected.
4. Phase 2 exit criterion: a first-session play test; measure whether D3D12/Vulkan replay removes in-game
   compilation stutters (frame times, not only cache hits).
5. Phases 3-5 need an eligible game: tier 2, `IMMUTABLE` textures, real memory pressure (or
   `d3d11_prefer_11_1` in FF7R). Find why active route shaders get no mip sample before adding opcodes.
6. Phase 4: A/B on a route with reproducible traversal stutter; check prefetch arrives before demand.
   Dedup for `DEFAULT` textures would need independent identities (copy-on-write).
7. Phase 6, native D3D12 layer: proxy and installer with correct device/queue/Present/Agility handling;
   PSO and root signature capture and replay; then residency, C8 back-off, DXIL feedback and prediction.
8. Smaller open items: a game test of the dxgi/vulkan proxies on each API; ARM64 hosts and moving a build
   tree on Linux are untested.
9. Deferred with reasons: mip-by-mip eviction (needs per-mip tile layout), LZ4 of evicted mips (decode on
   the bind would stall; needs predictive restore first), AGS (AMD), safe mode
   does not cover a crash in the IAT patch before the first device, Vulkan dynamic rendering / pipeline
   libraries, Oodle per-thread scratch (measured, no gain), steering the lead from Reflex latency markers (markers are used only as a frame start when the game does not sleep; frame generation pairing from
   frame starts already gives 26.0 ms at fg120 in the simulator, the lost marker version 35.9; steering the
   lead once per present group instead of per present measured worse, fg3x180 30.5 -> 45.7 ms).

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
