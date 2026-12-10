<div align="center">

# Tessera

**Prepares Windows games before you play so they stutter less and use less video memory, with no visible loss in quality.**

[![ci](https://github.com/Trick230/Tessera/actions/workflows/ci.yml/badge.svg)](https://github.com/Trick230/Tessera/actions/workflows/ci.yml)
![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0078d4)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

</div>

[![Tessera session panel](docs/assets/hero.png)](docs/assets/hero.png)

<sub>The session panel after a run of the D3D11 test program's limiter bench at a 60 FPS cap (the bench injects the four stutters), in a sample library of three synthetic game folders.</sub>

Stutters come from shaders compiled the first time something appears, data loaded while you move through the world, running out of video memory and uneven frame pacing. Tessera does the heavy work in a small app before the game starts; while you play, only a light graphics layer runs, loaded by the game itself like any other DLL in its folder. Nothing is injected, nothing stays in the background, and nothing outside the game is changed.

> [!IMPORTANT]
> Early development. Tested on real Direct3D 11 games (mainly Final Fantasy VII Remake). Most optimizations are off by default until measurements show they help. See [Status](#status).

## Highlights

- **Shaders ready before the first frame.** Finds the game's shaders on disk, or records them while you play, and warms the driver's cache ahead of time.
- **Smoother traversal.** Learns which files the game reads together and loads them early, at low priority.
- **Steady frame times.** A frame limiter that offers only caps dividing your display's refresh rate and lines frames up with it, plus lower input latency and per-game scheduling, in Direct3D 11, Direct3D 12 and Vulkan games.
- **Less video memory, no pop-in.** Keeps memory close to what is on screen; removed texture detail comes back before it is drawn.
- **Modern upscalers in older games.** DLSS, FSR 3.1, FSR 4 and XeSS can replace the built-in anti-aliasing of Unreal Engine 4 games, with one sharpening slider for all of them; games that ship an upscaler get its current version.
- **Quality is never traded silently.** A lossy step, such as recompressing a texture, is used only if the [FLIP](https://github.com/NVlabs/flip) metric confirms the difference is invisible.
- **Every session explained.** Frame time percentiles, stutters per minute, video memory used and the likely cause.

## Status

| Area | State |
| --- | --- |
| App: library, detection, install/uninstall, session panel | Works |
| Shader discovery and warming (Unreal, Unity, Godot, recompiled games, D3D11/D3D12/Vulkan bytecode) | Works; first-session stutter test still to do |
| D3D12 and Vulkan pipeline recording and offline replay | Works as a tool; game benefit not yet measured |
| Frame limiter (D3D11, D3D12, Vulkan), process tweaks, frame latency (D3D11) | 60 FPS at 240 Hz: 2.1% of frames off cadence (RTSS 3.6%, the game's own cap 30%) |
| Unreal texture streaming profile | 47.8 / 51.5 → 59.8 FPS at a 60 cap; on by default in Unreal games |
| Render target reuse | Hitches over 50 ms: 8.0 → 1.5 per minute at 4K; on by default in Unreal games |
| Upscalers in place of Unreal 4's TAA (DLSS, FSR 3.1, XeSS; Direct3D 11 and DXVK) | All six combinations work in play; about 1 to 1.5 ms of GPU per frame at 1920x1080 |
| FSR 4 and the sharpening slider | Built and tested on the GPU; not yet played |
| Optional DXVK switch for Direct3D 11 games | Works with the limiter and the upscalers; uses more video memory than Direct3D 11 |
| Texture memory saving (tiled textures, deduplication, recompression) | Tested synthetically; needs a game and GPU that qualify |
| File prefetch and texture prediction | Prefetch works in game; stutter reduction not yet shown; not in the app (needs an earlier session) |
| Direct3D 12 optimization layer | Not started (recording tools exist) |

Game numbers: Final Fantasy VII Remake on an RTX 4060 (Direct3D 11), from Tessera's session recordings with the feature off and on; limiter cadence from PresentMon (frames whose animation error exceeds 2 ms); upscaler GPU time from the layer's own GPU timestamps at 67% render scale. Findings and what is left: [`docs/PLAN.md`](docs/PLAN.md).

## Installation

There are no prebuilt downloads yet. Building needs nothing installed: the toolchain (clang-cl, Rust, CMake, Ninja, Windows SDK) is downloaded into the repository folder.

```powershell
git clone https://github.com/Trick230/Tessera.git
cd Tessera
powershell -File tools/toolchain.ps1 -AcceptLicense   # once, ~2.7 GB in .toolchain\
powershell -File build.ps1                            # -> build\windows-x64\cargo\release\tessera.exe
```

Needs Windows 10 or 11 (x64) and the [Visual C++ Redistributable](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist) for x64, which most PCs with games already have. `-AcceptLicense` accepts the Microsoft license of the runtime and SDK files the toolchain downloads. Building from Linux and the optional tools: [`docs/GUIDE.md`](docs/GUIDE.md).

## Usage

1. **Open `tessera.exe`.** Steam and Epic games appear in the list; add other folders in **Settings** at the bottom of it.
2. **Pick a game.** The header shows its graphics API, engine, store and whether the layer is on.
3. **Prepare shaders** (top right). Run it again after a game or driver update; the **Shaders** tab tells you when it is out of date.
4. **Install layer** (optional). The FPS limit, the limiter, the on-screen display and the upscaler can change while the game runs; other choices in the **Settings** and **Textures** tabs apply the next time it starts. The FPS limit lists only caps that divide your display's refresh rate.
5. **Play as usual**, from any launcher, then close the game and open the **Session** tab.

**Uninstall** puts the game folder back as it was. Direct3D 11 games get every feature; in Direct3D 12 and Vulkan games the layer runs the frame limiter, the process tweaks and session recording. A game that offers both Direct3D 12 and 11 gets the Direct3D 12 layer; pick D3D11 under **Layer loads with** for every feature. Options and command-line tools: [`docs/GUIDE.md`](docs/GUIDE.md).

## How it works

1. **Prepare:** `tessera.exe` (Rust + Slint) detects the game's API, engine and anti-cheat, reads the last session and builds caches. It never touches a running game.
2. **Install:** the layer goes into the game folder as `d3d11.dll`, `dxgi.dll` or `vulkan-1.dll` and forwards everything to the system DLL.
3. **Play:** the game loads the layer itself. It intercepts calls only by patching vtables (no inline hooks in system DLLs, no injection) and reads the caches memory-mapped.
4. **Review:** the layer writes session logs; the app reads them the next time it opens.

Heavy helpers (shader warm-up, pipeline replay, texture recompression) run as separate processes, so a driver crash cannot take the app down.

## Safety

- **Anti-cheat games are never modified.** If Tessera finds EasyAntiCheat, BattlEye or a similar system, it only reads the game's files.
- **Only the game is affected, only while it runs.** Scheduling, timer and priority changes apply to the game's process alone.
- **It coexists.** A DLL already in the game folder (ReShade, DXVK, Special K, OptiScaler) is loaded next, not replaced, and restored on uninstall.
- **It fails safely.** An unsupported or failing feature turns off alone; after two crashes in a row the layer disables itself.
- **No network code** in the layer. The app and the layer only exchange files in `%LOCALAPPDATA%\Tessera`.

## Development

```powershell
powershell -File build.ps1 -Test        # build, Rust unit tests, D3D11 smoke tests (x64 and x86)
powershell -File build.ps1 -Quality     # also the texture recompression tool
powershell -File build.ps1 -Vulkan      # also the Vulkan recording and replay tools
```

| Path | Contents |
| --- | --- |
| `crates/core`, `crates/app` | Rust: detection, scanning, install, sessions / the Slint app |
| `src/dll` | C++20: the graphics layer |
| `src/warm`, `src/d3d12_capture`, `src/vulkan_telemetry` | shader warm-up, D3D12 and Vulkan recording and replay |
| `src/texcomp` | BC7/BC6H recompression checked with FLIP |
| `include/tessera` | binary formats shared by the layer, the tools and the app |
| `tests`, `tools` | smoke, quality and replay tests; toolchain and test scripts |

CI builds and tests on Windows, and cross-builds from Linux, on every push. Design and catalogue: [`docs/PLAN.md`](docs/PLAN.md).

## Limitations

- Memory, texture and presentation optimizations are Direct3D 11 only.
- Upscalers replace the anti-aliasing only in Unreal Engine 4 games (checked in Final Fantasy VII Remake). FSR 4 needs a Radeon RX 9000 card, or an FSR 4 DLL you supply yourself; elsewhere FSR 3.1 runs.
- Games with anti-cheat get no layer: only shader preparation and, on NVIDIA GPUs, an FPS limit set in the driver profile apply.
- No prebuilt release yet; Windows on ARM is untested.

## Acknowledgements

[DirectXTex](https://github.com/microsoft/DirectXTex), [FLIP](https://github.com/NVlabs/flip),
[Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers), [Slint](https://slint.dev),
[Skia](https://skia.org), [LLVM](https://llvm.org) and [xwin](https://github.com/Jake-Shadle/xwin).

## License

Released under the [GNU General Public License v3.0 or later](LICENSE).
