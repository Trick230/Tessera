# DXVK (bundled)

The app ships an unmodified build of DXVK with the gplasync patches, for its optional per-game
DXVK setting (D3D11 on Vulkan, with Tessera's Vulkan layer pacing the presents).

- Version: dxvk-gplasync v3.1.1-1 (`d3d11.dll` and `dxgi.dll`, x64 and x32)
- Source: https://gitlab.com/Ph42oN/dxvk-gplasync (patches on https://github.com/doitsujin/dxvk)
- Archive SHA-256: `11b888a49e9f8724a950d19bfef2f5866f91f86a9fb1b31ce0160411271af115`
- License: zlib/libpng, see `LICENSE` (DXVK's, which the gplasync patches share).

`tools/toolchain.ps1` / `tools/toolchain.sh` download the archive and check its hash; the build copies
the DLLs into `dxvk\x64` and `dxvk\x32` beside `tessera.exe`.
