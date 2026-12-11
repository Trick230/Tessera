# SPDX-License-Identifier: GPL-3.0-or-later
# Builds everything with the toolchain in .toolchain\<host> (tools/toolchain.ps1): Rust app and
# the C++ layer (clang-cl, ThinLTO), copied next to the app in x64 and x86 variants, in
# build\<host>\cargo\release\.
#   powershell -File build.ps1 [-Test] [-Quality] [-Vulkan]
param([switch]$Test, [switch]$Quality, [switch]$Vulkan)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
# Environment changed by tools/env.ps1; restored at the end so the calling session is left as it was.
$envNames = "PATH", "RUSTUP_HOME", "CARGO_HOME", "INCLUDE", "LIB", "LIBPATH", "VSINSTALLDIR", "VCINSTALLDIR",
            "CC", "CXX", "AR", "CFLAGS", "CXXFLAGS", "CARGO_TARGET_DIR", "CARGO_ENCODED_RUSTFLAGS",
            "CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER"
$savedEnv = @{}
foreach ($n in $envNames) { $savedEnv[$n] = [Environment]::GetEnvironmentVariable($n) }

# Configures (once) and builds a native dir (all targets, or $targets); extra arguments go to
# the configure step.
function Build-Native($dir, $arch, $what, $targets) {
    $cache = "$dir\CMakeCache.txt"
    $fresh = @()
    if (Test-Path $cache) {
        # A tree configured in another place (repo folder moved or copied) keeps the old absolute
        # paths and CMake refuses it: configure it again from scratch. FetchContent's sub-builds
        # have their own cache, so they go too (they only hold the download step).
        $kv = @{}
        Select-String -LiteralPath $cache -Pattern '^(CMAKE_CACHEFILE_DIR|CMAKE_HOME_DIRECTORY):INTERNAL=(.*)$' |
            ForEach-Object { $kv[$_.Matches[0].Groups[1].Value] = $_.Matches[0].Groups[2].Value }
        $fwd = { param($p) [IO.Path]::GetFullPath($p).TrimEnd('\') -replace '\\', '/' }
        if ($kv["CMAKE_CACHEFILE_DIR"] -ne (& $fwd (Join-Path $root $dir)) -or
            $kv["CMAKE_HOME_DIRECTORY"] -ne (& $fwd $root)) {
            Write-Host "$what`: build tree configured in another folder, reconfiguring"
            Get-ChildItem "$dir\_deps" -Directory -Filter "*-subbuild" -ErrorAction SilentlyContinue |
                Remove-Item -Recurse -Force
            $fresh = @("--fresh")
        }
    }
    if (-not (Test-Path $cache) -or $fresh) {
        & $cmake @fresh -S . -B $dir -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_MAKE_PROGRAM=$ninja" `
            "-DCMAKE_TOOLCHAIN_FILE=$root\cmake\clang-cl.cmake" "-DTESSERA_TOOLCHAIN=$tc" "-DTESSERA_ARCH=$arch" @args
        if ($LASTEXITCODE) { throw "$what cmake configure failed" }
    }
    $only = if ($targets) { @("--target") + $targets } else { @() }
    & $cmake --build $dir @only
    if ($LASTEXITCODE) { throw "$what cmake build failed" }
}

Push-Location $root
try {
    . "$root\tools\env.ps1"
    $out = $cargoOut; $x64Dir = "$buildRoot\x64"; $x86Dir = "$buildRoot\x86"
    cargo build --release -p tessera-app
    if ($LASTEXITCODE) { throw "cargo build failed" }
    Build-Native $x64Dir x64 "x64"
    Copy-Item "$x64Dir\src\dll\tessera_d3d11.dll" "$out\tessera_d3d11.dll" -Force
    Copy-Item "$x64Dir\src\dll\tessera_dxgi.dll" "$out\tessera_dxgi.dll" -Force
    Copy-Item "$x64Dir\src\dll\tessera_vulkan.dll" "$out\tessera_vulkan.dll" -Force
    Copy-Item "$x64Dir\src\dll\tessera_vklayer.dll", "$root\src\dll\tessera_vklayer.json" $out -Force
    Copy-Item "$x64Dir\src\warm\tessera_warm.exe" "$out\tessera_warm.exe" -Force
    Copy-Item "$x64Dir\src\d3d12_capture\tessera_d3d12_capture.dll" "$out\tessera_d3d12_capture.dll" -Force
    Build-Native $x86Dir x86 "x86"
    Copy-Item "$x86Dir\src\dll\tessera_d3d11.dll" "$out\tessera_d3d11_x86.dll" -Force
    Copy-Item "$x86Dir\src\dll\tessera_dxgi.dll" "$out\tessera_dxgi_x86.dll" -Force
    Copy-Item "$x86Dir\src\dll\tessera_vulkan.dll" "$out\tessera_vulkan_x86.dll" -Force
    Copy-Item "$x86Dir\src\dll\tessera_vklayer.dll" "$out\tessera_vklayer_x86.dll" -Force
    Copy-Item "$x86Dir\src\warm\tessera_warm.exe" "$out\tessera_warm_x86.exe" -Force
    # The bundled DXVK for the app's per-game option, with its license.
    foreach ($a in "x64", "x32") {
        New-Item -ItemType Directory -Force "$out\dxvk\$a" | Out-Null
        Copy-Item "$tc\dxvk\$a\d3d11.dll", "$tc\dxvk\$a\dxgi.dll" "$out\dxvk\$a" -Force
    }
    Copy-Item "$root\third_party\dxvk\LICENSE", "$root\third_party\dxvk\README.md" "$out\dxvk" -Force
    if ($Quality) {
        $q = "$buildRoot\quality"
        Build-Native $q x64 "quality" @("tessera_texcomp", "tessera_test_feedback") "-DTESSERA_BUILD_QUALITY=ON"
        $qt = "$q\src\texcomp"
        Copy-Item "$qt\tessera_texcomp.exe", "$qt\DirectXTex-LICENSE.txt", "$qt\FLIP-LICENSE.txt" $out -Force
    }
    if ($Vulkan) {
        Build-Native "$buildRoot\vulkan-x64" x64 "Vulkan" @("tessera_vulkan_telemetry", "tessera_vulkan_replay",
            "tessera_vulkan_device_fixture", "tessera_vulkan_present") "-DTESSERA_BUILD_VULKAN_TELEMETRY=ON"
        Build-Native "$buildRoot\vulkan-x86" x86 "Vulkan x86" @("tessera_vulkan_present") "-DTESSERA_BUILD_VULKAN_TELEMETRY=ON"
        $vk = "$buildRoot\vulkan-x64\src\vulkan_telemetry"
        Copy-Item "$vk\tessera_vulkan_telemetry.dll", "$vk\tessera_vulkan_replay.exe", "$vk\TesseraTelemetry.json" $out -Force
    }
    if ($Test) {
        cargo test -q -p tessera-core
        if ($LASTEXITCODE) { throw "core tests failed" }
        cargo build -q --release -p tessera-core --example layer  # used by the smoke test
        if ($LASTEXITCODE) { throw "layer example build failed" }
        powershell -NoProfile -ExecutionPolicy Bypass -File tests\run_smoke.ps1
        if ($LASTEXITCODE) { throw "smoke test failed" }
        powershell -NoProfile -ExecutionPolicy Bypass -File tests\run_smoke.ps1 -X86
        if ($LASTEXITCODE) { throw "x86 smoke test failed" }
        # Q3 upscalers on this GPU (DLSS on D3D11, FSR 3.1, XeSS and FSR 4 through the D3D12 bridge; FSR 4
        # falls back to FSR 3.1 where the card and DLLs have none); exit 2 = not available here.
        foreach ($b in 1, 2, 3, 4) {
            & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" $b | Select-String "^(PASS|FAIL|SKIP)"
            if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw "upscaler test $b failed ($LASTEXITCODE)" }
        }
        # The sharpening every upscaler's image gets (rcas.h), on a synthetic HDR image.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" rcas | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw "sharpening test failed ($LASTEXITCODE)" }
        # Where an Unreal 4 view buffer keeps the upscaler's rows (view_layout.h), in synthetic frames.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" layout | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0) { throw "view buffer layout test failed ($LASTEXITCODE)" }
        # Any engine's TAA pass found by its history loop (taa_find.h), in synthetic frames.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" find | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0) { throw "TAA finder test failed ($LASTEXITCODE)" }
        # The jitter in a pass's constants (jitter_find.h), in synthetic series.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" jitter | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0) { throw "jitter finder test failed ($LASTEXITCODE)" }
        # The velocity encoding probe (motion_find.h), on synthetic sums and images; exit 2 = no GPU here.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" motion | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw "motion encoding test failed ($LASTEXITCODE)" }
        # Q5 step 4's probe (jitter sign, depth, velocity coverage) and velocity conversion (any_find.h); WARP without a GPU.
        & "$buildRoot\x64\tests\upscale12\upscale12_test.exe" any | Select-String "^(PASS|FAIL|SKIP)"
        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw "step 4 probe test failed ($LASTEXITCODE)" }
        # The same under DXVK, through the Vulkan layer (vk_upscale.cpp), in a folder laid out as a game's.
        # Not on a machine without a Vulkan driver (the GPU-less CI runner: DXVK itself fails there).
        $gpus = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | ForEach-Object Name)
        $noVulkan = -not (Test-Path "$env:SystemRoot\System32\vulkan-1.dll") -or -not ($gpus | Where-Object { $_ -notmatch "Basic Render" })
        if ($noVulkan) { "SKIP upscalers under DXVK (no Vulkan driver)" } else {
        $upvk = "$buildRoot\upvk-test"
        $upvk = (New-Item -ItemType Directory -Force $upvk).FullName  # absolute: the loader reads it from the test folder
        Copy-Item "$buildRoot\x64\tests\upscale12\upscale12_test.exe", "$tc\dxvk\x64\d3d11.dll", "$tc\dxvk\x64\dxgi.dll",
            "$x64Dir\src\dll\tessera_vklayer.dll", "$root\src\dll\tessera_vklayer.json" $upvk -Force
        $vkEnv = @{ VK_ADD_LAYER_PATH = $upvk; VK_INSTANCE_LAYERS = "VK_LAYER_TESSERA_limiter"; DXVK_LOG_PATH = "none" }
        $vkSaved = @{}
        foreach ($k in $vkEnv.Keys) {
            $vkSaved[$k] = [Environment]::GetEnvironmentVariable($k)
            [Environment]::SetEnvironmentVariable($k, $vkEnv[$k])
        }
        try {
            foreach ($b in 1, 2, 3) {
                [IO.File]::WriteAllText("$upvk\tessera.ini", "[tessera]`r`nupscaler=$b`r`n")
                Push-Location $upvk
                try { & ".\upscale12_test.exe" $b dxvk | Select-String "^(PASS|FAIL|SKIP)" } finally { Pop-Location }
                if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) { throw "upscaler DXVK test $b failed ($LASTEXITCODE)" }
            }
        } finally {
            foreach ($k in $vkEnv.Keys) { [Environment]::SetEnvironmentVariable($k, $vkSaved[$k]) }
        } }
    }
    "built: $out\tessera.exe + x64 and x86 D3D11 payloads"
} finally {
    Pop-Location
    foreach ($n in $envNames) { [Environment]::SetEnvironmentVariable($n, $savedEnv[$n]) }
}
